// =============================================================================
// svpp/ir/mapped_view.hpp — Zero-Copy mmap View over FlatBuffers SoA IR Packs
// =============================================================================

/// @file mapped_view.hpp
/// @brief Zero-copy read-only `mmap` and aligned-buffer view (`MappedSimDesignView`)
///        over BLAKE3-verified `SVPK` FlatBuffers SoA IR containers.

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/ir/codec.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::ir_pack {
struct IrPack;
}  // namespace svpp::ir_pack

namespace svpp::ir {

/// @brief Decoded header and structural summary metadata for an open `SVPK` IR pack.
struct IrPackMetadata {
  uint32_t container_version = kIrPackContainerVersion;  ///< Container format version (`1`).
  uint32_t schema_version = kIrCacheSchemaVersion;       ///< Schema version (`20`).
  uint64_t layout_fingerprint =
      kIrCacheLayoutFingerprint;     ///< Wire-schema compatibility fingerprint.
  uint64_t payload_bytes = 0u;       ///< Raw FlatBuffers payload size in bytes.
  std::string content_blake3;        ///< Lowercase 64-character BLAKE3 hex digest of the payload.
  std::string source_fingerprint;    ///< Embedded caller-supplied source fingerprint.
  TimescaleInfo timescale{};         ///< Global finest simulation timescale.
  uint32_t file_count = 0u;          ///< Number of registered source files.
  uint32_t scope_count = 0u;         ///< Number of elaborated hierarchical scopes.
  uint32_t signal_count = 0u;        ///< Number of elaborated packed/HVL signals.
  uint32_t signal_alias_count = 0u;  ///< Number of collapsed port signal aliases.
  uint32_t array_count = 0u;         ///< Number of elaborated unpacked arrays.
  uint32_t process_count = 0u;       ///< Number of elaborated simulation processes.
};

/// @brief Zero-copy descriptor view of one `SimSignal` backed directly by mapped IR pack pages.
struct MappedSignalView {
  SignalId id = SignalId::Invalid();   ///< Dense signal identifier.
  ScopeId scope = ScopeId::Invalid();  ///< Owning hierarchical scope identifier.
  std::string_view name;               ///< Unqualified local signal name (zero-copy view).
  std::string_view full_path;          ///< Dot-delimited hierarchical full path (zero-copy view).
  uint32_t width = 1u;                 ///< Packed bit width.
  int32_t msb = 0;                     ///< Declared left/MSB range bound.
  int32_t lsb = 0;                     ///< Declared right/LSB range bound.
  bool is_signed = false;              ///< Signed arithmetic flag.
  bool four_state = true;              ///< Four-state storage flag.
  NetKind net_kind = NetKind::kVar;    ///< Variable vs resolved net kind.
  HvlKind hvl_kind = HvlKind::kNone;   ///< HVL handle category.
  bool is_port = false;                ///< True when declared as a module/interface port.
  bool is_input_port = false;          ///< True when declared as an input port.
  bool is_inout = false;               ///< True when declared as an inout port.
  bool is_ref = false;                 ///< True when declared as a ref port.
  bool is_real = false;                ///< True for IEEE-754 real/realtime signals.
  bool is_shortreal = false;           ///< True for IEEE-754 shortreal signals.
  bool is_const = false;               ///< True for const variables/properties.
  bool ip_protected = false;           ///< True when inside an IEEE 1735 protected region.
};

/// @brief Zero-copy descriptor view of one `SimScope` backed directly by mapped IR pack pages.
struct MappedScopeView {
  ScopeId id = ScopeId::Invalid();      ///< Dense scope identifier.
  ScopeId parent = ScopeId::Invalid();  ///< Parent scope identifier (`Invalid` for top roots).
  std::string_view name;                ///< Unqualified local scope name (zero-copy view).
  std::string_view full_path;           ///< Dot-delimited hierarchical full path (zero-copy view).
  std::string_view module_name;         ///< Elaborated definition name (zero-copy view).
  TimescaleInfo timescale{};            ///< Active timescale for delays inside this scope.
  bool has_timescale = false;           ///< True when an explicit timescale applies.
  bool is_program = false;              ///< True for IEEE 1800 `program` reactive scopes.
  bool is_checker = false;              ///< True for IEEE 1800 `checker` scopes.
  bool ip_protected = false;            ///< True when inside an IEEE 1735 protected region.
  uint32_t child_count = 0u;            ///< Number of direct child scopes.
  uint32_t signal_count = 0u;           ///< Number of direct signals declared in this scope.
  uint32_t array_count = 0u;            ///< Number of direct unpacked arrays in this scope.
};

/// @brief Move-only RAII zero-copy view over a BLAKE3-verified `SVPK` FlatBuffers IR pack.
///
/// Supports O(1) zero-allocation hierarchical lookups (`FindSignal`, `FindSignalAlias`,
/// `FindScope`, `FindArray`), metadata inspection (`Metadata`, `SignalInfo`, `ScopeInfo`),
/// and full validated `SimDesign` hydration (`Hydrate`) directly from read-only `mmap` pages
/// or verified in-memory buffers.
class MappedSimDesignView {
 public:
  /// @brief Constructs an empty, closed `MappedSimDesignView`.
  MappedSimDesignView() noexcept = default;

