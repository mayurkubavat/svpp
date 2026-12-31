/// @file dev_mcp_rungs_0_1_2.cpp
/// @brief Rung 0 (triage/lifecycle), Rung 1 (frontend), and Rung 2 (IR/.ircache) tools for
///        `libs/svpp_dev_mcp`.

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "dev_mcp_internal.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::dev_mcp {

namespace {

std::string FormatConstValue(const sv::sema::ConstValue& cv) {
  return std::visit(
      [](const auto& v) -> std::string {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, sv::Logic4>) {
          return v.FormatCompactSv();
        } else if constexpr (std::is_same_v<T, std::string>) {
          return v;
        } else if constexpr (std::is_same_v<T, double>) {
          return fmt::format("{:.6g}", v);
        } else {
          return "$";
        }
      },
      cv);
}

std::string PortDirName(sv::syntax::PortDir dir) {
  switch (dir) {
    case sv::syntax::PortDir::kInput:
      return "input";
    case sv::syntax::PortDir::kOutput:
      return "output";
    case sv::syntax::PortDir::kInout:
      return "inout";
    case sv::syntax::PortDir::kRef:
      return "ref";
    case sv::syntax::PortDir::kNone:
      return "none";
  }
  return "none";
}

Result<std::string> HandleOpen(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  const auto src = GetOptStr(args, "source");
  const auto files_str = GetStrArray(args, "files");
  if (!src.has_value() && files_str.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "svdev_open requires 'source' or 'files'"));
  }

  const auto req_sid = GetOptStr(args, "session_id");
  const bool replacing_existing =
      req_sid.has_value() && !req_sid->empty() && state.sessions.contains(*req_sid);
  if (!replacing_existing && state.sessions.size() >= kMaxSessions) {
    return std::unexpected(Error::Make(
        ErrorCode::kResourceLimit,
        fmt::format("maximum active session limit reached ({}/{})", state.sessions.size(),
                    kMaxSessions)));
  }

  auto sess = std::make_unique<DevSession>();
  sess->virtual_path = GetOptStr(args, "virtual_path").value_or("dev_inline.sv");
  sess->top = GetOptStr(args, "top");
  sess->defines = GetStrMap(args, "defines");
  for (const std::string& inc : GetStrArray(args, "includes")) {
    sess->includes.emplace_back(inc);
  }

  if (src.has_value()) {
    sess->is_inline = true;
    sess->inline_source = *src;
    sess->inline_hash = base::Fnv1a64(sess->inline_source);
  } else {
    sess->is_inline = false;
    for (const std::string& f : files_str) {
      std::filesystem::path p(f);
      SVPP_ASSIGN_OR_RETURN(SourceFileStamp st, ComputeFileStamp(p));
      sess->files.push_back(std::move(p));
      sess->file_stamps.push_back(std::move(st));
    }
  }
  if (req_sid.has_value() && !req_sid->empty()) {
    sess->id = *req_sid;
  } else {
    do {
      sess->id = fmt::format("dev-{}", state.next_session_seq++);
    } while (state.sessions.contains(sess->id));
  }

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", true);
  yyjson_mut_obj_add_strncpy(doc, root, "session_id", sess->id.data(), sess->id.size());
  yyjson_mut_obj_add_bool(doc, root, "is_inline", sess->is_inline);
  yyjson_mut_obj_add_uint(doc, root, "file_count",
                          sess->is_inline ? 1u : sess->file_stamps.size());
  yyjson_mut_val* files_arr = yyjson_mut_arr(doc);
  if (sess->is_inline) {
    yyjson_mut_val* fo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, fo, "path", sess->virtual_path.data(),
                               sess->virtual_path.size());
    yyjson_mut_obj_add_uint(doc, fo, "bytes", sess->inline_source.size());
    const std::string h = fmt::format("{:016x}", sess->inline_hash);
    yyjson_mut_obj_add_strncpy(doc, fo, "fnv1a_hash", h.data(), h.size());
    yyjson_mut_arr_append(files_arr, fo);
  } else {
    for (const SourceFileStamp& st : sess->file_stamps) {
      yyjson_mut_val* fo = yyjson_mut_obj(doc);
      const std::string ps = st.path.string();
      yyjson_mut_obj_add_strncpy(doc, fo, "path", ps.data(), ps.size());
      yyjson_mut_obj_add_uint(doc, fo, "bytes", st.byte_size);
      yyjson_mut_obj_add_sint(doc, fo, "mtime_ns", st.mtime_ns);
      const std::string h = fmt::format("{:016x}", st.fnv1a_hash);
      yyjson_mut_obj_add_strncpy(doc, fo, "fnv1a_hash", h.data(), h.size());
      yyjson_mut_arr_append(files_arr, fo);
    }
  }
  yyjson_mut_obj_add_val(doc, root, "files", files_arr);

  const std::string sid = sess->id;
  state.active_session_id = sid;
  state.sessions.insert_or_assign(sid, std::move(sess));
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

