/// @file cli_diag.cpp
/// @brief Diagnostic formatting options (`--diag-format`, `-Werror`, `-Wno-*`) and the
///        compile-only `sv++ check` subcommand (`apps/svpp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include "cli_compat.hpp"
#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "cli_log.hpp"
#include "svpp/base/diagnostic.hpp"
#include "svpp/base/waiver.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::cli {

namespace {

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[i]);
    const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32u) : ca;
    const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32u) : cb;
    if (la != lb) {
      return false;
    }
  }
  return true;
}

std::string FormatCheckPassJson(size_t warning_count) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.check/1");
  yyjson_mut_obj_add_str(doc, root, "status", "ok");
  yyjson_mut_obj_add_uint(doc, root, "error_count", 0u);
  yyjson_mut_obj_add_uint(doc, root, "warning_count", warning_count);
  return WriteMut(doc);
}

}  // namespace

svpp::Status ApplyOrderedDiagFlag(std::string_view flag,
                                  svpp::frontend::CompileOptions& comp_opts) {
  if (flag == "--strict-ieee") {
    comp_opts.diag_filter.SetStrictIeee(true);
    return svpp::OkStatus();
  }
  if (flag == "-Werror") {
    comp_opts.diag_filter.warnings_as_errors = true;
    comp_opts.diag_filter.AddPromoteToError("all");
    return svpp::OkStatus();
  }
  if (flag == "-Wno-error") {
    comp_opts.diag_filter.warnings_as_errors = false;
    comp_opts.diag_filter.AddDemoteFromError("all");
    return svpp::OkStatus();
  }
  if (flag.starts_with("-Werror=")) {
    const std::string_view target = flag.substr(8u);
    if (target.empty() || !svpp::IsKnownDiagnosticTarget(target)) {
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("unknown diagnostic target '{}' for '-Werror='", target)));
    }
    if (EqualsIgnoreCaseAscii(target, "all")) {
      comp_opts.diag_filter.warnings_as_errors = true;
    }
    comp_opts.diag_filter.AddPromoteToError(std::string(target));
    return svpp::OkStatus();
  }
  if (flag.starts_with("-Wno-error=")) {
    const std::string_view target = flag.substr(11u);
    if (target.empty() || !svpp::IsKnownDiagnosticTarget(target)) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("unknown diagnostic target '{}' for '-Wno-error='", target)));
    }
    if (EqualsIgnoreCaseAscii(target, "all")) {
      comp_opts.diag_filter.warnings_as_errors = false;
    }
    comp_opts.diag_filter.AddDemoteFromError(std::string(target));
    return svpp::OkStatus();
  }
  if (flag.starts_with("-Wwarn=")) {
    const std::string_view target = flag.substr(7u);
    if (target.empty() || !svpp::IsKnownDiagnosticTarget(target)) {
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("unknown diagnostic target '{}' for '-Wwarn='", target)));
    }
    if (!svpp::TargetMatchesAnyRelaxableError(target)) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("diagnostic target '{}' is not a relaxable error and cannot be demoted "
                      "with '-Wwarn='",
                      target)));
    }
    comp_opts.diag_filter.AddDemoteToWarning(std::string(target));
    return svpp::OkStatus();
  }
  if (flag.starts_with("-Wno-")) {
    const std::string_view id = flag.substr(5u);
    if (id.empty()) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption, "expected warning ID after '-Wno-' (e.g. -Wno-W1501)"));
    }
    comp_opts.diag_filter.AddSuppress(std::string(id));
    return svpp::OkStatus();
  }
  if (flag == "-Wall") {
    comp_opts.diag_filter.AddEnable("all");
    return svpp::OkStatus();
  }
  if (flag.starts_with("-W") && flag.size() > 2u) {
    const std::string_view target = flag.substr(2u);
    if (!svpp::IsKnownDiagnosticTarget(target)) {
      return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                               fmt::format("unknown warning option '{}'", flag)));
    }
    comp_opts.diag_filter.AddEnable(std::string(target));
    return svpp::OkStatus();
  }
  return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                           fmt::format("unknown diagnostic flag '{}'", flag)));
}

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
    const std::string_view val = arg.substr(14u);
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

  if (arg == "--list-diagnostics") {
    in.diag_opts.list_diagnostics = true;
    return true;
  }

  if (arg == "--waiver-report") {
    in.diag_opts.waiver_report = true;
    return true;
  }

  std::string_view val;
  if (MatchCliFlagValue(argc, argv, i, {"--waivers"}, val, err_out)) {
    if (err_out.has_value()) {
      in.comp_opts.waiver_files.push_back(ResolveCliPath(in.cli_cwd, val).string());
    }
    return true;
  }

  if (arg == "--strict-ieee" || arg == "-Werror" || arg == "-Wno-error" || arg == "-Wall" ||
      (arg.starts_with("-W") && arg.size() > 2u)) {
    err_out = ApplyOrderedDiagFlag(arg, in.comp_opts);
    return true;
  }

  return false;
}

