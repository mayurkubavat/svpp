// =============================================================================
// ucis_merge_rank.cpp — Unified UCIS Merging & Greedy Coverage Test Ranking
// =============================================================================

/// @file ucis_merge_rank.cpp
/// @brief Deterministic multi-seed UCIS 1.0 union merging (`MergeUnifiedUcis`,
///        `MergeUnifiedUcisFiles`) and greedy marginal-gain test ranking
///        (`RankTestsByCoverage`, `RankUcisFilesByCoverage`) with text and JSON
///        (`svpp.cov_rank/1`) formatters.
///
/// Algorithm & Invariants:
///   - Covergroup merges validate structural bin compatibility (type, sorted
///     intervals, transition sequences) and fail fast on mismatched models.
///   - Code coverage merges union MC/DC truth-table rows before recomputing
///     `ComputeMcdcCoverage()`, unlocking cross-seed MC/DC independence pairs.
///   - Greedy ranking re-merges candidate tests against the cumulative DB at
///     each step (rather than unioning precomputed hit sets) so cross-seed
///     threshold (`at_least`) and MC/DC pair unlocks are credited accurately;
///     ties break deterministically by standalone coverage then test name.
///   - JSON escaping delegates to Layer-0 `svpp::base::EscapeJson`.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <iomanip>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/sim/ucis_db.hpp"

namespace svpp::sim {

namespace {

bool IntervalsEqualNormalized(std::vector<std::pair<int64_t, int64_t>> a,
                              std::vector<std::pair<int64_t, int64_t>> b) {
  std::ranges::sort(a);
  std::ranges::sort(b);
  return a == b;
}

Status MergeCovergroupInto(CovergroupSummary& dst, const CovergroupSummary& src) {
  dst.weight = std::max(dst.weight, src.weight);
  dst.goal = std::max(dst.goal, src.goal);
  dst.at_least = std::max(dst.at_least, src.at_least);
  dst.auto_bin_max = std::max(dst.auto_bin_max, src.auto_bin_max);
  dst.per_instance = dst.per_instance || src.per_instance;
  dst.merge_instances = dst.merge_instances || src.merge_instances;

  for (const CoverpointSummary& scp : src.coverpoints) {
    CoverpointSummary* dcp = nullptr;
    for (CoverpointSummary& c : dst.coverpoints) {
      if (c.name == scp.name) {
        dcp = &c;
        break;
      }
    }
    if (dcp == nullptr) {
      dst.coverpoints.push_back(scp);
      continue;
    }
    for (const CoverageBinSummary& sb : scp.bins) {
      CoverageBinSummary* db = nullptr;
      for (CoverageBinSummary& b : dcp->bins) {
        if (b.name == sb.name) {
          db = &b;
          break;
        }
      }
      if (db == nullptr) {
        dcp->bins.push_back(sb);
      } else {
        if (db->is_ignore != sb.is_ignore || db->is_illegal != sb.is_illegal ||
            db->is_transition != sb.is_transition ||
            !IntervalsEqualNormalized(db->intervals, sb.intervals) ||
            db->sequences != sb.sequences) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("cov-merge: incompatible coverpoint bin definition for '{}.{}.{}' "
                          "(bin ranges or type differ across merged models)",
                          dst.inst_name, scp.name, sb.name)));
        }
        db->hits += sb.hits;
        db->at_least = std::max(db->at_least, sb.at_least);
        db->is_transition = db->is_transition || sb.is_transition;
        db->excluded = db->excluded && sb.excluded;
      }
    }
  }

  for (const CrossSummary& scx : src.crosses) {
    CrossSummary* dcx = nullptr;
    for (CrossSummary& x : dst.crosses) {
      if (x.name == scx.name) {
        dcx = &x;
        break;
      }
    }
    if (dcx == nullptr) {
      dst.crosses.push_back(scx);
      continue;
    }
    for (const CoverageBinSummary& sb : scx.bins) {
      CoverageBinSummary* db = nullptr;
      for (CoverageBinSummary& b : dcx->bins) {
        if (b.name == sb.name) {
          db = &b;
          break;
        }
      }
      if (db == nullptr) {
        dcx->bins.push_back(sb);
      } else {
        if (db->is_ignore != sb.is_ignore || db->is_illegal != sb.is_illegal ||
            !IntervalsEqualNormalized(db->intervals, sb.intervals)) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption,
                          fmt::format("cov-merge: incompatible cross bin definition for '{}.{}.{}' "
                                      "(bin definitions differ across merged models)",
                                      dst.inst_name, scx.name, sb.name)));
        }
        db->hits += sb.hits;
        db->at_least = std::max(db->at_least, sb.at_least);
        db->excluded = db->excluded && sb.excluded;
      }
    }
  }
  return OkStatus();
}

