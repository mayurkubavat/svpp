/// @file unit_cas_bridge.cpp
/// @brief Persistent `.svdb` v3 binary compilation-unit CAS bridge (`sv::db::UnitCasStore` +
///        `svpp::cache::CasStore` two-tier `DepManifest` with include-dir shadowing guards) and
///        analyzed `.svdb` hydration.
///
/// Macro-visibility soundness note (`-mfcu` vs. `-sfcu`):
///   `sv::syntax::PreprocessOptions` carries object-like `initial_defines` only (no function-like
///   `MacroDef` seeding across separate `Preprocessor` runs). Therefore:
///     - Under `-sfcu` (and single-file `-mfcu` / `sv++ analyze`), every file (including
///       `uvm_pkg.sv`) is cached independently in `sv::db::UnitCasStore`.
///     - Under multi-file `-mfcu` (`fids.size() >= 2`), the combined compilation unit is cached
///       as one unit keyed on all root files + all included deps, guaranteeing 100% sound
///       function-like macro propagation (e.g. `` `uvm_info ``) with zero false hits.

#include "unit_cas_bridge.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "diag_setup.hpp"
#include "sv/base/hash.hpp"
#include "sv/db/svdb.hpp"
#include "sv/db/unit_cas.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "svpp/cache/cas_store.hpp"

namespace svpp::frontend::detail {
namespace {

constexpr std::string_view kUnitCasBaseDomain = "svpp.unit.base.v1";
constexpr std::string_view kUnitDepManifestSchema = "svpp.unit_dep_manifest/1";
constexpr std::string_view kUnitCasAbiTag = "svpp-unit-cas-v1-svdb3";
constexpr std::string_view kDirListingDomain = "svpp.dir_listing.v1";
constexpr std::string_view kMissingDirSentinel = "svpp.missing_dir.v1";

[[nodiscard]] bool IsSyntheticVirtualPath(std::string_view p) noexcept {
  return p.empty() || (p.size() >= 2u && p.front() == '<' && p.back() == '>');
}

[[nodiscard]] sv::Digest256 ToSvDigest256(const svpp::cache::Blake3Digest& d) noexcept {
  sv::Digest256 out;
  out.bytes = d.bytes;
  return out;
}

struct DirListingSnap {
  std::string dir_path;
  uint32_t entry_count = 0u;
  std::string listing_hex;
};

[[nodiscard]] bool IsIgnoredCacheArtifactName(std::string_view name) noexcept {
  return name.contains(".tmp.") || name.ends_with(".ircache") || name.ends_with(".svppsnap") ||
         name.ends_with(".svdb") || name.ends_with(".fbs") || name.ends_with(".zst");
}

[[nodiscard]] DirListingSnap SnapshotDirectoryListing(const std::filesystem::path& dir) {
  const std::string canon = CanonicalizeCachePath(dir.string());
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return DirListingSnap{
        .dir_path = canon,
        .entry_count = 0u,
        .listing_hex = svpp::cache::Blake3Stream::HashBytes(kMissingDirSentinel).ToHex(),
    };
  }
  std::vector<std::string> names;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    std::error_code type_ec;
    if (!entry.is_regular_file(type_ec) || type_ec) {
      continue;
    }
    std::string fname = entry.path().filename().string();
    if (IsIgnoredCacheArtifactName(fname)) {
      continue;
    }
    names.push_back(std::move(fname));
  }
  std::ranges::sort(names);
  svpp::cache::Blake3Stream h;
  h.UpdateLenPrefixed(kDirListingDomain);
  h.UpdateU64(static_cast<uint64_t>(names.size()));
  for (const std::string& n : names) {
    h.UpdateLenPrefixed(n);
  }
  return DirListingSnap{
      .dir_path = canon,
      .entry_count = static_cast<uint32_t>(names.size()),
      .listing_hex = h.Finalize().ToHex(),
  };
}

[[nodiscard]] uint32_t RemapId(uint32_t local_id,
                               const std::unordered_map<uint32_t, uint32_t>& remap) noexcept {
  if (local_id == 0u) {
    return 0u;
  }
  const auto it = remap.find(local_id);
  return it != remap.end() ? it->second : 0u;
}

void RemapLoc(SourceLoc& loc, const std::unordered_map<uint32_t, uint32_t>& remap) noexcept {
  loc.file = RemapId(loc.file, remap);
  loc.expansion_file = RemapId(loc.expansion_file, remap);
}

