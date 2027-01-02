/// @file cli_ir_cache.cpp
/// @brief Direct-CLI binary `.ircache` 2-tier lookup/save orchestration, `SVPP_IR_CACHE_DIR` &
///        transparent unit CAS configuration, atomic persistence, JSON telemetry annotation,
///        relocatable simulation launchers, and CLI flag parsing (`apps/svpp`).

#include "cli_ir_cache.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "cli_compat.hpp"
#include "cli_log.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::cli {

void MaybeEmitIrMemoryStats(const svpp::ir::SimDesign& design);

namespace {

bool IsEnvFlagEnabled(const char* name) {
  const char* raw = std::getenv(name);
  if (raw == nullptr || *raw == '\0') {
    return false;
  }
  const std::string lower = svpp::base::ToLowerAscii(raw);
  return lower != "0" && lower != "false" && lower != "off" && lower != "no";
}

bool IsIrCacheVerboseEnabled() {
  return IsEnvFlagEnabled("SVPP_IR_CACHE_VERBOSE") || IsEnvFlagEnabled("SVPP_COMPILE_PROGRESS");
}

std::optional<std::filesystem::path> ResolveEnvIrCacheDir(const ParsedInputs& in) {
  if (IsEnvFlagEnabled("SVPP_NO_CACHE")) {
    return std::nullopt;
  }
  const char* raw = std::getenv("SVPP_IR_CACHE_DIR");
  if (raw == nullptr || *raw == '\0') {
    return std::nullopt;
  }
  const std::string_view trimmed = svpp::base::TrimAscii(raw);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  const std::string lower = svpp::base::ToLowerAscii(trimmed);
  if (lower == "0" || lower == "off" || lower == "none" || lower == "disable" ||
      lower == "disabled" || lower == "false" || lower == "no") {
    return std::nullopt;
  }
  return ResolveCliPath(in.cli_cwd, trimmed);
}

}  // namespace

std::string_view IrCacheStatusName(IrCacheStatus status) noexcept {
  switch (status) {
    case IrCacheStatus::kDisabled:
      return "disabled";
    case IrCacheStatus::kHit:
      return "hit";
    case IrCacheStatus::kMissSaved:
      return "miss_saved";
    case IrCacheStatus::kMissIneligible:
      return "miss_ineligible";
    case IrCacheStatus::kMissSaveFailed:
      return "miss_save_failed";
    case IrCacheStatus::kMissFallback:
      return "miss_fallback";
  }
  return "disabled";
}

std::string_view BinaryIrCacheIneligibilityReason(
    const svpp::ir::SimDesign& /*design*/) noexcept {
  return {};
}

bool TryConsumeIrCacheOption(int argc, char** argv, int& i, ParsedInputs& in,
                             const CompatOptionPolicy& policy, svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  std::string_view val;
  if (policy.allow_ir_cache) {
    if (MatchCliFlagValue(argc, argv, i, {"--ir-cache"}, val, err_out)) {
      if (err_out.has_value()) {
        in.ir_cache_path = ResolveCliPath(in.cli_cwd, val);
      }
      return true;
    }
    if (MatchCliFlagValue(argc, argv, i, {"--ir-cache-dir"}, val, err_out)) {
      if (err_out.has_value()) {
        in.ir_cache_dir = ResolveCliPath(in.cli_cwd, val);
      }
      return true;
    }
  }
  if ((policy.allow_ir_cache || policy.allow_require_ir_cache) && arg == "--require-ir-cache") {
    in.require_ir_cache = true;
    return true;
  }
  return false;
}

void ConfigureDefaultUnitCacheDir(svpp::frontend::CompileOptions& comp_opts) {
  if (comp_opts.unit_cache_dir.has_value()) {
    return;
  }
  const auto res = svpp::cache::ResolveDefaultCacheDir();
  if (res.disabled || res.dir.empty()) {
    return;
  }
  std::error_code ec;
  if (std::filesystem::exists(res.dir, ec) && !ec) {
    if (!std::filesystem::is_directory(res.dir, ec) || ec) {
      return;
    }
  } else {
    ec.clear();
    if (!std::filesystem::create_directories(res.dir, ec) && ec) {
      return;
    }
  }
#ifndef _WIN32
  if (::access(res.dir.c_str(), W_OK | X_OK) != 0) {
    return;
  }
#endif
  comp_opts.unit_cache_dir = res.dir;
}

