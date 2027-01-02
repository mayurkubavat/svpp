// =============================================================================
// svpp_ir/src/ir_pack_reader_sva_cov.cpp — Covergroup & SVA Arena Hydrator
// =============================================================================

/// @file ir_pack_reader_sva_cov.cpp
/// @brief Cycle-checked, DAG-memoized FlatBuffers SoA hydrator for
///        `CovergroupsSection` (including `CrossSelectExpr` arena) and
///        `SvaSection` (including `SvaSeqNode` and `SvaPropNode` arenas).

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

struct SvaVisitGuard {
  uint8_t& slot;
  explicit SvaVisitGuard(uint8_t& s) noexcept : slot(s) { slot = 1u; }
  ~SvaVisitGuard() { slot = 0u; }
  SvaVisitGuard(const SvaVisitGuard&) = delete;
  SvaVisitGuard& operator=(const SvaVisitGuard&) = delete;
};

Result<ir::CoverageOptionsIR> UnpackCovOptions(PackReaderCtx& ctx,
                                               const ir_pack::CoverageOptionsFb* fb) {
  ir::CoverageOptionsIR o;
  if (fb == nullptr) {
    return o;
  }
  const uint32_t m = fb->present_mask();
  if ((m & (1u << 0u)) != 0u)
    o.per_instance = fb->per_instance();
  if ((m & (1u << 1u)) != 0u)
    o.merge_instances = fb->merge_instances();
  if ((m & (1u << 2u)) != 0u)
    o.weight = fb->weight();
  if ((m & (1u << 3u)) != 0u)
    o.goal = fb->goal();
  if ((m & (1u << 4u)) != 0u)
    o.at_least = fb->at_least();
  if ((m & (1u << 5u)) != 0u)
    o.auto_bin_max = fb->auto_bin_max();
  if ((m & (1u << 6u)) != 0u)
    o.cross_num_print_missing = fb->cross_num_print_missing();
  if ((m & (1u << 7u)) != 0u) {
    SVPP_ASSIGN_OR_RETURN(o.comment, ctx.GetStr(fb->comment_str()));
  }
  if ((m & (1u << 8u)) != 0u) {
    SVPP_ASSIGN_OR_RETURN(o.name, ctx.GetStr(fb->name_str()));
  }
  return o;
}

Result<ir::BinRangeIR> UnpackBinRange(PackReaderCtx& ctx, const ir_pack::BinRangeFb& fb) {
  ir::BinRangeIR br;
  br.low = fb.low();
  br.high = fb.high();
  br.is_range = (fb.flags() & 1u) != 0u;
  br.is_open_low = (fb.flags() & 2u) != 0u;
  br.is_open_high = (fb.flags() & 4u) != 0u;
  if (fb.low_logic4_id() != kNoId) {
    SVPP_ASSIGN_OR_RETURN(br.low_logic, ctx.GetLogic4(fb.low_logic4_id()));
  }
  if (fb.high_logic4_id() != kNoId) {
    SVPP_ASSIGN_OR_RETURN(br.high_logic, ctx.GetLogic4(fb.high_logic4_id()));
  }
  return br;
}

