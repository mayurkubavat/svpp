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

/// @file separate_compile.hpp
/// @brief 3-step separate compilation (`analyze` / `elaborate` / `simulate`),
///        persistent logical libraries, incremental `ElabCache`, and `.svppsnap` snapshots.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::frontend {

/// @brief Kind of top-level SystemVerilog design unit persisted in a logical library.
enum class DesignUnitKind : uint8_t {
  kModule = 0,  ///< `module` design unit.
  kInterface,   ///< `interface` design unit.
  kPackage,     ///< `package` design unit.
  kProgram,     ///< `program` design unit.
  kChecker,     ///< `checker` design unit.
  kConfig,      ///< `config` design unit.
};

/// @brief Returns the lowercase SystemVerilog keyword string for @p k.
/// @param k Design unit kind.
/// @return Keyword string view (`"module"`, `"interface"`, `"package"`, etc.).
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

/// @brief Persistent metadata for one analyzed design unit stored inside a logical library.
struct AnalyzedUnitRecord {
  DesignUnitKind kind = DesignUnitKind::kModule;  ///< Top-level design unit kind.
  std::string name;                               ///< Unit declaration name.
  std::string library = "work";                   ///< Owning logical library name.
  std::string source_path;                        ///< Original input source file path.
  std::string cached_source_relpath;              ///< Relative path under `<lib>/units/`.
  std::string cached_svdb_relpath;                ///< Relative `.svdb` v3 binary unit path.
  uint64_t source_hash = 0;                       ///< FNV-1a digest of preprocessed unit text.
  uint64_t interface_sig_hash = 0;                ///< Low 64 bits of 128-bit `.svbmi` interface hash.
  uint64_t interface_sig_hash_hi = 0;             ///< High 64 bits of 128-bit `.svbmi` interface hash.
  uint64_t param_defaults_hash = 0;               ///< FNV-1a digest of default parameter values.
  std::vector<std::string> referenced_units;      ///< Instantiated module/interface/checker names.
  std::vector<std::string> imported_packages;     ///< Imported or `pkg::` referenced packages.
  std::vector<std::string> included_files;        ///< Canonical included files visited by preprocessor.
  uint32_t analyze_lrm_edition =
      static_cast<uint32_t>(lang::LrmEdition::kSv2023);  ///< Analyze-time IEEE LRM edition.
  uint32_t analyze_enabled_editions =
      lang::EditionPolicy::All().enabled_editions;       ///< Analyze-time enabled editions mask.
  uint64_t analyze_disabled_features =
      lang::EditionPolicy::All().disabled_features;      ///< Analyze-time disabled features mask.
  bool analyze_vcs_compat_ops = false;                   ///< Analyze-time legacy compat flag.
  bool has_resetall_or_defnet = false;                   ///< True if unit uses resetall/nettype.
  bool has_protected_regions = false;                    ///< True if unit had IEEE 1735 regions.
  bool has_included_inline_waivers = false;              ///< True if included headers had waivers.
  bool has_persistent_directives = false;                ///< True if unit alters macro/dir state.
};

/// @brief Persistent logical library manifest stored at `<lib_dir>/<name>/library.json`.
struct LogicalLibrary {
  std::string name = "work";                                  ///< Logical library name.
  std::filesystem::path library_dir;                          ///< Directory backing this library.
  std::vector<AnalyzedUnitRecord> units;                      ///< Analyzed unit records.
  std::unordered_map<std::string, std::string> unit_sources;  ///< `cached_source_relpath -> text`.

  /// @brief Finds an analyzed unit record by @p unit_name within this library.
  /// @param unit_name Design unit identifier to search for.
  /// @return Pointer to matching record, or `nullptr` if absent.
  [[nodiscard]] const AnalyzedUnitRecord* FindUnit(std::string_view unit_name) const noexcept;
};

/// @brief Build-time simulation defaults persisted inside an `ElaboratedSnapshot`.
struct SnapshotRuntimeDefaults {
  /// @brief One SDF annotation bound at elaboration time.
  struct SdfEntry {
    std::filesystem::path path;  ///< SDF file path.
    std::string scope_path;      ///< Optional target instance scope path.
    std::string corner;          ///< Optional delay corner (`"min"`, `"typ"`, `"max"`, or empty).
  };

