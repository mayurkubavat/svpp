// =============================================================================
// svpp_ir/src/ir_pack_reader_stmt.cpp — Flat Stmt, Sensitivity & Gate Hydrator
// =============================================================================

/// @file ir_pack_reader_stmt.cpp
/// @brief Cycle-checked, depth-bounded FlatBuffers SoA arena hydrator for
///        `Sensitivity`, `DynamicSensitivity`, `GateEvalSpec`, and all 41
///        `IrStmtVariant` alternatives.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

struct StmtVisitResetGuard {
  uint8_t& slot;
  explicit StmtVisitResetGuard(uint8_t& s) noexcept : slot(s) { slot = 1u; }
  ~StmtVisitResetGuard() { slot = 0u; }
  StmtVisitResetGuard(const StmtVisitResetGuard&) = delete;
  StmtVisitResetGuard& operator=(const StmtVisitResetGuard&) = delete;
};

template <typename Vec>
Result<const typename Vec::return_type> CheckedGet(const Vec* vec, uint32_t idx, const char* msg) {
  if (vec == nullptr || idx >= vec->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, msg));
  }
  return vec->Get(idx);
}

Result<std::vector<ir::IrStmtPtr>> HydrateStmtVec(PackReaderCtx& ctx,
                                                  const flatbuffers::Vector<uint32_t>* vec) {
  std::vector<ir::IrStmtPtr> out;
  if (vec == nullptr) {
    return out;
  }
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::IrStmtPtr>(vec->size()));
  out.reserve(vec->size());
  for (uint32_t sid : *vec) {
    SVPP_ASSIGN_OR_RETURN(auto s, HydrateStmt(ctx, sid));
    out.push_back(std::move(s));
  }
  return out;
}

Result<std::vector<ir::IrExprPtr>> HydrateExprVec(PackReaderCtx& ctx,
                                                  const flatbuffers::Vector<uint32_t>* vec) {
  std::vector<ir::IrExprPtr> out;
  if (vec == nullptr) {
    return out;
  }
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::IrExprPtr>(vec->size()));
  out.reserve(vec->size());
  for (uint32_t eid : *vec) {
    SVPP_ASSIGN_OR_RETURN(auto e, HydrateExpr(ctx, eid));
    out.push_back(std::move(e));
  }
  return out;
}

Result<std::vector<std::optional<ir::IrLvalue>>> HydrateOptLvalVec(
    PackReaderCtx& ctx, const flatbuffers::Vector<uint32_t>* vec) {
  std::vector<std::optional<ir::IrLvalue>> out;
  if (vec == nullptr) {
    return out;
  }
  SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::optional<ir::IrLvalue>>(vec->size()));
  out.reserve(vec->size());
  for (uint32_t lid : *vec) {
    if (lid == kNoId) {
      out.emplace_back(std::nullopt);
    } else {
      SVPP_ASSIGN_OR_RETURN(auto lv, HydrateLvalue(ctx, lid));
      out.emplace_back(std::move(lv));
    }
  }
  return out;
}

}  // namespace

Result<ir::Sensitivity> HydrateSensitivity(PackReaderCtx& ctx, const ir_pack::SensitivityFb& fb) {
  ir::Sensitivity s;
  s.signal = SignalId(fb.signal());
  SVPP_ASSIGN_OR_RETURN(
      s.edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(fb.edge(), "invalid Sensitivity edge")));
  s.clocking_block_id.raw = fb.clocking_block_id();
  SVPP_ASSIGN_OR_RETURN(s.iff_expr, ctx.ReadSharedIffExpr(fb.iff_expr_id()));
  return s;
}

