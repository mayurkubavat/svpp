// =============================================================================
// ucis_exclusions.cpp — Coverage Waiver Parser, Applier & Audit Formatters
// =============================================================================

/// @file ucis_exclusions.cpp
/// @brief Parses structured JSON coverage exclusion waivers (`waivers` /
///        `exclusions`), applies scope/target wildcard rules across functional
///        and RTL code coverage in `UnifiedCoverageDb`, and formats before/after
///        exclusion audit reports in text and JSON (`svpp.cov_exclusion_audit/1`).
///
/// Invariants:
///   - Wildcard matching delegates to `svpp::ir::GlobMatchHier` while preserving
///     empty-pattern wildcard semantics (an omitted scope or target acts as `*`).
///   - JSON escaping delegates to Layer-0 `svpp::base::EscapeJson`, and
///     `ExclusionKind` codecs are shared with UCIS XML via `ucis_internal.hpp`.
///   - `ApplyExclusions()` recomputes both functional and code summaries before
///     and after applying rules so `ExclusionAuditReport` records exact deltas.

#include <fmt/format.h>
#include <yyjson.h>

#include <array>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>

#include "svpp/base/text_util.hpp"
#include "svpp/ir/gls_timing.hpp"
#include "svpp/sim/ucis_db.hpp"
#include "ucis_internal.hpp"

namespace svpp::sim {

namespace {

// Matches an exclusion wildcard pattern (`*` / `?`) against `str`; an empty pattern acts as `*`.
[[nodiscard]] bool MatchExclusionGlob(std::string_view pat, std::string_view str) noexcept {
  return pat.empty() || ir::GlobMatchHier(pat, str);
}

// Matches `item_scope` against `rule_scope` via glob or (when `prefix_mode` is set)
// hierarchical dot-prefix containment (`rule_scope` or `rule_scope.*`).
[[nodiscard]] bool ScopeMatches(std::string_view rule_scope, std::string_view item_scope,
                                bool prefix_mode = false) noexcept {
  if (rule_scope.empty() || rule_scope == "*") {
    return true;
  }
  if (ir::GlobMatchHier(rule_scope, item_scope)) {
    return true;
  }
  if (prefix_mode && item_scope.size() > rule_scope.size() && item_scope.starts_with(rule_scope) &&
      item_scope[rule_scope.size()] == '.') {
    return true;
  }
  return false;
}

[[nodiscard]] bool MatchLineTarget(std::string_view target, std::string_view file,
                                   uint32_t line) noexcept {
  if (target.empty() || target == "*") {
    return true;
  }
  const std::string full = fmt::format("{}:{}", file, line);
  const std::string line_only = fmt::format("{}", line);
  if (ir::GlobMatchHier(target, full) || ir::GlobMatchHier(target, line_only)) {
    return true;
  }
  const size_t slash = file.rfind('/');
  if (slash != std::string_view::npos) {
    const std::string base = fmt::format("{}:{}", file.substr(slash + 1u), line);
    if (ir::GlobMatchHier(target, base)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool MatchBranchTarget(std::string_view target, const BranchCovItem& br,
                                     const BranchArmCov& arm) noexcept {
  if (target.empty() || target == "*") {
    return true;
  }
  const std::array<std::string, 5> candidates = {
      fmt::format("{}:{}:{}", br.file, br.line, arm.label),
      fmt::format("{}:{}:{}", br.file, br.line, arm.index),
      fmt::format("{}:{}", br.line, arm.label),
      fmt::format("{}:{}", br.line, arm.index),
      arm.label,
  };
  for (const std::string& cand : candidates) {
    if (ir::GlobMatchHier(target, cand)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool MatchCondTarget(std::string_view target, const ConditionCovItem& c,
                                   const ConditionAtomCov& atom) noexcept {
  if (target.empty() || target == "*") {
    return true;
  }
  const std::array<std::string, 5> candidates = {
      fmt::format("{}:{}:{}", c.file, c.line, atom.expr),
      fmt::format("{}:{}:{}", c.file, c.line, atom.index),
      fmt::format("{}:{}", c.line, atom.expr),
      fmt::format("{}:{}", c.line, atom.index),
      atom.expr,
  };
  for (const std::string& cand : candidates) {
    if (ir::GlobMatchHier(target, cand)) {
      return true;
    }
  }
  return false;
}

void MarkBinExclusion(CoverageBinSummary& b, const ExclusionRule& rule) {
  b.excluded = true;
  b.exclusion_id = rule.id;
  b.exclusion_rationale = rule.rationale;
  b.exclusion_author = rule.author;
}

}  // namespace

Result<ExclusionSet> ParseExclusionJson(std::string_view json_text) {
  yyjson_doc* doc = yyjson_read(json_text.data(), json_text.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "ParseExclusionJson: invalid JSON syntax"));
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "ParseExclusionJson: root must be a JSON object"));
  }
  yyjson_val* arr = yyjson_obj_get(root, "waivers");
  if (arr == nullptr) {
    arr = yyjson_obj_get(root, "exclusions");
  }
  if (!yyjson_is_arr(arr)) {
    yyjson_doc_free(doc);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "ParseExclusionJson: missing 'waivers' array"));
  }

