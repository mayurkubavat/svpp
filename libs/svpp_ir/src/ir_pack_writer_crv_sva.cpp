// =============================================================================
// svpp_ir/src/ir_pack_writer_crv_sva.cpp — CRV, Covergroup & SVA Pack Writer
// =============================================================================

/// @file ir_pack_writer_crv_sva.cpp
/// @brief Deterministic FlatBuffers SoA writer for `ConstraintsSection`,
///        `CovergroupsSection`, and `SvaSection` including flat arenas for
///        `ConstraintExpr`, `ConstraintItem`, `CrossSelectExpr`, `SvaSeqNode`,
///        and `SvaPropNode`.

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

Result<uint32_t> EmitConstraintExpr(PackWriterCtx& ctx, const ir::ConstraintExpr* expr);
Result<uint32_t> EmitConstraintItem(PackWriterCtx& ctx, const ir::ConstraintItem& item);

Result<std::vector<uint32_t>> EmitPathHops(PackWriterCtx& ctx,
                                           const std::vector<ir::CIndexedPathHop>& hops) {
  std::vector<uint32_t> ids;
  ids.reserve(hops.size());
  for (const auto& hop : hops) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t idx_id, EmitConstraintExpr(ctx, hop.index.get()));
    const uint32_t hid = static_cast<uint32_t>(ctx.c_hops.size());
    ctx.c_hops.emplace_back(ctx.strings.Intern(hop.array_name), idx_id,
                            ctx.strings.Intern(hop.member_suffix));
    ids.push_back(hid);
  }
  return ids;
}

