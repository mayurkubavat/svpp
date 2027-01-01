// =============================================================================
// libs/svpp_vpi/src/vpi_internal.hpp — Private VPI Session & Handle Internals
// =============================================================================
//
// @file vpi_internal.hpp
// @brief Shared private handle representation, generate-scope hierarchy tables,
//        IP-protection checks, bit-index normalization, and `VpiSession::Impl`
//        declaration shared across `svpp_vpi` translation units.
//
// Invariants:
//   - `NormalizeSignalBitIndex()` is the single source of truth for mapping SV
//     packed `[msb:lsb]` user indices to 0-based bit offsets (shared by
//     `vpi_handles.cpp` and `vpi_uvm_hdl.cpp`).
//   - `IsHandleVpiAllowed()` enforces IEEE 1735 IP-protection rights across
//     signals, arrays, parameters, generate scopes, modpaths, tchks, and
//     primitives.
//   - `VpiSession::Impl` forwards all `sim::PhaseHook` virtuals to `prev_hook`.
// =============================================================================

#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "svpp/vpi/vpi.hpp"

namespace svpp::vpi {

enum class HandleKind : uint8_t {
  kScope,
  kGenScopeArray,
  kGenScope,
  kSignal,
  kSignalAlias,
  kBitSelect,
  kStructMember,
  kArray,
  kArraySlice,
  kArrayWord,
  kParameter,
  kConstInt,
  kIterator,
  kCallback,
  kModPath,
  kTchk,
  kPrimitive,
  kAssertion,
  kAssertionCallback,
};

struct HandleObj {
  HandleKind kind = HandleKind::kScope;
  uint32_t index = 0;       ///< Primary ID (scope/signal/array/gen_arr/gen_scope/cb_idx)
  uint32_t sub_index = 0;   ///< Secondary ID (bit_offset/field_idx/param_idx/linear_base)
  uint32_t dim_depth = 0;   ///< For `kArraySlice`/`kArrayWord`: number of dimensions indexed
  int32_t user_index = 0;   ///< SV user index for `vpiIndex` (`kBitSelect`, `kArrayWord`, etc.)
  int32_t const_int = 0;    ///< Value for `kConstInt`
  uint32_t pool_slot = 0;   ///< Slot index in `static_handles` or `transient_pool`
  uint32_t generation = 0;  ///< ABA guard for recycled transient handles
  vpiHandle self_handle = nullptr;  ///< Tagged opaque `vpiHandle` encoding `(tag, slot, gen)`
  bool is_static = true;            ///< True for permanent structural handles
  bool in_use = true;               ///< False when sitting in `free_transient_slots`
  bool from_collapsed_input_alias = false;  ///< True when derived from a collapsed input port alias
  std::vector<vpiHandle> iter_items;
  size_t iter_pos = 0;
};

struct GenScopeEntry {
  std::string local_name;
  vpiHandle handle = nullptr;
};

struct GenScopeNode {
  uint32_t id = 0;
  uint32_t array_id = 0;
  ScopeId owner_scope = ScopeId::Invalid();
  int32_t gen_index = 0;
  vpiHandle parent_scope = nullptr;
  std::string name;
  std::string full_path;
  std::vector<GenScopeEntry> signals;
  std::vector<GenScopeEntry> arrays;
  std::vector<uint32_t> child_gen_arrays;
  std::vector<vpiHandle> child_scopes;
};

struct GenScopeArrayNode {
  uint32_t id = 0;
  ScopeId owner_scope = ScopeId::Invalid();
  vpiHandle parent_scope = nullptr;
  std::string name;
  std::string full_path;
  int32_t left_idx = 0;
  int32_t right_idx = 0;
  std::vector<uint32_t> scope_ids;  ///< Sorted by `gen_index`
};

struct RegisteredCb {
  vpiHandle handle = nullptr;
  PLI_INT32 reason = 0;
  PLI_INT32 (*rtn)(p_cb_data) = nullptr;
  vpiHandle obj = nullptr;
  PLI_BYTE8* user_data = nullptr;
  PLI_INT32 value_format = vpiSuppressVal;
  uint32_t generation = 0;
  // Indexed watcher metadata for O(1) lookup & unregister.
  bool has_watch_obj = false;
  HandleKind watch_kind = HandleKind::kScope;
  uint32_t watch_primary = 0;    ///< SignalId or ArrayId index
  uint32_t watch_secondary = 0;  ///< Bit offset / field_idx / linear array elem idx
  bool active = false;
};

struct AssertionEntry {
  uint32_t id = 0;
  std::optional<uint32_t> concurrent_idx;
  ScopeId scope = ScopeId::Invalid();
  SignalId clock_sig = SignalId::Invalid();
  ir::IrEdge clock_edge = ir::IrEdge::kPosedge;
  SignalId primary_expr_sig = SignalId::Invalid();
  std::string name;
  std::string full_name;
  std::string event_label;
  PLI_INT32 vpi_type = vpiAssert;
  bool is_concurrent = true;
  bool is_deferred = false;
  bool is_final = false;
  SourceLoc loc = SourceLoc::Unknown();
  vpiHandle handle = nullptr;
  bool locked = false;
  bool enabled = true;
  bool step_enabled = false;
};

struct AssertionCbEntry {
  vpiHandle handle = nullptr;
  PLI_INT32 reason = 0;
  vpi_assertion_callback_func* rtn = nullptr;
  vpiHandle assertion = nullptr;
  std::optional<uint32_t> assertion_idx;
  PLI_BYTE8* user_data = nullptr;
  uint32_t generation = 0;
  bool active = false;
};

struct AssertionClockHistory {
  SignalId sig = SignalId::Invalid();
  ir::IrEdge edge = ir::IrEdge::kPosedge;
  Bit4 prev_bit = Bit4::kX;
  bool has_prev = false;
  std::deque<uint64_t> edge_times;
};

uint64_t ReadVpiTime(p_vpi_time tp, const ir::TimescaleInfo& ts,
                     int32_t global_precision_exp) noexcept;
void FillVpiValue(const Logic4& lv, p_vpi_value value_p, bool is_real, VpiSession::Impl& ctx);
Logic4 DecodeVpiValue(p_vpi_value value_p, uint32_t width, bool is_signed, bool is_real);
void CollectDelayIterItems(VpiSession::Impl& ctx, PLI_INT32 type, ScopeId scope_id,
                           std::vector<vpiHandle>& items);
std::optional<PLI_INT32> GetDelayObjIntProp(VpiSession::Impl& ctx, const HandleObj& obj,
                                            PLI_INT32 property);
std::optional<PLI_BYTE8*> GetDelayObjStrProp(VpiSession::Impl& ctx, const HandleObj& obj,
                                             PLI_INT32 property);
bool TryFillSignalStrengthVal(VpiSession::Impl& ctx, SignalId sig, uint32_t bit,
                              p_vpi_value value_p);
[[nodiscard]] constexpr uint64_t MakeAssertionClockKey(SignalId sig, ir::IrEdge edge) noexcept {
  return (static_cast<uint64_t>(sig.raw) << 8u) | static_cast<uint64_t>(static_cast<uint8_t>(edge));
}

[[nodiscard]] inline bool IsAssertionIterType(PLI_INT32 t) noexcept {
  return t == vpiAssertion || t == vpiAssert || t == vpiAssume || t == vpiCover ||
         t == vpiRestrict || t == vpiImmediateAssert || t == vpiImmediateAssume ||
         t == vpiImmediateCover;
}
void CollectAssertionIterItems(VpiSession::Impl& ctx, PLI_INT32 type, std::optional<ScopeId> scope,
                               std::vector<vpiHandle>& items);
[[nodiscard]] vpiHandle FindAssertionByPath(VpiSession::Impl& ctx, std::string_view path);
[[nodiscard]] vpiHandle GetAssertionRelatedHandle(VpiSession::Impl& ctx, const HandleObj& obj,
                                                  PLI_INT32 type);
[[nodiscard]] PLI_INT32 GetAssertionIntProp(VpiSession::Impl& ctx, const HandleObj& obj,
                                            PLI_INT32 property);
[[nodiscard]] PLI_BYTE8* GetAssertionStrProp(VpiSession::Impl& ctx, const HandleObj& obj,
                                             PLI_INT32 property);
[[nodiscard]] PLI_INT32 RemoveAssertionCb(VpiSession::Impl& ctx, const HandleObj& obj);
[[nodiscard]] bool IsAssertionCbActive(const VpiSession::Impl& ctx, const HandleObj& obj) noexcept;
[[nodiscard]] bool IsAssertionControlOp(PLI_INT32 op) noexcept;
[[nodiscard]] PLI_INT32 HandleAssertionControl(VpiSession::Impl& ctx, PLI_INT32 op,
                                               vpiHandle target);
[[nodiscard]] bool IsPerAssertionControlOp(PLI_INT32 op) noexcept;
void DynCloseLib(void* lib) noexcept;

/// Encodes `(ArrayId, linear_idx)` into a single 64-bit lookup key.
inline constexpr uint64_t MakeArrayWatchKey(uint32_t arr_idx, uint32_t linear_idx) noexcept {
  return (static_cast<uint64_t>(arr_idx) << 32u) | static_cast<uint64_t>(linear_idx);
}

/// Computes the 0-based bit offset inside a packed signal `[msb:lsb]` for user index `indx`.
[[nodiscard]] inline std::optional<uint32_t> NormalizeSignalBitIndex(const ir::SimSignal& sig,
                                                                     int32_t indx) noexcept {
  if (sig.width == 0u) {
    return std::nullopt;
  }
  const auto idx64 = static_cast<int64_t>(indx);
  const auto msb64 = static_cast<int64_t>(sig.msb);
  const auto lsb64 = static_cast<int64_t>(sig.lsb);
  if (msb64 >= lsb64) {
    if (idx64 < lsb64 || idx64 > msb64) {
      return std::nullopt;
    }
    const auto off = static_cast<uint64_t>(idx64 - lsb64);
    return (off < sig.width) ? std::optional<uint32_t>(static_cast<uint32_t>(off)) : std::nullopt;
  }
  if (idx64 > lsb64 || idx64 < msb64) {
    return std::nullopt;
  }
  const auto off = static_cast<uint64_t>(lsb64 - idx64);
  return (off < sig.width) ? std::optional<uint32_t>(static_cast<uint32_t>(off)) : std::nullopt;
}

/// Computes the stride (number of leaf elements) per step along dimension `dim_idx`.
[[nodiscard]] inline uint32_t ArrayDimStride(const ir::SimArray& arr, size_t dim_idx) noexcept {
  uint32_t stride = 1u;
  for (size_t d = dim_idx + 1u; d < arr.dims.size(); ++d) {
    stride *= std::max<uint32_t>(1u, arr.dims[d].count);
  }
  return stride;
}

inline Logic4 ExtractBitSlice(const Logic4& full, uint32_t lsb, uint32_t width,
                              bool is_signed = false) {
  Logic4 out = Logic4::Zero(width, is_signed);
  for (uint32_t b = 0; b < width; ++b) {
    if (lsb + b < full.Width()) {
      out.SetBit(b, full.Bit(lsb + b));
    }
  }
  return out;
}

struct VpiSession::Impl final : public sim::PhaseHook,
                                public sim::VpiCheckpointHook,
                                public sim::UvmHdlHook {
  static constexpr size_t kStrRingSize = 512;
  static constexpr size_t kVecRingSize = 128;

  const ir::SimDesign& design;
  sim::Kernel& kernel;
  sim::PhaseHook* prev_hook = nullptr;

  // Permanent structural handles (owned for session lifetime, stable addresses).
  std::deque<HandleObj> static_handles;
  std::unordered_map<uint32_t, vpiHandle> scope_handles;
  std::unordered_map<uint32_t, vpiHandle> signal_handles;
  std::vector<vpiHandle> alias_handles;
  std::unordered_map<uint32_t, vpiHandle> array_handles;
  std::vector<std::vector<vpiHandle>> scope_param_handles;
  std::unordered_map<std::string, vpiHandle> param_by_path;

  // Synthesized generate-scope hierarchy (`gen_lane[0].lane_reg` ->
  // `vpiGenScopeArray`/`vpiGenScope`).
  std::vector<GenScopeArrayNode> gen_arrays;
  std::vector<GenScopeNode> gen_scopes;
  std::vector<vpiHandle> gen_array_handles;
  std::vector<vpiHandle> gen_scope_handles;
  std::vector<std::vector<uint32_t>> scope_gen_arrays;  ///< Indexed by ScopeId
  std::vector<bool> signal_in_gen_scope;                ///< Indexed by SignalId
  std::vector<bool> array_in_gen_scope;                 ///< Indexed by ArrayId
  std::unordered_map<std::string, vpiHandle> gen_by_path;

  // Freelist-recycled transient handle pool (deque guarantees address stability).
  std::deque<HandleObj> transient_pool;
  std::vector<uint32_t> free_transient_slots;
  size_t active_transient_handles = 0;

  // Freelist-recycled callback table & indexed watcher maps.
  std::vector<RegisteredCb> callbacks;
  std::vector<uint32_t> free_cb_slots;
  size_t active_callbacks = 0;
  std::vector<std::vector<uint32_t>> sig_vc_watchers;  ///< Indexed by SignalId
  std::unordered_map<uint64_t, std::vector<uint32_t>> arr_vc_watchers;
  size_t active_vc_watchers_ = 0u;
  std::unordered_map<uint32_t, Logic4> last_watched_sig_val;
  std::vector<uint32_t> lifecycle_cbs;      ///< StartOfSim / EndOfSim
  std::vector<uint32_t> force_release_cbs;  ///< cbForce / cbRelease

  // IEEE 1800-2023 §39 Assertion handle table, callback pool & zero-overhead gate.
  std::vector<AssertionEntry> assertions;
  std::unordered_map<std::string, uint32_t> assertion_by_path;
  std::unordered_map<std::string, uint32_t> assertion_by_event_label;
  std::unordered_map<std::string, uint32_t> assertion_by_scoped_label;
  std::vector<AssertionCbEntry> assertion_cbs;
  std::vector<uint32_t> free_assertion_cb_slots;
  std::vector<uint32_t> deferred_free_assertion_cbs;
  size_t active_assertion_cbs_ = 0;
  size_t active_vacuous_assertion_cbs_ = 0;
  bool has_vpi_assertion_cbs_ = false;
  bool assertion_sys_locked = false;
  bool assertion_sys_enabled = true;
  std::unordered_map<uint64_t, AssertionClockHistory> assertion_clk_history;
  std::unordered_map<uint32_t, std::vector<uint64_t>> assertion_clk_keys_by_sig;

  // Reentrancy-safe deferred reclamation while inside a VPI callback dispatch.
  uint32_t dispatch_depth = 0;
  std::vector<uint32_t> deferred_free_cbs;
  std::vector<uint32_t> deferred_free_handles;

  std::unordered_map<uint32_t, uint64_t> inertial_gen;
  std::vector<void*> loaded_libs;
  std::vector<std::filesystem::path> search_roots;

  // Bounded O(1)-memory scratch rings for ephemeral VPI strings & vectors (IEEE 1800 §38.3.6).
  std::array<std::string, kStrRingSize> str_ring;
  size_t str_ring_pos = 0;
  std::array<std::vector<s_vpi_vecval_vpi>, kVecRingSize> vec_ring;
  size_t vec_ring_pos = 0;
  size_t last_vec_word_count = 0;
  std::array<s_vpi_strengthval, kStrRingSize> strength_ring{};
  size_t strength_ring_pos = 0;
  std::shared_ptr<bool> alive_token = std::make_shared<bool>(true);

  // Persistent simulator info for `vpi_get_vlog_info` (never evicted by scratch rings).
  std::string product_name = "svpp";
  std::string product_version = "1.15.0";
  std::vector<std::string> vlog_args;
  std::vector<PLI_BYTE8*> vlog_argv_ptrs;

  std::string vpi_log;
  bool keep_libs_open = false;
  bool in_read_only_synch = false;
  bool has_error = false;
  PLI_INT32 error_level = 0;
  std::string error_code;
  std::string error_msg;

  Impl(const ir::SimDesign& d, sim::Kernel& k);
  ~Impl() override;

  void BuildGenScopeHierarchy();
  void BuildAssertionTable();
  void DrainDeferredAssertionFrees();
  void RecordAssertionClockEdge(uint64_t time, SignalId sig, const Logic4& value);
  void DispatchAssertionEvent(const sim::AssertionEvent& event);
  void FireAssertionSysEvent(PLI_INT32 reason) { FireAssertionControlCb(reason, std::nullopt); }
  void FireAssertionControlCb(PLI_INT32 reason, std::optional<uint32_t> assertion_idx);
  [[nodiscard]] uint32_t AllocAssertionCbSlot();
  void DeactivateAssertionCb(uint32_t cb_idx, bool recycle_handle);
  [[nodiscard]] static vpiHandle EncodeStaticHandle(uint32_t slot) noexcept;
  [[nodiscard]] static vpiHandle EncodeTransientHandle(uint32_t slot, uint32_t gen) noexcept;
  [[nodiscard]] HandleObj* ResolveHandle(vpiHandle raw) noexcept;
  [[nodiscard]] const HandleObj* ResolveHandle(vpiHandle raw) const noexcept;
  vpiHandle AllocStatic(HandleKind kind, uint32_t index, uint32_t sub_index = 0);
  HandleObj* AllocTransient(HandleKind kind);
  void FreeTransient(vpiHandle raw);
  void DrainDeferredFrees();

  uint32_t AllocCallbackSlot();
  void DeactivateCallback(uint32_t cb_idx, bool recycle_handle);
  void UnregisterWatcher(uint32_t cb_idx);

  char* InternStr(std::string s);
  s_vpi_vecval_vpi* AllocVecBuf(std::vector<s_vpi_vecval_vpi> vec);
  vpiHandle MakeConstIntHandle(int32_t val);
  void RecordError(PLI_INT32 level, std::string code, std::string msg);
  void RebuildVlogArgv();

  void FireOneCallback(uint32_t idx, uint32_t expected_gen, const Logic4* val_override = nullptr,
                       const std::string* str_override = nullptr);
  void FireReason(PLI_INT32 reason);
  void FireSignalReason(PLI_INT32 reason, const HandleObj& target_obj, const Logic4* full_sig_val,
                        const Logic4* target_val);
  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override;
  void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                          const Logic4& value, ProcessId driver) override;
  [[nodiscard]] bool WantsSignalChanges() const noexcept override {
    return active_vc_watchers_ > 0u || has_vpi_assertion_cbs_ ||
           (prev_hook != nullptr && prev_hook->WantsSignalChanges());
  }
  [[nodiscard]] bool WantsDeltaEvents() const noexcept override {
    return WantsSignalChanges() || (prev_hook != nullptr && prev_hook->WantsDeltaEvents());
  }
  [[nodiscard]] bool WantsBranchDecisions() const noexcept override {
    return prev_hook != nullptr && prev_hook->WantsBranchDecisions();
  }
  [[nodiscard]] bool WantsAssertionEvents() const noexcept override {
    return has_vpi_assertion_cbs_ || (prev_hook != nullptr && prev_hook->WantsAssertionEvents());
  }
  [[nodiscard]] bool WantsVacuousAssertionEvents() const noexcept override {
    return active_vacuous_assertion_cbs_ > 0u ||
           (prev_hook != nullptr && prev_hook->WantsVacuousAssertionEvents());
  }
  void OnBranchDecision(const sim::BranchDecision& decision) override {
    if (prev_hook != nullptr) {
      prev_hook->OnBranchDecision(decision);
    }
  }
  void OnAssertionEvent(const sim::AssertionEvent& event) override {
    if (has_vpi_assertion_cbs_) {
      DispatchAssertionEvent(event);
    }
    if (prev_hook != nullptr) {
      prev_hook->OnAssertionEvent(event);
    }
  }
  void OnIllegalBinHit(const sim::IllegalBinHit& hit) override {
    if (prev_hook != nullptr) {
      prev_hook->OnIllegalBinHit(hit);
    }
  }
  void OnPowerDomainEvent(const sim::PowerDomainEvent& event) override {
    if (prev_hook != nullptr) {
      prev_hook->OnPowerDomainEvent(event);
    }
  }
  void OnPstTransitionEvent(const sim::PstTransitionEvent& event) override {
    if (prev_hook != nullptr) {
      prev_hook->OnPstTransitionEvent(event);
    }
  }
  void OnDumpControl(const sim::DumpControlEvent& event) override {
    if (prev_hook != nullptr) {
      prev_hook->OnDumpControl(event);
    }
  }
  void OnTransactionEvent(const sim::TransactionEvent& event) override {
    if (prev_hook != nullptr) {
      prev_hook->OnTransactionEvent(event);
    }
  }
  void OnPostponed(uint64_t time, const StateBuffer& state) override {
    if (prev_hook != nullptr) {
      prev_hook->OnPostponed(time, state);
    }
  }
  Result<std::vector<uint8_t>> SerializeMetadata() const override;
  Status RestoreMetadata(std::span<const uint8_t> data, uint64_t restored_time) override;

