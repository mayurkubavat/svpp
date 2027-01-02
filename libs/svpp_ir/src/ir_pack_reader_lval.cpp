// =============================================================================
// svpp_ir/src/ir_pack_reader_lval.cpp — BitSlice, %p, Lvalue & Randomize Hydrator
// =============================================================================

/// @file ir_pack_reader_lval.cpp
/// @brief Cycle-checked FlatBuffers SoA arena hydrator for `BitSliceTarget`,
///        `FormatPrintInfo`, `PrintFieldInfo`, all 8 `IrLvalue` alternatives,
///        and `RandomizeIrExpr`.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir_pack_internal.hpp"

namespace svpp::ir::ir_cache_detail {

namespace {

struct LvalVisitResetGuard {
  uint8_t& slot;
  explicit LvalVisitResetGuard(uint8_t& s) noexcept : slot(s) { slot = 1u; }
  ~LvalVisitResetGuard() { slot = 0u; }
  LvalVisitResetGuard(const LvalVisitResetGuard&) = delete;
  LvalVisitResetGuard& operator=(const LvalVisitResetGuard&) = delete;
};

template <typename Vec>
Result<const typename Vec::return_type> CheckedGet(const Vec* vec, uint32_t idx, const char* msg) {
  if (vec == nullptr || idx >= vec->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, msg));
  }
  return vec->Get(idx);
}

Result<ir::BitSliceTarget> HydrateSliceStage(PackReaderCtx& ctx, uint32_t slice_id,
                                             uint32_t depth) {
  if (depth > kMaxSliceParentDepth) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "BitSliceTarget parent chain exceeds max depth"));
  }
  if (ctx.expr_arena == nullptr || ctx.expr_arena->bit_slices() == nullptr ||
      slice_id >= ctx.expr_arena->bit_slices()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "BitSliceTarget ID out of bounds"));
  }
  if (ctx.slice_visiting[slice_id] != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in BitSliceTarget arena"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  LvalVisitResetGuard vg(ctx.slice_visiting[slice_id]);

  const auto* fb = ctx.expr_arena->bit_slices()->Get(slice_id);
  ir::BitSliceTarget sl;
  if (fb->parent_id() != kNoId) {
    SVPP_ASSIGN_OR_RETURN(auto p, HydrateSliceStage(ctx, fb->parent_id(), depth + 1u));
    sl.parent = std::make_unique<ir::BitSliceTarget>(std::move(p));
  }
  sl.lsb = fb->lsb();
  sl.width = fb->width();
  SVPP_ASSIGN_OR_RETURN(sl.lsb_expr, HydrateExpr(ctx, fb->lsb_expr_id()));
  return sl;
}

Result<ir::PrintFieldInfo> HydratePrintField(PackReaderCtx& ctx, uint32_t pf_id) {
  if (ctx.expr_arena == nullptr || ctx.expr_arena->print_fields() == nullptr ||
      pf_id >= ctx.expr_arena->print_fields()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "PrintFieldInfo ID out of bounds"));
  }
  if (ctx.pf_visiting[pf_id] != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in PrintFieldInfo arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "PrintFieldInfo recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  LvalVisitResetGuard vg(ctx.pf_visiting[pf_id]);

  const auto* fb = ctx.expr_arena->print_fields()->Get(pf_id);
  ir::PrintFieldInfo pf;
  SVPP_ASSIGN_OR_RETURN(pf.name, ctx.GetStr(fb->name_str()));
  pf.lsb_offset = fb->lsb_offset();
  pf.width = fb->width();
  const uint32_t fl = fb->flags();
  pf.is_signed = (fl & (1u << 0u)) != 0u;
  pf.four_state = (fl & (1u << 1u)) != 0u;
  pf.is_real = (fl & (1u << 2u)) != 0u;
  pf.is_string = (fl & (1u << 3u)) != 0u;
  pf.is_void = (fl & (1u << 4u)) != 0u;
  if (fb->has_enum_id()) {
    pf.enum_id = fb->enum_id();
  }
  if (fb->sub_field_ids() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::PrintFieldInfo>(fb->sub_field_ids()->size()));
    pf.sub_fields.reserve(fb->sub_field_ids()->size());
    for (uint32_t sid : *fb->sub_field_ids()) {
      SVPP_ASSIGN_OR_RETURN(auto sf, HydratePrintField(ctx, sid));
      pf.sub_fields.push_back(std::move(sf));
    }
  }
  return pf;
}

}  // namespace

