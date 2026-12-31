/// @file cli_cov_uvm.hpp
/// @brief CLI helpers for RTL code coverage, unified UCIS export, and UVM/UVM-MS discovery
///        (`apps/svpp`).
///
/// Handles `--code-cov`, `--code-cov-json <path>`, `--ucis <path>`, `-uvm`, `-uvm-2020`,
/// `-uvm-ms`, and `-uvmhome <dir>`.

#pragma once

#include <fmt/format.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"
#include "cli_log.hpp"
#include "svpp/base/error.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/ucis_db.hpp"
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace svpp::cli {

struct CovUvmCliOptions {
  bool code_cov = false;
  std::optional<std::filesystem::path> code_cov_json_path;
  std::optional<std::filesystem::path> ucis_path;
  bool enable_uvm = false;
  bool enable_uvm_2020 = false;
  bool enable_uvm_ms = false;
  std::optional<std::filesystem::path> uvm_home;

  [[nodiscard]] bool NeedsCodeCoverage() const noexcept {
    return code_cov || code_cov_json_path.has_value() || ucis_path.has_value();
  }
};

[[nodiscard]] inline std::optional<std::filesystem::path> DiscoverUvmShareDir(
    const char* argv0, std::string_view subdir = "uvm") {
  std::error_code ec;
  std::vector<std::filesystem::path> candidates;
  if (const char* env_share = std::getenv("SVPP_SHARE_DIR");
      env_share != nullptr && env_share[0] != '\0') {
    const std::filesystem::path env_path(env_share);
    candidates.push_back(env_path / subdir);
    if (subdir == "uvm") {
      candidates.push_back(env_path);
    }
  }
  const auto cwd = std::filesystem::current_path(ec);
  if (!ec && !cwd.empty()) {
    candidates.emplace_back(cwd / "share" / subdir);
  }
  const std::filesystem::path bin = ResolveSelfExecutablePath(argv0);
  if (!bin.empty()) {
    auto dir = bin.parent_path();
    for (int depth = 0; depth < 6 && !dir.empty(); ++depth) {
      candidates.push_back(dir / "share" / "svpp" / subdir);
      candidates.push_back(dir / "share" / subdir);
      const auto parent = dir.parent_path();
      if (parent == dir) {
        break;
      }
      dir = parent;
    }
  }
#ifdef SVPP_SHARE_DIR
  candidates.emplace_back(std::filesystem::path(SVPP_SHARE_DIR) / subdir);
#endif
  const std::string_view probe_file = (subdir == "uvm-ms") ? "uvm_ms_pkg.sv" : "uvm_pkg.sv";
  for (const auto& c : candidates) {
    ec.clear();
    if (std::filesystem::exists(c / probe_file, ec) && !ec) {
      return c;
    }
  }
  return std::nullopt;
}

inline bool TryConsumeCovUvmOption(int argc, char** argv, int& i, CovUvmCliOptions& opts,
                                   svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  if (arg == "--code-cov") {
    opts.code_cov = true;
    return true;
  }
  if (arg == "--code-cov-json") {
    if (i + 1 >= argc) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '--code-cov-json'"));
      return true;
    }
    opts.code_cov_json_path = argv[++i];
    return true;
  }
  if (arg.starts_with("--code-cov-json=")) {
    const std::string_view val = arg.substr(16u);
    if (val.empty()) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '--code-cov-json'"));
      return true;
    }
    opts.code_cov_json_path = std::string(val);
    return true;
  }
  if (arg == "--ucis") {
    if (i + 1 >= argc) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '--ucis'"));
      return true;
    }
    opts.ucis_path = argv[++i];
    return true;
  }
  if (arg.starts_with("--ucis=")) {
    const std::string_view val = arg.substr(7u);
    if (val.empty()) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '--ucis'"));
      return true;
    }
    opts.ucis_path = std::string(val);
    return true;
  }
  if (arg == "-uvm" || arg == "--uvm" || arg == "--uvm=1.2") {
    opts.enable_uvm = true;
    opts.enable_uvm_2020 = false;
    return true;
  }
  if (arg == "-uvm-2020" || arg == "--uvm-2020" || arg == "--uvm=2020" || arg == "--uvm=1800.2") {
    opts.enable_uvm = true;
    opts.enable_uvm_2020 = true;
    return true;
  }
  if (arg == "-uvm-ms" || arg == "--uvm-ms") {
    opts.enable_uvm = true;
    opts.enable_uvm_ms = true;
    return true;
  }
  return false;
}

