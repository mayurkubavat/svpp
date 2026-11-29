#include "svpp/lang/lexer.hpp"

#include <fmt/format.h>

#include <cctype>
#include <unordered_map>

namespace svpp::lang {

namespace {

bool IsIdentStart(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalpha(uc) != 0 || c == '_';
}

bool IsIdentCont(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_' || c == '$';
}

bool IsDigit(char c) noexcept {
  return c >= '0' && c <= '9';
}

bool IsBasedDigit(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  const auto lc = static_cast<char>(std::tolower(uc));
  return (lc >= '0' && lc <= '9') || (lc >= 'a' && lc <= 'f') || lc == 'x' || lc == 'z' ||
         lc == '?' || lc == '_';
}

bool IsBaseSpecifier(char c) noexcept {
  const auto lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return lc == 'b' || lc == 'o' || lc == 'd' || lc == 'h';
}

bool IsTimeUnitStart(std::string_view s) noexcept {
  return s == "s" || s == "ms" || s == "us" || s == "ns" || s == "ps" || s == "fs" || s == "step";
}

class Scanner {
 public:
  Scanner(std::string_view src, const SourceManager* sources, uint32_t file_id,
          uint32_t expansion_file, uint32_t expansion_line, SourceLoc fixed_origin,
          DiagnosticBag* diags = nullptr, uint32_t expansion_id = 0)
      : src_(src),
        sources_(sources),
        file_id_(file_id),
        expansion_file_(expansion_file),
        expansion_line_(expansion_line),
        fixed_origin_(fixed_origin),
        diags_(diags),
        expansion_id_(expansion_id) {}

  Result<std::vector<Token>> Run() {
    std::vector<Token> out;
    out.reserve(src_.size() / 4 + 16);

    while (pos_ < src_.size()) {
      SkipWhitespaceAndComments();
      if (pos_ >= src_.size()) {
        break;
      }

      const size_t start = pos_;
      const SourceLoc loc = MakeLoc(start);
      const bool at_bol = at_line_start_;
      at_line_start_ = false;
      const char c = src_[pos_];

      // Compiler directive (`define, `ifdef, `include, `MACRO, ...)
      if (c == '`') {
        ++pos_;
        if (pos_ < src_.size() && src_[pos_] == '"') {
          ++pos_;
          out.push_back(Token{
              .kind = TokenKind::kDirective,
              .text = "`\"",
              .loc = loc,
              .at_line_start = at_bol,
          });
          continue;
        }
        if (pos_ < src_.size() && src_[pos_] == '`') {
          ++pos_;
          out.push_back(Token{
              .kind = TokenKind::kDirective,
              .text = "``",
              .loc = loc,
              .at_line_start = at_bol,
          });
          continue;
        }
        while (pos_ < src_.size() && IsIdentCont(src_[pos_])) {
          ++pos_;
        }
        out.push_back(Token{
            .kind = TokenKind::kDirective,
            .text = std::string(src_.substr(start, pos_ - start)),
            .loc = loc,
            .at_line_start = at_bol,
        });
        continue;
      }

      // Escaped identifier (\foo.bar[0] ) — terminated by whitespace (IEEE 1800 §5.6.1).
      if (c == '\\') {
        ++pos_;
        const size_t id_start = pos_;
        while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_])) == 0) {
          ++pos_;
        }
        out.push_back(Token{
            .kind = TokenKind::kIdent,
            .text = std::string(src_.substr(id_start, pos_ - id_start)),
            .loc = loc,
            .at_line_start = at_bol,
        });
        continue;
      }

      // String literal.
      if (c == '"') {
        auto lit = ScanString(loc);
        if (!lit.has_value()) {
          if (diags_ == nullptr) {
            return std::unexpected(std::move(lit).error());
          }
          EmitLexDiag(DiagnosticCode::kLexUnterminatedString, lit.error().message, loc, 1);
          continue;
        }
        out.push_back(Token{
            .kind = TokenKind::kStringLiteral,
            .text = std::move(*lit),
            .loc = loc,
            .at_line_start = at_bol,
            .expansion_id = expansion_id_,
        });
        continue;
      }

