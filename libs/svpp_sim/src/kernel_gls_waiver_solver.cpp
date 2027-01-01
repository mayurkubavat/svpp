// =============================================================================
// kernel_gls_waiver_solver.cpp — §31.9 Negative-Limit Solver, Waivers & Kernel Hooks
// =============================================================================

/// @file kernel_gls_waiver_solver.cpp
/// @brief IEEE 1800-2023 §31.9 negative timing-limit solver, tfile waivers, and Kernel GLS hooks.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "kernel_internal.hpp"
#include "svpp/sim/gls_timing.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] std::string ToUpperAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

[[nodiscard]] std::string NormalizePathForGlob(std::string_view p) {
  std::string out;
  out.reserve(p.size());
  for (size_t i = 0; i < p.size(); ++i) {
    if (p[i] == '\\' && i + 1u < p.size()) {
      out.push_back(p[++i]);
    } else if (p[i] == '/') {
      out.push_back('.');
    } else if (p[i] != '\\') {
      out.push_back(p[i]);
    }
  }
  return out;
}

[[nodiscard]] std::optional<ir::MtmCorner> ParseMtmSpec(std::string_view s) noexcept {
  const std::string up = ToUpperAscii(s);
  if (up == "MINIMUM" || up == "MIN") {
    return ir::MtmCorner::kMin;
  }
  if (up == "TYPICAL" || up == "TYP") {
    return ir::MtmCorner::kTyp;
  }
  if (up == "MAXIMUM" || up == "MAX") {
    return ir::MtmCorner::kMax;
  }
  return std::nullopt;
}

[[nodiscard]] std::array<double, 3> ParseScaleFactors(std::string_view s) noexcept {
  std::array<double, 3> sf = {1.0, 1.0, 1.0};
  if (s.empty()) {
    return sf;
  }
  const size_t c1 = s.find(':');
  if (c1 == std::string_view::npos) {
    char* end = nullptr;
    const double v = std::strtod(std::string(s).c_str(), &end);
    if (end != nullptr && *end == '\0' && std::isfinite(v) && v >= 0.0) {
      sf = {v, v, v};
    }
    return sf;
  }
  const size_t c2 = s.find(':', c1 + 1u);
  auto parse_part = [](std::string_view part, double def) noexcept -> double {
    if (part.empty()) {
      return def;
    }
    char* end = nullptr;
    const double v = std::strtod(std::string(part).c_str(), &end);
    return (end != nullptr && *end == '\0' && std::isfinite(v) && v >= 0.0) ? v : def;
  };
  sf[0] = parse_part(s.substr(0, c1), 1.0);
  if (c2 == std::string_view::npos) {
    sf[1] = parse_part(s.substr(c1 + 1u), 1.0);
    sf[2] = sf[1];
  } else {
    sf[1] = parse_part(s.substr(c1 + 1u, c2 - c1 - 1u), 1.0);
    sf[2] = parse_part(s.substr(c2 + 1u), 1.0);
  }
  return sf;
}

}  // namespace

