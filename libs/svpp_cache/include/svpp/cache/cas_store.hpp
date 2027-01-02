/// @file cas_store.hpp
/// @brief Content-addressed storage (CAS), BLAKE3 hashing, Zstd compression,
///        read-only memory-mapped files, and verified FlatBuffers access for `svpp`.

#pragma once

#include <blake3.h>
#include <flatbuffers/flatbuffers.h>

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/cache/dep_manifest_generated.h"
#include "svpp/cache/derived_exec_generated.h"
#include "svpp/cache/ir_partition_generated.h"
#include "svpp/cache/primary_snapshot_generated.h"

namespace svpp::cache {

/// @brief Default upper bound (2 GiB) enforced by `ZstdDecompress` against oversized frames.
inline constexpr size_t kDefaultMaxDecompressBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;

/// @brief CAS namespace directory for derived execution artifacts.
inline constexpr std::string_view kDerivedExecCacheNamespace = "derived_exec";

/// @brief File extension (without leading dot) for BLAKE3-enveloped Zstd derived exec artifacts.
inline constexpr std::string_view kDerivedExecCacheExt = "fbz";

/// @brief Fixed 48-byte BLAKE3 integrity envelope header size for stored `.fbs` files.
///
/// Layout: `8B magic ("SVFB\x01\x00\x00\x00") | u64 LE payload_len | 32B BLAKE3(payload)`.
/// Because `48 % 16 == 0`, the FlatBuffers payload starts on a 16-byte boundary for zero-copy
/// `mmap` access.
inline constexpr size_t kFlatBufferEnvelopeBytes = 48u;

/// @brief 8-byte magic prefix identifying a version-1 BLAKE3-verified FlatBuffers envelope.
inline constexpr std::array<uint8_t, 8> kFlatBufferEnvelopeMagic = {
    'S', 'V', 'F', 'B', 0x01u, 0x00u, 0x00u, 0x00u,
};

/// @brief Fixed-size 256-bit (32-byte) BLAKE3 cryptographic digest.
struct Blake3Digest {
  /// @brief Digest width in raw bytes.
  static constexpr size_t kByteLength = 32;
  /// @brief Digest width when encoded as lowercase hexadecimal ASCII.
  static constexpr size_t kHexLength = 64;

  /// @brief Raw 32-byte BLAKE3 digest payload.
  std::array<uint8_t, kByteLength> bytes{};

  /// @brief Encodes the digest as a 64-character lowercase hexadecimal string.
  /// @return Lowercase hex representation of @ref bytes.
  [[nodiscard]] std::string ToHex() const;

  /// @brief Parses a 64-character hexadecimal string into a `Blake3Digest`.
  /// @param hex 64-character ASCII hexadecimal input (uppercase or lowercase).
  /// @return Parsed digest on success, or `ErrorCode::kInvalidOption` on malformed input.
  [[nodiscard]] static Result<Blake3Digest> FromHex(std::string_view hex);

  /// @brief Returns `true` if all 32 bytes of the digest are zero.
  /// @return `true` when every byte is `0`, `false` otherwise.
  [[nodiscard]] constexpr bool IsZero() const noexcept {
    for (uint8_t b : bytes) {
      if (b != 0u) {
        return false;
      }
    }
    return true;
  }

  /// @brief Equality comparison operator.
  /// @param other Digest to compare against.
  /// @return `true` when all 32 bytes match.
  constexpr bool operator==(const Blake3Digest& other) const noexcept = default;

  /// @brief Three-way lexicographical comparison operator.
  /// @param other Digest to compare against.
  /// @return Strong ordering of @ref bytes.
  constexpr std::strong_ordering operator<=>(const Blake3Digest& other) const noexcept = default;
};

/// @brief Streaming BLAKE3 hasher with deterministic little-endian scalar helpers.
class Blake3Stream {
 public:
  /// @brief Constructs a freshly initialized BLAKE3 streaming hasher.
  Blake3Stream() noexcept;

  /// @brief Resets the internal hasher state to the empty input.
  void Reset() noexcept;

  /// @brief Absorbs raw bytes into the digest state.
  /// @param data Input byte span to hash.
  void Update(std::span<const uint8_t> data) noexcept;

  /// @brief Absorbs UTF-8/ASCII text bytes into the digest state.
  /// @param text String view whose raw bytes are hashed without trailing NUL.
  void Update(std::string_view text) noexcept;

  /// @brief Absorbs a single unsigned byte into the digest state.
  /// @param value 8-bit unsigned integer value.
  void UpdateU8(uint8_t value) noexcept;

