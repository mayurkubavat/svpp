// =============================================================================
// svpp_sim/src/ir_cache_sva_cov_codec.cpp — Covergroup & Concurrent SVA Codec
// =============================================================================

/// @file ir_cache_sva_cov_codec.cpp
/// @brief Deterministic binary encoder/decoder for `SimCovergroup` (IEEE §19) and
///        `SimConcurrentAssert` (IEEE §16 SVA) in the SimDesign cache.

#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

namespace {

void WriteCovOptions(BinWriter& w, const ir::CoverageOptionsIR& o) {
  WriteOptBool(w, o.per_instance);
  WriteOptBool(w, o.merge_instances);
  WriteOptU32(w, o.weight);
  WriteOptU32(w, o.goal);
  WriteOptU32(w, o.at_least);
  WriteOptU32(w, o.auto_bin_max);
  WriteOptU32(w, o.cross_num_print_missing);
  WriteOptStr(w, o.comment);
  WriteOptStr(w, o.name);
}

ir::CoverageOptionsIR ReadCovOptions(BinReader& r) {
  ir::CoverageOptionsIR o;
  o.per_instance = ReadOptBool(r);
  o.merge_instances = ReadOptBool(r);
  o.weight = ReadOptU32(r);
  o.goal = ReadOptU32(r);
  o.at_least = ReadOptU32(r);
  o.auto_bin_max = ReadOptU32(r);
  o.cross_num_print_missing = ReadOptU32(r);
  o.comment = ReadOptStr(r);
  o.name = ReadOptStr(r);
  return o;
}

void WriteBinRange(BinWriter& w, const ir::BinRangeIR& br) {
  w.I64(br.low);
  w.I64(br.high);
  w.Bool(br.is_range);
  w.Bool(br.is_open_low);
  w.Bool(br.is_open_high);
  WriteOptLogic(w, br.low_logic);
  WriteOptLogic(w, br.high_logic);
}

ir::BinRangeIR ReadBinRange(BinReader& r) {
  ir::BinRangeIR br;
  br.low = r.I64();
  br.high = r.I64();
  br.is_range = r.Bool();
  br.is_open_low = r.Bool();
  br.is_open_high = r.Bool();
  br.low_logic = ReadOptLogic(r);
  br.high_logic = ReadOptLogic(r);
  return br;
}

Status WriteCrossSelectExpr(BinWriter& w, const ir::CrossSelectExpr* expr) {
  static_assert(std::variant_size_v<decltype(ir::CrossSelectExpr::node)> == 3u,
                "Update IR cache covergroup codec when CrossSelectExpr changes");
  w.Bool(expr != nullptr);
  if (expr == nullptr) {
    return OkStatus();
  }
  WriteDepthGuard dg(w);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "CrossSelectExpr recursion limit exceeded in IR cache"));
  }
  return std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CrossBinsofExpr>) {
          w.U8(1u);
          w.Str(n.coverpoint);
          w.Str(n.bin_name);
          w.Bool(n.has_intersect);
          w.U32(static_cast<uint32_t>(n.intersect_ranges.size()));
          for (const auto& rg : n.intersect_ranges) {
            WriteBinRange(w, rg);
          }
        } else if constexpr (std::is_same_v<T, ir::CrossSelectNot>) {
          w.U8(2u);
          SVPP_RETURN_IF_ERROR(WriteCrossSelectExpr(w, n.operand.get()));
        } else if constexpr (std::is_same_v<T, ir::CrossSelectBinOp>) {
          w.U8(3u);
          w.U8(static_cast<uint8_t>(n.op));
          SVPP_RETURN_IF_ERROR(WriteCrossSelectExpr(w, n.lhs.get()));
          SVPP_RETURN_IF_ERROR(WriteCrossSelectExpr(w, n.rhs.get()));
        }
        return OkStatus();
      },
      expr->node);
}

