/// @file dev_mcp_rung_6_anon.cpp
/// @brief Rung 6 deterministic lexer-guided SystemVerilog anonymizer with leak gate and
///        optional GTest snippet emission (`svdev_anonymize_sv`, `libs/svpp_dev_mcp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "dev_mcp_internal.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::dev_mcp {

namespace {

constexpr std::array<std::string_view, 14> kUnixPathRoots = {
    "/users/", "/home/", "/data/", "/tmp/",  "/opt/",  "/var/",     "/etc/",
    "/mnt/",   "/proj/", "/work/", "/root/", "/srv/",  "/private/", "/volumes/",
};

constexpr std::array<std::string_view, 15> kHostTlds = {
    ".corp", ".internal", ".local", ".localdomain", ".intranet", ".lan", ".com", ".net",
    ".org",  ".io",       ".dev",   ".edu",         ".gov",      ".mil", ".cloud",
};

bool IsAlpha(char c) noexcept { return std::isalpha(static_cast<unsigned char>(c)) != 0; }
bool IsDigit(char c) noexcept { return std::isdigit(static_cast<unsigned char>(c)) != 0; }
bool IsAlnum(char c) noexcept { return std::isalnum(static_cast<unsigned char>(c)) != 0; }

bool IsArgCarryingDirective(std::string_view dir) noexcept {
  return dir == "`default_nettype" || dir == "`unconnected_drive" || dir == "`timescale";
}

bool IsStandardDirective(std::string_view dir) noexcept {
  static const std::unordered_set<std::string_view> kStdDirs = {
      "`define", "`undef", "`undefineall", "`ifdef", "`ifndef", "`elsif", "`else", "`endif",
      "`include", "`timescale", "`default_nettype", "`celldefine", "`endcelldefine", "`resetall",
      "`line", "`pragma", "`begin_keywords", "`end_keywords", "`unconnected_drive",
      "`nounconnected_drive", "`__FILE__", "`__LINE__", "`\"", "``", "`default_decay_time",
      "`default_trireg_strength", "`delay_mode_distributed", "`delay_mode_path",
      "`delay_mode_unit", "`delay_mode_zero",
  };
  return kStdDirs.contains(dir);
}

bool IsDirectiveArgPreserved(std::string_view active_dir, std::string_view ident) noexcept {
  if (active_dir == "`default_nettype") {
    static const std::unordered_set<std::string_view> kNettypes = {
        "none", "wire", "tri", "tri0", "tri1", "wand", "triand",
        "wor", "trior", "trireg", "uwire", "pull0", "pull1",
    };
    return kNettypes.contains(ident);
  }
  if (active_dir == "`unconnected_drive") {
    return ident == "pull0" || ident == "pull1";
  }
  if (active_dir == "`timescale") {
    return ident == "s" || ident == "ms" || ident == "us" || ident == "ns" || ident == "ps" ||
           ident == "fs";
  }
  return false;
}

bool IsPreservedIdentifier(std::string_view ident) noexcept {
  if (ident.starts_with("uvm_") || ident.starts_with("UVM_")) {
    return true;
  }
  static const std::unordered_set<std::string_view> kPreserved = {
      "std", "semaphore", "mailbox", "process", "randomize", "pre_randomize", "post_randomize",
      "size", "push_back", "push_front", "pop_back", "pop_front", "delete", "insert", "exists",
      "first", "last", "next", "prev", "num", "name", "len", "substr", "toupper", "tolower",
      "atoi", "atohex", "itoa", "find", "sum", "min", "max", "sort", "rsort", "reverse",
      "shuffle", "sample", "get_coverage", "get_inst_coverage", "start", "stop",
      "constraint_mode", "rand_mode", "triggered", "status", "kill", "suspend", "resume", "await",
      "self", "get", "put", "try_get", "try_put", "peek", "try_peek", "srandom", "cast", "pack",
      "unpack", "print", "copy", "clone", "compare", "create", "type_id", "run_test",
      "raise_objection", "drop_objection", "ns", "ps", "fs", "us", "ms", "s", "step", "timeunit",
      "timeprecision", "bind", "checker", "endchecker", "config", "endconfig", "design",
      "liblist", "instance", "cell", "use", "soft", "dist", "solve", "before", "bins",
      "ignore_bins", "illegal_bins", "binsof", "intersect", "option", "type_option", "expect",
      "restrict", "strong", "weak", "nexttime", "s_nexttime", "s_always", "eventually",
      "s_eventually", "until", "s_until", "until_with", "s_until_with", "implies", "throughout",
      "within", "accept_on", "reject_on", "sync_accept_on", "sync_reject_on", "let", "nettype",
      "interconnect", "alias", "specparam", "specify", "endspecify", "primitive", "endprimitive",
      "table", "endtable", "defparam",
  };
  return kPreserved.contains(ident);
}

bool IsInsideRedactedTag(std::string_view s, size_t pos, size_t len) noexcept {
  const size_t open = s.rfind('<', pos);
  if (open == std::string_view::npos) {
    return false;
  }
  const size_t close = s.find('>', open);
  return close != std::string_view::npos && close >= pos + len &&
         s.substr(open, close - open + 1u).starts_with("<redacted");
}

size_t ScanPathEnd(std::string_view s, size_t start, bool sv_escaped) noexcept {
  size_t end = start;
  while (end < s.size()) {
    const char c = s[end];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"' || c == '\'' || c == ',' ||
        c == ')' || c == ']' || c == '}' || c == ';' || c == '<' || c == '>') {
      break;
    }
    if (sv_escaped && c == '\\') {
      if (end + 1u >= s.size()) {
        break;
      }
      const char next = s[end + 1u];
      if (next == '"' || next == 'n' || next == 't' || next == 'r' || next == 'v' ||
          next == 'f' || next == 'a') {
        break;
      }
      end += (next == '\\') ? 2u : 1u;
      continue;
    }
    ++end;
  }
  return end;
}

