/// @file cli_build_stages.cpp
/// @brief Multi-stage build helpers: binary IR snapshot sidecars, executable simulation
///        launchers (`-o`), library setup file parsing, C/C++ DPI compilation, `-cm_hier`
///        coverage filtering, HTML coverage reports, KDB build output, and native AOT export
///        (`apps/svpp`).

#include "cli_build_stages.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include "sv/ir_rtl/lower.hpp"
#include "sv/kdb/kdb.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace svpp::cli {

namespace {

std::string ShellQuotePosix(std::string_view s) {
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
}

std::string EscapeHtml(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&':
        out.append("&amp;");
        break;
      case '<':
        out.append("&lt;");
        break;
      case '>':
        out.append("&gt;");
        break;
      case '"':
        out.append("&quot;");
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::optional<int32_t> ParseTimeUnitTokenExp(std::string_view raw) {
  const std::string low = svpp::base::ToLowerAscii(svpp::base::TrimAscii(raw));
  if (low == "s" || low == "1s") {
    return 0;
  }
  if (low == "ms" || low == "1ms") {
    return -3;
  }
  if (low == "us" || low == "1us") {
    return -6;
  }
  if (low == "ns" || low == "1ns") {
    return -9;
  }
  if (low == "ps" || low == "1ps") {
    return -12;
  }
  if (low == "fs" || low == "1fs") {
    return -15;
  }
  return std::nullopt;
}

std::string CornerToString(std::optional<svpp::ir::MtmCorner> corner) {
  if (!corner.has_value()) {
    return {};
  }
  switch (*corner) {
    case svpp::ir::MtmCorner::kMin:
      return "min";
    case svpp::ir::MtmCorner::kTyp:
      return "typ";
    case svpp::ir::MtmCorner::kMax:
      return "max";
  }
  return {};
}

std::optional<svpp::ir::MtmCorner> StringToCorner(std::string_view s) {
  if (s == "min") {
    return svpp::ir::MtmCorner::kMin;
  }
  if (s == "typ") {
    return svpp::ir::MtmCorner::kTyp;
  }
  if (s == "max") {
    return svpp::ir::MtmCorner::kMax;
  }
  return std::nullopt;
}

std::string XPropModeToString(svpp::sim::XPropMode m) {
  switch (m) {
    case svpp::sim::XPropMode::kOff:
      return "off";
    case svpp::sim::XPropMode::kTMerge:
      return "tmerge";
    case svpp::sim::XPropMode::kXMerge:
      return "xmerge";
  }
  return "off";
}

std::filesystem::path ResolveAbsPath(const std::filesystem::path& p) {
  std::error_code ec;
  const auto abs = std::filesystem::absolute(p, ec);
  return ec ? p : abs.lexically_normal();
}

std::optional<std::filesystem::path> FindSvDpiIncludeDir(std::string_view svpp_argv0) {
  std::vector<std::filesystem::path> candidates;
  const std::string argv0_str(svpp_argv0);
  const auto exe = ResolveSelfExecutablePath(argv0_str.c_str());
  if (!exe.empty()) {
    const auto bin_dir = exe.parent_path();
    candidates.push_back(bin_dir / "../include/svpp/dpi");
    candidates.push_back(bin_dir / "../share/svpp/include");
    candidates.push_back(bin_dir / "../../../libs/svpp_dpi/include/svpp/dpi");
    candidates.push_back(bin_dir / "../../../../libs/svpp_dpi/include/svpp/dpi");
  }
#ifdef SVPP_SHARE_DIR
  const std::filesystem::path share_dir(SVPP_SHARE_DIR);
  candidates.push_back(share_dir.parent_path() / "libs/svpp_dpi/include/svpp/dpi");
#endif
  for (const auto& dir : candidates) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(dir / "svdpi.h", ec) && !ec) {
      return ResolveAbsPath(dir);
    }
  }
  return std::nullopt;
}

}  // namespace