Result<std::string> HandleCompileCheck(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  SVPP_ASSIGN_OR_RETURN(const bool reloaded, sess->RefreshIfStale());
  const size_t top_k = static_cast<size_t>(GetOptU64(args, "top_k").value_or(10u));

  const auto t0 = std::chrono::steady_clock::now();
  sv::syntax::SourceManager sm;
  std::vector<uint32_t> file_ids;
  SVPP_RETURN_IF_ERROR(sess->LoadIntoSourceManager(sm, file_ids));

  DiagnosticBag diags;
  std::string stage_reached = "preprocess";
  bool ok = false;
  std::optional<ir::SimDesign> lowered;

  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines = sess->defines;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sm, pp_opts);
  auto pp_res = pp.PreprocessFiles(file_ids);

  if (pp_res.has_value() && !diags.HasErrors()) {
    stage_reached = "parse";
    sv::syntax::FeatureFlags flags;
    flags.enable_crv = true;
    flags.enable_coverage = true;
    auto parse_res = sv::syntax::ParseTokens(*pp_res, flags, &sm, &diags);
    if (parse_res.has_value() && !diags.HasErrors()) {
      stage_reached = "elaborate";
      sv::sema::ElaborateOptions elab_opts;
      if (sess->top.has_value() && !sess->top->empty()) {
        elab_opts.top_module = *sess->top;
        elab_opts.top_modules.push_back(*sess->top);
      }
      elab_opts.sources = &sm;
      elab_opts.diagnostics = &diags;
      auto elab_res = sv::sema::Elaborate(*parse_res, elab_opts);
      if (elab_res.has_value() && !diags.HasErrors()) {
        stage_reached = "lower";
        auto low_res = frontend::LowerToIr(sm, *elab_res, &diags);
        if (low_res.has_value() && !diags.HasErrors()) {
          ok = true;
          lowered = std::move(*low_res);
        } else if (!low_res.has_value() && !diags.HasErrors()) {
          diags.Emit(Diagnostic{
              .severity = DiagnosticSeverity::kError,
              .code = ErrorCodeToDiagnosticCode(low_res.error().code),
              .message = low_res.error().message,
          });
        }
      } else if (!elab_res.has_value() && !diags.HasErrors()) {
        diags.Emit(Diagnostic{
            .severity = DiagnosticSeverity::kError,
            .code = ErrorCodeToDiagnosticCode(elab_res.error().code),
            .message = elab_res.error().message,
        });
      }
    } else if (!parse_res.has_value() && !diags.HasErrors()) {
      diags.Emit(Diagnostic{
          .severity = DiagnosticSeverity::kError,
          .code = ErrorCodeToDiagnosticCode(parse_res.error().code),
          .message = parse_res.error().message,
      });
    }
  } else if (!pp_res.has_value() && !diags.HasErrors()) {
    diags.Emit(Diagnostic{
        .severity = DiagnosticSeverity::kError,
        .code = ErrorCodeToDiagnosticCode(pp_res.error().code),
        .message = pp_res.error().message,
    });
  }

  const auto t1 = std::chrono::steady_clock::now();
  const double wall_ms =
      static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()) /
      1000.0;

  if (ok && lowered.has_value()) {
    sess->kernel.reset();
    sess->snapshots.clear();
    sess->has_run = false;
    sess->design = std::move(*lowered);
    sess->compiled_valid = true;
  }

  const auto clusters = ClusterDiagnostics(diags, &sm, top_k);
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", ok);
  yyjson_mut_obj_add_strncpy(doc, root, "stage_reached", stage_reached.data(),
                             stage_reached.size());
  yyjson_mut_obj_add_bool(doc, root, "reloaded", reloaded);
  yyjson_mut_obj_add_uint(doc, root, "reload_count", sess->reload_count);
  yyjson_mut_obj_add_real(doc, root, "wall_ms", wall_ms);
  yyjson_mut_obj_add_uint(doc, root, "error_count", diags.ErrorCount());
  yyjson_mut_obj_add_uint(doc, root, "warning_count", diags.WarningCount());
  AppendDiagClusters(doc, root, "clusters", clusters);
  if (ok && sess->design.has_value()) {
    yyjson_mut_val* ir_sum = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, ir_sum, "scopes", sess->design->scopes.size());
    yyjson_mut_obj_add_uint(doc, ir_sum, "signals", sess->design->signals.size());
    yyjson_mut_obj_add_uint(doc, ir_sum, "arrays", sess->design->arrays.size());
    yyjson_mut_obj_add_uint(doc, ir_sum, "processes", sess->design->processes.size());
    yyjson_mut_obj_add_uint(doc, ir_sum, "classes", sess->design->classes.size());
    yyjson_mut_obj_add_uint(doc, ir_sum, "assertions", sess->design->assertions.size());
    yyjson_mut_obj_add_val(doc, root, "ir_summary", ir_sum);
  }
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

