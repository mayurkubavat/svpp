// =============================================================================
// svpp/lang/token.hpp — IEEE 1800-2023 SystemVerilog Token Kinds & Representation
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// A `Token` is a lightweight value type carrying:
//   - `TokenKind kind`      (compact `uint16_t` tag covering all IEEE 1800-2023
//                           keywords, operators, literals, and directives)
//   - `std::string text`    (canonical token text; owned so preprocessor macro
//                           expansions and token-pasting stay memory-safe)
//   - `SourceLoc loc`       (file, 1-based line/col, and macro expansion origin)
//   - `bool at_line_start`  (true if preceded only by whitespace/comments on its line)
// =============================================================================

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "svpp/base/error.hpp"

namespace svpp::lang {

/// Complete IEEE 1800-2023 token taxonomy used by Lexer, Preprocessor, and Parser.
enum class TokenKind : uint8_t {
  kEof = 0,
  kInvalid,

  // Identifiers & literals
  kIdent,        ///< Simple or escaped identifier (`foo`, `\bus[0] `)
  kSystemIdent,  ///< System task/function identifier (`$display`, `$clog2`)
  kDirective,    ///< Compiler directive starting with backtick (`` `define ``)
  kIntLiteral,   ///< Decimal or based integer literal (`42`, `8'hA5`, `'0`, `'1`, `'x`, `'z`)
  kRealLiteral,  ///< Floating-point literal (`1.5`, `1e-3`)
  kTimeLiteral,  ///< Time literal (`10ns`, `1step`, `5ps`)
  kStringLiteral,

  // Punctuation & delimiters
  kLParen,       ///< (
  kRParen,       ///< )
  kLBracket,     ///< [
  kRBracket,     ///< ]
  kLBrace,       ///< {
  kRBrace,       ///< }
  kTickLBrace,   ///< '{
  kSemicolon,    ///< ;
  kColon,        ///< :
  kDoubleColon,  ///< ::
  kComma,        ///< ,
  kDot,          ///< .
  kDotStar,      ///< .*
  kQuestion,     ///< ?
  kAt,           ///< @
  kHash,         ///< #
  kDoubleHash,   ///< ##
  kDollar,       ///< $
  kTick,         ///< '

  // Operators
  kAssign,          ///< =
  kPlus,            ///< +
  kMinus,           ///< -
  kStar,            ///< *
  kPower,           ///< **
  kSlash,           ///< /
  kPercent,         ///< %
  kAmp,             ///< &
  kPipe,            ///< |
  kCaret,           ///< ^
  kTilde,           ///< ~
  kBang,            ///< !
  kTildeAmp,        ///< ~&
  kTildePipe,       ///< ~|
  kTildeCaret,      ///< ~^ or ^~
  kAmpAmp,          ///< &&
  kPipePipe,        ///< ||
  kPipeArrow,       ///< |-> (SVA overlapping implication)
  kPipeEqArrow,     ///< |=> (SVA non-overlapping implication)
  kEqEq,            ///< ==
  kBangEq,          ///< !=
  kEqEqEq,          ///< ===
  kBangEqEq,        ///< !==
  kEqEqQ,           ///< ==?
  kBangEqQ,         ///< !=?
  kLt,              ///< <
  kLe,              ///< <=
  kGt,              ///< >
  kGe,              ///< >=
  kShl,             ///< <<
  kShr,             ///< >>
  kAShl,            ///< <<<
  kAShr,            ///< >>>
  kPlusPlus,        ///< ++
  kMinusMinus,      ///< --
  kPlusEq,          ///< +=
  kMinusEq,         ///< -=
  kStarEq,          ///< *=
  kSlashEq,         ///< /=
  kPercentEq,       ///< %=
  kAmpEq,           ///< &=
  kPipeEq,          ///< |=
  kCaretEq,         ///< ^=
  kShlEq,           ///< <<=
  kShrEq,           ///< >>=
  kAShlEq,          ///< <<<=
  kAShrEq,          ///< >>>=
  kPlusColon,       ///< +:
  kMinusColon,      ///< -:
  kPlusColonMinus,  ///< +:-
  kPlusColonPct,    ///< +:%
  kColonEq,         ///< :=
  kColonSlash,      ///< :/
  kEqArrow,         ///< =>
  kArrow,           ///< ->
  kDoubleArrow,     ///< ->>
  kEquiv,           ///< <->