bool CanUseBinaryIrCache(const svpp::ir::SimDesign& design) noexcept {
  if (!design.classes.empty() || !design.constraint_classes.empty() ||
      !design.covergroups.empty() || !design.clockings.empty() || !design.assertions.empty()) {
    return false;
  }
  if (!design.gls.Empty() || !design.gate_switch.switches.empty() ||
      !design.gate_switch.pulls.empty() || !design.gate_switch.aliases.empty() ||
      !design.gate_switch.net_meta.empty() || !design.gate_switch.driver_meta.empty()) {
    return false;
  }
  for (const auto& sc : design.scopes) {
    if (sc.ip_protected || !sc.subprograms.empty()) {
      return false;
    }
  }
  for (const auto& sig : design.signals) {
    if (sig.hvl_kind != svpp::ir::HvlKind::kNone || sig.ip_protected || sig.enum_id.has_value()) {
      return false;
    }
  }
  for (const auto& proc : design.processes) {
    for (const auto& lm : proc.locals) {
      if (lm.enum_id.has_value()) {
        return false;
      }
    }
  }
  for (const auto& sub : design.subprograms) {
    if (sub.full_path.starts_with("UPF::")) {
      continue;
    }
    for (const auto& lm : sub.locals) {
      if (lm.enum_id.has_value()) {
        return false;
      }
    }
  }
  for (const auto& arr : design.arrays) {
    if (arr.ip_protected) {
      return false;
    }
  }
  return true;
}

std::filesystem::path BinaryIrCachePathForSnapshot(const std::filesystem::path& snap_path) {
  std::filesystem::path p = snap_path;
  p += ".ircache";
  return p;
}

svpp::Status SaveSnapshotWithBinaryCache(const svpp::frontend::ElaboratedSnapshot& snap,
                                         const std::filesystem::path& snap_path,
                                         bool* wrote_binary_cache_out) {
  if (wrote_binary_cache_out != nullptr) {
    *wrote_binary_cache_out = false;
  }
  SVPP_RETURN_IF_ERROR(svpp::frontend::SaveElaboratedSnapshot(snap, snap_path));
  const std::filesystem::path cache_path = BinaryIrCachePathForSnapshot(snap_path);
  if (CanUseBinaryIrCache(snap.design)) {
    const std::string fp = fmt::format("{:016x}", snap.design_hash);
    if (auto res = svpp::sim::SaveSimDesignCache(snap.design, cache_path, fp); res.has_value()) {
      if (wrote_binary_cache_out != nullptr) {
        *wrote_binary_cache_out = true;
      }
      return svpp::OkStatus();
    }
  }
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);
  return svpp::OkStatus();
}

svpp::Result<svpp::frontend::ElaboratedSnapshot> LoadSnapshotFast(
    const std::filesystem::path& snap_path, bool* used_binary_cache_out) {
  if (used_binary_cache_out != nullptr) {
    *used_binary_cache_out = false;
  }
  SVPP_ASSIGN_OR_RETURN(auto meta, svpp::frontend::LoadElaboratedSnapshotMetaOnly(snap_path));
  const std::filesystem::path cache_path = BinaryIrCachePathForSnapshot(snap_path);
  std::error_code ec;
  if (std::filesystem::is_regular_file(cache_path, ec) && !ec) {
    const std::string expected_fp = fmt::format("{:016x}", meta.design_hash);
    auto cached = svpp::sim::LoadSimDesignCache(cache_path, expected_fp);
    if (cached.has_value()) {
      const uint64_t actual_hash = svpp::frontend::ComputeSimDesignHash(*cached);
      if (meta.design_hash == 0u || actual_hash == meta.design_hash) {
        meta.design = std::move(*cached);
        meta.design_hash = actual_hash;
        if (used_binary_cache_out != nullptr) {
          *used_binary_cache_out = true;
        }
        return meta;
      }
    }
  }
  return svpp::frontend::LoadElaboratedSnapshot(snap_path);
}