      // System identifier (`$display`, `$clog2`) or bare `$` (queue end).
      if (c == '$') {
        if (pos_ + 1 < src_.size() && IsIdentStart(src_[pos_ + 1])) {
          ++pos_;
          while (pos_ < src_.size() && IsIdentCont(src_[pos_])) {
            ++pos_;
          }
          out.push_back(Token{
              .kind = TokenKind::kSystemIdent,
              .text = std::string(src_.substr(start, pos_ - start)),
              .loc = loc,
              .at_line_start = at_bol,
          });
        } else {
          ++pos_;
          out.push_back(Token{
              .kind = TokenKind::kDollar,
              .text = "$",
              .loc = loc,
              .at_line_start = at_bol,
          });
        }
        continue;
      }

      // Identifier or keyword.
      if (IsIdentStart(c)) {
        while (pos_ < src_.size() && IsIdentCont(src_[pos_])) {
          ++pos_;
        }
        const std::string_view word = src_.substr(start, pos_ - start);
        const TokenKind kw = LookupKeyword(word);
        out.push_back(Token{
            .kind = kw,
            .text = std::string(word),
            .loc = loc,
            .at_line_start = at_bol,
        });
        continue;
      }

      // Tick-prefixed tokens: `'{`, `'0`, `'1`, `'x`, `'z`, `'hFF`, `'sd10`, or bare `'` (cast).
      if (c == '\'') {
        if (pos_ + 1 < src_.size() && src_[pos_ + 1] == '{') {
          pos_ += 2;
          out.push_back(Token{
              .kind = TokenKind::kTickLBrace,
              .text = "'{",
              .loc = loc,
              .at_line_start = at_bol,
          });
          continue;
        }
        if (TryScanBasedOrFillLiteral(start, loc, at_bol, out)) {
          continue;
        }
        ++pos_;
        out.push_back(Token{
            .kind = TokenKind::kTick,
            .text = "'",
            .loc = loc,
            .at_line_start = at_bol,
        });
        continue;
      }

      // Numeric literal (integer, sized based literal, real, or time literal).
      if (IsDigit(c)) {
        auto num_tok = ScanNumber(loc, at_bol);
        if (!num_tok.has_value()) {
          if (diags_ == nullptr) {
            return std::unexpected(std::move(num_tok).error());
          }
          EmitLexDiag(DiagnosticCode::kLexInvalidNumber, num_tok.error().message, loc,
                      static_cast<uint32_t>(std::max<size_t>(1u, pos_ - start)));
          continue;
        }
        num_tok->expansion_id = expansion_id_;
        out.push_back(std::move(*num_tok));
        continue;
      }