  /// @brief Absorbs a 32-bit unsigned integer in canonical little-endian byte order.
  /// @param value 32-bit unsigned integer value.
  void UpdateU32(uint32_t value) noexcept;

  /// @brief Absorbs a 64-bit unsigned integer in canonical little-endian byte order.
  /// @param value 64-bit unsigned integer value.
  void UpdateU64(uint64_t value) noexcept;

  /// @brief Absorbs a 64-bit little-endian byte length prefix followed by @p data.
  /// @param data Byte span to hash with unambiguous length framing.
  void UpdateLenPrefixed(std::span<const uint8_t> data) noexcept;

  /// @brief Absorbs a 64-bit little-endian byte length prefix followed by @p text.
  /// @param text String view to hash with unambiguous length framing.
  void UpdateLenPrefixed(std::string_view text) noexcept;

  /// @brief Computes the 256-bit BLAKE3 digest without mutating the stream state.
  /// @return Resulting 32-byte `Blake3Digest`.
  [[nodiscard]] Blake3Digest Finalize() const noexcept;

  /// @brief Computes the one-shot BLAKE3 digest of a byte span.
  /// @param data Input bytes to hash.
  /// @return Resulting 32-byte `Blake3Digest`.
  [[nodiscard]] static Blake3Digest HashBytes(std::span<const uint8_t> data) noexcept;

  /// @brief Computes the one-shot BLAKE3 digest of a string view.
  /// @param text Input string view to hash.
  /// @return Resulting 32-byte `Blake3Digest`.
  [[nodiscard]] static Blake3Digest HashBytes(std::string_view text) noexcept;

  /// @brief Streams a regular file from disk and computes its BLAKE3 digest.
  /// @param path Filesystem path of the file to hash.
  /// @return Computed digest on success, or `ErrorCode::kIo` if the file cannot be read.
  [[nodiscard]] static Result<Blake3Digest> HashFile(const std::filesystem::path& path);

 private:
  blake3_hasher hasher_{};
};

/// @brief Move-only RAII read-only memory-mapped file view (POSIX `mmap` / Win32 `MapViewOfFile`).
///
/// Empty (0-byte) regular files open cleanly with `IsOpen() == true`, `Empty() == true`,
/// and `Data() == nullptr`.
class MappedFile {
 public:
  /// @brief Constructs an empty, closed `MappedFile`.
  MappedFile() noexcept = default;

  /// @brief Unmaps the file view if currently open.
  ~MappedFile() noexcept;

  /// @brief Copy construction is disabled (unique ownership of OS mapping).
  MappedFile(const MappedFile&) = delete;

  /// @brief Copy assignment is disabled (unique ownership of OS mapping).
  MappedFile& operator=(const MappedFile&) = delete;

  /// @brief Move-constructs a `MappedFile`, transferring ownership of the mapping.
  /// @param other Source mapping left in a closed state.
  MappedFile(MappedFile&& other) noexcept;

  /// @brief Move-assigns a `MappedFile`, releasing any existing mapping first.
  /// @param other Source mapping left in a closed state.
  /// @return Reference to `*this`.
  MappedFile& operator=(MappedFile&& other) noexcept;

  /// @brief Opens and memory-maps a regular file in read-only mode.
  /// @param path Filesystem path to an existing regular file.
  /// @return Owned `MappedFile` on success, or `ErrorCode::kIo` on missing/non-regular file
  ///         or OS mapping failure.
  [[nodiscard]] static Result<MappedFile> OpenReadOnly(const std::filesystem::path& path);

  /// @brief Releases the active memory mapping and resets the handle to closed.
  void Reset() noexcept;

  /// @brief Returns a pointer to the start of the active mapped payload region (or `nullptr`).
  /// @return Const pointer to the first byte of the mapped payload view.
  [[nodiscard]] const uint8_t* Data() const noexcept {
    return (data_ != nullptr && view_offset_ <= size_) ? (data_ + view_offset_) : nullptr;
  }

  /// @brief Returns the byte size of the active mapped payload view.
  /// @return Active view size in bytes.
  [[nodiscard]] size_t Size() const noexcept {
    return (view_offset_ <= size_) ? (size_ - view_offset_) : 0u;
  }

  /// @brief Returns `true` if the active mapped payload view contains zero bytes.
  /// @return `true` when `Size() == 0`.
  [[nodiscard]] bool Empty() const noexcept { return Size() == 0u; }

  /// @brief Returns `true` if this handle represents an opened file (including 0-byte files).
  /// @return `true` after a successful `OpenReadOnly` until `Reset()` or move-out.
  [[nodiscard]] bool IsOpen() const noexcept { return is_open_; }