svpp::Result<svpp::sim::IrCacheMetadata> SaveSimDesignCacheAtomic(
    const svpp::ir::SimDesign& design, const std::filesystem::path& cache_path,
    std::string_view source_fingerprint) {
  SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(cache_path));
  return svpp::sim::SaveSimDesignCache(design, cache_path, source_fingerprint);
}

void EmitIrCacheVerboseNote(const CliIrCacheReport& report, const ParsedInputs& in,
                            bool structured_output) {
  if (report.status == IrCacheStatus::kDisabled || in.quiet_mode || structured_output ||
      in.diag_opts.format != svpp::DiagnosticFormat::kHuman) {
    return;
  }
  if (report.status == IrCacheStatus::kMissIneligible) {
    CliPrintStderr(fmt::format("[sv++ ir-cache] skip save (ineligible): {}\n", report.reason));
    return;
  }
  if (report.status == IrCacheStatus::kMissSaveFailed) {
    const std::string_view detail =
        report.reason.empty() ? std::string_view("unknown I/O error") : report.reason;
    CliPrintStderr(fmt::format("[sv++ ir-cache] warning: failed to save '{}': {}\n",
                               report.cache_path.string(), detail));
    return;
  }
  if (!IsIrCacheVerboseEnabled()) {
    return;
  }
  const std::string_view st = IrCacheStatusName(report.status);
  if (report.reason.empty()) {
    CliPrintStderr(fmt::format("[sv++ ir-cache] status={} used_binary_cache={} path={}\n", st,
                               report.used_binary_cache ? "true" : "false",
                               report.cache_path.string()));
  } else {
    CliPrintStderr(fmt::format("[sv++ ir-cache] status={} used_binary_cache={} path={} reason={}\n",
                               st, report.used_binary_cache ? "true" : "false",
                               report.cache_path.string(), report.reason));
  }
}

