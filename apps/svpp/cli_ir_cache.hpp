/// @file cli_ir_cache.hpp
/// @brief Direct-CLI binary `.ircache` key computation, atomic persistence, load/save
///        orchestration, JSON telemetry annotation, and CLI flag parsing (`apps/svpp`).

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::cli {

/// Single-source alias of `svpp::sim::kIrCacheSchemaVersion`.
inline constexpr uint32_t kCliIrCacheSchemaVersion = svpp::sim::kIrCacheSchemaVersion;

/// Result of computing the BLAKE3 base compilation key for direct-CLI `.ircache` reuse.
struct CliIrBaseKeyResult {
  svpp::cache::Blake3Digest digest{};
  bool libmap_ineligible = false;
  std::string inelig_reason;
};

/// Result of validating a verified FlatBuffers `DepManifest` against current files & `-y` dirs.
struct CliDepManifestMatch {
  bool valid = false;
  std::string artifact_key_hex;
  std::string miss_reason;
};

/// Newly built FlatBuffers `DepManifest` bytes together with its deterministic BLAKE3 artifact key.
struct BuiltCliDepManifest {
  std::string artifact_key_hex;
  std::vector<uint8_t> flatbuffer_bytes;
};

/// Canonicalizes a filesystem path for deterministic IR cache keys and launcher scripts.
[[nodiscard]] std::filesystem::path NormalizeIrCachePath(const std::filesystem::path& p);

/// Computes the deterministic BLAKE3 base key (including `-libmap` closure) for `in`.
[[nodiscard]] svpp::Result<CliIrBaseKeyResult> ComputeCliIrBaseKey(const ParsedInputs& in);

/// Re-hashes exact recorded `dep_files` and checks `-y` `lib_dirs` snapshots in `manifest`.
[[nodiscard]] CliDepManifestMatch ValidateCliDepManifest(const svpp::cache::DepManifest& manifest,
                                                         std::string_view expected_base_hex,
                                                         const ParsedInputs& in);

/// Builds a verified FlatBuffers `DepManifest` and BLAKE3 artifact key from preprocessor deps.
[[nodiscard]] svpp::Result<BuiltCliDepManifest> BuildCliDepManifestAndArtifactKey(
    const svpp::cache::Blake3Digest& base_key, const ParsedInputs& in,
    const std::vector<std::string>& resolved_dep_files);

/// Outcome of a CLI binary `.ircache` lookup / save attempt.
enum class IrCacheStatus : uint8_t {
  kDisabled = 0,
  kHit,
  kMissSaved,
  kMissIneligible,
  kMissSaveFailed,
  kMissFallback,
};

/// Structured telemetry describing binary `.ircache` reuse for direct `sv++` and `sv++ simulate`.
struct CliIrCacheReport {
  IrCacheStatus status = IrCacheStatus::kDisabled;
  bool used_binary_cache = false;
  std::filesystem::path cache_path;
  std::string cache_key;
  std::string reason;
};

/// Returns the lowercase machine status string for `status`.
[[nodiscard]] std::string_view IrCacheStatusName(IrCacheStatus status) noexcept;

/// Returns an empty string view when `design` is eligible for binary `.ircache` serialization,
/// or a concise human-readable reason explaining why it is ineligible.
[[nodiscard]] std::string_view BinaryIrCacheIneligibilityReason(
    const svpp::ir::SimDesign& design) noexcept;

/// Consumes `--ir-cache <path>`, `--ir-cache-dir <dir>`, and `--require-ir-cache` flags
/// according to `policy`.
[[nodiscard]] bool TryConsumeIrCacheOption(int argc, char** argv, int& i, ParsedInputs& in,
                                           const CompatOptionPolicy& policy, svpp::Status& err_out);

/// Computes a deterministic BLAKE3 hex base cache key from normalized source files, library
/// files, `-libmap` closure, defines, include dirs, library/top/timescale/lowering flags,
/// `kCliIrCacheSchemaVersion`, and `svpp::sim::kIrCacheLayoutFingerprint`.
/// Transitive `` `include `` dependencies and `-y` library directory snapshots are tracked via
/// verified FlatBuffers `DepManifest` entries in the 2-tier lookup path.
[[nodiscard]] svpp::Result<std::string> ComputeDirectCliIrCacheKey(const ParsedInputs& in);

/// Configures transparent default unit/UVM CAS directory (`comp_opts.unit_cache_dir`) via
/// `svpp::cache::ResolveDefaultCacheDir()`, falling back cleanly if disabled or unwritable.
void ConfigureDefaultUnitCacheDir(svpp::frontend::CompileOptions& comp_opts);

/// Atomically writes a binary `.ircache` file via a same-directory temporary sibling + rename.
[[nodiscard]] svpp::Result<svpp::sim::IrCacheMetadata> SaveSimDesignCacheAtomic(
    const svpp::ir::SimDesign& design, const std::filesystem::path& cache_path,
    std::string_view source_fingerprint);

/// Compiles `in` or hydrates `comp_out.design` directly from `.ircache` when `--ir-cache` /
/// `--ir-cache-dir` is configured, enforcing `--require-ir-cache` and printing diagnostics/errors.
/// Returns `0` on success or the canonical CLI exit code on failure.
[[nodiscard]] int CompileOrLoadIrCacheForCli(const ParsedInputs& in, bool structured_output,
                                             svpp::frontend::CompileResult& comp_out,
                                             CliIrCacheReport& report_out);

/// Emits concise stderr telemetry for ineligibility, save errors, or verbose IR cache runs.
void EmitIrCacheVerboseNote(const CliIrCacheReport& report, const ParsedInputs& in,
                            bool structured_output);

/// Enriches a serialized JSON object (`svpp.run/1` or `svpp.stats/1`) with binary IR cache
/// telemetry fields when `report.status != IrCacheStatus::kDisabled`.
[[nodiscard]] std::string AnnotateJsonWithIrCache(std::string_view json_text,
                                                  const CliIrCacheReport& report);

/// Prints `AnnotateJsonWithIrCache(json_text, report) + "\n"` to CLI stdout.
void PrintAnnotatedJsonLine(std::string_view json_text, const CliIrCacheReport& report);

/// Formats a relocatable 2-step simulation launcher script (`#!/bin/sh` on POSIX, `.bat`/`.ps1`
/// on Windows) that resolves `snapshot_path` relative to the launcher's directory with clean
/// fallback to the absolute snapshot path.
[[nodiscard]] std::string FormatRelocatableSimLauncherScript(
    const std::filesystem::path& launcher_path, const std::filesystem::path& exe_path,
    const std::filesystem::path& abs_snap_path);

}  // namespace svpp::cli