void MergeCodeInto(CodeCoverageReport& dst, const CodeCoverageReport& src) {
  dst.strict_2state_toggle = dst.strict_2state_toggle && src.strict_2state_toggle;

  // 1. Lines keyed by (file, line, scope)
  std::map<std::tuple<std::string, uint32_t, std::string>, size_t> line_idx;
  for (size_t i = 0; i < dst.lines.size(); ++i) {
    line_idx.emplace(std::make_tuple(dst.lines[i].file, dst.lines[i].line, dst.lines[i].scope), i);
  }
  for (const LineCovItem& l : src.lines) {
    const auto key = std::make_tuple(l.file, l.line, l.scope);
    if (const auto it = line_idx.find(key); it != line_idx.end()) {
      dst.lines[it->second].hits += l.hits;
      dst.lines[it->second].excluded = dst.lines[it->second].excluded && l.excluded;
      if (dst.lines[it->second].module_name.empty()) {
        dst.lines[it->second].module_name = l.module_name;
      }
    } else {
      line_idx.emplace(key, dst.lines.size());
      dst.lines.push_back(l);
    }
  }

  // 2. Branches keyed by (file, line, scope, kind, condition)
  std::map<std::tuple<std::string, uint32_t, std::string, std::string, std::string>, size_t> br_idx;
  for (size_t i = 0; i < dst.branches.size(); ++i) {
    const auto& b = dst.branches[i];
    br_idx.emplace(std::make_tuple(b.file, b.line, b.scope, b.kind, b.condition), i);
  }
  for (const BranchCovItem& b : src.branches) {
    const auto key = std::make_tuple(b.file, b.line, b.scope, b.kind, b.condition);
    if (const auto it = br_idx.find(key); it != br_idx.end()) {
      BranchCovItem& db = dst.branches[it->second];
      for (const BranchArmCov& sa : b.arms) {
        bool found = false;
        for (BranchArmCov& da : db.arms) {
          if (da.index == sa.index && da.label == sa.label) {
            da.hits += sa.hits;
            da.excluded = da.excluded && sa.excluded;
            found = true;
            break;
          }
        }
        if (!found) {
          db.arms.push_back(sa);
        }
      }
    } else {
      br_idx.emplace(key, dst.branches.size());
      dst.branches.push_back(b);
    }
  }

  // 3. Conditions & MC/DC keyed by (file, line, scope, expr) — union truth-table rows!
  std::map<std::tuple<std::string, uint32_t, std::string, std::string>, size_t> cond_idx;
  for (size_t i = 0; i < dst.conditions.size(); ++i) {
    const auto& c = dst.conditions[i];
    cond_idx.emplace(std::make_tuple(c.file, c.line, c.scope, c.expr), i);
  }
  for (const ConditionCovItem& c : src.conditions) {
    const auto key = std::make_tuple(c.file, c.line, c.scope, c.expr);
    if (const auto it = cond_idx.find(key); it != cond_idx.end()) {
      ConditionCovItem& dc = dst.conditions[it->second];
      for (size_t ai = 0; ai < std::min(dc.atoms.size(), c.atoms.size()); ++ai) {
        dc.atoms[ai].true_hits += c.atoms[ai].true_hits;
        dc.atoms[ai].false_hits += c.atoms[ai].false_hits;
        dc.atoms[ai].excluded = dc.atoms[ai].excluded && c.atoms[ai].excluded;
      }
      for (const ConditionEvalRow& sr : c.eval_rows) {
        bool found = false;
        for (ConditionEvalRow& dr : dc.eval_rows) {
          if (dr.bits == sr.bits && dr.mask == sr.mask && dr.decision == sr.decision) {
            dr.hits += sr.hits;
            found = true;
            break;
          }
        }
        if (!found) {
          dc.eval_rows.push_back(sr);
        }
      }
    } else {
      cond_idx.emplace(key, dst.conditions.size());
      dst.conditions.push_back(c);
    }
  }

  // 4. Toggles keyed by full_path
  std::map<std::string, size_t> tog_idx;
  for (size_t i = 0; i < dst.toggles.size(); ++i) {
    tog_idx.emplace(dst.toggles[i].full_path, i);
  }
  for (const ToggleSignalCov& t : src.toggles) {
    if (const auto it = tog_idx.find(t.full_path); it != tog_idx.end()) {
      ToggleSignalCov& dt = dst.toggles[it->second];
      for (const ToggleBitCov& sb : t.bits) {
        bool found = false;
        for (ToggleBitCov& db : dt.bits) {
          if (db.bit == sb.bit) {
            db.rise_01 += sb.rise_01;
            db.fall_10 += sb.fall_10;
            db.to_x += sb.to_x;
            db.from_x += sb.from_x;
            db.to_z += sb.to_z;
            db.from_z += sb.from_z;
            db.excluded_01 = db.excluded_01 && sb.excluded_01;
            db.excluded_10 = db.excluded_10 && sb.excluded_10;
            found = true;
            break;
          }
        }
        if (!found) {
          dt.bits.push_back(sb);
        }
      }
    } else {
      tog_idx.emplace(t.full_path, dst.toggles.size());
      dst.toggles.push_back(t);
    }
  }

  // 5. FSMs keyed by full_path
  std::map<std::string, size_t> fsm_idx;
  for (size_t i = 0; i < dst.fsms.size(); ++i) {
    fsm_idx.emplace(dst.fsms[i].full_path, i);
  }
  for (const FsmCovItem& f : src.fsms) {
    if (const auto it = fsm_idx.find(f.full_path); it != fsm_idx.end()) {
      FsmCovItem& df = dst.fsms[it->second];
      for (const FsmStateCov& ss : f.states) {
        bool found = false;
        for (FsmStateCov& ds : df.states) {
          if (ds.value == ss.value && ds.name == ss.name) {
            ds.hits += ss.hits;
            ds.excluded = ds.excluded && ss.excluded;
            found = true;
            break;
          }
        }
        if (!found) {
          df.states.push_back(ss);
        }
      }
      for (const FsmTransitionCov& st : f.transitions) {
        bool found = false;
        for (FsmTransitionCov& dt : df.transitions) {
          if (dt.from_val == st.from_val && dt.to_val == st.to_val) {
            dt.hits += st.hits;
            dt.excluded = dt.excluded && st.excluded;
            found = true;
            break;
          }
        }
        if (!found) {
          df.transitions.push_back(st);
        }
      }
    } else {
      fsm_idx.emplace(f.full_path, dst.fsms.size());
      dst.fsms.push_back(f);
    }
  }
}

