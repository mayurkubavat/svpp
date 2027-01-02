/**
 * @file msie_href.cpp
 * @brief MSIE-Lite `HrefManifest` matcher, line-oriented parser/formatter, and
 *        testbench HREF auto-discovery (`AutoExtractHrefManifestFromTb`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "sv/syntax/token.hpp"
#include "svpp/frontend/msie_split.hpp"

namespace svpp::frontend {

namespace {

constexpr uint8_t kPermRead = static_cast<uint8_t>(HrefPermission::kRead);
constexpr uint8_t kPermDrive = static_cast<uint8_t>(HrefPermission::kDrive);
constexpr uint8_t kPermForce = static_cast<uint8_t>(HrefPermission::kForce);
constexpr uint8_t kPermScope = static_cast<uint8_t>(HrefPermission::kScope);
constexpr uint8_t kPermAll =
    static_cast<uint8_t>(kPermRead | kPermDrive | kPermForce | kPermScope);

[[nodiscard]] Result<std::string> ReadFileText(const std::filesystem::path& path,
                                               std::string_view label) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open {} '{}'", label, path.string())));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  if (ifs.bad()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to read {} '{}'", label, path.string())));
  }
  return ss.str();
}

[[nodiscard]] Result<uint8_t> ParsePermToken(std::string_view tok, uint32_t line_no) {
  if (tok == "*" || tok == "ALL" || tok == "all") return kPermAll;
  const std::string_view flags = (!tok.empty() && tok.front() == '+') ? tok.substr(1u) : tok;
  if (flags.empty()) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, fmt::format("HREF line {}: empty permission token", line_no)));
  }
  uint8_t mask = 0u;
  for (char raw : flags) {
    const char c = (raw >= 'A' && raw <= 'Z') ? static_cast<char>(raw - 'A' + 'a') : raw;
    uint8_t bit = 0u;
    if (c == 'r') bit = kPermRead;
    else if (c == 'd') bit = kPermDrive;
    else if (c == 'f') bit = kPermForce;
    else if (c == 'w') bit = static_cast<uint8_t>(kPermDrive | kPermForce);
    else if (c == 'x' || c == 'c' || c == 's') bit = kPermScope;
    if (bit == 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kInvalidOption,
          fmt::format("HREF line {}: unknown permission flag '{}' in '{}'", line_no, raw, tok)));
    }
    mask = static_cast<uint8_t>(mask | bit);
  }
  return mask;
}

void UpsertHrefRule(std::vector<HrefRule>& rules,
                    std::unordered_map<std::string, size_t>& idx_by_pat, std::string_view pat,
                    uint8_t perms) {
  if (pat.empty()) return;
  if (const auto [it, ins] = idx_by_pat.try_emplace(std::string(pat), rules.size()); !ins) {
    rules[it->second].permissions = static_cast<uint8_t>(rules[it->second].permissions | perms);
    return;
  }
  rules.push_back(HrefRule{.path_pattern = std::string(pat), .permissions = perms});
}

[[nodiscard]] bool MatchHrefPattern(std::string_view pat, std::string_view rel,
                                    bool scope_mode) noexcept {
  if (pat.empty() || (!scope_mode && rel.empty())) return false;
  if (pat == "*") return true;
  if (!pat.ends_with(".*")) return !rel.empty() && rel == pat;
  const std::string_view pfx = pat.substr(0u, pat.size() - 2u);
  return pfx.empty() || (scope_mode && rel == pfx) ||
         (rel.size() > pfx.size() + 1u && rel.starts_with(pfx) && rel[pfx.size()] == '.');
}

[[nodiscard]] size_t SkipBalanced(std::span<const lang::Token> toks, size_t idx,
                                  lang::TokenKind open_k, lang::TokenKind close_k) noexcept {
  using K = lang::TokenKind;
  auto is_open = [&](K k) noexcept {
    return k == open_k || (open_k == K::kLBrace && k == K::kTickLBrace);
  };
  if (idx >= toks.size() || !is_open(toks[idx].kind)) return idx;
  for (int depth = 0; idx < toks.size(); ++idx) {
    if (is_open(toks[idx].kind)) ++depth;
    else if (toks[idx].kind == close_k && --depth == 0) return idx + 1u;
  }
  return toks.size();
}

[[nodiscard]] size_t ReadDotChain(std::span<const lang::Token> toks, size_t start, bool allow_root,
                                  bool allow_idx, std::vector<std::string>& segs) {
  using K = lang::TokenKind;
  segs.clear();
  size_t j = start;
  while (j < toks.size() &&
         (toks[j].kind == K::kIdent ||
          (allow_root && j == start && toks[j].kind == K::kSystemIdent &&
           toks[j].text == "$root"))) {
    std::string seg = toks[j++].text;
    while (allow_idx && j < toks.size() && toks[j].kind == K::kLBracket) {
      const size_t after = SkipBalanced(toks, j, K::kLBracket, K::kRBracket);
      if (after == j + 3u && toks[j + 1u].kind == K::kIntLiteral && after < toks.size() &&
          toks[after].kind == K::kDot) {
        seg.append(fmt::format("[{}]", toks[j + 1u].text));
      }
      j = after;
    }
    segs.push_back(std::move(seg));
    if (j >= toks.size() || toks[j].kind != K::kDot) break;
    ++j;
  }
  return j;
}

[[nodiscard]] std::string JoinSegs(std::span<const std::string> segs) {
  std::string out;
  for (size_t i = 0u; i < segs.size(); ++i) {
    if (i > 0u) out.push_back('.');
    out.append(segs[i]);
  }
  return out;
}

[[nodiscard]] std::string ExtractDutRel(std::span<const std::string> segs,
                                        const std::unordered_set<std::string>& dut_insts) {
  for (size_t k = 0u; k + 1u < segs.size(); ++k) {
    if (dut_insts.contains(segs[k].substr(0u, segs[k].find('[')))) {
      return JoinSegs(segs.subspan(k + 1u));
    }
  }
  return {};
}

[[nodiscard]] bool IsCompoundAssignOp(const lang::Token& tok) noexcept {
  using K = lang::TokenKind;
  return tok.text.ends_with('=') && tok.kind != K::kEqEq && tok.kind != K::kBangEq &&
         tok.kind != K::kEqEqEq && tok.kind != K::kBangEqEq && tok.kind != K::kGe &&
         tok.kind != K::kLe;
}

[[nodiscard]] bool IsNbaLhsPrefix(std::span<const lang::Token> toks, size_t lhs_start) noexcept {
  using K = lang::TokenKind;
  if (lhs_start == 0u) return true;
  const lang::Token& prev = toks[lhs_start - 1u];
  const K pk = prev.kind;
  if (pk == K::kSemicolon || pk == K::kKwBegin || pk == K::kKwElse || pk == K::kKwFork ||
      pk == K::kKwInitial || pk == K::kKwAlways || pk == K::kKwAlwaysFf ||
      pk == K::kKwAlwaysComb || pk == K::kKwAlwaysLatch || pk == K::kKwFinal ||
      pk == K::kKwForever || pk == K::kKwFor || pk == K::kRParen || prev.text == "do") {
    return true;
  }
  if (pk == K::kColon) {
    int p_bal = 0;
    const size_t min_k = (lhs_start > 64u) ? (lhs_start - 64u) : 0u;
    for (size_t k = lhs_start - 1u; k > min_k;) {
      const K tk = toks[--k].kind;
      if (tk == K::kRParen) ++p_bal;
      else if (tk == K::kLParen) {
        if (p_bal > 0) --p_bal;
        else return false;
      } else if (p_bal == 0) {
        if (toks[k].text == "?") return false;
        if (tk == K::kSemicolon || tk == K::kKwBegin || tk == K::kKwEnd || tk == K::kKwFork ||
            tk == K::kKwElse || tk == K::kKwCase || tk == K::kKwCasex || tk == K::kKwCasez ||
            tk == K::kKwEndcase) {
          break;
        }
      }
    }
    return true;
  }
  if (pk == K::kIdent && lhs_start >= 3u && toks[lhs_start - 2u].kind == K::kColon &&
      (toks[lhs_start - 3u].kind == K::kKwBegin || toks[lhs_start - 3u].kind == K::kKwFork)) {
    return true;
  }
  if (lhs_start >= 2u &&
      (toks[lhs_start - 2u].kind == K::kHash || toks[lhs_start - 2u].kind == K::kAt ||
       toks[lhs_start - 2u].text == "##")) {
    return true;
  }
  return lhs_start >= 3u && toks[lhs_start - 3u].kind == K::kHash && pk == K::kIdent;
}

void ExtractBindPortSignals(std::span<const lang::Token> toks, size_t bind_after_target,
                            const std::string& rel, std::vector<HrefRule>& rules,
                            std::unordered_map<std::string, size_t>& idx_by_pat,
                            size_t& bind_end_out) {
  using K = lang::TokenKind;
  constexpr uint8_t kRD = static_cast<uint8_t>(kPermRead | kPermDrive);
  constexpr uint8_t kRX = static_cast<uint8_t>(kPermRead | kPermScope);

  size_t s = bind_after_target;
  size_t port_open = toks.size();
  while (s < toks.size() && toks[s].kind != K::kSemicolon) {
    if (toks[s].kind == K::kHash && s + 1u < toks.size() && toks[s + 1u].kind == K::kLParen) {
      s = SkipBalanced(toks, s + 1u, K::kLParen, K::kRParen);
      continue;
    }
    if (toks[s].kind == K::kLParen && port_open == toks.size()) {
      port_open = s;
      s = SkipBalanced(toks, s, K::kLParen, K::kRParen);
      continue;
    }
    ++s;
  }
  bind_end_out = s;

  bool saw_dotstar = false;
  bool extracted_any = false;
  auto emit_sig = [&](std::string_view sig_path) {
    if (sig_path.empty()) return;
    UpsertHrefRule(rules, idx_by_pat,
                   rel.empty() ? std::string(sig_path) : fmt::format("{}.{}", rel, sig_path), kRD);
    extracted_any = true;
  };

  if (port_open < toks.size()) {
    const size_t after_close = SkipBalanced(toks, port_open, K::kLParen, K::kRParen);
    const size_t body_end = (after_close > 0u) ? (after_close - 1u) : port_open;
    std::vector<std::string> c_segs;
    auto scan_expr_idents = [&](size_t from, size_t to) {
      for (size_t k = from; k < to; ++k) {
        if (toks[k].kind != K::kIdent) continue;
        if (k > from && (toks[k - 1u].kind == K::kDot || toks[k - 1u].kind == K::kDoubleColon)) {
          continue;
        }
        const size_t next = ReadDotChain(toks, k, false, true, c_segs);
        if (next < to && (toks[next].kind == K::kLParen || toks[next].kind == K::kDoubleColon)) {
          k = (next > k) ? (next - 1u) : k;
          continue;
        }
        emit_sig(JoinSegs(c_segs));
        k = (next > k) ? (next - 1u) : k;
      }
    };

    for (size_t k = port_open + 1u; k < body_end; ++k) {
      if (toks[k].kind == K::kDotStar) {
        saw_dotstar = true;
        UpsertHrefRule(rules, idx_by_pat, rel.empty() ? std::string("*") : fmt::format("{}.*", rel),
                       kRX);
        continue;
      }
      if (toks[k].kind == K::kDot && k + 1u < body_end && toks[k + 1u].kind == K::kIdent) {
        const std::string_view port_name = toks[k + 1u].text;
        if (k + 2u < body_end && toks[k + 2u].kind == K::kLParen) {
          const size_t arg_after = SkipBalanced(toks, k + 2u, K::kLParen, K::kRParen);
          scan_expr_idents(k + 3u, std::min(arg_after > 0u ? arg_after - 1u : k + 3u, body_end));
          k = (arg_after > k) ? (arg_after - 1u) : k;
        } else {
          emit_sig(port_name);
          ++k;
        }
        continue;
      }
      if (toks[k].kind != K::kComma) {
        size_t pos_end = k;
        for (int p = 0, b = 0, c = 0; pos_end < body_end; ++pos_end) {
          const K tk = toks[pos_end].kind;
          if (tk == K::kLParen) ++p;
          else if (tk == K::kRParen && p > 0) --p;
          else if (tk == K::kLBracket) ++b;
          else if (tk == K::kRBracket && b > 0) --b;
          else if (tk == K::kLBrace || tk == K::kTickLBrace) ++c;
          else if (tk == K::kRBrace && c > 0) --c;
          else if (tk == K::kComma && p == 0 && b == 0 && c == 0) break;
        }
        scan_expr_idents(k, pos_end);
        k = (pos_end > k) ? (pos_end - 1u) : k;
      }
    }
  }
  if (rel.empty() && !saw_dotstar && !extracted_any) {
    UpsertHrefRule(rules, idx_by_pat, "*", kRX);
  }
}

}  // namespace

bool HrefManifest::MatchesPath(std::string_view rel_path, uint8_t required_perm) const noexcept {
  if (rel_path.empty()) return false;
  bool any_match = false;
  uint8_t accum = 0u;
  for (const HrefRule& r : rules) {
    if (MatchHrefPattern(r.path_pattern, rel_path, false)) {
      any_match = true;
      accum = static_cast<uint8_t>(accum | r.permissions);
    }
  }
  return any_match && (accum & required_perm) == required_perm;
}

bool HrefManifest::MatchesScope(std::string_view rel_scope) const noexcept {
  return std::ranges::any_of(rules, [&](const HrefRule& r) noexcept {
    return MatchHrefPattern(r.path_pattern, rel_scope, true);
  });
}

Result<HrefManifest> ParseHrefText(std::string_view text) {
  HrefManifest manifest;
  std::unordered_map<std::string, size_t> idx_by_pat;
  constexpr std::string_view kWs = " \t\r";
  for (size_t pos = 0u, line_no = 1u; pos <= text.size(); ++line_no) {
    const size_t nl = text.find('\n', pos);
    std::string_view line = text.substr(pos, nl == std::string_view::npos ? nl : nl - pos);
    pos = (nl == std::string_view::npos) ? (text.size() + 1u) : (nl + 1u);
    line = line.substr(0u, std::min(line.find('#'), line.find("//")));
    std::vector<std::string_view> tokens;
    for (size_t i = line.find_first_not_of(kWs); i != std::string_view::npos;) {
      const size_t end = line.find_first_of(kWs, i);
      tokens.push_back(line.substr(i, end == std::string_view::npos ? end : end - i));
      i = (end == std::string_view::npos) ? end : line.find_first_not_of(kWs, end);
    }
    if (tokens.empty()) continue;
    uint8_t perms = (tokens.size() == 1u) ? kPermRead : 0u;
    for (size_t ti = 1u; ti < tokens.size(); ++ti) {
      SVPP_ASSIGN_OR_RETURN(const uint8_t p,
                            ParsePermToken(tokens[ti], static_cast<uint32_t>(line_no)));
      perms = static_cast<uint8_t>(perms | p);
    }
    UpsertHrefRule(manifest.rules, idx_by_pat, tokens[0], perms);
  }
  return manifest;
}

Result<HrefManifest> ParseHrefFile(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(const std::string text, ReadFileText(path, "HREF file"));
  return ParseHrefText(text);
}

std::string FormatHrefManifest(const HrefManifest& manifest) {
  constexpr std::array<std::pair<uint8_t, char>, 4> kPermChars = {
      {{kPermRead, 'R'}, {kPermDrive, 'D'}, {kPermForce, 'F'}, {kPermScope, 'X'}}};
  std::string out = "# svpp MSIE-Lite HREF manifest\n";
  for (const HrefRule& r : manifest.rules) {
    if (r.path_pattern.empty()) continue;
    std::string flags;
    for (const auto& [bit, ch] : kPermChars) {
      if ((r.permissions & bit) != 0u) flags.push_back(ch);
    }
    out.append(fmt::format("{} {}\n", r.path_pattern, flags.empty() ? "R" : flags));
  }
  return out;
}

Result<HrefManifest> AutoExtractHrefManifestFromTb(
    std::span<const std::filesystem::path> tb_files, std::string_view primary_top_module,
    std::span<const std::filesystem::path> include_dirs,
    const std::unordered_map<std::string, std::string>& defines) {
  lang::SourceManager sm;
  for (const auto& dir : include_dirs) sm.AddIncludeDir(dir);
  std::vector<uint32_t> fids;
  fids.reserve(tb_files.size());
  for (const auto& path : tb_files) {
    SVPP_ASSIGN_OR_RETURN(std::string text, ReadFileText(path, "TB file"));
    fids.push_back(sm.AddBuffer(path.string(), std::move(text)));
  }

  DiagnosticBag diags;
  lang::Preprocessor pp(sm,
                        lang::PreprocessOptions{.initial_defines = defines, .diagnostics = &diags});
  SVPP_ASSIGN_OR_RETURN(const lang::PreprocessOutput pp_out, pp.PreprocessFiles(fids));
  const std::span<const lang::Token> toks(pp_out.tokens);
  using K = lang::TokenKind;

  std::unordered_set<std::string> dut_insts;
  for (size_t i = 0u; i < toks.size(); ++i) {
    if (toks[i].kind != K::kIdent || toks[i].text != primary_top_module ||
        (i > 0u && (toks[i - 1u].kind == K::kKwModule || toks[i - 1u].kind == K::kKwInterface ||
                    toks[i - 1u].kind == K::kKwTypedef || toks[i - 1u].kind == K::kDot ||
                    toks[i - 1u].kind == K::kDoubleColon || toks[i - 1u].text == "bind" ||
                    toks[i - 1u].text == "macromodule"))) {
      continue;
    }
    size_t j = (i + 1u < toks.size() && toks[i + 1u].kind == K::kHash)
                   ? SkipBalanced(toks, i + 2u, K::kLParen, K::kRParen)
                   : (i + 1u);
    while (j < toks.size() && toks[j].kind == K::kIdent) {
      const std::string inst = toks[j++].text;
      j = SkipBalanced(toks, j, K::kLBracket, K::kRBracket);
      if (j >= toks.size() || toks[j].kind != K::kLParen) break;
      dut_insts.insert(inst);
      j = SkipBalanced(toks, j, K::kLParen, K::kRParen);
      if (j >= toks.size() || toks[j].kind != K::kComma) break;
      ++j;
    }
  }

  constexpr uint8_t kRF = static_cast<uint8_t>(kPermRead | kPermForce);
  constexpr uint8_t kRD = static_cast<uint8_t>(kPermRead | kPermDrive);
  constexpr std::array<std::pair<std::string_view, uint8_t>, 11> kBackdoorFns = {{
      {"$hdl_xmr_force", kRF},     {"$hdl_xmr_release", kRF}, {"$hdl_xmr_mirror_force", kRF},
      {"uvm_hdl_force", kRF},      {"uvm_hdl_release", kRF},  {"uvm_hdl_force_time", kRF},
      {"$hdl_xmr_deposit", kRD},   {"uvm_hdl_deposit", kRD},  {"uvm_hdl_read", kPermRead},
      {"$hdl_xmr_mirror", kPermRead}, {"$hdl_xmr", kPermRead},
  }};

  struct OpenBrace {
    size_t idx = 0u;
    bool is_concat = false;
    int paren_d = 0;
    int bracket_d = 0;
  };
  int paren_depth = 0;
  int bracket_depth = 0;
  std::vector<OpenBrace> brace_stack;
  HrefManifest manifest;
  std::unordered_map<std::string, size_t> idx_by_pat;
  std::vector<std::string> segs;

  for (size_t i = 0u; i < toks.size(); ++i) {
    const K tk = toks[i].kind;
    if (tk == K::kLParen) { ++paren_depth; continue; }
    if (tk == K::kRParen) { if (paren_depth > 0) --paren_depth; continue; }
    if (tk == K::kLBracket) { ++bracket_depth; continue; }
    if (tk == K::kRBracket) { if (bracket_depth > 0) --bracket_depth; continue; }
    if (tk == K::kLBrace || tk == K::kTickLBrace) {
      brace_stack.push_back({i, tk == K::kLBrace, paren_depth, bracket_depth});
      continue;
    }
    if (tk == K::kRBrace) { if (!brace_stack.empty()) brace_stack.pop_back(); continue; }

    if (tk == K::kIdent && toks[i].text == "bind" && i + 1u < toks.size()) {
      const size_t j = ReadDotChain(toks, i + 1u, false, false, segs);
      const std::string rel = ExtractDutRel(segs, dut_insts);
      const bool targets_top_directly =
          !segs.empty() &&
          ((segs.size() == 1u && segs[0] == primary_top_module) ||
           dut_insts.contains(segs.back().substr(0u, segs.back().find('['))));
      if (!rel.empty() || targets_top_directly) {
        UpsertHrefRule(manifest.rules, idx_by_pat, rel, kPermScope);
        size_t bind_end = j;
        ExtractBindPortSignals(toks, j, rel, manifest.rules, idx_by_pat, bind_end);
        if (paren_depth == 0 && bracket_depth == 0 && brace_stack.empty() && bind_end > i) {
          i = bind_end;
        }
      }
      continue;
    }

    if ((tk == K::kSystemIdent || tk == K::kIdent) && i + 2u < toks.size() &&
        toks[i + 1u].kind == K::kLParen && toks[i + 2u].kind == K::kStringLiteral) {
      const auto bfit = std::ranges::find_if(
          kBackdoorFns, [&](const auto& kv) noexcept { return kv.first == toks[i].text; });
      if (bfit != kBackdoorFns.end()) {
        std::string_view raw = toks[i + 2u].text;
        if (raw.size() >= 2u && raw.front() == '"' && raw.back() == '"') {
          raw = raw.substr(1u, raw.size() - 2u);
        }
        for (const std::string& inst : dut_insts) {
          const std::string needle = inst + ".";
          if (const size_t hit = raw.find(needle);
              hit != std::string_view::npos && (hit == 0u || raw[hit - 1u] == '.')) {
            UpsertHrefRule(manifest.rules, idx_by_pat, raw.substr(hit + needle.size()),
                           bfit->second);
          }
        }
      }
      continue;
    }

    const bool is_head =
        (tk == K::kIdent) || (tk == K::kSystemIdent && toks[i].text == "$root");
    if (!is_head ||
        (i > 0u && (toks[i - 1u].kind == K::kDot || toks[i - 1u].kind == K::kDoubleColon)) ||
        i + 2u >= toks.size() || toks[i + 1u].kind != K::kDot) {
      continue;
    }
    const size_t j = ReadDotChain(toks, i, true, true, segs);
    if (const std::string rel = ExtractDutRel(segs, dut_insts); !rel.empty()) {
      const K pk = (i > 0u) ? toks[i - 1u].kind : K::kSemicolon;
      const K nk = (j < toks.size()) ? toks[j].kind : K::kEof;
      const bool direct_force = i > 0u && (pk == K::kKwForce || pk == K::kKwRelease);
      const bool direct_assign_kw = i > 0u && (pk == K::kKwAssign || pk == K::kKwDeassign);
      const bool pre_incdec = i > 0u && (pk == K::kPlusPlus || pk == K::kMinusMinus);
      const bool nba_direct = nk == K::kLe && paren_depth == 0 && bracket_depth == 0 &&
                              brace_stack.empty() && IsNbaLhsPrefix(toks, i);
      const bool wr_direct = nk == K::kAssign || nk == K::kPlusPlus || nk == K::kMinusMinus ||
                             pre_incdec || nba_direct ||
                             (j < toks.size() && IsCompoundAssignOp(toks[j]));

      bool concat_force = false;
      bool concat_drive = false;
      if (!brace_stack.empty() && paren_depth == 0 && bracket_depth == 0) {
        size_t outer_lb = toks.size();
        for (size_t bi = brace_stack.size(); bi > 0u; --bi) {
          const OpenBrace& ob = brace_stack[bi - 1u];
          if (!ob.is_concat || ob.paren_d != 0 || ob.bracket_d != 0) break;
          outer_lb = ob.idx;
        }
        if (outer_lb < toks.size()) {
          const size_t after_rb = SkipBalanced(toks, outer_lb, K::kLBrace, K::kRBrace);
          if (outer_lb > 0u && (toks[outer_lb - 1u].kind == K::kKwForce ||
                                toks[outer_lb - 1u].kind == K::kKwRelease)) {
            concat_force = true;
          } else if (outer_lb > 0u && (toks[outer_lb - 1u].kind == K::kKwAssign ||
                                       toks[outer_lb - 1u].kind == K::kKwDeassign)) {
            concat_drive = true;
          } else if (after_rb < toks.size()) {
            const K rk = toks[after_rb].kind;
            if (rk == K::kAssign || IsCompoundAssignOp(toks[after_rb]) ||
                (rk == K::kLe && IsNbaLhsPrefix(toks, outer_lb))) {
              concat_drive = true;
            }
          }
        }
      }
      const uint8_t perm = (direct_force || concat_force)
                               ? kRF
                               : ((direct_assign_kw || wr_direct || concat_drive) ? kRD
                                                                                  : kPermRead);
      UpsertHrefRule(manifest.rules, idx_by_pat, rel, perm);
    }
    i = (j > i) ? (j - 1u) : i;
  }
  return manifest;
}

}  // namespace svpp::frontend
