/// @file kernel_scan.cpp
/// @brief IEEE 1800-2023 §21.3.4.3 `$sscanf`/`$fscanf` formatted input scanner.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <istream>
#include <streambuf>

#include "kernel_internal.hpp"

namespace svpp::sim {
namespace {

// Overlay the one-byte pushback slot without modifying the file or advancing
// its position on lookahead. Leave a mismatching character available to reads.
class ScanBuffer final : public std::streambuf {
 public:
  ScanBuffer(std::streambuf* file, std::optional<unsigned char>& pushed)
      : file_(file), pushed_(pushed) {}

 protected:
  int_type underflow() override { return pushed_ ? *pushed_ : file_->sgetc(); }
  int_type uflow() override {
    if (!pushed_)
      return file_->sbumpc();
    const auto ch = *pushed_;
    pushed_.reset();
    return ch;
  }

 private:
  std::streambuf* file_;
  std::optional<unsigned char>& pushed_;
};

// A field width is a maximum and can be arbitrarily large. Never reserve that
// many bytes. Retain only the low bytes of a packed destination, or fail
// without committing the conversion if a dynamic token exceeds the bound.
constexpr size_t kMaxScanBytes = 1'048'576u;

bool ReadToken(std::istream& input, size_t limit, size_t keep, char spec, std::string& token) {
  size_t used = 0;
  size_t start = 0;
  while (used < limit && input.peek() != std::char_traits<char>::eof()) {
    const auto c = static_cast<unsigned char>(input.peek());
    const bool separator = spec != 's' && c == '_';
    if (spec == 's') {
      if (std::isspace(c) != 0)
        break;
    } else if (!separator && c != 'x' && c != 'X' && c != 'z' && c != 'Z' && c != '?') {
      if (spec == 'h' ? std::isxdigit(c) == 0 : (c < '0' || c > (spec == 'o' ? '7' : '1')))
        break;
    }
    if (!separator) {
      if (token.size() < keep) {
        if (token.size() == kMaxScanBytes)
          return false;
        token.push_back(static_cast<char>(c));
      } else if (keep) {
        token[start] = static_cast<char>(c);
        start = (start + 1) % keep;
      }
    }
    (void)input.get();
    ++used;
  }
  std::ranges::rotate(token, token.begin() + static_cast<std::ptrdiff_t>(start));
  return !token.empty() || (keep == 0 && used != 0);
}

Logic4 PackToken(std::string_view token, uint32_t width, bool sign) {
  std::vector<uint32_t> words(WordCount(width));
  for (size_t i = 0; i < token.size(); ++i) {
    const auto ch = static_cast<uint8_t>(token[token.size() - 1 - i]);
    words[i / 4u] |= static_cast<uint32_t>(ch) << (8u * (i % 4u));
  }
  return Logic4::FromPlanes(width, sign, std::move(words), std::vector<uint32_t>(WordCount(width)));
}

std::optional<Logic4> ReadDecimal(std::istream& input, size_t limit, uint32_t width, bool sign) {
  bool negative = false;
  if (input.peek() == '-' || input.peek() == '+') {
    negative = input.get() == '-';
    --limit;
  }
  if (limit == 0)
    return std::nullopt;
  const int first = std::tolower(input.peek());
  if (first == 'x' || first == 'z' || first == '?') {
    (void)input.get();
    return first == 'x' ? Logic4::AllX(width, sign) : Logic4::AllZ(width, sign);
  }
  // Accumulate modulo the destination width, including values beyond 64 bits.
  std::vector<uint32_t> words(WordCount(width));
  size_t active = 1;
  bool digits = false;
  for (size_t i = 0; i < limit; ++i) {
    const int c = input.peek();
    if (c == '_') {
      (void)input.get();
      continue;
    }
    if (c < '0' || c > '9')
      break;
    digits = true;
    (void)input.get();
    auto carry = static_cast<uint64_t>(c - '0');
    for (size_t j = 0; j < active; ++j) {
      carry += static_cast<uint64_t>(words[j]) * 10u;
      words[j] = static_cast<uint32_t>(carry);
      carry >>= 32u;
    }
    if (carry && active < words.size())
      words[active++] = static_cast<uint32_t>(carry);
  }
  if (!digits)
    return std::nullopt;
  if (negative) {
    uint64_t carry = 1;
    for (auto& word : words) {
      const uint32_t inv = ~word;
      carry += inv;
      word = static_cast<uint32_t>(carry);
      carry >>= 32u;
    }
  }
  return Logic4::FromPlanes(width, sign, std::move(words), std::vector<uint32_t>(WordCount(width)));
}

}  // namespace

int32_t Kernel::Impl::ExecFscanfImpl(const ir::SimDesign& design, int32_t fd,
                                     std::string_view fmt_str,
                                     const std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                                     size_t lval_offset, std::vector<Logic4>& target_locs,
                                     uint64_t now) {
  const auto u = static_cast<uint32_t>(fd);
  if ((u & 0x8000'0000u) == 0u) {
    return -1;
  }
  const auto fit = open_files.find(u);
  if (fit == open_files.end() || !fit->second->stream.is_open()) {
    return -1;
  }
  if (!fit->second->readable) {
    fit->second->last_error = -1;
    fit->second->last_error_msg = "file descriptor not open for reading";
    return -1;
  }
  ScanBuffer buffer(fit->second->stream.rdbuf(), fit->second->pushed);
  std::istream input(&buffer);
  return ExecScan(design, input, fmt_str, out_lvals, lval_offset, target_locs, now);
}

int32_t Kernel::Impl::ExecScan(const ir::SimDesign& design, std::istream& input,
                               std::string_view fmt_str,
                               const std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                               size_t lval_offset, std::vector<Logic4>& target_locs, uint64_t now) {
  int32_t matched = 0;
  size_t arg_idx = lval_offset;
  bool converted = false;
  for (size_t i = 0; i < fmt_str.size(); ++i) {
    const char ch = fmt_str[i];
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      input >> std::ws;
      continue;
    }
    if (ch != '%' || (i + 1 < fmt_str.size() && fmt_str[i + 1] == '%')) {
      if (ch == '%')
        ++i;
      if (input.peek() == std::char_traits<char>::eof())
        return converted ? matched : -1;
      if (input.peek() != static_cast<unsigned char>(ch))
        break;
      (void)input.get();
      continue;
    }
    ++i;
    const bool skip = i < fmt_str.size() && fmt_str[i] == '*';
    if (skip)
      ++i;
    size_t limit = 0;
    while (i < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[i])) != 0) {
      limit = std::min<size_t>(limit, UINT32_MAX) * 10u + static_cast<size_t>(fmt_str[i++] - '0');
    }
    if (!limit)
      limit = SIZE_MAX;
    if (i == fmt_str.size() || (!skip && arg_idx >= out_lvals.size()))
      break;
    char spec = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt_str[i])));
    if (spec == 'x')
      spec = 'h';
    // Unformatted %u/%z require raw binary transfer, never decimal parsing.
    if (std::string_view("csdbohfeg").find(spec) == std::string_view::npos)
      break;
    if (spec != 'c')
      input >> std::ws;
    if (input.peek() == std::char_traits<char>::eof())
      return converted ? matched : -1;
    const ir::IrLvalue* dst = nullptr;
    if (!skip) {
      const auto& target = out_lvals[arg_idx];
      if (!target)
        break;
      dst = &*target;
    }
    const uint32_t width = dst ? dst->width : 32u;
    if (width == 0)
      break;
    const bool sign = dst && dst->is_signed;
    const bool native = dst && dst->hvl_kind == ir::HvlKind::kString;
    std::optional<Logic4> parsed;
    std::string tok;
    if (spec == 'f' || spec == 'e' || spec == 'g') {
      size_t used = 0;
      while (used < limit && input.peek() != std::char_traits<char>::eof()) {
        const auto c = static_cast<unsigned char>(input.peek());
        if (std::isspace(c) != 0)
          break;
        if (c != '_')
          tok.push_back(static_cast<char>(c));
        (void)input.get();
        ++used;
      }
      char* end = nullptr;
      const double dv = std::strtod(tok.c_str(), &end);
      if (tok.empty() || end == tok.c_str())
        break;
      parsed = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
    } else if (spec == 'c') {
      parsed = Logic4::FromU64(width, static_cast<unsigned char>(input.get()), sign);
    } else if (spec == 'd') {
      parsed = ReadDecimal(input, limit, width, sign);
    } else if (spec == 's') {
      const size_t bytes = (static_cast<size_t>(width) + 7u) / 8u;
      if (!ReadToken(input, limit, skip ? 0u : native ? SIZE_MAX : bytes, spec, tok))
        break;
      parsed = native || skip ? Logic4::Zero(width) : PackToken(tok, width, sign);
    } else {
      const size_t bits = spec == 'h' ? 4u : spec == 'o' ? 3u : 1u;
      const size_t keep = (static_cast<size_t>(width) + bits - 1u) / bits;
      if (!ReadToken(input, limit, keep, spec, tok))
        break;
      parsed = Logic4::ParseSvLiteral(fmt::format("{}'{}{}{}", width, sign ? "s" : "", spec, tok));
    }
    if (!parsed)
      break;
    converted = true;
    if (dst && mut_state_for_calls_) {
      if (!dst->four_state && !parsed->IsKnown())
        *parsed = parsed->ToTwoState();
      CommitBlockingLvalue(
          design, *mut_state_for_calls_, *dst, *parsed, target_locs, now, current_proc_,
          spec == 's' && native ? std::optional<std::string_view>(tok) : std::nullopt);
      ++matched;
      ++arg_idx;
    }
  }
  return matched;
}

}  // namespace svpp::sim