  std::optional<std::filesystem::path> upf_path;  ///< Bound UPF power-intent file.
  std::vector<SdfEntry> sdf_specs;                ///< Bound SDF delay annotations.
  std::vector<std::filesystem::path> sv_libs;     ///< Bound DPI shared libraries.
  std::vector<std::filesystem::path> sv_roots;    ///< Bound DPI/VPI library search roots.
  std::string xprop_mode;                         ///< Optional X-prop mode (`off|tmerge|xmerge`).
  bool enable_code_cov = false;                   ///< True when code coverage was enabled at build.
  std::optional<std::string> cm_dir;              ///< Default coverage output directory.
  std::optional<std::string> cm_name;             ///< Default coverage output stem.
  std::optional<std::filesystem::path> cm_hier_path;  ///< Optional hierarchy coverage filter file.
  std::optional<std::filesystem::path> kdb_path;      ///< Optional emitted KDB snapshot path.
};

/// @brief Options for Step 1 (`AnalyzeToLibrary` / `sv++ analyze`).
struct AnalyzeOptions {
  std::string work_library = "work";                  ///< Target logical library name (`-work`).
  std::filesystem::path lib_root_dir = ".svpp_libs";  ///< Root directory holding all libraries.
  /// Optional per-library physical directory overrides (`library_name -> dir`).
  std::unordered_map<std::string, std::filesystem::path> library_paths;
  CompileOptions compile_opts;     ///< Preprocessor & parser options.
  bool overwrite_existing = true;  ///< Replace prior units of same name/path.
};

/// @brief Output of Step 1 (`AnalyzeToLibrary`).
struct AnalyzeResult {
  std::string library_name;                        ///< Populated logical library name.
  std::filesystem::path library_manifest_path;     ///< Path to persisted `library.json`.
  std::vector<AnalyzedUnitRecord> analyzed_units;  ///< Units analyzed during this invocation.
  uint32_t unchanged_units = 0;                    ///< Units skipped because source hash matched.
  DiagnosticBag diagnostics;                       ///< Diagnostics emitted during analysis.
  std::shared_ptr<lang::SourceManager> sources;    ///< Source buffers for diagnostic rendering.

  /// @brief Returns true if analysis completed with zero error diagnostics.
  /// @return True iff `!diagnostics.HasErrors()`.
  [[nodiscard]] bool Ok() const noexcept { return !diagnostics.HasErrors(); }
};

/// @brief Bottom-up fingerprint of one elaborated module/interface/program partition.
struct PartitionFingerprint {
  std::string instance_path;        ///< Full hierarchical path of the elaborated instance.
  std::string module_name;          ///< Elaborated module/interface/program name.
  std::string library;              ///< Logical library providing `module_name`.
  uint64_t source_hash = 0;         ///< Source FNV-1a hash of the definition unit.
  uint64_t param_env_hash = 0;      ///< Hash of resolved parameter/localparam values.
  uint64_t interface_sig_hash = 0;  ///< Hash of port/interface signature.
  uint64_t dep_hash = 0;            ///< Combined hash of child instances and imported packages.
  uint64_t combined_hash = 0;       ///< Final Merkle-style partition fingerprint.
  uint32_t signal_count = 0;        ///< Direct signal count in this partition.
  uint32_t array_count = 0;         ///< Direct unpacked array count in this partition.
};

