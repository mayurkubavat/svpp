// =============================================================================
// normalize_sva_internal.hpp — Shared Token Helpers for SVA Pre-Parse Passes
// =============================================================================

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail::sva_tok {

lang::Token MakeTok(lang::TokenKind kind, std::string text, SourceLoc loc);
bool IsIdentKw(const lang::Token& t, std::string_view kw) noexcept;
size_t FindMatchingDelim(const std::vector<lang::Token>& toks, size_t open_idx) noexcept;
std::vector<std::vector<lang::Token>> SplitArgList(const std::vector<lang::Token>& toks,
                                                   size_t lparen, size_t rparen);
bool NeedsParenWrap(const std::vector<lang::Token>& expr) noexcept;
size_t ScanOneStmtEnd(const std::vector<lang::Token>& toks, size_t pos) noexcept;

void NormalizeCheckerRandVars(std::vector<lang::Token>& toks);
void NormalizeProceduralCheckers(std::vector<lang::Token>& toks);

}  // namespace svpp::frontend::detail::sva_tok