  /// @brief Releases any owned memory mapping or aligned buffer copy.
  ~MappedSimDesignView() noexcept = default;

  /// @brief Copy construction is disabled (unique ownership of backing mapping/buffer).
  MappedSimDesignView(const MappedSimDesignView&) = delete;

  /// @brief Copy assignment is disabled (unique ownership of backing mapping/buffer).
  MappedSimDesignView& operator=(const MappedSimDesignView&) = delete;

  /// @brief Move-constructs a `MappedSimDesignView`, transferring ownership cleanly.
  /// @param other Source view left in a closed state.
  MappedSimDesignView(MappedSimDesignView&& other) noexcept;

  /// @brief Move-assigns a `MappedSimDesignView`, releasing any existing mapping first.
  /// @param other Source view left in a closed state.
  /// @return Reference to `*this`.
  MappedSimDesignView& operator=(MappedSimDesignView&& other) noexcept;

  /// @brief Memory-maps and verifies a 48-byte `SVPK` BLAKE3-enveloped IR pack from disk.
  /// @param path Filesystem path of the `.ircache` / `.svpack` file to open.
  /// @param expected_source_fp Optional expected source fingerprint; non-empty mismatch fails.
  /// @return Verified `MappedSimDesignView` on success, or `ErrorCode::kIo` on corruption,
  ///         digest failure, schema/section version mismatch, or stale fingerprint.
  [[nodiscard]] static Result<MappedSimDesignView> Open(const std::filesystem::path& path,
                                                        std::string_view expected_source_fp = {});

  /// @brief Verifies a 48-byte `SVPK` BLAKE3-enveloped IR pack from an in-memory byte span.
  ///
  /// When the FlatBuffers payload inside @p bytes is not 16-byte aligned, copies the payload
  /// into an internal 16-byte-aligned buffer prior to FlatBuffers verification.
  /// @param bytes Full enveloped byte span including the 48-byte `SVPK` header.
  /// @param expected_source_fp Optional expected source fingerprint; non-empty mismatch fails.
  /// @return Verified `MappedSimDesignView` on success, or `ErrorCode::kIo` on failure.
  [[nodiscard]] static Result<MappedSimDesignView> FromBuffer(
      std::span<const uint8_t> bytes, std::string_view expected_source_fp = {});

  /// @brief Verifies a raw `IrPack` FlatBuffers payload (without the 48-byte `SVPK` envelope).
  ///
  /// When @p payload is not 16-byte aligned, copies it into an internal 16-byte-aligned buffer
  /// prior to FlatBuffers verification.
  /// @param payload Raw FlatBuffers payload byte span.
  /// @param expected_source_fp Optional expected source fingerprint; non-empty mismatch fails.
  /// @return Verified `MappedSimDesignView` on success, or `ErrorCode::kIo` on failure.
  [[nodiscard]] static Result<MappedSimDesignView> FromRawPayload(
      std::span<const uint8_t> payload, std::string_view expected_source_fp = {});

