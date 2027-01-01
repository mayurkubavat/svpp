// =============================================================================
// libs/svpp_vpi/src/vpi_session.cpp — VPI Session Lifecycle, Pools & Dispatch
// =============================================================================
//
// @file vpi_session.cpp
// @brief Implements `VpiSession` and `VpiSession::Impl` handle/callback pools,
//        reentrancy-safe deferred reclamation, `PhaseHook` event dispatch, and
//        `RetainVpiAbiSymbols()`.
//
// Invariants:
//   - Dynamic plugin loading (`dlopen`) and Python `cocotb` subprocess probing
//     (`fork`/`execvp`) live exclusively in `vpi_cocotb.cpp`.
//   - `RetainVpiAbiSymbols()` anchors every `vpi_*` C ABI symbol including
//     `vpi_get_delays` and `vpi_put_delays`.
// =============================================================================

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

thread_local VpiSession::Impl* g_active_vpi = nullptr;

bool IsOneShotReason(PLI_INT32 reason) noexcept {
  return reason == cbAfterDelay || reason == cbAtStartOfSimTime || reason == cbNBASynch ||
         reason == cbReadWriteSynch || reason == cbReadOnlySynch || reason == cbAtEndOfSimTime ||
         reason == cbNextSimTime || reason == cbStartOfSimulation || reason == cbEndOfSimulation;
}

constexpr size_t kMaxClockHistoryEdges = 4096u;

[[nodiscard]] bool MatchesAssertionEdge(ir::IrEdge edge, Bit4 prev, Bit4 cur) noexcept {
  if (prev == cur) {
    return false;
  }
  const bool pos =
      (prev == Bit4::kZero) || ((prev == Bit4::kX || prev == Bit4::kZ) && cur == Bit4::kOne);
  const bool neg =
      (prev == Bit4::kOne) || ((prev == Bit4::kX || prev == Bit4::kZ) && cur == Bit4::kZero);
  if (edge == ir::IrEdge::kPosedge) {
    return pos;
  }
  return (edge == ir::IrEdge::kNegedge) ? neg : ((edge == ir::IrEdge::kEdge) ? (pos || neg) : true);
}

void EraseCbFromVec(std::vector<uint32_t>& vec, uint32_t cb_idx) {
  std::erase(vec, cb_idx);
}

}  // namespace

VpiSession::Impl*& ActiveVpiImpl() noexcept {
  return g_active_vpi;
}

VpiSession::Impl::Impl(const ir::SimDesign& d, sim::Kernel& k) : design(d), kernel(k) {
  scope_param_handles.resize(design.scopes.size());
  scope_gen_arrays.resize(design.scopes.size());
  signal_in_gen_scope.assign(design.signals.size(), false);
  array_in_gen_scope.assign(design.arrays.size(), false);
  sig_vc_watchers.resize(design.signals.size());

  for (const ir::SimScope& sc : design.scopes) {
    const auto sc_idx = static_cast<uint32_t>(sc.id.Index());
    scope_handles[sc_idx] = AllocStatic(HandleKind::kScope, sc_idx);
    for (uint32_t p = 0; p < static_cast<uint32_t>(sc.localparams.size()); ++p) {
      vpiHandle raw_p = AllocStatic(HandleKind::kParameter, sc_idx, p);
      scope_param_handles[sc_idx].push_back(raw_p);
      param_by_path.emplace(sc.full_path + "." + sc.localparams[p].first, raw_p);
    }
  }
  for (const ir::SimSignal& sig : design.signals) {
    const auto sig_idx = static_cast<uint32_t>(sig.id.Index());
    signal_handles[sig_idx] = AllocStatic(HandleKind::kSignal, sig_idx);
  }
  alias_handles.reserve(design.signal_aliases.size());
  for (uint32_t ai = 0u; ai < static_cast<uint32_t>(design.signal_aliases.size()); ++ai) {
    alias_handles.push_back(AllocStatic(HandleKind::kSignalAlias, ai));
  }
  for (const ir::SimArray& arr : design.arrays) {
    const auto arr_idx = static_cast<uint32_t>(arr.id.Index());
    array_handles[arr_idx] = AllocStatic(HandleKind::kArray, arr_idx);
  }
  BuildGenScopeHierarchy();
  BuildAssertionTable();
  kernel.SetVpiCheckpointHook(this);
  kernel.SetUvmHdlHook(this);
}