Result<ir::OptionalBox<ir::BitSliceTarget>> HydrateBitSlice(PackReaderCtx& ctx, uint32_t slice_id) {
  if (slice_id == kNoId) {
    return ir::OptionalBox<ir::BitSliceTarget>{};
  }
  SVPP_ASSIGN_OR_RETURN(auto sl, HydrateSliceStage(ctx, slice_id, 0u));
  return ir::OptionalBox<ir::BitSliceTarget>(std::move(sl));
}

Result<std::unique_ptr<ir::FormatPrintInfo>> HydrateFormatPrint(PackReaderCtx& ctx,
                                                                uint32_t fp_id) {
  if (fp_id == kNoId) {
    return std::unique_ptr<ir::FormatPrintInfo>{};
  }
  if (ctx.expr_arena == nullptr || ctx.expr_arena->format_prints() == nullptr ||
      fp_id >= ctx.expr_arena->format_prints()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "FormatPrintInfo ID out of bounds"));
  }
  const auto* fb = ctx.expr_arena->format_prints()->Get(fp_id);
  SVPP_RETURN_IF_ERROR(ctx.ChargeBytes(sizeof(ir::FormatPrintInfo)));
  auto fp = std::make_unique<ir::FormatPrintInfo>();
  SVPP_ASSIGN_OR_RETURN(
      fp->kind, (CheckedEnum<ir::FormatPrintInfo::Kind, ir::FormatPrintInfo::Kind::kHvlContainer>(
                    fb->kind(), "invalid FormatPrintInfo::Kind")));
  fp->tag_lsb = fb->tag_lsb();
  fp->tag_width = fb->tag_width();
  if (fb->has_enum_id()) {
    fp->enum_id = fb->enum_id();
  }
  fp->array_id = ArrayId(fb->array_id());
  SVPP_ASSIGN_OR_RETURN(fp->hvl_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                          fb->hvl_kind(), "invalid FormatPrintInfo hvl_kind")));
  fp->elem_is_string = fb->elem_is_string();
  fp->elem_is_real = fb->elem_is_real();
  if (fb->has_elem_enum_id()) {
    fp->elem_enum_id = fb->elem_enum_id();
  }
  if (fb->member_ids() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::PrintFieldInfo>(fb->member_ids()->size()));
    fp->members.reserve(fb->member_ids()->size());
    for (uint32_t mid : *fb->member_ids()) {
      SVPP_ASSIGN_OR_RETURN(auto m, HydratePrintField(ctx, mid));
      fp->members.push_back(std::move(m));
    }
  }
  return fp;
}

