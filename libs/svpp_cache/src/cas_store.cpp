#include "svpp/cache/cas_store.hpp"

#include <fmt/format.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "svpp/base/fs_util.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace svpp::cache {
namespace {

constexpr std::array<char, 16> kHexDigits = {
    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',
};

[[nodiscard]] int DecodeHexNibble(char ch) noexcept {
  if (ch >= '0' && ch <= '9') {
    return ch - '0';
  }
  if (ch >= 'a' && ch <= 'f') {
    return 10 + (ch - 'a');
  }
  if (ch >= 'A' && ch <= 'F') {
    return 10 + (ch - 'A');
  }
  return -1;
}

[[nodiscard]] uint64_t CurrentProcessId() noexcept {
#ifdef _WIN32
  return static_cast<uint64_t>(::_getpid());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

[[nodiscard]] uint64_t SplitMix64(uint64_t x) noexcept {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27u)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31u);
}

[[nodiscard]] uint64_t ProcessEntropySeed() noexcept {
  static const uint64_t kSeed = []() noexcept -> uint64_t {
    uint64_t entropy = SplitMix64(CurrentProcessId());
    const auto steady_ns = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto sys_ns = std::chrono::system_clock::now().time_since_epoch().count();
    entropy ^= SplitMix64(static_cast<uint64_t>(steady_ns));
    entropy ^= SplitMix64(static_cast<uint64_t>(sys_ns));
    static const uint8_t kModuleAnchor = 0u;
    const auto stack_addr = reinterpret_cast<uintptr_t>(&entropy);
    const auto module_addr = reinterpret_cast<uintptr_t>(&kModuleAnchor);
    entropy ^= SplitMix64(static_cast<uint64_t>(stack_addr) ^ static_cast<uint64_t>(module_addr));
#ifdef __APPLE__
    uint64_t os_rand = 0u;
    ::arc4random_buf(&os_rand, sizeof(os_rand));
    entropy ^= SplitMix64(os_rand);
#endif
    return entropy;
  }();
  return kSeed;
}

[[nodiscard]] std::string FormatHexU64(uint64_t v) {
  std::string out(16u, '0');
  for (size_t i = 0; i < 16u; ++i) {
    const auto shift = static_cast<unsigned>((15u - i) * 4u);
    out[i] = kHexDigits[(v >> shift) & 0x0Fu];
  }
  return out;
}