Result<ir::CrossSelectExprPtr> HydrateCrossSelect(PackReaderCtx& ctx, uint32_t sel_id) {
  if (sel_id == kNoId) {
    return ir::CrossSelectExprPtr{};
  }
  const auto* sec = ctx.covergroups;
  if (sec == nullptr || sec->cross_selects() == nullptr || sel_id >= sec->cross_selects()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "CrossSelectExpr ID out of bounds"));
  }
  if (ctx.csel_state[sel_id] == 2u) {
    return ctx.csel_cache[sel_id];
  }
  if (ctx.csel_state[sel_id] == 1u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in CrossSelectExpr arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "CrossSelectExpr recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  ctx.csel_state[sel_id] = 1u;

  const auto* fb = sec->cross_selects()->Get(sel_id);
  auto e = std::make_shared<ir::CrossSelectExpr>();
  switch (fb->kind()) {
    case 1u: {
      ir::CrossBinsofExpr b;
      SVPP_ASSIGN_OR_RETURN(b.coverpoint, ctx.GetStr(fb->coverpoint_str()));
      SVPP_ASSIGN_OR_RETURN(b.bin_name, ctx.GetStr(fb->bin_name_str()));
      b.has_intersect = fb->has_intersect();
      if (fb->intersect_ranges() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::BinRangeIR>(fb->intersect_ranges()->size()));
        b.intersect_ranges.reserve(fb->intersect_ranges()->size());
        for (const auto* rg : *fb->intersect_ranges()) {
          SVPP_ASSIGN_OR_RETURN(auto br, UnpackBinRange(ctx, *rg));
          b.intersect_ranges.push_back(std::move(br));
        }
      }
      e->node = std::move(b);
      break;
    }
    case 2u: {
      ir::CrossSelectNot n;
      SVPP_ASSIGN_OR_RETURN(n.operand, HydrateCrossSelect(ctx, fb->lhs_id()));
      e->node = std::move(n);
      break;
    }
    case 3u: {
      ir::CrossSelectBinOp b;
      SVPP_ASSIGN_OR_RETURN(b.op,
                            (CheckedEnum<ir::CrossSelectBinOp::Op, ir::CrossSelectBinOp::Op::kOr>(
                                fb->bin_op(), "invalid CrossSelectBinOp")));
      SVPP_ASSIGN_OR_RETURN(b.lhs, HydrateCrossSelect(ctx, fb->lhs_id()));
      SVPP_ASSIGN_OR_RETURN(b.rhs, HydrateCrossSelect(ctx, fb->rhs_id()));
      e->node = std::move(b);
      break;
    }
    default:
      ctx.csel_state[sel_id] = 0u;
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown CrossSelectExpr kind"));
  }
  ctx.csel_cache[sel_id] = e;
  ctx.csel_state[sel_id] = 2u;
  return e;
}

Result<ir::SvaSeqNodePtr> HydrateSvaSeqNode(PackReaderCtx& ctx, uint32_t seq_id) {
  if (seq_id == kNoId) {
    return ir::SvaSeqNodePtr{};
  }
  const auto* sec = ctx.sva;
  if (sec == nullptr || sec->sva_seqs() == nullptr || seq_id >= sec->sva_seqs()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "SvaSeqNode ID out of bounds"));
  }
  if (ctx.sva_seq_visiting[seq_id] != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in SvaSeqNode arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "SvaSeqNode recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  SvaVisitGuard vg(ctx.sva_seq_visiting[seq_id]);

  const auto* fb = sec->sva_seqs()->Get(seq_id);
  auto n = std::make_unique<ir::SvaSeqNode>();
  SVPP_ASSIGN_OR_RETURN(n->kind, (CheckedEnum<ir::SvaSeqNode::Kind, ir::SvaSeqNode::Kind::kClocked>(
                                     fb->kind(), "invalid SvaSeqNode::Kind")));
  SVPP_ASSIGN_OR_RETURN(n->expr, HydrateExpr(ctx, fb->expr_id()));
  SVPP_ASSIGN_OR_RETURN(n->lhs, HydrateSvaSeqNode(ctx, fb->lhs_seq_id()));
  SVPP_ASSIGN_OR_RETURN(n->rhs, HydrateSvaSeqNode(ctx, fb->rhs_seq_id()));
  n->min_val = fb->min_val();
  n->max_val = fb->max_val();
  SVPP_ASSIGN_OR_RETURN(n->repeat_kind,
                        (CheckedEnum<ir::IrSvaRepeatKind, ir::IrSvaRepeatKind::kNonConsecutive>(
                            fb->repeat_kind(), "invalid IrSvaRepeatKind")));
  if (fb->clock() != nullptr) {
    n->clock.sig = SignalId(fb->clock()->sig());
    SVPP_ASSIGN_OR_RETURN(n->clock.edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(
                                             fb->clock()->edge(), "bad SVA seq clk edge")));
  }
  if (fb->match_items() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::SvaLocalAssignIr>(fb->match_items()->size()));
    n->match_items.reserve(fb->match_items()->size());
    for (const auto* m : *fb->match_items()) {
      ir::SvaLocalAssignIr mi;
      mi.local_slot = m->local_slot();
      if (m->has_compound_op() != 0u) {
        SVPP_ASSIGN_OR_RETURN(mi.compound_op,
                              (CheckedEnum<ir::IrBinaryOp, ir::IrBinaryOp::kIff>(
                                  m->compound_op(), "invalid SVA match_item compound_op")));
      }
      SVPP_ASSIGN_OR_RETURN(mi.rhs, HydrateExpr(ctx, m->rhs_expr_id()));
      SVPP_ASSIGN_OR_RETURN(mi.call_stmt, HydrateStmt(ctx, m->call_stmt_id()));
      n->match_items.push_back(std::move(mi));
    }
  }
  return n;
}