Result<ir::IrLvalue> HydrateLvalue(PackReaderCtx& ctx, uint32_t lval_id) {
  if (ctx.expr_arena == nullptr || ctx.expr_arena->lvals() == nullptr ||
      lval_id >= ctx.expr_arena->lvals()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IrLvalue ID out of bounds in IR pack"));
  }
  if (ctx.lval_visiting[lval_id] != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cycle detected in IrLvalue arena"));
  }
  PackReadDepthGuard dg(ctx);
  if (!dg.entered) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IrLvalue recursion limit exceeded"));
  }
  SVPP_RETURN_IF_ERROR(ctx.BumpBudget());
  LvalVisitResetGuard vg(ctx.lval_visiting[lval_id]);

  const auto* a = ctx.expr_arena;
  const auto* hdr = a->lvals()->Get(lval_id);
  ir::IrLvalue lv;
  lv.width = hdr->width();
  lv.is_signed = (hdr->flags() & 1u) != 0u;
  lv.four_state = (hdr->flags() & 2u) != 0u;
  lv.is_real = (hdr->flags() & 4u) != 0u;
  SVPP_ASSIGN_OR_RETURN(lv.hvl_kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                         hdr->hvl_kind(), "invalid IrLvalue hvl_kind")));
  lv.class_id = ClassId(hdr->class_id());
  lv.covergroup_id.raw = hdr->covergroup_id();
  lv.enum_id.raw = hdr->enum_id();

  const uint32_t pidx = hdr->payload_idx();
  switch (hdr->kind()) {
    case 0u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->lval_signals(), pidx, "bad SignalLval"));
      ir::SignalLval sl;
      sl.signal = SignalId(fb->signal());
      SVPP_ASSIGN_OR_RETURN(sl.slice, HydrateBitSlice(ctx, fb->slice_id()));
      if (fb->clocking_id() != kNoId) {
        SVPP_ASSIGN_OR_RETURN(const auto* ck, CheckedGet(a->clocking_drives(), fb->clocking_id(),
                                                         "bad ClockingDriveMeta"));
        auto cm = std::make_unique<ir::ClockingDriveMeta>();
        cm->skew = ck->skew();
        if (ck->has_block_id() != 0u) {
          cm->block_id = ck->block_id();
        }
        cm->net_id = NetId(ck->net_id());
        cm->net_driver = DriverId(ck->net_driver());
        sl.clocking = std::move(cm);
      }
      lv.target = std::move(sl);
      return lv;
    }
    case 1u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->lval_arrays(), pidx, "bad ArrayLval"));
      ir::ArrayLval al;
      al.array = ArrayId(fb->array());
      if (fb->index_exprs() != nullptr) {
        if (fb->index_exprs()->size() > 64u) {
          return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ArrayLval index count"));
        }
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::IrExprPtr>(fb->index_exprs()->size()));
        al.indices.reserve(fb->index_exprs()->size());
        for (uint32_t eid : *fb->index_exprs()) {
          SVPP_ASSIGN_OR_RETURN(auto ix, HydrateExpr(ctx, eid));
          al.indices.push_back(std::move(ix));
        }
      }
      SVPP_ASSIGN_OR_RETURN(al.slice, HydrateBitSlice(ctx, fb->slice_id()));
      lv.target = std::make_unique<ir::ArrayLval>(std::move(al));
      return lv;
    }
    case 2u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->lval_locals(), pidx, "bad LocalLval"));
      ir::LocalLval ll;
      ll.slot = fb->slot();
      ll.width = fb->width();
      ll.is_signed = (fb->flags() & 1u) != 0u;
      ll.four_state = (fb->flags() & 2u) != 0u;
      SVPP_ASSIGN_OR_RETURN(ll.slice, HydrateBitSlice(ctx, fb->slice_id()));
      lv.target = std::move(ll);
      return lv;
    }
    case 3u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->lval_concats(), pidx, "bad ConcatLval"));
      ir::ConcatLval cl;
      if (fb->part_lvals() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::IrLvalue>(fb->part_lvals()->size()));
        cl.parts.reserve(fb->part_lvals()->size());
        for (uint32_t pid : *fb->part_lvals()) {
          SVPP_ASSIGN_OR_RETURN(auto p, HydrateLvalue(ctx, pid));
          cl.parts.push_back(std::move(p));
        }
      }
      lv.target = std::move(cl);
      return lv;
    }
    case 4u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->lval_array_refs(), pidx, "bad ArrayRefLval"));
      lv.target = ir::ArrayRefLval{.array = ArrayId(fb->array())};
      return lv;
    }
    case 5u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->lval_hvl_indices(), pidx, "bad HvlIndexLval"));
      ir::HvlIndexLval hi;
      hi.handle_sig = SignalId(fb->handle_sig());
      if ((fb->flags() & 1u) != 0u) {
        hi.local_slot = fb->local_slot();
      }
      SVPP_ASSIGN_OR_RETURN(hi.handle_expr, HydrateExpr(ctx, fb->handle_expr()));
      SVPP_ASSIGN_OR_RETURN(hi.kind, (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                         fb->kind(), "invalid HvlIndexLval kind")));
      hi.elem_is_real = (fb->flags() & 2u) != 0u;
      SVPP_ASSIGN_OR_RETURN(hi.key_expr, HydrateExpr(ctx, fb->key_expr()));
      SVPP_ASSIGN_OR_RETURN(hi.slice, HydrateBitSlice(ctx, fb->slice_id()));
      lv.target = std::make_unique<ir::HvlIndexLval>(std::move(hi));
      return lv;
    }
    case 6u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb,
                            CheckedGet(a->lval_obj_fields(), pidx, "bad ObjFieldLval"));
      ir::ObjFieldLval of;
      SVPP_ASSIGN_OR_RETURN(of.obj_expr, HydrateExpr(ctx, fb->obj_expr()));
      SVPP_ASSIGN_OR_RETURN(of.field_name, ctx.GetStr(fb->field_name_str()));
      of.clocking_skew = fb->clocking_skew();
      SVPP_ASSIGN_OR_RETURN(of.clocking_name, ctx.GetStr(fb->clocking_name_str()));
      SVPP_ASSIGN_OR_RETURN(of.slice, HydrateBitSlice(ctx, fb->slice_id()));
      lv.target = std::make_unique<ir::ObjFieldLval>(std::move(of));
      return lv;
    }
    case 7u: {
      SVPP_ASSIGN_OR_RETURN(const auto* fb, CheckedGet(a->lval_streams(), pidx, "bad StreamLval"));
      ir::StreamLval sl;
      sl.is_left = fb->is_left();
      sl.slice_size = fb->slice_size();
      SVPP_ASSIGN_OR_RETURN(sl.slice_size_expr, HydrateExpr(ctx, fb->slice_size_expr()));
      if (fb->items() != nullptr) {
        SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::StreamLvalItem>(fb->items()->size()));
        sl.items.reserve(fb->items()->size());
        for (const auto* it : *fb->items()) {
          ir::StreamLvalItem item;
          if (it->lval_id() != kNoId) {
            SVPP_ASSIGN_OR_RETURN(auto sub, HydrateLvalue(ctx, it->lval_id()));
            item.lval = std::make_unique<ir::IrLvalue>(std::move(sub));
          }
          item.fixed_array = ArrayId(it->fixed_array());
          SVPP_ASSIGN_OR_RETURN(item.hvl_kind,
                                (CheckedEnum<ir::HvlKind, kMaxHvlKind>(
                                    it->hvl_kind(), "invalid StreamLvalItem hvl_kind")));
          item.elem_width = it->elem_width();
          item.elem_signed = (it->flags() & 1u) != 0u;
          item.elem_is_string = (it->flags() & 2u) != 0u;
          sl.items.push_back(std::move(item));
        }
      }
      lv.target = std::make_unique<ir::StreamLval>(std::move(sl));
      return lv;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown IrLvalue kind in IR pack"));
  }
}

