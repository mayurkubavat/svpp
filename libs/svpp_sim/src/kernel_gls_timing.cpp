// =============================================================================
// svpp_sim/src/kernel_gls_timing.cpp — GLS Setup, Indexing, Edges & UDP Runtime
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the setup, indexing, predicate, and IEEE 1800-2023 §29 User-
// Defined Primitive (UDP) evaluation halves of `svpp::sim::GlsTimingEngine`:
//   1. Constructor & `ApplyPlusargs`: applies programmatic options and runtime
//      plusargs (`+mindelays`/`+typdelays`/`+maxdelays`, `+nospecify`,
//      `+notimingchecks`, `+delay_mode_zero`/`+delay_mode_unit`,
//      `+transport_path_delays`, `+pulse_r/e`, `+tfile=...`), copies specify
//      paths & timing checks into mutable runtime tables, solves §31.9 negative
//      timing limits, and computes initial per-scope waivers.
//   2. `RebuildSignalIndexes` & `InitializeAtZero`: builds dense O(1) fanout
//      maps from `SignalId` to dependent UDPs, specify paths, timing checks,
//      and §31.9 delayed-wire links; initializes sequential UDP outputs and
//      delayed signals at `t = 0`.
//   3. `MatchesGlsEdge`, `MatchesOppositeGlsEdge`, `EvalTimingCondition`:
//      evaluates IEEE 1800 §30/§31 edge specifiers and `&&&`/`if` guards.
//   4. `EvalUdpInstance`: evaluates combinational and sequential UDP state
//      tables (IEEE 1800 §29.4-§29.5), preserving `initial` sequential state
//      during `t = 0` `Z -> level` port settlement and scheduling delayed UDP
//      outputs via `detail::SafeDoubleToU64` (saturating, UB-free conversion).
//
// Companion translation units:
// - `kernel_gls_timing_paths.cpp`: module path/interconnect delay interception,
//   pulse filtering, event delivery, and `OnSignalChanged` dispatch.
// - `kernel_gls_tchk.cpp`: §31 system timing check evaluators.
// - `kernel_gls_sdf_annotate.cpp` & `kernel_gls_waiver_solver.cpp`: SDF back-
//   annotation, §31.9 negative-limit solver, and `tfile` waivers.
// =============================================================================

/// @file kernel_gls_timing.cpp
/// @brief `GlsTimingEngine` initialization, plusargs, signal indexing, edge &
///        condition predicates, and IEEE 1800-2023 §29 UDP evaluation.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "kernel_ops_internal.hpp"
#include "svpp/sim/gls_timing.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] uint64_t SaturatingAddU64(uint64_t a, uint64_t b) noexcept {
  return (b > std::numeric_limits<uint64_t>::max() - a) ? std::numeric_limits<uint64_t>::max()
                                                        : (a + b);
}

[[nodiscard]] Bit4 UdpNextSymbolToBit(const ir::UdpSymbol& sym, Bit4 cur_state) noexcept {
  if (sym.is_no_change) {
    return cur_state;
  }
  if (sym.level_mask == ir::UdpSymbol::kBit0) {
    return Bit4::kZero;
  }
  if (sym.level_mask == ir::UdpSymbol::kBit1) {
    return Bit4::kOne;
  }
  return Bit4::kX;
}

}  // namespace