void PopulateSnapshotRuntimeDefaults(const ParsedInputs& in, const CovUvmCliOptions& cov_uvm_opts,
                                     svpp::frontend::SnapshotRuntimeDefaults& out) {
  if (in.upf_path.has_value()) {
    out.upf_path = ResolveAbsPath(*in.upf_path);
  }
  out.sdf_specs.clear();
  for (const CliSdfSpec& sdf : in.sdf_specs) {
    out.sdf_specs.push_back(svpp::frontend::SnapshotRuntimeDefaults::SdfEntry{
        .path = ResolveAbsPath(sdf.path),
        .scope_path = sdf.scope_path,
        .corner = CornerToString(sdf.corner),
    });
  }
  out.sv_libs.clear();
  for (const auto& lib : in.sv_libs) {
    out.sv_libs.push_back(lib.has_parent_path() ? ResolveAbsPath(lib) : lib);
  }
  out.sv_roots.clear();
  for (const auto& root : in.sv_roots) {
    out.sv_roots.push_back(ResolveAbsPath(root));
  }
  if (in.xprop.mode != svpp::sim::XPropMode::kOff) {
    out.xprop_mode = XPropModeToString(in.xprop.mode);
  }
  out.enable_code_cov = in.compat_code_cov || cov_uvm_opts.code_cov;
  if (in.compat_cm_dir.has_value()) {
    out.cm_dir = ResolveAbsPath(ResolveCliPath(in.cli_cwd, *in.compat_cm_dir)).string();
  }
  if (in.compat_cm_name.has_value()) {
    out.cm_name = *in.compat_cm_name;
  }
  if (in.cm_hier_path.has_value()) {
    out.cm_hier_path = ResolveAbsPath(*in.cm_hier_path);
  }
}

void MergeSnapshotRuntimeDefaults(const svpp::frontend::SnapshotRuntimeDefaults& rd,
                                  ParsedInputs& in, CovUvmCliOptions& cov_uvm_opts) {
  if (!in.upf_path.has_value() && rd.upf_path.has_value()) {
    in.upf_path = rd.upf_path;
  }
  if (in.sdf_specs.empty() && !rd.sdf_specs.empty()) {
    for (const auto& se : rd.sdf_specs) {
      in.sdf_specs.push_back(CliSdfSpec{
          .path = se.path,
          .scope_path = se.scope_path,
          .corner = StringToCorner(se.corner),
      });
    }
  }
  for (const auto& root : rd.sv_roots) {
    if (std::ranges::find(in.sv_roots, root) == in.sv_roots.end()) {
      in.sv_roots.push_back(root);
    }
  }
  for (const auto& lib : rd.sv_libs) {
    if (std::ranges::find(in.sv_libs, lib) == in.sv_libs.end()) {
      in.sv_libs.push_back(lib);
    }
  }
  if (in.xprop.mode == svpp::sim::XPropMode::kOff && !rd.xprop_mode.empty()) {
    if (const auto parsed = svpp::sim::ParseXPropMode(rd.xprop_mode); parsed.has_value()) {
      in.xprop.mode = *parsed;
    }
  }
  if (rd.enable_code_cov) {
    in.compat_code_cov = true;
    cov_uvm_opts.code_cov = true;
  }
  if (!in.compat_cm_dir.has_value() && rd.cm_dir.has_value()) {
    in.compat_cm_dir = rd.cm_dir;
  }
  if (!in.compat_cm_name.has_value() && rd.cm_name.has_value()) {
    in.compat_cm_name = rd.cm_name;
  }
  if (!in.cm_hier_path.has_value() && rd.cm_hier_path.has_value()) {
    in.cm_hier_path = rd.cm_hier_path;
  }
}