  /// @brief Returns a read-only byte span covering the active mapped payload view.
  /// @return Span `{Data(), Size()}`.
  [[nodiscard]] std::span<const uint8_t> Bytes() const noexcept { return {Data(), Size()}; }

  /// @brief Returns the verified payload slice for enveloped CAS mappings (alias of `Bytes()`).
  /// @return Span `{Data(), Size()}`.
  [[nodiscard]] std::span<const uint8_t> PayloadSpan() const noexcept { return Bytes(); }

  /// @brief Returns a pointer to the raw start of the OS memory mapping (offset 0).
  /// @return Const pointer to the base of the OS mapping.
  [[nodiscard]] const uint8_t* RawData() const noexcept { return data_; }

  /// @brief Returns the total OS-mapped byte size of the underlying file.
  /// @return Total underlying file size in bytes.
  [[nodiscard]] size_t RawSize() const noexcept { return size_; }

  /// @brief Returns a read-only byte span covering the entire underlying OS mapping.
  /// @return Span `{RawData(), RawSize()}`.
  [[nodiscard]] std::span<const uint8_t> RawBytes() const noexcept { return {data_, size_}; }

 private:
  friend class CasStore;

  void SetViewOffset(size_t offset) noexcept {
    view_offset_ = (offset <= size_) ? offset : size_;
  }

  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  size_t view_offset_ = 0;
  bool is_open_ = false;
};

/// @brief Wraps raw FlatBuffers bytes in the 48-byte BLAKE3 integrity envelope.
/// @param payload Raw uncompressed FlatBuffers payload bytes.
/// @return Enveloped buffer (`kFlatBufferEnvelopeBytes + payload.size()` bytes).
[[nodiscard]] std::vector<uint8_t> WrapFlatBufferEnvelope(std::span<const uint8_t> payload);

/// @brief Validates a 48-byte BLAKE3 integrity envelope and returns the zero-copy payload slice.
///
/// Verifies exact file length (`raw.size() == 48 + payload_len`), magic prefix, and full
/// 256-bit BLAKE3 digest over the entire payload (including any trailing padding bytes).
///
/// @param raw Full on-disk enveloped `.fbs` byte span.
/// @return Verified 16-byte-aligned payload slice, or `std::nullopt` on any corruption/truncation.
[[nodiscard]] std::optional<std::span<const uint8_t>> UnwrapVerifiedFlatBufferEnvelope(
    std::span<const uint8_t> raw) noexcept;

/// @brief Compresses raw bytes into a single Zstd frame.
/// @param raw Uncompressed input byte buffer.
/// @param level Zstd compression level (default `3`).
/// @return Compressed Zstd frame bytes, or `ErrorCode::kIo` on Zstd error.
[[nodiscard]] Result<std::vector<uint8_t>> ZstdCompress(std::span<const uint8_t> raw,
                                                        int level = 3);

/// @brief Decompresses a Zstd frame with a strict upper bound on output bytes.
///
/// Uses `ZSTD_getFrameContentSize` for single-shot decompression when frame content
/// size is known, and falls back to `ZSTD_decompressStream` for streaming/unknown-size
/// or multi-frame inputs while strictly enforcing @p max_output_bytes.
///
/// @param compressed Input Zstd compressed frame bytes.
/// @param max_output_bytes Hard cap on decompressed bytes (default 2 GiB).
/// @return Decompressed byte vector, `ErrorCode::kResourceLimit` if @p max_output_bytes
///         would be exceeded, or `ErrorCode::kIo` on corrupt/truncated input.
[[nodiscard]] Result<std::vector<uint8_t>> ZstdDecompress(
    std::span<const uint8_t> compressed, size_t max_output_bytes = kDefaultMaxDecompressBytes);

/// @brief Result of resolving the active `svpp` disk cache root directory.
struct CacheDirResolution {
  /// @brief Resolved root cache directory path (empty when @ref disabled is `true`).
  std::filesystem::path dir;
  /// @brief `true` when caching was disabled via `SVPP_NO_CACHE=1`.
  bool disabled = false;
};

/// @brief Resolves the default `svpp` cache directory using platform and environment precedence.
///
/// Precedence order:
/// 1. Non-empty @p explicit_dir
/// 2. `SVPP_NO_CACHE=1` disables caching (`disabled = true`)
/// 3. `SVPP_CACHE_DIR` environment variable
/// 4. `XDG_CACHE_HOME/svpp` (POSIX) or `%LOCALAPPDATA%/svpp/cache` (Windows)
/// 5. `~/.cache/svpp` (POSIX) or `%USERPROFILE%/.cache/svpp` (Windows)
///
/// @param explicit_dir Optional caller-specified cache directory override.
/// @return Resolved directory path and disabled flag.
[[nodiscard]] CacheDirResolution ResolveDefaultCacheDir(
    std::optional<std::filesystem::path> explicit_dir = std::nullopt);

/// @brief Verifies a raw FlatBuffers buffer with custom verifier options and returns its root.
/// @tparam T Generated FlatBuffers table type providing `Verify(flatbuffers::Verifier&)`.
/// @param buf Raw uncompressed FlatBuffers payload bytes.
/// @param opts FlatBuffers verifier options (depth, table count, alignment, max size).
/// @return Verified typed root pointer, or `nullptr` if @p buf is empty, truncated,
///         oversized, misaligned, or fails FlatBuffers verification.
template <typename T>
[[nodiscard]] inline const T* VerifyFlatBufferRoot(
    std::span<const uint8_t> buf, const flatbuffers::Verifier::Options& opts) noexcept {
  if (buf.data() == nullptr || buf.size() < sizeof(flatbuffers::uoffset_t) ||
      buf.size() >= opts.max_size) {
    return nullptr;
  }
  flatbuffers::Verifier verifier(buf.data(), buf.size(), opts);
  if (!verifier.VerifyBuffer<T>(nullptr)) {
    return nullptr;
  }
  return flatbuffers::GetRoot<T>(buf.data());
}

/// @brief Verifies a raw FlatBuffers buffer with default verifier options and returns its root.
/// @tparam T Generated FlatBuffers table type providing `Verify(flatbuffers::Verifier&)`.
/// @param buf Raw uncompressed FlatBuffers payload bytes.
/// @return Verified typed root pointer, or `nullptr` on any verification failure.
template <typename T>
[[nodiscard]] inline const T* VerifyFlatBufferRoot(std::span<const uint8_t> buf) noexcept {
  return VerifyFlatBufferRoot<T>(buf, flatbuffers::Verifier::Options{});
}

/// @brief Owning handle combining a read-only `MappedFile` and its verified `DepManifest` root.
struct MappedDepManifest {
  /// @brief Backing read-only memory mapping keeping @ref root valid.
  MappedFile mapping;
  /// @brief Verified zero-copy root pointer into @ref mapping.
  const DepManifest* root = nullptr;

