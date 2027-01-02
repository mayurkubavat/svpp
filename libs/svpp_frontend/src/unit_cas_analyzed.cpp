/// @file unit_cas_analyzed.cpp
/// @brief Analyzed `.svdb` v3 unit key derivation, directive classification, and
///        `ScopedAnalyzedSvdbRegistry` hydration for `ElaborateFromLibraries`.

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "diag_setup.hpp"
#include "sv/db/svdb.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/cache/cas_store.hpp"
#include "unit_cas_bridge.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace svpp::frontend::detail {
namespace {

thread_local const std::vector<std::optional<PrebuiltUnitSvdb>>* g_analyzed_svdb_registry =
    nullptr;

[[nodiscard]] uint64_t CurrentPid() noexcept {
#ifdef _WIN32
  return static_cast<uint64_t>(::_getpid());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

[[nodiscard]] uint64_t SplitMix64(uint64_t x) noexcept {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27u)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31u);
}

[[nodiscard]] uint64_t LocalEntropySeed() noexcept {
  static const uint64_t kSeed = []() noexcept -> uint64_t {
    uint64_t e = SplitMix64(CurrentPid());
    const auto steady_ns = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto sys_ns = std::chrono::system_clock::now().time_since_epoch().count();
    e ^= SplitMix64(static_cast<uint64_t>(steady_ns));
    e ^= SplitMix64(static_cast<uint64_t>(sys_ns));
    static const uint8_t kModuleAnchor = 0u;
    const auto stack_addr = reinterpret_cast<uintptr_t>(&e);
    const auto module_addr = reinterpret_cast<uintptr_t>(&kModuleAnchor);
    e ^= SplitMix64(static_cast<uint64_t>(stack_addr) ^ static_cast<uint64_t>(module_addr));
#ifdef __APPLE__
    uint64_t os_rand = 0u;
    ::arc4random_buf(&os_rand, sizeof(os_rand));
    e ^= SplitMix64(os_rand);
#endif
    return e;
  }();
  return kSeed;
}

[[nodiscard]] std::optional<std::string> ReadFileBytesForWaiver(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs.is_open()) {
    return std::nullopt;
  }
  ifs.seekg(0, std::ios::end);
  const std::streampos end_pos = ifs.tellg();
  std::string text;
  if (ifs.good() && end_pos > 0) {
    text.resize(static_cast<size_t>(end_pos));
    ifs.seekg(0, std::ios::beg);
    if (ifs.read(text.data(), static_cast<std::streamsize>(text.size())) || ifs.eof()) {
      text.resize(static_cast<size_t>(ifs.gcount()));
      return text;
    }
  }
  return std::string{};
}

[[nodiscard]] uint64_t HashU64Fnv(uint64_t h, uint64_t v) noexcept {
  uint8_t buf[8]{};
  for (size_t i = 0u; i < 8u; ++i) {
    buf[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
  }
  return svpp::base::Fnv1a64(std::span<const uint8_t>(buf, 8u), h);
}

}  // namespace

bool SyncInlineWaiversWithExtras(CompileResult& result, const CompileOptions& options,
                                 InlineWaiverScannerState* inline_scanner,
                                 std::span<const std::string> extra_included_waiver_files) {
  if (!options.enable_inline_waivers) {
    return true;
  }
  std::shared_ptr<InlineWaiverTable> target_table;
  if (inline_scanner != nullptr) {
    inline_scanner->Sync(*result.sources, result.diagnostics);
    target_table = inline_scanner->table;
  } else {
    InlineWaiverScannerState fallback;
    fallback.Sync(*result.sources, result.diagnostics);
    target_table = fallback.table;
  }
  if (extra_included_waiver_files.empty()) {
    return true;
  }
  if (target_table == nullptr) {
    target_table = std::make_shared<InlineWaiverTable>();
  }
  for (const std::string& inc_path : extra_included_waiver_files) {
    auto text = ReadFileBytesForWaiver(std::filesystem::path(inc_path));
    if (!text.has_value()) {
      return false;
    }
    ScanInlineWaivers(inc_path, *text, *target_table);
  }
  if (inline_scanner != nullptr) {
    inline_scanner->table = target_table;
  }
  result.diagnostics.SetInlineWaivers(target_table);
  return true;
}

