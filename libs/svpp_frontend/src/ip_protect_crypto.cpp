// =============================================================================
// libs/svpp_frontend/src/ip_protect_crypto.cpp — Compact FIPS-197 AES-128-CBC + Base64
// =============================================================================

#include "ip_protect_crypto.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace svpp::frontend::detail {

namespace {

constexpr std::array<uint8_t, 256> kAesSbox = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

constexpr std::array<uint8_t, 256> kAesInvSbox = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

constexpr std::array<uint8_t, 11> kAesRcon = {
    0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
};

uint8_t GfMul(uint8_t a, uint8_t b) noexcept {
  uint8_t p = 0;
  for (int i = 0; i < 8; ++i) {
    if ((b & 1u) != 0u) {
      p ^= a;
    }
    const bool hi = (a & 0x80u) != 0u;
    a = static_cast<uint8_t>(a << 1u);
    if (hi) {
      a ^= 0x1bu;
    }
    b = static_cast<uint8_t>(b >> 1u);
  }
  return p;
}

std::array<uint8_t, 176> Aes128ExpandKey(const std::array<uint8_t, 16>& key) noexcept {
  std::array<uint8_t, 176> rk{};
  std::ranges::copy(key, rk.begin());
  for (size_t i = 16; i < 176; i += 4) {
    std::array<uint8_t, 4> t = {rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1]};
    if (i % 16 == 0) {
      const uint8_t tmp = t[0];
      t[0] = kAesSbox[t[1]] ^ kAesRcon[i / 16];
      t[1] = kAesSbox[t[2]];
      t[2] = kAesSbox[t[3]];
      t[3] = kAesSbox[tmp];
    }
    for (size_t j = 0; j < 4; ++j) {
      rk[i + j] = rk[i - 16 + j] ^ t[j];
    }
  }
  return rk;
}

void AddRoundKey(std::array<uint8_t, 16>& st, const std::array<uint8_t, 176>& rk,
                 size_t round) noexcept {
  const size_t off = round * 16u;
  for (size_t i = 0; i < 16u; ++i) {
    st[i] ^= rk[off + i];
  }
}

void Aes128EncryptBlock(std::array<uint8_t, 16>& st, const std::array<uint8_t, 176>& rk) noexcept {
  AddRoundKey(st, rk, 0);
  for (size_t r = 1; r <= 10; ++r) {
    for (uint8_t& b : st) {
      b = kAesSbox[b];
    }
    uint8_t t = st[1];
    st[1] = st[5];
    st[5] = st[9];
    st[9] = st[13];
    st[13] = t;
    std::swap(st[2], st[10]);
    std::swap(st[6], st[14]);
    t = st[15];
    st[15] = st[11];
    st[11] = st[7];
    st[7] = st[3];
    st[3] = t;
    if (r < 10) {
      for (size_t c = 0; c < 4; ++c) {
        const size_t k = c * 4u;
        const uint8_t s0 = st[k];
        const uint8_t s1 = st[k + 1];
        const uint8_t s2 = st[k + 2];
        const uint8_t s3 = st[k + 3];
        const auto x4 = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) noexcept -> uint8_t {
          return static_cast<uint8_t>(static_cast<unsigned>(a) ^ static_cast<unsigned>(b) ^
                                      static_cast<unsigned>(c) ^ static_cast<unsigned>(d));
        };
        st[k] = x4(GfMul(2, s0), GfMul(3, s1), s2, s3);
        st[k + 1] = x4(s0, GfMul(2, s1), GfMul(3, s2), s3);
        st[k + 2] = x4(s0, s1, GfMul(2, s2), GfMul(3, s3));
        st[k + 3] = x4(GfMul(3, s0), s1, s2, GfMul(2, s3));
      }
    }
    AddRoundKey(st, rk, r);
  }
}