GlsTimingEngine::GlsTimingEngine(const ir::SimDesign& design, const GlsTimingOptions& opts,
                                 const std::vector<std::string>& plusargs, CommitSignalFn commit_fn,
                                 ScheduleWakeFn wake_fn, EmitStdoutFn stdout_fn,
                                 CommitUdpFn commit_udp_fn)
    : design_(design),
      opts_(opts),
      corner_(opts.corner),
      delay_mode_(opts.delay_mode),
      disable_specify_(opts.disable_specify),
      disable_timing_checks_(opts.disable_timing_checks),
      transport_path_delays_(opts.transport_path_delays),
      commit_fn_(std::move(commit_fn)),
      commit_udp_fn_(std::move(commit_udp_fn)),
      wake_fn_(std::move(wake_fn)),
      stdout_fn_(std::move(stdout_fn)) {
  ApplyPlusargs(plusargs);

  // Initialize UDP runtime states.
  udp_states_.resize(design_.gls.udp_instances.size(), Bit4::kX);
  for (size_t i = 0; i < design_.gls.udp_instances.size(); ++i) {
    const ir::UdpInstanceIR& inst = design_.gls.udp_instances[i];
    if (inst.udp_def_idx < design_.gls.udp_defs.size()) {
      udp_states_[i] = design_.gls.udp_defs[inst.udp_def_idx].initial_val;
    }
  }

  // Copy specify paths into mutable runtime table (SDF may override delays later).
  specify_paths_.reserve(design_.gls.specify_paths.size());
  for (const ir::SpecifyPathIR& sp : design_.gls.specify_paths) {
    specify_paths_.push_back(RuntimeSpecifyPath{
        .ir = sp,
        .active_delays = sp.delays,
        .delay_scale = sp.unit_to_precision_scale,
        .has_sdf_override = false,
    });
  }

  // Copy timing checks into mutable runtime table.
  timing_checks_.reserve(design_.gls.timing_checks.size());
  for (const ir::TimingCheckIR& tc : design_.gls.timing_checks) {
    timing_checks_.push_back(RuntimeTimingCheck{.ir = tc});
  }

  // Load programmatic waiver rules (`tfile_paths` and `inline_tfiles`).
  for (const auto& p : opts_.tfile_paths) {
    if (const Status st = LoadTfile(p); !st.has_value()) {
      diagnostics_.push_back(ir::SdfDiagnostic{.kind = ir::SdfDiagKind::kParseError,
                                               .severity = ir::SdfDiagSeverity::kWarning,
                                               .sdf_file = p.string(),
                                               .message = st.error().message});
    }
  }
  for (const std::string& txt : opts_.inline_tfiles) {
    if (const Status st = LoadTfileString(txt); !st.has_value()) {
      diagnostics_.push_back(ir::SdfDiagnostic{.kind = ir::SdfDiagKind::kParseError,
                                               .severity = ir::SdfDiagSeverity::kWarning,
                                               .sdf_file = "<inline_tfile>",
                                               .message = st.error().message});
    }
  }

  RebuildSignalIndexes();
  RecomputeAllCheckLimits();
  SolveNegativeLimits("<specify>", 0);
  RecomputeWaivers();
}

void GlsTimingEngine::ApplyPlusargs(const std::vector<std::string>& plusargs) {
  for (const std::string& raw : plusargs) {
    const std::string_view arg =
        (!raw.empty() && raw[0] == '+') ? std::string_view(raw).substr(1u) : std::string_view(raw);
    if (arg == "mindelays") {
      corner_ = ir::MtmCorner::kMin;
    } else if (arg == "typdelays") {
      corner_ = ir::MtmCorner::kTyp;
    } else if (arg == "maxdelays") {
      corner_ = ir::MtmCorner::kMax;
    } else if (arg == "nospecify") {
      disable_specify_ = true;
    } else if (arg == "notimingchecks") {
      disable_timing_checks_ = true;
    } else if (arg == "delay_mode_zero") {
      delay_mode_ = GlsDelayMode::kZero;
    } else if (arg == "delay_mode_unit") {
      delay_mode_ = GlsDelayMode::kUnit;
    } else if (arg == "transport_path_delays") {
      transport_path_delays_ = true;
    } else if (arg == "pulse_ondetect") {
      opts_.pulse_style_override = ir::PulseStyle::kOnDetect;
    } else if (arg == "pulse_onevent") {
      opts_.pulse_style_override = ir::PulseStyle::kOnEvent;
    } else if (arg.starts_with("pulse_r/")) {
      char* end = nullptr;
      const double pct = std::strtod(std::string(arg.substr(8u)).c_str(), &end);
      if (end != nullptr && *end == '\0' && std::isfinite(pct) && pct >= 0.0) {
        opts_.pulse_r_percent = pct;
      }
    } else if (arg.starts_with("pulse_e/")) {
      char* end = nullptr;
      const double pct = std::strtod(std::string(arg.substr(8u)).c_str(), &end);
      if (end != nullptr && *end == '\0' && std::isfinite(pct) && pct >= 0.0) {
        opts_.pulse_e_percent = pct;
      }
    } else if (arg.starts_with("tfile=")) {
      opts_.tfile_paths.emplace_back(std::string(arg.substr(6u)));
    }
  }
}