  // IEEE 1800.2-2020 §21 VPI-backed UVM HDL backdoor overrides (`vpi_uvm_hdl.cpp`).
  bool CheckPath(std::string_view path) override;
  std::optional<Logic4> Read(std::string_view path, uint32_t out_width) override;
  bool Deposit(std::string_view path, const Logic4& value) override;
  bool Force(std::string_view path, const Logic4& value) override;
  bool Release(std::string_view path) override;
  std::optional<Logic4> ReleaseAndRead(std::string_view path, uint32_t out_width) override;
};

/// Walks the full ancestor chain of `sc` to enforce IEEE 1735-2014 IP protection transitively.
/// When `include_self` is false, checks all strict ancestors of `sc` (so encrypted IP's top module
/// instance and ports remain visible while all internal sub-scopes are hidden).
[[nodiscard]] inline bool IsScopeHierarchyVpiAllowed(const ir::SimDesign& design, ScopeId sc,
                                                     bool include_self) noexcept {
  if (!sc.IsValid() || sc.Index() >= design.scopes.size()) {
    return true;
  }
  ScopeId cur = include_self ? sc : design.scopes[sc.Index()].parent;
  size_t steps = 0u;
  while (cur.IsValid() && cur.Index() < design.scopes.size() && steps <= design.scopes.size()) {
    if (!design.IsScopeVpiAllowed(cur)) {
      return false;
    }
    cur = design.scopes[cur.Index()].parent;
    ++steps;
  }
  return true;
}