svpp::Result<svpp::frontend::ElaboratedSnapshot> BuildSnapshotFromDirectCompile(
    const ParsedInputs& in, const CovUvmCliOptions& cov_uvm_opts,
    const svpp::ir::SimDesign& design) {
  svpp::frontend::ElaboratedSnapshot snap;
  if (!in.comp_opts.top_modules.empty()) {
    snap.top_modules = in.comp_opts.top_modules;
    snap.top_module = snap.top_modules.front();
  } else if (in.comp_opts.top_module.has_value()) {
    snap.top_module = *in.comp_opts.top_module;
    snap.top_modules.push_back(snap.top_module);
  } else {
    for (const auto& sc : design.scopes) {
      if (!sc.parent.IsValid()) {
        snap.top_modules.push_back(sc.module_name);
      }
    }
    if (!snap.top_modules.empty()) {
      snap.top_module = snap.top_modules.front();
    }
  }
  snap.effective_compile_opts = in.comp_opts;
  if (!snap.top_modules.empty()) {
    snap.effective_compile_opts.top_modules = snap.top_modules;
    snap.effective_compile_opts.top_module = snap.top_module;
  }
  snap.design_hash = svpp::frontend::ComputeSimDesignHash(design);
  snap.library_search_order = in.comp_opts.lib_search_order;
  PopulateSnapshotRuntimeDefaults(in, cov_uvm_opts, snap.runtime_defaults);

  for (const auto& f : in.files) {
    std::ifstream ifs(f, std::ios::binary);
    if (!ifs.is_open()) {
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo, fmt::format("failed to read '{}'", f.string())));
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string content = ss.str();
    const uint64_t h = svpp::base::Fnv1a64(content);
    snap.resolved_sources.push_back(svpp::frontend::ElaboratedSnapshot::ResolvedSourceEntry{
        .library = in.comp_opts.default_work_lib,
        .virtual_path = ResolveAbsPath(f).string(),
        .source_hash = h,
        .content = std::move(content),
    });
  }
  return snap;
}

svpp::Status EmitExecutableSimLauncher(const std::filesystem::path& launcher_path,
                                       std::string_view svpp_argv0,
                                       const std::filesystem::path& snapshot_path) {
  SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(launcher_path));
  const std::string argv0_str(svpp_argv0);
  const auto resolved = ResolveSelfExecutablePath(argv0_str.c_str());
  const std::filesystem::path exe_path =
      !resolved.empty() ? resolved : ResolveAbsPath(std::filesystem::path(argv0_str));
  const std::filesystem::path abs_snap = ResolveAbsPath(snapshot_path);

  std::ofstream ofs(launcher_path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kIo,
                          fmt::format("failed to create launcher '{}'", launcher_path.string())));
  }
#ifdef _WIN32
  ofs << "@echo off\r\n"
      << "\"" << exe_path.string() << "\" simulate \"" << abs_snap.string() << "\" %*\r\n";
#else
  ofs << "#!/bin/sh\n"
      << "# Generated by sv++ (2-step build wrapper)\n"
      << "exec " << ShellQuotePosix(exe_path.string()) << " simulate "
      << ShellQuotePosix(abs_snap.string()) << " \"$@\"\n";
#endif
  ofs.flush();
  if (!ofs.good()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed writing launcher '{}'", launcher_path.string())));
  }
  ofs.close();
#ifndef _WIN32
  if (::chmod(launcher_path.c_str(), 0755) != 0) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed chmod +x on '{}'", launcher_path.string())));
  }
#endif
  return svpp::OkStatus();
}