Result<uint32_t> EmitConstraintExpr(PackWriterCtx& ctx, const ir::ConstraintExpr* expr) {
  static_assert(std::variant_size_v<ir::ConstraintExprVariant> == 13u,
                "Update IR pack CRV writer when ConstraintExprVariant changes");
  if (expr == nullptr) {
    return kNoId;
  }
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "ConstraintExpr recursion limit exceeded in IR pack"));
  }

  uint8_t kind = 0u;
  uint32_t payload_idx = 0u;
  const Status st = std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          kind = 1u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t lid, ctx.logic4s.Intern(n.value));
          payload_idx = static_cast<uint32_t>(ctx.c_consts.size());
          ctx.c_consts.emplace_back(lid);
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          kind = 2u;
          payload_idx = static_cast<uint32_t>(ctx.c_var_refs.size());
          ctx.c_var_refs.emplace_back(ctx.strings.Intern(n.name), n.width, n.is_signed ? 1u : 0u,
                                      0u, 0u);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          kind = 3u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t ix_id, EmitConstraintExpr(ctx, n.index.get()));
          SVPP_ASSIGN_OR_RETURN(auto hop_ids, EmitPathHops(ctx, n.outer_hops));
          payload_idx = static_cast<uint32_t>(ctx.c_array_indices.size());
          ctx.c_array_indices.push_back(ir_pack::CreateCExprArrayIndexFb(
              ctx.fbb, ctx.strings.Intern(n.array_name), ix_id, n.elem_width, n.elem_signed,
              ctx.strings.Intern(n.field_suffix), ctx.fbb.CreateVector(hop_ids)));
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          kind = 4u;
          SVPP_ASSIGN_OR_RETURN(auto hop_ids, EmitPathHops(ctx, n.outer_hops));
          payload_idx = static_cast<uint32_t>(ctx.c_array_sizes.size());
          ctx.c_array_sizes.push_back(ir_pack::CreateCExprArraySizeFb(
              ctx.fbb, ctx.strings.Intern(n.array_name), ctx.fbb.CreateVector(hop_ids)));
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          kind = 5u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t w_id, EmitConstraintExpr(ctx, n.with_expr.get()));
          const uint8_t fl =
              static_cast<uint8_t>((n.elem_signed ? 1u : 0u) | (n.is_obj_array ? 2u : 0u));
          payload_idx = static_cast<uint32_t>(ctx.c_array_reduces.size());
          ctx.c_array_reduces.emplace_back(
              ctx.strings.Intern(n.array_name), static_cast<uint8_t>(n.op), fl, 0u, w_id,
              ctx.strings.Intern(n.item_var), ctx.strings.Intern(n.index_var), n.elem_width);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          kind = 6u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t op_id, EmitConstraintExpr(ctx, n.operand.get()));
          payload_idx = static_cast<uint32_t>(ctx.c_unaries.size());
          ctx.c_unaries.emplace_back(static_cast<uint8_t>(n.op), 0u, 0u, op_id);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          kind = 7u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t l_id, EmitConstraintExpr(ctx, n.lhs.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t r_id, EmitConstraintExpr(ctx, n.rhs.get()));
          payload_idx = static_cast<uint32_t>(ctx.c_binaries.size());
          ctx.c_binaries.emplace_back(static_cast<uint8_t>(n.op), 0u, 0u, l_id, r_id);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          kind = 8u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitConstraintExpr(ctx, n.cond.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t t_id, EmitConstraintExpr(ctx, n.then_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t e_id, EmitConstraintExpr(ctx, n.else_expr.get()));
          payload_idx = static_cast<uint32_t>(ctx.c_ternaries.size());
          ctx.c_ternaries.emplace_back(c_id, t_id, e_id);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          kind = 9u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitConstraintExpr(ctx, n.base.get()));
          payload_idx = static_cast<uint32_t>(ctx.c_slices.size());
          ctx.c_slices.emplace_back(b_id, n.msb, n.lsb);
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          kind = 10u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t op_id, EmitConstraintExpr(ctx, n.operand.get()));
          const uint32_t fl =
              (n.target_signed.has_value() ? 1u : 0u) | (n.target_signed.value_or(false) ? 2u : 0u);
          payload_idx = static_cast<uint32_t>(ctx.c_casts.size());
          ctx.c_casts.emplace_back(n.target_width, op_id, fl);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          kind = 11u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t a_id, EmitConstraintExpr(ctx, n.arg.get()));
          payload_idx = static_cast<uint32_t>(ctx.c_sysfuncs.size());
          ctx.c_sysfuncs.emplace_back(static_cast<uint8_t>(n.kind), 0u, 0u, a_id);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          kind = 12u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t v_id, EmitConstraintExpr(ctx, n.value.get()));
          std::vector<ir_pack::CInsideRangeFb> rgs;
          rgs.reserve(n.ranges.size());
          for (const auto& rg : n.ranges) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t lo, EmitConstraintExpr(ctx, rg.low.get()));
            SVPP_ASSIGN_OR_RETURN(const uint32_t hi, EmitConstraintExpr(ctx, rg.high.get()));
            const uint32_t fl = (rg.is_tol_plus_minus ? 1u : 0u) | (rg.is_tol_plus_pct ? 2u : 0u);
            rgs.emplace_back(lo, hi, fl);
          }
          payload_idx = static_cast<uint32_t>(ctx.c_insides.size());
          ctx.c_insides.push_back(
              ir_pack::CreateCExprInsideFb(ctx.fbb, v_id, ctx.fbb.CreateVectorOfStructs(rgs)));
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          kind = 13u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t ini_id, EmitConstraintExpr(ctx, n.init_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t lim_id, EmitConstraintExpr(ctx, n.limit_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t stp_id, EmitConstraintExpr(ctx, n.step_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t acc_id, EmitConstraintExpr(ctx, n.init_acc.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t bdy_id, EmitConstraintExpr(ctx, n.body_expr.get()));
          const uint8_t fl = static_cast<uint8_t>(
              (n.iter_signed ? (1u << 0u) : 0u) | (n.cond_signed ? (1u << 1u) : 0u) |
              (n.result_signed ? (1u << 2u) : 0u) | (n.reverse_fold ? (1u << 3u) : 0u));
          payload_idx = static_cast<uint32_t>(ctx.c_loop_folds.size());
          ctx.c_loop_folds.emplace_back(ctx.strings.Intern(n.iter_var), n.iter_width, ini_id,
                                        lim_id, static_cast<uint8_t>(n.cond_op), fl, 0u,
                                        n.cmp_width, stp_id, ctx.strings.Intern(n.acc_var),
                                        n.result_width, acc_id, bdy_id, n.max_iters);
        }
        return OkStatus();
      },
      expr->node);
  SVPP_RETURN_IF_ERROR(st);

  const uint32_t id = static_cast<uint32_t>(ctx.c_exprs.size());
  ctx.c_exprs.emplace_back(kind, 0u, 0u, payload_idx, PackLoc(expr->loc));
  return id;
}

Result<std::vector<uint32_t>> EmitConstraintItemVec(PackWriterCtx& ctx,
                                                    const std::vector<ir::ConstraintItem>& items) {
  std::vector<uint32_t> ids;
  ids.reserve(items.size());
  for (const auto& it : items) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t iid, EmitConstraintItem(ctx, it));
    ids.push_back(iid);
  }
  return ids;
}