  /// @brief Dereferences directly to the verified `DepManifest` table.
  /// @return Verified `DepManifest` pointer.
  [[nodiscard]] const DepManifest* operator->() const noexcept { return root; }

  /// @brief Returns the verified zero-copy FlatBuffers payload slice inside @ref mapping.
  /// @return Verified FlatBuffers payload byte span.
  [[nodiscard]] std::span<const uint8_t> PayloadSpan() const noexcept {
    return mapping.PayloadSpan();
  }
};

/// @brief Owning handle combining a read-only `MappedFile` and its verified
///        `PrimarySnapshotManifest` root.
struct MappedPrimarySnapshot {
  /// @brief Backing read-only memory mapping keeping @ref root valid.
  MappedFile mapping;
  /// @brief Verified zero-copy root pointer into @ref mapping.
  const PrimarySnapshotManifest* root = nullptr;

  /// @brief Returns the verified `PrimarySnapshotManifest` root pointer.
  /// @return Verified `PrimarySnapshotManifest` pointer (or `nullptr` if uninitialized).
  [[nodiscard]] const PrimarySnapshotManifest* Root() const noexcept { return root; }

  /// @brief Dereferences directly to the verified `PrimarySnapshotManifest` table.
  /// @return Verified `PrimarySnapshotManifest` pointer.
  [[nodiscard]] const PrimarySnapshotManifest* operator->() const noexcept { return root; }

  /// @brief Returns the verified zero-copy FlatBuffers payload slice inside @ref mapping.
  /// @return Verified FlatBuffers payload byte span.
  [[nodiscard]] std::span<const uint8_t> PayloadSpan() const noexcept {
    return mapping.PayloadSpan();
  }
};

/// @brief Owning handle combining a read-only `MappedFile` and its verified
///        `IrPartitionManifest` root.
struct MappedIrPartition {
  /// @brief Backing read-only memory mapping keeping @ref root valid.
  MappedFile mapping;
  /// @brief Verified zero-copy root pointer into @ref mapping.
  const IrPartitionManifest* root = nullptr;

  /// @brief Returns the verified `IrPartitionManifest` root pointer.
  /// @return Verified `IrPartitionManifest` pointer (or `nullptr` if uninitialized).
  [[nodiscard]] const IrPartitionManifest* Root() const noexcept { return root; }