[[nodiscard]] bool IsSafePathToken(std::string_view token) noexcept {
  if (token.empty() || token == "." || token == "..") {
    return false;
  }
  for (char ch : token) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::optional<std::string> GetEnvNonEmpty(const char* name) {
  const char* val = std::getenv(name);
  if (val == nullptr || *val == '\0') {
    return std::nullopt;
  }
  return std::string(val);
}

[[nodiscard]] bool IsTruthyFlag(std::string_view val) noexcept {
  return val == "1" || val == "true" || val == "TRUE" || val == "yes" || val == "YES" ||
         val == "on" || val == "ON";
}

struct ZstdCCtxDeleter {
  void operator()(ZSTD_CCtx* ctx) const noexcept {
    if (ctx != nullptr) {
      (void)ZSTD_freeCCtx(ctx);
    }
  }
};

using UniqueZstdCCtx = std::unique_ptr<ZSTD_CCtx, ZstdCCtxDeleter>;

struct ZstdDStreamDeleter {
  void operator()(ZSTD_DStream* stream) const noexcept {
    if (stream != nullptr) {
      (void)ZSTD_freeDStream(stream);
    }
  }
};

using UniqueZstdDStream = std::unique_ptr<ZSTD_DStream, ZstdDStreamDeleter>;

[[nodiscard]] Result<std::vector<uint8_t>> ZstdDecompressStreaming(
    std::span<const uint8_t> compressed, size_t max_output_bytes) {
  UniqueZstdDStream dstream(ZSTD_createDStream());
  if (!dstream) {
    return std::unexpected(
        Error::Make(ErrorCode::kMemoryBudgetExceeded, "failed to allocate ZSTD_DStream"));
  }
  const size_t init_rc = ZSTD_initDStream(dstream.get());
  if (ZSTD_isError(init_rc) != 0u) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("ZSTD_initDStream failed: {}", ZSTD_getErrorName(init_rc))));
  }

  const size_t chunk_cap = ZSTD_DStreamOutSize();
  std::vector<uint8_t> chunk(chunk_cap);
  std::vector<uint8_t> out;

  ZSTD_inBuffer in_buf{.src = compressed.data(), .size = compressed.size(), .pos = 0};
  size_t last_rc = 0;
  bool produced_frame = false;

  while (in_buf.pos < in_buf.size) {
    ZSTD_outBuffer out_buf{.dst = chunk.data(), .size = chunk.size(), .pos = 0};
    last_rc = ZSTD_decompressStream(dstream.get(), &out_buf, &in_buf);
    if (ZSTD_isError(last_rc) != 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo,
                      fmt::format("ZSTD_decompressStream failed: {}", ZSTD_getErrorName(last_rc))));
    }
    if (out_buf.pos > max_output_bytes || out.size() > max_output_bytes - out_buf.pos) {
      return std::unexpected(Error::Make(
          ErrorCode::kResourceLimit,
          fmt::format("zstd decompressed output exceeds cap of {} bytes", max_output_bytes)));
    }
    if (out_buf.pos > 0) {
      out.insert(out.end(), chunk.begin(),
                 chunk.begin() + static_cast<std::ptrdiff_t>(out_buf.pos));
    }
    if (last_rc == 0) {
      produced_frame = true;
    }
  }

  // Drain any buffered output remaining inside the decoder if output buffer filled on the last
  // step.
  while (last_rc != 0) {
    ZSTD_outBuffer out_buf{.dst = chunk.data(), .size = chunk.size(), .pos = 0};
    const size_t prev_pos = in_buf.pos;
    last_rc = ZSTD_decompressStream(dstream.get(), &out_buf, &in_buf);
    if (ZSTD_isError(last_rc) != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          fmt::format("ZSTD_decompressStream drain failed: {}", ZSTD_getErrorName(last_rc))));
    }
    if (out_buf.pos > max_output_bytes || out.size() > max_output_bytes - out_buf.pos) {
      return std::unexpected(Error::Make(
          ErrorCode::kResourceLimit,
          fmt::format("zstd decompressed output exceeds cap of {} bytes", max_output_bytes)));
    }
    if (out_buf.pos > 0) {
      out.insert(out.end(), chunk.begin(),
                 chunk.begin() + static_cast<std::ptrdiff_t>(out_buf.pos));
    }
    if (last_rc == 0) {
      produced_frame = true;
      break;
    }
    if (out_buf.pos == 0 && in_buf.pos == prev_pos) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated zstd frame: unexpected end of compressed stream"));
    }
  }

  if (!produced_frame) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "truncated zstd frame: no complete frame decoded"));
  }
  return out;
}

[[nodiscard]] Status WriteAtomicCasFile(const std::filesystem::path& target,
                                        std::span<const uint8_t> data,
                                        bool treat_existing_race_as_ok) {
  SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(target));

  static std::atomic<uint64_t> counter{0};
  const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
  const uint64_t nonce = SplitMix64(ProcessEntropySeed() ^ seq);
  const std::filesystem::path tmp_path(fmt::format("{}.tmp.{}.{}.{}", target.string(),
                                                   CurrentProcessId(), FormatHexU64(nonce), seq));

  {
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to create temp cache file '{}'", tmp_path.string())));
    }
    if (!data.empty()) {
      const auto max_chunk = static_cast<size_t>(std::numeric_limits<std::streamsize>::max());
      size_t offset = 0;
      while (offset < data.size()) {
        const size_t chunk_len = std::min(data.size() - offset, max_chunk);
        out.write(reinterpret_cast<const char*>(data.data() + offset),
                  static_cast<std::streamsize>(chunk_len));
        if (!out.good()) {
          break;
        }
        offset += chunk_len;
      }
    }
    out.flush();
    const bool write_ok = out.good();
    out.close();
    if (!write_ok || !out.good()) {
      std::error_code rm_ec;
      (void)std::filesystem::remove(tmp_path, rm_ec);
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to write temp cache file '{}'", tmp_path.string())));
    }
  }

  std::error_code rename_ec;
  std::filesystem::rename(tmp_path, target, rename_ec);
  if (rename_ec) {
    std::error_code rm_ec;
    (void)std::filesystem::remove(tmp_path, rm_ec);
    if (treat_existing_race_as_ok) {
      // Only treat a concurrent publish race as benign when the existing file on disk matches
      // the exact BLAKE3 digest of the bytes we just attempted to publish.
      const auto existing_digest = Blake3Stream::HashFile(target);
      if (existing_digest.has_value() && *existing_digest == Blake3Stream::HashBytes(data)) {
        return OkStatus();
      }
    }
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to publish cache entry '{}': {}",
                                                target.string(), rename_ec.message())));
  }
  return OkStatus();
}

}  // namespace

