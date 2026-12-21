// =============================================================================
// libs/svpp_ams/src/sca_adapter.cpp — Accellera SystemC-AMS Lockstep Adapter
// =============================================================================
//
// @file sca_adapter.cpp
// @brief Implements `svpp::ams::ScaCosimAdapter` for IEEE 1666.1 TDF/LSF/ELN
//        co-simulation with `svpp::sim::Kernel`.
//
// Invariants:
//   - Large time jumps are chunked below 2^52 ticks so `double` multiplication
//     never truncates integer ticks or overflows `sc_core::sc_time`.
//   - `NextEventTime()` clamps floating-point tick deltas against `UINT64_MAX`
//     before converting to `uint64_t` and inspects future SystemC activity even
//     before the first `AdvanceTo()`.
//   - `SettleDeltas()` flags `settle_delta_limit_exceeded_` if pending current-
//     time SystemC activity remains after `kMaxDeltas` iterations.
// =============================================================================

#include "svpp/ams/sca_adapter.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace svpp::ams {

ScaCosimAdapter::ScaCosimAdapter(sc_core::sc_time_unit tick_unit, uint64_t tick_mult) noexcept
    : tick_unit_(tick_unit), tick_mult_(tick_mult > 0u ? tick_mult : 1u) {}

ScaCosimAdapter ScaCosimAdapter::FromTimescaleExp(int32_t precision_exp) noexcept {
  if (precision_exp <= -15) {
    return ScaCosimAdapter(sc_core::SC_FS, 1u);
  }
  if (precision_exp == -14) {
    return ScaCosimAdapter(sc_core::SC_FS, 10u);
  }
  if (precision_exp == -13) {
    return ScaCosimAdapter(sc_core::SC_FS, 100u);
  }
  if (precision_exp == -12) {
    return ScaCosimAdapter(sc_core::SC_PS, 1u);
  }
  if (precision_exp == -11) {
    return ScaCosimAdapter(sc_core::SC_PS, 10u);
  }
  if (precision_exp == -10) {
    return ScaCosimAdapter(sc_core::SC_PS, 100u);
  }
  if (precision_exp == -9) {
    return ScaCosimAdapter(sc_core::SC_NS, 1u);
  }
  if (precision_exp == -8) {
    return ScaCosimAdapter(sc_core::SC_NS, 10u);
  }
  if (precision_exp == -7) {
    return ScaCosimAdapter(sc_core::SC_NS, 100u);
  }
  if (precision_exp == -6) {
    return ScaCosimAdapter(sc_core::SC_US, 1u);
  }
  if (precision_exp == -5) {
    return ScaCosimAdapter(sc_core::SC_US, 10u);
  }
  if (precision_exp == -4) {
    return ScaCosimAdapter(sc_core::SC_US, 100u);
  }
  if (precision_exp == -3) {
    return ScaCosimAdapter(sc_core::SC_MS, 1u);
  }
  if (precision_exp == -2) {
    return ScaCosimAdapter(sc_core::SC_MS, 10u);
  }
  if (precision_exp == -1) {
    return ScaCosimAdapter(sc_core::SC_MS, 100u);
  }
  return ScaCosimAdapter(sc_core::SC_SEC, 1u);
}

void ScaCosimAdapter::BindRealInput(std::string port_name, sc_core::sc_signal<double>& sig) {
  real_inputs_.insert_or_assign(std::move(port_name), &sig);
}

void ScaCosimAdapter::BindRealOutput(std::string port_name, const sc_core::sc_signal<double>& sig) {
  real_outputs_.insert_or_assign(std::move(port_name), &sig);
}

void ScaCosimAdapter::BindBoolInput(std::string port_name, sc_core::sc_signal<bool>& sig) {
  bool_inputs_.insert_or_assign(std::move(port_name), &sig);
}

void ScaCosimAdapter::BindBoolOutput(std::string port_name, const sc_core::sc_signal<bool>& sig) {
  bool_outputs_.insert_or_assign(std::move(port_name), &sig);
}

void ScaCosimAdapter::WritePort(std::string_view sc_port, const Logic4& value) {
  const std::string key(sc_port);
  if (const auto it = bool_inputs_.find(key); it != bool_inputs_.end()) {
    it->second->write(value.IsTrue());
    return;
  }
  if (const auto it = real_inputs_.find(key); it != real_inputs_.end()) {
    const auto dv = std::bit_cast<double>(value.Resize(64, false).ToU64().value_or(0));
    it->second->write(dv);
  }
}