  /// @brief Returns `true` when this view holds a verified `IrPack` root.
  /// @return `true` if open and valid, `false` otherwise.
  [[nodiscard]] bool IsOpen() const noexcept { return root_ != nullptr; }

  /// @brief Returns the verified FlatBuffers payload byte span.
  /// @return Active payload byte span (empty when closed).
  [[nodiscard]] std::span<const uint8_t> PayloadSpan() const noexcept { return payload_; }

  /// @brief Returns a pointer to the first byte of the verified FlatBuffers payload.
  /// @return Payload pointer, or `nullptr` when closed.
  [[nodiscard]] const uint8_t* PayloadData() const noexcept { return payload_.data(); }

  /// @brief Returns decoded container header and structural summary metadata.
  /// @return Populated `IrPackMetadata` record.
  [[nodiscard]] IrPackMetadata Metadata() const;

  /// @brief Looks up a signal by full hierarchical path in O(1) directly on mapped pages,
  ///        resolving collapsed port aliases to their canonical target `SignalId`.
  /// @param full_path Dot-delimited hierarchical signal path.
  /// @return Matching `SignalId`, or `std::nullopt` if absent.
  [[nodiscard]] std::optional<SignalId> FindSignal(std::string_view full_path) const noexcept;

  /// @brief Looks up a collapsed port signal alias index by full hierarchical path in O(1).
  /// @param full_path Dot-delimited hierarchical alias path.
  /// @return Matching alias index, or `std::nullopt` if absent.
  [[nodiscard]] std::optional<uint32_t> FindSignalAlias(std::string_view full_path) const noexcept;

  /// @brief Looks up a hierarchical scope by full path in O(1) directly on mapped pages.
  /// @param full_path Dot-delimited hierarchical scope path.
  /// @return Matching `ScopeId`, or `std::nullopt` if absent.
  [[nodiscard]] std::optional<ScopeId> FindScope(std::string_view full_path) const noexcept;

  /// @brief Looks up an unpacked array by full hierarchical path in O(1) on mapped pages.
  /// @param full_path Dot-delimited hierarchical array path.
  /// @return Matching `ArrayId`, or `std::nullopt` if absent.
  [[nodiscard]] std::optional<ArrayId> FindArray(std::string_view full_path) const noexcept;

  /// @brief Returns a zero-copy `MappedSignalView` for signal @p id.
  /// @param id Dense `SignalId` to inspect.
  /// @return Populated `MappedSignalView`, or `std::nullopt` if closed or out of bounds.
  [[nodiscard]] std::optional<MappedSignalView> SignalInfo(SignalId id) const noexcept;

  /// @brief Returns a zero-copy `MappedScopeView` for scope @p id.
  /// @param id Dense `ScopeId` to inspect.
  /// @return Populated `MappedScopeView`, or `std::nullopt` if closed or out of bounds.
  [[nodiscard]] std::optional<MappedScopeView> ScopeInfo(ScopeId id) const noexcept;

  /// @brief Hydrates a full, validated `SimDesign` directly from the verified mapped IR pack.
  ///
  /// Runs `ValidateDeserializedTemplateSlots`, `ValidateDeserializedGlsAndGateSwitch`,
  /// `RebuildPathIndices`, and `PrecomputeExprTypes` before returning.
  /// @return Validated `SimDesign`, or `ErrorCode::kIo` on semantic corruption or arena cycle.
  [[nodiscard]] Result<SimDesign> Hydrate() const;

 private:
  [[nodiscard]] static Result<MappedSimDesignView> FromRawPayloadWithDigest(
      std::span<const uint8_t> payload, std::string_view expected_source_fp,
      std::optional<cache::Blake3Digest> precomputed_digest);

  struct alignas(16) AlignedChunk {
    std::array<uint8_t, 16> bytes{};
  };

  cache::MappedFile mapping_;
  std::vector<AlignedChunk> aligned_storage_;
  std::span<const uint8_t> payload_;
  const ir_pack::IrPack* root_ = nullptr;
  cache::Blake3Digest digest_{};
};

}  // namespace svpp::ir