Result<ir::SvaPropNodePtr> HydrateSvaPropNode(PackReaderCtx& ctx, uint32_t prop_id) {
  if (prop_id == kNoId) {
    return ir::SvaPropNodePtr{};
  }
  const auto* sec = ctx.sva;
  if (sec == nullptr || sec->sva_props() == nullptr || prop_id >= sec->sva_props()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "SvaPropNode ID out of bounds"));
  }
  if (ctx.sva_prop_visiting[prop_id] != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in SvaPropNode arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "SvaPropNode recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  SvaVisitGuard vg(ctx.sva_prop_visiting[prop_id]);

  const auto* fb = sec->sva_props()->Get(prop_id);
  auto n = std::make_unique<ir::SvaPropNode>();
  SVPP_ASSIGN_OR_RETURN(n->kind,
                        (CheckedEnum<ir::SvaPropNode::Kind, ir::SvaPropNode::Kind::kClocked>(
                            fb->kind(), "invalid SvaPropNode::Kind")));
  n->is_strong = (fb->flags() & 1u) != 0u;
  n->has_range = (fb->flags() & 2u) != 0u;
  n->range_min = fb->range_min();
  n->range_max = fb->range_max();
  SVPP_ASSIGN_OR_RETURN(n->seq, HydrateSvaSeqNode(ctx, fb->seq_id()));
  SVPP_ASSIGN_OR_RETURN(n->cond, HydrateExpr(ctx, fb->cond_expr_id()));
  SVPP_ASSIGN_OR_RETURN(n->lhs, HydrateSvaPropNode(ctx, fb->lhs_prop_id()));
  SVPP_ASSIGN_OR_RETURN(n->rhs, HydrateSvaPropNode(ctx, fb->rhs_prop_id()));
  n->clock.sig = SignalId(fb->clock().sig());
  SVPP_ASSIGN_OR_RETURN(n->clock.edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(
                                           fb->clock().edge(), "bad SVA prop clk edge")));
  return n;
}

}  // namespace

