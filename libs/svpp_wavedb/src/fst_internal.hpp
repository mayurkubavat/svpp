// =============================================================================
// libs/svpp_wavedb/src/fst_internal.hpp — Private FST Binary Codec Utilities
// =============================================================================
//
// @file fst_internal.hpp
// @brief Standard FST block/hierarchy/variable tags, big-endian and LEB128
//        varint codecs, and zlib/gzip compression wrappers for `fst_writer.cpp`
//        and `fst_reader.cpp`.
//
// Invariants:
//   - `ReadUleb128()` and `ReadSleb128()` reject 64-bit varint overflow on the
//     10th byte (`shift == 63`) rather than silently truncating high bits.
//   - `kMaxFstFileBytes` and `kMaxFstUncompressedBytes` bound allocations on
//     untrusted/corrupted inputs.
// =============================================================================

#pragma once

#include <zlib.h>

#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <span>
#include <string>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"

namespace svpp::wavedb::fst_detail {

// Standard FST block type tags.
inline constexpr uint8_t kFstBlHdr = 0;
inline constexpr uint8_t kFstBlVcdata = 1;
inline constexpr uint8_t kFstBlBlackout = 2;
inline constexpr uint8_t kFstBlGeom = 3;
inline constexpr uint8_t kFstBlHier = 4;
inline constexpr uint8_t kFstBlVcdataDynAlias = 5;
inline constexpr uint8_t kFstBlHierLz4 = 6;
inline constexpr uint8_t kFstBlHierLz4Duo = 7;
inline constexpr uint8_t kFstBlVcdataDynAlias2 = 8;
inline constexpr uint8_t kFstBlZwrapper = 254;
inline constexpr uint8_t kFstBlSkip = 255;

// Standard FST hierarchy stream tags.
inline constexpr uint8_t kFstStVcdModule = 0;
inline constexpr uint8_t kFstHtAttrBegin = 252;
inline constexpr uint8_t kFstHtAttrEnd = 253;
inline constexpr uint8_t kFstStVcdScope = 254;
inline constexpr uint8_t kFstStVcdUpscope = 255;

// Standard FST variable type tags.
inline constexpr uint8_t kFstVtVcdReal = 3;
inline constexpr uint8_t kFstVtVcdReg = 5;
inline constexpr uint8_t kFstVtVcdRealtime = 6;
inline constexpr uint8_t kFstVtVcdWire = 16;

inline constexpr uint64_t kFstHdrSectionLen = 329;
inline constexpr double kFstRealEndiannessMagic = std::numbers::e;

// Safety ceilings against corrupted / maliciously crafted FST inputs.
inline constexpr uint64_t kMaxFstFileBytes = 512ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kMaxFstUncompressedBytes = 256ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kMaxFstHandles = 4ULL * 1024ULL * 1024ULL;
inline constexpr uint32_t kMaxFstSignalWidth = 65536u;
inline constexpr size_t kMaxFstScopeDepth = 256u;

inline void AppendBe64(std::vector<uint8_t>& out, uint64_t v) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<uint8_t>((v >> static_cast<unsigned>(shift)) & 0xFFu));
  }
}

inline void AppendBeI64(std::vector<uint8_t>& out, int64_t v) {
  AppendBe64(out, static_cast<uint64_t>(v));
}

inline uint64_t ReadBe64(const uint8_t* p) noexcept {
  uint64_t v = 0;
  for (size_t i = 0; i < 8; ++i) {
    v = (v << 8u) | static_cast<uint64_t>(p[i]);
  }
  return v;
}

inline void AppendUleb128(std::vector<uint8_t>& out, uint64_t v) {
  do {
    auto b = static_cast<uint8_t>(v & 0x7Fu);
    v >>= 7u;
    if (v != 0u) {
      b = static_cast<uint8_t>(b | 0x80u);
    }
    out.push_back(b);
  } while (v != 0u);
}

inline void AppendSleb128(std::vector<uint8_t>& out, int64_t v) {
  const bool neg = (v < 0);
  auto uv = static_cast<uint64_t>(v);
  bool more = true;
  while (more) {
    auto b = static_cast<uint8_t>(uv & 0x7Fu);
    uv >>= 7u;
    if (neg) {
      uv |= (~0ULL << 57u);
    }
    if ((uv == 0u && (b & 0x40u) == 0u) || (uv == ~0ULL && (b & 0x40u) != 0u)) {
      more = false;
    } else {
      b = static_cast<uint8_t>(b | 0x80u);
    }
    out.push_back(b);
  }
}

