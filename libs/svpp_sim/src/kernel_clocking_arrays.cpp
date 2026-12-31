// =============================================================================
// kernel_clocking_arrays.cpp — Clocking/VIF Unpacked Arrays & Expr Event Waiters
// =============================================================================

/// @file kernel_clocking_arrays.cpp
/// @brief Runtime support for IEEE 1800-2023 §14 clocking/virtual-interface
///        unpacked array sampling and skewed drives, plus §9.4.2 general
///        expression & bit-select event waiters (`@(sig[i])`, `@(a & b)`).

#include <algorithm>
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

Kernel::Impl::EvalVal Kernel::Impl::MaterializeLogicVecAsDynArray(
    const ir::SimDesign& design, ArrayId aid, const std::vector<Logic4>& elems) {
  auto null_da = []() {
    return EvalVal{.is_string = false,
                   .logic = Logic4::Zero(64u, false),
                   .runtime_hvl_kind = ir::HvlKind::kDynArray};
  };
  if (!aid.IsValid() || aid.Index() >= design.arrays.size()) return null_da();
  const ir::SimArray& arr = design.arrays[aid.Index()];
  const size_t ndims = arr.dims.size();
  if (ndims == 0u) return null_da();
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
          const Logic4 v = (lin < elems.size()) ? elems[lin] : arr.elem_init;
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
  const uint32_t h = build(build, 0u, 0u);
  return EvalVal{.is_string = false,
                 .logic = Logic4::FromU64(64u, h, false),
                 .runtime_hvl_kind = ir::HvlKind::kDynArray};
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
  if (is_cb) {
    const auto cb_opt = LookupScopeClocking(target_scope, target.clocking_name);
    if (!cb_opt.has_value()) return false;
    const ir::SimClockingBlock& cb = design.clockings[*cb_opt];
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
  if (is_cb) {
    const auto cb_opt = LookupScopeClocking(target_scope, ofr->clocking_name);
    if (!cb_opt.has_value()) return true;
    const ir::SimClockingBlock& cb = design.clockings[*cb_opt];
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
    if (!is_nba && total_delay == 0u && state != nullptr)
      WriteContainerHandleToSimArray(design, *state, aid, rev_idxs.size(), linear, rhs, rhs_hvl_kind);
    else
      ScheduleNbaContainerHandleToSimArray(design, aid, rev_idxs.size(), linear, rhs, rhs_hvl_kind, *select_dst_q());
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
  if (cycles == 0u || !cb.clock_sig.IsValid()) {
    auto& dst = (oskew > 0u) ? time_wheel[SatAddU64(now, oskew)].EnsureExtras().delayed_re_nba_arrays
                             : re_nba_array_queue;
    for (auto& w : writes) dst.push_back(std::move(w));
    return true;
  }
  if (cb.clock_sig.Index() >= has_pending_cycle_drive.size()) {
    has_pending_cycle_drive.resize(cb.clock_sig.Index() + 1u, 0u);
  }
  has_pending_cycle_drive[cb.clock_sig.Index()] = 1u;
  SetSignalHookFlag(cb.clock_sig, kHookEventCovOrClocking);
  pending_cycle_array_drives_by_clk_[cb.clock_sig.raw].push_back(PendingCycleArrayDrive{
      .clk_sig = cb.clock_sig, .clk_edge = cb.clock_edge, .clk_iff = cb.iff_expr.get(),
      .remaining_cycles = cycles, .output_skew = oskew, .writes = std::move(writes)});
  return true;
}

// =============================================================================
// General Expression & Bit-Select Event Waiters (IEEE 1800-2023 §9.4.2)
// =============================================================================

void Kernel::Impl::IndexExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                        std::shared_ptr<ExprEventWaiter> w,
                                        const std::vector<Logic4>& locals, uint64_t now) {
  if (!w || !w->proc.IsValid() || w->proc.Index() >= procs.size() || w->expr == nullptr) return;
  const ProcessId pid = w->proc;
  std::vector<SignalId> dep_sigs;
  std::vector<ArrayId> dep_arrs;
  std::vector<uint32_t> dep_cbs;
  bool need_always_poll = false;
  auto add_sig = [&](SignalId s) {
    const SignalId rs = ResolveActiveSignal(s);
    if (rs.IsValid() && rs.Index() < expr_waiters_by_sig_.size() &&
        std::ranges::find(dep_sigs, rs) == dep_sigs.end())
      dep_sigs.push_back(rs);
  };
  auto add_arr = [&](ArrayId a) {
    const ArrayId ra = ResolveActiveArray(a);
    if (ra.IsValid() && ra.Index() < expr_waiters_by_arr_.size() &&
        std::ranges::find(dep_arrs, ra) == dep_arrs.end())
      dep_arrs.push_back(ra);
  };
  auto add_cb = [&](uint32_t ci) {
    if (ci < expr_waiters_by_clocking_.size() && std::ranges::find(dep_cbs, ci) == dep_cbs.end())
      dep_cbs.push_back(ci);
  };
  auto collect = [&](auto&& self, const ir::IrExpr* e) -> void {
    if (e == nullptr) return;
    std::visit(
        [&](const auto& nd) {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            add_sig(nd.signal);
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            add_arr(nd.array);
            for (const auto& ix : nd.indices) self(self, ix.get());
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            self(self, nd.base.get());
            self(self, nd.lsb_expr.get());
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr> ||
                               std::is_same_v<T, ir::CastIrExpr>) {
            self(self, nd.operand.get());
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            self(self, nd.lhs.get());
            self(self, nd.rhs.get());
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            self(self, nd.cond.get());
            self(self, nd.then_expr.get());
            self(self, nd.else_expr.get());
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            for (const auto& p : nd.parts) self(self, p.get());
          } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            self(self, nd.dyn_count.get());
            for (const auto& p : nd.parts) self(self, p.get());
          } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
            self(self, nd.value.get());
            for (const auto& r : nd.ranges) { self(self, r.low.get()); self(self, r.high.get()); }
          } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
            self(self, nd.obj_expr.get());
            if (!nd.clocking_name.empty() && nd.clocking_name != "$vif_arr") {
              bool bound_cb = false;
              if (nd.obj_expr != nullptr) {
                if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&nd.obj_expr->node)) {
                  if (const auto cb_opt = LookupScopeClocking(sh->interface_scope, nd.clocking_name)) {
                    add_cb(*cb_opt);
                    bound_cb = true;
                  }
                }
              }
              if (!bound_cb) {
                for (uint32_t ci = 0u; ci < design.clockings.size(); ++ci) {
                  if (design.clockings[ci].name == nd.clocking_name) {
                    add_cb(ci);
                    bound_cb = true;
                  }
                }
              }
              if (!bound_cb) need_always_poll = true;
            } else if (nd.obj_expr != nullptr) {
              const EvalVal b = EvalExpr(design, state, *nd.obj_expr, locals, now, 0);
              const auto rh = static_cast<uint32_t>(b.logic.ToU64().value_or(0));
              const ir::HvlKind rk = ResolveReceiverHvlKind(design, b, *nd.obj_expr);
              if ((std::holds_alternative<ir::ScopeHandleIrExpr>(nd.obj_expr->node) ||
                   rk == ir::HvlKind::kVirtualInterface) &&
                  rh > 0u && (rh - 1u) < design.scopes.size()) {
                const ScopeId sc(rh - 1u);
                if (const SignalId sid = LookupScopeSignal(sc, nd.field_name); sid.IsValid())
                  add_sig(sid);
                else if (const ArrayId aid = LookupScopeArray(sc, nd.field_name); aid.IsValid())
                  add_arr(aid);
                else
                  need_always_poll = true;
              } else {
                need_always_poll = true;
              }
            }
          } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
            if (nd.handle_sig.IsValid()) add_sig(nd.handle_sig);
            self(self, nd.handle_expr.get());
            self(self, nd.key_expr.get());
            const ir::IrExpr* root = nd.handle_expr.get();
            while (root != nullptr) {
              if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&root->node))
                root = hi->handle_expr.get();
              else
                break;
            }
            const auto* rof = root ? std::get_if<ir::ObjFieldReadIrExpr>(&root->node) : nullptr;
            if (nd.kind != ir::HvlKind::kFixedArrayRef &&
                !(rof != nullptr && !rof->clocking_name.empty()))
              need_always_poll = true;
          } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
            if (!procs[pid.Index()].shared_local_cells.empty() ||
                ActiveRefBindingsForProc(pid) != nullptr)
              need_always_poll = true;
          } else if constexpr (std::is_same_v<T, ir::ConstExpr> ||
                               std::is_same_v<T, ir::StringConstExpr> ||
                               std::is_same_v<T, ir::ScopeHandleIrExpr>) {
          } else {
            need_always_poll = true;
          }
        },
        e->node);
  };
  collect(collect, w->expr);

  auto push_waiter = [&](std::vector<std::shared_ptr<ExprEventWaiter>>& vec) {
    if (vec.size() >= 8u && vec.size() == vec.capacity()) {
      std::erase_if(vec, [&](const std::shared_ptr<ExprEventWaiter>& ew) {
        return !ew || !ew->proc.IsValid() || ew->proc.Index() >= procs.size() ||
               procs[ew->proc.Index()].wait_gen != ew->wait_gen ||
               !procs[ew->proc.Index()].IsBlockedOn(ProcWaitKind::kEvent);
      });
    }
    vec.push_back(w);
  };
  for (SignalId s : dep_sigs) {
    push_waiter(expr_waiters_by_sig_[s.Index()]);
    SetSignalHookFlag(s, kHookDynamicWaiterOrAssignForce);
  }
  for (ArrayId a : dep_arrs) push_waiter(expr_waiters_by_arr_[a.Index()]);
  for (uint32_t ci : dep_cbs) push_waiter(expr_waiters_by_clocking_[ci]);
  if (need_always_poll || (dep_sigs.empty() && dep_arrs.empty() && dep_cbs.empty())) {
    expr_event_waiters_always_poll_.push_back(std::move(w));
  }
}