/// @brief Diagnostic summary of incremental elaboration cache reuse and invalidation.
struct ElabCacheStats {
  uint32_t total_partitions = 0;                    ///< Total elaborated instance partitions.
  uint32_t cache_hits = 0;                          ///< Partitions matched in `ElabCache`.
  uint32_t cache_misses = 0;                        ///< Partitions missed in `ElabCache`.
  uint32_t unit_cache_hits = 0;                     ///< Units whose source digest matched cache.
  uint32_t unit_cache_misses = 0;                   ///< Units newly analyzed or changed.
  uint32_t unit_cas_hits = 0;                       ///< Binary `.svdb` v3 unit CAS hits during elab.
  uint32_t unit_cas_misses = 0;                     ///< Binary `.svdb` v3 unit CAS misses during elab.
  uint32_t sema_cache_hits = 0;                     ///< `sv::sema::PartitionedElabCache` hits.
  uint32_t sema_cache_misses = 0;                   ///< `sv::sema::PartitionedElabCache` misses.
  uint32_t ir_partition_hits = 0;                   ///< Per-module binary IR CAS partition hits.
  uint32_t ir_partition_misses = 0;                 ///< Per-module binary IR CAS partition misses.
  uint32_t ir_partition_fallbacks = 0;              ///< Partitioned elab fallbacks to monolithic.
  uint32_t ir_partition_mounted_instances = 0;      ///< Total stub instances mounted from CAS.
  uint64_t ir_partition_link_us = 0;                ///< Pure-IR partition link wall time (us).
  uint64_t elab_wall_us = 0;                        ///< Wall-clock elaboration duration (us).
  std::vector<std::string> hit_partitions;          ///< Instance paths that hit the cache.
  std::vector<std::string> missed_partitions;       ///< Instance paths newly elaborated.
  std::vector<std::string> invalidated_partitions;  ///< Instance paths invalidated since last run.
};

/// @brief Persistent partitioned incremental elaboration cache (in-memory + optional disk storage).
class ElabCache {
 public:
  /// @brief Constructs an in-memory-only elaboration cache.
  ElabCache() = default;

  /// @brief Constructs a disk-backed elaboration cache rooted at @p cache_dir.
  /// @param cache_dir Directory storing `elab_cache.json`.
  explicit ElabCache(std::filesystem::path cache_dir);

  /// @brief Loads cached partition fingerprints and unit digests from disk if present.
  /// @return `OkStatus()` on success (or absent cache file), or `ErrorCode::kIo` on failure.
  [[nodiscard]] Status Load();

  /// @brief Persists cached partition fingerprints and unit digests to disk if `cache_dir` is set.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo` on failure.
  [[nodiscard]] Status Save() const;

  /// @brief Empties all in-memory partition and unit cache tables.
  void Clear() noexcept;

  /// @brief Looks up a previously cached partition by `(@p instance_path, @p combined_hash)`.
  /// @param instance_path Hierarchical instance path.
  /// @param combined_hash Expected Merkle partition fingerprint.
  /// @return True iff an identical partition fingerprint is cached.
  [[nodiscard]] bool HasPartition(std::string_view instance_path,
                                  uint64_t combined_hash) const noexcept;

  /// @brief Returns the previously recorded `combined_hash` for @p instance_path, if any.
  /// @param instance_path Hierarchical instance path.
  /// @return Cached hash, or `std::nullopt` if not previously recorded.
  [[nodiscard]] std::optional<uint64_t> PreviousPartitionHash(
      std::string_view instance_path) const noexcept;

  /// @brief Records or updates a partition fingerprint @p fp in the cache.
  /// @param fp Partition fingerprint to store.
  void RecordPartition(const PartitionFingerprint& fp);

  /// @brief Checks whether a `(@p library, @p unit_name)` source hash was previously cached.
  /// @param library Logical library name.
  /// @param unit_name Design unit name.
  /// @param source_hash FNV-1a source digest.
  /// @return True iff the cached digest equals @p source_hash.
  [[nodiscard]] bool HasUnitDigest(std::string_view library, std::string_view unit_name,
                                   uint64_t source_hash) const noexcept;

  /// @brief Records a `(@p library, @p unit_name)` source hash in the unit cache.
  /// @param library Logical library name.
  /// @param unit_name Design unit name.
  /// @param source_hash FNV-1a source digest to record.
  void RecordUnitDigest(std::string_view library, std::string_view unit_name, uint64_t source_hash);

  /// @brief Returns the number of cached instance partitions.
  /// @return Entry count in `partitions_by_path_`.
  [[nodiscard]] size_t CachedPartitionCount() const noexcept { return partitions_by_path_.size(); }