int CompileOrLoadIrCacheForCli(const ParsedInputs& in, bool structured_output,
                               svpp::frontend::CompileResult& comp_out,
                               CliIrCacheReport& report_out) {
  report_out = {};
  if (in.ir_cache_path.has_value() && in.ir_cache_dir.has_value()) {
    const auto err = svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                       "cannot specify both --ir-cache and --ir-cache-dir");
    PrintCliError(err, in.diag_opts, structured_output);
    return static_cast<int>(err.CliExitCode());
  }
  const bool explicit_file_mode = in.ir_cache_path.has_value();
  const std::optional<std::filesystem::path> eff_cache_dir =
      in.ir_cache_dir.has_value()
          ? std::optional<std::filesystem::path>(
                ResolveCliPath(in.cli_cwd, in.ir_cache_dir->string()))
          : (explicit_file_mode ? std::nullopt : ResolveEnvIrCacheDir(in));
  const bool cache_enabled = explicit_file_mode || eff_cache_dir.has_value();
  if (in.require_ir_cache && !cache_enabled) {
    const auto err = svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        "--require-ir-cache requires --ir-cache <path>, --ir-cache-dir <dir>, or SVPP_IR_CACHE_DIR");
    PrintCliError(err, in.diag_opts, structured_output);
    return static_cast<int>(err.CliExitCode());
  }

  auto finish_compile = [&]() -> int {
    comp_out = CompileFilesWithProgress(in, structured_output);
    if (!comp_out.design.has_value() || comp_out.diagnostics.HasErrors()) {
      PrintDiagnostics(comp_out.diagnostics, comp_out.sources.get(), in.diag_opts,
                       structured_output, true);
      PrintWaiverReportIfRequested(comp_out.diagnostics, in.diag_opts);
      return static_cast<int>(comp_out.CliExitCode());
    }
    if (!comp_out.diagnostics.Empty()) {
      PrintDiagnostics(comp_out.diagnostics, comp_out.sources.get(), in.diag_opts, false, false);
    }
    PrintWaiverReportIfRequested(comp_out.diagnostics, in.diag_opts);
    return 0;
  };

  if (!cache_enabled) {
    return finish_compile();
  }

  auto base_res = ComputeCliIrBaseKey(in);
  if (!base_res.has_value()) {
    if (in.require_ir_cache) {
      PrintCliError(base_res.error(), in.diag_opts, structured_output);
      return static_cast<int>(base_res.error().CliExitCode());
    }
    return finish_compile();
  }
  if (base_res->libmap_ineligible) {
    if (in.require_ir_cache) {
      const auto err = svpp::Error::Make(
          svpp::ErrorCode::kIo, fmt::format("--require-ir-cache: {}", base_res->inelig_reason));
      PrintCliError(err, in.diag_opts, structured_output);
      return static_cast<int>(err.CliExitCode());
    }
    if (const int rc = finish_compile(); rc != 0) {
      return rc;
    }
    report_out.status = IrCacheStatus::kMissIneligible;
    report_out.used_binary_cache = false;
    report_out.reason = std::move(base_res->inelig_reason);
    EmitIrCacheVerboseNote(report_out, in, structured_output);
    return 0;
  }

  const svpp::cache::Blake3Digest base_key = base_res->digest;
  const std::string base_key_hex = base_key.ToHex();
  const std::filesystem::path explicit_cache_path =
      explicit_file_mode ? ResolveCliPath(in.cli_cwd, in.ir_cache_path->string())
                         : std::filesystem::path{};
  const std::filesystem::path dep_cas_root =
      explicit_file_mode
          ? ((explicit_cache_path.has_parent_path() ? explicit_cache_path.parent_path()
                                                    : std::filesystem::path(".")) /
             ".svpp_deps")
          : *eff_cache_dir;
  const svpp::cache::CasStore cas(dep_cas_root);

  std::filesystem::path candidate_cache_path =
      explicit_file_mode ? explicit_cache_path : (*eff_cache_dir / (base_key_hex + ".ircache"));
  std::string miss_reason;

  // Tier 1: Look up verified FlatBuffers DepManifest by base key and validate exact deps + libdirs.
  auto manifest_res = cas.LoadDepManifest(base_key);
  if (manifest_res.has_value() && manifest_res->has_value() && (*manifest_res)->root != nullptr) {
    auto match = ValidateCliDepManifest(*(*manifest_res)->root, base_key_hex, in);
    if (match.valid) {
      // Tier 2: Load `.ircache` artifact addressed by verified artifact key.
      candidate_cache_path =
          explicit_file_mode ? explicit_cache_path
                             : (*eff_cache_dir / (match.artifact_key_hex + ".ircache"));
      report_out.cache_path = candidate_cache_path;
      report_out.cache_key = match.artifact_key_hex;
      std::error_code ec;
      if (std::filesystem::is_regular_file(candidate_cache_path, ec) && !ec) {
        auto loaded = svpp::sim::LoadSimDesignCache(candidate_cache_path, match.artifact_key_hex);
        if (loaded.has_value()) {
          comp_out.design = std::move(*loaded);
          MaybeEmitIrMemoryStats(*comp_out.design);
          report_out.status = IrCacheStatus::kHit;
          report_out.used_binary_cache = true;
          EmitIrCacheVerboseNote(report_out, in, structured_output);
          return 0;
        }
        miss_reason = loaded.error().message;
      } else {
        miss_reason = fmt::format("IR cache '{}' not found", candidate_cache_path.string());
      }
    } else {
      miss_reason = std::move(match.miss_reason);
    }
  } else if (!manifest_res.has_value()) {
    miss_reason = manifest_res.error().message;
  } else {
    miss_reason = fmt::format("IR cache '{}' not found", candidate_cache_path.string());
  }

  if (in.require_ir_cache) {
    const auto err = svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("--require-ir-cache: IR cache miss for '{}': {}",
                                          candidate_cache_path.string(), miss_reason));
    PrintCliError(err, in.diag_opts, structured_output);
    return static_cast<int>(err.CliExitCode());
  }

  if (const int rc = finish_compile(); rc != 0) {
    return rc;
  }

  const std::string_view inelig = BinaryIrCacheIneligibilityReason(*comp_out.design);
  if (!inelig.empty()) {
    report_out.status = IrCacheStatus::kMissIneligible;
    report_out.used_binary_cache = false;
    report_out.reason = std::string(inelig);
    EmitIrCacheVerboseNote(report_out, in, structured_output);
    return 0;
  }

  auto built = BuildCliDepManifestAndArtifactKey(base_key, in, comp_out.resolved_dep_files);
  if (!built.has_value()) {
    report_out.status = IrCacheStatus::kMissSaveFailed;
    report_out.used_binary_cache = false;
    report_out.cache_path = candidate_cache_path;
    report_out.reason = built.error().message;
    EmitIrCacheVerboseNote(report_out, in, structured_output);
    return 0;
  }

  const std::filesystem::path save_cache_path =
      explicit_file_mode ? explicit_cache_path
                         : (*eff_cache_dir / (built->artifact_key_hex + ".ircache"));
  report_out.cache_path = save_cache_path;
  report_out.cache_key = built->artifact_key_hex;

  auto saved = SaveSimDesignCacheAtomic(*comp_out.design, save_cache_path, built->artifact_key_hex);
  if (!saved.has_value()) {
    report_out.status = IrCacheStatus::kMissSaveFailed;
    report_out.used_binary_cache = false;
    report_out.reason = saved.error().message;
    EmitIrCacheVerboseNote(report_out, in, structured_output);
    return 0;
  }

  if (auto put_st =
          cas.PutDepManifest(base_key, std::span<const uint8_t>(built->flatbuffer_bytes));
      !put_st.has_value()) {
    report_out.status = IrCacheStatus::kMissSaveFailed;
    report_out.used_binary_cache = false;
    report_out.reason = put_st.error().message;
    EmitIrCacheVerboseNote(report_out, in, structured_output);
    return 0;
  }

  report_out.status = IrCacheStatus::kMissSaved;
  report_out.used_binary_cache = false;
  report_out.reason = std::move(miss_reason);
  EmitIrCacheVerboseNote(report_out, in, structured_output);
  return 0;
}

