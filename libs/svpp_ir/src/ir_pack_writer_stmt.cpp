// =============================================================================
// svpp_ir/src/ir_pack_writer_stmt.cpp — Flat Stmt, Sensitivity & Gate Writer
// =============================================================================

/// @file ir_pack_writer_stmt.cpp
/// @brief Deterministic FlatBuffers SoA arena writer for `Sensitivity`,
///        `DynamicSensitivity`, `GateEvalSpec`, and all 41 `IrStmtVariant`
///        alternatives.

#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

Result<std::vector<uint32_t>> EmitStmtVec(PackWriterCtx& ctx,
                                          const std::vector<ir::IrStmtPtr>& vec) {
  std::vector<uint32_t> ids;
  ids.reserve(vec.size());
  for (const auto& s : vec) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t sid, EmitStmt(ctx, s.get()));
    ids.push_back(sid);
  }
  return ids;
}

Result<std::vector<uint32_t>> EmitExprVec(PackWriterCtx& ctx,
                                          const std::vector<ir::IrExprPtr>& vec) {
  std::vector<uint32_t> ids;
  ids.reserve(vec.size());
  for (const auto& e : vec) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t eid, EmitExpr(ctx, e.get()));
    ids.push_back(eid);
  }
  return ids;
}

Result<std::vector<uint32_t>> EmitOptLvalVec(PackWriterCtx& ctx,
                                             const std::vector<std::optional<ir::IrLvalue>>& vec) {
  std::vector<uint32_t> ids;
  ids.reserve(vec.size());
  for (const auto& opt : vec) {
    if (!opt.has_value()) {
      ids.push_back(kNoId);
    } else {
      SVPP_ASSIGN_OR_RETURN(const uint32_t lid, EmitLvalue(ctx, *opt));
      ids.push_back(lid);
    }
  }
  return ids;
}

}  // namespace

Result<ir_pack::SensitivityFb> PackSensitivity(PackWriterCtx& ctx, const ir::Sensitivity& s) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t iff_id, EmitExpr(ctx, s.iff_expr.get()));
  return ir_pack::SensitivityFb(s.signal.raw, static_cast<uint8_t>(s.edge), 0u, 0u,
                                s.clocking_block_id.raw, iff_id);
}

Result<flatbuffers::Offset<ir_pack::GateEvalSpecFb>> PackGateEvalSpec(PackWriterCtx& ctx,
                                                                      const ir::GateEvalSpec& gs) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t data_id, EmitExpr(ctx, gs.data_expr.get()));
  SVPP_ASSIGN_OR_RETURN(const uint32_t ctrl_id, EmitExpr(ctx, gs.ctrl_expr.get()));
  SVPP_ASSIGN_OR_RETURN(auto extras, EmitExprVec(ctx, gs.extra_inputs));
  ir_pack::NetDriverTargetFb nt(kNoId, kNoId, 0u, 0u);
  if (gs.net_target.has_value()) {
    nt = ir_pack::NetDriverTargetFb(gs.net_target->net.raw, gs.net_target->driver.raw,
                                    gs.net_target->slice_lsb, gs.net_target->width);
  }
  uint32_t dt_lval = kNoId;
  if (gs.direct_target.has_value()) {
    SVPP_ASSIGN_OR_RETURN(dt_lval, EmitLvalue(ctx, *gs.direct_target));
  }
  return ir_pack::CreateGateEvalSpecFb(ctx.fbb, static_cast<uint8_t>(gs.kind), gs.width, data_id,
                                       ctrl_id, ctx.fbb.CreateVector(extras),
                                       gs.net_target.has_value(),
                                       gs.net_target.has_value() ? &nt : nullptr, dt_lval);
}

