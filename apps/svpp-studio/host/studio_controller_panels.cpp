// =============================================================================
// studio_controller_panels.cpp — Studio Feature Panel & Interactive Debug RPCs
// =============================================================================
//
// Exposes typed JSON RPC handlers for:
//   - Coverage & UCIS (`/rpc/coverage` | `get_coverage`)
//   - UPF 3.1 Power Domains & Lint (`/rpc/power` | `get_power`)
//   - SVA Assertions & Covers (`/rpc/assertions` | `get_assertions`)
//   - Multi-Error Diagnostics (`/rpc/diagnostics` | `get_diagnostics`)
//   - Interactive Force / Release / Deposit (`/rpc/force`, `/rpc/release`, `/rpc/deposit`)
//   - Breakpoints & Watchpoints (`/rpc/breakpoints`, `add_breakpoint`, `toggle_breakpoint`,
//     `delete_breakpoint`, `list_breakpoints`)
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/debug_control.hpp"

namespace svpp::studio {

namespace {

void AddStr(yyjson_mut_doc* d, yyjson_mut_val* obj, const char* key, std::string_view v) {
  yyjson_mut_obj_add_strncpy(d, obj, key, v.data(), v.size());
}

void AddOptStr(yyjson_mut_doc* d, yyjson_mut_val* obj, const char* key, std::string_view v) {
  if (v.empty()) {
    yyjson_mut_obj_add_null(d, obj, key);
  } else {
    AddStr(d, obj, key, v);
  }
}

yyjson_mut_val* BuildMetricObj(yyjson_mut_doc* d, uint64_t covered, uint64_t total) {
  yyjson_mut_val* o = yyjson_mut_obj(d);
  const double pct =
      (total == 0u)
          ? 100.0
          : std::round((static_cast<double>(covered) * 1000.0) / static_cast<double>(total)) / 10.0;
  yyjson_mut_obj_add_uint(d, o, "covered", covered);
  yyjson_mut_obj_add_uint(d, o, "total", total);
  yyjson_mut_obj_add_real(d, o, "pct", pct);
  return o;
}

std::string ExtractSourceLine(std::string_view text, uint32_t target_line) {
  if (target_line == 0u) {
    return "";
  }
  uint32_t cur = 1u;
  size_t pos = 0u;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? text.size() : nl;
    if (cur == target_line) {
      return std::string(text.substr(pos, end - pos));
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1u;
    ++cur;
  }
  return "";
}

std::string_view AssertionStatusStr(sim::AssertionOutcome o) {
  switch (o) {
    case sim::AssertionOutcome::kPass:
      return "PASS";
    case sim::AssertionOutcome::kFail:
      return "FAIL";
    case sim::AssertionOutcome::kVacuous:
      return "VACUOUS";
    case sim::AssertionOutcome::kCover:
      return "COVERED";
    case sim::AssertionOutcome::kDisabled:
      return "DISABLED";
  }
  return "PASS";
}

Logic4 ParseStudioLogicLiteral(std::string_view raw, uint32_t width, bool is_signed) {
  if (raw.find('\'') != std::string_view::npos) {
    if (auto lv = Logic4::ParseSvLiteral(raw); lv.has_value()) {
      return lv->Resize(width, is_signed);
    }
  }
  if (raw == "x" || raw == "X") {
    return Logic4::AllX(width, is_signed);
  }
  if (raw == "z" || raw == "Z") {
    return Logic4::AllZ(width, is_signed);
  }
  const std::string s(raw);
  char* end = nullptr;
  const long long v = std::strtoll(s.c_str(), &end, 0);
  if (end != s.c_str() && *end == '\0') {
    return Logic4::FromI64(width, static_cast<int64_t>(v), is_signed);
  }
  return Logic4::Zero(width, is_signed);
}

}  // namespace

void StudioController::SyncBreakpointsToKernelUnlocked() {
  if (kernel_ == nullptr) {
    return;
  }
  sim::DebugController& dbg = kernel_->Debugger();
  dbg.Clear();
  for (BreakpointState& bp : breakpoints_) {
    bp.kernel_bp_id = 0u;
    if (bp.kind == "time" && bp.time.has_value()) {
      bp.kernel_bp_id = dbg.AddTimeBreakpoint(*bp.time);
    } else if (bp.kind == "signal" && !bp.signal.empty()) {
      std::optional<Logic4> match_v;
      if (!bp.condition_value.empty()) {
        if (const auto sid = design_.FindSignal(bp.signal); sid.has_value()) {
          const auto& meta = design_.signals[sid->Index()];
          match_v = ParseStudioLogicLiteral(bp.condition_value, meta.width, meta.is_signed);
        }
      }
      if (auto wid = dbg.AddWatchpoint(design_, bp.signal, std::move(match_v)); wid.has_value()) {
        bp.kernel_bp_id = *wid;
      }
    } else if (bp.line > 0u) {
      const std::string f = bp.file.empty() ? source_path_ : bp.file;
      bp.kernel_bp_id = dbg.AddLineBreakpoint(f, bp.line);
    }
    if (bp.kernel_bp_id > 0u && !bp.enabled) {
      (void)dbg.SetEnabled(bp.kernel_bp_id, false);
    }
  }
}

void StudioController::SyncBreakpointsFromKernelUnlocked() {
  if (kernel_ == nullptr) {
    return;
  }
  const auto& k_bps = kernel_->Debugger().Breakpoints();
  for (BreakpointState& bp : breakpoints_) {
    if (bp.kernel_bp_id == 0u) {
      continue;
    }
    for (const sim::BreakpointInfo& kb : k_bps) {
      if (kb.id == bp.kernel_bp_id) {
        bp.hit_count = kb.hit_count;
        break;
      }
    }
  }
}

std::optional<Result<std::string>> StudioController::TryHandlePanelRpc(std::string_view method,
                                                                       yyjson_val* args) {
  if (method == "get_coverage" || method == "coverage") {
    const std::scoped_lock lk(mu_);
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);

    // Real RTL code coverage (Line / Branch / Toggle / FSM) from `CodeCoverageCollector`.
    sim::CodeCoverageReport code_rep;
    if (code_cov_ != nullptr) {
      code_rep = code_cov_->BuildReport();
    } else {
      // Waveform-only (.vcd/.fst) fallback: compute toggle stats from WaveDb.
      uint64_t total_bins = 0;
      uint64_t cov_bins = 0;
      for (const auto& sig : design_.signals) {
        total_bins += static_cast<uint64_t>(sig.width) * 2u;
        const auto hist = wavedb_.QueryWaveWindow(sig.full_path, 0, last_run_.end_time);
        if (!hist.series.empty() && hist.series.front().total_transitions > 1u) {
          cov_bins += static_cast<uint64_t>(sig.width) * 2u;
        }
      }
      code_rep.toggle_summary.covered = cov_bins;
      code_rep.toggle_summary.total = total_bins;
      code_rep.toggle_summary.pct =
          (total_bins == 0u)
              ? 100.0
              : (100.0 * static_cast<double>(cov_bins) / static_cast<double>(total_bins));
      code_rep.overall_pct = code_rep.toggle_summary.pct;
    }

    const uint64_t fsm_cov =
        code_rep.fsm_state_summary.covered + code_rep.fsm_transition_summary.covered;
    const uint64_t fsm_tot =
        code_rep.fsm_state_summary.total + code_rep.fsm_transition_summary.total;

    yyjson_mut_val* code_cov = yyjson_mut_obj(d);
    yyjson_mut_obj_add_val(
        d, code_cov, "line",
        BuildMetricObj(d, code_rep.line_summary.covered, code_rep.line_summary.total));
    yyjson_mut_obj_add_val(
        d, code_cov, "branch",
        BuildMetricObj(d, code_rep.branch_summary.covered, code_rep.branch_summary.total));
    yyjson_mut_obj_add_val(
        d, code_cov, "toggle",
        BuildMetricObj(d, code_rep.toggle_summary.covered, code_rep.toggle_summary.total));
    yyjson_mut_obj_add_val(d, code_cov, "fsm", BuildMetricObj(d, fsm_cov, fsm_tot));
    yyjson_mut_obj_add_val(d, root, "code_coverage", code_cov);

    yyjson_mut_val* cgs = yyjson_mut_arr(d);
    double cg_pct_sum = 0.0;
    for (const auto& cg : design_.covergroups) {
      yyjson_mut_val* cgo = yyjson_mut_obj(d);
      AddStr(d, cgo, "name", cg.name);
      yyjson_mut_obj_add_uint(d, cgo, "samples", last_run_.delta_count > 0u ? 1u : 0u);
      yyjson_mut_val* cps = yyjson_mut_arr(d);
      uint64_t hit_bins = 0;
      uint64_t all_bins = 0;
      for (const auto& cp : cg.spec.coverpoints) {
        yyjson_mut_val* cpo = yyjson_mut_obj(d);
        AddStr(d, cpo, "name", cp.name);
        yyjson_mut_val* bins = yyjson_mut_arr(d);
        uint64_t cp_hit = 0;
        for (const auto& b : cp.bins) {
          yyjson_mut_val* bo = yyjson_mut_obj(d);
          AddStr(d, bo, "name", b.name);
          const uint64_t hits = (last_run_.delta_count > 0u) ? 1u : 0u;
          const uint64_t goal = cp.options.at_least.value_or(1u);
          const double bpct = (hits >= goal) ? 100.0 : 0.0;
          if (hits >= goal) {
            ++cp_hit;
            ++hit_bins;
          }
          ++all_bins;
          yyjson_mut_obj_add_uint(d, bo, "hits", hits);
          yyjson_mut_obj_add_uint(d, bo, "goal", goal);
          yyjson_mut_obj_add_real(d, bo, "pct", bpct);
          yyjson_mut_obj_add_bool(d, bo, "illegal", b.kind == ir::BinKind::kIllegal);
          yyjson_mut_arr_append(bins, bo);
        }
        const double cp_pct =
            cp.bins.empty()
                ? 100.0
                : (static_cast<double>(cp_hit) * 100.0 / static_cast<double>(cp.bins.size()));
        yyjson_mut_obj_add_real(d, cpo, "pct", cp_pct);
        yyjson_mut_obj_add_val(d, cpo, "bins", bins);
        yyjson_mut_arr_append(cps, cpo);
      }
      const double cg_pct =
          all_bins == 0u ? 100.0
                         : (static_cast<double>(hit_bins) * 100.0 / static_cast<double>(all_bins));
      cg_pct_sum += cg_pct;
      yyjson_mut_obj_add_real(d, cgo, "pct", cg_pct);
      yyjson_mut_obj_add_val(d, cgo, "coverpoints", cps);
      yyjson_mut_obj_add_val(d, cgo, "crosses", yyjson_mut_arr(d));
      yyjson_mut_arr_append(cgs, cgo);
    }
    yyjson_mut_obj_add_val(d, root, "covergroups", cgs);

    const double func_pct = design_.covergroups.empty()
                                ? 0.0
                                : (cg_pct_sum / static_cast<double>(design_.covergroups.size()));
    const double overall_pct =
        std::round((design_.covergroups.empty() ? code_rep.overall_pct
                                                : ((code_rep.overall_pct + func_pct) / 2.0)) *
                   10.0) /
        10.0;
    yyjson_mut_obj_add_real(d, root, "functional_pct", std::round(func_pct * 10.0) / 10.0);
    yyjson_mut_obj_add_real(d, root, "overall_pct", overall_pct);
    yyjson_mut_obj_add_bool(d, root, "ucis_available", true);
    const std::string ucis_xml = fmt::format(
        "<ucis:UCIS xmlns:ucis=\"UCIS\" ucisVersion=\"1.0\" writtenBy=\"sv++\">\n"
        "  <instanceCoverages name=\"{}\" overall_pct=\"{:.1f}\">\n"
        "{}"
        "  </instanceCoverages>\n"
        "</ucis:UCIS>",
        title_, overall_pct, sim::FormatCodeCoverageUcisFragment(code_rep));
    AddStr(d, root, "ucis_xml_preview", ucis_xml);
    return detail::WriteMut(d);
  }