svpp::Result<LibrarySetupConfig> LoadLibrarySetupFile(const std::filesystem::path& path) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed to open library setup '{}'", path.string())));
  }
  LibrarySetupConfig cfg;
  cfg.source_path = ResolveAbsPath(path);
  const std::filesystem::path base_dir = cfg.source_path->parent_path();

  std::string line;
  while (std::getline(ifs, line)) {
    // Strip `--` and `#` comments.
    if (const size_t pos = line.find("--"); pos != std::string::npos) {
      line.erase(pos);
    }
    if (const size_t pos = line.find('#'); pos != std::string::npos) {
      line.erase(pos);
    }
    const std::string_view trimmed = svpp::base::TrimAscii(line);
    if (trimmed.empty()) {
      continue;
    }
    if (const size_t gt = trimmed.find('>'); gt != std::string_view::npos) {
      const std::string lhs =
          svpp::base::ToUpperAscii(svpp::base::TrimAscii(trimmed.substr(0, gt)));
      const std::string_view rhs = svpp::base::TrimAscii(trimmed.substr(gt + 1u));
      if (lhs == "WORK" && !rhs.empty()) {
        cfg.work_library = std::string(rhs);
      }
      continue;
    }
    if (const size_t colon = trimmed.find(':'); colon != std::string_view::npos) {
      const std::string_view lhs = svpp::base::TrimAscii(trimmed.substr(0, colon));
      const std::string_view rhs = svpp::base::TrimAscii(trimmed.substr(colon + 1u));
      if (!lhs.empty() && !rhs.empty()) {
        std::filesystem::path p(rhs);
        if (p.is_relative()) {
          p = (base_dir / p).lexically_normal();
        }
        cfg.library_paths.insert_or_assign(std::string(lhs), std::move(p));
      }
      continue;
    }
    if (const size_t eq = trimmed.find('='); eq != std::string_view::npos) {
      const std::string lhs =
          svpp::base::ToUpperAscii(svpp::base::TrimAscii(trimmed.substr(0, eq)));
      const std::string_view rhs = svpp::base::TrimAscii(trimmed.substr(eq + 1u));
      if (lhs == "TIMEBASE") {
        cfg.timebase_exp = ParseTimeUnitTokenExp(rhs);
      } else if (lhs == "TIME_RESOLUTION") {
        cfg.time_resolution_exp = ParseTimeUnitTokenExp(rhs);
      }
    }
  }
  return cfg;
}

svpp::Result<std::optional<LibrarySetupConfig>> DiscoverLibrarySetup(
    const std::optional<std::filesystem::path>& cli_cwd,
    const std::optional<std::filesystem::path>& explicit_setup_path) {
  if (explicit_setup_path.has_value()) {
    SVPP_ASSIGN_OR_RETURN(auto cfg, LoadLibrarySetupFile(*explicit_setup_path));
    return std::optional<LibrarySetupConfig>(std::move(cfg));
  }
  for (const char* env_name : {"SVPP_SIM_SETUP", "SYNOPSYS_SIM_SETUP"}) {
    if (const char* val = std::getenv(env_name); val != nullptr && val[0] != '\0') {
      const std::filesystem::path p = ResolveCliPath(cli_cwd, val);
      std::error_code ec;
      if (std::filesystem::is_regular_file(p, ec) && !ec) {
        SVPP_ASSIGN_OR_RETURN(auto cfg, LoadLibrarySetupFile(p));
        return std::optional<LibrarySetupConfig>(std::move(cfg));
      }
    }
  }
  const std::filesystem::path local_setup = ResolveCliPath(cli_cwd, "synopsys_sim.setup");
  std::error_code ec;
  if (std::filesystem::is_regular_file(local_setup, ec) && !ec) {
    SVPP_ASSIGN_OR_RETURN(auto cfg, LoadLibrarySetupFile(local_setup));
    return std::optional<LibrarySetupConfig>(std::move(cfg));
  }
  return std::optional<LibrarySetupConfig>(std::nullopt);
}

svpp::Result<std::filesystem::path> CompileUserDpiSources(
    const std::vector<std::filesystem::path>& c_sources, const std::vector<std::string>& c_flags,
    const std::vector<std::string>& ld_flags, const std::filesystem::path& build_dir,
    std::string_view svpp_argv0) {
  if (c_sources.empty()) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "no C/C++ sources to compile"));
  }
  std::error_code ec;
  std::filesystem::create_directories(build_dir, ec);
  if (ec) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed creating DPI build directory '{}': {}",
                                          build_dir.string(), ec.message())));
  }

  bool need_cxx = false;
  for (const auto& src : c_sources) {
    const std::string ext = svpp::base::ToLowerAscii(src.extension().string());
    if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c++") {
      need_cxx = true;
      break;
    }
  }

