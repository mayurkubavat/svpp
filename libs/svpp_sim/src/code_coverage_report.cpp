// =============================================================================
// code_coverage_report.cpp — Text, JSON & UCIS 1.0 XML Code Coverage Formatters
// =============================================================================

/// @file code_coverage_report.cpp
/// @brief Deterministic serializers for `CodeCoverageReport`: CLI summary text,
///        structured JSON (`svpp.code_cov/1`), UCIS 1.0 XML code-coverage
///        fragments, run-context attachment, and unified UCIS 1.0 XML output.
///
/// Invariants:
///   - All JSON and XML escaping delegates to Layer-0 `svpp::base::EscapeJson`
///     and `svpp::base::EscapeXml` (`svpp/base/text_util.hpp`).
///   - Simulation time in `<historyNodes>` appends decimal zeros for 10/100
///     precision scales rather than multiplying, preventing 64-bit overflow.

#include <fmt/format.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/fs_util.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/sim/code_coverage.hpp"

namespace svpp::sim {

namespace {

void WriteMetricJson(std::ostringstream& oss, const CodeCovMetricSummary& m) {
  oss << R"({"covered":)" << m.covered << R"(,"total":)" << m.total << R"(,"pct":)" << m.pct << '}';
}

}  // namespace

std::string FormatCodeCoverageSummaryText(const CodeCoverageReport& report) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2);
  oss << "==================== RTL Code Coverage Summary ====================\n";
  oss << fmt::format("{:<18} {:>10} {:>10} {:>10}\n", "Metric", "Covered", "Total", "Percent");
  oss << "-------------------------------------------------------------------\n";
  auto row = [&](std::string_view name, const CodeCovMetricSummary& m) {
    oss << fmt::format("{:<18} {:>10} {:>10} {:>9.2f}%\n", name, m.covered, m.total, m.pct);
  };
  row("Line", report.line_summary);
  row("Branch", report.branch_summary);
  if (report.condition_summary.total > 0u) {
    row("Condition", report.condition_summary);
  }
  if (report.mcdc_summary.total > 0u) {
    row("MC/DC", report.mcdc_summary);
  }
  row("Toggle", report.toggle_summary);
  if (report.fsm_state_summary.total > 0u) {
    row("FSM States", report.fsm_state_summary);
  }
  if (report.fsm_transition_summary.total > 0u) {
    row("FSM Transitions", report.fsm_transition_summary);
  }
  oss << "-------------------------------------------------------------------\n";
  oss << fmt::format("{:<18} {:>31.2f}%\n", "Overall", report.overall_pct);

  // List uncovered holes concisely.
  std::vector<std::string> holes;
  for (const LineCovItem& l : report.lines) {
    if (!l.excluded && l.hits == 0u) {
      holes.push_back(fmt::format("  [LINE]   {}:{} ({})", l.file, l.line, l.scope));
    }
  }
  for (const BranchCovItem& b : report.branches) {
    for (const BranchArmCov& a : b.arms) {
      if (!a.excluded && a.hits == 0u) {
        holes.push_back(fmt::format("  [BRANCH] {}:{} {} ({}) arm[{}]='{}'", b.file, b.line, b.kind,
                                    b.condition, a.index, a.label));
      }
    }
  }
  for (const ConditionCovItem& c : report.conditions) {
    for (const ConditionAtomCov& a : c.atoms) {
      if (a.excluded) {
        continue;
      }
      if (!a.mcdc_covered) {
        holes.push_back(fmt::format("  [MC/DC]  {}:{} ({}) atom[{}]='{}' (T={} F={})", c.file,
                                    c.line, c.expr, a.index, a.expr, a.true_hits, a.false_hits));
      }
    }
  }
  for (const FsmCovItem& f : report.fsms) {
    for (const FsmStateCov& s : f.states) {
      if (!s.excluded && s.hits == 0u) {
        holes.push_back(
            fmt::format("  [FSM-ST] {} state '{}' (val={})", f.full_path, s.name, s.value));
      }
    }
    for (const FsmTransitionCov& t : f.transitions) {
      if (!t.excluded && t.hits == 0u) {
        holes.push_back(fmt::format("  [FSM-TR] {} transition '{}' -> '{}'", f.full_path,
                                    t.from_name, t.to_name));
      }
    }
  }
  if (!holes.empty()) {
    oss << "Uncovered Holes (" << holes.size() << "):\n";
    for (const std::string& h : holes) {
      oss << h << '\n';
    }
  }
  oss << "===================================================================\n";
  return oss.str();
}