Result<uint32_t> EmitConstraintItem(PackWriterCtx& ctx, const ir::ConstraintItem& item) {
  static_assert(std::variant_size_v<ir::ConstraintItemVariant> == 7u,
                "Update IR pack CRV writer when ConstraintItemVariant changes");
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "ConstraintItem recursion limit exceeded in IR pack"));
  }

  uint8_t kind = 0u;
  uint32_t payload_idx = 0u;
  const Status st = std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          kind = 1u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t eid, EmitConstraintExpr(ctx, n.expr.get()));
          const uint32_t fl = (n.is_soft ? 1u : 0u) | (n.is_disable_soft ? 2u : 0u);
          payload_idx = static_cast<uint32_t>(ctx.ci_exprs.size());
          ctx.ci_exprs.emplace_back(eid, fl);
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          kind = 2u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t tid, EmitConstraintExpr(ctx, n.target.get()));
          std::vector<ir_pack::DistItemFb> items;
          items.reserve(n.items.size());
          for (const auto& di : n.items) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t lo, EmitConstraintExpr(ctx, di.low.get()));
            SVPP_ASSIGN_OR_RETURN(const uint32_t hi, EmitConstraintExpr(ctx, di.high.get()));
            SVPP_ASSIGN_OR_RETURN(const uint32_t wt, EmitConstraintExpr(ctx, di.weight.get()));
            items.emplace_back(lo, hi, wt, static_cast<uint8_t>(di.kind), 0u, 0u);
          }
          payload_idx = static_cast<uint32_t>(ctx.ci_dists.size());
          ctx.ci_dists.push_back(ir_pack::CreateCItemDistFb(
              ctx.fbb, tid, ctx.fbb.CreateVectorOfStructs(items), n.is_soft));
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          kind = 3u;
          std::vector<uint32_t> b_strs;
          b_strs.reserve(n.before.size());
          for (const auto& s : n.before) {
            b_strs.push_back(ctx.strings.Intern(s));
          }
          std::vector<uint32_t> a_strs;
          a_strs.reserve(n.after.size());
          for (const auto& s : n.after) {
            a_strs.push_back(ctx.strings.Intern(s));
          }
          std::vector<uint32_t> b_ex;
          b_ex.reserve(n.before_exprs.size());
          for (const auto& e : n.before_exprs) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t eid, EmitConstraintExpr(ctx, e.get()));
            b_ex.push_back(eid);
          }
          std::vector<uint32_t> a_ex;
          a_ex.reserve(n.after_exprs.size());
          for (const auto& e : n.after_exprs) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t eid, EmitConstraintExpr(ctx, e.get()));
            a_ex.push_back(eid);
          }
          payload_idx = static_cast<uint32_t>(ctx.ci_solve_orders.size());
          ctx.ci_solve_orders.push_back(ir_pack::CreateCItemSolveOrderFb(
              ctx.fbb, ctx.fbb.CreateVector(b_strs), ctx.fbb.CreateVector(a_strs),
              ctx.fbb.CreateVector(b_ex), ctx.fbb.CreateVector(a_ex)));
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          kind = 4u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t cid, EmitConstraintExpr(ctx, n.cond.get()));
          SVPP_ASSIGN_OR_RETURN(auto bids, EmitConstraintItemVec(ctx, n.body));
          payload_idx = static_cast<uint32_t>(ctx.ci_implications.size());
          ctx.ci_implications.push_back(
              ir_pack::CreateCItemImplicationFb(ctx.fbb, cid, ctx.fbb.CreateVector(bids)));
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          kind = 5u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t cid, EmitConstraintExpr(ctx, n.cond.get()));
          SVPP_ASSIGN_OR_RETURN(auto tids, EmitConstraintItemVec(ctx, n.then_body));
          SVPP_ASSIGN_OR_RETURN(auto eids, EmitConstraintItemVec(ctx, n.else_body));
          payload_idx = static_cast<uint32_t>(ctx.ci_if_elses.size());
          ctx.ci_if_elses.push_back(ir_pack::CreateCItemIfElseFb(
              ctx.fbb, cid, ctx.fbb.CreateVector(tids), ctx.fbb.CreateVector(eids)));
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          kind = 6u;
          std::vector<uint32_t> tids;
          tids.reserve(n.targets.size());
          for (const auto& t : n.targets) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t eid, EmitConstraintExpr(ctx, t.get()));
            tids.push_back(eid);
          }
          payload_idx = static_cast<uint32_t>(ctx.ci_uniques.size());
          ctx.ci_uniques.push_back(
              ir_pack::CreateCItemUniqueFb(ctx.fbb, ctx.fbb.CreateVector(tids)));
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          kind = 7u;
          SVPP_ASSIGN_OR_RETURN(auto hids, EmitPathHops(ctx, n.outer_hops));
          SVPP_ASSIGN_OR_RETURN(auto bids, EmitConstraintItemVec(ctx, n.body));
          payload_idx = static_cast<uint32_t>(ctx.ci_foreaches.size());
          ctx.ci_foreaches.push_back(ir_pack::CreateCItemForeachFb(
              ctx.fbb, ctx.strings.Intern(n.array_name), ctx.strings.Intern(n.iter_var),
              ctx.fbb.CreateVector(hids), ctx.fbb.CreateVector(bids)));
        }
        return OkStatus();
      },
      item.node);
  SVPP_RETURN_IF_ERROR(st);

  const uint32_t id = static_cast<uint32_t>(ctx.c_items.size());
  ctx.c_items.emplace_back(kind, 0u, 0u, payload_idx, PackLoc(item.loc));
  return id;
}

