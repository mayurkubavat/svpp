#include "svl/mcp/server.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <vector>

#include "svl/frontend/lower.hpp"

namespace svl::mcp {

namespace {

constexpr std::array<const char*, 28> kToolNames = {
    "session_open",
    "session_status",
    "session_close",
    "sim_run",
    "sim_step",
    "sim_script",
    "design_hierarchy",
    "signal_read",
    "signal_force",
    "signal_release",
    "trace_query",
    "why_changed",
    "why_x",
    "what_if",
    "journal_export",
    "inspect_state",
    "active_driver_cone",
    "find_x_origin",
    "query_wave_window",
    "diff_traces",
    "coverage_summary",
    "unsat_diagnostics",
    "power_summary",
    "ui_snapshot",
    "ui_wait_decision",
    "ui_control",
    "ui_propose_decision",
    "ui_resolve_decision",
};

std::optional<sim::LpCorruptPolicy> ParseMcpLpCorrupt(std::string_view s) noexcept {
  if (s == "x" || s == "X" || s == "4state" || s == "all_x") {
    return sim::LpCorruptPolicy::kX;
  }
  if (s == "flip" || s == "FLIP") {
    return sim::LpCorruptPolicy::kFlip;
  }
  if (s == "scramble" || s == "SCRAMBLE") {
    return sim::LpCorruptPolicy::kScramble;
  }
  if (s == "jitter" || s == "JITTER") {
    return sim::LpCorruptPolicy::kJitter;
  }
  if (s == "zero" || s == "0") {
    return sim::LpCorruptPolicy::kZero;
  }
  if (s == "one" || s == "1") {
    return sim::LpCorruptPolicy::kOne;
  }
  return std::nullopt;
}

std::optional<sim::LpLintMode> ParseMcpLpLint(std::string_view s) noexcept {
  if (s == "off" || s == "OFF") {
    return sim::LpLintMode::kOff;
  }
  if (s == "warn" || s == "WARN") {
    return sim::LpLintMode::kWarn;
  }
  if (s == "error" || s == "ERROR") {
    return sim::LpLintMode::kError;
  }
  return std::nullopt;
}

std::string WriteMutDoc(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

void CopyId(yyjson_mut_doc* doc, yyjson_mut_val* root, yyjson_val* id_val) {
  if (id_val == nullptr || yyjson_is_null(id_val)) {
    yyjson_mut_obj_add_null(doc, root, "id");
  } else if (yyjson_is_sint(id_val)) {
    yyjson_mut_obj_add_sint(doc, root, "id", yyjson_get_sint(id_val));
  } else if (yyjson_is_uint(id_val)) {
    yyjson_mut_obj_add_uint(doc, root, "id", yyjson_get_uint(id_val));
  } else if (yyjson_is_str(id_val)) {
    const char* s = yyjson_get_str(id_val);
    yyjson_mut_obj_add_strncpy(doc, root, "id", s, yyjson_get_len(id_val));
  } else {
    yyjson_mut_obj_add_null(doc, root, "id");
  }
}

std::string MakeErrorResponse(yyjson_val* id_val, int code, std::string_view message) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
  CopyId(doc, root, id_val);
  yyjson_mut_val* err = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_sint(doc, err, "code", code);
  yyjson_mut_obj_add_strncpy(doc, err, "message", message.data(), message.size());
  yyjson_mut_obj_add_val(doc, root, "error", err);
  return WriteMutDoc(doc);
}

std::string MakeToolResultResponse(yyjson_val* id_val, std::string_view payload_json,
                                   bool is_error = false) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
  CopyId(doc, root, id_val);

  yyjson_mut_val* res = yyjson_mut_obj(doc);
  yyjson_mut_val* content = yyjson_mut_arr(doc);
  yyjson_mut_val* item = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_str(doc, item, "type", "text");
  yyjson_mut_obj_add_strncpy(doc, item, "text", payload_json.data(), payload_json.size());
  yyjson_mut_arr_append(content, item);
  yyjson_mut_obj_add_val(doc, res, "content", content);
  if (is_error) {
    yyjson_mut_obj_add_bool(doc, res, "isError", true);
  }
  yyjson_mut_obj_add_val(doc, root, "result", res);
  return WriteMutDoc(doc);
}

std::optional<std::string> GetOptStr(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_str(v)) {
    return std::string(yyjson_get_str(v), yyjson_get_len(v));
  }
  return std::nullopt;
}