void GlsTimingEngine::RebuildSignalIndexes() {
  const size_t n_sigs = design_.signals.size();
  udp_by_input_sig_.assign(n_sigs, {});
  paths_by_dst_sig_.assign(n_sigs, {});
  checks_by_ref_sig_.assign(n_sigs, {});
  checks_by_data_sig_.assign(n_sigs, {});
  delayed_links_by_orig_.assign(n_sigs, {});
  is_timed_sig_.assign(n_sigs, false);
  if (last_sig_change_time_.size() != n_sigs) {
    last_sig_change_time_.assign(n_sigs, UINT64_MAX);
    last_sig_old_bit_.assign(n_sigs, Bit4::kX);
    last_sig_new_bit_.assign(n_sigs, Bit4::kX);
  }

  for (size_t ui = 0; ui < design_.gls.udp_instances.size(); ++ui) {
    const ir::UdpInstanceIR& inst = design_.gls.udp_instances[ui];
    for (size_t pos = 0; pos < inst.input_sigs.size(); ++pos) {
      const SignalId s = inst.input_sigs[pos];
      if (s.IsValid() && s.Index() < n_sigs) {
        udp_by_input_sig_[s.Index()].emplace_back(ui, pos);
      }
    }
  }

  for (size_t pi = 0; pi < specify_paths_.size(); ++pi) {
    const SignalId dst = specify_paths_[pi].ir.dst_sig;
    if (dst.IsValid() && dst.Index() < n_sigs) {
      paths_by_dst_sig_[dst.Index()].push_back(pi);
      is_timed_sig_[dst.Index()] = true;
    }
  }

  for (const auto& [raw_sig, pd] : port_delays_by_sig_) {
    if (raw_sig < n_sigs && (pd.has_interconnect || pd.has_port)) {
      is_timed_sig_[raw_sig] = true;
    }
  }

  delayed_links_.clear();
  std::unordered_map<uint64_t, size_t> seen_delayed_pairs;
  auto register_delayed = [&](SignalId orig, SignalId delayed, ScopeId scope) {
    if (!orig.IsValid() || !delayed.IsValid() || orig.Index() >= n_sigs ||
        delayed.Index() >= n_sigs) {
      return;
    }
    const uint64_t key = (static_cast<uint64_t>(orig.raw) << 32u) | delayed.raw;
    if (seen_delayed_pairs.contains(key)) {
      return;
    }
    const size_t idx = delayed_links_.size();
    seen_delayed_pairs.emplace(key, idx);
    delayed_links_.push_back(DelayedWireLink{
        .orig_sig = orig,
        .delayed_sig = delayed,
        .scope = scope,
        .delay_ticks = 0,
    });
    delayed_links_by_orig_[orig.Index()].push_back(idx);
  };

  for (size_t ti = 0; ti < timing_checks_.size(); ++ti) {
    const ir::TimingCheckIR& tc = timing_checks_[ti].ir;
    if (tc.ref_sig.IsValid() && tc.ref_sig.Index() < n_sigs) {
      checks_by_ref_sig_[tc.ref_sig.Index()].push_back(ti);
    }
    if (tc.data_sig.IsValid() && tc.data_sig.Index() < n_sigs) {
      checks_by_data_sig_[tc.data_sig.Index()].push_back(ti);
    }
    register_delayed(tc.ref_sig, tc.delayed_ref_sig, tc.scope);
    register_delayed(tc.data_sig, tc.delayed_data_sig, tc.scope);
  }
}

