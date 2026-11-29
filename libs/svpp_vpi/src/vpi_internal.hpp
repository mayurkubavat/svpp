#pragma once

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
  kSignal,
  kArray,
  kArrayWord,
  kParameter,
  kConstInt,
  kIterator,
  kCallback,
};

struct HandleObj {
  HandleKind kind = HandleKind::kScope;
  uint32_t index = 0;
  uint32_t sub_index = 0;
  int32_t const_int = 0;
  std::vector<vpiHandle> iter_items;
  size_t iter_pos = 0;
  bool cb_active = true;
};

struct RegisteredCb {
  vpiHandle handle = nullptr;
  PLI_INT32 reason = 0;
  PLI_INT32 (*rtn)(p_cb_data) = nullptr;
  vpiHandle obj = nullptr;
  PLI_BYTE8* user_data = nullptr;
  PLI_INT32 value_format = vpiBinStrVal;
  bool active = true;
};

uint64_t ReadVpiTime(p_vpi_time tp) noexcept;
void FillVpiValue(const Logic4& lv, p_vpi_value value_p, std::deque<std::string>& str_pool,
                  std::deque<std::vector<s_vpi_vecval_vpi>>& vec_pool);
Logic4 DecodeVpiValue(p_vpi_value value_p, uint32_t width, bool is_signed);

struct VpiSession::Impl final : public sim::PhaseHook {
  const ir::SimDesign& design;
  sim::Kernel& kernel;
  std::vector<std::unique_ptr<HandleObj>> handles;
  std::unordered_map<uint32_t, vpiHandle> scope_handles;
  std::unordered_map<uint32_t, vpiHandle> signal_handles;
  std::unordered_map<uint32_t, vpiHandle> array_handles;
  std::vector<std::vector<vpiHandle>> scope_param_handles;
  std::unordered_map<std::string, vpiHandle> param_by_path;
  std::unordered_map<uint32_t, uint64_t> inertial_gen;
  std::vector<RegisteredCb> callbacks;
  std::vector<void*> loaded_libs;
  std::deque<std::string> str_pool;
  std::deque<std::vector<s_vpi_vecval_vpi>> vec_pool;
  std::string vpi_log;
  bool keep_libs_open = false;
  bool in_read_only_synch = false;
  bool has_error = false;
  PLI_INT32 error_level = 0;
  std::string error_code;
  std::string error_msg;

  Impl(const ir::SimDesign& d, sim::Kernel& k);
  ~Impl() override;

  char* InternStr(std::string s);
  vpiHandle MakeConstIntHandle(int32_t val);
  void RecordError(PLI_INT32 level, std::string code, std::string msg);
  void FireOneCallback(size_t idx, const Logic4* val_override = nullptr);
  void FireReason(PLI_INT32 reason);
  void FireSignalReason(PLI_INT32 reason, vpiHandle target, const Logic4* val_override = nullptr);
  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override;
};

VpiSession::Impl*& ActiveVpiImpl() noexcept;

}  // namespace svpp::vpi
