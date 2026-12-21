// =============================================================================
// svpp/ams/sca_adapter.hpp — Accellera SystemC-AMS (IEEE 1666.1) Co-Sim Adapter
// =============================================================================
//
// Leaf adapter isolating SystemC / SystemC-AMS (TDF, LSF, ELN) headers and
// exceptions/RTTI from `svpp`'s `-fno-exceptions -fno-rtti` simulation core.
// Implements `svpp::sc::ScModelAdapter` so any SystemC-AMS network (TDF/LSF/ELN)
// co-simulates in lockstep with `svpp::sim::Kernel` via `svpp::sc::CosimCoordinator`.
// =============================================================================

/// @file sca_adapter.hpp
/// @brief Public leaf adapter bridging `svpp::sim::Kernel` to Accellera SystemC-AMS
///        (IEEE 1666.1 TDF, LSF, and ELN networks).

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <systemc-ams>
#include <unordered_map>

#include "svpp/sc/cosim.hpp"

/// @brief Leaf Accellera SystemC-AMS (IEEE 1666.1) co-simulation adapter namespace.
namespace svpp::ams {

/// @brief Lockstep `ScModelAdapter` bridging `svpp::sim::Kernel` to Accellera SystemC-AMS
///        (IEEE 1666.1).
class ScaCosimAdapter final : public svpp::sc::ScModelAdapter {
 public:
  /// @brief Constructs a SystemC-AMS adapter with an explicit tick duration.
  /// @param tick_unit Base SystemC time unit for one simulation tick.
  /// @param tick_mult Multiplier applied to @p tick_unit (`0` is normalized to `1`).
  explicit ScaCosimAdapter(sc_core::sc_time_unit tick_unit = sc_core::SC_NS,
                           uint64_t tick_mult = 1u) noexcept;

  /// @brief Constructs an adapter whose tick duration matches `10^{precision_exp}` seconds
  ///        (e.g. `-12` -> `1 ps`, `-11` -> `10 ps`, `-10` -> `100 ps`, `-9` -> `1 ns`).
  /// @param precision_exp Base-10 timescale precision exponent (e.g. `-15`..`0`).
  /// @return Configured `ScaCosimAdapter` instance.
  [[nodiscard]] static ScaCosimAdapter FromTimescaleExp(int32_t precision_exp) noexcept;

  /// @brief Binds an SV->AMS `real` port name to a SystemC `sc_signal<double>`.
  /// @param port_name Logical AMS port identifier matching `PortBinding::sc_port`.
  /// @param sig Target SystemC `double` signal feeding a TDF/ELN/LSF converter.
  void BindRealInput(std::string port_name, sc_core::sc_signal<double>& sig);

  /// @brief Binds an AMS->SV `real` port name to a SystemC `sc_signal<double>`.
  /// @param port_name Logical AMS port identifier matching `PortBinding::sc_port`.
  /// @param sig Source SystemC `double` signal driven by a TDF/ELN/LSF converter.
  void BindRealOutput(std::string port_name, const sc_core::sc_signal<double>& sig);

  /// @brief Binds an SV->AMS 1-bit digital port to `sc_signal<bool>`.
  /// @param port_name Logical AMS port identifier matching `PortBinding::sc_port`.
  /// @param sig Target SystemC `bool` signal.
  void BindBoolInput(std::string port_name, sc_core::sc_signal<bool>& sig);

  /// @brief Binds an AMS->SV 1-bit digital port to `sc_signal<bool>`.
  /// @param port_name Logical AMS port identifier matching `PortBinding::sc_port`.
  /// @param sig Source SystemC `bool` signal.
  void BindBoolOutput(std::string port_name, const sc_core::sc_signal<bool>& sig);

  /// @brief Pushes a digital or packed-real SV->AMS port value.
  /// @param sc_port Bound AMS port name.
  /// @param value 4-state logic value (or 64-bit IEEE-754 payload for real ports).
  void WritePort(std::string_view sc_port, const Logic4& value) override;

  /// @brief Pushes an IEEE-754 `double` SV->AMS port value.
  /// @param sc_port Bound AMS real port name.
  /// @param value Analog `double` sample value.
  void WriteRealPort(std::string_view sc_port, double value) override;

  /// @brief Advances the SystemC / SystemC-AMS kernel to @p target_time ticks.
  /// @param target_time Target simulation timestamp in adapter ticks.
  void AdvanceTo(uint64_t target_time) override;

  /// @brief Settles zero-time SystemC delta cycles at @p target_time.
  /// @param target_time Target simulation timestamp in adapter ticks.
  void SettleDeltas(uint64_t target_time) override;

  /// @brief Reads a bound AMS digital or packed-real output port.
  /// @param sc_port Bound AMS output port name.
  /// @return Current output value, or `std::nullopt` if @p sc_port is unbound.
  [[nodiscard]] std::optional<Logic4> ReadPort(std::string_view sc_port) const override;

  /// @brief Reads a bound AMS IEEE-754 `double` output port.
  /// @param sc_port Bound AMS real output port name.
  /// @return Current analog output value, or `std::nullopt` if @p sc_port is unbound.
  [[nodiscard]] std::optional<double> ReadRealPort(std::string_view sc_port) const override;

  /// @brief Computes the next scheduled future SystemC / AMS event timestamp.
  /// @param current_time Current synchronized timestamp in adapter ticks.
  /// @return Next future event timestamp (`> current_time`), or `std::nullopt` if idle.
  [[nodiscard]] std::optional<uint64_t> NextEventTime(uint64_t current_time) const override;

  /// @brief Returns whether any `SettleDeltas()` call hit the delta watchdog with pending activity.
  /// @return `true` if delta settling terminated before SystemC quiesced.
  [[nodiscard]] bool SettleDeltaLimitExceeded() const noexcept {
    return settle_delta_limit_exceeded_;
  }

  /// @brief Returns the number of `SettleDeltas()` calls that exceeded the delta watchdog.
  /// @return Total watchdog hits across the lifetime of this adapter.
  [[nodiscard]] uint64_t SettleDeltaLimitHitCount() const noexcept {
    return settle_delta_limit_hit_count_;
  }

 private:
  sc_core::sc_time_unit tick_unit_ = sc_core::SC_NS;
  uint64_t tick_mult_ = 1u;
  uint64_t last_time_ = 0;
  bool initialized_ = false;
  bool settle_delta_limit_exceeded_ = false;
  uint64_t settle_delta_limit_hit_count_ = 0;
  std::unordered_map<std::string, sc_core::sc_signal<double>*> real_inputs_;
  std::unordered_map<std::string, const sc_core::sc_signal<double>*> real_outputs_;
  std::unordered_map<std::string, sc_core::sc_signal<bool>*> bool_inputs_;
  std::unordered_map<std::string, const sc_core::sc_signal<bool>*> bool_outputs_;
};

}  // namespace svpp::ams