Result<ir::RandomizeIrExpr> HydrateRandomizePayload(PackReaderCtx& ctx, uint32_t rand_id) {
  if (ctx.expr_arena == nullptr || ctx.expr_arena->randomizes() == nullptr ||
      rand_id >= ctx.expr_arena->randomizes()->size()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "RandomizePayload ID out of bounds"));
  }
  const auto* fb = ctx.expr_arena->randomizes()->Get(rand_id);
  ir::RandomizeIrExpr n;
  n.is_std_randomize = fb->is_std_randomize();
  n.check_only = fb->check_only();
  SVPP_ASSIGN_OR_RETURN(n.receiver, HydrateExpr(ctx, fb->receiver()));
  if (fb->only_fields() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(fb->only_fields()->size()));
    n.only_fields.reserve(fb->only_fields()->size());
    for (uint32_t sid : *fb->only_fields()) {
      SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(sid));
      n.only_fields.push_back(std::move(s));
    }
  }
  if (fb->std_targets() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::IrLvalue>(fb->std_targets()->size()));
    n.std_targets.reserve(fb->std_targets()->size());
    for (uint32_t lid : *fb->std_targets()) {
      SVPP_ASSIGN_OR_RETURN(auto lv, HydrateLvalue(ctx, lid));
      n.std_targets.push_back(std::move(lv));
    }
  }
  if (fb->std_target_names() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<std::string>(fb->std_target_names()->size()));
    n.std_target_names.reserve(fb->std_target_names()->size());
    for (uint32_t sid : *fb->std_target_names()) {
      SVPP_ASSIGN_OR_RETURN(auto s, ctx.GetStr(sid));
      n.std_target_names.push_back(std::move(s));
    }
  }
  if (fb->std_target_decls() != nullptr) {
    SVPP_RETURN_IF_ERROR(ctx.ChargeVec<ir::RandFieldDecl>(fb->std_target_decls()->size()));
    n.std_target_decls.reserve(fb->std_target_decls()->size());
    for (const auto* fd : *fb->std_target_decls()) {
      SVPP_ASSIGN_OR_RETURN(auto decl, UnpackRandFieldDecl(ctx, *fd));
      n.std_target_decls.push_back(std::move(decl));
    }
  }
  if (fb->inline_constraint_block_id() != kNoId) {
    SVPP_ASSIGN_OR_RETURN(n.inline_constraint,
                          HydrateConstraintBlock(ctx, fb->inline_constraint_block_id()));
  }
  if (fb->captured_state() != nullptr) {
    SVPP_RETURN_IF_ERROR(
        (ctx.ChargeVec<std::pair<std::string, ir::IrExprPtr>>(fb->captured_state()->size())));
    n.captured_state.reserve(fb->captured_state()->size());
    for (const auto* cp : *fb->captured_state()) {
      SVPP_ASSIGN_OR_RETURN(auto nm, ctx.GetStr(cp->name_str()));
      SVPP_ASSIGN_OR_RETURN(auto ex, HydrateExpr(ctx, cp->expr_id()));
      n.captured_state.emplace_back(std::move(nm), std::move(ex));
    }
  }
  return n;
}

}  // namespace svpp::ir::ir_cache_detail
