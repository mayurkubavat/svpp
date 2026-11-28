// =============================================================================
// svpp/sc/cosim.hpp — Native C++23 SystemC 3.0 / TLM-2.0 Lockstep Co-Sim Engine
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides zero-FFI in-process lockstep co-simulation between `svpp::sim::Kernel`
// (IEEE 1800-2023 4-state RTL) and IEEE 1666 SystemC 3.0 / TLM-2.0 models:
//   1. Exact planar 4-state conversion between `svpp::Logic4` and IEEE 1666
//      `sc_dt::sc_lv_base` (`m_data = val ^ xz`, `m_ctrl = xz`).
//   2. SV->SC `XGuard`: detects 4-state `X`/`Z` values crossing into 2-state
//      SystemC ports (`bool` / `sc_uint<W>`) instead of silently coercing to 0.
//   3. TLM-2.0 `TlmPayload` + `TlmQuantumKeeper` temporal decoupling bridge.
//   4. `CosimCoordinator`: steps SV RTL and SystemC reference in lockstep via
//      `svpp::sim::PhaseHook`, mirrors both sides into `WaveDb`, and computes
//      `WaveDb::DiffTraces` to pinpoint first divergence `t_div`.
// =============================================================================

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::sc {

/// IEEE 1666 `sc_dt::sc_lv` planar word representation (`m_data = val ^ xz`, `m_ctrl = xz`).
struct ScLvWords {
  uint32_t width = 1;
  std::vector<uint32_t> data_words;  ///< IEEE 1666 `m_data` (`0=0, 1=1, Z=0, X=1` -> `val ^ xz`).
  std::vector<uint32_t> ctrl_words;  ///< IEEE 1666 `m_ctrl` (`0` for known, `1` for X/Z).
};

/// Bit-exact planar conversion from `svpp::Logic4` to IEEE 1666 `sc_lv` words.
[[nodiscard]] ScLvWords Logic4ToScLv(const Logic4& v);

/// Bit-exact planar conversion from IEEE 1666 `sc_lv` words back to `svpp::Logic4`.
[[nodiscard]] Logic4 ScLvToLogic4(const ScLvWords& lv, bool is_signed = false);

enum class XGuardMode : uint8_t {
  kWarnAndCoerceZero,  ///< Record violation and coerce X/Z -> 0 on 2-state SC port.
  kStrictError,        ///< Record violation and return `ErrorCode::kRuntime`.
};

struct XGuardViolation {
  uint64_t time = 0;
  std::string sv_signal;
  std::string sc_port;
  std::string sv_value;
};

struct PortBinding {
  std::string sv_path;
  std::string sc_port;
  uint32_t width = 1;
  bool sv_to_sc = true;  ///< `true` = input to SC model; `false` = output checked/driven from SC.
  bool sc_is_2state = true;  ///< Enables SV->SC `XGuard` checks on 2-state SC ports.
};

/// Minimal TLM-2.0 generic payload mirroring `tlm::tlm_generic_payload`.
enum class TlmCommand : uint8_t {
  kRead,
  kWrite,
  kIgnore,
};

enum class TlmResponseStatus : uint8_t {
  kIncomplete,
  kOk,
  kAddressError,
  kCommandError,
};

struct TlmPayload {
  TlmCommand command = TlmCommand::kRead;
  uint64_t address = 0;
  std::vector<uint8_t> data;
  TlmResponseStatus status = TlmResponseStatus::kIncomplete;
};

/// IEEE 1666 TLM-2.0 `tlm_utils::tlm_quantumkeeper` temporal-decoupling tracker.
class TlmQuantumKeeper {
 public:
  explicit TlmQuantumKeeper(uint64_t global_quantum = 100) noexcept
      : global_quantum_(global_quantum) {}

  void SetGlobalQuantum(uint64_t q) noexcept { global_quantum_ = q; }
  [[nodiscard]] uint64_t GlobalQuantum() const noexcept { return global_quantum_; }
  [[nodiscard]] uint64_t LocalOffset() const noexcept { return local_offset_; }

  void Inc(uint64_t delay) noexcept { local_offset_ += delay; }
  [[nodiscard]] bool NeedSync() const noexcept { return local_offset_ >= global_quantum_; }
  uint64_t Sync() noexcept {
    const uint64_t flushed = local_offset_;
    local_offset_ = 0;
    ++sync_count_;
    return flushed;
  }
  [[nodiscard]] uint64_t SyncCount() const noexcept { return sync_count_; }

 private:
  uint64_t global_quantum_ = 100;
  uint64_t local_offset_ = 0;
  uint64_t sync_count_ = 0;
};

/// Pluggable in-process SystemC model adapter invoked on every SV Postponed boundary.
class ScModelAdapter {
 public:
  virtual ~ScModelAdapter() = default;

  /// Pushes a bound SV->SC port value (after XGuard validation).
  virtual void WritePort(std::string_view sc_port, const Logic4& value) = 0;

  /// Advances the SystemC kernel to `target_time` (e.g. `sc_core::sc_start(delta)`).
  virtual void AdvanceTo(uint64_t target_time) = 0;

  /// Settles zero-time SystemC delta cycles after writing SV->SC ports at the current timestamp.
  /// Defaults to `AdvanceTo(target_time)` for adapters that settle deltas inside `AdvanceTo`.
  virtual void SettleDeltas(uint64_t target_time) { AdvanceTo(target_time); }

  /// Reads a bound SC output port value at the current synchronized time.
  [[nodiscard]] virtual std::optional<Logic4> ReadPort(std::string_view sc_port) const = 0;
};

struct CosimReport {
  uint64_t end_time = 0;
  std::vector<XGuardViolation> x_violations;
  wavedb::WaveDb sv_wavedb;
  wavedb::WaveDb sc_wavedb;
  wavedb::EvidencePacket diff_packet;
  bool equivalent = true;
};

/// Lockstep SV + SystemC co-simulation coordinator backed by `svpp::sim::PhaseHook`.
class CosimCoordinator {
 public:
  CosimCoordinator(const ir::SimDesign& design, ScModelAdapter& sc_model,
                   std::vector<PortBinding> bindings,
                   XGuardMode xguard_mode = XGuardMode::kWarnAndCoerceZero,
                   uint64_t compare_start_time = 0);

  [[nodiscard]] Result<CosimReport> Run(sim::RunOptions options = {});

 private:
  const ir::SimDesign& design_;
  ScModelAdapter& sc_model_;
  std::vector<PortBinding> bindings_;
  XGuardMode xguard_mode_;
  uint64_t compare_start_time_ = 0;
};

}  // namespace svpp::sc
