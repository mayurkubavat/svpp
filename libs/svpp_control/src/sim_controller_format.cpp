/// @file sim_controller_format.cpp
/// @brief Pure-C++23 simulation time-unit conversion, multi-radix 4-state formatting,
///        and 4-state signal value literal parsing for `svpp::control`.

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/control/sim_controller.hpp"

namespace svpp::control {

namespace {

int32_t ParseTimeUnitExp(std::string_view unit) {
  const std::string low = base::ToLowerAscii(base::TrimAscii(unit));
  if (low == "s") {
    return 0;
  }
  if (low == "ms") {
    return -3;
  }
  if (low == "us") {
    return -6;
  }
  if (low == "ns") {
    return -9;
  }
  if (low == "ps") {
    return -12;
  }
  if (low == "fs") {
    return -15;
  }
  return 1;  // invalid sentinel
}

std::string_view ExpToUnitSuffix(int32_t exp) noexcept {
  switch (exp) {
    case 0:
      return "s";
    case -3:
      return "ms";
    case -6:
      return "us";
    case -9:
      return "ns";
    case -12:
      return "ps";
    case -15:
      return "fs";
    default:
      return "";
  }
}

std::string FormatBinaryDigits(const Logic4& val) {
  const uint32_t w = val.Width();
  std::string out;
  out.reserve(w);
  for (uint32_t i = w; i > 0u; --i) {
    switch (val.Bit(i - 1u)) {
      case Bit4::kZero:
        out.push_back('0');
        break;
      case Bit4::kOne:
        out.push_back('1');
        break;
      case Bit4::kX:
        out.push_back('x');
        break;
      case Bit4::kZ:
        out.push_back('z');
        break;
    }
  }
  return out;
}

std::string FormatGroupDigits(const Logic4& val, uint32_t bits_per_digit) {
  const uint32_t w = val.Width();
  const uint32_t ndigits = (w + bits_per_digit - 1u) / bits_per_digit;
  std::string out;
  out.reserve(ndigits);
  static constexpr std::string_view kHex = "0123456789abcdef";
  for (uint32_t d = ndigits; d > 0u; --d) {
    const uint32_t lo = (d - 1u) * bits_per_digit;
    uint32_t accum = 0;
    bool has_x = false;
    bool has_z = false;
    bool has_known = false;
    for (uint32_t k = 0; k < bits_per_digit; ++k) {
      const uint32_t idx = lo + k;
      if (idx >= w) {
        break;
      }
      switch (val.Bit(idx)) {
        case Bit4::kZero:
          has_known = true;
          break;
        case Bit4::kOne:
          accum |= (1u << k);
          has_known = true;
          break;
        case Bit4::kX:
          has_x = true;
          break;
        case Bit4::kZ:
          has_z = true;
          break;
      }
    }
    if (has_x) {
      out.push_back((has_known || has_z) ? 'X' : 'x');
    } else if (has_z) {
      out.push_back(has_known ? 'Z' : 'z');
    } else {
      out.push_back(kHex[accum]);
    }
  }
  return out;
}

std::string FormatDecimalArbitrary(const Logic4& val, bool as_signed) {
  if (!val.IsKnown()) {
    return val.FormatCompactSv();
  }
  const uint32_t w = val.Width();
  if (w == 0u) {
    return "0";
  }
  const auto src_words = val.ValWords();
  std::vector<uint32_t> mag(src_words.begin(), src_words.end());
  const uint32_t top_mask = TopWordMask(w);
  if (!mag.empty()) {
    mag.back() &= top_mask;
  }
  const bool negative = as_signed && (val.Bit(w - 1u) == Bit4::kOne);
  if (negative) {
    uint64_t carry = 1u;
    for (size_t i = 0; i < mag.size(); ++i) {
      uint32_t inv = ~mag[i];
      if (i + 1u == mag.size()) {
        inv &= top_mask;
      }
      const uint64_t sum = static_cast<uint64_t>(inv) + carry;
      mag[i] = static_cast<uint32_t>(sum & 0xFFFF'FFFFULL);
      carry = sum >> 32u;
    }
  }
  while (!mag.empty() && mag.back() == 0u) {
    mag.pop_back();
  }
  if (mag.empty()) {
    return "0";
  }
  constexpr uint32_t kChunkBase = 1'000'000'000u;
  std::vector<uint32_t> chunks;
  while (!mag.empty()) {
    uint64_t rem = 0;
    for (size_t i = mag.size(); i-- > 0u;) {
      const uint64_t cur = (rem << 32u) | static_cast<uint64_t>(mag[i]);
      mag[i] = static_cast<uint32_t>(cur / kChunkBase);
      rem = cur % kChunkBase;
    }
    chunks.push_back(static_cast<uint32_t>(rem));
    while (!mag.empty() && mag.back() == 0u) {
      mag.pop_back();
    }
  }
  std::string out;
  if (negative) {
    out.push_back('-');
  }
  out += std::to_string(chunks.back());
  for (size_t i = chunks.size() - 1u; i-- > 0u;) {
    out += fmt::format("{:09}", chunks[i]);
  }
  return out;
}

std::string FormatAscii(const Logic4& val) {
  const uint32_t nbytes = (val.Width() + 7u) / 8u;
  std::string out;
  out.reserve(nbytes);
  for (uint32_t b = nbytes; b > 0u; --b) {
    uint8_t ch = 0;
    bool has_unknown = false;
    const uint32_t lo = (b - 1u) * 8u;
    for (uint32_t k = 0; k < 8u && (lo + k) < val.Width(); ++k) {
      const Bit4 bit = val.Bit(lo + k);
      if (bit == Bit4::kX || bit == Bit4::kZ) {
        has_unknown = true;
      } else if (bit == Bit4::kOne) {
        ch = static_cast<uint8_t>(ch | (1u << k));
      }
    }
    if (has_unknown) {
      out.push_back('?');
      continue;
    }
    if (ch == 0u && out.empty()) {
      continue;
    }
    if (ch >= 0x20u && ch < 0x7Fu) {
      out.push_back(static_cast<char>(ch));
    } else {
      out.push_back('.');
    }
  }
  return out;
}

}  // namespace

Result<SignalRadix> ParseSignalRadix(std::string_view raw) {
  const std::string low = base::ToLowerAscii(base::TrimAscii(raw));
  if (low.empty() || low == "default" || low == "sv") {
    return SignalRadix::kDefault;
  }
  if (low == "hex" || low == "hexadecimal" || low == "h" || low == "x") {
    return SignalRadix::kHex;
  }
  if (low == "bin" || low == "binary" || low == "b") {
    return SignalRadix::kBin;
  }
  if (low == "oct" || low == "octal" || low == "o") {
    return SignalRadix::kOct;
  }
  if (low == "dec" || low == "decimal" || low == "d") {
    return SignalRadix::kDec;
  }
  if (low == "signed" || low == "s" || low == "sdec") {
    return SignalRadix::kSigned;
  }
  if (low == "unsigned" || low == "u" || low == "udec") {
    return SignalRadix::kUnsigned;
  }
  if (low == "ascii" || low == "a" || low == "str" || low == "string") {
    return SignalRadix::kAscii;
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown radix '{}'", raw)));
}

std::string FormatLogic4Radix(const Logic4& val, SignalRadix radix) {
  switch (radix) {
    case SignalRadix::kDefault:
      return val.FormatCompactSv();
    case SignalRadix::kHex:
      return FormatGroupDigits(val, 4u);
    case SignalRadix::kBin:
      return FormatBinaryDigits(val);
    case SignalRadix::kOct:
      return FormatGroupDigits(val, 3u);
    case SignalRadix::kDec:
      return FormatDecimalArbitrary(val, val.IsSigned());
    case SignalRadix::kSigned:
      return FormatDecimalArbitrary(val, true);
    case SignalRadix::kUnsigned:
      return FormatDecimalArbitrary(val, false);
    case SignalRadix::kAscii:
      return FormatAscii(val);
  }
  return val.FormatCompactSv();
}

Result<uint64_t> ParseSimTimeTicks(std::string_view raw, ir::TimescaleInfo ts) {
  if (raw.find('\0') != std::string_view::npos) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "simulation time contains embedded NUL byte"));
  }
  const std::string_view trimmed = base::TrimAscii(raw);
  if (trimmed.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "empty simulation time"));
  }
  size_t num_end = 0;
  bool seen_dot = false;
  bool seen_digit = false;
  while (num_end < trimmed.size()) {
    const char ch = trimmed[num_end];
    if (std::isdigit(static_cast<unsigned char>(ch)) != 0) {
      seen_digit = true;
      ++num_end;
    } else if (ch == '_') {
      ++num_end;
    } else if (ch == '.' && !seen_dot) {
      seen_dot = true;
      ++num_end;
    } else {
      break;
    }
  }
  if (!seen_digit) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid simulation time '{}'", raw)));
  }
  std::string num_str;
  num_str.reserve(num_end);
  for (size_t i = 0; i < num_end; ++i) {
    if (trimmed[i] != '_') {
      num_str.push_back(trimmed[i]);
    }
  }
  const std::string_view suffix = base::TrimAscii(trimmed.substr(num_end));
  int32_t delta_exp = 0;
  if (!suffix.empty()) {
    const int32_t unit_exp = ParseTimeUnitExp(suffix);
    if (unit_exp > 0) {
      return std::unexpected(Error::Make(
          ErrorCode::kInvalidOption, fmt::format("unknown time unit '{}' in '{}'", suffix, raw)));
    }
    delta_exp = unit_exp - ts.precision_exp;
  }

  if (!seen_dot && delta_exp >= 0) {
    uint64_t val = 0;
    const auto fc = std::from_chars(num_str.data(), num_str.data() + num_str.size(), val, 10);
    if (fc.ec != std::errc{} || fc.ptr != num_str.data() + num_str.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("time literal overflow '{}'", raw)));
    }
    for (int32_t i = 0; i < delta_exp; ++i) {
      if (val > std::numeric_limits<uint64_t>::max() / 10u) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, fmt::format("time literal overflow '{}'", raw)));
      }
      val *= 10u;
    }
    return val;
  }

  char* end = nullptr;
  errno = 0;
  const double mag = std::strtod(num_str.c_str(), &end);
  if (end == num_str.c_str() || *end != '\0' || errno == ERANGE || !std::isfinite(mag) ||
      mag < 0.0) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid simulation time '{}'", raw)));
  }
  const double scaled =
      (delta_exp == 0) ? mag : (mag * std::pow(10.0, static_cast<double>(delta_exp)));
  const double rounded = std::round(scaled);
  constexpr double kTwoPow64 = 18446744073709551616.0;
  if (!std::isfinite(rounded) || rounded < 0.0 || rounded >= kTwoPow64) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("time literal overflow '{}'", raw)));
  }
  return static_cast<uint64_t>(rounded);
}