void GlsTimingEngine::CollectHookedSignals(std::vector<SignalId>& out) const {
  const size_t n_sigs = design_.signals.size();
  const size_t start = out.size();
  auto add = [&](SignalId s) {
    if (s.IsValid() && s.Index() < n_sigs) {
      out.push_back(s);
    }
  };
  auto add_cond = [&](const std::optional<ir::TimingConditionIR>& cond) {
    if (!cond.has_value()) {
      return;
    }
    for (const ir::TimingCondTerm& term : cond->terms) {
      add(term.sig);
    }
  };

  // 1. UDPs are always active (even under `+nospecify` / `+notimingchecks`).
  for (const ir::UdpInstanceIR& inst : design_.gls.udp_instances) {
    for (SignalId s : inst.input_sigs) {
      add(s);
    }
    add(inst.output_sig);
    if (inst.output_net.IsValid() && inst.output_net.Index() < design_.nets.size()) {
      add(design_.nets[inst.output_net.Index()].signal);
    }
  }

  // 2. §31.9 delayed-wire links must propagate `orig_sig -> delayed_sig` even when timing checks
  //    are disabled so internal UDP/sequential logic wired to delayed pins remains live.
  for (const DelayedWireLink& link : delayed_links_) {
    add(link.orig_sig);
    add(link.delayed_sig);
  }

  // 3. Specify module paths and SDF port/interconnect delays (skipped under `+nospecify`).
  if (!disable_specify_) {
    for (const RuntimeSpecifyPath& rp : specify_paths_) {
      add(rp.ir.src_sig);
      add(rp.ir.dst_sig);
      add_cond(rp.ir.cond);
    }
    for (const auto& [raw_sig, pd] : port_delays_by_sig_) {
      if (pd.has_interconnect || pd.has_port) {
        add(SignalId(raw_sig));
        add(pd.sig);
      }
    }
  }

  // 4. IEEE 1800 §31 system timing checks (skipped under `+notimingchecks`).
  if (!disable_timing_checks_) {
    for (const RuntimeTimingCheck& rtc : timing_checks_) {
      add(rtc.ir.ref_sig);
      add(rtc.ir.data_sig);
      add(rtc.ir.notifier_sig);
      add(rtc.ir.delayed_ref_sig);
      add(rtc.ir.delayed_data_sig);
      add_cond(rtc.ir.ref_cond);
      add_cond(rtc.ir.data_cond);
      add_cond(rtc.ir.timestamp_cond);
      add_cond(rtc.ir.timecheck_cond);
    }
  }

  const auto begin_it = out.begin() + static_cast<std::ptrdiff_t>(start);
  std::sort(begin_it, out.end(), [](SignalId a, SignalId b) noexcept { return a.raw < b.raw; });
  out.erase(std::unique(begin_it, out.end()), out.end());
}

void GlsTimingEngine::InitializeAtZero(StateBuffer& state) {
  // 1. Initialize delayed signals (`delayed_ref`, `delayed_data`) to match their source pins at
  // t=0.
  for (const DelayedWireLink& link : delayed_links_) {
    if (const auto v = state.ReadEffective(link.orig_sig); v.has_value()) {
      commit_fn_(link.delayed_sig, *v);
    }
  }
  // 2. Initialize sequential UDP outputs (`initial q = 1'b0;` etc.) and combinational UDPs.
  for (size_t ui = 0; ui < design_.gls.udp_instances.size(); ++ui) {
    const ir::UdpInstanceIR& inst = design_.gls.udp_instances[ui];
    if (inst.udp_def_idx >= design_.gls.udp_defs.size() || !inst.output_sig.IsValid()) {
      continue;
    }
    const ir::UdpDefIR& def = design_.gls.udp_defs[inst.udp_def_idx];
    if (def.is_sequential) {
      Logic4 qv = Logic4::Zero(1, false);
      qv.SetBit(0, udp_states_[ui]);
      if (commit_udp_fn_) {
        commit_udp_fn_(inst, qv);
      } else {
        commit_fn_(inst.output_sig, qv);
      }
    } else {
      EvalUdpInstance(ui, state, std::nullopt, Bit4::kX, Bit4::kX, 0u);
    }
  }
}