std::string FormatCodeCoverageJson(const CodeCoverageReport& report) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(4);
  oss << R"({"schema":"svpp.code_cov/1","summary":{"line":)";
  WriteMetricJson(oss, report.line_summary);
  oss << R"(,"branch":)";
  WriteMetricJson(oss, report.branch_summary);
  oss << R"(,"condition":)";
  WriteMetricJson(oss, report.condition_summary);
  oss << R"(,"mcdc":)";
  WriteMetricJson(oss, report.mcdc_summary);
  oss << R"(,"toggle":)";
  WriteMetricJson(oss, report.toggle_summary);
  oss << R"(,"fsm_state":)";
  WriteMetricJson(oss, report.fsm_state_summary);
  oss << R"(,"fsm_transition":)";
  WriteMetricJson(oss, report.fsm_transition_summary);
  oss << R"(,"overall_pct":)" << report.overall_pct << R"(},"lines":[)";

  for (size_t i = 0; i < report.lines.size(); ++i) {
    if (i > 0u) {
      oss << ',';
    }
    const LineCovItem& l = report.lines[i];
    oss << R"({"file":")" << base::EscapeJson(l.file) << R"(","line":)" << l.line << R"(,"scope":")"
        << base::EscapeJson(l.scope) << R"(","module":")" << base::EscapeJson(l.module_name)
        << R"(","hits":)" << l.hits << R"(,"excluded":)" << (l.excluded ? "true" : "false") << '}';
  }
  oss << R"(],"branches":[)";
  for (size_t i = 0; i < report.branches.size(); ++i) {
    if (i > 0u) {
      oss << ',';
    }
    const BranchCovItem& b = report.branches[i];
    oss << R"({"file":")" << base::EscapeJson(b.file) << R"(","line":)" << b.line << R"(,"scope":")"
        << base::EscapeJson(b.scope) << R"(","module":")" << base::EscapeJson(b.module_name)
        << R"(","kind":")" << base::EscapeJson(b.kind) << R"(","condition":")"
        << base::EscapeJson(b.condition) << R"(","arms":[)";
    for (size_t j = 0; j < b.arms.size(); ++j) {
      if (j > 0u) {
        oss << ',';
      }
      const BranchArmCov& a = b.arms[j];
      oss << R"({"index":)" << a.index << R"(,"label":")" << base::EscapeJson(a.label)
          << R"(","hits":)" << a.hits << R"(,"excluded":)" << (a.excluded ? "true" : "false")
          << '}';
    }
    oss << "]}";
  }
  oss << R"(],"conditions":[)";
  for (size_t i = 0; i < report.conditions.size(); ++i) {
    if (i > 0u) {
      oss << ',';
    }
    const ConditionCovItem& c = report.conditions[i];
    oss << R"({"file":")" << base::EscapeJson(c.file) << R"(","line":)" << c.line << R"(,"scope":")"
        << base::EscapeJson(c.scope) << R"(","module":")" << base::EscapeJson(c.module_name)
        << R"(","kind":")" << base::EscapeJson(c.kind) << R"(","expr":")"
        << base::EscapeJson(c.expr) << R"(","cond_pct":)" << c.cond_pct << R"(,"mcdc_pct":)"
        << c.mcdc_pct << R"(,"atoms":[)";
    for (size_t j = 0; j < c.atoms.size(); ++j) {
      if (j > 0u) {
        oss << ',';
      }
      const ConditionAtomCov& a = c.atoms[j];
      oss << R"({"index":)" << a.index << R"(,"expr":")" << base::EscapeJson(a.expr)
          << R"(","true_hits":)" << a.true_hits << R"(,"false_hits":)" << a.false_hits
          << R"(,"mcdc_covered":)" << (a.mcdc_covered ? "true" : "false") << R"(,"excluded":)"
          << (a.excluded ? "true" : "false") << '}';
    }
    oss << "]}";
  }
  oss << R"(],"toggles":[)";
  for (size_t i = 0; i < report.toggles.size(); ++i) {
    if (i > 0u) {
      oss << ',';
    }
    const ToggleSignalCov& t = report.toggles[i];
    oss << R"({"signal":")" << base::EscapeJson(t.full_path) << R"(","scope":")"
        << base::EscapeJson(t.scope) << R"(","module":")" << base::EscapeJson(t.module_name)
        << R"(","width":)" << t.width << R"(,"covered_bins":)" << t.covered_bins
        << R"(,"total_bins":)" << t.total_bins << R"(,"pct":)" << t.pct << R"(,"bits":[)";
    for (size_t j = 0; j < t.bits.size(); ++j) {
      if (j > 0u) {
        oss << ',';
      }
      const ToggleBitCov& tb = t.bits[j];
      oss << R"({"bit":)" << tb.bit << R"(,"rise_01":)" << tb.rise_01 << R"(,"fall_10":)"
          << tb.fall_10 << R"(,"to_x":)" << tb.to_x << R"(,"from_x":)" << tb.from_x << R"(,"to_z":)"
          << tb.to_z << R"(,"from_z":)" << tb.from_z << '}';
    }
    oss << "]}";
  }
  oss << R"(],"fsms":[)";
  for (size_t i = 0; i < report.fsms.size(); ++i) {
    if (i > 0u) {
      oss << ',';
    }
    const FsmCovItem& f = report.fsms[i];
    oss << R"({"signal":")" << base::EscapeJson(f.full_path) << R"(","scope":")"
        << base::EscapeJson(f.scope) << R"(","covered_states":)" << f.covered_states
        << R"(,"total_states":)" << f.total_states << R"(,"state_pct":)" << f.state_pct
        << R"(,"covered_transitions":)" << f.covered_transitions << R"(,"total_transitions":)"
        << f.total_transitions << R"(,"transition_pct":)" << f.transition_pct << R"(,"states":[)";
    for (size_t j = 0; j < f.states.size(); ++j) {
      if (j > 0u) {
        oss << ',';
      }
      const FsmStateCov& s = f.states[j];
      oss << R"({"name":")" << base::EscapeJson(s.name) << R"(","value":)" << s.value
          << R"(,"hits":)" << s.hits << '}';
    }
    oss << R"(],"transitions":[)";
    for (size_t j = 0; j < f.transitions.size(); ++j) {
      if (j > 0u) {
        oss << ',';
      }
      const FsmTransitionCov& tr = f.transitions[j];
      oss << R"({"from":")" << base::EscapeJson(tr.from_name) << R"(","to":")"
          << base::EscapeJson(tr.to_name) << R"(","from_val":)" << tr.from_val << R"(,"to_val":)"
          << tr.to_val << R"(,"hits":)" << tr.hits << '}';
    }
    oss << "]}";
  }

  // Holes summary for direct UI highlighting.
  oss << R"(],"holes":{"lines":[)";
  bool first = true;
  for (const LineCovItem& l : report.lines) {
    if (l.hits == 0u) {
      if (!first) {
        oss << ',';
      }
      first = false;
      oss << R"({"file":")" << base::EscapeJson(l.file) << R"(","line":)" << l.line
          << R"(,"scope":")" << base::EscapeJson(l.scope) << R"("})";
    }
  }
  oss << R"(],"branches":[)";
  first = true;
  for (const BranchCovItem& b : report.branches) {
    for (const BranchArmCov& a : b.arms) {
      if (a.hits == 0u) {
        if (!first) {
          oss << ',';
        }
        first = false;
        oss << R"({"file":")" << base::EscapeJson(b.file) << R"(","line":)" << b.line
            << R"(,"kind":")" << base::EscapeJson(b.kind) << R"(","arm":)" << a.index
            << R"(,"label":")" << base::EscapeJson(a.label) << R"("})";
      }
    }
  }
  oss << R"(],"fsm_states":[)";
  first = true;
  for (const FsmCovItem& f : report.fsms) {
    for (const FsmStateCov& s : f.states) {
      if (s.hits == 0u) {
        if (!first) {
          oss << ',';
        }
        first = false;
        oss << R"({"signal":")" << base::EscapeJson(f.full_path) << R"(","state":")"
            << base::EscapeJson(s.name) << R"(","value":)" << s.value << '}';
      }
    }
  }
  oss << R"(],"fsm_transitions":[)";
  first = true;
  for (const FsmCovItem& f : report.fsms) {
    for (const FsmTransitionCov& tr : f.transitions) {
      if (tr.hits == 0u) {
        if (!first) {
          oss << ',';
        }
        first = false;
        oss << R"({"signal":")" << base::EscapeJson(f.full_path) << R"(","from":")"
            << base::EscapeJson(tr.from_name) << R"(","to":")" << base::EscapeJson(tr.to_name)
            << R"("})";
      }
    }
  }
  oss << "]}}";
  return oss.str();
}