  ExclusionSet set;
  auto get_str = [](yyjson_val* obj, const char* key) -> std::string {
    yyjson_val* v = yyjson_obj_get(obj, key);
    return (v != nullptr && yyjson_is_str(v)) ? std::string(yyjson_get_str(v)) : std::string{};
  };

  size_t idx = 0u;
  size_t max = 0u;
  yyjson_val* item = nullptr;
  yyjson_arr_foreach(arr, idx, max, item) {
    if (!yyjson_is_obj(item)) {
      continue;
    }
    ExclusionRule rule;
    rule.id = get_str(item, "id");
    if (rule.id.empty()) {
      rule.id = fmt::format("W-{:03}", idx + 1u);
    }
    rule.kind = detail::ParseExclusionKindStr(get_str(item, "kind"));
    rule.scope = get_str(item, "scope");
    rule.target = get_str(item, "target");
    rule.rationale = get_str(item, "rationale");
    rule.author = get_str(item, "author");
    set.rules.push_back(std::move(rule));
  }
  yyjson_doc_free(doc);
  return set;
}

Result<ExclusionSet> LoadExclusionFile(std::string_view path) {
  std::ifstream in{std::string(path)};
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("LoadExclusionFile: failed to open '{}'", path)));
  }
  std::ostringstream buf;
  buf << in.rdbuf();
  return ParseExclusionJson(buf.str());
}

