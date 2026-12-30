/// @file server.cpp
/// @brief JSON-RPC 2.0 MCP server framing, session lifecycle, execution control, and stdio loop
///        (`libs/svpp_mcp`).
///
/// Architectural invariants:
///   - JSON-RPC 2.0 notifications (absent `id` or `notifications/*`) emit no response.
///   - `McpServer::Session` destroys `kernel` before resetting `wavedb`/`recorder`/engines.
///   - All string fields embedded into JSON responses are escaped via `yyjson` or
///     `svpp::base::EscapeJson`.

#include <fmt/format.h>
#include <yyjson.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <sstream>
#include <thread>
#include <vector>

#include "server_internal.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/control/sim_controller.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::mcp {

namespace detail {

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
  return control::ParseSignalValue(lit, width, is_signed);
}

}  // namespace detail

Result<McpServer::Session*> McpToolDispatcher::LookupSession(McpServer& server, yyjson_val* args,
                                                             const char* key) {
  const auto sid = detail::GetOptStr(args, key);
  if (!sid.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("missing required argument '{}'", key)));
  }
  const auto it = server.sessions_.find(*sid);
  if (it == server.sessions_.end()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown session '{}'", *sid)));
  }
  return it->second.get();
}

void McpToolDispatcher::InitOrResetSessionKernel(McpServer& server, McpServer::Session& session,
                                                 bool clear_wavedb) {
  // Always detach and destroy the old kernel before replacing recorder, wavedb, or engines.
  if (session.kernel != nullptr) {
    session.kernel->SetPhaseHook(nullptr);
    session.kernel.reset();
  }
  session.recorder.reset();
  session.solver.reset();
  session.coverage.reset();
  session.power_engine.reset();
  if (clear_wavedb) {
    session.wavedb = wavedb::WaveDb();
  }
  session.script_stdout_len = 0;
  session.script_scope.clear();

  session.kernel = std::make_unique<sim::Kernel>(session.design, session.options);
  if (!session.sim_only && server.factories_.create_solver) {
    session.solver = server.factories_.create_solver(session.seed, session.solver_name);
    if (session.solver != nullptr) {
      session.kernel->SetConstraintSolver(session.solver.get());
    }
  }
  if (!session.sim_only && server.factories_.create_coverage) {
    session.coverage = server.factories_.create_coverage();
    if (session.coverage != nullptr) {
      session.kernel->SetCoverageCollector(session.coverage.get());
    }
  }
  if (session.lp_options.has_value() && server.factories_.create_power_engine) {
    session.power_engine = server.factories_.create_power_engine(*session.lp_options);
    if (session.power_engine != nullptr) {
      session.kernel->SetPowerIntentEngine(session.power_engine.get());
    }
  }
  session.recorder = std::make_unique<wavedb::WaveDbRecorder>(session.wavedb, session.design);
  session.recorder->CaptureInitial(session.kernel->State());
  session.kernel->SetPhaseHook(session.recorder.get());
}

namespace {

using detail::FormatSvVal;
using detail::GetOptBool;
using detail::GetOptStr;
using detail::GetOptU64;
using detail::GetStrArray;
using detail::ParseMcpLpCorrupt;
using detail::ParseMcpLpLint;
using detail::WriteMutDoc;

constexpr std::array<const char*, 34> kToolNames = {
    "session_open",
    "session_status",
    "session_close",
    "sim_run",
    "sim_step",
    "sim_script",
    "sim_force",
    "sim_release",
    "sim_deposit",
    "sim_breakpoint",
    "wave_write_fst",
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
    "ui_wave_diagram",
    "ui_propose_decision",
    "ui_resolve_decision",
};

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

}  // namespace