Result<uint32_t> EmitStmt(PackWriterCtx& ctx, const ir::IrStmt* stmt) {
  static_assert(std::variant_size_v<ir::IrStmtVariant> == 41u,
                "Update IR pack stmt writer when IrStmtVariant changes");
  if (stmt == nullptr) {
    return kNoId;
  }
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack stmt recursion limit exceeded"));
  }

  uint8_t kind = 0u;
  uint32_t payload_idx = 0u;
  const Status st = std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          kind = 1u;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          kind = 2u;
          SVPP_ASSIGN_OR_RETURN(auto s_ids, EmitStmtVec(ctx, n.stmts));
          payload_idx = static_cast<uint32_t>(ctx.stmt_blocks.size());
          ctx.stmt_blocks.push_back(ir_pack::CreateStmtBlockFb(
              ctx.fbb, ctx.strings.Intern(n.label), ctx.fbb.CreateVector(s_ids),
              ctx.fbb.CreateVector(n.auto_local_slots)));
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          kind = 3u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t lv_id, EmitLvalue(ctx, n.lhs));
          SVPP_ASSIGN_OR_RETURN(const uint32_t rhs_id, EmitExpr(ctx, n.rhs.get()));
          uint32_t intra_id = kNoId;
          if (n.intra != nullptr) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t d_id, EmitExpr(ctx, n.intra->delay.get()));
            SVPP_ASSIGN_OR_RETURN(const uint32_t cd_id, EmitExpr(ctx, n.intra->cycle_delay.get()));
            intra_id = static_cast<uint32_t>(ctx.assign_intras.size());
            ctx.assign_intras.emplace_back(d_id, cd_id, n.intra->cycle_clk.raw,
                                           static_cast<uint8_t>(n.intra->cycle_edge), 0u, 0u);
          }
          const uint32_t fl = (n.non_blocking ? 1u : 0u) | (n.is_deposit ? 2u : 0u);
          payload_idx = static_cast<uint32_t>(ctx.stmt_assigns.size());
          ctx.stmt_assigns.emplace_back(fl, lv_id, rhs_id, intra_id);
        } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
          kind = 4u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t sl_id, EmitBitSlice(ctx, n.slice));
          SVPP_ASSIGN_OR_RETURN(const uint32_t rhs_id, EmitExpr(ctx, n.rhs.get()));
          std::vector<uint32_t> rr;
          rr.reserve(n.rhs_reads.size());
          for (SignalId sid : n.rhs_reads) {
            rr.push_back(sid.raw);
          }
          payload_idx = static_cast<uint32_t>(ctx.stmt_force_releases.size());
          ctx.stmt_force_releases.push_back(
              ir_pack::CreateStmtForceReleaseFb(ctx.fbb, static_cast<uint8_t>(n.kind), n.signal.raw,
                                                sl_id, rhs_id, ctx.fbb.CreateVector(rr)));
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          kind = 5u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n.cond.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t t_id, EmitStmt(ctx, n.then_branch.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t e_id, EmitStmt(ctx, n.else_branch.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_ifs.size());
          ctx.stmt_ifs.emplace_back(static_cast<uint8_t>(n.qualifier), 0u, 0u, c_id,
                                    ctx.strings.Intern(n.cond_text), t_id, e_id);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          kind = 6u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t sel_id, EmitExpr(ctx, n.selector.get()));
          std::vector<flatbuffers::Offset<ir_pack::CaseItemFb>> items;
          items.reserve(n.items.size());
          for (const auto& it : n.items) {
            SVPP_ASSIGN_OR_RETURN(auto p_ids, EmitExprVec(ctx, it.patterns));
            SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, it.body.get()));
            items.push_back(ir_pack::CreateCaseItemFb(ctx.fbb, it.is_default,
                                                      ctx.fbb.CreateVector(p_ids), b_id));
          }
          payload_idx = static_cast<uint32_t>(ctx.stmt_cases.size());
          ctx.stmt_cases.push_back(ir_pack::CreateStmtCaseFb(
              ctx.fbb, static_cast<uint8_t>(n.kind), static_cast<uint8_t>(n.qualifier), sel_id,
              ctx.strings.Intern(n.selector_text), ctx.fbb.CreateVector(items)));
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          kind = 7u;
          SVPP_ASSIGN_OR_RETURN(auto init_ids, EmitStmtVec(ctx, n.init));
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n.cond.get()));
          SVPP_ASSIGN_OR_RETURN(auto step_ids, EmitStmtVec(ctx, n.step));
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_fors.size());
          ctx.stmt_fors.push_back(ir_pack::CreateStmtForFb(
              ctx.fbb, ctx.fbb.CreateVector(init_ids), c_id, ctx.fbb.CreateVector(step_ids), b_id));
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          kind = 8u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n.cond.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_whiles.size());
          ctx.stmt_whiles.emplace_back(n.is_do_while ? 1u : 0u, 0u, 0u, c_id, b_id);
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          kind = 9u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t cnt_id, EmitExpr(ctx, n.count.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_repeats.size());
          ctx.stmt_repeats.emplace_back(cnt_id, b_id);
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
          kind = 10u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_forevers.size());
          ctx.stmt_forevers.emplace_back(b_id);
        } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
          kind = 11u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t d_id, EmitExpr(ctx, n.delay.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_delays.size());
          ctx.stmt_delays.emplace_back(d_id, b_id, n.is_step ? 1u : 0u, 0u, 0u);
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          kind = 12u;
          std::vector<ir_pack::SensitivityFb> evs;
          evs.reserve(n.events.size());
          for (const auto& ev : n.events) {
            SVPP_ASSIGN_OR_RETURN(auto efb, PackSensitivity(ctx, ev));
            evs.push_back(efb);
          }
          std::vector<uint32_t> arr_evs;
          arr_evs.reserve(n.array_events.size());
          for (ArrayId aid : n.array_events) {
            arr_evs.push_back(aid.raw);
          }
          std::vector<ir_pack::DynamicSensitivityFb> dyn_evs;
          dyn_evs.reserve(n.dynamic_events.size());
          for (const auto& de : n.dynamic_events) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t t_id, EmitExpr(ctx, de.target_expr.get()));
            SVPP_ASSIGN_OR_RETURN(const uint32_t iff_id, EmitExpr(ctx, de.iff_expr.get()));
            dyn_evs.emplace_back(t_id, static_cast<uint8_t>(de.edge), 0u, 0u,
                                 ctx.strings.Intern(de.clocking_name), iff_id);
          }
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_event_waits.size());
          ctx.stmt_event_waits.push_back(ir_pack::CreateStmtEventWaitFb(
              ctx.fbb, ctx.fbb.CreateVectorOfStructs(evs), ctx.fbb.CreateVector(arr_evs),
              ctx.fbb.CreateVectorOfStructs(dyn_evs), n.sequence_monitor.has_value(),
              n.sequence_monitor.value_or(0u), b_id));
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          kind = 13u;
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n.args));
          SVPP_ASSIGN_OR_RETURN(auto lv_ids, EmitOptLvalVec(ctx, n.arg_lvals));
          payload_idx = static_cast<uint32_t>(ctx.stmt_task_calls.size());
          ctx.stmt_task_calls.push_back(ir_pack::CreateStmtTaskCallFb(
              ctx.fbb, n.subprogram_id, n.preserve_this, ctx.fbb.CreateVector(a_ids),
              ctx.fbb.CreateVector(lv_ids)));
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          kind = 14u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t v_id, EmitExpr(ctx, n.value.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_returns.size());
          ctx.stmt_returns.emplace_back(v_id);
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          kind = 15u;
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          kind = 16u;
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
          kind = 17u;
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n.args));
          payload_idx = static_cast<uint32_t>(ctx.stmt_displays.size());
          ctx.stmt_displays.push_back(ir_pack::CreateStmtDisplayFb(
              ctx.fbb, static_cast<uint8_t>(n.kind), ctx.fbb.CreateVector(a_ids)));
        } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
          kind = 18u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t dl_id, EmitExpr(ctx, n.diag_level.get()));
          const uint32_t fl = (n.is_stop ? 1u : 0u) | (n.is_exit ? 2u : 0u);
          payload_idx = static_cast<uint32_t>(ctx.stmt_finishes.size());
          ctx.stmt_finishes.emplace_back(fl, dl_id);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          if (n == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null AssertIrStmt in IR pack"));
          }
          kind = 19u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n->cond.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t p_id, EmitStmt(ctx, n->pass_stmt.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t f_id, EmitStmt(ctx, n->fail_stmt.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_asserts.size());
          ctx.stmt_asserts.emplace_back(
              static_cast<uint8_t>(n->kind), static_cast<uint8_t>(n->defer_kind), 0u, n->scope.raw,
              ctx.strings.Intern(n->label), ctx.strings.Intern(n->cond_text), c_id, p_id, f_id);
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          kind = 20u;
          SVPP_ASSIGN_OR_RETURN(auto b_ids, EmitStmtVec(ctx, n.branches));
          payload_idx = static_cast<uint32_t>(ctx.stmt_forks.size());
          ctx.stmt_forks.push_back(ir_pack::CreateStmtForkFb(
              ctx.fbb, static_cast<uint8_t>(n.join_kind), ctx.fbb.CreateVector(b_ids)));
        } else if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
          kind = 21u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n.cond.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_wait_conds.size());
          ctx.stmt_wait_conds.emplace_back(c_id, b_id);
        } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
          kind = 22u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t fn_id, EmitExpr(ctx, n.filename_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t st_id, EmitExpr(ctx, n.start_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t fi_id, EmitExpr(ctx, n.finish_expr.get()));
          const uint32_t fl = (n.is_hex ? 1u : 0u) | (n.is_write ? 2u : 0u);
          payload_idx = static_cast<uint32_t>(ctx.stmt_read_mems.size());
          ctx.stmt_read_mems.emplace_back(fl, fn_id, n.array.raw, st_id, fi_id);
        } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
          kind = 23u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t ct_id, EmitExpr(ctx, n.control_type.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t at_id, EmitExpr(ctx, n.assertion_type.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t dt_id, EmitExpr(ctx, n.directive_type.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t lv_id, EmitExpr(ctx, n.levels.get()));
          std::vector<uint32_t> tps;
          tps.reserve(n.target_paths.size());
          for (const auto& tp : n.target_paths) {
            tps.push_back(ctx.strings.Intern(tp));
          }
          payload_idx = static_cast<uint32_t>(ctx.stmt_assert_controls.size());
          ctx.stmt_assert_controls.push_back(ir_pack::CreateStmtAssertControlFb(
              ctx.fbb, ct_id, at_id, dt_id, lv_id, ctx.fbb.CreateVector(tps)));
        } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
          kind = 24u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t p_id, EmitStmt(ctx, n.pass_stmt.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t f_id, EmitStmt(ctx, n.fail_stmt.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_expects.size());
          ctx.stmt_expects.emplace_back(n.assertion_id, n.scope.raw, ctx.strings.Intern(n.label),
                                        p_id, f_id);
        } else if constexpr (std::is_same_v<T, ir::WaitForkIrStmt>) {
          kind = 25u;
        } else if constexpr (std::is_same_v<T, ir::DisableForkIrStmt>) {
          kind = 26u;
        } else if constexpr (std::is_same_v<T, ir::DisableBlockIrStmt>) {
          kind = 27u;
          payload_idx = static_cast<uint32_t>(ctx.stmt_disable_blocks.size());
          ctx.stmt_disable_blocks.emplace_back(ctx.strings.Intern(n.target_block));
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>>) {
          if (n == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null CastIrStmt in IR pack"));
          }
          kind = 28u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t d_id, EmitLvalue(ctx, n->dest));
          SVPP_ASSIGN_OR_RETURN(const uint32_t s_id, EmitExpr(ctx, n->src.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_casts.size());
          ctx.stmt_casts.emplace_back(d_id, s_id, n->silent_on_fail ? 1u : 0u, 0u, 0u);
        } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
          kind = 29u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t fd_id, EmitExpr(ctx, n.fd_expr.get()));
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n.args));
          SVPP_ASSIGN_OR_RETURN(auto lv_ids, EmitOptLvalVec(ctx, n.arg_lvals));
          payload_idx = static_cast<uint32_t>(ctx.stmt_file_ios.size());
          ctx.stmt_file_ios.push_back(ir_pack::CreateStmtFileIoFb(
              ctx.fbb, static_cast<uint8_t>(n.kind), fd_id, n.array_target.raw,
              ctx.fbb.CreateVector(a_ids), ctx.fbb.CreateVector(lv_ids)));
        } else if constexpr (std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
          kind = 30u;
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n.args));
          payload_idx = static_cast<uint32_t>(ctx.stmt_time_sys_tasks.size());
          ctx.stmt_time_sys_tasks.push_back(
              ir_pack::CreateStmtTimeSysTaskFb(ctx.fbb, static_cast<uint8_t>(n.kind),
                                               n.target_scope.raw, ctx.fbb.CreateVector(a_ids)));
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          kind = 31u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t ee_id, EmitExpr(ctx, n.event_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t d_id, EmitExpr(ctx, n.delay.get()));
          const uint32_t fl = (n.non_blocking ? 1u : 0u) | (n.local_slot.has_value() ? 2u : 0u);
          payload_idx = static_cast<uint32_t>(ctx.stmt_trigger_events.size());
          ctx.stmt_trigger_events.emplace_back(fl, n.event_sig.raw, n.local_slot.value_or(0u),
                                               ee_id, d_id);
        } else if constexpr (std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
          kind = 32u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_wait_event_handles.size());
          ctx.stmt_wait_event_handles.emplace_back(
              n.local_slot.has_value() ? 1u : 0u, n.event_sig.raw, n.local_slot.value_or(0u), b_id);
        } else if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt>) {
          kind = 33u;
          SVPP_ASSIGN_OR_RETURN(auto ev_ids, EmitExprVec(ctx, n.events));
          SVPP_ASSIGN_OR_RETURN(const uint32_t p_id, EmitStmt(ctx, n.pass_stmt.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t f_id, EmitStmt(ctx, n.fail_stmt.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_wait_orders.size());
          ctx.stmt_wait_orders.push_back(
              ir_pack::CreateStmtWaitOrderFb(ctx.fbb, ctx.fbb.CreateVector(ev_ids), p_id, f_id));
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
          if (n == nullptr) {
            return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct,
                                               "null HvlMethodCallIrStmt in IR pack"));
          }
          kind = 34u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t r_id, EmitExpr(ctx, n->receiver.get()));
          uint32_t rlv_id = kNoId;
          if (n->receiver_lval.has_value()) {
            SVPP_ASSIGN_OR_RETURN(rlv_id, EmitLvalue(ctx, *n->receiver_lval));
          }
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n->args));
          SVPP_ASSIGN_OR_RETURN(auto lv_ids, EmitOptLvalVec(ctx, n->arg_lvals));
          payload_idx = static_cast<uint32_t>(ctx.stmt_hvl_method_calls.size());
          ctx.stmt_hvl_method_calls.push_back(ir_pack::CreateStmtHvlMethodCallFb(
              ctx.fbb, r_id, rlv_id, ctx.strings.Intern(n->method), ctx.fbb.CreateVector(a_ids),
              ctx.fbb.CreateVector(lv_ids), n->default_arg_mask,
              n->static_subprogram_id.has_value(), n->static_subprogram_id.value_or(0u)));
        } else if constexpr (std::is_same_v<T, ir::CycleDelayIrStmt>) {
          kind = 35u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t cy_id, EmitExpr(ctx, n.cycles.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitStmt(ctx, n.body.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_cycle_delays.size());
          ctx.stmt_cycle_delays.emplace_back(cy_id, n.clock_sig.raw, n.clocking_block_id.raw, b_id,
                                             static_cast<uint8_t>(n.clock_edge), 0u, 0u);
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
          kind = 36u;
          uint32_t rnd_id = kNoId;
          if (n.expr != nullptr) {
            SVPP_ASSIGN_OR_RETURN(rnd_id, EmitRandomizePayload(ctx, *n.expr));
          }
          payload_idx = static_cast<uint32_t>(ctx.stmt_randomizes.size());
          ctx.stmt_randomizes.emplace_back(rnd_id);
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
          kind = 37u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t o_id, EmitExpr(ctx, n.obj_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t v_id, EmitExpr(ctx, n.value_expr.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_crv_modes.size());
          ctx.stmt_crv_modes.emplace_back(o_id, ctx.strings.Intern(n.target_name), v_id,
                                          n.is_constraint_mode ? 1u : 0u, 0u, 0u);
        } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
          kind = 38u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t p_id, EmitExpr(ctx, n.path_expr.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_cov_dbs.size());
          ctx.stmt_cov_dbs.emplace_back(p_id, n.is_load ? 1u : 0u, 0u, 0u);
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
          kind = 39u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n.collection_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t w_id, EmitExpr(ctx, n.with_expr.get()));
          const uint8_t fl =
              static_cast<uint8_t>((n.elem_signed ? 1u : 0u) | (n.elem_is_string ? 2u : 0u));
          payload_idx = static_cast<uint32_t>(ctx.stmt_array_methods.size());
          ctx.stmt_array_methods.emplace_back(
              static_cast<uint8_t>(n.kind), static_cast<uint8_t>(n.collection_kind), fl, 0u,
              n.fixed_array.raw, c_id, n.elem_width, n.item_slot, n.index_slot, w_id);
        } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
          kind = 40u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t p_id, EmitExpr(ctx, n.path_or_stream_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t l_id,
                                EmitExpr(ctx, n.level_or_limit_or_id_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t s_id, EmitExpr(ctx, n.label_or_status_expr.get()));
          std::vector<uint32_t> tps;
          tps.reserve(n.target_paths.size());
          for (const auto& tp : n.target_paths) {
            tps.push_back(ctx.strings.Intern(tp));
          }
          payload_idx = static_cast<uint32_t>(ctx.stmt_dump_controls.size());
          ctx.stmt_dump_controls.push_back(ir_pack::CreateStmtDumpControlFb(
              ctx.fbb, static_cast<uint8_t>(n.kind), p_id, l_id, s_id, ctx.fbb.CreateVector(tps)));
        } else if constexpr (std::is_same_v<T, ir::HdlXmrOpIrStmt>) {
          kind = 41u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t a0_id, EmitExpr(ctx, n.arg0.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t a1_id, EmitExpr(ctx, n.arg1.get()));
          payload_idx = static_cast<uint32_t>(ctx.stmt_hdl_xmr_ops.size());
          ctx.stmt_hdl_xmr_ops.emplace_back(static_cast<uint8_t>(n.kind), 0u, 0u, a0_id, a1_id,
                                            n.caller_scope.raw);
        }
        return OkStatus();
      },
      stmt->node);
  SVPP_RETURN_IF_ERROR(st);

  const uint32_t id = static_cast<uint32_t>(ctx.stmts.size());
  ctx.stmts.emplace_back(kind, 0u, 0u, payload_idx, PackLoc(stmt->loc));
  return id;
}