      // Operators and punctuation (longest match first).
      auto op_tok = ScanOperator(loc, at_bol);
      if (!op_tok.has_value()) {
        if (diags_ == nullptr) {
          return std::unexpected(std::move(op_tok).error());
        }
        EmitLexDiag(DiagnosticCode::kLexUnexpectedChar, op_tok.error().message, loc, 1);
        continue;
      }
      op_tok->expansion_id = expansion_id_;
      out.push_back(std::move(*op_tok));
    }

    out.push_back(Token{
        .kind = TokenKind::kEof,
        .text = {},
        .loc = MakeLoc(pos_),
        .at_line_start = at_line_start_,
    });
    return out;
  }

 private:
  SourceLoc MakeLoc(size_t offset) const noexcept {
    if (sources_ != nullptr && file_id_ != 0) {
      return sources_->LookupLoc(file_id_, static_cast<uint32_t>(offset), expansion_file_,
                                 expansion_line_);
    }
    if (!fixed_origin_.IsKnown() || offset == 0) {
      return fixed_origin_;
    }
    uint32_t line = fixed_origin_.line;
    uint32_t col = fixed_origin_.column > 0 ? fixed_origin_.column : 1u;
    const size_t limit = std::min(offset, src_.size());
    for (size_t i = 0; i < limit; ++i) {
      if (src_[i] == '\n') {
        ++line;
        col = 1;
      } else {
        ++col;
      }
    }
    return SourceLoc{
        .file = fixed_origin_.file,
        .line = line,
        .column = col,
        .expansion_file = fixed_origin_.expansion_file,
        .expansion_line = fixed_origin_.expansion_line,
    };
  }

  void SkipWhitespaceAndComments() noexcept {
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c == '\n') {
        ++pos_;
        at_line_start_ = true;
        continue;
      }
      if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
        ++pos_;
        continue;
      }
      if (c == '/' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '/') {
        pos_ += 2;
        while (pos_ < src_.size() && src_[pos_] != '\n') {
          ++pos_;
        }
        continue;
      }
      if (c == '/' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '*') {
        pos_ += 2;
        while (pos_ + 1 < src_.size() && (src_[pos_] != '*' || src_[pos_ + 1] != '/')) {
          if (src_[pos_] == '\n') {
            at_line_start_ = true;
          }
          ++pos_;
        }
        if (pos_ + 1 < src_.size()) {
          pos_ += 2;
        } else {
          pos_ = src_.size();
        }
        continue;
      }
      // IEEE 1800-2023 §5.12 attribute instance `(* attr_spec, ... *)`.
      // Preserve `@(*)` combinational sensitivity lists where `(*` is followed directly by `)`.
      if (c == '(' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '*') {
        size_t look = pos_ + 2;
        while (look < src_.size() && std::isspace(static_cast<unsigned char>(src_[look])) != 0) {
          ++look;
        }
        if (look < src_.size() && src_[look] != ')') {
          pos_ += 2;
          bool in_str = false;
          while (pos_ + 1 < src_.size()) {
            if (in_str) {
              if (src_[pos_] == '\\' && pos_ + 1 < src_.size()) {
                pos_ += 2;
                continue;
              }
              if (src_[pos_] == '"') {
                in_str = false;
              }
              ++pos_;
              continue;
            }
            if (src_[pos_] == '"') {
              in_str = true;
              ++pos_;
              continue;
            }
            if (src_[pos_] == '*' && src_[pos_ + 1] == ')') {
              pos_ += 2;
              break;
            }
            if (src_[pos_] == '\n') {
              at_line_start_ = true;
            }
            ++pos_;
          }
          continue;
        }
      }
      break;
    }
  }

  Result<std::string> ScanString(SourceLoc loc) {
    const size_t open_pos = pos_;
    ++pos_;  // consume opening '"'
    std::optional<size_t> first_nl;
    std::string val;
    while (pos_ < src_.size()) {
      const char c = src_[pos_++];
      if (c == '"') {
        return val;
      }
      if (c == '\n' && !first_nl.has_value()) {
        first_nl = pos_;
      }
      if (c == '\\' && pos_ < src_.size()) {
        const char esc = src_[pos_++];
        switch (esc) {
          case 'n':
            val.push_back('\n');
            break;
          case 't':
            val.push_back('\t');
            break;
          case 'r':
            val.push_back('\r');
            break;
          case '\\':
            val.push_back('\\');
            break;
          case '"':
            val.push_back('"');
            break;
          case '\n':
            // Line continuation inside string literal.
            break;
          default:
            val.push_back(esc);
            break;
        }
      } else {
        val.push_back(c);
      }
    }
    if (diags_ != nullptr && first_nl.has_value()) {
      pos_ = *first_nl;
      at_line_start_ = true;
    } else if (pos_ <= open_pos) {
      pos_ = src_.size();
    }
    return std::unexpected(Error::Make(ErrorCode::kCompile, "unterminated string literal", loc));
  }

  bool TryScanBasedOrFillLiteral(size_t start, SourceLoc loc, bool at_bol,
                                 std::vector<Token>& out) {
    // Unbased unsized fill: `'0`, `'1`, `'x`, `'X`, `'z`, `'Z` (not followed by ident char).
    if (pos_ + 1 < src_.size()) {
      const char next = src_[pos_ + 1];
      const auto lc = static_cast<char>(std::tolower(static_cast<unsigned char>(next)));
      if ((lc == '0' || lc == '1' || lc == 'x' || lc == 'z') &&
          (pos_ + 2 >= src_.size() || !IsIdentCont(src_[pos_ + 2]))) {
        pos_ += 2;
        out.push_back(Token{
            .kind = TokenKind::kIntLiteral,
            .text = std::string(src_.substr(start, pos_ - start)),
            .loc = loc,
            .at_line_start = at_bol,
        });
        return true;
      }
    }

    // Unsized based literal: `'hFF`, `'sb1010`, `'d42`.
    size_t p = pos_ + 1;
    if (p < src_.size() && (src_[p] == 's' || src_[p] == 'S')) {
      ++p;
    }
    if (p < src_.size() && IsBaseSpecifier(src_[p])) {
      ++p;
      // Optional whitespace between base specifier and digits (IEEE 1800 §5.7.1).
      while (p < src_.size() && (src_[p] == ' ' || src_[p] == '\t')) {
        ++p;
      }
      const size_t digits_start = p;
      while (p < src_.size() && IsBasedDigit(src_[p])) {
        ++p;
      }
      if (p > digits_start) {
        pos_ = p;
        // Strip internal whitespace so downstream parsers see canonical `'hFF`.
        std::string canonical;
        for (size_t i = start; i < pos_; ++i) {
          if (src_[i] != ' ' && src_[i] != '\t') {
            canonical.push_back(src_[i]);
          }
        }
        out.push_back(Token{
            .kind = TokenKind::kIntLiteral,
            .text = std::move(canonical),
            .loc = loc,
            .at_line_start = at_bol,
        });
        return true;
      }
    }
    return false;
  }

  Result<Token> ScanNumber(SourceLoc loc, bool at_bol) {
    const size_t start = pos_;
    while (pos_ < src_.size() && (IsDigit(src_[pos_]) || src_[pos_] == '_')) {
      ++pos_;
    }

    // Check for sized based literal: `<width> ' [s|S] (b|o|d|h) <digits>` (allowing spaces).
    size_t look = pos_;
    while (look < src_.size() && (src_[look] == ' ' || src_[look] == '\t')) {
      ++look;
    }
    if (look < src_.size() && src_[look] == '\'') {
      size_t p = look + 1;
      if (p < src_.size() && (src_[p] == 's' || src_[p] == 'S')) {
        ++p;
      }
      if (p < src_.size() && IsBaseSpecifier(src_[p])) {
        ++p;
        while (p < src_.size() && (src_[p] == ' ' || src_[p] == '\t')) {
          ++p;
        }
        const size_t dstart = p;
        while (p < src_.size() && IsBasedDigit(src_[p])) {
          ++p;
        }
        if (p == dstart) {
          pos_ = p;
          return std::unexpected(
              Error::Make(ErrorCode::kCompile, "expected digits after base specifier", loc));
        }
        pos_ = p;
        std::string canonical;
        for (size_t i = start; i < pos_; ++i) {
          if (src_[i] != ' ' && src_[i] != '\t') {
            canonical.push_back(src_[i]);
          }
        }
        return Token{
            .kind = TokenKind::kIntLiteral,
            .text = std::move(canonical),
            .loc = loc,
            .at_line_start = at_bol,
        };
      }
    }

    // Check for real literal (decimal fraction or exponent).
    bool is_real = false;
    if (pos_ + 1 < src_.size() && src_[pos_] == '.' && IsDigit(src_[pos_ + 1])) {
      is_real = true;
      ++pos_;
      while (pos_ < src_.size() && (IsDigit(src_[pos_]) || src_[pos_] == '_')) {
        ++pos_;
      }
    }
    if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
      size_t epos = pos_ + 1;
      if (epos < src_.size() && (src_[epos] == '+' || src_[epos] == '-')) {
        ++epos;
      }
      if (epos < src_.size() && IsDigit(src_[epos])) {
        is_real = true;
        pos_ = epos;
        while (pos_ < src_.size() && (IsDigit(src_[pos_]) || src_[pos_] == '_')) {
          ++pos_;
        }
      }
    }

    // Check for time unit suffix (`10ns`, `1step`, `2.5us`).
    if (pos_ < src_.size() && IsIdentStart(src_[pos_])) {
      const size_t ustart = pos_;
      while (pos_ < src_.size() && IsIdentCont(src_[pos_])) {
        ++pos_;
      }
      const std::string_view unit = src_.substr(ustart, pos_ - ustart);
      if (IsTimeUnitStart(unit)) {
        return Token{
            .kind = TokenKind::kTimeLiteral,
            .text = std::string(src_.substr(start, pos_ - start)),
            .loc = loc,
            .at_line_start = at_bol,
        };
      }
      // Not a valid time unit: rewind so it lexes as a separate identifier.
      pos_ = ustart;
    }

    return Token{
        .kind = is_real ? TokenKind::kRealLiteral : TokenKind::kIntLiteral,
        .text = std::string(src_.substr(start, pos_ - start)),
        .loc = loc,
        .at_line_start = at_bol,
    };
  }

  Result<Token> ScanOperator(SourceLoc loc, bool at_bol) {
    const std::string_view rem = src_.substr(pos_);
    auto emit = [&](size_t n, TokenKind k) {
      const std::string_view t = rem.substr(0, n);
      pos_ += n;
      return Token{.kind = k, .text = std::string(t), .loc = loc, .at_line_start = at_bol};
    };

    // 4-char operators
    if (rem.starts_with("<<<="))
      return emit(4, TokenKind::kAShlEq);
    if (rem.starts_with(">>>="))
      return emit(4, TokenKind::kAShrEq);

    // 3-char operators
    if (rem.starts_with("==="))
      return emit(3, TokenKind::kEqEqEq);
    if (rem.starts_with("!=="))
      return emit(3, TokenKind::kBangEqEq);
    if (rem.starts_with("==?"))
      return emit(3, TokenKind::kEqEqQ);
    if (rem.starts_with("!=?"))
      return emit(3, TokenKind::kBangEqQ);
    if (rem.starts_with("<<<"))
      return emit(3, TokenKind::kAShl);
    if (rem.starts_with(">>>"))
      return emit(3, TokenKind::kAShr);
    if (rem.starts_with("<<="))
      return emit(3, TokenKind::kShlEq);
    if (rem.starts_with(">>="))
      return emit(3, TokenKind::kShrEq);
    if (rem.starts_with("->>"))
      return emit(3, TokenKind::kDoubleArrow);
    if (rem.starts_with("<->"))
      return emit(3, TokenKind::kEquiv);
    if (rem.starts_with("|->"))
      return emit(3, TokenKind::kPipeArrow);
    if (rem.starts_with("|=>"))
      return emit(3, TokenKind::kPipeEqArrow);
    if (rem.starts_with("+:-"))
      return emit(3, TokenKind::kPlusColonMinus);
    if (rem.starts_with("+:%"))
      return emit(3, TokenKind::kPlusColonPct);
    if (rem.starts_with("&&&"))
      return emit(3, TokenKind::kAmpAmp);

    // 2-char operators
    if (rem.starts_with("::"))
      return emit(2, TokenKind::kDoubleColon);
    if (rem.starts_with(":="))
      return emit(2, TokenKind::kColonEq);
    if (rem.starts_with(":/"))
      return emit(2, TokenKind::kColonSlash);
    if (rem.starts_with("=>"))
      return emit(2, TokenKind::kEqArrow);
    if (rem.starts_with(".*"))
      return emit(2, TokenKind::kDotStar);
    if (rem.starts_with("##"))
      return emit(2, TokenKind::kDoubleHash);
    if (rem.starts_with("**"))
      return emit(2, TokenKind::kPower);
    if (rem.starts_with("&&"))
      return emit(2, TokenKind::kAmpAmp);
    if (rem.starts_with("||"))
      return emit(2, TokenKind::kPipePipe);
    if (rem.starts_with("=="))
      return emit(2, TokenKind::kEqEq);
    if (rem.starts_with("!="))
      return emit(2, TokenKind::kBangEq);
    if (rem.starts_with("<="))
      return emit(2, TokenKind::kLe);
    if (rem.starts_with(">="))
      return emit(2, TokenKind::kGe);
    if (rem.starts_with("<<"))
      return emit(2, TokenKind::kShl);
    if (rem.starts_with(">>"))
      return emit(2, TokenKind::kShr);
    if (rem.starts_with("++"))
      return emit(2, TokenKind::kPlusPlus);
    if (rem.starts_with("--"))
      return emit(2, TokenKind::kMinusMinus);
    if (rem.starts_with("+="))
      return emit(2, TokenKind::kPlusEq);
    if (rem.starts_with("-="))
      return emit(2, TokenKind::kMinusEq);
    if (rem.starts_with("*="))
      return emit(2, TokenKind::kStarEq);
    if (rem.starts_with("/="))
      return emit(2, TokenKind::kSlashEq);
    if (rem.starts_with("%="))
      return emit(2, TokenKind::kPercentEq);
    if (rem.starts_with("&="))
      return emit(2, TokenKind::kAmpEq);
    if (rem.starts_with("|="))
      return emit(2, TokenKind::kPipeEq);
    if (rem.starts_with("^="))
      return emit(2, TokenKind::kCaretEq);
    if (rem.starts_with("+:"))
      return emit(2, TokenKind::kPlusColon);
    if (rem.starts_with("-:"))
      return emit(2, TokenKind::kMinusColon);
    if (rem.starts_with("->"))
      return emit(2, TokenKind::kArrow);
    if (rem.starts_with("~&"))
      return emit(2, TokenKind::kTildeAmp);
    if (rem.starts_with("~|"))
      return emit(2, TokenKind::kTildePipe);
    if (rem.starts_with("~^") || rem.starts_with("^~"))
      return emit(2, TokenKind::kTildeCaret);

    // 1-char punctuation & operators
    switch (rem[0]) {
      case '(':
        return emit(1, TokenKind::kLParen);
      case ')':
        return emit(1, TokenKind::kRParen);
      case '[':
        return emit(1, TokenKind::kLBracket);
      case ']':
        return emit(1, TokenKind::kRBracket);
      case '{':
        return emit(1, TokenKind::kLBrace);
      case '}':
        return emit(1, TokenKind::kRBrace);
      case ';':
        return emit(1, TokenKind::kSemicolon);
      case ':':
        return emit(1, TokenKind::kColon);
      case ',':
        return emit(1, TokenKind::kComma);
      case '.':
        return emit(1, TokenKind::kDot);
      case '?':
        return emit(1, TokenKind::kQuestion);
      case '@':
        return emit(1, TokenKind::kAt);
      case '#':
        return emit(1, TokenKind::kHash);
      case '=':
        return emit(1, TokenKind::kAssign);
      case '<':
        return emit(1, TokenKind::kLt);
      case '>':
        return emit(1, TokenKind::kGt);
      case '+':
        return emit(1, TokenKind::kPlus);
      case '-':
        return emit(1, TokenKind::kMinus);
      case '*':
        return emit(1, TokenKind::kStar);
      case '/':
        return emit(1, TokenKind::kSlash);
      case '%':
        return emit(1, TokenKind::kPercent);
      case '&':
        return emit(1, TokenKind::kAmp);
      case '|':
        return emit(1, TokenKind::kPipe);
      case '^':
        return emit(1, TokenKind::kCaret);
      case '~':
        return emit(1, TokenKind::kTilde);
      case '!':
        return emit(1, TokenKind::kBang);
      default:
        ++pos_;
        return std::unexpected(Error::Make(ErrorCode::kCompile,
                                           fmt::format("unexpected character '{}' (0x{:02x})",
                                                       rem[0], static_cast<unsigned char>(rem[0])),
                                           loc));
    }
  }

  void EmitLexDiag(DiagnosticCode code, std::string msg, SourceLoc loc, uint32_t len) const {
    if (diags_ == nullptr) {
      return;
    }
    Diagnostic d =
        Diagnostic::MakeError(code, std::move(msg),
                              sources_ != nullptr ? sources_->MakeSpan(loc, len)
                                                  : DiagnosticSpan::FromSourceLoc(loc, len));
    if (sources_ != nullptr) {
      sources_->EnrichDiagnostic(d, loc, expansion_id_);
    }
    diags_->Emit(std::move(d));
  }

  std::string_view src_;
  const SourceManager* sources_ = nullptr;
  uint32_t file_id_ = 0;
  uint32_t expansion_file_ = 0;
  uint32_t expansion_line_ = 0;
  SourceLoc fixed_origin_ = SourceLoc::Unknown();
  DiagnosticBag* diags_ = nullptr;
  uint32_t expansion_id_ = 0;
  size_t pos_ = 0;
  bool at_line_start_ = true;
};

}  // namespace

