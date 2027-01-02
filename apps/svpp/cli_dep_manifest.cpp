/// @file cli_dep_manifest.cpp
/// @brief Direct-CLI BLAKE3 base key computation (including `-libmap` closure hashing) and
///        FlatBuffers `DepManifest` construction & validation (`apps/svpp`).

#include "cli_ir_cache.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace svpp::cli {

namespace {

constexpr char kCliDepManifestSchemaTag[] = "svpp.cli.dep_manifest/v2";
constexpr uint8_t kCliDepManifestArtifactKindIrCache = 1u;
constexpr std::string_view kLibDirSnapshotPrefix = "lib:";
constexpr std::string_view kIncDirSnapshotPrefix = "inc:";
constexpr std::string_view kCwdDirSnapshotPrefix = "cwd:";

std::string_view FbStrView(const flatbuffers::String* s) noexcept {
  return (s != nullptr) ? std::string_view(s->c_str(), s->size()) : std::string_view{};
}

void HashOptStr(svpp::cache::Blake3Stream& s, const std::optional<std::string>& opt) noexcept {
  s.UpdateU8(opt.has_value() ? 1u : 0u);
  if (opt.has_value()) {
    s.UpdateLenPrefixed(*opt);
  }
}

void HashOptTimescale(svpp::cache::Blake3Stream& s,
                      const std::optional<svpp::ir::TimescaleInfo>& ts) noexcept {
  s.UpdateU8(ts.has_value() ? 1u : 0u);
  if (ts.has_value()) {
    s.UpdateU32(static_cast<uint32_t>(ts->unit_exp));
    s.UpdateU32(static_cast<uint32_t>(ts->precision_exp));
  }
}

void HashSortedMap(svpp::cache::Blake3Stream& s,
                   const std::unordered_map<std::string, std::string>& m) {
  std::vector<std::pair<std::string_view, std::string_view>> entries;
  entries.reserve(m.size());
  for (const auto& [k, v] : m) {
    entries.emplace_back(k, v);
  }
  std::ranges::sort(entries);
  s.UpdateU64(static_cast<uint64_t>(entries.size()));
  for (const auto& [k, v] : entries) {
    s.UpdateLenPrefixed(k);
    s.UpdateLenPrefixed(v);
  }
}

svpp::Status HashNormalizedFile(svpp::cache::Blake3Stream& s, const std::filesystem::path& path) {
  const auto norm = NormalizeIrCachePath(path);
  SVPP_ASSIGN_OR_RETURN(const auto digest, svpp::cache::Blake3Stream::HashFile(norm));
  s.UpdateLenPrefixed(norm.string());
  s.Update(std::span<const uint8_t>(digest.bytes));
  return svpp::OkStatus();
}

std::vector<std::string> ResolveEffectiveLibExts(const std::vector<std::string>& lib_exts) {
  if (lib_exts.empty()) {
    return {".sv", ".v", ".vg", ""};
  }
  std::vector<std::string> out;
  out.reserve(lib_exts.size());
  for (const auto& e : lib_exts) {
    out.push_back((!e.empty() && e.front() != '.') ? ("." + e) : e);
  }
  return out;
}

bool MatchesLibExt(std::string_view fname, const std::vector<std::string>& eff_exts) noexcept {
  for (const std::string& ext : eff_exts) {
    if (ext.empty()) {
      if (fname.find('.') == std::string_view::npos) {
        return true;
      }
    } else if (fname.ends_with(ext)) {
      return true;
    }
  }
  return false;
}

bool ShouldIgnoreInIncludeDirSnapshot(std::string_view fname) noexcept {
  if (fname.ends_with(".ircache") || fname.ends_with(".svppsnap")) {
    return true;
  }
  if (fname.find(".ircache.tmp.") != std::string_view::npos ||
      fname.find(".fbs.tmp.") != std::string_view::npos ||
      fname.find(".zst.tmp.") != std::string_view::npos) {
    return true;
  }
  return false;
}

struct DirSnapshotData {
  std::string tagged_dir_path;
  uint32_t entry_count = 0u;
  std::string listing_blake3_hex;
};

DirSnapshotData ComputeLibDirSnapshot(const std::filesystem::path& dir,
                                      const std::vector<std::string>& eff_exts) {
  const auto norm_dir = NormalizeIrCachePath(dir);
  std::vector<std::string> names;
  std::error_code dir_ec;
  const bool is_dir = std::filesystem::is_directory(norm_dir, dir_ec) && !dir_ec;
  if (is_dir) {
    for (std::filesystem::directory_iterator it(norm_dir, dir_ec), end; !dir_ec && it != end;
         it.increment(dir_ec)) {
      std::error_code f_ec;
      if (!it->is_regular_file(f_ec) || f_ec) {
        continue;
      }
      const std::string fname = it->path().filename().string();
      if (MatchesLibExt(fname, eff_exts)) {
        names.push_back(fname);
      }
    }
  }
  std::ranges::sort(names);
  svpp::cache::Blake3Stream s;
  s.UpdateLenPrefixed("svpp.cli.libdir_snapshot/v1");
  s.UpdateU8(is_dir ? 1u : 0u);
  s.UpdateU64(static_cast<uint64_t>(names.size()));
  for (const std::string& n : names) {
    s.UpdateLenPrefixed(n);
  }
  return DirSnapshotData{
      .tagged_dir_path = std::string(kLibDirSnapshotPrefix) + norm_dir.string(),
      .entry_count = static_cast<uint32_t>(names.size()),
      .listing_blake3_hex = s.Finalize().ToHex(),
  };
}

DirSnapshotData ComputeIncludeDirSnapshot(const std::filesystem::path& dir,
                                          std::string_view prefix) {
  const auto norm_dir = NormalizeIrCachePath(dir);
  std::vector<std::string> names;
  std::error_code dir_ec;
  const bool is_dir = std::filesystem::is_directory(norm_dir, dir_ec) && !dir_ec;
  if (is_dir) {
    for (std::filesystem::directory_iterator it(norm_dir, dir_ec), end; !dir_ec && it != end;
         it.increment(dir_ec)) {
      std::error_code f_ec;
      if (!it->is_regular_file(f_ec) || f_ec) {
        continue;
      }
      const std::string fname = it->path().filename().string();
      if (!ShouldIgnoreInIncludeDirSnapshot(fname)) {
        names.push_back(fname);
      }
    }
  }
  std::ranges::sort(names);
  svpp::cache::Blake3Stream s;
  s.UpdateLenPrefixed("svpp.cli.incdir_snapshot/v1");
  s.UpdateU8(is_dir ? 1u : 0u);
  s.UpdateU64(static_cast<uint64_t>(names.size()));
  for (const std::string& n : names) {
    s.UpdateLenPrefixed(n);
  }
  return DirSnapshotData{
      .tagged_dir_path = std::string(prefix) + norm_dir.string(),
      .entry_count = static_cast<uint32_t>(names.size()),
      .listing_blake3_hex = s.Finalize().ToHex(),
  };
}

std::filesystem::path CurrentProcessDirNormalized() {
  std::error_code ec;
  const auto cwd = std::filesystem::current_path(ec);
  if (ec || cwd.empty()) {
    return {};
  }
  return NormalizeIrCachePath(cwd);
}

}  // namespace

