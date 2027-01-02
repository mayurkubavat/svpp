// =============================================================================
// svpp/ir/codec.hpp — Pure-IR Binary Pack Codec & Wire Schema Fingerprint
// =============================================================================

/// @file codec.hpp
/// @brief Pure-IR FlatBuffers SoA serialization, deserialization, wire-schema
///        compatibility fingerprinting, and atomic disk persistence for
///        `svpp::ir::SimDesign`.
///
/// Decouples binary `SimDesign` persistence from `svpp_sim` so `svpp_ir`,
/// `svpp_frontend`, and `svpp_cache` consumers can serialize, inspect, and
/// restore elaborated designs with zero simulator runtime dependency.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::ir {

/// @brief Canonical binary IR format schema version shared by the core
///        serializer/deserializer and cache key computation.
inline constexpr uint32_t kIrCacheSchemaVersion = 20u;

/// @brief Container format version for the zero-copy FlatBuffers SoA IR pack (`SVPK`).
inline constexpr uint32_t kIrPackContainerVersion = 1u;

/// @brief Fixed 48-byte BLAKE3 integrity envelope header size for `SVPK` IR packs.
///
/// Layout: `8B magic ("SVPK\x01\x00\x00\x00") | u64 LE payload_len | 32B BLAKE3(payload)`.
/// Because `48 % 16 == 0`, the FlatBuffers payload starts on a 16-byte boundary for zero-copy
/// `mmap` access.
inline constexpr size_t kIrPackEnvelopeBytes = 48u;

/// @brief 8-byte magic prefix identifying a version-1 BLAKE3-verified `SVPK` IR pack envelope.
inline constexpr std::array<uint8_t, 8> kIrPackEnvelopeMagic = {
    'S', 'V', 'P', 'K', 0x01u, 0x00u, 0x00u, 0x00u,
};

/// @brief Highest valid `HvlKind` enumerator for binary codec bounds and fingerprinting.
inline constexpr HvlKind kMaxHvlKind = HvlKind::kFixedArrayRef;

/// @brief Highest valid `SysFuncKind` enumerator for binary codec bounds and fingerprinting.
inline constexpr SysFuncKind kMaxSysFuncKind = SysFuncKind::kSystem;

/// @brief Highest valid `DpiTypeKind` enumerator for binary codec bounds and fingerprinting.
inline constexpr DpiTypeKind kMaxDpiTypeKind = DpiTypeKind::kUnpackedStruct;

/// @brief Computes the compile-time 64-bit FNV-1a wire-schema compatibility fingerprint.
///
/// Hashes `kIrCacheSchemaVersion`, `kIrPackContainerVersion`, the canonical schema tag
/// `"svpp.ir_pack.fbs/v1"`, maximum wire enum enumerators (`HvlKind`, `SysFuncKind`,
/// `DpiTypeKind`, `GlsEdgeKind`, `TimingCheckKind`, `SwitchPrimKind`, `StrengthLevel`),
/// `IrExpr::node` and `IrStmt::node` variant alternative counts, and `SVPP_VERSION` (when
/// defined) without depending on C++ host struct padding or `sizeof(...)`.
/// @return Deterministic 64-bit wire-schema compatibility fingerprint for the current build.
[[nodiscard]] constexpr uint64_t ComputeIrCacheStructuralFingerprint() noexcept {
  uint64_t h = 14695981039346656037ULL;
  auto mix_u64 = [&](uint64_t v) noexcept {
    for (uint32_t i = 0; i < 8u; ++i) {
      h ^= (v >> (i * 8u)) & 0xFFu;
      h *= 1099511628211ULL;
    }
  };
  auto mix_str = [&](std::string_view sv) noexcept {
    mix_u64(static_cast<uint64_t>(sv.size()));
    for (const char c : sv) {
      h ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
      h *= 1099511628211ULL;
    }
  };
  mix_u64(static_cast<uint64_t>(kIrCacheSchemaVersion));
  mix_u64(static_cast<uint64_t>(kIrPackContainerVersion));
  mix_str("svpp.ir_pack.fbs/v1");
  mix_u64(static_cast<uint64_t>(kMaxHvlKind));
  mix_u64(static_cast<uint64_t>(kMaxSysFuncKind));
  mix_u64(static_cast<uint64_t>(kMaxDpiTypeKind));
  mix_u64(static_cast<uint64_t>(GlsEdgeKind::kEdgex0));
  mix_u64(static_cast<uint64_t>(TimingCheckKind::kFullSkew));
  mix_u64(static_cast<uint64_t>(SwitchPrimKind::kRtranif1));
  mix_u64(static_cast<uint64_t>(StrengthLevel::kSupply));
  mix_u64(static_cast<uint64_t>(std::variant_size_v<decltype(IrExpr::node)>));
  mix_u64(static_cast<uint64_t>(std::variant_size_v<decltype(IrStmt::node)>));
#ifdef SVPP_VERSION
  mix_str(SVPP_VERSION);
#endif
  return h;
}