  /// @brief Dereferences directly to the verified `IrPartitionManifest` table.
  /// @return Verified `IrPartitionManifest` pointer.
  [[nodiscard]] const IrPartitionManifest* operator->() const noexcept { return root; }

  /// @brief Returns the verified zero-copy FlatBuffers payload slice inside @ref mapping.
  /// @return Verified FlatBuffers payload byte span.
  [[nodiscard]] std::span<const uint8_t> PayloadSpan() const noexcept {
    return mapping.PayloadSpan();
  }
};

/// @brief Move-only owning handle combining decompressed `DerivedExecArtifact` FlatBuffers bytes
///        and its verified root pointer.
struct LoadedDerivedExecArtifact {
  /// @brief Owned decompressed FlatBuffers payload backing @ref root.
  std::vector<uint8_t> fb_bytes;
  /// @brief Verified root pointer into @ref fb_bytes.
  const DerivedExecArtifact* root = nullptr;

  /// @brief Constructs an empty, uninitialized `LoadedDerivedExecArtifact`.
  LoadedDerivedExecArtifact() noexcept = default;

  /// @brief Constructs a `LoadedDerivedExecArtifact` owning @p bytes and verified @p root_ptr.
  /// @param bytes Decompressed FlatBuffers byte buffer.
  /// @param root_ptr Verified `DerivedExecArtifact` root pointer inside @p bytes.
  LoadedDerivedExecArtifact(std::vector<uint8_t> bytes,
                            const DerivedExecArtifact* root_ptr) noexcept
      : fb_bytes(std::move(bytes)), root(root_ptr) {}

  /// @brief Copy construction is disabled to keep @ref root bound to its owning buffer.
  LoadedDerivedExecArtifact(const LoadedDerivedExecArtifact&) = delete;

  /// @brief Copy assignment is disabled to keep @ref root bound to its owning buffer.
  LoadedDerivedExecArtifact& operator=(const LoadedDerivedExecArtifact&) = delete;

  /// @brief Move-constructs ownership while preserving pointer validity into @ref fb_bytes.
  /// @param other Source handle left with `root == nullptr`.
  LoadedDerivedExecArtifact(LoadedDerivedExecArtifact&& other) noexcept
      : fb_bytes(std::move(other.fb_bytes)), root(other.root) {
    other.root = nullptr;
  }

  /// @brief Move-assigns ownership while preserving pointer validity into @ref fb_bytes.
  /// @param other Source handle left with `root == nullptr`.
  /// @return Reference to `*this`.
  LoadedDerivedExecArtifact& operator=(LoadedDerivedExecArtifact&& other) noexcept {
    if (this != &other) {
      fb_bytes = std::move(other.fb_bytes);
      root = other.root;
      other.root = nullptr;
    }
    return *this;
  }

  /// @brief Returns the verified `DerivedExecArtifact` root pointer.
  /// @return Verified `DerivedExecArtifact` pointer (or `nullptr` if uninitialized).
  [[nodiscard]] const DerivedExecArtifact* Root() const noexcept { return root; }

  /// @brief Dereferences directly to the verified `DerivedExecArtifact` table.
  /// @return Verified `DerivedExecArtifact` pointer.
  [[nodiscard]] const DerivedExecArtifact* operator->() const noexcept { return root; }

  /// @brief Returns a read-only span over the decompressed FlatBuffers payload bytes.
  /// @return Decompressed FlatBuffers payload byte span.
  [[nodiscard]] std::span<const uint8_t> PayloadSpan() const noexcept { return fb_bytes; }
};

/// @brief Sharded, NFS-safe, content-addressed disk store for compressed blobs and FlatBuffers.
///
/// Entries are laid out as `<root>/<namespace>/<2-hex>/<64-hex>.<ext>` and published via
/// per-process unique temporary files (`<target>.tmp.<pid>.<counter>`) followed by atomic
/// `std::filesystem::rename`.
class CasStore {
 public:
  /// @brief Constructs a `CasStore` rooted at @p root_dir.
  /// @param root_dir Root directory for sharded cache namespaces.
  explicit CasStore(std::filesystem::path root_dir);

  /// @brief Returns the configured root directory of this store.
  /// @return Const reference to the store root path.
  [[nodiscard]] const std::filesystem::path& RootDir() const noexcept { return root_dir_; }

  /// @brief Computes the sharded filesystem path for a content-addressed entry.
  ///
  /// Uses layout `root/ns/shard/hex_key.ext` where `shard` is the first two hex characters
  /// of @p key.
  ///
  /// @param ns Namespace directory name (e.g. `"blob"`, `"flat"`, `"dep"`).
  /// @param key 256-bit BLAKE3 content or base key.
  /// @param ext File extension without leading dot (e.g. `"zst"`, `"fbs"`).
  /// @return Sharded target filesystem path.
  [[nodiscard]] std::filesystem::path EntryPath(std::string_view ns, const Blake3Digest& key,
                                                std::string_view ext) const;

