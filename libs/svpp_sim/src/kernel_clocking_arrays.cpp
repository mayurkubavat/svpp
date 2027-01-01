// =============================================================================
// kernel_clocking_arrays.cpp — Clocking/VIF Unpacked Arrays & Expr Event Waiters
// =============================================================================

/// @file kernel_clocking_arrays.cpp
/// @brief Runtime support for IEEE 1800-2023 §14 clocking/virtual-interface
///        unpacked array sampling and skewed drives, plus §9.4.2 general
///        expression & bit-select event waiters (`@(sig[i])`, `@(a & b)`).

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

uint64_t SatAddU64(uint64_t a, uint64_t b) noexcept {
  return (b > std::numeric_limits<uint64_t>::max() - a) ? std::numeric_limits<uint64_t>::max()
                                                        : (a + b);
}

std::vector<Logic4> SnapshotArrayElems(const ir::SimArray& arr, const StateBuffer& buf,
                                       ArrayId aid) {
  std::vector<Logic4> out;
  out.reserve(arr.total_elems);
  for (uint32_t i = 0u; i < arr.total_elems; ++i) {
    out.push_back(buf.ReadArrayElem(aid, i).value_or(arr.elem_init));
  }
  return out;
}

bool LogicVecCaseEqual(const std::vector<Logic4>& a, const std::vector<Logic4>& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0u; i < a.size(); ++i) {
    if (!EvalCaseEq(a[i], b[i], false).IsTrue()) return false;
  }
  return true;
}

}  // namespace

ArrayId Kernel::Impl::ResolveClockingArray(const ir::SimClockingBlock& cb,
                                           const std::string& name) const noexcept {
  if (const auto it = cb.arrays.find(name); it != cb.arrays.end()) return it->second;
  return LookupScopeArray(cb.owner_scope, name);
}

void Kernel::Impl::ScheduleNbaContainerHandleToSimArray(const ir::SimDesign& design, ArrayId ra,
                                                        size_t start_dim, uint32_t prefix_linear,
                                                        const Logic4& src_handle,
                                                        ir::HvlKind src_hvl_kind,
                                                        std::vector<NbaArrayWrite>& arr_q) {
  if (!ra.IsValid() || ra.Index() >= design.arrays.size()) return;
  const ir::SimArray& arr = design.arrays[ra.Index()];
  if (start_dim >= arr.dims.size()) return;
  const bool leaf_cont = (arr.hvl_elem_kind == ir::HvlKind::kQueue ||
                          arr.hvl_elem_kind == ir::HvlKind::kDynArray ||
                          arr.hvl_elem_kind == ir::HvlKind::kAssocArray);
  const auto sched_dim = [&](auto&& rec, size_t d, uint32_t lp, uint32_t h, ir::HvlKind ck) -> void {
    if (h == 0u) return;
    const QueueSlot* q = (ck == ir::HvlKind::kQueue) ? hvl_heap.GetQueue(h) : nullptr;
    const DynArraySlot* da = (q == nullptr) ? hvl_heap.GetDynArray(h) : nullptr;
    if (q == nullptr && da == nullptr && ck != ir::HvlKind::kQueue) q = hvl_heap.GetQueue(h);
    const size_t src_n = q ? q->Size() : (da ? da->Size() : 0u);
    const uint32_t count = static_cast<uint32_t>(std::min<size_t>(arr.dims[d].count, src_n));
    const ir::HvlKind raw_ek = q ? q->elem_kind : (da ? da->elem_kind : ir::HvlKind::kNone);
    const ir::HvlKind child_ck = (raw_ek == ir::HvlKind::kQueue || raw_ek == ir::HvlKind::kDynArray)
                                     ? raw_ek : ir::HvlKind::kDynArray;
    std::vector<HvlValue> snap;
    snap.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) snap.push_back(q ? q->Get(i) : da->Get(i));
    for (uint32_t i = 0u; i < count; ++i) {
      const uint32_t lin = lp * arr.dims[d].count + i;
      if (d + 1u == arr.dims.size()) {
        Logic4 val = leaf_cont ? CloneContainerIfNeeded(arr.hvl_elem_kind, raw_ek, snap[i].bits)
                               : ResizeForAssign(snap[i].bits, arr.elem_width, arr.elem_signed);
        if (!leaf_cont && !arr.elem_four_state) val = val.ToTwoState();
        arr_q.push_back(NbaArrayWrite{ra, lin, std::nullopt, 0u, std::move(val)});
      } else {
        rec(rec, d + 1u, lin, snap[i].AsHandle(), child_ck);
      }
    }
  };
  sched_dim(sched_dim, start_dim, prefix_linear,
            static_cast<uint32_t>(src_handle.ToU64().value_or(0)), src_hvl_kind);
}

