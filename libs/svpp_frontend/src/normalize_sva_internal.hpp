/**
 * @file normalize_sva_internal.hpp
 * @brief Shared token helpers and pass entry points for SVA pre-parse token normalization.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail::sva_tok {

/// Parsed static `for (int i = start; i < end_exclusive; i += step)` loop header for procedural
/// checkers.
struct StaticForInfo {
  std::string var_name;
  int64_t start = 0;
  int64_t end_exclusive = 0;
  int64_t step = 1;
};

lang::Token MakeTok(lang::TokenKind kind, std::string text, SourceLoc loc);
bool IsIdentKw(const lang::Token& t, std::string_view kw) noexcept;
size_t FindMatchingDelim(const std::vector<lang::Token>& toks, size_t open_idx) noexcept;
std::vector<std::vector<lang::Token>> SplitArgList(const std::vector<lang::Token>& toks,
                                                   size_t lparen, size_t rparen);
bool NeedsParenWrap(const std::vector<lang::Token>& expr) noexcept;
size_t ScanOneStmtEnd(const std::vector<lang::Token>& toks, size_t pos) noexcept;

/// Substitutes identifier tokens in `src` according to `subst` (ignoring `.member` accesses).
std::vector<lang::Token> SubstTokenIdents(
    const std::vector<lang::Token>& src,
    const std::unordered_map<std::string, std::vector<lang::Token>>& subst);

/// Attempts to parse a statically bounded `for (...)` loop header at `lparen..rparen`.
std::optional<StaticForInfo> TryParseStaticForHeader(const std::vector<lang::Token>& toks,
                                                     size_t lparen, size_t rparen);

void ExpandAllLetDecls(std::vector<lang::Token>& toks);
void NormalizeCheckerRandVars(std::vector<lang::Token>& toks);
void NormalizeProceduralCheckers(std::vector<lang::Token>& toks);

}  // namespace svpp::frontend::detail::sva_tok
