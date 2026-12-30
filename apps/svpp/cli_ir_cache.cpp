/// @file cli_ir_cache.cpp
/// @brief Direct-CLI binary `.ircache` v7 key computation, atomic persistence, load/save
///        orchestration, JSON telemetry annotation, and CLI flag parsing (`apps/svpp`).

#include "cli_ir_cache.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cli_compat.hpp"
#include "cli_log.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::cli {

void MaybeEmitIrMemoryStats(const svpp::ir::SimDesign& design);

namespace {

std::filesystem::path NormalizeCachePath(const std::filesystem::path& p) {
  std::error_code ec;
  const auto canon = std::filesystem::weakly_canonical(p, ec);
  if (!ec && !canon.empty()) {
    return canon;
  }
  ec.clear();
  const auto abs = std::filesystem::absolute(p, ec);
  return ec ? p.lexically_normal() : abs.lexically_normal();
}

void AppendU8(std::string& buf, uint8_t v) {
  buf.push_back(static_cast<char>(v));
}

void AppendU32(std::string& buf, uint32_t v) {
  for (int sh = 0; sh < 32; sh += 8) {
    buf.push_back(static_cast<char>((v >> sh) & 0xFFu));
  }
}

void AppendU64(std::string& buf, uint64_t v) {
  for (int sh = 0; sh < 64; sh += 8) {
    buf.push_back(static_cast<char>((v >> sh) & 0xFFu));
  }
}

void AppendI32(std::string& buf, int32_t v) {
  AppendU32(buf, static_cast<uint32_t>(v));
}

void AppendStr(std::string& buf, std::string_view s) {
  AppendU64(buf, static_cast<uint64_t>(s.size()));
  buf.append(s.data(), s.size());
}

void AppendOptStr(std::string& buf, const std::optional<std::string>& opt) {
  AppendU8(buf, opt.has_value() ? 1u : 0u);
  if (opt.has_value()) {
    AppendStr(buf, *opt);
  }
}

void AppendOptTimescale(std::string& buf, const std::optional<svpp::ir::TimescaleInfo>& ts) {
  AppendU8(buf, ts.has_value() ? 1u : 0u);
  if (ts.has_value()) {
    AppendI32(buf, ts->unit_exp);
    AppendI32(buf, ts->precision_exp);
  }
}

void AppendSortedMap(std::string& buf, const std::unordered_map<std::string, std::string>& m) {
  std::vector<std::pair<std::string_view, std::string_view>> entries;
  entries.reserve(m.size());
  for (const auto& [k, v] : m) {
    entries.emplace_back(k, v);
  }
  std::ranges::sort(entries);
  AppendU64(buf, static_cast<uint64_t>(entries.size()));
  for (const auto& [k, v] : entries) {
    AppendStr(buf, k);
    AppendStr(buf, v);
  }
}

svpp::Result<std::string> ReadFileBytes(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed to open '{}' for IR cache key", path.string())));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  if (ifs.bad()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed to read '{}' for IR cache key", path.string())));
  }
  return ss.str();
}