std::filesystem::path NormalizeIrCachePath(const std::filesystem::path& p) {
  std::error_code ec;
  const auto canon = std::filesystem::weakly_canonical(p, ec);
  if (!ec && !canon.empty()) {
    return canon;
  }
  ec.clear();
  const auto abs = std::filesystem::absolute(p, ec);
  return ec ? p.lexically_normal() : abs.lexically_normal();
}

svpp::Result<CliIrBaseKeyResult> ComputeCliIrBaseKey(const ParsedInputs& in) {
  svpp::cache::Blake3Stream s;
  s.UpdateLenPrefixed("svpp.cli.ir_cache.base_key/v2");
  s.UpdateU32(kCliIrCacheSchemaVersion);
  s.UpdateU64(svpp::sim::kIrCacheLayoutFingerprint);

  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.include_dirs.size()));
  for (const auto& inc : in.comp_opts.include_dirs) {
    s.UpdateLenPrefixed(NormalizeIrCachePath(inc).string());
  }

  s.UpdateU64(static_cast<uint64_t>(in.files.size()));
  for (const auto& f : in.files) {
    SVPP_RETURN_IF_ERROR(HashNormalizedFile(s, f));
  }

  s.UpdateLenPrefixed("libfiles");
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.lib_files.size()));
  for (const auto& p : in.comp_opts.lib_files) {
    SVPP_RETURN_IF_ERROR(HashNormalizedFile(s, p));
  }

  s.UpdateLenPrefixed("libdirs");
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.lib_dirs.size()));
  for (const auto& d : in.comp_opts.lib_dirs) {
    s.UpdateLenPrefixed(NormalizeIrCachePath(d).string());
  }

  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.lib_exts.size()));
  for (const auto& ext : in.comp_opts.lib_exts) {
    s.UpdateLenPrefixed(ext);
  }
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.lib_search_order.size()));
  for (const auto& lib : in.comp_opts.lib_search_order) {
    s.UpdateLenPrefixed(lib);
  }
  s.UpdateLenPrefixed(in.comp_opts.default_work_lib);

  s.UpdateLenPrefixed("libmap");
  if (in.comp_opts.libmap_files.empty()) {
    s.UpdateU64(0u);
  } else {
    auto closure = svpp::frontend::ResolveLibMapClosure(
        std::span<const std::filesystem::path>(in.comp_opts.libmap_files));
    if (!closure.has_value()) {
      return CliIrBaseKeyResult{
          .libmap_ineligible = true,
          .inelig_reason = fmt::format("failed to resolve -libmap closure: {}",
                                       closure.error().message),
      };
    }
    s.UpdateU64(static_cast<uint64_t>(closure->map_files.size()));
    for (const std::string& mf : closure->map_files) {
      SVPP_RETURN_IF_ERROR(HashNormalizedFile(s, std::filesystem::path(mf)));
    }
    s.UpdateU64(static_cast<uint64_t>(closure->entries.size()));
    for (const svpp::frontend::LibMapCacheEntry& entry : closure->entries) {
      s.UpdateLenPrefixed(entry.name);
      s.UpdateU64(static_cast<uint64_t>(entry.incdirs.size()));
      for (const std::string& inc : entry.incdirs) {
        s.UpdateLenPrefixed(NormalizeIrCachePath(std::filesystem::path(inc)).string());
      }
      s.UpdateU64(static_cast<uint64_t>(entry.files.size()));
      for (const std::string& lf : entry.files) {
        SVPP_RETURN_IF_ERROR(HashNormalizedFile(s, std::filesystem::path(lf)));
      }
    }
  }

  HashSortedMap(s, in.comp_opts.defines);
  HashSortedMap(s, in.comp_opts.param_overrides);
  HashOptStr(s, in.comp_opts.top_module);
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.top_modules.size()));
  for (const auto& tm : in.comp_opts.top_modules) {
    s.UpdateLenPrefixed(tm);
  }
  HashOptStr(s, in.comp_opts.config_name);
  HashOptTimescale(s, in.comp_opts.timescale_override);
  HashOptTimescale(s, in.comp_opts.override_timescale);

  s.UpdateU8(static_cast<uint8_t>(in.comp_opts.cu_mode));
  s.UpdateU8(static_cast<uint8_t>(in.comp_opts.lrm_edition));
  s.UpdateU32(static_cast<uint32_t>(in.comp_opts.edition_policy.enabled_editions));
  s.UpdateU8(static_cast<uint8_t>(in.comp_opts.edition_policy.default_edition));
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.edition_policy.disabled_features));
  s.UpdateU8(in.comp_opts.features.enable_crv ? 1u : 0u);
  s.UpdateU8(in.comp_opts.features.enable_coverage ? 1u : 0u);
  s.UpdateU8(static_cast<uint8_t>(in.comp_opts.features.edition));
  s.UpdateU32(static_cast<uint32_t>(in.comp_opts.features.edition_policy.enabled_editions));
  s.UpdateU8(static_cast<uint8_t>(in.comp_opts.features.edition_policy.default_edition));
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.features.edition_policy.disabled_features));

  s.UpdateU32(in.comp_opts.max_macro_depth);
  s.UpdateU64(in.comp_opts.max_macro_expansions);
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.max_expanded_bytes));
  s.UpdateU8(in.comp_opts.vcs_compat_ops ? 1u : 0u);
  s.UpdateU8(in.comp_opts.allow_no_modules ? 1u : 0u);
  s.UpdateU8(in.comp_opts.preserve_port_signals ? 1u : 0u);
  s.UpdateU8(in.comp_opts.diag_filter.warnings_as_errors ? 1u : 0u);
  s.UpdateU8(in.comp_opts.diag_filter.strict_ieee ? 1u : 0u);
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.diag_filter.rules.size()));
  for (const auto& r : in.comp_opts.diag_filter.rules) {
    s.UpdateU8(static_cast<uint8_t>(r.action));
    s.UpdateLenPrefixed(r.target);
  }
  s.UpdateU8(in.comp_opts.enable_inline_waivers ? 1u : 0u);
  s.UpdateU64(static_cast<uint64_t>(in.comp_opts.waiver_files.size()));
  for (const auto& wf : in.comp_opts.waiver_files) {
    const auto norm = NormalizeIrCachePath(wf);
    s.UpdateLenPrefixed(norm.string());
    if (auto digest = svpp::cache::Blake3Stream::HashFile(norm); digest.has_value()) {
      s.UpdateU8(1u);
      s.Update(std::span<const uint8_t>(digest->bytes));
    } else {
      s.UpdateU8(0u);
    }
  }
  return CliIrBaseKeyResult{.digest = s.Finalize()};
}