bool GlsTimingEngine::MatchesGlsEdge(ir::GlsEdgeKind edge, Bit4 old_b, Bit4 new_b) noexcept {
  if (old_b == new_b) {
    return false;
  }
  switch (edge) {
    case ir::GlsEdgeKind::kAny:
      return true;
    case ir::GlsEdgeKind::kPosedge:
      return (old_b == Bit4::kZero && new_b != Bit4::kZero) ||
             (old_b != Bit4::kOne && new_b == Bit4::kOne);
    case ir::GlsEdgeKind::kNegedge:
      return (old_b == Bit4::kOne && new_b != Bit4::kOne) ||
             (old_b != Bit4::kZero && new_b == Bit4::kZero);
    case ir::GlsEdgeKind::kEdge01:
      return old_b == Bit4::kZero && new_b == Bit4::kOne;
    case ir::GlsEdgeKind::kEdge10:
      return old_b == Bit4::kOne && new_b == Bit4::kZero;
    case ir::GlsEdgeKind::kEdge0x:
      return old_b == Bit4::kZero && new_b == Bit4::kX;
    case ir::GlsEdgeKind::kEdgex1:
      return old_b == Bit4::kX && new_b == Bit4::kOne;
    case ir::GlsEdgeKind::kEdge1x:
      return old_b == Bit4::kOne && new_b == Bit4::kX;
    case ir::GlsEdgeKind::kEdgex0:
      return old_b == Bit4::kX && new_b == Bit4::kZero;
  }
  return false;
}

bool GlsTimingEngine::MatchesOppositeGlsEdge(ir::GlsEdgeKind edge, Bit4 old_b,
                                             Bit4 new_b) noexcept {
  switch (edge) {
    case ir::GlsEdgeKind::kPosedge:
      return MatchesGlsEdge(ir::GlsEdgeKind::kNegedge, old_b, new_b);
    case ir::GlsEdgeKind::kNegedge:
      return MatchesGlsEdge(ir::GlsEdgeKind::kPosedge, old_b, new_b);
    case ir::GlsEdgeKind::kEdge01:
      return MatchesGlsEdge(ir::GlsEdgeKind::kEdge10, old_b, new_b);
    case ir::GlsEdgeKind::kEdge10:
      return MatchesGlsEdge(ir::GlsEdgeKind::kEdge01, old_b, new_b);
    default:
      return old_b != new_b;
  }
}

bool GlsTimingEngine::EvalTimingCondition(const std::optional<ir::TimingConditionIR>& cond,
                                          const StateBuffer& state) const noexcept {
  if (!cond.has_value() || cond->terms.empty()) {
    return true;
  }
  for (const ir::TimingCondTerm& t : cond->terms) {
    const auto v = state.ReadEffective(t.sig);
    const Bit4 b = (v.has_value() && v->Width() > 0u) ? v->Bit(0) : Bit4::kX;
    bool ok = false;
    if (t.has_cmp) {
      const bool eq = (b == t.cmp_val);
      ok = t.is_ne ? !eq : eq;
    } else {
      ok = t.negate ? (b == Bit4::kZero) : (b == Bit4::kOne);
    }
    if (cond->is_or && ok) {
      return true;
    }
    if (!cond->is_or && !ok) {
      return false;
    }
  }
  return !cond->is_or;
}