void RemapOutputLocs(lang::PreprocessOutput& pp_out,
                     const std::unordered_map<uint32_t, uint32_t>& remap) noexcept {
  for (lang::Token& tok : pp_out.tokens) {
    RemapLoc(tok.loc, remap);
  }
  for (lang::ProtectedRegionInfo& pr : pp_out.protected_regions) {
    pr.file_id = RemapId(pr.file_id, remap);
  }
  for (lang::MacroDef& md : pp_out.macro_defs) {
    RemapLoc(md.def_loc, remap);
  }
  for (lang::MacroRef& mr : pp_out.macro_refs) {
    RemapLoc(mr.call_loc, remap);
    RemapLoc(mr.call_end_loc, remap);
    RemapLoc(mr.def_loc, remap);
  }
  for (lang::InactiveRange& ir : pp_out.inactive_ranges) {
    ir.file_id = RemapId(ir.file_id, remap);
  }
}

void RemapPreprocessOutputAndDiags(lang::SourceManager& dst_sm, const lang::SourceManager& src_sm,
                                   const std::vector<uint32_t>& dst_root_fids,
                                   lang::PreprocessOutput& pp_out, DiagnosticBag& pp_diags) {
  std::unordered_map<std::string, uint32_t> existing_paths;
  existing_paths.reserve(dst_sm.Files().size() + src_sm.Files().size());
  for (const lang::SourceFile& sf : dst_sm.Files()) {
    if (!sf.content.empty()) {
      existing_paths.insert_or_assign(sf.path, sf.id);
    } else {
      existing_paths.try_emplace(sf.path, sf.id);
    }
  }

  std::unordered_map<uint32_t, uint32_t> remap;
  remap.reserve(src_sm.Files().size());
  for (const lang::SourceFile& sf : src_sm.Files()) {
    if (sf.id >= 1u && sf.id <= dst_root_fids.size()) {
      remap.emplace(sf.id, dst_root_fids[sf.id - 1u]);
      continue;
    }
    const auto it = existing_paths.find(sf.path);
    if (it != existing_paths.end()) {
      const lang::SourceFile* existing = dst_sm.GetFile(it->second);
      if (existing != nullptr && !existing->content.empty()) {
        remap.emplace(sf.id, it->second);
        continue;
      }
    }
    const uint32_t new_id = dst_sm.AddBuffer(sf.path, sf.content);
    existing_paths.insert_or_assign(sf.path, new_id);
    remap.emplace(sf.id, new_id);
  }

  RemapOutputLocs(pp_out, remap);
  for (Diagnostic& d : pp_diags.MutableDiagnostics()) {
    d.span.file_id = RemapId(d.span.file_id, remap);
    for (DiagnosticNote& note : d.notes) {
      note.span.file_id = RemapId(note.span.file_id, remap);
    }
  }
}

Result<lang::PreprocessOutput> RunPlainPreprocess(CompileResult& result,
                                                  const std::vector<uint32_t>& fids,
                                                  const CompileOptions& options,
                                                  const lang::PreprocessOptions& pp_opts,
                                                  InlineWaiverScannerState* inline_scanner) {
  DiagnosticBag pp_diags;
  pp_diags.SetMaxErrors(0u);
  pp_diags.SetSourceLookup(result.sources->MakeSourceLookup());
  lang::PreprocessOptions local_pp = pp_opts;
  local_pp.diagnostics = &pp_diags;
  auto pp_out = PreprocessFilesWithMacroEscapes(*result.sources, fids, options, local_pp);
  (void)SyncInlineWaiversWithExtras(result, options, inline_scanner);
  result.diagnostics.MergeFrom(pp_diags);
  return pp_out;
}

}  // namespace

void CommitPendingUnitCas(const PendingUnitCasCommit& commit) {
  sv::db::UnitCasStore unit_store(commit.cas_dir);
  const std::filesystem::path svdb_path = unit_store.EntryPath(commit.unit_key);
  bool unit_ready =
      unit_store.Contains(commit.unit_key) && sv::db::MappedSvdbView::Open(svdb_path).has_value();
  if (!unit_ready) {
    unit_ready = WriteAtomicBinaryFile(svdb_path, commit.svdb_bytes).has_value() ||
                 sv::db::MappedSvdbView::Open(svdb_path).has_value();
  }
  if (unit_ready) {
    svpp::cache::CasStore cas_store(commit.cas_dir);
    (void)cas_store.PutDepManifest(commit.base_key, commit.manifest_bytes);
  }
}