  /// @brief Compresses @p raw_bytes with Zstd and atomically stores a sharded blob entry.
  /// @param ns Namespace directory name (must be a safe single path component).
  /// @param key 256-bit BLAKE3 key.
  /// @param raw_bytes Uncompressed payload bytes to store.
  /// @param zstd_level Zstd compression level (default `3`).
  /// @return `OkStatus()` on success (including benign concurrent CAS publish race),
  ///         or an error status on invalid namespace or filesystem/compression failure.
  [[nodiscard]] Status PutCompressedBlob(std::string_view ns, const Blake3Digest& key,
                                         std::span<const uint8_t> raw_bytes,
                                         int zstd_level = 3) const;

  /// @brief Reads and decompresses a sharded Zstd blob entry if present and valid.
  ///
  /// Missing entries as well as corrupt or truncated Zstd frames are treated cleanly
  /// as cache misses (`std::nullopt`).
  ///
  /// @param ns Namespace directory name.
  /// @param key 256-bit BLAKE3 key.
  /// @param max_output_bytes Hard cap on decompressed bytes (default 2 GiB).
  /// @return Optional decompressed payload (`std::nullopt` on miss or corrupt frame),
  ///         or `ErrorCode::kInvalidOption` on invalid namespace.
  [[nodiscard]] Result<std::optional<std::vector<uint8_t>>> GetCompressedBlob(
      std::string_view ns, const Blake3Digest& key,
      size_t max_output_bytes = kDefaultMaxDecompressBytes) const;

  /// @brief Zstd-compresses @p raw_bytes and stores them inside the 48-byte BLAKE3 envelope.
  ///
  /// Readers verify envelope magic, exact payload length, and 256-bit BLAKE3 integrity BEFORE
  /// invoking Zstd decompression.
  ///
  /// @param ns Namespace directory name (must be a safe single path component).
  /// @param key 256-bit BLAKE3 key.
  /// @param raw_bytes Uncompressed payload bytes to store.
  /// @param zstd_level Zstd compression level (default `3`).
  /// @return `OkStatus()` on success, or an error status on invalid namespace or I/O failure.
  [[nodiscard]] Status PutEnvelopedCompressedBlob(std::string_view ns, const Blake3Digest& key,
                                                  std::span<const uint8_t> raw_bytes,
                                                  int zstd_level = 3) const;

  /// @brief Verifies the 48-byte BLAKE3 envelope and decompresses a sharded Zstd blob entry.
  ///
  /// Missing entries, envelope tampering, truncation, or corrupt Zstd frames return
  /// `std::nullopt` cleanly.
  ///
  /// @param ns Namespace directory name.
  /// @param key 256-bit BLAKE3 key.
  /// @param max_output_bytes Hard cap on decompressed bytes (default 2 GiB).
  /// @return Optional decompressed payload (`std::nullopt` on miss or integrity failure),
  ///         or `ErrorCode::kInvalidOption` on invalid namespace.
  [[nodiscard]] Result<std::optional<std::vector<uint8_t>>> GetEnvelopedCompressedBlob(
      std::string_view ns, const Blake3Digest& key,
      size_t max_output_bytes = kDefaultMaxDecompressBytes) const;

  /// @brief Atomically stores an uncompressed FlatBuffer payload for zero-copy `mmap` access.
  /// @param ns Namespace directory name (e.g. `"flat"` or `"dep"`).
  /// @param key 256-bit BLAKE3 key.
  /// @param fb_bytes Uncompressed FlatBuffers bytes.
  /// @return `OkStatus()` on success, or error on invalid namespace, empty payload, or I/O error.
  [[nodiscard]] Status PutVerifiedFlatBuffer(std::string_view ns, const Blake3Digest& key,
                                             std::span<const uint8_t> fb_bytes) const;

  /// @brief Memory-maps a sharded FlatBuffer entry read-only if present.
  /// @param ns Namespace directory name.
  /// @param key 256-bit BLAKE3 key.
  /// @return Optional read-only `MappedFile` (`std::nullopt` on miss), or error on invalid
  ///         namespace or unexpected OS mapping failure.
  [[nodiscard]] Result<std::optional<MappedFile>> GetMappedFlatBuffer(
      std::string_view ns, const Blake3Digest& key) const;