std::string Blake3Digest::ToHex() const {
  std::string out;
  out.resize(kHexLength);
  for (size_t i = 0; i < kByteLength; ++i) {
    const unsigned b = bytes[i];
    out[2 * i] = kHexDigits[(b >> 4u) & 0x0Fu];
    out[2 * i + 1] = kHexDigits[b & 0x0Fu];
  }
  return out;
}

Result<Blake3Digest> Blake3Digest::FromHex(std::string_view hex) {
  if (hex.size() != kHexLength) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("invalid BLAKE3 hex length {}: expected {}", hex.size(), kHexLength)));
  }
  Blake3Digest digest;
  for (size_t i = 0; i < kByteLength; ++i) {
    const int hi = DecodeHexNibble(hex[2 * i]);
    const int lo = DecodeHexNibble(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption,
                      fmt::format("invalid hexadecimal character in BLAKE3 digest '{}'", hex)));
    }
    digest.bytes[i] =
        static_cast<uint8_t>((static_cast<unsigned>(hi) << 4u) | static_cast<unsigned>(lo));
  }
  return digest;
}

Blake3Stream::Blake3Stream() noexcept {
  blake3_hasher_init(&hasher_);
}

void Blake3Stream::Reset() noexcept {
  blake3_hasher_reset(&hasher_);
}

void Blake3Stream::Update(std::span<const uint8_t> data) noexcept {
  if (!data.empty()) {
    blake3_hasher_update(&hasher_, data.data(), data.size());
  }
}

void Blake3Stream::Update(std::string_view text) noexcept {
  if (!text.empty()) {
    blake3_hasher_update(&hasher_, text.data(), text.size());
  }
}

void Blake3Stream::UpdateU8(uint8_t value) noexcept {
  blake3_hasher_update(&hasher_, &value, 1);
}

void Blake3Stream::UpdateU32(uint32_t value) noexcept {
  const std::array<uint8_t, 4> le = {
      static_cast<uint8_t>(value & 0xFFu),
      static_cast<uint8_t>((value >> 8u) & 0xFFu),
      static_cast<uint8_t>((value >> 16u) & 0xFFu),
      static_cast<uint8_t>((value >> 24u) & 0xFFu),
  };
  blake3_hasher_update(&hasher_, le.data(), le.size());
}

void Blake3Stream::UpdateU64(uint64_t value) noexcept {
  const std::array<uint8_t, 8> le = {
      static_cast<uint8_t>(value & 0xFFu),          static_cast<uint8_t>((value >> 8u) & 0xFFu),
      static_cast<uint8_t>((value >> 16u) & 0xFFu), static_cast<uint8_t>((value >> 24u) & 0xFFu),
      static_cast<uint8_t>((value >> 32u) & 0xFFu), static_cast<uint8_t>((value >> 40u) & 0xFFu),
      static_cast<uint8_t>((value >> 48u) & 0xFFu), static_cast<uint8_t>((value >> 56u) & 0xFFu),
  };
  blake3_hasher_update(&hasher_, le.data(), le.size());
}

void Blake3Stream::UpdateLenPrefixed(std::span<const uint8_t> data) noexcept {
  UpdateU64(static_cast<uint64_t>(data.size()));
  Update(data);
}

void Blake3Stream::UpdateLenPrefixed(std::string_view text) noexcept {
  UpdateU64(static_cast<uint64_t>(text.size()));
  Update(text);
}

Blake3Digest Blake3Stream::Finalize() const noexcept {
  Blake3Digest out;
  blake3_hasher_finalize(&hasher_, out.bytes.data(), out.bytes.size());
  return out;
}

Blake3Digest Blake3Stream::HashBytes(std::span<const uint8_t> data) noexcept {
  Blake3Stream stream;
  stream.Update(data);
  return stream.Finalize();
}