std::string CanonicalizeCachePath(std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  const std::filesystem::path p(raw);
  std::error_code ec;
  if (std::filesystem::exists(p, ec) && !ec) {
    const std::filesystem::path canon = std::filesystem::weakly_canonical(p, ec);
    if (!ec && !canon.empty()) {
      return canon.lexically_normal().string();
    }
  }
  return p.lexically_normal().string();
}

Status WriteAtomicBinaryFile(const std::filesystem::path& target, std::span<const uint8_t> data) {
  SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(target));
  static std::atomic<uint64_t> counter{0u};
  const uint64_t seq = counter.fetch_add(1u, std::memory_order_relaxed);
  const uint64_t nonce = SplitMix64(LocalEntropySeed() ^ seq);
  const std::filesystem::path tmp_path(
      fmt::format("{}.tmp.{}.{:016x}.{}", target.string(), CurrentPid(), nonce, seq));

  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to create temp file '{}'", tmp_path.string())));
    }
    if (!data.empty()) {
      ofs.write(reinterpret_cast<const char*>(data.data()),
                static_cast<std::streamsize>(data.size()));
    }
    ofs.flush();
    const bool write_ok = ofs.good();
    ofs.close();
    if (!write_ok || !ofs.good()) {
      std::error_code rm_ec;
      (void)std::filesystem::remove(tmp_path, rm_ec);
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed writing temp file '{}'", tmp_path.string())));
    }
  }
  std::error_code rename_ec;
  std::filesystem::rename(tmp_path, target, rename_ec);
  if (rename_ec) {
    std::error_code rm_ec;
    (void)std::filesystem::remove(tmp_path, rm_ec);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed publishing '{}': {}", target.string(),
                                                rename_ec.message())));
  }
  return OkStatus();
}

ScopedAnalyzedSvdbRegistry::ScopedAnalyzedSvdbRegistry(
    const std::vector<std::optional<PrebuiltUnitSvdb>>* entries) noexcept
    : prev_(g_analyzed_svdb_registry) {
  g_analyzed_svdb_registry = entries;
}

ScopedAnalyzedSvdbRegistry::~ScopedAnalyzedSvdbRegistry() noexcept {
  g_analyzed_svdb_registry = prev_;
}

uint64_t HashAnalyzePreprocessUnit(const lang::PreprocessOutput& pp) noexcept {
  uint64_t h = svpp::base::kFnv1a64OffsetBasis;
  for (const lang::Token& tok : pp.tokens) {
    h = HashU64Fnv(h, static_cast<uint64_t>(tok.kind));
    h = svpp::base::Fnv1a64(tok.text, h);
  }
  h = HashU64Fnv(h, static_cast<uint64_t>(static_cast<uint32_t>(pp.timescale.unit_exp)));
  h = HashU64Fnv(h, static_cast<uint64_t>(static_cast<uint32_t>(pp.timescale.precision_exp)));
  h = svpp::base::Fnv1a64(pp.default_nettype, h);
  h = HashU64Fnv(h, pp.timescales.size());
  for (const auto& [idx, ts] : pp.timescales) {
    h = HashU64Fnv(h, idx);
    h = HashU64Fnv(h, ts.has_value() ? 1u : 0u);
    if (ts.has_value()) {
      h = HashU64Fnv(h, static_cast<uint64_t>(static_cast<uint32_t>(ts->unit_exp)));
      h = HashU64Fnv(h, static_cast<uint64_t>(static_cast<uint32_t>(ts->precision_exp)));
    }
  }
  h = HashU64Fnv(h, pp.celldefines.size());
  for (const auto& [idx, in_cell] : pp.celldefines) {
    h = HashU64Fnv(h, idx);
    h = HashU64Fnv(h, in_cell ? 1u : 0u);
  }
  h = HashU64Fnv(h, pp.line_directives.size());
  for (const lang::LineDirectiveRecord& ld : pp.line_directives) {
    h = HashU64Fnv(h, ld.token_index);
    h = HashU64Fnv(h, ld.line);
    h = svpp::base::Fnv1a64(ld.file, h);
    h = HashU64Fnv(h, ld.level);
  }
  return h;
}