  /// @brief Verifies and stores a `DepManifest` FlatBuffer under the `"dep"` namespace.
  /// @param base_key Base compilation key identifying the manifest slot.
  /// @param manifest_bytes Serialized `DepManifest` FlatBuffer bytes.
  /// @return `OkStatus()` on success, `ErrorCode::kInvalidOption` if verification fails,
  ///         or `ErrorCode::kIo` on filesystem error.
  [[nodiscard]] Status PutDepManifest(const Blake3Digest& base_key,
                                      std::span<const uint8_t> manifest_bytes) const;

  /// @brief Memory-maps and verifies a `DepManifest` FlatBuffer from the `"dep"` namespace.
  ///
  /// Missing files or corrupt/truncated FlatBuffers payloads return `std::nullopt` cleanly.
  ///
  /// @param base_key Base compilation key identifying the manifest slot.
  /// @return Optional `MappedDepManifest` holding both the mapping and verified root pointer.
  [[nodiscard]] Result<std::optional<MappedDepManifest>> LoadDepManifest(
      const Blake3Digest& base_key) const;

  /// @brief Verifies and stores a `PrimarySnapshotManifest` FlatBuffer under `"prim_snap"`.
  ///
  /// Wraps the payload in the 48-byte BLAKE3 integrity envelope via `PutVerifiedFlatBuffer`.
  ///
  /// @param key 256-bit BLAKE3 primary snapshot key.
  /// @param fb_bytes Serialized `PrimarySnapshotManifest` FlatBuffer bytes.
  /// @return `OkStatus()` on success, `ErrorCode::kInvalidOption` if verification fails,
  ///         or `ErrorCode::kIo` on filesystem error.
  [[nodiscard]] Status PutPrimarySnapshotManifest(const Blake3Digest& key,
                                                  std::span<const uint8_t> fb_bytes) const;

  /// @brief Memory-maps and verifies a `PrimarySnapshotManifest` from `"prim_snap"`.
  ///
  /// Missing files, broken BLAKE3 envelopes, or corrupt/truncated FlatBuffers payloads
  /// return `std::nullopt` cleanly.
  ///
  /// @param key 256-bit BLAKE3 primary snapshot key.
  /// @return Optional `MappedPrimarySnapshot` holding both the mapping and verified root pointer.
  [[nodiscard]] Result<std::optional<MappedPrimarySnapshot>> LoadPrimarySnapshotManifest(
      const Blake3Digest& key) const;

  /// @brief Compresses and stores a primary snapshot IR payload blob under `"prim_ir"`.
  ///
  /// Uses Zstd compression with content checksum verification enabled via `PutCompressedBlob`.
  ///
  /// @param blob_key 256-bit BLAKE3 key of the uncompressed IR blob.
  /// @param raw_ir_bytes Uncompressed serialized IR bytes.
  /// @param zstd_level Zstd compression level (default `3`).
  /// @return `OkStatus()` on success, or an error status on compression/I/O failure.
  [[nodiscard]] Status PutPrimarySnapshotIrBlob(const Blake3Digest& blob_key,
                                                std::span<const uint8_t> raw_ir_bytes,
                                                int zstd_level = 3) const;

  /// @brief Reads and decompresses a primary snapshot IR payload blob from `"prim_ir"`.
  ///
  /// Missing entries or corrupt/truncated Zstd frames return `std::nullopt` cleanly.
  ///
  /// @param blob_key 256-bit BLAKE3 key of the uncompressed IR blob.
  /// @param max_output_bytes Hard cap on decompressed bytes (default 2 GiB).
  /// @return Optional decompressed IR payload bytes (`std::nullopt` on miss or corruption).
  [[nodiscard]] Result<std::optional<std::vector<uint8_t>>> LoadPrimarySnapshotIrBlob(
      const Blake3Digest& blob_key, size_t max_output_bytes = kDefaultMaxDecompressBytes) const;

  /// @brief Verifies and stores an `IrPartitionManifest` FlatBuffer under `"ir_part"`.
  ///
  /// Wraps the payload in the 48-byte BLAKE3 integrity envelope via `PutVerifiedFlatBuffer`.
  ///
  /// @param key 256-bit BLAKE3 partition manifest key.
  /// @param fb_bytes Serialized `IrPartitionManifest` FlatBuffer bytes.
  /// @return `OkStatus()` on success, `ErrorCode::kInvalidOption` if verification fails,
  ///         or `ErrorCode::kIo` on filesystem error.
  [[nodiscard]] Status PutIrPartitionManifest(const Blake3Digest& key,
                                              std::span<const uint8_t> fb_bytes) const;

