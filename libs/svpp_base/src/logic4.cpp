#include "svpp/base/logic4.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <charconv>

namespace svpp {

Logic4::Logic4(uint32_t width, bool is_signed)
    : width_(width == 0 ? 1u : width),
      signed_(is_signed),
      val_words_(WordCount(width_), 0u),
      xz_words_(WordCount(width_), 0u) {}

void Logic4::MaskTop() noexcept {
  if (!val_words_.empty()) {
    const uint32_t mask = TopWordMask(width_);
    val_words_.back() &= mask;
    xz_words_.back() &= mask;
  }
}

Logic4 Logic4::Zero(uint32_t width, bool is_signed) {
  return Logic4(width, is_signed);
}

Logic4 Logic4::AllX(uint32_t width, bool is_signed) {
  Logic4 out(width, is_signed);
  std::ranges::fill(out.xz_words_, 0xFFFF'FFFFu);
  out.MaskTop();
  return out;
}

Logic4 Logic4::AllZ(uint32_t width, bool is_signed) {
  Logic4 out(width, is_signed);
  std::ranges::fill(out.val_words_, 0xFFFF'FFFFu);
  std::ranges::fill(out.xz_words_, 0xFFFF'FFFFu);
  out.MaskTop();
  return out;
}

Logic4 Logic4::FromU64(uint32_t width, uint64_t value, bool is_signed) {
  Logic4 out(width, is_signed);
  out.val_words_[0] = static_cast<uint32_t>(value & 0xFFFF'FFFFu);
  if (out.val_words_.size() > 1) {
    out.val_words_[1] = static_cast<uint32_t>(value >> 32u);
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::FromI64(uint32_t width, int64_t value, bool is_signed) {
  Logic4 out(width, is_signed);
  const uint32_t fill = value < 0 ? 0xFFFF'FFFFu : 0u;
  std::ranges::fill(out.val_words_, fill);
  const auto bits = static_cast<uint64_t>(value);
  out.val_words_[0] = static_cast<uint32_t>(bits & 0xFFFF'FFFFu);
  if (out.val_words_.size() > 1) {
    out.val_words_[1] = static_cast<uint32_t>(bits >> 32u);
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::FromPlanes(uint32_t width, bool is_signed, std::vector<uint32_t> val_words,
                          std::vector<uint32_t> xz_words) {
  Logic4 out(width, is_signed);
  const size_t wc = WordCount(out.width_);
  val_words.resize(wc, 0u);
  xz_words.resize(wc, 0u);
  out.val_words_ = std::move(val_words);
  out.xz_words_ = std::move(xz_words);
  out.MaskTop();
  return out;
}

Bit4 Logic4::Bit(uint32_t index) const noexcept {
  if (index >= width_) {
    return Bit4::kZero;
  }
  const size_t wi = index / 32u;
  const uint32_t bi = index % 32u;
  const bool v = ((val_words_[wi] >> bi) & 1u) != 0u;
  const bool x = ((xz_words_[wi] >> bi) & 1u) != 0u;
  if (!x) {
    return v ? Bit4::kOne : Bit4::kZero;
  }
  return v ? Bit4::kZ : Bit4::kX;
}

void Logic4::SetBit(uint32_t index, Bit4 bit) noexcept {
  if (index >= width_) {
    return;
  }
  const size_t wi = index / 32u;
  const uint32_t mask = 1u << (index % 32u);
  const bool v = (bit == Bit4::kOne || bit == Bit4::kZ);
  const bool x = (bit == Bit4::kX || bit == Bit4::kZ);
  if (v) {
    val_words_[wi] |= mask;
  } else {
    val_words_[wi] &= ~mask;
  }
  if (x) {
    xz_words_[wi] |= mask;
  } else {
    xz_words_[wi] &= ~mask;
  }
}

bool Logic4::IsKnown() const noexcept {
  return std::ranges::all_of(xz_words_, [](uint32_t w) { return w == 0u; });
}

bool Logic4::HasX() const noexcept {
  for (size_t i = 0; i < val_words_.size(); ++i) {
    if ((~val_words_[i] & xz_words_[i]) != 0u) {
      return true;
    }
  }
  return false;
}

bool Logic4::HasZ() const noexcept {
  for (size_t i = 0; i < val_words_.size(); ++i) {
    if ((val_words_[i] & xz_words_[i]) != 0u) {
      return true;
    }
  }
  return false;
}

std::optional<uint64_t> Logic4::ToU64() const noexcept {
  if (!IsKnown()) {
    return std::nullopt;
  }
  for (size_t i = 2; i < val_words_.size(); ++i) {
    if (val_words_[i] != 0u) {
      return std::nullopt;
    }
  }
  uint64_t result = val_words_[0];
  if (val_words_.size() > 1) {
    result |= (static_cast<uint64_t>(val_words_[1]) << 32u);
  }
  return result;
}

Logic4 Logic4::ToTwoState() const {
  Logic4 out(width_, signed_);
  for (size_t i = 0; i < val_words_.size(); ++i) {
    out.val_words_[i] = val_words_[i] & ~xz_words_[i];
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Resize(uint32_t new_width, bool target_signed) const {
  const uint32_t w = new_width == 0 ? 1u : new_width;
  if (w == width_ && target_signed == signed_) {
    return *this;
  }
  Logic4 out(w, target_signed);
  const uint32_t copy_bits = std::min(width_, w);
  for (uint32_t i = 0; i < copy_bits; ++i) {
    out.SetBit(i, Bit(i));
  }
  if (w > width_ && signed_ && target_signed) {
    const Bit4 msb = Bit(width_ - 1);
    for (uint32_t i = width_; i < w; ++i) {
      out.SetBit(i, msb);
    }
  }
  out.MaskTop();
  return out;
}

bool Logic4::IsTrue() const noexcept {
  for (size_t i = 0; i < val_words_.size(); ++i) {
    if ((val_words_[i] & ~xz_words_[i]) != 0u) {
      return true;
    }
  }
  return false;
}

Logic4 Logic4::BitNot() const {
  Logic4 out(width_, signed_);
  for (size_t i = 0; i < val_words_.size(); ++i) {
    const uint32_t x = xz_words_[i];
    out.val_words_[i] = (~val_words_[i]) & ~x;
    out.xz_words_[i] = x;
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::BitAnd(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const Logic4 a = Resize(w, signed_);
  const Logic4 b = rhs.Resize(w, rhs.signed_);
  Logic4 out(w, signed_ && rhs.signed_);
  for (size_t i = 0; i < out.val_words_.size(); ++i) {
    // IEEE 1800 §11.4.10: known-0 dominates X/Z -> 0; known-1 & known-1 -> 1; else X.
    const uint32_t a0 = ~a.val_words_[i] & ~a.xz_words_[i];
    const uint32_t b0 = ~b.val_words_[i] & ~b.xz_words_[i];
    const uint32_t a1 = a.val_words_[i] & ~a.xz_words_[i];
    const uint32_t b1 = b.val_words_[i] & ~b.xz_words_[i];
    const uint32_t known_zero = a0 | b0;
    const uint32_t known_one = a1 & b1;
    out.val_words_[i] = known_one;
    out.xz_words_[i] = ~(known_zero | known_one);
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::BitOr(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const Logic4 a = Resize(w, signed_);
  const Logic4 b = rhs.Resize(w, rhs.signed_);
  Logic4 out(w, signed_ && rhs.signed_);
  for (size_t i = 0; i < out.val_words_.size(); ++i) {
    // IEEE 1800 §11.4.10: known-1 dominates X/Z -> 1; known-0 | known-0 -> 0; else X.
    const uint32_t a0 = ~a.val_words_[i] & ~a.xz_words_[i];
    const uint32_t b0 = ~b.val_words_[i] & ~b.xz_words_[i];
    const uint32_t a1 = a.val_words_[i] & ~a.xz_words_[i];
    const uint32_t b1 = b.val_words_[i] & ~b.xz_words_[i];
    const uint32_t known_one = a1 | b1;
    const uint32_t known_zero = a0 & b0;
    out.val_words_[i] = known_one;
    out.xz_words_[i] = ~(known_one | known_zero);
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::BitXor(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const Logic4 a = Resize(w, signed_);
  const Logic4 b = rhs.Resize(w, rhs.signed_);
  Logic4 out(w, signed_ && rhs.signed_);
  for (size_t i = 0; i < out.val_words_.size(); ++i) {
    const uint32_t x = a.xz_words_[i] | b.xz_words_[i];
    out.val_words_[i] = (a.val_words_[i] ^ b.val_words_[i]) & ~x;
    out.xz_words_[i] = x;
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Add(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool s = signed_ && rhs.signed_;
  if (!IsKnown() || !rhs.IsKnown()) {
    return AllX(w, s);
  }
  const Logic4 a = Resize(w, s);
  const Logic4 b = rhs.Resize(w, s);
  Logic4 out(w, s);
  uint64_t carry = 0;
  for (size_t i = 0; i < out.val_words_.size(); ++i) {
    const uint64_t sum =
        static_cast<uint64_t>(a.val_words_[i]) + static_cast<uint64_t>(b.val_words_[i]) + carry;
    out.val_words_[i] = static_cast<uint32_t>(sum & 0xFFFF'FFFFu);
    carry = sum >> 32u;
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Sub(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool s = signed_ && rhs.signed_;
  if (!IsKnown() || !rhs.IsKnown()) {
    return AllX(w, s);
  }
  const Logic4 a = Resize(w, s);
  const Logic4 b = rhs.Resize(w, s);
  Logic4 out(w, s);
  uint64_t borrow = 0;
  for (size_t i = 0; i < out.val_words_.size(); ++i) {
    const uint64_t av = a.val_words_[i];
    const uint64_t bv = static_cast<uint64_t>(b.val_words_[i]) + borrow;
    if (av >= bv) {
      out.val_words_[i] = static_cast<uint32_t>(av - bv);
      borrow = 0;
    } else {
      out.val_words_[i] = static_cast<uint32_t>((1ull << 32u) + av - bv);
      borrow = 1;
    }
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Shl(uint32_t shift) const {
  if (shift >= width_) {
    return Zero(width_, signed_);
  }
  Logic4 out(width_, signed_);
  for (uint32_t i = shift; i < width_; ++i) {
    out.SetBit(i, Bit(i - shift));
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Shr(uint32_t shift) const {
  if (shift >= width_) {
    return Zero(width_, signed_);
  }
  Logic4 out(width_, signed_);
  for (uint32_t i = 0; i + shift < width_; ++i) {
    out.SetBit(i, Bit(i + shift));
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::ResolveTri(std::span<const Logic4> drivers, uint32_t width, NetKind net_kind) {
  const uint32_t w = width == 0 ? 1u : width;
  const size_t wc = WordCount(w);
  std::vector<uint32_t> seen_zero(wc, 0u);
  std::vector<uint32_t> seen_one(wc, 0u);
  std::vector<uint32_t> seen_x(wc, 0u);

  for (const Logic4& drv : drivers) {
    const Logic4 sized = drv.Width() == w ? drv : drv.Resize(w, false);
    for (size_t i = 0; i < wc; ++i) {
      const uint32_t v = sized.val_words_[i];
      const uint32_t x = sized.xz_words_[i];
      seen_zero[i] |= (~v & ~x);
      seen_one[i] |= (v & ~x);
      seen_x[i] |= (~v & x);
    }
  }

  std::vector<uint32_t> out_val(wc, 0u);
  std::vector<uint32_t> out_xz(wc, 0u);
  for (size_t i = 0; i < wc; ++i) {
    const uint32_t driven = seen_zero[i] | seen_one[i] | seen_x[i];
    const uint32_t conflict = (seen_zero[i] & seen_one[i]) | seen_x[i];
    const uint32_t undriven = ~driven;
    const uint32_t pure_one = seen_one[i] & ~conflict;

    uint32_t undriven_val = 0u;
    uint32_t undriven_xz = 0u;
    switch (net_kind) {
      case NetKind::kTri0:
        undriven_val = 0u;
        undriven_xz = 0u;
        break;
      case NetKind::kTri1:
        undriven_val = undriven;
        undriven_xz = 0u;
        break;
      case NetKind::kWire:
      case NetKind::kVar:
        undriven_val = undriven;
        undriven_xz = undriven;
        break;
    }

    out_val[i] = pure_one | undriven_val;
    out_xz[i] = conflict | undriven_xz;
  }
  return FromPlanes(w, false, std::move(out_val), std::move(out_xz));
}

std::optional<Logic4> Logic4::ParseSvLiteral(std::string_view raw) {
  std::string s;
  s.reserve(raw.size());
  for (char ch : raw) {
    if (ch != '_' && !std::isspace(static_cast<unsigned char>(ch))) {
      s.push_back(ch);
    }
  }
  if (s.empty()) {
    return std::nullopt;
  }

  // Unsized fill literals ('0, '1, 'x, 'z).
  if (s[0] == '\'' && s.size() == 2) {
    const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(s[1])));
    if (c == '0') {
      return Zero(1, false);
    }
    if (c == '1') {
      return FromU64(1, 1, false);
    }
    if (c == 'x') {
      return AllX(1, false);
    }
    if (c == 'z' || c == '?') {
      return AllZ(1, false);
    }
    return std::nullopt;
  }

  // Sized SV literal: <width>'[s|S]<b|o|d|h><digits>.
  if (const size_t tick = s.find('\''); tick != std::string::npos) {
    uint32_t width = 32;
    if (tick > 0) {
      uint32_t parsed_w = 0;
      const auto res = std::from_chars(s.data(), s.data() + tick, parsed_w);
      if (res.ec != std::errc{} || res.ptr != s.data() + tick || parsed_w == 0) {
        return std::nullopt;
      }
      width = parsed_w;
    }
    size_t pos = tick + 1;
    if (pos >= s.size()) {
      return std::nullopt;
    }
    bool is_signed = false;
    if (s[pos] == 's' || s[pos] == 'S') {
      is_signed = true;
      ++pos;
    }
    if (pos >= s.size()) {
      return std::nullopt;
    }
    const char base = static_cast<char>(std::tolower(static_cast<unsigned char>(s[pos])));
    ++pos;
    const std::string_view digits = std::string_view(s).substr(pos);
    if (digits.empty()) {
      return std::nullopt;
    }

    if (base == 'b') {
      Logic4 out(width, is_signed);
      uint32_t bit_idx = 0;
      for (auto it = digits.rbegin(); it != digits.rend() && bit_idx < width; ++it, ++bit_idx) {
        const auto bit = Bit4FromChar(*it);
        if (!bit.has_value()) {
          return std::nullopt;
        }
        out.SetBit(bit_idx, *bit);
      }
      if (bit_idx < width) {
        const auto msb = Bit4FromChar(digits.front()).value_or(Bit4::kZero);
        if (msb == Bit4::kX || msb == Bit4::kZ) {
          for (uint32_t i = bit_idx; i < width; ++i) {
            out.SetBit(i, msb);
          }
        }
      }
      out.MaskTop();
      return out;
    }

    if (base == 'o') {
      Logic4 out(width, is_signed);
      uint32_t bit_idx = 0;
      for (auto it = digits.rbegin(); it != digits.rend() && bit_idx < width; ++it) {
        const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(*it)));
        if (ch == 'x' || ch == 'z' || ch == '?') {
          const Bit4 fill = (ch == 'x') ? Bit4::kX : Bit4::kZ;
          for (uint32_t k = 0; k < 3 && bit_idx < width; ++k, ++bit_idx) {
            out.SetBit(bit_idx, fill);
          }
        } else if (ch >= '0' && ch <= '7') {
          const auto oct = static_cast<uint32_t>(ch - '0');
          for (uint32_t k = 0; k < 3 && bit_idx < width; ++k, ++bit_idx) {
            out.SetBit(bit_idx, ((oct >> k) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
          }
        } else {
          return std::nullopt;
        }
      }
      if (bit_idx < width) {
        const char top =
            static_cast<char>(std::tolower(static_cast<unsigned char>(digits.front())));
        if (top == 'x' || top == 'z' || top == '?') {
          const Bit4 fill = (top == 'x') ? Bit4::kX : Bit4::kZ;
          for (uint32_t i = bit_idx; i < width; ++i) {
            out.SetBit(i, fill);
          }
        }
      }
      out.MaskTop();
      return out;
    }

    if (base == 'h') {
      Logic4 out(width, is_signed);
      uint32_t bit_idx = 0;
      for (auto it = digits.rbegin(); it != digits.rend() && bit_idx < width; ++it) {
        const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(*it)));
        if (ch == 'x' || ch == 'z' || ch == '?') {
          const Bit4 fill = (ch == 'x') ? Bit4::kX : Bit4::kZ;
          for (uint32_t k = 0; k < 4 && bit_idx < width; ++k, ++bit_idx) {
            out.SetBit(bit_idx, fill);
          }
        } else {
          uint32_t nib = 0;
          if (ch >= '0' && ch <= '9') {
            nib = static_cast<uint32_t>(ch - '0');
          } else if (ch >= 'a' && ch <= 'f') {
            nib = 10u + static_cast<uint32_t>(ch - 'a');
          } else {
            return std::nullopt;
          }
          for (uint32_t k = 0; k < 4 && bit_idx < width; ++k, ++bit_idx) {
            out.SetBit(bit_idx, ((nib >> k) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
          }
        }
      }
      if (bit_idx < width) {
        const char top =
            static_cast<char>(std::tolower(static_cast<unsigned char>(digits.front())));
        if (top == 'x' || top == 'z' || top == '?') {
          const Bit4 fill = (top == 'x') ? Bit4::kX : Bit4::kZ;
          for (uint32_t i = bit_idx; i < width; ++i) {
            out.SetBit(i, fill);
          }
        }
      }
      out.MaskTop();
      return out;
    }

    if (base == 'd') {
      if (digits.size() == 1) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(digits[0])));
        if (c == 'x') {
          return AllX(width, is_signed);
        }
        if (c == 'z' || c == '?') {
          return AllZ(width, is_signed);
        }
      }
      uint64_t val = 0;
      const auto res = std::from_chars(digits.data(), digits.data() + digits.size(), val, 10);
      if (res.ec != std::errc{} || res.ptr != digits.data() + digits.size()) {
        return std::nullopt;
      }
      return FromU64(width, val, is_signed);
    }
    return std::nullopt;
  }

  // Plain decimal or 0x hex integer literal.
  if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    uint64_t val = 0;
    const auto res = std::from_chars(s.data() + 2, s.data() + s.size(), val, 16);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
      return std::nullopt;
    }
    return FromU64(64, val, false);
  }
  int64_t sval = 0;
  const auto res = std::from_chars(s.data(), s.data() + s.size(), sval, 10);
  if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
    return std::nullopt;
  }
  return FromI64(32, sval, true);
}

std::string Logic4::FormatCompactSv() const {
  if (width_ == 1) {
    return fmt::format("1'b{}", Bit4ToChar(Bit(0)));
  }
  if (IsKnown()) {
    const uint32_t nibbles = (width_ + 3u) / 4u;
    std::string hex;
    hex.reserve(nibbles);
    for (uint32_t n = nibbles; n > 0; --n) {
      const uint32_t base = (n - 1u) * 4u;
      uint32_t v = 0;
      for (uint32_t k = 0; k < 4 && base + k < width_; ++k) {
        if (Bit(base + k) == Bit4::kOne) {
          v |= (1u << k);
        }
      }
      hex.push_back(static_cast<char>(v < 10 ? ('0' + v) : ('a' + (v - 10))));
    }
    return fmt::format("{}'h{}", width_, hex);
  }
  std::string bits;
  bits.reserve(width_);
  for (uint32_t i = width_; i > 0; --i) {
    bits.push_back(Bit4ToChar(Bit(i - 1)));
  }
  return fmt::format("{}'b{}", width_, bits);
}

std::string Logic4::ToVcdBits() const {
  std::string full;
  full.reserve(width_);
  for (uint32_t i = width_; i > 0; --i) {
    full.push_back(Bit4ToChar(Bit(i - 1)));
  }
  // IEEE 1364-2005 §18.2.1 minimal left-compaction (preserve leading x/z extension).
  size_t pos = 0;
  while (pos + 1 < full.size()) {
    const char c0 = full[pos];
    const char c1 = full[pos + 1];
    if (c0 == '0' && (c1 == '0' || c1 == '1')) {
      ++pos;
    } else if ((c0 == 'x' && c1 == 'x') || (c0 == 'z' && c1 == 'z')) {
      ++pos;
    } else {
      break;
    }
  }
  return full.substr(pos);
}

bool Logic4::operator==(const Logic4& rhs) const noexcept {
  return width_ == rhs.width_ && val_words_ == rhs.val_words_ && xz_words_ == rhs.xz_words_;
}

}  // namespace svpp