void PrintDiagnosticCatalog(const DiagCliOptions& opts, bool legacy_json_mode) {
  if (opts.format == svpp::DiagnosticFormat::kJson || (legacy_json_mode && !opts.explicit_format)) {
    CliPrintStdout(svpp::FormatDiagnosticCatalogJson() + "\n");
  } else {
    CliPrintStdout(svpp::FormatDiagnosticCatalogHuman());
  }
}

void PrintWaiverReportIfRequested(const svpp::DiagnosticBag& bag, const DiagCliOptions& opts) {
  if (!opts.waiver_report || bag.GetWaiverSet() == nullptr) {
    return;
  }
  if (opts.format == svpp::DiagnosticFormat::kJson) {
    CliPrintStdout(svpp::FormatWaiverReportJson(*bag.GetWaiverSet(), bag.WaiverHitCounts()) + "\n");
  } else {
    CliPrintStderr(svpp::FormatWaiverReportHuman(*bag.GetWaiverSet(), bag.WaiverHitCounts()));
  }
}

void PrintDiagnostics(const svpp::DiagnosticBag& bag, const svpp::lang::SourceManager* sources,
                      const DiagCliOptions& opts, bool legacy_json_mode,
                      bool to_stdout_on_structured) {
  const svpp::SourceLookup lookup =
      (sources != nullptr) ? sources->MakeSourceLookup() : svpp::SourceLookup{};

  if (opts.format == svpp::DiagnosticFormat::kJson) {
    const std::string json = svpp::RenderJson(bag, lookup) + "\n";
    if (to_stdout_on_structured) {
      CliPrintStdout(json);
    } else {
      CliPrintStderr(json);
    }
    return;
  }

  if (opts.format == svpp::DiagnosticFormat::kSarif) {
    const std::string sarif = svpp::RenderSarif(bag, lookup, kSvppVersion) + "\n";
    if (to_stdout_on_structured) {
      CliPrintStdout(sarif);
    } else {
      CliPrintStderr(sarif);
    }
    return;
  }

  if (legacy_json_mode && !opts.explicit_format && bag.HasErrors()) {
    CliPrintStdout(FormatErrorJson(bag.FirstError()) + "\n");
    return;
  }

  if (!bag.Empty()) {
    CliPrintStderr(svpp::RenderHuman(bag, lookup, false));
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
    CliPrintStdout(FormatErrorJson(err) + "\n");
    return;
  }
  CliPrintStderr(err.Format() + "\n");
}