Result<std::string> HandleRunTriage(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  bool reloaded = false;
  SVPP_RETURN_IF_ERROR(sess->EnsureCompiled(reloaded));

  sim::RunOptions opts;
  SVPP_ASSIGN_OR_RETURN(opts.threads, ResolveThreads(args, state.options.default_threads));
  if (const auto be = GetOptStr(args, "backend"); be.has_value() && *be == "parallel") {
    opts.backend = sim::BackendKind::kCpuParallel;
  }
  if (const auto mt = GetOptU64(args, "max_time"); mt.has_value()) {
    opts.max_time = *mt;
  }
  if (const auto ir_s = GetOptStr(args, "initreg"); ir_s.has_value()) {
    const auto parsed = sim::ParseInitRegMode(*ir_s);
    if (!parsed.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid initreg '{}'", *ir_s)));
    }
    opts.initreg.mode = *parsed;
    opts.initreg.mode_explicit = true;
  }
  if (const auto ir_seed = GetOptU64(args, "initreg_seed"); ir_seed.has_value()) {
    opts.initreg.seed = *ir_seed;
    opts.initreg.seed_explicit = true;
  }
  opts.profile.enabled = true;
  opts.profile.phase_profile = true;

  sim::Kernel kernel(*sess->design, opts);
  const auto res = kernel.Run();
  const sim::ProfileReport prof = kernel.CaptureProfileReport();

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "reloaded", reloaded);
  yyjson_mut_obj_add_uint(doc, root, "reload_count", sess->reload_count);

  const size_t max_excerpt = std::min<size_t>(budget_bytes / 3u, 4096u);
  if (!res.has_value()) {
    const std::string err_msg = res.error().Format();
    const std::string_view excerpt = Utf8SafeSuffix(kernel.StdoutText(), max_excerpt);
    yyjson_mut_obj_add_bool(doc, root, "ok", false);
    yyjson_mut_obj_add_uint(doc, root, "sim_time", kernel.CurrentTime());
    yyjson_mut_obj_add_uint(doc, root, "delta_count", kernel.TotalDeltas());
    yyjson_mut_obj_add_uint(doc, root, "fatal_count", 0u);
    yyjson_mut_obj_add_uint(doc, root, "error_count", 1u);
    yyjson_mut_obj_add_uint(doc, root, "assertions_passed", 0u);
    yyjson_mut_obj_add_uint(doc, root, "assertions_failed", 0u);
    yyjson_mut_obj_add_strncpy(doc, root, "stdout_excerpt", excerpt.data(), excerpt.size());
    yyjson_mut_obj_add_strncpy(doc, root, "error_message", err_msg.data(), err_msg.size());
  } else {
    const bool ok =
        res->fatal_count == 0u && res->error_count == 0u && res->assertions_failed == 0u;
    std::string err_msg;
    if (res->fatal_count > 0u) {
      const size_t stack_pos = res->stdout_text.find("SV call stack:");
      if (stack_pos != std::string::npos) {
        size_t start = (stack_pos > 256u) ? (stack_pos - 256u) : 0u;
        while (start < res->stdout_text.size() &&
               (static_cast<unsigned char>(res->stdout_text[start]) & 0xC0u) == 0x80u) {
          ++start;
        }
        err_msg = std::string(
            Utf8SafePrefix(std::string_view(res->stdout_text).substr(start), 2048u));
      } else {
        err_msg = std::string(Utf8SafeSuffix(res->stdout_text, 1024u));
      }
    } else if (res->assertions_failed > 0u) {
      for (const auto& ev : res->assertion_events) {
        if (ev.outcome == sim::AssertionOutcome::kFail) {
          err_msg = fmt::format("assertion '{}' failed at t={}: {}", ev.label, ev.time, ev.message);
          break;
        }
      }
      if (err_msg.empty()) {
        err_msg = fmt::format("{} assertion failure(s)", res->assertions_failed);
      }
    } else if (res->error_count > 0u) {
      err_msg = fmt::format("{} $error message(s)", res->error_count);
    }

    const std::string_view excerpt = Utf8SafeSuffix(res->stdout_text, max_excerpt);
    yyjson_mut_obj_add_bool(doc, root, "ok", ok);
    yyjson_mut_obj_add_uint(doc, root, "sim_time", res->end_time);
    yyjson_mut_obj_add_uint(doc, root, "delta_count", res->delta_count);
    yyjson_mut_obj_add_real(doc, root, "wall_ms", static_cast<double>(res->wall_us) / 1000.0);
    yyjson_mut_obj_add_uint(doc, root, "fatal_count", res->fatal_count);
    yyjson_mut_obj_add_uint(doc, root, "error_count", res->error_count);
    yyjson_mut_obj_add_uint(doc, root, "assertions_passed", res->assertions_passed);
    yyjson_mut_obj_add_uint(doc, root, "assertions_failed", res->assertions_failed);
    yyjson_mut_obj_add_strncpy(doc, root, "stdout_excerpt", excerpt.data(), excerpt.size());
    yyjson_mut_obj_add_strncpy(doc, root, "error_message", err_msg.data(), err_msg.size());
  }

  std::vector<std::pair<std::string_view, uint64_t>> phases = {
      {"active_eval_ns", prof.phase_stats.active_eval_ns},
      {"nba_commit_ns", prof.phase_stats.nba_commit_ns},
      {"signal_fanout_ns", prof.phase_stats.signal_fanout_ns},
      {"preponed_sync_ns", prof.phase_stats.preponed_sync_ns},
      {"sva_eval_ns", prof.phase_stats.sva_eval_ns},
      {"hvl_gc_ns", prof.phase_stats.hvl_gc_ns},
      {"wave_dump_ns", prof.phase_stats.wave_dump_ns},
  };
  std::sort(phases.begin(), phases.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
  yyjson_mut_val* p_arr = yyjson_mut_arr(doc);
  for (size_t i = 0; i < std::min<size_t>(phases.size(), 5u); ++i) {
    yyjson_mut_val* po = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, po, "phase", phases[i].first.data(), phases[i].first.size());
    yyjson_mut_obj_add_uint(doc, po, "ns", phases[i].second);
    yyjson_mut_arr_append(p_arr, po);
  }
  yyjson_mut_obj_add_val(doc, root, "top_phases", p_arr);
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