Result<ir::GateEvalSpec> HydrateGateEvalSpec(PackReaderCtx& ctx,
                                             const ir_pack::GateEvalSpecFb* fb) {
  if (fb == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "null GateEvalSpecFb in IR pack"));
  }
  ir::GateEvalSpec gs;
  SVPP_ASSIGN_OR_RETURN(gs.kind, (CheckedEnum<ir::SimGateKind, ir::SimGateKind::kNotif1>(
                                     fb->kind(), "invalid SimGateKind")));
  gs.width = fb->width();
  SVPP_ASSIGN_OR_RETURN(gs.data_expr, HydrateExpr(ctx, fb->data_expr()));
  SVPP_ASSIGN_OR_RETURN(gs.ctrl_expr, HydrateExpr(ctx, fb->ctrl_expr()));
  SVPP_ASSIGN_OR_RETURN(gs.extra_inputs, HydrateExprVec(ctx, fb->extra_inputs()));
  if (fb->has_net_target() && fb->net_target() != nullptr) {
    const auto* nt = fb->net_target();
    gs.net_target = ir::NetDriverTarget{.net = NetId(nt->net()),
                                        .driver = DriverId(nt->driver()),
                                        .slice_lsb = nt->slice_lsb(),
                                        .width = nt->width()};
  }
  if (fb->direct_target_lval() != kNoId) {
    SVPP_ASSIGN_OR_RETURN(gs.direct_target, HydrateLvalue(ctx, fb->direct_target_lval()));
  }
  return gs;
}