void GlsTimingEngine::SolveNegativeLimits(std::string_view sdf_label, uint32_t sdf_line) {
  delayed_offset_by_sig_.clear();
  for (DelayedWireLink& link : delayed_links_) {
    link.delay_ticks = 0;
  }

  // Group timing checks with potential negative limits by scope.
  std::unordered_map<uint32_t, std::vector<size_t>> checks_by_scope;
  for (size_t i = 0; i < timing_checks_.size(); ++i) {
    const ir::TimingCheckKind k = timing_checks_[i].ir.kind;
    if (k == ir::TimingCheckKind::kSetupHold || k == ir::TimingCheckKind::kRecRem) {
      checks_by_scope[timing_checks_[i].ir.scope.raw].push_back(i);
    }
  }

  for (const auto& [scope_raw, idxs] : checks_by_scope) {
    (void)scope_raw;
    // Step 1: Individual feasibility checks (`limit1 + limit2 > 0` whenever either limit < 0).
    for (size_t ti : idxs) {
      RuntimeTimingCheck& tc = timing_checks_[ti];
      tc.eff_limit1_ticks = tc.limit1_ticks;
      tc.eff_limit2_ticks = tc.limit2_ticks;
      tc.infeasible_negative = false;
      if ((tc.limit1_ticks < 0 || tc.limit2_ticks < 0) &&
          (tc.limit1_ticks + tc.limit2_ticks <= 0)) {
        tc.infeasible_negative = true;
        diagnostics_.push_back(ir::SdfDiagnostic{
            .kind = ir::SdfDiagKind::kInfeasibleNegativeLimit,
            .severity = ir::SdfDiagSeverity::kWarning,
            .sdf_file = std::string(sdf_label),
            .line = sdf_line,
            .instance_path = tc.ir.scope_path,
            .celltype = tc.ir.module_name,
            .port_name = tc.ir.data_port,
            .message = fmt::format(
                "infeasible negative timing check limits ({}, {}) on {} in '{}' (sum {} <= 0); "
                "clamping negative limit to 0 (IEEE 1800-2023 §31.9)",
                tc.limit1_ticks, tc.limit2_ticks, ir::TimingCheckKindName(tc.ir.kind),
                tc.ir.scope_path, tc.limit1_ticks + tc.limit2_ticks),
        });
        if (tc.eff_limit1_ticks < 0) {
          tc.eff_limit1_ticks = 0;
        }
        if (tc.eff_limit2_ticks < 0) {
          tc.eff_limit2_ticks = 0;
        }
      }
    }

    // Step 2: Solve difference constraints `d[u] - d[v] >= req` across all delayed signals in
    // this cell instance via Bellman-Ford relaxation (`d[u] >= d[v] + req`, initialized `d[*] =
    // 0`).
    struct Edge {
      uint32_t u = 0;
      uint32_t v = 0;
      int64_t req = 0;
    };
    std::vector<uint32_t> nodes;
    std::unordered_map<uint32_t, size_t> node_idx;
    auto add_node = [&](SignalId s) -> size_t {
      if (const auto it = node_idx.find(s.raw); it != node_idx.end()) {
        return it->second;
      }
      const size_t id = nodes.size();
      nodes.push_back(s.raw);
      node_idx.emplace(s.raw, id);
      return id;
    };

    std::vector<Edge> edges;
    for (size_t ti : idxs) {
      const RuntimeTimingCheck& tc = timing_checks_[ti];
      if (!tc.ir.delayed_ref_sig.IsValid() || !tc.ir.delayed_data_sig.IsValid()) {
        continue;
      }
      const size_t r_id = add_node(tc.ir.delayed_ref_sig);
      const size_t d_id = add_node(tc.ir.delayed_data_sig);
      if (tc.ir.kind == ir::TimingCheckKind::kSetupHold) {
        // `d_ref - d_data >= -setup` and `d_data - d_ref >= -hold`
        edges.push_back(Edge{.u = static_cast<uint32_t>(r_id),
                             .v = static_cast<uint32_t>(d_id),
                             .req = -tc.eff_limit1_ticks});
        edges.push_back(Edge{.u = static_cast<uint32_t>(d_id),
                             .v = static_cast<uint32_t>(r_id),
                             .req = -tc.eff_limit2_ticks});
      } else {
        // `$recrem`: `d_ref - d_data >= -removal` and `d_data - d_ref >= -recovery`
        edges.push_back(Edge{.u = static_cast<uint32_t>(r_id),
                             .v = static_cast<uint32_t>(d_id),
                             .req = -tc.eff_limit2_ticks});
        edges.push_back(Edge{.u = static_cast<uint32_t>(d_id),
                             .v = static_cast<uint32_t>(r_id),
                             .req = -tc.eff_limit1_ticks});
      }
    }

    if (nodes.empty()) {
      continue;
    }

    std::vector<int64_t> delay(nodes.size(), 0);
    bool cycle_conflict = false;
    for (size_t iter = 0; iter <= nodes.size(); ++iter) {
      bool changed = false;
      for (const Edge& e : edges) {
        if (delay[e.u] < delay[e.v] + e.req) {
          if (iter == nodes.size()) {
            cycle_conflict = true;
            break;
          }
          delay[e.u] = delay[e.v] + e.req;
          changed = true;
        }
      }
      if (cycle_conflict || !changed) {
        break;
      }
    }

    if (cycle_conflict) {
      // Contradictory simultaneous negative limits across shared delayed signals.
      const RuntimeTimingCheck& first = timing_checks_[idxs[0]];
      diagnostics_.push_back(ir::SdfDiagnostic{
          .kind = ir::SdfDiagKind::kInfeasibleNegativeLimit,
          .severity = ir::SdfDiagSeverity::kWarning,
          .sdf_file = std::string(sdf_label),
          .line = sdf_line,
          .instance_path = first.ir.scope_path,
          .celltype = first.ir.module_name,
          .port_name = first.ir.ref_port,
          .message = fmt::format(
              "infeasible simultaneous negative timing check constraints in '{}' (IEEE 1800-2023 "
              "§31.9); clamping negative limits to 0",
              first.ir.scope_path),
      });
      for (size_t ti : idxs) {
        RuntimeTimingCheck& tc = timing_checks_[ti];
        tc.infeasible_negative = true;
        if (tc.eff_limit1_ticks < 0) {
          tc.eff_limit1_ticks = 0;
        }
        if (tc.eff_limit2_ticks < 0) {
          tc.eff_limit2_ticks = 0;
        }
      }
      std::ranges::fill(delay, 0);
    }

    for (size_t i = 0; i < nodes.size(); ++i) {
      delayed_offset_by_sig_[nodes[i]] = delay[i] > 0 ? static_cast<uint64_t>(delay[i]) : 0u;
    }
  }

  for (DelayedWireLink& link : delayed_links_) {
    if (const auto it = delayed_offset_by_sig_.find(link.delayed_sig.raw);
        it != delayed_offset_by_sig_.end()) {
      link.delay_ticks = it->second;
    }
  }
}