Status HydrateCovergroupsSection(PackReaderCtx& ctx, SimDesign& d) {
  const auto* sec = ctx.covergroups;
  if (sec == nullptr) {
    return OkStatus();
  }
  if (sec->covergroups() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimCovergroup>(sec->covergroups()->size()));
    d.covergroups.reserve(sec->covergroups()->size());
    for (const auto* cgfb : *sec->covergroups()) {
      SimCovergroup cg;
      cg.id = cgfb->id();
      SVPP_ASSIGN_OR_RETURN(cg.name, ctx.GetStr(cgfb->name_str()));
      cg.owner_scope = ScopeId(cgfb->owner_scope());
      cg.owner_class = ClassId(cgfb->owner_class());
      SVPP_ASSIGN_OR_RETURN(cg.spec.name, ctx.GetStr(cgfb->spec_name_str()));
      SVPP_ASSIGN_OR_RETURN(cg.spec.options, UnpackCovOptions(ctx, cgfb->options()));
      SVPP_ASSIGN_OR_RETURN(cg.spec.type_options, UnpackCovOptions(ctx, cgfb->type_options()));
      if (cgfb->coverpoints() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::CoverpointIR>(cgfb->coverpoints()->size()));
        cg.spec.coverpoints.reserve(cgfb->coverpoints()->size());
        for (const auto* cpfb : *cgfb->coverpoints()) {
          ir::CoverpointIR cp;
          SVPP_ASSIGN_OR_RETURN(cp.name, ctx.GetStr(cpfb->name_str()));
          cp.width = cpfb->width();
          cp.is_signed = (cpfb->flags() & 1u) != 0u;
          cp.has_iff = (cpfb->flags() & 2u) != 0u;
          if (cpfb->bins() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::BinSpecIR>(cpfb->bins()->size()));
            cp.bins.reserve(cpfb->bins()->size());
            for (const auto* bfb : *cpfb->bins()) {
              ir::BinSpecIR b;
              SVPP_ASSIGN_OR_RETURN(b.name, ctx.GetStr(bfb->name_str()));
              SVPP_ASSIGN_OR_RETURN(b.kind,
                                    (CheckedEnum<ir::BinKind, ir::BinKind::kDefaultSequence>(
                                        bfb->kind(), "invalid BinKind")));
              b.is_wildcard = (bfb->flags() & 1u) != 0u;
              b.has_iff = (bfb->flags() & 2u) != 0u;
              b.fixed_count = bfb->fixed_count();
              if (bfb->ranges() != nullptr) {
                SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::BinRangeIR>(bfb->ranges()->size()));
                b.ranges.reserve(bfb->ranges()->size());
                for (const auto* rg : *bfb->ranges()) {
                  SVPP_ASSIGN_OR_RETURN(auto br, UnpackBinRange(ctx, *rg));
                  b.ranges.push_back(std::move(br));
                }
              }
              if (bfb->wildcard_patterns() != nullptr) {
                SVPP_RETURN_IF_ERROR(
                    ctx.ChargeVec<ir::WildcardPatternIR>(bfb->wildcard_patterns()->size()));
                b.wildcard_patterns.reserve(bfb->wildcard_patterns()->size());
                for (const auto* wp : *bfb->wildcard_patterns()) {
                  b.wildcard_patterns.push_back(
                      ir::WildcardPatternIR{.value = wp->value(), .mask = wp->mask()});
                }
              }
              if (bfb->transitions() != nullptr) {
                SVPP_RETURN_IF_ERROR(
                    ctx.ChargeVec<std::vector<ir::TransStepIR>>(bfb->transitions()->size()));
                b.transitions.reserve(bfb->transitions()->size());
                for (const auto* tr : *bfb->transitions()) {
                  std::vector<ir::TransStepIR> steps;
                  if (tr->steps() != nullptr) {
                    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::TransStepIR>(tr->steps()->size()));
                    steps.reserve(tr->steps()->size());
                    for (const auto* stfb : *tr->steps()) {
                      ir::TransStepIR st;
                      if (stfb->values() != nullptr) {
                        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::BinRangeIR>(stfb->values()->size()));
                        st.values.reserve(stfb->values()->size());
                        for (const auto* v : *stfb->values()) {
                          SVPP_ASSIGN_OR_RETURN(auto br, UnpackBinRange(ctx, *v));
                          st.values.push_back(std::move(br));
                        }
                      }
                      SVPP_ASSIGN_OR_RETURN(
                          st.repeat,
                          (CheckedEnum<ir::TransRepeatKind, ir::TransRepeatKind::kNonConsecutive>(
                              stfb->repeat(), "invalid TransRepeatKind")));
                      st.min_rep = stfb->min_rep();
                      st.max_rep = stfb->max_rep();
                      steps.push_back(std::move(st));
                    }
                  }
                  b.transitions.push_back(std::move(steps));
                }
              }
              b.loc = UnpackLoc(bfb->loc());
              cp.bins.push_back(std::move(b));
            }
          }
          SVPP_ASSIGN_OR_RETURN(cp.options, UnpackCovOptions(ctx, cpfb->options()));
          SVPP_ASSIGN_OR_RETURN(cp.type_options, UnpackCovOptions(ctx, cpfb->type_options()));
          cp.loc = UnpackLoc(cpfb->loc());
          cg.spec.coverpoints.push_back(std::move(cp));
        }
      }
      if (cgfb->crosses() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::CrossIR>(cgfb->crosses()->size()));
        cg.spec.crosses.reserve(cgfb->crosses()->size());
        for (const auto* crfb : *cgfb->crosses()) {
          ir::CrossIR cr;
          SVPP_ASSIGN_OR_RETURN(cr.name, ctx.GetStr(crfb->name_str()));
          if (crfb->coverpoint_strs() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(crfb->coverpoint_strs()->size()));
            cr.coverpoints.reserve(crfb->coverpoint_strs()->size());
            for (uint32_t sid : *crfb->coverpoint_strs()) {
              SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(sid));
              cr.coverpoints.push_back(std::move(s));
            }
          }
          cr.has_iff = crfb->has_iff();
          if (crfb->bins() != nullptr) {
            SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::CrossBinSpecIR>(crfb->bins()->size()));
            cr.bins.reserve(crfb->bins()->size());
            for (const auto* cbfb : *crfb->bins()) {
              ir::CrossBinSpecIR cb;
              SVPP_ASSIGN_OR_RETURN(cb.name, ctx.GetStr(cbfb->name_str()));
              SVPP_ASSIGN_OR_RETURN(cb.kind,
                                    (CheckedEnum<ir::BinKind, ir::BinKind::kDefaultSequence>(
                                        cbfb->kind(), "invalid cross BinKind")));
              cb.has_iff = cbfb->has_iff();
              SVPP_ASSIGN_OR_RETURN(cb.select, HydrateCrossSelect(ctx, cbfb->select_id()));
              cb.loc = UnpackLoc(cbfb->loc());
              cr.bins.push_back(std::move(cb));
            }
          }
          SVPP_ASSIGN_OR_RETURN(cr.options, UnpackCovOptions(ctx, crfb->options()));
          SVPP_ASSIGN_OR_RETURN(cr.type_options, UnpackCovOptions(ctx, crfb->type_options()));
          cr.loc = UnpackLoc(crfb->loc());
          cg.spec.crosses.push_back(std::move(cr));
        }
      }
      cg.spec.loc = UnpackLoc(cgfb->spec_loc());
      if (cgfb->event_sensitivity() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::Sensitivity>(cgfb->event_sensitivity()->size()));
        cg.event_sensitivity.reserve(cgfb->event_sensitivity()->size());
        for (const auto* s : *cgfb->event_sensitivity()) {
          SVPP_ASSIGN_OR_RETURN(auto sens, HydrateSensitivity(ctx, *s));
          cg.event_sensitivity.push_back(std::move(sens));
        }
      }
      if (cgfb->sample_arg_slots() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::LocalSlotMeta>(cgfb->sample_arg_slots()->size()));
        cg.sample_arg_slots.reserve(cgfb->sample_arg_slots()->size());
        for (const auto* lm : *cgfb->sample_arg_slots()) {
          SVPP_ASSIGN_OR_RETURN(auto l, UnpackLocalSlotMeta(ctx, lm));
          cg.sample_arg_slots.push_back(std::move(l));
        }
      }
      if (cgfb->runtime_coverpoints() != nullptr) {
        SVPP_RETURN_IF_ERROR(
            ctx.ChargeVec<SimCoverpointRuntime>(cgfb->runtime_coverpoints()->size()));
        cg.runtime_coverpoints.reserve(cgfb->runtime_coverpoints()->size());
        for (const auto* rfb : *cgfb->runtime_coverpoints()) {
          SimCoverpointRuntime rcp;
          SVPP_ASSIGN_OR_RETURN(rcp.name, ctx.GetStr(rfb->name_str()));
          rcp.width = rfb->width();
          rcp.is_signed = rfb->is_signed();
          SVPP_ASSIGN_OR_RETURN(rcp.expr, HydrateExpr(ctx, rfb->expr_id()));
          SVPP_ASSIGN_OR_RETURN(rcp.iff_expr, HydrateExpr(ctx, rfb->iff_expr_id()));
          if (rfb->bin_iff_expr_ids() != nullptr) {
            SVPP_RETURN_IF_ERROR(
                ctx.ChargeVec<std::unique_ptr<IrExpr>>(rfb->bin_iff_expr_ids()->size()));
            rcp.bin_iff_exprs.reserve(rfb->bin_iff_expr_ids()->size());
            for (uint32_t eid : *rfb->bin_iff_expr_ids()) {
              SVPP_ASSIGN_OR_RETURN(auto bie, HydrateExpr(ctx, eid));
              rcp.bin_iff_exprs.push_back(std::move(bie));
            }
          }
          cg.runtime_coverpoints.push_back(std::move(rcp));
        }
      }
      if (cgfb->runtime_crosses() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimCrossRuntime>(cgfb->runtime_crosses()->size()));
        cg.runtime_crosses.reserve(cgfb->runtime_crosses()->size());
        for (const auto* rfb : *cgfb->runtime_crosses()) {
          SimCrossRuntime rcr;
          SVPP_ASSIGN_OR_RETURN(rcr.name, ctx.GetStr(rfb->name_str()));
          SVPP_ASSIGN_OR_RETURN(rcr.iff_expr, HydrateExpr(ctx, rfb->iff_expr_id()));
          if (rfb->bin_iff_expr_ids() != nullptr) {
            SVPP_RETURN_IF_ERROR(
                ctx.ChargeVec<std::unique_ptr<IrExpr>>(rfb->bin_iff_expr_ids()->size()));
            rcr.bin_iff_exprs.reserve(rfb->bin_iff_expr_ids()->size());
            for (uint32_t eid : *rfb->bin_iff_expr_ids()) {
              SVPP_ASSIGN_OR_RETURN(auto bie, HydrateExpr(ctx, eid));
              rcr.bin_iff_exprs.push_back(std::move(bie));
            }
          }
          cg.runtime_crosses.push_back(std::move(rcr));
        }
      }
      d.covergroups.push_back(std::move(cg));
    }
  }
  if (sec->covergroup_by_name() != nullptr) {
    SVPP_RETURN_IF_ERROR(
        ctx.ChargeBytes(static_cast<uint64_t>(sec->covergroup_by_name()->size()) * 64u));
    d.covergroup_by_name.reserve(sec->covergroup_by_name()->size());
    for (const auto* p : *sec->covergroup_by_name()) {
      SVPP_ASSIGN_OR_RETURN(auto k, ctx.GetStr(p->name_str()));
      d.covergroup_by_name.emplace(std::move(k), p->value());
    }
  }
  return OkStatus();
}