struct AtomicCovSet {
  std::unordered_set<std::string> all_bins;
  std::unordered_set<std::string> covered_bins;
};

// Projects a `UnifiedCoverageDb` into canonical atomic bin IDs for set-cover ranking.
AtomicCovSet ExtractAtomicCoverage(const UnifiedCoverageDb& db, RankingScope scope) {
  AtomicCovSet out;
  if (scope == RankingScope::kCombined || scope == RankingScope::kFunctionalOnly) {
    for (const CovergroupSummary& cg : db.functional.covergroups) {
      for (const CoverpointSummary& cp : cg.coverpoints) {
        for (const CoverageBinSummary& b : cp.bins) {
          if (b.is_ignore || b.is_illegal || b.excluded) {
            continue;
          }
          const std::string id =
              fmt::format("F:CP:{}:{}:{}:{}", cg.type_name, cg.inst_name, cp.name, b.name);
          out.all_bins.insert(id);
          if (b.hits >= std::max<uint32_t>(1u, b.at_least)) {
            out.covered_bins.insert(id);
          }
        }
      }
      for (const CrossSummary& cx : cg.crosses) {
        for (const CoverageBinSummary& b : cx.bins) {
          if (b.is_ignore || b.is_illegal || b.excluded) {
            continue;
          }
          const std::string id =
              fmt::format("F:CX:{}:{}:{}:{}", cg.type_name, cg.inst_name, cx.name, b.name);
          out.all_bins.insert(id);
          if (b.hits >= std::max<uint32_t>(1u, b.at_least)) {
            out.covered_bins.insert(id);
          }
        }
      }
    }
  }
  if (scope == RankingScope::kCombined || scope == RankingScope::kCodeOnly) {
    for (const LineCovItem& l : db.code.lines) {
      if (l.excluded) {
        continue;
      }
      const std::string id = fmt::format("C:L:{}:{}:{}", l.scope, l.file, l.line);
      out.all_bins.insert(id);
      if (l.hits > 0u) {
        out.covered_bins.insert(id);
      }
    }
    for (const BranchCovItem& b : db.code.branches) {
      for (const BranchArmCov& a : b.arms) {
        if (a.excluded) {
          continue;
        }
        const std::string id =
            fmt::format("C:B:{}:{}:{}:{}:{}", b.scope, b.file, b.line, b.kind, a.index);
        out.all_bins.insert(id);
        if (a.hits > 0u) {
          out.covered_bins.insert(id);
        }
      }
    }
    for (const ConditionCovItem& c : db.code.conditions) {
      for (const ConditionAtomCov& a : c.atoms) {
        if (a.excluded) {
          continue;
        }
        const std::string tid =
            fmt::format("C:CT:{}:{}:{}:{}:{}", c.scope, c.file, c.line, c.expr, a.index);
        const std::string fid =
            fmt::format("C:CF:{}:{}:{}:{}:{}", c.scope, c.file, c.line, c.expr, a.index);
        const std::string mid =
            fmt::format("C:MC:{}:{}:{}:{}:{}", c.scope, c.file, c.line, c.expr, a.index);
        out.all_bins.insert(tid);
        out.all_bins.insert(fid);
        out.all_bins.insert(mid);
        if (a.true_hits > 0u) {
          out.covered_bins.insert(tid);
        }
        if (a.false_hits > 0u) {
          out.covered_bins.insert(fid);
        }
        if (a.mcdc_covered) {
          out.covered_bins.insert(mid);
        }
      }
    }
    for (const ToggleSignalCov& ts : db.code.toggles) {
      for (const ToggleBitCov& tb : ts.bits) {
        if (!tb.excluded_01) {
          const std::string id = fmt::format("C:T01:{}:{}", ts.full_path, tb.bit);
          out.all_bins.insert(id);
          if (tb.rise_01 > 0u) {
            out.covered_bins.insert(id);
          }
        }
        if (!tb.excluded_10) {
          const std::string id = fmt::format("C:T10:{}:{}", ts.full_path, tb.bit);
          out.all_bins.insert(id);
          if (tb.fall_10 > 0u) {
            out.covered_bins.insert(id);
          }
        }
      }
    }
    for (const FsmCovItem& f : db.code.fsms) {
      for (const FsmStateCov& s : f.states) {
        if (s.excluded) {
          continue;
        }
        const std::string id = fmt::format("C:FS:{}:{}", f.full_path, s.name);
        out.all_bins.insert(id);
        if (s.hits > 0u) {
          out.covered_bins.insert(id);
        }
      }
      for (const FsmTransitionCov& tr : f.transitions) {
        if (tr.excluded) {
          continue;
        }
        const std::string id = fmt::format("C:FT:{}:{}->{}", f.full_path, tr.from_name, tr.to_name);
        out.all_bins.insert(id);
        if (tr.hits > 0u) {
          out.covered_bins.insert(id);
        }
      }
    }
  }
  return out;
}

}  // namespace