TokenKind LookupKeyword(std::string_view text) noexcept {
  static const std::unordered_map<std::string_view, TokenKind> kKeywords = {
      {"module", TokenKind::kKwModule},
      {"endmodule", TokenKind::kKwEndmodule},
      {"interface", TokenKind::kKwInterface},
      {"endinterface", TokenKind::kKwEndinterface},
      {"modport", TokenKind::kKwModport},
      {"clocking", TokenKind::kKwClocking},
      {"endclocking", TokenKind::kKwEndclocking},
      {"package", TokenKind::kKwPackage},
      {"endpackage", TokenKind::kKwEndpackage},
      {"program", TokenKind::kKwProgram},
      {"endprogram", TokenKind::kKwEndprogram},
      {"class", TokenKind::kKwClass},
      {"endclass", TokenKind::kKwEndclass},
      {"extends", TokenKind::kKwExtends},
      {"virtual", TokenKind::kKwVirtual},
      {"pure", TokenKind::kKwPure},
      {"extern", TokenKind::kKwExtern},
      {"new", TokenKind::kKwNew},
      {"super", TokenKind::kKwSuper},
      {"this", TokenKind::kKwThis},
      {"null", TokenKind::kKwNull},
      {"import", TokenKind::kKwImport},
      {"export", TokenKind::kKwExport},
      {"context", TokenKind::kKwContext},
      {"typedef", TokenKind::kKwTypedef},
      {"struct", TokenKind::kKwStruct},
      {"union", TokenKind::kKwUnion},
      {"enum", TokenKind::kKwEnum},
      {"packed", TokenKind::kKwPacked},
      {"tagged", TokenKind::kKwTagged},
      {"matches", TokenKind::kKwMatches},
      {"input", TokenKind::kKwInput},
      {"output", TokenKind::kKwOutput},
      {"inout", TokenKind::kKwInout},
      {"ref", TokenKind::kKwRef},
      {"const", TokenKind::kKwConst},
      {"static", TokenKind::kKwStatic},
      {"automatic", TokenKind::kKwAutomatic},
      {"local", TokenKind::kKwLocal},
      {"protected", TokenKind::kKwProtected},
      {"signed", TokenKind::kKwSigned},
      {"unsigned", TokenKind::kKwUnsigned},
      {"parameter", TokenKind::kKwParameter},
      {"localparam", TokenKind::kKwLocalparam},
      {"genvar", TokenKind::kKwGenvar},
      {"generate", TokenKind::kKwGenerate},
      {"endgenerate", TokenKind::kKwEndgenerate},
      {"logic", TokenKind::kKwLogic},
      {"reg", TokenKind::kKwReg},
      {"bit", TokenKind::kKwBit},
      {"wire", TokenKind::kKwWire},
      {"tri", TokenKind::kKwTri},
      {"tri0", TokenKind::kKwTri0},
      {"tri1", TokenKind::kKwTri1},
      {"wand", TokenKind::kKwWand},
      {"wor", TokenKind::kKwWor},
      {"supply0", TokenKind::kKwSupply0},
      {"supply1", TokenKind::kKwSupply1},
      {"integer", TokenKind::kKwInteger},
      {"int", TokenKind::kKwInt},
      {"shortint", TokenKind::kKwShortint},
      {"longint", TokenKind::kKwLongint},
      {"byte", TokenKind::kKwByte},
      {"time", TokenKind::kKwTime},
      {"realtime", TokenKind::kKwRealtime},
      {"real", TokenKind::kKwReal},
      {"shortreal", TokenKind::kKwShortreal},
      {"string", TokenKind::kKwString},
      {"event", TokenKind::kKwEvent},
      {"chandle", TokenKind::kKwChandle},
      {"void", TokenKind::kKwVoid},
      {"var", TokenKind::kKwVar},
      {"type", TokenKind::kKwType},
      {"assign", TokenKind::kKwAssign},
      {"deassign", TokenKind::kKwDeassign},
      {"force", TokenKind::kKwForce},
      {"release", TokenKind::kKwRelease},
      {"initial", TokenKind::kKwInitial},
      {"final", TokenKind::kKwFinal},
      {"always", TokenKind::kKwAlways},
      {"always_comb", TokenKind::kKwAlwaysComb},
      {"always_ff", TokenKind::kKwAlwaysFf},
      {"always_latch", TokenKind::kKwAlwaysLatch},
      {"begin", TokenKind::kKwBegin},
      {"end", TokenKind::kKwEnd},
      {"fork", TokenKind::kKwFork},
      {"join", TokenKind::kKwJoin},
      {"join_any", TokenKind::kKwJoinAny},
      {"join_none", TokenKind::kKwJoinNone},
      {"wait", TokenKind::kKwWait},
      {"disable", TokenKind::kKwDisable},
      {"if", TokenKind::kKwIf},
      {"else", TokenKind::kKwElse},
      {"unique", TokenKind::kKwUnique},
      {"unique0", TokenKind::kKwUnique0},
      {"priority", TokenKind::kKwPriority},
      {"case", TokenKind::kKwCase},
      {"casex", TokenKind::kKwCasex},
      {"casez", TokenKind::kKwCasez},
      {"inside", TokenKind::kKwInside},
      {"default", TokenKind::kKwDefault},
      {"endcase", TokenKind::kKwEndcase},
      {"for", TokenKind::kKwFor},
      {"foreach", TokenKind::kKwForeach},
      {"while", TokenKind::kKwWhile},
      {"do", TokenKind::kKwDo},
      {"repeat", TokenKind::kKwRepeat},
      {"forever", TokenKind::kKwForever},
      {"return", TokenKind::kKwReturn},
      {"break", TokenKind::kKwBreak},
      {"continue", TokenKind::kKwContinue},
      {"function", TokenKind::kKwFunction},
      {"endfunction", TokenKind::kKwEndfunction},
      {"task", TokenKind::kKwTask},
      {"endtask", TokenKind::kKwEndtask},
      {"posedge", TokenKind::kKwPosedge},
      {"negedge", TokenKind::kKwNegedge},
      {"edge", TokenKind::kKwEdge},
      {"or", TokenKind::kKwOr},
      {"iff", TokenKind::kKwIff},
      {"with", TokenKind::kKwWith},
      {"and", TokenKind::kKwAnd},
      {"nand", TokenKind::kKwNand},
      {"nor", TokenKind::kKwNor},
      {"xor", TokenKind::kKwXor},
      {"xnor", TokenKind::kKwXnor},
      {"buf", TokenKind::kKwBuf},
      {"not", TokenKind::kKwNot},
      {"bufif0", TokenKind::kKwBufif0},
      {"bufif1", TokenKind::kKwBufif1},
      {"notif0", TokenKind::kKwNotif0},
      {"notif1", TokenKind::kKwNotif1},
      {"assert", TokenKind::kKwAssert},
      {"assume", TokenKind::kKwAssume},
      {"cover", TokenKind::kKwCover},
      {"property", TokenKind::kKwProperty},
      {"endproperty", TokenKind::kKwEndproperty},
      {"sequence", TokenKind::kKwSequence},
      {"endsequence", TokenKind::kKwEndsequence},
      {"rand", TokenKind::kKwRand},
      {"randc", TokenKind::kKwRandc},
      {"constraint", TokenKind::kKwConstraint},
      {"covergroup", TokenKind::kKwCovergroup},
      {"endgroup", TokenKind::kKwEndgroup},
      {"coverpoint", TokenKind::kKwCoverpoint},
      {"cross", TokenKind::kKwCross},
  };
  const auto it = kKeywords.find(text);
  return it != kKeywords.end() ? it->second : TokenKind::kIdent;
}