void Kernel::Impl::InitClockingArrayRuntime(const ir::SimDesign& design) {
  track_clocking_arr_history = false;
  tracked_clocking_arr_history.clear();
  arr_to_clocking_history.clear();
  clocking_sampled_arrays.assign(design.clockings.size(), {});
  preponed_clocking_sampled_arrays.clear();
  scope_array_by_name.assign(design.scopes.size(), {});
  pending_cycle_array_drives_by_clk_.clear();
  expr_waiters_by_sig_.assign(design.signals.size(), {});
  expr_waiters_by_arr_.assign(design.arrays.size(), {});
  expr_waiters_by_clocking_.assign(design.clockings.size(), {});
  expr_waiters_by_obj_field_.clear();
  proc_waiting_obj_field_keys_.clear();
  expr_event_waiters_always_poll_.clear();

  for (size_t si = 0u; si < design.scopes.size(); ++si) {
    const ir::SimScope& sc = design.scopes[si];
    if (sc.arrays.empty()) continue;
    auto& amap = scope_array_by_name[si];
    amap.reserve(sc.arrays.size());
    for (ArrayId aid : sc.arrays) {
      if (aid.IsValid() && aid.Index() < design.arrays.size())
        amap.try_emplace(design.arrays[aid.Index()].name, aid);
    }
  }

  auto reg_arr_skew = [&](ArrayId aid, uint64_t skew) {
    if (!aid.IsValid() || skew == 0u || aid.Index() >= design.arrays.size()) return;
    if (const auto it = arr_to_clocking_history.find(aid.raw);
        it != arr_to_clocking_history.end()) {
      tracked_clocking_arr_history[it->second].max_skew =
          std::max(tracked_clocking_arr_history[it->second].max_skew, skew);
    } else {
      arr_to_clocking_history.emplace(aid.raw, tracked_clocking_arr_history.size());
      tracked_clocking_arr_history.push_back(ClockingArrHistory{.arr = aid, .max_skew = skew});
    }
  };

  for (const ir::SimClockingBlock& cb : design.clockings) {
    for (const auto& [sn, sk] : cb.input_skews) {
      if (sk > 0u && !cb.signals.contains(sn)) reg_arr_skew(ResolveClockingArray(cb, sn), sk);
    }
  }
  track_clocking_arr_history = !tracked_clocking_arr_history.empty();
}

void Kernel::Impl::ResetClockingArrayRuntimeOnRestore() {
  for (auto& m : clocking_sampled_arrays) m.clear();
  preponed_clocking_sampled_arrays.clear();
  pending_cycle_array_drives_by_clk_.clear();
  for (auto& v : expr_waiters_by_sig_) v.clear();
  for (auto& v : expr_waiters_by_arr_) v.clear();
  for (auto& v : expr_waiters_by_clocking_) v.clear();
  expr_waiters_by_obj_field_.clear();
  proc_waiting_obj_field_keys_.clear();
  expr_event_waiters_always_poll_.clear();
  for (ClockingArrHistory& entry : tracked_clocking_arr_history) entry.entries.clear();
}

void Kernel::Impl::RecordClockingArrayHistory(uint64_t t, const StateBuffer& st) {
  if (!track_clocking_arr_history || owner_kernel_ == nullptr) return;
  const ir::SimDesign& design = owner_kernel_->design_;
  for (ClockingArrHistory& entry : tracked_clocking_arr_history) {
    if (!entry.arr.IsValid() || entry.arr.Index() >= design.arrays.size()) continue;
    std::vector<Logic4> snap = SnapshotArrayElems(design.arrays[entry.arr.Index()], st, entry.arr);
    auto& hist = entry.entries;
    if (!hist.empty() && hist.back().first == t) {
      hist.back().second = std::move(snap);
    } else if (hist.empty() || !LogicVecCaseEqual(hist.back().second, snap)) {
      hist.emplace_back(t, std::move(snap));
    }
    const uint64_t cutoff = (t >= entry.max_skew) ? (t - entry.max_skew) : 0u;
    while (hist.size() >= 2u && hist[1].first <= cutoff) {
      hist.pop_front();
    }
  }
}

std::optional<std::vector<Logic4>> Kernel::Impl::LookupClockingArrayHistory(ArrayId arr,
                                                                            uint64_t now,
                                                                            uint64_t skew) const {
  if (!track_clocking_arr_history || skew == 0u || !arr.IsValid()) return std::nullopt;
  const auto it = arr_to_clocking_history.find(arr.raw);
  if (it == arr_to_clocking_history.end()) return std::nullopt;
  const auto& entries = tracked_clocking_arr_history[it->second].entries;
  if (entries.empty()) return std::nullopt;
  const uint64_t sample_t = (now >= skew) ? (now - skew) : 0u;
  const auto ub = std::upper_bound(
      entries.begin(), entries.end(), sample_t,
      [](uint64_t t, const std::pair<uint64_t, std::vector<Logic4>>& e) { return t < e.first; });
  return (ub == entries.begin()) ? entries.front().second : std::prev(ub)->second;
}