  // Keywords — Design structure
  kKwModule,
  kKwEndmodule,
  kKwInterface,
  kKwEndinterface,
  kKwModport,
  kKwClocking,
  kKwEndclocking,
  kKwPackage,
  kKwEndpackage,
  kKwProgram,
  kKwEndprogram,
  kKwClass,
  kKwEndclass,
  kKwExtends,
  kKwVirtual,
  kKwPure,
  kKwExtern,
  kKwNew,
  kKwSuper,
  kKwThis,
  kKwNull,
  kKwImport,
  kKwExport,
  kKwContext,
  kKwTypedef,
  kKwStruct,
  kKwUnion,
  kKwEnum,
  kKwPacked,
  kKwTagged,
  kKwMatches,

  // Keywords — Directions, lifetimes & qualifiers
  kKwInput,
  kKwOutput,
  kKwInout,
  kKwRef,
  kKwConst,
  kKwStatic,
  kKwAutomatic,
  kKwLocal,
  kKwProtected,
  kKwSigned,
  kKwUnsigned,
  kKwParameter,
  kKwLocalparam,
  kKwGenvar,
  kKwGenerate,
  kKwEndgenerate,

  // Keywords — Data & net types
  kKwLogic,
  kKwReg,
  kKwBit,
  kKwWire,
  kKwTri,
  kKwTri0,
  kKwTri1,
  kKwWand,
  kKwWor,
  kKwSupply0,
  kKwSupply1,
  kKwInteger,
  kKwInt,
  kKwShortint,
  kKwLongint,
  kKwByte,
  kKwTime,
  kKwRealtime,
  kKwReal,
  kKwShortreal,
  kKwString,
  kKwEvent,
  kKwChandle,
  kKwVoid,
  kKwVar,
  kKwType,

  // Keywords — Processes, assignments & control flow
  kKwAssign,
  kKwDeassign,
  kKwForce,
  kKwRelease,
  kKwInitial,
  kKwFinal,
  kKwAlways,
  kKwAlwaysComb,
  kKwAlwaysFf,
  kKwAlwaysLatch,
  kKwBegin,
  kKwEnd,
  kKwFork,
  kKwJoin,
  kKwJoinAny,
  kKwJoinNone,
  kKwWait,
  kKwDisable,
  kKwIf,
  kKwElse,
  kKwUnique,
  kKwUnique0,
  kKwPriority,
  kKwCase,
  kKwCasex,
  kKwCasez,
  kKwInside,
  kKwDefault,
  kKwEndcase,
  kKwFor,
  kKwForeach,
  kKwWhile,
  kKwDo,
  kKwRepeat,
  kKwForever,
  kKwReturn,
  kKwBreak,
  kKwContinue,
  kKwFunction,
  kKwEndfunction,
  kKwTask,
  kKwEndtask,
  kKwPosedge,
  kKwNegedge,
  kKwEdge,
  kKwOr,
  kKwIff,
  kKwWith,

  // Keywords — Gate primitives (IEEE 1800 §28)
  kKwAnd,
  kKwNand,
  kKwNor,
  kKwXor,
  kKwXnor,
  kKwBuf,
  kKwNot,
  kKwBufif0,
  kKwBufif1,
  kKwNotif0,
  kKwNotif1,

  // Keywords — Assertions & explicitly rejected non-sim-only HVL constructs
  kKwAssert,
  kKwAssume,
  kKwCover,
  kKwProperty,
  kKwEndproperty,
  kKwSequence,
  kKwEndsequence,
  kKwRand,
  kKwRandc,
  kKwConstraint,
  kKwCovergroup,
  kKwEndgroup,
  kKwCoverpoint,
  kKwCross,
};

/// Single lexed or macro-expanded SystemVerilog token.
struct Token {
  TokenKind kind = TokenKind::kEof;
  std::string text;
  SourceLoc loc = SourceLoc::Unknown();
  bool at_line_start = false;
  uint32_t expansion_id = 0;  ///< 1-based `SourceManager` macro expansion chain ID (`0` = none).

  [[nodiscard]] bool Is(TokenKind k) const noexcept { return kind == k; }
  [[nodiscard]] bool IsEof() const noexcept { return kind == TokenKind::kEof; }
};

/// Returns a human-readable token name for parser error messages.
[[nodiscard]] std::string_view TokenKindName(TokenKind kind) noexcept;

/// Looks up an IEEE 1800-2023 keyword, returning `TokenKind::kIdent` if not a keyword.
[[nodiscard]] TokenKind LookupKeyword(std::string_view text) noexcept;

}  // namespace svpp::lang
