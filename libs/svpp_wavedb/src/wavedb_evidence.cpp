// =============================================================================
// libs/svpp_wavedb/src/wavedb_evidence.cpp — Five `svpp.evidence/1` Seams
// =============================================================================
//
// @file wavedb_evidence.cpp
// @brief Implements `InspectState`, `ActiveDriverCone`, `FindXOrigin`,
//        `QueryWaveWindow`, and `DiffTraces` over `WaveDb`.
//
// Invariants:
//   - Shared `FindPowerCause()` and `CollectSignalLoads()` helpers serve both
//     `ActiveDriverCone()` and `FindXOrigin()`.
//   - IEEE 1735 `ip_protected_hidden` / `ip_debug_hidden` guards are enforced
//     across all five seams, including `QueryWaveWindow` and `DiffTraces`.
//   - `DiffTraces()` sets `first_divergence_time` (and `truncated`) whenever a
//     `missing_signal` diff exists so missing signals never report as matching.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <queue>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "wavedb_internal.hpp"

namespace svpp::wavedb {

namespace {

const sim::PowerDomainEvent* FindPowerCause(const std::vector<sim::PowerDomainEvent>& power_events,
                                            SignalId sid, std::string_view sig_path,
                                            uint64_t t_change, bool allow_earlier) {
  const sim::PowerDomainEvent* fallback = nullptr;
  for (const sim::PowerDomainEvent& ev : std::views::reverse(power_events)) {
    if (ev.time > t_change) {
      continue;
    }
    if (ev.kind != sim::LpDomainEventKind::kEnterCorrupt &&
        ev.kind != sim::LpDomainEventKind::kRetentionHazard &&
        ev.kind != sim::LpDomainEventKind::kSramDisturb) {
      continue;
    }
    const bool sig_match =
        std::ranges::find(ev.affected_signals, sid) != ev.affected_signals.end() ||
        std::ranges::find(ev.affected_paths, sig_path) != ev.affected_paths.end();
    if (!sig_match) {
      continue;
    }
    if (ev.time == t_change) {
      return &ev;
    }
    if (allow_earlier && fallback == nullptr) {
      fallback = &ev;
    }
  }
  return fallback;
}

template <typename ProcessMetaVec>
void CollectSignalLoads(SignalId sid, const std::vector<std::vector<ProcessId>>& readers_of_signal,
                        const ProcessMetaVec& process_meta,
                        const std::vector<WaveSignalRecord>& signals,
                        std::vector<std::string>& out_loads) {
  if (sid.Index() >= readers_of_signal.size()) {
    return;
  }
  for (ProcessId lpid : readers_of_signal[sid.Index()]) {
    if (lpid.Index() >= process_meta.size()) {
      continue;
    }
    for (SignalId out_sid : process_meta[lpid.Index()].write_signals) {
      if (out_sid != sid && out_sid.Index() < signals.size() &&
          !signals[out_sid.Index()].ip_debug_hidden) {
        const std::string& lp = signals[out_sid.Index()].path;
        if (std::ranges::find(out_loads, lp) == out_loads.end()) {
          out_loads.push_back(lp);
        }
      }
    }
  }
}

}  // namespace

EvidencePacket WaveDb::InspectState(uint64_t time, std::string_view glob_pattern,
                                    size_t max_signals) const {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kInspectState;
  pkt.query_time = time;
  pkt.query = std::string(glob_pattern);

  std::vector<SignalId> matched;
  for (const WaveSignalRecord& rec : signals_) {
    if (rec.ip_protected_hidden) {
      continue;
    }
    if (MatchGlob(glob_pattern, rec.path)) {
      matched.push_back(rec.id);
    }
  }
  pkt.total_matched = matched.size();
  pkt.wavedb_truncated = truncated_;
  pkt.wavedb_dropped_transitions = dropped_transitions_;
  pkt.truncated = matched.size() > max_signals || truncated_;

  for (size_t i = 0; i < std::min(matched.size(), max_signals); ++i) {
    const WaveSignalRecord& rec = signals_[matched[i].Index()];
    const auto tv = ValueAt(rec.id, time);
    const Logic4 val = tv.has_value() ? tv->value : Logic4::AllX(rec.width, rec.is_signed);
    InspectSignalEntry e;
    e.path = rec.path;
    e.width = rec.width;
    e.value = detail::FormatSvValue(val);
    if (rec.width > 1u) {
      e.hex = val.FormatCompactSv();
    }
    detail::AnalyzeXz(val, e.has_x, e.has_z, e.xz_bit_count, e.xz_bits);
    e.forced = tv.has_value() && tv->forced;
    e.sample_time = tv.has_value() ? tv->time : 0u;
    pkt.signals.push_back(std::move(e));
  }
  pkt.summary = fmt::format("inspected {}/{} signals matching '{}' at t={}", pkt.signals.size(),
                            pkt.total_matched, glob_pattern, time);
  return pkt;
}

EvidencePacket WaveDb::ActiveDriverCone(std::string_view signal_path, uint64_t time,
                                        uint32_t max_depth) const {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kActiveDriverCone;
  pkt.query_time = time;
  pkt.query = std::string(signal_path);
  pkt.wavedb_truncated = truncated_;
  pkt.wavedb_dropped_transitions = dropped_transitions_;
  if (truncated_) {
    pkt.truncated = true;
  }

  const auto root = FindSignal(signal_path);
  if (!root.has_value() || signals_[root->Index()].ip_debug_hidden) {
    pkt.summary = root.has_value() ? "signal access denied by IEEE 1735 protection rights"
                                   : fmt::format("signal '{}' not found", signal_path);
    return pkt;
  }

  std::unordered_set<size_t> visited;
  std::queue<std::pair<SignalId, uint32_t>> bfs;
  bfs.emplace(*root, 0u);
  visited.insert(root->Index());

  while (!bfs.empty()) {
    const auto [sid, depth] = bfs.front();
    bfs.pop();
    const WaveSignalRecord& rec = signals_[sid.Index()];
    const auto tv = ValueAt(sid, time);

    DriverConeNode node;
    node.signal = rec.path;
    node.depth = depth;
    node.value = tv.has_value() ? detail::FormatSvValue(tv->value) : "unknown";
    node.last_change_time = tv.has_value() ? tv->time : 0u;

    const bool had_explicit_driver = tv.has_value() && tv->driver.IsValid();
    if (!had_explicit_driver && tv.has_value()) {
      if (const auto* pev =
              FindPowerCause(power_events_, sid, rec.path, node.last_change_time, true);
          pev != nullptr) {
        node.power_domain = pev->domain;
        node.power_cause =
            fmt::format("{}: {}", sim::LpDomainEventKindName(pev->kind), pev->detail);
      }
    }

    ProcessId drv = tv.has_value() ? tv->driver : ProcessId::Invalid();
    if (!drv.IsValid() && !node.power_domain.has_value() &&
        sid.Index() < writers_of_signal_.size() && !writers_of_signal_[sid.Index()].empty()) {
      drv = writers_of_signal_[sid.Index()][0];
    }
    node.driver_process = drv;

    if (drv.IsValid() && drv.Index() < process_meta_.size()) {
      const ProcessMeta& pm = process_meta_[drv.Index()];
      node.source_loc = rec.ip_debug_hidden ? "<protected>" : pm.source_loc;
      node.branches = BranchesForProcessAt(drv, node.last_change_time);
      for (SignalId in_sid : pm.read_signals) {
        if (in_sid.Index() < signals_.size() && !signals_[in_sid.Index()].ip_debug_hidden) {
          node.inputs.push_back(signals_[in_sid.Index()].path);
          if (depth + 1u <= max_depth && visited.insert(in_sid.Index()).second) {
            bfs.emplace(in_sid, depth + 1u);
          }
        }
      }
    }
    CollectSignalLoads(sid, readers_of_signal_, process_meta_, signals_, node.loads);
    pkt.cone.push_back(std::move(node));
  }

  pkt.summary = fmt::format("driver cone for '{}' at t={} ({} nodes, max_depth={})", signal_path,
                            time, pkt.cone.size(), max_depth);
  return pkt;
}

EvidencePacket WaveDb::FindXOrigin(std::string_view signal_path, uint64_t time,
                                   uint32_t max_depth) const {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kFindXOrigin;
  pkt.query_time = time;
  pkt.query = std::string(signal_path);
  pkt.wavedb_truncated = truncated_;
  pkt.wavedb_dropped_transitions = dropped_transitions_;
  if (truncated_) {
    pkt.truncated = true;
  }

  const auto root = FindSignal(signal_path);
  if (!root.has_value() || signals_[root->Index()].ip_debug_hidden) {
    pkt.summary = root.has_value() ? "X-origin trace denied by IEEE 1735 protection rights"
                                   : fmt::format("signal '{}' not found", signal_path);
    return pkt;
  }

  auto find_x_entry = [&](SignalId sid, uint64_t limit_time) -> std::optional<WaveTransition> {
    const auto& tx = signals_[sid.Index()].transitions;
    std::optional<WaveTransition> entry;
    std::optional<uint64_t> seen_time;
    for (const WaveTransition& w : std::views::reverse(tx)) {
      if (w.time > limit_time) {
        continue;
      }
      if (seen_time.has_value() && w.time == *seen_time) {
        continue;
      }
      seen_time = w.time;
      if (w.value.HasX()) {
        entry = w;
      } else {
        break;
      }
    }
    return entry;
  };

  auto cur_entry = find_x_entry(*root, time);
  if (!cur_entry.has_value()) {
    pkt.summary = fmt::format("signal '{}' has no X bits at t={}", signal_path, time);
    return pkt;
  }

  SignalId cur_sig = *root;
  uint64_t cur_time = cur_entry->time;
  std::unordered_set<size_t> visited;

  for (uint32_t depth = 0; depth <= max_depth; ++depth) {
    visited.insert(cur_sig.Index());
    const WaveSignalRecord& rec = signals_[cur_sig.Index()];

    DriverConeNode node;
    node.signal = rec.path;
    node.depth = depth;
    node.value = detail::FormatSvValue(cur_entry->value);
    node.last_change_time = cur_time;

    const sim::PowerDomainEvent* power_ev =
        !cur_entry->driver.IsValid()
            ? FindPowerCause(power_events_, cur_sig, rec.path, cur_time, true)
            : nullptr;
    if (power_ev != nullptr) {
      node.power_domain = power_ev->domain;
      node.power_cause =
          fmt::format("{}: {}", sim::LpDomainEventKindName(power_ev->kind), power_ev->detail);
    }

    ProcessId drv = cur_entry->driver;
    if (!drv.IsValid() && power_ev == nullptr && cur_sig.Index() < writers_of_signal_.size() &&
        !writers_of_signal_[cur_sig.Index()].empty()) {
      drv = writers_of_signal_[cur_sig.Index()][0];
    }
    node.driver_process = drv;

    std::optional<SignalId> next_x_input;
    std::optional<WaveTransition> next_x_entry;

    if (power_ev == nullptr && drv.IsValid() && drv.Index() < process_meta_.size()) {
      const ProcessMeta& pm = process_meta_[drv.Index()];
      node.source_loc = rec.ip_debug_hidden ? "<protected>" : pm.source_loc;
      node.branches = BranchesForProcessAt(drv, node.last_change_time);
      for (SignalId in_sid : pm.read_signals) {
        if (in_sid.Index() >= signals_.size() || signals_[in_sid.Index()].ip_debug_hidden) {
          continue;
        }
        node.inputs.push_back(signals_[in_sid.Index()].path);
        if (visited.contains(in_sid.Index())) {
          continue;
        }
        if (auto in_entry = find_x_entry(in_sid, cur_time); in_entry.has_value()) {
          const bool earlier =
              !next_x_entry.has_value() || in_entry->time < next_x_entry->time ||
              (in_entry->time == next_x_entry->time && in_entry->delta <= next_x_entry->delta);
          if (earlier) {
            next_x_input = in_sid;
            next_x_entry = in_entry;
          }
        }
      }
    }
    CollectSignalLoads(cur_sig, readers_of_signal_, process_meta_, signals_, node.loads);

    pkt.x_origin_signal = rec.path;
    pkt.x_origin_time = cur_time;
    if (!node.source_loc.empty()) {
      pkt.x_origin_loc = node.source_loc;
    }
    if (power_ev != nullptr) {
      for (size_t k = 0;
           k < power_ev->affected_signals.size() && k < power_ev->affected_paths.size(); ++k) {
        if (power_ev->affected_signals[k] == cur_sig && !power_ev->affected_paths[k].empty()) {
          pkt.x_origin_signal = power_ev->affected_paths[k];
          node.signal = power_ev->affected_paths[k];
          break;
        }
      }
      pkt.x_origin_power_domain = power_ev->domain;
      pkt.x_origin_power_event = std::string(sim::LpDomainEventKindName(power_ev->kind));
      pkt.x_origin_power_detail = power_ev->detail;
    }
    pkt.cone.push_back(std::move(node));

    if (!next_x_input.has_value()) {
      break;
    }
    cur_sig = *next_x_input;
    cur_entry = next_x_entry;
    cur_time = cur_entry->time;
  }

  if (pkt.x_origin_power_domain.has_value()) {
    pkt.summary =
        fmt::format("earliest X origin for '{}' traces to '{}' at t={} (UPF {} on domain '{}': {})",
                    signal_path, pkt.x_origin_signal.value_or(""), pkt.x_origin_time.value_or(0),
                    pkt.x_origin_power_event.value_or("ENTER_CORRUPT"), *pkt.x_origin_power_domain,
                    pkt.x_origin_power_detail.value_or(""));
  } else {
    pkt.summary = fmt::format("earliest X origin for '{}' traces to '{}' at t={}", signal_path,
                              pkt.x_origin_signal.value_or(""), pkt.x_origin_time.value_or(0));
  }
  return pkt;
}

EvidencePacket WaveDb::QueryWaveWindow(std::string_view glob_pattern, uint64_t t_start,
                                       uint64_t t_end, size_t max_transitions) const {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kQueryWaveWindow;
  pkt.query_time = t_start;
  pkt.query = fmt::format("{} [{},{}]", glob_pattern, t_start, t_end);
  pkt.wavedb_truncated = truncated_;
  pkt.wavedb_dropped_transitions = dropped_transitions_;
  if (truncated_) {
    pkt.truncated = true;
  }

  for (const WaveSignalRecord& rec : signals_) {
    if (rec.ip_protected_hidden || !MatchGlob(glob_pattern, rec.path)) {
      continue;
    }
    WindowSignalSeries ser;
    ser.path = rec.path;
    ser.width = rec.width;
    for (const WaveTransition& w : rec.transitions) {
      if (w.time < t_start || w.time > t_end) {
        continue;
      }
      ++ser.total_transitions;
      if (ser.samples.size() < max_transitions) {
        ser.samples.push_back(WindowSignalSeries::Sample{
            .time = w.time,
            .delta = w.delta,
            .value = detail::FormatSvValue(w.value),
            .has_x = w.value.HasX(),
        });
      } else {
        pkt.truncated = true;
      }
    }
    pkt.series.push_back(std::move(ser));
  }
  pkt.summary = fmt::format("window [{},{}] matched {} signals for '{}'", t_start, t_end,
                            pkt.series.size(), glob_pattern);
  return pkt;
}

EvidencePacket WaveDb::DiffTraces(const WaveDb& lhs, const WaveDb& rhs,
                                  std::string_view glob_pattern, size_t max_diffs) {
  EvidencePacket pkt;
  pkt.kind = EvidenceKind::kDiffTraces;
  pkt.query = std::string(glob_pattern);
  pkt.wavedb_truncated = lhs.truncated_ || rhs.truncated_;
  pkt.wavedb_dropped_transitions = lhs.dropped_transitions_ + rhs.dropped_transitions_;
  if (pkt.wavedb_truncated) {
    pkt.truncated = true;
  }

  std::set<std::string> all_paths;
  for (const WaveSignalRecord& s : lhs.signals_) {
    if (!s.ip_protected_hidden && MatchGlob(glob_pattern, s.path)) {
      all_paths.insert(s.path);
    }
  }
  for (const WaveSignalRecord& s : rhs.signals_) {
    if (!s.ip_protected_hidden && MatchGlob(glob_pattern, s.path)) {
      all_paths.insert(s.path);
    }
  }

  for (const std::string& path : all_paths) {
    const auto lid = lhs.FindSignal(path);
    const auto rid = rhs.FindSignal(path);
    const bool lhs_visible = lid.has_value() && !lhs.signals_[lid->Index()].ip_protected_hidden;
    const bool rhs_visible = rid.has_value() && !rhs.signals_[rid->Index()].ip_protected_hidden;
    if (!lhs_visible || !rhs_visible) {
      if (!pkt.first_divergence_time.has_value() || 0u < *pkt.first_divergence_time) {
        pkt.first_divergence_time = 0u;
      }
      if (pkt.diffs.size() < max_diffs) {
        pkt.diffs.push_back(TraceDiffEntry{
            .path = path,
            .time = 0,
            .lhs_value = lhs_visible ? "present" : "missing",
            .rhs_value = rhs_visible ? "present" : "missing",
            .classification = "missing_signal",
        });
      } else {
        pkt.truncated = true;
      }
      continue;
    }

    std::set<uint64_t> times;
    for (const WaveTransition& w : lhs.signals_[lid->Index()].transitions) {
      times.insert(w.time);
    }
    for (const WaveTransition& w : rhs.signals_[rid->Index()].transitions) {
      times.insert(w.time);
    }

    for (uint64_t t : times) {
      const auto lv = lhs.ValueAt(*lid, t);
      const auto rv = rhs.ValueAt(*rid, t);
      const std::string ls = lv.has_value() ? detail::FormatSvValue(lv->value) : "none";
      const std::string rs = rv.has_value() ? detail::FormatSvValue(rv->value) : "none";
      if (ls != rs) {
        if (!pkt.first_divergence_time.has_value() || t < *pkt.first_divergence_time) {
          pkt.first_divergence_time = t;
        }
        if (pkt.diffs.size() < max_diffs) {
          const bool either_x =
              (lv.has_value() && lv->value.HasX()) || (rv.has_value() && rv->value.HasX());
          pkt.diffs.push_back(TraceDiffEntry{
              .path = path,
              .time = t,
              .lhs_value = ls,
              .rhs_value = rs,
              .classification = either_x ? "x_mismatch" : "value_mismatch",
          });
        } else {
          pkt.truncated = true;
        }
        break;  // Report first divergence per signal.
      }
    }
  }

  std::ranges::sort(pkt.diffs, [](const TraceDiffEntry& a, const TraceDiffEntry& b) {
    if (a.time != b.time) {
      return a.time < b.time;
    }
    return a.path < b.path;
  });

  if (pkt.first_divergence_time.has_value()) {
    pkt.query_time = *pkt.first_divergence_time;
    pkt.summary = fmt::format("{} signal divergence(s); first t_div={}", pkt.diffs.size(),
                              *pkt.first_divergence_time);
  } else {
    pkt.summary = fmt::format("traces match across {} signal(s)", all_paths.size());
  }
  return pkt;
}

}  // namespace svpp::wavedb