Result<ir::CrossSelectExprPtr> ReadCrossSelectExpr(BinReader& r) {
  if (!r.Bool()) {
    return ir::CrossSelectExprPtr{};
  }
  ReadDepthGuard dg(r);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "CrossSelectExpr recursion limit exceeded in IR cache"));
  }
  auto e = std::make_shared<ir::CrossSelectExpr>();
  const uint8_t tag = r.U8();
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated CrossSelectExpr in IR cache"));
  }
  switch (tag) {
    case 1u: {
      ir::CrossBinsofExpr b;
      b.coverpoint = r.Str();
      b.bin_name = r.Str();
      b.has_intersect = r.Bool();
      SVPP_ASSIGN_OR_RETURN(const uint32_t nr,
                            ReadCount(r, kMaxCacheElements, "invalid CrossBinsof ranges"));
      b.intersect_ranges.reserve(nr);
      for (uint32_t i = 0; i < nr && r.ok; ++i) {
        b.intersect_ranges.push_back(ReadBinRange(r));
      }
      e->node = std::move(b);
      break;
    }
    case 2u: {
      ir::CrossSelectNot n;
      SVPP_ASSIGN_OR_RETURN(n.operand, ReadCrossSelectExpr(r));
      e->node = std::move(n);
      break;
    }
    case 3u: {
      ir::CrossSelectBinOp b;
      b.op = ReadEnum<ir::CrossSelectBinOp::Op, ir::CrossSelectBinOp::Op::kOr>(r);
      SVPP_ASSIGN_OR_RETURN(b.lhs, ReadCrossSelectExpr(r));
      SVPP_ASSIGN_OR_RETURN(b.rhs, ReadCrossSelectExpr(r));
      e->node = std::move(b);
      break;
    }
    default:
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "unknown CrossSelectExpr tag in IR cache"));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated CrossSelectExpr payload"));
  }
  return e;
}

void WriteSvaClock(BinWriter& w, const ir::SvaClockEvent& ck) {
  w.U32(ck.sig.raw);
  w.U8(static_cast<uint8_t>(ck.edge));
}

ir::SvaClockEvent ReadSvaClock(BinReader& r) noexcept {
  ir::SvaClockEvent ck;
  ck.sig = SignalId(r.U32());
  ck.edge = ReadEnum<ir::IrEdge, ir::IrEdge::kEdge>(r);
  return ck;
}

Status WriteSvaSeqStep(BinWriter& w, const ir::SimSvaSeqStep& st) {
  w.U32(st.min_delay);
  w.U32(st.max_delay);
  return WriteExpr(w, st.expr.get());
}

Result<ir::SimSvaSeqStep> ReadSvaSeqStep(BinReader& r) {
  ir::SimSvaSeqStep st;
  st.min_delay = r.U32();
  st.max_delay = r.U32();
  SVPP_ASSIGN_OR_RETURN(st.expr, ReadExpr(r));
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SimSvaSeqStep in IR cache"));
  }
  return st;
}

Status WriteSvaSeqNode(BinWriter& w, const ir::SvaSeqNode* n) {
  w.Bool(n != nullptr);
  if (n == nullptr) {
    return OkStatus();
  }
  WriteDepthGuard dg(w);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "SvaSeqNode recursion limit exceeded in IR cache"));
  }
  w.U8(static_cast<uint8_t>(n->kind));
  SVPP_RETURN_IF_ERROR(WriteExpr(w, n->expr.get()));
  SVPP_RETURN_IF_ERROR(WriteSvaSeqNode(w, n->lhs.get()));
  SVPP_RETURN_IF_ERROR(WriteSvaSeqNode(w, n->rhs.get()));
  w.U32(n->min_val);
  w.U32(n->max_val);
  w.U8(static_cast<uint8_t>(n->repeat_kind));
  WriteSvaClock(w, n->clock);
  w.U32(static_cast<uint32_t>(n->match_items.size()));
  for (const auto& mi : n->match_items) {
    w.U32(mi.local_slot);
    w.Bool(mi.compound_op.has_value());
    if (mi.compound_op.has_value()) {
      w.U8(static_cast<uint8_t>(*mi.compound_op));
    }
    SVPP_RETURN_IF_ERROR(WriteExpr(w, mi.rhs.get()));
    SVPP_RETURN_IF_ERROR(WriteStmt(w, mi.call_stmt.get()));
  }
  return OkStatus();
}