bool TryMatchGenericUnixPath(std::string_view s, size_t pos, bool sv_escaped,
                             size_t& end_out) noexcept {
  if (pos >= s.size() || s[pos] != '/' ||
      (pos > 0u &&
       (IsAlnum(s[pos - 1u]) || s[pos - 1u] == '_' || s[pos - 1u] == '/' || s[pos - 1u] == '.'))) {
    return false;
  }
  auto is_seg = [](char c) noexcept { return IsAlnum(c) || c == '_' || c == '.' || c == '-'; };
  size_t p = pos + 1u;
  size_t seg1 = 0;
  bool has_alpha = false;
  while (p < s.size() && is_seg(s[p])) {
    has_alpha = has_alpha || IsAlpha(s[p]);
    ++seg1;
    ++p;
  }
  if (seg1 < 2u || !has_alpha || p >= s.size() || s[p] != '/') {
    return false;
  }
  ++p;
  const size_t s2 = p;
  while (p < s.size() && is_seg(s[p])) {
    ++p;
  }
  if (p == s2) {
    return false;
  }
  end_out = ScanPathEnd(s, pos, sv_escaped);
  return end_out > pos + 3u;
}

bool TryMatchWinOrUncPath(std::string_view s, size_t pos, bool sv_escaped,
                          size_t& end_out) noexcept {
  if (pos + 2u < s.size() && IsAlpha(s[pos]) && s[pos + 1u] == ':' &&
      (s[pos + 2u] == '\\' || s[pos + 2u] == '/') &&
      (pos == 0u || (!IsAlnum(s[pos - 1u]) && s[pos - 1u] != '_'))) {
    end_out = ScanPathEnd(s, pos, sv_escaped);
    return end_out >= pos + 3u;
  }
  if (pos + 4u < s.size() && s[pos] == '\\' && s[pos + 1u] == '\\' &&
      (pos == 0u || s[pos - 1u] != '\\')) {
    size_t p = pos + 2u + ((pos + 3u < s.size() && s[pos + 2u] == '\\' && s[pos + 3u] == '\\')
                               ? 2u
                               : 0u);
    auto is_hc = [](char c) noexcept { return IsAlnum(c) || c == '.' || c == '-' || c == '_'; };
    const size_t h0 = p;
    while (p < s.size() && is_hc(s[p])) ++p;
    if (p == h0 || p >= s.size() || s[p] != '\\') {
      return false;
    }
    p += (p + 1u < s.size() && s[p + 1u] == '\\') ? 2u : 1u;
    const size_t s0 = p;
    while (p < s.size() && is_hc(s[p])) ++p;
    if (p > s0) {
      end_out = ScanPathEnd(s, pos, sv_escaped);
      return end_out > s0;
    }
  }
  return false;
}

