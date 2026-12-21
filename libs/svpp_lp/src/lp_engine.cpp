// =============================================================================
// libs/svpp_lp/src/lp_engine.cpp — Accellera systemc-lp UPF 3.1 Adapter Core
// =============================================================================
//
// Compiles with `-fexceptions -frtti` (inheriting `SC_CPLUSPLUS` from `SystemC::systemc`).
// All exceptions (`std::exception`, `std::string`, `const char*`, `...`) are
// caught at the `noexcept` `sim::PowerIntentEngine` boundary and converted into
// `svpp::Error` / `svpp::Status`.
//
// Lifetime & Teardown Invariant:
//   * `SvppLpEngine` owns a shared `CallbackGuard` captured by all `external_var_ops`,
//     `memory_array_ops`, and domain-observer closures registered with
//     `sc_lp::sclp_simcontext::instance()`.
//   * Because `sc_lp::sclp_simcontext` does not expose per-item unregistration,
//     `~SvppLpEngine()` invokes `DetachGlobalCallbacks()`, atomically nulling
//     `callback_guard_->engine` under `callback_guard_->mu` so any subsequent
//     global simcontext callbacks become safe no-ops with zero use-after-free.
// =============================================================================

/// @file lp_engine.cpp
/// @brief `SvppLpEngine` lifecycle, `noexcept` boundary adapters, supply control
///        APIs, and public factory/option parser entry points.

#include <algorithm>
#include <filesystem>

#include "lp_internal.hpp"

// Weak default-visibility `sc_main` fallback for non-SystemC binaries that link
// `svpp_lp` (and transitively `libsystemc.dylib` via `SystemCLP::systemc-lp`).
// Coalesces cleanly with `svpp_crave`'s weak stub and is overridden by any real
// SystemC executable defining a strong `sc_main`.
extern "C" __attribute__((weak, visibility("default"))) int sc_main(int /*argc*/, char** /*argv*/) {
  return 0;
}