Result<UnifiedCoverageDb> MergeUnifiedUcis(std::span<const UnifiedCoverageDb> inputs) {
  if (inputs.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "MergeUnifiedUcis: at least one input is required"));
  }
  UnifiedCoverageDb merged = inputs[0];
  merged.merged_tests.clear();
  for (size_t i = 0; i < inputs.size(); ++i) {
    const UnifiedCoverageDb& src = inputs[i];
    if (!src.merged_tests.empty()) {
      for (const std::string& tn : src.merged_tests) {
        merged.merged_tests.push_back(tn);
      }
    } else if (!src.test_name.empty()) {
      merged.merged_tests.push_back(src.test_name);
    } else {
      merged.merged_tests.push_back(fmt::format("seed_{}", i + 1u));
    }
    if (i == 0u) {
      continue;
    }
    for (const CovergroupSummary& scg : src.functional.covergroups) {
      CovergroupSummary* dcg = nullptr;
      for (CovergroupSummary& cg : merged.functional.covergroups) {
        if (cg.type_name == scg.type_name && cg.inst_name == scg.inst_name) {
          dcg = &cg;
          break;
        }
      }
      if (dcg == nullptr) {
        merged.functional.covergroups.push_back(scg);
      } else {
        SVPP_RETURN_IF_ERROR(MergeCovergroupInto(*dcg, scg));
      }
    }
    for (const IllegalBinHit& ih : src.functional.illegal_hits) {
      merged.functional.illegal_hits.push_back(ih);
    }
    MergeCodeInto(merged.code, src.code);
    for (const AssertionCovItem& sa : src.assertions) {
      AssertionCovItem* da = nullptr;
      for (AssertionCovItem& a : merged.assertions) {
        if (a.label == sa.label && a.kind == sa.kind && a.is_concurrent == sa.is_concurrent) {
          da = &a;
          break;
        }
      }
      if (da == nullptr) {
        merged.assertions.push_back(sa);
      } else {
        da->attempts += sa.attempts;
        da->pass_count += sa.pass_count;
        da->vacuous_count += sa.vacuous_count;
        da->fail_count += sa.fail_count;
        da->cover_count += sa.cover_count;
        da->disabled_count += sa.disabled_count;
        da->killed_count += sa.killed_count;
      }
    }
    for (const ExclusionRule& r : src.applied_exclusions) {
      merged.applied_exclusions.push_back(r);
    }
  }
  merged.test_name = "merged";
  RecomputeFunctionalCoverageSummaries(merged.functional);
  RecomputeCodeCoverageSummaries(merged.code);
  RecomputeAssertionCoverageSummary(merged);
  return merged;
}

