/**
 * @file normalize_sva_tokens.cpp
 * @brief Shared SVA token utilities, `expect` normalization, and SVA pre-parse pipeline entry
 * point.
 */
// =============================================================================
// normalize_sva_tokens.cpp — IEEE 1800-2023 §11.12 `let`, §16.17 `expect`,
//                            §17.3 Procedural `checker` & §17.7 `rand` Free Vars
// =============================================================================
//
// Pre-parse token normalization pass invoked in `RunCompilePipeline` right
// alongside `NormalizeCovergroupTransitionTokens`:
//   1. Expands untyped `let` declarations (positional & named args, defaults,
//      nested `let`, zero-arg bare identifiers, and lexical scope capture).
//   2. Normalizes `rand [const]` free variables inside `checker ... endchecker`
//      into deterministic `$urandom`-driven checker variables.
//   3. Normalizes procedural `checker` instantiations inside `for`/`always`/`if`
//      (hoisting concurrent SVA & free-var items into generated named scopes
//      with loop unrolling, inferred clock & enabling guard, while inlining
//      immediate/deferred assertions procedurally).
//   4. Hoists procedural `expect (property_spec) [pass] [else fail]` property
//      specs into synthetic module-level `__svpp_expect_<N>` concurrent assert
//      templates paired with `if ($__svpp_expect_stmt(...))` call sites lowered
//      by `TryLowerExpectStmt` into first-class `ir::ExpectIrStmt`.
// =============================================================================

#include <fmt/format.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "normalize_sva_internal.hpp"

