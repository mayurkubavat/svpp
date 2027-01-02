// =============================================================================
// svpp/frontend/msie_split.hpp — MSIE-Lite Primary Snapshot Extraction, HREF
//                                Manifest Codec, and Blackbox Stub Synthesis
// =============================================================================

/// @file msie_split.hpp
/// @brief MSIE-Lite primary snapshot metadata extraction, FlatBuffers codec,
///        HREF manifest parsing/formatting/auto-discovery, and SystemVerilog
///        blackbox stub synthesis.

#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/cache/primary_snapshot_generated.h"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::frontend {

/// @brief Canonical schema tag recorded in `PrimarySnapshotManifest::schema_tag`.
inline constexpr std::string_view kPrimarySnapshotSchemaTag = "svpp.primary_snapshot/1";

/// @brief Resolved top-level parameter or type parameter exported by a primary snapshot.
struct PrimaryParamMeta {
  std::string name;        ///< Parameter identifier.
  std::string value_text;  ///< Canonical SystemVerilog literal or type text.
  bool is_type = false;    ///< True for `parameter type`, false for value parameters.
};

/// @brief Port direction category recorded for a primary snapshot top-level port.
enum class PrimaryPortDir : uint8_t {
  kInput = 0,   ///< `input` port.
  kOutput = 1,  ///< `output` port.
  kInout = 2,   ///< Bidirectional `inout` port.
  kRef = 3,     ///< Pass-by-reference `ref` port.
};

/// @brief Top-level port descriptor exported by a primary snapshot for stub synthesis.
struct PrimaryPortMeta {
  std::string name;                         ///< Port identifier.
  PrimaryPortDir dir = PrimaryPortDir::kInput;  ///< Port direction.
  uint32_t width = 1u;                      ///< Total packed bit width (`>= 1`).
  bool is_signed = false;                   ///< True when the port has signed semantics.
  bool four_state = true;                   ///< True for 4-state (`logic`/`wire`), false for `bit`.
  bool is_net = false;                      ///< True when backed by a resolved net kind.
  NetKind net_kind = NetKind::kVar;         ///< IEEE 1800 net resolution kind.
  int32_t packed_msb = 0;                   ///< Declared packed left/MSB bound.
  int32_t packed_lsb = 0;                   ///< Declared packed right/LSB bound.
  /// Flattened `(left, right)` bound pairs for unpacked dimensions (`[l0, r0, l1, r1, ...]`).
  std::vector<int32_t> unpacked_dims;
};

/// @brief Internal signal or fixed unpacked array exported across an HREF boundary.
struct PrimaryExportSignalMeta {
  std::string rel_path;              ///< DUT-relative hierarchical path (root prefix stripped).
  uint32_t width = 1u;               ///< Scalar/vector or array element bit width (`>= 1`).
  bool is_signed = false;            ///< True when signal/element is signed.
  bool four_state = true;            ///< True for 4-state storage, false for 2-state.
  bool is_net = false;               ///< True when backed by a resolved net kind.
  NetKind net_kind = NetKind::kVar;  ///< IEEE 1800 net resolution kind.
  bool is_array = false;             ///< True for fixed unpacked arrays, false for packed signals.
  uint32_t array_elem_count = 0u;    ///< Total element count when @ref is_array is true.
  int32_t array_low = 0;             ///< Declared left/low bound of outer dimension when array.
  int32_t array_high = 0;            ///< Declared right/high bound of outer dimension when array.
  /// Flattened `(left, right)` bound pairs for all unpacked array dimensions (`[l0, r0, ...]`).
  std::vector<int32_t> array_dims;
};

/// @brief Internal hierarchical scope exported across an HREF boundary for stub synthesis.
struct PrimaryExportScopeMeta {
  std::string rel_path;       ///< DUT-relative hierarchical scope path (root prefix stripped).
  std::string module_name;    ///< Original elaborated module or interface definition name.
  bool is_interface = false;  ///< True when the exported scope is a SystemVerilog `interface`.
};

/// @brief Owned C++ mirror of `svpp::cache::PrimarySnapshotManifest`.
struct PrimarySnapshotMetadata {
  std::string schema_tag = std::string(kPrimarySnapshotSchemaTag);  ///< Manifest schema tag.
  std::string top_module;                ///< Primary DUT top module definition name.
  std::string primary_key_hex;           ///< 64-hex BLAKE3 primary snapshot key.
  std::string ir_blob_key_hex;           ///< 64-hex BLAKE3 compressed IR payload key.
  uint64_t ir_layout_fingerprint = 0u;   ///< Binary IR struct layout fingerprint.
  uint32_t ir_schema_version = 0u;       ///< Binary IR serializer schema version.
  int32_t unit_exp = -9;                 ///< Primary design time unit exponent (base-10 s).
  int32_t precision_exp = -9;            ///< Primary design time precision exponent (base-10 s).
  bool has_non_delay_one_step = false;   ///< True if primary IR contains numeric non-`#1step` delays.
  std::vector<PrimaryParamMeta> params;  ///< Resolved top-level parameters/localparams.
  std::vector<PrimaryPortMeta> ports;    ///< Top-level port descriptors in declaration order.
  std::vector<HrefRule> href_rules;      ///< Active cross-snapshot HREF permission rules.
  std::vector<PrimaryExportSignalMeta> export_signals;  ///< Exported internal signals and arrays.
  std::vector<PrimaryExportScopeMeta> export_scopes;    ///< Exported internal subscopes.
  std::vector<std::string> source_dep_files;            ///< Canonical primary source dependencies.
};