int HandleCheckSubcommand(int argc, char** argv) {
  ParsedInputs in;
  CovUvmCliOptions cov_uvm_opts;
  std::optional<uint64_t> max_time;
  bool sim_only = false;
  bool preprocess_only = false;
  bool json_mode = false;
  bool stats_json_unused = false;
  bool end_of_options = false;

  PreScanOutputFlags(argc, argv, 2, json_mode, stats_json_unused, in.diag_opts);

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (!end_of_options) {
      if (arg == "--") {
        end_of_options = true;
        continue;
      }
      if (arg == "-h" || arg == "--help") {
        fmt::print(
            "usage: sv++ check [options] <file.sv>...\n"
            "  Compile, elaborate, and lower SystemVerilog files without simulating.\n"
            "  --preprocess-only checks directives and macro expansion, stopping before parsing.\n"
            "  Supports --diag-format=human|json|sarif, -Werror, -Wno-<id>, --sim-only,\n"
            "  --upf, -uvm, --top, -f, -F, -I, -D, -G.\n");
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
      if (TryConsumeCovUvmOption(argc, argv, i, cov_uvm_opts, cov_st)) {
        if (!cov_st.has_value()) {
          PrintCliError(cov_st.error(), in.diag_opts, json_mode);
          return static_cast<int>(cov_st.error().CliExitCode());
        }
        continue;
      }
      svpp::Status st = svpp::OkStatus();
      if (TryConsumeCommonOption(argc, argv, i, in, max_time, st,
                                 CompatOptionPolicy{.allow_quiet = true})) {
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
    }
    if (auto cst = CheckPositionalNotCSource(arg); !cst.has_value()) {
      PrintCliError(cst.error(), in.diag_opts, json_mode);
      return static_cast<int>(cst.error().CliExitCode());
    }
    in.files.push_back(ResolveCliPath(in.cli_cwd, arg));
  }

  CliLogTee log_tee;
  if (in.log_path.has_value()) {
    if (auto lst = log_tee.Open(ResolveCliPath(in.cli_cwd, in.log_path->string()));
        !lst.has_value()) {
      PrintCliError(lst.error(), in.diag_opts, json_mode);
      return static_cast<int>(lst.error().CliExitCode());
    }
  }

  if (in.diag_opts.list_diagnostics) {
    PrintDiagnosticCatalog(in.diag_opts, json_mode);
    return static_cast<int>(svpp::ExitCode::kOk);
  }

  SyncParsedInputsToCovUvm(in, cov_uvm_opts);
  if (auto ust = PrepareUvmCompileInputs(argv[0], cov_uvm_opts, in.comp_opts, in.files, sim_only);
      !ust.has_value()) {
    PrintCliError(ust.error(), in.diag_opts, json_mode);
    return static_cast<int>(ust.error().CliExitCode());
  }

  if (in.files.empty() && in.comp_opts.libmap_files.empty()) {
    const svpp::Error err = svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                              "'sv++ check' requires at least one input file");
    PrintCliError(err, in.diag_opts, json_mode);
    return static_cast<int>(svpp::ExitCode::kUsage);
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
    PrintWaiverReportIfRequested(pp.diagnostics, in.diag_opts);
    if (!pp.diagnostics.HasErrors() && json_mode && !in.diag_opts.explicit_format) {
      CliPrintStdout(FormatCheckPassJson(pp.diagnostics.WarningCount()) + "\n");
    }
    return static_cast<int>(pp.diagnostics.HasErrors() ? pp.diagnostics.DetermineExitCode()
                                                       : svpp::ExitCode::kOk);
  }

  in.comp_opts.allow_no_modules = !in.comp_opts.top_module.has_value() &&
                                  in.comp_opts.top_modules.empty() &&
                                  !in.comp_opts.config_name.has_value();
  const auto comp = svpp::frontend::CompileFilesWithDiagnostics(in.files, in.comp_opts);
  report(comp);
  PrintWaiverReportIfRequested(comp.diagnostics, in.diag_opts);
  if (!comp.Ok()) {
    return static_cast<int>(comp.CliExitCode());
  }

  if (in.upf_path.has_value() && comp.design.has_value()) {
    auto lp = MakePowerEngineIfConfigured(in);
    if (!lp.has_value()) {
      PrintCliError(lp.error(), in.diag_opts, json_mode);
      return static_cast<int>(lp.error().CliExitCode());
    }
    if (*lp != nullptr) {
      svpp::sim::Kernel check_kernel(*comp.design);
      if (auto ust = (*lp)->OnElaborate(*comp.design, check_kernel.MutableState());
          !ust.has_value()) {
        PrintCliError(ust.error(), in.diag_opts, json_mode);
        return static_cast<int>(ust.error().CliExitCode());
      }
    }
  }

  if (json_mode && !in.diag_opts.explicit_format) {
    CliPrintStdout(FormatCheckPassJson(comp.diagnostics.WarningCount()) + "\n");
  }
  return static_cast<int>(svpp::ExitCode::kOk);
}

}  // namespace svpp::cli