  /// @brief Memory-maps and verifies an `IrPartitionManifest` from `"ir_part"`.
  ///
  /// Missing files, broken BLAKE3 envelopes, or corrupt/truncated FlatBuffers payloads
  /// return `std::nullopt` cleanly.
  ///
  /// @param key 256-bit BLAKE3 partition manifest key.
  /// @return Optional `MappedIrPartition` holding both the mapping and verified root pointer.
  [[nodiscard]] Result<std::optional<MappedIrPartition>> LoadIrPartitionManifest(
      const Blake3Digest& key) const;

  /// @brief Compresses and stores a per-module IR partition blob under `"ir_part_blob"`.
  ///
  /// Uses Zstd compression with content checksum verification enabled via `PutCompressedBlob`.
  ///
  /// @param blob_key 256-bit BLAKE3 key of the uncompressed partition IR blob.
  /// @param raw_ir_bytes Uncompressed serialized IR bytes.
  /// @param zstd_level Zstd compression level (default `3`).
  /// @return `OkStatus()` on success, or an error status on compression/I/O failure.
  [[nodiscard]] Status PutIrPartitionIrBlob(const Blake3Digest& blob_key,
                                            std::span<const uint8_t> raw_ir_bytes,
                                            int zstd_level = 3) const;

  /// @brief Reads and decompresses a per-module IR partition blob from `"ir_part_blob"`.
  ///
  /// Missing entries or corrupt/truncated Zstd frames return `std::nullopt` cleanly.
  ///
  /// @param blob_key 256-bit BLAKE3 key of the uncompressed partition IR blob.
  /// @param max_output_bytes Hard cap on decompressed bytes (default 2 GiB).
  /// @return Optional decompressed IR payload bytes (`std::nullopt` on miss or corruption).
  [[nodiscard]] Result<std::optional<std::vector<uint8_t>>> LoadIrPartitionIrBlob(
      const Blake3Digest& blob_key, size_t max_output_bytes = kDefaultMaxDecompressBytes) const;

  /// @brief Verifies, Zstd-compresses, and BLAKE3-envelope-stores a `DerivedExecArtifact`.
  ///
  /// Wraps `ZstdCompress(fb_bytes)` inside the 48-byte BLAKE3 integrity envelope under
  /// `kDerivedExecCacheNamespace` (`.fbz`) so readers verify cryptographic integrity before
  /// touching Zstd or FlatBuffers.
  ///
  /// @param key 256-bit BLAKE3 derived execution cache key.
  /// @param fb_bytes Uncompressed serialized `DerivedExecArtifact` FlatBuffers payload.
  /// @param zstd_level Zstd compression level (default `3`).
  /// @return `OkStatus()` on success, `ErrorCode::kInvalidOption` if FlatBuffers verification
  ///         fails, or an I/O/compression error status.
  [[nodiscard]] Status PutDerivedExecArtifact(const Blake3Digest& key,
                                              std::span<const uint8_t> fb_bytes,
                                              int zstd_level = 3) const;

  /// @brief Loads, envelope-verifies, Zstd-decompresses, and FlatBuffers-verifies a
  ///        `DerivedExecArtifact`.
  ///
  /// Verifies the 48-byte BLAKE3 integrity envelope (magic, exact payload length, and 256-bit
  /// BLAKE3 digest) BEFORE invoking Zstd decompression or FlatBuffers verification. Missing
  /// files, envelope tampering, truncation, decompression bomb cap violations, or corrupt
  /// FlatBuffers payloads all return `std::nullopt` cleanly.
  ///
  /// @param key 256-bit BLAKE3 derived execution cache key.
  /// @param max_output_bytes Hard cap on decompressed FlatBuffers bytes (default 2 GiB).
  /// @return Optional `LoadedDerivedExecArtifact` (`std::nullopt` on miss or any integrity
  ///         violation), or an error status on invalid store configuration.
  [[nodiscard]] Result<std::optional<LoadedDerivedExecArtifact>> LoadDerivedExecArtifact(
      const Blake3Digest& key, size_t max_output_bytes = kDefaultMaxDecompressBytes) const;

 private:
  [[nodiscard]] Status PutEnvelopedBytes(std::string_view ns, const Blake3Digest& key,
                                         std::string_view ext, std::span<const uint8_t> payload,
                                         bool allow_existing_race) const;
  [[nodiscard]] Result<std::optional<MappedFile>> GetMappedEnvelopedBytes(
      std::string_view ns, const Blake3Digest& key, std::string_view ext) const;
  [[nodiscard]] Status PutVerifiedFlatBufferImpl(std::string_view ns, const Blake3Digest& key,
                                                 std::span<const uint8_t> fb_bytes,
                                                 bool allow_existing_race) const;

  std::filesystem::path root_dir_;
};

}  // namespace svpp::cache
