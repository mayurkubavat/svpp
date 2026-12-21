/// @file cli_cov_uvm.hpp
/// @brief CLI helpers for RTL code coverage, unified UCIS export, and UVM/UVM-MS discovery
///        (`apps/svpp`).
///
/// Handles `--code-cov`, `--code-cov-json <path>`, `--ucis <path>`, `-uvm`, `-uvm-2020`,
/// `-uvm-ms`, and `+UVM_*` plusarg forwarding into `sim::RunOptions::plusargs`.

#pragma once

#include <fmt/format.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/kernel.hpp"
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
  std::filesystem::path bin;
#ifdef __linux__
  if (std::filesystem::exists("/proc/self/exe", ec) && !ec) {
    bin = std::filesystem::weakly_canonical("/proc/self/exe", ec);
  }
#endif
  if (bin.empty() && argv0 != nullptr && argv0[0] != '\0') {
    bin = std::filesystem::weakly_canonical(argv0, ec);
  }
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
  for (const auto& c : candidates) {
    ec.clear();
    if (std::filesystem::exists(c / "uvm_pkg.sv", ec) && !ec) {
      return c;
    }
  }
  return std::nullopt;
}

inline bool TryConsumeCovUvmOption(int argc, char** argv, int& i, CovUvmCliOptions& opts,
                                   svpp::sim::RunOptions& run_opts, svpp::Status& err_out) {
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
    opts.code_cov_json_path = std::string(arg.substr(16));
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
    opts.ucis_path = std::string(arg.substr(7));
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
  if (arg.starts_with("+UVM_") || arg.starts_with("+uvm_")) {
    run_opts.plusargs.emplace_back(arg.substr(1));
    return true;
  }
  return false;
}

/// Returns true if an Accellera UVM Report Summary indicates any uncaught UVM_ERROR or UVM_FATAL.
[[nodiscard]] inline bool HasUvmReportErrors(std::string_view stdout_text) noexcept {
  const size_t hdr = stdout_text.rfind("--- UVM Report Summary ---");
  if (hdr == std::string_view::npos) {
    return false;
  }
  const std::string_view tail = stdout_text.substr(hdr);
  auto has_nonzero_count = [&](std::string_view label) -> bool {
    const size_t pos = tail.find(label);
    if (pos == std::string_view::npos) {
      return false;
    }
    size_t p = pos + label.size();
    while (p < tail.size() && (tail[p] == ' ' || tail[p] == '\t' || tail[p] == ':')) {
      ++p;
    }
    uint64_t count = 0;
    while (p < tail.size() && tail[p] >= '0' && tail[p] <= '9') {
      count = count * 10u + static_cast<uint64_t>(tail[p] - '0');
      ++p;
    }
    return count > 0u;
  };
  return has_nonzero_count("UVM_ERROR") || has_nonzero_count("UVM_FATAL");
}

inline svpp::Status PrepareUvmCompileInputs(const char* argv0, const CovUvmCliOptions& opts,
                                            svpp::frontend::CompileOptions& comp_opts,
                                            std::vector<std::filesystem::path>& files) {
  if (!opts.enable_uvm) {
    return svpp::OkStatus();
  }
  const std::string_view uvm_subdir = opts.enable_uvm_2020 ? "uvm2020" : "uvm";
  const auto uvm_dir = DiscoverUvmShareDir(argv0, uvm_subdir);
  if (!uvm_dir.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo,
        fmt::format("unable to locate built-in UVM package directory (share/{})", uvm_subdir)));
  }
  comp_opts.include_dirs.push_back(*uvm_dir);
  // Accellera UVM 1.2: use pure-SV HDL backdoor and sv++'s built-in DPI-C cmdline + POSIX regex
  // bridges, and enable CRV syntax parsing (rand/constraint/randomize) even without CRAVE.
  comp_opts.features.enable_crv = true;
  comp_opts.defines.emplace("UVM_HDL_NO_DPI", "1");
  const std::filesystem::path pkg_file = *uvm_dir / "uvm_pkg.sv";
  bool already_listed = false;
  for (const auto& f : files) {
    if (f.filename() == "uvm_pkg.sv") {
      already_listed = true;
      break;
    }
  }
  if (!already_listed) {
    files.insert(files.begin(), pkg_file);
  }
  if (opts.enable_uvm_ms) {
    const std::filesystem::path uvm_ms_dir = uvm_dir->parent_path() / "uvm-ms";
    const std::filesystem::path vams_dir = uvm_dir->parent_path() / "vams";
    std::error_code ec;
    if (std::filesystem::exists(vams_dir, ec) && !ec) {
      comp_opts.include_dirs.push_back(vams_dir);
    }
    if (!std::filesystem::exists(uvm_ms_dir / "uvm_ms_pkg.sv", ec) || ec) {
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo,
                            "unable to locate built-in UVM-MS package directory (share/uvm-ms)"));
    }
    comp_opts.include_dirs.push_back(uvm_ms_dir);
    const std::filesystem::path ms_pkg = uvm_ms_dir / "uvm_ms_pkg.sv";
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

inline svpp::Status EmitCodeCovAndUcisOutputs(const CovUvmCliOptions& opts,
                                              const svpp::sim::CodeCoverageCollector* code_cov,
                                              const svpp::sim::CoverageCollector* func_cov,
                                              const svpp::sim::Kernel& kernel,
                                              bool suppress_stdout) {
  if (!opts.NeedsCodeCoverage() || code_cov == nullptr) {
    return svpp::OkStatus();
  }
  auto rep = code_cov->BuildReport();

  if (opts.code_cov_json_path.has_value()) {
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
#ifdef SVPP_HAS_FC4SC
    SVPP_RETURN_IF_ERROR(
        svpp::fc4sc_adapter::SaveUnifiedUcis(func_cov, &rep, opts.ucis_path->string()));
#else
    (void)func_cov;
    SVPP_RETURN_IF_ERROR(
        svpp::sim::WriteCodeCoverageUcisXml(rep, opts.ucis_path->string(), nullptr));
#endif
  }

  if (opts.code_cov && !suppress_stdout) {
    fmt::print("{}", svpp::sim::FormatCodeCoverageSummaryText(rep));
  }
  return svpp::OkStatus();
}

}  // namespace svpp::cli
