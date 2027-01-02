// =============================================================================
// svpp/dpi/native_so_cache.hpp — Content-Addressed Per-Template `.o` & Linked
// `.so`/`.dylib` Compilation Cache for Native Split/Fused C++20 Models
// =============================================================================

/// @file native_so_cache.hpp
/// @brief Content-addressed object (`.o`) and shared-library (`.dylib`/`.so`)
///        compilation cache for standalone native C++20 models.
///
/// Sits in `svpp_dpi` (outside sandboxed Mac App Store binaries) and combines
/// `svpp::cache::CasStore` (BLAKE3 + Zstd) with safe argument-vector compiler
/// invocation and atomic `rename()` publication so macOS `dlopen` never sees
/// an in-place overwritten `.dylib`.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

#include "svpp/base/error.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

/// @brief ABI/key schema version folded into all native `.o` and `.so`/`.dylib` CAS keys.
inline constexpr uint32_t kNativeCodegenAbiVersion = 1u;

/// @brief Configuration options controlling content-addressed native object/library caching.
struct NativeCacheOptions {
  /// @brief Optional explicit CAS root directory; uses `ResolveDefaultCacheDir()` when unset.
  std::optional<std::filesystem::path> cache_dir;
  /// @brief Disables CAS lookups and writes when `true` (always compiles and links fresh).
  bool disable_cache = false;
  /// @brief Maximum parallel compiler worker threads for cache-missed translation units.
  uint32_t compile_jobs = 1u;
};

/// @brief Per-invocation cache hit/miss counters populated by cached native compile calls.
struct NativeCompileCacheStats {
  /// @brief Number of translation units satisfied directly from the `"native_obj"` CAS.
  uint32_t obj_hits = 0u;
  /// @brief Number of translation units compiled from source after a `"native_obj"` CAS miss.
  uint32_t obj_misses = 0u;
  /// @brief True when the linked `.dylib`/`.so` was materialized directly from `"native_so"`.
  bool linked_so_hit = false;
};

/// @brief Compiles monolithic fused C++20 export artifacts into a loadable shared library
///        (`.dylib`/`.so`) using the content-addressed `"native_obj"` and `"native_so"` CAS.
/// @param artifacts Generated source and header paths from `EmitNativeFusedModel()`.
/// @param output_lib Destination path for the compiled shared library (published via atomic
///                   `rename()`).
/// @param cache_opts Cache directory, disable flag, and compile parallelism options.
/// @param stats Optional output pointer receiving object and linked-library cache hit/miss stats.
/// @return Path to the materialized shared library on success, or a compiler/I/O error status.
[[nodiscard]] Result<std::filesystem::path> CompileNativeEmbedLibraryCached(
    const NativeExportArtifacts& artifacts, const std::filesystem::path& output_lib,
    const NativeCacheOptions& cache_opts = {}, NativeCompileCacheStats* stats = nullptr);

/// @brief Compiles split multi-TU C++20 export artifacts into a loadable shared library
///        (`.dylib`/`.so`) using per-unit `"native_obj"` and linked `"native_so"` CAS caching.
///
/// Unchanged `<pfx>_tmpl_<tid>.cpp` translation units reuse cached `.o` objects across
/// wrapper edits and signal renumbering, recompiling only modified units (typically `driver`)
/// before linking and atomically publishing @p output_lib.
/// @param artifacts Generated headers and split translation units from `EmitNativeSplitModel()`.
/// @param output_lib Destination path for the compiled shared library (published via atomic
///                   `rename()`).
/// @param cache_opts Cache directory, disable flag, and compile parallelism options.
/// @param stats Optional output pointer receiving object and linked-library cache hit/miss stats.
/// @return Path to the materialized shared library on success, or a compiler/I/O error status.
[[nodiscard]] Result<std::filesystem::path> CompileNativeSplitLibraryCached(
    const NativeSplitExportArtifacts& artifacts, const std::filesystem::path& output_lib,
    const NativeCacheOptions& cache_opts = {}, NativeCompileCacheStats* stats = nullptr);

}  // namespace svpp::sim

namespace svpp::dpi {

using sim::CompileNativeEmbedLibraryCached;
using sim::CompileNativeSplitLibraryCached;
using sim::kNativeCodegenAbiVersion;
using sim::NativeCacheOptions;
using sim::NativeCompileCacheStats;

}  // namespace svpp::dpi
