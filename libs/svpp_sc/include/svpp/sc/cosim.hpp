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

/// @file cosim.hpp
/// @brief Public lockstep SV + SystemC / VHDL / RNM co-simulation API,
///        4-state / 9-state boundary converters, and `XGuard` enforcement.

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

/// @brief IEEE 1666 `sc_dt::sc_lv` planar word representation (`m_data = val ^ xz`, `m_ctrl = xz`).
struct ScLvWords {
  uint32_t width = 1;                ///< Logic vector bit width (`>= 1`).
  std::vector<uint32_t> data_words;  ///< IEEE 1666 `m_data` (`0=0, 1=1, Z=0, X=1` -> `val ^ xz`).
  std::vector<uint32_t> ctrl_words;  ///< IEEE 1666 `m_ctrl` (`0` for known, `1` for X/Z).
};

/// @brief Performs bit-exact planar conversion from `svpp::Logic4` to IEEE 1666 `sc_lv` words.
/// @param v Source 4-state logic value.
/// @return Planar `ScLvWords` matching `v.Width()`.
[[nodiscard]] ScLvWords Logic4ToScLv(const Logic4& v);

/// @brief Performs bit-exact planar conversion from IEEE 1666 `sc_lv` words back to `svpp::Logic4`.
/// @param lv Source `sc_lv` planar words (short planes are zero-padded, excess words truncated).
/// @param is_signed Signedness flag assigned to the resulting `Logic4`.
/// @return Converted 4-state `Logic4` value.
[[nodiscard]] Logic4 ScLvToLogic4(const ScLvWords& lv, bool is_signed = false);

/// @brief IEEE 1164 VHDL 9-state `std_logic` enumeration for mixed-language SV <-> VHDL boundaries.
enum class VhdlStdLogic : uint8_t {
  kU = 0,     ///< `'U'` uninitialized -> SV `X`.
  kX = 1,     ///< `'X'` forcing unknown -> SV `X`.
  k0 = 2,     ///< `'0'` forcing 0 -> SV `0`.
  k1 = 3,     ///< `'1'` forcing 1 -> SV `1`.
  kZ = 4,     ///< `'Z'` high impedance -> SV `Z`.
  kW = 5,     ///< `'W'` weak unknown -> SV `X`.
  kL = 6,     ///< `'L'` weak 0 -> SV `0`.
  kH = 7,     ///< `'H'` weak 1 -> SV `1`.
  kDash = 8,  ///< `'-'` don't care -> SV `X`.
};

/// @brief Formats an IEEE 1164 `VhdlStdLogic` state as its single-character symbol.
/// @param v VHDL 9-state value.
/// @return Single-character ASCII symbol (`'U'`, `'X'`, `'0'`, `'1'`, `'Z'`, `'W'`, `'L'`, `'H'`,
/// `'-'`).
[[nodiscard]] char VhdlStdLogicToChar(VhdlStdLogic v) noexcept;

/// @brief Parses a single ASCII character into an IEEE 1164 `VhdlStdLogic` state.
/// @param c Input character (case-insensitive; unrecognized characters map to `kX`).
/// @return Decoded `VhdlStdLogic` enumerator.
[[nodiscard]] VhdlStdLogic CharToVhdlStdLogic(char c) noexcept;

/// @brief Projects a 9-state `VhdlStdLogic` value onto IEEE 1800 4-state `Bit4`.
/// @param v Source 9-state value.
/// @return Mapped 4-state `Bit4` value.
[[nodiscard]] Bit4 VhdlStdLogicToBit4(VhdlStdLogic v) noexcept;

/// @brief Promotes an IEEE 1800 4-state `Bit4` value into a forcing IEEE 1164 `VhdlStdLogic` state.
/// @param b Source 4-state bit.
/// @return Corresponding forcing `VhdlStdLogic` enumerator (`k0`, `k1`, `kZ`, or `kX`).
[[nodiscard]] VhdlStdLogic Bit4ToVhdlStdLogic(Bit4 b) noexcept;

/// @brief Converts a `Logic4` vector to MSB-first `VhdlStdLogic` elements.
/// @param v Source 4-state vector.
/// @return MSB-first vector of `v.Width()` elements.
[[nodiscard]] std::vector<VhdlStdLogic> Logic4ToVhdlStdLogicVec(const Logic4& v);

