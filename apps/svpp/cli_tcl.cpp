/// @file cli_tcl.cpp
/// @brief CLI option parsing and runtime integration for embedded Tcl batch/interactive
///        simulation control (`-input`, `-do`, `-ucli`, `-tcl`, `--tcl-flavor`) (`apps/svpp`).

#include <fmt/format.h>

#include <cctype>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/control/sim_controller.hpp"
#include "svpp/wavedb/fst.hpp"
#if defined(SVPP_HAS_TCL)
#include "svpp/tcl/tcl_engine.hpp"
#endif

namespace svpp::cli {

namespace {

[[nodiscard]] bool HasTclScriptExtension(std::string_view raw) noexcept {
  const size_t dot = raw.rfind('.');
  if (dot == std::string_view::npos) {
    return false;
  }
  const std::string ext = svpp::base::ToLowerAscii(raw.substr(dot));
  return ext == ".tcl" || ext == ".do" || ext == ".ucli";
}

#if defined(SVPP_HAS_TCL)
[[nodiscard]] bool LooksLikeTclScriptPath(std::string_view raw) noexcept {
  if (raw.empty()) {
    return false;
  }
  bool has_sep = false;
  for (const char ch : raw) {
    const auto uch = static_cast<unsigned char>(ch);
    if (std::isspace(uch) != 0 || ch == ';' || ch == '[' || ch == '{' || ch == '\0') {
      return false;
    }
    if (ch == '/' || ch == '\\') {
      has_sep = true;
    }
  }
  return has_sep || HasTclScriptExtension(raw);
}

struct ScopedFstClose {
  svpp::wavedb::FstWriter* writer = nullptr;
  bool armed = false;

  ScopedFstClose(svpp::wavedb::FstWriter* w, bool is_armed) : writer(w), armed(is_armed) {}

  ~ScopedFstClose() {
    if (armed && writer != nullptr) {
      auto st = writer->Close();
      if (!st.has_value()) {
        std::cerr << "svpp: warning: failed to close FST writer: " << st.error().message << "\n";
      }
    }
  }

  [[nodiscard]] svpp::Status CloseNow() {
    if (!armed || writer == nullptr) {
      return svpp::OkStatus();
    }
    armed = false;
    return writer->Close();
  }

