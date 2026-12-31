/// @file cli_args.cpp
/// @brief Common CLI option parsing, filelist ingestion, UPF engine construction, and
///        compile-and-record helpers (`apps/svpp`).
///
/// Architectural invariants:
///   - All filesystem queries pass `std::error_code` to remain `-fno-exceptions`-safe.
///   - Every value-requiring option reports a clean `kInvalidOption` error when trailing.
///   - All numeric CLI options validate full-token decimal parsing and range bounds.

#include <fmt/format.h>

#include <limits>
#include <string>
#include <string_view>

#include "cli_compat.hpp"
#include "cli_internal.hpp"
#include "cli_log.hpp"
#include "sv/query/filelist.hpp"
#include "svpp/dpi/dpi.hpp"
#ifdef SVPP_HAS_LP
#include "svpp/lp/lp_engine.hpp"
#endif

namespace svpp::cli {

namespace {

bool MatchBudgetFlag(int argc, char** argv, int& i, std::string_view f1, std::string_view f2,
                     std::string_view& val_out, svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  for (const std::string_view flag : {f1, f2}) {
    if (arg == flag) {
      if (i + 1 >= argc) {
        err_out = std::unexpected(
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("missing argument for option '{}'", flag)));
        return true;
      }
      val_out = argv[++i];
      return true;
    }
    if (arg.size() > flag.size() && arg.starts_with(flag) && arg[flag.size()] == '=') {
      val_out = arg.substr(flag.size() + 1u);
      return true;
    }
  }
  return false;
}

void SplitPlusList(std::string_view rest, auto&& fn) {
  size_t pos = 0;
  while (pos <= rest.size()) {
    const size_t plus = rest.find('+', pos);
    const std::string_view part =
        (plus == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, plus - pos);
    if (!part.empty()) {
      fn(part);
    }
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1u;
  }
}

}  // namespace

svpp::Result<std::unique_ptr<svpp::sim::PowerIntentEngine>> MakePowerEngineIfConfigured(
    const ParsedInputs& in) {
  if (!in.upf_path.has_value()) {
    return std::unique_ptr<svpp::sim::PowerIntentEngine>{};
  }
#ifdef SVPP_HAS_LP
  const auto lint_mode = svpp::lp::ParseLpLintMode(in.lp_lint_str);
  if (!lint_mode.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid --lp-lint '{}' (expected off|warn|error)", in.lp_lint_str)));
  }
  const auto corrupt_pol = svpp::lp::ParseLpCorruptPolicy(in.lp_corrupt_str);
  if (!corrupt_pol.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid --lp-corrupt '{}' (expected x|flip|scramble|jitter|zero|one)",
                    in.lp_corrupt_str)));
  }
  svpp::sim::LpOptions opts;
  opts.upf_path = *in.upf_path;
  opts.lint_mode = *lint_mode;
  opts.corrupt_policy = *corrupt_pol;
  opts.seed = in.lp_seed;
  if (in.lp_ucis_path.has_value()) {
    opts.ucis_out = *in.lp_ucis_path;
  }
  return svpp::lp::CreateLpEngine(std::move(opts));
#else
  return std::unexpected(
      svpp::Error::Make(svpp::ErrorCode::kUnsupportedConstruct,
                        "--upf requires UPF low-power support (built with SVPP_ENABLE_LP=OFF)"));
#endif
}

