/// @file separate_compile_internal.hpp
/// @brief Private FNV-1a hashing, JSON serialization, and disk-library helpers
///        shared between `separate_compile.cpp` and `incremental_elab.cpp`.

#pragma once

#include <yyjson.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/frontend/separate_compile.hpp"

namespace svpp::frontend::sc_detail {

constexpr uint64_t kFnvOffsetBasis = svpp::base::kFnv1a64OffsetBasis;
constexpr uint64_t kFnvPrime = svpp::base::kFnv1a64Prime;

[[nodiscard]] inline uint64_t Fnv1a64(std::span<const uint8_t> data,
                                      uint64_t seed = kFnvOffsetBasis) noexcept {
  return svpp::base::Fnv1a64(data, seed);
}

[[nodiscard]] inline uint64_t HashStr(uint64_t h, std::string_view s) noexcept {
  return svpp::base::Fnv1a64(s, h);
}

[[nodiscard]] inline uint64_t HashU64(uint64_t h, uint64_t v) noexcept {
  std::array<uint8_t, 8> buf{};
  for (size_t i = 0; i < 8u; ++i) {
    buf[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
  }
  return Fnv1a64(buf, h);
}

[[nodiscard]] inline uint64_t HashLogic4(uint64_t h, const Logic4& lv) noexcept {
  h = HashU64(h, lv.Width());
  h = HashU64(h, lv.IsSigned() ? 1u : 0u);
  for (uint32_t w : lv.ValWords()) {
    h = HashU64(h, w);
  }
  for (uint32_t w : lv.XzWords()) {
    h = HashU64(h, w);
  }
  return h;
}

[[nodiscard]] std::string WriteMutJson(yyjson_mut_doc* doc);
[[nodiscard]] Result<std::string> ReadTextFile(const std::filesystem::path& path);
[[nodiscard]] Status WriteTextFile(const std::filesystem::path& path, std::string_view content);
[[nodiscard]] std::string HexU64(uint64_t v);

/// Internal library manifest representation including per-library defines & include dirs.
struct LibraryDiskData {
  LogicalLibrary lib;
  std::unordered_map<std::string, std::string> defines;
  std::vector<std::string> include_dirs;
};

/// Resolved winning design-unit entry (`lib_idx` into loaded libraries + record pointer).
struct ResolvedUnit {
  size_t lib_idx = 0;
  const AnalyzedUnitRecord* rec = nullptr;
};

/// Output of per-module binary IR partition elaboration and pure-IR linking.
struct PartitionedElabOutput {
  CompileResult comp;
  uint32_t ir_partition_hits = 0;
  uint32_t ir_partition_misses = 0;
  uint32_t ir_partition_mounted_instances = 0;
  uint64_t ir_partition_link_us = 0;
};

[[nodiscard]] Result<LibraryDiskData> LoadLibraryDiskData(const std::filesystem::path& lib_root_dir,
                                                          std::string_view library_name);
[[nodiscard]] Result<LibraryDiskData> LoadLibraryDiskDataAtDir(const std::filesystem::path& lib_dir,
                                                               std::string_view library_name);

/// Attempts partitioned per-module binary IR elaboration with CAS hydration and parallel miss
/// lowering; returns `std::nullopt` for transparent monolithic fallback.
[[nodiscard]] std::optional<PartitionedElabOutput> TryElaborateFromLibrariesPartitioned(
    const ElaborateSnapshotOptions& options, std::span<const LibraryDiskData> libs,
    std::span<const ResolvedUnit> ordered_pkgs, std::span<const ResolvedUnit> ordered_units,
    std::span<const std::string> resolved_root_names, const CompileOptions& effective_compile_opts,
    uint32_t& fallbacks_out);

/// Computes bottom-up `PartitionFingerprint`s over a lowered `SimDesign` and updates `ElabCache`.
void ComputeAndUpdatePartitionCache(
    const ir::SimDesign& design,
    const std::unordered_map<std::string, std::string>& unit_provenance,
    const std::unordered_map<std::string, uint64_t>& unit_source_hashes,
    const std::unordered_map<std::string, std::vector<std::string>>& unit_pkg_deps,
    ElabCache* cache, std::vector<PartitionFingerprint>& partitions_out, ElabCacheStats& stats_out);

}  // namespace svpp::frontend::sc_detail
