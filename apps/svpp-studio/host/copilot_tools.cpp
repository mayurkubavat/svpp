#include "copilot_tools.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cstdlib>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"

namespace svpp::studio {

namespace {

std::vector<std::string> ExtractPacketCitations(const wavedb::EvidencePacket& pkt) {
  std::vector<std::string> out;
  if (pkt.x_origin_loc.has_value() && !pkt.x_origin_loc->empty()) {
    out.push_back(*pkt.x_origin_loc);
  }
  for (const auto& node : pkt.cone) {
    if (!node.source_loc.empty() && std::ranges::find(out, node.source_loc) == out.end()) {
      out.push_back(node.source_loc);
    }
  }
  return out;
}

std::string_view LookupFeatureHelp(std::string_view topic) {
  std::string low;
  low.reserve(topic.size());
  for (char c : topic) {
    low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (low.find("upf") != std::string::npos || low.find("power") != std::string::npos) {
    return "UPF 3.1 Low-Power in SV++: Pass `--upf <file.upf>` and `--lp-lint=warn|error`. "
           "Supports `create_power_domain`, `set_isolation`, `set_retention`, power-state tables, "
           "corruption injection on power-off, and UPF-attributed X-origin evidence packets.";
  }
  if (low.find("crv") != std::string::npos || low.find("crave") != std::string::npos ||
      low.find("random") != std::string::npos) {
    return "Constrained-Random Verification (CRV): Powered by CRAVE + Z3/Boolector backend. "
           "Supports `rand`/`randc`, `constraint` blocks, `inside`, `dist`, `solve..before`, "
           "soft constraints, and `--seed <N>` deterministic reproducibility.";
  }
  if (low.find("fc4sc") != std::string::npos || low.find("cov") != std::string::npos) {
    return "Functional Coverage (FC4SC): Supports IEEE 1800 `covergroup`, `coverpoint`, `bins`, "
           "`ignore_bins`, `illegal_bins`, `cross`, UCIS XML export (`--cov-report <path>`), "
           "and coverage-directed generation (CDG).";
  }
  if (low.find("vpi") != std::string::npos || low.find("cocotb") != std::string::npos ||
      low.find("dpi") != std::string::npos) {
    return "DPI-C & VPI / cocotb: Load compiled C/C++ libraries via `--dpi <lib>` or `--vpi "
           "<lib>`. "
           "Supports full `vpi_handle_by_name`, `vpi_get_value`/`vpi_put_value`, `cbValueChange`, "
           "`cbAfterDelay`, and cocotb coroutine co-simulation.";
  }
  if (low.find("mcp") != std::string::npos) {
    return "MCP Server & Live Workbench Bridge: Run `sv++ mcp` for stdio JSON-RPC MCP tools "
           "(`inspect_state`, `find_x_origin`, `active_driver_cone`, `diff_traces`, `ui_control`). "
           "Connects to running SV++ via atomic POSIX mailbox (`~/.svpp/live-bridge`).";
  }
  if (low.find("shortcut") != std::string::npos || low.find("studio") != std::string::npos) {
    return "SV++ Shortcuts: `Cmd/Ctrl+K` Command Palette, `Cmd/Ctrl+O` Open File, "
           "`+`/`-` Zoom svWave, `F` Fit All, `Opt+Cmd+B` Toggle svAgent, `?` Shortcut Guide. "
           "svAgent composer supports `@signal`/`@file`/`@C1`/`@C2`/`@coverage`/`@power` mentions "
           "and `/diagnose`, `/cone`, `/xorigin`, `/explain`, `/compact`, `/clear` slash commands.";
  }
  return "SV++ CLI Quick Reference:\n"
         "- `sv++ run <files...> [--top <mod>] [--max-time <T>] [--vcd out.vcd | --fst out.fst]`\n"
         "- `sv++ check <files...> [--diag-format=human|json|sarif] [-Werror] [-Wno-<id>]`\n"
         "- `sv++ diff <ref.vcd|.sv> <dut.vcd|.sv> [--clk <sig>]`\n"
         "- `sv++ mcp` (MCP stdio agent server) | `svpp-studio [--web] [--port 7474]`\n"
         "Topics: `cli`, `upf`, `crv`, `fc4sc`, `vpi`, `mcp`, `studio`.";
}

}  // namespace

const std::vector<ai::ChatToolSpec>& GetCopilotToolSpecs() {
  static const std::vector<ai::ChatToolSpec> kTools = {
      ai::ChatToolSpec{
          .name = "get_design_summary",
          .description =
              "Get active design hierarchy, signals, sim time, C1/C2 cursors, and loaded file.",
          .parameters_json = R"({"type":"object","properties":{},"required":[]})",
      },
      ai::ChatToolSpec{
          .name = "read_rtl_source",
          .description = "Read RTL source lines from the loaded SystemVerilog file.",
          .parameters_json =
              R"({"type":"object","properties":{"file":{"type":"string"},"start_line":{"type":"integer"},"end_line":{"type":"integer"}},"required":[]})",
      },
      ai::ChatToolSpec{
          .name = "query_wave_window",
          .description = "Query compact waveform transitions for signals over [t_start, t_end].",
          .parameters_json =
              R"({"type":"object","properties":{"signals":{"type":"array","items":{"type":"string"}},"t_start":{"type":"integer"},"t_end":{"type":"integer"}},"required":[]})",
      },
      ai::ChatToolSpec{
          .name = "find_x_origin",
          .description = "Run causal X-origin analysis for an unknown/X signal at time.",
          .parameters_json =
              R"({"type":"object","properties":{"signal":{"type":"string"},"time":{"type":"integer"}},"required":["signal"]})",
      },
      ai::ChatToolSpec{
          .name = "active_driver_cone",
          .description = "Compute active driver cone and branch provenance for a signal at time.",
          .parameters_json =
              R"({"type":"object","properties":{"signal":{"type":"string"},"time":{"type":"integer"}},"required":["signal"]})",
      },
      ai::ChatToolSpec{
          .name = "control_sim",
          .description = "Control simulation: action in reset|step_delta|step_time|run_for with "
                         "optional amount.",
          .parameters_json =
              R"({"type":"object","properties":{"action":{"type":"string","enum":["reset","step_delta","step_time","run_for"]},"amount":{"type":"integer"}},"required":["action"]})",
      },
      ai::ChatToolSpec{
          .name = "what_if_diff",
          .description =
              "Run rollback-safe counterfactual force probe on a signal and diff signal outcomes.",
          .parameters_json =
              R"({"type":"object","properties":{"signal":{"type":"string"},"value":{"type":"string"},"time":{"type":"integer"}},"required":["signal","value"]})",
      },
      ai::ChatToolSpec{
          .name = "get_verification_status",
          .description = "Get SVA assertion pass/fail/covered counts, FC4SC coverage summary, and "
                         "UPF power summary.",
          .parameters_json = R"({"type":"object","properties":{},"required":[]})",
      },
      ai::ChatToolSpec{
          .name = "svpp_feature_help",
          .description = "Get concise reference for sv++ CLI flags, UPF, CRV, FC4SC, VPI/cocotb, "
                         "MCP, or Studio shortcuts.",
          .parameters_json =
              R"({"type":"object","properties":{"topic":{"type":"string"}},"required":["topic"]})",
      },
      ai::ChatToolSpec{
          .name = "wave_diagram",
          .description =
              "Compose, mix, or update WaveDrom-style svWave overlays live: signal-to-signal "
              "relation arrows (spline/ortho/straight/span), reference clock (▲ edges & cycle "
              "ruler), dead-zone time folds, nested groups/subgroups, signal colors, and markers.",
          .parameters_json =
              R"({"type":"object","properties":{"op":{"type":"string","enum":["merge","replace","clear"]},"relations":{"type":"array","items":{"type":"object"}},"removeRelations":{"type":"array","items":{"type":"string"}},"refClock":{"type":["object","null"]},"timeFolds":{"type":"array","items":{"type":"object"}},"removeTimeFolds":{"type":"array","items":{"type":"string"}},"groups":{"type":"array","items":{"type":"object"}},"signalConfigs":{"type":"object"},"markers":{"type":"array","items":{"type":"object"}},"showCausalArrows":{"type":"boolean"},"signals":{"type":"array","items":{"type":"string"}}},"required":[]})",
      },
  };
  return kTools;
}

ai::ToolExecutionResult StudioController::ExecuteCopilotTool(const ai::ChatToolCall& call,
                                                             std::string_view copilot_mode) {
  ai::ToolExecutionResult out;
  yyjson_doc* adoc = call.arguments_json.empty()
                         ? nullptr
                         : yyjson_read(call.arguments_json.data(), call.arguments_json.size(), 0);
  yyjson_val* args = (adoc != nullptr) ? yyjson_doc_get_root(adoc) : nullptr;
  std::optional<std::string> ui_state_to_publish;

  auto run = [&]() {
    if (call.name == "get_design_summary") {
      const std::scoped_lock lk(mu_);
      const UiState st = ui_.Snapshot();
      const uint64_t c1 = st.viewport.cursor_primary.value_or(last_run_.end_time);

      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "title", title_.data(), title_.size());
      yyjson_mut_obj_add_strncpy(d, r, "source_path", source_path_.data(), source_path_.size());
      yyjson_mut_obj_add_uint(d, r, "end_time", last_run_.end_time);
      yyjson_mut_obj_add_uint(d, r, "cursor_c1", c1);
      if (st.viewport.cursor_secondary.has_value()) {
        yyjson_mut_obj_add_uint(d, r, "cursor_c2", *st.viewport.cursor_secondary);
      } else {
        yyjson_mut_obj_add_null(d, r, "cursor_c2");
      }
      yyjson_mut_val* sigs = yyjson_mut_arr(d);
      size_t x_cnt = 0;
      for (const ir::SimSignal& s : design_.signals) {
        const auto tv = wavedb_.ValueAt(s.id, c1);
        const Logic4 lv = tv.has_value() ? tv->value : Logic4::AllX(s.width, s.is_signed);
        if (lv.HasX()) {
          ++x_cnt;
        }
        const std::string vs = lv.FormatCompactSv();
        yyjson_mut_val* so = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strncpy(d, so, "path", s.full_path.data(), s.full_path.size());
        yyjson_mut_obj_add_uint(d, so, "width", s.width);
        yyjson_mut_obj_add_strncpy(d, so, "value_at_c1", vs.data(), vs.size());
        yyjson_mut_obj_add_bool(d, so, "has_x", lv.HasX());
        yyjson_mut_arr_append(sigs, so);
      }
      yyjson_mut_obj_add_val(d, r, "signals", sigs);
      out.ok = true;
      out.output_json = detail::WriteMut(d);
      out.summary =
          fmt::format("{} · {} signals ({} X) · C1={}", title_, design_.signals.size(), x_cnt, c1);
      return;
    }

    if (call.name == "read_rtl_source") {
      const std::scoped_lock lk(mu_);
      const std::string req_file = detail::OptStr(args, "file").value_or(source_path_);
      std::string text;
      std::string resolved_file = req_file;
      if (const auto it = source_texts_.find(req_file); it != source_texts_.end()) {
        text = it->second;
      } else {
        for (const auto& [k, v] : source_texts_) {
          if (k.ends_with(req_file)) {
            resolved_file = k;
            text = v;
            break;
          }
        }
        if (text.empty() && !source_texts_.empty()) {
          resolved_file = source_texts_.begin()->first;
          text = source_texts_.begin()->second;
        }
      }
      std::vector<std::string> lines;
      std::istringstream iss(text);
      std::string ln;
      while (std::getline(iss, ln)) {
        lines.push_back(ln);
      }
      const size_t total = lines.size();
      const size_t start = static_cast<size_t>(
          std::max<uint64_t>(1u, detail::OptU64(args, "start_line").value_or(1u)));
      const size_t end = static_cast<size_t>(std::min<uint64_t>(
          total,
          detail::OptU64(args, "end_line").value_or(std::min<uint64_t>(total, start + 59u))));

      std::string numbered;
      for (size_t i = start; i <= end && i <= total; ++i) {
        numbered.append(fmt::format("{}: {}\n", i, lines[i - 1u]));
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "file", resolved_file.data(), resolved_file.size());
      yyjson_mut_obj_add_uint(d, r, "start_line", start);
      yyjson_mut_obj_add_uint(d, r, "end_line", end);
      yyjson_mut_obj_add_uint(d, r, "total_lines", total);
      yyjson_mut_obj_add_strncpy(d, r, "content", numbered.data(), numbered.size());
      out.ok = true;
      out.output_json = detail::WriteMut(d);
      out.summary = fmt::format("{}:L{}-{} ({} lines)", resolved_file, start, end,
                                end >= start ? (end - start + 1u) : 0u);
      return;
    }

    if (call.name == "query_wave_window") {
      const std::scoped_lock lk(mu_);
      const uint64_t t_start = detail::OptU64(args, "t_start").value_or(0u);
      const uint64_t t_end = detail::OptU64(args, "t_end").value_or(last_run_.end_time);
      std::vector<std::string> sigs;
      if (args != nullptr && yyjson_is_obj(args)) {
        if (yyjson_val* arr = yyjson_obj_get(args, "signals");
            arr != nullptr && yyjson_is_arr(arr)) {
          size_t idx = 0;
          size_t max = 0;
          yyjson_val* it = nullptr;
          yyjson_arr_foreach(arr, idx, max, it) {
            if (yyjson_is_str(it)) {
              sigs.emplace_back(yyjson_get_str(it), yyjson_get_len(it));
            }
          }
        }
      }
      const std::string query_str = sigs.empty() ? "*" : sigs.front();
      const auto pkt = wavedb_.QueryWaveWindow(query_str, t_start, t_end);
      const std::string ev_json = pkt.ToJson(3500u);
      last_evidence_json_ = ev_json;
      out.ok = true;
      out.output_json = ev_json;
      out.evidence_json = ev_json;
      out.summary = fmt::format("t=[{}, {}] · {} series", t_start, t_end, pkt.series.size());
      return;
    }

    if (call.name == "find_x_origin") {
      const std::scoped_lock lk(mu_);
      const UiState st = ui_.Snapshot();
      std::string sig = detail::OptStr(args, "signal").value_or("");
      if (sig.empty()) {
        const query::TraceIndex idx(wavedb_);
        if (const auto fx = idx.FindFirstX("*"); fx.has_value()) {
          sig = fx->path;
        }
      }
      const uint64_t t = detail::OptU64(args, "time")
                             .value_or(st.viewport.cursor_primary.value_or(last_run_.end_time));
      const auto pkt = wavedb_.FindXOrigin(sig, t);
      query::SyncUiFromEvidence(ui_, pkt);
      if (pkt.x_origin_loc.has_value() && !pkt.x_origin_loc->empty()) {
        const size_t colon = pkt.x_origin_loc->rfind(':');
        if (colon != std::string::npos) {
          focused_source_ = SourceFocus{
              .file = pkt.x_origin_loc->substr(0, colon),
              .line = static_cast<uint32_t>(
                  std::strtoul(pkt.x_origin_loc->c_str() + colon + 1, nullptr, 10)),
          };
        }
      }
      const std::string ev_json = pkt.ToJson(3500u);
      last_evidence_json_ = ev_json;
      PublishMailboxStateUnlocked();
      ui_state_to_publish = ui_.Snapshot().ToJson();

      out.ok = true;
      out.output_json = ev_json;
      out.evidence_json = ev_json;
      out.citations = ExtractPacketCitations(pkt);
      out.mutated_ui = true;
      out.summary = pkt.x_origin_signal.has_value()
                        ? fmt::format("{} drivers · origin {} @ t={}", pkt.cone.size(),
                                      *pkt.x_origin_signal, pkt.x_origin_time.value_or(t))
                        : fmt::format("{} drivers · {}", pkt.cone.size(), pkt.summary);
      return;
    }

    if (call.name == "active_driver_cone") {
      const std::scoped_lock lk(mu_);
      const UiState st = ui_.Snapshot();
      const std::string sig = detail::OptStr(args, "signal").value_or("");
      const uint64_t t = detail::OptU64(args, "time")
                             .value_or(st.viewport.cursor_primary.value_or(last_run_.end_time));
      const auto pkt = wavedb_.ActiveDriverCone(sig, t, 6u);
      query::SyncUiFromEvidence(ui_, pkt);
      for (const auto& node : pkt.cone) {
        if (!node.source_loc.empty()) {
          const size_t colon = node.source_loc.rfind(':');
          if (colon != std::string::npos) {
            focused_source_ = SourceFocus{
                .file = node.source_loc.substr(0, colon),
                .line = static_cast<uint32_t>(
                    std::strtoul(node.source_loc.c_str() + colon + 1, nullptr, 10)),
            };
            break;
          }
        }
      }
      const std::string ev_json = pkt.ToJson(3500u);
      last_evidence_json_ = ev_json;
      PublishMailboxStateUnlocked();
      ui_state_to_publish = ui_.Snapshot().ToJson();

      out.ok = true;
      out.output_json = ev_json;
      out.evidence_json = ev_json;
      out.citations = ExtractPacketCitations(pkt);
      out.mutated_ui = true;
      out.summary = fmt::format("{} drivers @ t={}", pkt.cone.size(), t);
      return;
    }

    if (call.name == "control_sim") {
      const std::string action = detail::OptStr(args, "action").value_or("run_for");
      const uint64_t amount = detail::OptU64(args, "amount").value_or(20u);

      if (copilot_mode == "ask") {
        const std::scoped_lock lk(mu_);
        const UiState st = ui_.Apply(CmdProposeDecision{
            .title = fmt::format("Approve simulation control: {}", action),
            .summary = fmt::format(
                "Copilot requested `control_sim(action=\"{}\", amount={})` in Ask mode.", action,
                amount),
            .options =
                {
                    DecisionOption{
                        .id = "approve",
                        .label = "Approve & Execute",
                        .description = fmt::format("Run control_sim({}, {})", action, amount),
                    },
                },
        });
        if (!st.decisions.empty()) {
          pending_tool_proposals_.push_back(PendingToolProposal{
              .decision_id = st.decisions.back().id,
              .tool_name = call.name,
              .arguments_json = call.arguments_json,
          });
        }
        PublishMailboxStateUnlocked();
        ui_state_to_publish = st.ToJson();
        out.ok = true;
        out.proposed_decision = true;
        out.mutated_ui = true;
        out.summary = fmt::format("Proposed HITL approval for control_sim({})", action);
        out.output_json = fmt::format(
            R"({{"status":"awaiting_approval","action":"{}","amount":{}}})", action, amount);
        return;
      }

      const std::scoped_lock lk(mu_);
      if (action != "reset" && action != "step_delta" && action != "step_time" &&
          action != "run_for") {
        out.ok = false;
        out.summary = "Unsupported control_sim action";
        out.output_json = R"({"error":"Unsupported control_sim action"})";
        return;
      }
      if (auto st = ControlSimulationUnlocked(action == "run_for" ? "run_ticks" : action, amount);
          !st) {
        out.ok = false;
        out.summary = fmt::format("sim error: {}", st.error().message);
        out.output_json = R"({"error":"Simulation control failed"})";
        return;
      }
      ui_state_to_publish = ui_.Snapshot().ToJson();
      out.ok = true;
      out.mutated_ui = true;
      out.summary = fmt::format("{} -> end_time={} (Δ={})", action, last_run_.end_time,
                                last_run_.delta_count);
      out.output_json =
          fmt::format(R"({{"action":"{}","end_time":{},"delta_count":{},"finished":{}}})", action,
                      last_run_.end_time, last_run_.delta_count,
                      last_run_.finished_by_system_task ? "true" : "false");
      return;
    }

    if (call.name == "what_if_diff") {
      const std::string sig = detail::OptStr(args, "signal").value_or("");
      const std::string val = detail::OptStr(args, "value").value_or("0");
      const uint64_t t = detail::OptU64(args, "time").value_or(max_time_);

      if (copilot_mode == "ask") {
        const std::scoped_lock lk(mu_);
        const UiState st = ui_.Apply(CmdProposeDecision{
            .title = fmt::format("Approve What-If probe: {} = {}", sig, val),
            .summary = fmt::format(
                "Copilot requested rollback-safe counterfactual `what_if_diff({}, {}, t={})`.", sig,
                val, t),
            .options =
                {
                    DecisionOption{
                        .id = "approve",
                        .label = "Approve & Run What-If",
                        .description = fmt::format("Force {} = {} (rolled back)", sig, val),
                    },
                },
        });
        if (!st.decisions.empty()) {
          pending_tool_proposals_.push_back(PendingToolProposal{
              .decision_id = st.decisions.back().id,
              .tool_name = call.name,
              .arguments_json = call.arguments_json,
          });
        }
        PublishMailboxStateUnlocked();
        ui_state_to_publish = st.ToJson();
        out.ok = true;
        out.proposed_decision = true;
        out.mutated_ui = true;
        out.summary = fmt::format("Proposed HITL approval for what_if({}={})", sig, val);
        out.output_json =
            fmt::format(R"({{"status":"awaiting_approval","signal":"{}","value":"{}"}})", sig, val);
        return;
      }

      const std::scoped_lock lk(mu_);
      std::vector<query::WhatIfMutation> muts = {query::WhatIfMutation{
          .signal_path = sig,
          .value_literal = val,
          .is_force = true,
      }};
      auto rep_res = query::RunWhatIf(design_, muts, std::max<uint64_t>(t, max_time_));
      if (!rep_res.has_value()) {
        out.ok = false;
        out.summary = fmt::format("what_if failed: {}", rep_res.error().message);
        out.output_json = fmt::format(R"({{"error":"{}"}})", rep_res.error().message);
        return;
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "signal", sig.data(), sig.size());
      yyjson_mut_obj_add_strncpy(d, r, "forced_value", val.data(), val.size());
      yyjson_mut_obj_add_uint(d, r, "end_time", rep_res->end_time);
      yyjson_mut_obj_add_bool(d, r, "rolled_back", true);
      yyjson_mut_val* diffs = yyjson_mut_arr(d);
      for (const query::SignalDiff& sd : rep_res->signal_diffs) {
        yyjson_mut_val* o = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strncpy(d, o, "path", sd.path.data(), sd.path.size());
        yyjson_mut_obj_add_strncpy(d, o, "before", sd.baseline_value.data(),
                                   sd.baseline_value.size());
        yyjson_mut_obj_add_strncpy(d, o, "after", sd.mutated_value.data(), sd.mutated_value.size());
        yyjson_mut_arr_append(diffs, o);
      }
      yyjson_mut_obj_add_val(d, r, "changed_signals", diffs);
      out.ok = true;
      out.output_json = detail::WriteMut(d);
      out.summary = fmt::format("{}={} -> {} changed signals (rolled back)", sig, val,
                                rep_res->signal_diffs.size());
      return;
    }

    if (call.name == "get_verification_status") {
      const std::scoped_lock lk(mu_);
      const query::TraceIndex idx(wavedb_);
      const auto first_x = idx.FindFirstX("*");
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_val* sva = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, sva, "passed", last_run_.assertions_passed);
      yyjson_mut_obj_add_uint(d, sva, "failed", last_run_.assertions_failed);
      yyjson_mut_obj_add_uint(d, sva, "covered", last_run_.assertions_covered);
      yyjson_mut_obj_add_val(d, r, "sva", sva);
      yyjson_mut_val* cov = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, cov, "covergroups", 0u);
      yyjson_mut_obj_add_str(d, cov, "status", "ready (fc4sc)");
      yyjson_mut_obj_add_val(d, r, "fc4sc_coverage", cov);
      yyjson_mut_val* upf = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, upf, "power_domains", 0u);
      yyjson_mut_obj_add_str(d, upf, "status", "no UPF loaded in active workspace");
      yyjson_mut_obj_add_val(d, r, "upf_power", upf);
      yyjson_mut_obj_add_bool(d, r, "has_active_x", first_x.has_value());
      if (first_x.has_value()) {
        yyjson_mut_obj_add_strncpy(d, r, "first_x_signal", first_x->path.data(),
                                   first_x->path.size());
        yyjson_mut_obj_add_uint(d, r, "first_x_time", first_x->time);
      }
      out.ok = true;
      out.output_json = detail::WriteMut(d);
      out.summary = fmt::format("SVA {}/{} pass/fail · {} X", last_run_.assertions_passed,
                                last_run_.assertions_failed, first_x.has_value() ? "active" : "no");
      return;
    }

    if (call.name == "svpp_feature_help") {
      const std::string topic = detail::OptStr(args, "topic").value_or("cli");
      const std::string_view help = LookupFeatureHelp(topic);
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "topic", topic.data(), topic.size());
      yyjson_mut_obj_add_strncpy(d, r, "reference", help.data(), help.size());
      out.ok = true;
      out.output_json = detail::WriteMut(d);
      out.summary = fmt::format("SV++ help ({})", topic);
      return;
    }

    if (call.name == "wave_diagram") {
      auto applied = ApplyWaveDiagramJson(call.arguments_json.empty() ? "{}" : call.arguments_json);
      if (!applied.has_value()) {
        out.ok = false;
        out.summary = applied.error().message;
        out.output_json = fmt::format(R"({{"error":"{}"}})", applied.error().message);
        return;
      }
      out.ok = true;
      out.output_json = std::move(*applied);
      out.summary = "Updated svWave diagram overlays";
      return;
    }

    out.ok = false;
    out.summary = fmt::format("unknown tool '{}'", call.name);
    out.output_json = fmt::format(R"({{"error":"unknown tool '{}'"}})", call.name);
  };

  run();
  if (adoc != nullptr) {
    yyjson_doc_free(adoc);
  }
  if (ui_state_to_publish.has_value()) {
    PublishEvent("ui_state", std::move(*ui_state_to_publish));
  }
  return out;
}

}  // namespace svpp::studio