void Aes128DecryptBlock(std::array<uint8_t, 16>& st, const std::array<uint8_t, 176>& rk) noexcept {
  AddRoundKey(st, rk, 10);
  for (size_t r = 9;; --r) {
    uint8_t t = st[13];
    st[13] = st[9];
    st[9] = st[5];
    st[5] = st[1];
    st[1] = t;
    std::swap(st[2], st[10]);
    std::swap(st[6], st[14]);
    t = st[3];
    st[3] = st[7];
    st[7] = st[11];
    st[11] = st[15];
    st[15] = t;
    for (uint8_t& b : st) {
      b = kAesInvSbox[b];
    }
    AddRoundKey(st, rk, r);
    if (r == 0) {
      break;
    }
    for (size_t c = 0; c < 4; ++c) {
      const size_t k = c * 4u;
      const uint8_t s0 = st[k];
      const uint8_t s1 = st[k + 1];
      const uint8_t s2 = st[k + 2];
      const uint8_t s3 = st[k + 3];
      const auto x4 = [](uint8_t a, uint8_t b, uint8_t c, uint8_t d) noexcept -> uint8_t {
        return static_cast<uint8_t>(static_cast<unsigned>(a) ^ static_cast<unsigned>(b) ^
                                    static_cast<unsigned>(c) ^ static_cast<unsigned>(d));
      };
      st[k] = x4(GfMul(14, s0), GfMul(11, s1), GfMul(13, s2), GfMul(9, s3));
      st[k + 1] = x4(GfMul(9, s0), GfMul(14, s1), GfMul(11, s2), GfMul(13, s3));
      st[k + 2] = x4(GfMul(13, s0), GfMul(9, s1), GfMul(14, s2), GfMul(11, s3));
      st[k + 3] = x4(GfMul(11, s0), GfMul(13, s1), GfMul(9, s2), GfMul(14, s3));
    }
  }
}

}  // namespace

std::array<uint8_t, 16> DeriveAes128Key(const std::vector<uint8_t>& raw) noexcept {
  std::array<uint8_t, 16> key{};
  if (raw.size() == 16u) {
    std::ranges::copy(raw, key.begin());
    return key;
  }
  uint64_t h0 = 0xCBF29CE484222325ULL;
  uint64_t h1 = 0x9E3779B97F4A7C15ULL;
  for (uint8_t b : raw) {
    h0 = (h0 ^ b) * 0x100000001B3ULL;
    h1 = (h1 ^ static_cast<uint64_t>(b + 17u)) * 0x9E3779B185EBCA87ULL;
  }
  for (size_t i = 0; i < 8u; ++i) {
    key[i] = static_cast<uint8_t>((h0 >> (i * 8u)) & 0xFFu);
    key[8u + i] = static_cast<uint8_t>((h1 >> (i * 8u)) & 0xFFu);
  }
  return key;
}

std::vector<uint8_t> Aes128CbcEncrypt(std::string_view plain, const std::vector<uint8_t>& key_raw,
                                      const std::array<uint8_t, 16>& iv) {
  const auto rk = Aes128ExpandKey(DeriveAes128Key(key_raw));
  const size_t pad = 16u - (plain.size() % 16u);
  std::vector<uint8_t> buf(plain.size() + pad);
  std::memcpy(buf.data(), plain.data(), plain.size());
  std::fill(buf.begin() + static_cast<ptrdiff_t>(plain.size()), buf.end(),
            static_cast<uint8_t>(pad));

  std::vector<uint8_t> out;
  out.reserve(16u + buf.size());
  out.insert(out.end(), iv.begin(), iv.end());
  std::array<uint8_t, 16> prev = iv;
  for (size_t off = 0; off < buf.size(); off += 16u) {
    std::array<uint8_t, 16> blk{};
    for (size_t i = 0; i < 16u; ++i) {
      blk[i] = buf[off + i] ^ prev[i];
    }
    Aes128EncryptBlock(blk, rk);
    out.insert(out.end(), blk.begin(), blk.end());
    prev = blk;
  }
  return out;
}