#ifdef __APPLE__
  const std::filesystem::path out_lib = ResolveAbsPath(build_dir / "libsvpp_dpi_user.dylib");
#elif defined(_WIN32)
  const std::filesystem::path out_lib = ResolveAbsPath(build_dir / "svpp_dpi_user.dll");
#else
  const std::filesystem::path out_lib = ResolveAbsPath(build_dir / "libsvpp_dpi_user.so");
#endif

  std::string cmd = need_cxx ? "c++" : "cc";
#ifdef __APPLE__
  cmd += " -dynamiclib -fPIC -undefined dynamic_lookup";
#else
  cmd += " -shared -fPIC";
#endif
  if (const auto inc = FindSvDpiIncludeDir(svpp_argv0); inc.has_value()) {
    cmd += " -I" + ShellQuotePosix(inc->string());
  }
  for (const std::string& f : c_flags) {
    cmd += " ";
    cmd += f;
  }
  for (const auto& src : c_sources) {
    cmd += " " + ShellQuotePosix(ResolveAbsPath(src).string());
  }
  cmd += " -o " + ShellQuotePosix(out_lib.string());
  for (const std::string& f : ld_flags) {
    cmd += " ";
    cmd += f;
  }

  const int rc = std::system(cmd.c_str());
  if (rc != 0) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kCompile,
                          fmt::format("DPI C/C++ compilation failed (exit {}): {}", rc, cmd)));
  }
  return out_lib;
}

svpp::Result<svpp::sim::ExclusionSet> ParseCmHierFile(const std::filesystem::path& path,
                                                      const svpp::ir::SimDesign& design) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed to open -cm_hier file '{}'", path.string())));
  }
  std::unordered_set<std::string> excluded_scopes;
  std::unordered_set<std::string> included_scopes;
  std::unordered_set<std::string> excluded_modules;
  std::unordered_set<std::string> included_modules;

  std::string line;
  while (std::getline(ifs, line)) {
    if (const size_t pos = line.find("//"); pos != std::string::npos) {
      line.erase(pos);
    }
    if (const size_t pos = line.find('#'); pos != std::string::npos) {
      line.erase(pos);
    }
    const std::string_view trimmed = svpp::base::TrimAscii(line);
    if (trimmed.empty()) {
      continue;
    }
    std::istringstream iss{std::string(trimmed)};
    std::string dir;
    std::string target;
    iss >> dir >> target;
    if (dir.empty() || target.empty()) {
      continue;
    }
    if (dir == "-tree" || dir == "-node") {
      excluded_scopes.insert(target);
      included_scopes.erase(target);
    } else if (dir == "+tree" || dir == "+node") {
      included_scopes.insert(target);
      excluded_scopes.erase(target);
    } else if (dir == "-module") {
      excluded_modules.insert(target);
      included_modules.erase(target);
    } else if (dir == "+module") {
      included_modules.insert(target);
      excluded_modules.erase(target);
    }
  }

  svpp::sim::ExclusionSet excl;
  uint32_t seq = 0u;
  for (const std::string& sc : excluded_scopes) {
    excl.rules.push_back(svpp::sim::ExclusionRule{
        .id = fmt::format("cm_hier_{}", ++seq),
        .kind = svpp::sim::ExclusionKind::kInstance,
        .scope = sc,
        .target = "*",
        .rationale = "Excluded via -cm_hier",
        .author = "cm_hier",
    });
  }
  for (const auto& sc : design.scopes) {
    if (excluded_modules.contains(sc.module_name) && !included_scopes.contains(sc.full_path) &&
        !included_modules.contains(sc.module_name)) {
      excl.rules.push_back(svpp::sim::ExclusionRule{
          .id = fmt::format("cm_hier_{}", ++seq),
          .kind = svpp::sim::ExclusionKind::kInstance,
          .scope = sc.full_path,
          .target = "*",
          .rationale = fmt::format("Module '{}' excluded via -cm_hier", sc.module_name),
          .author = "cm_hier",
      });
    }
  }
  return excl;
}

