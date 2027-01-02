#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/cache/cas_store.hpp"

namespace svpp::cache {

namespace {

constexpr std::string_view kPrimarySnapshotManifestNs = "prim_snap";
constexpr std::string_view kPrimarySnapshotIrBlobNs = "prim_ir";

}  // namespace

Status CasStore::PutPrimarySnapshotManifest(const Blake3Digest& key,
                                            std::span<const uint8_t> fb_bytes) const {
  if (VerifyFlatBufferRoot<PrimarySnapshotManifest>(fb_bytes) == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    "refusing to store invalid or unverified PrimarySnapshotManifest buffer"));
  }
  return PutVerifiedFlatBuffer(kPrimarySnapshotManifestNs, key, fb_bytes);
}

Result<std::optional<MappedPrimarySnapshot>> CasStore::LoadPrimarySnapshotManifest(
    const Blake3Digest& key) const {
  SVPP_ASSIGN_OR_RETURN(auto mapped, GetMappedFlatBuffer(kPrimarySnapshotManifestNs, key));
  if (!mapped.has_value()) {
    return std::optional<MappedPrimarySnapshot>{std::nullopt};
  }
  const auto* root = VerifyFlatBufferRoot<PrimarySnapshotManifest>(mapped->PayloadSpan());
  if (root == nullptr) {
    return std::optional<MappedPrimarySnapshot>{std::nullopt};
  }
  return std::optional<MappedPrimarySnapshot>{
      MappedPrimarySnapshot{.mapping = std::move(*mapped), .root = root}};
}

Status CasStore::PutPrimarySnapshotIrBlob(const Blake3Digest& blob_key,
                                          std::span<const uint8_t> raw_ir_bytes,
                                          int zstd_level) const {
  return PutCompressedBlob(kPrimarySnapshotIrBlobNs, blob_key, raw_ir_bytes, zstd_level);
}

Result<std::optional<std::vector<uint8_t>>> CasStore::LoadPrimarySnapshotIrBlob(
    const Blake3Digest& blob_key, size_t max_output_bytes) const {
  return GetCompressedBlob(kPrimarySnapshotIrBlobNs, blob_key, max_output_bytes);
}

}  // namespace svpp::cache