Result<UnifiedCoverageDb> MergeUnifiedUcisFiles(const std::vector<std::string>& input_paths,
                                                std::string_view output_path,
                                                const ExclusionSet* exclusions) {
  if (input_paths.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       "MergeUnifiedUcisFiles: requires at least one input file"));
  }
  std::vector<UnifiedCoverageDb> dbs;
  dbs.reserve(input_paths.size());
  for (const std::string& p : input_paths) {
    SVPP_ASSIGN_OR_RETURN(auto db, ReadUnifiedUcisXml(p));
    dbs.push_back(std::move(db));
  }
  SVPP_ASSIGN_OR_RETURN(auto merged, MergeUnifiedUcis(dbs));
  if (exclusions != nullptr && !exclusions->rules.empty()) {
    (void)ApplyExclusions(merged, *exclusions);
  }
  if (!output_path.empty()) {
    SVPP_RETURN_IF_ERROR(WriteUnifiedUcisXml(merged, output_path));
  }
  return merged;
}

TestRankingReport RankTestsByCoverage(std::span<const UnifiedCoverageDb> tests, RankingScope scope,
                                      const ExclusionSet* exclusions) {
  TestRankingReport report;
  if (tests.empty()) {
    return report;
  }

  std::vector<UnifiedCoverageDb> work;
  work.reserve(tests.size());
  for (size_t i = 0; i < tests.size(); ++i) {
    UnifiedCoverageDb copy = tests[i];
    if (copy.test_name.empty()) {
      copy.test_name = fmt::format("test_{}", i + 1u);
    }
    if (exclusions != nullptr && !exclusions->rules.empty()) {
      (void)ApplyExclusions(copy, *exclusions);
    } else {
      RecomputeFunctionalCoverageSummaries(copy.functional);
      RecomputeCodeCoverageSummaries(copy.code);
    }
    work.push_back(std::move(copy));
  }

  // Establish global universe of atomic coverable bins across all tests.
  std::vector<AtomicCovSet> per_test;
  per_test.reserve(work.size());
  std::unordered_set<std::string> universe;
  for (const UnifiedCoverageDb& db : work) {
    AtomicCovSet acs = ExtractAtomicCoverage(db, scope);
    for (const std::string& id : acs.all_bins) {
      universe.insert(id);
    }
    per_test.push_back(std::move(acs));
  }
  const uint64_t total_bins = universe.size();
  report.total_coverable_bins = total_bins;

  std::vector<bool> picked(work.size(), false);
  std::optional<UnifiedCoverageDb> cumulative_db;
  uint64_t cumulative_cov = 0u;

  for (size_t step = 0; step < work.size(); ++step) {
    size_t best_idx = work.size();
    uint64_t best_gain = 0u;
    uint64_t best_standalone = 0u;
    UnifiedCoverageDb best_merged;

    for (size_t i = 0; i < work.size(); ++i) {
      if (picked[i]) {
        continue;
      }
      UnifiedCoverageDb cand_db;
      if (!cumulative_db.has_value()) {
        cand_db = work[i];
      } else {
        const std::array<UnifiedCoverageDb, 2> pair{*cumulative_db, work[i]};
        auto m = MergeUnifiedUcis(pair);
        cand_db = m.has_value() ? std::move(*m) : *cumulative_db;
      }
      const AtomicCovSet cand_cov = ExtractAtomicCoverage(cand_db, scope);
      const uint64_t cand_total = cand_cov.covered_bins.size();
      const uint64_t gain = (cand_total > cumulative_cov) ? (cand_total - cumulative_cov) : 0u;
      const uint64_t standalone = per_test[i].covered_bins.size();

      bool better = false;
      if (best_idx == work.size()) {
        better = true;
      } else if (gain != best_gain) {
        better = gain > best_gain;
      } else if (standalone != best_standalone) {
        better = standalone > best_standalone;
      } else {
        better = work[i].test_name < work[best_idx].test_name;
      }
      if (better) {
        best_idx = i;
        best_gain = gain;
        best_standalone = standalone;
        best_merged = std::move(cand_db);
      }
    }

    picked[best_idx] = true;
    cumulative_db = std::move(best_merged);
    cumulative_cov += best_gain;
    const bool is_redundant = (best_gain == 0u);

    const double denom = total_bins > 0u ? static_cast<double>(total_bins) : 1.0;
    RankedTestEntry entry{
        .rank = static_cast<uint32_t>(step + 1u),
        .test_name = work[best_idx].test_name,
        .standalone_covered = best_standalone,
        .incremental_covered = best_gain,
        .cumulative_covered = cumulative_cov,
        .total_bins = total_bins,
        .standalone_pct =
            total_bins > 0u ? (100.0 * static_cast<double>(best_standalone) / denom) : 0.0,
        .incremental_pct = total_bins > 0u ? (100.0 * static_cast<double>(best_gain) / denom) : 0.0,
        .cumulative_pct =
            total_bins > 0u ? (100.0 * static_cast<double>(cumulative_cov) / denom) : 0.0,
        .redundant = is_redundant,
    };
    if (is_redundant) {
      ++report.redundant_count;
      report.redundant_tests.push_back(entry.test_name);
    } else {
      ++report.selected_count;
      report.minimal_subset.push_back(entry.test_name);
    }
    report.ranked_tests.push_back(std::move(entry));
  }

  report.achieved_covered_bins = cumulative_cov;
  report.achieved_pct =
      total_bins > 0u
          ? (100.0 * static_cast<double>(cumulative_cov) / static_cast<double>(total_bins))
          : 0.0;
  return report;
}