void Kernel::Impl::SampleClockingBlockArrays(const ir::SimDesign& design, const StateBuffer& state,
                                             const StateBuffer& prep, uint32_t cb_idx, uint64_t now,
                                             bool& needs_zero_sample) {
  if (cb_idx >= design.clockings.size() || cb_idx >= clocking_sampled_arrays.size()) return;
  const ir::SimClockingBlock& cb = design.clockings[cb_idx];
  auto& sampled_map = clocking_sampled_arrays[cb_idx];
  for (const auto& [sname, iskew] : cb.input_skews) {
    if (cb.signals.contains(sname)) continue;
    const ArrayId aid = ResolveClockingArray(cb, sname);
    if (!aid.IsValid() || aid.Index() >= design.arrays.size()) continue;
    const ir::SimArray& arr = design.arrays[aid.Index()];
    const bool is_zero = cb.input_is_zero_skew.contains(sname) && cb.input_is_zero_skew.at(sname);
    if (is_zero) {
      needs_zero_sample = true;
      sampled_map.insert_or_assign(sname, SnapshotArrayElems(arr, state, aid));
    } else if (auto hist = LookupClockingArrayHistory(aid, now, iskew); hist.has_value()) {
      sampled_map.insert_or_assign(sname, std::move(*hist));
    } else {
      const StateBuffer& src = (prep.ArrayCount() == state.ArrayCount()) ? prep : state;
      sampled_map.insert_or_assign(sname, SnapshotArrayElems(arr, src, aid));
    }
  }
}

void Kernel::Impl::FlushObservedClockingArraySamples(const ir::SimDesign& design,
                                                     const StateBuffer& state, uint32_t cb_idx) {
  if (cb_idx >= design.clockings.size() || cb_idx >= clocking_sampled_arrays.size()) return;
  const ir::SimClockingBlock& cb = design.clockings[cb_idx];
  auto& sampled_map = clocking_sampled_arrays[cb_idx];
  for (const auto& [sname, is_zero] : cb.input_is_zero_skew) {
    if (!is_zero || cb.signals.contains(sname)) continue;
    const ArrayId aid = ResolveClockingArray(cb, sname);
    if (!aid.IsValid() || aid.Index() >= design.arrays.size()) continue;
    sampled_map.insert_or_assign(sname, SnapshotArrayElems(design.arrays[aid.Index()], state, aid));
    clocking_sampled_dirty = true;
  }
}

Kernel::Impl::EvalVal Kernel::Impl::MaterializeSimArraySubSlice(
    const ir::SimDesign& design, const StateBuffer* state, ArrayId aid, size_t start_dim,
    uint32_t prefix_linear, const std::vector<Logic4>* sampled_elems) {
  auto null_da = []() {
    return EvalVal{.is_string = false,
                   .logic = Logic4::Zero(64u, false),
                   .runtime_hvl_kind = ir::HvlKind::kDynArray};
  };
  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) return null_da();
  const ir::SimArray& arr = design.arrays[aid.Index()];
  const size_t ndims = arr.dims.size();
  if (start_dim >= ndims) return null_da();
  const bool leaf_is_handle = detail::IsGcTracedHvlKind(arr.hvl_elem_kind);
  const auto build = [&](auto&& self, size_t d, uint32_t lin_prefix) -> uint32_t {
    const bool is_leaf = (d + 1u == ndims);
    const ir::ArrayDimInfo& dim = arr.dims[d];
    const int64_t lo = std::min(dim.left, dim.right);
    const bool desc = (dim.left > dim.right);
    const uint32_t h = hvl_heap.AllocDynArray(
        is_leaf ? arr.elem_width : 64u, is_leaf ? arr.elem_signed : false, false, dim.count,
        is_leaf && !leaf_is_handle && arr.elem_four_state, lo, desc, !is_leaf || leaf_is_handle,
        is_leaf ? arr.embedded_handle_offsets : std::vector<uint32_t>{}, 0u,
        is_leaf ? arr.hvl_elem_kind : ir::HvlKind::kDynArray, {});
    if (h == 0u) {
      ReportHeapLimitIfExceeded();
      return 0u;
    }
    if (is_leaf) {
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        for (uint32_t i = 0u; i < dim.count && i < da->Size(); ++i) {
          const uint32_t lin = lin_prefix * dim.count + i;
          Logic4 v = arr.elem_init;
          if (sampled_elems != nullptr) {
            if (lin < sampled_elems->size()) v = (*sampled_elems)[lin];
          } else if (state != nullptr) {
            const std::optional<Logic4> ov =
                (xprop_overlay_ != nullptr && owner_kernel_ != nullptr &&
                 state == &owner_kernel_->state_)
                    ? ReadXPropOverlayArr(aid, lin)
                    : std::nullopt;
            v = ov.has_value() ? *ov
                               : ReadArrayElemWithOverlay(*state, aid, lin).value_or(arr.elem_init);
          }
          da->Set(i, HvlValue::FromLogic(v));
        }
      }
    } else {
      for (uint32_t i = 0u; i < dim.count; ++i) {
        const uint32_t ch = self(self, d + 1u, lin_prefix * dim.count + i);
        if (ch == 0u) return 0u;
        if (auto* da = hvl_heap.GetDynArray(h); da != nullptr && i < da->Size()) {
          da->Set(i, HvlValue::FromHandle(ch));
        }
      }
    }
    return h;
  };
  const uint32_t h = build(build, start_dim, prefix_linear);
  return EvalVal{.is_string = false,
                 .logic = Logic4::FromU64(64u, h, false),
                 .runtime_hvl_kind = ir::HvlKind::kDynArray};
}