/// Extracts quoted/angle-bracketed `` `include `` targets while skipping `//` and `/* */` comments.
void ExtractIncludeTargets(std::string_view text, std::vector<std::string>& out) {
  size_t i = 0;
  const size_t n = text.size();
  while (i < n) {
    if (text[i] == '/' && i + 1u < n && text[i + 1u] == '/') {
      i += 2u;
      while (i < n && text[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (text[i] == '/' && i + 1u < n && text[i + 1u] == '*') {
      i += 2u;
      while (i + 1u < n && !(text[i] == '*' && text[i + 1u] == '/')) {
        ++i;
      }
      i = (i + 1u < n) ? (i + 2u) : n;
      continue;
    }
    if (text[i] == '"') {
      ++i;
      while (i < n && text[i] != '"') {
        if (text[i] == '\\' && i + 1u < n) {
          i += 2u;
        } else {
          ++i;
        }
      }
      if (i < n) {
        ++i;
      }
      continue;
    }
    constexpr std::string_view kInc = "`include";
    if (text[i] == '`' && i + kInc.size() <= n && text.substr(i, kInc.size()) == kInc) {
      size_t j = i + kInc.size();
      if (j < n && (std::isalnum(static_cast<unsigned char>(text[j])) != 0 || text[j] == '_')) {
        i = j;
        continue;
      }
      while (j < n && (text[j] == ' ' || text[j] == '\t' || text[j] == '\r')) {
        ++j;
      }
      if (j < n && (text[j] == '"' || text[j] == '<')) {
        const char close = (text[j] == '"') ? '"' : '>';
        const size_t start = ++j;
        while (j < n && text[j] != close && text[j] != '\n') {
          ++j;
        }
        if (j < n && text[j] == close && j > start) {
          out.emplace_back(text.substr(start, j - start));
          i = j + 1u;
          continue;
        }
      }
      i = j;
      continue;
    }
    ++i;
  }
}

std::optional<std::filesystem::path> ResolveIncludeFile(
    const std::filesystem::path& including_file, std::string_view target,
    const std::vector<std::filesystem::path>& include_dirs) {
  std::error_code ec;
  const std::filesystem::path rel(target);
  if (rel.is_absolute()) {
    if (std::filesystem::is_regular_file(rel, ec) && !ec) {
      return NormalizeCachePath(rel);
    }
    return std::nullopt;
  }
  const std::filesystem::path same_dir = including_file.parent_path() / rel;
  if (std::filesystem::is_regular_file(same_dir, ec) && !ec) {
    return NormalizeCachePath(same_dir);
  }
  for (const auto& dir : include_dirs) {
    ec.clear();
    const std::filesystem::path cand = dir / rel;
    if (std::filesystem::is_regular_file(cand, ec) && !ec) {
      return NormalizeCachePath(cand);
    }
  }
  return std::nullopt;
}

void HashTransitiveIncludes(const std::filesystem::path& source_file, std::string_view content,
                            const std::vector<std::filesystem::path>& include_dirs,
                            std::unordered_set<std::string>& visited, std::string& key_buf,
                            uint32_t depth) {
  constexpr uint32_t kMaxIncludeDepth = 64u;
  if (depth >= kMaxIncludeDepth) {
    return;
  }
  std::vector<std::string> targets;
  ExtractIncludeTargets(content, targets);
  for (const std::string& target : targets) {
    const auto resolved = ResolveIncludeFile(source_file, target, include_dirs);
    if (!resolved.has_value()) {
      continue;
    }
    const std::string norm = resolved->string();
    if (!visited.insert(norm).second) {
      continue;
    }
    auto bytes = ReadFileBytes(*resolved);
    if (!bytes.has_value()) {
      continue;
    }
    AppendStr(key_buf, "inc");
    AppendStr(key_buf, norm);
    AppendStr(key_buf, svpp::sim::ComputeSha256Hex(*bytes));
    HashTransitiveIncludes(*resolved, *bytes, include_dirs, visited, key_buf, depth + 1u);
  }
}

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

std::string_view BinaryIrCacheIneligibilityReason(const svpp::ir::SimDesign& design) noexcept {
  if (!design.gls.Empty()) {
    return "design contains GLS specify/timing IR features";
  }
  if (!design.gls.udp_defs.empty()) {
    return "design contains user-defined primitive (UDP) IR features";
  }
  if (design.gate_switch.HasActiveFeatures()) {
    return "design contains gate/switch-level IR features";
  }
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

svpp::Result<std::string> ComputeDirectCliIrCacheKey(const ParsedInputs& in) {
  std::string key_buf;
  key_buf.reserve(4096u);
  AppendStr(key_buf, "svpp.cli.ir_cache.key/v1");
  AppendU32(key_buf, kCliIrCacheSchemaVersion);

  std::vector<std::filesystem::path> norm_incdirs;
  norm_incdirs.reserve(in.comp_opts.include_dirs.size());
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.include_dirs.size()));
  for (const auto& inc : in.comp_opts.include_dirs) {
    const auto norm = NormalizeCachePath(inc);
    AppendStr(key_buf, norm.string());
    norm_incdirs.push_back(norm);
  }

  std::unordered_set<std::string> visited_includes;
  AppendU64(key_buf, static_cast<uint64_t>(in.files.size()));
  for (const auto& f : in.files) {
    const auto norm = NormalizeCachePath(f);
    SVPP_ASSIGN_OR_RETURN(const std::string bytes, ReadFileBytes(norm));
    AppendStr(key_buf, norm.string());
    AppendStr(key_buf, svpp::sim::ComputeSha256Hex(bytes));
    HashTransitiveIncludes(norm, bytes, norm_incdirs, visited_includes, key_buf, 0u);
  }

  AppendStr(key_buf, "libfiles");
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.lib_files.size()));
  for (const auto& p : in.comp_opts.lib_files) {
    const auto norm = NormalizeCachePath(p);
    SVPP_ASSIGN_OR_RETURN(const std::string bytes, ReadFileBytes(norm));
    AppendStr(key_buf, norm.string());
    AppendStr(key_buf, svpp::sim::ComputeSha256Hex(bytes));
    HashTransitiveIncludes(norm, bytes, norm_incdirs, visited_includes, key_buf, 0u);
  }

  std::vector<std::string> eff_lib_exts;
  if (in.comp_opts.lib_exts.empty()) {
    eff_lib_exts = {".sv", ".v", ".vg", ""};
  } else {
    eff_lib_exts.reserve(in.comp_opts.lib_exts.size());
    for (const auto& e : in.comp_opts.lib_exts) {
      eff_lib_exts.push_back((!e.empty() && e.front() != '.') ? ("." + e) : e);
    }
  }
  auto matches_lib_ext = [&](std::string_view fname) -> bool {
    for (const std::string& ext : eff_lib_exts) {
      if (ext.empty()) {
        if (fname.find('.') == std::string_view::npos) {
          return true;
        }
      } else if (fname.ends_with(ext)) {
        return true;
      }
    }
    return false;
  };

  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.lib_dirs.size()));
  for (const auto& d : in.comp_opts.lib_dirs) {
    const auto norm_dir = NormalizeCachePath(d);
    AppendStr(key_buf, norm_dir.string());
    std::vector<std::filesystem::path> dir_files;
    std::error_code dir_ec;
    if (std::filesystem::is_directory(norm_dir, dir_ec) && !dir_ec) {
      for (std::filesystem::directory_iterator it(norm_dir, dir_ec), end; !dir_ec && it != end;
           it.increment(dir_ec)) {
        std::error_code f_ec;
        if (!it->is_regular_file(f_ec) || f_ec) {
          continue;
        }
        const std::string fname = it->path().filename().string();
        if (matches_lib_ext(fname)) {
          dir_files.push_back(NormalizeCachePath(it->path()));
        }
      }
    }
    std::ranges::sort(dir_files);
    AppendU64(key_buf, static_cast<uint64_t>(dir_files.size()));
    for (const auto& lf : dir_files) {
      SVPP_ASSIGN_OR_RETURN(const std::string bytes, ReadFileBytes(lf));
      AppendStr(key_buf, lf.string());
      AppendStr(key_buf, svpp::sim::ComputeSha256Hex(bytes));
      HashTransitiveIncludes(lf, bytes, norm_incdirs, visited_includes, key_buf, 0u);
    }
  }
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.lib_exts.size()));
  for (const auto& ext : in.comp_opts.lib_exts) {
    AppendStr(key_buf, ext);
  }
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.lib_search_order.size()));
  for (const auto& lib : in.comp_opts.lib_search_order) {
    AppendStr(key_buf, lib);
  }
  AppendStr(key_buf, in.comp_opts.default_work_lib);

  AppendSortedMap(key_buf, in.comp_opts.defines);
  AppendSortedMap(key_buf, in.comp_opts.param_overrides);
  AppendOptStr(key_buf, in.comp_opts.top_module);
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.top_modules.size()));
  for (const auto& tm : in.comp_opts.top_modules) {
    AppendStr(key_buf, tm);
  }
  AppendOptStr(key_buf, in.comp_opts.config_name);
  AppendOptTimescale(key_buf, in.comp_opts.timescale_override);
  AppendOptTimescale(key_buf, in.comp_opts.override_timescale);

  AppendU8(key_buf, static_cast<uint8_t>(in.comp_opts.cu_mode));
  AppendU8(key_buf, static_cast<uint8_t>(in.comp_opts.lrm_edition));
  AppendU32(key_buf, static_cast<uint32_t>(in.comp_opts.edition_policy.enabled_editions));
  AppendU8(key_buf, static_cast<uint8_t>(in.comp_opts.edition_policy.default_edition));
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.edition_policy.disabled_features));
  AppendU8(key_buf, in.comp_opts.features.enable_crv ? 1u : 0u);
  AppendU8(key_buf, in.comp_opts.features.enable_coverage ? 1u : 0u);
  AppendU8(key_buf, static_cast<uint8_t>(in.comp_opts.features.edition));
  AppendU32(key_buf, static_cast<uint32_t>(in.comp_opts.features.edition_policy.enabled_editions));
  AppendU8(key_buf, static_cast<uint8_t>(in.comp_opts.features.edition_policy.default_edition));
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.features.edition_policy.disabled_features));

  AppendU32(key_buf, in.comp_opts.max_macro_depth);
  AppendU64(key_buf, in.comp_opts.max_macro_expansions);
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.max_expanded_bytes));
  AppendU8(key_buf, in.comp_opts.vcs_compat_ops ? 1u : 0u);
  AppendU8(key_buf, in.comp_opts.allow_no_modules ? 1u : 0u);
  AppendU8(key_buf, in.comp_opts.preserve_port_signals ? 1u : 0u);
  AppendU8(key_buf, in.comp_opts.diag_filter.warnings_as_errors ? 1u : 0u);
  AppendU8(key_buf, in.comp_opts.diag_filter.strict_ieee ? 1u : 0u);
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.diag_filter.rules.size()));
  for (const auto& r : in.comp_opts.diag_filter.rules) {
    AppendU8(key_buf, static_cast<uint8_t>(r.action));
    AppendStr(key_buf, r.target);
  }
  AppendU8(key_buf, in.comp_opts.enable_inline_waivers ? 1u : 0u);
  AppendU64(key_buf, static_cast<uint64_t>(in.comp_opts.waiver_files.size()));
  for (const auto& wf : in.comp_opts.waiver_files) {
    const auto norm = NormalizeCachePath(wf);
    AppendStr(key_buf, norm.string());
    if (auto bytes = ReadFileBytes(norm); bytes.has_value()) {
      AppendU8(key_buf, 1u);
      AppendStr(key_buf, svpp::sim::ComputeSha256Hex(*bytes));
    } else {
      AppendU8(key_buf, 0u);
    }
  }
  return svpp::sim::ComputeSha256Hex(key_buf);
}