bool TryMatchEmailAt(std::string_view s, size_t at, size_t& l_out, size_t& r_out) noexcept {
  if (at == 0u || at + 3u >= s.size() || s[at] != '@') {
    return false;
  }
  size_t l = at;
  bool local_alnum = false;
  while (l > 0u && (IsAlnum(s[l - 1u]) || s[l - 1u] == '.' || s[l - 1u] == '_' ||
                    s[l - 1u] == '-' || s[l - 1u] == '%' || s[l - 1u] == '+')) {
    local_alnum = local_alnum || IsAlnum(s[l - 1u]);
    --l;
  }
  if (l == at || !local_alnum) {
    return false;
  }
  size_t r = at + 1u;
  size_t last_dot = std::string_view::npos;
  size_t label_len = 0;
  while (r < s.size() && (IsAlnum(s[r]) || s[r] == '.' || s[r] == '-')) {
    if (s[r] == '.') {
      if (label_len == 0u) break;
      last_dot = r;
      label_len = 0;
    } else {
      ++label_len;
    }
    ++r;
  }
  if (last_dot == std::string_view::npos || label_len < 2u) {
    return false;
  }
  for (size_t k = last_dot + 1u; k < r; ++k) {
    if (!IsAlpha(s[k])) return false;
  }
  l_out = l;
  r_out = r;
  return true;
}

bool TryMatchIpv4At(std::string_view s, size_t pos, size_t& end_out) noexcept {
  if (pos >= s.size() || !IsDigit(s[pos]) ||
      (pos > 0u && (IsAlnum(s[pos - 1u]) || s[pos - 1u] == '_' || s[pos - 1u] == '.'))) {
    return false;
  }
  size_t p = pos;
  for (int oct = 0; oct < 4; ++oct) {
    if (oct > 0) {
      if (p >= s.size() || s[p] != '.') return false;
      ++p;
    }
    uint32_t val = 0;
    size_t digits = 0;
    while (p < s.size() && IsDigit(s[p]) && digits < 4u) {
      val = val * 10u + static_cast<uint32_t>(s[p] - '0');
      ++p;
      ++digits;
    }
    if (digits == 0u || digits > 3u || val > 255u) return false;
  }
  if (p < s.size() && (IsAlnum(s[p]) || s[p] == '_' || s[p] == '.')) {
    return false;
  }
  end_out = p;
  return true;
}

bool TryMatchHostTld(std::string_view s, std::string_view low_s, size_t start_pos, size_t& l_out,
                     size_t& r_out) noexcept {
  auto is_bound = [](char c) noexcept { return !IsAlnum(c) && c != '_' && c != '-'; };
  size_t best_l = std::string_view::npos;
  size_t best_r = 0;
  for (const std::string_view tld : kHostTlds) {
    for (size_t pos = start_pos; (pos = low_s.find(tld, pos)) != std::string_view::npos; ++pos) {
      const size_t tld_end = pos + tld.size();
      if (pos == 0u || !IsAlnum(s[pos - 1u]) ||
          (tld_end < s.size() && !is_bound(s[tld_end]))) {
        continue;
      }
      size_t l = pos;
      bool has_alpha = false;
      while (l > 0u && (IsAlnum(s[l - 1u]) || s[l - 1u] == '.' || s[l - 1u] == '-')) {
        --l;
        if (IsAlpha(s[l])) has_alpha = true;
      }
      while (l < pos && (s[l] == '.' || s[l] == '-')) ++l;
      if (l >= pos || !has_alpha || IsInsideRedactedTag(s, l, tld_end - l)) {
        continue;
      }
      size_t r = tld_end;
      for (bool ext = true; ext && r < s.size() && s[r] == '.';) {
        ext = false;
        for (const std::string_view t2 : kHostTlds) {
          if (low_s.substr(r).starts_with(t2) &&
              (r + t2.size() == s.size() || is_bound(s[r + t2.size()]))) {
            r += t2.size();
            ext = true;
            break;
          }
        }
      }
      if (l < best_l || (l == best_l && r > best_r)) {
        best_l = l;
        best_r = r;
      }
    }
  }
  if (best_l == std::string_view::npos) return false;
  l_out = best_l;
  r_out = best_r;
  return true;
}

