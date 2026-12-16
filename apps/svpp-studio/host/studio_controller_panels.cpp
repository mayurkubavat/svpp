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
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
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
  yyjson_mut_obj_add_uint(d, o, "covered", covered);
  yyjson_mut_obj_add_uint(d, o, "total", total);
  if (total == 0u) {
    yyjson_mut_obj_add_null(d, o, "pct");
  } else {
    const double pct =
        std::round(static_cast<double>(covered) * 1000.0 / static_cast<double>(total)) / 10.0;
    yyjson_mut_obj_add_real(d, o, "pct", pct);
  }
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

// Validate the entire token before resizing it. The SDK masks high digits to the
// literal width and accepts whitespace within numbers, both unsafe for interactive edits.
std::optional<Logic4> ParseStudioLogicLiteral(std::string_view raw, uint32_t width,
                                              bool is_signed) {
  if (width == 0u || raw.empty() || raw.find_first_of(" \t\n\r\v\f") != std::string_view::npos) {
    return std::nullopt;
  }
  if (raw == "x" || raw == "X" || raw == "'x" || raw == "'X") {
    return Logic4::AllX(width, is_signed);
  }
  if (raw == "z" || raw == "Z" || raw == "'z" || raw == "'Z" || raw == "'?") {
    return Logic4::AllZ(width, is_signed);
  }
  if (raw == "'0" || raw == "'1") {
    return Logic4::FromI64(width, raw == "'0" ? 0 : -1, is_signed);
  }

  const size_t tick = raw.find('\'');
  if (tick == std::string_view::npos) {
    if (raw.front() == '-') {
      int64_t value = 0;
      const auto [end, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), value);
      if (ec != std::errc{} || end != raw.data() + raw.size() ||
          (width < 64u && value < -static_cast<int64_t>(uint64_t{1} << (width - 1u)))) {
        return std::nullopt;
      }
      return Logic4::FromI64(width, value, is_signed);
    }
    if (raw.starts_with('+')) {
      raw.remove_prefix(1);
    }
    const bool hex = raw.starts_with("0x") || raw.starts_with("0X");
    if (hex) {
      raw.remove_prefix(2);
    }
    uint64_t value = 0;
    const auto [end, ec] =
        std::from_chars(raw.data(), raw.data() + raw.size(), value, hex ? 16 : 10);
    if (ec != std::errc{} || end != raw.data() + raw.size() ||
        (width < 64u && (value >> width) != 0u)) {
      return std::nullopt;
    }
    return Logic4::FromU64(width, value, is_signed);
  }

  uint32_t literal_width = width;
  if (tick != 0u) {
    const auto size = raw.substr(0, tick);
    const auto [end, ec] = std::from_chars(size.data(), size.data() + size.size(), literal_width);
    if (ec != std::errc{} || end != size.data() + size.size() || literal_width == 0u) {
      return std::nullopt;
    }
  }
  auto body = raw.substr(tick + 1);
  if (body.starts_with('s') || body.starts_with('S')) {
    body.remove_prefix(1);
  }
  if (body.size() < 2u || !std::string_view("bBoOdDhH").contains(body.front()) || body[1] == '_' ||
      body.size() > std::numeric_limits<uint32_t>::max() / 4u) {
    return std::nullopt;
  }
  // Bound allocation by input length and the destination, never the supplied width.
  // Four bits per digit cover all radices except decimal, which parses as uint64_t.
  const uint32_t kept = std::min(width, literal_width);
  const uint32_t check_width = std::max({kept, 64u, static_cast<uint32_t>(body.size()) * 4u});
  const auto parsed = Logic4::ParseSvLiteral(fmt::format("{}{}", check_width, raw.substr(tick)));
  if (!parsed) {
    return std::nullopt;
  }
  // Only discard zero padding or a uniform sign/X/Z extension. A signed literal
  // still cannot contain significant digits beyond its own declared width.
  if (kept < check_width) {
    const Bit4 pad = parsed->Bit(kept);
    if (pad != Bit4::kZero && pad != parsed->Bit(kept - 1u)) {
      return std::nullopt;
    }
    if (pad == Bit4::kOne && !parsed->IsSigned()) {
      return std::nullopt;
    }
    for (uint32_t i = kept; i < check_width; ++i) {
      const Bit4 expected = (i >= literal_width && pad == Bit4::kOne) ? Bit4::kZero : pad;
      if (parsed->Bit(i) != expected) {
        return std::nullopt;
      }
    }
  }
  return parsed->Resize(kept, parsed->IsSigned())
      .Resize(width, parsed->IsSigned())
      .Resize(width, is_signed);
}

}  // namespace