VpiSession::Impl::~Impl() {
  if (alive_token != nullptr) {
    *alive_token = false;
    alive_token.reset();
  }
  if (kernel.GetUvmHdlHook() == this) {
    kernel.SetUvmHdlHook(nullptr);
  }
  if (kernel.GetVpiCheckpointHook() == this) {
    kernel.SetVpiCheckpointHook(nullptr);
  }
  if (!keep_libs_open) {
    for (void* lib : loaded_libs) {
      if (lib != nullptr) {
        DynCloseLib(lib);
      }
    }
  }
}

vpiHandle VpiSession::Impl::EncodeStaticHandle(uint32_t slot) noexcept {
  // Bit 0 == 0 marks a static structural handle; 1-based slot ensures non-null encoding.
  const uintptr_t bits = (static_cast<uintptr_t>(slot) + 1u) << 1u;
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  return reinterpret_cast<vpiHandle>(bits);
}

vpiHandle VpiSession::Impl::EncodeTransientHandle(uint32_t slot, uint32_t gen) noexcept {
  // Bit 0 == 1 marks a transient handle: bits [1..32] = slot, bits [33..63] = 31-bit ABA gen.
  static_assert(sizeof(uintptr_t) >= 8u, "64-bit uintptr_t required for tagged VPI ABA handles");
  const uintptr_t bits = uintptr_t{1u} | (static_cast<uintptr_t>(slot) << 1u) |
                         (static_cast<uintptr_t>(gen & 0x7FFF'FFFFu) << 33u);
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  return reinterpret_cast<vpiHandle>(bits);
}

HandleObj* VpiSession::Impl::ResolveHandle(vpiHandle raw) noexcept {
  if (raw == nullptr) {
    return nullptr;
  }
  const auto bits = reinterpret_cast<uintptr_t>(raw);
  if ((bits & uintptr_t{1u}) == 0u) {
    const uintptr_t idx1 = bits >> 1u;
    if (idx1 == 0u || (idx1 - 1u) >= static_handles.size()) {
      return nullptr;
    }
    HandleObj& obj = static_handles[static_cast<size_t>(idx1 - 1u)];
    return obj.in_use ? &obj : nullptr;
  }
  const auto slot = static_cast<uint32_t>((bits >> 1u) & 0xFFFF'FFFFu);
  const auto gen = static_cast<uint32_t>((bits >> 33u) & 0x7FFF'FFFFu);
  if (slot >= transient_pool.size() || gen == 0u) {
    return nullptr;
  }
  HandleObj& obj = transient_pool[slot];
  if (!obj.in_use || obj.generation != gen) {
    return nullptr;
  }
  return &obj;
}

const HandleObj* VpiSession::Impl::ResolveHandle(vpiHandle raw) const noexcept {
  return const_cast<VpiSession::Impl*>(this)->ResolveHandle(raw);
}

vpiHandle VpiSession::Impl::AllocStatic(HandleKind kind, uint32_t index, uint32_t sub_index) {
  const auto slot = static_cast<uint32_t>(static_handles.size());
  HandleObj& obj = static_handles.emplace_back();
  obj.kind = kind;
  obj.index = index;
  obj.sub_index = sub_index;
  obj.pool_slot = slot;
  obj.self_handle = EncodeStaticHandle(slot);
  obj.is_static = true;
  obj.in_use = true;
  return obj.self_handle;
}

HandleObj* VpiSession::Impl::AllocTransient(HandleKind kind) {
  uint32_t slot = 0;
  if (!free_transient_slots.empty()) {
    slot = free_transient_slots.back();
    free_transient_slots.pop_back();
    HandleObj& obj = transient_pool[slot];
    const uint32_t next_gen = (obj.generation >= 0x7FFF'FFFFu) ? 1u : (obj.generation + 1u);
    obj = HandleObj{};
    obj.kind = kind;
    obj.pool_slot = slot;
    obj.generation = next_gen;
    obj.self_handle = EncodeTransientHandle(slot, next_gen);
    obj.is_static = false;
    obj.in_use = true;
    ++active_transient_handles;
    return &obj;
  }
  slot = static_cast<uint32_t>(transient_pool.size());
  HandleObj& obj = transient_pool.emplace_back();
  obj.kind = kind;
  obj.pool_slot = slot;
  obj.generation = 1u;
  obj.self_handle = EncodeTransientHandle(slot, 1u);
  obj.is_static = false;
  obj.in_use = true;
  ++active_transient_handles;
  return &obj;
}

void VpiSession::Impl::FreeTransient(vpiHandle raw) {
  HandleObj* obj = ResolveHandle(raw);
  if (obj == nullptr || obj->is_static || !obj->in_use) {
    return;
  }
  if (dispatch_depth > 0u) {
    obj->in_use = false;
    deferred_free_handles.push_back(obj->pool_slot);
    if (active_transient_handles > 0u) {
      --active_transient_handles;
    }
    return;
  }
  obj->in_use = false;
  obj->iter_items.clear();
  obj->iter_pos = 0;
  free_transient_slots.push_back(obj->pool_slot);
  if (active_transient_handles > 0u) {
    --active_transient_handles;
  }
}

void VpiSession::Impl::DrainDeferredFrees() {
  if (dispatch_depth > 0u) {
    return;
  }
  for (uint32_t cb_idx : deferred_free_cbs) {
    if (cb_idx < callbacks.size() && !callbacks[cb_idx].active) {
      free_cb_slots.push_back(cb_idx);
    }
  }
  deferred_free_cbs.clear();
  for (uint32_t slot : deferred_free_handles) {
    if (slot < transient_pool.size() && !transient_pool[slot].in_use) {
      transient_pool[slot].iter_items.clear();
      transient_pool[slot].iter_pos = 0;
      free_transient_slots.push_back(slot);
    }
  }
  deferred_free_handles.clear();
  DrainDeferredAssertionFrees();
}

uint32_t VpiSession::Impl::AllocCallbackSlot() {
  if (!free_cb_slots.empty()) {
    const uint32_t idx = free_cb_slots.back();
    free_cb_slots.pop_back();
    const uint32_t next_gen = callbacks[idx].generation + 1u;
    callbacks[idx] = RegisteredCb{};
    callbacks[idx].generation = next_gen;
    callbacks[idx].active = true;
    ++active_callbacks;
    return idx;
  }
  const auto idx = static_cast<uint32_t>(callbacks.size());
  RegisteredCb& cb = callbacks.emplace_back();
  cb.generation = 1u;
  cb.active = true;
  ++active_callbacks;
  return idx;
}

void VpiSession::Impl::UnregisterWatcher(uint32_t cb_idx) {
  if (cb_idx >= callbacks.size()) {
    return;
  }
  const RegisteredCb& cb = callbacks[cb_idx];
  if (cb.reason == cbValueChange) {
    size_t removed = 0u;
    if (cb.watch_kind == HandleKind::kSignal || cb.watch_kind == HandleKind::kBitSelect ||
        cb.watch_kind == HandleKind::kStructMember) {
      if (cb.watch_primary < sig_vc_watchers.size()) {
        removed = std::erase(sig_vc_watchers[cb.watch_primary], cb_idx);
        if (sig_vc_watchers[cb.watch_primary].empty()) {
          last_watched_sig_val.erase(cb.watch_primary);
        }
      }
    } else if (cb.watch_kind == HandleKind::kArrayWord) {
      const uint64_t key = MakeArrayWatchKey(cb.watch_primary, cb.watch_secondary);
      if (auto it = arr_vc_watchers.find(key); it != arr_vc_watchers.end()) {
        removed = std::erase(it->second, cb_idx);
        if (it->second.empty()) {
          arr_vc_watchers.erase(it);
        }
      }
    }
    active_vc_watchers_ = (active_vc_watchers_ >= removed) ? (active_vc_watchers_ - removed) : 0u;
  } else if (cb.reason == cbStartOfSimulation || cb.reason == cbEndOfSimulation) {
    EraseCbFromVec(lifecycle_cbs, cb_idx);
  } else if (cb.reason == cbForce || cb.reason == cbRelease) {
    EraseCbFromVec(force_release_cbs, cb_idx);
  }
}

void VpiSession::Impl::DeactivateCallback(uint32_t cb_idx, bool recycle_handle) {
  if (cb_idx >= callbacks.size() || !callbacks[cb_idx].active) {
    return;
  }
  UnregisterWatcher(cb_idx);
  vpiHandle h = callbacks[cb_idx].handle;
  callbacks[cb_idx].active = false;
  callbacks[cb_idx].handle = nullptr;
  callbacks[cb_idx].rtn = nullptr;
  if (active_callbacks > 0u) {
    --active_callbacks;
  }
  if (recycle_handle && h != nullptr) {
    FreeTransient(h);
  }
  if (dispatch_depth > 0u) {
    deferred_free_cbs.push_back(cb_idx);
  } else {
    free_cb_slots.push_back(cb_idx);
  }
}

void VpiSession::Impl::DrainDeferredAssertionFrees() {
  if (dispatch_depth > 0u) {
    return;
  }
  for (uint32_t cb_idx : deferred_free_assertion_cbs) {
    if (cb_idx < assertion_cbs.size() && !assertion_cbs[cb_idx].active) {
      free_assertion_cb_slots.push_back(cb_idx);
    }
  }
  deferred_free_assertion_cbs.clear();
}

uint32_t VpiSession::Impl::AllocAssertionCbSlot() {
  const bool was_active = has_vpi_assertion_cbs_;
  uint32_t idx = 0u;
  if (!free_assertion_cb_slots.empty()) {
    idx = free_assertion_cb_slots.back();
    free_assertion_cb_slots.pop_back();
    assertion_cbs[idx] =
        AssertionCbEntry{.generation = assertion_cbs[idx].generation + 1u, .active = true};
  } else {
    idx = static_cast<uint32_t>(assertion_cbs.size());
    assertion_cbs.push_back(AssertionCbEntry{.generation = 1u, .active = true});
  }
  ++active_assertion_cbs_;
  ++active_callbacks;
  has_vpi_assertion_cbs_ = true;
  if (!was_active) {
    // Re-seed clock edge tracking from live state when assertion callbacks activate mid-sim.
    for (auto& [key, hist] : assertion_clk_history) {
      if (const auto v = kernel.State().ReadEffective(hist.sig); v.has_value() && v->Width() > 0u) {
        hist.prev_bit = v->Bit(0u);
        hist.has_prev = true;
      }
    }
  }
  return idx;
}

void VpiSession::Impl::DeactivateAssertionCb(uint32_t cb_idx, bool recycle_handle) {
  if (cb_idx >= assertion_cbs.size() || !assertion_cbs[cb_idx].active) {
    return;
  }
  vpiHandle h = assertion_cbs[cb_idx].handle;
  const bool was_vacuous = (assertion_cbs[cb_idx].reason == cbAssertionVacuousSuccess);
  assertion_cbs[cb_idx].active = false;
  assertion_cbs[cb_idx].handle = nullptr;
  assertion_cbs[cb_idx].rtn = nullptr;
  if (was_vacuous && active_vacuous_assertion_cbs_ > 0u) {
    --active_vacuous_assertion_cbs_;
  }
  active_assertion_cbs_ = (active_assertion_cbs_ > 0u) ? (active_assertion_cbs_ - 1u) : 0u;
  active_callbacks = (active_callbacks > 0u) ? (active_callbacks - 1u) : 0u;
  has_vpi_assertion_cbs_ = (active_assertion_cbs_ > 0u);
  if (recycle_handle && h != nullptr) {
    FreeTransient(h);
  }
  (dispatch_depth > 0u ? deferred_free_assertion_cbs : free_assertion_cb_slots).push_back(cb_idx);
}

void VpiSession::Impl::RecordAssertionClockEdge(uint64_t time, SignalId sig, const Logic4& value) {
  const auto kit = assertion_clk_keys_by_sig.find(sig.raw);
  if (kit == assertion_clk_keys_by_sig.end()) {
    return;
  }
  const Bit4 cur_bit = (value.Width() > 0u) ? value.Bit(0u) : Bit4::kX;
  for (uint64_t key : kit->second) {
    auto hit = assertion_clk_history.find(key);
    if (hit == assertion_clk_history.end()) {
      continue;
    }
    AssertionClockHistory& hist = hit->second;
    const Bit4 prev = hist.has_prev ? hist.prev_bit : Bit4::kX;
    hist.prev_bit = cur_bit;
    hist.has_prev = true;
    if (MatchesAssertionEdge(hist.edge, prev, cur_bit) &&
        (hist.edge_times.empty() || hist.edge_times.back() != time)) {
      if (hist.edge_times.size() >= kMaxClockHistoryEdges) {
        hist.edge_times.pop_front();
      }
      hist.edge_times.push_back(time);
    }
  }
}

char* VpiSession::Impl::InternStr(std::string s) {
  std::string& slot = str_ring[str_ring_pos];
  str_ring_pos = (str_ring_pos + 1u) % kStrRingSize;
  slot = std::move(s);
  return slot.data();
}

s_vpi_vecval_vpi* VpiSession::Impl::AllocVecBuf(std::vector<s_vpi_vecval_vpi> vec) {
  auto& slot = vec_ring[vec_ring_pos];
  vec_ring_pos = (vec_ring_pos + 1u) % kVecRingSize;
  slot = std::move(vec);
  last_vec_word_count = slot.size();
  return slot.data();
}

vpiHandle VpiSession::Impl::MakeConstIntHandle(int32_t val) {
  HandleObj* h = AllocTransient(HandleKind::kConstInt);
  h->const_int = val;
  return h->self_handle;
}

void VpiSession::Impl::RecordError(PLI_INT32 level, std::string code, std::string msg) {
  has_error = true;
  error_level = level;
  error_code = std::move(code);
  error_msg = std::move(msg);
}

void VpiSession::Impl::RebuildVlogArgv() {
  vlog_argv_ptrs.clear();
  vlog_argv_ptrs.reserve(vlog_args.size());
  for (std::string& s : vlog_args) {
    vlog_argv_ptrs.push_back(s.data());
  }
}

void VpiSession::Impl::FireOneCallback(uint32_t idx, uint32_t expected_gen,
                                       const Logic4* val_override,
                                       const std::string* str_override) {
  if (idx >= callbacks.size()) {
    return;
  }
  const RegisteredCb& slot = callbacks[idx];
  if (!slot.active || slot.rtn == nullptr ||
      (expected_gen != 0u && slot.generation != expected_gen)) {
    return;
  }
  const PLI_INT32 reason = slot.reason;
  auto* rtn = slot.rtn;
  vpiHandle obj = slot.obj;
  if (obj != nullptr && ResolveHandle(obj) == nullptr) {
    // Target transient handle was freed after registration; never expose a dead/recycled handle.
    if (slot.watch_kind == HandleKind::kSignal && signal_handles.contains(slot.watch_primary)) {
      obj = signal_handles[slot.watch_primary];
    } else {
      obj = nullptr;
    }
  }
  PLI_BYTE8* udata = slot.user_data;
  const PLI_INT32 fmt_req = slot.value_format;
  const bool is_real_obj =
      (slot.watch_kind == HandleKind::kSignal && slot.watch_primary < design.signals.size() &&
       design.signals[slot.watch_primary].is_real);

  // One-shot timed / synch callbacks auto-deactivate & reclaim before invoking `cb_rtn`
  // per IEEE 1800 §38.36.
  ++dispatch_depth;
  if (IsOneShotReason(reason)) {
    DeactivateCallback(idx, /*recycle_handle=*/true);
  }

  s_vpi_time tm{};
  tm.type = vpiSimTime;
  const uint64_t now = kernel.CurrentTime();
  tm.high = static_cast<PLI_UINT32>(now >> 32u);
  tm.low = static_cast<PLI_UINT32>(now & 0xFFFF'FFFFu);
  tm.real = static_cast<double>(now);

  s_vpi_value val{};
  val.format = fmt_req;
  bool has_val = false;
  if (str_override != nullptr && fmt_req != vpiSuppressVal) {
    val.format = vpiStringVal;
    val.value.str = InternStr(*str_override);
    has_val = true;
  } else if (val_override != nullptr && fmt_req != vpiSuppressVal) {
    FillVpiValue(*val_override, &val, is_real_obj, *this);
    has_val = true;
  }

  s_cb_data cb{};
  cb.reason = reason;
  cb.cb_rtn = rtn;
  cb.obj = obj;
  cb.time = &tm;
  cb.value = has_val ? &val : nullptr;
  cb.user_data = udata;

  const bool prev_ro = in_read_only_synch;
  if (reason == cbReadOnlySynch || reason == cbAtEndOfSimTime) {
    in_read_only_synch = true;
  }
  (void)rtn(&cb);
  in_read_only_synch = prev_ro;

  --dispatch_depth;
  DrainDeferredFrees();
}

void VpiSession::Impl::FireReason(PLI_INT32 reason) {
  std::vector<std::pair<uint32_t, uint32_t>> snapshot;
  snapshot.reserve(lifecycle_cbs.size());
  for (uint32_t cb_idx : lifecycle_cbs) {
    if (cb_idx < callbacks.size() && callbacks[cb_idx].active &&
        callbacks[cb_idx].reason == reason && callbacks[cb_idx].rtn != nullptr) {
      snapshot.emplace_back(cb_idx, callbacks[cb_idx].generation);
    }
  }
  for (const auto& [cb_idx, gen] : snapshot) {
    FireOneCallback(cb_idx, gen);
  }
}

void VpiSession::Impl::FireSignalReason(PLI_INT32 reason, const HandleObj& target_obj,
                                        const Logic4* full_sig_val, const Logic4* target_val) {
  struct PendingFire {
    uint32_t cb_idx = 0;
    uint32_t gen = 0;
    std::optional<Logic4> val;
  };
  std::vector<PendingFire> snapshot;
  snapshot.reserve(force_release_cbs.size());
  for (uint32_t cb_idx : force_release_cbs) {
    if (cb_idx >= callbacks.size()) {
      continue;
    }
    const RegisteredCb& cb = callbacks[cb_idx];
    if (!cb.active || cb.reason != reason || cb.rtn == nullptr) {
      continue;
    }
    if (!cb.has_watch_obj) {
      snapshot.push_back(PendingFire{
          .cb_idx = cb_idx,
          .gen = cb.generation,
          .val =
              target_val != nullptr
                  ? std::optional<Logic4>(*target_val)
                  : (full_sig_val != nullptr ? std::optional<Logic4>(*full_sig_val) : std::nullopt),
      });
      continue;
    }
    // Exact semantic match (independent of transient handle pointer identity).
    if (cb.watch_kind == target_obj.kind && cb.watch_primary == target_obj.index &&
        (cb.watch_kind == HandleKind::kSignal || cb.watch_secondary == target_obj.sub_index)) {
      snapshot.push_back(PendingFire{
          .cb_idx = cb_idx,
          .gen = cb.generation,
          .val = target_val != nullptr ? std::optional<Logic4>(*target_val) : std::nullopt,
      });
      continue;
    }
    // Parent signal `cbForce`/`cbRelease` fires when a bit-select or struct member is
    // forced/released.
    if (cb.watch_kind == HandleKind::kSignal &&
        (target_obj.kind == HandleKind::kBitSelect ||
         target_obj.kind == HandleKind::kStructMember) &&
        cb.watch_primary == target_obj.index) {
      snapshot.push_back(PendingFire{
          .cb_idx = cb_idx,
          .gen = cb.generation,
          .val = full_sig_val != nullptr ? std::optional<Logic4>(*full_sig_val) : std::nullopt,
      });
      continue;
    }
    // Child bit-select or struct-member watcher fires when the whole parent signal is
    // forced/released.
    if (target_obj.kind == HandleKind::kSignal && cb.watch_primary == target_obj.index &&
        full_sig_val != nullptr) {
      if (cb.watch_kind == HandleKind::kBitSelect) {
        Logic4 bit_lv = Logic4::Zero(1u, false);
        bit_lv.SetBit(0u, full_sig_val->Bit(cb.watch_secondary));
        snapshot.push_back(PendingFire{.cb_idx = cb_idx, .gen = cb.generation, .val = bit_lv});
      } else if (cb.watch_kind == HandleKind::kStructMember &&
                 cb.watch_primary < design.signals.size()) {
        const auto fields = design.signals[cb.watch_primary].StructFields();
        if (cb.watch_secondary < fields.size()) {
          const ir::StructFieldInfo& fld = fields[cb.watch_secondary];
          snapshot.push_back(PendingFire{
              .cb_idx = cb_idx,
              .gen = cb.generation,
              .val = ExtractBitSlice(*full_sig_val, fld.lsb_offset, fld.width, fld.is_signed),
          });
        }
      }
    }
  }
  for (const PendingFire& pf : snapshot) {
    FireOneCallback(pf.cb_idx, pf.gen, pf.val.has_value() ? &(*pf.val) : nullptr);
  }
}

void VpiSession::Impl::OnValueChange(uint64_t time, uint32_t delta, SignalId sig,
                                     const Logic4& value, ProcessId driver) {
  if (prev_hook != nullptr) {
    prev_hook->OnValueChange(time, delta, sig, value, driver);
  }
  if (has_vpi_assertion_cbs_) {
    RecordAssertionClockEdge(time, sig, value);
  }
  const auto sig_idx = static_cast<uint32_t>(sig.Index());
  if (sig_idx >= sig_vc_watchers.size() || sig_vc_watchers[sig_idx].empty()) {
    return;
  }
  std::optional<Logic4> prev_val;
  if (auto pit = last_watched_sig_val.find(sig_idx); pit != last_watched_sig_val.end()) {
    prev_val = pit->second;
    pit->second = value;
  }

  std::vector<std::pair<uint32_t, uint32_t>> snapshot;
  snapshot.reserve(sig_vc_watchers[sig_idx].size());
  for (uint32_t cb_idx : sig_vc_watchers[sig_idx]) {
    if (cb_idx < callbacks.size() && callbacks[cb_idx].active && callbacks[cb_idx].rtn != nullptr) {
      snapshot.emplace_back(cb_idx, callbacks[cb_idx].generation);
    }
  }

  const bool is_string_sig = (design.signals[sig_idx].hvl_kind == ir::HvlKind::kString);
  std::string str_val;
  if (is_string_sig) {
    str_val = kernel.ReadStringSignal(sig);
  }

  for (const auto& [cb_idx, gen] : snapshot) {
    if (cb_idx >= callbacks.size() || !callbacks[cb_idx].active ||
        callbacks[cb_idx].generation != gen) {
      continue;
    }
    const RegisteredCb& cb = callbacks[cb_idx];
    if (cb.watch_kind == HandleKind::kBitSelect) {
      const uint32_t bit_off = cb.watch_secondary;
      const Bit4 new_b = value.Bit(bit_off);
      if (prev_val.has_value() && prev_val->Bit(bit_off) == new_b) {
        continue;
      }
      Logic4 bit_lv = Logic4::Zero(1u, false);
      bit_lv.SetBit(0u, new_b);
      FireOneCallback(cb_idx, gen, &bit_lv);
    } else if (cb.watch_kind == HandleKind::kStructMember) {
      const auto fields = design.signals[sig_idx].StructFields();
      if (cb.watch_secondary >= fields.size()) {
        continue;
      }
      const ir::StructFieldInfo& fld = fields[cb.watch_secondary];
      const Logic4 new_f = ExtractBitSlice(value, fld.lsb_offset, fld.width, fld.is_signed);
      if (prev_val.has_value() &&
          ExtractBitSlice(*prev_val, fld.lsb_offset, fld.width, fld.is_signed) == new_f) {
        continue;
      }
      FireOneCallback(cb_idx, gen, &new_f);
    } else if (is_string_sig) {
      FireOneCallback(cb_idx, gen, nullptr, &str_val);
    } else {
      FireOneCallback(cb_idx, gen, &value);
    }
  }
}

void VpiSession::Impl::OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr,
                                          uint32_t linear_idx, const Logic4& value,
                                          ProcessId driver) {
  if (prev_hook != nullptr) {
    prev_hook->OnArrayValueChange(time, delta, arr, linear_idx, value, driver);
  }
  const uint64_t key = MakeArrayWatchKey(static_cast<uint32_t>(arr.Index()), linear_idx);
  const auto hit = arr_vc_watchers.find(key);
  if (hit == arr_vc_watchers.end() || hit->second.empty()) {
    return;
  }
  std::vector<std::pair<uint32_t, uint32_t>> snapshot;
  snapshot.reserve(hit->second.size());
  for (uint32_t cb_idx : hit->second) {
    if (cb_idx < callbacks.size() && callbacks[cb_idx].active && callbacks[cb_idx].rtn != nullptr) {
      snapshot.emplace_back(cb_idx, callbacks[cb_idx].generation);
    }
  }
  for (const auto& [cb_idx, gen] : snapshot) {
    FireOneCallback(cb_idx, gen, &value);
  }
}

VpiSession::VpiSession(const ir::SimDesign& design, sim::Kernel& kernel)
    : impl_(std::make_unique<Impl>(design, kernel)) {
  RetainVpiAbiSymbols();
  ActiveVpiImpl() = impl_.get();
  impl_->prev_hook = kernel.GetPhaseHook();
  kernel.SetPhaseHook(impl_.get());
}

VpiSession::~VpiSession() {
  impl_->kernel.SetPhaseHook(impl_->prev_hook);
  if (ActiveVpiImpl() == impl_.get()) {
    ActiveVpiImpl() = nullptr;
  }
}

void VpiSession::SetVlogArgs(std::vector<std::string> args) {
  impl_->vlog_args = std::move(args);
  impl_->RebuildVlogArgv();
}

void VpiSession::SetProductVersion(std::string version) {
  impl_->product_version = std::move(version);
}

Result<sim::RunResult> VpiSession::Run() {
  ActiveVpiImpl() = impl_.get();
  impl_->FireReason(cbStartOfSimulation);
  if (impl_->has_vpi_assertion_cbs_) {
    impl_->FireAssertionSysEvent(cbAssertionSysInitialized);
    impl_->FireAssertionSysEvent(cbAssertionSysStart);
  }
  SVPP_ASSIGN_OR_RETURN(sim::RunResult res, impl_->kernel.Run());
  if (impl_->has_vpi_assertion_cbs_) {
    impl_->FireAssertionSysEvent(cbAssertionSysEnd);
  }
  impl_->FireReason(cbEndOfSimulation);
  return res;
}

const std::string& VpiSession::VpiLog() const noexcept {
  return impl_->vpi_log;
}

size_t VpiSession::ActiveTransientHandleCount() const noexcept {
  return impl_->active_transient_handles;
}

size_t VpiSession::ActiveCallbackCount() const noexcept {
  return impl_->active_callbacks;
}

void RetainVpiAbiSymbols() noexcept {
  static volatile uintptr_t anchor = 0;
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_handle);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_handle_by_index);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_handle_by_name);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_iterate);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_scan);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_str);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_value);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_put_value);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_delays);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_put_delays);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_time);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_register_cb);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_remove_cb);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_register_assertion_cb);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_assertion_info);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_control);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_free_object);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_release_handle);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_get_vlog_info);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_chk_error);
  anchor ^= reinterpret_cast<uintptr_t>(&vpi_printf);
  RetainUvmHdlSymbols();
}

}  // namespace svpp::vpi