ExclusionAuditReport ApplyExclusions(UnifiedCoverageDb& db, const ExclusionSet& exclusions) {
  RecomputeFunctionalCoverageSummaries(db.functional);
  RecomputeCodeCoverageSummaries(db.code);

  ExclusionAuditReport audit;
  audit.func_pct_before = db.functional.total_coverage_pct;
  audit.code_pct_before = db.code.overall_pct;
  audit.entries.reserve(exclusions.rules.size());

  for (const ExclusionRule& rule : exclusions.rules) {
    uint64_t matched = 0u;
    switch (rule.kind) {
      case ExclusionKind::kInstance: {
        const std::string_view pfx =
            rule.scope.empty() ? std::string_view(rule.target) : std::string_view(rule.scope);
        for (CovergroupSummary& cg : db.functional.covergroups) {
          if (!ScopeMatches(pfx, cg.inst_name, true) && !ScopeMatches(pfx, cg.type_name, false)) {
            continue;
          }
          for (CoverpointSummary& cp : cg.coverpoints) {
            for (CoverageBinSummary& b : cp.bins) {
              if (!b.is_ignore && !b.is_illegal && !b.excluded) {
                MarkBinExclusion(b, rule);
                ++matched;
              }
            }
          }
          for (CrossSummary& cx : cg.crosses) {
            for (CoverageBinSummary& b : cx.bins) {
              if (!b.is_ignore && !b.is_illegal && !b.excluded) {
                MarkBinExclusion(b, rule);
                ++matched;
              }
            }
          }
        }
        for (LineCovItem& l : db.code.lines) {
          if (!l.excluded && ScopeMatches(pfx, l.scope, true)) {
            l.excluded = true;
            l.exclusion_id = rule.id;
            l.exclusion_rationale = rule.rationale;
            l.exclusion_author = rule.author;
            ++matched;
          }
        }
        for (BranchCovItem& b : db.code.branches) {
          if (!ScopeMatches(pfx, b.scope, true)) {
            continue;
          }
          for (BranchArmCov& a : b.arms) {
            if (!a.excluded) {
              a.excluded = true;
              a.exclusion_id = rule.id;
              a.exclusion_rationale = rule.rationale;
              a.exclusion_author = rule.author;
              ++matched;
            }
          }
        }
        for (ConditionCovItem& c : db.code.conditions) {
          if (!ScopeMatches(pfx, c.scope, true)) {
            continue;
          }
          for (ConditionAtomCov& a : c.atoms) {
            if (!a.excluded) {
              a.excluded = true;
              a.exclusion_id = rule.id;
              a.exclusion_rationale = rule.rationale;
              a.exclusion_author = rule.author;
              ++matched;
            }
          }
        }
        for (ToggleSignalCov& t : db.code.toggles) {
          if (!ScopeMatches(pfx, t.scope, true) && !ScopeMatches(pfx, t.full_path, true)) {
            continue;
          }
          for (ToggleBitCov& tb : t.bits) {
            if (!tb.excluded_01) {
              tb.excluded_01 = true;
              ++matched;
            }
            if (!tb.excluded_10) {
              tb.excluded_10 = true;
              ++matched;
            }
            tb.exclusion_id = rule.id;
            tb.exclusion_rationale = rule.rationale;
            tb.exclusion_author = rule.author;
          }
        }
        for (FsmCovItem& f : db.code.fsms) {
          if (!ScopeMatches(pfx, f.scope, true) && !ScopeMatches(pfx, f.full_path, true)) {
            continue;
          }
          for (FsmStateCov& s : f.states) {
            if (!s.excluded) {
              s.excluded = true;
              s.exclusion_id = rule.id;
              s.exclusion_rationale = rule.rationale;
              s.exclusion_author = rule.author;
              ++matched;
            }
          }
          for (FsmTransitionCov& tr : f.transitions) {
            if (!tr.excluded) {
              tr.excluded = true;
              tr.exclusion_id = rule.id;
              tr.exclusion_rationale = rule.rationale;
              tr.exclusion_author = rule.author;
              ++matched;
            }
          }
        }
        break;
      }
      case ExclusionKind::kCoverpointBin: {
        for (CovergroupSummary& cg : db.functional.covergroups) {
          if (!ScopeMatches(rule.scope, cg.inst_name, true) &&
              !ScopeMatches(rule.scope, cg.type_name, false)) {
            continue;
          }
          for (CoverpointSummary& cp : cg.coverpoints) {
            for (CoverageBinSummary& b : cp.bins) {
              if (b.is_ignore || b.is_illegal || b.excluded) {
                continue;
              }
              const std::string t1 = fmt::format("{}.{}", cp.name, b.name);
              const std::string t2 = fmt::format("{}.{}.{}", cg.type_name, cp.name, b.name);
              if (MatchExclusionGlob(rule.target, b.name) || MatchExclusionGlob(rule.target, t1) ||
                  MatchExclusionGlob(rule.target, t2)) {
                MarkBinExclusion(b, rule);
                ++matched;
              }
            }
          }
        }
        break;
      }
      case ExclusionKind::kCrossBin: {
        for (CovergroupSummary& cg : db.functional.covergroups) {
          if (!ScopeMatches(rule.scope, cg.inst_name, true) &&
              !ScopeMatches(rule.scope, cg.type_name, false)) {
            continue;
          }
          for (CrossSummary& cx : cg.crosses) {
            for (CoverageBinSummary& b : cx.bins) {
              if (b.is_ignore || b.is_illegal || b.excluded) {
                continue;
              }
              const std::string t1 = fmt::format("{}.{}", cx.name, b.name);
              const std::string t2 = fmt::format("{}.{}.{}", cg.type_name, cx.name, b.name);
              if (MatchExclusionGlob(rule.target, b.name) || MatchExclusionGlob(rule.target, t1) ||
                  MatchExclusionGlob(rule.target, t2)) {
                MarkBinExclusion(b, rule);
                ++matched;
              }
            }
          }
        }
        break;
      }
      case ExclusionKind::kLine: {
        for (LineCovItem& l : db.code.lines) {
          if (!l.excluded && ScopeMatches(rule.scope, l.scope, true) &&
              MatchLineTarget(rule.target, l.file, l.line)) {
            l.excluded = true;
            l.exclusion_id = rule.id;
            l.exclusion_rationale = rule.rationale;
            l.exclusion_author = rule.author;
            ++matched;
          }
        }
        break;
      }
      case ExclusionKind::kBranch: {
        for (BranchCovItem& b : db.code.branches) {
          if (!ScopeMatches(rule.scope, b.scope, true)) {
            continue;
          }
          for (BranchArmCov& a : b.arms) {
            if (!a.excluded && MatchBranchTarget(rule.target, b, a)) {
              a.excluded = true;
              a.exclusion_id = rule.id;
              a.exclusion_rationale = rule.rationale;
              a.exclusion_author = rule.author;
              ++matched;
            }
          }
        }
        break;
      }
      case ExclusionKind::kCondition:
      case ExclusionKind::kMcdc: {
        for (ConditionCovItem& c : db.code.conditions) {
          if (!ScopeMatches(rule.scope, c.scope, true)) {
            continue;
          }
          for (ConditionAtomCov& a : c.atoms) {
            if (!a.excluded && MatchCondTarget(rule.target, c, a)) {
              a.excluded = true;
              a.exclusion_id = rule.id;
              a.exclusion_rationale = rule.rationale;
              a.exclusion_author = rule.author;
              ++matched;
            }
          }
        }
        break;
      }
      case ExclusionKind::kToggle: {
        for (ToggleSignalCov& t : db.code.toggles) {
          if (!ScopeMatches(rule.scope, t.scope, true) &&
              !ScopeMatches(rule.scope, t.full_path, true)) {
            continue;
          }
          const bool whole_sig = MatchExclusionGlob(rule.target, t.full_path);
          for (ToggleBitCov& tb : t.bits) {
            const std::string bit_path = fmt::format("{}[{}]", t.full_path, tb.bit);
            const std::string dir01 = fmt::format("{}:0->1", bit_path);
            const std::string dir10 = fmt::format("{}:1->0", bit_path);
            const bool match_bit = whole_sig || MatchExclusionGlob(rule.target, bit_path);
            const bool match_01 = match_bit || MatchExclusionGlob(rule.target, dir01);
            const bool match_10 = match_bit || MatchExclusionGlob(rule.target, dir10);
            if (match_01 && !tb.excluded_01) {
              tb.excluded_01 = true;
              tb.exclusion_id = rule.id;
              tb.exclusion_rationale = rule.rationale;
              tb.exclusion_author = rule.author;
              ++matched;
            }
            if (match_10 && !tb.excluded_10) {
              tb.excluded_10 = true;
              tb.exclusion_id = rule.id;
              tb.exclusion_rationale = rule.rationale;
              tb.exclusion_author = rule.author;
              ++matched;
            }
          }
        }
        break;
      }
      case ExclusionKind::kFsmState: {
        for (FsmCovItem& f : db.code.fsms) {
          if (!ScopeMatches(rule.scope, f.scope, true) &&
              !ScopeMatches(rule.scope, f.full_path, true)) {
            continue;
          }
          for (FsmStateCov& s : f.states) {
            const std::string full = fmt::format("{}:{}", f.full_path, s.name);
            if (!s.excluded && (MatchExclusionGlob(rule.target, s.name) ||
                                MatchExclusionGlob(rule.target, full))) {
              s.excluded = true;
              s.exclusion_id = rule.id;
              s.exclusion_rationale = rule.rationale;
              s.exclusion_author = rule.author;
              ++matched;
            }
          }
        }
        break;
      }
      case ExclusionKind::kFsmTransition: {
        for (FsmCovItem& f : db.code.fsms) {
          if (!ScopeMatches(rule.scope, f.scope, true) &&
              !ScopeMatches(rule.scope, f.full_path, true)) {
            continue;
          }
          for (FsmTransitionCov& tr : f.transitions) {
            const std::string arc = fmt::format("{}->{}", tr.from_name, tr.to_name);
            const std::string full = fmt::format("{}:{}", f.full_path, arc);
            if (!tr.excluded &&
                (MatchExclusionGlob(rule.target, arc) || MatchExclusionGlob(rule.target, full))) {
              tr.excluded = true;
              tr.exclusion_id = rule.id;
              tr.exclusion_rationale = rule.rationale;
              tr.exclusion_author = rule.author;
              ++matched;
            }
          }
        }
        break;
      }
    }
    audit.total_excluded_items += matched;
    audit.entries.push_back(ExclusionAuditEntry{.rule = rule, .matched_items = matched});
    db.applied_exclusions.push_back(rule);
  }

  RecomputeFunctionalCoverageSummaries(db.functional);
  RecomputeCodeCoverageSummaries(db.code);
  audit.func_pct_after = db.functional.total_coverage_pct;
  audit.code_pct_after = db.code.overall_pct;
  return audit;
}