flatbuffers::Offset<ir_pack::StmtArenaSection> FinishStmtArenaSection(PackWriterCtx& ctx) {
  return ir_pack::CreateStmtArenaSection(
      ctx.fbb, ctx.fbb.CreateVectorOfStructs(ctx.stmts),
      ctx.fbb.CreateVectorOfStructs(ctx.assign_intras), ctx.fbb.CreateVector(ctx.stmt_blocks),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_assigns),
      ctx.fbb.CreateVector(ctx.stmt_force_releases), ctx.fbb.CreateVectorOfStructs(ctx.stmt_ifs),
      ctx.fbb.CreateVector(ctx.stmt_cases), ctx.fbb.CreateVector(ctx.stmt_fors),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_whiles),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_repeats),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_forevers),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_delays), ctx.fbb.CreateVector(ctx.stmt_event_waits),
      ctx.fbb.CreateVector(ctx.stmt_task_calls), ctx.fbb.CreateVectorOfStructs(ctx.stmt_returns),
      ctx.fbb.CreateVector(ctx.stmt_displays), ctx.fbb.CreateVectorOfStructs(ctx.stmt_finishes),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_asserts), ctx.fbb.CreateVector(ctx.stmt_forks),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_wait_conds),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_read_mems),
      ctx.fbb.CreateVector(ctx.stmt_assert_controls),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_expects),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_disable_blocks),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_casts), ctx.fbb.CreateVector(ctx.stmt_file_ios),
      ctx.fbb.CreateVector(ctx.stmt_time_sys_tasks),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_trigger_events),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_wait_event_handles),
      ctx.fbb.CreateVector(ctx.stmt_wait_orders), ctx.fbb.CreateVector(ctx.stmt_hvl_method_calls),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_cycle_delays),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_randomizes),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_crv_modes),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_cov_dbs),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_array_methods),
      ctx.fbb.CreateVector(ctx.stmt_dump_controls),
      ctx.fbb.CreateVectorOfStructs(ctx.stmt_hdl_xmr_ops));
}

}  // namespace svpp::ir::ir_cache_detail