Result<std::string> Aes128CbcDecrypt(const std::vector<uint8_t>& cipher,
                                     const std::vector<uint8_t>& key_raw) {
  if (cipher.size() < 32u || (cipher.size() % 16u) != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "invalid IEEE 1735 AES-128-CBC block"));
  }
  const auto rk = Aes128ExpandKey(DeriveAes128Key(key_raw));
  std::array<uint8_t, 16> prev{};
  std::copy(cipher.begin(), cipher.begin() + 16, prev.begin());
  std::vector<uint8_t> plain;
  plain.reserve(cipher.size() - 16u);
  for (size_t off = 16u; off < cipher.size(); off += 16u) {
    std::array<uint8_t, 16> blk{};
    std::copy(cipher.begin() + static_cast<ptrdiff_t>(off),
              cipher.begin() + static_cast<ptrdiff_t>(off + 16u), blk.begin());
    std::array<uint8_t, 16> saved = blk;
    Aes128DecryptBlock(blk, rk);
    for (size_t i = 0; i < 16u; ++i) {
      plain.push_back(blk[i] ^ prev[i]);
    }
    prev = saved;
  }
  const uint8_t pad = plain.back();
  if (pad == 0u || pad > 16u || pad > plain.size()) {
    return std::unexpected(Error::Make(ErrorCode::kCompile,
                                       "IEEE 1735 decryption failed (wrong key or corrupt data)"));
  }
  for (size_t i = plain.size() - pad; i < plain.size(); ++i) {
    if (plain[i] != pad) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "IEEE 1735 decryption failed (invalid PKCS#7 padding)"));
    }
  }
  plain.resize(plain.size() - pad);
  return std::string(reinterpret_cast<const char*>(plain.data()), plain.size());
}

std::string Base64Encode(const std::vector<uint8_t>& bytes, size_t line_len) {
  static constexpr std::string_view kAlphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2u) / 3u) * 4u + (bytes.size() / 48u) + 4u);
  size_t col = 0;
  auto push_ch = [&](char c) {
    out.push_back(c);
    if (line_len > 0u && ++col >= line_len) {
      out.push_back('\n');
      col = 0;
    }
  };
  for (size_t i = 0; i < bytes.size(); i += 3u) {
    const uint32_t b0 = bytes[i];
    const uint32_t b1 = (i + 1u < bytes.size()) ? bytes[i + 1u] : 0u;
    const uint32_t b2 = (i + 2u < bytes.size()) ? bytes[i + 2u] : 0u;
    const uint32_t triple = (b0 << 16u) | (b1 << 8u) | b2;
    push_ch(kAlphabet[(triple >> 18u) & 0x3Fu]);
    push_ch(kAlphabet[(triple >> 12u) & 0x3Fu]);
    push_ch((i + 1u < bytes.size()) ? kAlphabet[(triple >> 6u) & 0x3Fu] : '=');
    push_ch((i + 2u < bytes.size()) ? kAlphabet[triple & 0x3Fu] : '=');
  }
  if (!out.empty() && out.back() != '\n') {
    out.push_back('\n');
  }
  return out;
}

Result<std::vector<uint8_t>> Base64Decode(std::string_view input) {
  auto dec = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') {
      return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
      return 26 + (c - 'a');
    }
    if (c >= '0' && c <= '9') {
      return 52 + (c - '0');
    }
    if (c == '+') {
      return 62;
    }
    if (c == '/') {
      return 63;
    }
    return -1;
  };
  std::vector<uint8_t> out;
  uint32_t val = 0;
  int bits = -8;
  for (char c : input) {
    if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      continue;
    }
    if (c == '=') {
      break;
    }
    const int d = dec(c);
    if (d < 0) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "invalid base64 character in IEEE 1735 data_block"));
    }
    val = (val << 6u) | static_cast<uint32_t>(d);
    bits += 6;
    if (bits >= 0) {
      out.push_back(static_cast<uint8_t>((val >> static_cast<unsigned>(bits)) & 0xFFu));
      bits -= 8;
    }
  }
  return out;
}

}  // namespace svpp::frontend::detail