std::string ComputeAnalyzeSvdbKeyHex(const lang::PreprocessOutput& pp,
                                     const lang::PreprocessOptions& pp_opts,
                                     std::string_view source_path,
                                     std::span<const std::string> included_files,
                                     std::span<const Diagnostic> diags) {
  svpp::cache::Blake3Stream h;
  h.UpdateLenPrefixed("svpp.analyze.svdb.v1");
  h.UpdateLenPrefixed(source_path);
  h.UpdateU64(static_cast<uint64_t>(pp.tokens.size()));
  for (const lang::Token& t : pp.tokens) {
    h.UpdateU32(static_cast<uint32_t>(t.kind));
    h.UpdateU32(t.loc.line);
    h.UpdateU32(t.loc.column);
    h.UpdateLenPrefixed(t.text);
  }
  h.UpdateU32(static_cast<uint32_t>(pp.timescale.unit_exp));
  h.UpdateU32(static_cast<uint32_t>(pp.timescale.precision_exp));
  h.UpdateLenPrefixed(pp.default_nettype);
  h.UpdateU64(static_cast<uint64_t>(pp.timescales.size()));
  for (const auto& [idx, ts] : pp.timescales) {
    h.UpdateU64(static_cast<uint64_t>(idx));
    h.UpdateU8(ts.has_value() ? 1u : 0u);
    if (ts.has_value()) {
      h.UpdateU32(static_cast<uint32_t>(ts->unit_exp));
      h.UpdateU32(static_cast<uint32_t>(ts->precision_exp));
    }
  }
  h.UpdateU64(static_cast<uint64_t>(pp.celldefines.size()));
  for (const auto& [idx, in_cell] : pp.celldefines) {
    h.UpdateU64(static_cast<uint64_t>(idx));
    h.UpdateU8(in_cell ? 1u : 0u);
  }
  h.UpdateU64(static_cast<uint64_t>(pp.line_directives.size()));
  for (const lang::LineDirectiveRecord& ld : pp.line_directives) {
    h.UpdateU64(static_cast<uint64_t>(ld.token_index));
    h.UpdateU32(ld.line);
    h.UpdateLenPrefixed(ld.file);
    h.UpdateU8(ld.level);
  }
  h.UpdateU32(static_cast<uint32_t>(pp_opts.edition_policy.default_edition));
  h.UpdateU32(static_cast<uint32_t>(pp_opts.edition_policy.enabled_editions));
  h.UpdateU64(pp_opts.edition_policy.disabled_features);
  h.UpdateU8(pp_opts.vcs_compat_ops ? 1u : 0u);
  h.UpdateU64(static_cast<uint64_t>(included_files.size()));
  for (const std::string& inc : included_files) {
    h.UpdateLenPrefixed(inc);
  }
  h.UpdateU64(static_cast<uint64_t>(diags.size()));
  for (const Diagnostic& d : diags) {
    h.UpdateU8(static_cast<uint8_t>(d.severity));
    h.UpdateU32(static_cast<uint32_t>(d.code));
    h.UpdateLenPrefixed(d.message);
  }
  return h.Finalize().ToHex().substr(0u, 32u);
}

