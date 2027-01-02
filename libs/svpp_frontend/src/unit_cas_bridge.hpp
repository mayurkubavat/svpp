/// @file unit_cas_bridge.hpp
/// @brief Persistent `.svdb` v3 binary compilation-unit CAS bridge (`sv::db::UnitCasStore` +
///        `svpp::cache::CasStore` two-tier `DepManifest`), macro-escape preprocessing, and
///        analyzed `.svdb` unit hydration for `ElaborateFromLibraries`.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/base/hash.hpp"
#include "svpp/base/error.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/lower.hpp"
#include "timescale_unit.hpp"

namespace svpp::frontend::detail {

/// Canonicalizes a filesystem path for deterministic cache keys and `DepManifest` entries.
[[nodiscard]] std::string CanonicalizeCachePath(std::string_view raw);

/// Atomically writes binary bytes to `target` using a non-throwing entropy-salted temp file.
[[nodiscard]] Status WriteAtomicBinaryFile(const std::filesystem::path& target,
                                           std::span<const uint8_t> data);

/// IEEE 1800-2023 §22.5.1 preprocessing with `` `\`" `` stringification escape normalization.
/// When escape normalization triggers, `sources` is updated to match the returned token file IDs.
[[nodiscard]] Result<lang::PreprocessOutput> PreprocessFilesWithMacroEscapes(
    lang::SourceManager& sources, const std::vector<uint32_t>& fids, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts);

/// Metadata describing an analyzed `units/<hash>.svdb` binary unit persisted by `analyze`.
struct PrebuiltUnitSvdb {
  std::filesystem::path svdb_path;
  std::string virtual_path;
  svpp::cache::Blake3Digest source_content_digest{};
  uint64_t source_hash = 0;
  std::vector<std::string> included_files;
  std::unordered_map<std::string, std::string> analyze_defines;
  std::vector<std::string> analyze_include_dirs;
  uint32_t analyze_lrm_edition = static_cast<uint32_t>(lang::LrmEdition::kSv2023);
  uint32_t analyze_enabled_editions = lang::EditionPolicy::All().enabled_editions;
  uint64_t analyze_disabled_features = lang::EditionPolicy::All().disabled_features;
  bool analyze_vcs_compat_ops = false;
  bool has_resetall_or_defnet = false;
  bool has_protected_regions = false;
  bool has_included_inline_waivers = false;
  bool has_persistent_directives = false;
};

/// Thread-local RAII registry exposing analyzed `.svdb` v3 units (indexed 1:1 by file order)
/// during `ElaborateFromLibraries` to eliminate cross-library `vpath` collisions.
class ScopedAnalyzedSvdbRegistry {
 public:
  explicit ScopedAnalyzedSvdbRegistry(
      const std::vector<std::optional<PrebuiltUnitSvdb>>* entries) noexcept;
  ~ScopedAnalyzedSvdbRegistry() noexcept;

  ScopedAnalyzedSvdbRegistry(const ScopedAnalyzedSvdbRegistry&) = delete;
  ScopedAnalyzedSvdbRegistry& operator=(const ScopedAnalyzedSvdbRegistry&) = delete;

 private:
  const std::vector<std::optional<PrebuiltUnitSvdb>>* prev_ = nullptr;
};

/// Deferred CAS publication payload committed only after directive/timescale checks pass.
struct PendingUnitCasCommit {
  std::filesystem::path cas_dir;
  svpp::cache::Blake3Digest base_key{};
  sv::Digest256 unit_key{};
  std::vector<uint8_t> svdb_bytes;
  std::vector<uint8_t> manifest_bytes;
};

/// Outcome of loading or preprocessing a compilation unit through the binary `.svdb` v3 CAS.
struct UnitPreprocessCasOutcome {
  lang::PreprocessOutput pp_out;
  bool cas_hit = false;
  bool line_overrides_applied = false;
  bool has_included_files = false;
  std::optional<PendingUnitCasCommit> pending_commit;
};

/// Two-tier `DepManifest` + `sv::db::UnitCasStore` binary unit loader/populator.
///
/// Checks:
///   1. Active `ScopedAnalyzedSvdbRegistry` (analyzed `units/<hash>.svdb` hydration),
///   2. Persistent `options.unit_cache_dir` (`CasStore::LoadDepManifest` + include-dir listing
///      shadowing check + dep file re-hash + `sv::db::UnitCasStore::GetMapped`),
///   3. Falls back to `PreprocessFilesWithMacroEscapes`, preparing `pending_commit` to be
///      published via `CommitPendingUnitCas` once directive/timescale checks succeed.
[[nodiscard]] Result<UnitPreprocessCasOutcome> TryLoadOrPreprocessUnitWithCas(
    CompileResult& result, const std::vector<uint32_t>& fids, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, InlineWaiverScannerState* inline_scanner);

/// Publishes a deferred `.svdb` v3 blob and `DepManifest` after all unit checks pass.
void CommitPendingUnitCas(const PendingUnitCasCommit& commit);

/// Syncs Layer 3 inline waivers from `result.sources` and optional extra included header paths.
[[nodiscard]] bool SyncInlineWaiversWithExtras(
    CompileResult& result, const CompileOptions& options, InlineWaiverScannerState* inline_scanner,
    std::span<const std::string> extra_included_waiver_files = {});

/// Attempts to hydrate `fids` directly from the active `ScopedAnalyzedSvdbRegistry`.
[[nodiscard]] std::optional<UnitPreprocessCasOutcome> TryHydrateFromAnalyzedRegistry(
    CompileResult& result, const std::vector<uint32_t>& fids, const CompileOptions& options,
    const lang::PreprocessOptions& pp_opts, InlineWaiverScannerState* inline_scanner);

/// Computes a 64-bit FNV-1a digest over preprocessed tokens and directive transitions.
[[nodiscard]] uint64_t HashAnalyzePreprocessUnit(const lang::PreprocessOutput& pp) noexcept;

/// Computes a 32-hex-char BLAKE3 filename key covering tokens, directives, edition/policy,
/// compatibility flags, source path, included files, and preprocessor diagnostics.
[[nodiscard]] std::string ComputeAnalyzeSvdbKeyHex(const lang::PreprocessOutput& pp,
                                                   const lang::PreprocessOptions& pp_opts,
                                                   std::string_view source_path,
                                                   std::span<const std::string> included_files,
                                                   std::span<const Diagnostic> diags);

/// Returns true if `text` contains any persistent compiler directive affecting `-mfcu` siblings.
[[nodiscard]] bool ContainsPersistentDirectives(std::string_view text) noexcept;

/// Extracts per-element timescales directly from a cached `PreprocessOutput`'s recorded
/// `timescales` transitions and token stream without replaying the preprocessor.
void CollectUnitTimescalesFromCachedOutput(CompileResult& result, const CompileOptions& options,
                                           const lang::PreprocessOutput& pp_out,
                                           UnitDirectiveInfo& out);

}  // namespace svpp::frontend::detail