Result<ir::SvaSeqNodePtr> ReadSvaSeqNode(BinReader& r) {
  if (!r.Bool()) {
    return ir::SvaSeqNodePtr{};
  }
  ReadDepthGuard dg(r);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "SvaSeqNode recursion limit exceeded in IR cache"));
  }
  auto n = std::make_unique<ir::SvaSeqNode>();
  n->kind = ReadEnum<ir::SvaSeqNode::Kind, ir::SvaSeqNode::Kind::kClocked>(r);
  SVPP_ASSIGN_OR_RETURN(n->expr, ReadExpr(r));
  SVPP_ASSIGN_OR_RETURN(n->lhs, ReadSvaSeqNode(r));
  SVPP_ASSIGN_OR_RETURN(n->rhs, ReadSvaSeqNode(r));
  n->min_val = r.U32();
  n->max_val = r.U32();
  n->repeat_kind = ReadEnum<ir::IrSvaRepeatKind, ir::IrSvaRepeatKind::kNonConsecutive>(r);
  n->clock = ReadSvaClock(r);
  SVPP_ASSIGN_OR_RETURN(const uint32_t nm,
                        ReadCount(r, kMaxCacheElements, "invalid SvaSeqNode match_items"));
  n->match_items.reserve(nm);
  for (uint32_t i = 0; i < nm && r.ok; ++i) {
    ir::SvaLocalAssignIr mi;
    mi.local_slot = r.U32();
    if (r.Bool()) {
      mi.compound_op = ReadEnum<ir::IrBinaryOp, ir::IrBinaryOp::kIff>(r);
    }
    SVPP_ASSIGN_OR_RETURN(mi.rhs, ReadExpr(r));
    SVPP_ASSIGN_OR_RETURN(mi.call_stmt, ReadStmt(r));
    n->match_items.push_back(std::move(mi));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SvaSeqNode in IR cache"));
  }
  return n;
}

Status WriteSvaPropNode(BinWriter& w, const ir::SvaPropNode* n) {
  w.Bool(n != nullptr);
  if (n == nullptr) {
    return OkStatus();
  }
  WriteDepthGuard dg(w);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "SvaPropNode recursion limit exceeded in IR cache"));
  }
  w.U8(static_cast<uint8_t>(n->kind));
  w.Bool(n->is_strong);
  w.Bool(n->has_range);
  w.U32(n->range_min);
  w.U32(n->range_max);
  SVPP_RETURN_IF_ERROR(WriteSvaSeqNode(w, n->seq.get()));
  SVPP_RETURN_IF_ERROR(WriteExpr(w, n->cond.get()));
  SVPP_RETURN_IF_ERROR(WriteSvaPropNode(w, n->lhs.get()));
  SVPP_RETURN_IF_ERROR(WriteSvaPropNode(w, n->rhs.get()));
  WriteSvaClock(w, n->clock);
  return OkStatus();
}

Result<ir::SvaPropNodePtr> ReadSvaPropNode(BinReader& r) {
  if (!r.Bool()) {
    return ir::SvaPropNodePtr{};
  }
  ReadDepthGuard dg(r);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "SvaPropNode recursion limit exceeded in IR cache"));
  }
  auto n = std::make_unique<ir::SvaPropNode>();
  n->kind = ReadEnum<ir::SvaPropNode::Kind, ir::SvaPropNode::Kind::kClocked>(r);
  n->is_strong = r.Bool();
  n->has_range = r.Bool();
  n->range_min = r.U32();
  n->range_max = r.U32();
  SVPP_ASSIGN_OR_RETURN(n->seq, ReadSvaSeqNode(r));
  SVPP_ASSIGN_OR_RETURN(n->cond, ReadExpr(r));
  SVPP_ASSIGN_OR_RETURN(n->lhs, ReadSvaPropNode(r));
  SVPP_ASSIGN_OR_RETURN(n->rhs, ReadSvaPropNode(r));
  n->clock = ReadSvaClock(r);
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SvaPropNode in IR cache"));
  }
  return n;
}

}  // namespace