/// @brief Converts an MSB-first span of `VhdlStdLogic` elements to `Logic4`.
/// @param vec Source MSB-first 9-state vector.
/// @param is_signed Signedness flag for the resulting `Logic4`.
/// @return Converted 4-state `Logic4` value.
[[nodiscard]] Logic4 VhdlStdLogicVecToLogic4(std::span<const VhdlStdLogic> vec,
                                             bool is_signed = false);

/// @brief Parses an MSB-first VHDL `std_logic_vector` string (ignoring `'_'`) into `Logic4`.
/// @param str Input 9-state string literal.
/// @param is_signed Signedness flag for the resulting `Logic4`.
/// @return Converted 4-state `Logic4` value.
[[nodiscard]] Logic4 VhdlStdLogicStringToLogic4(std::string_view str, bool is_signed = false);

/// @brief Typed field value for SV <-> SystemC/VHDL packed & unpacked struct boundary conversion.
struct StructFieldValue {
  std::string name;       ///< Struct member field name.
  uint32_t width = 1;     ///< Field bit width.
  bool is_real = false;   ///< `true` when this field carries an IEEE-754 `double`.
  double real_val = 0.0;  ///< Decoded IEEE-754 `double` value when `is_real` is `true`.
  Logic4 logic_val = Logic4::Zero(1);  ///< Raw 4-state field bits.
};

/// @brief Unpacks a packed/struct `SimSignal` value into typed field entries.
/// @param meta Signal metadata containing `struct_fields` layout.
/// @param packed Packed 4-state signal value.
/// @return Unpacked typed field values in declaration order.
[[nodiscard]] std::vector<StructFieldValue> UnpackStructSignal(const ir::SimSignal& meta,
                                                               const Logic4& packed);

/// @brief Packs typed field entries back into a `SimSignal`'s bit-exact `Logic4` layout.
/// @param meta Signal metadata containing `struct_fields` layout.
/// @param fields Typed field values to pack by matching field name.
/// @return Packed 4-state signal value.
[[nodiscard]] Logic4 PackStructSignal(const ir::SimSignal& meta,
                                      std::span<const StructFieldValue> fields);

/// @brief Policy controlling how `XGuard` handles `X`/`Z` or non-finite real boundary crossings.
enum class XGuardMode : uint8_t {
  kWarnAndCoerceZero,  ///< Record violation and coerce X/Z -> 0 on 2-state SC port.
  kStrictError,        ///< Record violation and return `ErrorCode::kRuntime`.
};

/// @brief Diagnostic record emitted when a boundary value violates `XGuard` rules.
struct XGuardViolation {
  uint64_t time = 0;      ///< Simulation timestamp of the violation.
  std::string sv_signal;  ///< Source SystemVerilog hierarchical signal path.
  std::string sc_port;    ///< Destination external domain port name.
  std::string sv_value;   ///< Formatted offending value string.
};

/// @brief Port mapping between an SV hierarchical signal and an external co-simulation domain port.
struct PortBinding {
  std::string sv_path;   ///< Full hierarchical path of the SV signal.
  std::string sc_port;   ///< Logical port name on the external `ScModelAdapter`.
  uint32_t width = 1;    ///< Logical bit width (`64` for `real` bindings).
  bool sv_to_sc = true;  ///< `true` = input to SC model; `false` = output checked/driven from SC.
  bool sc_is_2state = true;  ///< Enables SV->SC `XGuard` checks on 2-state SC ports.
  bool drive_sv = false;     ///< When `sv_to_sc == false`, deposits SC output back into SV kernel.
  bool is_real = false;      ///< `true` for IEEE-754 `real` / AMS analog port bindings (`double`).
  uint32_t domain_id = 0;    ///< Target external domain index (`0` = primary `sc_model`).
  bool check_finite_real = false;  ///< When `true`, NaN/Inf on `real`/`wreal` triggers `XGuard`.
};

/// @brief Pluggable in-process SystemC / VHDL / RNM / AMS model adapter synchronized with SV.
class ScModelAdapter {
 public:
  /// @brief Virtual destructor.
  virtual ~ScModelAdapter() = default;

  /// @brief Pushes a bound SV->SC port value (after `XGuard` validation).
  /// @param sc_port Bound external port name.
  /// @param value 4-state or coerced 2-state logic value.
  virtual void WritePort(std::string_view sc_port, const Logic4& value) = 0;

  /// @brief Advances the external domain kernel to @p target_time (e.g.
  /// `sc_core::sc_start(delta)`).
  /// @param target_time Target simulation timestamp in SV ticks.
  virtual void AdvanceTo(uint64_t target_time) = 0;