/// @brief Parses a line-oriented HREF manifest file from disk.
/// @param path Filesystem path to the HREF manifest file.
/// @return Parsed `HrefManifest` on success, or `ErrorCode::kIo`/`ErrorCode::kInvalidOption`.
[[nodiscard]] Result<HrefManifest> ParseHrefFile(const std::filesystem::path& path);

/// @brief Parses a line-oriented HREF manifest from in-memory text.
///
/// Blank lines and comments (`# ...` or `// ...`) are ignored. Each rule line has the form
/// `<path_pattern> [<perms>...]` where `<perms>` accepts `R`, `D`, `F`, `X`, combinations such
/// as `RF`/`RX`/`RDFX`, or `+rwc`-style flags (omitted permissions default to `kRead`).
///
/// @param text In-memory HREF manifest text.
/// @return Parsed `HrefManifest` on success, or `ErrorCode::kInvalidOption` on syntax error.
[[nodiscard]] Result<HrefManifest> ParseHrefText(std::string_view text);

/// @brief Formats an `HrefManifest` into canonical line-oriented text.
/// @param manifest HREF manifest to serialize.
/// @return Canonical multi-line text accepted losslessly by `ParseHrefText`.
[[nodiscard]] std::string FormatHrefManifest(const HrefManifest& manifest);

/// @brief Scans testbench source files to auto-discover an initial `HrefManifest`.
///
/// Discovers instantiations of @p primary_top_module, hierarchical XMR accesses (classifying
/// read/drive/force permissions from syntactic context and HDL backdoor calls), and `bind`
/// directives targeting @p primary_top_module or its subscopes.
///
/// @param tb_files Secondary/testbench SystemVerilog source files to scan.
/// @param primary_top_module Primary DUT top module name instantiated by the testbench.
/// @param include_dirs Optional preprocessor include search directories.
/// @param defines Optional preprocessor macro definitions.
/// @return Discovered `HrefManifest`, or an error if a file cannot be opened or preprocessed.
[[nodiscard]] Result<HrefManifest> AutoExtractHrefManifestFromTb(
    std::span<const std::filesystem::path> tb_files, std::string_view primary_top_module,
    std::span<const std::filesystem::path> include_dirs = {},
    const std::unordered_map<std::string, std::string>& defines = {});

/// @brief Extracts top-level boundary metadata and HREF-exported symbols from a primary design.
/// @param primary_design Lowered immutable primary DUT `SimDesign`.
/// @param href Active cross-snapshot HREF permission manifest.
/// @param dep_files Optional canonical dependency file paths recorded into the manifest.
/// @return Populated `PrimarySnapshotMetadata`, or `ErrorCode::kElaboration` if no root scope.
[[nodiscard]] Result<PrimarySnapshotMetadata> ExtractPrimarySnapshotMetadata(
    const ir::SimDesign& primary_design, const HrefManifest& href,
    std::span<const std::string> dep_files = {});

/// @brief Serializes @p meta into a verified `svpp::cache::PrimarySnapshotManifest` FlatBuffer.
/// @param meta Owned primary snapshot metadata to encode.
/// @return Raw uncompressed FlatBuffers byte vector ready for `CasStore::PutPrimarySnapshotManifest`.
[[nodiscard]] std::vector<uint8_t> EncodePrimarySnapshotManifest(
    const PrimarySnapshotMetadata& meta);

/// @brief Decodes a verified `svpp::cache::PrimarySnapshotManifest` table into owned metadata.
/// @param fb Verified FlatBuffers root table (e.g. from `MappedPrimarySnapshot::Root()`).
/// @return Owned `PrimarySnapshotMetadata` copy.
[[nodiscard]] PrimarySnapshotMetadata DecodePrimarySnapshotManifest(
    const svpp::cache::PrimarySnapshotManifest& fb);

/// @brief Validates decoded primary snapshot metadata before blackbox stub synthesis.
///
/// Verifies that `meta.schema_tag` matches `kPrimarySnapshotSchemaTag`, `meta.top_module` is a
/// valid SystemVerilog identifier, and every port name, parameter name/value, and dot-separated
/// exported scope/signal identifier segment is syntactically valid (failing closed on tampered or
/// malformed manifests).
///
/// @param meta Primary snapshot metadata to validate.
/// @return `OkStatus()` when valid, or `ErrorCode::kIo` describing the invalid field.
[[nodiscard]] Status ValidatePrimarySnapshotMetadata(const PrimarySnapshotMetadata& meta);

/// @brief Synthesizes a valid, warning-free IEEE 1800-2023 SystemVerilog blackbox stub for
///        secondary elaboration against a precompiled primary snapshot.
///
/// Emits `module <top_module> #(...) (...);` with exact port directions, types, widths,
/// signedness, 4-state/net kinds, and nested synthetic submodules (`__svpp_stub_*`) declaring
/// all HREF-exported subscopes, internal signals, and fixed arrays at their exact relative
/// hierarchical paths.
///
/// @param meta Extracted or decoded primary snapshot metadata.
/// @return Complete SystemVerilog source text for the blackbox stub.
[[nodiscard]] std::string GeneratePrimaryBlackboxStub(const PrimarySnapshotMetadata& meta);

}  // namespace svpp::frontend