svpp::Status ParseFilelist(const std::filesystem::path& fl_path, bool relative_to_filelist,
                           ParsedInputs& out) {
  sv::query::FilelistParseOptions fl_opts;
  if (out.cli_cwd.has_value()) {
    fl_opts.base_dir = out.cli_cwd->string();
  } else {
    std::error_code ec;
    const auto cwd = std::filesystem::current_path(ec);
    if (ec) {
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo,
                            fmt::format("failed to query working directory: {}", ec.message())));
    }
    fl_opts.base_dir = cwd.string();
  }
  fl_opts.max_depth = 16u;

  SVPP_ASSIGN_OR_RETURN(
      const sv::query::FilelistResult fl_res,
      sv::query::ParseFilelistFile(fl_path.string(), relative_to_filelist, std::move(fl_opts)));

  for (const svpp::Diagnostic& diag : fl_res.diagnostics) {
    if (diag.severity == svpp::DiagnosticSeverity::kError) {
      return std::unexpected(
          svpp::Error::Make(svpp::DiagnosticCodeToErrorCode(diag.code), diag.message));
    }
    constexpr std::string_view kUnrecPrefix = "unrecognized filelist option '";
    if (diag.severity == svpp::DiagnosticSeverity::kWarning &&
        diag.message.starts_with(kUnrecPrefix)) {
      const size_t q1 = kUnrecPrefix.size();
      const size_t q2 = diag.message.rfind('\'');
      if (q2 != std::string::npos && q2 > q1) {
        const std::string_view tok = std::string_view(diag.message).substr(q1, q2 - q1);
        if (tok.starts_with('-')) {
          return std::unexpected(svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("unknown option '{}' in filelist '{}'", tok, fl_path.string())));
        }
      }
      continue;
    }
    if (diag.severity == svpp::DiagnosticSeverity::kWarning && !out.quiet_mode) {
      CliPrintStderr(fmt::format("sv++: warning: {}\n", diag.message));
    }
  }

  const std::optional<std::filesystem::path> fl_base =
      relative_to_filelist ? std::optional<std::filesystem::path>(fl_path.parent_path())
                           : out.cli_cwd;
  return ApplyFilelistResultToInputs(fl_res, fl_base, out);
}

svpp::Result<RecordedSim> CompileAndRecord(const ParsedInputs& in,
                                           std::optional<uint64_t> max_time) {
  SVPP_ASSIGN_OR_RETURN(svpp::ir::SimDesign design,
                        svpp::frontend::CompileFiles(in.files, in.comp_opts));
  ScopedSignalStopGuard sig_guard;
  svpp::sim::RunOptions ropts;
  ropts.max_time = max_time;
  ropts.plusargs = in.plusargs;
  ropts.prng_seed = in.seed.value_or(1u);
  ropts.xprop = in.xprop;
  ropts.initreg = in.initreg;
  if (in.cli_cwd.has_value()) {
    ropts.work_dir = *in.cli_cwd;
  }
  ApplyRuntimeLimits(in.limits, ropts);
  ropts.stop_flag = sig_guard.StopFlag();

  RecordedSim out;
  out.design = std::move(design);
  ApplyWaveDbLimit(in.limits, out.wavedb);

  // Declare recorder, engines, and DPI runtime BEFORE kernel so kernel is destroyed first.
  svpp::wavedb::WaveDbRecorder rec(out.wavedb, out.design);
  CliSimSession sess;
  CliSimBootstrapOptions bopts;
  bopts.sim_only = true;
  bopts.crv_seed = in.seed.value_or(1u);
  bopts.attach_fst_recorder = false;
  SVPP_RETURN_IF_ERROR(BootstrapCliSimSession(out.design, in, ropts, bopts, sess));

  rec.CaptureInitial(sess.kernel->State());
  sess.kernel->SetPhaseHook(&rec);
  auto run_res = sess.kernel->Run();
  sess.kernel->SetPhaseHook(nullptr);
  SVPP_ASSIGN_OR_RETURN(out.run_result, std::move(run_res));
  return out;
}