namespace svpp::lp {

namespace detail {

SvppLpEngine::SvppLpEngine(sim::LpOptions options)
    : options_(std::move(options)), callback_guard_(std::make_shared<CallbackGuard>()) {
  callback_guard_->engine = this;
}

SvppLpEngine::~SvppLpEngine() {
  DetachGlobalCallbacks();
}

void SvppLpEngine::DetachGlobalCallbacks() noexcept {
  if (callback_guard_ != nullptr) {
    std::scoped_lock<std::mutex> lock(callback_guard_->mu);
    callback_guard_->engine = nullptr;
    live_state_ = nullptr;
    active_changed_ = nullptr;
  } else {
    live_state_ = nullptr;
    active_changed_ = nullptr;
  }
}

Status SvppLpEngine::OnElaborate(const ir::SimDesign& design, StateBuffer& state) noexcept {
  return GuardStatus([&]() -> Status { return OnElaborateImpl(design, state); });
}

Status SvppLpEngine::OnPostDelta(uint64_t time, uint32_t delta, StateBuffer& state,
                                 std::vector<SignalId>& changed_signals) noexcept {
  return GuardStatus(
      [&]() -> Status { return OnPostDeltaImpl(time, delta, state, changed_signals); });
}

Status SvppLpEngine::OnPreTimestep(uint64_t time, StateBuffer& state,
                                   std::vector<SignalId>& changed_signals) noexcept {
  return GuardStatus([&]() -> Status { return OnPreTimestepImpl(time, state, changed_signals); });
}

Status SvppLpEngine::OnPostStop(StateBuffer& state) noexcept {
  return GuardStatus([&]() -> Status { return OnPostStopImpl(state); });
}

sim::LpSimState SvppLpEngine::QueryDomainSimstate(std::string_view domain) const noexcept {
  try {
    if (options_.use_global_simcontext) {
      std::scoped_lock<std::mutex> lock(LpGlobalMutex());
      return FromSclpSimstate(sc_lp::sclp_simcontext::instance().get_domain_simstate(domain));
    }
    const auto it = domains_.find(std::string(domain));
    return (it != domains_.end()) ? FromSclpSimstate(it->second.simstate)
                                  : sim::LpSimState::kNormal;
  } catch (...) {
    return sim::LpSimState::kNormal;
  }
}

std::string SvppLpEngine::QueryActivePst(std::string_view pst) const noexcept {
  try {
    if (options_.use_global_simcontext) {
      std::scoped_lock<std::mutex> lock(LpGlobalMutex());
      return sc_lp::sclp_simcontext::instance().get_active_pst_state(pst);
    }
    if (!enabled_) {
      return "DISABLED";
    }
    if (!psts_.empty()) {
      if (pst.empty()) {
        return psts_.begin()->second.active_state;
      }
      if (const auto it = psts_.find(std::string(pst)); it != psts_.end()) {
        return it->second.active_state;
      }
    }
    if (!pst.empty()) {
      if (const auto dit = domains_.find(std::string(pst)); dit != domains_.end()) {
        return dit->second.active_power_state;
      }
    }
    return "DISABLED";
  } catch (...) {
    return {};
  }
}

std::optional<std::string> SvppLpEngine::DomainForSignal(
    std::string_view hier_path) const noexcept {
  try {
    std::string dom = FindDomainForPath(hier_path);
    if (dom.empty()) {
      return std::nullopt;
    }
    return dom;
  } catch (...) {
    return std::nullopt;
  }
}

sim::PowerSummaryReport SvppLpEngine::Summary() const noexcept {
  try {
    return BuildSummaryImpl();
  } catch (...) {
    return sim::PowerSummaryReport{};
  }
}

std::vector<sim::PowerDomainEvent> SvppLpEngine::DrainPendingEvents() noexcept {
  std::vector<sim::PowerDomainEvent> out;
  out.swap(pending_events_);
  return out;
}

std::vector<sim::PstTransitionEvent> SvppLpEngine::DrainPendingPstTransitions() noexcept {
  std::vector<sim::PstTransitionEvent> out;
  out.swap(pending_pst_transitions_);
  return out;
}

bool SvppLpEngine::SupplyOn(std::string_view net_or_port, double voltage_v) noexcept {
  return SetSupplyImpl(net_or_port, sc_lp::supply_state_e::FULL_ON,
                       sc_lp::supply_net_type::volts_to_uv(voltage_v));
}

bool SvppLpEngine::SupplyOff(std::string_view net_or_port) noexcept {
  return SetSupplyImpl(net_or_port, sc_lp::supply_state_e::OFF, 0);
}

bool SvppLpEngine::SupplyPartialOn(std::string_view net_or_port, double voltage_v) noexcept {
  return SetSupplyImpl(net_or_port, sc_lp::supply_state_e::PARTIAL_ON,
                       sc_lp::supply_net_type::volts_to_uv(voltage_v));
}

bool SvppLpEngine::SupplyUndetermined(std::string_view net_or_port) noexcept {
  return SetSupplyImpl(net_or_port, sc_lp::supply_state_e::UNDETERMINED, 0);
}

bool SvppLpEngine::SupplyExists(std::string_view net_or_port) const noexcept {
  try {
    if (net_or_port.empty()) {
      return false;
    }
    const std::string resolved = ResolveSupplyTarget(net_or_port);
    if (net_values_.contains(resolved) || intent_.supply_ports.contains(resolved) ||
        intent_.supply_nets.contains(resolved)) {
      return true;
    }
    const std::string norm = sc_lp::upf_design_intent::normalize_path(resolved, intent_.design_top);
    if (net_values_.contains(norm) || intent_.supply_ports.contains(norm) ||
        intent_.supply_nets.contains(norm)) {
      return true;
    }
    for (const auto& [sw_name, sw_def] : intent_.power_switches) {
      if (resolved == sw_name + "/" + sw_def.output_supply_port.first) {
        return true;
      }
    }
    return false;
  } catch (...) {
    return false;
  }
}

bool SvppLpEngine::BindRuntimeChecker(std::string_view instance_name,
                                      std::string_view checker_module,
                                      std::string_view target_scope) noexcept {
  try {
    if (instance_name.empty() || checker_module.empty()) {
      return false;
    }
    for (const BoundCheckerRuntime& existing : bound_checkers_) {
      if (existing.def.instance_name == instance_name) {
        return true;
      }
    }
    BoundCheckerRuntime rt;
    rt.def.instance_name = std::string(instance_name);
    rt.def.checker_module = std::string(checker_module);
    rt.def.target_scope = std::string(target_scope);
    if (!target_scope.empty()) {
      if (domains_.contains(std::string(target_scope))) {
        rt.domain = std::string(target_scope);
      } else {
        rt.domain = FindDomainForPath(target_scope);
      }
    }
    bound_checkers_.push_back(std::move(rt));
    return true;
  } catch (...) {
    return false;
  }
}

int SvppLpEngine::GetSupplyState(std::string_view net_or_port) const noexcept {
  try {
    return static_cast<int>(GetSupplyImpl(net_or_port).state);
  } catch (...) {
    return static_cast<int>(sc_lp::supply_state_e::UNDETERMINED);
  }
}

double SvppLpEngine::GetSupplyVoltage(std::string_view net_or_port) const noexcept {
  try {
    return GetSupplyImpl(net_or_port).voltage_v();
  } catch (...) {
    return 0.0;
  }
}

int SvppLpEngine::GetDomainSimstateInt(std::string_view domain) const noexcept {
  return static_cast<int>(QueryDomainSimstate(domain));
}

bool SvppLpEngine::ReadBoolSignal(SignalId sig, const StateBuffer& state) const {
  if (!sig.IsValid()) {
    return false;
  }
  const auto v = state.ReadEffective(sig);
  return v.has_value() && v->IsKnown() && v->IsTrue();
}

void SvppLpEngine::RecordChanged(SignalId sig, std::vector<SignalId>& out) const {
  if (!sig.IsValid()) {
    return;
  }
  if (std::ranges::find(out, sig) == out.end()) {
    out.push_back(sig);
  }
}

void SvppLpEngine::EmitEvent(sim::PowerDomainEvent ev) {
  all_events_.push_back(ev);
  pending_events_.push_back(std::move(ev));
}

void SvppLpEngine::EmitPstTransition(sim::PstTransitionEvent ev) {
  all_pst_transitions_.push_back(ev);
  pending_pst_transitions_.push_back(std::move(ev));
}

std::string SvppLpEngine::ResolveSupplyTarget(std::string_view net_or_port) const {
  std::string raw(net_or_port);
  if (raw.empty()) {
    return raw;
  }
  if (const auto sit = intent_.supply_sets.find(raw); sit != intent_.supply_sets.end()) {
    if (!sit->second.power_net.empty()) {
      return sit->second.power_net;
    }
  }
  const size_t dot = raw.find('.');
  if (dot != std::string::npos) {
    const std::string prefix = raw.substr(0, dot);
    const std::string suffix = raw.substr(dot + 1u);
    if (const auto sit = intent_.supply_sets.find(prefix); sit != intent_.supply_sets.end()) {
      if (suffix == "power" && !sit->second.power_net.empty()) {
        return sit->second.power_net;
      }
      if (suffix == "ground" && !sit->second.ground_net.empty()) {
        return sit->second.ground_net;
      }
    }
    if (const auto dit = domains_.find(prefix); dit != domains_.end()) {
      if ((suffix == "primary" || suffix == "primary.power") &&
          !dit->second.primary_power_net.empty()) {
        return dit->second.primary_power_net;
      }
      if (suffix == "primary.ground" && !dit->second.primary_ground_net.empty()) {
        return dit->second.primary_ground_net;
      }
    }
  }
  return raw;
}

sc_lp::supply_net_type SvppLpEngine::GetSupplyImpl(std::string_view net_or_port) const {
  if (options_.use_global_simcontext) {
    std::scoped_lock<std::mutex> lock(LpGlobalMutex());
    return sc_lp::sclp_simcontext::instance().get_supply(net_or_port);
  }
  if (!enabled_) {
    return MakeSupplyNet(sc_lp::supply_state_e::FULL_ON, 1'000'000);
  }
  const std::string key = ResolveSupplyTarget(net_or_port);
  if (const auto it = net_values_.find(key); it != net_values_.end()) {
    return it->second;
  }
  const std::string norm = sc_lp::upf_design_intent::normalize_path(key, intent_.design_top);
  if (const auto it2 = net_values_.find(norm); it2 != net_values_.end()) {
    return it2->second;
  }
  return MakeSupplyNet(sc_lp::supply_state_e::UNDETERMINED, 0);
}

bool SvppLpEngine::SetSupplyImpl(std::string_view net_or_port, sc_lp::supply_state_e st,
                                 int32_t voltage_uv) noexcept {
  try {
    if (options_.use_global_simcontext) {
      std::scoped_lock<std::mutex> lock(LpGlobalMutex());
      return sc_lp::sclp_simcontext::instance().set_supply(net_or_port, st, voltage_uv);
    }
    if (!enabled_ && intent_.empty()) {
      return true;
    }
    const std::string key = ResolveSupplyTarget(net_or_port);
    const bool zero_v =
        (st == sc_lp::supply_state_e::OFF || st == sc_lp::supply_state_e::UNDETERMINED);
    const sc_lp::supply_net_type val = MakeSupplyNet(st, zero_v ? 0 : voltage_uv);
    net_values_[key] = val;
    for (const auto& conn : intent_.connections) {
      bool matches_port = false;
      for (const std::string& p : conn.port_names) {
        if (p == key || sc_lp::upf_design_intent::normalize_path(p, intent_.design_top) == key) {
          matches_port = true;
          break;
        }
      }
      if (conn.net_name == key || matches_port) {
        net_values_[conn.net_name] = val;
        for (const std::string& p : conn.port_names) {
          net_values_[p] = val;
        }
      }
    }
    return true;
  } catch (...) {
    return false;
  }
}

}  // namespace detail

std::optional<sim::LpCorruptPolicy> ParseLpCorruptPolicy(std::string_view name) noexcept {
  try {
    const std::string low = base::ToLowerAscii(name);
    if (low == "x" || low == "4state" || low == "all_x") {
      return sim::LpCorruptPolicy::kX;
    }
    if (low == "flip") {
      return sim::LpCorruptPolicy::kFlip;
    }
    if (low == "scramble") {
      return sim::LpCorruptPolicy::kScramble;
    }
    if (low == "jitter") {
      return sim::LpCorruptPolicy::kJitter;
    }
    if (low == "zero" || low == "0") {
      return sim::LpCorruptPolicy::kZero;
    }
    if (low == "one" || low == "1") {
      return sim::LpCorruptPolicy::kOne;
    }
    return std::nullopt;
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<sim::LpLintMode> ParseLpLintMode(std::string_view name) noexcept {
  try {
    const std::string low = base::ToLowerAscii(name);
    if (low == "off" || low == "0" || low == "false") {
      return sim::LpLintMode::kOff;
    }
    if (low == "warn" || low == "on" || low == "1" || low == "true") {
      return sim::LpLintMode::kWarn;
    }
    if (low == "error" || low == "strict") {
      return sim::LpLintMode::kError;
    }
    return std::nullopt;
  } catch (...) {
    return std::nullopt;
  }
}

std::unique_ptr<sim::PowerIntentEngine> CreateLpEngine(sim::LpOptions options) {
  return std::make_unique<detail::SvppLpEngine>(std::move(options));
}

std::filesystem::path SystemcLpUpfPkgPath() noexcept {
  try {
#ifdef SVPP_SYSTEMC_LP_UPF_PKG_SV
    return {SVPP_SYSTEMC_LP_UPF_PKG_SV};
#else
    return {};
#endif
  } catch (...) {
    return {};
  }
}

}  // namespace svpp::lp