Blake3Digest Blake3Stream::HashBytes(std::string_view text) noexcept {
  Blake3Stream stream;
  stream.Update(text);
  return stream.Finalize();
}

Result<Blake3Digest> Blake3Stream::HashFile(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo,
                    fmt::format("cannot hash '{}': not a readable regular file", path.string())));
  }

  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}' for hashing", path.string())));
  }

  Blake3Stream stream;
  std::array<uint8_t, 65536> buf{};
  while (in.good()) {
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    const std::streamsize got = in.gcount();
    if (got > 0) {
      stream.Update(std::span<const uint8_t>(buf.data(), static_cast<size_t>(got)));
    }
  }
  if (in.bad() || (!in.eof() && in.fail())) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("read error while hashing '{}'", path.string())));
  }
  return stream.Finalize();
}

Result<std::vector<uint8_t>> ZstdCompress(std::span<const uint8_t> raw, int level) {
  const size_t bound = ZSTD_compressBound(raw.size());
  if (ZSTD_isError(bound) != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kResourceLimit,
                                       fmt::format("ZSTD_compressBound failed for {} bytes: {}",
                                                   raw.size(), ZSTD_getErrorName(bound))));
  }

  UniqueZstdCCtx cctx(ZSTD_createCCtx());
  if (!cctx) {
    return std::unexpected(
        Error::Make(ErrorCode::kMemoryBudgetExceeded, "failed to allocate ZSTD_CCtx"));
  }
  const size_t lvl_rc = ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_compressionLevel, level);
  if (ZSTD_isError(lvl_rc) != 0u) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("ZSTD_CCtx_setParameter(level) failed: {}",
                                                ZSTD_getErrorName(lvl_rc))));
  }
  // Enable 32-bit XXH64 content checksum so single-bit disk/NFS flips fail decompression cleanly.
  const size_t chk_rc = ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_checksumFlag, 1);
  if (ZSTD_isError(chk_rc) != 0u) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("ZSTD_CCtx_setParameter(checksumFlag) failed: {}",
                                                ZSTD_getErrorName(chk_rc))));
  }

  std::vector<uint8_t> out(bound);
  const uint8_t dummy = 0;
  const void* src_ptr =
      raw.empty() ? static_cast<const void*>(&dummy) : static_cast<const void*>(raw.data());
  const size_t written = ZSTD_compress2(cctx.get(), out.data(), out.size(), src_ptr, raw.size());
  if (ZSTD_isError(written) != 0u) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("ZSTD_compress2 failed: {}", ZSTD_getErrorName(written))));
  }
  out.resize(written);
  return out;
}

Result<std::vector<uint8_t>> ZstdDecompress(std::span<const uint8_t> compressed,
                                            size_t max_output_bytes) {
  if (compressed.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "cannot decompress empty zstd buffer"));
  }

  const unsigned long long content_size =
      ZSTD_getFrameContentSize(compressed.data(), compressed.size());
  if (content_size == ZSTD_CONTENTSIZE_ERROR) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "invalid zstd frame header (ZSTD_CONTENTSIZE_ERROR)"));
  }

  if (content_size != ZSTD_CONTENTSIZE_UNKNOWN) {
    if (content_size > static_cast<unsigned long long>(max_output_bytes)) {
      return std::unexpected(
          Error::Make(ErrorCode::kResourceLimit,
                      fmt::format("zstd frame content size {} exceeds cap of {} bytes",
                                  content_size, max_output_bytes)));
    }
    const size_t frame_compressed_size =
        ZSTD_findFrameCompressedSize(compressed.data(), compressed.size());
    if (ZSTD_isError(frame_compressed_size) != 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("truncated or corrupt zstd frame: {}",
                                                  ZSTD_getErrorName(frame_compressed_size))));
    }
    if (frame_compressed_size == compressed.size()) {
      const auto expected_size = static_cast<size_t>(content_size);
      std::vector<uint8_t> out(expected_size);
      uint8_t dummy = 0;
      void* dst_ptr = out.empty() ? static_cast<void*>(&dummy) : static_cast<void*>(out.data());
      const size_t rc =
          ZSTD_decompress(dst_ptr, expected_size, compressed.data(), compressed.size());
      if (ZSTD_isError(rc) != 0u) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("ZSTD_decompress failed: {}", ZSTD_getErrorName(rc))));
      }
      if (rc != expected_size) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("zstd decompressed size mismatch: got {}, expected {}", rc,
                                        expected_size)));
      }
      return out;
    }
  }

  return ZstdDecompressStreaming(compressed, max_output_bytes);
}