Result<std::string> HandlePpExpand(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  SVPP_RETURN_IF_ERROR(sess->RefreshIfStale());

  sv::syntax::SourceManager sm;
  std::vector<uint32_t> file_ids;
  SVPP_RETURN_IF_ERROR(sess->LoadIntoSourceManager(sm, file_ids));

  DiagnosticBag diags;
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines = sess->defines;
  pp_opts.record_metadata = true;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sm, pp_opts);
  SVPP_ASSIGN_OR_RETURN(auto pp_out, pp.PreprocessFiles(file_ids));

  const size_t cursor = static_cast<size_t>(GetOptU64(args, "cursor").value_or(0u));
  const size_t limit = static_cast<size_t>(GetOptU64(args, "limit").value_or(200u));
  const size_t tok_total =
      (!pp_out.tokens.empty() && pp_out.tokens.back().IsEof()) ? (pp_out.tokens.size() - 1u)
                                                               : pp_out.tokens.size();
  const size_t start = std::min(cursor, tok_total);
  const size_t max_toks = std::min(limit, tok_total - start);
  const size_t text_budget = (budget_bytes > 512u) ? (budget_bytes / 2u) : 128u;

  std::string expanded;
  size_t taken = 0;
  for (size_t i = 0; i < max_toks; ++i) {
    const sv::syntax::Token& tok = pp_out.tokens[start + i];
    const std::string piece = tok.text;
    if (taken > 0u && expanded.size() + piece.size() + 2u > text_budget) {
      break;
    }
    if (taken > 0u) {
      expanded.push_back(tok.at_line_start ? '\n' : ' ');
    }
    expanded += piece;
    ++taken;
  }
  const size_t next_idx = start + taken;
  const bool truncated = next_idx < tok_total;

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", !diags.HasErrors());
  yyjson_mut_obj_add_uint(doc, root, "total_tokens", tok_total);
  yyjson_mut_obj_add_uint(doc, root, "cursor", start);
  yyjson_mut_obj_add_uint(doc, root, "returned_tokens", taken);
  yyjson_mut_obj_add_bool(doc, root, "truncated", truncated);
  if (truncated) {
    yyjson_mut_obj_add_uint(doc, root, "next_cursor", next_idx);
  } else {
    yyjson_mut_obj_add_null(doc, root, "next_cursor");
  }
  yyjson_mut_obj_add_strncpy(doc, root, "expanded_text", expanded.data(), expanded.size());
  yyjson_mut_obj_add_uint(doc, root, "macro_count", pp_out.macro_defs.size());
  yyjson_mut_obj_add_strncpy(doc, root, "default_nettype", pp_out.default_nettype.data(),
                             pp_out.default_nettype.size());
  yyjson_mut_obj_add_uint(doc, root, "inactive_range_count", pp_out.inactive_ranges.size());
  yyjson_mut_obj_add_uint(doc, root, "macro_ref_count", pp_out.macro_refs.size());
  yyjson_mut_obj_add_uint(doc, root, "line_directive_count", pp_out.line_directives.size());

  yyjson_mut_val* m_arr = yyjson_mut_arr(doc);
  for (size_t i = 0; i < std::min<size_t>(pp_out.macro_defs.size(), 32u); ++i) {
    const auto& md = pp_out.macro_defs[i];
    yyjson_mut_val* mo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, mo, "name", md.name.data(), md.name.size());
    yyjson_mut_obj_add_bool(doc, mo, "function_like", md.function_like);
    yyjson_mut_obj_add_uint(doc, mo, "param_count", md.params.size());
    yyjson_mut_arr_append(m_arr, mo);
  }
  yyjson_mut_obj_add_val(doc, root, "macros", m_arr);
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