std::optional<sim::CodeCoverageReport> StudioController::BuildCodeCoverageReportUnlocked() const {
  if (code_cov_ != nullptr) {
    auto rep = code_cov_->BuildReport();
    if (rep.line_summary.total || rep.branch_summary.total || rep.toggle_summary.total ||
        rep.fsm_state_summary.total || rep.fsm_transition_summary.total) {
      return rep;
    }
    return std::nullopt;
  }
  // Adjacent retained samples in a compacted trace need not be adjacent in the run.
  if (wavedb_.IsTruncated() || wavedb_.DroppedTransitions() != 0u) {
    return std::nullopt;
  }
  // Use the live collector's per-bit 0->1 and 1->0 rules. Never turn an X/Z
  // boundary, an analog sample, or a missing signal history into a binary edge.
  const auto& records = wavedb_.Signals();
  sim::CodeCoverageCollector collector(design_);
  for (const auto& rec : records) {
    if (rec.is_real) {
      continue;
    }
    for (size_t i = 1; i < rec.transitions.size(); ++i) {
      collector.RecordSignalChange(rec.id, rec.transitions[i - 1u].value, rec.transitions[i].value);
    }
  }
  auto rep = collector.BuildReport();
  std::erase_if(rep.toggles, [&](const sim::ToggleSignalCov& item) {
    const auto& rec = records[item.signal.Index()];
    return rec.is_real || rec.transitions.empty();
  });
  rep.toggle_summary = {};
  for (const auto& item : rep.toggles) {
    rep.toggle_summary.covered += item.covered_bins;
    rep.toggle_summary.total += item.total_bins;
  }
  if (rep.toggle_summary.total == 0u) {
    return std::nullopt;
  }
  rep.toggle_summary.pct = 100.0 * static_cast<double>(rep.toggle_summary.covered) /
                           static_cast<double>(rep.toggle_summary.total);
  return rep;
}