/// Returns true if an Accellera UVM Report Summary indicates any uncaught UVM_ERROR or UVM_FATAL,
/// or (when no report summary is present) if standalone runtime UVM_ERROR / UVM_FATAL lines appear.
[[nodiscard]] inline bool HasUvmReportErrors(std::string_view stdout_text) noexcept {
  auto trim_left = [](std::string_view s) noexcept -> std::string_view {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
      s.remove_prefix(1u);
    }
    return s;
  };
  auto trim_right = [](std::string_view s) noexcept -> std::string_view {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
      s.remove_suffix(1u);
    }
    return s;
  };
  auto parse_severity_count_line = [&](std::string_view line, bool& is_count_line,
                                       uint64_t& count_out) noexcept -> bool {
    is_count_line = false;
    count_out = 0;
    const std::string_view trimmed = trim_right(trim_left(line));
    std::string_view rest;
    if (trimmed.starts_with("UVM_ERROR")) {
      rest = trimmed.substr(9u);
    } else if (trimmed.starts_with("UVM_FATAL")) {
      rest = trimmed.substr(9u);
    } else {
      return false;
    }
    if (rest.empty() || (rest.front() != ' ' && rest.front() != '\t' && rest.front() != ':')) {
      return false;
    }
    const std::string_view after_ws = trim_left(rest);
    if (!after_ws.starts_with(':')) {
      return false;
    }
    const std::string_view digits = trim_left(after_ws.substr(1u));
    if (digits.empty()) {
      return false;
    }
    uint64_t val = 0;
    size_t idx = 0;
    while (idx < digits.size() && digits[idx] >= '0' && digits[idx] <= '9') {
      const uint64_t d = static_cast<uint64_t>(digits[idx] - '0');
      val = (val > (std::numeric_limits<uint64_t>::max() - d) / 10u)
                ? std::numeric_limits<uint64_t>::max()
                : (val * 10u + d);
      ++idx;
    }
    if (idx == 0u || idx != digits.size()) {
      return false;
    }
    is_count_line = true;
    count_out = val;
    return val > 0u;
  };

  const size_t hdr = stdout_text.rfind("--- UVM Report Summary ---");
  if (hdr != std::string_view::npos) {
    size_t pos = stdout_text.find('\n', hdr);
    if (pos == std::string_view::npos) {
      return false;
    }
    ++pos;
    while (pos <= stdout_text.size()) {
      const size_t nl = stdout_text.find('\n', pos);
      const std::string_view line = (nl == std::string_view::npos)
                                        ? stdout_text.substr(pos)
                                        : stdout_text.substr(pos, nl - pos);
      const std::string_view trimmed = trim_right(trim_left(line));
      if (trimmed.starts_with("** Report counts by id")) {
        break;
      }
      bool is_count = false;
      uint64_t count = 0;
      if (parse_severity_count_line(trimmed, is_count, count)) {
        return true;
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1u;
    }
    return false;
  }

  // No report summary present (e.g. early-terminated or timed-out run): scan line-by-line for
  // standalone runtime UVM_ERROR / UVM_FATAL report lines (excluding zero-count summary lines).
  size_t pos = 0;
  while (pos <= stdout_text.size()) {
    const size_t nl = stdout_text.find('\n', pos);
    const std::string_view line = (nl == std::string_view::npos)
                                      ? stdout_text.substr(pos)
                                      : stdout_text.substr(pos, nl - pos);
    const std::string_view trimmed = trim_right(trim_left(line));
    if (trimmed.starts_with("UVM_ERROR ") || trimmed.starts_with("UVM_FATAL ")) {
      bool is_count = false;
      uint64_t count = 0;
      if (parse_severity_count_line(trimmed, is_count, count)) {
        return true;
      }
      if (!is_count) {
        return true;
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1u;
  }
  return false;
}

inline svpp::Status PrepareUvmCompileInputs(const char* argv0, const CovUvmCliOptions& opts,
                                            svpp::frontend::CompileOptions& comp_opts,
                                            std::vector<std::filesystem::path>& files,
                                            bool sim_only = false) {
  bool already_listed = false;
  for (const auto& f : files) {
    if (f.filename() == "uvm_pkg.sv") {
      already_listed = true;
      break;
    }
  }
  const bool uses_uvm = opts.enable_uvm || opts.uvm_home.has_value() || already_listed;
  if (uses_uvm && !sim_only) {
    // Accellera UVM: use sv++'s built-in DPI-C HDL backdoor, cmdline, and POSIX regex bridges,
    // and enable CRV syntax parsing (rand/constraint/randomize) even without CRAVE.
    comp_opts.features.enable_crv = true;
  }
  if (!opts.enable_uvm && !opts.uvm_home.has_value()) {
    return svpp::OkStatus();
  }

  std::optional<std::filesystem::path> uvm_dir;
  if (opts.uvm_home.has_value()) {
    std::error_code ec;
    const std::filesystem::path& home = *opts.uvm_home;
    if (std::filesystem::exists(home / "uvm_pkg.sv", ec) && !ec) {
      uvm_dir = home;
    } else {
      ec.clear();
      if (std::filesystem::exists(home / "src" / "uvm_pkg.sv", ec) && !ec) {
        uvm_dir = home / "src";
      } else {
        return std::unexpected(svpp::Error::Make(
            svpp::ErrorCode::kIo,
            fmt::format("unable to locate uvm_pkg.sv under -uvmhome '{}'", home.string())));
      }
    }
    comp_opts.include_dirs.push_back(*uvm_dir);
    if (!already_listed) {
      files.insert(files.begin(), *uvm_dir / "uvm_pkg.sv");
    }
  } else if (!already_listed) {
    // Only inject built-in UVM headers + uvm_pkg.sv when the user did not supply their own
    // uvm_pkg.sv (avoids mixing UVM 1.2 and UVM 2020 headers).
    const std::string_view uvm_subdir = opts.enable_uvm_2020 ? "uvm2020" : "uvm";
    uvm_dir = DiscoverUvmShareDir(argv0, uvm_subdir);
    if (!uvm_dir.has_value()) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo,
          fmt::format("unable to locate built-in UVM package directory (share/{})", uvm_subdir)));
    }
    comp_opts.include_dirs.push_back(*uvm_dir);
    files.insert(files.begin(), *uvm_dir / "uvm_pkg.sv");
  }

  if (opts.enable_uvm_ms) {
    std::error_code ec;
    std::optional<std::filesystem::path> uvm_ms_dir;
    if (uvm_dir.has_value() &&
        std::filesystem::exists(uvm_dir->parent_path() / "uvm-ms" / "uvm_ms_pkg.sv", ec) && !ec) {
      uvm_ms_dir = uvm_dir->parent_path() / "uvm-ms";
    } else {
      uvm_ms_dir = DiscoverUvmShareDir(argv0, "uvm-ms");
    }
    if (!uvm_ms_dir.has_value()) {
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo,
                            "unable to locate built-in UVM-MS package directory (share/uvm-ms)"));
    }
    const std::filesystem::path vams_dir = uvm_ms_dir->parent_path() / "vams";
    ec.clear();
    if (std::filesystem::exists(vams_dir, ec) && !ec) {
      comp_opts.include_dirs.push_back(vams_dir);
    }
    comp_opts.include_dirs.push_back(*uvm_ms_dir);
    const std::filesystem::path ms_pkg = *uvm_ms_dir / "uvm_ms_pkg.sv";
    bool ms_listed = false;
    for (const auto& f : files) {
      if (f.filename() == "uvm_ms_pkg.sv") {
        ms_listed = true;
        break;
      }
    }
    if (!ms_listed) {
      // Insert immediately after `uvm_pkg.sv` so `uvm_ms_pkg` sees `uvm_pkg`.
      auto it = files.begin();
      for (; it != files.end(); ++it) {
        if (it->filename() == "uvm_pkg.sv") {
          ++it;
          break;
        }
      }
      files.insert(it, ms_pkg);
    }
  }
  return svpp::OkStatus();
}

