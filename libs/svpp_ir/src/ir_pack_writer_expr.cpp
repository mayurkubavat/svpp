// =============================================================================
// svpp_ir/src/ir_pack_writer_expr.cpp — Flat Expr, Lvalue & %p Arena Writer
// =============================================================================

/// @file ir_pack_writer_expr.cpp
/// @brief Deterministic FlatBuffers SoA arena writer for `BitSliceTarget`,
///        `FormatPrintInfo`, `PrintFieldInfo`, all 8 `IrLvalue` alternatives,
///        all 31 `IrExprVariant` alternatives, and `RandomizeIrExpr`.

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

Result<uint32_t> EmitSliceStage(PackWriterCtx& ctx, const ir::BitSliceTarget& sl, uint32_t depth) {
  if (depth > kMaxSliceParentDepth) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "BitSliceTarget parent chain exceeds max depth"));
  }
  uint32_t parent_id = kNoId;
  if (sl.parent != nullptr) {
    SVPP_ASSIGN_OR_RETURN(parent_id, EmitSliceStage(ctx, *sl.parent, depth + 1u));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t lsb_expr_id, EmitExpr(ctx, sl.lsb_expr.get()));
  const uint32_t id = static_cast<uint32_t>(ctx.bit_slices.size());
  ctx.bit_slices.emplace_back(parent_id, sl.lsb, sl.width, lsb_expr_id);
  return id;
}

Result<uint32_t> EmitPrintField(PackWriterCtx& ctx, const ir::PrintFieldInfo& pf) {
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "PrintFieldInfo recursion limit exceeded in IR pack"));
  }
  std::vector<uint32_t> sub_ids;
  sub_ids.reserve(pf.sub_fields.size());
  for (const auto& sf : pf.sub_fields) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t sid, EmitPrintField(ctx, sf));
    sub_ids.push_back(sid);
  }
  const uint32_t flags = (pf.is_signed ? (1u << 0u) : 0u) | (pf.four_state ? (1u << 1u) : 0u) |
                         (pf.is_real ? (1u << 2u) : 0u) | (pf.is_string ? (1u << 3u) : 0u) |
                         (pf.is_void ? (1u << 4u) : 0u);
  const uint32_t id = static_cast<uint32_t>(ctx.print_fields.size());
  ctx.print_fields.push_back(ir_pack::CreatePrintFieldFb(
      ctx.fbb, ctx.strings.Intern(pf.name), pf.lsb_offset, pf.width, flags, pf.enum_id.has_value(),
      pf.enum_id.value_or(0u), ctx.fbb.CreateVector(sub_ids)));
  return id;
}

Result<uint32_t> EmitFormatPrint(PackWriterCtx& ctx, const ir::FormatPrintInfo* fp) {
  if (fp == nullptr) {
    return kNoId;
  }
  std::vector<uint32_t> member_ids;
  member_ids.reserve(fp->members.size());
  for (const auto& m : fp->members) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t mid, EmitPrintField(ctx, m));
    member_ids.push_back(mid);
  }
  const uint32_t id = static_cast<uint32_t>(ctx.format_prints.size());
  ctx.format_prints.push_back(ir_pack::CreateFormatPrintFb(
      ctx.fbb, static_cast<uint8_t>(fp->kind), fp->tag_lsb, fp->tag_width, fp->enum_id.has_value(),
      fp->enum_id.value_or(0u), fp->array_id.raw, static_cast<uint8_t>(fp->hvl_kind),
      fp->elem_is_string, fp->elem_is_real, fp->elem_enum_id.has_value(),
      fp->elem_enum_id.value_or(0u), ctx.fbb.CreateVector(member_ids)));
  return id;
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

Result<uint32_t> EmitBitSlice(PackWriterCtx& ctx, const ir::OptionalBox<ir::BitSliceTarget>& sl) {
  if (!sl.has_value()) {
    return kNoId;
  }
  return EmitSliceStage(ctx, *sl, 0u);
}

