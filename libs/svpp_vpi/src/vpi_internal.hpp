#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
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
};

struct HandleObj {
  HandleKind kind = HandleKind::kScope;
  uint32_t index = 0;       ///< Primary ID (scope/signal/array/gen_arr/gen_scope/cb_idx)
  uint32_t sub_index = 0;   ///< Secondary ID (bit_offset/field_idx/param_idx/linear_base)
  uint32_t dim_depth = 0;   ///< For `kArraySlice`: number of dimensions already indexed
  int32_t user_index = 0;   ///< SV user index for `vpiIndex` (`kBitSelect`, `kArrayWord`, etc.)
  int32_t const_int = 0;    ///< Value for `kConstInt`
  uint32_t pool_slot = 0;   ///< Slot index in `transient_pool` (when `!is_static`)
  uint32_t generation = 0;  ///< ABA guard for recycled transient handles
  bool is_static = true;    ///< True for permanent structural handles
  bool in_use = true;       ///< False when sitting in `free_transient_slots`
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
  PLI_INT32 value_format = vpiBinStrVal;
  uint32_t generation = 0;
  // Indexed watcher metadata for O(1) lookup & unregister.
  HandleKind watch_kind = HandleKind::kScope;
  uint32_t watch_primary = 0;    ///< SignalId or ArrayId index
  uint32_t watch_secondary = 0;  ///< Bit offset / field_idx / linear array elem idx
  bool active = false;
};

uint64_t ReadVpiTime(p_vpi_time tp) noexcept;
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

/// Encodes `(ArrayId, linear_idx)` into a single 64-bit lookup key.
inline constexpr uint64_t MakeArrayWatchKey(uint32_t arr_idx, uint32_t linear_idx) noexcept {
  return (static_cast<uint64_t>(arr_idx) << 32u) | static_cast<uint64_t>(linear_idx);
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

/// Returns false if IEEE 1735-2014 IP protection rights forbid VPI introspection of `obj`.
inline bool IsHandleVpiAllowed(const ir::SimDesign& design, const HandleObj& obj) noexcept {
  switch (obj.kind) {
    case HandleKind::kSignal:
    case HandleKind::kBitSelect:
    case HandleKind::kStructMember:
      return design.IsSignalVpiAllowed(SignalId(obj.index));
    case HandleKind::kArray:
    case HandleKind::kArraySlice:
    case HandleKind::kArrayWord:
      return design.IsArrayVpiAllowed(ArrayId(obj.index));
    case HandleKind::kParameter:
      return design.IsScopeVpiAllowed(ScopeId(obj.index));
    default:
      return true;
  }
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
  std::unordered_map<uint32_t, Logic4> last_watched_sig_val;
  std::vector<uint32_t> lifecycle_cbs;      ///< StartOfSim / EndOfSim
  std::vector<uint32_t> force_release_cbs;  ///< cbForce / cbRelease

  // Reentrancy-safe deferred reclamation while inside a VPI callback dispatch.
  uint32_t dispatch_depth = 0;
  std::vector<uint32_t> deferred_free_cbs;
  std::vector<uint32_t> deferred_free_handles;

  std::unordered_map<uint32_t, uint64_t> inertial_gen;
  std::vector<void*> loaded_libs;

  // Bounded O(1)-memory scratch rings for ephemeral VPI strings & vectors (IEEE 1800 §38.3.6).
  std::array<std::string, kStrRingSize> str_ring;
  size_t str_ring_pos = 0;
  std::array<std::vector<s_vpi_vecval_vpi>, kVecRingSize> vec_ring;
  size_t vec_ring_pos = 0;
  std::array<s_vpi_strengthval, kStrRingSize> strength_ring{};
  size_t strength_ring_pos = 0;

  // Persistent simulator info for `vpi_get_vlog_info` (never evicted by scratch rings).
  std::string product_name = "svpp";
  std::string product_version = "1.11.0";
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
  void FireSignalReason(PLI_INT32 reason, vpiHandle target, const Logic4* val_override);
  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override;
  void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                          const Logic4& value, ProcessId driver) override;
  void OnPostponed(uint64_t time, const StateBuffer& state) override {
    if (prev_hook != nullptr) {
      prev_hook->OnPostponed(time, state);
    }
  }
  Result<std::vector<uint8_t>> SerializeMetadata() const noexcept override;
  Status RestoreMetadata(std::span<const uint8_t> data, uint64_t restored_time) noexcept override;

  // IEEE 1800.2-2020 §21 VPI-backed UVM HDL backdoor overrides (`vpi_uvm_hdl.cpp`).
  bool CheckPath(std::string_view path) override;
  std::optional<Logic4> Read(std::string_view path, uint32_t out_width) override;
  bool Deposit(std::string_view path, const Logic4& value) override;
  bool Force(std::string_view path, const Logic4& value) override;
  bool Release(std::string_view path) override;
  std::optional<Logic4> ReleaseAndRead(std::string_view path, uint32_t out_width) override;
};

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