void CollectModuleItemsAst(const std::vector<sv::syntax::ModuleItem>& items,
                           std::string_view owner_name, std::string_view kind_filter,
                           std::string_view name_glob, std::vector<std::string>& out) {
  auto emit_item = [&](std::string_view kind, std::string_view name, uint32_t line) {
    if (kind_filter != "all" && kind_filter != kind) {
      return;
    }
    if (!MatchGlob(name_glob, name)) {
      return;
    }
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* o = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, o);
    yyjson_mut_obj_add_strncpy(d, o, "kind", kind.data(), kind.size());
    yyjson_mut_obj_add_strncpy(d, o, "name", name.data(), name.size());
    yyjson_mut_obj_add_strncpy(d, o, "owner", owner_name.data(), owner_name.size());
    yyjson_mut_obj_add_uint(d, o, "line", line);
    out.push_back(WriteMutDoc(d));
  };

  for (const auto& mi : items) {
    if (const auto* cls = std::get_if<sv::syntax::ClassDecl>(&mi.node)) {
      emit_item("class", cls->name, cls->loc.line);
      for (const auto& m : cls->methods) {
        emit_item(m.is_task ? "task" : "function", fmt::format("{}::{}", cls->name, m.name),
                  m.loc.line);
      }
    } else if (const auto* sub = std::get_if<sv::syntax::SubprogramDecl>(&mi.node)) {
      emit_item(sub->is_task ? "task" : "function", sub->name, sub->loc.line);
    } else if (const auto* ca = std::get_if<sv::syntax::ConcurrentAssertDecl>(&mi.node)) {
      const std::string lbl = ca->label.empty() ? "<unnamed_assert>" : ca->label.Str();
      emit_item("assertion", lbl, ca->loc.line);
    } else if (const auto* bd = std::get_if<sv::syntax::BindDecl>(&mi.node)) {
      emit_item("bind", fmt::format("{}->{}", bd->target_scope, bd->inst.module_type),
                bd->loc.line);
    }
  }
}

