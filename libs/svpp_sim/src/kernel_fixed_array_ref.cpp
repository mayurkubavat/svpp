// =============================================================================
// kernel_fixed_array_ref.cpp — Fixed-Array-Ref & Interface Array Indexing Runtime
// =============================================================================

/// @file kernel_fixed_array_ref.cpp
/// @brief Implements IEEE 1800-2023 §7.4 / §14 / §25 indexed reads, writes,
///        and copy-out target capture for fixed-size unpacked arrays accessed
///        through `ref` bindings, hierarchical/interface member expressions,
///        clocking blocks, and `ArrayReadExpr` sub-slices.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

uint64_t SatAddU64(uint64_t a, uint64_t b) noexcept {
  return (b > std::numeric_limits<uint64_t>::max() - a) ? std::numeric_limits<uint64_t>::max()
                                                        : (a + b);
}

}  // namespace

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::TryEvalFixedArrayRefRead(
    const ir::SimDesign& design, const StateBuffer& state, const ir::HvlIndexReadIrExpr& rd,
    const std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth) {
  std::vector<const ir::IrExpr*> rev_keys;
  rev_keys.push_back(rd.key_expr.get());
  const ir::HvlIndexReadIrExpr* root_rd = &rd;
  while (root_rd->handle_expr != nullptr) {
    if (const auto* inner = std::get_if<ir::HvlIndexReadIrExpr>(&root_rd->handle_expr->node);
        inner != nullptr &&
        (inner->kind == ir::HvlKind::kFixedArrayRef || inner->kind == ir::HvlKind::kDynArray)) {
      rev_keys.push_back(inner->key_expr.get());
      root_rd = inner;
    } else {
      break;
    }
  }

  std::vector<const ir::IrExpr*> prefix_keys;
  ArrayId aid = ArrayId::Invalid();
  const std::vector<Logic4>* sampled_elems = nullptr;
  const StateBuffer* src_buf = &state;

  if ((root_rd->kind == ir::HvlKind::kFixedArrayRef || root_rd->kind == ir::HvlKind::kDynArray) &&
      root_rd->local_slot.has_value() && active_ref_bindings_ != nullptr &&
      *root_rd->local_slot < active_ref_bindings_->size()) {
    if (const auto& rb_opt = (*active_ref_bindings_)[*root_rd->local_slot];
        rb_opt.has_value() && rb_opt->fixed_array.IsValid()) {
      aid = rb_opt->fixed_array;
    }
  } else if (root_rd->handle_expr != nullptr) {
    if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&root_rd->handle_expr->node);
        ar != nullptr) {
      aid = ResolveActiveArray(ar->array);
      prefix_keys.reserve(ar->indices.size());
      for (const ir::IrExprPtr& idx_e : ar->indices) {
        prefix_keys.push_back(idx_e.get());
      }
    } else if (const auto* ofr = std::get_if<ir::ObjFieldReadIrExpr>(&root_rd->handle_expr->node);
               ofr != nullptr && ofr->obj_expr != nullptr) {
      const bool check_scope = !ofr->clocking_name.empty() ||
                               root_rd->kind == ir::HvlKind::kFixedArrayRef ||
                               std::holds_alternative<ir::ScopeHandleIrExpr>(ofr->obj_expr->node) ||
                               std::holds_alternative<ir::ScopeArrayIndexIrExpr>(
                                   ofr->obj_expr->node) ||
                               InferReceiverHvlKind(design, *ofr->obj_expr) ==
                                   ir::HvlKind::kVirtualInterface;
      if (check_scope) {
        const EvalVal base = EvalExpr(design, state, *ofr->obj_expr, locals, now, rec_depth + 1u);
        const bool is_scope =
            !ofr->clocking_name.empty() ||
            std::holds_alternative<ir::ScopeHandleIrExpr>(ofr->obj_expr->node) ||
            std::holds_alternative<ir::ScopeArrayIndexIrExpr>(ofr->obj_expr->node) ||
            ResolveReceiverHvlKind(design, base, *ofr->obj_expr) == ir::HvlKind::kVirtualInterface;
        if (is_scope) {
          const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          if (raw_h == 0u || (raw_h - 1u) >= design.scopes.size()) {
            return EvalVal{.is_string = false,
                           .logic = Logic4::AllX(1),
                           .runtime_hvl_kind = ir::HvlKind::kNone};
          }
          const ScopeId target_scope(raw_h - 1u);
          if (ofr->clocking_name == "$vif_arr" || ofr->clocking_name.empty()) {
            aid = LookupScopeArray(target_scope, ofr->field_name);
          } else if (const auto cb_opt = LookupScopeClocking(target_scope, ofr->clocking_name);
                     cb_opt.has_value()) {
            const uint32_t cb_idx = *cb_opt;
            const ir::SimClockingBlock& cb = design.clockings[cb_idx];
            if (!cb.signals.contains(ofr->field_name)) {
              aid = ResolveClockingArray(cb, ofr->field_name);
              if (aid.IsValid()) {
                if (sva_read_overlay_ != nullptr) {
                  src_buf = &state;
                } else if (in_sampled_func_ && sva_history_shift_ == 0u) {
                  if (cb_idx < preponed_clocking_has_sampled.size() &&
                      preponed_clocking_has_sampled[cb_idx] &&
                      cb_idx < preponed_clocking_sampled_arrays.size()) {
                    const auto& pmap = preponed_clocking_sampled_arrays[cb_idx];
                    if (const auto it = pmap.find(ofr->field_name); it != pmap.end())
                      sampled_elems = &it->second;
                  }
                } else {
                  const bool is_zero = cb.input_is_zero_skew.contains(ofr->field_name) &&
                                       cb.input_is_zero_skew.at(ofr->field_name);
                  if (is_zero && sva_history_shift_ == 0u && clocking_has_sampled[cb_idx] &&
                      clocking_last_event_time[cb_idx] == now &&
                      std::ranges::find(pending_clocking_zero_samples, cb_idx) !=
                          pending_clocking_zero_samples.end()) {
                    src_buf = &state;
                  } else if (sva_history_shift_ == 0u && cb_idx < clocking_has_sampled.size() &&
                             clocking_has_sampled[cb_idx] &&
                             cb_idx < clocking_sampled_arrays.size()) {
                    const auto& smap = clocking_sampled_arrays[cb_idx];
                    if (const auto it = smap.find(ofr->field_name); it != smap.end())
                      sampled_elems = &it->second;
                  } else if (ofr->preponed_sample && !is_zero && sva_history_shift_ == 0u &&
                             preponed_state.ArrayCount() == state.ArrayCount()) {
                    src_buf = &preponed_state;
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) return std::nullopt;
  const ir::SimArray& arr = design.arrays[aid.Index()];
  const size_t total_keys = prefix_keys.size() + rev_keys.size();
  if (total_keys > arr.dims.size()) return std::nullopt;

  uint32_t linear = 0u;
  bool ok = true;
  for (size_t d = 0u; d < total_keys; ++d) {
    const ir::IrExpr* ke =
        (d < prefix_keys.size()) ? prefix_keys[d] : rev_keys[total_keys - 1u - d];
    if (ke == nullptr) {
      ok = false;
      break;
    }
    const EvalVal kv = EvalExpr(design, state, *ke, locals, now, rec_depth + 1u);
    if (!kv.logic.IsKnown()) {
      ok = false;
      break;
    }
    const auto idx_i64 =
        static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
    const auto norm = arr.NormalizeIndex(d, idx_i64);
    if (!norm.has_value()) {
      ok = false;
      break;
    }
    linear = linear * arr.dims[d].count + *norm;
  }

  if (total_keys < arr.dims.size()) {
    if (!ok) {
      return EvalVal{.is_string = false,
                     .logic = Logic4::Zero(64u, false),
                     .runtime_hvl_kind = ir::HvlKind::kDynArray};
    }
    return MaterializeSimArraySubSlice(design, src_buf, aid, total_keys, linear, sampled_elems);
  }

  const std::optional<ir::HvlKind> elem_hk =
      (arr.hvl_elem_kind != ir::HvlKind::kNone)
          ? std::optional<ir::HvlKind>(arr.hvl_elem_kind)
          : ((rd.elem_kind != ir::HvlKind::kNone) ? std::optional<ir::HvlKind>(rd.elem_kind)
                                                  : std::nullopt);
  const bool is_real = rd.elem_is_real || arr.elem_is_real;
  if (!ok) {
    if (elem_hk.has_value()) {
      const bool is_s = (*elem_hk == ir::HvlKind::kString);
      return EvalVal{.is_string = is_s,
                     .logic = Logic4::Zero(is_s ? 1u : 64u, false),
                     .runtime_hvl_kind = elem_hk};
    }
    if (is_real) return EvalVal{.is_real = true, .real_val = 0.0, .logic = Logic4::Zero(64u, false)};
    return EvalVal{.logic = arr.elem_four_state ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                                : Logic4::Zero(arr.elem_width, arr.elem_signed)};
  }

  Logic4 val = arr.elem_init;
  if (sampled_elems != nullptr) {
    if (linear < sampled_elems->size()) val = (*sampled_elems)[linear];
  } else if (xprop_overlay_ != nullptr && src_buf == &state) {
    const auto ov = ReadXPropOverlayArr(aid, linear);
    val = ov.has_value() ? *ov : ReadArrayElemWithOverlay(state, aid, linear).value_or(arr.elem_init);
  } else {
    val = ReadArrayElemWithOverlay(*src_buf, aid, linear).value_or(arr.elem_init);
  }
  if (elem_hk == ir::HvlKind::kString) {
    return EvalVal{.is_string = true,
                   .logic = Logic4::Zero(1u),
                   .str = LookupLocalString(val.ToU64().value_or(0)),
                   .runtime_hvl_kind = ir::HvlKind::kString};
  }
  if (is_real) {
    const auto rv = std::bit_cast<double>(val.Resize(64, false).ToU64().value_or(0));
    return EvalVal{.is_real = true,
                   .real_val = rv,
                   .logic = std::move(val),
                   .runtime_hvl_kind = elem_hk};
  }
  return EvalVal{.is_string = false, .logic = std::move(val), .runtime_hvl_kind = elem_hk};
}

bool Kernel::Impl::CommitOrScheduleVifArrayIndexWrite(
    const ir::SimDesign& design, StateBuffer* state, const StateBuffer& ro_state,
    const ir::HvlIndexLval& target, const Logic4& rhs, const std::vector<Logic4>& locals,
    uint64_t now, ProcessId driver, bool is_nba, uint64_t delay_ticks, ir::HvlKind rhs_hvl_kind) {
  if (target.kind != ir::HvlKind::kFixedArrayRef && target.kind != ir::HvlKind::kDynArray) {
    return false;
  }

  std::vector<const ir::IrExpr*> rev_idxs;
  rev_idxs.push_back(target.key_expr.get());
  const ir::IrExpr* cur = target.handle_expr.get();
  std::optional<uint32_t> root_slot = target.local_slot;
  ir::HvlKind root_kind = target.kind;
  while (cur != nullptr) {
    if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&cur->node);
        hi != nullptr &&
        (hi->kind == ir::HvlKind::kFixedArrayRef || hi->kind == ir::HvlKind::kDynArray)) {
      rev_idxs.push_back(hi->key_expr.get());
      root_slot = hi->local_slot;
      root_kind = hi->kind;
      cur = hi->handle_expr.get();
    } else {
      break;
    }
  }

  std::vector<const ir::IrExpr*> prefix_idxs;
  ArrayId aid = ArrayId::Invalid();
  uint64_t oskew = 0u;
  bool is_cb = false;
  std::optional<uint32_t> cb_idx;

  if (cur == nullptr && root_slot.has_value() &&
      (root_kind == ir::HvlKind::kFixedArrayRef || root_kind == ir::HvlKind::kDynArray) &&
      active_ref_bindings_ != nullptr && *root_slot < active_ref_bindings_->size() &&
      (*active_ref_bindings_)[*root_slot].has_value() &&
      (*active_ref_bindings_)[*root_slot]->fixed_array.IsValid()) {
    aid = (*active_ref_bindings_)[*root_slot]->fixed_array;
  } else if (cur != nullptr && std::holds_alternative<ir::ArrayReadExpr>(cur->node)) {
    const auto& ar = std::get<ir::ArrayReadExpr>(cur->node);
    aid = ResolveActiveArray(ar.array);
    prefix_idxs.reserve(ar.indices.size());
    for (const ir::IrExprPtr& ix : ar.indices) {
      prefix_idxs.push_back(ix.get());
    }
  } else if (cur != nullptr && std::holds_alternative<ir::ObjFieldReadIrExpr>(cur->node)) {
    const auto& ofr = std::get<ir::ObjFieldReadIrExpr>(cur->node);
    if (ofr.obj_expr == nullptr) return false;
    const bool check_scope = !ofr.clocking_name.empty() ||
                             target.kind == ir::HvlKind::kFixedArrayRef ||
                             std::holds_alternative<ir::ScopeHandleIrExpr>(ofr.obj_expr->node) ||
                             std::holds_alternative<ir::ScopeArrayIndexIrExpr>(
                                 ofr.obj_expr->node) ||
                             InferReceiverHvlKind(design, *ofr.obj_expr) ==
                                 ir::HvlKind::kVirtualInterface;
    if (!check_scope) return false;
    const EvalVal base = EvalExpr(design, ro_state, *ofr.obj_expr, locals, now, 0);
    const bool is_scope =
        !ofr.clocking_name.empty() ||
        std::holds_alternative<ir::ScopeHandleIrExpr>(ofr.obj_expr->node) ||
        std::holds_alternative<ir::ScopeArrayIndexIrExpr>(ofr.obj_expr->node) ||
        ResolveReceiverHvlKind(design, base, *ofr.obj_expr) == ir::HvlKind::kVirtualInterface;
    if (!is_scope) return false;
    const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
    if (raw_h == 0u || (raw_h - 1u) >= design.scopes.size()) return true;
    const ScopeId target_scope(raw_h - 1u);

    const bool is_vif_arr = (ofr.clocking_name == "$vif_arr");
    is_cb = !ofr.clocking_name.empty() && !is_vif_arr;
    if (is_cb) {
      cb_idx = LookupScopeClocking(target_scope, ofr.clocking_name);
      if (!cb_idx.has_value()) return true;
      const ir::SimClockingBlock& cb = design.clockings[*cb_idx];
      aid = ResolveClockingArray(cb, ofr.field_name);
      oskew = cb.output_skews.contains(ofr.field_name) ? cb.output_skews.at(ofr.field_name)
                                                       : cb.output_skew;
    } else {
      aid = LookupScopeArray(target_scope, ofr.field_name);
      if (!aid.IsValid() && LookupScopeSignal(target_scope, ofr.field_name).IsValid()) {
        return false;
      }
    }
  } else {
    return false;
  }

  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) return is_cb;
  const ir::SimArray& arr = design.arrays[aid.Index()];
  const size_t total_idxs = prefix_idxs.size() + rev_idxs.size();
  if (total_idxs > arr.dims.size()) return false;

  uint32_t linear = 0u;
  for (size_t d = 0u; d < total_idxs; ++d) {
    const ir::IrExpr* ix_e =
        (d < prefix_idxs.size()) ? prefix_idxs[d] : rev_idxs[total_idxs - 1u - d];
    if (ix_e == nullptr) return true;
    const EvalVal iv = EvalExpr(design, ro_state, *ix_e, locals, now, 0);
    if (!iv.logic.IsKnown()) return true;
    const auto norm = arr.NormalizeIndex(
        d, static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0)));
    if (!norm.has_value()) return true;
    linear = linear * arr.dims[d].count + *norm;
  }

  const bool defer_cb = is_cb && is_nba && delay_ticks == 0u && cb_idx.has_value() &&
                        !IsAtClockingEvent(*cb_idx, now) &&
                        design.clockings[*cb_idx].clock_sig.IsValid();
  const uint64_t total_delay = SatAddU64(delay_ticks, oskew);
  const bool is_re =
      is_cb || (driver.IsValid() && driver.Index() < procs.size() && procs[driver.Index()].is_reactive);
  auto select_dst_q = [&]() -> std::vector<NbaArrayWrite>* {
    if (total_delay > 0u) {
      TimeSlotExtras& ex = time_wheel[SatAddU64(now, total_delay)].EnsureExtras();
      return is_re ? &ex.delayed_re_nba_arrays : &ex.delayed_nba_arrays;
    }
    return is_re ? &re_nba_array_queue : &nba_array_queue;
  };
  if (total_idxs < arr.dims.size()) {
    if (defer_cb) {
      std::vector<NbaArrayWrite> writes;
      ScheduleNbaContainerHandleToSimArray(design, aid, total_idxs, linear, rhs, rhs_hvl_kind,
                                           writes);
      EnqueuePendingCycleArrayDrive(design.clockings[*cb_idx], 1u, oskew, std::move(writes));
    } else if (!is_nba && total_delay == 0u && state != nullptr) {
      WriteContainerHandleToSimArray(design, *state, aid, total_idxs, linear, rhs, rhs_hvl_kind);
    } else {
      ScheduleNbaContainerHandleToSimArray(design, aid, total_idxs, linear, rhs, rhs_hvl_kind,
                                           *select_dst_q());
    }
    return true;
  }

  std::optional<int64_t> slice_lsb;
  uint32_t slice_w = 0u;
  Logic4 write_val = rhs;
  if (target.slice.has_value()) {
    const ResolvedBitSlice r = ResolveBitSliceChain(
        *target.slice, arr.elem_width,
        [&](const ir::IrExpr& e) { return EvalExpr(design, ro_state, e, locals, now, 0).logic; });
    if (r.unknown) return true;
    const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
    if (!cl.has_value()) return true;
    if (cl->src_bit_offset > 0u || cl->write_width < r.width)
      write_val =
          ExtractSlice(rhs.Resize(r.width, false), cl->src_bit_offset, cl->write_width, false);
    slice_lsb = static_cast<int64_t>(cl->dst_bit_offset);
    slice_w = cl->write_width;
  }
  if (defer_cb) {
    std::vector<NbaArrayWrite> writes;
    writes.push_back(NbaArrayWrite{aid, linear, slice_lsb, slice_w, std::move(write_val)});
    EnqueuePendingCycleArrayDrive(design.clockings[*cb_idx], 1u, oskew, std::move(writes));
    return true;
  }
  if (!is_nba && total_delay == 0u && state != nullptr) {
    CommitArrayWrite(*state, aid, linear, write_val, slice_lsb, slice_w);
    return true;
  }
  select_dst_q()->push_back(NbaArrayWrite{aid, linear, slice_lsb, slice_w, std::move(write_val)});
  return true;
}

bool Kernel::Impl::TryCaptureFixedArrayRefOutTarget(const ir::SimDesign& design,
                                                    const StateBuffer& state,
                                                    const ir::HvlIndexLval& target,
                                                    const std::vector<Logic4>& locals,
                                                    uint64_t now, uint32_t rec_depth,
                                                    CapturedOutTarget& cap) {
  if (target.kind != ir::HvlKind::kFixedArrayRef && target.kind != ir::HvlKind::kDynArray) {
    return false;
  }
  std::vector<const ir::IrExpr*> rev_idxs;
  rev_idxs.push_back(target.key_expr.get());
  const ir::IrExpr* cur = target.handle_expr.get();
  std::optional<uint32_t> root_slot = target.local_slot;
  ir::HvlKind root_kind = target.kind;
  while (cur != nullptr) {
    if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&cur->node);
        hi != nullptr &&
        (hi->kind == ir::HvlKind::kFixedArrayRef || hi->kind == ir::HvlKind::kDynArray)) {
      rev_idxs.push_back(hi->key_expr.get());
      root_slot = hi->local_slot;
      root_kind = hi->kind;
      cur = hi->handle_expr.get();
    } else {
      break;
    }
  }

  std::vector<const ir::IrExpr*> prefix_idxs;
  ArrayId aid = ArrayId::Invalid();
  if (cur == nullptr && root_slot.has_value() &&
      (root_kind == ir::HvlKind::kFixedArrayRef || root_kind == ir::HvlKind::kDynArray) &&
      active_ref_bindings_ != nullptr && *root_slot < active_ref_bindings_->size() &&
      (*active_ref_bindings_)[*root_slot].has_value() &&
      (*active_ref_bindings_)[*root_slot]->fixed_array.IsValid()) {
    aid = (*active_ref_bindings_)[*root_slot]->fixed_array;
  } else if (cur != nullptr && std::holds_alternative<ir::ArrayReadExpr>(cur->node)) {
    const auto& ar = std::get<ir::ArrayReadExpr>(cur->node);
    aid = ResolveActiveArray(ar.array);
    prefix_idxs.reserve(ar.indices.size());
    for (const ir::IrExprPtr& ix : ar.indices) {
      prefix_idxs.push_back(ix.get());
    }
  } else if (cur != nullptr && std::holds_alternative<ir::ObjFieldReadIrExpr>(cur->node)) {
    const auto& ofr = std::get<ir::ObjFieldReadIrExpr>(cur->node);
    if (ofr.obj_expr == nullptr) return false;
    const bool check_scope = !ofr.clocking_name.empty() ||
                             target.kind == ir::HvlKind::kFixedArrayRef ||
                             std::holds_alternative<ir::ScopeHandleIrExpr>(ofr.obj_expr->node) ||
                             std::holds_alternative<ir::ScopeArrayIndexIrExpr>(
                                 ofr.obj_expr->node) ||
                             InferReceiverHvlKind(design, *ofr.obj_expr) ==
                                 ir::HvlKind::kVirtualInterface;
    if (!check_scope) return false;
    const EvalVal base = EvalExpr(design, state, *ofr.obj_expr, locals, now, rec_depth);
    const bool is_scope =
        !ofr.clocking_name.empty() ||
        std::holds_alternative<ir::ScopeHandleIrExpr>(ofr.obj_expr->node) ||
        std::holds_alternative<ir::ScopeArrayIndexIrExpr>(ofr.obj_expr->node) ||
        ResolveReceiverHvlKind(design, base, *ofr.obj_expr) == ir::HvlKind::kVirtualInterface;
    if (!is_scope) return false;
    const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
    if (raw_h == 0u || (raw_h - 1u) >= design.scopes.size()) {
      cap.kind = CapturedOutTarget::Kind::kNoop;
      return true;
    }
    const ScopeId target_scope(raw_h - 1u);
    if (ofr.clocking_name.empty() || ofr.clocking_name == "$vif_arr") {
      aid = LookupScopeArray(target_scope, ofr.field_name);
      if (!aid.IsValid() && LookupScopeSignal(target_scope, ofr.field_name).IsValid()) {
        return false;
      }
    } else if (const auto cb_opt = LookupScopeClocking(target_scope, ofr.clocking_name);
               cb_opt.has_value()) {
      aid = ResolveClockingArray(design.clockings[*cb_opt], ofr.field_name);
    }
  } else {
    return false;
  }

  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) return false;
  const ir::SimArray& arr = design.arrays[aid.Index()];
  const size_t total_idxs = prefix_idxs.size() + rev_idxs.size();
  if (total_idxs > arr.dims.size()) return false;

  uint32_t linear = 0u;
  for (size_t d = 0u; d < total_idxs; ++d) {
    const ir::IrExpr* ix_e =
        (d < prefix_idxs.size()) ? prefix_idxs[d] : rev_idxs[total_idxs - 1u - d];
    if (ix_e == nullptr) {
      cap.kind = CapturedOutTarget::Kind::kNoop;
      return true;
    }
    const EvalVal kv = EvalExpr(design, state, *ix_e, locals, now, rec_depth);
    if (!kv.logic.IsKnown()) {
      cap.kind = CapturedOutTarget::Kind::kNoop;
      return true;
    }
    const auto norm = arr.NormalizeIndex(
        d, static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0)));
    if (!norm.has_value()) {
      cap.kind = CapturedOutTarget::Kind::kNoop;
      return true;
    }
    linear = linear * arr.dims[d].count + *norm;
  }

  if (total_idxs < arr.dims.size()) {
    cap.kind = CapturedOutTarget::Kind::kArraySlice;
    cap.arr = aid;
    cap.linear_idx = linear;
    cap.slot = static_cast<uint32_t>(total_idxs);
    return true;
  }
  cap.kind = CapturedOutTarget::Kind::kFixedArrayRefElem;
  cap.arr = aid;
  cap.linear_idx = linear;
  if (target.slice.has_value()) {
    cap.has_slice = true;
    cap.slice = ResolveBitSliceChain(*target.slice, arr.elem_width, [&](const ir::IrExpr& e) {
      return EvalExpr(design, state, e, locals, now, rec_depth).logic;
    });
  }
  return true;
}

}  // namespace svpp::sim