void ScaCosimAdapter::WriteRealPort(std::string_view sc_port, double value) {
  const std::string key(sc_port);
  if (const auto it = real_inputs_.find(key); it != real_inputs_.end()) {
    it->second->write(value);
  }
}

void ScaCosimAdapter::AdvanceTo(uint64_t target_time) {
  if (!initialized_) {
    sc_core::sc_start(sc_core::SC_ZERO_TIME);
    initialized_ = true;
    last_time_ = 0;
  }
  if (target_time > last_time_) {
    uint64_t remaining = target_time - last_time_;
    // Keep each `sc_start` step within exact 53-bit IEEE-754 double integer range
    // so `chunk * tick_mult_` never loses precision or overflows.
    constexpr uint64_t kMaxExactDoubleInt = (1ULL << 52u);
    const uint64_t max_chunk = std::max<uint64_t>(1u, kMaxExactDoubleInt / tick_mult_);
    while (remaining > 0u) {
      const uint64_t chunk = std::min(remaining, max_chunk);
      const double step_val = static_cast<double>(chunk) * static_cast<double>(tick_mult_);
      if (!std::isfinite(step_val) || step_val <= 0.0) {
        break;
      }
      sc_core::sc_start(step_val, tick_unit_);
      remaining -= chunk;
    }
    last_time_ = target_time;
  }
}

void ScaCosimAdapter::SettleDeltas(uint64_t target_time) {
  AdvanceTo(target_time);
  constexpr int kMaxDeltas = 64;
  for (int i = 0; i < kMaxDeltas && sc_core::sc_pending_activity_at_current_time(); ++i) {
    sc_core::sc_start(sc_core::SC_ZERO_TIME);
  }
  if (sc_core::sc_pending_activity_at_current_time()) {
    settle_delta_limit_exceeded_ = true;
    ++settle_delta_limit_hit_count_;
  }
}

std::optional<Logic4> ScaCosimAdapter::ReadPort(std::string_view sc_port) const {
  const std::string key(sc_port);
  if (const auto it = bool_outputs_.find(key); it != bool_outputs_.end()) {
    return Logic4::FromU64(1u, it->second->read() ? 1u : 0u, false);
  }
  if (const auto it = real_outputs_.find(key); it != real_outputs_.end()) {
    const double dv = it->second->read();
    return Logic4::FromU64(64u, std::bit_cast<uint64_t>(dv), false);
  }
  return std::nullopt;
}

std::optional<double> ScaCosimAdapter::ReadRealPort(std::string_view sc_port) const {
  const std::string key(sc_port);
  if (const auto it = real_outputs_.find(key); it != real_outputs_.end()) {
    return it->second->read();
  }
  return std::nullopt;
}

std::optional<uint64_t> ScaCosimAdapter::NextEventTime(uint64_t current_time) const {
  if (!sc_core::sc_pending_activity_at_future_time()) {
    return std::nullopt;
  }
  const sc_core::sc_time dt = sc_core::sc_time_to_pending_activity();
  const double unit_sec =
      sc_core::sc_time(static_cast<double>(tick_mult_), tick_unit_).to_seconds();
  if (!std::isfinite(unit_sec) || unit_sec <= 0.0) {
    return std::nullopt;
  }
  const double dt_ticks = dt.to_seconds() / unit_sec;
  if (!std::isfinite(dt_ticks) || dt_ticks <= 0.0) {
    return std::nullopt;
  }
  const double ceiled = std::ceil(dt_ticks);
  // Largest IEEE-754 double strictly representable within `uint64_t` (2^64 - 2048).
  constexpr double kMaxRepresentableU64 = 18446744073709549568.0;
  if (ceiled >= kMaxRepresentableU64) {
    return std::numeric_limits<uint64_t>::max();
  }
  const auto step = static_cast<uint64_t>(ceiled);
  if (step == 0u) {
    return std::nullopt;
  }
  if (step > std::numeric_limits<uint64_t>::max() - current_time) {
    return std::numeric_limits<uint64_t>::max();
  }
  return current_time + step;
}

}  // namespace svpp::ams