Result<std::string> HandleAstQuery(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  SVPP_RETURN_IF_ERROR(sess->RefreshIfStale());

  sv::syntax::SourceManager sm;
  std::vector<uint32_t> file_ids;
  SVPP_RETURN_IF_ERROR(sess->LoadIntoSourceManager(sm, file_ids));

  DiagnosticBag diags;
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines = sess->defines;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sm, pp_opts);
  SVPP_ASSIGN_OR_RETURN(auto pp_out, pp.PreprocessFiles(file_ids));

  sv::syntax::FeatureFlags flags;
  flags.enable_crv = true;
  flags.enable_coverage = true;
  auto parsed = sv::syntax::ParseTokensRecovering(pp_out, flags, &sm, diags);
  const auto& unit = parsed.unit;

  const std::string kind_filter = GetOptStr(args, "kind").value_or("all");
  const std::string name_glob = GetOptStr(args, "name_glob").value_or("*");
  const size_t cursor = static_cast<size_t>(GetOptU64(args, "cursor").value_or(0u));
  const size_t limit = static_cast<size_t>(GetOptU64(args, "limit").value_or(100u));

  std::vector<std::string> entries;
  auto push_top = [&](std::string_view kind, std::string_view name, uint32_t line,
                      size_t item_count) {
    if (kind_filter != "all" && kind_filter != kind) {
      return;
    }
    if (!MatchGlob(name_glob, name)) {
      return;
    }
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* o = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, o);
    yyjson_mut_obj_add_strncpy(d, o, "kind", kind.data(), kind.size());
    yyjson_mut_obj_add_strncpy(d, o, "name", name.data(), name.size());
    yyjson_mut_obj_add_uint(d, o, "line", line);
    yyjson_mut_obj_add_uint(d, o, "item_count", item_count);
    entries.push_back(WriteMutDoc(d));
  };

  for (const auto& pkg : unit.packages) {
    push_top("package", pkg.name, pkg.loc.line, pkg.items.size());
    CollectModuleItemsAst(pkg.items, pkg.name, kind_filter, name_glob, entries);
  }
  for (const auto& mod : unit.modules) {
    push_top("module", mod.name, mod.loc.line, mod.items.size());
    CollectModuleItemsAst(mod.items, mod.name, kind_filter, name_glob, entries);
  }
  CollectModuleItemsAst(unit.unit_items, "$unit", kind_filter, name_glob, entries);

  return BuildBoundedListJson("items", entries, cursor, limit, budget_bytes,
                              [&](yyjson_mut_doc* doc, yyjson_mut_val* root) {
                                yyjson_mut_obj_add_bool(doc, root, "had_parse_errors",
                                                        parsed.had_errors);
                                yyjson_mut_obj_add_uint(doc, root, "module_count",
                                                        unit.modules.size());
                                yyjson_mut_obj_add_uint(doc, root, "package_count",
                                                        unit.packages.size());
                              });
}