flatbuffers::Offset<ir_pack::CoverageOptionsFb> PackCovOptions(PackWriterCtx& ctx,
                                                               const ir::CoverageOptionsIR& o) {
  const uint32_t mask =
      (o.per_instance.has_value() ? (1u << 0u) : 0u) |
      (o.merge_instances.has_value() ? (1u << 1u) : 0u) | (o.weight.has_value() ? (1u << 2u) : 0u) |
      (o.goal.has_value() ? (1u << 3u) : 0u) | (o.at_least.has_value() ? (1u << 4u) : 0u) |
      (o.auto_bin_max.has_value() ? (1u << 5u) : 0u) |
      (o.cross_num_print_missing.has_value() ? (1u << 6u) : 0u) |
      (o.comment.has_value() ? (1u << 7u) : 0u) | (o.name.has_value() ? (1u << 8u) : 0u);
  return ir_pack::CreateCoverageOptionsFb(
      ctx.fbb, mask, o.per_instance.value_or(false), o.merge_instances.value_or(false),
      o.weight.value_or(0u), o.goal.value_or(0u), o.at_least.value_or(0u),
      o.auto_bin_max.value_or(0u), o.cross_num_print_missing.value_or(0u),
      o.comment.has_value() ? ctx.strings.Intern(*o.comment) : 0u,
      o.name.has_value() ? ctx.strings.Intern(*o.name) : 0u);
}

Result<ir_pack::BinRangeFb> PackBinRange(PackWriterCtx& ctx, const ir::BinRangeIR& br) {
  uint32_t lo_id = kNoId;
  if (br.low_logic.has_value()) {
    SVPP_ASSIGN_OR_RETURN(lo_id, ctx.logic4s.Intern(*br.low_logic));
  }
  uint32_t hi_id = kNoId;
  if (br.high_logic.has_value()) {
    SVPP_ASSIGN_OR_RETURN(hi_id, ctx.logic4s.Intern(*br.high_logic));
  }
  const uint32_t fl =
      (br.is_range ? 1u : 0u) | (br.is_open_low ? 2u : 0u) | (br.is_open_high ? 4u : 0u);
  return ir_pack::BinRangeFb(br.low, br.high, lo_id, hi_id, fl);
}

Result<uint32_t> EmitCrossSelect(PackWriterCtx& ctx, const ir::CrossSelectExpr* expr) {
  static_assert(std::variant_size_v<decltype(ir::CrossSelectExpr::node)> == 3u,
                "Update IR pack covergroup writer when CrossSelectExpr changes");
  if (expr == nullptr) {
    return kNoId;
  }
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "CrossSelectExpr recursion limit exceeded in IR pack"));
  }
  return std::visit(
      [&](const auto& n) -> Result<uint32_t> {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CrossBinsofExpr>) {
          std::vector<ir_pack::BinRangeFb> rgs;
          rgs.reserve(n.intersect_ranges.size());
          for (const auto& rg : n.intersect_ranges) {
            SVPP_ASSIGN_OR_RETURN(auto br, PackBinRange(ctx, rg));
            rgs.push_back(br);
          }
          const uint32_t id = static_cast<uint32_t>(ctx.cross_selects.size());
          ctx.cross_selects.push_back(ir_pack::CreateCrossSelectFb(
              ctx.fbb, 1u, ctx.strings.Intern(n.coverpoint), ctx.strings.Intern(n.bin_name),
              n.has_intersect, ctx.fbb.CreateVectorOfStructs(rgs), 0u, kNoId, kNoId));
          return id;
        } else if constexpr (std::is_same_v<T, ir::CrossSelectNot>) {
          SVPP_ASSIGN_OR_RETURN(const uint32_t op_id, EmitCrossSelect(ctx, n.operand.get()));
          const uint32_t id = static_cast<uint32_t>(ctx.cross_selects.size());
          ctx.cross_selects.push_back(
              ir_pack::CreateCrossSelectFb(ctx.fbb, 2u, 0u, 0u, false, 0, 0u, op_id, kNoId));
          return id;
        } else if constexpr (std::is_same_v<T, ir::CrossSelectBinOp>) {
          SVPP_ASSIGN_OR_RETURN(const uint32_t l_id, EmitCrossSelect(ctx, n.lhs.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t r_id, EmitCrossSelect(ctx, n.rhs.get()));
          const uint32_t id = static_cast<uint32_t>(ctx.cross_selects.size());
          ctx.cross_selects.push_back(ir_pack::CreateCrossSelectFb(
              ctx.fbb, 3u, 0u, 0u, false, 0, static_cast<uint8_t>(n.op), l_id, r_id));
          return id;
        }
      },
      expr->node);
}

