/// @file cli_diag.cpp
/// @brief Diagnostic formatting options (`--diag-format`, `-Werror`, `-Wno-*`) and the
///        compile-only `sv++ check` subcommand (`apps/svpp`).

#include <fmt/format.h>

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "svpp/base/diagnostic.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::cli {

bool TryConsumeDiagOption(int argc, char** argv, int& i, ParsedInputs& in, svpp::Status& err_out) {
  const std::string_view arg(argv[i]);

  if (arg == "--diag-format") {
    if (i + 1 >= argc) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            "missing value for '--diag-format' (expected human|json|sarif)"));
      return true;
    }
    const std::string_view val(argv[++i]);
    const auto parsed = svpp::ParseDiagnosticFormat(val);
    if (!parsed.has_value()) {
      err_out = std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("invalid --diag-format '{}' (expected human|json|sarif)", val)));
      return true;
    }
    in.diag_opts.format = *parsed;
    in.diag_opts.explicit_format = true;
    return true;
  }

  if (arg.starts_with("--diag-format=")) {
    const std::string_view val = arg.substr(14);
    const auto parsed = svpp::ParseDiagnosticFormat(val);
    if (!parsed.has_value()) {
      err_out = std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("invalid --diag-format '{}' (expected human|json|sarif)", val)));
      return true;
    }
    in.diag_opts.format = *parsed;
    in.diag_opts.explicit_format = true;
    return true;
  }

  if (arg == "-Werror") {
    in.comp_opts.diag_filter.warnings_as_errors = true;
    return true;
  }

  if (arg.starts_with("-Wno-")) {
    const std::string_view id = arg.substr(5);
    if (id.empty()) {
      err_out = std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption, "expected warning ID after '-Wno-' (e.g. -Wno-W1501)"));
      return true;
    }
    in.comp_opts.diag_filter.AddSuppress(std::string(id));
    return true;
  }

  return false;
}

void PrintDiagnostics(const svpp::DiagnosticBag& bag, const svpp::lang::SourceManager* sources,
                      const DiagCliOptions& opts, bool legacy_json_mode,
                      bool to_stdout_on_structured) {
  const svpp::SourceLookup lookup =
      (sources != nullptr) ? sources->MakeSourceLookup() : svpp::SourceLookup{};

  if (opts.format == svpp::DiagnosticFormat::kJson) {
    const std::string json = svpp::RenderJson(bag, lookup);
    if (to_stdout_on_structured) {
      fmt::print("{}\n", json);
    } else {
      fmt::print(stderr, "{}\n", json);
    }
    return;
  }

  if (opts.format == svpp::DiagnosticFormat::kSarif) {
    const std::string sarif = svpp::RenderSarif(bag, lookup, kSvppVersion);
    if (to_stdout_on_structured) {
      fmt::print("{}\n", sarif);
    } else {
      fmt::print(stderr, "{}\n", sarif);
    }
    return;
  }

  if (legacy_json_mode && !opts.explicit_format && bag.HasErrors()) {
    fmt::print("{}\n", FormatErrorJson(bag.FirstError()));
    return;
  }

  if (!bag.Empty()) {
    fmt::print(stderr, "{}", svpp::RenderHuman(bag, lookup, false));
  }
}

void PrintCliError(const svpp::Error& err, const DiagCliOptions& opts, bool legacy_json_mode) {
  if (opts.explicit_format && opts.format != svpp::DiagnosticFormat::kHuman) {
    svpp::DiagnosticBag bag;
    bag.Emit(svpp::Diagnostic::FromError(err));
    PrintDiagnostics(bag, nullptr, opts, false, true);
    return;
  }
  if (legacy_json_mode) {
    fmt::print("{}\n", FormatErrorJson(err));
    return;
  }
  fmt::print(stderr, "{}\n", err.Format());
}

int HandleCheckSubcommand(int argc, char** argv) {
  ParsedInputs in;
  CovUvmCliOptions cov_uvm_opts;
  svpp::sim::RunOptions dummy_run_opts;
  std::optional<uint64_t> max_time;
  bool sim_only = false;
  bool preprocess_only = false;
  bool json_mode = false;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      fmt::print(
          "usage: sv++ check [options] <file.sv>...\n"
          "  Compile, elaborate, and lower SystemVerilog files without simulating.\n"
          "  --preprocess-only checks directives and macro expansion, stopping before parsing.\n"
          "  Supports --diag-format=human|json|sarif, -Werror, -Wno-<id>, --sim-only,\n"
          "  -uvm, --top, -f, -F, -I, -D, -G.\n");
      return static_cast<int>(svpp::ExitCode::kOk);
    }
    if (arg == "--preprocess-only") {
      preprocess_only = true;
      continue;
    }
    if (arg == "--sim-only") {
      sim_only = true;
      continue;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    svpp::Status cov_st = svpp::OkStatus();
    if (TryConsumeCovUvmOption(argc, argv, i, cov_uvm_opts, dummy_run_opts, cov_st)) {
      if (!cov_st.has_value()) {
        PrintCliError(cov_st.error(), in.diag_opts, json_mode);
        return static_cast<int>(cov_st.error().CliExitCode());
      }
      continue;
    }
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        PrintCliError(st.error(), in.diag_opts, json_mode);
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      const svpp::Error err =
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("unknown option '{}' for 'sv++ check'", arg));
      PrintCliError(err, in.diag_opts, json_mode);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    in.files.emplace_back(in.cli_cwd.has_value() && std::filesystem::path(arg).is_relative()
                              ? (*in.cli_cwd / arg)
                              : std::filesystem::path(arg));
  }

  if (in.files.empty() && in.comp_opts.libmap_files.empty()) {
    const svpp::Error err = svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                              "'sv++ check' requires at least one input file");
    PrintCliError(err, in.diag_opts, json_mode);
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  if (in.enable_uvm) {
    cov_uvm_opts.enable_uvm = true;
  }
  if (auto ust = PrepareUvmCompileInputs(argv[0], cov_uvm_opts, in.comp_opts, in.files);
      !ust.has_value()) {
    PrintCliError(ust.error(), in.diag_opts, json_mode);
    return static_cast<int>(ust.error().CliExitCode());
  }

  if (!sim_only) {
#ifdef SVPP_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
  }

  const auto report = [&](const auto& result) {
    if (in.diag_opts.format != svpp::DiagnosticFormat::kHuman || !result.diagnostics.Empty()) {
      PrintDiagnostics(result.diagnostics, result.sources.get(), in.diag_opts, json_mode, true);
    }
  };
  if (preprocess_only) {
    const auto pp = svpp::frontend::PreprocessFilesWithDiagnostics(in.files, in.comp_opts);
    report(pp);
    return static_cast<int>(pp.diagnostics.HasErrors() ? pp.diagnostics.DetermineExitCode()
                                                       : svpp::ExitCode::kOk);
  }
  in.comp_opts.allow_no_modules = true;
  const auto comp = svpp::frontend::CompileFilesWithDiagnostics(in.files, in.comp_opts);
  report(comp);
  return static_cast<int>(comp.CliExitCode());
}

}  // namespace svpp::cli