  /// @brief Returns the configured disk persistence directory (empty if in-memory only).
  /// @return Reference to `cache_dir_`.
  [[nodiscard]] const std::filesystem::path& CacheDir() const noexcept { return cache_dir_; }

  /// @brief Returns the persistent `sv::sema::PartitionedElabCache` owned by this cache.
  /// @return Non-null pointer to the semantic partition cache.
  [[nodiscard]] lang::PartitionedElabCache* SemaPartitionCache();

 private:
  std::filesystem::path cache_dir_;
  std::unordered_map<std::string, PartitionFingerprint> partitions_by_path_;
  std::unordered_map<uint64_t, PartitionFingerprint> partitions_by_hash_;
  std::unordered_map<std::string, uint64_t> unit_source_hashes_;
  std::shared_ptr<lang::PartitionedElabCache> sema_cache_;
};

/// @brief Options for Step 2 (`ElaborateFromLibraries` / `sv++ elaborate`).
struct ElaborateSnapshotOptions {
  std::filesystem::path lib_root_dir = ".svpp_libs";  ///< Root directory of logical libraries.
  /// Optional per-library physical directory overrides (`library_name -> dir`).
  std::unordered_map<std::string, std::filesystem::path> library_paths;
  std::vector<std::string> library_search_order;      ///< Ordered `-L` libraries (default `work`).
  std::optional<std::string> top_module;              ///< Explicit single top module name.
  std::vector<std::string> top_modules;               ///< Explicit multi-top module names.
  std::optional<std::string> config_name;             ///< Explicit IEEE §33 `config` name.
  CompileOptions compile_opts;                        ///< Compilation/elaboration options.
  SnapshotRuntimeDefaults runtime_defaults;           ///< Build-time UPF/SDF/DPI/cov defaults.
  ElabCache* elab_cache = nullptr;                    ///< Optional in-memory incremental cache.
  std::optional<std::filesystem::path> cache_dir;     ///< Optional disk-backed incremental cache.
  std::optional<std::filesystem::path> snapshot_out;  ///< Optional `.svppsnap` output path.
  /// Optional synthetic blackbox stub sources overriding logical library units
  /// (`module_name -> synthetic blackbox stub SystemVerilog text`).
  std::unordered_map<std::string, std::string> unit_stub_overrides;
  /// Optional output receiving collected diagnostics on both success and failure.
  DiagnosticBag* diagnostics_out = nullptr;
  /// Optional output receiving source buffers for diagnostic snippet rendering.
  std::shared_ptr<lang::SourceManager>* sources_out = nullptr;
  /// Enable per-module binary IR partition caching and pure-IR linking during elaboration.
  bool enable_ir_partitions = true;
  /// Worker concurrency limit for partition lowering and linking (`0` = auto, `1` = serial).
  uint32_t max_partition_jobs = 0;
};

/// @brief Result of Step 2 (`ElaborateFromLibraries`) and Step 3 (`LoadElaboratedSnapshot`).
struct ElaboratedSnapshot {
  /// @brief Canonical deduplicated source unit entry persisted inside `.svppsnap`.
  struct ResolvedSourceEntry {
    std::string library;       ///< Logical library supplying this source file.
    std::string virtual_path;  ///< Virtual path recorded in the snapshot.
    uint64_t source_hash = 0;  ///< FNV-1a digest of `content`.
    std::string content;       ///< Preprocessed/captured source text.
  };

  std::string top_module;                                        ///< Primary elaborated top name.
  std::vector<std::string> top_modules;                          ///< All elaborated top names.
  uint64_t design_hash = 0;                                      ///< `ComputeSimDesignHash` value.
  bool ir_partitioned = false;  ///< True when elaborated via per-module binary IR partition linking.
  std::vector<std::string> library_search_order;                 ///< Effective `-L` search order.
  std::unordered_map<std::string, std::string> unit_provenance;  ///< `unit_name -> library`.
  std::vector<PartitionFingerprint> partitions;                  ///< Bottom-up partition digests.
  ElabCacheStats cache_stats;                                    ///< Incremental cache telemetry.
  ir::SimDesign design;                                          ///< Ready-to-run `SimDesign`.
  std::vector<ResolvedSourceEntry> resolved_sources;  ///< Ordered resolved source bundle.
  CompileOptions effective_compile_opts;              ///< Effective compile options.
  SnapshotRuntimeDefaults runtime_defaults;           ///< Persisted build-time runtime defaults.
  std::filesystem::path snapshot_path;                ///< Disk path if saved/loaded.
  DiagnosticBag diagnostics;                          ///< Diagnostics emitted during elaboration.
  std::shared_ptr<lang::SourceManager> sources;       ///< Source buffers for diagnostic rendering.
};