std::string AnnotateJsonWithIrCache(std::string_view json_text, const CliIrCacheReport& report) {
  if (report.status == IrCacheStatus::kDisabled) {
    return std::string(json_text);
  }
  yyjson_doc* in_doc = yyjson_read(json_text.data(), json_text.size(), 0);
  if (in_doc == nullptr) {
    return std::string(json_text);
  }
  yyjson_mut_doc* mut_doc = yyjson_doc_mut_copy(in_doc, nullptr);
  yyjson_doc_free(in_doc);
  if (mut_doc == nullptr) {
    return std::string(json_text);
  }
  yyjson_mut_val* root = yyjson_mut_doc_get_root(mut_doc);
  if (root == nullptr || !yyjson_mut_is_obj(root)) {
    yyjson_mut_doc_free(mut_doc);
    return std::string(json_text);
  }
  yyjson_mut_obj_add_bool(mut_doc, root, "used_binary_cache", report.used_binary_cache);
  const std::string_view st = IrCacheStatusName(report.status);
  yyjson_mut_obj_add_strncpy(mut_doc, root, "ir_cache_status", st.data(), st.size());
  if (!report.cache_path.empty()) {
    const std::string p = report.cache_path.string();
    yyjson_mut_obj_add_strncpy(mut_doc, root, "ir_cache_path", p.data(), p.size());
  }
  if (!report.cache_key.empty()) {
    yyjson_mut_obj_add_strncpy(mut_doc, root, "ir_cache_key", report.cache_key.data(),
                               report.cache_key.size());
  }
  if (!report.reason.empty()) {
    yyjson_mut_obj_add_strncpy(mut_doc, root, "ir_cache_reason", report.reason.data(),
                               report.reason.size());
  }
  return WriteMut(mut_doc);
}