inline svpp::Status EmitCodeCovAndUcisOutputs(
    const CovUvmCliOptions& opts, const svpp::sim::CodeCoverageCollector* code_cov,
    const svpp::sim::CoverageCollector* func_cov, const svpp::sim::Kernel& kernel,
    bool suppress_stdout, const svpp::sim::ExclusionSet* cm_hier_exclusions = nullptr) {
  if (!opts.NeedsCodeCoverage() || code_cov == nullptr) {
    return svpp::OkStatus();
  }
  auto rep = code_cov->BuildReport();
  if (cm_hier_exclusions != nullptr && !cm_hier_exclusions->rules.empty()) {
    svpp::sim::UnifiedCoverageDb tmp_db;
    tmp_db.code = std::move(rep);
    (void)svpp::sim::ApplyExclusions(tmp_db, *cm_hier_exclusions);
    rep = std::move(tmp_db.code);
  }

  if (opts.code_cov_json_path.has_value()) {
    SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(*opts.code_cov_json_path));
    std::ofstream jf(*opts.code_cov_json_path, std::ios::out | std::ios::trunc);
    if (!jf.is_open()) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo, fmt::format("failed to open '{}' for code coverage JSON",
                                            opts.code_cov_json_path->string())));
    }
    jf << svpp::sim::FormatCodeCoverageJson(rep) << '\n';
    jf.flush();
    if (!jf.good()) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo, fmt::format("failed to write code coverage JSON to '{}'",
                                            opts.code_cov_json_path->string())));
    }
  }

  if (opts.ucis_path.has_value()) {
    rep.SetRunContext(kernel.Design(), kernel.CurrentTime());
    const auto sva_stats = kernel.GetAssertionStats();
    if (!sva_stats.empty()) {
      svpp::sim::UnifiedCoverageDb db;
      db.code = rep;
#ifdef SVPP_HAS_FC4SC
      if (func_cov != nullptr) {
        db.functional = func_cov->BuildReport();
      }
#else
      (void)func_cov;
#endif
      svpp::sim::PopulateAssertionCoverageFromStats(db, sva_stats);
      SVPP_RETURN_IF_ERROR(svpp::sim::WriteUnifiedUcisXml(db, opts.ucis_path->string()));
    } else {
#ifdef SVPP_HAS_FC4SC
      SVPP_RETURN_IF_ERROR(
          svpp::fc4sc_adapter::SaveUnifiedUcis(func_cov, &rep, opts.ucis_path->string()));
#else
      (void)func_cov;
      SVPP_RETURN_IF_ERROR(
          svpp::sim::WriteCodeCoverageUcisXml(rep, opts.ucis_path->string(), nullptr));
#endif
    }
  }

  if (opts.code_cov && !suppress_stdout) {
    CliPrintStdout(svpp::sim::FormatCodeCoverageSummaryText(rep));
  }
  return svpp::OkStatus();
}

}  // namespace svpp::cli
