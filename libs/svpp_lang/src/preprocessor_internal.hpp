// =============================================================================
// libs/svpp_lang/src/preprocessor_internal.hpp — Internal Preprocessor Helpers
// =============================================================================

#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

#include "svpp/base/error.hpp"
#include "svpp/lang/preprocessor.hpp"

namespace svpp::lang::pp_detail {

inline bool IsIdentStart(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalpha(uc) != 0 || c == '_';
}

inline bool IsIdentCont(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_' || c == '$';
}

inline void SkipSpacesNoNewline(std::string_view s, size_t& pos) noexcept {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r')) {
    ++pos;
  }
}

inline std::string_view Trim(std::string_view sv) noexcept {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
    sv.remove_suffix(1);
  }
  return sv;
}

std::string ReadLogicalLine(std::string_view s, size_t& pos);
Result<int32_t> ParseTimeUnitSpec(std::string_view spec, SourceLoc loc);

}  // namespace svpp::lang::pp_detail