size_t FindSegmentMatchCI(std::string_view text, std::string_view low_text,
                          std::string_view low_needle, size_t start,
                          bool skip_redacted) noexcept {
  if (low_needle.empty()) return std::string_view::npos;
  for (size_t pos = start; (pos = low_text.find(low_needle, pos)) != std::string_view::npos;
       ++pos) {
    const bool left_ok = (pos == 0u || !IsAlnum(low_text[pos - 1u]));
    const bool right_ok = (pos + low_needle.size() >= low_text.size() ||
                           !IsAlnum(low_text[pos + low_needle.size()]));
    if (left_ok && right_ok &&
        (!skip_redacted || !IsInsideRedactedTag(text, pos, low_needle.size()))) {
      return pos;
    }
  }
  return std::string_view::npos;
}

std::string ScrubStringLiteral(std::string_view raw, const std::vector<std::string>& denylist,
                               const std::vector<std::string>& sorted_user_idents,
                               bool is_triple_quoted) {
  std::string_view quote = "\"";
  std::string_view inner = raw;
  if (is_triple_quoted && raw.size() >= 6u && raw.starts_with("\"\"\"") &&
      raw.ends_with("\"\"\"")) {
    quote = "\"\"\"";
    inner = raw.substr(3u, raw.size() - 6u);
  } else if (raw.size() >= 2u && raw.front() == '"' && raw.back() == '"') {
    inner = raw.substr(1u, raw.size() - 2u);
  }
  const bool sv_esc = !is_triple_quoted;
  std::string out(inner);

  // 1. Windows drive/UNC paths first (prevents partial `/users/` hits inside `C:/Users/`).
  for (size_t pos = 0; pos < out.size();) {
    if (size_t end = 0; TryMatchWinOrUncPath(out, pos, sv_esc, end)) {
      out.replace(pos, end - pos, "<redacted_path>");
      pos += 15u;
    } else {
      ++pos;
    }
  }
  // 2. Known Unix roots (case-insensitive) and generic rooted Unix paths.
  for (const std::string_view root : kUnixPathRoots) {
    for (size_t pos = 0; pos < out.size();) {
      const size_t hit = base::ToLowerAscii(out).find(root, pos);
      if (hit == std::string::npos) break;
      out.replace(hit, ScanPathEnd(out, hit, sv_esc) - hit, "<redacted_path>");
      pos = hit + 15u;
    }
  }
  for (size_t pos = 0; pos < out.size();) {
    if (size_t end = 0; TryMatchGenericUnixPath(out, pos, sv_esc, end)) {
      out.replace(pos, end - pos, "<redacted_path>");
      pos += 15u;
    } else {
      ++pos;
    }
  }
  // 3. Emails, hostnames/FQDNs, and IPv4 addresses.
  for (size_t at = 0; (at = out.find('@', at)) != std::string::npos;) {
    if (size_t l = 0, r = 0; TryMatchEmailAt(out, at, l, r)) {
      out.replace(l, r - l, "<redacted_email>");
      at = l + 16u;
    } else {
      ++at;
    }
  }
  for (size_t pos = 0; pos < out.size();) {
    const std::string low = base::ToLowerAscii(out);
    size_t l = 0, r = 0;
    if (!TryMatchHostTld(out, low, pos, l, r)) break;
    out.replace(l, r - l, "<redacted_host>");
    pos = l + 15u;
  }
  for (size_t pos = 0; pos < out.size();) {
    if (size_t end = 0; TryMatchIpv4At(out, pos, end)) {
      out.replace(pos, end - pos, "<redacted_ip>");
      pos += 13u;
    } else {
      ++pos;
    }
  }
  // 4. Original user identifiers (segment match, CI) and explicit denylist (substring, CI).
  for (const std::string& uid : sorted_user_idents) {
    if (uid.size() < 4u) continue;
    const std::string low_uid = base::ToLowerAscii(uid);
    for (size_t pos = 0; pos < out.size();) {
      const std::string low = base::ToLowerAscii(out);
      const size_t hit = FindSegmentMatchCI(out, low, low_uid, pos, /*skip_redacted=*/true);
      if (hit == std::string_view::npos) break;
      out.replace(hit, uid.size(), "<redacted>");
      pos = hit + 10u;
    }
  }
  for (const std::string& deny : denylist) {
    if (deny.empty()) continue;
    const std::string low_deny = base::ToLowerAscii(deny);
    for (size_t pos = 0; pos < out.size();) {
      const size_t hit = base::ToLowerAscii(out).find(low_deny, pos);
      if (hit == std::string::npos) break;
      out.replace(hit, deny.size(), "<redacted>");
      pos = hit + 10u;
    }
  }
  return std::string(quote) + out + std::string(quote);
}