inline bool ReadUleb128(std::span<const uint8_t> buf, size_t& pos, uint64_t& out) noexcept {
  out = 0;
  uint32_t shift = 0;
  while (pos < buf.size() && shift < 64u) {
    const uint8_t b = buf[pos++];
    if (shift == 63u && b > 1u) {
      // 10th byte must not set continuation bit or payload bits above bit 63.
      return false;
    }
    out |= static_cast<uint64_t>(b & 0x7Fu) << shift;
    if ((b & 0x80u) == 0u) {
      return true;
    }
    shift += 7u;
  }
  return false;
}

inline bool ReadSleb128(std::span<const uint8_t> buf, size_t& pos, int64_t& out) noexcept {
  uint64_t acc = 0;
  uint32_t shift = 0;
  while (pos < buf.size() && shift < 64u) {
    const uint8_t b = buf[pos++];
    if (shift == 63u) {
      // 10th byte must terminate and carry only valid sign-extension of bit 63 (`0x00` or `0x7F`).
      if (b != 0x00u && b != 0x7Fu) {
        return false;
      }
      acc |= static_cast<uint64_t>(b & 1u) << 63u;
      out = static_cast<int64_t>(acc);
      return true;
    }
    acc |= static_cast<uint64_t>(b & 0x7Fu) << shift;
    shift += 7u;
    if ((b & 0x80u) == 0u) {
      if (shift < 64u && (b & 0x40u) != 0u) {
        acc |= (~0ULL << shift);
      }
      out = static_cast<int64_t>(acc);
      return true;
    }
  }
  return false;
}

inline Result<std::vector<uint8_t>> ZlibCompress(std::span<const uint8_t> src,
                                                 int level = Z_DEFAULT_COMPRESSION) {
  if (src.empty()) {
    return std::vector<uint8_t>{};
  }
  const auto src_len = static_cast<uLong>(src.size());
  uLongf dst_len = compressBound(src_len);
  std::vector<uint8_t> dst(static_cast<size_t>(dst_len));
  const int rc = compress2(dst.data(), &dst_len, src.data(), src_len, level);
  if (rc != Z_OK) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "zlib compress2 failed"));
  }
  dst.resize(static_cast<size_t>(dst_len));
  return dst;
}

inline Result<std::vector<uint8_t>> GzipCompress(std::span<const uint8_t> src,
                                                 int level = Z_DEFAULT_COMPRESSION) {
  z_stream zs{};
  if (deflateInit2(&zs, level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "zlib gzip deflateInit2 failed"));
  }
  const uLong bound = deflateBound(&zs, static_cast<uLong>(src.size())) + 64u;
  std::vector<uint8_t> dst(static_cast<size_t>(bound));
  zs.next_in = const_cast<Bytef*>(src.data());
  zs.avail_in = static_cast<uInt>(src.size());
  zs.next_out = dst.data();
  zs.avail_out = static_cast<uInt>(dst.size());
  const int rc = deflate(&zs, Z_FINISH);
  const auto written = static_cast<size_t>(zs.total_out);
  deflateEnd(&zs);
  if (rc != Z_STREAM_END) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "zlib gzip deflate failed"));
  }
  dst.resize(written);
  return dst;
}

inline Result<std::vector<uint8_t>> ZlibOrGzipDecompress(std::span<const uint8_t> src,
                                                         uint64_t expected_uncompressed) {
  if (expected_uncompressed > kMaxFstUncompressedBytes) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "FST section exceeds maximum allowed uncompressed size"));
  }
  if (expected_uncompressed == 0u) {
    return std::vector<uint8_t>{};
  }
  if (src.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "FST compressed stream is empty"));
  }
  std::vector<uint8_t> dst(static_cast<size_t>(expected_uncompressed));
  z_stream zs{};
  // windowBits = 15 + 32 enables automatic zlib/gzip header detection.
  if (inflateInit2(&zs, 15 + 32) != Z_OK) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "zlib inflateInit2 failed"));
  }
  zs.next_in = const_cast<Bytef*>(src.data());
  zs.avail_in = static_cast<uInt>(src.size());
  zs.next_out = dst.data();
  zs.avail_out = static_cast<uInt>(dst.size());
  const int rc = inflate(&zs, Z_FINISH);
  const auto produced = static_cast<uint64_t>(zs.total_out);
  inflateEnd(&zs);
  if (rc != Z_STREAM_END && (rc != Z_OK || produced != expected_uncompressed)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "FST zlib/gzip decompression failed (corrupted stream)"));
  }
  if (produced != expected_uncompressed) {
    dst.resize(static_cast<size_t>(produced));
  }
  return dst;
}

}  // namespace svpp::wavedb::fst_detail