Status GlsTimingEngine::LoadTfile(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(auto parsed, ir::ParseTfileFile(path));
  waiver_rules_.insert(waiver_rules_.end(), parsed.begin(), parsed.end());
  RecomputeWaivers();
  return OkStatus();
}

Status GlsTimingEngine::LoadTfileString(std::string_view text) {
  SVPP_ASSIGN_OR_RETURN(auto parsed, ir::ParseTfileString(text));
  waiver_rules_.insert(waiver_rules_.end(), parsed.begin(), parsed.end());
  RecomputeWaivers();
  return OkStatus();
}

void GlsTimingEngine::RecomputeWaivers() {
  scope_waivers_.assign(design_.scopes.size(), ir::TfileAction::kTcheckOn);
  if (waiver_rules_.empty()) {
    return;
  }
  for (size_t si = 0; si < design_.scopes.size(); ++si) {
    const ir::SimScope& sc = design_.scopes[si];
    const std::string norm_path = NormalizePathForGlob(sc.full_path);
    ir::TfileAction act = ir::TfileAction::kTcheckOn;
    for (const ir::TfileRule& r : waiver_rules_) {
      if (r.target_kind == ir::TfileTargetKind::kModuleName) {
        if (ir::GlobMatchHier(r.pattern, sc.module_name)) {
          act = r.action;
        }
      } else {
        const std::string norm_pat = NormalizePathForGlob(r.pattern);
        if (ir::GlobMatchHier(norm_pat, norm_path) || ir::GlobMatchHier(norm_pat, sc.name)) {
          act = r.action;
        }
      }
    }
    scope_waivers_[si] = act;
  }
}