Status WriteCovergroup(BinWriter& w, const ir::SimCovergroup& cg) {
  w.U32(cg.id);
  w.Str(cg.name);
  w.U32(cg.owner_scope.raw);
  w.U32(cg.owner_class.raw);
  // CovergroupIR spec
  w.Str(cg.spec.name);
  WriteCovOptions(w, cg.spec.options);
  WriteCovOptions(w, cg.spec.type_options);
  w.U32(static_cast<uint32_t>(cg.spec.coverpoints.size()));
  for (const auto& cp : cg.spec.coverpoints) {
    w.Str(cp.name);
    w.U32(cp.width);
    w.Bool(cp.is_signed);
    w.Bool(cp.has_iff);
    w.U32(static_cast<uint32_t>(cp.bins.size()));
    for (const auto& b : cp.bins) {
      w.Str(b.name);
      w.U8(static_cast<uint8_t>(b.kind));
      w.Bool(b.is_wildcard);
      w.Bool(b.has_iff);
      w.U32(b.fixed_count);
      w.U32(static_cast<uint32_t>(b.ranges.size()));
      for (const auto& rg : b.ranges) {
        WriteBinRange(w, rg);
      }
      w.U32(static_cast<uint32_t>(b.wildcard_patterns.size()));
      for (const auto& wp : b.wildcard_patterns) {
        w.U64(wp.value);
        w.U64(wp.mask);
      }
      w.U32(static_cast<uint32_t>(b.transitions.size()));
      for (const auto& tr : b.transitions) {
        w.U32(static_cast<uint32_t>(tr.size()));
        for (const auto& st : tr) {
          w.U32(static_cast<uint32_t>(st.values.size()));
          for (const auto& v : st.values) {
            WriteBinRange(w, v);
          }
          w.U8(static_cast<uint8_t>(st.repeat));
          w.U32(st.min_rep);
          w.U32(st.max_rep);
        }
      }
      w.Loc(b.loc);
    }
    WriteCovOptions(w, cp.options);
    WriteCovOptions(w, cp.type_options);
    w.Loc(cp.loc);
  }
  w.U32(static_cast<uint32_t>(cg.spec.crosses.size()));
  for (const auto& cr : cg.spec.crosses) {
    w.Str(cr.name);
    w.U32(static_cast<uint32_t>(cr.coverpoints.size()));
    for (const auto& cpn : cr.coverpoints) {
      w.Str(cpn);
    }
    w.Bool(cr.has_iff);
    w.U32(static_cast<uint32_t>(cr.bins.size()));
    for (const auto& cb : cr.bins) {
      w.Str(cb.name);
      w.U8(static_cast<uint8_t>(cb.kind));
      w.Bool(cb.has_iff);
      SVPP_RETURN_IF_ERROR(WriteCrossSelectExpr(w, cb.select.get()));
      w.Loc(cb.loc);
    }
    WriteCovOptions(w, cr.options);
    WriteCovOptions(w, cr.type_options);
    w.Loc(cr.loc);
  }
  w.Loc(cg.spec.loc);
  // Runtime bindings
  w.U32(static_cast<uint32_t>(cg.event_sensitivity.size()));
  for (const auto& s : cg.event_sensitivity) {
    SVPP_RETURN_IF_ERROR(WriteSensitivity(w, s));
  }
  w.U32(static_cast<uint32_t>(cg.sample_arg_slots.size()));
  for (const auto& lm : cg.sample_arg_slots) {
    WriteLocalMeta(w, lm);
  }
  w.U32(static_cast<uint32_t>(cg.runtime_coverpoints.size()));
  for (const auto& rcp : cg.runtime_coverpoints) {
    w.Str(rcp.name);
    w.U32(rcp.width);
    w.Bool(rcp.is_signed);
    SVPP_RETURN_IF_ERROR(WriteExpr(w, rcp.expr.get()));
    SVPP_RETURN_IF_ERROR(WriteExpr(w, rcp.iff_expr.get()));
    w.U32(static_cast<uint32_t>(rcp.bin_iff_exprs.size()));
    for (const auto& bie : rcp.bin_iff_exprs) {
      SVPP_RETURN_IF_ERROR(WriteExpr(w, bie.get()));
    }
  }
  w.U32(static_cast<uint32_t>(cg.runtime_crosses.size()));
  for (const auto& rcr : cg.runtime_crosses) {
    w.Str(rcr.name);
    SVPP_RETURN_IF_ERROR(WriteExpr(w, rcr.iff_expr.get()));
    w.U32(static_cast<uint32_t>(rcr.bin_iff_exprs.size()));
    for (const auto& bie : rcr.bin_iff_exprs) {
      SVPP_RETURN_IF_ERROR(WriteExpr(w, bie.get()));
    }
  }
  return OkStatus();
}

