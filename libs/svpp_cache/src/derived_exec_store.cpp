/// @file derived_exec_store.cpp
/// @brief BLAKE3-enveloped, Zstd-compressed FlatBuffers persistence for
///        `DerivedExecArtifact` entries in `svpp::cache::CasStore`.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "svpp/cache/cas_store.hpp"

namespace svpp::cache {

namespace {

[[nodiscard]] flatbuffers::Verifier::Options DerivedExecVerifierOptions() noexcept {
  flatbuffers::Verifier::Options opts{};
  // Large SoCs with many standalone programs can exceed FlatBuffers' default 1M table cap.
  opts.max_tables = 10'000'000u;
  return opts;
}

}  // namespace

Status CasStore::PutDerivedExecArtifact(const Blake3Digest& key, std::span<const uint8_t> fb_bytes,
                                        int zstd_level) const {
  if (VerifyFlatBufferRoot<DerivedExecArtifact>(fb_bytes, DerivedExecVerifierOptions()) ==
      nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    "refusing to store invalid or unverified DerivedExecArtifact buffer"));
  }
  SVPP_ASSIGN_OR_RETURN(const std::vector<uint8_t> compressed, ZstdCompress(fb_bytes, zstd_level));
  // CRITICAL WIRE SECURITY: Wrap Zstd-compressed bytes INSIDE the 48-byte BLAKE3 integrity
  // envelope so readers verify magic, exact length, and 256-bit BLAKE3 BEFORE touching Zstd or
  // FlatBuffers.
  return PutEnvelopedBytes(kDerivedExecCacheNamespace, key, kDerivedExecCacheExt, compressed,
                           /*allow_existing_race=*/true);
}

Result<std::optional<LoadedDerivedExecArtifact>> CasStore::LoadDerivedExecArtifact(
    const Blake3Digest& key, size_t max_output_bytes) const {
  // 1. Memory-map and verify 48-byte BLAKE3 integrity envelope BEFORE Zstd or FlatBuffers.
  SVPP_ASSIGN_OR_RETURN(auto mapped, GetMappedEnvelopedBytes(kDerivedExecCacheNamespace, key,
                                                             kDerivedExecCacheExt));
  if (!mapped.has_value()) {
    return std::optional<LoadedDerivedExecArtifact>{std::nullopt};
  }

  // 2. Decompress verified payload with strict decompression-bomb output cap.
  auto decompressed = ZstdDecompress(mapped->PayloadSpan(), max_output_bytes);
  if (!decompressed.has_value()) {
    return std::optional<LoadedDerivedExecArtifact>{std::nullopt};
  }

  // 3. Verify FlatBuffers root over owned decompressed buffer before returning handle.
  const auto* root = VerifyFlatBufferRoot<DerivedExecArtifact>(
      std::span<const uint8_t>(*decompressed), DerivedExecVerifierOptions());
  if (root == nullptr) {
    return std::optional<LoadedDerivedExecArtifact>{std::nullopt};
  }

  return std::optional<LoadedDerivedExecArtifact>{
      LoadedDerivedExecArtifact(std::move(*decompressed), root)};
}

}  // namespace svpp::cache