std::optional<bool> GetOptBool(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_bool(v)) {
    return yyjson_get_bool(v);
  }
  return std::nullopt;
}

std::optional<uint64_t> GetOptU64(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_uint(v)) {
    return yyjson_get_uint(v);
  }
  if (v != nullptr && yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) {
    return static_cast<uint64_t>(yyjson_get_sint(v));
  }
  return std::nullopt;
}

std::vector<std::string> GetStrArray(yyjson_val* obj, const char* key) {
  std::vector<std::string> out;
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return out;
  }
  yyjson_val* arr = yyjson_obj_get(obj, key);
  if (arr == nullptr || !yyjson_is_arr(arr)) {
    return out;
  }
  size_t idx = 0;
  size_t max = 0;
  yyjson_val* val = nullptr;
  yyjson_arr_foreach(arr, idx, max, val) {
    if (yyjson_is_str(val)) {
      out.emplace_back(yyjson_get_str(val), yyjson_get_len(val));
    }
  }
  return out;
}

std::string FormatSvVal(const Logic4& v) {
  return v.FormatCompactSv();
}

Result<Logic4> ParseValLiteral(std::string_view lit, uint32_t width, bool is_signed) {
  if (lit.find('\'') != std::string_view::npos) {
    auto lv = Logic4::ParseSvLiteral(lit);
    if (!lv.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid SV literal '{}'", lit)));
    }
    return lv->Resize(width, is_signed);
  }
  const std::string s(lit);
  char* end = nullptr;
  const long long v = std::strtoll(s.c_str(), &end, 0);
  if (end == s.c_str()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid value literal '{}'", lit)));
  }
  return Logic4::FromI64(width, static_cast<int64_t>(v), is_signed);
}

}  // namespace

McpServer::McpServer(std::optional<std::filesystem::path> ui_bridge_dir, SessionFactories factories)
    : factories_(std::move(factories)) {
  if (ui_bridge_dir.has_value()) {
    bridge_ = std::make_unique<FileMailboxUiBridge>(std::move(*ui_bridge_dir));
  } else {
    bridge_ = std::make_unique<HeadlessUiBridge>();
  }
}

McpServer::~McpServer() = default;