void CollectElabInstances(const sv::sema::ElaboratedInstance& inst, std::string_view scope_glob,
                          std::vector<std::string>& inst_entries,
                          std::vector<std::string>& active_binds) {
  for (const auto& ab : inst.ActiveBinds()) {
    active_binds.push_back(fmt::format("{} -> {}", ab.resolved_target,
                                       ab.decl != nullptr ? ab.decl->inst.module_type : "?"));
  }
  if (MatchGlob(scope_glob, inst.full_path)) {
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* o = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, o);
    yyjson_mut_obj_add_strncpy(d, o, "full_path", inst.full_path.data(), inst.full_path.size());
    yyjson_mut_obj_add_strncpy(d, o, "module_name", inst.module_name.data(),
                               inst.module_name.size());
    yyjson_mut_obj_add_bool(d, o, "is_interface", inst.is_interface);
    yyjson_mut_obj_add_bool(d, o, "is_bind", inst.is_bind);
    yyjson_mut_val* params = yyjson_mut_obj(d);
    for (const auto& [k, v] : inst.Params()) {
      const std::string vs = FormatConstValue(v);
      yyjson_mut_obj_add(params, yyjson_mut_strncpy(d, k.data(), k.size()),
                         yyjson_mut_strncpy(d, vs.data(), vs.size()));
    }
    yyjson_mut_obj_add_val(d, o, "params", params);
    yyjson_mut_val* ports = yyjson_mut_arr(d);
    for (const auto& p : inst.Ports()) {
      yyjson_mut_val* po = yyjson_mut_obj(d);
      yyjson_mut_obj_add_strncpy(d, po, "name", p.name.data(), p.name.size());
      const std::string dn = PortDirName(p.port_dir);
      yyjson_mut_obj_add_strncpy(d, po, "dir", dn.data(), dn.size());
      yyjson_mut_obj_add_uint(d, po, "width", p.type.width);
      yyjson_mut_arr_append(ports, po);
    }
    yyjson_mut_obj_add_val(d, o, "ports", ports);
    yyjson_mut_val* sigs = yyjson_mut_arr(d);
    for (const auto& s : inst.Signals()) {
      yyjson_mut_val* so = yyjson_mut_obj(d);
      yyjson_mut_obj_add_strncpy(d, so, "name", s.name.data(), s.name.size());
      yyjson_mut_obj_add_uint(d, so, "width", s.type.width);
      yyjson_mut_arr_append(sigs, so);
    }
    yyjson_mut_obj_add_val(d, o, "signals", sigs);
    yyjson_mut_val* tdefs = yyjson_mut_arr(d);
    for (const auto& [tn, _] : inst.Typedefs()) {
      yyjson_mut_arr_add_strncpy(d, tdefs, tn.data(), tn.size());
    }
    yyjson_mut_obj_add_val(d, o, "typedefs", tdefs);
    inst_entries.push_back(WriteMutDoc(d));
  }
  for (const auto& ch : inst.children) {
    CollectElabInstances(ch, scope_glob, inst_entries, active_binds);
  }
}