bool ContainsPersistentDirectives(std::string_view text) noexcept {
  return text.contains("`define") || text.contains("`undef") || text.contains("`timescale") ||
         text.contains("`resetall") || text.contains("`default_nettype") ||
         text.contains("`celldefine") || text.contains("`endcelldefine") ||
         text.contains("`begin_keywords") || text.contains("`end_keywords") ||
         text.contains("`unconnected_drive") || text.contains("`nounconnected_drive") ||
         text.contains("`pragma");
}

std::optional<UnitPreprocessCasOutcome> TryHydrateFromAnalyzedRegistry(
    CompileResult& result, const std::vector<uint32_t>& fids, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, InlineWaiverScannerState* inline_scanner) {
  if (g_analyzed_svdb_registry == nullptr || fids.empty() || pp_opts.vfs != nullptr ||
      pp_opts.protect_key_store != nullptr) {
    return std::nullopt;
  }

  std::vector<std::string> canon_opt_incdirs;
  canon_opt_incdirs.reserve(options.include_dirs.size());
  for (const auto& d : options.include_dirs) {
    canon_opt_incdirs.push_back(CanonicalizeCachePath(d.string()));
  }

  std::vector<const PrebuiltUnitSvdb*> matched;
  matched.reserve(fids.size());
  std::vector<std::string> waiver_inc_files;
  bool any_includes = false;

  for (size_t i = 0u; i < fids.size(); ++i) {
    const uint32_t fid = fids[i];
    if (fid == 0u || fid > g_analyzed_svdb_registry->size()) {
      return std::nullopt;
    }
    const auto& entry_opt = (*g_analyzed_svdb_registry)[fid - 1u];
    if (!entry_opt.has_value()) {
      return std::nullopt;
    }
    const PrebuiltUnitSvdb& entry = *entry_opt;
    const lang::SourceFile* sf = result.sources->GetFile(fid);
    if (sf == nullptr || sf->path != entry.virtual_path ||
        svpp::cache::Blake3Stream::HashBytes(sf->content) != entry.source_content_digest) {
      return std::nullopt;
    }
    if (entry.has_protected_regions ||
        (!entry.included_files.empty() && entry.has_resetall_or_defnet)) {
      return std::nullopt;
    }
    if (entry.analyze_defines != pp_opts.initial_defines ||
        entry.analyze_lrm_edition != static_cast<uint32_t>(pp_opts.edition_policy.default_edition) ||
        entry.analyze_enabled_editions != pp_opts.edition_policy.enabled_editions ||
        entry.analyze_disabled_features != pp_opts.edition_policy.disabled_features ||
        entry.analyze_vcs_compat_ops != pp_opts.vcs_compat_ops) {
      return std::nullopt;
    }
    if (!entry.included_files.empty()) {
      std::vector<std::string> canon_entry_incdirs;
      canon_entry_incdirs.reserve(entry.analyze_include_dirs.size());
      for (const std::string& d : entry.analyze_include_dirs) {
        canon_entry_incdirs.push_back(CanonicalizeCachePath(d));
      }
      if (canon_entry_incdirs != canon_opt_incdirs) {
        return std::nullopt;
      }
    }
    if (fids.size() > 1u && i + 1u < fids.size() && entry.has_persistent_directives) {
      return std::nullopt;
    }
    if (!entry.included_files.empty()) {
      any_includes = true;
      if (entry.has_included_inline_waivers && options.enable_inline_waivers) {
        waiver_inc_files.insert(waiver_inc_files.end(), entry.included_files.begin(),
                                entry.included_files.end());
      }
    }
    matched.push_back(&entry);
  }

  std::vector<sv::db::MappedSvdbView> views;
  views.reserve(matched.size());
  for (const PrebuiltUnitSvdb* entry : matched) {
    auto v = sv::db::MappedSvdbView::Open(entry->svdb_path);
    if (!v.has_value()) {
      return std::nullopt;
    }
    views.push_back(std::move(*v));
  }

  if (!waiver_inc_files.empty()) {
    for (const std::string& wf : waiver_inc_files) {
      std::error_code ec;
      if (!std::filesystem::is_regular_file(std::filesystem::path(wf), ec) || ec) {
        return std::nullopt;
      }
    }
  }

  auto finish_hit = [&](lang::PreprocessOutput pp_out, std::vector<Diagnostic> diags,
                        size_t hit_count) -> std::optional<UnitPreprocessCasOutcome> {
    if (!SyncInlineWaiversWithExtras(result, options, inline_scanner, waiver_inc_files)) {
      return std::nullopt;
    }
    for (const PrebuiltUnitSvdb* entry : matched) {
      for (const std::string& inc : entry->included_files) {
        result.resolved_dep_files.push_back(inc);
      }
    }
    for (Diagnostic& d : diags) {
      result.diagnostics.Emit(std::move(d));
    }
    result.unit_cas_hits += hit_count;
    return UnitPreprocessCasOutcome{
        .pp_out = std::move(pp_out),
        .cas_hit = true,
        .line_overrides_applied = true,
        .has_included_files = any_includes,
    };
  };

  if (views.size() == 1u) {
    std::vector<Diagnostic> cached_diags;
    auto hydrated = views[0].ReadPreprocessedUnit(*result.sources, &cached_diags);
    if (!hydrated.has_value()) {
      return std::nullopt;
    }
    return finish_hit(std::move(*hydrated), std::move(cached_diags), 1u);
  }

  lang::PreprocessOutput merged;
  std::optional<lang::Token> trailing_eof;
  std::vector<Diagnostic> all_diags;
  for (const sv::db::MappedSvdbView& view : views) {
    std::vector<Diagnostic> unit_diags;
    auto hydrated = view.ReadPreprocessedUnit(*result.sources, &unit_diags);
    if (!hydrated.has_value()) {
      return std::nullopt;
    }
    const size_t tok_offset = merged.tokens.size();
    for (lang::Token& t : hydrated->tokens) {
      if (t.Is(lang::TokenKind::kEof)) {
        trailing_eof = std::move(t);
      } else {
        merged.tokens.push_back(std::move(t));
      }
    }
    for (const auto& [idx, flag] : hydrated->celldefines) {
      merged.celldefines.emplace_back(idx + tok_offset, flag);
    }
    for (const auto& [idx, ts] : hydrated->timescales) {
      merged.timescales.emplace_back(idx + tok_offset, ts);
    }
    for (lang::LineDirectiveRecord& ld : hydrated->line_directives) {
      ld.token_index += tok_offset;
      merged.line_directives.push_back(std::move(ld));
    }
    for (lang::ProtectedRegionInfo& pr : hydrated->protected_regions) {
      pr.token_start += tok_offset;
      pr.token_end += tok_offset;
      merged.protected_regions.push_back(std::move(pr));
    }
    for (lang::MacroDef& md : hydrated->macro_defs) {
      merged.macro_defs.push_back(std::move(md));
    }
    for (lang::MacroRef& mr : hydrated->macro_refs) {
      merged.macro_refs.push_back(std::move(mr));
    }
    for (lang::InactiveRange& ir : hydrated->inactive_ranges) {
      merged.inactive_ranges.push_back(ir);
    }
    merged.timescale = hydrated->timescale;
    merged.default_nettype = hydrated->default_nettype;
    for (Diagnostic& d : unit_diags) {
      all_diags.push_back(std::move(d));
    }
  }
  if (trailing_eof.has_value()) {
    merged.tokens.push_back(std::move(*trailing_eof));
  } else {
    lang::Token eof_tok;
    eof_tok.kind = lang::TokenKind::kEof;
    merged.tokens.push_back(std::move(eof_tok));
  }
  return finish_hit(std::move(merged), std::move(all_diags), views.size());
}

}  // namespace svpp::frontend::detail