std::string FormatCodeCoverageUcisFragment(const CodeCoverageReport& report) {
  std::ostringstream oss;
  // Statement (Line) Coverage
  oss << "    <statementCoverage>\n";
  for (const LineCovItem& l : report.lines) {
    oss << "      <statementId file=\"" << l.file_id << "\" fileName=\"" << base::EscapeXml(l.file)
        << "\" line=\"" << l.line << "\" scope=\"" << base::EscapeXml(l.scope) << "\" module=\""
        << base::EscapeXml(l.module_name) << "\" excluded=\"" << (l.excluded ? "true" : "false")
        << "\">\n"
        << "        <contents coverageCount=\"" << l.hits << "\"/>\n"
        << "      </statementId>\n";
  }
  oss << "    </statementCoverage>\n";

  // Branch Coverage
  oss << "    <branchCoverage>\n";
  for (const BranchCovItem& b : report.branches) {
    oss << "      <branch file=\"" << b.file_id << "\" fileName=\"" << base::EscapeXml(b.file)
        << "\" line=\"" << b.line << "\" kind=\"" << base::EscapeXml(b.kind) << "\" condition=\""
        << base::EscapeXml(b.condition) << "\" scope=\"" << base::EscapeXml(b.scope)
        << "\" module=\"" << base::EscapeXml(b.module_name) << "\">\n";
    for (const BranchArmCov& a : b.arms) {
      oss << "        <branchBin index=\"" << a.index << "\" name=\"" << base::EscapeXml(a.label)
          << "\" excluded=\"" << (a.excluded ? "true" : "false") << "\">\n"
          << "          <contents coverageCount=\"" << a.hits << "\"/>\n"
          << "        </branchBin>\n";
    }
    oss << "      </branch>\n";
  }
  oss << "    </branchCoverage>\n";

  // Condition & MC/DC Coverage
  if (!report.conditions.empty()) {
    oss << "    <conditionCoverage>\n";
    for (const ConditionCovItem& c : report.conditions) {
      oss << "      <condition file=\"" << c.file_id << "\" fileName=\"" << base::EscapeXml(c.file)
          << "\" line=\"" << c.line << "\" kind=\"" << base::EscapeXml(c.kind) << "\" expr=\""
          << base::EscapeXml(c.expr) << "\" scope=\"" << base::EscapeXml(c.scope) << "\" module=\""
          << base::EscapeXml(c.module_name) << "\">\n";
      for (const ConditionAtomCov& a : c.atoms) {
        oss << "        <atom index=\"" << a.index << "\" expr=\"" << base::EscapeXml(a.expr)
            << "\" trueHits=\"" << a.true_hits << "\" falseHits=\"" << a.false_hits << "\" mcdc=\""
            << (a.mcdc_covered ? "true" : "false") << "\" excluded=\""
            << (a.excluded ? "true" : "false") << "\"/>\n";
      }
      for (const ConditionEvalRow& r : c.eval_rows) {
        oss << "        <evalRow bits=\"" << r.bits << "\" mask=\"" << r.mask << "\" decision=\""
            << (r.decision ? 1 : 0) << "\" coverageCount=\"" << r.hits << "\"/>\n";
      }
      oss << "      </condition>\n";
    }
    oss << "    </conditionCoverage>\n";
  }

  // Toggle Coverage (4-state bit-level)
  oss << "    <toggleCoverage>\n";
  for (const ToggleSignalCov& t : report.toggles) {
    oss << "      <toggleObject name=\"" << base::EscapeXml(t.full_path) << "\" scope=\""
        << base::EscapeXml(t.scope) << "\" module=\"" << base::EscapeXml(t.module_name)
        << "\" width=\"" << t.width << "\" strict2State=\""
        << (report.strict_2state_toggle ? "true" : "false") << "\">\n";
    for (const ToggleBitCov& tb : t.bits) {
      oss << "        <toggleBit bit=\"" << tb.bit << "\" excluded01=\""
          << (tb.excluded_01 ? "true" : "false") << "\" excluded10=\""
          << (tb.excluded_10 ? "true" : "false") << "\">\n"
          << R"(          <toggleBin name="0->1" coverageCount=")" << tb.rise_01 << "\"/>\n"
          << R"(          <toggleBin name="1->0" coverageCount=")" << tb.fall_10 << "\"/>\n"
          << R"(          <toggleBin name="to_x" coverageCount=")" << tb.to_x << "\"/>\n"
          << R"(          <toggleBin name="from_x" coverageCount=")" << tb.from_x << "\"/>\n"
          << R"(          <toggleBin name="to_z" coverageCount=")" << tb.to_z << "\"/>\n"
          << R"(          <toggleBin name="from_z" coverageCount=")" << tb.from_z << "\"/>\n"
          << "        </toggleBit>\n";
    }
    oss << "      </toggleObject>\n";
  }
  oss << "    </toggleCoverage>\n";

  // FSM Coverage
  oss << "    <fsmCoverage>\n";
  for (const FsmCovItem& f : report.fsms) {
    oss << "      <fsm name=\"" << base::EscapeXml(f.full_path) << "\" scope=\""
        << base::EscapeXml(f.scope) << "\" module=\"" << base::EscapeXml(f.module_name) << "\">\n";
    for (const FsmStateCov& s : f.states) {
      oss << "        <fsmState name=\"" << base::EscapeXml(s.name) << "\" value=\"" << s.value
          << "\" excluded=\"" << (s.excluded ? "true" : "false") << "\">\n"
          << "          <contents coverageCount=\"" << s.hits << "\"/>\n"
          << "        </fsmState>\n";
    }
    for (const FsmTransitionCov& tr : f.transitions) {
      oss << "        <fsmTransition from=\"" << base::EscapeXml(tr.from_name) << "\" to=\""
          << base::EscapeXml(tr.to_name) << "\" fromVal=\"" << tr.from_val << "\" toVal=\""
          << tr.to_val << "\" excluded=\"" << (tr.excluded ? "true" : "false") << "\">\n"
          << "          <contents coverageCount=\"" << tr.hits << "\"/>\n"
          << "        </fsmTransition>\n";
    }
    oss << "      </fsm>\n";
  }
  oss << "    </fsmCoverage>\n";
  return oss.str();
}