/// @brief Computes a deterministic structural fingerprint of a lowered `SimDesign`.
/// @param design Lowered immutable simulation design.
/// @return 64-bit FNV-1a structural hash.
[[nodiscard]] uint64_t ComputeSimDesignHash(const ir::SimDesign& design) noexcept;

/// @brief Step 1: Analyzes source files into persistent logical library
///        `<lib_root_dir>/<work_library>`.
/// @param files Input SystemVerilog file paths.
/// @param options Library target and compilation options.
/// @return `AnalyzeResult` with analyzed unit records and diagnostics, or an error.
[[nodiscard]] Result<AnalyzeResult> AnalyzeToLibrary(
    const std::vector<std::filesystem::path>& files, const AnalyzeOptions& options);

/// @brief Step 1 (in-memory convenience): Analyzes named virtual buffers into a persistent logical
///        library.
/// @param buffers Pairs of `(virtual_path, source_content)` to analyze.
/// @param options Library target and compilation options.
/// @return `AnalyzeResult` with analyzed unit records and diagnostics, or an error.
[[nodiscard]] Result<AnalyzeResult> AnalyzeBuffersToLibrary(
    const std::vector<std::pair<std::string, std::string>>& buffers, const AnalyzeOptions& options);

/// @brief Loads an existing persistent logical library manifest from
///        `<lib_root_dir>/<library_name>`.
/// @param lib_root_dir Root library storage directory.
/// @param library_name Logical library name.
/// @return Loaded `LogicalLibrary`, or an error if missing or corrupt.
[[nodiscard]] Result<LogicalLibrary> LoadLogicalLibrary(const std::filesystem::path& lib_root_dir,
                                                        std::string_view library_name);

/// @brief Step 2: Elaborates `-top` across persistent logical libraries with optional incremental
///        cache.
/// @param options Elaboration, library search order, cache, and snapshot options.
/// @return `ElaboratedSnapshot` with lowered `SimDesign` and partition fingerprints, or an error.
[[nodiscard]] Result<ElaboratedSnapshot> ElaborateFromLibraries(
    const ElaborateSnapshotOptions& options);

/// @brief Persists an `ElaboratedSnapshot` to disk with FNV-1a integrity checksum.
/// @param snapshot Snapshot to serialize.
/// @param path Destination `.svppsnap` file path.
/// @return `OkStatus()` on success, or `ErrorCode::kIo` on failure.
[[nodiscard]] Status SaveElaboratedSnapshot(const ElaboratedSnapshot& snapshot,
                                            const std::filesystem::path& path);

/// @brief Step 3: Loads and verifies a persisted `.svppsnap` file and reconstructs its `SimDesign`.
/// @param path Path to the `.svppsnap` file.
/// @return Verified `ElaboratedSnapshot`, or an error on I/O, checksum, or compile failure.
[[nodiscard]] Result<ElaboratedSnapshot> LoadElaboratedSnapshot(const std::filesystem::path& path);

/// @brief Loads and checksum-verifies `.svppsnap` metadata & sources without recompiling
///        `SimDesign` (enabling zero-recompile binary IR cache hydration).
/// @param path Path to the `.svppsnap` file.
/// @return Snapshot with empty `design` and populated metadata/options/sources, or an error.
[[nodiscard]] Result<ElaboratedSnapshot> LoadElaboratedSnapshotMetaOnly(
    const std::filesystem::path& path);

}  // namespace svpp::frontend