Result<ir::SimCovergroup> ReadCovergroup(BinReader& r) {
  ir::SimCovergroup cg;
  cg.id = r.U32();
  cg.name = r.Str();
  cg.owner_scope = ScopeId(r.U32());
  cg.owner_class = ClassId(r.U32());
  cg.spec.name = r.Str();
  cg.spec.options = ReadCovOptions(r);
  cg.spec.type_options = ReadCovOptions(r);
  SVPP_ASSIGN_OR_RETURN(const uint32_t ncp,
                        ReadCount(r, kMaxCacheElements, "invalid coverpoints count"));
  cg.spec.coverpoints.reserve(ncp);
  for (uint32_t i = 0; i < ncp && r.ok; ++i) {
    ir::CoverpointIR cp;
    cp.name = r.Str();
    cp.width = r.U32();
    cp.is_signed = r.Bool();
    cp.has_iff = r.Bool();
    SVPP_ASSIGN_OR_RETURN(const uint32_t nb, ReadCount(r, kMaxCacheElements, "invalid bins count"));
    cp.bins.reserve(nb);
    for (uint32_t j = 0; j < nb && r.ok; ++j) {
      ir::BinSpecIR b;
      b.name = r.Str();
      b.kind = ReadEnum<ir::BinKind, ir::BinKind::kDefaultSequence>(r);
      b.is_wildcard = r.Bool();
      b.has_iff = r.Bool();
      b.fixed_count = r.U32();
      SVPP_ASSIGN_OR_RETURN(const uint32_t nr,
                            ReadCount(r, kMaxCacheElements, "invalid bin ranges count"));
      b.ranges.reserve(nr);
      for (uint32_t k = 0; k < nr && r.ok; ++k) {
        b.ranges.push_back(ReadBinRange(r));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nwp,
                            ReadCount(r, kMaxCacheElements, "invalid wildcard patterns count"));
      b.wildcard_patterns.reserve(nwp);
      for (uint32_t k = 0; k < nwp && r.ok; ++k) {
        ir::WildcardPatternIR wp;
        wp.value = r.U64();
        wp.mask = r.U64();
        b.wildcard_patterns.push_back(wp);
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t ntr,
                            ReadCount(r, kMaxCacheElements, "invalid transitions count"));
      b.transitions.reserve(ntr);
      for (uint32_t k = 0; k < ntr && r.ok; ++k) {
        SVPP_ASSIGN_OR_RETURN(const uint32_t nst,
                              ReadCount(r, kMaxCacheElements, "invalid transition steps count"));
        std::vector<ir::TransStepIR> steps;
        steps.reserve(nst);
        for (uint32_t m = 0; m < nst && r.ok; ++m) {
          ir::TransStepIR st;
          SVPP_ASSIGN_OR_RETURN(const uint32_t nv,
                                ReadCount(r, kMaxCacheElements, "invalid transition step values"));
          st.values.reserve(nv);
          for (uint32_t v = 0; v < nv && r.ok; ++v) {
            st.values.push_back(ReadBinRange(r));
          }
          st.repeat = ReadEnum<ir::TransRepeatKind, ir::TransRepeatKind::kNonConsecutive>(r);
          st.min_rep = r.U32();
          st.max_rep = r.U32();
          steps.push_back(std::move(st));
        }
        b.transitions.push_back(std::move(steps));
      }
      b.loc = r.Loc();
      cp.bins.push_back(std::move(b));
    }
    cp.options = ReadCovOptions(r);
    cp.type_options = ReadCovOptions(r);
    cp.loc = r.Loc();
    cg.spec.coverpoints.push_back(std::move(cp));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t ncr,
                        ReadCount(r, kMaxCacheElements, "invalid crosses count"));
  cg.spec.crosses.reserve(ncr);
  for (uint32_t i = 0; i < ncr && r.ok; ++i) {
    ir::CrossIR cr;
    cr.name = r.Str();
    SVPP_ASSIGN_OR_RETURN(const uint32_t ncpn,
                          ReadCount(r, kMaxCacheElements, "invalid cross coverpoints count"));
    cr.coverpoints.reserve(ncpn);
    for (uint32_t j = 0; j < ncpn && r.ok; ++j) {
      cr.coverpoints.push_back(r.Str());
    }
    cr.has_iff = r.Bool();
    SVPP_ASSIGN_OR_RETURN(const uint32_t ncb,
                          ReadCount(r, kMaxCacheElements, "invalid cross bins count"));
    cr.bins.reserve(ncb);
    for (uint32_t j = 0; j < ncb && r.ok; ++j) {
      ir::CrossBinSpecIR cb;
      cb.name = r.Str();
      cb.kind = ReadEnum<ir::BinKind, ir::BinKind::kDefaultSequence>(r);
      cb.has_iff = r.Bool();
      SVPP_ASSIGN_OR_RETURN(cb.select, ReadCrossSelectExpr(r));
      cb.loc = r.Loc();
      cr.bins.push_back(std::move(cb));
    }
    cr.options = ReadCovOptions(r);
    cr.type_options = ReadCovOptions(r);
    cr.loc = r.Loc();
    cg.spec.crosses.push_back(std::move(cr));
  }
  cg.spec.loc = r.Loc();
  SVPP_ASSIGN_OR_RETURN(const uint32_t nes,
                        ReadCount(r, kMaxCacheElements, "invalid covergroup event_sensitivity"));
  cg.event_sensitivity.reserve(nes);
  for (uint32_t i = 0; i < nes && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto s, ReadSensitivity(r));
    cg.event_sensitivity.push_back(std::move(s));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsa,
                        ReadCount(r, kMaxCacheElements, "invalid covergroup sample_arg_slots"));
  cg.sample_arg_slots.reserve(nsa);
  for (uint32_t i = 0; i < nsa && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto lm, ReadLocalMeta(r));
    cg.sample_arg_slots.push_back(std::move(lm));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nrcp,
                        ReadCount(r, kMaxCacheElements, "invalid runtime_coverpoints count"));
  cg.runtime_coverpoints.reserve(nrcp);
  for (uint32_t i = 0; i < nrcp && r.ok; ++i) {
    ir::SimCoverpointRuntime rcp;
    rcp.name = r.Str();
    rcp.width = r.U32();
    rcp.is_signed = r.Bool();
    SVPP_ASSIGN_OR_RETURN(rcp.expr, ReadExpr(r));
    SVPP_ASSIGN_OR_RETURN(rcp.iff_expr, ReadExpr(r));
    SVPP_ASSIGN_OR_RETURN(const uint32_t nbi,
                          ReadCount(r, kMaxCacheElements, "invalid coverpoint bin_iff_exprs"));
    rcp.bin_iff_exprs.reserve(nbi);
    for (uint32_t j = 0; j < nbi && r.ok; ++j) {
      SVPP_ASSIGN_OR_RETURN(auto bie, ReadExpr(r));
      rcp.bin_iff_exprs.push_back(std::move(bie));
    }
    cg.runtime_coverpoints.push_back(std::move(rcp));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nrcr,
                        ReadCount(r, kMaxCacheElements, "invalid runtime_crosses count"));
  cg.runtime_crosses.reserve(nrcr);
  for (uint32_t i = 0; i < nrcr && r.ok; ++i) {
    ir::SimCrossRuntime rcr;
    rcr.name = r.Str();
    SVPP_ASSIGN_OR_RETURN(rcr.iff_expr, ReadExpr(r));
    SVPP_ASSIGN_OR_RETURN(const uint32_t nbi,
                          ReadCount(r, kMaxCacheElements, "invalid cross bin_iff_exprs"));
    rcr.bin_iff_exprs.reserve(nbi);
    for (uint32_t j = 0; j < nbi && r.ok; ++j) {
      SVPP_ASSIGN_OR_RETURN(auto bie, ReadExpr(r));
      rcr.bin_iff_exprs.push_back(std::move(bie));
    }
    cg.runtime_crosses.push_back(std::move(rcr));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated SimCovergroup in IR cache"));
  }
  return cg;
}