Result<uint32_t> EmitSvaSeqNode(PackWriterCtx& ctx, const ir::SvaSeqNode* n) {
  if (n == nullptr) {
    return kNoId;
  }
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "SvaSeqNode recursion limit exceeded in IR pack"));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t e_id, EmitExpr(ctx, n->expr.get()));
  SVPP_ASSIGN_OR_RETURN(const uint32_t l_id, EmitSvaSeqNode(ctx, n->lhs.get()));
  SVPP_ASSIGN_OR_RETURN(const uint32_t r_id, EmitSvaSeqNode(ctx, n->rhs.get()));
  std::vector<ir_pack::SvaLocalAssignFb> mis;
  mis.reserve(n->match_items.size());
  for (const auto& mi : n->match_items) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t rhs_id, EmitExpr(ctx, mi.rhs.get()));
    SVPP_ASSIGN_OR_RETURN(const uint32_t call_id, EmitStmt(ctx, mi.call_stmt.get()));
    mis.emplace_back(mi.local_slot, rhs_id, call_id,
                     mi.compound_op.has_value() ? static_cast<uint8_t>(*mi.compound_op) : 0u,
                     mi.compound_op.has_value() ? 1u : 0u, 0u);
  }
  const ir_pack::SvaClockEventFb ck(n->clock.sig.raw, static_cast<uint8_t>(n->clock.edge), 0u, 0u);
  const uint32_t id = static_cast<uint32_t>(ctx.sva_seqs.size());
  ctx.sva_seqs.push_back(ir_pack::CreateSvaSeqNodeFb(
      ctx.fbb, static_cast<uint8_t>(n->kind), e_id, l_id, r_id, n->min_val, n->max_val,
      static_cast<uint8_t>(n->repeat_kind), &ck, ctx.fbb.CreateVectorOfStructs(mis)));
  return id;
}

Result<uint32_t> EmitSvaPropNode(PackWriterCtx& ctx, const ir::SvaPropNode* n) {
  if (n == nullptr) {
    return kNoId;
  }
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "SvaPropNode recursion limit exceeded in IR pack"));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t seq_id, EmitSvaSeqNode(ctx, n->seq.get()));
  SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n->cond.get()));
  SVPP_ASSIGN_OR_RETURN(const uint32_t l_id, EmitSvaPropNode(ctx, n->lhs.get()));
  SVPP_ASSIGN_OR_RETURN(const uint32_t r_id, EmitSvaPropNode(ctx, n->rhs.get()));
  const ir_pack::SvaClockEventFb ck(n->clock.sig.raw, static_cast<uint8_t>(n->clock.edge), 0u, 0u);
  const uint8_t fl = static_cast<uint8_t>((n->is_strong ? 1u : 0u) | (n->has_range ? 2u : 0u));
  const uint32_t id = static_cast<uint32_t>(ctx.sva_props.size());
  ctx.sva_props.emplace_back(static_cast<uint8_t>(n->kind), fl, 0u, n->range_min, n->range_max,
                             seq_id, c_id, l_id, r_id, ck);
  return id;
}

}  // namespace

ir_pack::RandFieldDeclFb PackRandFieldDecl(PackWriterCtx& ctx, const ir::RandFieldDecl& f) {
  const uint8_t fl = static_cast<uint8_t>(
      (f.is_signed ? (1u << 0u) : 0u) | (f.is_array ? (1u << 1u) : 0u) |
      (f.is_dynamic_array ? (1u << 2u) : 0u) | (f.fixed_array_descending ? (1u << 3u) : 0u) |
      (f.elem_signed ? (1u << 4u) : 0u));
  return ir_pack::RandFieldDeclFb(f.fixed_array_lo, ctx.strings.Intern(f.name), f.field_index,
                                  f.width, f.fixed_array_size, f.elem_width,
                                  static_cast<uint8_t>(f.qual), fl, 0u, PackLoc(f.loc));
}

Result<uint32_t> EmitConstraintBlock(PackWriterCtx& ctx, const ir::ConstraintBlockIR& blk) {
  SVPP_ASSIGN_OR_RETURN(auto item_ids, EmitConstraintItemVec(ctx, blk.items));
  const uint32_t fl = (blk.is_soft ? 1u : 0u) | (blk.enabled_by_default ? 2u : 0u);
  const auto loc_fb = PackLoc(blk.loc);
  const uint32_t id = static_cast<uint32_t>(ctx.c_blocks.size());
  ctx.c_blocks.push_back(ir_pack::CreateConstraintBlockFb(ctx.fbb, ctx.strings.Intern(blk.name), fl,
                                                          ctx.fbb.CreateVector(item_ids), &loc_fb));
  return id;
}