CacheDirResolution ResolveDefaultCacheDir(std::optional<std::filesystem::path> explicit_dir) {
  if (explicit_dir.has_value() && !explicit_dir->empty()) {
    return CacheDirResolution{.dir = std::move(*explicit_dir), .disabled = false};
  }
  if (auto no_cache = GetEnvNonEmpty("SVPP_NO_CACHE");
      no_cache.has_value() && IsTruthyFlag(*no_cache)) {
    return CacheDirResolution{.dir = {}, .disabled = true};
  }
  if (auto env_dir = GetEnvNonEmpty("SVPP_CACHE_DIR"); env_dir.has_value()) {
    return CacheDirResolution{.dir = std::filesystem::path(*env_dir), .disabled = false};
  }
#ifdef _WIN32
  if (auto local_app = GetEnvNonEmpty("LOCALAPPDATA"); local_app.has_value()) {
    return CacheDirResolution{.dir = std::filesystem::path(*local_app) / "svpp" / "cache",
                              .disabled = false};
  }
  if (auto profile = GetEnvNonEmpty("USERPROFILE"); profile.has_value()) {
    return CacheDirResolution{.dir = std::filesystem::path(*profile) / ".cache" / "svpp",
                              .disabled = false};
  }
#else
  if (auto xdg = GetEnvNonEmpty("XDG_CACHE_HOME"); xdg.has_value()) {
    return CacheDirResolution{.dir = std::filesystem::path(*xdg) / "svpp", .disabled = false};
  }
  if (auto home = GetEnvNonEmpty("HOME"); home.has_value()) {
    return CacheDirResolution{.dir = std::filesystem::path(*home) / ".cache" / "svpp",
                              .disabled = false};
  }
#endif
  std::error_code ec;
  const std::filesystem::path tmp = std::filesystem::temp_directory_path(ec);
  return CacheDirResolution{.dir = (ec ? std::filesystem::path(".") : tmp) / "svpp-cache",
                            .disabled = false};
}

std::vector<uint8_t> WrapFlatBufferEnvelope(std::span<const uint8_t> payload) {
  std::vector<uint8_t> out(kFlatBufferEnvelopeBytes + payload.size());
  std::memcpy(out.data(), kFlatBufferEnvelopeMagic.data(), kFlatBufferEnvelopeMagic.size());
  const uint64_t payload_len = static_cast<uint64_t>(payload.size());
  for (size_t i = 0; i < 8u; ++i) {
    out[8u + i] = static_cast<uint8_t>((payload_len >> (i * 8u)) & 0xFFu);
  }
  const Blake3Digest digest = Blake3Stream::HashBytes(payload);
  std::memcpy(out.data() + 16u, digest.bytes.data(), Blake3Digest::kByteLength);
  if (!payload.empty()) {
    std::memcpy(out.data() + kFlatBufferEnvelopeBytes, payload.data(), payload.size());
  }
  return out;
}

std::optional<std::span<const uint8_t>> UnwrapVerifiedFlatBufferEnvelope(
    std::span<const uint8_t> raw) noexcept {
  if (raw.data() == nullptr || raw.size() < kFlatBufferEnvelopeBytes) {
    return std::nullopt;
  }
  if (std::memcmp(raw.data(), kFlatBufferEnvelopeMagic.data(), kFlatBufferEnvelopeMagic.size()) !=
      0) {
    return std::nullopt;
  }
  uint64_t payload_len = 0u;
  for (size_t i = 0; i < 8u; ++i) {
    payload_len |= static_cast<uint64_t>(raw[8u + i]) << (i * 8u);
  }
  const uint64_t available = static_cast<uint64_t>(raw.size() - kFlatBufferEnvelopeBytes);
  if (payload_len != available) {
    return std::nullopt;
  }
  const std::span<const uint8_t> payload =
      raw.subspan(kFlatBufferEnvelopeBytes, static_cast<size_t>(payload_len));
  const Blake3Digest actual = Blake3Stream::HashBytes(payload);
  if (std::memcmp(actual.bytes.data(), raw.data() + 16u, Blake3Digest::kByteLength) != 0) {
    return std::nullopt;
  }
  return payload;
}

