// =============================================================================
// libs/svpp_vpi/src/vpi_value_codec.cpp — IEEE 1800-2023 §38 VPI Value Codec
// =============================================================================
//
// @file vpi_value_codec.cpp
// @brief Implements `ReadVpiTime`, `FillVpiValue`, and `DecodeVpiValue` across
//        binary, octal, decimal, hexadecimal, scalar, integer, real, vector,
//        and ASCII string VPI formats.
//
// Invariants:
//   - `vpiDecStrVal` formats signed negative values and >64-bit arbitrary-
//     precision vectors accurately without truncating to `uint64_t`.
//   - `DecodeVpiValue()` handles `vpiOctStrVal` and signed/wide `vpiDecStrVal`.
//   - `double` -> signed integer conversions clamp finite values within bounds
//     and map non-finite values to `0` to prevent C++ UB.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

PLI_INT32 SafeDoubleToInt32(double d) noexcept {
  if (!std::isfinite(d)) {
    return 0;
  }
  constexpr auto kMin = static_cast<double>(std::numeric_limits<PLI_INT32>::min());
  constexpr auto kMax = static_cast<double>(std::numeric_limits<PLI_INT32>::max());
  if (d <= kMin) {
    return std::numeric_limits<PLI_INT32>::min();
  }
  if (d >= kMax) {
    return std::numeric_limits<PLI_INT32>::max();
  }
  return static_cast<PLI_INT32>(d);
}

int64_t SafeDoubleToInt64(double d) noexcept {
  if (!std::isfinite(d)) {
    return 0;
  }
  constexpr double kMin = -9223372036854775808.0;  // -2^63
  constexpr double kMax = 9223372036854774784.0;   // largest double < 2^63
  if (d <= kMin) {
    return std::numeric_limits<int64_t>::min();
  }
  if (d >= kMax) {
    return std::numeric_limits<int64_t>::max();
  }
  return static_cast<int64_t>(d);
}

