// =============================================================================
// svpp/frontend/ir_partition.hpp — Per-Module Binary IR Partition Cache API
// =============================================================================

/// @file ir_partition.hpp
/// @brief Eligibility planner, parametric header-stub synthesizer, deterministic
///        BLAKE3 cache keying, and FlatBuffers manifest codec for per-module
///        binary IR partition caching.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/cache/ir_partition_generated.h"
#include "svpp/frontend/lower.hpp"
#include "svpp/frontend/msie_split.hpp"
#include "svpp/frontend/separate_compile.hpp"

namespace svpp::frontend {

/// @brief Canonical schema tag recorded in `IrPartitionManifest::schema_tag`.
inline constexpr std::string_view kIrPartitionSchemaTag = "svpp.ir_partition/1";

/// @brief Package dependency descriptor folded into a module partition cache key.
struct IrPartitionPkgImport {
  std::string package_name;         ///< Imported or qualified package identifier.
  uint64_t interface_hash_lo = 0u;  ///< Low 64 bits of 128-bit `.svbmi` interface digest.
  uint64_t interface_hash_hi = 0u;  ///< High 64 bits of 128-bit `.svbmi` interface digest.
  std::string source_hash;          ///< Canonical hex digest of the package source text.
  /// True when the package is referenced in parameter/localparam/generate/range const-eval.
  bool used_in_const_eval = false;
};

/// @brief Child design-unit dependency descriptor for a cached module partition.
struct IrPartitionChildDep {
  std::string unit_name;                 ///< Referenced child design unit name.
  std::string library = "work";          ///< Owning logical library name.
  std::string source_hash;               ///< Canonical hex digest of the child unit source text.
  uint64_t interface_hash_lo = 0u;       ///< Low 64 bits of 128-bit `.svbmi` interface digest.
  uint64_t interface_hash_hi = 0u;       ///< High 64 bits of 128-bit `.svbmi` interface digest.
  bool is_nested_partition_stub = false; ///< True when mounted via a nested partition stub.
};

/// @brief Package and child design-unit import table for one module partition.
struct IrPartitionImportTable {
  std::vector<IrPartitionPkgImport> pkg_imports;  ///< Referenced package dependencies.
  std::vector<IrPartitionChildDep> child_deps;    ///< Transitive child unit dependencies.
};

/// @brief Owned C++ mirror of `svpp::cache::IrPartitionManifest`.
struct IrPartitionManifestData {
  std::string schema_tag = std::string(kIrPartitionSchemaTag);  ///< Manifest schema tag.
  std::string module_name;                ///< Module definition name cached by this partition.
  std::string library = "work";           ///< Logical library supplying `module_name`.
  std::string partition_key_hex;          ///< 64-hex BLAKE3 partition cache key.
  std::string ir_blob_key_hex;            ///< 64-hex BLAKE3 compressed IR payload key.
  std::string module_source_hash;         ///< Canonical hex source hash of `module_name`.
  uint64_t ir_layout_fingerprint = 0u;    ///< Binary IR struct layout fingerprint.
  uint32_t ir_schema_version = 0u;        ///< Binary IR serializer schema version.
  int32_t unit_exp = -9;                  ///< Partition design time unit exponent (base-10 s).
  int32_t precision_exp = -9;             ///< Partition design time precision exponent (base-10 s).
  bool has_non_delay_one_step = false;    ///< True if partition IR has numeric non-`#1step` delays.
  bool has_process_templates = false;     ///< True if partition IR contains `ProcessTemplate`s.
  uint32_t eligibility_flags = 0u;        ///< Stage A eligibility feature bitmask.
  std::vector<PrimaryParamMeta> resolved_params;        ///< Sorted resolved scalar parameters.
  std::vector<PrimaryPortMeta> ports;                   ///< Top-level port descriptors.
  IrPartitionImportTable imports;                       ///< Package and child unit import table.
  std::vector<HrefRule> href_rules;                     ///< Active HREF rules for this partition.
  std::vector<PrimaryExportSignalMeta> export_signals;  ///< Exported internal signals and arrays.
  std::vector<PrimaryExportScopeMeta> export_scopes;    ///< Exported internal subscopes.
};

/// @brief Result of Stage A static partition eligibility analysis for one candidate module.
struct ModulePartitionEligibility {
  bool eligible = false;                              ///< True when candidate passes Stage A.
  std::string reject_reason;                          ///< Reason string when `eligible` is false.
  uint32_t flags = 0u;                                ///< Feature bitmask for manifest telemetry.
  std::unordered_set<std::string> const_eval_packages;  ///< Packages used in const-eval contexts.
  std::vector<std::string> overridable_param_names;   ///< Declared scalar `parameter` names.
  std::unordered_set<std::string> port_names;         ///< Declared top-level port names.
};

/// @brief Computes the deterministic 256-bit BLAKE3 cache key for a module partition specialization.
///
/// Folds `kIrPartitionSchemaTag`, `ir::kIrCacheSchemaVersion`, `ir::kIrCacheLayoutFingerprint`,
/// library, module name, `module_source_hash`, sorted `resolved_params`, sorted `pkg_imports`
/// (always folding 128-bit `.svbmi` `interface_hash_lo`/`hi` and folding `source_hash` ONLY when
/// `used_in_const_eval == true`), sorted `child_deps`, sorted `href_rules`, and relevant
/// `CompileOptions` defines, edition, compilation-unit mode, timescale, and template flags.
///
/// @param manifest Partition metadata and dependency table.
/// @param comp_opts Effective compilation options for this partition.
/// @return Deterministic 256-bit BLAKE3 partition cache key.
[[nodiscard]] cache::Blake3Digest ComputeIrPartitionKey(const IrPartitionManifestData& manifest,
                                                        const CompileOptions& comp_opts);

/// @brief Serializes @p manifest into a verified `svpp::cache::IrPartitionManifest` FlatBuffer.
/// @param manifest Owned partition manifest data to encode.
/// @return Raw uncompressed FlatBuffers byte vector for `CasStore::PutIrPartitionManifest`.
[[nodiscard]] std::vector<uint8_t> EncodeIrPartitionManifest(
    const IrPartitionManifestData& manifest);

/// @brief Decodes a verified `svpp::cache::IrPartitionManifest` table into owned metadata.
/// @param fb Verified FlatBuffers root table (e.g. from `MappedIrPartition::Root()`).
/// @return Owned `IrPartitionManifestData` copy.
[[nodiscard]] IrPartitionManifestData DecodeIrPartitionManifest(
    const cache::IrPartitionManifest& fb);

/// @brief Strictly validates decoded partition manifest identifiers, keys, and schema fields.
/// @param manifest Partition manifest data to validate.
/// @return `OkStatus()` when valid, or `ErrorCode::kIo` describing the invalid field.
[[nodiscard]] Status ValidateIrPartitionManifest(const IrPartitionManifestData& manifest);

/// @brief Performs Stage A static eligibility checks and const-eval package scanning on module
///        @p rec.
///
/// Rejects non-modules, IEEE 1735 protected units, `-mfcu` units with persistent directives or
/// `$unit` mutable variable sharing, `interface`/`modport`/`ref`/unpacked-array ports, upward or
/// sibling XMRs, cross-boundary `defparam`, external `bind` or unexported downward XMR targeting
/// @p rec, and Clause 33 `config` overrides. Also identifies imported packages referenced inside
/// `parameter`/`localparam`/`generate` or packed/unpacked range expressions.
///
/// @param rec Analyzed design-unit record for the candidate module.
/// @param unit_source SystemVerilog source text containing `rec.name`.
/// @param all_unit_sources All `(unit_name, source_text)` pairs in the elaboration closure.
/// @param cu_mode Effective compilation-unit mode (`-mfcu` vs `-sfcu`).
/// @param href_manifest Optional active HREF permission manifest.
/// @param known_packages Optional set of known package names in the elaboration closure.
/// @param comp_opts Optional compilation options supplying `-D` defines, `-I` dirs, and edition.
/// @param transitive_child_mods Optional transitive closure of child modules instantiated by `rec`.
/// @return `ModulePartitionEligibility` with pass/reject verdict and const-eval package set.
[[nodiscard]] ModulePartitionEligibility CheckModulePartitionEligibility(
    const AnalyzedUnitRecord& rec, std::string_view unit_source,
    std::span<const std::pair<std::string, std::string>> all_unit_sources,
    CompilationUnitMode cu_mode, const HrefManifest* href_manifest = nullptr,
    const std::unordered_set<std::string>* known_packages = nullptr,
    const CompileOptions* comp_opts = nullptr,
    const std::unordered_set<std::string>* transitive_child_mods = nullptr);

/// @brief Synthesizes a parametric header-only SystemVerilog stub for @p module_name from
///        @p unit_source.
///
/// Preserves `` `timescale ``, `timeunit`/`timeprecision`, `import` statements, `#(parameter ...)`
/// headers, `parameter`/`localparam` declarations, `typedef`s, and ANSI/non-ANSI port declarations
/// (including parametric widths such as `[W-1:0]`), while stripping all behavioral processes,
/// continuous assignments, child instantiations, subprograms, and assertions. Returns
/// `std::nullopt` on unstrippable constructs (e.g. `generate`-conditional ports or directives).
///
/// @param unit_source SystemVerilog source text containing `module_name`.
/// @param module_name Target module identifier to stub.
/// @return Parametric header-stub SystemVerilog source, or `std::nullopt` if unstrippable.
[[nodiscard]] std::optional<std::string> GenerateParametricHeaderStub(
    std::string_view unit_source, std::string_view module_name);

}  // namespace svpp::frontend