Kernel::Impl::EvalVal Kernel::Impl::MaterializeLogicVecAsDynArray(
    const ir::SimDesign& design, ArrayId aid, const std::vector<Logic4>& elems) {
  return MaterializeSimArraySubSlice(design, nullptr, aid, 0u, 0u, &elems);
}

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
  ArrayId aid = ArrayId::Invalid();
  const std::vector<Logic4>* sampled_elems = nullptr;
  const StateBuffer* src_buf = &state;
  if (root_rd->kind == ir::HvlKind::kFixedArrayRef && root_rd->local_slot.has_value() &&
      active_ref_bindings_ != nullptr && *root_rd->local_slot < active_ref_bindings_->size()) {
    if (const auto& rb_opt = (*active_ref_bindings_)[*root_rd->local_slot];
        rb_opt.has_value() && rb_opt->fixed_array.IsValid()) {
      aid = rb_opt->fixed_array;
    }
  } else if (root_rd->handle_expr != nullptr) {
    if (const auto* ofr = std::get_if<ir::ObjFieldReadIrExpr>(&root_rd->handle_expr->node);
        ofr != nullptr && ofr->obj_expr != nullptr &&
        (!ofr->clocking_name.empty() || root_rd->kind == ir::HvlKind::kFixedArrayRef)) {
      const EvalVal base = EvalExpr(design, state, *ofr->obj_expr, locals, now, rec_depth + 1u);
      const bool is_scope =
          !ofr->clocking_name.empty() ||
          std::holds_alternative<ir::ScopeHandleIrExpr>(ofr->obj_expr->node) ||
          std::holds_alternative<ir::ScopeArrayIndexIrExpr>(ofr->obj_expr->node) ||
          ResolveReceiverHvlKind(design, base, *ofr->obj_expr) == ir::HvlKind::kVirtualInterface;
      if (is_scope) {
        const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
        if (raw_h == 0u || (raw_h - 1u) >= design.scopes.size()) {
          return EvalVal{.is_string = false, .logic = Logic4::AllX(1),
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
  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) return std::nullopt;
  const ir::SimArray& arr = design.arrays[aid.Index()];
  if (rev_keys.size() > arr.dims.size()) return std::nullopt;
  uint32_t linear = 0u;
  bool ok = true;
  for (size_t d = 0u; d < rev_keys.size(); ++d) {
    const ir::IrExpr* ke = rev_keys[rev_keys.size() - 1u - d];
    if (ke == nullptr) { ok = false; break; }
    const EvalVal kv = EvalExpr(design, state, *ke, locals, now, rec_depth + 1u);
    if (!kv.logic.IsKnown()) { ok = false; break; }
    const auto idx_i64 =
        static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
    const auto norm = arr.NormalizeIndex(d, idx_i64);
    if (!norm.has_value()) { ok = false; break; }
    linear = linear * arr.dims[d].count + *norm;
  }
  if (rev_keys.size() < arr.dims.size()) {
    if (!ok) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64u, false),
                     .runtime_hvl_kind = ir::HvlKind::kDynArray};
    }
    return MaterializeSimArraySubSlice(design, src_buf, aid, rev_keys.size(), linear,
                                       sampled_elems);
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
      return EvalVal{.is_string = is_s, .logic = Logic4::Zero(is_s ? 1u : 64u, false),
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
  if (is_real) {
    const auto rv = std::bit_cast<double>(val.Resize(64, false).ToU64().value_or(0));
    return EvalVal{.is_real = true, .real_val = rv, .logic = std::move(val),
                   .runtime_hvl_kind = elem_hk};
  }
  return EvalVal{.is_string = false, .logic = std::move(val), .runtime_hvl_kind = elem_hk};
}

void Kernel::Impl::EnqueuePendingCycleSignalDrive(
    SignalId clk_sig, ir::IrEdge clk_edge, const ir::IrExpr* clk_iff, uint64_t cycles,
    SignalId target_sig, uint64_t output_skew, std::optional<ClockingSlice> slice, Logic4 val,
    ProcessId driver, NetId net_id, DriverId net_driver, bool is_cb_drive) {
  if (!clk_sig.IsValid()) return;
  if (clk_sig.Index() >= has_pending_cycle_drive.size()) {
    has_pending_cycle_drive.resize(clk_sig.Index() + 1u, 0u);
  }
  has_pending_cycle_drive[clk_sig.Index()] = 1u;
  SetSignalHookFlag(clk_sig, kHookEventCovOrClocking);
  pending_cycle_drives_by_clk[clk_sig.raw].push_back(PendingCycleDrive{
      .clk_sig = clk_sig, .clk_edge = clk_edge, .clk_iff = clk_iff, .remaining_cycles = cycles,
      .target_sig = target_sig, .output_skew = output_skew, .slice = slice,
      .value = std::move(val), .driver = driver, .net_id = net_id, .net_driver = net_driver,
      .is_cb_drive = is_cb_drive});
}

void Kernel::Impl::EnqueuePendingCycleArrayDrive(const ir::SimClockingBlock& cb, uint64_t cycles,
                                                 uint64_t output_skew,
                                                 std::vector<NbaArrayWrite> writes) {
  if (!cb.clock_sig.IsValid()) return;
  if (cb.clock_sig.Index() >= has_pending_cycle_drive.size()) {
    has_pending_cycle_drive.resize(cb.clock_sig.Index() + 1u, 0u);
  }
  has_pending_cycle_drive[cb.clock_sig.Index()] = 1u;
  SetSignalHookFlag(cb.clock_sig, kHookEventCovOrClocking);
  pending_cycle_array_drives_by_clk_[cb.clock_sig.raw].push_back(PendingCycleArrayDrive{
      .clk_sig = cb.clock_sig, .clk_edge = cb.clock_edge, .clk_iff = cb.iff_expr.get(),
      .remaining_cycles = cycles, .output_skew = output_skew, .writes = std::move(writes)});
}

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::TryEvalClockingOrVifArrayRead(
    const ir::SimDesign& design, const StateBuffer& state, ScopeId target_scope,
    const ir::ObjFieldReadIrExpr& rd, uint64_t now) {
  auto eval_live_array = [&](ArrayId aid, const StateBuffer& buf) -> EvalVal {
    const ir::ArrayReadExpr whole{.array = aid, .indices = {}};
    static const std::vector<Logic4> kEmptyLocals;
    return MaterializeSimArrayAsDynArray(design, buf, whole, kEmptyLocals, now, 0u);
  };
  if (rd.clocking_name == "$vif_arr") {
    const ArrayId aid = LookupScopeArray(target_scope, rd.field_name);
    return aid.IsValid() ? std::optional<EvalVal>(eval_live_array(aid, state)) : std::nullopt;
  }
  if (!rd.clocking_name.empty()) {
    if (const auto cb_opt = LookupScopeClocking(target_scope, rd.clocking_name); cb_opt) {
      const uint32_t cb_idx = *cb_opt;
      const ir::SimClockingBlock& cb = design.clockings[cb_idx];
      if (cb.signals.contains(rd.field_name)) return std::nullopt;
      const ArrayId aid = ResolveClockingArray(cb, rd.field_name);
      if (!aid.IsValid()) return std::nullopt;
      if (sva_read_overlay_ != nullptr) return eval_live_array(aid, state);
      if (in_sampled_func_ && sva_history_shift_ == 0u) {
        if (cb_idx < preponed_clocking_has_sampled.size() && preponed_clocking_has_sampled[cb_idx] &&
            cb_idx < preponed_clocking_sampled_arrays.size()) {
          const auto& pmap = preponed_clocking_sampled_arrays[cb_idx];
          if (const auto it = pmap.find(rd.field_name); it != pmap.end())
            return MaterializeLogicVecAsDynArray(design, aid, it->second);
        }
        return eval_live_array(aid, state);
      }
      const bool is_zero = cb.input_is_zero_skew.contains(rd.field_name) &&
                           cb.input_is_zero_skew.at(rd.field_name);
      if (is_zero && sva_history_shift_ == 0u && clocking_has_sampled[cb_idx] &&
          clocking_last_event_time[cb_idx] == now &&
          std::ranges::find(pending_clocking_zero_samples, cb_idx) != pending_clocking_zero_samples.end())
        return eval_live_array(aid, state);
      if (sva_history_shift_ == 0u && cb_idx < clocking_has_sampled.size() &&
          clocking_has_sampled[cb_idx] && cb_idx < clocking_sampled_arrays.size()) {
        const auto& smap = clocking_sampled_arrays[cb_idx];
        if (const auto it = smap.find(rd.field_name); it != smap.end())
          return MaterializeLogicVecAsDynArray(design, aid, it->second);
      }
      const StateBuffer& src_buf = (rd.preponed_sample && !is_zero && sva_history_shift_ == 0u &&
                                    preponed_state.ArrayCount() == state.ArrayCount())
                                       ? preponed_state : state;
      return eval_live_array(aid, src_buf);
    }
  }
  const ArrayId aid = LookupScopeArray(target_scope, rd.field_name);
  return aid.IsValid() ? std::optional<EvalVal>(eval_live_array(aid, state)) : std::nullopt;
}

bool Kernel::Impl::CommitClockingOrVifWholeArrayWrite(
    const ir::SimDesign& design, StateBuffer& state, ScopeId target_scope,
    const ir::ObjFieldLval& target, const Logic4& rhs, ir::HvlKind rhs_hvl_kind,
    const std::vector<Logic4>& locals, uint64_t now, ProcessId driver, bool is_nba,
    uint64_t delay_ticks) {
  const bool is_vif_arr = (target.clocking_name == "$vif_arr");
  const bool is_cb = !target.clocking_name.empty() && !is_vif_arr;
  ArrayId aid = ArrayId::Invalid();
  uint64_t oskew = target.clocking_skew;
  std::optional<uint32_t> cb_idx;
  if (is_cb) {
    cb_idx = LookupScopeClocking(target_scope, target.clocking_name);
    if (!cb_idx.has_value()) return false;
    const ir::SimClockingBlock& cb = design.clockings[*cb_idx];
    if (cb.signals.contains(target.field_name)) return false;
    aid = ResolveClockingArray(cb, target.field_name);
    if (!aid.IsValid()) return false;
    oskew = cb.output_skews.contains(target.field_name) ? cb.output_skews.at(target.field_name)
                                                        : cb.output_skew;
  } else {
    aid = LookupScopeArray(target_scope, target.field_name);
    if (!aid.IsValid()) return false;
    oskew = 0u;
  }
  if (is_cb && is_nba && delay_ticks == 0u && cb_idx.has_value() &&
      !IsAtClockingEvent(*cb_idx, now) && design.clockings[*cb_idx].clock_sig.IsValid()) {
    std::vector<NbaArrayWrite> writes;
    ScheduleNbaContainerHandleToSimArray(design, aid, 0u, 0u, rhs, rhs_hvl_kind, writes);
    EnqueuePendingCycleArrayDrive(design.clockings[*cb_idx], 1u, oskew, std::move(writes));
    return true;
  }
  const uint64_t total_delay = SatAddU64(delay_ticks, oskew);
  if (!is_nba && total_delay == 0u) {
    WriteContainerHandleToSimArray(design, state, aid, 0u, 0u, rhs, rhs_hvl_kind);
    return true;
  }
  const bool is_re =
      is_cb || (driver.IsValid() && driver.Index() < procs.size() && procs[driver.Index()].is_reactive);
  std::vector<NbaArrayWrite>* dst_q = is_re ? &re_nba_array_queue : &nba_array_queue;
  if (total_delay > 0u) {
    TimeSlotExtras& ex = time_wheel[SatAddU64(now, total_delay)].EnsureExtras();
    dst_q = is_re ? &ex.delayed_re_nba_arrays : &ex.delayed_nba_arrays;
  }
  ScheduleNbaContainerHandleToSimArray(design, aid, 0u, 0u, rhs, rhs_hvl_kind, *dst_q);
  (void)locals;
  return true;
}

bool Kernel::Impl::CommitOrScheduleVifArrayIndexWrite(
    const ir::SimDesign& design, StateBuffer* state, const StateBuffer& ro_state,
    const ir::HvlIndexLval& target, const Logic4& rhs, const std::vector<Logic4>& locals,
    uint64_t now, ProcessId driver, bool is_nba, uint64_t delay_ticks, ir::HvlKind rhs_hvl_kind) {
  if (target.kind != ir::HvlKind::kFixedArrayRef || target.handle_expr == nullptr) return false;
  std::vector<const ir::IrExpr*> rev_idxs;
  rev_idxs.push_back(target.key_expr.get());
  const ir::IrExpr* cur = target.handle_expr.get();
  while (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&cur->node)) {
    rev_idxs.push_back(hi->key_expr.get());
    cur = hi->handle_expr.get();
    if (cur == nullptr) return true;
  }
  const auto* ofr = std::get_if<ir::ObjFieldReadIrExpr>(&cur->node);
  if (ofr == nullptr || ofr->obj_expr == nullptr) return false;
  const EvalVal base = EvalExpr(design, ro_state, *ofr->obj_expr, locals, now, 0);
  const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  if (raw_h == 0u || (raw_h - 1u) >= design.scopes.size()) return true;
  const ScopeId target_scope(raw_h - 1u);

  const bool is_vif_arr = (ofr->clocking_name == "$vif_arr");
  const bool is_cb = !ofr->clocking_name.empty() && !is_vif_arr;
  ArrayId aid = ArrayId::Invalid();
  uint64_t oskew = 0u;
  std::optional<uint32_t> cb_idx;
  if (is_cb) {
    cb_idx = LookupScopeClocking(target_scope, ofr->clocking_name);
    if (!cb_idx.has_value()) return true;
    const ir::SimClockingBlock& cb = design.clockings[*cb_idx];
    aid = ResolveClockingArray(cb, ofr->field_name);
    oskew = cb.output_skews.contains(ofr->field_name) ? cb.output_skews.at(ofr->field_name)
                                                      : cb.output_skew;
  } else {
    aid = LookupScopeArray(target_scope, ofr->field_name);
  }
  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) return true;
  const ir::SimArray& arr = design.arrays[aid.Index()];
  if (rev_idxs.size() > arr.dims.size()) return false;

  uint32_t linear = 0u;
  for (size_t d = 0u; d < rev_idxs.size(); ++d) {
    const ir::IrExpr* ix_e = rev_idxs[rev_idxs.size() - 1u - d];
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
  if (rev_idxs.size() < arr.dims.size()) {
    if (defer_cb) {
      std::vector<NbaArrayWrite> writes;
      ScheduleNbaContainerHandleToSimArray(design, aid, rev_idxs.size(), linear, rhs, rhs_hvl_kind,
                                           writes);
      EnqueuePendingCycleArrayDrive(design.clockings[*cb_idx], 1u, oskew, std::move(writes));
    } else if (!is_nba && total_delay == 0u && state != nullptr) {
      WriteContainerHandleToSimArray(design, *state, aid, rev_idxs.size(), linear, rhs, rhs_hvl_kind);
    } else {
      ScheduleNbaContainerHandleToSimArray(design, aid, rev_idxs.size(), linear, rhs, rhs_hvl_kind, *select_dst_q());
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
      write_val = ExtractSlice(rhs.Resize(r.width, false), cl->src_bit_offset, cl->write_width, false);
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

void Kernel::Impl::AdvancePendingCycleArrayDrives(const ir::SimDesign& design,
                                                  const StateBuffer& state, SignalId sig,
                                                  Bit4 old_lsb, Bit4 new_lsb, uint64_t now) {
  const auto bit = pending_cycle_array_drives_by_clk_.find(sig.raw);
  if (bit == pending_cycle_array_drives_by_clk_.end()) return;
  auto& bucket = bit->second;
  size_t widx = 0u;
  for (size_t i = 0u; i < bucket.size(); ++i) {
    PendingCycleArrayDrive& pd = bucket[i];
    if (MatchesEdge(pd.clk_edge, old_lsb, new_lsb) &&
        EvalEventIffGuard(design, state, pd.clk_iff, now)) {
      if (pd.remaining_cycles > 0u) --pd.remaining_cycles;
      if (pd.remaining_cycles == 0u) {
        auto& dst = (pd.output_skew > 0u)
                        ? time_wheel[SatAddU64(now, pd.output_skew)]
                              .EnsureExtras()
                              .delayed_re_nba_arrays
                        : re_nba_array_queue;
        for (auto& w : pd.writes) dst.push_back(std::move(w));
        continue;
      }
    }
    if (widx != i) bucket[widx] = std::move(pd);
    ++widx;
  }
  bucket.resize(widx);
}

bool Kernel::Impl::TryScheduleIntraCycleVifArrayDrive(
    const ir::SimDesign& design, const StateBuffer& state, const ir::AssignIrStmt& stmt,
    const Logic4& rhs, ir::HvlKind rhs_hvl_kind, const std::vector<Logic4>& locals, uint64_t now,
    uint64_t cycles) {
  const ir::ObjFieldReadIrExpr* ofr = nullptr;
  const ir::ObjFieldLval* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(stmt.lhs.target);
  const ir::HvlIndexLval* hil = ir::GetBoxedIf<ir::HvlIndexLval>(stmt.lhs.target);
  std::vector<const ir::IrExpr*> rev_idxs;
  if (hil != nullptr && hil->kind == ir::HvlKind::kFixedArrayRef && hil->handle_expr != nullptr) {
    rev_idxs.push_back(hil->key_expr.get());
    const ir::IrExpr* cur = hil->handle_expr.get();
    while (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&cur->node)) {
      rev_idxs.push_back(hi->key_expr.get());
      cur = hi->handle_expr.get();
      if (cur == nullptr) return false;
    }
    ofr = std::get_if<ir::ObjFieldReadIrExpr>(&cur->node);
  }
  const ir::IrExpr* obj_e = ofl ? ofl->obj_expr.get() : (ofr ? ofr->obj_expr.get() : nullptr);
  const std::string_view cb_name =
      ofl ? std::string_view(ofl->clocking_name)
          : (ofr ? std::string_view(ofr->clocking_name) : std::string_view{});
  const std::string_view fname =
      ofl ? std::string_view(ofl->field_name)
          : (ofr ? std::string_view(ofr->field_name) : std::string_view{});
  if (obj_e == nullptr || cb_name.empty() || cb_name == "$vif_arr") return false;
  const EvalVal base = EvalExpr(design, state, *obj_e, locals, now, 0);
  const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  if (raw_h == 0u || (raw_h - 1u) >= design.scopes.size()) return false;
  const auto cb_opt = LookupScopeClocking(ScopeId(raw_h - 1u), cb_name);
  if (!cb_opt.has_value()) return false;
  const ir::SimClockingBlock& cb = design.clockings[*cb_opt];
  const std::string fname_s(fname);
  if (cb.signals.contains(fname_s)) return false;
  const ArrayId aid = ResolveClockingArray(cb, fname_s);
  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) return false;
  const uint64_t oskew = cb.output_skews.contains(fname_s) ? cb.output_skews.at(fname_s) : cb.output_skew;

  std::vector<NbaArrayWrite> writes;
  if (ofl != nullptr) {
    ScheduleNbaContainerHandleToSimArray(design, aid, 0u, 0u, rhs, rhs_hvl_kind, writes);
  } else {
    const ir::SimArray& arr = design.arrays[aid.Index()];
    if (rev_idxs.size() > arr.dims.size()) return false;
    uint32_t linear = 0u;
    for (size_t d = 0u; d < rev_idxs.size(); ++d) {
      const EvalVal iv = EvalExpr(design, state, *rev_idxs[rev_idxs.size() - 1u - d], locals, now, 0);
      if (!iv.logic.IsKnown()) return true;
      const auto norm = arr.NormalizeIndex(
          d, static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0)));
      if (!norm.has_value()) return true;
      linear = linear * arr.dims[d].count + *norm;
    }
    if (rev_idxs.size() < arr.dims.size()) {
      ScheduleNbaContainerHandleToSimArray(design, aid, rev_idxs.size(), linear, rhs, rhs_hvl_kind,
                                           writes);
    } else {
      std::optional<int64_t> slice_lsb;
      uint32_t slice_w = 0u;
      Logic4 write_val = rhs;
      if (hil != nullptr && hil->slice.has_value()) {
        const ResolvedBitSlice r = ResolveBitSliceChain(
            *hil->slice, arr.elem_width,
            [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
        if (r.unknown) return true;
        const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
        if (!cl.has_value()) return true;
        if (cl->src_bit_offset > 0u || cl->write_width < r.width)
          write_val = ExtractSlice(rhs.Resize(r.width, false), cl->src_bit_offset, cl->write_width, false);
        slice_lsb = static_cast<int64_t>(cl->dst_bit_offset);
        slice_w = cl->write_width;
      }
      writes.push_back(NbaArrayWrite{aid, linear, slice_lsb, slice_w, std::move(write_val)});
    }
  }
  uint64_t eff_cycles = cycles;
  if (eff_cycles == 0u && !IsAtClockingEvent(*cb_opt, now)) {
    eff_cycles = 1u;
  }
  if (eff_cycles == 0u || !cb.clock_sig.IsValid()) {
    auto& dst = (oskew > 0u) ? time_wheel[SatAddU64(now, oskew)].EnsureExtras().delayed_re_nba_arrays
                             : re_nba_array_queue;
    for (auto& w : writes) dst.push_back(std::move(w));
    return true;
  }
  EnqueuePendingCycleArrayDrive(cb, eff_cycles, oskew, std::move(writes));
  return true;
}

}  // namespace svpp::sim