std::string FormatDecimalLogic4(const Logic4& lv) {
  if (!lv.IsKnown()) {
    bool all_z = true;
    for (uint32_t i = 0; i < lv.Width(); ++i) {
      if (lv.Bit(i) != Bit4::kZ) {
        all_z = false;
        break;
      }
    }
    return all_z ? "z" : "x";
  }

  const uint32_t w = lv.Width();
  const bool negative = lv.IsSigned() && w > 0u && lv.Bit(w - 1u) == Bit4::kOne;
  if (w <= 64u) {
    if (negative) {
      const uint64_t sext = lv.Resize(64u, true).ToU64().value_or(0u);
      return fmt::format("{}", static_cast<int64_t>(sext));
    }
    return fmt::format("{}", lv.ToU64().value_or(0u));
  }

  // Arbitrary-width decimal formatting via base-10 long division over 32-bit limbs.
  const auto raw_words = lv.ValWords();
  std::vector<uint32_t> limbs(raw_words.begin(), raw_words.end());
  if (negative) {
    // Two's complement negate over `w` bits.
    for (uint32_t& word : limbs) {
      word = ~word;
    }
    const uint32_t rem_bits = w % 32u;
    if (rem_bits != 0u && !limbs.empty()) {
      limbs.back() &= (1u << rem_bits) - 1u;
    }
    uint64_t carry = 1u;
    for (uint32_t& word : limbs) {
      const uint64_t sum = static_cast<uint64_t>(word) + carry;
      word = static_cast<uint32_t>(sum & 0xFFFF'FFFFu);
      carry = sum >> 32u;
    }
    if (rem_bits != 0u && !limbs.empty()) {
      limbs.back() &= (1u << rem_bits) - 1u;
    }
  }

  std::string rev_digits;
  while (true) {
    uint64_t rem = 0u;
    bool nonzero = false;
    for (size_t i = limbs.size(); i-- > 0u;) {
      const uint64_t cur = (rem << 32u) | limbs[i];
      limbs[i] = static_cast<uint32_t>(cur / 10u);
      rem = cur % 10u;
      if (limbs[i] != 0u) {
        nonzero = true;
      }
    }
    rev_digits.push_back(static_cast<char>('0' + rem));
    if (!nonzero) {
      break;
    }
  }
  if (negative) {
    rev_digits.push_back('-');
  }
  std::ranges::reverse(rev_digits);
  return rev_digits;
}

Logic4 ParseDecimalStringToLogic4(std::string_view raw, uint32_t width, bool is_signed) {
  std::string_view sv = base::TrimAscii(raw);
  if (sv.empty()) {
    return Logic4::Zero(width, is_signed);
  }
  if (sv == "x" || sv == "X") {
    return Logic4::AllX(width, is_signed);
  }
  if (sv == "z" || sv == "Z") {
    return Logic4::AllZ(width, is_signed);
  }
  bool negative = false;
  if (sv.front() == '-') {
    negative = true;
    sv.remove_prefix(1u);
  } else if (sv.front() == '+') {
    sv.remove_prefix(1u);
  }
  if (sv.empty()) {
    return Logic4::Zero(width, is_signed);
  }

  const size_t nwords = std::max<size_t>(1u, (static_cast<size_t>(width) + 31u) / 32u);
  std::vector<uint32_t> limbs(nwords, 0u);
  bool any_digit = false;
  for (char c : sv) {
    if (c == '_') {
      continue;
    }
    if (c < '0' || c > '9') {
      return Logic4::Zero(width, is_signed);
    }
    any_digit = true;
    auto carry = static_cast<uint64_t>(c - '0');
    for (uint32_t& word : limbs) {
      const uint64_t acc = static_cast<uint64_t>(word) * 10u + carry;
      word = static_cast<uint32_t>(acc & 0xFFFF'FFFFu);
      carry = acc >> 32u;
    }
  }
  if (!any_digit) {
    return Logic4::Zero(width, is_signed);
  }
  if (negative) {
    uint64_t carry = 1u;
    for (uint32_t& word : limbs) {
      const uint32_t inv = ~word;
      const uint64_t acc = static_cast<uint64_t>(inv) + carry;
      word = static_cast<uint32_t>(acc & 0xFFFF'FFFFu);
      carry = acc >> 32u;
    }
  }
  std::vector<uint32_t> xz(nwords, 0u);
  return Logic4::FromPlanes(width, is_signed, std::move(limbs), std::move(xz));
}

double Logic4ToDouble(const Logic4& lv) noexcept {
  const Logic4 two = lv.ToTwoState();
  const uint32_t w = two.Width();
  if (w == 0u) {
    return 0.0;
  }
  const bool negative = two.IsSigned() && two.Bit(w - 1u) == Bit4::kOne;
  if (w <= 64u) {
    if (negative) {
      const uint64_t sext = two.Resize(64u, true).ToU64().value_or(0u);
      return static_cast<double>(static_cast<int64_t>(sext));
    }
    return static_cast<double>(two.ToU64().value_or(0u));
  }
  const auto raw_words = two.ValWords();
  std::vector<uint32_t> limbs(raw_words.begin(), raw_words.end());
  if (negative) {
    for (uint32_t& word : limbs) {
      word = ~word;
    }
    const uint32_t rem_bits = w % 32u;
    if (rem_bits != 0u && !limbs.empty()) {
      limbs.back() &= (1u << rem_bits) - 1u;
    }
    uint64_t carry = 1u;
    for (uint32_t& word : limbs) {
      const uint64_t sum = static_cast<uint64_t>(word) + carry;
      word = static_cast<uint32_t>(sum & 0xFFFF'FFFFu);
      carry = sum >> 32u;
    }
    if (rem_bits != 0u && !limbs.empty()) {
      limbs.back() &= (1u << rem_bits) - 1u;
    }
  }
  double acc = 0.0;
  for (size_t i = limbs.size(); i-- > 0u;) {
    acc = std::ldexp(acc, 32) + static_cast<double>(limbs[i]);
  }
  return negative ? -acc : acc;
}

/// Parses IEEE 1800-2023 §38.30 VPI binary/octal/hex value strings with whitespace trimming and
/// left-zero-padding (NOT SystemVerilog literal X/Z sign-extension).
Logic4 ParseRadixStringToLogic4(std::string_view raw, uint32_t bits_per_digit, uint32_t width,
                                bool is_signed) {
  const std::string_view sv = base::TrimAscii(raw);
  Logic4 out = Logic4::Zero(width, is_signed);
  if (sv.empty()) {
    return out;
  }
  std::string digits;
  digits.reserve(sv.size());
  for (char c : sv) {
    if (c == '_') {
      continue;
    }
    digits.push_back(c);
  }
  if (digits.empty()) {
    return out;
  }

  // Validate all characters upfront; on invalid character return 0 per legacy fallback.
  auto decode_digit = [bits_per_digit](char c, bool& is_x, bool& is_z, uint32_t& val) -> bool {
    is_x = false;
    is_z = false;
    val = 0u;
    if (c == 'x' || c == 'X') {
      is_x = true;
      return true;
    }
    if (c == 'z' || c == 'Z' || c == '?') {
      is_z = true;
      return true;
    }
    if (bits_per_digit == 1u) {
      if (c == '0' || c == '1') {
        val = static_cast<uint32_t>(c - '0');
        return true;
      }
      return false;
    }
    if (bits_per_digit == 3u) {
      if (c >= '0' && c <= '7') {
        val = static_cast<uint32_t>(c - '0');
        return true;
      }
      return false;
    }
    if (c >= '0' && c <= '9') {
      val = static_cast<uint32_t>(c - '0');
      return true;
    }
    if (c >= 'a' && c <= 'f') {
      val = 10u + static_cast<uint32_t>(c - 'a');
      return true;
    }
    if (c >= 'A' && c <= 'F') {
      val = 10u + static_cast<uint32_t>(c - 'A');
      return true;
    }
    return false;
  };

  for (size_t di = 0u; di < digits.size(); ++di) {
    bool is_x = false;
    bool is_z = false;
    uint32_t val = 0u;
    if (!decode_digit(digits[digits.size() - 1u - di], is_x, is_z, val)) {
      return Logic4::Zero(width, is_signed);
    }
    for (uint32_t k = 0u; k < bits_per_digit; ++k) {
      const uint64_t bit_idx = static_cast<uint64_t>(di) * bits_per_digit + k;
      if (bit_idx >= width) {
        break;
      }
      if (is_x) {
        out.SetBit(static_cast<uint32_t>(bit_idx), Bit4::kX);
      } else if (is_z) {
        out.SetBit(static_cast<uint32_t>(bit_idx), Bit4::kZ);
      } else {
        out.SetBit(static_cast<uint32_t>(bit_idx),
                   ((val >> k) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
      }
    }
  }
  return out;
}

}  // namespace

uint64_t ReadVpiTime(const p_vpi_time tp, const ir::TimescaleInfo& ts,
                     int32_t global_precision_exp) noexcept {
  if (tp == nullptr || tp->type == vpiSuppressTime) {
    return 0u;
  }
  if (tp->type == vpiScaledRealTime) {
    if (!std::isfinite(tp->real) || tp->real <= 0.0) {
      return 0u;
    }
    const int exp_diff = ts.unit_exp - global_precision_exp;
    const double ticks = tp->real * std::pow(10.0, static_cast<double>(exp_diff));
    if (!std::isfinite(ticks) || ticks <= 0.0) {
      return 0u;
    }
    const double rounded = std::round(ticks);
    constexpr double kMaxRepresentableU64 = 18446744073709549568.0;
    if (rounded >= kMaxRepresentableU64) {
      return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(rounded);
  }
  return (static_cast<uint64_t>(tp->high) << 32u) | static_cast<uint64_t>(tp->low);
}

void FillVpiValue(const Logic4& lv, p_vpi_value value_p, bool is_real, VpiSession::Impl& ctx) {
  if (value_p->format == vpiObjTypeVal) {
    if (is_real) {
      value_p->format = vpiRealVal;
    } else {
      value_p->format = (lv.Width() == 1u) ? vpiScalarVal : vpiBinStrVal;
    }
  }

  switch (value_p->format) {
    case vpiIntVal:
      if (is_real) {
        const auto d = std::bit_cast<double>(lv.ToU64().value_or(0u));
        value_p->value.integer = SafeDoubleToInt32(d);
      } else {
        value_p->value.integer =
            static_cast<PLI_INT32>(lv.ToTwoState().Resize(32, lv.IsSigned()).ToU64().value_or(0));
      }
      break;
    case vpiScalarVal: {
      const Bit4 b = lv.Bit(0);
      if (b == Bit4::kZero) {
        value_p->value.scalar = vpi0;
      } else if (b == Bit4::kOne) {
        value_p->value.scalar = vpi1;
      } else if (b == Bit4::kZ) {
        value_p->value.scalar = vpiZ;
      } else {
        value_p->value.scalar = vpiX;
      }
      break;
    }
    case vpiBinStrVal: {
      std::string bits;
      bits.reserve(lv.Width());
      for (uint32_t i = lv.Width(); i-- > 0;) {
        bits.push_back(Bit4ToChar(lv.Bit(i)));
      }
      value_p->value.str = ctx.InternStr(std::move(bits));
      break;
    }
    case vpiOctStrVal: {
      std::string oct;
      const uint32_t ndigits = (lv.Width() + 2u) / 3u;
      oct.reserve(ndigits);
      for (uint32_t d = ndigits; d-- > 0;) {
        uint32_t val = 0;
        bool any_x = false;
        bool any_z = false;
        bool all_z = true;
        bool all_x = true;
        uint32_t bits_in_oct = 0;
        for (uint32_t k = 0; k < 3u; ++k) {
          const uint32_t bit = d * 3u + k;
          if (bit >= lv.Width()) {
            continue;
          }
          ++bits_in_oct;
          const Bit4 b = lv.Bit(bit);
          if (b == Bit4::kOne) {
            val |= (1u << k);
            all_z = false;
            all_x = false;
          } else if (b == Bit4::kZero) {
            all_z = false;
            all_x = false;
          } else if (b == Bit4::kZ) {
            any_z = true;
            all_x = false;
          } else {
            any_x = true;
            all_z = false;
          }
        }
        if (bits_in_oct == 0u) {
          oct.push_back('0');
        } else if (all_x) {
          oct.push_back('x');
        } else if (all_z) {
          oct.push_back('z');
        } else if (any_x) {
          oct.push_back('X');
        } else if (any_z) {
          oct.push_back('Z');
        } else {
          oct.push_back(static_cast<char>('0' + val));
        }
      }
      value_p->value.str = ctx.InternStr(std::move(oct));
      break;
    }
    case vpiHexStrVal: {
      std::string hex;
      const uint32_t nnib = (lv.Width() + 3u) / 4u;
      hex.reserve(nnib);
      for (uint32_t n = nnib; n-- > 0;) {
        uint32_t val = 0;
        bool any_x = false;
        bool any_z = false;
        bool all_z = true;
        bool all_x = true;
        uint32_t bits_in_nib = 0;
        for (uint32_t k = 0; k < 4u; ++k) {
          const uint32_t bit = n * 4u + k;
          if (bit >= lv.Width()) {
            continue;
          }
          ++bits_in_nib;
          const Bit4 b = lv.Bit(bit);
          if (b == Bit4::kOne) {
            val |= (1u << k);
            all_z = false;
            all_x = false;
          } else if (b == Bit4::kZero) {
            all_z = false;
            all_x = false;
          } else if (b == Bit4::kZ) {
            any_z = true;
            all_x = false;
          } else {
            any_x = true;
            all_z = false;
          }
        }
        if (bits_in_nib == 0u) {
          hex.push_back('0');
        } else if (all_x) {
          hex.push_back('x');
        } else if (all_z) {
          hex.push_back('z');
        } else if (any_x) {
          hex.push_back('X');
        } else if (any_z) {
          hex.push_back('Z');
        } else {
          constexpr std::string_view kHex = "0123456789abcdef";
          hex.push_back(kHex[val & 0xFu]);
        }
      }
      value_p->value.str = ctx.InternStr(std::move(hex));
      break;
    }
    case vpiDecStrVal: {
      if (is_real) {
        const auto d = std::bit_cast<double>(lv.ToU64().value_or(0u));
        value_p->value.str = ctx.InternStr(fmt::format("{}", d));
      } else {
        value_p->value.str = ctx.InternStr(FormatDecimalLogic4(lv));
      }
      break;
    }
    case vpiVectorVal: {
      const auto vw = lv.ValWords();
      const auto xz = lv.XzWords();
      std::vector<s_vpi_vecval_vpi> vec(vw.size());
      for (size_t i = 0; i < vw.size(); ++i) {
        vec[i].aval = vw[i] ^ xz[i];
        vec[i].bval = xz[i];
      }
      value_p->value.vector = ctx.AllocVecBuf(std::move(vec));
      break;
    }
    case vpiRealVal: {
      if (is_real) {
        value_p->value.real = std::bit_cast<double>(lv.ToU64().value_or(0u));
      } else {
        value_p->value.real = Logic4ToDouble(lv);
      }
      break;
    }
    case vpiStringVal: {
      std::string out;
      const uint32_t nbytes = (lv.Width() + 7u) / 8u;
      bool started = false;
      for (uint32_t b = nbytes; b-- > 0;) {
        uint8_t ch = 0;
        for (uint32_t k = 0; k < 8u; ++k) {
          const uint32_t bit = b * 8u + k;
          if (bit < lv.Width() && lv.Bit(bit) == Bit4::kOne) {
            ch |= static_cast<uint8_t>(1u << k);
          }
        }
        if (ch != 0u || started) {
          started = true;
          out.push_back(static_cast<char>(ch));
        }
      }
      value_p->value.str = ctx.InternStr(std::move(out));
      break;
    }
    default:
      break;
  }
}

Logic4 DecodeVpiValue(const p_vpi_value value_p, uint32_t width, bool is_signed, bool is_real) {
  if (value_p == nullptr) {
    return Logic4::Zero(width, is_signed);
  }
  switch (value_p->format) {
    case vpiIntVal:
      if (is_real) {
        const auto bits = std::bit_cast<uint64_t>(static_cast<double>(value_p->value.integer));
        return Logic4::FromU64(64u, bits, false);
      }
      return Logic4::FromI64(width, value_p->value.integer, is_signed);
    case vpiRealVal:
      if (is_real) {
        const auto bits = std::bit_cast<uint64_t>(value_p->value.real);
        return Logic4::FromU64(64u, bits, false);
      }
      return Logic4::FromI64(width, SafeDoubleToInt64(value_p->value.real), is_signed);
    case vpiScalarVal: {
      Bit4 b = Bit4::kZero;
      if (value_p->value.scalar == vpi1 || value_p->value.scalar == vpiH) {
        b = Bit4::kOne;
      } else if (value_p->value.scalar == vpiZ) {
        b = Bit4::kZ;
      } else if (value_p->value.scalar == vpiX || value_p->value.scalar == vpiDontCare) {
        b = Bit4::kX;
      }
      Logic4 lv = Logic4::Zero(width, is_signed);
      lv.SetBit(0, b);
      return lv;
    }
    case vpiBinStrVal: {
      if (value_p->value.str != nullptr) {
        return ParseRadixStringToLogic4(value_p->value.str, 1u, width, is_signed);
      }
      return Logic4::Zero(width, is_signed);
    }
    case vpiOctStrVal: {
      if (value_p->value.str != nullptr) {
        return ParseRadixStringToLogic4(value_p->value.str, 3u, width, is_signed);
      }
      return Logic4::Zero(width, is_signed);
    }
    case vpiDecStrVal: {
      if (value_p->value.str != nullptr) {
        return ParseDecimalStringToLogic4(value_p->value.str, width, is_signed);
      }
      return Logic4::Zero(width, is_signed);
    }
    case vpiHexStrVal: {
      if (value_p->value.str != nullptr) {
        return ParseRadixStringToLogic4(value_p->value.str, 4u, width, is_signed);
      }
      return Logic4::Zero(width, is_signed);
    }
    case vpiVectorVal: {
      if (value_p->value.vector != nullptr) {
        const size_t nwords = (static_cast<size_t>(width) + 31u) / 32u;
        std::vector<uint32_t> val(nwords, 0u);
        std::vector<uint32_t> xz(nwords, 0u);
        for (size_t i = 0; i < nwords; ++i) {
          xz[i] = value_p->value.vector[i].bval;
          val[i] = value_p->value.vector[i].aval ^ value_p->value.vector[i].bval;
        }
        return Logic4::FromPlanes(width, is_signed, std::move(val), std::move(xz));
      }
      return Logic4::Zero(width, is_signed);
    }
    case vpiStringVal: {
      Logic4 lv = Logic4::Zero(width, is_signed);
      if (value_p->value.str != nullptr) {
        const size_t len = std::strlen(value_p->value.str);
        for (size_t i = 0; i < len; ++i) {
          const auto ch = static_cast<uint8_t>(value_p->value.str[len - 1u - i]);
          for (uint32_t k = 0; k < 8u; ++k) {
            const auto bit = static_cast<uint32_t>(i * 8u + k);
            if (bit < width) {
              const auto shifted = static_cast<uint32_t>(ch) >> k;
              lv.SetBit(bit, (shifted & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
            }
          }
        }
      }
      return lv;
    }
    default:
      return Logic4::Zero(width, is_signed);
  }
}

}  // namespace svpp::vpi
