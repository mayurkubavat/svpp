// =============================================================================
// gls_tfile_hier.cpp — Per-Instance Timing Waiver (`tfile`) & Hier Path Utils
// =============================================================================

#include <fmt/format.h>

#include <cctype>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/ir/gls_timing.hpp"

namespace svpp::ir {

namespace {

[[nodiscard]] std::string ToUpperAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return out;
}

[[nodiscard]] std::string ToLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

}  // namespace

Result<std::vector<TfileRule>> ParseTfileString(std::string_view text) {
  std::vector<TfileRule> rules;
  std::string cleaned;
  cleaned.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '/' && i + 1u < text.size() && text[i + 1u] == '/') {
      while (i < text.size() && text[i] != '\n') {
        ++i;
      }
    } else if (text[i] == '#') {
      while (i < text.size() && text[i] != '\n') {
        ++i;
      }
    } else if (text[i] == '/' && i + 1u < text.size() && text[i + 1u] == '*') {
      i += 2u;
      while (i + 1u < text.size() && !(text[i] == '*' && text[i + 1u] == '/')) {
        if (text[i] == '\n') {
          cleaned.push_back('\n');
        }
        ++i;
      }
      if (i + 1u < text.size()) {
        i += 2u;
      }
    } else {
      cleaned.push_back(text[i++]);
    }
  }

  auto parse_action = [](std::string_view act) -> std::optional<TfileAction> {
    const std::string low = ToLowerAscii(act);
    if (low == "tcheck_off" || low == "disable_tcheck" || low == "off") {
      return TfileAction::kTcheckOff;
    }
    if (low == "no_notifier" || low == "nonotifier" || low == "suppress_notifier") {
      return TfileAction::kNoNotifier;
    }
    if (low == "tcheck_on" || low == "enable_tcheck" || low == "on") {
      return TfileAction::kTcheckOn;
    }
    return std::nullopt;
  };

  struct Tok {
    std::string text;
    uint32_t line = 1;
  };
  std::vector<Tok> toks;
  uint32_t line = 1;
  for (size_t i = 0; i < cleaned.size();) {
    const char c = cleaned[i];
    if (c == '\n') {
      ++line;
      ++i;
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
      continue;
    }
    if (c == '{' || c == '}' || c == ';') {
      toks.push_back(Tok{.text = std::string(1, c), .line = line});
      ++i;
      continue;
    }
    std::string word;
    while (i < cleaned.size() && !std::isspace(static_cast<unsigned char>(cleaned[i])) &&
           cleaned[i] != '{' && cleaned[i] != '}' && cleaned[i] != ';') {
      word.push_back(cleaned[i++]);
    }
    if (!word.empty()) {
      toks.push_back(Tok{.text = std::move(word), .line = line});
    }
  }

  for (size_t i = 0; i < toks.size();) {
    const std::string kw = ToUpperAscii(toks[i].text);
    const uint32_t ln = toks[i].line;
    if (kw == "PATH" || kw == "INSTANCE" || kw == "MODULE") {
      const TfileTargetKind tk =
          (kw == "MODULE") ? TfileTargetKind::kModuleName : TfileTargetKind::kInstancePath;
      ++i;
      if (i >= toks.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, fmt::format("tfile line {}: missing pattern", ln)));
      }
      std::string pat = toks[i++].text;
      if (i < toks.size() && toks[i].text == "{") {
        ++i;
        while (i < toks.size() && toks[i].text != "}") {
          if (toks[i].text == ";") {
            ++i;
            continue;
          }
          const auto act = parse_action(toks[i].text);
          if (act.has_value()) {
            rules.push_back(
                TfileRule{.target_kind = tk, .pattern = pat, .action = *act, .line = toks[i].line});
          }
          ++i;
        }
        if (i < toks.size() && toks[i].text == "}") {
          ++i;
        }
      } else if (i < toks.size()) {
        const auto act = parse_action(toks[i].text);
        if (!act.has_value()) {
          return std::unexpected(Error::Make(
              ErrorCode::kCompile, fmt::format("tfile line {}: unknown waiver action '{}'",
                                               toks[i].line, toks[i].text)));
        }
        rules.push_back(
            TfileRule{.target_kind = tk, .pattern = std::move(pat), .action = *act, .line = ln});
        ++i;
        if (i < toks.size() && toks[i].text == ";") {
          ++i;
        }
      }
    } else {
      ++i;
    }
  }
  return rules;
}

Result<std::vector<TfileRule>> ParseTfileFile(const std::filesystem::path& path) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to open timing waiver file '{}'", path.string())));
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return ParseTfileString(oss.str());
}

std::string UnescapeIdent(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 1u < raw.size()) {
      out.push_back(raw[++i]);
    } else if (raw[i] != '\\') {
      out.push_back(raw[i]);
    }
  }
  return out;
}

std::vector<std::string> SplitHierPath(std::string_view path, char divider) {
  std::vector<std::string> segs;
  if (path.empty()) {
    return segs;
  }
  std::string cur;
  for (size_t i = 0; i < path.size(); ++i) {
    const char c = path[i];
    if (c == '\\' && i + 1u < path.size()) {
      cur.push_back(path[++i]);
      continue;
    }
    if (c == divider) {
      if (!cur.empty()) {
        segs.push_back(std::move(cur));
        cur.clear();
      }
      continue;
    }
    cur.push_back(c);
  }
  if (!cur.empty()) {
    segs.push_back(std::move(cur));
  }
  return segs;
}

bool GlobMatchHier(std::string_view pattern, std::string_view text) noexcept {
  size_t pi = 0;
  size_t ti = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;
  while (ti < text.size()) {
    if (pi < pattern.size() && (pattern[pi] == '?' || pattern[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (pi < pattern.size() && pattern[pi] == '*') {
      star_p = pi++;
      star_t = ti;
    } else if (star_p != std::string_view::npos) {
      pi = star_p + 1u;
      ti = ++star_t;
    } else {
      return false;
    }
  }
  while (pi < pattern.size() && pattern[pi] == '*') {
    ++pi;
  }
  return pi == pattern.size();
}

}  // namespace svpp::ir