Result<TestRankingReport> RankUcisFilesByCoverage(const std::vector<std::string>& input_paths,
                                                  RankingScope scope,
                                                  const ExclusionSet* exclusions) {
  if (input_paths.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       "RankUcisFilesByCoverage: requires at least one UCIS file"));
  }
  std::vector<UnifiedCoverageDb> dbs;
  dbs.reserve(input_paths.size());
  for (const std::string& p : input_paths) {
    SVPP_ASSIGN_OR_RETURN(auto db, ReadUnifiedUcisXml(p));
    dbs.push_back(std::move(db));
  }
  return RankTestsByCoverage(dbs, scope, exclusions);
}

std::string FormatRankingReportText(const TestRankingReport& report) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2);
  oss << "==================== Greedy Coverage Test Ranking ====================\n";
  oss << fmt::format("{:<6} {:<24} {:>10} {:>10} {:>12} {:>10}\n", "Rank", "Test", "Gain", "Cumul.",
                     "Cumul.%", "Status");
  oss << "----------------------------------------------------------------------\n";
  for (const RankedTestEntry& e : report.ranked_tests) {
    oss << fmt::format("{:<6} {:<24} {:>10} {:>10} {:>11.2f}% {:>10}\n", e.rank, e.test_name,
                       e.incremental_covered, e.cumulative_covered, e.cumulative_pct,
                       e.redundant ? "REDUNDANT" : "SELECTED");
  }
  oss << "----------------------------------------------------------------------\n";
  oss << fmt::format("Minimal Subset: {}/{} tests, Achieved: {}/{} bins ({:.2f}%)\n",
                     report.selected_count, report.ranked_tests.size(),
                     report.achieved_covered_bins, report.total_coverable_bins,
                     report.achieved_pct);
  oss << "======================================================================\n";
  return oss.str();
}