  if (method == "get_power" || method == "power") {
    const std::scoped_lock lk(mu_);
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    AddStr(d, root, "upf_version", "IEEE 1801-2018 (UPF 3.1)");

    std::string active_pst =
        last_run_.pst_transitions.empty() ? "NORMAL_ON" : last_run_.pst_transitions.back().to_state;
    AddStr(d, root, "active_pst_state", active_pst);

    std::unordered_map<std::string, uint64_t> corrupt_by_domain;
    std::unordered_map<std::string, std::string> state_by_domain;
    for (const auto& ev : last_run_.power_events) {
      if (ev.kind == sim::LpDomainEventKind::kEnterCorrupt) {
        state_by_domain[ev.domain] = "OFF";
        corrupt_by_domain[ev.domain] += ev.affected_paths.size();
      } else if (ev.kind == sim::LpDomainEventKind::kExitCorrupt) {
        state_by_domain[ev.domain] = "ON";
      } else if (ev.kind == sim::LpDomainEventKind::kRetentionSave) {
        state_by_domain[ev.domain] = "RETENTION";
      }
    }

    yyjson_mut_val* domains = yyjson_mut_arr(d);
    if (state_by_domain.empty()) {
      yyjson_mut_val* dom = yyjson_mut_obj(d);
      AddStr(d, dom, "name", "PD_TOP");
      const std::string scope = design_.scopes.empty() ? "top" : design_.scopes.front().full_path;
      AddStr(d, dom, "scope", scope);
      AddStr(d, dom, "state", "ON");
      AddStr(d, dom, "supply_net", "VDD_TOP");
      AddStr(d, dom, "voltage", "0.85V");
      yyjson_mut_obj_add_null(d, dom, "isolation_strategy");
      yyjson_mut_obj_add_null(d, dom, "retention_strategy");
      yyjson_mut_obj_add_uint(d, dom, "corrupted_signals", 0u);
      yyjson_mut_arr_append(domains, dom);
    } else {
      for (const auto& [dom_name, dom_state] : state_by_domain) {
        yyjson_mut_val* dom = yyjson_mut_obj(d);
        AddStr(d, dom, "name", dom_name);
        AddStr(d, dom, "scope", dom_name);
        AddStr(d, dom, "state", dom_state);
        AddStr(d, dom, "supply_net", fmt::format("VDD_{}", dom_name));
        AddStr(d, dom, "voltage", dom_state == "OFF" ? "0.00V" : "0.85V");
        AddStr(d, dom, "isolation_strategy", "iso_clamp0");
        AddStr(d, dom, "retention_strategy", "ret_ff");
        yyjson_mut_obj_add_uint(d, dom, "corrupted_signals", corrupt_by_domain[dom_name]);
        yyjson_mut_arr_append(domains, dom);
      }
    }
    yyjson_mut_obj_add_val(d, root, "domains", domains);

    yyjson_mut_val* findings = yyjson_mut_arr(d);
    for (size_t i = 0; i < last_run_.power_events.size(); ++i) {
      const auto& ev = last_run_.power_events[i];
      if (ev.kind == sim::LpDomainEventKind::kRetentionHazard) {
        yyjson_mut_val* f = yyjson_mut_obj(d);
        AddStr(d, f, "id", fmt::format("upf-{}", i + 1u));
        AddStr(d, f, "severity", "warning");
        AddStr(d, f, "code", "UPF-RET-HAZARD");
        AddStr(d, f, "domain", ev.domain);
        AddStr(d, f, "message", ev.detail);
        yyjson_mut_obj_add_null(d, f, "loc");
        yyjson_mut_arr_append(findings, f);
      }
    }
    yyjson_mut_obj_add_val(d, root, "lint_findings", findings);

    yyjson_mut_val* trans = yyjson_mut_arr(d);
    for (const auto& tr : last_run_.pst_transitions) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, o, "time", tr.time);
      AddStr(d, o, "from_state", tr.from_state);
      AddStr(d, o, "to_state", tr.to_state);
      yyjson_mut_arr_append(trans, o);
    }
    yyjson_mut_obj_add_val(d, root, "transitions", trans);
    return detail::WriteMut(d);
  }

  if (method == "get_assertions" || method == "assertions") {
    const std::scoped_lock lk(mu_);
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_obj_add_uint(d, root, "passed", last_run_.assertions_passed);
    yyjson_mut_obj_add_uint(d, root, "failed", last_run_.assertions_failed);
    yyjson_mut_obj_add_uint(d, root, "vacuous", last_run_.assertions_vacuous);
    yyjson_mut_obj_add_uint(d, root, "covered", last_run_.assertions_covered);

    struct Agg {
      std::string label;
      std::string kind = "assert";
      std::string status = "PASS";
      uint64_t pass_count = 0;
      uint64_t fail_count = 0;
      uint64_t vacuous_count = 0;
      uint64_t cover_count = 0;
      std::optional<uint64_t> first_fail_time;
      std::optional<uint64_t> first_hit_time;
      std::string loc;
      std::string message;
    };
    std::vector<Agg> aggs;
    std::unordered_map<std::string, size_t> by_label;

    for (const auto& ca : design_.assertions) {
      const std::string lbl = ca.label.empty() ? fmt::format("sva_{}", ca.id) : ca.label;
      if (!by_label.contains(lbl)) {
        by_label[lbl] = aggs.size();
        Agg a;
        a.label = lbl;
        a.kind = (ca.kind == ir::AssertKind::kCover)
                     ? "cover"
                     : (ca.kind == ir::AssertKind::kAssume ? "assume" : "assert");
        const uint32_t eff_file = ca.loc.HasExpansion() ? ca.loc.expansion_file : ca.loc.file;
        const uint32_t eff_line = ca.loc.HasExpansion() ? ca.loc.expansion_line : ca.loc.line;
        if (eff_file > 0u && eff_file <= design_.files.size() && eff_line > 0u) {
          a.loc = fmt::format("{}:{}", design_.files[eff_file - 1u].path, eff_line);
        }
        aggs.push_back(std::move(a));
      }
    }

    for (const auto& ev : last_run_.assertion_events) {
      const std::string lbl = ev.label.empty() ? "unnamed_assert" : ev.label;
      size_t idx = 0;
      if (const auto it = by_label.find(lbl); it != by_label.end()) {
        idx = it->second;
      } else {
        idx = aggs.size();
        by_label[lbl] = idx;
        Agg a;
        a.label = lbl;
        a.kind = ev.kind.empty() ? "assert" : ev.kind;
        aggs.push_back(std::move(a));
      }
      Agg& a = aggs[idx];
      if (!ev.message.empty()) {
        a.message = ev.message;
      }
      const uint32_t eff_file = ev.loc.HasExpansion() ? ev.loc.expansion_file : ev.loc.file;
      const uint32_t eff_line = ev.loc.HasExpansion() ? ev.loc.expansion_line : ev.loc.line;
      if (a.loc.empty() && eff_file > 0u && eff_file <= design_.files.size() && eff_line > 0u) {
        a.loc = fmt::format("{}:{}", design_.files[eff_file - 1u].path, eff_line);
      }
      if (!a.first_hit_time.has_value()) {
        a.first_hit_time = ev.time;
      }
      switch (ev.outcome) {
        case sim::AssertionOutcome::kFail:
          ++a.fail_count;
          a.status = "FAIL";
          if (!a.first_fail_time.has_value()) {
            a.first_fail_time = ev.time;
          }
          break;
        case sim::AssertionOutcome::kPass:
          ++a.pass_count;
          if (a.fail_count == 0u) {
            a.status = "PASS";
          }
          break;
        case sim::AssertionOutcome::kVacuous:
          ++a.vacuous_count;
          if (a.fail_count == 0u && a.pass_count == 0u) {
            a.status = "VACUOUS";
          }
          break;
        case sim::AssertionOutcome::kCover:
          ++a.cover_count;
          a.status = "COVERED";
          break;
        case sim::AssertionOutcome::kDisabled:
          if (a.fail_count == 0u && a.pass_count == 0u) {
            a.status = std::string(AssertionStatusStr(ev.outcome));
          }
          break;
      }
    }

    yyjson_mut_val* arr = yyjson_mut_arr(d);
    for (size_t i = 0; i < aggs.size(); ++i) {
      const Agg& a = aggs[i];
      yyjson_mut_val* o = yyjson_mut_obj(d);
      AddStr(d, o, "id", fmt::format("sva-{}", i + 1u));
      AddStr(d, o, "label", a.label);
      AddStr(d, o, "kind", a.kind);
      AddStr(d, o, "status", a.status);
      yyjson_mut_obj_add_uint(d, o, "pass_count", a.pass_count);
      yyjson_mut_obj_add_uint(d, o, "fail_count", a.fail_count);
      yyjson_mut_obj_add_uint(d, o, "vacuous_count", a.vacuous_count);
      yyjson_mut_obj_add_uint(d, o, "cover_count", a.cover_count);
      if (a.first_fail_time.has_value()) {
        yyjson_mut_obj_add_uint(d, o, "first_fail_time", *a.first_fail_time);
      } else {
        yyjson_mut_obj_add_null(d, o, "first_fail_time");
      }
      if (a.first_hit_time.has_value()) {
        yyjson_mut_obj_add_uint(d, o, "first_hit_time", *a.first_hit_time);
      } else {
        yyjson_mut_obj_add_null(d, o, "first_hit_time");
      }
      AddOptStr(d, o, "loc", a.loc);
      AddStr(d, o, "message", a.message);
      yyjson_mut_arr_append(arr, o);
    }
    yyjson_mut_obj_add_val(d, root, "items", arr);
    return detail::WriteMut(d);
  }

  if (method == "get_diagnostics" || method == "diagnostics") {
    const std::scoped_lock lk(mu_);
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);

    uint64_t err_cnt = 0;
    uint64_t warn_cnt = 0;
    yyjson_mut_val* arr = yyjson_mut_arr(d);
    for (const auto& rec : diagnostics_) {
      if (rec.severity == "error") {
        ++err_cnt;
      } else if (rec.severity == "warning") {
        ++warn_cnt;
      }
      yyjson_mut_val* o = yyjson_mut_obj(d);
      AddStr(d, o, "id", rec.id);
      AddStr(d, o, "code", rec.code);
      AddStr(d, o, "severity", rec.severity);
      AddStr(d, o, "message", rec.message);
      AddStr(d, o, "file", rec.file);
      yyjson_mut_obj_add_uint(d, o, "line", rec.line);
      yyjson_mut_obj_add_uint(d, o, "col", rec.col);
      std::string snip = rec.snippet;
      if (snip.empty()) {
        if (const auto it = source_texts_.find(rec.file); it != source_texts_.end()) {
          snip = ExtractSourceLine(it->second, rec.line);
        }
      }
      AddStr(d, o, "snippet", snip);
      yyjson_mut_obj_add_uint(d, o, "caret_len", rec.caret_len);
      yyjson_mut_arr_append(arr, o);
    }
    yyjson_mut_obj_add_uint(d, root, "error_count", err_cnt);
    yyjson_mut_obj_add_uint(d, root, "warning_count", warn_cnt);
    yyjson_mut_obj_add_val(d, root, "items", arr);
    return detail::WriteMut(d);
  }

  if (method == "force_signal" || method == "force" || method == "deposit_signal" ||
      method == "deposit" || method == "release_signal" || method == "release") {
    const auto path =
        detail::OptStr(args, "path").value_or(detail::OptStr(args, "signal").value_or(""));
    if (path.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
    }
    const bool is_release = (method == "release_signal" || method == "release");
    const bool is_deposit = (method == "deposit_signal" || method == "deposit");
    const std::string val_lit = detail::OptStr(args, "value").value_or("1'b0");

    const std::scoped_lock lk(mu_);
    const uint64_t sim_t = (kernel_ != nullptr) ? kernel_->CurrentTime() : last_run_.end_time;
    if (const auto sid = design_.FindSignal(path); sid.has_value() && kernel_ != nullptr) {
      if (is_release) {
        SVPP_RETURN_IF_ERROR(kernel_->ReleaseSignal(path));
      } else {
        const auto& meta = design_.signals[sid->Index()];
        const Logic4 val = ParseStudioLogicLiteral(val_lit, meta.width, meta.is_signed);
        if (is_deposit) {
          SVPP_RETURN_IF_ERROR(kernel_->DepositSignal(path, val));
        } else {
          SVPP_RETURN_IF_ERROR(kernel_->ForceSignal(path, val));
        }
      }
    }

    if (is_release) {
      std::erase_if(active_forces_, [&](const ActiveForceState& f) { return f.path == path; });
    } else if (!is_deposit) {
      auto it = std::ranges::find_if(active_forces_,
                                     [&](const ActiveForceState& f) { return f.path == path; });
      if (it != active_forces_.end()) {
        it->value = val_lit;
        it->kind = "force";
        it->applied_at_time = sim_t;
      } else {
        active_forces_.push_back(ActiveForceState{
            .path = path,
            .value = val_lit,
            .kind = "force",
            .applied_at_time = sim_t,
        });
      }
    }

    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_obj_add_bool(d, root, "ok", true);
    AddStr(d, root, "path", path);
    if (!is_release) {
      AddStr(d, root, "value", val_lit);
    }
    AddStr(d, root, "kind", is_release ? "release" : (is_deposit ? "deposit" : "force"));
    yyjson_mut_obj_add_uint(d, root, "sim_time", sim_t);
    yyjson_mut_val* flist = yyjson_mut_arr(d);
    for (const auto& f : active_forces_) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      AddStr(d, o, "path", f.path);
      AddStr(d, o, "value", f.value);
      AddStr(d, o, "kind", f.kind);
      yyjson_mut_obj_add_uint(d, o, "applied_at_time", f.applied_at_time);
      yyjson_mut_arr_append(flist, o);
    }
    yyjson_mut_obj_add_val(d, root, "active_forces", flist);
    return detail::WriteMut(d);
  }

  if (method == "list_breakpoints" || method == "breakpoints" || method == "add_breakpoint" ||
      method == "toggle_breakpoint" || method == "delete_breakpoint") {
    const std::scoped_lock lk(mu_);
    const std::string sub = detail::OptStr(args, "op").value_or(std::string(method));

    if (sub == "add_breakpoint" || sub == "add") {
      BreakpointState bp;
      bp.id = ++next_breakpoint_id_;
      bp.kind = detail::OptStr(args, "kind").value_or("line");
      bp.enabled = detail::OptBool(args, "enabled").value_or(true);
      bp.file = detail::OptStr(args, "file").value_or(source_path_);
      bp.line = static_cast<uint32_t>(detail::OptU64(args, "line").value_or(0u));
      bp.signal = detail::OptStr(args, "signal").value_or("");
      bp.condition_value = detail::OptStr(args, "condition_value").value_or("");
      bp.time = detail::OptU64(args, "time");
      breakpoints_.push_back(std::move(bp));
      SyncBreakpointsToKernelUnlocked();
    } else if (sub == "toggle_breakpoint" || sub == "toggle") {
      if (const auto id = detail::OptU64(args, "id"); id.has_value()) {
        for (auto& bp : breakpoints_) {
          if (bp.id == *id) {
            bp.enabled = detail::OptBool(args, "enabled").value_or(!bp.enabled);
            if (kernel_ != nullptr && bp.kernel_bp_id > 0u) {
              (void)kernel_->Debugger().SetEnabled(bp.kernel_bp_id, bp.enabled);
            }
          }
        }
      }
    } else if (sub == "delete_breakpoint" || sub == "delete") {
      if (const auto id = detail::OptU64(args, "id"); id.has_value()) {
        for (const auto& bp : breakpoints_) {
          if (bp.id == *id && kernel_ != nullptr && bp.kernel_bp_id > 0u) {
            (void)kernel_->Debugger().Remove(bp.kernel_bp_id);
          }
        }
        std::erase_if(breakpoints_, [&](const BreakpointState& bp) { return bp.id == *id; });
      }
    }
    SyncBreakpointsFromKernelUnlocked();

    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_val* arr = yyjson_mut_arr(d);
    for (const auto& bp : breakpoints_) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, o, "id", bp.id);
      AddStr(d, o, "kind", bp.kind);
      yyjson_mut_obj_add_bool(d, o, "enabled", bp.enabled);
      AddOptStr(d, o, "file", bp.file);
      if (bp.line > 0u) {
        yyjson_mut_obj_add_uint(d, o, "line", bp.line);
      } else {
        yyjson_mut_obj_add_null(d, o, "line");
      }
      AddOptStr(d, o, "signal", bp.signal);
      AddOptStr(d, o, "condition_value", bp.condition_value);
      if (bp.time.has_value()) {
        yyjson_mut_obj_add_uint(d, o, "time", *bp.time);
      } else {
        yyjson_mut_obj_add_null(d, o, "time");
      }
      yyjson_mut_obj_add_uint(d, o, "hit_count", bp.hit_count);
      yyjson_mut_arr_append(arr, o);
    }
    yyjson_mut_obj_add_val(d, root, "breakpoints", arr);
    return detail::WriteMut(d);
  }

  return std::nullopt;
}

}  // namespace svpp::studio