std::vector<std::string> RunLeakGate(std::string_view anonymized,
                                     const std::vector<std::string>& denylist,
                                     const std::vector<std::string>& original_user_idents) {
  std::vector<std::string> leaks;
  const std::string low_anon = base::ToLowerAscii(anonymized);
  for (const std::string& deny : denylist) {
    if (!deny.empty() && low_anon.find(base::ToLowerAscii(deny)) != std::string::npos) {
      leaks.push_back(fmt::format("denylist:{}", deny));
    }
  }
  for (const std::string_view root : kUnixPathRoots) {
    if (low_anon.find(root) != std::string::npos) {
      leaks.push_back(fmt::format("unix_path:{}", root));
    }
  }
  for (size_t i = 0; i < anonymized.size(); ++i) {
    if (size_t end = 0; TryMatchWinOrUncPath(anonymized, i, true, end)) {
      leaks.push_back(fmt::format("win_path:{}", anonymized.substr(i, end - i)));
      break;
    }
  }
  for (size_t i = 0; i < anonymized.size(); ++i) {
    if (size_t end = 0; TryMatchIpv4At(anonymized, i, end)) {
      leaks.push_back(fmt::format("ipv4:{}", anonymized.substr(i, end - i)));
      break;
    }
  }
  if (size_t l = 0, r = 0; TryMatchHostTld(anonymized, low_anon, 0u, l, r)) {
    leaks.push_back(fmt::format("host:{}", anonymized.substr(l, r - l)));
  }

  std::unordered_set<std::string> leaked_ids;
  auto check_ident_leaks = [&](std::string_view text, bool skip_redacted) {
    const std::string low = base::ToLowerAscii(text);
    for (const std::string& orig_id : original_user_idents) {
      if (orig_id.size() >= 4u && !leaked_ids.contains(orig_id) &&
          FindSegmentMatchCI(text, low, base::ToLowerAscii(orig_id), 0u, skip_redacted) !=
              std::string_view::npos) {
        leaked_ids.insert(orig_id);
        leaks.push_back(fmt::format("identifier:{}", orig_id));
      }
    }
  };

  sv::syntax::SourceManager lsm;
  const uint32_t lfid = lsm.AddBuffer("leak_check.sv", std::string(anonymized));
  DiagnosticBag ldiags;
  auto lex_r = sv::syntax::LexBuffer(lsm, lfid, 0u, 0u, &ldiags,
                                     sv::syntax::LexOptions{.capture_trivia = true});
  if (!lex_r.has_value()) {
    if (anonymized.find("(*") != std::string_view::npos) leaks.push_back("attribute:(*");
    for (size_t at = 0; (at = anonymized.find('@', at)) != std::string_view::npos; ++at) {
      if (size_t l = 0, r = 0; TryMatchEmailAt(anonymized, at, l, r)) {
        leaks.push_back(fmt::format("email:{}", anonymized.substr(l, r - l)));
        break;
      }
    }
    check_ident_leaks(anonymized, /*skip_redacted=*/true);
    return leaks;
  }

  bool found_attr = false, found_email = false, found_gen_unix = false;
  std::string_view active_dir;
  for (const sv::syntax::Token& tok : *lex_r) {
    if (tok.at_line_start) active_dir = {};
    for (const auto& tr : tok.leading_trivia) {
      if (tr.kind == sv::syntax::TriviaKind::kNewline) {
        active_dir = {};
      } else if (!found_attr && tr.kind == sv::syntax::TriviaKind::kAttribute) {
        leaks.push_back("attribute:(*");
        found_attr = true;
      }
    }
    if (tok.IsEof()) break;
    if (tok.kind == sv::syntax::TokenKind::kDirective && IsArgCarryingDirective(tok.text)) {
      active_dir = tok.text;
      continue;
    }
    if (tok.kind == sv::syntax::TokenKind::kStringLiteral) {
      const std::string_view raw =
          !tok.raw_text.empty() ? std::string_view(tok.raw_text) : std::string_view(tok.text);
      for (size_t at = 0; !found_email && (at = raw.find('@', at)) != std::string_view::npos;
           ++at) {
        if (size_t l = 0, r = 0; TryMatchEmailAt(raw, at, l, r)) {
          leaks.push_back(fmt::format("email:{}", raw.substr(l, r - l)));
          found_email = true;
        }
      }
      for (size_t i = 0; !found_gen_unix && i < raw.size(); ++i) {
        if (size_t end = 0; TryMatchGenericUnixPath(raw, i, !tok.is_triple_quoted, end)) {
          leaks.push_back(fmt::format("unix_path:{}", raw.substr(i, end - i)));
          found_gen_unix = true;
        }
      }
      check_ident_leaks(raw, /*skip_redacted=*/true);
    } else if ((tok.kind == sv::syntax::TokenKind::kIdent &&
                !IsDirectiveArgPreserved(active_dir, tok.text)) ||
               (tok.kind == sv::syntax::TokenKind::kDirective &&
                !IsStandardDirective(tok.text))) {
      const std::string_view name =
          (tok.kind == sv::syntax::TokenKind::kDirective && tok.text.size() > 1u &&
           tok.text[0] == '`')
              ? std::string_view(tok.text).substr(1u)
              : std::string_view(tok.text);
      check_ident_leaks(name, /*skip_redacted=*/false);
    }
  }
  return leaks;
}