/// @brief Compile-time wire-schema fingerprint folded into IR pack headers and cache keys.
inline constexpr uint64_t kIrCacheLayoutFingerprint = ComputeIrCacheStructuralFingerprint();

/// @brief Serializes an elaborated `SimDesign` into a raw `IrPack` FlatBuffers payload without
///        the 48-byte `SVPK` BLAKE3 envelope header.
/// @param design Elaborated simulation design IR to serialize.
/// @return Raw FlatBuffers payload bytes, or an error status on serialization failure.
[[nodiscard]] Result<std::vector<uint8_t>> SerializeDesignPayload(const SimDesign& design);

/// @brief Deserializes and validates a `SimDesign` from a raw `IrPack` FlatBuffers payload
///        produced by `SerializeDesignPayload()`.
/// @param payload Raw FlatBuffers payload byte span.
/// @return Validated `SimDesign` with rebuilt path indices and precomputed expression types,
///         or an error status on corruption, version mismatch, or invalid indices.
[[nodiscard]] Result<SimDesign> DeserializeDesignPayload(std::span<const uint8_t> payload);

/// @brief Serializes an elaborated `SimDesign` into a 48-byte `SVPK` BLAKE3-verified in-memory
///        buffer (with an empty embedded `source_fingerprint`).
/// @param design Elaborated simulation design IR to serialize.
/// @return Enveloped binary buffer, or an error status on serialization failure.
[[nodiscard]] Result<std::vector<uint8_t>> SerializeSimDesignToBuffer(const SimDesign& design);

/// @brief Deserializes and validates a `SimDesign` from a 48-byte `SVPK` BLAKE3-verified
///        in-memory buffer produced by `SerializeSimDesignToBuffer()`.
/// @param bytes Enveloped binary buffer including the 48-byte `SVPK` header and BLAKE3 digest.
/// @return Validated `SimDesign` with rebuilt path indices and precomputed expression types,
///         or an error status on corruption, digest mismatch, or schema/fingerprint mismatch.
[[nodiscard]] Result<SimDesign> DeserializeSimDesignFromBuffer(std::span<const uint8_t> bytes);

/// @brief Atomically serializes an elaborated `SimDesign` to disk as a 16-byte-aligned,
///        48-byte `SVPK` BLAKE3-verified FlatBuffers SoA IR pack.
/// @param design Elaborated simulation design IR to serialize.
/// @param path Destination filesystem path for the IR pack file.
/// @param source_fingerprint Optional caller-computed source fingerprint embedded in the header.
/// @param out_blake3_hex Optional pointer receiving the 64-character lowercase BLAKE3 hex digest.
/// @param out_payload_bytes Optional pointer receiving the FlatBuffers payload byte length.
/// @return `OkStatus()` on success, or an error status on serialization or I/O failure.
[[nodiscard]] Status SaveSimDesignPack(const SimDesign& design, const std::filesystem::path& path,
                                       std::string_view source_fingerprint = {},
                                       std::string* out_blake3_hex = nullptr,
                                       uint64_t* out_payload_bytes = nullptr);

}  // namespace svpp::ir