std::string FormatCoverageReportHtml(const svpp::sim::UnifiedCoverageDb& db) {
  std::ostringstream html;
  html << "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">\n"
       << "<title>SV++ Coverage Report - " << EscapeHtml(db.test_name) << "</title>\n"
       << "<style>body{font-family:system-ui,-apple-system,sans-serif;margin:2rem;color:#1e293b;"
       << "background:#f8fafc;}h1,h2{color:#0f172a;}table{border-collapse:collapse;width:100%;"
       << "margin:1rem 0;background:#fff;box-shadow:0 1px 2px rgba(0,0,0,.06);}th,td{"
       << "border:1px solid #e2e8f0;padding:.5rem .75rem;text-align:left;}th{background:#f1f5f9;}"
       << ".num{text-align:right;font-variant-numeric:tabular-nums;}</style></head><body>\n"
       << "<h1>SV++ Coverage Report</h1>\n"
       << "<p>Test: <strong>" << EscapeHtml(db.test_name) << "</strong></p>\n"
       << "<h2>Code Coverage Summary</h2>\n"
       << "<table><thead><tr><th>Metric</th><th class=\"num\">Covered</th>"
       << "<th class=\"num\">Total</th><th class=\"num\">Excluded</th>"
       << "<th class=\"num\">Percent</th></tr></thead><tbody>\n";
  auto row = [&](std::string_view label, const svpp::sim::CodeCovMetricSummary& m) {
    html << "<tr><td>" << EscapeHtml(label) << "</td><td class=\"num\">" << m.covered
         << "</td><td class=\"num\">" << m.total << "</td><td class=\"num\">" << m.excluded
         << "</td><td class=\"num\">" << fmt::format("{:.2f}%", m.pct) << "</td></tr>\n";
  };
  row("Line", db.code.line_summary);
  row("Branch", db.code.branch_summary);
  row("Condition", db.code.condition_summary);
  row("MC/DC", db.code.mcdc_summary);
  row("Toggle", db.code.toggle_summary);
  row("FSM State", db.code.fsm_state_summary);
  row("FSM Transition", db.code.fsm_transition_summary);
  html << "</tbody></table>\n";

  if (!db.code.modules.empty()) {
    html << "<h2>Per-Module Breakdown</h2>\n"
         << "<table><thead><tr><th>Module</th><th class=\"num\">Line</th>"
         << "<th class=\"num\">Branch</th><th class=\"num\">Toggle</th></tr></thead><tbody>\n";
    for (const auto& mod : db.code.modules) {
      html << "<tr><td>" << EscapeHtml(mod.module_name) << "</td><td class=\"num\">"
           << fmt::format("{:.2f}%", mod.line_summary.pct) << "</td><td class=\"num\">"
           << fmt::format("{:.2f}%", mod.branch_summary.pct) << "</td><td class=\"num\">"
           << fmt::format("{:.2f}%", mod.toggle_summary.pct) << "</td></tr>\n";
    }
    html << "</tbody></table>\n";
  }

  if (!db.functional.covergroups.empty()) {
    html << "<h2>Functional Coverage (" << fmt::format("{:.2f}%", db.functional.total_coverage_pct)
         << ")</h2>\n<table><thead><tr><th>Covergroup</th><th>Instance</th>"
         << "<th class=\"num\">Percent</th></tr></thead><tbody>\n";
    for (const auto& cg : db.functional.covergroups) {
      html << "<tr><td>" << EscapeHtml(cg.type_name) << "</td><td>" << EscapeHtml(cg.inst_name)
           << "</td><td class=\"num\">" << fmt::format("{:.2f}%", cg.inst_coverage_pct)
           << "</td></tr>\n";
    }
    html << "</tbody></table>\n";
  }
  html << "</body></html>\n";
  return html.str();
}