svpp::Result<std::string> ComputeDirectCliIrCacheKey(const ParsedInputs& in) {
  SVPP_ASSIGN_OR_RETURN(const auto base, ComputeCliIrBaseKey(in));
  if (base.libmap_ineligible) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kIo, base.inelig_reason));
  }
  return base.digest.ToHex();
}

CliDepManifestMatch ValidateCliDepManifest(const svpp::cache::DepManifest& manifest,
                                           std::string_view expected_base_hex,
                                           const ParsedInputs& in) {
  if (FbStrView(manifest.schema_tag()) != kCliDepManifestSchemaTag) {
    return {.miss_reason = "dep manifest schema mismatch"};
  }
  if (FbStrView(manifest.base_key_hex()) != expected_base_hex) {
    return {.miss_reason = "dep manifest base key mismatch"};
  }
  const std::string_view art_hex = FbStrView(manifest.artifact_key_hex());
  if (art_hex.size() != svpp::cache::Blake3Digest::kHexLength) {
    return {.miss_reason = "dep manifest missing valid artifact key"};
  }
  if (const auto* deps = manifest.dep_files(); deps != nullptr) {
    for (const auto* entry : *deps) {
      if (entry == nullptr || entry->path() == nullptr || entry->blake3_hex() == nullptr) {
        return {.miss_reason = "corrupt dep file entry in manifest"};
      }
      const std::string_view dep_path = FbStrView(entry->path());
      auto cur_hash = svpp::cache::Blake3Stream::HashFile(std::filesystem::path(dep_path));
      if (!cur_hash.has_value()) {
        return {.miss_reason = fmt::format("dependency '{}' unreadable or removed", dep_path)};
      }
      if (cur_hash->ToHex() != FbStrView(entry->blake3_hex())) {
        return {.miss_reason = fmt::format("dependency '{}' content changed", dep_path)};
      }
    }
  }
  const auto eff_exts = ResolveEffectiveLibExts(in.comp_opts.lib_exts);
  const auto* dir_snaps = manifest.lib_dirs();
  size_t seen_lib_dirs = 0u;
  if (dir_snaps != nullptr) {
    for (const auto* snap : *dir_snaps) {
      if (snap == nullptr || snap->dir_path() == nullptr || snap->listing_blake3_hex() == nullptr) {
        return {.miss_reason = "corrupt directory snapshot in manifest"};
      }
      const std::string_view tagged = FbStrView(snap->dir_path());
      if (tagged.starts_with(kLibDirSnapshotPrefix)) {
        if (seen_lib_dirs >= in.comp_opts.lib_dirs.size()) {
          return {.miss_reason = "library directory count changed"};
        }
        const auto live = ComputeLibDirSnapshot(in.comp_opts.lib_dirs[seen_lib_dirs], eff_exts);
        if (live.tagged_dir_path != tagged || live.entry_count != snap->entry_count() ||
            live.listing_blake3_hex != FbStrView(snap->listing_blake3_hex())) {
          return {.miss_reason =
                      fmt::format("library directory '{}' contents changed",
                                  tagged.substr(kLibDirSnapshotPrefix.size()))};
        }
        ++seen_lib_dirs;
      } else if (tagged.starts_with(kIncDirSnapshotPrefix)) {
        const std::string_view raw_dir = tagged.substr(kIncDirSnapshotPrefix.size());
        const auto live =
            ComputeIncludeDirSnapshot(std::filesystem::path(raw_dir), kIncDirSnapshotPrefix);
        if (live.tagged_dir_path != tagged || live.entry_count != snap->entry_count() ||
            live.listing_blake3_hex != FbStrView(snap->listing_blake3_hex())) {
          return {.miss_reason =
                      fmt::format("include search directory '{}' contents changed", raw_dir)};
        }
      } else if (tagged.starts_with(kCwdDirSnapshotPrefix)) {
        const std::string_view raw_dir = tagged.substr(kCwdDirSnapshotPrefix.size());
        const auto live_cwd = CurrentProcessDirNormalized();
        if (live_cwd.empty() || live_cwd.string() != raw_dir) {
          return {.miss_reason =
                      fmt::format("working directory changed from '{}'", raw_dir)};
        }
        const auto live = ComputeIncludeDirSnapshot(live_cwd, kCwdDirSnapshotPrefix);
        if (live.entry_count != snap->entry_count() ||
            live.listing_blake3_hex != FbStrView(snap->listing_blake3_hex())) {
          return {.miss_reason =
                      fmt::format("working directory '{}' contents changed", raw_dir)};
        }
      } else {
        return {.miss_reason = "unrecognized directory snapshot tag in manifest"};
      }
    }
  }
  if (seen_lib_dirs != in.comp_opts.lib_dirs.size()) {
    return {.miss_reason = "library directory count changed"};
  }
  return CliDepManifestMatch{
      .valid = true,
      .artifact_key_hex = std::string(art_hex),
  };
}

