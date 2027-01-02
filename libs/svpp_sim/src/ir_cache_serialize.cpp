// =============================================================================
// svpp_sim/src/ir_cache_serialize.cpp — SimDesign IR Pack Facade + SHA-256
// =============================================================================

/// @file ir_cache_serialize.cpp
/// @brief Zero-copy `mmap` `SVPK` IR pack cache facade built atop `svpp::ir`,
///        plus standalone FIPS 180-4 SHA-256 digest helpers.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "svpp/ir/codec.hpp"
#include "svpp/ir/mapped_view.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

class Sha256State {
 public:
  void Init() noexcept {
    h_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
          0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    total_bytes_ = 0u;
    buf_len_ = 0u;
  }

  void Update(std::span<const uint8_t> data) noexcept {
    if (data.empty()) {
      return;
    }
    total_bytes_ += static_cast<uint64_t>(data.size());
    size_t off = 0u;
    if (buf_len_ > 0u) {
      const size_t take = std::min(64u - buf_len_, data.size());
      std::memcpy(buf_.data() + buf_len_, data.data(), take);
      buf_len_ += take;
      off += take;
      if (buf_len_ == 64u) {
        Compress(buf_.data());
        buf_len_ = 0u;
      }
    }
    while (data.size() - off >= 64u) {
      Compress(data.data() + off);
      off += 64u;
    }
    if (const size_t rem = data.size() - off; rem > 0u) {
      std::memcpy(buf_.data(), data.data() + off, rem);
      buf_len_ = rem;
    }
  }

  std::array<uint8_t, 32> Finish() noexcept {
    const uint64_t bit_len = total_bytes_ * 8ULL;
    buf_[buf_len_++] = 0x80u;
    if (buf_len_ > 56u) {
      std::memset(buf_.data() + buf_len_, 0, 64u - buf_len_);
      Compress(buf_.data());
      buf_len_ = 0u;
    }
    std::memset(buf_.data() + buf_len_, 0, 56u - buf_len_);
    for (int i = 0; i < 8; ++i) {
      buf_[56u + static_cast<size_t>(i)] =
          static_cast<uint8_t>((bit_len >> (static_cast<unsigned>(7 - i) * 8u)) & 0xFFu);
    }
    Compress(buf_.data());
    std::array<uint8_t, 32> digest{};
    for (size_t i = 0; i < 8u; ++i) {
      digest[i * 4u] = static_cast<uint8_t>((h_[i] >> 24u) & 0xFFu);
      digest[i * 4u + 1u] = static_cast<uint8_t>((h_[i] >> 16u) & 0xFFu);
      digest[i * 4u + 2u] = static_cast<uint8_t>((h_[i] >> 8u) & 0xFFu);
      digest[i * 4u + 3u] = static_cast<uint8_t>(h_[i] & 0xFFu);
    }
    return digest;
  }

 private:
  void Compress(const uint8_t* blk) noexcept {
    static constexpr std::array<uint32_t, 64> kK = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
        0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
        0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
        0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
        0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
        0xc67178f2u,
    };
    auto rotr = [](uint32_t x, uint32_t n) noexcept -> uint32_t {
      return (x >> n) | (x << (32u - n));
    };
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16u; ++i) {
      w[i] = (static_cast<uint32_t>(blk[i * 4u]) << 24u) |
             (static_cast<uint32_t>(blk[i * 4u + 1u]) << 16u) |
             (static_cast<uint32_t>(blk[i * 4u + 2u]) << 8u) |
             static_cast<uint32_t>(blk[i * 4u + 3u]);
    }
    for (size_t i = 16u; i < 64u; ++i) {
      const uint32_t s0 = rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
      const uint32_t s1 = rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
      w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6],
             hv = h_[7];
    for (size_t i = 0; i < 64u; ++i) {
      const uint32_t s1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = hv + s1 + ch + kK[i] + w[i];
      const uint32_t s0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = s0 + maj;
      hv = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
    h_[5] += f;
    h_[6] += g;
    h_[7] += hv;
  }

  std::array<uint32_t, 8> h_{};
  std::array<uint8_t, 64> buf_{};
  uint64_t total_bytes_ = 0u;
  size_t buf_len_ = 0u;
};

std::array<uint8_t, 32> Sha256Raw(std::span<const uint8_t> data) noexcept {
  Sha256State st;
  st.Init();
  st.Update(data);
  return st.Finish();
}

std::string BytesToHex(std::span<const uint8_t> bytes) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2u);
  for (uint8_t b : bytes) {
    out.push_back(kHex[(static_cast<unsigned>(b) >> 4u) & 0xFu]);
    out.push_back(kHex[static_cast<unsigned>(b) & 0xFu]);
  }
  return out;
}

}  // namespace

std::string ComputeSha256Hex(std::span<const uint8_t> data) {
  return BytesToHex(Sha256Raw(data));
}

std::string ComputeSha256Hex(std::string_view text) {
  return ComputeSha256Hex(
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

Result<IrCacheMetadata> SaveSimDesignCache(const ir::SimDesign& design,
                                           const std::filesystem::path& path,
                                           std::string_view source_fingerprint) {
  std::string blake3_hex;
  uint64_t payload_bytes = 0u;
  SVPP_RETURN_IF_ERROR(
      ir::SaveSimDesignPack(design, path, source_fingerprint, &blake3_hex, &payload_bytes));
  return IrCacheMetadata{
      .schema_version = kIrCacheSchemaVersion,
      .layout_fingerprint = kIrCacheLayoutFingerprint,
      .payload_bytes = payload_bytes,
      .content_sha256 = std::move(blake3_hex),
      .source_fingerprint = std::string(source_fingerprint),
  };
}

Result<ir::SimDesign> LoadSimDesignCache(const std::filesystem::path& path,
                                         std::string_view expected_source_fingerprint,
                                         IrCacheMetadata* out_meta) {
  ir::SimDesign design;
  {
    SVPP_ASSIGN_OR_RETURN(const auto view,
                          ir::MappedSimDesignView::Open(path, expected_source_fingerprint));
    SVPP_ASSIGN_OR_RETURN(design, view.Hydrate());
    if (out_meta != nullptr) {
      const ir::IrPackMetadata meta = view.Metadata();
      *out_meta = IrCacheMetadata{
          .schema_version = meta.schema_version,
          .layout_fingerprint = meta.layout_fingerprint,
          .payload_bytes = meta.payload_bytes,
          .content_sha256 = meta.content_blake3,
          .source_fingerprint = meta.source_fingerprint,
      };
    }
  }
  return design;
}

}  // namespace svpp::sim