ir::TfileAction GlsTimingEngine::EffectiveWaiverForScope(ScopeId scope) const noexcept {
  if (!scope.IsValid() || scope.Index() >= scope_waivers_.size()) {
    return ir::TfileAction::kTcheckOn;
  }
  return scope_waivers_[scope.Index()];
}

// =============================================================================
// Kernel & Kernel::Impl Integration Hooks
// =============================================================================

void Kernel::Impl::InitGlsTiming(const ir::SimDesign& design) {
  const GlsTimingOptions& gls_opts = owner_kernel_->options_.gls;
  bool disable_specify = gls_opts.disable_specify;
  bool disable_timing_checks = gls_opts.disable_timing_checks;
  bool has_tfile = !gls_opts.tfile_paths.empty() || !gls_opts.inline_tfiles.empty();
  bool has_gls_plusarg = false;
  for (const std::string& raw : owner_kernel_->options_.plusargs) {
    const std::string_view arg = (!raw.empty() && raw[0] == '+') ? std::string_view(raw).substr(1u)
                                                                 : std::string_view(raw);
    if (arg == "nospecify") {
      disable_specify = true;
      has_gls_plusarg = true;
    } else if (arg == "notimingchecks") {
      disable_timing_checks = true;
      has_gls_plusarg = true;
    } else if (arg.starts_with("tfile=")) {
      has_tfile = true;
      has_gls_plusarg = true;
    } else if (arg == "mindelays" || arg == "typdelays" || arg == "maxdelays" ||
               arg == "delay_mode_zero" || arg == "delay_mode_unit" ||
               arg == "transport_path_delays" || arg.starts_with("pulse_")) {
      has_gls_plusarg = true;
    }
  }

  bool has_delayed_wire_links = false;
  for (const ir::TimingCheckIR& tc : design.gls.timing_checks) {
    if (tc.delayed_ref_sig.IsValid() || tc.delayed_data_sig.IsValid()) {
      has_delayed_wire_links = true;
      break;
    }
  }

  // Bypass GLS engine creation and hook installation when both `+nospecify` and
  // `+notimingchecks` are active and no UDPs, §31.9 delayed-wire links, or tfiles require it.
  if (disable_specify && disable_timing_checks && design.gls.udp_instances.empty() &&
      !has_delayed_wire_links && !has_tfile) {
    return;
  }

  const bool need_engine = !design.gls.Empty() || has_tfile ||
                           gls_opts.pulse_r_percent.has_value() ||
                           gls_opts.pulse_e_percent.has_value() ||
                           gls_opts.pulse_style_override.has_value() ||
                           gls_opts.transport_path_delays || gls_opts.disable_specify ||
                           gls_opts.disable_timing_checks;
  if (!need_engine && !has_gls_plusarg) {
    return;
  }
  EnsureGlsTimingEngine(design);
}

void Kernel::Impl::ApplyGlsHookFlags() {
  if (gls_timing == nullptr) {
    return;
  }
  std::vector<SignalId> hooked;
  gls_timing->CollectHookedSignals(hooked);
  if (owner_kernel_ != nullptr) {
    const ir::SimDesign& design = owner_kernel_->design_;
    for (SignalId sid : hooked) {
      if (gls_timing->IsTimedSignal(sid)) {
        InvalidateNetDirectWrite(design, sid);
        if (sid.IsValid() && sid.Index() < design.signals.size()) {
          const NetId bn = design.signals[sid.Index()].backing_net;
          if (bn.IsValid() && bn.Index() < net_disjoint_state_.size()) {
            net_disjoint_state_[bn.Index()] = 0u;
          }
        }
      }
    }
  }
  if (signal_hook_flags_.empty()) {
    return;
  }
  std::vector<uint8_t> gls_mask;
  const bool check_batch = (owner_kernel_ != nullptr && !is_batch_ff_proc_.empty());
  if (check_batch) {
    gls_mask.assign(signal_hook_flags_.size(), 0u);
  }
  for (SignalId sid : hooked) {
    SetSignalHookFlag(sid, kHookGlsOrGateSwitch);
    if (check_batch && sid.IsValid() && sid.Index() < gls_mask.size()) {
      gls_mask[sid.Index()] = 1u;
    }
  }
  if (check_batch) {
    DemoteGlsTouchedBatchFfs(owner_kernel_->design_, gls_mask);
  }
}

