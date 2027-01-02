// =============================================================================
// svpp/ir/codec.hpp — Pure-IR Binary Codec & Structural Layout Fingerprint
// =============================================================================

/// @file codec.hpp
/// @brief Pure-IR binary serialization, deserialization, structural layout
///        fingerprinting, and post-load validation for `svpp::ir::SimDesign`.
///
/// Decouples binary `SimDesign` persistence from `svpp_sim` so `svpp_ir`,
/// `svpp_frontend`, and `svpp_cache` consumers can serialize and restore
/// elaborated designs with zero simulator runtime dependency.

#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::ir {

/// @brief Canonical binary IR format schema version shared by the core
///        serializer/deserializer and cache key computation.
inline constexpr uint32_t kIrCacheSchemaVersion = 19u;

/// @brief Highest valid `HvlKind` enumerator for binary codec bounds and fingerprinting.
inline constexpr HvlKind kMaxHvlKind = HvlKind::kFixedArrayRef;

/// @brief Highest valid `SysFuncKind` enumerator for binary codec bounds and fingerprinting.
inline constexpr SysFuncKind kMaxSysFuncKind = SysFuncKind::kSystem;

/// @brief Highest valid `DpiTypeKind` enumerator for binary codec bounds and fingerprinting.
inline constexpr DpiTypeKind kMaxDpiTypeKind = DpiTypeKind::kUnpackedStruct;

/// @brief Computes the compile-time 64-bit FNV-1a structural layout fingerprint for binary IR.
///
/// Folds `kIrCacheSchemaVersion`, core IR structure sizes (`SimSignal`, `SimArray`,
/// `SimClockingBlock`, `LocalSlotMeta`, `SubprogramArgMeta`, `IrExpr`, `IrStmt`, `GlsTimingIR`,
/// `UdpDefIR`, `UdpInstanceIR`, `SpecifyPathIR`, `TimingCheckIR`, `GateSwitchIR`,
/// `SwitchPrimitiveIR`, `PullPrimitiveIR`, `NetAliasIR`, `NetStrengthDelayIR`,
/// `DriverStrengthDelayIR`, `ArrayElemNetBridgeIR`, `CIndexedPathHop`, `CArrayIndexExpr`,
/// `CArraySizeExpr`, `ForeachConstraintItem`), maximum enum enumerators (`HvlKind`,
/// `SysFuncKind`, `DpiTypeKind`, `GlsEdgeKind`, `TimingCheckKind`, `SwitchPrimKind`,
/// `StrengthLevel`), `IrExpr::node` and `IrStmt::node` variant alternative counts, and
/// `SVPP_VERSION` (when defined) so any ABI or IR layout change automatically invalidates
/// stale cached artifacts.
/// @return Deterministic 64-bit structural layout fingerprint for the current build.
[[nodiscard]] constexpr uint64_t ComputeIrCacheStructuralFingerprint() noexcept {
  uint64_t h = 14695981039346656037ULL;
  auto mix_u64 = [&](uint64_t v) noexcept {
    for (uint32_t i = 0; i < 8u; ++i) {
      h ^= (v >> (i * 8u)) & 0xFFu;
      h *= 1099511628211ULL;
    }
  };
  mix_u64(static_cast<uint64_t>(kIrCacheSchemaVersion));
  mix_u64(static_cast<uint64_t>(sizeof(SimSignal)));
  mix_u64(static_cast<uint64_t>(sizeof(SimArray)));
  mix_u64(static_cast<uint64_t>(sizeof(SimClockingBlock)));
  mix_u64(static_cast<uint64_t>(sizeof(LocalSlotMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(SubprogramArgMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(IrExpr)));
  mix_u64(static_cast<uint64_t>(sizeof(IrStmt)));
  mix_u64(static_cast<uint64_t>(sizeof(GlsTimingIR)));
  mix_u64(static_cast<uint64_t>(sizeof(UdpDefIR)));
  mix_u64(static_cast<uint64_t>(sizeof(UdpInstanceIR)));
  mix_u64(static_cast<uint64_t>(sizeof(SpecifyPathIR)));
  mix_u64(static_cast<uint64_t>(sizeof(TimingCheckIR)));
  mix_u64(static_cast<uint64_t>(sizeof(GateSwitchIR)));
  mix_u64(static_cast<uint64_t>(sizeof(SwitchPrimitiveIR)));
  mix_u64(static_cast<uint64_t>(sizeof(PullPrimitiveIR)));
  mix_u64(static_cast<uint64_t>(sizeof(NetAliasIR)));
  mix_u64(static_cast<uint64_t>(sizeof(NetStrengthDelayIR)));
  mix_u64(static_cast<uint64_t>(sizeof(DriverStrengthDelayIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ArrayElemNetBridgeIR)));
  mix_u64(static_cast<uint64_t>(sizeof(CIndexedPathHop)));
  mix_u64(static_cast<uint64_t>(sizeof(CArrayIndexExpr)));
  mix_u64(static_cast<uint64_t>(sizeof(CArraySizeExpr)));
  mix_u64(static_cast<uint64_t>(sizeof(ForeachConstraintItem)));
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
  constexpr std::string_view kVer = SVPP_VERSION;
  mix_u64(static_cast<uint64_t>(kVer.size()));
  for (const char c : kVer) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
    h *= 1099511628211ULL;
  }
#endif
  return h;
}

/// @brief Compile-time structural layout fingerprint folded into binary IR envelopes and cache keys.
inline constexpr uint64_t kIrCacheLayoutFingerprint = ComputeIrCacheStructuralFingerprint();

/// @brief Serializes an elaborated `SimDesign` into a raw binary payload buffer without the
///        12-byte schema/fingerprint buffer prefix.
/// @param design Elaborated simulation design IR to serialize.
/// @return Raw binary payload bytes, or an error status on serialization failure.
[[nodiscard]] Result<std::vector<uint8_t>> SerializeDesignPayload(const SimDesign& design);

/// @brief Deserializes and validates a `SimDesign` from a raw binary payload buffer produced
///        by `SerializeDesignPayload()`.
/// @param payload Raw binary payload byte span.
/// @return Validated `SimDesign` with rebuilt path indices and precomputed expression types,
///         or an error status on corruption or invalid indices.
[[nodiscard]] Result<SimDesign> DeserializeDesignPayload(std::span<const uint8_t> payload);

/// @brief Serializes an elaborated `SimDesign` into an in-memory binary buffer prefixed with
///        `kIrCacheSchemaVersion` and `kIrCacheLayoutFingerprint`.
/// @param design Elaborated simulation design IR to serialize.
/// @return Encoded binary payload buffer, or an error status on serialization failure.
[[nodiscard]] Result<std::vector<uint8_t>> SerializeSimDesignToBuffer(const SimDesign& design);

/// @brief Deserializes and validates a `SimDesign` from an in-memory binary buffer produced
///        by `SerializeSimDesignToBuffer()`.
/// @param bytes Encoded binary buffer including schema version and layout fingerprint prefix.
/// @return Validated `SimDesign` with rebuilt path indices and precomputed expression types,
///         or an error status on corruption or schema/fingerprint mismatch.
[[nodiscard]] Result<SimDesign> DeserializeSimDesignFromBuffer(std::span<const uint8_t> bytes);

}  // namespace svpp::ir
