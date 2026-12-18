// =============================================================================
// kernel_gls_timing.cpp — Runtime UDP, Pulse Filtering & IEEE §31 Timing Checks
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

#include "svpp/sim/gls_timing.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] uint64_t RoundToNonNegTicks(double v) noexcept {
  if (!std::isfinite(v) || v <= 0.0) {
    return 0u;
  }
  return static_cast<uint64_t>(std::llround(v));
}

[[nodiscard]] bool IsAllZ(const Logic4& v) noexcept {
  for (uint32_t i = 0; i < v.Width(); ++i) {
    if (v.Bit(i) != Bit4::kZ) {
      return false;
    }
  }
  return v.Width() > 0u;
}

[[nodiscard]] bool HasAnyX(const Logic4& v) noexcept {
  for (uint32_t i = 0; i < v.Width(); ++i) {
    if (v.Bit(i) == Bit4::kX) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool LogicExactEq(const Logic4& a, const Logic4& b) noexcept {
  if (a.Width() != b.Width()) {
    return false;
  }
  for (uint32_t i = 0; i < a.Width(); ++i) {
    if (a.Bit(i) != b.Bit(i)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::pair<Bit4, Bit4> RepresentativeTransition(const Logic4& from,
                                                             const Logic4& to) noexcept {
  const uint32_t w = std::min(from.Width(), to.Width());
  for (uint32_t i = 0; i < w; ++i) {
    if (from.Bit(i) != to.Bit(i)) {
      return {from.Bit(i), to.Bit(i)};
    }
  }
  return {w > 0u ? from.Bit(0) : Bit4::kX, w > 0u ? to.Bit(0) : Bit4::kX};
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
      const uint64_t dt = RoundToNonNegTicks(inst.delays.SelectTransition(prev_b, result, corner_) *
                                             inst.unit_to_precision_scale);
      if (dt > 0u) {
        ScheduleTimedCommit(inst.output_sig, now + dt, out_v, now, false, false);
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
      const uint64_t dt = RoundToNonNegTicks(inst.delays.SelectTransition(cur_q, next_q, corner_) *
                                             inst.unit_to_precision_scale);
      if (dt > 0u) {
        ScheduleTimedCommit(inst.output_sig, now + dt, out_v, now, false, false);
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

void GlsTimingEngine::ScheduleTimedCommit(SignalId sig, uint64_t deliver_time, const Logic4& val,
                                          uint64_t now, bool is_error_x, bool is_notifier_x) {
  TimedSignalQueue& q = timed_queues_[sig.raw];
  q.pending.push_back(PendingDelivery{
      .deliver_time = deliver_time,
      .origin_time = now,
      .seq = next_seq_++,
      .value = val,
      .is_error_x = is_error_x,
      .is_notifier_x = is_notifier_x,
  });
  q.last_scheduled_val = val;
  q.has_last_scheduled = true;
  auto& slot = timed_deliveries_by_time_[deliver_time];
  if (std::ranges::find(slot, sig) == slot.end()) {
    slot.push_back(sig);
  }
  wake_fn_(deliver_time);
}

bool GlsTimingEngine::InterceptTimedWrite(StateBuffer& state, SignalId sig, const Logic4& new_val,
                                          uint64_t now) {
  if (disable_specify_ || delay_mode_ == GlsDelayMode::kZero || !sig.IsValid() ||
      sig.Index() >= is_timed_sig_.size() || !is_timed_sig_[sig.Index()]) {
    return false;
  }

  const auto cur_opt = state.ReadEffective(sig);
  if (!cur_opt.has_value()) {
    return false;
  }
  const Logic4& cur_val = *cur_opt;

  // Allow `t=0` initial wire stabilization (`Z -> initial`) without artificial delay/pulse error.
  if (now == 0u && IsAllZ(cur_val)) {
    return false;
  }

  // Determine the baseline value we are transitioning from (latest pending scheduled value, or
  // current state if no pending events).
  TimedSignalQueue& tq = timed_queues_[sig.raw];
  const Logic4& base_val = (!tq.pending.empty()) ? tq.pending.back().value : cur_val;
  if (LogicExactEq(base_val, new_val)) {
    return !tq.pending.empty();
  }

  const auto [from_b, to_b] = RepresentativeTransition(base_val, new_val);
  double delay_ticks_d = 0.0;
  bool has_pathpulse = false;
  uint64_t reject_ticks = 0;
  uint64_t error_ticks = 0;
  ir::PulseStyle pstyle = ir::PulseStyle::kOnEvent;
  bool found_delay_rule = false;

  // 1. Check module specify paths targeting `sig` (IOPATH).
  if (sig.Index() < paths_by_dst_sig_.size() && !paths_by_dst_sig_[sig.Index()].empty()) {
    const auto& pids = paths_by_dst_sig_[sig.Index()];
    const RuntimeSpecifyPath* best = nullptr;
    uint64_t best_src_time = 0;
    bool best_had_active_edge = false;
    bool best_was_cond = false;

    for (size_t pi : pids) {
      const RuntimeSpecifyPath& rp = specify_paths_[pi];
      if (!rp.ir.is_ifnone && !EvalTimingCondition(rp.ir.cond, state)) {
        continue;
      }
      if (rp.ir.is_ifnone && best != nullptr && best_was_cond) {
        continue;
      }
      const SignalId src = rp.ir.src_sig;
      bool edge_match_now = false;
      uint64_t src_t = 0;
      if (src.IsValid() && src.Index() < last_sig_change_time_.size() &&
          last_sig_change_time_[src.Index()] != UINT64_MAX) {
        src_t = last_sig_change_time_[src.Index()];
        if (src_t == now) {
          edge_match_now = !rp.ir.is_edge_sensitive ||
                           MatchesGlsEdge(rp.ir.src_edge, last_sig_old_bit_[src.Index()],
                                          last_sig_new_bit_[src.Index()]);
        }
      }
      const bool is_cond = rp.ir.cond.has_value();
      if (best == nullptr || (edge_match_now && !best_had_active_edge) ||
          (edge_match_now == best_had_active_edge && is_cond && !best_was_cond) ||
          (edge_match_now == best_had_active_edge && is_cond == best_was_cond &&
           src_t >= best_src_time)) {
        best = &rp;
        best_src_time = src_t;
        best_had_active_edge = edge_match_now;
        best_was_cond = is_cond;
      }
    }

    if (best != nullptr) {
      found_delay_rule = true;
      delay_ticks_d +=
          best->active_delays.SelectTransition(from_b, to_b, corner_) * best->delay_scale;
      pstyle = opts_.pulse_style_override.value_or(best->ir.pulse_style);
      if (best->ir.has_pathpulse) {
        has_pathpulse = true;
        reject_ticks = RoundToNonNegTicks(best->ir.pulse_reject.Select(corner_) *
                                          best->ir.unit_to_precision_scale);
        error_ticks = RoundToNonNegTicks(best->ir.pulse_error.Select(corner_) *
                                         best->ir.unit_to_precision_scale);
      }
    }
  }

  // 2. Add any SDF `INTERCONNECT` and/or `PORT` delays targeting `sig`.
  if (const auto pit = port_delays_by_sig_.find(sig.raw); pit != port_delays_by_sig_.end()) {
    const RuntimePortDelay& pd = pit->second;
    if (pd.has_interconnect) {
      found_delay_rule = true;
      delay_ticks_d +=
          pd.iopath_or_interconnect.SelectTransition(from_b, to_b, corner_) * pd.interconnect_scale;
    }
    if (pd.has_port) {
      found_delay_rule = true;
      delay_ticks_d += pd.port_delay.SelectTransition(from_b, to_b, corner_) * pd.port_scale;
    }
    if (opts_.pulse_style_override.has_value()) {
      pstyle = *opts_.pulse_style_override;
    }
  }

  if (!found_delay_rule) {
    return false;
  }

  uint64_t delay_ticks = RoundToNonNegTicks(delay_ticks_d);
  if (delay_mode_ == GlsDelayMode::kUnit && delay_ticks > 0u) {
    delay_ticks = 1u;
  }
  if (delay_ticks == 0u) {
    return false;
  }

  // Determine effective reject & error limits (IEEE 1800-2023 §30.4.4).
  if (transport_path_delays_) {
    reject_ticks = 0u;
    error_ticks = 0u;
  } else if (!has_pathpulse) {
    if (opts_.pulse_r_percent.has_value() || opts_.pulse_e_percent.has_value()) {
      const double rp = opts_.pulse_r_percent.value_or(100.0);
      const double ep = opts_.pulse_e_percent.value_or(rp);
      reject_ticks = RoundToNonNegTicks(static_cast<double>(delay_ticks) * (rp / 100.0));
      error_ticks = RoundToNonNegTicks(static_cast<double>(delay_ticks) * (ep / 100.0));
    } else {
      // Standard IEEE 1800 inertial default: reject == error == delay.
      reject_ticks = delay_ticks;
      error_ticks = delay_ticks;
    }
  }
  if (error_ticks < reject_ticks) {
    error_ticks = reject_ticks;
  }

  const uint64_t t_new = now + delay_ticks;
  ++stats_.path_delays_scheduled;

  // Check whether this X transition originated from a timing-check notifier toggle in this scope.
  bool is_notifier_x = false;
  if (HasAnyX(new_val) && sig.Index() < design_.signals.size()) {
    const ScopeId sc = design_.signals[sig.Index()].scope;
    if (const auto nit = last_notifier_toggle_time_by_scope_.find(sc.raw);
        nit != last_notifier_toggle_time_by_scope_.end() && nit->second == now) {
      is_notifier_x = true;
    }
  }

  if (is_notifier_x) {
    // Timing violation X-injection overrides any pending known clock-to-q event cleanly.
    std::erase_if(tq.pending, [&](const PendingDelivery& ev) { return ev.deliver_time >= now; });
    ScheduleTimedCommit(sig, t_new, new_val, now, false, true);
    return true;
  }

  // Transport mode (`reject == 0 && error == 0`): preserve narrow pulses without cancellation.
  if (reject_ticks == 0u && error_ticks == 0u) {
    if (!tq.pending.empty()) {
      ++stats_.pulses_transport_passed;
    }
    std::erase_if(tq.pending, [&](const PendingDelivery& ev) { return ev.deliver_time >= t_new; });
    ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
    return true;
  }

  // Inertial / Pulse-Reject / Pulse-Error filtering against the most recent pending future event.
  if (!tq.pending.empty()) {
    PendingDelivery& prev_ev = tq.pending.back();
    if (prev_ev.deliver_time > now) {
      const uint64_t width = (t_new > prev_ev.deliver_time) ? (t_new - prev_ev.deliver_time) : 0u;
      if (width < reject_ticks) {
        // Silently reject pulse `< reject`.
        ++stats_.pulses_rejected;
        tq.pending.pop_back();
        const Logic4& prior_val = tq.pending.empty() ? cur_val : tq.pending.back().value;
        if (!LogicExactEq(prior_val, new_val)) {
          ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
        }
        return true;
      }
      if (width < error_ticks) {
        // Pulse error (`reject <= pulse < error`): drive X on-detect or on-event!
        const Logic4 x_val = Logic4::AllX(new_val.Width(), new_val.IsSigned());
        if (pstyle == ir::PulseStyle::kOnDetect) {
          ++stats_.pulse_errors_ondetect;
          tq.pending.pop_back();
          commit_fn_(sig, x_val);
          ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
        } else {
          ++stats_.pulse_errors_onevent;
          prev_ev.value = x_val;
          prev_ev.is_error_x = true;
          ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
        }
        return true;
      }
    }
  }

  // Clean pulse (`width >= error`) or first pending transition.
  ScheduleTimedCommit(sig, t_new, new_val, now, false, false);
  return true;
}

void GlsTimingEngine::FlushEventsAtTime(StateBuffer& state, uint64_t now) {
  FlushSkewTimersAtTime(state, now);
  // 1. Deliver §31.9 delayed-wire events scheduled for `now`.
  if (const auto dit = delayed_wire_events_by_time_.find(now);
      dit != delayed_wire_events_by_time_.end()) {
    std::vector<DelayedWireEvent> evs = std::move(dit->second);
    delayed_wire_events_by_time_.erase(dit);
    for (const DelayedWireEvent& ev : evs) {
      commit_fn_(ev.delayed_sig, ev.value);
    }
  }

  // 2. Deliver module-path / interconnect / port-delay events scheduled for `now`.
  if (const auto tit = timed_deliveries_by_time_.find(now);
      tit != timed_deliveries_by_time_.end()) {
    std::vector<SignalId> sigs = std::move(tit->second);
    timed_deliveries_by_time_.erase(tit);
    for (SignalId sig : sigs) {
      auto qit = timed_queues_.find(sig.raw);
      if (qit == timed_queues_.end()) {
        continue;
      }
      TimedSignalQueue& tq = qit->second;
      std::optional<Logic4> deliver_val;
      size_t keep = 0;
      for (size_t i = 0; i < tq.pending.size(); ++i) {
        if (tq.pending[i].deliver_time <= now) {
          deliver_val = tq.pending[i].value;
        } else {
          if (keep != i) {
            tq.pending[keep] = std::move(tq.pending[i]);
          }
          ++keep;
        }
      }
      tq.pending.resize(keep);
      if (deliver_val.has_value()) {
        commit_fn_(sig, *deliver_val);
      }
    }
  }
}

void GlsTimingEngine::OnSignalChanged(StateBuffer& state, SignalId sig, const Logic4& old_val,
                                      const Logic4& new_val, uint64_t now) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return;
  }
  const Bit4 old_b = old_val.Width() > 0u ? old_val.Bit(0) : Bit4::kX;
  const Bit4 new_b = new_val.Width() > 0u ? new_val.Bit(0) : Bit4::kX;
  last_sig_change_time_[sig.Index()] = now;
  last_sig_old_bit_[sig.Index()] = old_b;
  last_sig_new_bit_[sig.Index()] = new_b;

  // 1. Propagate §31.9 delayed signals (`delayed_ref`, `delayed_data`) via transport delay.
  if (sig.Index() < delayed_links_by_orig_.size()) {
    for (size_t li : delayed_links_by_orig_[sig.Index()]) {
      const DelayedWireLink& link = delayed_links_[li];
      if (link.delay_ticks == 0u) {
        commit_fn_(link.delayed_sig, new_val);
      } else {
        const uint64_t deliver_t = now + link.delay_ticks;
        delayed_wire_events_by_time_[deliver_t].push_back(
            DelayedWireEvent{.delayed_sig = link.delayed_sig, .value = new_val});
        wake_fn_(deliver_t);
      }
    }
  }

  // 2. Evaluate sensitive UDP instances (including sequential notifier `*` / `?` rows).
  if (sig.Index() < udp_by_input_sig_.size()) {
    for (const auto& [udp_idx, input_pos] : udp_by_input_sig_[sig.Index()]) {
      EvalUdpInstance(udp_idx, state, input_pos, old_b, new_b, now);
    }
  }

  // 3. Evaluate IEEE 1800-2023 §31 system timing checks (unless globally disabled).
  if (disable_timing_checks_) {
    return;
  }

  const bool any_bit_changed = !LogicExactEq(old_val, new_val);
  auto matches_sig_edge = [&](ir::GlsEdgeKind edge) noexcept -> bool {
    if (edge == ir::GlsEdgeKind::kAny) {
      return any_bit_changed;
    }
    return MatchesGlsEdge(edge, old_b, new_b);
  };

  if (sig.Index() < checks_by_ref_sig_.size()) {
    for (size_t ti : checks_by_ref_sig_[sig.Index()]) {
      const RuntimeTimingCheck& tc = timing_checks_[ti];
      if (matches_sig_edge(tc.ir.ref_edge)) {
        EvaluateTimingCheckOnRef(ti, state, now);
      } else if ((tc.ir.kind == ir::TimingCheckKind::kWidth ||
                  tc.ir.kind == ir::TimingCheckKind::kNoChange) &&
                 MatchesOppositeGlsEdge(tc.ir.ref_edge, old_b, new_b)) {
        EvaluateTimingCheckOnRefOpp(ti, state, now);
      }
    }
  }

  if (sig.Index() < checks_by_data_sig_.size()) {
    for (size_t ti : checks_by_data_sig_[sig.Index()]) {
      const RuntimeTimingCheck& tc = timing_checks_[ti];
      if (matches_sig_edge(tc.ir.data_edge)) {
        EvaluateTimingCheckOnData(ti, state, now);
      }
    }
  }
}

}  // namespace svpp::sim