Result<std::string> HandleElabInspect(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  SVPP_RETURN_IF_ERROR(sess->RefreshIfStale());

  sv::syntax::SourceManager sm;
  std::vector<uint32_t> file_ids;
  SVPP_RETURN_IF_ERROR(sess->LoadIntoSourceManager(sm, file_ids));

  DiagnosticBag diags;
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines = sess->defines;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sm, pp_opts);
  SVPP_ASSIGN_OR_RETURN(auto pp_out, pp.PreprocessFiles(file_ids));

  sv::syntax::FeatureFlags flags;
  flags.enable_crv = true;
  flags.enable_coverage = true;
  SVPP_ASSIGN_OR_RETURN(auto unit, sv::syntax::ParseTokens(pp_out, flags, &sm, &diags));

  sv::sema::ElaborateOptions elab_opts;
  if (sess->top.has_value() && !sess->top->empty()) {
    elab_opts.top_module = *sess->top;
    elab_opts.top_modules.push_back(*sess->top);
  }
  elab_opts.sources = &sm;
  elab_opts.diagnostics = &diags;
  SVPP_ASSIGN_OR_RETURN(auto elab, sv::sema::Elaborate(unit, elab_opts));

  const std::string scope_glob = GetOptStr(args, "scope_glob").value_or("*");
  const size_t cursor = static_cast<size_t>(GetOptU64(args, "cursor").value_or(0u));
  const size_t limit = static_cast<size_t>(GetOptU64(args, "limit").value_or(50u));

  std::vector<std::string> inst_entries;
  std::vector<std::string> active_binds;
  for (const auto& root_inst : elab.roots) {
    CollectElabInstances(root_inst, scope_glob, inst_entries, active_binds);
  }

  return BuildBoundedListJson(
      "instances", inst_entries, cursor, limit, budget_bytes,
      [&](yyjson_mut_doc* doc, yyjson_mut_val* root) {
        yyjson_mut_obj_add_uint(doc, root, "root_count", elab.roots.size());
        yyjson_mut_obj_add_uint(doc, root, "total_instances", elab.TotalInstances());
        yyjson_mut_obj_add_uint(doc, root, "total_signals", elab.TotalSignals());
        yyjson_mut_val* cs_arr = yyjson_mut_arr(doc);
        for (const auto& [mangled, spec] : elab.class_specializations) {
          yyjson_mut_val* co = yyjson_mut_obj(doc);
          yyjson_mut_obj_add_strncpy(doc, co, "mangled_name", mangled.data(), mangled.size());
          yyjson_mut_obj_add_strncpy(doc, co, "base_class", spec.base_class_name.data(),
                                     spec.base_class_name.size());
          yyjson_mut_arr_append(cs_arr, co);
        }
        yyjson_mut_obj_add_val(doc, root, "class_specializations", cs_arr);
        yyjson_mut_val* ab_arr = yyjson_mut_arr(doc);
        for (const std::string& b : active_binds) {
          yyjson_mut_arr_add_strncpy(doc, ab_arr, b.data(), b.size());
        }
        yyjson_mut_obj_add_val(doc, root, "active_binds", ab_arr);
      });
}

}  // namespace

Result<std::string> DispatchRung012(DevMcpState& state, std::string_view tool, yyjson_val* args,
                                    size_t budget_bytes) {
  if (tool == "svdev_open") {
    return HandleOpen(state, args, budget_bytes);
  }
  if (tool == "svdev_discover_tools") {
    const std::string rung = GetOptStr(args, "rung").value_or("all");
    return BuildToolCatalogJson(rung, budget_bytes);
  }
  if (tool == "svdev_compile_check") {
    return HandleCompileCheck(state, args, budget_bytes);
  }
  if (tool == "svdev_run_triage") {
    return HandleRunTriage(state, args, budget_bytes);
  }
  if (tool == "svdev_pp_expand") {
    return HandlePpExpand(state, args, budget_bytes);
  }
  if (tool == "svdev_ast_query") {
    return HandleAstQuery(state, args, budget_bytes);
  }
  if (tool == "svdev_elab_inspect") {
    return HandleElabInspect(state, args, budget_bytes);
  }
  if (tool == "svdev_ir_inspect" || tool == "svdev_ir_memory" ||
      tool == "svdev_ircache_inspect") {
    return DispatchRung2(state, tool, args, budget_bytes);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unhandled tool '{}'", tool)));
}

}  // namespace svpp::dev_mcp
