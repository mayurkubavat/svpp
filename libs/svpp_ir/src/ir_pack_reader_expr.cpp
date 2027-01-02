// =============================================================================
// svpp_ir/src/ir_pack_reader_expr.cpp — Flat IrExpr Arena Hydrator
// =============================================================================

/// @file ir_pack_reader_expr.cpp
/// @brief Cycle-checked, depth-bounded FlatBuffers SoA arena hydrator for all
///        31 `IrExprVariant` alternatives.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

struct ExprVisitResetGuard {
  uint8_t& slot;
  explicit ExprVisitResetGuard(uint8_t& s) noexcept : slot(s) { slot = 1u; }
  ~ExprVisitResetGuard() { slot = 0u; }
  ExprVisitResetGuard(const ExprVisitResetGuard&) = delete;
  ExprVisitResetGuard& operator=(const ExprVisitResetGuard&) = delete;
};

template <typename Vec>
Result<const typename Vec::return_type> CheckedGet(const Vec* vec, uint32_t idx, const char* msg) {
  if (vec == nullptr || idx >= vec->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, msg));
  }
  return vec->Get(idx);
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

Result<ir::IrExprPtr> HydrateExpr(PackReaderCtx& ctx, uint32_t expr_id) {
  if (expr_id == kNoId) {
    return ir::IrExprPtr{};
  }
  if (ctx.expr_arena == nullptr || ctx.expr_arena->exprs() == nullptr ||
      expr_id >= ctx.expr_arena->exprs()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IrExpr ID out of bounds in IR pack"));
  }
  if (ctx.expr_visiting[expr_id] != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in IrExpr arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IrExpr recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  ExprVisitResetGuard vg(ctx.expr_visiting[expr_id]);

  const auto* a = ctx.expr_arena;
  const auto* hdr = a->exprs()->Get(expr_id);
  auto e = std::make_unique<ir::IrExpr>();
  e->loc = UnpackLoc(hdr->loc());
  e->cached_width = hdr->cached_width();
  e->cached_signed = (hdr->flags() & 1u) != 0u;
  SVPP_ASSIGN_OR_RETURN(e->format_print, HydrateFormatPrint(ctx, hdr->format_print_id()));

  const uint32_t pidx = hdr->payload_idx();
  switch (hdr->kind()) {
    case 1u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->consts(), pidx, "bad ConstExpr"));
      ir::ConstExpr c;
      SVPP_ASSIGN_OR_RETURN(c.value, ctx.GetLogic4(fb->logic4_id()));
      c.is_unsized_fill = (fb->flags() & 1u) != 0u;
      c.is_real = (fb->flags() & 2u) != 0u;
      SVPP_ASSIGN_OR_RETURN(c.fill_bit, (CheckedEnum<Bit4, Bit4::kZ>(fb->fill_bit(), "bad fill")));
      e->node = std::move(c);
      return e;
    }
    case 2u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->string_consts(), pidx, "bad StringConstExpr"));
      SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(fb->str_id()));
      e->node = ir::StringConstExpr{.value = std::move(s)};
      return e;
    }
    case 3u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->signal_reads(), pidx, "bad SignalReadExpr"));
      e->node = ir::SignalReadExpr{.signal = SignalId(fb->signal())};
      return e;
    }
    case 4u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->array_reads(), pidx, "bad ArrayRead"));
      ir::ArrayReadExpr ar;
      ar.array = ArrayId(fb->array());
      if (fb->index_exprs() != nullptr && fb->index_exprs()->size() > 64u) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ArrayReadExpr dim count"));
      }
      SVPP_ASSIGN_OR_RETURN(ar.indices, HydrateExprVec(ctx, fb->index_exprs()));
      e->node = std::move(ar);
      return e;
    }
    case 5u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->local_reads(), pidx, "bad LocalRead"));
      e->node = ir::LocalReadExpr{.slot = fb->slot(),
                                  .width = fb->width(),
                                  .is_signed = (fb->flags() & 1u) != 0u,
                                  .four_state = (fb->flags() & 2u) != 0u};
      return e;
    }
    case 6u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->unaries(), pidx, "bad UnaryIrExpr"));
      ir::UnaryIrExpr u;
      SVPP_ASSIGN_OR_RETURN(
          u.op, (CheckedEnum<ir::IrUnaryOp, ir::IrUnaryOp::kPreDec>(fb->op(), "invalid UnaryOp")));
      SVPP_ASSIGN_OR_RETURN(u.operand, HydrateExpr(ctx, fb->operand()));
      if (fb->incdec_lval() != kNoId) {
        SVPP_ASSIGN_OR_RETURN(auto lv, HydrateLvalue(ctx, fb->incdec_lval()));
        u.incdec_lval = std::make_unique<ir::IrLvalue>(std::move(lv));
      }
      e->node = std::move(u);
      return e;
    }
    case 7u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->binaries(), pidx, "bad BinaryIrExpr"));
      ir::BinaryIrExpr b;
      SVPP_ASSIGN_OR_RETURN(
          b.op, (CheckedEnum<ir::IrBinaryOp, ir::IrBinaryOp::kIff>(fb->op(), "invalid BinaryOp")));
      SVPP_ASSIGN_OR_RETURN(b.lhs, HydrateExpr(ctx, fb->lhs()));
      SVPP_ASSIGN_OR_RETURN(b.rhs, HydrateExpr(ctx, fb->rhs()));
      e->node = std::move(b);
      return e;
    }
    case 8u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->ternaries(), pidx, "bad TernaryIrExpr"));
      ir::TernaryIrExpr t;
      SVPP_ASSIGN_OR_RETURN(t.cond, HydrateExpr(ctx, fb->cond()));
      SVPP_ASSIGN_OR_RETURN(t.then_expr, HydrateExpr(ctx, fb->then_expr()));
      SVPP_ASSIGN_OR_RETURN(t.else_expr, HydrateExpr(ctx, fb->else_expr()));
      e->node = std::move(t);
      return e;
    }
    case 9u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->concats(), pidx, "bad ConcatIrExpr"));
      ir::ConcatIrExpr c;
      SVPP_ASSIGN_OR_RETURN(c.parts, HydrateExprVec(ctx, fb->parts()));
      e->node = std::move(c);
      return e;
    }
    case 10u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->replicates(), pidx, "bad ReplicateIrExpr"));
      ir::ReplicateIrExpr rep;
      rep.count = fb->count();
      SVPP_ASSIGN_OR_RETURN(rep.dyn_count, HydrateExpr(ctx, fb->dyn_count()));
      SVPP_ASSIGN_OR_RETURN(rep.parts, HydrateExprVec(ctx, fb->parts()));
      e->node = std::move(rep);
      return e;
    }
    case 11u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->slices(), pidx, "bad SliceIrExpr"));
      ir::SliceIrExpr s;
      SVPP_ASSIGN_OR_RETURN(s.base, HydrateExpr(ctx, fb->base()));
      SVPP_ASSIGN_OR_RETURN(s.lsb_expr, HydrateExpr(ctx, fb->lsb_expr()));
      s.width = fb->width();
      s.base_lsb = fb->base_lsb();
      s.index_offset = fb->index_offset();
      const uint8_t fl = fb->flags();
      s.result_signed = (fl & (1u << 0u)) != 0u;
      s.base_descending = (fl & (1u << 1u)) != 0u;
      s.raw_zero_based = (fl & (1u << 2u)) != 0u;
      s.is_real = (fl & (1u << 3u)) != 0u;
      s.is_string = (fl & (1u << 4u)) != 0u;
      s.four_state = (fl & (1u << 5u)) != 0u;
      SVPP_ASSIGN_OR_RETURN(s.hvl_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                            fb->hvl_kind(), "invalid SliceIrExpr hvl_kind")));
      if (fb->tag_check_id() != kNoId) {
        SVPP_ASSIGN_OR_RETURN(const auto* tc, CheckedGet(a->tag_checks(), fb->tag_check_id(),
                                                         "bad TaggedMemberCheck"));
        auto t = std::make_unique<ir::TaggedMemberCheck>();
        t->tag_lsb = tc->tag_lsb();
        t->tag_width = tc->tag_width();
        t->expected = tc->expected();
        SVPP_ASSIGN_OR_RETURN(t->member, ctx.GetStr(tc->member_str()));
        s.tag_check = std::move(t);
      }
      e->node = std::move(s);
      return e;
    }
    case 12u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->casts(), pidx, "bad CastIrExpr"));
      ir::CastIrExpr c;
      c.target_width = fb->target_width();
      const uint32_t fl = fb->flags();
      if ((fl & (1u << 0u)) != 0u) {
        c.target_signed = (fl & (1u << 1u)) != 0u;
      }
      c.to_real = (fl & (1u << 2u)) != 0u;
      c.to_string = (fl & (1u << 3u)) != 0u;
      c.to_string_id = (fl & (1u << 4u)) != 0u;
      c.from_real_to_int = (fl & (1u << 5u)) != 0u;
      c.to_two_state = (fl & (1u << 6u)) != 0u;
      c.self_determined_operand = (fl & (1u << 7u)) != 0u;
      SVPP_ASSIGN_OR_RETURN(c.operand, HydrateExpr(ctx, fb->operand()));
      e->node = std::move(c);
      return e;
    }
    case 13u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->sysfuncs(), pidx, "bad SysFuncIrExpr"));
      ir::SysFuncIrExpr sf;
      SVPP_ASSIGN_OR_RETURN(
          sf.kind, (CheckedEnum<ir::SysFuncKind, kMaxSysFuncKind>(fb->kind(), "bad SysFuncKind")));
      SVPP_ASSIGN_OR_RETURN(sf.args, HydrateExprVec(ctx, fb->args()));
      SVPP_ASSIGN_OR_RETURN(sf.arg_lvals, HydrateOptLvalVec(ctx, fb->arg_lvals()));
      sf.array_target = ArrayId(fb->array_target());
      sf.clock_sig = SignalId(fb->clock_sig());
      SVPP_ASSIGN_OR_RETURN(sf.clock_edge, (CheckedEnum<ir::IrEdge, ir::IrEdge::kEdge>(
                                               fb->clock_edge(), "bad edge")));
      e->node = std::move(sf);
      return e;
    }
    case 14u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->funccalls(), pidx, "bad FuncCallIrExpr"));
      ir::FuncCallIrExpr fc;
      fc.subprogram_id = fb->subprogram_id();
      fc.preserve_this = fb->preserve_this();
      SVPP_ASSIGN_OR_RETURN(fc.args, HydrateExprVec(ctx, fb->args()));
      SVPP_ASSIGN_OR_RETURN(fc.arg_lvals, HydrateOptLvalVec(ctx, fb->arg_lvals()));
      e->node = std::move(fc);
      return e;
    }
    case 15u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->insides(), pidx, "bad InsideIrExpr"));
      ir::InsideIrExpr in;
      SVPP_ASSIGN_OR_RETURN(in.value, HydrateExpr(ctx, fb->value_expr()));
      if (fb->ranges() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::InsideIrRange>(fb->ranges()->size()));
        in.ranges.reserve(fb->ranges()->size());
        for (const auto* rg : *fb->ranges()) {
          SVPP_ASSIGN_OR_RETURN(auto lo, HydrateExpr(ctx, rg->low_expr()));
          SVPP_ASSIGN_OR_RETURN(auto hi, HydrateExpr(ctx, rg->high_expr()));
          in.ranges.push_back(ir::InsideIrRange{
              .low = std::move(lo),
              .high = std::move(hi),
              .is_tol_plus_minus = (rg->flags() & 1u) != 0u,
              .is_tol_plus_pct = (rg->flags() & 2u) != 0u,
          });
        }
      }
      e->node = std::move(in);
      return e;
    }
    case 16u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->assigns(), pidx, "bad AssignmentIrExpr"));
      ir::AssignmentIrExpr ae;
      SVPP_ASSIGN_OR_RETURN(auto lv, HydrateLvalue(ctx, fb->lhs_lval()));
      ae.lhs = std::make_unique<ir::IrLvalue>(std::move(lv));
      SVPP_ASSIGN_OR_RETURN(ae.rhs, HydrateExpr(ctx, fb->rhs_expr()));
      e->node = std::move(ae);
      return e;
    }
    case 17u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->hvl_news(), pidx, "bad HvlNewIrExpr"));
      ir::HvlNewIrExpr hn;
      SVPP_ASSIGN_OR_RETURN(
          hn.kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(fb->kind(), "invalid HvlNew kind")));
      hn.class_id = ClassId(fb->class_id());
      if (fb->has_covergroup_id()) {
        hn.covergroup_id = fb->covergroup_id();
      }
      SVPP_ASSIGN_OR_RETURN(hn.inst_name, ctx.GetStr(fb->inst_name_str()));
      SVPP_ASSIGN_OR_RETURN(hn.size_or_bound, HydrateExpr(ctx, fb->size_or_bound()));
      SVPP_ASSIGN_OR_RETURN(hn.args, HydrateExprVec(ctx, fb->args()));
      hn.elem_width = fb->elem_width();
      const uint32_t fl = fb->flags();
      hn.elem_signed = (fl & (1u << 0u)) != 0u;
      hn.elem_four_state = (fl & (1u << 1u)) != 0u;
      hn.elem_is_string = (fl & (1u << 2u)) != 0u;
      hn.elem_is_handle = (fl & (1u << 3u)) != 0u;
      hn.is_shallow_copy = (fl & (1u << 4u)) != 0u;
      hn.fixed_index_descending = (fl & (1u << 5u)) != 0u;
      SVPP_ASSIGN_OR_RETURN(hn.elem_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                              fb->elem_kind(), "invalid HvlNew elem_kind")));
      hn.elem_max_bound = fb->elem_max_bound();
      if (fb->elem_handle_offsets() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(fb->elem_handle_offsets()->size()));
        hn.elem_handle_offsets.assign(fb->elem_handle_offsets()->begin(),
                                      fb->elem_handle_offsets()->end());
      }
      if (fb->elem_handle_kinds() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::HvlKind>(fb->elem_handle_kinds()->size()));
        hn.elem_handle_kinds.reserve(fb->elem_handle_kinds()->size());
        for (uint8_t raw : *fb->elem_handle_kinds()) {
          SVPP_ASSIGN_OR_RETURN(auto hk,
                                (CheckedEnum<ir::HvlKind, kMaxHvlKind>(raw, "invalid HvlNew ehk")));
          hn.elem_handle_kinds.push_back(hk);
        }
      }
      if (fb->elem_default_logic4_id() != kNoId) {
        SVPP_ASSIGN_OR_RETURN(hn.elem_default_val, ctx.GetLogic4(fb->elem_default_logic4_id()));
      }
      hn.default_arg_mask = fb->default_arg_mask();
      hn.fixed_index_lo = fb->fixed_index_lo();
      e->node = std::make_unique<ir::HvlNewIrExpr>(std::move(hn));
      return e;
    }
    case 18u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->hvl_method_calls(), pidx, "bad HvlMethodCallIrExpr"));
      ir::HvlMethodCallIrExpr mc;
      SVPP_ASSIGN_OR_RETURN(mc.receiver, HydrateExpr(ctx, fb->receiver()));
      SVPP_ASSIGN_OR_RETURN(mc.method, ctx.GetStr(fb->method_str()));
      SVPP_ASSIGN_OR_RETURN(mc.args, HydrateExprVec(ctx, fb->args()));
      SVPP_ASSIGN_OR_RETURN(mc.arg_lvals, HydrateOptLvalVec(ctx, fb->arg_lvals()));
      mc.default_arg_mask = fb->default_arg_mask();
      if (fb->has_static_subprogram_id()) {
        mc.static_subprogram_id = fb->static_subprogram_id();
      }
      e->node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc));
      return e;
    }
    case 19u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->hvl_index_reads(), pidx, "bad HvlIndexReadIrExpr"));
      ir::HvlIndexReadIrExpr hi;
      hi.handle_sig = SignalId(fb->handle_sig());
      if ((fb->flags() & 1u) != 0u) {
        hi.local_slot = fb->local_slot();
      }
      SVPP_ASSIGN_OR_RETURN(hi.handle_expr, HydrateExpr(ctx, fb->handle_expr()));
      SVPP_ASSIGN_OR_RETURN(
          hi.kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(fb->kind(), "bad HvlIndexRead kind")));
      SVPP_ASSIGN_OR_RETURN(hi.elem_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                              fb->elem_kind(), "bad HvlIndexRead elem_kind")));
      hi.elem_is_real = (fb->flags() & 2u) != 0u;
      SVPP_ASSIGN_OR_RETURN(hi.key_expr, HydrateExpr(ctx, fb->key_expr()));
      e->node = std::move(hi);
      return e;
    }
    case 20u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->obj_field_reads(), pidx, "bad ObjFieldReadIrExpr"));
      ir::ObjFieldReadIrExpr of;
      SVPP_ASSIGN_OR_RETURN(of.obj_expr, HydrateExpr(ctx, fb->obj_expr()));
      SVPP_ASSIGN_OR_RETURN(of.field_name, ctx.GetStr(fb->field_name_str()));
      of.preponed_sample = (fb->flags() & 1u) != 0u;
      of.input_skew = fb->input_skew();
      SVPP_ASSIGN_OR_RETURN(of.clocking_name, ctx.GetStr(fb->clocking_name_str()));
      e->node = std::move(of);
      return e;
    }
    case 21u:
      e->node = ir::ThisIrExpr{};
      return e;
    case 22u:
      e->node = ir::NullIrExpr{};
      return e;
    case 23u:
      e->node = ir::DollarIrExpr{};
      return e;
    case 24u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->scope_handles(), pidx, "bad ScopeHandleIrExpr"));
      e->node = ir::ScopeHandleIrExpr{.interface_scope = ScopeId(fb->interface_scope())};
      return e;
    }
    case 25u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->scope_array_indices(), pidx, "bad ScopeArrayIndex"));
      ir::ScopeArrayIndexIrExpr sa;
      sa.left = fb->left();
      sa.right = fb->right();
      if (fb->elem_scopes() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ScopeId>(fb->elem_scopes()->size()));
        sa.elem_scopes.reserve(fb->elem_scopes()->size());
        for (uint32_t raw : *fb->elem_scopes()) {
          sa.elem_scopes.emplace_back(raw);
        }
      }
      SVPP_ASSIGN_OR_RETURN(sa.index_expr, HydrateExpr(ctx, fb->index_expr()));
      e->node = std::move(sa);
      return e;
    }
    case 26u: {
      SVPP_ASSIGN_OR_RETURN(auto rnd, HydrateRandomizePayload(ctx, pidx));
      e->node = std::make_unique<ir::RandomizeIrExpr>(std::move(rnd));
      return e;
    }
    case 27u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->crv_modes(), pidx, "bad CrvModeIrExpr"));
      ir::CrvModeIrExpr cm;
      cm.is_constraint_mode = fb->is_constraint_mode() != 0u;
      SVPP_ASSIGN_OR_RETURN(cm.obj_expr, HydrateExpr(ctx, fb->obj_expr()));
      SVPP_ASSIGN_OR_RETURN(cm.target_name, ctx.GetStr(fb->target_name_str()));
      e->node = std::move(cm);
      return e;
    }
    case 28u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->cov_type_queries(), pidx, "bad CovTypeQueryIrExpr"));
      SVPP_ASSIGN_OR_RETURN(auto ct, ctx.GetStr(fb->covergroup_type_str()));
      e->node = ir::CovTypeQueryIrExpr{.covergroup_type = std::move(ct)};
      return e;
    }
    case 29u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->streams(), pidx, "bad StreamIrExpr"));
      ir::StreamIrExpr se;
      se.is_left = fb->is_left();
      se.slice_size = fb->slice_size();
      SVPP_ASSIGN_OR_RETURN(se.slice_size_expr, HydrateExpr(ctx, fb->slice_size_expr()));
      if (fb->items() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::StreamIrItem>(fb->items()->size()));
        se.items.reserve(fb->items()->size());
        for (const auto* it : *fb->items()) {
          ir::StreamIrItem item;
          SVPP_ASSIGN_OR_RETURN(item.expr, HydrateExpr(ctx, it->expr_id()));
          item.fixed_array = ArrayId(it->fixed_array());
          SVPP_ASSIGN_OR_RETURN(item.hvl_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                                   it->hvl_kind(), "bad StreamIrItem hvl_kind")));
          item.elem_width = it->elem_width();
          item.elem_is_string = (it->flags() & 1u) != 0u;
          se.items.push_back(std::move(item));
        }
      }
      e->node = std::move(se);
      return e;
    }
    case 30u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->array_methods(), pidx, "bad ArrayMethodIrExpr"));
      ir::ArrayMethodIrExpr am;
      SVPP_ASSIGN_OR_RETURN(am.kind,
                            (CheckedEnum<ir::ArrayMethodKind, ir::ArrayMethodKind::kShuffle>(
                                fb->kind(), "bad ArrayMethodKind")));
      am.fixed_array = ArrayId(fb->fixed_array());
      SVPP_ASSIGN_OR_RETURN(am.collection_expr, HydrateExpr(ctx, fb->collection_expr()));
      SVPP_ASSIGN_OR_RETURN(am.collection_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                                    fb->collection_kind(), "bad collection_kind")));
      am.elem_width = fb->elem_width();
      am.elem_signed = (fb->flags() & 1u) != 0u;
      am.elem_is_string = (fb->flags() & 2u) != 0u;
      am.index_is_string = (fb->flags() & 4u) != 0u;
      am.item_slot = fb->item_slot();
      am.index_slot = fb->index_slot();
      SVPP_ASSIGN_OR_RETURN(am.with_expr, HydrateExpr(ctx, fb->with_expr()));
      e->node = std::move(am);
      return e;
    }
    case 31u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->collection_lits(), pidx, "bad CollectionLitIrExpr"));
      ir::CollectionLitIrExpr cl;
      SVPP_ASSIGN_OR_RETURN(
          cl.kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(fb->kind(), "bad CollectionLit kind")));
      cl.elem_width = fb->elem_width();
      const uint32_t fl = fb->flags();
      cl.elem_signed = (fl & (1u << 0u)) != 0u;
      cl.elem_four_state = (fl & (1u << 1u)) != 0u;
      cl.elem_is_string = (fl & (1u << 2u)) != 0u;
      cl.elem_is_handle = (fl & (1u << 3u)) != 0u;
      cl.key_is_string = (fl & (1u << 4u)) != 0u;
      cl.key_signed = (fl & (1u << 5u)) != 0u;
      cl.is_concat = (fl & (1u << 6u)) != 0u;
      cl.key_width = fb->key_width();
      SVPP_ASSIGN_OR_RETURN(cl.elem_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                              fb->elem_kind(), "bad CollectionLit elem_kind")));
      if (fb->elem_handle_offsets() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<uint32_t>(fb->elem_handle_offsets()->size()));
        cl.elem_handle_offsets.assign(fb->elem_handle_offsets()->begin(),
                                      fb->elem_handle_offsets()->end());
      }
      if (fb->elem_handle_kinds() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::HvlKind>(fb->elem_handle_kinds()->size()));
        cl.elem_handle_kinds.reserve(fb->elem_handle_kinds()->size());
        for (uint8_t raw : *fb->elem_handle_kinds()) {
          SVPP_ASSIGN_OR_RETURN(
              auto hk, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(raw, "bad CollectionLit ehk")));
          cl.elem_handle_kinds.push_back(hk);
        }
      }
      if (fb->assoc_keys() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::optional<int64_t>>(fb->assoc_keys()->size()));
        cl.assoc_keys.reserve(fb->assoc_keys()->size());
        for (const auto* k : *fb->assoc_keys()) {
          if (k->has_value() != 0u) {
            cl.assoc_keys.emplace_back(k->value());
          } else {
            cl.assoc_keys.emplace_back(std::nullopt);
          }
        }
      }
      if (fb->assoc_str_keys() != nullptr) {
        SVPP_RETURN_IF_ERROR(
            ctx.ChargeVec<std::optional<std::string>>(fb->assoc_str_keys()->size()));
        cl.assoc_str_keys.reserve(fb->assoc_str_keys()->size());
        for (uint32_t sid : *fb->assoc_str_keys()) {
          if (sid == kNoId) {
            cl.assoc_str_keys.emplace_back(std::nullopt);
          } else {
            SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(sid));
            cl.assoc_str_keys.emplace_back(std::move(s));
          }
        }
      }
      SVPP_ASSIGN_OR_RETURN(cl.elems, HydrateExprVec(ctx, fb->elems()));
      e->node = std::make_unique<ir::CollectionLitIrExpr>(std::move(cl));
      return e;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown IrExpr kind in IR pack"));
  }
}

}  // namespace svpp::ir::ir_cache_detail