Result<flatbuffers::Offset<ir_pack::ConstraintsSection>> BuildConstraintsSection(
    PackWriterCtx& ctx, const SimDesign& d) {
  std::vector<flatbuffers::Offset<ir_pack::ConstraintClassFb>> classes;
  classes.reserve(d.constraint_classes.size());
  for (const auto& cc : d.constraint_classes) {
    std::vector<ir_pack::RandFieldDeclFb> fields;
    fields.reserve(cc.fields.size());
    for (const auto& f : cc.fields) {
      fields.push_back(PackRandFieldDecl(ctx, f));
    }
    std::vector<uint32_t> blk_ids;
    blk_ids.reserve(cc.constraints.size());
    for (const auto& blk : cc.constraints) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t bid, EmitConstraintBlock(ctx, blk));
      blk_ids.push_back(bid);
    }
    classes.push_back(ir_pack::CreateConstraintClassFb(
        ctx.fbb, cc.class_id.raw, ctx.strings.Intern(cc.name),
        ctx.fbb.CreateVectorOfStructs(fields), ctx.fbb.CreateVector(blk_ids)));
  }

  return ir_pack::CreateConstraintsSection(
      ctx.fbb, ctx.fbb.CreateVectorOfStructs(ctx.c_hops),
      ctx.fbb.CreateVectorOfStructs(ctx.c_exprs), ctx.fbb.CreateVectorOfStructs(ctx.c_consts),
      ctx.fbb.CreateVectorOfStructs(ctx.c_var_refs), ctx.fbb.CreateVector(ctx.c_array_indices),
      ctx.fbb.CreateVector(ctx.c_array_sizes), ctx.fbb.CreateVectorOfStructs(ctx.c_array_reduces),
      ctx.fbb.CreateVectorOfStructs(ctx.c_unaries), ctx.fbb.CreateVectorOfStructs(ctx.c_binaries),
      ctx.fbb.CreateVectorOfStructs(ctx.c_ternaries), ctx.fbb.CreateVectorOfStructs(ctx.c_slices),
      ctx.fbb.CreateVectorOfStructs(ctx.c_casts), ctx.fbb.CreateVectorOfStructs(ctx.c_sysfuncs),
      ctx.fbb.CreateVector(ctx.c_insides), ctx.fbb.CreateVectorOfStructs(ctx.c_loop_folds),
      ctx.fbb.CreateVectorOfStructs(ctx.c_items), ctx.fbb.CreateVectorOfStructs(ctx.ci_exprs),
      ctx.fbb.CreateVector(ctx.ci_dists), ctx.fbb.CreateVector(ctx.ci_solve_orders),
      ctx.fbb.CreateVector(ctx.ci_implications), ctx.fbb.CreateVector(ctx.ci_if_elses),
      ctx.fbb.CreateVector(ctx.ci_uniques), ctx.fbb.CreateVector(ctx.ci_foreaches),
      ctx.fbb.CreateVector(ctx.c_blocks), ctx.fbb.CreateVector(classes));
}