Result<uint32_t> EmitLvalue(PackWriterCtx& ctx, const ir::IrLvalue& lv) {
  static_assert(std::variant_size_v<decltype(ir::IrLvalue::target)> == 8u,
                "Update IR pack lvalue writer when IrLvalue::target changes");
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack lvalue recursion limit exceeded"));
  }

  uint8_t kind = 0u;
  uint32_t payload_idx = 0u;
  const Status st = std::visit(
      [&](const auto& t) -> Status {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          kind = 0u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t sl_id, EmitBitSlice(ctx, t.slice));
          uint32_t ck_id = kNoId;
          if (t.clocking != nullptr) {
            ck_id = static_cast<uint32_t>(ctx.clocking_drives.size());
            ctx.clocking_drives.emplace_back(t.clocking->skew, t.clocking->block_id.value_or(0u),
                                             t.clocking->net_id.raw, t.clocking->net_driver.raw,
                                             t.clocking->block_id.has_value() ? 1u : 0u, 0u, 0u);
          }
          payload_idx = static_cast<uint32_t>(ctx.lval_signals.size());
          ctx.lval_signals.emplace_back(t.signal.raw, sl_id, ck_id);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (t == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null ArrayLval in IR pack"));
          }
          kind = 1u;
          SVPP_ASSIGN_OR_RETURN(auto idx_ids, EmitExprVec(ctx, t->indices));
          SVPP_ASSIGN_OR_RETURN(const uint32_t sl_id, EmitBitSlice(ctx, t->slice));
          payload_idx = static_cast<uint32_t>(ctx.lval_arrays.size());
          ctx.lval_arrays.push_back(ir_pack::CreateLvalArrayFb(
              ctx.fbb, t->array.raw, ctx.fbb.CreateVector(idx_ids), sl_id));
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          kind = 2u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t sl_id, EmitBitSlice(ctx, t.slice));
          const uint32_t fl = (t.is_signed ? 1u : 0u) | (t.four_state ? 2u : 0u);
          payload_idx = static_cast<uint32_t>(ctx.lval_locals.size());
          ctx.lval_locals.emplace_back(t.slot, t.width, fl, sl_id);
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          kind = 3u;
          std::vector<uint32_t> part_ids;
          part_ids.reserve(t.parts.size());
          for (const auto& p : t.parts) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t pid, EmitLvalue(ctx, p));
            part_ids.push_back(pid);
          }
          payload_idx = static_cast<uint32_t>(ctx.lval_concats.size());
          ctx.lval_concats.push_back(
              ir_pack::CreateLvalConcatFb(ctx.fbb, ctx.fbb.CreateVector(part_ids)));
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
          kind = 4u;
          payload_idx = static_cast<uint32_t>(ctx.lval_array_refs.size());
          ctx.lval_array_refs.emplace_back(t.array.raw);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlIndexLval>>) {
          if (t == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null HvlIndexLval in IR pack"));
          }
          kind = 5u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t h_id, EmitExpr(ctx, t->handle_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t k_id, EmitExpr(ctx, t->key_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t sl_id, EmitBitSlice(ctx, t->slice));
          const uint8_t fl = static_cast<uint8_t>((t->local_slot.has_value() ? 1u : 0u) |
                                                  (t->elem_is_real ? 2u : 0u));
          payload_idx = static_cast<uint32_t>(ctx.lval_hvl_indices.size());
          ctx.lval_hvl_indices.emplace_back(t->handle_sig.raw, t->local_slot.value_or(0u), h_id,
                                            k_id, sl_id, static_cast<uint8_t>(t->kind), fl, 0u);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ObjFieldLval>>) {
          if (t == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null ObjFieldLval in IR pack"));
          }
          kind = 6u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t obj_id, EmitExpr(ctx, t->obj_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t sl_id, EmitBitSlice(ctx, t->slice));
          payload_idx = static_cast<uint32_t>(ctx.lval_obj_fields.size());
          ctx.lval_obj_fields.emplace_back(t->clocking_skew, obj_id,
                                           ctx.strings.Intern(t->field_name),
                                           ctx.strings.Intern(t->clocking_name), sl_id);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
          if (t == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null StreamLval in IR pack"));
          }
          kind = 7u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t sse_id, EmitExpr(ctx, t->slice_size_expr.get()));
          std::vector<ir_pack::StreamLvalItemFb> items;
          items.reserve(t->items.size());
          for (const auto& it : t->items) {
            uint32_t sub_lv = kNoId;
            if (it.lval != nullptr) {
              SVPP_ASSIGN_OR_RETURN(sub_lv, EmitLvalue(ctx, *it.lval));
            }
            const uint8_t fl =
                static_cast<uint8_t>((it.elem_signed ? 1u : 0u) | (it.elem_is_string ? 2u : 0u));
            items.emplace_back(sub_lv, it.fixed_array.raw, it.elem_width,
                               static_cast<uint8_t>(it.hvl_kind), fl, 0u);
          }
          payload_idx = static_cast<uint32_t>(ctx.lval_streams.size());
          ctx.lval_streams.push_back(ir_pack::CreateLvalStreamFb(
              ctx.fbb, t->is_left, t->slice_size, sse_id, ctx.fbb.CreateVectorOfStructs(items)));
        }
        return OkStatus();
      },
      lv.target);
  SVPP_RETURN_IF_ERROR(st);

  const uint8_t flags = static_cast<uint8_t>((lv.is_signed ? 1u : 0u) | (lv.four_state ? 2u : 0u) |
                                             (lv.is_real ? 4u : 0u));
  const uint32_t id = static_cast<uint32_t>(ctx.lvals.size());
  ctx.lvals.emplace_back(kind, flags, static_cast<uint8_t>(lv.hvl_kind), 0u, payload_idx, lv.width,
                         lv.class_id.raw, lv.covergroup_id.raw, lv.enum_id.raw);
  return id;
}