svpp::Status EmitKdbSnapshotFile(const ParsedInputs& in, const std::filesystem::path& kdb_out) {
  if (in.files.empty()) {
    return svpp::OkStatus();
  }
  SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(kdb_out));
  sv::syntax::SourceManager sources;
  for (const auto& inc : in.comp_opts.include_dirs) {
    sources.AddIncludeDir(inc);
  }
  std::vector<uint32_t> fids;
  for (const auto& path : in.files) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
      return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kIo,
                                               fmt::format("failed to open '{}'", path.string())));
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    fids.push_back(sources.AddBuffer(path.string(), ss.str()));
  }
  sv::DiagnosticBag diags;
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines = in.comp_opts.defines;
  if (in.comp_opts.max_macro_depth > 0u) {
    pp_opts.max_macro_depth = in.comp_opts.max_macro_depth;
  }
  pp_opts.max_macro_expansions = in.comp_opts.max_macro_expansions;
  pp_opts.max_expanded_bytes = in.comp_opts.max_expanded_bytes;
  pp_opts.vcs_compat_ops = in.comp_opts.vcs_compat_ops;
  pp_opts.edition_policy = in.comp_opts.edition_policy;
  pp_opts.edition_policy.default_edition = in.comp_opts.lrm_edition;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sources, pp_opts);
  auto toks = pp.PreprocessFiles(fids);
  if (!toks.has_value()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kCompile, toks.error().Format()));
  }
  sv::syntax::FeatureFlags pf = in.comp_opts.features;
  pf.edition = in.comp_opts.lrm_edition;
  pf.edition_policy = pp_opts.edition_policy;
  auto unit = sv::syntax::ParseTokens(*toks, pf, &sources, &diags);
  if (!unit.has_value()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kCompile, unit.error().Format()));
  }
  sv::sema::ElaborateOptions elab_opts;
  elab_opts.top_module = in.comp_opts.top_module;
  elab_opts.top_modules = in.comp_opts.top_modules;
  elab_opts.config_name = in.comp_opts.config_name;
  elab_opts.param_overrides = in.comp_opts.param_overrides;
  elab_opts.sources = &sources;
  elab_opts.diagnostics = &diags;
  auto design = sv::sema::Elaborate(*unit, elab_opts);
  if (!design.has_value()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kCompile, design.error().Format()));
  }
  auto nl = sv::ir_rtl::LowerToNetlist(*design, {}, &diags);
  if (!nl.has_value()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kCompile, nl.error().Format()));
  }
  sv::kdb::KdbSnapshot snap;
  snap.producer = fmt::format("sv++ {}", kSvppVersion);
  snap.netlist = std::move(*nl);
  auto st = sv::kdb::SaveKdbFile(snap, kdb_out);
  if (!st.has_value()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kIo, st.error().Format()));
  }
  return svpp::OkStatus();
}

svpp::Result<std::filesystem::path> EmitNativeCompiledModel(const svpp::ir::SimDesign& design,
                                                            const std::filesystem::path& out_dir) {
  svpp::sim::NativeCodegenOptions opts;
  opts.mode = svpp::sim::CanSpecializeDesignTwoState(design)
                  ? svpp::sim::NativeCodegenMode::kFused2State
                  : svpp::sim::NativeCodegenMode::kFused4State;
  SVPP_ASSIGN_OR_RETURN(auto arts, svpp::sim::EmitNativeFusedModel(design, out_dir, opts));
#ifdef __APPLE__
  const std::filesystem::path lib_out = out_dir / "libsvpp_native_model.dylib";
#elif defined(_WIN32)
  const std::filesystem::path lib_out = out_dir / "svpp_native_model.dll";
#else
  const std::filesystem::path lib_out = out_dir / "libsvpp_native_model.so";
#endif
  return svpp::sim::CompileNativeEmbedLibrary(arts, lib_out);
}

}  // namespace svpp::cli
