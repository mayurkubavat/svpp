/// @file server_tools.cpp
/// @brief MCP tool handlers for breakpoints, FST export, trace/evidence queries, CRV/coverage/UPF
///        summaries, and live Studio UI-bridge commands (`libs/svpp_mcp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

#include "server_internal.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::mcp {

Result<std::string> McpToolDispatcher::DispatchAnalysisOrUiTool(McpServer& server,
                                                                std::string_view tool_name,
                                                                yyjson_val* args) {
  using detail::GetOptStr;
  using detail::GetOptU64;
  using detail::GetStrArray;
  using detail::WriteMutDoc;

  if (tool_name == "sim_breakpoint") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    const std::string action = GetOptStr(args, "action").value_or("list");
    auto& dbg = s->kernel->Debugger();

    if (action == "add") {
      const std::string kind = GetOptStr(args, "kind").value_or("line");
      uint32_t id = 0;
      if (kind == "line") {
        const auto file = GetOptStr(args, "file");
        const auto line = GetOptU64(args, "line");
        if (!file.has_value() || !line.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption, "line breakpoint requires 'file' and 'line'"));
        }
        id = dbg.AddLineBreakpoint(*file, static_cast<uint32_t>(*line));
      } else if (kind == "time") {
        const auto t = GetOptU64(args, "time");
        if (!t.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption, "time breakpoint requires 'time'"));
        }
        id = dbg.AddTimeBreakpoint(*t);
      } else if (kind == "watch") {
        const auto sig = GetOptStr(args, "signal").value_or(GetOptStr(args, "path").value_or(""));
        if (sig.empty()) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption, "watchpoint requires 'signal'"));
        }
        std::optional<Logic4> match_val;
        if (const auto lit = GetOptStr(args, "value"); lit.has_value()) {
          const auto sid = s->design.FindSignal(sig);
          if (!sid.has_value()) {
            return std::unexpected(
                Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", sig)));
          }
          const ir::SimSignal& meta = s->design.signals[sid->Index()];
          SVPP_ASSIGN_OR_RETURN(match_val,
                                detail::ParseValLiteral(*lit, meta.width, meta.is_signed));
        }
        SVPP_ASSIGN_OR_RETURN(id, dbg.AddWatchpoint(s->design, sig, std::move(match_val)));
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("unknown breakpoint kind '{}' (expected line|time|watch)", kind)));
      }
      s->journal.Record(s->kernel->CurrentTime(), "breakpoint_add", s->id,
                        fmt::format("id={} kind={}", id, kind));
      return fmt::format(R"({{"ok":true,"id":{},"kind":"{}"}})", id, svpp::base::EscapeJson(kind));
    }

    if (action == "remove" || action == "delete") {
      const auto id = GetOptU64(args, "id");
      if (!id.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'id'"));
      }
      const bool removed = dbg.Remove(static_cast<uint32_t>(*id));
      return fmt::format(R"({{"ok":{},"id":{}}})", removed ? "true" : "false", *id);
    }

    if (action == "enable" || action == "disable") {
      const auto id = GetOptU64(args, "id");
      if (!id.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'id'"));
      }
      const bool ok = dbg.SetEnabled(static_cast<uint32_t>(*id), action == "enable");
      return fmt::format(R"({{"ok":{},"id":{},"enabled":{}}})", ok ? "true" : "false", *id,
                         action == "enable" ? "true" : "false");
    }

    if (action == "clear") {
      dbg.Clear();
      return std::string(R"({"ok":true,"cleared":true})");
    }

    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_val* arr = yyjson_mut_arr(d);
    for (const sim::BreakpointInfo& bp : dbg.Breakpoints()) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, o, "id", bp.id);
      const std::string_view kname = sim::BreakpointKindName(bp.kind);
      yyjson_mut_obj_add_strncpy(d, o, "kind", kname.data(), kname.size());
      yyjson_mut_obj_add_bool(d, o, "enabled", bp.enabled);
      yyjson_mut_obj_add_uint(d, o, "hit_count", bp.hit_count);
      if (bp.kind == sim::BreakpointKind::kLine) {
        yyjson_mut_obj_add_strncpy(d, o, "file", bp.file.data(), bp.file.size());
        yyjson_mut_obj_add_uint(d, o, "line", bp.line);
      } else if (bp.kind == sim::BreakpointKind::kTime) {
        yyjson_mut_obj_add_uint(d, o, "time", bp.target_time);
      } else if (bp.kind == sim::BreakpointKind::kWatch) {
        yyjson_mut_obj_add_strncpy(d, o, "signal", bp.signal_path.data(), bp.signal_path.size());
        if (bp.match_value.has_value()) {
          const std::string mv = detail::FormatSvVal(*bp.match_value);
          yyjson_mut_obj_add_strncpy(d, o, "value", mv.data(), mv.size());
        }
      }
      yyjson_mut_arr_append(arr, o);
    }
    yyjson_mut_obj_add_val(d, r, "breakpoints", arr);
    return WriteMutDoc(d);
  }

  if (tool_name == "wave_write_fst") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    const auto path = GetOptStr(args, "path");
    if (!path.has_value() || path->empty()) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
    }
    wavedb::FstDumpFilter filter;
    filter.depth = static_cast<uint32_t>(GetOptU64(args, "depth").value_or(0u));
    filter.scope = GetOptStr(args, "scope").value_or("");
    filter.timescale_exp = static_cast<int8_t>(s->design.timescale.precision_exp);
    SVPP_RETURN_IF_ERROR(s->wavedb.WriteFst(*path, filter));
    std::error_code ec;
    const uint64_t fsize = std::filesystem::file_size(*path, ec);
    s->journal.Record(s->kernel->CurrentTime(), "wave_write_fst", s->id, *path);
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_obj_add_bool(d, r, "ok", true);
    yyjson_mut_obj_add_strncpy(d, r, "path", path->data(), path->size());
    yyjson_mut_obj_add_uint(d, r, "bytes", ec ? 0u : fsize);
    yyjson_mut_obj_add_uint(d, r, "signals", s->wavedb.Signals().size());
    return WriteMutDoc(d);
  }

  if (tool_name == "trace_query") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    const std::string mode = GetOptStr(args, "mode").value_or("window");
    const query::TraceIndex idx(s->wavedb);
    if (mode == "find_first_x") {
      const auto hit = idx.FindFirstX(GetOptStr(args, "glob").value_or("*"));
      if (!hit.has_value()) {
        return std::string(R"({"found":false})");
      }
      return fmt::format(R"({{"found":true,"path":"{}","time":{},"value":"{}"}})",
                         svpp::base::EscapeJson(hit->path), hit->time,
                         svpp::base::EscapeJson(hit->value));
    }
    if (mode == "find_edge") {
      const auto path = GetOptStr(args, "path").value_or("");
      const std::string edge_s = GetOptStr(args, "edge").value_or("posedge");
      query::EdgeQueryKind ek = query::EdgeQueryKind::kPosedge;
      if (edge_s == "negedge") {
        ek = query::EdgeQueryKind::kNegedge;
      } else if (edge_s == "edge") {
        ek = query::EdgeQueryKind::kAnyEdge;
      }
      const auto hit = idx.FindEdge(path, ek, GetOptU64(args, "after_time").value_or(0));
      if (!hit.has_value()) {
        return std::string(R"({"found":false})");
      }
      return fmt::format(R"({{"found":true,"time":{},"prev":"{}","new":"{}"}})", hit->time,
                         svpp::base::EscapeJson(hit->prev_value),
                         svpp::base::EscapeJson(hit->new_value));
    }
    const auto pkt = s->wavedb.QueryWaveWindow(
        GetOptStr(args, "glob").value_or("*"), GetOptU64(args, "t_start").value_or(0),
        GetOptU64(args, "t_end").value_or(s->wavedb.MaxTime()));
    return pkt.ToJson();
  }

  if (tool_name == "why_changed" || tool_name == "active_driver_cone") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    const auto path = GetOptStr(args, "signal").value_or(GetOptStr(args, "path").value_or(""));
    const uint64_t t = GetOptU64(args, "time").value_or(s->wavedb.MaxTime());
    const auto pkt = s->wavedb.ActiveDriverCone(
        path, t, static_cast<uint32_t>(GetOptU64(args, "max_depth").value_or(4)));
    query::SyncUiFromEvidence(*server.bridge_, pkt);
    return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
  }

  if (tool_name == "why_x" || tool_name == "find_x_origin") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    const auto path = GetOptStr(args, "signal").value_or(GetOptStr(args, "path").value_or(""));
    const uint64_t t = GetOptU64(args, "time").value_or(s->wavedb.MaxTime());
    const auto pkt = s->wavedb.FindXOrigin(
        path, t, static_cast<uint32_t>(GetOptU64(args, "max_depth").value_or(6)));
    query::SyncUiFromEvidence(*server.bridge_, pkt);
    return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
  }

  if (tool_name == "inspect_state") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    const uint64_t t = GetOptU64(args, "time").value_or(s->wavedb.MaxTime());
    const auto pkt = s->wavedb.InspectState(t, GetOptStr(args, "query").value_or("*"));
    return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
  }

  if (tool_name == "query_wave_window") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    const auto pkt = s->wavedb.QueryWaveWindow(
        GetOptStr(args, "query").value_or("*"), GetOptU64(args, "t_start").value_or(0),
        GetOptU64(args, "t_end").value_or(s->wavedb.MaxTime()));
    return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
  }

  if (tool_name == "diff_traces") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * lhs, LookupSession(server, args, "lhs_session_id"));
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * rhs, LookupSession(server, args, "rhs_session_id"));
    const auto pkt = wavedb::WaveDb::DiffTraces(lhs->wavedb, rhs->wavedb,
                                                GetOptStr(args, "query").value_or("*"));
    query::SyncUiFromEvidence(*server.bridge_, pkt);
    return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
  }

  if (tool_name == "what_if") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    std::vector<query::WhatIfMutation> muts;
    if (const auto path = GetOptStr(args, "path"); path.has_value()) {
      muts.push_back(query::WhatIfMutation{
          .signal_path = *path,
          .value_literal = GetOptStr(args, "value").value_or("0"),
          .is_force = true,
      });
    }
    SVPP_ASSIGN_OR_RETURN(const query::WhatIfReport rep,
                          query::RunWhatIf(s->design, muts, GetOptU64(args, "max_time")));
    s->journal.Record(rep.end_time, "what_if", s->id,
                      fmt::format("diffs={}", rep.signal_diffs.size()));

    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_obj_add_uint(d, r, "end_time", rep.end_time);
    yyjson_mut_val* diffs = yyjson_mut_arr(d);
    for (const query::SignalDiff& sd : rep.signal_diffs) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_strncpy(d, o, "path", sd.path.data(), sd.path.size());
      yyjson_mut_obj_add_strncpy(d, o, "baseline", sd.baseline_value.data(),
                                 sd.baseline_value.size());
      yyjson_mut_obj_add_strncpy(d, o, "mutated", sd.mutated_value.data(), sd.mutated_value.size());
      yyjson_mut_arr_append(diffs, o);
    }
    yyjson_mut_obj_add_val(d, r, "diffs", diffs);
    return WriteMutDoc(d);
  }

  if (tool_name == "journal_export") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    return s->journal.ExportJson();
  }

  if (tool_name == "coverage_summary") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_obj_add_bool(d, r, "enabled", s->coverage != nullptr);
    sim::CoverageReport rep =
        s->coverage != nullptr ? s->coverage->BuildReport() : sim::CoverageReport{};
    yyjson_mut_obj_add_real(d, r, "total_coverage_pct", rep.total_coverage_pct);
    yyjson_mut_val* cgs = yyjson_mut_arr(d);
    for (const sim::CovergroupSummary& cg : rep.covergroups) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_strncpy(d, o, "type_name", cg.type_name.data(), cg.type_name.size());
      yyjson_mut_obj_add_strncpy(d, o, "inst_name", cg.inst_name.data(), cg.inst_name.size());
      yyjson_mut_obj_add_real(d, o, "inst_coverage_pct", cg.inst_coverage_pct);
      yyjson_mut_obj_add_real(d, o, "type_coverage_pct", cg.type_coverage_pct);
      yyjson_mut_val* cps = yyjson_mut_arr(d);
      for (const sim::CoverpointSummary& cp : cg.coverpoints) {
        yyjson_mut_val* co = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strncpy(d, co, "name", cp.name.data(), cp.name.size());
        yyjson_mut_obj_add_real(d, co, "coverage_pct", cp.coverage_pct);
        yyjson_mut_obj_add_uint(d, co, "covered_bins", cp.covered_bins);
        yyjson_mut_obj_add_uint(d, co, "total_bins", cp.total_bins);
        yyjson_mut_arr_append(cps, co);
      }
      yyjson_mut_obj_add_val(d, o, "coverpoints", cps);
      yyjson_mut_val* crs_arr = yyjson_mut_arr(d);
      for (const sim::CrossSummary& crs : cg.crosses) {
        yyjson_mut_val* xo = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strncpy(d, xo, "name", crs.name.data(), crs.name.size());
        yyjson_mut_obj_add_real(d, xo, "coverage_pct", crs.coverage_pct);
        yyjson_mut_obj_add_uint(d, xo, "covered_bins", crs.covered_bins);
        yyjson_mut_obj_add_uint(d, xo, "total_bins", crs.total_bins);
        yyjson_mut_arr_append(crs_arr, xo);
      }
      yyjson_mut_obj_add_val(d, o, "crosses", crs_arr);
      yyjson_mut_arr_append(cgs, o);
    }
    yyjson_mut_obj_add_val(d, r, "covergroups", cgs);
    yyjson_mut_val* ills = yyjson_mut_arr(d);
    const auto& ill_src = !rep.illegal_hits.empty() ? rep.illegal_hits : s->wavedb.IllegalBinHits();
    for (const sim::IllegalBinHit& h : ill_src) {
      yyjson_mut_val* ho = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, ho, "time", h.time);
      yyjson_mut_obj_add_strncpy(d, ho, "covergroup", h.covergroup.data(), h.covergroup.size());
      yyjson_mut_obj_add_strncpy(d, ho, "instance", h.instance.data(), h.instance.size());
      yyjson_mut_obj_add_strncpy(d, ho, "coverpoint", h.coverpoint.data(), h.coverpoint.size());
      yyjson_mut_obj_add_strncpy(d, ho, "bin_name", h.bin_name.data(), h.bin_name.size());
      yyjson_mut_obj_add_sint(d, ho, "value", h.value);
      yyjson_mut_arr_append(ills, ho);
    }
    yyjson_mut_obj_add_val(d, r, "illegal_hits", ills);
    return WriteMutDoc(d);
  }

  if (tool_name == "unsat_diagnostics") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_obj_add_bool(d, r, "enabled", s->solver != nullptr);
    const std::string_view bname =
        s->solver != nullptr ? s->solver->BackendName() : std::string_view("none");
    yyjson_mut_obj_add_strncpy(d, r, "backend", bname.data(), bname.size());
    yyjson_mut_val* events = yyjson_mut_arr(d);
    if (s->solver != nullptr) {
      for (const sim::SolveOutcome& u : s->solver->RecentUnsatDiagnostics()) {
        yyjson_mut_val* eo = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strncpy(d, eo, "diagnostic", u.diagnostic.data(), u.diagnostic.size());
        yyjson_mut_val* cores = yyjson_mut_arr(d);
        for (const auto& core : u.unsat_cores) {
          yyjson_mut_val* carr = yyjson_mut_arr(d);
          for (const std::string& cname : core) {
            yyjson_mut_arr_add_strncpy(d, carr, cname.data(), cname.size());
          }
          yyjson_mut_arr_append(cores, carr);
        }
        yyjson_mut_obj_add_val(d, eo, "unsat_cores", cores);
        yyjson_mut_arr_append(events, eo);
      }
    }
    yyjson_mut_obj_add_val(d, r, "unsat_events", events);
    return WriteMutDoc(d);
  }

  if (tool_name == "power_summary") {
    SVPP_ASSIGN_OR_RETURN(McpServer::Session * s, LookupSession(server, args));
    const sim::PowerSummaryReport rep =
        s->power_engine != nullptr ? s->power_engine->Summary() : sim::PowerSummaryReport{};
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_obj_add_str(d, r, "schema", "svpp.power/1");
    yyjson_mut_obj_add_bool(d, r, "enabled", rep.enabled);
    yyjson_mut_obj_add_strncpy(d, r, "upf_source", rep.upf_source.data(), rep.upf_source.size());
    yyjson_mut_obj_add_strncpy(d, r, "corrupt_policy", rep.corrupt_policy.data(),
                               rep.corrupt_policy.size());
    yyjson_mut_obj_add_uint(d, r, "seed", rep.seed);
    yyjson_mut_obj_add_uint(d, r, "lint_count", rep.lint_count);

    yyjson_mut_val* larr = yyjson_mut_arr(d);
    for (const std::string& lf : rep.lint_findings) {
      yyjson_mut_arr_add_strncpy(d, larr, lf.data(), lf.size());
    }
    yyjson_mut_obj_add_val(d, r, "lint_findings", larr);

    yyjson_mut_val* darr = yyjson_mut_arr(d);
    for (const sim::PowerDomainSummary& dom : rep.domains) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_strncpy(d, o, "name", dom.name.data(), dom.name.size());
      yyjson_mut_obj_add_strncpy(d, o, "primary_power_net", dom.primary_power_net.data(),
                                 dom.primary_power_net.size());
      yyjson_mut_obj_add_strncpy(d, o, "primary_ground_net", dom.primary_ground_net.data(),
                                 dom.primary_ground_net.size());
      yyjson_mut_obj_add_strncpy(d, o, "simstate", dom.simstate.data(), dom.simstate.size());
      yyjson_mut_obj_add_strncpy(d, o, "active_power_state", dom.active_power_state.data(),
                                 dom.active_power_state.size());
      yyjson_mut_obj_add_bool(d, o, "iso_asserted", dom.iso_asserted);
      yyjson_mut_obj_add_bool(d, o, "retention_valid", dom.retention_valid);
      yyjson_mut_obj_add_uint(d, o, "collapse_count", dom.collapse_count);
      yyjson_mut_arr_append(darr, o);
    }
    yyjson_mut_obj_add_val(d, r, "domains", darr);

    yyjson_mut_val* parr = yyjson_mut_arr(d);
    for (const sim::PstSummary& p : rep.psts) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_strncpy(d, o, "name", p.name.data(), p.name.size());
      yyjson_mut_obj_add_strncpy(d, o, "active_state", p.active_state.data(),
                                 p.active_state.size());
      yyjson_mut_obj_add_bool(d, o, "is_legal", p.is_legal);
      yyjson_mut_val* lstates = yyjson_mut_arr(d);
      for (const std::string& ls : p.legal_states) {
        yyjson_mut_arr_add_strncpy(d, lstates, ls.data(), ls.size());
      }
      yyjson_mut_obj_add_val(d, o, "legal_states", lstates);
      yyjson_mut_arr_append(parr, o);
    }
    yyjson_mut_obj_add_val(d, r, "psts", parr);

    yyjson_mut_val* earr = yyjson_mut_arr(d);
    const auto& ev_src = !rep.events.empty() ? rep.events : s->wavedb.PowerEvents();
    for (const sim::PowerDomainEvent& ev : ev_src) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, o, "time", ev.time);
      yyjson_mut_obj_add_uint(d, o, "delta", ev.delta);
      yyjson_mut_obj_add_strncpy(d, o, "domain", ev.domain.data(), ev.domain.size());
      const std::string_view kname = sim::LpDomainEventKindName(ev.kind);
      yyjson_mut_obj_add_strncpy(d, o, "kind", kname.data(), kname.size());
      if (!ev.switch_name.empty()) {
        yyjson_mut_obj_add_strncpy(d, o, "switch", ev.switch_name.data(), ev.switch_name.size());
      }
      yyjson_mut_obj_add_strncpy(d, o, "detail", ev.detail.data(), ev.detail.size());
      yyjson_mut_arr_append(earr, o);
    }
    yyjson_mut_obj_add_val(d, r, "events", earr);

    yyjson_mut_val* tarr = yyjson_mut_arr(d);
    const auto& tr_src =
        !rep.pst_transitions.empty() ? rep.pst_transitions : s->wavedb.PstTransitions();
    for (const sim::PstTransitionEvent& tr : tr_src) {
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, o, "time", tr.time);
      yyjson_mut_obj_add_strncpy(d, o, "pst", tr.pst_name.data(), tr.pst_name.size());
      yyjson_mut_obj_add_strncpy(d, o, "from_state", tr.from_state.data(), tr.from_state.size());
      yyjson_mut_obj_add_strncpy(d, o, "to_state", tr.to_state.data(), tr.to_state.size());
      yyjson_mut_obj_add_bool(d, o, "is_legal", tr.is_legal);
      yyjson_mut_arr_append(tarr, o);
    }
    yyjson_mut_obj_add_val(d, r, "pst_transitions", tarr);
    return WriteMutDoc(d);
  }

  if (tool_name == "ui_snapshot") {
    return server.bridge_->Snapshot().ToJson();
  }

  if (tool_name == "ui_control") {
    const auto action = GetOptStr(args, "action");
    if (!action.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'action'"));
    }
    if (*action == "set_panel") {
      return server.bridge_
          ->Apply(CmdSetPanel{.panel = GetOptStr(args, "panel").value_or("waveform")})
          .ToJson();
    }
    if (*action == "focus_time") {
      return server.bridge_
          ->Apply(CmdFocusTime{
              .t_start = GetOptU64(args, "t_start").value_or(0),
              .t_end = GetOptU64(args, "t_end").value_or(100),
              .cursor_primary = GetOptU64(args, "cursor"),
              .cursor_secondary = std::nullopt,
          })
          .ToJson();
    }
    if (*action == "add_signals") {
      return server.bridge_->Apply(CmdAddSignals{.signals = GetStrArray(args, "paths")}).ToJson();
    }
    if (*action == "highlight_cone") {
      return server.bridge_->Apply(CmdHighlightCone{.signals = GetStrArray(args, "paths")})
          .ToJson();
    }
    if (*action == "clear_annotations") {
      return server.bridge_->Apply(CmdClearAnnotations{}).ToJson();
    }
    return server.bridge_->Snapshot().ToJson();
  }

  if (tool_name == "ui_wave_diagram") {
    std::string patch_str = "{}";
    if (const auto raw_patch = GetOptStr(args, "patch_json");
        raw_patch.has_value() && !raw_patch->empty()) {
      yyjson_doc* pdoc = yyjson_read(raw_patch->data(), raw_patch->size(), 0);
      if (pdoc == nullptr || !yyjson_is_obj(yyjson_doc_get_root(pdoc))) {
        if (pdoc != nullptr) {
          yyjson_doc_free(pdoc);
        }
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, "ui_wave_diagram: invalid 'patch_json' object"));
      }
      yyjson_doc_free(pdoc);
      patch_str = *raw_patch;
    } else if (args != nullptr && yyjson_is_obj(args)) {
      size_t len = 0;
      char* raw = yyjson_val_write(args, 0, &len);
      patch_str.assign(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
      std::free(raw);
    }

    bool dispatched = false;
    if (server.ui_bridge_dir_.has_value()) {
      ++server.wave_diagram_seq_;
      const std::string envelope =
          fmt::format(R"({{"action":"wave_diagram","patch":{}}})", patch_str);
      const std::filesystem::path inbox_file =
          *server.ui_bridge_dir_ / "inbox" /
          fmt::format("wave_diagram_{}.json", server.wave_diagram_seq_);
      if (auto st = WriteAtomicFile(inbox_file, envelope); st.has_value()) {
        dispatched = true;
      }
    }
    return fmt::format(
        R"({{"schema":"svpp.wave_diagram/1","ok":true,"dispatched_to_bridge":{},"patch":{}}})",
        dispatched ? "true" : "false", patch_str);
  }

  if (tool_name == "ui_propose_decision") {
    CmdProposeDecision cmd;
    cmd.title = GetOptStr(args, "title").value_or("Decision Required");
    cmd.summary = GetOptStr(args, "summary").value_or("");
    if (args != nullptr && yyjson_is_obj(args)) {
      if (yyjson_val* opts = yyjson_obj_get(args, "options");
          opts != nullptr && yyjson_is_arr(opts)) {
        size_t idx = 0;
        size_t max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(opts, idx, max, item) {
          if (yyjson_is_obj(item)) {
            cmd.options.push_back(DecisionOption{
                .id = GetOptStr(item, "id").value_or(fmt::format("opt{}", idx)),
                .label = GetOptStr(item, "label").value_or("Option"),
                .description = GetOptStr(item, "description").value_or(""),
            });
          }
        }
      }
    }
    return server.bridge_->Apply(cmd).ToJson();
  }

  if (tool_name == "ui_resolve_decision") {
    return server.bridge_
        ->Apply(CmdResolveDecision{
            .decision_id = GetOptU64(args, "decision_id").value_or(1),
            .option_id = GetOptStr(args, "option_id").value_or(""),
            .note = GetOptStr(args, "note"),
        })
        .ToJson();
  }

  if (tool_name == "ui_wait_decision") {
    const uint64_t did = GetOptU64(args, "decision_id").value_or(1);
    constexpr uint64_t kMaxWaitMs = 600'000u;
    const uint64_t timeout_ms =
        std::min<uint64_t>(GetOptU64(args, "timeout_ms").value_or(50), kMaxWaitMs);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(static_cast<int64_t>(timeout_ms));
    while (true) {
      const UiState st = server.bridge_->Snapshot();
      for (const UiDecision& d : st.decisions) {
        if (d.id == did && d.state != DecisionStateKind::kPending) {
          return st.ToJson();
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return st.ToJson();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown MCP tool '{}'", tool_name)));
}

}  // namespace svpp::mcp