std::string ChooseRawStringDelimiter(std::string_view content) {
  auto is_safe = [&](std::string_view d) {
    return d.size() <= 16u &&
           content.find(")" + std::string(d) + "\"") == std::string_view::npos;
  };
  if (is_safe("SV")) return "SV";
  for (uint64_t idx = 0; idx < 1000000u; ++idx) {
    std::string cand = fmt::format("SV{}", idx);
    if (cand.size() > 16u) break;
    if (is_safe(cand)) return cand;
  }
  return "SV_FALLBACK";
}

std::string BuildGtestSnippet(std::string_view test_name, std::string_view anonymized_sv) {
  std::string safe_name;
  for (const char c : test_name) {
    if (IsAlnum(c) || c == '_') safe_name.push_back(c);
  }
  if (safe_name.empty() || IsDigit(safe_name[0])) {
    safe_name = "ReducedRepro";
  }
  const std::string delim = ChooseRawStringDelimiter(anonymized_sv);
  return fmt::format(
      "#include <gtest/gtest.h>\n"
      "#include \"svpp/frontend/lower.hpp\"\n"
      "#include \"svpp/sim/kernel.hpp\"\n\n"
      "TEST(DevMcpReproTest, {}) {{\n"
      "  constexpr const char* kSource = R\"{}(\n"
      "{}"
      "){}\";\n"
      "  auto design = svpp::frontend::CompileString(\"repro.sv\", kSource);\n"
      "  ASSERT_TRUE(design.has_value()) << design.error().Format();\n"
      "  svpp::sim::Kernel kernel(*design);\n"
      "  auto res = kernel.Run();\n"
      "  ASSERT_TRUE(res.has_value()) << res.error().Format();\n"
      "}}\n",
      safe_name, delim, anonymized_sv, delim);
}

}  // namespace