Status WriteConcurrentAssert(BinWriter& w, const ir::SimConcurrentAssert& a) {
  w.U32(a.id);
  w.Str(a.label);
  w.Str(a.hier_scope_path);
  w.U32(a.scope.raw);
  w.U8(static_cast<uint8_t>(a.kind));
  w.Bool(a.is_expect);
  w.U32(a.clock_sig.raw);
  w.U8(static_cast<uint8_t>(a.clock_edge));
  w.U32(static_cast<uint32_t>(a.extra_clocks.size()));
  for (const auto& ck : a.extra_clocks) {
    WriteSvaClock(w, ck);
  }
  SVPP_RETURN_IF_ERROR(WriteExpr(w, a.disable_iff.get()));
  w.U32(static_cast<uint32_t>(a.disable_signals.size()));
  for (SignalId sid : a.disable_signals) {
    w.U32(sid.raw);
  }
  w.U32(static_cast<uint32_t>(a.async_abort_signals.size()));
  for (SignalId sid : a.async_abort_signals) {
    w.U32(sid.raw);
  }
  w.U8(static_cast<uint8_t>(a.implication));
  w.U32(static_cast<uint32_t>(a.antecedent.size()));
  for (const auto& st : a.antecedent) {
    SVPP_RETURN_IF_ERROR(WriteSvaSeqStep(w, st));
  }
  w.U32(static_cast<uint32_t>(a.consequent.size()));
  for (const auto& st : a.consequent) {
    SVPP_RETURN_IF_ERROR(WriteSvaSeqStep(w, st));
  }
  SVPP_RETURN_IF_ERROR(WriteSvaPropNode(w, a.root_prop.get()));
  SVPP_RETURN_IF_ERROR(WriteSvaSeqNode(w, a.event_sequence.get()));
  w.U32(static_cast<uint32_t>(a.local_vars.size()));
  for (const auto& lm : a.local_vars) {
    WriteLocalMeta(w, lm);
  }
  SVPP_RETURN_IF_ERROR(WriteStmt(w, a.pass_stmt.get()));
  SVPP_RETURN_IF_ERROR(WriteStmt(w, a.fail_stmt.get()));
  w.Loc(a.loc);
  return OkStatus();
}

