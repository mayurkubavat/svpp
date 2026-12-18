// =============================================================================
// svpp/frontend/separate_compile.hpp — 3-Step Separate Compilation & Elab Cache
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements a persistent 3-step SystemVerilog compilation workflow:
//
//   1. ANALYZE   (`AnalyzeToLibrary` / `sv++ analyze -work <lib> ...`)
//      Preprocesses and syntax-validates source files, extracts declared design
//      units (modules, interfaces, packages, programs, checkers, configs),
//      cross-unit references, and FNV-1a source/interface signatures, and
//      persists them to `<lib_dir>/<lib>/library.json` + `units/*.sv`.
//
//   2. ELABORATE (`ElaborateFromLibraries` / `sv++ elaborate -top <top> -L ...`)
//      Resolves cross-library unit dependencies in strict `-L` search order,
//      computes bottom-up hierarchical `PartitionFingerprint`s keyed on source
//      hash, resolved parameters, port/interface signatures, and child/package
//      dependency hashes against an in-memory or disk-backed `ElabCache`, and
//      emits a checksum-verified `.svppsnap` simulation snapshot.
//
//   3. SIMULATE  (`LoadElaboratedSnapshot` / `sv++ simulate <snapshot>`)
//      Loads a persisted `.svppsnap` snapshot, verifies its integrity checksum
//      and design fingerprint, and returns the ready-to-run `ir::SimDesign`.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::frontend {

/// Kind of top-level SystemVerilog design unit persisted in a logical library.
enum class DesignUnitKind : uint8_t {
  kModule = 0,
  kInterface,
  kPackage,
  kProgram,
  kChecker,
  kConfig,
};

[[nodiscard]] constexpr std::string_view DesignUnitKindName(DesignUnitKind k) noexcept {
  switch (k) {
    case DesignUnitKind::kModule:
      return "module";
    case DesignUnitKind::kInterface:
      return "interface";
    case DesignUnitKind::kPackage:
      return "package";
    case DesignUnitKind::kProgram:
      return "program";
    case DesignUnitKind::kChecker:
      return "checker";
    case DesignUnitKind::kConfig:
      return "config";
  }
  return "module";
}

/// Persistent metadata for one analyzed design unit stored inside a logical library.
struct AnalyzedUnitRecord {
  DesignUnitKind kind = DesignUnitKind::kModule;
  std::string name;
  std::string library = "work";
  std::string source_path;
  std::string cached_source_relpath;
  uint64_t source_hash = 0;
  uint64_t interface_sig_hash = 0;
  uint64_t param_defaults_hash = 0;
  std::vector<std::string> referenced_units;
  std::vector<std::string> imported_packages;
};

/// Persistent logical library manifest stored at `<lib_dir>/<name>/library.json`.
struct LogicalLibrary {
  std::string name = "work";
  std::filesystem::path library_dir;
  std::vector<AnalyzedUnitRecord> units;
  std::unordered_map<std::string, std::string> unit_sources;  ///< `cached_source_relpath -> text`

  [[nodiscard]] const AnalyzedUnitRecord* FindUnit(std::string_view unit_name) const noexcept;
};

/// Options for Step 1 (`AnalyzeToLibrary` / `sv++ analyze`).
struct AnalyzeOptions {
  std::string work_library = "work";
  std::filesystem::path lib_root_dir = ".svpp_libs";
  CompileOptions compile_opts;
  /// When true, replaces previous units from the same source path or unit name in this library.
  bool overwrite_existing = true;
};

/// Output of Step 1 (`AnalyzeToLibrary`).
struct AnalyzeResult {
  std::string library_name;
  std::filesystem::path library_manifest_path;
  std::vector<AnalyzedUnitRecord> analyzed_units;
  DiagnosticBag diagnostics;
  std::shared_ptr<lang::SourceManager> sources;

  [[nodiscard]] bool Ok() const noexcept { return !diagnostics.HasErrors(); }
};

/// Bottom-up fingerprint of one elaborated module/interface/program partition.
struct PartitionFingerprint {
  std::string instance_path;
  std::string module_name;
  std::string library;
  uint64_t source_hash = 0;
  uint64_t param_env_hash = 0;
  uint64_t interface_sig_hash = 0;
  uint64_t dep_hash = 0;
  uint64_t combined_hash = 0;
  uint32_t signal_count = 0;
  uint32_t array_count = 0;
};

/// Diagnostic summary of incremental elaboration cache reuse and invalidation.
struct ElabCacheStats {
  uint32_t total_partitions = 0;
  uint32_t cache_hits = 0;
  uint32_t cache_misses = 0;
  uint32_t unit_cache_hits = 0;
  uint32_t unit_cache_misses = 0;
  uint64_t elab_wall_us = 0;
  std::vector<std::string> hit_partitions;
  std::vector<std::string> missed_partitions;
  std::vector<std::string> invalidated_partitions;
};

/// Persistent partitioned incremental elaboration cache (in-memory + optional disk persistence).
class ElabCache {
 public:
  ElabCache() = default;
  explicit ElabCache(std::filesystem::path cache_dir);

  /// Loads cached partition fingerprints & unit digests from disk if present.
  [[nodiscard]] Status Load();