Status HydrateSvaSection(PackReaderCtx& ctx, SimDesign& d) {
  const auto* sec = ctx.sva;
  if (sec == nullptr || sec->assertions() == nullptr) {
    return OkStatus();
  }
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SimConcurrentAssert>(sec->assertions()->size()));
  d.assertions.reserve(sec->assertions()->size());
  for (const auto* afb : *sec->assertions()) {
    SimConcurrentAssert a;
    a.id = afb->id();
    SVPP_ASSIGN_OR_RETURN(a.label, ctx.GetStr(afb->label_str()));
    SVPP_ASSIGN_OR_RETURN(a.hier_scope_path, ctx.GetStr(afb->hier_scope_path_str()));
    a.scope = ScopeId(afb->scope());
    SVPP_ASSIGN_OR_RETURN(a.kind, (CheckedEnum<ir::AssertKind, ir::AssertKind::kExpect>(
                                      afb->kind(), "invalid AssertKind")));
    a.is_expect = afb->is_expect();
    a.clock_sig = SignalId(afb->clock_sig());
    SVPP_ASSIGN_OR_RETURN(a.clock_edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(
                                            afb->clock_edge(), "invalid SVA clock_edge")));
    if (afb->extra_clocks() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::SvaClockEvent>(afb->extra_clocks()->size()));
      a.extra_clocks.reserve(afb->extra_clocks()->size());
      for (const auto* ck : *afb->extra_clocks()) {
        SVPP_ASSIGN_OR_RETURN(
            auto edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(ck->edge(), "bad extra clock")));
        a.extra_clocks.push_back(ir::SvaClockEvent{.sig = SignalId(ck->sig()), .edge = edge});
      }
    }
    SVPP_ASSIGN_OR_RETURN(a.disable_iff, HydrateExpr(ctx, afb->disable_iff_expr()));
    if (afb->disable_signals() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SignalId>(afb->disable_signals()->size()));
      a.disable_signals.reserve(afb->disable_signals()->size());
      for (uint32_t raw : *afb->disable_signals()) {
        a.disable_signals.emplace_back(raw);
      }
    }
    if (afb->async_abort_signals() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SignalId>(afb->async_abort_signals()->size()));
      a.async_abort_signals.reserve(afb->async_abort_signals()->size());
      for (uint32_t raw : *afb->async_abort_signals()) {
        a.async_abort_signals.emplace_back(raw);
      }
    }
    SVPP_ASSIGN_OR_RETURN(a.implication,
                          (CheckedEnum<ir::SvaImplication, ir::SvaImplication::kNonOverlap>(
                              afb->implication(), "invalid SvaImplication")));
    if (afb->antecedent() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::SimSvaSeqStep>(afb->antecedent()->size()));
      a.antecedent.reserve(afb->antecedent()->size());
      for (const auto* st : *afb->antecedent()) {
        SVPP_ASSIGN_OR_RETURN(auto ex, HydrateExpr(ctx, st->expr_id()));
        a.antecedent.push_back(ir::SimSvaSeqStep{
            .min_delay = st->min_delay(), .max_delay = st->max_delay(), .expr = std::move(ex)});
      }
    }
    if (afb->consequent() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::SimSvaSeqStep>(afb->consequent()->size()));
      a.consequent.reserve(afb->consequent()->size());
      for (const auto* st : *afb->consequent()) {
        SVPP_ASSIGN_OR_RETURN(auto ex, HydrateExpr(ctx, st->expr_id()));
        a.consequent.push_back(ir::SimSvaSeqStep{
            .min_delay = st->min_delay(), .max_delay = st->max_delay(), .expr = std::move(ex)});
      }
    }
    SVPP_ASSIGN_OR_RETURN(a.root_prop, HydrateSvaPropNode(ctx, afb->root_prop_id()));
    SVPP_ASSIGN_OR_RETURN(a.event_sequence, HydrateSvaSeqNode(ctx, afb->event_seq_id()));
    if (afb->local_vars() != nullptr) {
      SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::LocalSlotMeta>(afb->local_vars()->size()));
      a.local_vars.reserve(afb->local_vars()->size());
      for (const auto* lm : *afb->local_vars()) {
        SVPP_ASSIGN_OR_RETURN(auto l, UnpackLocalSlotMeta(ctx, lm));
        a.local_vars.push_back(std::move(l));
      }
    }
    SVPP_ASSIGN_OR_RETURN(a.pass_stmt, HydrateStmt(ctx, afb->pass_stmt()));
    SVPP_ASSIGN_OR_RETURN(a.fail_stmt, HydrateStmt(ctx, afb->fail_stmt()));
    a.loc = UnpackLoc(afb->loc());
    d.assertions.push_back(std::move(a));
  }
  return OkStatus();
}

}  // namespace svpp::ir::ir_cache_detail