svpp::Result<BuiltCliDepManifest> BuildCliDepManifestAndArtifactKey(
    const svpp::cache::Blake3Digest& base_key, const ParsedInputs& in,
    const std::vector<std::string>& resolved_dep_files) {
  std::vector<std::string> unique_deps;
  unique_deps.reserve(resolved_dep_files.size());
  std::unordered_set<std::string> seen_deps;
  for (const std::string& raw : resolved_dep_files) {
    if (raw.empty()) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo,
          "empty dependency path reported by compiler; refusing to publish incomplete manifest"));
    }
    const auto norm = NormalizeIrCachePath(std::filesystem::path(raw));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(norm, ec) || ec) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo,
          fmt::format("dependency '{}' is not a readable regular file; refusing to publish "
                      "incomplete manifest",
                      raw)));
    }
    std::string norm_str = norm.string();
    if (seen_deps.insert(norm_str).second) {
      unique_deps.push_back(std::move(norm_str));
    }
  }
  std::ranges::sort(unique_deps);

  struct DepFileDigestInfo {
    std::string path;
    svpp::cache::Blake3Digest digest;
    std::string hex;
    uint64_t size_bytes = 0u;
    int64_t mtime_ns = 0;
  };
  std::vector<DepFileDigestInfo> dep_infos;
  dep_infos.reserve(unique_deps.size());
  for (const std::string& p : unique_deps) {
    const std::filesystem::path fp(p);
    SVPP_ASSIGN_OR_RETURN(const auto digest, svpp::cache::Blake3Stream::HashFile(fp));
    std::error_code ec;
    const uintmax_t sz = std::filesystem::file_size(fp, ec);
    const uint64_t size_bytes = ec ? 0u : static_cast<uint64_t>(sz);
    ec.clear();
    int64_t mtime_ns = 0;
    const auto mtime = std::filesystem::last_write_time(fp, ec);
    if (!ec) {
      mtime_ns = static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(mtime.time_since_epoch()).count());
    }
    dep_infos.push_back(DepFileDigestInfo{
        .path = p,
        .digest = digest,
        .hex = digest.ToHex(),
        .size_bytes = size_bytes,
        .mtime_ns = mtime_ns,
    });
  }

  const auto eff_exts = ResolveEffectiveLibExts(in.comp_opts.lib_exts);
  std::vector<DirSnapshotData> dir_snaps;
  dir_snaps.reserve(in.comp_opts.lib_dirs.size() + in.comp_opts.include_dirs.size() + 4u);
  for (const auto& d : in.comp_opts.lib_dirs) {
    dir_snaps.push_back(ComputeLibDirSnapshot(d, eff_exts));
  }

  std::unordered_set<std::string> primary_files;
  primary_files.reserve(in.files.size());
  std::unordered_set<std::string> seen_inc_dirs;
  std::vector<std::filesystem::path> inc_dirs_to_snapshot;
  auto add_inc_dir = [&](const std::filesystem::path& dir) {
    if (dir.empty()) {
      return;
    }
    const auto norm = NormalizeIrCachePath(dir);
    if (seen_inc_dirs.insert(norm.string()).second) {
      inc_dirs_to_snapshot.push_back(norm);
    }
  };
  for (const auto& inc : in.comp_opts.include_dirs) {
    add_inc_dir(inc);
  }
  for (const auto& f : in.files) {
    const auto norm_f = NormalizeIrCachePath(f);
    primary_files.insert(norm_f.string());
    if (norm_f.has_parent_path()) {
      add_inc_dir(norm_f.parent_path());
    }
  }
  bool has_includes = false;
  for (const std::string& p : unique_deps) {
    if (!primary_files.contains(p)) {
      has_includes = true;
    }
    const std::filesystem::path fp(p);
    if (fp.has_parent_path()) {
      add_inc_dir(fp.parent_path());
    }
  }
  if (has_includes && in.cli_cwd.has_value()) {
    add_inc_dir(*in.cli_cwd);
  }
  std::ranges::sort(inc_dirs_to_snapshot);
  for (const auto& inc_dir : inc_dirs_to_snapshot) {
    dir_snaps.push_back(ComputeIncludeDirSnapshot(inc_dir, kIncDirSnapshotPrefix));
  }
  if (has_includes) {
    const auto cwd = CurrentProcessDirNormalized();
    if (!cwd.empty()) {
      dir_snaps.push_back(ComputeIncludeDirSnapshot(cwd, kCwdDirSnapshotPrefix));
    }
  }

  svpp::cache::Blake3Stream art;
  art.UpdateLenPrefixed("svpp.cli.ir_cache.artifact_key/v3");
  art.Update(std::span<const uint8_t>(base_key.bytes));
  art.UpdateU64(static_cast<uint64_t>(dep_infos.size()));
  for (const auto& d : dep_infos) {
    art.UpdateLenPrefixed(d.path);
    art.Update(std::span<const uint8_t>(d.digest.bytes));
  }
  art.UpdateU64(static_cast<uint64_t>(dir_snaps.size()));
  for (const auto& snap : dir_snaps) {
    art.UpdateLenPrefixed(snap.tagged_dir_path);
    art.UpdateU32(snap.entry_count);
    art.UpdateLenPrefixed(snap.listing_blake3_hex);
  }
  const std::string artifact_key_hex = art.Finalize().ToHex();
  const std::string base_key_hex = base_key.ToHex();

  flatbuffers::FlatBufferBuilder fbb(1024);
  std::vector<flatbuffers::Offset<svpp::cache::DepFileEntry>> fb_deps;
  fb_deps.reserve(dep_infos.size());
  for (const auto& d : dep_infos) {
    fb_deps.push_back(svpp::cache::CreateDepFileEntryDirect(fbb, d.path.c_str(), d.hex.c_str(),
                                                            d.size_bytes, d.mtime_ns));
  }
  std::vector<flatbuffers::Offset<svpp::cache::LibDirSnapshot>> fb_lib_dirs;
  fb_lib_dirs.reserve(dir_snaps.size());
  for (const auto& snap : dir_snaps) {
    fb_lib_dirs.push_back(svpp::cache::CreateLibDirSnapshotDirect(
        fbb, snap.tagged_dir_path.c_str(), snap.entry_count, snap.listing_blake3_hex.c_str()));
  }

  const auto root = svpp::cache::CreateDepManifestDirect(
      fbb, kCliDepManifestSchemaTag, base_key_hex.c_str(), artifact_key_hex.c_str(),
      kCliDepManifestArtifactKindIrCache, &fb_deps, &fb_lib_dirs);
  svpp::cache::FinishDepManifestBuffer(fbb, root);

  const uint8_t* ptr = fbb.GetBufferPointer();
  return BuiltCliDepManifest{
      .artifact_key_hex = artifact_key_hex,
      .flatbuffer_bytes = std::vector<uint8_t>(ptr, ptr + fbb.GetSize()),
  };
}

}  // namespace svpp::cli