void CodeCoverageReport::SetRunContext(const ir::SimDesign& design, uint64_t ticks) {
  run = RunContext{
      .ticks = ticks, .precision_exp = design.timescale.precision_exp, .root_module = {}};
  const ir::SimScope* root = nullptr;
  for (const auto& scope : design.scopes) {
    if (scope.parent.IsValid()) {
      continue;
    }
    if (root != nullptr) {
      return;  // Aggregated coverage has no single root module.
    }
    root = &scope;
  }
  if (root != nullptr) {
    run->root_module = root->module_name;
  }
}

Status WriteCodeCoverageUcisXml(const CodeCoverageReport& code_report, std::string_view path,
                                const CoverageReport* func_report) {
  if (path.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "WriteCodeCoverageUcisXml: empty output path"));
  }
  SVPP_RETURN_IF_ERROR(base::EnsureParentDir(std::filesystem::path(path)));
  std::ofstream out(std::string(path), std::ios::out | std::ios::trunc);
  if (!out.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("WriteCodeCoverageUcisXml: failed to open '{}'", path)));
  }

  std::map<uint32_t, std::string> files;
  for (const LineCovItem& l : code_report.lines) {
    if (l.file_id > 0u) {
      files.emplace(l.file_id, l.file);
    }
  }
  for (const BranchCovItem& b : code_report.branches) {
    if (b.file_id > 0u) {
      files.emplace(b.file_id, b.file);
    }
  }

  out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  out << "<ucis:UCIS xmlns:ucis=\"UCIS\" ucisVersion=\"1.0\" writtenBy=\"sv++\">\n";
  out << "  <sourceFiles>\n";
  for (const auto& [fid, fpath] : files) {
    out << "    <sourceFile fileName=\"" << base::EscapeXml(fpath) << "\" id=\"" << fid << "\"/>\n";
  }
  out << "  </sourceFiles>\n";
  // A coverage report alone carries no pass/fail verdict.
  out << R"(  <historyNodes historyNodeId="1" logicalName="svpp_unified")";
  const auto& run = code_report.run;
  if (run && run->precision_exp >= -15 && run->precision_exp <= 0) {
    // Append decimal zeros for 10/100-unit ticks without overflowing a 64-bit time.
    constexpr std::array units{"s", "ms", "us", "ns", "ps", "fs"};
    const auto index = static_cast<size_t>((2 - run->precision_exp) / 3);
    const int zeros = 3 * static_cast<int>(index) + run->precision_exp;
    out << " simtime=\"" << run->ticks;
    if (run->ticks != 0) {
      out << std::string(static_cast<size_t>(zeros), '0');
    }
    out << "\" timeunit=\"" << units[index] << "\"";
  }
  out << "/>\n";
  out << "  <instanceCoverages name=\"svpp_design\"";
  if (run && !run->root_module.empty()) {
    out << " moduleName=\"" << base::EscapeXml(run->root_module) << "\"";
  }
  out << " instanceId=\"1\">\n";
  out << FormatCodeCoverageUcisFragment(code_report);

  if (func_report != nullptr && !func_report->covergroups.empty()) {
    out << "    <covergroupCoverage>\n";
    for (const CovergroupSummary& cg : func_report->covergroups) {
      out << "      <cgInstance name=\"" << base::EscapeXml(cg.inst_name) << "\" alias=\""
          << base::EscapeXml(cg.type_name) << "\">\n";
      out << "        <options weight=\"" << cg.weight << "\" goal=\"" << cg.goal
          << "\" at_least=\"" << cg.at_least << "\" auto_bin_max=\"" << cg.auto_bin_max
          << "\" per_instance=\"" << (cg.per_instance ? "true" : "false") << "\" merge_instances=\""
          << (cg.merge_instances ? "true" : "false") << "\"/>\n";
      for (const CoverpointSummary& cp : cg.coverpoints) {
        const uint32_t cp_al = cp.bins.empty() ? cg.at_least : cp.bins[0].at_least;
        out << "        <coverpoint name=\"" << base::EscapeXml(cp.name) << "\">\n";
        out << "          <options weight=\"" << cp.weight << "\" at_least=\"" << cp_al << "\"/>\n";
        for (const CoverageBinSummary& b : cp.bins) {
          const char* btype = b.is_illegal ? "illegal" : (b.is_ignore ? "ignore" : "default");
          out << "          <coverpointBin name=\"" << base::EscapeXml(b.name) << "\" type=\""
              << btype << "\" excluded=\"" << (b.excluded ? "true" : "false") << "\">\n";
          if (b.is_transition) {
            out << "            <sequence><contents coverageCount=\"" << b.hits << "\"/>";
            if (!b.sequences.empty()) {
              out << "<seqValue>" << base::EscapeXml(b.sequences[0]) << "</seqValue>";
            }
            out << "</sequence>\n";
          } else if (b.intervals.empty()) {
            out << R"(            <range from="0" to="0"><contents coverageCount=")" << b.hits
                << "\"/></range>\n";
          } else {
            for (size_t idx = 0; idx < b.intervals.size(); ++idx) {
              const uint64_t cnt = (idx == 0u) ? b.hits : 0u;
              out << "            <range from=\"" << b.intervals[idx].first << "\" to=\""
                  << b.intervals[idx].second << "\"><contents coverageCount=\"" << cnt
                  << "\"/></range>\n";
            }
          }
          out << "          </coverpointBin>\n";
        }
        out << "        </coverpoint>\n";
      }
      for (const CrossSummary& crs : cg.crosses) {
        const uint32_t cx_al = crs.bins.empty() ? cg.at_least : crs.bins[0].at_least;
        out << "        <cross name=\"" << base::EscapeXml(crs.name) << "\">\n";
        out << "          <options weight=\"" << crs.weight << "\" at_least=\"" << cx_al
            << "\"/>\n";
        if (!crs.bins.empty()) {
          for (const CoverageBinSummary& xb : crs.bins) {
            const char* btype = xb.is_illegal ? "illegal" : (xb.is_ignore ? "ignore" : "default");
            out << "          <crossBin name=\"" << base::EscapeXml(xb.name) << "\" type=\""
                << btype << "\" excluded=\"" << (xb.excluded ? "true" : "false")
                << R"("><contents coverageCount=")" << xb.hits << "\"/></crossBin>\n";
          }
        } else {
          for (uint32_t i = 0; i < crs.total_bins; ++i) {
            const uint64_t cnt = (i < crs.covered_bins) ? 1u : 0u;
            out << "          <crossBin name=\"bin_" << i
                << R"(" type="default"><contents coverageCount=")" << cnt << "\"/></crossBin>\n";
          }
        }
        out << "        </cross>\n";
      }
      out << "      </cgInstance>\n";
    }
    out << "    </covergroupCoverage>\n";
  }

  out << "  </instanceCoverages>\n";
  out << "</ucis:UCIS>\n";
  out.flush();
  if (!out.good()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("WriteCodeCoverageUcisXml: write failed for '{}'", path)));
  }
  return OkStatus();
}

}  // namespace svpp::sim