std::string FormatSimTimeTicks(uint64_t ticks, ir::TimescaleInfo ts) {
  int32_t rem = ts.precision_exp % 3;
  if (rem < 0) {
    rem += 3;
  }
  const int32_t norm_exp = ts.precision_exp - rem;
  const std::string_view suffix = ExpToUnitSuffix(norm_exp);
  if (suffix.empty()) {
    return std::to_string(ticks);
  }
  std::string out = std::to_string(ticks);
  if (ticks != 0u && rem > 0) {
    out.append(static_cast<size_t>(rem), '0');
  }
  out.append(suffix);
  return out;
}

Result<Logic4> ParseSignalValue(std::string_view raw, uint32_t width, bool is_signed) {
  if (raw.find('\0') != std::string_view::npos) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "signal value contains embedded NUL byte"));
  }
  const std::string_view trimmed = base::TrimAscii(raw);
  if (trimmed.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "empty signal value"));
  }
  const uint32_t eff_w = std::max<uint32_t>(1u, width);
  if (trimmed.size() == 2u && trimmed[0] == '\'') {
    const char fill = static_cast<char>(std::tolower(static_cast<unsigned char>(trimmed[1])));
    if (fill == '0') {
      return Logic4::Zero(eff_w, is_signed);
    }
    if (fill == '1') {
      return Logic4::Zero(eff_w, is_signed).BitNot();
    }
    if (fill == 'x') {
      return Logic4::AllX(eff_w, is_signed);
    }
    if (fill == 'z' || fill == '?') {
      return Logic4::AllZ(eff_w, is_signed);
    }
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid SV literal '{}'", trimmed)));
  }
  if (trimmed.find('\'') != std::string_view::npos) {
    auto lv = Logic4::ParseSvLiteral(trimmed);
    if (!lv.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid SV literal '{}'", trimmed)));
    }
    return lv->Resize(eff_w, is_signed);
  }
  if (trimmed == "x" || trimmed == "X") {
    return Logic4::AllX(eff_w, is_signed);
  }
  if (trimmed == "z" || trimmed == "Z") {
    return Logic4::AllZ(eff_w, is_signed);
  }
  if (trimmed.size() >= 2u && trimmed[0] == '0' && (trimmed[1] == 'x' || trimmed[1] == 'X')) {
    const std::string_view hex_part = trimmed.substr(2u);
    std::string cleaned;
    cleaned.reserve(hex_part.size());
    for (const char ch : hex_part) {
      if (ch == '_') {
        continue;
      }
      if (std::isxdigit(static_cast<unsigned char>(ch)) == 0) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid hex value '{}'", trimmed)));
      }
      cleaned.push_back(ch);
    }
    if (cleaned.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid hex value '{}'", trimmed)));
    }
    auto lv = Logic4::ParseSvLiteral(fmt::format("{}'h{}", eff_w, cleaned));
    if (!lv.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid hex value '{}'", trimmed)));
    }
    return lv->Resize(eff_w, is_signed);
  }

  bool neg = false;
  std::string_view dec_part = trimmed;
  if (dec_part.front() == '+' || dec_part.front() == '-') {
    neg = (dec_part.front() == '-');
    dec_part.remove_prefix(1u);
  }
  std::string digits;
  digits.reserve(dec_part.size());
  for (const char ch : dec_part) {
    if (ch == '_') {
      continue;
    }
    if (ch < '0' || ch > '9') {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid value '{}'", trimmed)));
    }
    digits.push_back(ch);
  }
  if (digits.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid value '{}'", trimmed)));
  }
  uint64_t mag64 = 0;
  const auto fc = std::from_chars(digits.data(), digits.data() + digits.size(), mag64, 10);
  if (fc.ec == std::errc{} && fc.ptr == digits.data() + digits.size()) {
    const Logic4 mag_lv = Logic4::FromU64(eff_w, mag64, is_signed);
    return neg ? Logic4::Zero(eff_w, is_signed).Sub(mag_lv) : mag_lv;
  }
  auto mag_lv = Logic4::ParseSvLiteral(fmt::format("{}'d{}", eff_w, digits));
  if (!mag_lv.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid value '{}'", trimmed)));
  }
  const Logic4 sized = mag_lv->Resize(eff_w, is_signed);
  return neg ? Logic4::Zero(eff_w, is_signed).Sub(sized) : sized;
}

}  // namespace svpp::control