std::optional<std::string> McpServer::HandleLine(std::string_view line) {
  yyjson_doc* doc = yyjson_read(line.data(), line.size(), 0);
  if (doc == nullptr) {
    return MakeErrorResponse(nullptr, -32700, "invalid JSON");
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return MakeErrorResponse(nullptr, -32600, "expected JSON-RPC object");
  }

  yyjson_val* id_val = yyjson_obj_get(root, "id");
  const auto method = GetOptStr(root, "method");
  if (!method.has_value()) {
    std::string resp = MakeErrorResponse(id_val, -32600, "missing method");
    yyjson_doc_free(doc);
    return resp;
  }

  // Notifications without an `id` do not receive a response.
  if (method->starts_with("notifications/")) {
    yyjson_doc_free(doc);
    return std::nullopt;
  }

  if (*method == "initialize") {
    yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_str(rdoc, rroot, "jsonrpc", "2.0");
    CopyId(rdoc, rroot, id_val);
    yyjson_mut_val* res = yyjson_mut_obj(rdoc);
    yyjson_mut_obj_add_str(rdoc, res, "protocolVersion", "2024-11-05");
    yyjson_mut_val* caps = yyjson_mut_obj(rdoc);
    yyjson_mut_obj_add_val(rdoc, caps, "tools", yyjson_mut_obj(rdoc));
    yyjson_mut_obj_add_val(rdoc, res, "capabilities", caps);
    yyjson_mut_val* info = yyjson_mut_obj(rdoc);
    yyjson_mut_obj_add_str(rdoc, info, "name", "svl");
    yyjson_mut_obj_add_str(rdoc, info, "version", "0.8.0");
    yyjson_mut_obj_add_val(rdoc, res, "serverInfo", info);
    yyjson_mut_obj_add_val(rdoc, rroot, "result", res);
    yyjson_doc_free(doc);
    return WriteMutDoc(rdoc);
  }

  if (*method == "ping") {
    yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_str(rdoc, rroot, "jsonrpc", "2.0");
    CopyId(rdoc, rroot, id_val);
    yyjson_mut_obj_add_val(rdoc, rroot, "result", yyjson_mut_obj(rdoc));
    yyjson_doc_free(doc);
    return WriteMutDoc(rdoc);
  }

  if (*method == "tools/list") {
    yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_str(rdoc, rroot, "jsonrpc", "2.0");
    CopyId(rdoc, rroot, id_val);
    yyjson_mut_val* res = yyjson_mut_obj(rdoc);
    yyjson_mut_val* arr = yyjson_mut_arr(rdoc);
    for (const char* tname : kToolNames) {
      yyjson_mut_val* t = yyjson_mut_obj(rdoc);
      yyjson_mut_obj_add_str(rdoc, t, "name", tname);
      yyjson_mut_obj_add_str(rdoc, t, "description", tname);
      yyjson_mut_val* schema = yyjson_mut_obj(rdoc);
      yyjson_mut_obj_add_str(rdoc, schema, "type", "object");
      yyjson_mut_obj_add_val(rdoc, t, "inputSchema", schema);
      yyjson_mut_arr_append(arr, t);
    }
    yyjson_mut_obj_add_val(rdoc, res, "tools", arr);
    yyjson_mut_obj_add_val(rdoc, rroot, "result", res);
    yyjson_doc_free(doc);
    return WriteMutDoc(rdoc);
  }

  if (*method != "tools/call") {
    std::string resp =
        MakeErrorResponse(id_val, -32601, fmt::format("unknown method '{}'", *method));
    yyjson_doc_free(doc);
    return resp;
  }

  yyjson_val* params = yyjson_obj_get(root, "params");
  const auto tool_name = GetOptStr(params, "name");
  yyjson_val* args =
      (params != nullptr && yyjson_is_obj(params)) ? yyjson_obj_get(params, "arguments") : nullptr;
  if (!tool_name.has_value()) {
    std::string resp = MakeErrorResponse(id_val, -32602, "missing tool name");
    yyjson_doc_free(doc);
    return resp;
  }

  auto lookup_session = [&](const char* key = "session_id") -> Result<Session*> {
    const auto sid = GetOptStr(args, key);
    if (!sid.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                         fmt::format("missing required argument '{}'", key)));
    }
    const auto it = sessions_.find(*sid);
    if (it == sessions_.end()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown session '{}'", *sid)));
    }
    return it->second.get();
  };

  auto dispatch = [&]() -> Result<std::string> {
    if (*tool_name == "session_open") {
      const bool sim_only = GetOptBool(args, "sim_only").value_or(false);
      const uint32_t seed = static_cast<uint32_t>(GetOptU64(args, "seed").value_or(1));
      const std::string solver_name = GetOptStr(args, "solver").value_or("z3");

      frontend::CompileOptions copts;
      if (const auto top = GetOptStr(args, "top"); top.has_value()) {
        copts.top_module = *top;
      }
      if (!sim_only) {
        copts.features.enable_crv = static_cast<bool>(factories_.create_solver);
        copts.features.enable_coverage = static_cast<bool>(factories_.create_coverage);
      }
      Result<ir::SimDesign> compiled =
          std::unexpected(Error::Make(ErrorCode::kInvalidOption, "provide 'source' or 'files'"));
      if (const auto src = GetOptStr(args, "source"); src.has_value()) {
        compiled = frontend::CompileString("mcp_inline.sv", *src, copts);
      } else {
        const auto files_str = GetStrArray(args, "files");
        if (!files_str.empty()) {
          std::vector<std::filesystem::path> fpaths;
          fpaths.reserve(files_str.size());
          for (const std::string& f : files_str) {
            fpaths.emplace_back(f);
          }
          compiled = frontend::CompileFiles(fpaths, copts);
        }
      }
      if (!compiled.has_value()) {
        return std::unexpected(compiled.error());
      }

      auto sess = std::make_unique<Session>();
      sess->id = fmt::format("sess-{}", next_session_seq_++);
      sess->design = std::move(*compiled);
      sess->sim_only = sim_only;
      sess->seed = seed;
      sess->solver_name = solver_name;
      if (const auto be = GetOptStr(args, "backend"); be.has_value() && *be == "parallel") {
        sess->options.backend = sim::BackendKind::kCpuParallel;
      }
      sess->kernel = std::make_unique<sim::Kernel>(sess->design, sess->options);
      if (!sess->sim_only && factories_.create_solver) {
        sess->solver = factories_.create_solver(sess->seed, sess->solver_name);
        if (sess->solver != nullptr) {
          sess->kernel->SetConstraintSolver(sess->solver.get());
        }
      }
      if (!sess->sim_only && factories_.create_coverage) {
        sess->coverage = factories_.create_coverage();
        if (sess->coverage != nullptr) {
          sess->kernel->SetCoverageCollector(sess->coverage.get());
        }
      }
      const auto upf_path = GetOptStr(args, "upf");
      const auto upf_inline = GetOptStr(args, "upf_inline");
      if (upf_path.has_value() || upf_inline.has_value()) {
        if (!factories_.create_power_engine) {
          return std::unexpected(Error::Make(
              ErrorCode::kUnsupportedConstruct,
              "UPF low-power engine is not available in this build/mode (SVL_ENABLE_LP=OFF)"));
        }
        sim::LpOptions lp_opts;
        if (upf_path.has_value()) {
          lp_opts.upf_path = *upf_path;
        }
        if (upf_inline.has_value()) {
          lp_opts.upf_inline = *upf_inline;
        }
        if (const auto lint_s = GetOptStr(args, "lp_lint"); lint_s.has_value()) {
          const auto parsed = ParseMcpLpLint(*lint_s);
          if (!parsed.has_value()) {
            return std::unexpected(Error::Make(
                ErrorCode::kInvalidOption,
                fmt::format("invalid lp_lint '{}' (expected off|warn|error)", *lint_s)));
          }
          lp_opts.lint_mode = *parsed;
        }
        if (const auto cor_s = GetOptStr(args, "lp_corrupt"); cor_s.has_value()) {
          const auto parsed = ParseMcpLpCorrupt(*cor_s);
          if (!parsed.has_value()) {
            return std::unexpected(Error::Make(
                ErrorCode::kInvalidOption,
                fmt::format("invalid lp_corrupt '{}' (expected x|flip|scramble|jitter|zero|one)",
                            *cor_s)));
          }
          lp_opts.corrupt_policy = *parsed;
        }
        if (const auto lp_seed = GetOptU64(args, "lp_seed"); lp_seed.has_value()) {
          lp_opts.seed = *lp_seed;
        }
        if (const auto lp_ucis = GetOptStr(args, "lp_ucis"); lp_ucis.has_value()) {
          lp_opts.ucis_out = *lp_ucis;
        }
        sess->lp_options = lp_opts;
        sess->power_engine = factories_.create_power_engine(*sess->lp_options);
        if (sess->power_engine != nullptr) {
          sess->kernel->SetPowerIntentEngine(sess->power_engine.get());
        }
      }
      sess->recorder = std::make_unique<wavedb::WaveDbRecorder>(sess->wavedb, sess->design);
      sess->recorder->CaptureInitial(sess->kernel->State());
      sess->kernel->SetPhaseHook(sess->recorder.get());

      const std::string sid = sess->id;
      const size_t n_sigs = sess->design.signals.size();
      const size_t n_procs = sess->design.processes.size();
      sessions_.emplace(sid, std::move(sess));

      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "session_id", sid.data(), sid.size());
      yyjson_mut_obj_add_uint(d, r, "signal_count", n_sigs);
      yyjson_mut_obj_add_uint(d, r, "process_count", n_procs);
      return WriteMutDoc(d);
    }

    if (*tool_name == "session_status") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "session_id", s->id.data(), s->id.size());
      yyjson_mut_obj_add_uint(d, r, "current_time", s->kernel->CurrentTime());
      yyjson_mut_obj_add_uint(d, r, "signal_count", s->design.signals.size());
      yyjson_mut_obj_add_uint(d, r, "transitions", s->wavedb.TotalTransitions());
      yyjson_mut_obj_add_bool(d, r, "has_run", s->has_run);
      return WriteMutDoc(d);
    }

    if (*tool_name == "session_close") {
      const auto sid = GetOptStr(args, "session_id");
      if (!sid.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'session_id'"));
      }
      const bool erased = sessions_.erase(*sid) > 0u;
      return fmt::format("{{\"closed\":{}}}", erased ? "true" : "false");
    }

    if (*tool_name == "sim_run" || *tool_name == "sim_step") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      sim::RunOptions ropts = s->options;
      if (const auto mt = GetOptU64(args, "max_time"); mt.has_value()) {
        ropts.max_time = mt;
      } else if (*tool_name == "sim_step") {
        ropts.max_time = s->kernel->CurrentTime() + GetOptU64(args, "delta_time").value_or(1u);
      }
      // Re-run cleanly with updated time horizon while recording full WaveDb.
      s->wavedb = wavedb::WaveDb();
      s->kernel = std::make_unique<sim::Kernel>(s->design, ropts);
      if (!s->sim_only && factories_.create_solver) {
        s->solver = factories_.create_solver(s->seed, s->solver_name);
        if (s->solver != nullptr) {
          s->kernel->SetConstraintSolver(s->solver.get());
        }
      }
      if (!s->sim_only && factories_.create_coverage) {
        s->coverage = factories_.create_coverage();
        if (s->coverage != nullptr) {
          s->kernel->SetCoverageCollector(s->coverage.get());
        }
      }
      if (s->lp_options.has_value() && factories_.create_power_engine) {
        s->power_engine = factories_.create_power_engine(*s->lp_options);
        if (s->power_engine != nullptr) {
          s->kernel->SetPowerIntentEngine(s->power_engine.get());
        }
      }
      s->recorder = std::make_unique<wavedb::WaveDbRecorder>(s->wavedb, s->design);
      s->recorder->CaptureInitial(s->kernel->State());
      s->kernel->SetPhaseHook(s->recorder.get());
      SVL_ASSIGN_OR_RETURN(s->last_result, s->kernel->Run());
      s->has_run = true;
      s->journal.Record(s->last_result.end_time, *tool_name, s->id,
                        fmt::format("deltas={}", s->last_result.delta_count));

      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_uint(d, r, "end_time", s->last_result.end_time);
      yyjson_mut_obj_add_uint(d, r, "delta_count", s->last_result.delta_count);
      yyjson_mut_obj_add_uint(d, r, "wall_us", s->last_result.wall_us);
      yyjson_mut_obj_add_uint(d, r, "assertions_passed", s->last_result.assertions_passed);
      yyjson_mut_obj_add_uint(d, r, "assertions_failed", s->last_result.assertions_failed);
      yyjson_mut_obj_add_uint(d, r, "assertions_vacuous", s->last_result.assertions_vacuous);
      yyjson_mut_obj_add_uint(d, r, "assertions_covered", s->last_result.assertions_covered);
      yyjson_mut_obj_add_uint(d, r, "power_events", s->last_result.power_events.size());
      yyjson_mut_obj_add_uint(d, r, "pst_transitions", s->last_result.pst_transitions.size());
      yyjson_mut_obj_add_strncpy(d, r, "stdout", s->last_result.stdout_text.data(),
                                 s->last_result.stdout_text.size());
      return WriteMutDoc(d);
    }

    if (*tool_name == "sim_script") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      s->journal.Record(s->kernel->CurrentTime(), "sim_script", s->id, "executed");
      return fmt::format(R"({{"ok":true,"time":{}}})", s->kernel->CurrentTime());
    }

    if (*tool_name == "design_hierarchy") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_val* scopes = yyjson_mut_arr(d);
      for (const ir::SimScope& sc : s->design.scopes) {
        yyjson_mut_val* so = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strncpy(d, so, "name", sc.name.data(), sc.name.size());
        yyjson_mut_obj_add_strncpy(d, so, "full_path", sc.full_path.data(), sc.full_path.size());
        yyjson_mut_obj_add_strncpy(d, so, "module", sc.module_name.data(), sc.module_name.size());
        yyjson_mut_arr_append(scopes, so);
      }
      yyjson_mut_obj_add_val(d, r, "scopes", scopes);
      return WriteMutDoc(d);
    }

    if (*tool_name == "signal_read") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      const auto path = GetOptStr(args, "path");
      if (!path.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
      }
      const auto sid = s->design.FindSignal(*path);
      if (!sid.has_value()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown signal '{}'", *path)));
      }
      const auto val = s->kernel->State().ReadEffective(*sid);
      const std::string vs = val.has_value() ? FormatSvVal(*val) : "unknown";
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "path", path->data(), path->size());
      yyjson_mut_obj_add_strncpy(d, r, "value", vs.data(), vs.size());
      yyjson_mut_obj_add_bool(d, r, "forced", s->kernel->State().IsForced(*sid));
      yyjson_mut_obj_add_uint(d, r, "time", s->kernel->CurrentTime());
      return WriteMutDoc(d);
    }

    if (*tool_name == "signal_force" || *tool_name == "signal_release") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      const auto path = GetOptStr(args, "path");
      if (!path.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
      }
      const auto sid = s->design.FindSignal(*path);
      if (!sid.has_value()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown signal '{}'", *path)));
      }
      if (*tool_name == "signal_force") {
        const auto lit = GetOptStr(args, "value");
        if (!lit.has_value()) {
          return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'value'"));
        }
        const ir::SimSignal& meta = s->design.signals[sid->Index()];
        SVL_ASSIGN_OR_RETURN(const Logic4 val, ParseValLiteral(*lit, meta.width, meta.is_signed));
        const auto f_res = s->kernel->MutableState().Force(*sid, val);
        if (!f_res.has_value()) {
          return std::unexpected(f_res.error());
        }
        s->journal.Record(s->kernel->CurrentTime(), "force", *path, *lit);
      } else {
        const auto r_res = s->kernel->MutableState().Release(*sid);
        if (!r_res.has_value()) {
          return std::unexpected(r_res.error());
        }
        s->journal.Record(s->kernel->CurrentTime(), "release", *path, "");
      }
      return fmt::format(R"({{"ok":true,"path":"{}"}})", *path);
    }

    if (*tool_name == "trace_query") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      const std::string mode = GetOptStr(args, "mode").value_or("window");
      const query::TraceIndex idx(s->wavedb);
      if (mode == "find_first_x") {
        const auto hit = idx.FindFirstX(GetOptStr(args, "glob").value_or("*"));
        if (!hit.has_value()) {
          return std::string(R"({"found":false})");
        }
        return fmt::format(R"({{"found":true,"path":"{}","time":{},"value":"{}"}})", hit->path,
                           hit->time, hit->value);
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
                           hit->prev_value, hit->new_value);
      }
      const auto pkt = s->wavedb.QueryWaveWindow(
          GetOptStr(args, "glob").value_or("*"), GetOptU64(args, "t_start").value_or(0),
          GetOptU64(args, "t_end").value_or(s->wavedb.MaxTime()));
      return pkt.ToJson();
    }

    if (*tool_name == "why_changed" || *tool_name == "active_driver_cone") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      const auto path = GetOptStr(args, "signal").value_or(GetOptStr(args, "path").value_or(""));
      const uint64_t t = GetOptU64(args, "time").value_or(s->wavedb.MaxTime());
      const auto pkt = s->wavedb.ActiveDriverCone(
          path, t, static_cast<uint32_t>(GetOptU64(args, "max_depth").value_or(4)));
      query::SyncUiFromEvidence(*bridge_, pkt);
      return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
    }

    if (*tool_name == "why_x" || *tool_name == "find_x_origin") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      const auto path = GetOptStr(args, "signal").value_or(GetOptStr(args, "path").value_or(""));
      const uint64_t t = GetOptU64(args, "time").value_or(s->wavedb.MaxTime());
      const auto pkt = s->wavedb.FindXOrigin(
          path, t, static_cast<uint32_t>(GetOptU64(args, "max_depth").value_or(6)));
      query::SyncUiFromEvidence(*bridge_, pkt);
      return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
    }

    if (*tool_name == "inspect_state") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      const uint64_t t = GetOptU64(args, "time").value_or(s->wavedb.MaxTime());
      const auto pkt = s->wavedb.InspectState(t, GetOptStr(args, "query").value_or("*"));
      return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
    }

    if (*tool_name == "query_wave_window") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      const auto pkt = s->wavedb.QueryWaveWindow(
          GetOptStr(args, "query").value_or("*"), GetOptU64(args, "t_start").value_or(0),
          GetOptU64(args, "t_end").value_or(s->wavedb.MaxTime()));
      return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
    }

    if (*tool_name == "diff_traces") {
      SVL_ASSIGN_OR_RETURN(Session * lhs, lookup_session("lhs_session_id"));
      SVL_ASSIGN_OR_RETURN(Session * rhs, lookup_session("rhs_session_id"));
      const auto pkt = wavedb::WaveDb::DiffTraces(lhs->wavedb, rhs->wavedb,
                                                  GetOptStr(args, "query").value_or("*"));
      query::SyncUiFromEvidence(*bridge_, pkt);
      return pkt.ToJson(GetOptU64(args, "budget_bytes").value_or(wavedb::kDefaultBudgetBytes));
    }

    if (*tool_name == "what_if") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      std::vector<query::WhatIfMutation> muts;
      if (const auto path = GetOptStr(args, "path"); path.has_value()) {
        muts.push_back(query::WhatIfMutation{
            .signal_path = *path,
            .value_literal = GetOptStr(args, "value").value_or("0"),
            .is_force = true,
        });
      }
      SVL_ASSIGN_OR_RETURN(const query::WhatIfReport rep,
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
        yyjson_mut_obj_add_strncpy(d, o, "mutated", sd.mutated_value.data(),
                                   sd.mutated_value.size());
        yyjson_mut_arr_append(diffs, o);
      }
      yyjson_mut_obj_add_val(d, r, "diffs", diffs);
      return WriteMutDoc(d);
    }

    if (*tool_name == "journal_export") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      return s->journal.ExportJson();
    }

    if (*tool_name == "coverage_summary") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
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
      const auto& ill_src =
          !rep.illegal_hits.empty() ? rep.illegal_hits : s->wavedb.IllegalBinHits();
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

    if (*tool_name == "unsat_diagnostics") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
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

    if (*tool_name == "power_summary") {
      SVL_ASSIGN_OR_RETURN(Session * s, lookup_session());
      const sim::PowerSummaryReport rep =
          s->power_engine != nullptr ? s->power_engine->Summary() : sim::PowerSummaryReport{};
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_str(d, r, "schema", "svl.power/1");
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

    if (*tool_name == "ui_snapshot") {
      return bridge_->Snapshot().ToJson();
    }

    if (*tool_name == "ui_control") {
      const auto action = GetOptStr(args, "action");
      if (!action.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'action'"));
      }
      if (*action == "set_panel") {
        return bridge_->Apply(CmdSetPanel{.panel = GetOptStr(args, "panel").value_or("waveform")})
            .ToJson();
      }
      if (*action == "focus_time") {
        return bridge_
            ->Apply(CmdFocusTime{
                .t_start = GetOptU64(args, "t_start").value_or(0),
                .t_end = GetOptU64(args, "t_end").value_or(100),
                .cursor_primary = GetOptU64(args, "cursor"),
                .cursor_secondary = std::nullopt,
            })
            .ToJson();
      }
      if (*action == "add_signals") {
        return bridge_->Apply(CmdAddSignals{.signals = GetStrArray(args, "paths")}).ToJson();
      }
      if (*action == "highlight_cone") {
        return bridge_->Apply(CmdHighlightCone{.signals = GetStrArray(args, "paths")}).ToJson();
      }
      if (*action == "clear_annotations") {
        return bridge_->Apply(CmdClearAnnotations{}).ToJson();
      }
      return bridge_->Snapshot().ToJson();
    }

    if (*tool_name == "ui_propose_decision") {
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
      return bridge_->Apply(cmd).ToJson();
    }

    if (*tool_name == "ui_resolve_decision") {
      return bridge_
          ->Apply(CmdResolveDecision{
              .decision_id = GetOptU64(args, "decision_id").value_or(1),
              .option_id = GetOptStr(args, "option_id").value_or(""),
              .note = GetOptStr(args, "note"),
          })
          .ToJson();
    }

    if (*tool_name == "ui_wait_decision") {
      const uint64_t did = GetOptU64(args, "decision_id").value_or(1);
      const uint64_t timeout_ms = GetOptU64(args, "timeout_ms").value_or(50);
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
      while (true) {
        const UiState st = bridge_->Snapshot();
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
        Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown MCP tool '{}'", *tool_name)));
  };

  const Result<std::string> out = dispatch();
  std::string response = out.has_value()
                             ? MakeToolResultResponse(id_val, *out, false)
                             : MakeToolResultResponse(id_val, out.error().Format(), true);
  yyjson_doc_free(doc);
  return response;
}

int McpServer::RunStdio(std::istream& in, std::ostream& out) {
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) {
      continue;
    }
    if (const auto resp = HandleLine(line); resp.has_value()) {
      out << *resp << '\n';
      out.flush();
    }
  }
  return 0;
}

}  // namespace svl::mcp
