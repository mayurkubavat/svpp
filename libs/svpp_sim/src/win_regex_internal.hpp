// =============================================================================
// win_regex_internal.hpp — Zero-Exception ERE Matcher for Windows UVM DPI
// =============================================================================

/// @file win_regex_internal.hpp
/// @brief Zero-exception extended regular expression matcher used by UVM DPI on Windows hosts.

#pragma once

#include <cstddef>
#include <string_view>

namespace svpp::sim::detail {

inline bool MatchWinRegexAtom(std::string_view pat, size_t& pi, char ch) noexcept {
  if (pi >= pat.size()) {
    return false;
  }
  if (pat[pi] == '\\' && pi + 1u < pat.size()) {
    const char lit = pat[pi + 1u];
    pi += 2u;
    return ch == lit;
  }
  if (pat[pi] == '.') {
    ++pi;
    return true;
  }
  if (pat[pi] == '[') {
    size_t j = pi + 1u;
    bool neg = false;
    if (j < pat.size() && pat[j] == '^') {
      neg = true;
      ++j;
    }
    bool hit = false;
    while (j < pat.size() && pat[j] != ']') {
      if (j + 2u < pat.size() && pat[j + 1u] == '-' && pat[j + 2u] != ']') {
        if (ch >= pat[j] && ch <= pat[j + 2u]) {
          hit = true;
        }
        j += 3u;
      } else {
        if (ch == pat[j]) {
          hit = true;
        }
        ++j;
      }
    }
    if (j < pat.size() && pat[j] == ']') {
      pi = j + 1u;
      return neg ? !hit : hit;
    }
  }
  const char lit = pat[pi++];
  return ch == lit;
}

inline size_t AdvanceWinRegexAtom(std::string_view pat, size_t pi) noexcept {
  if (pi >= pat.size()) {
    return pi;
  }
  if (pat[pi] == '\\' && pi + 1u < pat.size()) {
    return pi + 2u;
  }
  if (pat[pi] == '[') {
    size_t j = pi + 1u;
    if (j < pat.size() && pat[j] == '^') {
      ++j;
    }
    while (j < pat.size() && pat[j] != ']') {
      ++j;
    }
    if (j < pat.size()) {
      return j + 1u;
    }
  }
  return pi + 1u;
}

inline bool MatchWinRegexHere(std::string_view pat, size_t pi, std::string_view str,
                              size_t si) noexcept {
  if (pi == pat.size()) {
    return true;
  }
  if (pat[pi] == '$' && pi + 1u == pat.size()) {
    return si == str.size();
  }
  const size_t next_pi = AdvanceWinRegexAtom(pat, pi);
  const char quant =
      (next_pi < pat.size() && (pat[next_pi] == '*' || pat[next_pi] == '+' || pat[next_pi] == '?'))
          ? pat[next_pi]
          : '\0';
  if (quant != '\0') {
    const size_t after = next_pi + 1u;
    const size_t min_rep = (quant == '+') ? 1u : 0u;
    const size_t max_rep = (quant == '?') ? 1u : (str.size() - si);
    size_t matched = 0u;
    while (matched < max_rep) {
      size_t probe = pi;
      if (!MatchWinRegexAtom(pat, probe, str[si + matched])) {
        break;
      }
      ++matched;
    }
    for (size_t k = matched + 1u; k-- > min_rep;) {
      if (MatchWinRegexHere(pat, after, str, si + k)) {
        return true;
      }
    }
    return false;
  }
  if (si < str.size()) {
    size_t probe = pi;
    if (MatchWinRegexAtom(pat, probe, str[si])) {
      return MatchWinRegexHere(pat, probe, str, si + 1u);
    }
  }
  return false;
}

inline bool MatchWinRegexBranch(std::string_view pat, std::string_view str) noexcept {
  if (!pat.empty() && pat.front() == '^') {
    return MatchWinRegexHere(pat.substr(1u), 0u, str, 0u);
  }
  for (size_t s = 0u; s <= str.size(); ++s) {
    if (MatchWinRegexHere(pat, 0u, str, s)) {
      return true;
    }
  }
  return false;
}

inline bool MatchWinRegex(std::string_view pat, std::string_view str) noexcept {
  size_t start = 0u;
  while (start <= pat.size()) {
    const size_t bar = pat.find('|', start);
    const std::string_view branch =
        (bar == std::string_view::npos) ? pat.substr(start) : pat.substr(start, bar - start);
    if (MatchWinRegexBranch(branch, str)) {
      return true;
    }
    if (bar == std::string_view::npos) {
      break;
    }
    start = bar + 1u;
  }
  return false;
}

}  // namespace svpp::sim::detail