Result<flatbuffers::Offset<ir_pack::CovergroupsSection>> BuildCovergroupsSection(
    PackWriterCtx& ctx, const SimDesign& d) {
  std::vector<flatbuffers::Offset<ir_pack::SimCovergroupFb>> cgs;
  cgs.reserve(d.covergroups.size());
  for (const auto& cg : d.covergroups) {
    std::vector<flatbuffers::Offset<ir_pack::CoverpointFb>> cps;
    cps.reserve(cg.spec.coverpoints.size());
    for (const auto& cp : cg.spec.coverpoints) {
      std::vector<flatbuffers::Offset<ir_pack::BinSpecFb>> bins;
      bins.reserve(cp.bins.size());
      for (const auto& b : cp.bins) {
        std::vector<ir_pack::BinRangeFb> rgs;
        rgs.reserve(b.ranges.size());
        for (const auto& rg : b.ranges) {
          SVPP_ASSIGN_OR_RETURN(auto br, PackBinRange(ctx, rg));
          rgs.push_back(br);
        }
        std::vector<ir_pack::WildcardPatternFb> wps;
        wps.reserve(b.wildcard_patterns.size());
        for (const auto& wp : b.wildcard_patterns) {
          wps.emplace_back(wp.value, wp.mask);
        }
        std::vector<flatbuffers::Offset<ir_pack::TransSeqFb>> trs;
        trs.reserve(b.transitions.size());
        for (const auto& tr : b.transitions) {
          std::vector<flatbuffers::Offset<ir_pack::TransStepFb>> steps;
          steps.reserve(tr.size());
          for (const auto& st : tr) {
            std::vector<ir_pack::BinRangeFb> vals;
            vals.reserve(st.values.size());
            for (const auto& v : st.values) {
              SVPP_ASSIGN_OR_RETURN(auto br, PackBinRange(ctx, v));
              vals.push_back(br);
            }
            steps.push_back(ir_pack::CreateTransStepFb(ctx.fbb, ctx.fbb.CreateVectorOfStructs(vals),
                                                       static_cast<uint8_t>(st.repeat), st.min_rep,
                                                       st.max_rep));
          }
          trs.push_back(ir_pack::CreateTransSeqFb(ctx.fbb, ctx.fbb.CreateVector(steps)));
        }
        const uint32_t bfl = (b.is_wildcard ? 1u : 0u) | (b.has_iff ? 2u : 0u);
        const auto bloc = PackLoc(b.loc);
        bins.push_back(ir_pack::CreateBinSpecFb(
            ctx.fbb, ctx.strings.Intern(b.name), static_cast<uint8_t>(b.kind), bfl, b.fixed_count,
            ctx.fbb.CreateVectorOfStructs(rgs), ctx.fbb.CreateVectorOfStructs(wps),
            ctx.fbb.CreateVector(trs), &bloc));
      }
      const uint32_t cpfl = (cp.is_signed ? 1u : 0u) | (cp.has_iff ? 2u : 0u);
      const auto cploc = PackLoc(cp.loc);
      cps.push_back(ir_pack::CreateCoverpointFb(
          ctx.fbb, ctx.strings.Intern(cp.name), cp.width, cpfl, ctx.fbb.CreateVector(bins),
          PackCovOptions(ctx, cp.options), PackCovOptions(ctx, cp.type_options), &cploc));
    }

    std::vector<flatbuffers::Offset<ir_pack::CrossFb>> crosses;
    crosses.reserve(cg.spec.crosses.size());
    for (const auto& cr : cg.spec.crosses) {
      std::vector<uint32_t> cpn_strs;
      cpn_strs.reserve(cr.coverpoints.size());
      for (const auto& cpn : cr.coverpoints) {
        cpn_strs.push_back(ctx.strings.Intern(cpn));
      }
      std::vector<flatbuffers::Offset<ir_pack::CrossBinSpecFb>> cbins;
      cbins.reserve(cr.bins.size());
      for (const auto& cb : cr.bins) {
        SVPP_ASSIGN_OR_RETURN(const uint32_t sel_id, EmitCrossSelect(ctx, cb.select.get()));
        const auto cbloc = PackLoc(cb.loc);
        cbins.push_back(ir_pack::CreateCrossBinSpecFb(ctx.fbb, ctx.strings.Intern(cb.name),
                                                      static_cast<uint8_t>(cb.kind), cb.has_iff,
                                                      sel_id, &cbloc));
      }
      const auto crloc = PackLoc(cr.loc);
      crosses.push_back(ir_pack::CreateCrossFb(
          ctx.fbb, ctx.strings.Intern(cr.name), ctx.fbb.CreateVector(cpn_strs), cr.has_iff,
          ctx.fbb.CreateVector(cbins), PackCovOptions(ctx, cr.options),
          PackCovOptions(ctx, cr.type_options), &crloc));
    }

    std::vector<ir_pack::SensitivityFb> evs;
    evs.reserve(cg.event_sensitivity.size());
    for (const auto& s : cg.event_sensitivity) {
      SVPP_ASSIGN_OR_RETURN(auto sfb, PackSensitivity(ctx, s));
      evs.push_back(sfb);
    }
    std::vector<flatbuffers::Offset<ir_pack::LocalSlotMetaFb>> sargs;
    sargs.reserve(cg.sample_arg_slots.size());
    for (const auto& lm : cg.sample_arg_slots) {
      SVPP_ASSIGN_OR_RETURN(auto lfb, PackLocalSlotMeta(ctx, lm));
      sargs.push_back(lfb);
    }
    std::vector<flatbuffers::Offset<ir_pack::CoverpointRuntimeFb>> rcps;
    rcps.reserve(cg.runtime_coverpoints.size());
    for (const auto& rcp : cg.runtime_coverpoints) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t e_id, EmitExpr(ctx, rcp.expr.get()));
      SVPP_ASSIGN_OR_RETURN(const uint32_t iff_id, EmitExpr(ctx, rcp.iff_expr.get()));
      std::vector<uint32_t> biffs;
      biffs.reserve(rcp.bin_iff_exprs.size());
      for (const auto& bie : rcp.bin_iff_exprs) {
        SVPP_ASSIGN_OR_RETURN(const uint32_t bid, EmitExpr(ctx, bie.get()));
        biffs.push_back(bid);
      }
      rcps.push_back(ir_pack::CreateCoverpointRuntimeFb(ctx.fbb, ctx.strings.Intern(rcp.name),
                                                        rcp.width, rcp.is_signed, e_id, iff_id,
                                                        ctx.fbb.CreateVector(biffs)));
    }
    std::vector<flatbuffers::Offset<ir_pack::CrossRuntimeFb>> rcrs;
    rcrs.reserve(cg.runtime_crosses.size());
    for (const auto& rcr : cg.runtime_crosses) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t iff_id, EmitExpr(ctx, rcr.iff_expr.get()));
      std::vector<uint32_t> biffs;
      biffs.reserve(rcr.bin_iff_exprs.size());
      for (const auto& bie : rcr.bin_iff_exprs) {
        SVPP_ASSIGN_OR_RETURN(const uint32_t bid, EmitExpr(ctx, bie.get()));
        biffs.push_back(bid);
      }
      rcrs.push_back(ir_pack::CreateCrossRuntimeFb(ctx.fbb, ctx.strings.Intern(rcr.name), iff_id,
                                                   ctx.fbb.CreateVector(biffs)));
    }
    const auto sloc = PackLoc(cg.spec.loc);
    cgs.push_back(ir_pack::CreateSimCovergroupFb(
        ctx.fbb, cg.id, ctx.strings.Intern(cg.name), cg.owner_scope.raw, cg.owner_class.raw,
        ctx.strings.Intern(cg.spec.name), PackCovOptions(ctx, cg.spec.options),
        PackCovOptions(ctx, cg.spec.type_options), ctx.fbb.CreateVector(cps),
        ctx.fbb.CreateVector(crosses), &sloc, ctx.fbb.CreateVectorOfStructs(evs),
        ctx.fbb.CreateVector(sargs), ctx.fbb.CreateVector(rcps), ctx.fbb.CreateVector(rcrs)));
  }

  std::vector<std::pair<std::string_view, uint32_t>> by_name;
  by_name.reserve(d.covergroup_by_name.size());
  for (const auto& [k, v] : d.covergroup_by_name) {
    by_name.emplace_back(k, v);
  }
  std::sort(by_name.begin(), by_name.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<ir_pack::StrU32PairFb> by_name_fb;
  by_name_fb.reserve(by_name.size());
  for (const auto& [k, v] : by_name) {
    by_name_fb.emplace_back(ctx.strings.Intern(k), v);
  }

  return ir_pack::CreateCovergroupsSection(ctx.fbb, ctx.fbb.CreateVector(ctx.cross_selects),
                                           ctx.fbb.CreateVector(cgs),
                                           ctx.fbb.CreateVectorOfStructs(by_name_fb));
}

