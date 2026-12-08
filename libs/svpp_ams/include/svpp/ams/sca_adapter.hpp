// =============================================================================
// svpp/ams/sca_adapter.hpp — Accellera SystemC-AMS (IEEE 1666.1) Co-Sim Adapter
// =============================================================================
//
// Leaf adapter isolating SystemC / SystemC-AMS (TDF, LSF, ELN) headers and
// exceptions/RTTI from `svpp`'s `-fno-exceptions -fno-rtti` simulation core.
// Implements `svpp::sc::ScModelAdapter` so any SystemC-AMS network (TDF/LSF/ELN)
// co-simulates in lockstep with `svpp::sim::Kernel` via `svpp::sc::CosimCoordinator`.
// =============================================================================

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <systemc-ams>
#include <unordered_map>

#include "svpp/sc/cosim.hpp"

namespace svpp::ams {

/// Lockstep `ScModelAdapter` bridging `svpp::sim::Kernel` to Accellera SystemC-AMS (IEEE 1666.1).
class ScaCosimAdapter final : public svpp::sc::ScModelAdapter {
 public:
  explicit ScaCosimAdapter(sc_core::sc_time_unit tick_unit = sc_core::SC_NS,
                           uint64_t tick_mult = 1u) noexcept;

  /// Constructs an adapter whose tick duration matches `10^{precision_exp}` seconds
  /// (e.g. `-12` -> `1 ps`, `-11` -> `10 ps`, `-10` -> `100 ps`, `-9` -> `1 ns`).
  [[nodiscard]] static ScaCosimAdapter FromTimescaleExp(int32_t precision_exp) noexcept;

  /// Binds an SV->AMS `real` port name to a SystemC `sc_signal<double>` (typically feeding a
  /// `sca_tdf::sca_de::sca_in<double>`, `sca_eln::sca_de::sca_vsource`, or
  /// `sca_lsf::sca_de::sca_source`).
  void BindRealInput(std::string port_name, sc_core::sc_signal<double>& sig);

  /// Binds an AMS->SV `real` port name to a SystemC `sc_signal<double>` (typically driven by a
  /// `sca_tdf::sca_de::sca_out<double>`, `sca_eln::sca_de::sca_vsink`, or
  /// `sca_lsf::sca_de::sca_sink`).
  void BindRealOutput(std::string port_name, const sc_core::sc_signal<double>& sig);

  /// Binds an SV->AMS 1-bit digital port to `sc_signal<bool>`.
  void BindBoolInput(std::string port_name, sc_core::sc_signal<bool>& sig);

  /// Binds an AMS->SV 1-bit digital port to `sc_signal<bool>`.
  void BindBoolOutput(std::string port_name, const sc_core::sc_signal<bool>& sig);

  void WritePort(std::string_view sc_port, const Logic4& value) override;
  void WriteRealPort(std::string_view sc_port, double value) override;
  void AdvanceTo(uint64_t target_time) override;
  void SettleDeltas(uint64_t target_time) override;
  [[nodiscard]] std::optional<Logic4> ReadPort(std::string_view sc_port) const override;
  [[nodiscard]] std::optional<double> ReadRealPort(std::string_view sc_port) const override;
  [[nodiscard]] std::optional<uint64_t> NextEventTime(uint64_t current_time) const override;

 private:
  sc_core::sc_time_unit tick_unit_ = sc_core::SC_NS;
  uint64_t tick_mult_ = 1u;
  uint64_t last_time_ = 0;
  bool initialized_ = false;
  std::unordered_map<std::string, sc_core::sc_signal<double>*> real_inputs_;
  std::unordered_map<std::string, const sc_core::sc_signal<double>*> real_outputs_;
  std::unordered_map<std::string, sc_core::sc_signal<bool>*> bool_inputs_;
  std::unordered_map<std::string, const sc_core::sc_signal<bool>*> bool_outputs_;
};

}  // namespace svpp::ams