std::string FormatExclusionAuditText(const ExclusionAuditReport& audit) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2);
  oss << "==================== Coverage Exclusion Audit ====================\n";
  oss << "Functional Coverage: " << audit.func_pct_before << "% -> " << audit.func_pct_after
      << "%\n";
  oss << "RTL Code Coverage:   " << audit.code_pct_before << "% -> " << audit.code_pct_after
      << "%\n";
  oss << "Total Waived Items:  " << audit.total_excluded_items << "\n";
  for (const ExclusionAuditEntry& e : audit.entries) {
    oss << "  [" << e.rule.id << "] kind=" << detail::ExclusionKindToStr(e.rule.kind)
        << " scope=" << (e.rule.scope.empty() ? "*" : e.rule.scope)
        << " target=" << (e.rule.target.empty() ? "*" : e.rule.target)
        << " matched=" << e.matched_items << " author=" << e.rule.author << " (" << e.rule.rationale
        << ")\n";
  }
  oss << "==================================================================\n";
  return oss.str();
}

std::string FormatExclusionAuditJson(const ExclusionAuditReport& audit) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(4);
  oss << R"({"schema":"svpp.cov_exclusion_audit/1","func_pct_before":)" << audit.func_pct_before
      << R"(,"func_pct_after":)" << audit.func_pct_after << R"(,"code_pct_before":)"
      << audit.code_pct_before << R"(,"code_pct_after":)" << audit.code_pct_after
      << R"(,"total_excluded_items":)" << audit.total_excluded_items << R"(,"entries":[)";
  for (size_t i = 0; i < audit.entries.size(); ++i) {
    if (i > 0u) {
      oss << ',';
    }
    const ExclusionAuditEntry& e = audit.entries[i];
    oss << R"({"id":")" << base::EscapeJson(e.rule.id) << R"(","kind":")"
        << detail::ExclusionKindToStr(e.rule.kind) << R"(","scope":")"
        << base::EscapeJson(e.rule.scope) << R"(","target":")" << base::EscapeJson(e.rule.target)
        << R"(","rationale":")" << base::EscapeJson(e.rule.rationale) << R"(","author":")"
        << base::EscapeJson(e.rule.author) << R"(","matched_items":)" << e.matched_items << '}';
  }
  oss << "]}";
  return oss.str();
}

}  // namespace svpp::sim