McpServer::McpServer(std::optional<std::filesystem::path> ui_bridge_dir, SessionFactories factories)
    : factories_(std::move(factories)), ui_bridge_dir_(ui_bridge_dir) {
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

  // JSON-RPC 2.0 notifications (absent `id` or `notifications/*`) receive no response.
  if (id_val == nullptr || method->starts_with("notifications/")) {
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
    yyjson_mut_obj_add_str(rdoc, info, "name", "svpp");
    yyjson_mut_obj_add_str(rdoc, info, "version", "1.14.0");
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
        copts.features.enable_crv =
            static_cast<bool>(factories_.create_solver) || GetOptBool(args, "uvm").value_or(false);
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
            if (!sim_only && fpaths.back().filename() == "uvm_pkg.sv") {
              copts.features.enable_crv = true;
            }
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

      const auto upf_path = GetOptStr(args, "upf");
      const auto upf_inline = GetOptStr(args, "upf_inline");
      if (upf_path.has_value() || upf_inline.has_value()) {
        if (!factories_.create_power_engine) {
          return std::unexpected(Error::Make(
              ErrorCode::kUnsupportedConstruct,
              "UPF low-power engine is not available in this build/mode (SVPP_ENABLE_LP=OFF)"));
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
      }
      McpToolDispatcher::InitOrResetSessionKernel(*this, *sess, /*clear_wavedb=*/false);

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
      SVPP_ASSIGN_OR_RETURN(Session * s, McpToolDispatcher::LookupSession(*this, args));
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
      SVPP_ASSIGN_OR_RETURN(Session * s, McpToolDispatcher::LookupSession(*this, args));
      const bool explicit_reset = GetOptBool(args, "reset").value_or(false);
      if (explicit_reset || (s->has_run && s->kernel->IsFinished())) {
        McpToolDispatcher::InitOrResetSessionKernel(*this, *s, /*clear_wavedb=*/true);
      }

      if (*tool_name == "sim_step") {
        const std::string mode = GetOptStr(args, "mode").value_or("time");
        if (mode == "delta") {
          const uint64_t n = GetOptU64(args, "steps").value_or(1u);
          SVPP_ASSIGN_OR_RETURN(s->last_result, s->kernel->StepDelta(n));
        } else if (const auto dt = GetOptU64(args, "delta_time"); dt.has_value()) {
          SVPP_ASSIGN_OR_RETURN(s->last_result, s->kernel->RunFor(*dt));
        } else {
          const uint64_t n = GetOptU64(args, "steps").value_or(1u);
          SVPP_ASSIGN_OR_RETURN(s->last_result, s->kernel->StepTime(n));
        }
      } else if (const auto mt = GetOptU64(args, "max_time"); mt.has_value()) {
        SVPP_ASSIGN_OR_RETURN(s->last_result, s->kernel->RunUntil(*mt));
      } else {
        SVPP_ASSIGN_OR_RETURN(s->last_result, s->kernel->Run());
      }

      s->has_run = true;
      s->script_stdout_len = s->last_result.stdout_text.size();
      s->journal.Record(s->last_result.end_time, *tool_name, s->id,
                        fmt::format("deltas={}", s->last_result.delta_count));

      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_uint(d, r, "end_time", s->last_result.end_time);
      yyjson_mut_obj_add_uint(d, r, "delta_count", s->last_result.delta_count);
      yyjson_mut_obj_add_uint(d, r, "wall_us", s->last_result.wall_us);
      const std::string_view sr = sim::StopReasonName(s->last_result.stop_event.reason);
      yyjson_mut_obj_add_strncpy(d, r, "stop_reason", sr.data(), sr.size());
      if (s->last_result.stop_event.breakpoint_id > 0u) {
        yyjson_mut_obj_add_uint(d, r, "breakpoint_id", s->last_result.stop_event.breakpoint_id);
      }
      if (!s->last_result.stop_event.location.empty()) {
        yyjson_mut_obj_add_strncpy(d, r, "stop_location", s->last_result.stop_event.location.data(),
                                   s->last_result.stop_event.location.size());
      }
      if (!s->last_result.stop_event.signal_path.empty()) {
        yyjson_mut_obj_add_strncpy(d, r, "stop_signal",
                                   s->last_result.stop_event.signal_path.data(),
                                   s->last_result.stop_event.signal_path.size());
      }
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
      SVPP_ASSIGN_OR_RETURN(Session * s, McpToolDispatcher::LookupSession(*this, args));
      const auto script = GetOptStr(args, "script");
      if (!script.has_value()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, "missing required argument 'script'"));
      }
      std::ostringstream script_out;
      if (!script->empty()) {
        control::WaveDumpManager dumps(s->design);
        dumps.Attach(*s->kernel);
        control::SimController ctrl(s->design, *s->kernel, dumps, &s->wavedb);
        ctrl.SetPolicy(control::ControlPolicy{.read_only = false, .allow_file_io = false});
        ctrl.SetPrintedStdoutLen(s->script_stdout_len);
        if (!s->script_scope.empty()) {
          const auto sc_st = ctrl.SetScope(s->script_scope);
          (void)sc_st;
        }
        const Status exec_st = ctrl.ExecLineScript(*script, script_out);
        dumps.Detach();
        const Status close_st = dumps.CloseAll();
        s->script_stdout_len = ctrl.PrintedStdoutLen();
        s->script_scope = ctrl.CurrentScope();
        if (ctrl.HasRun()) {
          s->last_result = ctrl.LastResult();
          s->has_run = true;
        }
        if (!exec_st.has_value()) {
          return std::unexpected(exec_st.error());
        }
        if (!close_st.has_value()) {
          return std::unexpected(close_st.error());
        }
      }
      s->journal.Record(s->kernel->CurrentTime(), "sim_script", s->id, "executed");
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_bool(d, r, "ok", true);
      yyjson_mut_obj_add_uint(d, r, "time", s->kernel->CurrentTime());
      const std::string out_s = script_out.str();
      yyjson_mut_obj_add_strncpy(d, r, "output", out_s.data(), out_s.size());
      return WriteMutDoc(d);
    }

    if (*tool_name == "design_hierarchy") {
      SVPP_ASSIGN_OR_RETURN(Session * s, McpToolDispatcher::LookupSession(*this, args));
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_val* scopes = yyjson_mut_arr(d);
      for (const ir::SimScope& sc : s->design.scopes) {
        if (!s->design.IsScopeDebugAllowed(sc.id)) {
          continue;
        }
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
      SVPP_ASSIGN_OR_RETURN(Session * s, McpToolDispatcher::LookupSession(*this, args));
      const auto path = GetOptStr(args, "path");
      if (!path.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
      }
      const auto sid = s->design.FindSignal(*path);
      if (!sid.has_value() || !s->design.IsSignalDebugAllowed(*sid)) {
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

    if (*tool_name == "signal_force" || *tool_name == "signal_release" ||
        *tool_name == "sim_force" || *tool_name == "sim_release" || *tool_name == "sim_deposit") {
      SVPP_ASSIGN_OR_RETURN(Session * s, McpToolDispatcher::LookupSession(*this, args));
      const auto path = GetOptStr(args, "path");
      if (!path.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
      }
      const auto sid = s->design.FindSignal(*path);
      if (!sid.has_value() || !s->design.IsSignalDebugAllowed(*sid)) {
        return std::unexpected(
            Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", *path)));
      }
      if (*tool_name == "signal_force" || *tool_name == "sim_force") {
        const auto lit = GetOptStr(args, "value");
        if (!lit.has_value()) {
          return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'value'"));
        }
        const ir::SimSignal& meta = s->design.signals[sid->Index()];
        SVPP_ASSIGN_OR_RETURN(const Logic4 val,
                              control::ParseSignalValue(*lit, meta.width, meta.is_signed));
        SVPP_RETURN_IF_ERROR(s->kernel->ForceSignal(*path, val));
        s->journal.Record(s->kernel->CurrentTime(), "force", *path, *lit);
      } else if (*tool_name == "sim_deposit") {
        const auto lit = GetOptStr(args, "value");
        if (!lit.has_value()) {
          return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'value'"));
        }
        const ir::SimSignal& meta = s->design.signals[sid->Index()];
        SVPP_ASSIGN_OR_RETURN(const Logic4 val,
                              control::ParseSignalValue(*lit, meta.width, meta.is_signed));
        SVPP_RETURN_IF_ERROR(s->kernel->DepositSignal(*path, val));
        s->journal.Record(s->kernel->CurrentTime(), "deposit", *path, *lit);
      } else {
        SVPP_RETURN_IF_ERROR(s->kernel->ReleaseSignal(*path));
        s->journal.Record(s->kernel->CurrentTime(), "release", *path, "");
      }
      return fmt::format(R"({{"ok":true,"path":"{}","forced":{}}})", svpp::base::EscapeJson(*path),
                         s->kernel->State().IsForced(*sid) ? "true" : "false");
    }

    return McpToolDispatcher::DispatchAnalysisOrUiTool(*this, *tool_name, args);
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
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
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

}  // namespace svpp::mcp