  ScopedFstClose(const ScopedFstClose&) = delete;
  ScopedFstClose& operator=(const ScopedFstClose&) = delete;
};
#endif  // SVPP_HAS_TCL

}  // namespace

bool TryConsumeTclOption(int argc, char** argv, int& i, TclCliOptions& tcl_opts, std::string& err) {
  err.clear();
  const std::string_view arg(argv[i]);
  if (arg == "-ucli" || arg == "--ucli") {
    tcl_opts.ucli_mode = true;
    tcl_opts.any_tcl_flag = true;
    if (!tcl_opts.explicit_flavor) {
      tcl_opts.flavor = "ucli";
    }
    return true;
  }
  if (arg == "-tcl" || arg == "--tcl") {
    tcl_opts.interactive_tcl = true;
    tcl_opts.any_tcl_flag = true;
    return true;
  }
  if (arg == "-input" || arg == "--input") {
    tcl_opts.any_tcl_flag = true;
    if (i + 1 >= argc) {
      err = fmt::format("missing argument for option '{}'", arg);
      return true;
    }
    tcl_opts.actions.push_back(TclAction{.kind = TclAction::Kind::kInputFile, .value = argv[++i]});
    return true;
  }
  if (arg.starts_with("--input=") || arg.starts_with("-input=")) {
    tcl_opts.any_tcl_flag = true;
    const size_t eq = arg.find('=');
    const std::string_view val = arg.substr(eq + 1u);
    if (val.empty()) {
      err = fmt::format("missing argument for option '{}'", arg.substr(0, eq));
      return true;
    }
    tcl_opts.actions.push_back(
        TclAction{.kind = TclAction::Kind::kInputFile, .value = std::string(val)});
    return true;
  }
  if (arg == "-do" || arg == "--do") {
    tcl_opts.any_tcl_flag = true;
    if (i + 1 >= argc) {
      err = fmt::format("missing argument for option '{}'", arg);
      return true;
    }
    tcl_opts.actions.push_back(
        TclAction{.kind = TclAction::Kind::kDoCmdOrFile, .value = argv[++i]});
    return true;
  }
  if (arg.starts_with("--do=") || arg.starts_with("-do=")) {
    tcl_opts.any_tcl_flag = true;
    const size_t eq = arg.find('=');
    const std::string_view val = arg.substr(eq + 1u);
    if (val.empty()) {
      err = fmt::format("missing argument for option '{}'", arg.substr(0, eq));
      return true;
    }
    tcl_opts.actions.push_back(
        TclAction{.kind = TclAction::Kind::kDoCmdOrFile, .value = std::string(val)});
    return true;
  }
  if (arg == "--tcl-flavor") {
    tcl_opts.any_tcl_flag = true;
    if (i + 1 >= argc) {
      err = "missing argument for option '--tcl-flavor'";
      return true;
    }
    tcl_opts.flavor = argv[++i];
    tcl_opts.explicit_flavor = true;
    return true;
  }
  if (arg.starts_with("--tcl-flavor=")) {
    tcl_opts.any_tcl_flag = true;
    const std::string_view val = arg.substr(13u);
    if (val.empty()) {
      err = "missing argument for option '--tcl-flavor'";
      return true;
    }
    tcl_opts.flavor = std::string(val);
    tcl_opts.explicit_flavor = true;
    return true;
  }
  return false;
}

bool TryConsumeUcliInputShortFlag(int argc, char** argv, int& i, bool has_design_input,
                                  TclCliOptions& tcl_opts) {
  if (std::string_view(argv[i]) != "-i" || !tcl_opts.ucli_mode) {
    return false;
  }
  if (i + 1 < argc) {
    const std::string_view next(argv[i + 1]);
    if (!next.starts_with('-') && !next.starts_with('+') &&
        (has_design_input || i + 2 < argc || HasTclScriptExtension(next))) {
      tcl_opts.actions.push_back(
          TclAction{.kind = TclAction::Kind::kInputFile, .value = std::string(next)});
      ++i;
      return true;
    }
  }
  return false;
}

svpp::Status ValidateTclCliOptions(const TclCliOptions& tcl_opts) {
  if (!tcl_opts.any_tcl_flag) {
    return svpp::OkStatus();
  }
#if !defined(SVPP_HAS_TCL)
  return std::unexpected(svpp::Error::Make(
      svpp::ErrorCode::kUnsupportedConstruct,
      "embedded Tcl scripting requires a build with SVPP_ENABLE_TCL=ON (libtcl)"));
#else
  if (tcl_opts.explicit_flavor && tcl_opts.flavor.empty()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                             "missing argument for option '--tcl-flavor'"));
  }
  if (auto fl = svpp::tcl::ParseTclFlavor(tcl_opts.flavor); !fl.has_value()) {
    return std::unexpected(fl.error());
  }
  return svpp::OkStatus();
#endif
}