GlsTimingEngine& Kernel::Impl::EnsureGlsTimingEngine(const ir::SimDesign& design) {
  if (gls_timing == nullptr) {
    gls_timing = std::make_unique<GlsTimingEngine>(
        design, owner_kernel_->options_.gls, owner_kernel_->options_.plusargs,
        [this, &design](SignalId sig, const Logic4& val) {
          const bool prev = in_gls_commit_;
          in_gls_commit_ = true;
          CommitSignalWrite(design, owner_kernel_->state_, sig, val, ProcessId::Invalid());
          in_gls_commit_ = prev;
        },
        [this](uint64_t target_time) {
          // Ensure the time wheel visits `target_time` so `FlushGlsEventsAtTime` runs.
          (void)time_wheel[target_time];
        },
        [this](std::string_view msg) { EmitStdout(msg); },
        [this, &design](const ir::UdpInstanceIR& inst, const Logic4& val) {
          const bool prev = in_gls_commit_;
          in_gls_commit_ = false;
          if (inst.output_net.IsValid() && inst.output_driver.IsValid()) {
            CommitNetDriverWrite(design, owner_kernel_->state_, inst.output_net, inst.output_driver,
                                 val, ProcessId::Invalid());
          } else {
            CommitSignalWrite(design, owner_kernel_->state_, inst.output_sig, val,
                              ProcessId::Invalid());
          }
          in_gls_commit_ = prev;
        });
    gls_timing->SetHookRefreshCallback([this]() { ApplyGlsHookFlags(); });
    ApplyGlsHookFlags();
  }
  return *gls_timing;
}

bool Kernel::Impl::InterceptGlsWrite(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                     const Logic4& new_val, ProcessId driver) {
  (void)design;
  (void)driver;
  if (gls_timing == nullptr || in_gls_commit_) {
    return false;
  }
  const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
  return gls_timing->InterceptTimedWrite(state, sig, new_val, cur_now);
}

void Kernel::Impl::NotifyGlsSignalChanged(SignalId sig, const Logic4& old_val,
                                          const Logic4& new_val, ProcessId driver) {
  (void)driver;
  if (gls_timing == nullptr || owner_kernel_ == nullptr) {
    return;
  }
  gls_timing->OnSignalChanged(owner_kernel_->state_, sig, old_val, new_val, owner_kernel_->now_);
}

void Kernel::Impl::FlushGlsEventsAtTime(const ir::SimDesign& design, StateBuffer& state,
                                        uint64_t now) {
  (void)design;
  if (gls_timing == nullptr) {
    return;
  }
  gls_timing->FlushEventsAtTime(state, now);
}