CasStore::CasStore(std::filesystem::path root_dir) : root_dir_(std::move(root_dir)) {}

std::filesystem::path CasStore::EntryPath(std::string_view ns, const Blake3Digest& key,
                                          std::string_view ext) const {
  const std::string hex = key.ToHex();
  const std::string shard = hex.substr(0, 2);
  return root_dir_ / std::filesystem::path(ns) / std::filesystem::path(shard) /
         std::filesystem::path(fmt::format("{}.{}", hex, ext));
}

Status CasStore::PutCompressedBlob(std::string_view ns, const Blake3Digest& key,
                                   std::span<const uint8_t> raw_bytes, int zstd_level) const {
  if (!IsSafePathToken(ns)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid CAS namespace '{}'", ns)));
  }
  const std::filesystem::path target = EntryPath(ns, key, "zst");
  std::error_code ec;
  if (std::filesystem::is_regular_file(target, ec) && !ec) {
    auto existing_map = MappedFile::OpenReadOnly(target);
    if (existing_map.has_value()) {
      auto existing_dec = ZstdDecompress(existing_map->RawBytes());
      if (existing_dec.has_value() && existing_dec->size() == raw_bytes.size() &&
          (raw_bytes.empty() ||
           std::memcmp(existing_dec->data(), raw_bytes.data(), raw_bytes.size()) == 0)) {
        return OkStatus();
      }
    }
  }
  SVPP_ASSIGN_OR_RETURN(const std::vector<uint8_t> compressed, ZstdCompress(raw_bytes, zstd_level));
  return WriteAtomicCasFile(target, compressed, /*treat_existing_race_as_ok=*/true);
}

Result<std::optional<std::vector<uint8_t>>> CasStore::GetCompressedBlob(
    std::string_view ns, const Blake3Digest& key, size_t max_output_bytes) const {
  if (!IsSafePathToken(ns)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid CAS namespace '{}'", ns)));
  }
  const std::filesystem::path path = EntryPath(ns, key, "zst");
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return std::optional<std::vector<uint8_t>>{std::nullopt};
  }

  auto mapped = MappedFile::OpenReadOnly(path);
  if (!mapped.has_value()) {
    // Treat concurrent eviction / unlink race as a clean cache miss.
    return std::optional<std::vector<uint8_t>>{std::nullopt};
  }

  auto decompressed = ZstdDecompress(mapped->RawBytes(), max_output_bytes);
  if (!decompressed.has_value()) {
    // Treat corrupt or truncated Zstd frames on disk as a clean cache miss.
    return std::optional<std::vector<uint8_t>>{std::nullopt};
  }
  return std::optional<std::vector<uint8_t>>{std::move(*decompressed)};
}

Status CasStore::PutEnvelopedCompressedBlob(std::string_view ns, const Blake3Digest& key,
                                            std::span<const uint8_t> raw_bytes,
                                            int zstd_level) const {
  if (!IsSafePathToken(ns)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid CAS namespace '{}'", ns)));
  }
  SVPP_ASSIGN_OR_RETURN(const std::vector<uint8_t> compressed, ZstdCompress(raw_bytes, zstd_level));
  return PutEnvelopedBytes(ns, key, "zst", compressed, /*allow_existing_race=*/true);
}

Result<std::optional<std::vector<uint8_t>>> CasStore::GetEnvelopedCompressedBlob(
    std::string_view ns, const Blake3Digest& key, size_t max_output_bytes) const {
  SVPP_ASSIGN_OR_RETURN(auto mapped, GetMappedEnvelopedBytes(ns, key, "zst"));
  if (!mapped.has_value()) {
    return std::optional<std::vector<uint8_t>>{std::nullopt};
  }
  auto decompressed = ZstdDecompress(mapped->PayloadSpan(), max_output_bytes);
  if (!decompressed.has_value()) {
    return std::optional<std::vector<uint8_t>>{std::nullopt};
  }
  return std::optional<std::vector<uint8_t>>{std::move(*decompressed)};
}

