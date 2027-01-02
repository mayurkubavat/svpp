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

constexpr std::string_view kIrPartitionManifestNs = "ir_part";
constexpr std::string_view kIrPartitionIrBlobNs = "ir_part_blob";

}  // namespace

Status CasStore::PutIrPartitionManifest(const Blake3Digest& key,
                                        std::span<const uint8_t> fb_bytes) const {
  if (VerifyFlatBufferRoot<IrPartitionManifest>(fb_bytes) == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    "refusing to store invalid or unverified IrPartitionManifest buffer"));
  }
  return PutVerifiedFlatBuffer(kIrPartitionManifestNs, key, fb_bytes);
}

Result<std::optional<MappedIrPartition>> CasStore::LoadIrPartitionManifest(
    const Blake3Digest& key) const {
  SVPP_ASSIGN_OR_RETURN(auto mapped, GetMappedFlatBuffer(kIrPartitionManifestNs, key));
  if (!mapped.has_value()) {
    return std::optional<MappedIrPartition>{std::nullopt};
  }
  const auto* root = VerifyFlatBufferRoot<IrPartitionManifest>(mapped->PayloadSpan());
  if (root == nullptr) {
    return std::optional<MappedIrPartition>{std::nullopt};
  }
  return std::optional<MappedIrPartition>{
      MappedIrPartition{.mapping = std::move(*mapped), .root = root}};
}

Status CasStore::PutIrPartitionIrBlob(const Blake3Digest& blob_key,
                                      std::span<const uint8_t> raw_ir_bytes,
                                      int zstd_level) const {
  return PutCompressedBlob(kIrPartitionIrBlobNs, blob_key, raw_ir_bytes, zstd_level);
}

Result<std::optional<std::vector<uint8_t>>> CasStore::LoadIrPartitionIrBlob(
    const Blake3Digest& blob_key, size_t max_output_bytes) const {
  return GetCompressedBlob(kIrPartitionIrBlobNs, blob_key, max_output_bytes);
}

}  // namespace svpp::cache