void GlsTimingEngine::EvalUdpInstance(size_t udp_idx, StateBuffer& state,
                                      std::optional<size_t> changed_input_pos, Bit4 old_in,
                                      Bit4 new_in, uint64_t now) {
  const ir::UdpInstanceIR& inst = design_.gls.udp_instances[udp_idx];
  if (inst.udp_def_idx >= design_.gls.udp_defs.size() || !inst.output_sig.IsValid()) {
    return;
  }
  const ir::UdpDefIR& def = design_.gls.udp_defs[inst.udp_def_idx];
  ++stats_.udp_evaluations;

  std::vector<Bit4> cur_inputs(inst.input_sigs.size(), Bit4::kX);
  for (size_t k = 0; k < inst.input_sigs.size(); ++k) {
    if (inst.input_sigs[k].IsValid()) {
      if (const auto v = state.ReadEffective(inst.input_sigs[k]);
          v.has_value() && v->Width() > 0u) {
        cur_inputs[k] = v->Bit(0);
      }
    }
  }

  if (!def.is_sequential) {
    Bit4 result = Bit4::kX;
    for (const ir::UdpTableRowIR& row : def.rows) {
      if (row.inputs.size() != cur_inputs.size()) {
        continue;
      }
      bool match = true;
      for (size_t k = 0; k < cur_inputs.size(); ++k) {
        if (!row.inputs[k].MatchesLevel(cur_inputs[k])) {
          match = false;
          break;
        }
      }
      if (match) {
        result = UdpNextSymbolToBit(row.next_state, Bit4::kX);
        break;
      }
    }
    Logic4 out_v = Logic4::Zero(1, false);
    out_v.SetBit(0, result);
    if (!inst.delays.Empty() && delay_mode_ != GlsDelayMode::kZero) {
      const auto prev = state.ReadEffective(inst.output_sig);
      const Bit4 prev_b = (prev.has_value() && prev->Width() > 0u) ? prev->Bit(0) : Bit4::kX;
      const uint64_t dt = detail::SafeDoubleToU64(
          inst.delays.SelectTransition(prev_b, result, corner_) * inst.unit_to_precision_scale);
      if (dt > 0u) {
        ScheduleTimedCommit(inst.output_sig, SaturatingAddU64(now, dt), out_v, now, false, false);
        return;
      }
    }
    if (commit_udp_fn_) {
      commit_udp_fn_(inst, out_v);
    } else {
      commit_fn_(inst.output_sig, out_v);
    }
    return;
  }

  // Sequential UDP evaluation (IEEE 1800-2023 §29.5).
  const Bit4 cur_q = udp_states_[udp_idx];
  bool matched = false;
  Bit4 next_q = cur_q;

  for (const ir::UdpTableRowIR& row : def.rows) {
    if (row.inputs.size() != cur_inputs.size()) {
      continue;
    }
    if (!row.current_state.MatchesLevel(cur_q)) {
      continue;
    }
    bool row_has_edge = false;
    bool match = true;
    for (size_t k = 0; k < cur_inputs.size(); ++k) {
      const ir::UdpSymbol& sym = row.inputs[k];
      if (sym.is_edge) {
        row_has_edge = true;
        if (!changed_input_pos.has_value() || *changed_input_pos != k ||
            !sym.MatchesEdge(old_in, new_in)) {
          match = false;
          break;
        }
      } else {
        if (!sym.MatchesLevel(cur_inputs[k])) {
          match = false;
          break;
        }
      }
    }
    if (match) {
      (void)row_has_edge;
      matched = true;
      next_q = UdpNextSymbolToBit(row.next_state, cur_q);
      break;
    }
  }

  if (!matched) {
    // At t=0, port-connection wires settle from `Z` one by one; preserve explicit `initial`
    // sequential UDP state during initial `Z -> level` port settlement.
    if (now == 0u && old_in == Bit4::kZ) {
      return;
    }
    // IEEE 1800-2023 §29.5: any unspecified input combination drives sequential output to X.
    next_q = Bit4::kX;
  }

  if (next_q != cur_q) {
    udp_states_[udp_idx] = next_q;
    Logic4 out_v = Logic4::Zero(1, false);
    out_v.SetBit(0, next_q);
    if (!inst.delays.Empty() && delay_mode_ != GlsDelayMode::kZero) {
      const uint64_t dt = detail::SafeDoubleToU64(
          inst.delays.SelectTransition(cur_q, next_q, corner_) * inst.unit_to_precision_scale);
      if (dt > 0u) {
        ScheduleTimedCommit(inst.output_sig, SaturatingAddU64(now, dt), out_v, now, false, false);
        return;
      }
    }
    if (commit_udp_fn_) {
      commit_udp_fn_(inst, out_v);
    } else {
      commit_fn_(inst.output_sig, out_v);
    }
  }
}

}  // namespace svpp::sim