Result<std::string> HandleAnonymizeSv(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  std::string source;
  if (const auto s = GetOptStr(args, "source"); s.has_value()) {
    source = *s;
  } else {
    SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
    SVPP_RETURN_IF_ERROR(sess->RefreshIfStale());
    SVPP_ASSIGN_OR_RETURN(source, sess->ReadCombinedSource());
  }

  const std::vector<std::string> denylist = GetStrArray(args, "denylist");
  const bool emit_gtest = GetOptBool(args, "emit_gtest").value_or(false);
  const std::string test_name = GetOptStr(args, "test_name").value_or("ReducedRepro");

  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("anonymize_in.sv", source);
  DiagnosticBag lex_diags;
  SVPP_ASSIGN_OR_RETURN(
      const auto tokens,
      sv::syntax::LexBuffer(sm, fid, 0u, 0u, &lex_diags,
                            sv::syntax::LexOptions{.capture_trivia = true}));

  // Pre-scan all existing identifiers (case-insensitively) so synthesized `id_N`
  // never collides with input names or trips the case-insensitive leak gate.
  std::unordered_set<std::string> used_names;
  for (const sv::syntax::Token& tok : tokens) {
    if (tok.IsEof()) break;
    if (tok.kind == sv::syntax::TokenKind::kIdent) {
      used_names.insert(base::ToLowerAscii(tok.text));
    } else if (tok.kind == sv::syntax::TokenKind::kDirective &&
               !IsStandardDirective(tok.text) && tok.text.size() > 1u && tok.text[0] == '`') {
      used_names.insert(base::ToLowerAscii(tok.text.substr(1u)));
    }
  }

  std::unordered_map<std::string, std::string> rename_map;
  std::vector<std::string> original_user_idents;
  uint64_t next_id = 0;
  auto canonical_for = [&](const std::string& orig) -> const std::string& {
    if (const auto it = rename_map.find(orig); it != rename_map.end()) return it->second;
    std::string repl;
    do {
      repl = fmt::format("id_{}", next_id++);
    } while (used_names.contains(repl));
    used_names.insert(repl);
    original_user_idents.push_back(orig);
    return rename_map.emplace(orig, std::move(repl)).first->second;
  };

  // Pass 1: Build complete rename map before scrubbing any string literals.
  std::string_view active_dir;
  for (const sv::syntax::Token& tok : tokens) {
    if (tok.at_line_start) active_dir = {};
    for (const auto& tr : tok.leading_trivia) {
      if (tr.kind == sv::syntax::TriviaKind::kNewline) active_dir = {};
    }
    if (tok.IsEof()) break;
    if (tok.kind == sv::syntax::TokenKind::kDirective) {
      if (IsArgCarryingDirective(tok.text)) {
        active_dir = tok.text;
      } else if (!IsStandardDirective(tok.text) && tok.text.size() > 1u && tok.text[0] == '`') {
        const std::string mname = tok.text.substr(1u);
        if (!IsPreservedIdentifier(mname)) (void)canonical_for(mname);
      }
    } else if (tok.kind == sv::syntax::TokenKind::kIdent && !IsPreservedIdentifier(tok.text) &&
               !IsDirectiveArgPreserved(active_dir, tok.text)) {
      (void)canonical_for(tok.text);
    }
  }

  std::vector<std::string> sorted_user_idents = original_user_idents;
  std::sort(sorted_user_idents.begin(), sorted_user_idents.end(),
            [](const std::string& a, const std::string& b) { return a.size() > b.size(); });

  // Pass 2: Emit anonymized tokens, stripping comments and `(* ... *)` attributes safely.
  std::string out;
  out.reserve(source.size());
  active_dir = {};
  bool prev_escaped_ident = false;
  for (const sv::syntax::Token& tok : tokens) {
    if (tok.at_line_start) active_dir = {};
    bool stripped_inline = false;
    bool emitted_ws = false;
    for (const auto& tr : tok.leading_trivia) {
      if (tr.kind == sv::syntax::TriviaKind::kNewline) {
        active_dir = {};
        emitted_ws = true;
        out += tr.text;
      } else if (tr.kind == sv::syntax::TriviaKind::kLineComment) {
        continue;
      } else if (tr.kind == sv::syntax::TriviaKind::kBlockComment ||
                 tr.kind == sv::syntax::TriviaKind::kAttribute) {
        stripped_inline = true;
      } else {
        emitted_ws = emitted_ws || (tr.kind == sv::syntax::TriviaKind::kWhitespace);
        out += tr.text;
      }
    }
    if (tok.IsEof()) break;
    if ((stripped_inline || prev_escaped_ident) && !emitted_ws && !out.empty() &&
        std::isspace(static_cast<unsigned char>(out.back())) == 0) {
      out.push_back(' ');
    }
    prev_escaped_ident = false;

    if (tok.kind == sv::syntax::TokenKind::kIdent) {
      if (IsPreservedIdentifier(tok.text) || IsDirectiveArgPreserved(active_dir, tok.text)) {
        if (!tok.raw_text.empty() && tok.raw_text[0] == '\\') {
          out.append(std::string_view(tok.raw_text));
          prev_escaped_ident = true;
        } else {
          out += tok.text;
        }
      } else {
        out += canonical_for(tok.text);
      }
    } else if (tok.kind == sv::syntax::TokenKind::kDirective) {
      if (IsArgCarryingDirective(tok.text)) {
        active_dir = tok.text;
        out += tok.text;
      } else if (IsStandardDirective(tok.text) || tok.text.size() <= 1u || tok.text[0] != '`') {
        out += tok.text;
      } else {
        const std::string mname = tok.text.substr(1u);
        if (IsPreservedIdentifier(mname)) {
          out += tok.text;
        } else {
          out.push_back('`');
          out += canonical_for(mname);
        }
      }
    } else if (tok.kind == sv::syntax::TokenKind::kStringLiteral) {
      const std::string_view raw =
          !tok.raw_text.empty() ? std::string_view(tok.raw_text) : std::string_view(tok.text);
      out += ScrubStringLiteral(raw, denylist, sorted_user_idents, tok.is_triple_quoted);
    } else if (!tok.raw_text.empty()) {
      out.append(std::string_view(tok.raw_text));
    } else {
      out += tok.text;
    }
  }

  std::string anonymized;
  anonymized.reserve(out.size());
  bool prev_blank = true;
  for (size_t pos = 0; pos < out.size();) {
    const size_t nl = out.find('\n', pos);
    const size_t end = (nl == std::string::npos) ? out.size() : nl;
    std::string_view line(out.data() + pos, end - pos);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
      line.remove_suffix(1u);
    }
    const bool is_blank = base::TrimAscii(line).empty();
    if (!is_blank || !prev_blank) {
      anonymized.append(line);
      anonymized.push_back('\n');
    }
    prev_blank = is_blank;
    pos = (nl == std::string::npos) ? out.size() : (nl + 1u);
  }

  const std::vector<std::string> leaks = RunLeakGate(anonymized, denylist, original_user_idents);
  const bool leak_gate_passed = leaks.empty();

  sv::syntax::SourceManager psm;
  DiagnosticBag pdiags;
  sv::syntax::FeatureFlags pflags;
  pflags.enable_crv = true;
  pflags.enable_coverage = true;
  auto parse_check =
      sv::syntax::ParseSourceString(psm, "anonymized.sv", anonymized, {}, pflags, &pdiags);
  const bool parses_cleanly = parse_check.has_value() && !pdiags.HasErrors();

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", leak_gate_passed && parses_cleanly);
  yyjson_mut_obj_add_bool(doc, root, "leak_gate_passed", leak_gate_passed);
  yyjson_mut_obj_add_bool(doc, root, "parses_cleanly", parses_cleanly);
  yyjson_mut_obj_add_uint(doc, root, "rename_map_count", rename_map.size());
  yyjson_mut_val* leaks_arr = yyjson_mut_arr(doc);
  for (const std::string& lk : leaks) {
    yyjson_mut_arr_add_strncpy(doc, leaks_arr, lk.data(), lk.size());
  }
  yyjson_mut_obj_add_val(doc, root, "leaks", leaks_arr);
  yyjson_mut_obj_add_strncpy(doc, root, "anonymized_source", anonymized.data(), anonymized.size());
  if (emit_gtest) {
    const std::string snippet = BuildGtestSnippet(test_name, anonymized);
    yyjson_mut_obj_add_strncpy(doc, root, "gtest_snippet", snippet.data(), snippet.size());
  }
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

}  // namespace svpp::dev_mcp
