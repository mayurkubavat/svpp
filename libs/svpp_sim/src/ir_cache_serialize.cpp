// =============================================================================
// svpp_sim/src/ir_cache_serialize.cpp — File-Based SimDesign IR Cache + SHA-256
// =============================================================================

/// @file ir_cache_serialize.cpp
/// @brief SHA-256 keyed on-disk `.ircache` persistence built atop `svpp::ir` codec.

#include <fmt/format.h>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/ir/codec.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

constexpr std::array<uint8_t, 8> kIrCacheMagic = {'S', 'V', 'I', 'R', 0x02, 0x00, 0x00, 0x00};

void PushU32Le(std::vector<uint8_t>& buf, uint32_t v) {
  for (uint32_t i = 0; i < 4u; ++i) {
    buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
  }
}

void PushU64Le(std::vector<uint8_t>& buf, uint64_t v) {
  for (uint32_t i = 0; i < 8u; ++i) {
    buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
  }
}

void PushStrLe(std::vector<uint8_t>& buf, std::string_view s) {
  PushU32Le(buf, static_cast<uint32_t>(s.size()));
  buf.insert(buf.end(), s.begin(), s.end());
}

struct HeaderReader {
  std::span<const uint8_t> data;
  size_t pos = 0u;
  bool ok = true;

  bool Need(size_t n) noexcept {
    if (!ok || n > data.size() - pos) {
      ok = false;
      return false;
    }
    return true;
  }

  uint32_t U32() noexcept {
    if (!Need(4u)) {
      return 0u;
    }
    uint32_t v = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
      v |= static_cast<uint32_t>(data[pos++]) << (i * 8u);
    }
    return v;
  }

  uint64_t U64() noexcept {
    if (!Need(8u)) {
      return 0u;
    }
    uint64_t v = 0u;
    for (uint32_t i = 0; i < 8u; ++i) {
      v |= static_cast<uint64_t>(data[pos++]) << (i * 8u);
    }
    return v;
  }

  std::string Str() {
    const uint32_t n = U32();
    if (!Need(n)) {
      return {};
    }
    std::string s(reinterpret_cast<const char*>(data.data() + pos), n);
    pos += n;
    return s;
  }
};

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

std::array<uint8_t, 32> ComputeCacheDigest(uint32_t schema, uint64_t layout_fp,
                                           std::string_view src_fp,
                                           std::span<const uint8_t> payload) noexcept {
  std::vector<uint8_t> prefix;
  prefix.reserve(16u + src_fp.size());
  PushU32Le(prefix, schema);
  PushU64Le(prefix, layout_fp);
  PushStrLe(prefix, src_fp);
  Sha256State st;
  st.Init();
  st.Update(prefix);
  st.Update(payload);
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

Status WriteIrCacheFileAtomic(const std::filesystem::path& path, std::span<const uint8_t> header,
                              std::span<const uint8_t> payload) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to create IR cache parent directory '{}': {}",
                                      path.parent_path().string(), ec.message())));
    }
  }
  static std::atomic<uint64_t> tmp_seq{0u};
  const uint64_t seq = tmp_seq.fetch_add(1u, std::memory_order_relaxed);
#ifdef _WIN32
  const auto pid = static_cast<uint64_t>(::_getpid());
#else
  const auto pid = static_cast<uint64_t>(::getpid());
#endif
  std::filesystem::path tmp_path = path;
  tmp_path += fmt::format(".tmp.{}.{}", pid, seq);
  auto io_err = [](std::string_view verb, const std::filesystem::path& p, int err) {
    return Error::Make(ErrorCode::kIo,
                       err != 0 ? fmt::format("{} '{}': {}", verb, p.string(), std::strerror(err))
                                : fmt::format("{} '{}'", verb, p.string()));
  };
  {
    errno = 0;
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return std::unexpected(io_err("failed to open IR cache", tmp_path, errno));
    }
    auto write_span = [&](std::span<const uint8_t> sp) {
      if (!sp.empty()) {
        ofs.write(reinterpret_cast<const char*>(sp.data()), static_cast<std::streamsize>(sp.size()));
      }
    };
    write_span(header);
    write_span(payload);
    ofs.flush();
    const bool write_ok = ofs.good();
    const int write_err = errno;
    ofs.close();
    if (!write_ok || ofs.fail()) {
      std::filesystem::remove(tmp_path, ec);
      return std::unexpected(io_err("failed writing IR cache", path, write_err));
    }
  }
  ec.clear();
  std::filesystem::rename(tmp_path, path, ec);