std::string FormatRankingReportJson(const TestRankingReport& report) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(4);
  oss << R"({"schema":"svpp.cov_rank/1","total_coverable_bins":)" << report.total_coverable_bins
      << R"(,"achieved_covered_bins":)" << report.achieved_covered_bins << R"(,"achieved_pct":)"
      << report.achieved_pct << R"(,"selected_count":)" << report.selected_count
      << R"(,"redundant_count":)" << report.redundant_count << R"(,"ranked_tests":[)";
  for (size_t i = 0; i < report.ranked_tests.size(); ++i) {
    if (i > 0u) {
      oss << ',';
    }
    const RankedTestEntry& e = report.ranked_tests[i];
    oss << R"({"rank":)" << e.rank << R"(,"test_name":")" << base::EscapeJson(e.test_name)
        << R"(","standalone_covered":)" << e.standalone_covered << R"(,"incremental_covered":)"
        << e.incremental_covered << R"(,"cumulative_covered":)" << e.cumulative_covered
        << R"(,"total_bins":)" << e.total_bins << R"(,"standalone_pct":)" << e.standalone_pct
        << R"(,"incremental_pct":)" << e.incremental_pct << R"(,"cumulative_pct":)"
        << e.cumulative_pct << R"(,"redundant":)" << (e.redundant ? "true" : "false") << '}';
  }
  oss << "]}";
  return oss.str();
}

}  // namespace svpp::sim