Result<UnitPreprocessCasOutcome> TryLoadOrPreprocessUnitWithCas(
    CompileResult& result, const std::vector<uint32_t>& fids, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, InlineWaiverScannerState* inline_scanner) {
  if (auto analyzed_hit =
          TryHydrateFromAnalyzedRegistry(result, fids, options, pp_opts, inline_scanner);
      analyzed_hit.has_value()) {
    return std::move(*analyzed_hit);
  }

  auto fallback_plain = [&]() -> Result<UnitPreprocessCasOutcome> {
    SVPP_ASSIGN_OR_RETURN(auto pp_out,
                          RunPlainPreprocess(result, fids, options, pp_opts, inline_scanner));
    return UnitPreprocessCasOutcome{
        .pp_out = std::move(pp_out),
        .cas_hit = false,
        .line_overrides_applied = false,
        .has_included_files = false,
    };
  };

  if (!options.unit_cache_dir.has_value() || options.unit_cache_dir->empty() || fids.empty() ||
      pp_opts.vfs != nullptr || pp_opts.protect_key_store != nullptr) {
    return fallback_plain();
  }

  std::vector<const lang::SourceFile*> root_files;
  root_files.reserve(fids.size());
  for (uint32_t fid : fids) {
    const lang::SourceFile* sf = result.sources->GetFile(fid);
    if (sf == nullptr || IsSyntheticVirtualPath(sf->path) ||
        sf->content.contains("`pragma protect")) {
      return fallback_plain();
    }
    root_files.push_back(sf);
  }

  std::map<std::string, std::string> sorted_defs;
  for (const auto& [k, v] : pp_opts.initial_defines) {
    sorted_defs[k] = v;
  }
  std::vector<std::pair<std::string, std::string>> defs_vec;
  defs_vec.reserve(sorted_defs.size());
  for (const auto& [k, v] : sorted_defs) {
    defs_vec.emplace_back(k, v);
  }
  std::vector<std::string> canon_incdirs;
  canon_incdirs.reserve(options.include_dirs.size());
  for (const auto& dir : options.include_dirs) {
    canon_incdirs.push_back(CanonicalizeCachePath(dir.string()));
  }

  const sv::db::CompilationUnitMode db_cu_mode = (options.cu_mode == CompilationUnitMode::kSfcu)
                                                     ? sv::db::CompilationUnitMode::kSingleFile
                                                     : sv::db::CompilationUnitMode::kMultiFile;

  // Step 1: Compute base_key over root source path(s), root content digest(s), defines, incdirs,
  // edition, policy, vcs_compat_ops, cu_mode, macro limits, and compiler ABI tag.
  svpp::cache::Blake3Stream base_stream;
  base_stream.UpdateLenPrefixed(kUnitCasBaseDomain);
  base_stream.UpdateU64(static_cast<uint64_t>(root_files.size()));
  svpp::cache::Blake3Stream roots_only_stream;
  std::vector<std::string> root_canon_paths;
  std::vector<svpp::cache::Blake3Digest> root_digests;
  root_canon_paths.reserve(root_files.size());
  root_digests.reserve(root_files.size());
  for (const lang::SourceFile* sf : root_files) {
    const std::string cpath = CanonicalizeCachePath(sf->path);
    const svpp::cache::Blake3Digest dig = svpp::cache::Blake3Stream::HashBytes(sf->content);
    base_stream.UpdateLenPrefixed(cpath);
    base_stream.Update(dig.bytes);
    roots_only_stream.UpdateLenPrefixed(cpath);
    roots_only_stream.Update(dig.bytes);
    root_canon_paths.push_back(cpath);
    root_digests.push_back(dig);
  }
  base_stream.UpdateU64(static_cast<uint64_t>(defs_vec.size()));
  for (const auto& [k, v] : defs_vec) {
    base_stream.UpdateLenPrefixed(k);
    base_stream.UpdateLenPrefixed(v);
  }
  base_stream.UpdateU64(static_cast<uint64_t>(canon_incdirs.size()));
  for (const std::string& d : canon_incdirs) {
    base_stream.UpdateLenPrefixed(d);
  }
  base_stream.UpdateU32(static_cast<uint32_t>(pp_opts.edition_policy.default_edition));
  base_stream.UpdateU32(static_cast<uint32_t>(pp_opts.edition_policy.enabled_editions));
  base_stream.UpdateU64(pp_opts.edition_policy.disabled_features);
  base_stream.UpdateU8(pp_opts.vcs_compat_ops ? 1u : 0u);
  base_stream.UpdateU8(static_cast<uint8_t>(db_cu_mode));
  base_stream.UpdateU32(pp_opts.max_macro_depth);
  base_stream.UpdateU64(pp_opts.max_macro_expansions);
  base_stream.UpdateU64(static_cast<uint64_t>(pp_opts.max_expanded_bytes));
  base_stream.UpdateLenPrefixed(kUnitCasAbiTag);
  const svpp::cache::Blake3Digest base_key = base_stream.Finalize();
  const std::string base_key_hex = base_key.ToHex();

  auto make_unit_key_input = [&](std::vector<std::pair<std::string, sv::Digest256>> includes) {
    sv::db::UnitCasKeyInput in;
    if (root_files.size() == 1u) {
      in.canonical_source_path = root_canon_paths[0];
      in.source_content_digest = ToSvDigest256(root_digests[0]);
    } else {
      in.canonical_source_path = "mfcu:" + base_key_hex;
      in.source_content_digest = ToSvDigest256(roots_only_stream.Finalize());
    }
    in.includes = std::move(includes);
    in.defines = defs_vec;
    in.include_dirs = canon_incdirs;
    in.lrm_edition = pp_opts.edition_policy.default_edition;
    in.edition_policy = pp_opts.edition_policy;
    in.vcs_compat_ops = pp_opts.vcs_compat_ops;
    in.cu_mode = db_cu_mode;
    in.compiler_abi_tag = std::string(kUnitCasAbiTag);
    return in;
  };

  svpp::cache::CasStore cas_store(*options.unit_cache_dir);
  sv::db::UnitCasStore unit_store(*options.unit_cache_dir);

  // Step 2-4: Lookup DepManifest -> verify include-dir listings (anti-shadowing) + dep_files ->
  // hydrate binary .svdb v3 unit.
  if (auto manifest_res = cas_store.LoadDepManifest(base_key);
      manifest_res.has_value() && manifest_res->has_value()) {
    const svpp::cache::DepManifest* dm = (*manifest_res)->root;
    const bool header_ok = dm != nullptr && dm->schema_tag() != nullptr &&
                           dm->schema_tag()->string_view() == kUnitDepManifestSchema &&
                           dm->base_key_hex() != nullptr &&
                           dm->base_key_hex()->string_view() == base_key_hex &&
                           dm->artifact_key_hex() != nullptr;
    if (header_ok) {
      const auto parsed_unit_key = sv::Digest256::FromHex(dm->artifact_key_hex()->string_view());
      bool all_deps_match = parsed_unit_key.has_value();
      std::vector<std::pair<std::string, sv::Digest256>> verified_includes;
      const bool has_recorded_deps = dm->dep_files() != nullptr && dm->dep_files()->size() > 0u;
      if (all_deps_match && has_recorded_deps) {
        // Require searched include-directory snapshots whenever the unit included any files so
        // creating a higher-precedence shadowing header always invalidates the cache.
        if (dm->lib_dirs() == nullptr || dm->lib_dirs()->size() == 0u) {
          all_deps_match = false;
        } else {
          for (const svpp::cache::LibDirSnapshot* lds : *dm->lib_dirs()) {
            if (lds == nullptr || lds->dir_path() == nullptr ||
                lds->listing_blake3_hex() == nullptr) {
              all_deps_match = false;
              break;
            }
            const DirListingSnap cur =
                SnapshotDirectoryListing(std::filesystem::path(lds->dir_path()->string_view()));
            if (cur.entry_count != lds->entry_count() ||
                cur.listing_hex != lds->listing_blake3_hex()->string_view()) {
              all_deps_match = false;
              break;
            }
          }
        }
      }
      if (all_deps_match && dm->dep_files() != nullptr) {
        verified_includes.reserve(dm->dep_files()->size());
        for (const svpp::cache::DepFileEntry* entry : *dm->dep_files()) {
          if (entry == nullptr || entry->path() == nullptr || entry->blake3_hex() == nullptr) {
            all_deps_match = false;
            break;
          }
          const std::string_view dep_path = entry->path()->string_view();
          const auto expected =
              svpp::cache::Blake3Digest::FromHex(entry->blake3_hex()->string_view());
          if (!expected.has_value()) {
            all_deps_match = false;
            break;
          }
          const auto actual = svpp::cache::Blake3Stream::HashFile(std::filesystem::path(dep_path));
          if (!actual.has_value() || *actual != *expected) {
            all_deps_match = false;
            break;
          }
          verified_includes.emplace_back(std::string(dep_path), ToSvDigest256(*actual));
        }
      }
      if (all_deps_match) {
        const sv::Digest256 recomputed =
            sv::db::ComputeUnitCasKey(make_unit_key_input(verified_includes));
        if (recomputed == *parsed_unit_key) {
          auto mapped_view = unit_store.GetMapped(*parsed_unit_key);
          if (mapped_view.has_value() && mapped_view->has_value()) {
            lang::SourceManager hit_sm;
            std::vector<Diagnostic> cached_diags;
            auto hydrated = (*mapped_view)->ReadPreprocessedUnit(hit_sm, &cached_diags);
            if (hydrated.has_value()) {
              // Remap hydrated canonical file IDs back onto caller's existing root fids (preserving
              // exact caller paths for diagnostics & waivers across symlinks and cross-CWD runs).
              std::unordered_map<std::string, uint32_t> existing_dst;
              existing_dst.reserve(result.sources->Files().size() + hit_sm.Files().size());
              for (const lang::SourceFile& dst_sf : result.sources->Files()) {
                existing_dst.try_emplace(dst_sf.path, dst_sf.id);
              }
              std::unordered_map<uint32_t, uint32_t> hit_remap;
              hit_remap.reserve(hit_sm.Files().size());
              for (const lang::SourceFile& hsf : hit_sm.Files()) {
                const std::string hcanon = CanonicalizeCachePath(hsf.path);
                uint32_t dst_id = 0u;
                for (size_t ri = 0u; ri < root_canon_paths.size(); ++ri) {
                  if (hcanon == root_canon_paths[ri]) {
                    dst_id = fids[ri];
                    break;
                  }
                }
                if (dst_id == 0u) {
                  if (const auto eit = existing_dst.find(hsf.path); eit != existing_dst.end()) {
                    dst_id = eit->second;
                  } else {
                    dst_id = result.sources->AddBuffer(hsf.path, {});
                    existing_dst.emplace(hsf.path, dst_id);
                  }
                }
                hit_remap.emplace(hsf.id, dst_id);
              }
              RemapOutputLocs(*hydrated, hit_remap);
              (void)SyncInlineWaiversWithExtras(result, options, inline_scanner);
              for (const std::string& rp : root_canon_paths) {
                result.resolved_dep_files.push_back(rp);
              }
              for (const auto& [inc_p, inc_d] : verified_includes) {
                (void)inc_d;
                result.resolved_dep_files.push_back(inc_p);
              }
              for (Diagnostic& d : cached_diags) {
                d.span.file_id = RemapId(d.span.file_id, hit_remap);
                for (DiagnosticNote& note : d.notes) {
                  note.span.file_id = RemapId(note.span.file_id, hit_remap);
                }
                if (!d.span.file_path.empty()) {
                  const std::string dcanon = CanonicalizeCachePath(d.span.file_path);
                  for (size_t ri = 0u; ri < root_files.size(); ++ri) {
                    if (dcanon == root_canon_paths[ri]) {
                      d.span.file_path = root_files[ri]->path;
                      d.span.file_id = fids[ri];
                      break;
                    }
                  }
                }
                result.diagnostics.Emit(std::move(d));
              }
              ++result.unit_cas_hits;
              return UnitPreprocessCasOutcome{
                  .pp_out = std::move(*hydrated),
                  .cas_hit = true,
                  .line_overrides_applied = true,
                  .has_included_files = !verified_includes.empty(),
              };
            }
          }
        }
      }
    }
  }

  // Step 5: Miss -> preprocess inside a unit-isolated SourceManager keeping callers' exact root
  // paths (preserving diagnostic & inline-waiver filename matching across symlinked temp dirs)
  // while using canonical include directories so included files resolve CWD-independently.
  ++result.unit_cas_misses;

  lang::SourceManager unit_sm;
  for (const std::string& dir : canon_incdirs) {
    unit_sm.AddIncludeDir(std::filesystem::path(dir));
  }
  std::vector<uint32_t> unit_fids;
  unit_fids.reserve(root_files.size());
  for (const lang::SourceFile* sf : root_files) {
    unit_fids.push_back(unit_sm.AddBuffer(sf->path, sf->content));
  }

  DiagnosticBag pp_diags;
  pp_diags.SetMaxErrors(0u);
  pp_diags.SetSourceLookup(unit_sm.MakeSourceLookup());
  lang::PreprocessOptions local_pp = pp_opts;
  local_pp.diagnostics = &pp_diags;
  auto pp_out = PreprocessFilesWithMacroEscapes(unit_sm, unit_fids, options, local_pp);
  if (!pp_out.has_value()) {
    lang::PreprocessOutput empty_pp;
    RemapPreprocessOutputAndDiags(*result.sources, unit_sm, fids, empty_pp, pp_diags);
    (void)SyncInlineWaiversWithExtras(result, options, inline_scanner);
    result.diagnostics.MergeFrom(pp_diags);
    return std::unexpected(std::move(pp_out).error());
  }

  ApplyLineDirectiveOverrides(unit_sm, *pp_out);

  struct DepRec {
    std::string path;
    svpp::cache::Blake3Digest digest;
    uint64_t size_bytes = 0u;
    int64_t mtime_ns = 0;
  };
  std::vector<DepRec> dep_recs;
  std::set<std::string> seen_dep_paths;
  bool has_inc_inline_waivers = false;
  bool any_resetall_or_defnet = false;

  for (const lang::SourceFile& sf : unit_sm.Files()) {
    if (sf.content.contains("`resetall") || sf.content.contains("`default_nettype")) {
      any_resetall_or_defnet = true;
    }
    if (sf.id <= unit_fids.size() || IsSyntheticVirtualPath(sf.path)) {
      continue;
    }
    // Always scan included headers unconditionally (even under --no-inline-waivers) so a later
    // run with inline waivers enabled never loses waivers inside cached headers.
    {
      InlineWaiverTable probe;
      ScanInlineWaivers(sf.path, sf.content, probe);
      if (!probe.Empty()) {
        has_inc_inline_waivers = true;
      }
    }
    const std::string cpath = CanonicalizeCachePath(sf.path);
    if (!seen_dep_paths.insert(cpath).second) {
      continue;
    }
    DepRec dr;
    dr.path = cpath;
    dr.digest = svpp::cache::Blake3Stream::HashBytes(sf.content);
    dr.size_bytes = static_cast<uint64_t>(sf.content.size());
    std::error_code stat_ec;
    const auto fsz = std::filesystem::file_size(std::filesystem::path(cpath), stat_ec);
    if (!stat_ec) {
      dr.size_bytes = static_cast<uint64_t>(fsz);
    }
    stat_ec.clear();
    const auto mtime = std::filesystem::last_write_time(std::filesystem::path(cpath), stat_ec);
    if (!stat_ec) {
      dr.mtime_ns = static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(mtime.time_since_epoch()).count());
    }
    dep_recs.push_back(std::move(dr));
  }
  std::ranges::sort(dep_recs, [](const DepRec& a, const DepRec& b) { return a.path < b.path; });

  const bool has_includes = !dep_recs.empty();
  const bool safe_to_cache = !pp_diags.HasErrors() && pp_out->protected_regions.empty() &&
                             !has_inc_inline_waivers && !(has_includes && any_resetall_or_defnet);
  std::optional<PendingUnitCasCommit> pending_commit;
  if (safe_to_cache) {
    std::vector<std::pair<std::string, sv::Digest256>> inc_pairs;
    std::vector<std::string> inc_paths;
    inc_pairs.reserve(dep_recs.size());
    inc_paths.reserve(dep_recs.size());
    for (const DepRec& dr : dep_recs) {
      inc_pairs.emplace_back(dr.path, ToSvDigest256(dr.digest));
      inc_paths.push_back(dr.path);
    }
    const sv::Digest256 unit_key = sv::db::ComputeUnitCasKey(make_unit_key_input(inc_pairs));
    sv::syntax::ReducedInterfaceSummary summary;
    summary.included_files = std::move(inc_paths);
    summary.had_errors = false;

    // Store canonical paths inside `.svdb`'s file table so cached units hydrate cleanly
    // across different working directories and symlinked temp paths.
    lang::SourceManager svdb_sm;
    for (const lang::SourceFile& sf : unit_sm.Files()) {
      (void)svdb_sm.AddBuffer(CanonicalizeCachePath(sf.path), {});
    }
    auto svdb_bytes = sv::db::SerializePreprocessedUnitSvdb(
        *pp_out, svdb_sm, summary, pp_diags.Diagnostics(), unit_key.Truncate128().lo);
    if (svdb_bytes.has_value()) {
      std::vector<DirListingSnap> dir_snaps;
      if (has_includes) {
        std::set<std::string> searched_dirs;
        for (const std::string& d : canon_incdirs) {
          if (!d.empty()) {
            searched_dirs.insert(d);
          }
        }
        for (const std::string& rp : root_canon_paths) {
          const auto par = std::filesystem::path(rp).parent_path();
          if (!par.empty()) {
            searched_dirs.insert(CanonicalizeCachePath(par.string()));
          }
        }
        for (const DepRec& dr : dep_recs) {
          const auto par = std::filesystem::path(dr.path).parent_path();
          if (!par.empty()) {
            searched_dirs.insert(CanonicalizeCachePath(par.string()));
          }
        }
        std::error_code cwd_ec;
        if (const auto cwd = std::filesystem::current_path(cwd_ec); !cwd_ec && !cwd.empty()) {
          searched_dirs.insert(CanonicalizeCachePath(cwd.string()));
        }
        dir_snaps.reserve(searched_dirs.size());
        for (const std::string& sd : searched_dirs) {
          dir_snaps.push_back(SnapshotDirectoryListing(std::filesystem::path(sd)));
        }
      }

      flatbuffers::FlatBufferBuilder fbb(512u);
      std::vector<flatbuffers::Offset<svpp::cache::DepFileEntry>> fb_deps;
      fb_deps.reserve(dep_recs.size());
      for (const DepRec& dr : dep_recs) {
        const std::string hex = dr.digest.ToHex();
        fb_deps.push_back(svpp::cache::CreateDepFileEntryDirect(
            fbb, dr.path.c_str(), hex.c_str(), dr.size_bytes, dr.mtime_ns));
      }
      std::vector<flatbuffers::Offset<svpp::cache::LibDirSnapshot>> fb_dirs;
      fb_dirs.reserve(dir_snaps.size());
      for (const DirListingSnap& ds : dir_snaps) {
        fb_dirs.push_back(svpp::cache::CreateLibDirSnapshotDirect(
            fbb, ds.dir_path.c_str(), ds.entry_count, ds.listing_hex.c_str()));
      }
      const std::string unit_key_hex = unit_key.ToHex();
      const auto dm_root = svpp::cache::CreateDepManifestDirect(
          fbb, kUnitDepManifestSchema.data(), base_key_hex.c_str(), unit_key_hex.c_str(),
          /*artifact_kind=*/1u, &fb_deps, &fb_dirs, /*defined_units=*/nullptr,
          /*imported_packages=*/nullptr, /*interface_hash_lo=*/0u, /*interface_hash_hi=*/0u);
      svpp::cache::FinishDepManifestBuffer(fbb, dm_root);
      const uint8_t* dm_ptr = fbb.GetBufferPointer();
      pending_commit = PendingUnitCasCommit{
          .cas_dir = *options.unit_cache_dir,
          .base_key = base_key,
          .unit_key = unit_key,
          .svdb_bytes = std::move(*svdb_bytes),
          .manifest_bytes = std::vector<uint8_t>(dm_ptr, dm_ptr + fbb.GetSize()),
      };
    }
  }

  RemapPreprocessOutputAndDiags(*result.sources, unit_sm, fids, *pp_out, pp_diags);
  (void)SyncInlineWaiversWithExtras(result, options, inline_scanner);
  result.diagnostics.MergeFrom(pp_diags);

  return UnitPreprocessCasOutcome{
      .pp_out = std::move(*pp_out),
      .cas_hit = false,
      .line_overrides_applied = true,
      .has_included_files = has_includes,
      .pending_commit = std::move(pending_commit),
  };
}

}  // namespace svpp::frontend::detail