namespace svpp::frontend::detail {

namespace sva_tok {

using lang::Token;
using lang::TokenKind;

Token MakeTok(TokenKind kind, std::string text, SourceLoc loc) {
  Token t;
  t.kind = kind;
  t.text = std::move(text);
  t.loc = loc;
  return t;
}

bool IsIdentKw(const Token& t, std::string_view kw) noexcept {
  return t.kind == TokenKind::kIdent && t.text == kw;
}

// Finds the index of the matching closing delimiter (`)`, `]`, `}`) starting at `open_idx`.
size_t FindMatchingDelim(const std::vector<Token>& toks, size_t open_idx) noexcept {
  if (open_idx >= toks.size()) {
    return toks.size();
  }
  const TokenKind open_k = toks[open_idx].kind;
  TokenKind close_k = TokenKind::kRParen;
  if (open_k == TokenKind::kLBracket) {
    close_k = TokenKind::kRBracket;
  } else if (open_k == TokenKind::kLBrace || open_k == TokenKind::kTickLBrace) {
    close_k = TokenKind::kRBrace;
  }
  int depth = 0;
  for (size_t i = open_idx; i < toks.size(); ++i) {
    const TokenKind k = toks[i].kind;
    if (k == open_k || (open_k == TokenKind::kLBrace && k == TokenKind::kTickLBrace)) {
      ++depth;
    } else if (k == close_k) {
      --depth;
      if (depth == 0) {
        return i;
      }
    }
  }
  return toks.size();
}

// Splits a parenthesized argument range `(toks[lparen+1 .. rparen-1])` by top-level commas.
std::vector<std::vector<Token>> SplitArgList(const std::vector<Token>& toks, size_t lparen,
                                             size_t rparen) {
  std::vector<std::vector<Token>> args;
  if (lparen + 1u >= rparen || rparen > toks.size()) {
    return args;
  }
  int p = 0;
  int b = 0;
  int c = 0;
  std::vector<Token> cur;
  for (size_t i = lparen + 1u; i < rparen; ++i) {
    const TokenKind k = toks[i].kind;
    if (k == TokenKind::kLParen) {
      ++p;
    } else if (k == TokenKind::kRParen && p > 0) {
      --p;
    } else if (k == TokenKind::kLBracket) {
      ++b;
    } else if (k == TokenKind::kRBracket && b > 0) {
      --b;
    } else if (k == TokenKind::kLBrace || k == TokenKind::kTickLBrace) {
      ++c;
    } else if (k == TokenKind::kRBrace && c > 0) {
      --c;
    } else if (k == TokenKind::kComma && p == 0 && b == 0 && c == 0) {
      args.push_back(std::move(cur));
      cur.clear();
      continue;
    }
    cur.push_back(toks[i]);
  }
  args.push_back(std::move(cur));
  return args;
}

bool NeedsParenWrap(const std::vector<Token>& expr) noexcept {
  if (expr.size() <= 1u) {
    return false;
  }
  if (expr.front().kind == TokenKind::kKwPosedge || expr.front().kind == TokenKind::kKwNegedge ||
      expr.front().kind == TokenKind::kKwEdge) {
    return false;
  }
  if (expr.front().kind == TokenKind::kLParen && FindMatchingDelim(expr, 0u) + 1u == expr.size()) {
    return false;
  }
  return true;
}

// Scans one complete SV statement starting at `pos` and returns index just past it.
size_t ScanOneStmtEnd(const std::vector<Token>& toks, size_t pos) noexcept {
  if (pos >= toks.size()) {
    return pos;
  }
  // Optional statement label `lbl: stmt`
  if (toks[pos].kind == TokenKind::kIdent && pos + 1u < toks.size() &&
      toks[pos + 1u].kind == TokenKind::kColon) {
    return ScanOneStmtEnd(toks, pos + 2u);
  }
  // Empty statement `;`
  if (toks[pos].kind == TokenKind::kSemicolon) {
    return pos + 1u;
  }
  // Delay / event control prefix `#d stmt` or `@(...) stmt`
  if (toks[pos].kind == TokenKind::kHash) {
    size_t j = pos + 1u;
    if (j < toks.size() && toks[j].kind == TokenKind::kLParen) {
      j = FindMatchingDelim(toks, j) + 1u;
    } else if (j < toks.size()) {
      ++j;
    }
    return ScanOneStmtEnd(toks, j);
  }
  if (toks[pos].kind == TokenKind::kAt) {
    size_t j = pos + 1u;
    if (j < toks.size() && toks[j].kind == TokenKind::kLParen) {
      j = FindMatchingDelim(toks, j) + 1u;
    } else if (j < toks.size()) {
      ++j;
    }
    return ScanOneStmtEnd(toks, j);
  }
  // `begin [: lbl] ... end [: lbl]`
  if (toks[pos].kind == TokenKind::kKwBegin) {
    int depth = 0;
    for (size_t i = pos; i < toks.size(); ++i) {
      if (toks[i].kind == TokenKind::kKwBegin) {
        ++depth;
      } else if (toks[i].kind == TokenKind::kKwEnd) {
        --depth;
        if (depth == 0) {
          size_t end_i = i + 1u;
          if (end_i + 1u < toks.size() && toks[end_i].kind == TokenKind::kColon &&
              toks[end_i + 1u].kind == TokenKind::kIdent) {
            end_i += 2u;
          }
          return end_i;
        }
      }
    }
    return toks.size();
  }
  // `fork ... join/join_any/join_none`
  if (toks[pos].kind == TokenKind::kKwFork) {
    int depth = 0;
    for (size_t i = pos; i < toks.size(); ++i) {
      if (toks[i].kind == TokenKind::kKwFork) {
        ++depth;
      } else if (toks[i].kind == TokenKind::kKwJoin || toks[i].kind == TokenKind::kKwJoinAny ||
                 toks[i].kind == TokenKind::kKwJoinNone) {
        --depth;
        if (depth == 0) {
          size_t end_i = i + 1u;
          if (end_i + 1u < toks.size() && toks[end_i].kind == TokenKind::kColon &&
              toks[end_i + 1u].kind == TokenKind::kIdent) {
            end_i += 2u;
          }
          return end_i;
        }
      }
    }
    return toks.size();
  }
  // `if (...) stmt [else stmt]`
  if (toks[pos].kind == TokenKind::kKwIf) {
    size_t j = pos + 1u;
    if (j < toks.size() && toks[j].kind == TokenKind::kLParen) {
      j = FindMatchingDelim(toks, j) + 1u;
    }
    j = ScanOneStmtEnd(toks, j);
    if (j < toks.size() && toks[j].kind == TokenKind::kKwElse) {
      j = ScanOneStmtEnd(toks, j + 1u);
    }
    return j;
  }
  // `for (...) stmt`, `while (...) stmt`, `repeat (...) stmt`, `forever stmt`
  if (toks[pos].kind == TokenKind::kKwFor || toks[pos].kind == TokenKind::kKwWhile ||
      toks[pos].kind == TokenKind::kKwRepeat || toks[pos].kind == TokenKind::kKwForeach) {
    size_t j = pos + 1u;
    if (j < toks.size() && toks[j].kind == TokenKind::kLParen) {
      j = FindMatchingDelim(toks, j) + 1u;
    }
    return ScanOneStmtEnd(toks, j);
  }
  if (toks[pos].kind == TokenKind::kKwForever) {
    return ScanOneStmtEnd(toks, pos + 1u);
  }
  // `case/casex/casez (...) ... endcase`
  if (toks[pos].kind == TokenKind::kKwCase || toks[pos].kind == TokenKind::kKwCasex ||
      toks[pos].kind == TokenKind::kKwCasez) {
    int depth = 0;
    for (size_t i = pos; i < toks.size(); ++i) {
      if (toks[i].kind == TokenKind::kKwCase || toks[i].kind == TokenKind::kKwCasex ||
          toks[i].kind == TokenKind::kKwCasez) {
        ++depth;
      } else if (toks[i].kind == TokenKind::kKwEndcase) {
        --depth;
        if (depth == 0) {
          return i + 1u;
        }
      }
    }
    return toks.size();
  }
  // Simple `;`-terminated statement (respecting balanced parens/brackets/braces).
  int p = 0;
  int b = 0;
  int c = 0;
  for (size_t i = pos; i < toks.size(); ++i) {
    const TokenKind k = toks[i].kind;
    if (k == TokenKind::kLParen) {
      ++p;
    } else if (k == TokenKind::kRParen && p > 0) {
      --p;
    } else if (k == TokenKind::kLBracket) {
      ++b;
    } else if (k == TokenKind::kRBracket && b > 0) {
      --b;
    } else if (k == TokenKind::kLBrace || k == TokenKind::kTickLBrace) {
      ++c;
    } else if (k == TokenKind::kRBrace && c > 0) {
      --c;
    } else if (k == TokenKind::kSemicolon && p == 0 && b == 0 && c == 0) {
      return i + 1u;
    }
  }
  return toks.size();
}

}  // namespace sva_tok

namespace {

using namespace sva_tok;
using lang::Token;
using lang::TokenKind;

void NormalizeExpectStatements(std::vector<Token>& toks) {
  bool any_expect = false;
  for (size_t i = 0; i + 1u < toks.size(); ++i) {
    if (IsIdentKw(toks[i], "expect") && toks[i + 1u].kind == TokenKind::kLParen) {
      any_expect = true;
      break;
    }
  }
  if (!any_expect) {
    return;
  }

  std::vector<Token> out;
  out.reserve(toks.size() + 64u);
  std::vector<std::vector<Token>> hoisted_stack;
  int class_depth = 0;
  uint32_t expect_counter = 0;

  for (size_t i = 0; i < toks.size();) {
    const Token& t = toks[i];
    if (t.kind == TokenKind::kKwClass) {
      ++class_depth;
      out.push_back(toks[i++]);
      continue;
    }
    if (t.kind == TokenKind::kKwEndclass && class_depth > 0) {
      --class_depth;
      out.push_back(toks[i++]);
      continue;
    }
    if (t.kind == TokenKind::kKwModule || t.kind == TokenKind::kKwProgram ||
        t.kind == TokenKind::kKwInterface || IsIdentKw(t, "checker") ||
        IsIdentKw(t, "macromodule")) {
      hoisted_stack.emplace_back();
      out.push_back(toks[i++]);
      continue;
    }
    if (t.kind == TokenKind::kKwEndmodule || t.kind == TokenKind::kKwEndprogram ||
        t.kind == TokenKind::kKwEndinterface || IsIdentKw(t, "endchecker")) {
      if (!hoisted_stack.empty()) {
        for (Token& ht : hoisted_stack.back()) {
          out.push_back(std::move(ht));
        }
        hoisted_stack.pop_back();
      }
      out.push_back(toks[i++]);
      continue;
    }

    if (class_depth == 0 && !hoisted_stack.empty() && IsIdentKw(t, "expect") &&
        i + 1u < toks.size() && toks[i + 1u].kind == TokenKind::kLParen) {
      const size_t rp = FindMatchingDelim(toks, i + 1u);
      if (rp < toks.size()) {
        const SourceLoc loc = t.loc;
        // Check if a label `<lbl> :` was just emitted into `out` right before `expect`.
        std::string user_label;
        if (out.size() >= 2u && out.back().kind == TokenKind::kColon &&
            out[out.size() - 2u].kind == TokenKind::kIdent) {
          user_label = out[out.size() - 2u].text;
          out.pop_back();
          out.pop_back();
        }
        const std::string key =
            user_label.empty() ? fmt::format("__svpp_expect_{}", expect_counter)
                               : fmt::format("__svpp_expect_{}__{}", expect_counter, user_label);
        ++expect_counter;

        // Hoist synthetic `<key>: assert property (<property_spec>);` to enclosing design scope.
        auto& hoisted = hoisted_stack.back();
        hoisted.push_back(MakeTok(TokenKind::kIdent, key, loc));
        hoisted.push_back(MakeTok(TokenKind::kColon, ":", loc));
        hoisted.push_back(MakeTok(TokenKind::kKwAssert, "assert", loc));
        hoisted.push_back(MakeTok(TokenKind::kKwProperty, "property", loc));
        hoisted.push_back(MakeTok(TokenKind::kLParen, "(", loc));
        for (size_t k = i + 2u; k < rp; ++k) {
          hoisted.push_back(toks[k]);
        }
        hoisted.push_back(MakeTok(TokenKind::kRParen, ")", loc));
        hoisted.push_back(MakeTok(TokenKind::kSemicolon, ";", loc));

        // Parse optional pass_stmt and optional `else fail_stmt`.
        size_t j = rp + 1u;
        size_t pass_start = j;
        size_t pass_end = j;
        bool has_pass = false;
        if (j < toks.size() && toks[j].kind == TokenKind::kSemicolon) {
          ++j;
        } else if (j < toks.size() && toks[j].kind != TokenKind::kKwElse) {
          pass_start = j;
          pass_end = ScanOneStmtEnd(toks, j);
          has_pass = true;
          j = pass_end;
        }
        size_t fail_start = j;
        size_t fail_end = j;
        bool has_fail = false;
        if (j < toks.size() && toks[j].kind == TokenKind::kKwElse) {
          ++j;
          fail_start = j;
          fail_end = ScanOneStmtEnd(toks, j);
          has_fail = true;
          j = fail_end;
        }

        // Emit sentinel `if ($__svpp_expect_stmt("<key>")) <pass_or_empty> [else <fail>]`.
        out.push_back(MakeTok(TokenKind::kKwIf, "if", loc));
        out.push_back(MakeTok(TokenKind::kLParen, "(", loc));
        out.push_back(MakeTok(TokenKind::kSystemIdent, "$__svpp_expect_stmt", loc));
        out.push_back(MakeTok(TokenKind::kLParen, "(", loc));
        out.push_back(MakeTok(TokenKind::kStringLiteral, key, loc));
        out.push_back(MakeTok(TokenKind::kRParen, ")", loc));
        out.push_back(MakeTok(TokenKind::kRParen, ")", loc));
        if (has_pass) {
          out.push_back(MakeTok(TokenKind::kKwBegin, "begin", loc));
          for (size_t k = pass_start; k < pass_end && k < toks.size(); ++k) {
            out.push_back(toks[k]);
          }
          out.push_back(MakeTok(TokenKind::kKwEnd, "end", loc));
        } else {
          out.push_back(MakeTok(TokenKind::kSemicolon, ";", loc));
        }
        if (has_fail) {
          out.push_back(MakeTok(TokenKind::kKwElse, "else", loc));
          out.push_back(MakeTok(TokenKind::kKwBegin, "begin", loc));
          for (size_t k = fail_start; k < fail_end && k < toks.size(); ++k) {
            out.push_back(toks[k]);
          }
          out.push_back(MakeTok(TokenKind::kKwEnd, "end", loc));
        }
        i = j;
        continue;
      }
    }

    out.push_back(toks[i++]);
  }
  toks = std::move(out);
}

}  // namespace

void NormalizeSvaConstructTokens(lang::PreprocessOutput& pp_out) {
  ExpandAllLetDecls(pp_out.tokens);
  sva_tok::NormalizeCheckerRandVars(pp_out.tokens);
  sva_tok::NormalizeProceduralCheckers(pp_out.tokens);
  for (uint32_t pass = 0u; pass < 8u; ++pass) {
    const size_t before = pp_out.tokens.size();
    bool has_expect = false;
    for (size_t i = 0; i + 1u < pp_out.tokens.size(); ++i) {
      if (IsIdentKw(pp_out.tokens[i], "expect") &&
          pp_out.tokens[i + 1u].kind == TokenKind::kLParen) {
        has_expect = true;
        break;
      }
    }
    if (!has_expect) {
      break;
    }
    NormalizeExpectStatements(pp_out.tokens);
    if (pp_out.tokens.size() == before) {
      break;
    }
  }
}

}  // namespace svpp::frontend::detail