Result<uint32_t> EmitRandomizePayload(PackWriterCtx& ctx, const ir::RandomizeIrExpr& n) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t recv_id, EmitExpr(ctx, n.receiver.get()));
  std::vector<uint32_t> only_fields;
  only_fields.reserve(n.only_fields.size());
  for (const auto& f : n.only_fields) {
    only_fields.push_back(ctx.strings.Intern(f));
  }
  std::vector<uint32_t> std_targets;
  std_targets.reserve(n.std_targets.size());
  for (const auto& lv : n.std_targets) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t lid, EmitLvalue(ctx, lv));
    std_targets.push_back(lid);
  }
  std::vector<uint32_t> std_target_names;
  std_target_names.reserve(n.std_target_names.size());
  for (const auto& nm : n.std_target_names) {
    std_target_names.push_back(ctx.strings.Intern(nm));
  }
  std::vector<ir_pack::RandFieldDeclFb> decls;
  decls.reserve(n.std_target_decls.size());
  for (const auto& fd : n.std_target_decls) {
    decls.push_back(PackRandFieldDecl(ctx, fd));
  }
  uint32_t ic_id = kNoId;
  if (n.inline_constraint.has_value()) {
    SVPP_ASSIGN_OR_RETURN(ic_id, EmitConstraintBlock(ctx, *n.inline_constraint));
  }
  std::vector<ir_pack::CapturedStatePairFb> caps;
  caps.reserve(n.captured_state.size());
  for (const auto& [cname, cexpr] : n.captured_state) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t eid, EmitExpr(ctx, cexpr.get()));
    caps.emplace_back(ctx.strings.Intern(cname), eid);
  }
  const uint32_t id = static_cast<uint32_t>(ctx.expr_randomizes.size());
  ctx.expr_randomizes.push_back(ir_pack::CreateRandomizePayloadFb(
      ctx.fbb, n.is_std_randomize, n.check_only, recv_id, ctx.fbb.CreateVector(only_fields),
      ctx.fbb.CreateVector(std_targets), ctx.fbb.CreateVector(std_target_names),
      ctx.fbb.CreateVectorOfStructs(decls), ic_id, ctx.fbb.CreateVectorOfStructs(caps)));
  return id;
}