void Kernel::Impl::RegisterExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                           ProcessId pid, const ir::DynamicSensitivity& dev,
                                           const std::vector<Logic4>& locals, uint64_t now) {
  if (!pid.IsValid() || pid.Index() >= procs.size() || dev.target_expr == nullptr) return;
  const EvalVal init = EvalExpr(design, state, *dev.target_expr, locals, now, 0);
  auto w = std::make_shared<ExprEventWaiter>(ExprEventWaiter{
      .proc = pid, .wait_gen = procs[pid.Index()].wait_gen, .expr = dev.target_expr.get(),
      .edge = dev.edge, .iff_expr = dev.iff_expr.get(), .prev_val = init.logic,
      .prev_str = init.str, .prev_is_string = init.is_string});
  IndexExprEventWaiter(design, state, std::move(w), locals, now);
}

bool Kernel::Impl::CheckExprEventWaiterVec(const ir::SimDesign& design, const StateBuffer& state,
                                           uint64_t now,
                                           std::vector<std::shared_ptr<ExprEventWaiter>>& vec) {
  if (vec.empty()) return false;
  auto snap = std::move(vec);
  vec.clear();
  std::vector<std::shared_ptr<ExprEventWaiter>> rem;
  rem.reserve(snap.size());
  bool any_woke = false;
  for (auto& w : snap) {
    if (!w || !w->proc.IsValid() || w->proc.Index() >= procs.size() ||
        procs[w->proc.Index()].wait_gen != w->wait_gen ||
        !procs[w->proc.Index()].IsBlockedOn(ProcWaitKind::kEvent)) continue;
    if (EvalOneExprEventWaiter(design, state, *w, now)) {
      any_woke = true;
    } else if (w->proc.Index() < procs.size() && procs[w->proc.Index()].wait_gen == w->wait_gen &&
               procs[w->proc.Index()].IsBlockedOn(ProcWaitKind::kEvent)) {
      rem.push_back(std::move(w));
    }
  }
  for (auto& added : vec) rem.push_back(std::move(added));
  vec = std::move(rem);
  return any_woke;
}