void Kernel::Impl::ExecSdfAnnotate(const ir::SimDesign& design, StateBuffer& state,
                                   const ir::TimeSysTaskIrStmt& stmt,
                                   const std::vector<Logic4>& locals, uint64_t now) {
  GlsTimingEngine& eng = EnsureGlsTimingEngine(design);
  if (stmt.args.empty() || stmt.args[0] == nullptr) {
    return;
  }
  const EvalVal fval = EvalExpr(design, state, *stmt.args[0], locals, now, 0);
  std::filesystem::path sdf_path(fval.str);
  if (sdf_path.is_relative() && !active_work_dir.empty()) {
    const auto candidate = active_work_dir / sdf_path;
    std::error_code exists_ec;
    if (std::filesystem::exists(candidate, exists_ec) && !exists_ec) {
      sdf_path = candidate;
    }
  }
  ScopeId scope = stmt.target_scope.IsValid() ? stmt.target_scope : ActiveScopeId(design);
  std::optional<ir::MtmCorner> mtm_override;
  std::array<double, 3> sf = {1.0, 1.0, 1.0};
  std::string scale_type = "FROM_MTM";

  if (stmt.args.size() >= 5u && stmt.args[4] != nullptr) {
    const EvalVal mv = EvalExpr(design, state, *stmt.args[4], locals, now, 0);
    mtm_override = ParseMtmSpec(mv.str);
  }
  if (stmt.args.size() >= 6u && stmt.args[5] != nullptr) {
    const EvalVal sv = EvalExpr(design, state, *stmt.args[5], locals, now, 0);
    sf = ParseScaleFactors(sv.str);
  }
  if (stmt.args.size() >= 7u && stmt.args[6] != nullptr) {
    const EvalVal tv = EvalExpr(design, state, *stmt.args[6], locals, now, 0);
    if (!tv.str.empty()) {
      scale_type = tv.str;
    }
  }

  auto st = eng.AnnotateSdfFile(sdf_path, scope, mtm_override, sf, scale_type, state, now);
  if (!st.has_value()) {
    EmitStdout(fmt::format("[GLS-SDF] $sdf_annotate error: {}\n", st.error().message));
  }
}

Status Kernel::AnnotateSdfFile(const std::filesystem::path& path, ScopeId target_scope,
                               std::optional<ir::MtmCorner> corner_override) {
  GlsTimingEngine& eng = impl_->EnsureGlsTimingEngine(design_);
  return eng.AnnotateSdfFile(path, target_scope, corner_override, {1.0, 1.0, 1.0}, "FROM_MTM",
                             state_, now_);
}

Status Kernel::AnnotateSdfString(std::string_view sdf_text, std::string_view virtual_name,
                                 ScopeId target_scope,
                                 std::optional<ir::MtmCorner> corner_override) {
  GlsTimingEngine& eng = impl_->EnsureGlsTimingEngine(design_);
  return eng.AnnotateSdfString(sdf_text, virtual_name, target_scope, corner_override,
                               {1.0, 1.0, 1.0}, "FROM_MTM", state_, now_);
}

Status Kernel::LoadTfile(const std::filesystem::path& path) {
  GlsTimingEngine& eng = impl_->EnsureGlsTimingEngine(design_);
  return eng.LoadTfile(path);
}

Status Kernel::LoadTfileString(std::string_view text) {
  GlsTimingEngine& eng = impl_->EnsureGlsTimingEngine(design_);
  return eng.LoadTfileString(text);
}

const GlsTimingEngine* Kernel::GlsTiming() const noexcept {
  return impl_->gls_timing.get();
}

GlsTimingEngine* Kernel::MutableGlsTiming() {
  return &impl_->EnsureGlsTimingEngine(design_);
}

GlsTimingStats Kernel::GlsStats() const noexcept {
  GlsTimingStats st = impl_->gls_timing != nullptr ? impl_->gls_timing->Stats() : GlsTimingStats{};
  uint64_t hooked = 0;
  for (uint8_t f : impl_->signal_hook_flags_) {
    if ((f & Impl::kHookGlsOrGateSwitch) != 0u) {
      ++hooked;
    }
  }
  st.gls_or_gate_switch_hooked_signals = hooked;
  return st;
}

const std::vector<TimingViolationEvent>& Kernel::GlsTimingViolations() const noexcept {
  static const std::vector<TimingViolationEvent> kEmpty;
  return impl_->gls_timing != nullptr ? impl_->gls_timing->Violations() : kEmpty;
}

const std::vector<ir::SdfDiagnostic>& Kernel::GlsDiagnostics() const noexcept {
  static const std::vector<ir::SdfDiagnostic> kEmpty;
  return impl_->gls_timing != nullptr ? impl_->gls_timing->Diagnostics() : kEmpty;
}

}  // namespace svpp::sim
