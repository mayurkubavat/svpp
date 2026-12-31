/// @file cli_ir_cache.hpp
/// @brief Direct-CLI binary `.ircache` key computation, atomic persistence, load/save
///        orchestration, JSON telemetry annotation, and CLI flag parsing (`apps/svpp`).

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "cli_internal.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::cli {

/// Single-source alias of `svpp::sim::kIrCacheSchemaVersion`.
inline constexpr uint32_t kCliIrCacheSchemaVersion = svpp::sim::kIrCacheSchemaVersion;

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

/// Computes a deterministic SHA-256 hex cache key from normalized source files & transitive
/// `` `include `` contents, defines, include dirs, library/top/timescale/lowering flags,
/// `kCliIrCacheSchemaVersion`, and `svpp::sim::kIrCacheLayoutFingerprint`.
[[nodiscard]] svpp::Result<std::string> ComputeDirectCliIrCacheKey(const ParsedInputs& in);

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