std::string_view TokenKindName(TokenKind kind) noexcept {
  switch (kind) {
    case TokenKind::kEof:
      return "end of file";
    case TokenKind::kIdent:
      return "identifier";
    case TokenKind::kSystemIdent:
      return "system identifier";
    case TokenKind::kDirective:
      return "compiler directive";
    case TokenKind::kIntLiteral:
      return "integer literal";
    case TokenKind::kRealLiteral:
      return "real literal";
    case TokenKind::kTimeLiteral:
      return "time literal";
    case TokenKind::kStringLiteral:
      return "string literal";
    case TokenKind::kLParen:
      return "'('";
    case TokenKind::kRParen:
      return "')'";
    case TokenKind::kLBracket:
      return "'['";
    case TokenKind::kRBracket:
      return "']'";
    case TokenKind::kLBrace:
      return "'{'";
    case TokenKind::kRBrace:
      return "'}'";
    case TokenKind::kTickLBrace:
      return "\"'{\"";
    case TokenKind::kSemicolon:
      return "';'";
    case TokenKind::kColon:
      return "':'";
    case TokenKind::kDoubleColon:
      return "'::'";
    case TokenKind::kComma:
      return "','";
    case TokenKind::kDot:
      return "'.'";
    case TokenKind::kDotStar:
      return "'.*'";
    case TokenKind::kAssign:
      return "'='";
    case TokenKind::kLe:
      return "'<='";
    default:
      return "token";
  }
}

Result<std::vector<Token>> LexBuffer(const SourceManager& sources, uint32_t file_id,
                                     uint32_t expansion_file, uint32_t expansion_line,
                                     DiagnosticBag* diags) {
  const SourceFile* f = sources.GetFile(file_id);
  if (f == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, fmt::format("invalid file_id {}", file_id)));
  }
  Scanner scanner(f->content, &sources, file_id, expansion_file, expansion_line,
                  SourceLoc::Unknown(), diags, 0);
  return scanner.Run();
}

Result<std::vector<Token>> LexSnippet(std::string_view text, SourceLoc origin, DiagnosticBag* diags,
                                      const SourceManager* sources, uint32_t expansion_id) {
  Scanner scanner(text, sources, 0, origin.expansion_file, origin.expansion_line, origin, diags,
                  expansion_id);
  return scanner.Run();
}

}  // namespace svpp::lang