#ifdef _WIN32
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(path, rm_ec);
    ec.clear();
    std::filesystem::rename(tmp_path, path, ec);
  }
#endif
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("failed atomically installing IR cache '{}': {}", path.string(), ec.message())));
  }
  return OkStatus();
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
  SVPP_ASSIGN_OR_RETURN(const std::vector<uint8_t> payload, ir::SerializeDesignPayload(design));
  const std::string src_fp =
      source_fingerprint.empty() ? ComputeSha256Hex(payload) : std::string(source_fingerprint);
  const auto digest =
      ComputeCacheDigest(kIrCacheSchemaVersion, kIrCacheLayoutFingerprint, src_fp, payload);
  const std::string digest_hex = BytesToHex(digest);

  std::vector<uint8_t> hdr_buf;
  hdr_buf.reserve(8u + 4u + 8u + 32u + 4u + src_fp.size());
  hdr_buf.insert(hdr_buf.end(), kIrCacheMagic.begin(), kIrCacheMagic.end());
  PushU32Le(hdr_buf, kIrCacheSchemaVersion);
  PushU64Le(hdr_buf, payload.size());
  hdr_buf.insert(hdr_buf.end(), digest.begin(), digest.end());
  PushStrLe(hdr_buf, src_fp);

  SVPP_RETURN_IF_ERROR(WriteIrCacheFileAtomic(path, hdr_buf, payload));
  return IrCacheMetadata{
      .schema_version = kIrCacheSchemaVersion,
      .layout_fingerprint = kIrCacheLayoutFingerprint,
      .payload_bytes = payload.size(),
      .content_sha256 = digest_hex,
      .source_fingerprint = src_fp,
  };
}

Result<ir::SimDesign> LoadSimDesignCache(const std::filesystem::path& path,
                                         std::string_view expected_source_fingerprint,
                                         IrCacheMetadata* out_meta) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("IR cache '{}' not found", path.string())));
  }
  ifs.seekg(0, std::ios::end);
  const std::streampos end_pos = ifs.tellg();
  std::vector<uint8_t> raw;
  if (end_pos > 0) {
    ifs.seekg(0, std::ios::beg);
    raw.resize(static_cast<size_t>(end_pos));
    ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    raw.resize(static_cast<size_t>(ifs.gcount()));
  }
  if (raw.size() < 8u + 4u + 8u + 32u + 4u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache file is truncated"));
  }
  if (!std::equal(kIrCacheMagic.begin(), kIrCacheMagic.end(), raw.begin())) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache magic header mismatch"));
  }
  HeaderReader hdr{.data = raw, .pos = 8u, .ok = true};
  const uint32_t schema = hdr.U32();
  if (schema != kIrCacheSchemaVersion) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("IR cache schema mismatch: {}", schema)));
  }
  const uint64_t payload_len = hdr.U64();
  std::array<uint8_t, 32> stored_digest{};
  if (!hdr.Need(32u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated IR cache digest"));
  }
  std::memcpy(stored_digest.data(), raw.data() + hdr.pos, 32u);
  hdr.pos += 32u;
  const std::string src_fp = hdr.Str();
  if (!hdr.ok || raw.size() - hdr.pos != payload_len) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache payload length mismatch"));
  }
  if (!expected_source_fingerprint.empty() && src_fp != expected_source_fingerprint) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache source fingerprint mismatch"));
  }
  const std::span<const uint8_t> payload_span(raw.data() + hdr.pos,
                                              static_cast<size_t>(payload_len));
  if (ComputeCacheDigest(schema, kIrCacheLayoutFingerprint, src_fp, payload_span) !=
      stored_digest) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo,
                    "IR cache SHA-256 integrity or structural layout fingerprint mismatch"));
  }
  SVPP_ASSIGN_OR_RETURN(ir::SimDesign design, ir::DeserializeDesignPayload(payload_span));
  if (out_meta != nullptr) {
    *out_meta = IrCacheMetadata{
        .schema_version = schema,
        .layout_fingerprint = kIrCacheLayoutFingerprint,
        .payload_bytes = payload_len,
        .content_sha256 = BytesToHex(stored_digest),
        .source_fingerprint = src_fp,
    };
  }
  return design;
}

}  // namespace svpp::sim