Result<ir::SimConcurrentAssert> ReadConcurrentAssert(BinReader& r) {
  ir::SimConcurrentAssert a;
  a.id = r.U32();
  a.label = r.Str();
  a.hier_scope_path = r.Str();
  a.scope = ScopeId(r.U32());
  a.kind = ReadEnum<ir::AssertKind, ir::AssertKind::kExpect>(r);
  a.is_expect = r.Bool();
  a.clock_sig = SignalId(r.U32());
  a.clock_edge = ReadEnum<ir::IrEdge, ir::IrEdge::kEdge>(r);
  SVPP_ASSIGN_OR_RETURN(const uint32_t nec,
                        ReadCount(r, kMaxCacheElements, "invalid SVA extra_clocks count"));
  a.extra_clocks.reserve(nec);
  for (uint32_t i = 0; i < nec && r.ok; ++i) {
    a.extra_clocks.push_back(ReadSvaClock(r));
  }
  SVPP_ASSIGN_OR_RETURN(a.disable_iff, ReadExpr(r));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nds,
                        ReadCount(r, kMaxCacheElements, "invalid SVA disable_signals count"));
  a.disable_signals.reserve(nds);
  for (uint32_t i = 0; i < nds && r.ok; ++i) {
    a.disable_signals.emplace_back(r.U32());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t naa,
                        ReadCount(r, kMaxCacheElements, "invalid SVA async_abort_signals count"));
  a.async_abort_signals.reserve(naa);
  for (uint32_t i = 0; i < naa && r.ok; ++i) {
    a.async_abort_signals.emplace_back(r.U32());
  }
  a.implication = ReadEnum<ir::SvaImplication, ir::SvaImplication::kNonOverlap>(r);
  SVPP_ASSIGN_OR_RETURN(const uint32_t nant,
                        ReadCount(r, kMaxCacheElements, "invalid SVA antecedent count"));
  a.antecedent.reserve(nant);
  for (uint32_t i = 0; i < nant && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto st, ReadSvaSeqStep(r));
    a.antecedent.push_back(std::move(st));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t ncon,
                        ReadCount(r, kMaxCacheElements, "invalid SVA consequent count"));
  a.consequent.reserve(ncon);
  for (uint32_t i = 0; i < ncon && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto st, ReadSvaSeqStep(r));
    a.consequent.push_back(std::move(st));
  }
  SVPP_ASSIGN_OR_RETURN(a.root_prop, ReadSvaPropNode(r));
  SVPP_ASSIGN_OR_RETURN(a.event_sequence, ReadSvaSeqNode(r));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nlv,
                        ReadCount(r, kMaxCacheElements, "invalid SVA local_vars count"));
  a.local_vars.reserve(nlv);
  for (uint32_t i = 0; i < nlv && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto lm, ReadLocalMeta(r));
    a.local_vars.push_back(std::move(lm));
  }
  SVPP_ASSIGN_OR_RETURN(a.pass_stmt, ReadStmt(r));
  SVPP_ASSIGN_OR_RETURN(a.fail_stmt, ReadStmt(r));
  a.loc = r.Loc();
  if (!r.ok) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "truncated SimConcurrentAssert in IR cache"));
  }
  return a;
}

}  // namespace svpp::sim::ir_cache_detail
