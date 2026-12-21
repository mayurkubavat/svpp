/**
 * @file normalize_sva_checker_rand.cpp
 * @brief IEEE 1800-2023 §17.7 `checker` `rand` free-variable normalization and static `for`-header
 * parsing.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "normalize_sva_internal.hpp"

namespace svpp::frontend::detail::sva_tok {

using lang::Token;
using lang::TokenKind;

void NormalizeCheckerRandVars(std::vector<Token>& toks) {
  bool has_checker = false;
  bool has_rand = false;
  for (const Token& t : toks) {
    if (IsIdentKw(t, "checker")) {
      has_checker = true;
    } else if (t.kind == TokenKind::kKwRand || t.kind == TokenKind::kKwRandc) {
      has_rand = true;
    }
  }
  if (!has_checker || !has_rand) {
    return;
  }

  std::vector<Token> out;
  out.reserve(toks.size() + 64u);

  for (size_t i = 0; i < toks.size();) {
    if (!IsIdentKw(toks[i], "checker") || i + 1u >= toks.size() ||
        toks[i + 1u].kind != TokenKind::kIdent) {
      out.push_back(toks[i++]);
      continue;
    }

    // Find matching `endchecker`
    size_t end_idx = i + 1u;
    int depth = 1;
    while (end_idx < toks.size() && depth > 0) {
      if (IsIdentKw(toks[end_idx], "checker")) {
        ++depth;
      } else if (IsIdentKw(toks[end_idx], "endchecker")) {
        --depth;
        if (depth == 0) {
          break;
        }
      }
      ++end_idx;
    }
    if (end_idx >= toks.size()) {
      out.push_back(toks[i++]);
      continue;
    }

    // Find checker clock `@(posedge/negedge clk)` inside body (or port named `clk`/`clock`).
    std::string clk_name;
    TokenKind clk_edge = TokenKind::kKwPosedge;
    for (size_t k = i; k + 3u < end_idx; ++k) {
      if (toks[k].kind == TokenKind::kAt && toks[k + 1u].kind == TokenKind::kLParen &&
          (toks[k + 2u].kind == TokenKind::kKwPosedge ||
           toks[k + 2u].kind == TokenKind::kKwNegedge) &&
          toks[k + 3u].kind == TokenKind::kIdent) {
        clk_edge = toks[k + 2u].kind;
        clk_name = toks[k + 3u].text;
        break;
      }
    }

    struct FreeVar {
      std::string name;
      bool is_const = false;
      SourceLoc loc = SourceLoc::Unknown();
    };
    std::vector<FreeVar> free_vars;

    int class_depth = 0;
    int brace_depth = 0;
    for (size_t k = i; k < end_idx;) {
      const Token& ct = toks[k];
      if (ct.kind == TokenKind::kKwClass) {
        ++class_depth;
      } else if (ct.kind == TokenKind::kKwEndclass && class_depth > 0) {
        --class_depth;
      } else if (ct.kind == TokenKind::kLBrace) {
        ++brace_depth;
      } else if (ct.kind == TokenKind::kRBrace && brace_depth > 0) {
        --brace_depth;
      }

      if (class_depth == 0 && brace_depth == 0 &&
          (ct.kind == TokenKind::kKwRand || ct.kind == TokenKind::kKwRandc)) {
        const SourceLoc rloc = ct.loc;
        ++k;  // skip `rand` / `randc`
        bool is_const = false;
        if (k < end_idx && toks[k].kind == TokenKind::kKwConst) {
          is_const = true;
          ++k;  // strip `const` so `initial` can seed it deterministically
        }
        // Emit the variable declaration up to `;` and capture variable names.
        size_t semi = k;
        int pd = 0;
        int bd = 0;
        while (semi < end_idx) {
          if (toks[semi].kind == TokenKind::kLParen) {
            ++pd;
          } else if (toks[semi].kind == TokenKind::kRParen && pd > 0) {
            --pd;
          } else if (toks[semi].kind == TokenKind::kLBracket) {
            ++bd;
          } else if (toks[semi].kind == TokenKind::kRBracket && bd > 0) {
            --bd;
          } else if (toks[semi].kind == TokenKind::kSemicolon && pd == 0 && bd == 0) {
            break;
          }
          ++semi;
        }
        // Extract declared variable identifier(s): last `kIdent` before `,` / `=` / `;` at depth 0.
        size_t seg_start = k;
        pd = 0;
        bd = 0;
        bool seen_eq = false;
        std::string last_ident;
        for (size_t m = k; m <= semi && m < end_idx; ++m) {
          const TokenKind mk = toks[m].kind;
          if (mk == TokenKind::kLParen) {
            ++pd;
          } else if (mk == TokenKind::kRParen && pd > 0) {
            --pd;
          } else if (mk == TokenKind::kLBracket) {
            ++bd;
          } else if (mk == TokenKind::kRBracket && bd > 0) {
            --bd;
          } else if (pd == 0 && bd == 0) {
            if (mk == TokenKind::kAssign) {
              seen_eq = true;
            } else if (mk == TokenKind::kComma || mk == TokenKind::kSemicolon) {
              if (!last_ident.empty()) {
                free_vars.push_back(FreeVar{.name = last_ident, .is_const = is_const, .loc = rloc});
              }
              last_ident.clear();
              seen_eq = false;
              seg_start = m + 1u;
            } else if (!seen_eq && mk == TokenKind::kIdent) {
              last_ident = toks[m].text;
            }
          }
          (void)seg_start;
        }
        for (size_t m = k; m <= semi && m < end_idx; ++m) {
          out.push_back(toks[m]);
        }
        k = (semi < end_idx) ? (semi + 1u) : end_idx;
        continue;
      }
      out.push_back(toks[k++]);
    }

    // Inject deterministic PRNG init + clocked updates for free variables before `endchecker`.
    if (!free_vars.empty()) {
      const SourceLoc eloc = toks[end_idx].loc;
      out.push_back(MakeTok(TokenKind::kKwInitial, "initial", eloc));
      out.push_back(MakeTok(TokenKind::kKwBegin, "begin", eloc));
      for (const FreeVar& fv : free_vars) {
        out.push_back(MakeTok(TokenKind::kIdent, fv.name, fv.loc));
        out.push_back(MakeTok(TokenKind::kAssign, "=", fv.loc));
        out.push_back(MakeTok(TokenKind::kSystemIdent, "$urandom", fv.loc));
        out.push_back(MakeTok(TokenKind::kSemicolon, ";", fv.loc));
      }
      out.push_back(MakeTok(TokenKind::kKwEnd, "end", eloc));

      bool any_dynamic = false;
      for (const FreeVar& fv : free_vars) {
        if (!fv.is_const) {
          any_dynamic = true;
          break;
        }
      }
      if (any_dynamic && !clk_name.empty()) {
        out.push_back(MakeTok(TokenKind::kKwAlways, "always", eloc));
        out.push_back(MakeTok(TokenKind::kAt, "@", eloc));
        out.push_back(MakeTok(TokenKind::kLParen, "(", eloc));
        out.push_back(
            MakeTok(clk_edge, clk_edge == TokenKind::kKwNegedge ? "negedge" : "posedge", eloc));
        out.push_back(MakeTok(TokenKind::kIdent, clk_name, eloc));
        out.push_back(MakeTok(TokenKind::kRParen, ")", eloc));
        out.push_back(MakeTok(TokenKind::kKwBegin, "begin", eloc));
        for (const FreeVar& fv : free_vars) {
          if (fv.is_const) {
            continue;
          }
          out.push_back(MakeTok(TokenKind::kIdent, fv.name, fv.loc));
          out.push_back(MakeTok(TokenKind::kLe, "<=", fv.loc));
          out.push_back(MakeTok(TokenKind::kSystemIdent, "$urandom", fv.loc));
          out.push_back(MakeTok(TokenKind::kSemicolon, ";", fv.loc));
        }
        out.push_back(MakeTok(TokenKind::kKwEnd, "end", eloc));
      }
    }

    out.push_back(toks[end_idx]);  // `endchecker`
    i = end_idx + 1u;
  }

  toks = std::move(out);
}

std::vector<Token> SubstTokenIdents(
    const std::vector<Token>& src,
    const std::unordered_map<std::string, std::vector<Token>>& subst) {
  std::vector<Token> out;
  out.reserve(src.size() + 8u);
  for (size_t i = 0; i < src.size(); ++i) {
    const bool after_dot = (i > 0u && src[i - 1u].kind == TokenKind::kDot);
    const bool is_label = (i + 1u < src.size() && src[i + 1u].kind == TokenKind::kColon);
    if (!after_dot && !is_label && src[i].kind == TokenKind::kIdent) {
      if (const auto it = subst.find(src[i].text); it != subst.end()) {
        const bool wrap = NeedsParenWrap(it->second);
        if (wrap) {
          out.push_back(MakeTok(TokenKind::kLParen, "(", src[i].loc));
        }
        for (const Token& rt : it->second) {
          out.push_back(rt);
        }
        if (wrap) {
          out.push_back(MakeTok(TokenKind::kRParen, ")", src[i].loc));
        }
        continue;
      }
    }
    out.push_back(src[i]);
  }
  return out;
}

namespace {

std::optional<int64_t> ParseSimpleIntTok(const Token& t) noexcept {
  if (t.kind != TokenKind::kIntLiteral || t.text.empty()) {
    return std::nullopt;
  }
  int64_t val = 0;
  for (char ch : t.text) {
    if (ch < '0' || ch > '9') {
      return std::nullopt;
    }
    const int64_t d = static_cast<int64_t>(ch - '0');
    if (val > (std::numeric_limits<int64_t>::max() - d) / 10) {
      return std::nullopt;
    }
    val = val * 10 + d;
  }
  return val;
}

std::optional<int64_t> ParseSignedIntAt(const std::vector<Token>& toks, size_t pos, size_t limit,
                                        size_t& next_pos) noexcept {
  if (pos >= limit) {
    return std::nullopt;
  }
  bool neg = false;
  if (toks[pos].kind == TokenKind::kMinus) {
    neg = true;
    ++pos;
  } else if (toks[pos].kind == TokenKind::kPlus) {
    ++pos;
  }
  if (pos >= limit) {
    return std::nullopt;
  }
  const auto mag = ParseSimpleIntTok(toks[pos]);
  if (!mag.has_value()) {
    return std::nullopt;
  }
  next_pos = pos + 1u;
  if (neg) {
    return static_cast<int64_t>(0ULL - static_cast<uint64_t>(*mag));
  }
  return *mag;
}

std::optional<int64_t> ParseStaticForStep(const std::vector<Token>& toks, size_t start, size_t end,
                                          std::string_view var_name) noexcept {
  if (start >= end) {
    return std::nullopt;
  }
  const size_t len = end - start;
  // `i++`, `++i`, `i--`, `--i`
  if (len == 2u) {
    if (toks[start].kind == TokenKind::kIdent && toks[start].text == var_name) {
      if (toks[start + 1u].kind == TokenKind::kPlusPlus) {
        return 1;
      }
      if (toks[start + 1u].kind == TokenKind::kMinusMinus) {
        return -1;
      }
    }
    if (toks[start + 1u].kind == TokenKind::kIdent && toks[start + 1u].text == var_name) {
      if (toks[start].kind == TokenKind::kPlusPlus) {
        return 1;
      }
      if (toks[start].kind == TokenKind::kMinusMinus) {
        return -1;
      }
    }
    return std::nullopt;
  }
  // `i += k`, `i -= k`
  if (toks[start].kind == TokenKind::kIdent && toks[start].text == var_name && start + 2u < end) {
    if (toks[start + 1u].kind == TokenKind::kPlusEq ||
        toks[start + 1u].kind == TokenKind::kMinusEq) {
      size_t np = start + 2u;
      const auto k = ParseSignedIntAt(toks, start + 2u, end, np);
      if (!k.has_value() || np != end || *k == 0) {
        return std::nullopt;
      }
      if (toks[start + 1u].kind == TokenKind::kMinusEq) {
        if (*k == std::numeric_limits<int64_t>::min()) {
          return std::nullopt;
        }
        return -(*k);
      }
      return *k;
    }
    // `i = i + k` or `i = i - k`
    if (toks[start + 1u].kind == TokenKind::kAssign && start + 4u < end &&
        toks[start + 2u].kind == TokenKind::kIdent && toks[start + 2u].text == var_name &&
        (toks[start + 3u].kind == TokenKind::kPlus || toks[start + 3u].kind == TokenKind::kMinus)) {
      size_t np = start + 4u;
      const auto k = ParseSignedIntAt(toks, start + 4u, end, np);
      if (!k.has_value() || np != end || *k == 0) {
        return std::nullopt;
      }
      if (toks[start + 3u].kind == TokenKind::kMinus) {
        if (*k == std::numeric_limits<int64_t>::min()) {
          return std::nullopt;
        }
        return -(*k);
      }
      return *k;
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<StaticForInfo> TryParseStaticForHeader(const std::vector<Token>& toks, size_t lparen,
                                                     size_t rparen) {
  // Recognizes `for ([int|integer] i = LO; i <|<=|>|>= HI; i++|++i|i--|--i|i+=k|i-=k|i=i+/-k)`.
  size_t s1 = lparen + 1u;
  while (s1 < rparen && toks[s1].kind != TokenKind::kSemicolon) {
    ++s1;
  }
  if (s1 >= rparen) {
    return std::nullopt;
  }
  size_t s2 = s1 + 1u;
  while (s2 < rparen && toks[s2].kind != TokenKind::kSemicolon) {
    ++s2;
  }
  if (s2 >= rparen) {
    return std::nullopt;
  }

  // Init: `[int] var = LO`
  size_t p = lparen + 1u;
  if (p < s1 && (toks[p].kind == TokenKind::kKwInt || toks[p].kind == TokenKind::kKwInteger ||
                 toks[p].kind == TokenKind::kKwLogic || toks[p].kind == TokenKind::kKwBit)) {
    ++p;
  }
  if (p + 2u >= s1 || toks[p].kind != TokenKind::kIdent ||
      toks[p + 1u].kind != TokenKind::kAssign) {
    return std::nullopt;
  }
  const std::string var_name = toks[p].text;
  size_t init_end = p + 2u;
  const auto lo = ParseSignedIntAt(toks, p + 2u, s1, init_end);
  if (!lo.has_value() || init_end != s1) {
    return std::nullopt;
  }

  // Step: parse actual increment/decrement step clause.
  const auto step_opt = ParseStaticForStep(toks, s2 + 1u, rparen, var_name);
  if (!step_opt.has_value() || *step_opt == 0) {
    return std::nullopt;
  }
  const int64_t step = *step_opt;

  // Cond: `var < HI`, `var <= HI`, `var > HI`, or `var >= HI`.
  size_t c = s1 + 1u;
  if (c + 2u >= s2 || toks[c].kind != TokenKind::kIdent || toks[c].text != var_name) {
    return std::nullopt;
  }
  const TokenKind cmp_op = toks[c + 1u].kind;
  size_t cond_end = c + 2u;
  const auto hi = ParseSignedIntAt(toks, c + 2u, s2, cond_end);
  if (!hi.has_value() || cond_end != s2) {
    return std::nullopt;
  }

  if (step > 0) {
    const bool is_lt = (cmp_op == TokenKind::kLt);
    const bool is_le = (cmp_op == TokenKind::kLe);
    if (!is_lt && !is_le) {
      return std::nullopt;
    }
    if (is_le && *hi == std::numeric_limits<int64_t>::max()) {
      return std::nullopt;
    }
    const int64_t end_excl = is_le ? (*hi + 1) : *hi;
    if (end_excl < *lo) {
      return std::nullopt;
    }
    const uint64_t span = static_cast<uint64_t>(end_excl) - static_cast<uint64_t>(*lo);
    const uint64_t ustep = static_cast<uint64_t>(step);
    const uint64_t iters = (span == 0u) ? 0u : ((span - 1u) / ustep + 1u);
    if (iters > 64u) {
      return std::nullopt;
    }
    return StaticForInfo{
        .var_name = var_name,
        .start = *lo,
        .end_exclusive = end_excl,
        .step = step,
    };
  }
  const bool is_gt = (cmp_op == TokenKind::kGt);
  const bool is_ge = (cmp_op == TokenKind::kGe);
  if (!is_gt && !is_ge) {
    return std::nullopt;
  }
  if (is_ge && *hi == std::numeric_limits<int64_t>::min()) {
    return std::nullopt;
  }
  const int64_t end_excl = is_ge ? (*hi - 1) : *hi;
  if (end_excl > *lo) {
    return std::nullopt;
  }
  const uint64_t span = static_cast<uint64_t>(*lo) - static_cast<uint64_t>(end_excl);
  const uint64_t ustep = 0ULL - static_cast<uint64_t>(step);
  const uint64_t iters = (span == 0u) ? 0u : ((span - 1u) / ustep + 1u);
  if (iters > 64u) {
    return std::nullopt;
  }
  return StaticForInfo{
      .var_name = var_name,
      .start = *lo,
      .end_exclusive = end_excl,
      .step = step,
  };
}

// Splits a checker body into concurrent/structural tokens vs procedural immediate/deferred tokens.

}  // namespace svpp::frontend::detail::sva_tok