svpp::Result<svpp::wavedb::WaveDb> LoadWaveDbFromPath(const std::filesystem::path& p,
                                                      const svpp::frontend::CompileOptions& copts,
                                                      std::optional<uint64_t> max_time,
                                                      const RuntimeLimitOptions& limits) {
  if (p.extension() == ".vcd" || p.extension() == ".fst") {
    return svpp::wavedb::WaveDb::LoadAuto(p, WaveDbCapBytes(limits));
  }
  ParsedInputs pi;
  pi.comp_opts = copts;
  pi.limits = limits;
  pi.files.push_back(p);
  SVPP_ASSIGN_OR_RETURN(RecordedSim rec, CompileAndRecord(pi, max_time));
  return std::move(rec.wavedb);
}

bool TryConsumeCommonOption(int argc, char** argv, int& i, ParsedInputs& in,
                            std::optional<uint64_t>& max_time, svpp::Status& err_out,
                            CompatOptionPolicy compat_policy) {
  if (TryConsumeDiagOption(argc, argv, i, in, err_out)) {
    return true;
  }
  if (TryConsumeSeedOption(argc, argv, i, in.seed, in.plusargs, err_out)) {
    return true;
  }
  const std::string_view arg(argv[i]);
  auto require_arg = [&](std::string_view opt) -> bool {
    if (i + 1 >= argc) {
      err_out = std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption, fmt::format("missing argument for option '{}'", opt)));
      return false;
    }
    return true;
  };
  if (arg == "--top" || arg == "-top") {
    if (require_arg(arg)) {
      AddTopModule(in.comp_opts, argv[++i]);
    }
    return true;
  }
  if (arg == "--config" || arg == "-config") {
    if (require_arg(arg)) {
      in.comp_opts.config_name = argv[++i];
    }
    return true;
  }
  if (arg == "-libmap" || arg == "--libmap") {
    if (require_arg(arg)) {
      in.comp_opts.libmap_files.push_back(ResolveCliPath(in.cli_cwd, argv[++i]));
    }
    return true;
  }
  if (arg == "-L") {
    if (require_arg(arg)) {
      in.comp_opts.lib_search_order.emplace_back(argv[++i]);
    }
    return true;
  }
  if (arg == "-C") {
    if (require_arg(arg)) {
      std::filesystem::path p = ResolveCliPath(in.cli_cwd, argv[++i]);
      std::error_code ec;
      const auto abs_p = std::filesystem::absolute(p, ec);
      in.cli_cwd = (!ec && !abs_p.empty()) ? abs_p.lexically_normal() : p.lexically_normal();
    }
    return true;
  }
  if (arg == "-f") {
    if (require_arg(arg)) {
      err_out = ParseFilelist(ResolveCliPath(in.cli_cwd, argv[++i]), false, in);
      if (err_out.has_value() && in.filelist_finish_time.has_value() && !max_time.has_value()) {
        max_time = in.filelist_finish_time;
      }
    }
    return true;
  }
  if (arg == "-F") {
    if (require_arg(arg)) {
      err_out = ParseFilelist(ResolveCliPath(in.cli_cwd, argv[++i]), true, in);
      if (err_out.has_value() && in.filelist_finish_time.has_value() && !max_time.has_value()) {
        max_time = in.filelist_finish_time;
      }
    }
    return true;
  }
  if (arg == "-v") {
    if (require_arg(arg)) {
      in.comp_opts.lib_files.push_back(ResolveCliPath(in.cli_cwd, argv[++i]));
    }
    return true;
  }
  if (arg == "-y") {
    if (require_arg(arg)) {
      in.comp_opts.lib_dirs.push_back(ResolveCliPath(in.cli_cwd, argv[++i]));
    }
    return true;
  }
  if (arg.starts_with("+libext+")) {
    SplitPlusList(arg.substr(8u),
                  [&](std::string_view ext) { in.comp_opts.lib_exts.emplace_back(ext); });
    return true;
  }
  if (arg == "-I") {
    if (require_arg(arg)) {
      in.comp_opts.include_dirs.push_back(ResolveCliPath(in.cli_cwd, argv[++i]));
    }
    return true;
  }
  if (arg.starts_with("+incdir+")) {
    SplitPlusList(arg.substr(8u), [&](std::string_view d) {
      in.comp_opts.include_dirs.push_back(ResolveCliPath(in.cli_cwd, d));
    });
    return true;
  }
  if (arg == "-D") {
    if (require_arg(arg)) {
      err_out = ParseValidatedDefine(argv[++i], in.comp_opts.defines);
    }
    return true;
  }
  if (arg.starts_with("-D") && arg.size() > 2u) {
    err_out = ParseValidatedDefine(arg.substr(2u), in.comp_opts.defines);
    return true;
  }
  if (arg.starts_with("+define+")) {
    const std::string_view rest = arg.substr(8u);
    if (rest.empty()) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "missing macro name for '+define+'"));
      return true;
    }
    SplitPlusList(rest, [&](std::string_view d) {
      if (err_out.has_value()) {
        err_out = ParseValidatedDefine(d, in.comp_opts.defines);
      }
    });
    return true;
  }
  if (arg == "-G") {
    if (require_arg(arg)) {
      err_out = ParseValidatedParamOverride(argv[++i], in.comp_opts.param_overrides);
    }
    return true;
  }
  if (arg == "-sv_lib") {
    if (require_arg(arg)) {
      in.sv_libs.push_back(ResolveCliLibPath(in.cli_cwd, argv[++i]));
    }
    return true;
  }
  if (arg == "--dpi-export-stub-out" || arg.starts_with("--dpi-export-stub-out=")) {
    std::string_view val;
    if (arg == "--dpi-export-stub-out") {
      if (!require_arg(arg)) {
        return true;
      }
      val = argv[++i];
    } else {
      val = arg.substr(22u);
    }
    if (val.empty()) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            "missing argument for option '--dpi-export-stub-out'"));
    } else {
      in.dpi_export_stub_out = ResolveCliPath(in.cli_cwd, val);
    }
    return true;
  }
  if (arg == "--vpi") {
    if (require_arg(arg)) {
      in.vpi_libs.push_back(ResolveCliLibPath(in.cli_cwd, argv[++i]));
      in.comp_opts.preserve_port_signals = true;
    }
    return true;
  }
  if (arg == "--max-time") {
    if (require_arg(arg)) {
      auto parsed = ParseCliU64(arg, argv[++i]);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        max_time = *parsed;
      }
    }
    return true;
  }
  if (arg.starts_with("--max-time=")) {
    auto parsed = ParseCliU64("--max-time", arg.substr(11u));
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
    } else {
      max_time = *parsed;
    }
    return true;
  }
  if (arg == "--upf") {
    if (require_arg(arg)) {
      in.upf_path = ResolveCliPath(in.cli_cwd, argv[++i]);
      in.comp_opts.preserve_port_signals = true;
    }
    return true;
  }
  if (arg.starts_with("--upf=")) {
    const std::string_view p = arg.substr(6u);
    if (p.empty()) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '--upf'"));
    } else {
      in.upf_path = ResolveCliPath(in.cli_cwd, p);
      in.comp_opts.preserve_port_signals = true;
    }
    return true;
  }
  if (arg == "--lp-lint") {
    if (require_arg(arg)) {
      in.lp_lint_str = argv[++i];
    }
    return true;
  }
  if (arg.starts_with("--lp-lint=")) {
    in.lp_lint_str = std::string(arg.substr(10u));
    return true;
  }
  if (arg == "--lp-corrupt") {
    if (require_arg(arg)) {
      in.lp_corrupt_str = argv[++i];
    }
    return true;
  }
  if (arg.starts_with("--lp-corrupt=")) {
    in.lp_corrupt_str = std::string(arg.substr(13u));
    return true;
  }
  if (arg == "--lp-seed") {
    if (require_arg(arg)) {
      auto parsed = ParseCliU64(arg, argv[++i]);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        in.lp_seed = *parsed;
      }
    }
    return true;
  }
  if (arg.starts_with("--lp-seed=")) {
    auto parsed = ParseCliU64("--lp-seed", arg.substr(10u));
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
    } else {
      in.lp_seed = *parsed;
    }
    return true;
  }
  if (arg == "--lp-ucis") {
    if (require_arg(arg)) {
      in.lp_ucis_path = ResolveCliPath(in.cli_cwd, argv[++i]);
    }
    return true;
  }
  if (arg.starts_with("--lp-ucis=")) {
    const std::string_view p = arg.substr(10u);
    if (p.empty()) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '--lp-ucis'"));
    } else {
      in.lp_ucis_path = ResolveCliPath(in.cli_cwd, p);
    }
    return true;
  }
  if (arg == "-timescale" || arg == "--timescale") {
    if (require_arg(arg)) {
      auto ts = ParseTimescaleFlag(argv[++i]);
      if (!ts.has_value()) {
        err_out = std::unexpected(ts.error());
      } else {
        in.comp_opts.timescale_override = *ts;
      }
    }
    return true;
  }
  if (arg.starts_with("-timescale=") || arg.starts_with("--timescale=")) {
    const size_t eq = arg.find('=');
    auto ts = ParseTimescaleFlag(arg.substr(eq + 1u));
    if (!ts.has_value()) {
      err_out = std::unexpected(ts.error());
    } else {
      in.comp_opts.timescale_override = *ts;
    }
    return true;
  }
  std::string_view budget_val;
  if (MatchBudgetFlag(argc, argv, i, "--max-macro-depth", "-max-macro-depth", budget_val,
                      err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseCliU32("--max-macro-depth", budget_val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else if (*parsed == 0u) {
        err_out = std::unexpected(svpp::Error::Make(
            svpp::ErrorCode::kInvalidOption,
            fmt::format("value '{}' out of range for '--max-macro-depth' (expected >= 1)",
                        budget_val)));
      } else {
        in.comp_opts.max_macro_depth = *parsed;
      }
    }
    return true;
  }
  if (MatchBudgetFlag(argc, argv, i, "--max-macro-expansions", "-max-macro-expansions", budget_val,
                      err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseCliU64("--max-macro-expansions", budget_val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        in.comp_opts.max_macro_expansions = *parsed;
      }
    }
    return true;
  }
  if (MatchBudgetFlag(argc, argv, i, "--max-expanded-mb", "-max-expanded-mb", budget_val,
                      err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseCliU64("--max-expanded-mb", budget_val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        constexpr uint64_t kMaxMiB = std::numeric_limits<size_t>::max() / (1024ULL * 1024ULL);
        if (*parsed > kMaxMiB) {
          err_out = std::unexpected(svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("value '{}' out of range for '--max-expanded-mb'", budget_val)));
        } else {
          in.comp_opts.max_expanded_bytes = static_cast<size_t>(*parsed) * 1024ULL * 1024ULL;
        }
      }
    }
    return true;
  }
  if (arg == "-vcs-compat" || arg == "--vcs-compat") {
    in.comp_opts.vcs_compat_ops = true;
    return true;
  }
  if (arg == "-mfcu" || arg == "--mfcu") {
    in.comp_opts.cu_mode = svpp::frontend::CompilationUnitMode::kMfcu;
    return true;
  }
  if (arg == "-sfcu" || arg == "--sfcu") {
    in.comp_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
    return true;
  }
  if (arg == "--xprop" || arg.starts_with("--xprop=")) {
    std::string_view val;
    if (arg == "--xprop") {
      if (!require_arg(arg)) {
        return true;
      }
      val = argv[++i];
    } else {
      val = arg.substr(8u);
    }
    const auto parsed = svpp::sim::ParseXPropMode(val);
    if (!parsed.has_value()) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("invalid --xprop '{}' (expected off|tmerge|xmerge)", val)));
    } else {
      in.xprop.mode = *parsed;
    }
    return true;
  }
  if (arg == "--xprop-scope" || arg.starts_with("--xprop-scope=")) {
    if (arg == "--xprop-scope") {
      if (require_arg(arg)) {
        in.xprop.scopes.emplace_back(argv[++i]);
      }
    } else {
      in.xprop.scopes.emplace_back(arg.substr(14u));
    }
    return true;
  }
  if (arg == "--xprop-module" || arg.starts_with("--xprop-module=")) {
    if (arg == "--xprop-module") {
      if (require_arg(arg)) {
        in.xprop.modules.emplace_back(argv[++i]);
      }
    } else {
      in.xprop.modules.emplace_back(arg.substr(15u));
    }
    return true;
  }
  if (arg == "--xprop-exclude" || arg.starts_with("--xprop-exclude=")) {
    if (arg == "--xprop-exclude") {
      if (require_arg(arg)) {
        in.xprop.exclude.emplace_back(argv[++i]);
      }
    } else {
      in.xprop.exclude.emplace_back(arg.substr(16u));
    }
    return true;
  }
  if (arg == "--xprop-clock" || arg.starts_with("--xprop-clock=")) {
    std::string_view val;
    if (arg == "--xprop-clock") {
      if (!require_arg(arg)) {
        return true;
      }
      val = argv[++i];
    } else {
      val = arg.substr(14u);
    }
    if (val == "on" || val == "ON" || val == "1" || val == "true") {
      in.xprop.clock_edges = true;
    } else if (val == "off" || val == "OFF" || val == "0" || val == "false") {
      in.xprop.clock_edges = false;
    } else {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("invalid --xprop-clock '{}' (expected on|off)", val)));
    }
    return true;
  }
  if (arg == "--xprop-warn-2state") {
    in.xprop.warn_two_state = true;
    return true;
  }
  if (arg == "--initreg" || arg.starts_with("--initreg=")) {
    std::string_view val;
    if (arg == "--initreg") {
      if (!require_arg(arg)) {
        return true;
      }
      val = argv[++i];
    } else {
      val = arg.substr(10u);
    }
    const auto parsed = svpp::sim::ParseInitRegMode(val, /*allow_none=*/true);
    if (!parsed.has_value()) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("invalid --initreg '{}' (expected 0|1|random)", val)));
    } else {
      in.initreg.mode = *parsed;
      in.initreg.mode_explicit = true;
    }
    return true;
  }
  if (arg == "--initreg-seed" || arg.starts_with("--initreg-seed=")) {
    std::string_view val;
    if (arg == "--initreg-seed") {
      if (!require_arg(arg)) {
        return true;
      }
      val = argv[++i];
    } else {
      val = arg.substr(15u);
    }
    auto parsed = ParseCliU64("--initreg-seed", val);
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
    } else {
      in.initreg.seed = *parsed;
      in.initreg.seed_explicit = true;
    }
    return true;
  }
  if (arg == "--initreg-config" || arg.starts_with("--initreg-config=")) {
    std::string_view val;
    if (arg == "--initreg-config") {
      if (!require_arg(arg)) {
        return true;
      }
      val = argv[++i];
    } else {
      val = arg.substr(17u);
    }
    if (val.empty()) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '--initreg-config'"));
    } else {
      in.initreg.config_path = ResolveCliPath(in.cli_cwd, val);
    }
    return true;
  }
  if (TryConsumeRuntimeLimitOption(argc, argv, i, in.limits, err_out)) {
    return true;
  }
  if (TryConsumeCompatOption(argc, argv, i, in, compat_policy, max_time, err_out)) {
    if (err_out.has_value() && in.filelist_finish_time.has_value() && !max_time.has_value()) {
      max_time = in.filelist_finish_time;
    }
    return true;
  }
  if (arg.starts_with('+') && arg.size() > 1u) {
    in.plusargs.emplace_back(arg.substr(1u));
    return true;
  }
  return false;
}

}  // namespace svpp::cli
