// =============================================================================
// code_coverage_rollup.cpp — Report Assembly, Summaries & Per-Module Rollup
// =============================================================================

/// @file code_coverage_rollup.cpp
/// @brief Builds deterministic `CodeCoverageReport` snapshots from lock-free
///        runtime counters and recomputes top-level + per-module union rollup
///        summaries across Line, Branch, Condition, MC/DC, Toggle, and FSM.
///
/// Rollup Invariants:
///   - Per-module union rollup aggregates identical coverable items across all
///     instances of each `module_name` (summing hits, unioning MC/DC truth-table
///     rows, and clearing `excluded` whenever any participating instance leaves
///     an item unexcluded — independent of instance iteration order).
///   - Excluded items are counted in `*.excluded` and omitted from `*.total` /
///     `*.covered` for both top-level and per-module summaries (including
///     `condition_summary.excluded` and `mcdc_summary.excluded`).
///   - `overall_pct` is the arithmetic mean of active metric categories whose
///     non-excluded `total > 0`.

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>

#include "code_coverage_internal.hpp"
#include "svpp/sim/code_coverage.hpp"

namespace svpp::sim {

namespace {

// Computes arithmetic mean across active metric categories (`total > 0`).
[[nodiscard]] double ComputeOverallPct(const CodeCovMetricSummary& line,
                                       const CodeCovMetricSummary& branch,
                                       const CodeCovMetricSummary& cond,
                                       const CodeCovMetricSummary& mcdc,
                                       const CodeCovMetricSummary& toggle,
                                       const CodeCovMetricSummary& fsm_state,
                                       const CodeCovMetricSummary& fsm_trans) noexcept {
  double pct_sum = 0.0;
  uint32_t active_metrics = 0u;
  for (const CodeCovMetricSummary* ms :
       {&line, &branch, &cond, &mcdc, &toggle, &fsm_state, &fsm_trans}) {
    if (ms->total > 0u) {
      pct_sum += ms->pct;
      ++active_metrics;
    }
  }
  return (active_metrics > 0u) ? (pct_sum / static_cast<double>(active_metrics)) : 0.0;
}

// Per-module union accumulator collecting instance-normalized items keyed by
// source/relative coordinates so multi-instance hits combine cleanly.
struct ModuleRollupAccum {
  std::set<std::string> instances;
  std::map<std::pair<std::string, uint32_t>, std::pair<uint64_t, bool>> lines;
  std::map<std::tuple<std::string, uint32_t, std::string, uint32_t>, std::pair<uint64_t, bool>>
      branches;
  std::map<std::tuple<std::string, uint32_t, std::string>, ConditionCovItem> conds;
  std::map<std::pair<std::string, uint32_t>, ToggleBitCov> toggles;
  std::map<std::pair<std::string, uint64_t>, std::pair<uint64_t, bool>> fsm_states;
  std::map<std::tuple<std::string, uint64_t, uint64_t>, std::pair<uint64_t, bool>> fsm_trans;
};

void AccumulateModuleRollups(const CodeCoverageReport& rep,
                             std::map<std::string, ModuleRollupAccum>& by_mod) {
  // Lines: use explicit find/emplace so an uncovered non-excluded line in one
  // instance (`hits == 0, excluded == false`) is never overwritten to excluded
  // when a later instance excludes the same `(file, line)`.
  for (const LineCovItem& l : rep.lines) {
    if (l.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[l.module_name];
    if (!l.scope.empty()) {
      m.instances.insert(l.scope);
    }
    const auto key = std::make_pair(l.file, l.line);
    if (const auto it = m.lines.find(key); it == m.lines.end()) {
      m.lines.emplace(key, std::make_pair(l.hits, l.excluded));
    } else {
      it->second.first += l.hits;
      it->second.second = it->second.second && l.excluded;
    }
  }

  for (const BranchCovItem& b : rep.branches) {
    if (b.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[b.module_name];
    if (!b.scope.empty()) {
      m.instances.insert(b.scope);
    }
    for (const BranchArmCov& a : b.arms) {
      const auto key = std::make_tuple(b.file, b.line, b.kind, a.index);
      if (const auto it = m.branches.find(key); it == m.branches.end()) {
        m.branches.emplace(key, std::make_pair(a.hits, a.excluded));
      } else {
        it->second.first += a.hits;
        it->second.second = it->second.second && a.excluded;
      }
    }
  }

  for (const ConditionCovItem& c : rep.conditions) {
    if (c.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[c.module_name];
    if (!c.scope.empty()) {
      m.instances.insert(c.scope);
    }
    const auto key = std::make_tuple(c.file, c.line, c.expr);
    if (const auto it = m.conds.find(key); it == m.conds.end()) {
      m.conds.emplace(key, c);
    } else {
      ConditionCovItem& dst = it->second;
      for (size_t i = 0; i < std::min(dst.atoms.size(), c.atoms.size()); ++i) {
        dst.atoms[i].true_hits += c.atoms[i].true_hits;
        dst.atoms[i].false_hits += c.atoms[i].false_hits;
        dst.atoms[i].excluded = dst.atoms[i].excluded && c.atoms[i].excluded;
      }
      for (const ConditionEvalRow& r : c.eval_rows) {
        bool merged = false;
        for (ConditionEvalRow& dr : dst.eval_rows) {
          if (dr.bits == r.bits && dr.mask == r.mask && dr.decision == r.decision) {
            dr.hits += r.hits;
            merged = true;
            break;
          }
        }
        if (!merged) {
          dst.eval_rows.push_back(r);
        }
      }
    }
  }

  for (const ToggleSignalCov& ts : rep.toggles) {
    if (ts.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[ts.module_name];
    if (!ts.scope.empty()) {
      m.instances.insert(ts.scope);
    }
    const std::string rel = detail::StripScopePrefix(ts.full_path, ts.scope);
    for (const ToggleBitCov& tb : ts.bits) {
      const auto key = std::make_pair(rel, tb.bit);
      if (const auto it = m.toggles.find(key); it == m.toggles.end()) {
        m.toggles.emplace(key, tb);
      } else {
        it->second.rise_01 += tb.rise_01;
        it->second.fall_10 += tb.fall_10;
        it->second.to_x += tb.to_x;
        it->second.from_x += tb.from_x;
        it->second.to_z += tb.to_z;
        it->second.from_z += tb.from_z;
        it->second.excluded_01 = it->second.excluded_01 && tb.excluded_01;
        it->second.excluded_10 = it->second.excluded_10 && tb.excluded_10;
      }
    }
  }

  for (const FsmCovItem& fi : rep.fsms) {
    if (fi.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[fi.module_name];
    if (!fi.scope.empty()) {
      m.instances.insert(fi.scope);
    }
    const std::string rel = detail::StripScopePrefix(fi.full_path, fi.scope);
    for (const FsmStateCov& s : fi.states) {
      const auto key = std::make_pair(rel, s.value);
      if (const auto it = m.fsm_states.find(key); it == m.fsm_states.end()) {
        m.fsm_states.emplace(key, std::make_pair(s.hits, s.excluded));
      } else {
        it->second.first += s.hits;
        it->second.second = it->second.second && s.excluded;
      }
    }
    for (const FsmTransitionCov& tr : fi.transitions) {
      const auto key = std::make_tuple(rel, tr.from_val, tr.to_val);
      if (const auto it = m.fsm_trans.find(key); it == m.fsm_trans.end()) {
        m.fsm_trans.emplace(key, std::make_pair(tr.hits, tr.excluded));
      } else {
        it->second.first += tr.hits;
        it->second.second = it->second.second && tr.excluded;
      }
    }
  }
}

[[nodiscard]] ModuleCodeCovSummary FinalizeModuleSummary(const std::string& mname,
                                                         ModuleRollupAccum& ma,
                                                         bool strict_2state_toggle) {
  ModuleCodeCovSummary ms;
  ms.module_name = mname;
  ms.instance_count = static_cast<uint32_t>(std::max<size_t>(1u, ma.instances.size()));

  for (const auto& [k, v] : ma.lines) {
    (void)k;
    if (v.second) {
      ++ms.line_summary.excluded;
    } else {
      ++ms.line_summary.total;
      if (v.first > 0u) {
        ++ms.line_summary.covered;
      }
    }
  }
  ms.line_summary.pct = detail::ComputeCovPct(ms.line_summary.covered, ms.line_summary.total);

  for (const auto& [k, v] : ma.branches) {
    (void)k;
    if (v.second) {
      ++ms.branch_summary.excluded;
    } else {
      ++ms.branch_summary.total;
      if (v.first > 0u) {
        ++ms.branch_summary.covered;
      }
    }
  }
  ms.branch_summary.pct = detail::ComputeCovPct(ms.branch_summary.covered, ms.branch_summary.total);

  for (auto& [k, ci] : ma.conds) {
    (void)k;
    ComputeMcdcCoverage(ci);
    ms.condition_summary.covered += ci.covered_cond_bins;
    ms.condition_summary.total += ci.total_cond_bins;
    ms.mcdc_summary.covered += ci.covered_mcdc_atoms;
    ms.mcdc_summary.total += ci.total_mcdc_atoms;
    for (const ConditionAtomCov& a : ci.atoms) {
      if (a.excluded) {
        ms.condition_summary.excluded += 2u;
        ++ms.mcdc_summary.excluded;
      }
    }
  }
  ms.condition_summary.pct =
      detail::ComputeCovPct(ms.condition_summary.covered, ms.condition_summary.total);
  ms.mcdc_summary.pct = detail::ComputeCovPct(ms.mcdc_summary.covered, ms.mcdc_summary.total);

  for (const auto& [k, tb] : ma.toggles) {
    (void)k;
    if (tb.excluded_01) {
      ++ms.toggle_summary.excluded;
    } else {
      ++ms.toggle_summary.total;
      if (tb.rise_01 > 0u) {
        ++ms.toggle_summary.covered;
      }
    }
    if (tb.excluded_10) {
      ++ms.toggle_summary.excluded;
    } else {
      ++ms.toggle_summary.total;
      if (tb.fall_10 > 0u) {
        ++ms.toggle_summary.covered;
      }
    }
    if (!strict_2state_toggle) {
      ms.toggle_summary.total += 4u;
      if (tb.to_x > 0u) {
        ++ms.toggle_summary.covered;
      }
      if (tb.from_x > 0u) {
        ++ms.toggle_summary.covered;
      }
      if (tb.to_z > 0u) {
        ++ms.toggle_summary.covered;
      }
      if (tb.from_z > 0u) {
        ++ms.toggle_summary.covered;
      }
    }
  }
  ms.toggle_summary.pct = detail::ComputeCovPct(ms.toggle_summary.covered, ms.toggle_summary.total);

  for (const auto& [k, v] : ma.fsm_states) {
    (void)k;
    if (v.second) {
      ++ms.fsm_state_summary.excluded;
    } else {
      ++ms.fsm_state_summary.total;
      if (v.first > 0u) {
        ++ms.fsm_state_summary.covered;
      }
    }
  }
  ms.fsm_state_summary.pct =
      detail::ComputeCovPct(ms.fsm_state_summary.covered, ms.fsm_state_summary.total);

  for (const auto& [k, v] : ma.fsm_trans) {
    (void)k;
    if (v.second) {
      ++ms.fsm_transition_summary.excluded;
    } else {
      ++ms.fsm_transition_summary.total;
      if (v.first > 0u) {
        ++ms.fsm_transition_summary.covered;
      }
    }
  }
  ms.fsm_transition_summary.pct =
      detail::ComputeCovPct(ms.fsm_transition_summary.covered, ms.fsm_transition_summary.total);

  ms.overall_pct =
      ComputeOverallPct(ms.line_summary, ms.branch_summary, ms.condition_summary, ms.mcdc_summary,
                        ms.toggle_summary, ms.fsm_state_summary, ms.fsm_transition_summary);
  return ms;
}

}  // namespace

CodeCoverageReport CodeCoverageCollector::BuildReport() const {
  CodeCoverageReport rep;
  rep.strict_2state_toggle = options_.strict_2state_toggle;

  // 1. Line coverage
  rep.lines.reserve(lines_.size());
  for (const LineMeta& lm : lines_) {
    const uint64_t h = counters_[lm.counter_idx].load(std::memory_order_relaxed);
    rep.lines.push_back(LineCovItem{
        .file_id = lm.file_id,
        .file = ResolveFileName(lm.file_id),
        .line = lm.line,
        .scope = lm.scope,
        .module_name = lm.module_name,
        .hits = h,
    });
  }
  std::ranges::sort(rep.lines, [](const LineCovItem& a, const LineCovItem& b) {
    if (a.file != b.file) {
      return a.file < b.file;
    }
    if (a.line != b.line) {
      return a.line < b.line;
    }
    return a.scope < b.scope;
  });

  // 2. Branch coverage
  rep.branches.reserve(branches_.size());
  for (const BranchMeta& bm : branches_) {
    BranchCovItem bi;
    bi.file_id = bm.file_id;
    bi.file = ResolveFileName(bm.file_id);
    bi.line = bm.line;
    bi.scope = bm.scope;
    bi.module_name = bm.module_name;
    bi.kind = bm.kind;
    bi.condition = bm.condition;
    bi.arms.reserve(bm.arms.size());
    for (const BranchArmMeta& am : bm.arms) {
      const uint64_t h = counters_[am.counter_idx].load(std::memory_order_relaxed);
      bi.arms.push_back(BranchArmCov{.index = am.index, .label = am.label, .hits = h});
    }
    rep.branches.push_back(std::move(bi));
  }

  // 3. Condition & MC/DC coverage
  rep.conditions.reserve(conditions_.size());
  for (const ConditionSiteMeta& cm : conditions_) {
    ConditionCovItem ci;
    ci.file_id = cm.file_id;
    ci.file = ResolveFileName(cm.file_id);
    ci.line = cm.line;
    ci.scope = cm.scope;
    ci.module_name = cm.module_name;
    ci.kind = cm.kind;
    ci.expr = cm.expr;
    ci.atoms.reserve(cm.atoms.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(cm.atoms.size()); ++i) {
      ci.atoms.push_back(ConditionAtomCov{
          .index = i,
          .expr = cm.atoms[i].expr,
          .true_hits = counters_[cm.atoms[i].true_counter_idx].load(std::memory_order_relaxed),
          .false_hits = counters_[cm.atoms[i].false_counter_idx].load(std::memory_order_relaxed),
      });
    }
    for (const CondRowSlot& slot : cm.row_table) {
      const uint64_t k = slot.key.load(std::memory_order_acquire);
      if (k == 0u) {
        continue;
      }
      const uint64_t cnt = slot.count.load(std::memory_order_relaxed);
      if (cnt == 0u) {
        continue;
      }
      ci.eval_rows.push_back(ConditionEvalRow{
          .bits = static_cast<uint32_t>(k & 0xFFFULL),
          .mask = static_cast<uint32_t>((k >> 12u) & 0xFFFULL),
          .decision = ((k >> 24u) & 1ULL) != 0u,
          .hits = cnt,
      });
    }
    {
      std::lock_guard<std::mutex> lk(cm.overflow_mu);
      for (const auto& [k, cnt] : cm.overflow_rows) {
        if (k == 0u || cnt == 0u) {
          continue;
        }
        ci.eval_rows.push_back(ConditionEvalRow{
            .bits = static_cast<uint32_t>(k & 0xFFFULL),
            .mask = static_cast<uint32_t>((k >> 12u) & 0xFFFULL),
            .decision = ((k >> 24u) & 1ULL) != 0u,
            .hits = cnt,
        });
      }
    }
    std::ranges::sort(ci.eval_rows, [](const ConditionEvalRow& a, const ConditionEvalRow& b) {
      if (a.mask != b.mask) {
        return a.mask < b.mask;
      }
      if (a.bits != b.bits) {
        return a.bits < b.bits;
      }
      return a.decision < b.decision;
    });
    rep.conditions.push_back(std::move(ci));
  }

  // 4. Toggle coverage
  rep.toggles.reserve(toggles_.size());
  for (const ToggleMeta& tm : toggles_) {
    ToggleSignalCov ts;
    ts.signal = tm.signal;
    ts.full_path = tm.full_path;
    ts.scope = tm.scope;
    ts.module_name = tm.module_name;
    ts.width = tm.width;
    ts.bits.reserve(tm.width);
    for (uint32_t b = 0; b < tm.width; ++b) {
      ts.bits.push_back(ToggleBitCov{
          .bit = b,
          .rise_01 = counters_[tm.rise_base_idx + b].load(std::memory_order_relaxed),
          .fall_10 = counters_[tm.fall_base_idx + b].load(std::memory_order_relaxed),
          .to_x = counters_[tm.to_x_base_idx + b].load(std::memory_order_relaxed),
          .from_x = counters_[tm.from_x_base_idx + b].load(std::memory_order_relaxed),
          .to_z = counters_[tm.to_z_base_idx + b].load(std::memory_order_relaxed),
          .from_z = counters_[tm.from_z_base_idx + b].load(std::memory_order_relaxed),
      });
    }
    rep.toggles.push_back(std::move(ts));
  }

  // 5. FSM coverage
  rep.fsms.reserve(fsms_.size());
  for (const FsmMeta& fm : fsms_) {
    FsmCovItem fi;
    fi.signal = fm.signal;
    fi.full_path = fm.full_path;
    fi.scope = fm.scope;
    fi.module_name = fm.module_name;
    for (const FsmStateMeta& sm : fm.states) {
      fi.states.push_back(FsmStateCov{
          .value = sm.value,
          .name = sm.name,
          .hits = counters_[sm.counter_idx].load(std::memory_order_relaxed),
      });
    }
    for (const FsmTransMeta& tm : fm.transitions) {
      fi.transitions.push_back(FsmTransitionCov{
          .from_val = tm.from_val,
          .to_val = tm.to_val,
          .from_name = tm.from_name,
          .to_name = tm.to_name,
          .hits = counters_[tm.counter_idx].load(std::memory_order_relaxed),
      });
    }
    rep.fsms.push_back(std::move(fi));
  }

  RecomputeCodeCoverageSummaries(rep);
  return rep;
}

void RecomputeCodeCoverageSummaries(CodeCoverageReport& rep) {
  rep.line_summary = {};
  rep.branch_summary = {};
  rep.condition_summary = {};
  rep.mcdc_summary = {};
  rep.toggle_summary = {};
  rep.fsm_state_summary = {};
  rep.fsm_transition_summary = {};

  // 1. Line summary
  for (const LineCovItem& l : rep.lines) {
    if (l.excluded) {
      ++rep.line_summary.excluded;
      continue;
    }
    ++rep.line_summary.total;
    if (l.hits > 0u) {
      ++rep.line_summary.covered;
    }
  }
  rep.line_summary.pct = detail::ComputeCovPct(rep.line_summary.covered, rep.line_summary.total);

  // 2. Branch summary
  for (const BranchCovItem& b : rep.branches) {
    for (const BranchArmCov& a : b.arms) {
      if (a.excluded) {
        ++rep.branch_summary.excluded;
        continue;
      }
      ++rep.branch_summary.total;
      if (a.hits > 0u) {
        ++rep.branch_summary.covered;
      }
    }
  }
  rep.branch_summary.pct =
      detail::ComputeCovPct(rep.branch_summary.covered, rep.branch_summary.total);

  // 3. Condition & MC/DC summary
  for (ConditionCovItem& c : rep.conditions) {
    ComputeMcdcCoverage(c);
    rep.condition_summary.covered += c.covered_cond_bins;
    rep.condition_summary.total += c.total_cond_bins;
    rep.mcdc_summary.covered += c.covered_mcdc_atoms;
    rep.mcdc_summary.total += c.total_mcdc_atoms;
    for (const ConditionAtomCov& a : c.atoms) {
      if (a.excluded) {
        rep.condition_summary.excluded += 2u;
        ++rep.mcdc_summary.excluded;
      }
    }
  }
  rep.condition_summary.pct =
      detail::ComputeCovPct(rep.condition_summary.covered, rep.condition_summary.total);
  rep.mcdc_summary.pct = detail::ComputeCovPct(rep.mcdc_summary.covered, rep.mcdc_summary.total);

  // 4. Toggle summary (2-state strict vs 4-state mode)
  for (ToggleSignalCov& ts : rep.toggles) {
    ts.covered_bins = 0u;
    ts.total_bins = 0u;
    ts.excluded_bins = 0u;
    for (const ToggleBitCov& tb : ts.bits) {
      if (tb.excluded_01) {
        ++ts.excluded_bins;
      } else {
        ++ts.total_bins;
        if (tb.rise_01 > 0u) {
          ++ts.covered_bins;
        }
      }
      if (tb.excluded_10) {
        ++ts.excluded_bins;
      } else {
        ++ts.total_bins;
        if (tb.fall_10 > 0u) {
          ++ts.covered_bins;
        }
      }
      if (!rep.strict_2state_toggle) {
        ts.total_bins += 4u;
        if (tb.to_x > 0u) {
          ++ts.covered_bins;
        }
        if (tb.from_x > 0u) {
          ++ts.covered_bins;
        }
        if (tb.to_z > 0u) {
          ++ts.covered_bins;
        }
        if (tb.from_z > 0u) {
          ++ts.covered_bins;
        }
      }
    }
    ts.pct = detail::ComputeCovPct(ts.covered_bins, ts.total_bins);
    rep.toggle_summary.covered += ts.covered_bins;
    rep.toggle_summary.total += ts.total_bins;
    rep.toggle_summary.excluded += ts.excluded_bins;
  }
  rep.toggle_summary.pct =
      detail::ComputeCovPct(rep.toggle_summary.covered, rep.toggle_summary.total);

  // 5. FSM summary
  for (FsmCovItem& fi : rep.fsms) {
    fi.covered_states = 0u;
    fi.total_states = 0u;
    fi.excluded_states = 0u;
    for (const FsmStateCov& s : fi.states) {
      if (s.excluded) {
        ++fi.excluded_states;
        continue;
      }
      ++fi.total_states;
      if (s.hits > 0u) {
        ++fi.covered_states;
      }
    }
    fi.covered_transitions = 0u;
    fi.total_transitions = 0u;
    fi.excluded_transitions = 0u;
    for (const FsmTransitionCov& tr : fi.transitions) {
      if (tr.excluded) {
        ++fi.excluded_transitions;
        continue;
      }
      ++fi.total_transitions;
      if (tr.hits > 0u) {
        ++fi.covered_transitions;
      }
    }
    fi.state_pct = detail::ComputeCovPct(fi.covered_states, fi.total_states);
    fi.transition_pct = detail::ComputeCovPct(fi.covered_transitions, fi.total_transitions);
    rep.fsm_state_summary.covered += fi.covered_states;
    rep.fsm_state_summary.total += fi.total_states;
    rep.fsm_state_summary.excluded += fi.excluded_states;
    rep.fsm_transition_summary.covered += fi.covered_transitions;
    rep.fsm_transition_summary.total += fi.total_transitions;
    rep.fsm_transition_summary.excluded += fi.excluded_transitions;
  }
  rep.fsm_state_summary.pct =
      detail::ComputeCovPct(rep.fsm_state_summary.covered, rep.fsm_state_summary.total);
  rep.fsm_transition_summary.pct =
      detail::ComputeCovPct(rep.fsm_transition_summary.covered, rep.fsm_transition_summary.total);

  // 6. Per-module union rollup across all instances of each `module_name`.
  std::map<std::string, ModuleRollupAccum> by_mod;
  AccumulateModuleRollups(rep, by_mod);
  rep.modules.clear();
  rep.modules.reserve(by_mod.size());
  for (auto& [mname, ma] : by_mod) {
    rep.modules.push_back(FinalizeModuleSummary(mname, ma, rep.strict_2state_toggle));
  }

  // 7. Overall score = arithmetic mean of active metrics (categories with total > 0).
  rep.overall_pct = ComputeOverallPct(rep.line_summary, rep.branch_summary, rep.condition_summary,
                                      rep.mcdc_summary, rep.toggle_summary, rep.fsm_state_summary,
                                      rep.fsm_transition_summary);
}

}  // namespace svpp::sim