Result<uint32_t> EmitExpr(PackWriterCtx& ctx, const ir::IrExpr* expr) {
  static_assert(std::variant_size_v<ir::IrExprVariant> == 31u,
                "Update IR pack expr writer when IrExprVariant changes");
  if (expr == nullptr) {
    return kNoId;
  }
  PackWriteDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR pack expr recursion limit exceeded"));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t fp_id, EmitFormatPrint(ctx, expr->format_print.get()));

  uint8_t kind = 0u;
  uint32_t payload_idx = 0u;
  const Status st = std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          kind = 1u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t lid, ctx.logic4s.Intern(n.value));
          const uint8_t fl =
              static_cast<uint8_t>((n.is_unsized_fill ? 1u : 0u) | (n.is_real ? 2u : 0u));
          payload_idx = static_cast<uint32_t>(ctx.expr_consts.size());
          ctx.expr_consts.emplace_back(lid, static_cast<uint8_t>(n.fill_bit), fl, 0u);
        } else if constexpr (std::is_same_v<T, ir::StringConstExpr>) {
          kind = 2u;
          payload_idx = static_cast<uint32_t>(ctx.expr_string_consts.size());
          ctx.expr_string_consts.emplace_back(ctx.strings.Intern(n.value));
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          kind = 3u;
          payload_idx = static_cast<uint32_t>(ctx.expr_signal_reads.size());
          ctx.expr_signal_reads.emplace_back(n.signal.raw);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          kind = 4u;
          SVPP_ASSIGN_OR_RETURN(auto idx_ids, EmitExprVec(ctx, n.indices));
          payload_idx = static_cast<uint32_t>(ctx.expr_array_reads.size());
          ctx.expr_array_reads.push_back(
              ir_pack::CreateExprArrayReadFb(ctx.fbb, n.array.raw, ctx.fbb.CreateVector(idx_ids)));
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          kind = 5u;
          payload_idx = static_cast<uint32_t>(ctx.expr_local_reads.size());
          ctx.expr_local_reads.emplace_back(n.slot, n.width,
                                            (n.is_signed ? 1u : 0u) | (n.four_state ? 2u : 0u));
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          kind = 6u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t op_id, EmitExpr(ctx, n.operand.get()));
          uint32_t lv_id = kNoId;
          if (n.incdec_lval != nullptr) {
            SVPP_ASSIGN_OR_RETURN(lv_id, EmitLvalue(ctx, *n.incdec_lval));
          }
          payload_idx = static_cast<uint32_t>(ctx.expr_unaries.size());
          ctx.expr_unaries.emplace_back(static_cast<uint8_t>(n.op), 0u, 0u, op_id, lv_id);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          kind = 7u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t l_id, EmitExpr(ctx, n.lhs.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t r_id, EmitExpr(ctx, n.rhs.get()));
          payload_idx = static_cast<uint32_t>(ctx.expr_binaries.size());
          ctx.expr_binaries.emplace_back(static_cast<uint8_t>(n.op), 0u, 0u, l_id, r_id);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          kind = 8u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n.cond.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t t_id, EmitExpr(ctx, n.then_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t e_id, EmitExpr(ctx, n.else_expr.get()));
          payload_idx = static_cast<uint32_t>(ctx.expr_ternaries.size());
          ctx.expr_ternaries.emplace_back(c_id, t_id, e_id);
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          kind = 9u;
          SVPP_ASSIGN_OR_RETURN(auto p_ids, EmitExprVec(ctx, n.parts));
          payload_idx = static_cast<uint32_t>(ctx.expr_concats.size());
          ctx.expr_concats.push_back(
              ir_pack::CreateExprConcatFb(ctx.fbb, ctx.fbb.CreateVector(p_ids)));
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          kind = 10u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t dc_id, EmitExpr(ctx, n.dyn_count.get()));
          SVPP_ASSIGN_OR_RETURN(auto p_ids, EmitExprVec(ctx, n.parts));
          payload_idx = static_cast<uint32_t>(ctx.expr_replicates.size());
          ctx.expr_replicates.push_back(
              ir_pack::CreateExprReplicateFb(ctx.fbb, n.count, dc_id, ctx.fbb.CreateVector(p_ids)));
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          kind = 11u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t b_id, EmitExpr(ctx, n.base.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t l_id, EmitExpr(ctx, n.lsb_expr.get()));
          uint32_t tc_id = kNoId;
          if (n.tag_check != nullptr) {
            tc_id = static_cast<uint32_t>(ctx.tag_checks.size());
            ctx.tag_checks.emplace_back(n.tag_check->tag_lsb, n.tag_check->tag_width,
                                        n.tag_check->expected,
                                        ctx.strings.Intern(n.tag_check->member));
          }
          const uint8_t fl = static_cast<uint8_t>(
              (n.result_signed ? (1u << 0u) : 0u) | (n.base_descending ? (1u << 1u) : 0u) |
              (n.raw_zero_based ? (1u << 2u) : 0u) | (n.is_real ? (1u << 3u) : 0u) |
              (n.is_string ? (1u << 4u) : 0u) | (n.four_state ? (1u << 5u) : 0u));
          payload_idx = static_cast<uint32_t>(ctx.expr_slices.size());
          ctx.expr_slices.emplace_back(b_id, l_id, n.width, n.base_lsb, n.index_offset, tc_id,
                                       static_cast<uint8_t>(n.hvl_kind), fl, 0u);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          kind = 12u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t op_id, EmitExpr(ctx, n.operand.get()));
          const uint32_t fl =
              (n.target_signed.has_value() ? (1u << 0u) : 0u) |
              (n.target_signed.value_or(false) ? (1u << 1u) : 0u) | (n.to_real ? (1u << 2u) : 0u) |
              (n.to_string ? (1u << 3u) : 0u) | (n.to_string_id ? (1u << 4u) : 0u) |
              (n.from_real_to_int ? (1u << 5u) : 0u) | (n.to_two_state ? (1u << 6u) : 0u) |
              (n.self_determined_operand ? (1u << 7u) : 0u);
          payload_idx = static_cast<uint32_t>(ctx.expr_casts.size());
          ctx.expr_casts.emplace_back(n.target_width, op_id, fl);
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          kind = 13u;
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n.args));
          SVPP_ASSIGN_OR_RETURN(auto lv_ids, EmitOptLvalVec(ctx, n.arg_lvals));
          payload_idx = static_cast<uint32_t>(ctx.expr_sysfuncs.size());
          ctx.expr_sysfuncs.push_back(ir_pack::CreateExprSysFuncFb(
              ctx.fbb, static_cast<uint8_t>(n.kind), ctx.fbb.CreateVector(a_ids),
              ctx.fbb.CreateVector(lv_ids), n.array_target.raw, n.clock_sig.raw,
              static_cast<uint8_t>(n.clock_edge)));
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          kind = 14u;
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n.args));
          SVPP_ASSIGN_OR_RETURN(auto lv_ids, EmitOptLvalVec(ctx, n.arg_lvals));
          payload_idx = static_cast<uint32_t>(ctx.expr_funccalls.size());
          ctx.expr_funccalls.push_back(ir_pack::CreateExprFuncCallFb(
              ctx.fbb, n.subprogram_id, n.preserve_this, ctx.fbb.CreateVector(a_ids),
              ctx.fbb.CreateVector(lv_ids)));
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          kind = 15u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t v_id, EmitExpr(ctx, n.value.get()));
          std::vector<ir_pack::InsideRangeFb> rgs;
          rgs.reserve(n.ranges.size());
          for (const auto& rg : n.ranges) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t lo, EmitExpr(ctx, rg.low.get()));
            SVPP_ASSIGN_OR_RETURN(const uint32_t hi, EmitExpr(ctx, rg.high.get()));
            const uint32_t fl = (rg.is_tol_plus_minus ? 1u : 0u) | (rg.is_tol_plus_pct ? 2u : 0u);
            rgs.emplace_back(lo, hi, fl);
          }
          payload_idx = static_cast<uint32_t>(ctx.expr_insides.size());
          ctx.expr_insides.push_back(
              ir_pack::CreateExprInsideFb(ctx.fbb, v_id, ctx.fbb.CreateVectorOfStructs(rgs)));
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          if (n.lhs == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null AssignmentIrExpr lhs"));
          }
          kind = 16u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t lv_id, EmitLvalue(ctx, *n.lhs));
          SVPP_ASSIGN_OR_RETURN(const uint32_t rhs_id, EmitExpr(ctx, n.rhs.get()));
          payload_idx = static_cast<uint32_t>(ctx.expr_assigns.size());
          ctx.expr_assigns.emplace_back(lv_id, rhs_id);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
          if (n == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null HvlNewIrExpr in IR pack"));
          }
          kind = 17u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t sz_id, EmitExpr(ctx, n->size_or_bound.get()));
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n->args));
          std::vector<uint8_t> ehk;
          ehk.reserve(n->elem_handle_kinds.size());
          for (ir::HvlKind hk : n->elem_handle_kinds) {
            ehk.push_back(static_cast<uint8_t>(hk));
          }
          uint32_t def_lid = kNoId;
          if (n->elem_default_val.has_value()) {
            SVPP_ASSIGN_OR_RETURN(def_lid, ctx.logic4s.Intern(*n->elem_default_val));
          }
          const uint32_t fl =
              (n->elem_signed ? (1u << 0u) : 0u) | (n->elem_four_state ? (1u << 1u) : 0u) |
              (n->elem_is_string ? (1u << 2u) : 0u) | (n->elem_is_handle ? (1u << 3u) : 0u) |
              (n->is_shallow_copy ? (1u << 4u) : 0u) |
              (n->fixed_index_descending ? (1u << 5u) : 0u);
          payload_idx = static_cast<uint32_t>(ctx.expr_hvl_news.size());
          ctx.expr_hvl_news.push_back(ir_pack::CreateExprHvlNewFb(
              ctx.fbb, static_cast<uint8_t>(n->kind), n->class_id.raw, n->covergroup_id.has_value(),
              n->covergroup_id.value_or(0u), ctx.strings.Intern(n->inst_name), sz_id,
              ctx.fbb.CreateVector(a_ids), n->elem_width, fl, static_cast<uint8_t>(n->elem_kind),
              n->elem_max_bound, ctx.fbb.CreateVector(n->elem_handle_offsets),
              ctx.fbb.CreateVector(ehk), def_lid, n->default_arg_mask, n->fixed_index_lo));
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          if (n == nullptr) {
            return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct,
                                               "null HvlMethodCallIrExpr in IR pack"));
          }
          kind = 18u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t r_id, EmitExpr(ctx, n->receiver.get()));
          SVPP_ASSIGN_OR_RETURN(auto a_ids, EmitExprVec(ctx, n->args));
          SVPP_ASSIGN_OR_RETURN(auto lv_ids, EmitOptLvalVec(ctx, n->arg_lvals));
          payload_idx = static_cast<uint32_t>(ctx.expr_hvl_method_calls.size());
          ctx.expr_hvl_method_calls.push_back(ir_pack::CreateExprHvlMethodCallFb(
              ctx.fbb, r_id, ctx.strings.Intern(n->method), ctx.fbb.CreateVector(a_ids),
              ctx.fbb.CreateVector(lv_ids), n->default_arg_mask,
              n->static_subprogram_id.has_value(), n->static_subprogram_id.value_or(0u)));
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          kind = 19u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t h_id, EmitExpr(ctx, n.handle_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t k_id, EmitExpr(ctx, n.key_expr.get()));
          const uint8_t fl = static_cast<uint8_t>((n.local_slot.has_value() ? 1u : 0u) |
                                                  (n.elem_is_real ? 2u : 0u));
          payload_idx = static_cast<uint32_t>(ctx.expr_hvl_index_reads.size());
          ctx.expr_hvl_index_reads.emplace_back(n.handle_sig.raw, n.local_slot.value_or(0u), h_id,
                                                k_id, static_cast<uint8_t>(n.kind),
                                                static_cast<uint8_t>(n.elem_kind), fl, 0u);
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          kind = 20u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t o_id, EmitExpr(ctx, n.obj_expr.get()));
          payload_idx = static_cast<uint32_t>(ctx.expr_obj_field_reads.size());
          ctx.expr_obj_field_reads.emplace_back(
              n.input_skew, o_id, ctx.strings.Intern(n.field_name),
              ctx.strings.Intern(n.clocking_name), n.preponed_sample ? 1u : 0u);
        } else if constexpr (std::is_same_v<T, ir::ThisIrExpr>) {
          kind = 21u;
        } else if constexpr (std::is_same_v<T, ir::NullIrExpr>) {
          kind = 22u;
        } else if constexpr (std::is_same_v<T, ir::DollarIrExpr>) {
          kind = 23u;
        } else if constexpr (std::is_same_v<T, ir::ScopeHandleIrExpr>) {
          kind = 24u;
          payload_idx = static_cast<uint32_t>(ctx.expr_scope_handles.size());
          ctx.expr_scope_handles.emplace_back(n.interface_scope.raw);
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          kind = 25u;
          std::vector<uint32_t> sc_ids;
          sc_ids.reserve(n.elem_scopes.size());
          for (ScopeId sc : n.elem_scopes) {
            sc_ids.push_back(sc.raw);
          }
          SVPP_ASSIGN_OR_RETURN(const uint32_t ix_id, EmitExpr(ctx, n.index_expr.get()));
          payload_idx = static_cast<uint32_t>(ctx.expr_scope_array_indices.size());
          ctx.expr_scope_array_indices.push_back(ir_pack::CreateExprScopeArrayIndexFb(
              ctx.fbb, n.left, n.right, ctx.fbb.CreateVector(sc_ids), ix_id));
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::RandomizeIrExpr>>) {
          if (n == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null RandomizeIrExpr in IR pack"));
          }
          kind = 26u;
          SVPP_ASSIGN_OR_RETURN(payload_idx, EmitRandomizePayload(ctx, *n));
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrExpr>) {
          kind = 27u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t o_id, EmitExpr(ctx, n.obj_expr.get()));
          payload_idx = static_cast<uint32_t>(ctx.expr_crv_modes.size());
          ctx.expr_crv_modes.emplace_back(o_id, ctx.strings.Intern(n.target_name),
                                          n.is_constraint_mode ? 1u : 0u, 0u, 0u);
        } else if constexpr (std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
          kind = 28u;
          payload_idx = static_cast<uint32_t>(ctx.expr_cov_type_queries.size());
          ctx.expr_cov_type_queries.emplace_back(ctx.strings.Intern(n.covergroup_type));
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          kind = 29u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t sse_id, EmitExpr(ctx, n.slice_size_expr.get()));
          std::vector<ir_pack::StreamExprItemFb> items;
          items.reserve(n.items.size());
          for (const auto& it : n.items) {
            SVPP_ASSIGN_OR_RETURN(const uint32_t e_id, EmitExpr(ctx, it.expr.get()));
            items.emplace_back(e_id, it.fixed_array.raw, it.elem_width,
                               static_cast<uint8_t>(it.hvl_kind), it.elem_is_string ? 1u : 0u, 0u);
          }
          payload_idx = static_cast<uint32_t>(ctx.expr_streams.size());
          ctx.expr_streams.push_back(ir_pack::CreateExprStreamFb(
              ctx.fbb, n.is_left, n.slice_size, sse_id, ctx.fbb.CreateVectorOfStructs(items)));
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          kind = 30u;
          SVPP_ASSIGN_OR_RETURN(const uint32_t c_id, EmitExpr(ctx, n.collection_expr.get()));
          SVPP_ASSIGN_OR_RETURN(const uint32_t w_id, EmitExpr(ctx, n.with_expr.get()));
          const uint8_t fl =
              static_cast<uint8_t>((n.elem_signed ? 1u : 0u) | (n.elem_is_string ? 2u : 0u) |
                                   (n.index_is_string ? 4u : 0u));
          payload_idx = static_cast<uint32_t>(ctx.expr_array_methods.size());
          ctx.expr_array_methods.emplace_back(
              static_cast<uint8_t>(n.kind), static_cast<uint8_t>(n.collection_kind), fl, 0u,
              n.fixed_array.raw, c_id, n.elem_width, n.item_slot, n.index_slot, w_id);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>) {
          if (n == nullptr) {
            return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct,
                                               "null CollectionLitIrExpr in IR pack"));
          }
          kind = 31u;
          std::vector<uint8_t> ehk;
          ehk.reserve(n->elem_handle_kinds.size());
          for (ir::HvlKind hk : n->elem_handle_kinds) {
            ehk.push_back(static_cast<uint8_t>(hk));
          }
          std::vector<ir_pack::OptI64Fb> akeys;
          akeys.reserve(n->assoc_keys.size());
          for (const auto& k : n->assoc_keys) {
            akeys.emplace_back(k.value_or(0), k.has_value() ? 1u : 0u, 0u, 0u, 0u);
          }
          std::vector<uint32_t> ask;
          ask.reserve(n->assoc_str_keys.size());
          for (const auto& sk : n->assoc_str_keys) {
            ask.push_back(sk.has_value() ? ctx.strings.Intern(*sk) : kNoId);
          }
          SVPP_ASSIGN_OR_RETURN(auto elem_ids, EmitExprVec(ctx, n->elems));
          const uint32_t fl =
              (n->elem_signed ? (1u << 0u) : 0u) | (n->elem_four_state ? (1u << 1u) : 0u) |
              (n->elem_is_string ? (1u << 2u) : 0u) | (n->elem_is_handle ? (1u << 3u) : 0u) |
              (n->key_is_string ? (1u << 4u) : 0u) | (n->key_signed ? (1u << 5u) : 0u) |
              (n->is_concat ? (1u << 6u) : 0u);
          payload_idx = static_cast<uint32_t>(ctx.expr_collection_lits.size());
          ctx.expr_collection_lits.push_back(ir_pack::CreateExprCollectionLitFb(
              ctx.fbb, static_cast<uint8_t>(n->kind), n->elem_width, fl, n->key_width,
              static_cast<uint8_t>(n->elem_kind), ctx.fbb.CreateVector(n->elem_handle_offsets),
              ctx.fbb.CreateVector(ehk), ctx.fbb.CreateVectorOfStructs(akeys),
              ctx.fbb.CreateVector(ask), ctx.fbb.CreateVector(elem_ids)));
        }
        return OkStatus();
      },
      expr->node);
  SVPP_RETURN_IF_ERROR(st);

  const uint32_t id = static_cast<uint32_t>(ctx.exprs.size());
  ctx.exprs.emplace_back(kind, expr->cached_signed ? 1u : 0u, 0u, payload_idx, expr->cached_width,
                         fp_id, PackLoc(expr->loc));
  return id;
}