  /// Persists cached partition fingerprints & unit digests to disk if `cache_dir` is set.
  [[nodiscard]] Status Save() const;

  void Clear() noexcept;

  /// Looks up a previously cached partition by `(instance_path, combined_hash)`.
  [[nodiscard]] bool HasPartition(std::string_view instance_path,
                                  uint64_t combined_hash) const noexcept;

  /// Returns the previously recorded `combined_hash` for `instance_path`, if any.
  [[nodiscard]] std::optional<uint64_t> PreviousPartitionHash(
      std::string_view instance_path) const noexcept;

  /// Records/updates a partition fingerprint in the cache.
  void RecordPartition(const PartitionFingerprint& fp);

  /// Checks whether a `(library, unit_name)` source hash was previously cached.
  [[nodiscard]] bool HasUnitDigest(std::string_view library, std::string_view unit_name,
                                   uint64_t source_hash) const noexcept;

  /// Records a `(library, unit_name)` source hash in the unit cache.
  void RecordUnitDigest(std::string_view library, std::string_view unit_name, uint64_t source_hash);

  [[nodiscard]] size_t CachedPartitionCount() const noexcept { return partitions_by_path_.size(); }
  [[nodiscard]] const std::filesystem::path& CacheDir() const noexcept { return cache_dir_; }

 private:
  std::filesystem::path cache_dir_;
  /// `instance_path -> latest PartitionFingerprint`
  std::unordered_map<std::string, PartitionFingerprint> partitions_by_path_;
  /// `combined_hash -> PartitionFingerprint` (supports moved/sibling identical partitions)
  std::unordered_map<uint64_t, PartitionFingerprint> partitions_by_hash_;
  /// `"lib::unit" -> source_hash`
  std::unordered_map<std::string, uint64_t> unit_source_hashes_;
};

/// Options for Step 2 (`ElaborateFromLibraries` / `sv++ elaborate`).
struct ElaborateSnapshotOptions {
  std::filesystem::path lib_root_dir = ".svpp_libs";
  std::vector<std::string> library_search_order;  ///< Ordered `-L` libraries (defaults to `work`).
  std::optional<std::string> top_module;
  std::optional<std::string> config_name;
  CompileOptions compile_opts;
  ElabCache* elab_cache = nullptr;                    ///< Optional in-memory incremental cache.
  std::optional<std::filesystem::path> cache_dir;     ///< Optional disk-backed incremental cache.
  std::optional<std::filesystem::path> snapshot_out;  ///< Optional `.svppsnap` output file path.
};

/// Result of Step 2 (`ElaborateFromLibraries`) and Step 3 (`LoadElaboratedSnapshot`).
struct ElaboratedSnapshot {
  std::string top_module;
  uint64_t design_hash = 0;
  std::vector<std::string> library_search_order;
  std::unordered_map<std::string, std::string> unit_provenance;  ///< `unit_name -> library`
  std::vector<PartitionFingerprint> partitions;
  ElabCacheStats cache_stats;
  ir::SimDesign design;
  /// Canonical resolved source bundle (ordered, deduplicated) persisted inside `.svppsnap`.
  struct ResolvedSourceEntry {
    std::string library;
    std::string virtual_path;
    uint64_t source_hash = 0;
    std::string content;
  };
  std::vector<ResolvedSourceEntry> resolved_sources;
  CompileOptions effective_compile_opts;
  std::filesystem::path snapshot_path;
};

/// Computes a deterministic structural fingerprint of a lowered `SimDesign`.
[[nodiscard]] uint64_t ComputeSimDesignHash(const ir::SimDesign& design) noexcept;

/// Step 1: Analyzes source files into persistent logical library `<lib_root_dir>/<work_library>`.
[[nodiscard]] Result<AnalyzeResult> AnalyzeToLibrary(
    const std::vector<std::filesystem::path>& files, const AnalyzeOptions& options);

/// Step 1 (in-memory convenience): Analyzes named virtual buffers into a persistent logical
/// library.
[[nodiscard]] Result<AnalyzeResult> AnalyzeBuffersToLibrary(
    const std::vector<std::pair<std::string, std::string>>& buffers, const AnalyzeOptions& options);

/// Loads an existing persistent logical library manifest from `<lib_root_dir>/<library_name>`.
[[nodiscard]] Result<LogicalLibrary> LoadLogicalLibrary(const std::filesystem::path& lib_root_dir,
                                                        std::string_view library_name);

/// Step 2: Elaborates `-top` across persistent logical libraries with optional incremental cache.
[[nodiscard]] Result<ElaboratedSnapshot> ElaborateFromLibraries(
    const ElaborateSnapshotOptions& options);

/// Persists an `ElaboratedSnapshot` to disk with FNV-1a integrity checksum.
[[nodiscard]] Status SaveElaboratedSnapshot(const ElaboratedSnapshot& snapshot,
                                            const std::filesystem::path& path);

/// Step 3: Loads and verifies a persisted `.svppsnap` file and reconstructs its `SimDesign`.
[[nodiscard]] Result<ElaboratedSnapshot> LoadElaboratedSnapshot(const std::filesystem::path& path);

}  // namespace svpp::frontend