svpp::Result<svpp::sim::IrCacheMetadata> SaveSimDesignCacheAtomic(
    const svpp::ir::SimDesign& design, const std::filesystem::path& cache_path,
    std::string_view source_fingerprint) {
  SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(cache_path));
  static std::atomic<uint64_t> tmp_seq{0u};
  const uint64_t seq = tmp_seq.fetch_add(1u, std::memory_order_relaxed);
#ifdef _WIN32
  const auto pid = static_cast<uint64_t>(::_getpid());
#else
  const auto pid = static_cast<uint64_t>(::getpid());
#endif
  std::filesystem::path tmp_path = cache_path;
  tmp_path += fmt::format(".tmp.{}.{}", pid, seq);

  auto saved = svpp::sim::SaveSimDesignCache(design, tmp_path, source_fingerprint);
  if (!saved.has_value()) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    return std::unexpected(std::move(saved).error());
  }
  std::error_code ec;
  std::filesystem::rename(tmp_path, cache_path, ec);
#ifdef _WIN32
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(cache_path, rm_ec);
    ec.clear();
    std::filesystem::rename(tmp_path, cache_path, ec);
  }
#endif
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed atomically installing IR cache '{}': {}",
                                          cache_path.string(), ec.message())));
  }
  return *saved;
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
    CliPrintStderr(fmt::format("[sv++ ir-cache] warning: failed to save '{}': {}\n",
                               report.cache_path.string(), report.reason));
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
  const bool cache_enabled = in.ir_cache_path.has_value() || in.ir_cache_dir.has_value();
  if (in.require_ir_cache && !cache_enabled) {
    const auto err =
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                          "--require-ir-cache requires --ir-cache <path> or --ir-cache-dir <dir>");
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

  if (!in.comp_opts.libmap_files.empty()) {
    constexpr std::string_view kLibmapReason =
        "direct-CLI IR cache bypasses -libmap library map inputs";
    if (in.require_ir_cache) {
      const auto err = svpp::Error::Make(svpp::ErrorCode::kIo,
                                         fmt::format("--require-ir-cache: {}", kLibmapReason));
      PrintCliError(err, in.diag_opts, structured_output);
      return static_cast<int>(err.CliExitCode());
    }
    if (const int rc = finish_compile(); rc != 0) {
      return rc;
    }
    report_out.status = IrCacheStatus::kMissIneligible;
    report_out.used_binary_cache = false;
    report_out.reason = std::string(kLibmapReason);
    EmitIrCacheVerboseNote(report_out, in, structured_output);
    return 0;
  }

  auto key_res = ComputeDirectCliIrCacheKey(in);
  if (!key_res.has_value()) {
    if (in.require_ir_cache) {
      PrintCliError(key_res.error(), in.diag_opts, structured_output);
      return static_cast<int>(key_res.error().CliExitCode());
    }
    return finish_compile();
  }

  const std::filesystem::path cache_path =
      in.ir_cache_path.has_value()
          ? ResolveCliPath(in.cli_cwd, in.ir_cache_path->string())
          : (ResolveCliPath(in.cli_cwd, in.ir_cache_dir->string()) / (*key_res + ".ircache"));
  report_out.cache_path = cache_path;
  report_out.cache_key = *key_res;

  std::string miss_reason;
  std::error_code ec;
  if (std::filesystem::is_regular_file(cache_path, ec) && !ec) {
    auto loaded = svpp::sim::LoadSimDesignCache(cache_path, *key_res);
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
    miss_reason = fmt::format("IR cache '{}' not found", cache_path.string());
  }

  if (in.require_ir_cache) {
    const auto err = svpp::Error::Make(svpp::ErrorCode::kIo,
                                       fmt::format("--require-ir-cache: IR cache miss for '{}': {}",
                                                   cache_path.string(), miss_reason));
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

  auto saved = SaveSimDesignCacheAtomic(*comp_out.design, cache_path, *key_res);
  if (saved.has_value()) {
    report_out.status = IrCacheStatus::kMissSaved;
    report_out.used_binary_cache = false;
    report_out.reason = std::move(miss_reason);
  } else {
    report_out.status = IrCacheStatus::kMissSaveFailed;
    report_out.used_binary_cache = false;
    report_out.reason = saved.error().message;
  }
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
  const std::filesystem::path norm_snap = NormalizeCachePath(abs_snap_path);
  const std::filesystem::path norm_dir = NormalizeCachePath(launcher_path).parent_path();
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