int RunTclControlSession(svpp::ir::SimDesign& design, CliSimSession& sess, const ParsedInputs& in,
                         const TclCliOptions& tcl_opts, const TclSessionContext& ctx) {
  const bool structured_json = ctx.json_mode || ctx.stats_json;
#if !defined(SVPP_HAS_TCL)
  (void)design;
  (void)sess;
  (void)tcl_opts;
  PrintCliError(
      svpp::Error::Make(svpp::ErrorCode::kUnsupportedConstruct,
                        "embedded Tcl scripting requires a build with SVPP_ENABLE_TCL=ON (libtcl)"),
      in.diag_opts, structured_json);
  return static_cast<int>(svpp::ExitCode::kUnsupported);
#else
  const bool has_fst = (ctx.fst_path != nullptr && ctx.fst_path->has_value());
  ScopedFstClose fst_guard{&sess.fst_writer, has_fst};
  bool emitted_error = false;
  auto emit_cli_error = [&](const svpp::Error& err) {
    emitted_error = true;
    PrintCliError(err, in.diag_opts, structured_json);
  };

  if (tcl_opts.explicit_flavor && tcl_opts.flavor.empty()) {
    const auto err = svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                       "missing argument for option '--tcl-flavor'");
    emit_cli_error(err);
    return static_cast<int>(err.CliExitCode());
  }
  auto flavor = svpp::tcl::ParseTclFlavor(tcl_opts.flavor);
  if (!flavor.has_value()) {
    emit_cli_error(flavor.error());
    return static_cast<int>(flavor.error().CliExitCode());
  }

  // Ensure CLI `--fst` recorder is attached before `WaveDumpManager::Attach` chains on top.
  if (has_fst && sess.fst_rec == nullptr) {
    sess.fst_rec = std::make_unique<svpp::wavedb::FstRecorder>(sess.fst_writer, design);
    sess.fst_rec->CaptureInitial(sess.kernel->State());
    sess.kernel->SetPhaseHook(sess.fst_rec.get());
  }

  svpp::control::WaveDumpManager dumps(design);
  if (ctx.vcd_path != nullptr && ctx.vcd_path->has_value()) {
    dumps.RegisterExternalPath(**ctx.vcd_path);
  }
  if (has_fst) {
    dumps.RegisterExternalPath(**ctx.fst_path);
  }
  dumps.Attach(*sess.kernel);

  svpp::control::SimController ctrl(design, *sess.kernel, dumps, nullptr);
  std::ostringstream json_discard_out;
  svpp::tcl::TclOptions eng_opts;
  eng_opts.flavor = *flavor;
  eng_opts.out = structured_json ? static_cast<std::ostream*>(&json_discard_out)
                                 : static_cast<std::ostream*>(&std::cout);
  eng_opts.err = &std::cerr;

  auto eng = svpp::tcl::TclEngine::Create(ctrl, eng_opts);
  if (!eng.has_value()) {
    dumps.Detach();
    emit_cli_error(eng.error());
    return static_cast<int>(eng.error().CliExitCode());
  }

  auto resolve_path = [&](std::string_view raw) -> std::filesystem::path {
    std::filesystem::path p(raw);
    if (in.cli_cwd.has_value() && p.is_relative()) {
      return *in.cli_cwd / p;
    }
    return p;
  };

  int exit_code = 0;
  for (const TclAction& action : tcl_opts.actions) {
    if ((*eng)->QuitRequested()) {
      break;
    }
    if (action.kind == TclAction::Kind::kInputFile) {
      const std::filesystem::path script_path = resolve_path(action.value);
      if (auto st = (*eng)->EvalFile(script_path); !st.has_value()) {
        emit_cli_error(st.error());
        exit_code = static_cast<int>(st.error().CliExitCode());
        break;
      }
      continue;
    }
    svpp::Result<std::string> res;
    if (LooksLikeTclScriptPath(action.value)) {
      const std::filesystem::path candidate = resolve_path(action.value);
      std::error_code ec;
      if (std::filesystem::is_directory(candidate, ec) && !ec) {
        const auto err = svpp::Error::Make(
            svpp::ErrorCode::kIo,
            fmt::format("Tcl -do target '{}' is a directory", candidate.string()));
        emit_cli_error(err);
        exit_code = static_cast<int>(err.CliExitCode());
        break;
      }
      ec.clear();
      if (!std::filesystem::is_regular_file(candidate, ec) || ec) {
        const auto err = svpp::Error::Make(
            svpp::ErrorCode::kIo, fmt::format("cannot open Tcl script '{}'", candidate.string()));
        emit_cli_error(err);
        exit_code = static_cast<int>(err.CliExitCode());
        break;
      }
      res = (*eng)->EvalFile(candidate);
    } else {
      res = (*eng)->EvalString(action.value);
    }
    if (!res.has_value()) {
      emit_cli_error(res.error());
      exit_code = static_cast<int>(res.error().CliExitCode());
      break;
    }
  }

  const bool enter_repl =
      tcl_opts.interactive_tcl || (tcl_opts.ucli_mode && tcl_opts.actions.empty());
  if (exit_code == 0 && enter_repl && !(*eng)->QuitRequested()) {
    std::ostream& repl_out = structured_json ? static_cast<std::ostream&>(json_discard_out)
                                             : static_cast<std::ostream&>(std::cout);
    exit_code = (*eng)->RunInteractiveLoop(std::cin, repl_out);
  } else if (exit_code == 0 && (*eng)->QuitRequested()) {
    exit_code = (*eng)->ExitCode();
  }

  // Destroy Tcl interpreter before detaching hooks and flushing waveform databases.
  eng->reset();
  dumps.Detach();
  sess.kernel->SetPhaseHook(nullptr);
  if (auto dst = dumps.CloseAll(); !dst.has_value() && exit_code == 0) {
    emit_cli_error(dst.error());
    exit_code = static_cast<int>(dst.error().CliExitCode());
  }
  if (auto fst_st = fst_guard.CloseNow(); !fst_st.has_value() && exit_code == 0) {
    emit_cli_error(fst_st.error());
    exit_code = static_cast<int>(fst_st.error().CliExitCode());
  }

  if (ctx.sig_guard != nullptr) {
    if (const int sig = ctx.sig_guard->ReceivedSignal(); sig != 0) {
      if (!structured_json) {
        fmt::print(stderr, "sv++: interrupted by signal {} at t={}; outputs flushed cleanly\n", sig,
                   sess.kernel->CurrentTime());
      }
      return 128 + sig;
    }
  }

  if (ctx.save_ckpt_path != nullptr && ctx.save_ckpt_path->has_value() && exit_code == 0) {
    if (auto cst = sess.kernel->SaveCheckpoint(**ctx.save_ckpt_path); !cst.has_value()) {
      emit_cli_error(cst.error());
      exit_code = static_cast<int>(cst.error().CliExitCode());
    }
  }

  if (ctrl.HasRun()) {
    const svpp::sim::RunResult& last_res = ctrl.LastResult();
    if (exit_code == 0 && ctx.cov_out_path != nullptr && ctx.cov_out_path->has_value()) {
      if (sess.cov_collector == nullptr) {
        fmt::print(
            stderr,
            "error: --cov-out requires FC4SC coverage support (disabled in --sim-only mode)\n");
        return static_cast<int>(svpp::ExitCode::kUnsupported);
      }
      if (auto st = sess.cov_collector->SaveUcis((*ctx.cov_out_path)->string()); !st.has_value()) {
        emit_cli_error(st.error());
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    if (exit_code == 0 && ctx.cov_uvm_opts != nullptr) {
      if (auto cst =
              EmitCodeCovAndUcisOutputs(*ctx.cov_uvm_opts, sess.code_cov.get(),
                                        sess.cov_collector.get(), *sess.kernel, structured_json);
          !cst.has_value()) {
        emit_cli_error(cst.error());
        return static_cast<int>(cst.error().CliExitCode());
      }
    }

    const RunOutcome outcome = ClassifyRun(design, last_res);
    if (!emitted_error && ctx.junit_path != nullptr && ctx.junit_path->has_value()) {
      const std::string tname =
          in.files.empty() ? std::string("svpp") : in.files.front().stem().string();
      const std::vector<JunitTestCase> cases = {JunitTestCase{
          .classname = "svpp",
          .name = tname,
          .verdict = outcome.verdict,
          .wall_us = last_res.wall_us,
          .failure_message = outcome.detail,
          .stdout_text = last_res.stdout_text,
      }};
      if (auto jst = WriteJunitReport(**ctx.junit_path, "svpp", cases); !jst.has_value()) {
        emit_cli_error(jst.error());
        return static_cast<int>(jst.error().CliExitCode());
      }
    }
    if (!emitted_error) {
      if (ctx.stats_json) {
        fmt::print("{}\n", FormatStatsJson(design, last_res, ctx.backend_name, outcome));
      } else if (ctx.json_mode) {
        fmt::print("{}\n", FormatRunJson(last_res, ctx.backend_name, outcome, nullptr));
      }
    }
    if (exit_code == 0 && outcome.verdict == RunVerdict::kFail) {
      if (!structured_json && !outcome.detail.empty()) {
        fmt::print(stderr, "sv++: fail: {}\n", outcome.detail);
      }
      exit_code = static_cast<int>(svpp::ExitCode::kRuntime);
    }
  }

  return exit_code;
#endif
}

}  // namespace svpp::cli