Result<ir::IrStmtPtr> HydrateStmt(PackReaderCtx& ctx, uint32_t stmt_id) {
  if (stmt_id == kNoId) {
    return ir::IrStmtPtr{};
  }
  if (ctx.stmt_arena == nullptr || ctx.stmt_arena->stmts() == nullptr ||
      stmt_id >= ctx.stmt_arena->stmts()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IrStmt ID out of bounds in IR pack"));
  }
  if (ctx.stmt_visiting[stmt_id] != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in IrStmt arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IrStmt recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  StmtVisitResetGuard vg(ctx.stmt_visiting[stmt_id]);

  const auto* a = ctx.stmt_arena;
  const auto* hdr = a->stmts()->Get(stmt_id);
  auto st = std::make_unique<ir::IrStmt>();
  st->loc = UnpackLoc(hdr->loc());

  const uint32_t pidx = hdr->payload_idx();
  switch (hdr->kind()) {
    case 1u:
      st->node = ir::NopStmt{};
      return st;
    case 2u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->blocks(), pidx, "bad BlockIrStmt"));
      ir::BlockIrStmt b;
      SVPP_ASSIGN_OR_RETURN(b.label, ctx.GetStr(fb->label_str()));
      SVPP_ASSIGN_OR_RETURN(b.stmts, HydrateStmtVec(ctx, fb->stmts()));
      if (fb->auto_local_slots() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(fb->auto_local_slots()->size()));
        b.auto_local_slots.assign(fb->auto_local_slots()->begin(), fb->auto_local_slots()->end());
      }
      st->node = std::move(b);
      return st;
    }
    case 3u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->assigns(), pidx, "bad AssignIrStmt"));
      ir::AssignIrStmt as;
      as.non_blocking = (fb->flags() & 1u) != 0u;
      as.is_deposit = (fb->flags() & 2u) != 0u;
      SVPP_ASSIGN_OR_RETURN(as.lhs, HydrateLvalue(ctx, fb->lhs_lval()));
      SVPP_ASSIGN_OR_RETURN(as.rhs, HydrateExpr(ctx, fb->rhs_expr()));
      if (fb->intra_id() != kNoId) {
        SVPP_ASSIGN_OR_RETURN(const auto* in_fb, CheckedGet(a->assign_intras(), fb->intra_id(),
                                                            "bad AssignIntraDelay"));
        auto& intra = as.EnsureIntra();
        SVPP_ASSIGN_OR_RETURN(intra.delay, HydrateExpr(ctx, in_fb->delay_expr()));
        SVPP_ASSIGN_OR_RETURN(intra.cycle_delay, HydrateExpr(ctx, in_fb->cycle_delay_expr()));
        intra.cycle_clk = SignalId(in_fb->cycle_clk());
        SVPP_ASSIGN_OR_RETURN(intra.cycle_edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(
                                                    in_fb->cycle_edge(), "bad cycle_edge")));
      }
      st->node = std::move(as);
      return st;
    }
    case 4u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->force_releases(), pidx, "bad ForceReleaseIrStmt"));
      ir::ForceReleaseIrStmt f;
      SVPP_ASSIGN_OR_RETURN(
          f.kind,
          (CheckedEnum<ir::ForceReleaseIrStmt::Kind, ir::ForceReleaseIrStmt::Kind::kDeassign>(
              fb->kind(), "invalid ForceRelease kind")));
      f.signal = SignalId(fb->signal());
      SVPP_ASSIGN_OR_RETURN(f.slice, HydrateBitSlice(ctx, fb->slice_id()));
      SVPP_ASSIGN_OR_RETURN(f.rhs, HydrateExpr(ctx, fb->rhs_expr()));
      if (fb->rhs_reads() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<SignalId>(fb->rhs_reads()->size()));
        f.rhs_reads.reserve(fb->rhs_reads()->size());
        for (uint32_t raw : *fb->rhs_reads()) {
          f.rhs_reads.emplace_back(raw);
        }
      }
      st->node = std::move(f);
      return st;
    }
    case 5u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->ifs(), pidx, "bad IfIrStmt"));
      ir::IfIrStmt ifs;
      SVPP_ASSIGN_OR_RETURN(ifs.qualifier,
                            (CheckedEnum<ir::IrBranchQualifier, ir::IrBranchQualifier::kPriority>(
                                fb->qualifier(), "invalid IfIrStmt qualifier")));
      SVPP_ASSIGN_OR_RETURN(ifs.cond, HydrateExpr(ctx, fb->cond_expr()));
      SVPP_ASSIGN_OR_RETURN(ifs.cond_text, ctx.GetStr(fb->cond_text_str()));
      SVPP_ASSIGN_OR_RETURN(ifs.then_branch, HydrateStmt(ctx, fb->then_stmt()));
      SVPP_ASSIGN_OR_RETURN(ifs.else_branch, HydrateStmt(ctx, fb->else_stmt()));
      st->node = std::move(ifs);
      return st;
    }
    case 6u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->cases(), pidx, "bad CaseIrStmt"));
      ir::CaseIrStmt cs;
      SVPP_ASSIGN_OR_RETURN(cs.kind, (CheckedEnum<ir::IrCaseKind, ir::IrCaseKind::kCaseInside>(
                                         fb->kind(), "bad CaseKind")));
      SVPP_ASSIGN_OR_RETURN(cs.qualifier,
                            (CheckedEnum<ir::IrBranchQualifier, ir::IrBranchQualifier::kPriority>(
                                fb->qualifier(), "invalid CaseIrStmt qualifier")));
      SVPP_ASSIGN_OR_RETURN(cs.selector, HydrateExpr(ctx, fb->selector_expr()));
      SVPP_ASSIGN_OR_RETURN(cs.selector_text, ctx.GetStr(fb->selector_text_str()));
      if (fb->items() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::CaseIrItem>(fb->items()->size()));
        cs.items.reserve(fb->items()->size());
        for (const auto* it : *fb->items()) {
          ir::CaseIrItem item;
          item.is_default = it->is_default();
          SVPP_ASSIGN_OR_RETURN(item.patterns, HydrateExprVec(ctx, it->patterns()));
          SVPP_ASSIGN_OR_RETURN(item.body, HydrateStmt(ctx, it->body_stmt()));
          cs.items.push_back(std::move(item));
        }
      }
      st->node = std::move(cs);
      return st;
    }
    case 7u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->fors(), pidx, "bad ForIrStmt"));
      ir::ForIrStmt fs;
      SVPP_ASSIGN_OR_RETURN(fs.init, HydrateStmtVec(ctx, fb->init_stmts()));
      SVPP_ASSIGN_OR_RETURN(fs.cond, HydrateExpr(ctx, fb->cond_expr()));
      SVPP_ASSIGN_OR_RETURN(fs.step, HydrateStmtVec(ctx, fb->step_stmts()));
      SVPP_ASSIGN_OR_RETURN(fs.body, HydrateStmt(ctx, fb->body_stmt()));
      st->node = std::move(fs);
      return st;
    }
    case 8u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->whiles(), pidx, "bad WhileIrStmt"));
      ir::WhileIrStmt ws;
      ws.is_do_while = fb->is_do_while() != 0u;
      SVPP_ASSIGN_OR_RETURN(ws.cond, HydrateExpr(ctx, fb->cond_expr()));
      SVPP_ASSIGN_OR_RETURN(ws.body, HydrateStmt(ctx, fb->body_stmt()));
      st->node = std::move(ws);
      return st;
    }
    case 9u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->repeats(), pidx, "bad RepeatIrStmt"));
      ir::RepeatIrStmt rs;
      SVPP_ASSIGN_OR_RETURN(rs.count, HydrateExpr(ctx, fb->count_expr()));
      SVPP_ASSIGN_OR_RETURN(rs.body, HydrateStmt(ctx, fb->body_stmt()));
      st->node = std::move(rs);
      return st;
    }
    case 10u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->forevers(), pidx, "bad ForeverIrStmt"));
      ir::ForeverIrStmt fs;
      SVPP_ASSIGN_OR_RETURN(fs.body, HydrateStmt(ctx, fb->body_stmt()));
      st->node = std::move(fs);
      return st;
    }
    case 11u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->delays(), pidx, "bad DelayIrStmt"));
      ir::DelayIrStmt ds;
      SVPP_ASSIGN_OR_RETURN(ds.delay, HydrateExpr(ctx, fb->delay_expr()));
      SVPP_ASSIGN_OR_RETURN(ds.body, HydrateStmt(ctx, fb->body_stmt()));
      ds.is_step = fb->is_step() != 0u;
      st->node = std::move(ds);
      return st;
    }
    case 12u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->event_waits(), pidx, "bad EventWaitIrStmt"));
      ir::EventWaitIrStmt ew;
      if (fb->events() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::Sensitivity>(fb->events()->size()));
        ew.events.reserve(fb->events()->size());
        for (const auto* ev : *fb->events()) {
          SVPP_ASSIGN_OR_RETURN(auto s, HydrateSensitivity(ctx, *ev));
          ew.events.push_back(std::move(s));
        }
      }
      if (fb->array_events() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ArrayId>(fb->array_events()->size()));
        ew.array_events.reserve(fb->array_events()->size());
        for (uint32_t raw : *fb->array_events()) {
          ew.array_events.emplace_back(raw);
        }
      }
      if (fb->dynamic_events() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::DynamicSensitivity>(fb->dynamic_events()->size()));
        ew.dynamic_events.reserve(fb->dynamic_events()->size());
        for (const auto* de_fb : *fb->dynamic_events()) {
          ir::DynamicSensitivity de;
          SVPP_ASSIGN_OR_RETURN(de.target_expr, HydrateExpr(ctx, de_fb->target_expr_id()));
          SVPP_ASSIGN_OR_RETURN(
              de.edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(de_fb->edge(), "bad dyn edge")));
          SVPP_ASSIGN_OR_RETURN(de.clocking_name, ctx.GetStr(de_fb->clocking_name_str()));
          SVPP_ASSIGN_OR_RETURN(de.iff_expr, ctx.ReadSharedIffExpr(de_fb->iff_expr_id()));
          ew.dynamic_events.push_back(std::move(de));
        }
      }
      if (fb->has_sequence_monitor()) {
        ew.sequence_monitor = fb->sequence_monitor();
      }
      SVPP_ASSIGN_OR_RETURN(ew.body, HydrateStmt(ctx, fb->body_stmt()));
      st->node = std::move(ew);
      return st;
    }
    case 13u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->task_calls(), pidx, "bad TaskCall"));
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = fb->subprogram_id();
      tc.preserve_this = fb->preserve_this();
      SVPP_ASSIGN_OR_RETURN(tc.args, HydrateExprVec(ctx, fb->args()));
      SVPP_ASSIGN_OR_RETURN(tc.arg_lvals, HydrateOptLvalVec(ctx, fb->arg_lvals()));
      st->node = std::move(tc);
      return st;
    }
    case 14u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->returns(), pidx, "bad ReturnIrStmt"));
      ir::ReturnIrStmt ret;
      SVPP_ASSIGN_OR_RETURN(ret.value, HydrateExpr(ctx, fb->value_expr()));
      st->node = std::move(ret);
      return st;
    }
    case 15u:
      st->node = ir::BreakIrStmt{};
      return st;
    case 16u:
      st->node = ir::ContinueIrStmt{};
      return st;
    case 17u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->displays(), pidx, "bad DisplayIrStmt"));
      ir::DisplayIrStmt d;
      SVPP_ASSIGN_OR_RETURN(d.kind, (CheckedEnum<ir::DisplayKind, ir::DisplayKind::kFatal>(
                                        fb->kind(), "bad DisplayKind")));
      SVPP_ASSIGN_OR_RETURN(d.args, HydrateExprVec(ctx, fb->args()));
      st->node = std::move(d);
      return st;
    }
    case 18u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->finishes(), pidx, "bad FinishIrStmt"));
      ir::FinishIrStmt fn;
      fn.is_stop = (fb->flags() & 1u) != 0u;
      fn.is_exit = (fb->flags() & 2u) != 0u;
      SVPP_ASSIGN_OR_RETURN(fn.diag_level, HydrateExpr(ctx, fb->diag_level_expr()));
      st->node = std::move(fn);
      return st;
    }
    case 19u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->asserts(), pidx, "bad AssertIrStmt"));
      ir::AssertIrStmt as;
      SVPP_ASSIGN_OR_RETURN(as.kind, (CheckedEnum<ir::AssertKind, ir::AssertKind::kExpect>(
                                         fb->kind(), "bad AssertKind")));
      SVPP_ASSIGN_OR_RETURN(as.defer_kind,
                            (CheckedEnum<ir::AssertDeferKind, ir::AssertDeferKind::kFinal>(
                                fb->defer_kind(), "bad AssertDeferKind")));
      as.scope = ScopeId(fb->scope());
      SVPP_ASSIGN_OR_RETURN(as.label, ctx.GetStr(fb->label_str()));
      SVPP_ASSIGN_OR_RETURN(as.cond_text, ctx.GetStr(fb->cond_text_str()));
      SVPP_ASSIGN_OR_RETURN(as.cond, HydrateExpr(ctx, fb->cond_expr()));
      SVPP_ASSIGN_OR_RETURN(as.pass_stmt, HydrateStmt(ctx, fb->pass_stmt()));
      SVPP_ASSIGN_OR_RETURN(as.fail_stmt, HydrateStmt(ctx, fb->fail_stmt()));
      st->node = std::make_unique<ir::AssertIrStmt>(std::move(as));
      return st;
    }
    case 20u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->forks(), pidx, "bad ForkIrStmt"));
      ir::ForkIrStmt fk;
      SVPP_ASSIGN_OR_RETURN(fk.join_kind,
                            (CheckedEnum<ir::IrForkJoinKind, ir::IrForkJoinKind::kJoinNone>(
                                fb->join_kind(), "bad ForkJoinKind")));
      SVPP_ASSIGN_OR_RETURN(fk.branches, HydrateStmtVec(ctx, fb->branches()));
      st->node = std::move(fk);
      return st;
    }
    case 21u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->wait_conds(), pidx, "bad WaitCond"));
      ir::WaitCondIrStmt wc;
      SVPP_ASSIGN_OR_RETURN(wc.cond, HydrateExpr(ctx, fb->cond_expr()));
      SVPP_ASSIGN_OR_RETURN(wc.body, HydrateStmt(ctx, fb->body_stmt()));
      st->node = std::move(wc);
      return st;
    }
    case 22u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->read_mems(), pidx, "bad ReadMemIrStmt"));
      ir::ReadMemIrStmt rm;
      rm.is_hex = (fb->flags() & 1u) != 0u;
      rm.is_write = (fb->flags() & 2u) != 0u;
      SVPP_ASSIGN_OR_RETURN(rm.filename_expr, HydrateExpr(ctx, fb->filename_expr()));
      rm.array = ArrayId(fb->array());
      SVPP_ASSIGN_OR_RETURN(rm.start_expr, HydrateExpr(ctx, fb->start_expr()));
      SVPP_ASSIGN_OR_RETURN(rm.finish_expr, HydrateExpr(ctx, fb->finish_expr()));
      st->node = std::move(rm);
      return st;
    }
    case 23u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->assert_controls(), pidx, "bad AssertControlIrStmt"));
      ir::AssertControlIrStmt ac;
      SVPP_ASSIGN_OR_RETURN(ac.control_type, HydrateExpr(ctx, fb->control_type()));
      SVPP_ASSIGN_OR_RETURN(ac.assertion_type, HydrateExpr(ctx, fb->assertion_type()));
      SVPP_ASSIGN_OR_RETURN(ac.directive_type, HydrateExpr(ctx, fb->directive_type()));
      SVPP_ASSIGN_OR_RETURN(ac.levels, HydrateExpr(ctx, fb->levels()));
      if (fb->target_paths() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(fb->target_paths()->size()));
        ac.target_paths.reserve(fb->target_paths()->size());
        for (uint32_t sid : *fb->target_paths()) {
          SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(sid));
          ac.target_paths.push_back(std::move(s));
        }
      }
      st->node = std::move(ac);
      return st;
    }
    case 24u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->expects(), pidx, "bad ExpectIrStmt"));
      ir::ExpectIrStmt ex;
      ex.assertion_id = fb->assertion_id();
      ex.scope = ScopeId(fb->scope());
      SVPP_ASSIGN_OR_RETURN(ex.label, ctx.GetStr(fb->label_str()));
      SVPP_ASSIGN_OR_RETURN(ex.pass_stmt, HydrateStmt(ctx, fb->pass_stmt()));
      SVPP_ASSIGN_OR_RETURN(ex.fail_stmt, HydrateStmt(ctx, fb->fail_stmt()));
      st->node = std::move(ex);
      return st;
    }
    case 25u:
      st->node = ir::WaitForkIrStmt{};
      return st;
    case 26u:
      st->node = ir::DisableForkIrStmt{};
      return st;
    case 27u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->disable_blocks(), pidx, "bad DisableBlockIrStmt"));
      SVPP_ASSIGN_OR_RETURN(auto tb, ctx.GetStr(fb->target_block_str()));
      st->node = ir::DisableBlockIrStmt{.target_block = std::move(tb)};
      return st;
    }
    case 28u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->casts(), pidx, "bad CastIrStmt"));
      ir::CastIrStmt cs;
      SVPP_ASSIGN_OR_RETURN(cs.dest, HydrateLvalue(ctx, fb->dest_lval()));
      SVPP_ASSIGN_OR_RETURN(cs.src, HydrateExpr(ctx, fb->src_expr()));
      cs.silent_on_fail = fb->silent_on_fail() != 0u;
      st->node = std::make_unique<ir::CastIrStmt>(std::move(cs));
      return st;
    }
    case 29u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->file_ios(), pidx, "bad FileIoIrStmt"));
      ir::FileIoIrStmt fi;
      SVPP_ASSIGN_OR_RETURN(fi.kind,
                            (CheckedEnum<ir::FileIoIrStmt::Kind, ir::FileIoIrStmt::Kind::kFerror>(
                                fb->kind(), "invalid FileIo kind")));
      SVPP_ASSIGN_OR_RETURN(fi.fd_expr, HydrateExpr(ctx, fb->fd_expr()));
      fi.array_target = ArrayId(fb->array_target());
      SVPP_ASSIGN_OR_RETURN(fi.args, HydrateExprVec(ctx, fb->args()));
      SVPP_ASSIGN_OR_RETURN(fi.arg_lvals, HydrateOptLvalVec(ctx, fb->arg_lvals()));
      st->node = std::move(fi);
      return st;
    }
    case 30u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->time_sys_tasks(), pidx, "bad TimeSysTaskIrStmt"));
      ir::TimeSysTaskIrStmt ts;
      SVPP_ASSIGN_OR_RETURN(
          ts.kind,
          (CheckedEnum<ir::TimeSysTaskIrStmt::Kind, ir::TimeSysTaskIrStmt::Kind::kSdfAnnotate>(
              fb->kind(), "invalid TimeSysTask kind")));
      ts.target_scope = ScopeId(fb->target_scope());
      SVPP_ASSIGN_OR_RETURN(ts.args, HydrateExprVec(ctx, fb->args()));
      st->node = std::move(ts);
      return st;
    }
    case 31u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->trigger_events(), pidx, "bad TriggerEventIrStmt"));
      ir::TriggerEventIrStmt te;
      te.non_blocking = (fb->flags() & 1u) != 0u;
      te.event_sig = SignalId(fb->event_sig());
      if ((fb->flags() & 2u) != 0u) {
        te.local_slot = fb->local_slot();
      }
      SVPP_ASSIGN_OR_RETURN(te.event_expr, HydrateExpr(ctx, fb->event_expr()));
      SVPP_ASSIGN_OR_RETURN(te.delay, HydrateExpr(ctx, fb->delay_expr()));
      st->node = std::move(te);
      return st;
    }
    case 32u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->wait_event_handles(), pidx, "bad WaitEventHandle"));
      ir::WaitEventHandleIrStmt we;
      we.event_sig = SignalId(fb->event_sig());
      if ((fb->flags() & 1u) != 0u) {
        we.local_slot = fb->local_slot();
      }
      SVPP_ASSIGN_OR_RETURN(we.body, HydrateStmt(ctx, fb->body_stmt()));
      st->node = std::move(we);
      return st;
    }
    case 33u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->wait_orders(), pidx, "bad WaitOrderIrStmt"));
      ir::WaitOrderIrStmt wo;
      SVPP_ASSIGN_OR_RETURN(wo.events, HydrateExprVec(ctx, fb->events()));
      SVPP_ASSIGN_OR_RETURN(wo.pass_stmt, HydrateStmt(ctx, fb->pass_stmt()));
      SVPP_ASSIGN_OR_RETURN(wo.fail_stmt, HydrateStmt(ctx, fb->fail_stmt()));
      st->node = std::move(wo);
      return st;
    }
    case 34u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->hvl_method_calls(), pidx, "bad HvlMethodCallIrStmt"));
      ir::HvlMethodCallIrStmt mc;
      SVPP_ASSIGN_OR_RETURN(mc.receiver, HydrateExpr(ctx, fb->receiver()));
      if (fb->receiver_lval() != kNoId) {
        SVPP_ASSIGN_OR_RETURN(mc.receiver_lval, HydrateLvalue(ctx, fb->receiver_lval()));
      }
      SVPP_ASSIGN_OR_RETURN(mc.method, ctx.GetStr(fb->method_str()));
      SVPP_ASSIGN_OR_RETURN(mc.args, HydrateExprVec(ctx, fb->args()));
      SVPP_ASSIGN_OR_RETURN(mc.arg_lvals, HydrateOptLvalVec(ctx, fb->arg_lvals()));
      mc.default_arg_mask = fb->default_arg_mask();
      if (fb->has_static_subprogram_id()) {
        mc.static_subprogram_id = fb->static_subprogram_id();
      }
      st->node = std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc));
      return st;
    }
    case 35u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->cycle_delays(), pidx, "bad CycleDelayIrStmt"));
      ir::CycleDelayIrStmt cd;
      SVPP_ASSIGN_OR_RETURN(cd.cycles, HydrateExpr(ctx, fb->cycles_expr()));
      cd.clock_sig = SignalId(fb->clock_sig());
      SVPP_ASSIGN_OR_RETURN(cd.clock_edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(
                                               fb->clock_edge(), "bad CycleDelay edge")));
      cd.clocking_block_id.raw = fb->clocking_block_id();
      SVPP_ASSIGN_OR_RETURN(cd.body, HydrateStmt(ctx, fb->body_stmt()));
      st->node = std::move(cd);
      return st;
    }
    case 36u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->randomizes(), pidx, "bad RandomizeIrStmt"));
      ir::RandomizeIrStmt rs;
      if (fb->randomize_payload_id() != kNoId) {
        SVPP_ASSIGN_OR_RETURN(auto rnd, HydrateRandomizePayload(ctx, fb->randomize_payload_id()));
        rs.expr = std::make_unique<ir::RandomizeIrExpr>(std::move(rnd));
      }
      st->node = std::move(rs);
      return st;
    }
    case 37u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->crv_modes(), pidx, "bad CrvModeIrStmt"));
      ir::CrvModeIrStmt cm;
      cm.is_constraint_mode = fb->is_constraint_mode() != 0u;
      SVPP_ASSIGN_OR_RETURN(cm.obj_expr, HydrateExpr(ctx, fb->obj_expr()));
      SVPP_ASSIGN_OR_RETURN(cm.target_name, ctx.GetStr(fb->target_name_str()));
      SVPP_ASSIGN_OR_RETURN(cm.value_expr, HydrateExpr(ctx, fb->value_expr()));
      st->node = std::move(cm);
      return st;
    }
    case 38u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->cov_dbs(), pidx, "bad CovDbIrStmt"));
      ir::CovDbIrStmt cd;
      cd.is_load = fb->is_load() != 0u;
      SVPP_ASSIGN_OR_RETURN(cd.path_expr, HydrateExpr(ctx, fb->path_expr()));
      st->node = std::move(cd);
      return st;
    }
    case 39u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->array_methods(), pidx, "bad ArrayMethodIrStmt"));
      ir::ArrayMethodIrStmt am;
      SVPP_ASSIGN_OR_RETURN(am.kind,
                            (CheckedEnum<ir::ArrayMethodKind, ir::ArrayMethodKind::kShuffle>(
                                fb->kind(), "bad ArrayMethodIrStmt kind")));
      am.fixed_array = ArrayId(fb->fixed_array());
      SVPP_ASSIGN_OR_RETURN(am.collection_expr, HydrateExpr(ctx, fb->collection_expr()));
      SVPP_ASSIGN_OR_RETURN(am.collection_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                                    fb->collection_kind(), "bad collection_kind")));
      am.elem_width = fb->elem_width();
      am.elem_signed = (fb->flags() & 1u) != 0u;
      am.elem_is_string = (fb->flags() & 2u) != 0u;
      am.item_slot = fb->item_slot();
      am.index_slot = fb->index_slot();
      SVPP_ASSIGN_OR_RETURN(am.with_expr, HydrateExpr(ctx, fb->with_expr()));
      st->node = std::move(am);
      return st;
    }
    case 40u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->dump_controls(), pidx, "bad DumpControlIrStmt"));
      ir::DumpControlIrStmt dc;
      SVPP_ASSIGN_OR_RETURN(
          dc.kind, (CheckedEnum<ir::DumpControlIrStmt::Kind, ir::DumpControlIrStmt::Kind::kDumpAll>(
                       fb->kind(), "invalid DumpControl kind")));
      SVPP_ASSIGN_OR_RETURN(dc.path_or_stream_expr, HydrateExpr(ctx, fb->path_or_stream_expr()));
      SVPP_ASSIGN_OR_RETURN(dc.level_or_limit_or_id_expr,
                            HydrateExpr(ctx, fb->level_or_limit_or_id_expr()));
      SVPP_ASSIGN_OR_RETURN(dc.label_or_status_expr, HydrateExpr(ctx, fb->label_or_status_expr()));
      if (fb->target_paths() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(fb->target_paths()->size()));
        dc.target_paths.reserve(fb->target_paths()->size());
        for (uint32_t sid : *fb->target_paths()) {
          SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(sid));
          dc.target_paths.push_back(std::move(s));
        }
      }
      st->node = std::move(dc);
      return st;
    }
    case 41u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->hdl_xmr_ops(), pidx, "bad HdlXmrOpIrStmt"));
      ir::HdlXmrOpIrStmt xmr;
      SVPP_ASSIGN_OR_RETURN(
          xmr.kind, (CheckedEnum<ir::HdlXmrOpIrStmt::Kind, ir::HdlXmrOpIrStmt::Kind::kMirrorForce>(
                        fb->kind(), "invalid HdlXmrOp kind")));
      SVPP_ASSIGN_OR_RETURN(xmr.arg0, HydrateExpr(ctx, fb->arg0_expr()));
      SVPP_ASSIGN_OR_RETURN(xmr.arg1, HydrateExpr(ctx, fb->arg1_expr()));
      xmr.caller_scope = ScopeId(fb->caller_scope());
      st->node = std::move(xmr);
      return st;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown IrStmt kind in IR pack"));
  }
}

}  // namespace svpp::ir::ir_cache_detail
