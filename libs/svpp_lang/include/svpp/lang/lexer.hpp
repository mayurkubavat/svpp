// =============================================================================
// svpp/lang/lexer.hpp — IEEE 1800-2023 §5 SystemVerilog Lexical Scanner
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `Lexer` transforms a single UTF-8 source buffer (identified by `file_id` in
// `SourceManager`) into a flat vector of `Token`s.
//
// Highlights:
//   - Correctly scans all IEEE 1800-2023 integer literal forms:
//       * Unsized decimal: `42`, `1_000`
//       * Sized & unsized based 4-state: `8'hA5`, `4'b10xz`, `12'sd100`, `'hFF`
//       * Unbased unsized fill literals: `'0`, `'1`, `'x`, `'X`, `'z`, `'Z`
//   - Distinguishes assignment-pattern opener `'{` from single tick `'` (casts).
//   - Preserves `at_line_start` on every token for directive handling.
//   - Handles escaped identifiers (`\foo.bar[0] `) per IEEE 1800 §5.6.1.
// =============================================================================

#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/lang/source.hpp"
#include "svpp/lang/token.hpp"

namespace svpp::lang {

/// Scans a source buffer from `SourceManager` into raw tokens (including `` `directives ``).
/// When `diags != nullptr`, lexical errors are recorded and scanning recovers to continue.
[[nodiscard]] Result<std::vector<Token>> LexBuffer(const SourceManager& sources, uint32_t file_id,
                                                   uint32_t expansion_file = 0,
                                                   uint32_t expansion_line = 0,
                                                   DiagnosticBag* diags = nullptr);

/// Scans an ad-hoc string slice (used by the preprocessor for macro bodies).
[[nodiscard]] Result<std::vector<Token>> LexSnippet(std::string_view text, SourceLoc origin,
                                                    DiagnosticBag* diags = nullptr,
                                                    const SourceManager* sources = nullptr,
                                                    uint32_t expansion_id = 0);

}  // namespace svpp::lang