Result<flatbuffers::Offset<ir_pack::SvaSection>> BuildSvaSection(PackWriterCtx& ctx,
                                                                 const SimDesign& d) {
  std::vector<flatbuffers::Offset<ir_pack::SimConcurrentAssertFb>> asserts;
  asserts.reserve(d.assertions.size());
  for (const auto& a : d.assertions) {
    std::vector<ir_pack::SvaClockEventFb> ecs;
    ecs.reserve(a.extra_clocks.size());
    for (const auto& ck : a.extra_clocks) {
      ecs.emplace_back(ck.sig.raw, static_cast<uint8_t>(ck.edge), 0u, 0u);
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t dis_id, EmitExpr(ctx, a.disable_iff.get()));
    std::vector<uint32_t> dsigs;
    dsigs.reserve(a.disable_signals.size());
    for (SignalId sid : a.disable_signals) {
      dsigs.push_back(sid.raw);
    }
    std::vector<uint32_t> asigs;
    asigs.reserve(a.async_abort_signals.size());
    for (SignalId sid : a.async_abort_signals) {
      asigs.push_back(sid.raw);
    }
    std::vector<ir_pack::SvaSeqStepFb> ant;
    ant.reserve(a.antecedent.size());
    for (const auto& st : a.antecedent) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t eid, EmitExpr(ctx, st.expr.get()));
      ant.emplace_back(st.min_delay, st.max_delay, eid);
    }
    std::vector<ir_pack::SvaSeqStepFb> con;
    con.reserve(a.consequent.size());
    for (const auto& st : a.consequent) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t eid, EmitExpr(ctx, st.expr.get()));
      con.emplace_back(st.min_delay, st.max_delay, eid);
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t prop_id, EmitSvaPropNode(ctx, a.root_prop.get()));
    SVPP_ASSIGN_OR_RETURN(const uint32_t evseq_id, EmitSvaSeqNode(ctx, a.event_sequence.get()));
    std::vector<flatbuffers::Offset<ir_pack::LocalSlotMetaFb>> lvs;
    lvs.reserve(a.local_vars.size());
    for (const auto& lm : a.local_vars) {
      SVPP_ASSIGN_OR_RETURN(auto lfb, PackLocalSlotMeta(ctx, lm));
      lvs.push_back(lfb);
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t p_id, EmitStmt(ctx, a.pass_stmt.get()));
    SVPP_ASSIGN_OR_RETURN(const uint32_t f_id, EmitStmt(ctx, a.fail_stmt.get()));
    const auto aloc = PackLoc(a.loc);
    asserts.push_back(ir_pack::CreateSimConcurrentAssertFb(
        ctx.fbb, a.id, ctx.strings.Intern(a.label), ctx.strings.Intern(a.hier_scope_path),
        a.scope.raw, static_cast<uint8_t>(a.kind), a.is_expect, a.clock_sig.raw,
        static_cast<uint8_t>(a.clock_edge), ctx.fbb.CreateVectorOfStructs(ecs), dis_id,
        ctx.fbb.CreateVector(dsigs), ctx.fbb.CreateVector(asigs),
        static_cast<uint8_t>(a.implication), ctx.fbb.CreateVectorOfStructs(ant),
        ctx.fbb.CreateVectorOfStructs(con), prop_id, evseq_id, ctx.fbb.CreateVector(lvs), p_id,
        f_id, &aloc));
  }
  return ir_pack::CreateSvaSection(ctx.fbb, ctx.fbb.CreateVector(ctx.sva_seqs),
                                   ctx.fbb.CreateVectorOfStructs(ctx.sva_props),
                                   ctx.fbb.CreateVector(asserts));
}

}  // namespace svpp::ir::ir_cache_detail