  /// @brief Settles zero-time delta cycles after writing SV->SC ports at @p target_time.
  ///
  /// Defaults to `AdvanceTo(target_time)` for adapters that settle deltas inside `AdvanceTo`.
  /// @param target_time Current synchronized timestamp in SV ticks.
  virtual void SettleDeltas(uint64_t target_time) { AdvanceTo(target_time); }

  /// @brief Reads a bound external output port value at the current synchronized time.
  /// @param sc_port Bound external output port name.
  /// @return Current 4-state logic value, or `std::nullopt` if unavailable.
  [[nodiscard]] virtual std::optional<Logic4> ReadPort(std::string_view sc_port) const = 0;

  /// @brief Pushes a bound SV->SC/AMS IEEE-754 `double` port value.
  /// @param sc_port Bound external real port name.
  /// @param value IEEE-754 `double` value.
  virtual void WriteRealPort(std::string_view sc_port, double value) {
    WritePort(sc_port, Logic4::FromU64(64, std::bit_cast<uint64_t>(value), false));
  }

  /// @brief Reads a bound SC/AMS IEEE-754 `double` output port value at the current synchronized
  /// time.
  /// @param sc_port Bound external real output port name.
  /// @return Current `double` value, or `std::nullopt` if unavailable.
  [[nodiscard]] virtual std::optional<double> ReadRealPort(std::string_view sc_port) const {
    const auto lv = ReadPort(sc_port);
    if (!lv.has_value()) {
      return std::nullopt;
    }
    return std::bit_cast<double>(lv->Resize(64, false).ToU64().value_or(0));
  }

  /// @brief Returns the next scheduled independent external event timestamp (`> current_time`).
  ///
  /// Allows `CosimCoordinator` to wake the SV kernel in lockstep across asynchronous domains.
  /// @param current_time Current synchronized simulation timestamp.
  /// @return Next future timestamp, or `std::nullopt` when no independent event is pending.
  [[nodiscard]] virtual std::optional<uint64_t> NextEventTime(uint64_t current_time) const {
    (void)current_time;
    return std::nullopt;
  }
};

/// @brief Aggregate result produced by `CosimCoordinator::Run()`.
struct CosimReport {
  uint64_t end_time = 0;                      ///< Final synchronized simulation timestamp.
  std::vector<XGuardViolation> x_violations;  ///< Recorded `XGuard` violations.
  wavedb::WaveDb sv_wavedb;                   ///< Recorded SV-side waveform database.
  wavedb::WaveDb sc_wavedb;                   ///< Recorded external-domain waveform database.
  wavedb::EvidencePacket diff_packet;         ///< Output trace equivalence diff packet.
  bool equivalent = true;                     ///< `true` when SV and external outputs matched.
  uint64_t cosim_delta_cycles = 0;            ///< Total cross-domain zero-time delta iterations.
};

/// @brief Lockstep SV + SystemC / VHDL / RNM multi-domain co-simulation coordinator.
class CosimCoordinator {
 public:
  /// @brief Constructs a lockstep co-simulation coordinator.
  /// @param design Elaborated SV simulation design.
  /// @param sc_model Primary external domain adapter (assigned `domain_id = 0`).
  /// @param bindings Port bindings between SV signals and external domain ports.
  /// @param xguard_mode Boundary X/Z and non-finite real enforcement policy.
  /// @param compare_start_time Simulation timestamp at which output trace comparison begins.
  CosimCoordinator(const ir::SimDesign& design, ScModelAdapter& sc_model,
                   std::vector<PortBinding> bindings,
                   XGuardMode xguard_mode = XGuardMode::kWarnAndCoerceZero,
                   uint64_t compare_start_time = 0);

  /// @brief Attaches an additional external domain adapter (e.g. VHDL, RNM, or AMS).
  /// @param domain External model adapter reference (must outlive `Run()`).
  /// @return Assigned `domain_id` (`0` is always the primary `sc_model`).
  [[nodiscard]] uint32_t AddDomain(ScModelAdapter& domain);

  /// @brief Sets the maximum zero-time cross-domain delta iterations per timestamp (watchdog).
  /// @param limit Maximum cross-domain deltas per timestamp (`0` disables limit).
  void SetMaxCosimDeltasPerTime(uint32_t limit) noexcept { max_cosim_deltas_per_time_ = limit; }

  /// @brief Runs lockstep co-simulation to completion or error and computes trace equivalence.
  /// @param options Simulation kernel execution options (`max_time`, seeds, etc.).
  /// @return `CosimReport` on success, or an error on configuration/runtime/`XGuard` failure.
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
