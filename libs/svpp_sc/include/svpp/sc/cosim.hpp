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

#include <bit>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sc/tlm_dmi.hpp"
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

/// IEEE 1164 VHDL 9-state `std_logic` enumeration for mixed-language SV <-> VHDL boundaries.
enum class VhdlStdLogic : uint8_t {
  kU = 0,     ///< `'U'` uninitialized -> SV `X`
  kX = 1,     ///< `'X'` forcing unknown -> SV `X`
  k0 = 2,     ///< `'0'` forcing 0 -> SV `0`
  k1 = 3,     ///< `'1'` forcing 1 -> SV `1`
  kZ = 4,     ///< `'Z'` high impedance -> SV `Z`
  kW = 5,     ///< `'W'` weak unknown -> SV `X`
  kL = 6,     ///< `'L'` weak 0 -> SV `0`
  kH = 7,     ///< `'H'` weak 1 -> SV `1`
  kDash = 8,  ///< `'-'` don't care -> SV `X`
};

[[nodiscard]] char VhdlStdLogicToChar(VhdlStdLogic v) noexcept;
[[nodiscard]] VhdlStdLogic CharToVhdlStdLogic(char c) noexcept;
[[nodiscard]] Bit4 VhdlStdLogicToBit4(VhdlStdLogic v) noexcept;
[[nodiscard]] VhdlStdLogic Bit4ToVhdlStdLogic(Bit4 b) noexcept;
[[nodiscard]] std::vector<VhdlStdLogic> Logic4ToVhdlStdLogicVec(const Logic4& v);
[[nodiscard]] Logic4 VhdlStdLogicVecToLogic4(std::span<const VhdlStdLogic> vec,
                                             bool is_signed = false);
[[nodiscard]] Logic4 VhdlStdLogicStringToLogic4(std::string_view str, bool is_signed = false);

/// Typed field value for SV <-> SystemC/VHDL packed & unpacked struct boundary conversion.
struct StructFieldValue {
  std::string name;
  uint32_t width = 1;
  bool is_real = false;
  double real_val = 0.0;
  Logic4 logic_val = Logic4::Zero(1);
};

/// Unpacks a packed/struct `SimSignal` value into typed field entries.
[[nodiscard]] std::vector<StructFieldValue> UnpackStructSignal(const ir::SimSignal& meta,
                                                               const Logic4& packed);

/// Packs typed field entries back into a `SimSignal`'s bit-exact `Logic4` layout.
[[nodiscard]] Logic4 PackStructSignal(const ir::SimSignal& meta,
                                      std::span<const StructFieldValue> fields);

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
  bool drive_sv = false;     ///< When `sv_to_sc == false`, deposits SC output back into SV kernel.
  bool is_real = false;      ///< True for IEEE-754 `real` / AMS analog port bindings (`double`).
  uint32_t domain_id = 0;    ///< Target external domain index (0 = primary `sc_model`).
  bool check_finite_real = false;  ///< When true, NaN/Inf on `real`/`wreal` triggers XGuard.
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

  /// Pushes a bound SV->SC/AMS IEEE-754 `double` port value.
  virtual void WriteRealPort(std::string_view sc_port, double value) {
    WritePort(sc_port, Logic4::FromU64(64, std::bit_cast<uint64_t>(value), false));
  }

  /// Reads a bound SC/AMS IEEE-754 `double` output port value at the current synchronized time.
  [[nodiscard]] virtual std::optional<double> ReadRealPort(std::string_view sc_port) const {
    const auto lv = ReadPort(sc_port);
    if (!lv.has_value()) {
      return std::nullopt;
    }
    return std::bit_cast<double>(lv->Resize(64, false).ToU64().value_or(0));
  }

  /// Optional: returns the next scheduled independent SystemC event timestamp (> `current_time`)
  /// so `CosimCoordinator` wakes the SV kernel in lockstep across asynchronous multi-clock domains.
  [[nodiscard]] virtual std::optional<uint64_t> NextEventTime(uint64_t current_time) const {
    (void)current_time;
    return std::nullopt;
  }
};

struct CosimReport {
  uint64_t end_time = 0;
  std::vector<XGuardViolation> x_violations;
  wavedb::WaveDb sv_wavedb;
  wavedb::WaveDb sc_wavedb;
  wavedb::EvidencePacket diff_packet;
  bool equivalent = true;
  uint64_t cosim_delta_cycles = 0;  ///< Total cross-domain zero-time delta-cycle iterations.
};

/// Lockstep SV + SystemC / VHDL / RNM multi-domain co-simulation coordinator.
class CosimCoordinator {
 public:
  CosimCoordinator(const ir::SimDesign& design, ScModelAdapter& sc_model,
                   std::vector<PortBinding> bindings,
                   XGuardMode xguard_mode = XGuardMode::kWarnAndCoerceZero,
                   uint64_t compare_start_time = 0);

  /// Attaches an additional external domain adapter (e.g. VHDL or RNM) and returns its
  /// `domain_id` (domain `0` is always the primary `sc_model` passed to the constructor).
  [[nodiscard]] uint32_t AddDomain(ScModelAdapter& domain);

  /// Sets maximum zero-time cross-domain delta iterations per timestamp (watchdog).
  void SetMaxCosimDeltasPerTime(uint32_t limit) noexcept { max_cosim_deltas_per_time_ = limit; }

  [[nodiscard]] Result<CosimReport> Run(sim::RunOptions options = {});

 private:
  const ir::SimDesign& design_;
  std::vector<ScModelAdapter*> domains_;
  std::vector<PortBinding> bindings_;
  XGuardMode xguard_mode_;
  uint64_t compare_start_time_ = 0;
  uint32_t max_cosim_deltas_per_time_ = 1024;
};

}  // namespace svpp::sc