void PrintAnnotatedJsonLine(std::string_view json_text, const CliIrCacheReport& report) {
  CliPrintStdout(AnnotateJsonWithIrCache(json_text, report) + "\n");
}

std::string FormatRelocatableSimLauncherScript(const std::filesystem::path& launcher_path,
                                               const std::filesystem::path& exe_path,
                                               const std::filesystem::path& abs_snap_path) {
  auto shell_quote = [](std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4u);
    out.push_back('\'');
    for (char c : s) {
      if (c == '\'') {
        out.append("'\\''");
      } else {
        out.push_back(c);
      }
    }
    out.push_back('\'');
    return out;
  };
  const std::filesystem::path norm_snap = NormalizeIrCachePath(abs_snap_path);
  const std::filesystem::path norm_dir = NormalizeIrCachePath(launcher_path).parent_path();
  std::error_code rel_ec;
  std::filesystem::path rel_snap = std::filesystem::relative(norm_snap, norm_dir, rel_ec);
  if (rel_ec || rel_snap.empty()) {
    rel_snap.clear();
  }

  std::ostringstream oss;
#ifdef _WIN32
  auto ps_quote = [](std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4u);
    out.push_back('\'');
    for (char c : s) {
      if (c == '\'') {
        out.append("''");
      } else {
        out.push_back(c);
      }
    }
    out.push_back('\'');
    return out;
  };
  const std::string rel_s = rel_snap.string();
  if (svpp::base::ToLowerAscii(launcher_path.extension().string()) == ".ps1") {
    oss << "$Snap = "
        << (rel_s.empty() ? ps_quote(abs_snap_path.string())
                          : ("Join-Path $PSScriptRoot " + ps_quote(rel_s)))
        << "\r\nif (-not (Test-Path $Snap)) { $Snap = " << ps_quote(abs_snap_path.string())
        << " }\r\n& " << ps_quote(exe_path.string())
        << " simulate $Snap @args\r\nexit $LASTEXITCODE\r\n";
  } else {
    oss << "@echo off\r\nsetlocal\r\nset \"SNAP_PATH="
        << (rel_s.empty() ? abs_snap_path.string() : ("%~dp0" + rel_s)) << "\"\r\n"
        << "if not exist \"%SNAP_PATH%\" set \"SNAP_PATH=" << abs_snap_path.string() << "\"\r\n"
        << "\"" << exe_path.string() << "\" simulate \"%SNAP_PATH%\" %*\r\n";
  }
#else
  oss << "#!/bin/sh\n"
      << "# Generated by sv++ (2-step build wrapper)\n"
      << "SCRIPT_DIR=$(CDPATH= cd -- \"$(dirname -- \"$0\")\" && pwd -P)\n";
  if (!rel_snap.empty()) {
    oss << "SNAP_REL=" << shell_quote(rel_snap.string()) << "\n"
        << "SNAP_PATH=\"${SCRIPT_DIR}/${SNAP_REL}\"\n"
        << "if [ ! -f \"$SNAP_PATH\" ]; then\n"
        << "  SNAP_PATH=" << shell_quote(abs_snap_path.string()) << "\n"
        << "fi\n";
  } else {
    oss << "SNAP_PATH=" << shell_quote(abs_snap_path.string()) << "\n";
  }
  oss << "SVPP_EXE=" << shell_quote(exe_path.string()) << "\n"
      << "if [ -n \"${SVPP_BIN:-}\" ]; then\n"
      << "  SVPP_EXE=\"$SVPP_BIN\"\n"
      << "elif [ ! -x \"$SVPP_EXE\" ]; then\n"
      << "  SVPP_EXE=$(command -v svpp 2>/dev/null || command -v sv++ 2>/dev/null || "
         "printf '%s' \"$SVPP_EXE\")\n"
      << "fi\n"
      << "exec \"$SVPP_EXE\" simulate \"$SNAP_PATH\" \"$@\"\n";
#endif
  return oss.str();
}

}  // namespace svpp::cli