/// Returns false if IEEE 1735-2014 IP protection rights forbid VPI introspection of `obj`.
[[nodiscard]] inline bool IsHandleVpiAllowed(const VpiSession::Impl& ctx,
                                             const HandleObj& obj) noexcept {
  switch (obj.kind) {
    case HandleKind::kScope:
      return IsScopeHierarchyVpiAllowed(ctx.design, ScopeId(obj.index), /*include_self=*/false);
    case HandleKind::kSignal:
    case HandleKind::kBitSelect:
    case HandleKind::kStructMember: {
      const SignalId sid(obj.index);
      if (!ctx.design.IsSignalVpiAllowed(sid)) {
        return false;
      }
      if (obj.index < ctx.design.signals.size() && ctx.design.signals[obj.index].scope.IsValid()) {
        return IsScopeHierarchyVpiAllowed(ctx.design, ctx.design.signals[obj.index].scope,
                                          /*include_self=*/false);
      }
      return true;
    }
    case HandleKind::kSignalAlias: {
      if (obj.index >= ctx.design.signal_aliases.size()) {
        return false;
      }
      const ir::SimSignalAlias& alias = ctx.design.signal_aliases[obj.index];
      if (alias.ip_protected || !ctx.design.IsSignalVpiAllowed(alias.target)) {
        return false;
      }
      if (alias.scope.IsValid() &&
          !IsScopeHierarchyVpiAllowed(ctx.design, alias.scope, /*include_self=*/false)) {
        return false;
      }
      return true;
    }
    case HandleKind::kArray:
    case HandleKind::kArraySlice:
    case HandleKind::kArrayWord: {
      const ArrayId aid(obj.index);
      if (!ctx.design.IsArrayVpiAllowed(aid)) {
        return false;
      }
      if (obj.index < ctx.design.arrays.size() && ctx.design.arrays[obj.index].scope.IsValid()) {
        return IsScopeHierarchyVpiAllowed(ctx.design, ctx.design.arrays[obj.index].scope,
                                          /*include_self=*/false);
      }
      return true;
    }
    case HandleKind::kParameter:
      return IsScopeHierarchyVpiAllowed(ctx.design, ScopeId(obj.index), /*include_self=*/true);
    case HandleKind::kGenScopeArray:
      if (obj.index < ctx.gen_arrays.size() && ctx.gen_arrays[obj.index].owner_scope.IsValid()) {
        return IsScopeHierarchyVpiAllowed(ctx.design, ctx.gen_arrays[obj.index].owner_scope,
                                          /*include_self=*/true);
      }
      return true;
    case HandleKind::kGenScope:
      if (obj.index < ctx.gen_scopes.size() && ctx.gen_scopes[obj.index].owner_scope.IsValid()) {
        return IsScopeHierarchyVpiAllowed(ctx.design, ctx.gen_scopes[obj.index].owner_scope,
                                          /*include_self=*/true);
      }
      return true;
    case HandleKind::kModPath: {
      const sim::GlsTimingEngine* gls = ctx.kernel.MutableGlsTiming();
      if (gls != nullptr) {
        if (const auto view = gls->GetSpecifyPathDelay(obj.index);
            view.has_value() && view->scope.IsValid()) {
          return IsScopeHierarchyVpiAllowed(ctx.design, view->scope, /*include_self=*/true);
        }
      }
      return true;
    }
    case HandleKind::kTchk: {
      const sim::GlsTimingEngine* gls = ctx.kernel.MutableGlsTiming();
      if (gls != nullptr) {
        if (const auto view = gls->GetTimingCheckLimits(obj.index);
            view.has_value() && view->scope.IsValid()) {
          return IsScopeHierarchyVpiAllowed(ctx.design, view->scope, /*include_self=*/true);
        }
      }
      return true;
    }
    case HandleKind::kPrimitive: {
      ScopeId ps = ScopeId::Invalid();
      if (ctx.kernel.GetGateSwitchPrimitiveDelay(obj.index, &ps, nullptr).has_value() &&
          ps.IsValid()) {
        return IsScopeHierarchyVpiAllowed(ctx.design, ps, /*include_self=*/true);
      }
      return true;
    }
    case HandleKind::kAssertion:
      if (obj.index < ctx.assertions.size() && ctx.assertions[obj.index].scope.IsValid()) {
        return IsScopeHierarchyVpiAllowed(ctx.design, ctx.assertions[obj.index].scope,
                                          /*include_self=*/true);
      }
      return true;
    default:
      return true;
  }
}

VpiSession::Impl*& ActiveVpiImpl() noexcept;
void RetainUvmHdlSymbols() noexcept;

}  // namespace svpp::vpi

extern "C" {
int uvm_hdl_check_path(const char* path);
int uvm_hdl_read(const char* path, p_vpi_vecval_vpi value);
int uvm_hdl_deposit(const char* path, const s_vpi_vecval_vpi* value);
int uvm_hdl_force(const char* path, const s_vpi_vecval_vpi* value);
int uvm_hdl_release(const char* path);
int uvm_hdl_release_and_read(const char* path, p_vpi_vecval_vpi value);
}