Status CasStore::PutEnvelopedBytes(std::string_view ns, const Blake3Digest& key,
                                   std::string_view ext, std::span<const uint8_t> payload,
                                   bool allow_existing_race) const {
  if (!IsSafePathToken(ns)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid CAS namespace '{}'", ns)));
  }
  if (!IsSafePathToken(ext)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid CAS extension '{}'", ext)));
  }
  if (payload.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "cannot store empty enveloped CAS payload"));
  }
  const std::filesystem::path target = EntryPath(ns, key, ext);
  const std::vector<uint8_t> envelope = WrapFlatBufferEnvelope(payload);

  // Short-circuit only if an existing file verifies intact AND carries the identical payload.
  // Corrupt files or updated DepManifests under the same base_key are healed/replaced atomically.
  std::error_code ec;
  if (std::filesystem::is_regular_file(target, ec) && !ec) {
    auto existing_map = MappedFile::OpenReadOnly(target);
    if (existing_map.has_value()) {
      const auto existing_payload = UnwrapVerifiedFlatBufferEnvelope(existing_map->RawBytes());
      if (existing_payload.has_value() && existing_payload->size() == payload.size() &&
          std::memcmp(existing_map->RawData() + 16u, envelope.data() + 16u,
                      Blake3Digest::kByteLength) == 0) {
        return OkStatus();
      }
    }
  }
  return WriteAtomicCasFile(target, envelope, allow_existing_race);
}

Result<std::optional<MappedFile>> CasStore::GetMappedEnvelopedBytes(std::string_view ns,
                                                                    const Blake3Digest& key,
                                                                    std::string_view ext) const {
  if (!IsSafePathToken(ns)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid CAS namespace '{}'", ns)));
  }
  if (!IsSafePathToken(ext)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid CAS extension '{}'", ext)));
  }
  const std::filesystem::path path = EntryPath(ns, key, ext);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return std::optional<MappedFile>{std::nullopt};
  }
  auto mapped = MappedFile::OpenReadOnly(path);
  if (!mapped.has_value()) {
    return std::optional<MappedFile>{std::nullopt};
  }
  if (!UnwrapVerifiedFlatBufferEnvelope(mapped->RawBytes()).has_value()) {
    return std::optional<MappedFile>{std::nullopt};
  }
  mapped->SetViewOffset(kFlatBufferEnvelopeBytes);
  return std::optional<MappedFile>{std::move(*mapped)};
}

Status CasStore::PutVerifiedFlatBufferImpl(std::string_view ns, const Blake3Digest& key,
                                           std::span<const uint8_t> fb_bytes,
                                           bool allow_existing_race) const {
  if (fb_bytes.size() < sizeof(flatbuffers::uoffset_t)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "cannot store empty or truncated FlatBuffer"));
  }
  return PutEnvelopedBytes(ns, key, "fbs", fb_bytes, allow_existing_race);
}

Status CasStore::PutVerifiedFlatBuffer(std::string_view ns, const Blake3Digest& key,
                                       std::span<const uint8_t> fb_bytes) const {
  return PutVerifiedFlatBufferImpl(ns, key, fb_bytes, /*allow_existing_race=*/true);
}

Result<std::optional<MappedFile>> CasStore::GetMappedFlatBuffer(std::string_view ns,
                                                                const Blake3Digest& key) const {
  return GetMappedEnvelopedBytes(ns, key, "fbs");
}

Status CasStore::PutDepManifest(const Blake3Digest& base_key,
                                std::span<const uint8_t> manifest_bytes) const {
  if (VerifyFlatBufferRoot<DepManifest>(manifest_bytes) == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, "refusing to store invalid or unverified DepManifest buffer"));
  }
  // DepManifest slots are mutable per base_key, so never mask a failed rename as a benign race.
  return PutVerifiedFlatBufferImpl("dep", base_key, manifest_bytes, /*allow_existing_race=*/false);
}

Result<std::optional<MappedDepManifest>> CasStore::LoadDepManifest(
    const Blake3Digest& base_key) const {
  SVPP_ASSIGN_OR_RETURN(auto mapped, GetMappedFlatBuffer("dep", base_key));
  if (!mapped.has_value()) {
    return std::optional<MappedDepManifest>{std::nullopt};
  }
  const auto* root = VerifyFlatBufferRoot<DepManifest>(mapped->PayloadSpan());
  if (root == nullptr) {
    return std::optional<MappedDepManifest>{std::nullopt};
  }
  return std::optional<MappedDepManifest>{
      MappedDepManifest{.mapping = std::move(*mapped), .root = root}};
}

}  // namespace svpp::cache