Status StudioController::ExportUcisToPath(const std::filesystem::path& path) {
  std::optional<sim::CodeCoverageReport> rep;
  {
    const std::scoped_lock lk(mu_);
    rep = BuildCodeCoverageReportUnlocked();
    if (rep && kernel_ && code_cov_) {
      rep->SetRunContext(design_, kernel_->CurrentTime());
    }
  }
  if (!rep) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "no measured coverage available for export"));
  }
  SVPP_RETURN_IF_ERROR(sim::WriteCodeCoverageUcisXml(*rep, path.string(), nullptr));
  {
    const std::scoped_lock lk(mu_);
    console_.push_back(ConsoleLine{
        .source = "coverage",
        .headline = fmt::format("Exported UCIS XML {}", path.filename().string()),
        .detail = path.string(),
    });
  }
  return OkStatus();
}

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
          match_v = ParseStudioLogicLiteral(bp.condition_value, meta.width, meta.is_signed)
                        .value_or(Logic4::Zero(meta.width, meta.is_signed));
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

    const auto measured = BuildCodeCoverageReportUnlocked();
    const sim::CodeCoverageReport empty;
    const auto& code_rep = measured ? *measured : empty;
    AddStr(d, root, "source", code_cov_ ? "simulation" : "waveform");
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

    // Desktop kernels have no functional coverage collector. A declaration or
    // an elapsed delta cycle provides no evidence of a sampled bin.
    yyjson_mut_obj_add_val(d, root, "covergroups", yyjson_mut_arr(d));
    yyjson_mut_obj_add_null(d, root, "functional_pct");
    if (measured && code_cov_) {
      yyjson_mut_obj_add_real(d, root, "overall_pct",
                              std::round(code_rep.overall_pct * 10.0) / 10.0);
    } else {
      yyjson_mut_obj_add_null(d, root, "overall_pct");
    }
    yyjson_mut_obj_add_bool(d, root, "ucis_available", measured.has_value());
    if (measured) {
      const std::string ucis_xml = fmt::format(
          "<ucis:UCIS xmlns:ucis=\"UCIS\" ucisVersion=\"1.0\" writtenBy=\"sv++\">\n"
          "  <instanceCoverages name=\"svpp_design\">\n"
          "{}"
          "  </instanceCoverages>\n"
          "</ucis:UCIS>",
          sim::FormatCodeCoverageUcisFragment(code_rep));
      AddStr(d, root, "ucis_xml_preview", ucis_xml);
    }
    return detail::WriteMut(d);
  }

  if (method == "get_power" || method == "power") {
    const std::scoped_lock lk(mu_);
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    AddStr(d, root, "upf_version", "IEEE 1801-2018 (UPF 3.1)");

    yyjson_mut_obj_add_bool(d, root, "available",
                            !last_run_.power_events.empty() || !last_run_.pst_transitions.empty());
    yyjson_mut_obj_add_bool(d, root, "lint_available", false);
    if (last_run_.pst_transitions.empty()) {
      yyjson_mut_obj_add_null(d, root, "active_pst_state");
    } else {
      AddStr(d, root, "active_pst_state", last_run_.pst_transitions.back().to_state);
    }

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
    for (const auto& [dom_name, dom_state] : state_by_domain) {
      yyjson_mut_val* dom = yyjson_mut_obj(d);
      AddStr(d, dom, "name", dom_name);
      AddStr(d, dom, "state", dom_state);
      yyjson_mut_obj_add_null(d, dom, "scope");
      yyjson_mut_obj_add_null(d, dom, "supply_net");
      yyjson_mut_obj_add_null(d, dom, "voltage");
      yyjson_mut_obj_add_null(d, dom, "isolation_strategy");
      yyjson_mut_obj_add_null(d, dom, "retention_strategy");
      yyjson_mut_obj_add_uint(d, dom, "corrupted_signals", corrupt_by_domain[dom_name]);
      yyjson_mut_arr_append(domains, dom);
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
      std::string kind;
      std::string_view status = "UNEVALUATED";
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
    std::unordered_map<std::string, size_t> by_site;
    // Concurrent labels can include instance names. Immediate labels can be
    // identical even for different columns on the same source line.
    auto find_site = [&](std::string_view label, std::string_view kind, bool concurrent,
                         SourceLoc loc) -> Agg& {
      const auto key = fmt::format("{}:{}:{}:{}:{}:{}:{}:{}", loc.file, loc.line, loc.column,
                                   loc.expansion_file, loc.expansion_line, concurrent, kind, label);
      const auto [it, inserted] = by_site.try_emplace(key, aggs.size());
      if (inserted) {
        auto& site = aggs.emplace_back();
        site.label = label.empty() ? "unnamed_assert" : label;
        site.kind = kind;
        const auto file = loc.HasExpansion() ? loc.expansion_file : loc.file;
        const auto line = loc.HasExpansion() ? loc.expansion_line : loc.line;
        if (file > 0u && file <= design_.files.size() && line > 0u) {
          site.loc = fmt::format("{}:{}", design_.files[file - 1u].path, line);
        }
      }
      return aggs[it->second];
    };

    for (const auto& ca : design_.assertions) {
      const auto kind = ca.kind == ir::AssertKind::kCover    ? "cover"
                        : ca.kind == ir::AssertKind::kAssume ? "assume"
                                                             : "assert";
      find_site(ca.label, kind, true, ca.loc);
    }

    for (const auto& ev : last_run_.assertion_events) {
      auto& a = find_site(ev.label, ev.kind.empty() ? "assert" : ev.kind, ev.is_concurrent, ev.loc);
      if (!a.first_hit_time || ev.time < *a.first_hit_time) {
        a.first_hit_time = ev.time;
      }
      bool select_event = false;
      switch (ev.outcome) {
        case sim::AssertionOutcome::kFail:
          ++a.fail_count;
          if (!a.first_fail_time || ev.time < *a.first_fail_time) {
            a.first_fail_time = ev.time;
            select_event = true;
          }
          break;
        case sim::AssertionOutcome::kPass:
          ++a.pass_count;
          select_event = a.fail_count == 0u;
          break;
        case sim::AssertionOutcome::kVacuous:
          ++a.vacuous_count;
          select_event = a.fail_count == 0u && a.pass_count == 0u && a.cover_count == 0u;
          break;
        case sim::AssertionOutcome::kCover:
          ++a.cover_count;
          select_event = a.fail_count == 0u;
          break;
        case sim::AssertionOutcome::kDisabled:
          select_event = a.status == "UNEVALUATED";
          break;
      }
      if (select_event) {
        a.status = AssertionStatusStr(ev.outcome);
        a.message = ev.message;
      }
    }

    // Keep empty or partially evaluated reports distinct from a clean pass.
    uint64_t unevaluated = 0;
    std::string_view report_status = "UNEVALUATED";
    for (const auto& a : aggs) {
      if (a.status == "UNEVALUATED") {
        ++unevaluated;
      }
    }
    if (last_run_.assertions_failed > 0u) {
      report_status = "FAIL";
    } else if (unevaluated == 0u) {
      if (std::ranges::any_of(aggs, [](const auto& a) { return a.status == "DISABLED"; })) {
        report_status = "DISABLED";
      } else if (std::ranges::any_of(aggs, [](const auto& a) { return a.status == "VACUOUS"; })) {
        report_status = "VACUOUS";
      } else if (last_run_.assertions_passed > 0u) {
        report_status = "PASS";
      } else if (last_run_.assertions_covered > 0u) {
        report_status = "COVERED";
      }
    }
    AddStr(d, root, "status", report_status);
    yyjson_mut_obj_add_uint(d, root, "unevaluated", unevaluated);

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
    const std::string val_lit = detail::OptStr(args, "value").value_or("");

    const std::scoped_lock lk(mu_);
    if (kernel_ == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "no live simulation kernel loaded"));
    }
    const auto sid = design_.FindSignal(path);
    if (!sid) {
      return std::unexpected(
          Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", path)));
    }
    const auto& meta = design_.signals[sid->Index()];
    if (meta.is_real || meta.hvl_kind != ir::HvlKind::kNone || meta.width == 0u) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                         fmt::format("'{}' is not a packed logic signal", path)));
    }
    const bool forced = kernel_->State().IsForced(*sid);
    std::string forced_value;
    if (is_release) {
      if (!forced) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, fmt::format("'{}' has no active force", path)));
      }
      SVPP_RETURN_IF_ERROR(kernel_->ReleaseSignal(path));
    } else {
      const auto val = ParseStudioLogicLiteral(val_lit, meta.width, meta.is_signed);
      if (!val || (!meta.four_state && !val->IsKnown())) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption,
                        fmt::format("invalid value for {}-bit signal '{}'", meta.width, path)));
      }
      if (is_deposit) {
        if (forced) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption,
                          fmt::format("release '{}' before depositing a value", path)));
        }
        SVPP_RETURN_IF_ERROR(kernel_->DepositSignal(path, *val));
        // A procedural continuous assignment can mask a deposit without setting IsForced.
        SVPP_ASSIGN_OR_RETURN(const auto effective, kernel_->State().ReadEffective(*sid));
        if (effective != *val) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption,
                          fmt::format("an active driver prevented the deposit on '{}'", path)));
        }
      } else {
        SVPP_RETURN_IF_ERROR(kernel_->ForceSignal(path, *val));
        forced_value = val->FormatCompactSv();
      }
    }

    const uint64_t sim_t = kernel_->CurrentTime();
    // Only retain timestamp metadata for the current simulation time. The design
    // can release and reapply a force on its own when execution resumes.
    std::erase_if(active_forces_, [&](const ActiveForceState& f) {
      return f.applied_at_time != sim_t || f.path == path;
    });
    if (!is_release && !is_deposit) {
      active_forces_.push_back(ActiveForceState{
          .path = path,
          .value = std::move(forced_value),
          .kind = "force",
          .applied_at_time = sim_t,
      });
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
    yyjson_mut_obj_add_val(d, root, "active_forces", BuildActiveForcesJsonUnlocked(d));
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