void Kernel::Impl::CheckExprEventWaitersForSignal(SignalId sig) {
  if (owner_kernel_ && sig.IsValid() && sig.Index() < expr_waiters_by_sig_.size())
    (void)CheckExprEventWaiterVec(owner_kernel_->design_, owner_kernel_->state_,
                                  owner_kernel_->now_, expr_waiters_by_sig_[sig.Index()]);
}

void Kernel::Impl::CheckExprEventWaitersForArray(ArrayId arr) {
  if (owner_kernel_ && arr.IsValid() && arr.Index() < expr_waiters_by_arr_.size())
    (void)CheckExprEventWaiterVec(owner_kernel_->design_, owner_kernel_->state_,
                                  owner_kernel_->now_, expr_waiters_by_arr_[arr.Index()]);
}

void Kernel::Impl::CheckExprEventWaitersForClocking(uint32_t cb_idx) {
  if (owner_kernel_ && cb_idx < expr_waiters_by_clocking_.size() &&
      !expr_waiters_by_clocking_[cb_idx].empty())
    (void)CheckExprEventWaiterVec(owner_kernel_->design_, owner_kernel_->state_,
                                  owner_kernel_->now_, expr_waiters_by_clocking_[cb_idx]);
}

bool Kernel::Impl::PollAlwaysExprEventWaiters(const ir::SimDesign& design, const StateBuffer& state,
                                              uint64_t now) {
  return CheckExprEventWaiterVec(design, state, now, expr_event_waiters_always_poll_);
}

}  // namespace svpp::sim
