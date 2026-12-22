// =============================================================================
// svpp/base/text_util.hpp — Layer-0 ASCII Text, Escaping, and FNV-1a Helpers
// =============================================================================

/// @file text_util.hpp
/// @brief Shared Layer-0 ASCII case conversion, trimming, JSON/XML escaping,
///        and 64-bit FNV-1a hashing utilities for `svpp_base` and higher layers.

#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace svpp::base {

/// Standard 64-bit FNV-1a offset basis (`0xcbf29ce484222325ULL`).
inline constexpr uint64_t kFnv1a64OffsetBasis = 14695981039346656037ULL;

/// Standard 64-bit FNV-1a prime (`0x00000100000001b3ULL`).
inline constexpr uint64_t kFnv1a64Prime = 1099511628211ULL;

/// @brief Converts ASCII uppercase characters (`A`-`Z`) in @p text to lowercase.
/// @param text Input string view.
/// @return Copy of @p text with ASCII uppercase letters folded to lowercase.
[[nodiscard]] inline std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    if (ch >= 'A' && ch <= 'Z') {
      out.push_back(static_cast<char>(ch - 'A' + 'a'));
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

/// @brief Converts ASCII lowercase characters (`a`-`z`) in @p text to uppercase.
/// @param text Input string view.
/// @return Copy of @p text with ASCII lowercase letters folded to uppercase.
[[nodiscard]] inline std::string ToUpperAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    if (ch >= 'a' && ch <= 'z') {
      out.push_back(static_cast<char>(ch - 'a' + 'A'));
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

/// @brief Trims leading and trailing ASCII whitespace (` `, `\t`, `\r`, `\n`, `\v`, `\f`).
/// @param text Input string view.
/// @return Subview of @p text without leading or trailing ASCII whitespace.
[[nodiscard]] inline std::string_view TrimAscii(std::string_view text) noexcept {
  constexpr std::string_view kWhitespace = " \t\r\n\v\f";
  const size_t first = text.find_first_not_of(kWhitespace);
  if (first == std::string_view::npos) {
    return {};
  }
  const size_t last = text.find_last_not_of(kWhitespace);
  return {text.data() + first, last - first + 1u};
}

/// @brief Escapes @p text as a JSON string body per RFC 8259 §7.
///
/// Escapes quotes, backslashes, standard whitespace escapes (`\b`, `\f`, `\n`,
/// `\r`, `\t`), and all remaining control characters `< 0x20` as `\u00XX`.
///
/// @param text Raw UTF-8 / ASCII string view.
/// @return Escaped JSON string content without surrounding double quotes.
[[nodiscard]] inline std::string EscapeJson(std::string_view text) {
  static constexpr std::array<char, 16> kHexDigits = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                      '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string out;
  out.reserve(text.size() + 8u);
  for (const char ch : text) {
    const auto byte = static_cast<unsigned char>(ch);
    switch (byte) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (byte < 0x20u) {
          const auto ubyte = static_cast<unsigned int>(byte);
          out.append("\\u00");
          out.push_back(kHexDigits[static_cast<size_t>((ubyte >> 4u) & 0x0Fu)]);
          out.push_back(kHexDigits[static_cast<size_t>(ubyte & 0x0Fu)]);
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  return out;
}

/// @brief Escapes XML 1.0 special characters (`&`, `<`, `>`, `"`, `'`).
/// @param text Raw input string view.
/// @return Escaped XML-safe string.
[[nodiscard]] inline std::string EscapeXml(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8u);
  for (const char ch : text) {
    switch (ch) {
      case '&':
        out.append("&amp;");
        break;
      case '<':
        out.append("&lt;");
        break;
      case '>':
        out.append("&gt;");
        break;
      case '"':
        out.append("&quot;");
        break;
      case '\'':
        out.append("&apos;");
        break;
      default:
        out.push_back(ch);
        break;
    }
  }
  return out;
}

/// @brief Computes a 64-bit FNV-1a hash over a byte span.
/// @param bytes Contiguous byte sequence to hash.
/// @param seed Initial FNV-1a state (defaults to `kFnv1a64OffsetBasis`).
/// @return Resulting 64-bit FNV-1a digest.
[[nodiscard]] inline uint64_t Fnv1a64(std::span<const uint8_t> bytes,
                                      uint64_t seed = kFnv1a64OffsetBasis) noexcept {
  uint64_t hash = seed;
  for (const uint8_t b : bytes) {
    hash ^= static_cast<uint64_t>(b);
    hash *= kFnv1a64Prime;
  }
  return hash;
}

/// @brief Computes a 64-bit FNV-1a hash over a character string view.
/// @param text Input string view to hash.
/// @param seed Initial FNV-1a state (defaults to `kFnv1a64OffsetBasis`).
/// @return Resulting 64-bit FNV-1a digest.
[[nodiscard]] inline uint64_t Fnv1a64(std::string_view text,
                                      uint64_t seed = kFnv1a64OffsetBasis) noexcept {
  uint64_t hash = seed;
  for (const char ch : text) {
    hash ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
    hash *= kFnv1a64Prime;
  }
  return hash;
}

}  // namespace svpp::base