flatbuffers::Offset<ir_pack::ExprArenaSection> FinishExprArenaSection(PackWriterCtx& ctx) {
  return ir_pack::CreateExprArenaSection(
      ctx.fbb, ctx.fbb.CreateVectorOfStructs(ctx.bit_slices),
      ctx.fbb.CreateVectorOfStructs(ctx.clocking_drives),
      ctx.fbb.CreateVectorOfStructs(ctx.tag_checks), ctx.fbb.CreateVector(ctx.print_fields),
      ctx.fbb.CreateVector(ctx.format_prints), ctx.fbb.CreateVectorOfStructs(ctx.lvals),
      ctx.fbb.CreateVectorOfStructs(ctx.lval_signals), ctx.fbb.CreateVector(ctx.lval_arrays),
      ctx.fbb.CreateVectorOfStructs(ctx.lval_locals), ctx.fbb.CreateVector(ctx.lval_concats),
      ctx.fbb.CreateVectorOfStructs(ctx.lval_array_refs),
      ctx.fbb.CreateVectorOfStructs(ctx.lval_hvl_indices),
      ctx.fbb.CreateVectorOfStructs(ctx.lval_obj_fields), ctx.fbb.CreateVector(ctx.lval_streams),
      ctx.fbb.CreateVectorOfStructs(ctx.exprs), ctx.fbb.CreateVectorOfStructs(ctx.expr_consts),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_string_consts),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_signal_reads),
      ctx.fbb.CreateVector(ctx.expr_array_reads),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_local_reads),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_unaries),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_binaries),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_ternaries), ctx.fbb.CreateVector(ctx.expr_concats),
      ctx.fbb.CreateVector(ctx.expr_replicates), ctx.fbb.CreateVectorOfStructs(ctx.expr_slices),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_casts), ctx.fbb.CreateVector(ctx.expr_sysfuncs),
      ctx.fbb.CreateVector(ctx.expr_funccalls), ctx.fbb.CreateVector(ctx.expr_insides),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_assigns), ctx.fbb.CreateVector(ctx.expr_hvl_news),
      ctx.fbb.CreateVector(ctx.expr_hvl_method_calls),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_hvl_index_reads),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_obj_field_reads),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_scope_handles),
      ctx.fbb.CreateVector(ctx.expr_scope_array_indices), ctx.fbb.CreateVector(ctx.expr_randomizes),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_crv_modes),
      ctx.fbb.CreateVectorOfStructs(ctx.expr_cov_type_queries),
      ctx.fbb.CreateVector(ctx.expr_streams), ctx.fbb.CreateVectorOfStructs(ctx.expr_array_methods),
      ctx.fbb.CreateVector(ctx.expr_collection_lits));
}

}  // namespace svpp::ir::ir_cache_detail
