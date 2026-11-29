// =============================================================================
// parser_sva_ext.cpp — IEEE 1800-2023 §16 Full SVA & §17 Checker Parser
// =============================================================================
//
// Parses:
//   - Full §16.9 sequence expressions:
//       * Delays: `##N`, `##[m:n]`, `##[m:$]`
//       * Repetitions: `[*m]`, `[*m:n]`, `[*m:$]`, `[*]`, `[+]`,
//                      `[->m]`, `[->m:n]`, `[->m:$]`, `[=m]`, `[=m:n]`, `[=m:$]`
//       * Composition: `throughout`, `within`, `intersect`, `and`, `or`
//       * Local variable match items: `(expr, v = data, w += 1)`
//   - Full §16.12 property expressions:
//       * Implications: `|->`, `|=>` (with arbitrary property consequents)
//       * Abort/disable: `disable iff`, `accept_on`, `reject_on`,
//                        `sync_accept_on`, `sync_reject_on`
//       * Liveness/temporal: `always`, `s_eventually`, `eventually [m:n]`,
//                            `until`, `s_until`, `until_with`, `s_until_with`
//       * Boolean property connectives: `not`, `and`, `or`, `if (...) ... else ...`
//   - §17 `checker name [(formal_args)]; ... endchecker`
// =============================================================================

#include <fmt/format.h>

#include <cstdlib>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

namespace {

bool IsSvaPropStartKw(const Token& t) noexcept {
  if (t.Is(TokenKind::kKwAlways) || t.Is(TokenKind::kKwNot) || t.Is(TokenKind::kKwIf) ||
      t.Is(TokenKind::kKwDisable) || t.Is(TokenKind::kAt)) {
    return true;
  }
  if (!t.Is(TokenKind::kIdent)) {
    return false;
  }
  return t.text == "accept_on" || t.text == "reject_on" || t.text == "sync_accept_on" ||
         t.text == "sync_reject_on" || t.text == "s_eventually" || t.text == "eventually" ||
         t.text == "strong" || t.text == "weak";
}

bool IsSvaUntilKw(const Token& t) noexcept {
  if (!t.Is(TokenKind::kIdent)) {
    return false;
  }
  return t.text == "until" || t.text == "s_until" || t.text == "until_with" ||
         t.text == "s_until_with";
}

bool IsExprContinuationAfterParen(const Token& t, const Token& next) noexcept {
  if (LookupInfix(t.kind).has_value() || t.Is(TokenKind::kQuestion) || t.Is(TokenKind::kDot) ||
      t.Is(TokenKind::kTick) || t.Is(TokenKind::kKwInside)) {
    return true;
  }
  if (t.Is(TokenKind::kLBracket) && !next.Is(TokenKind::kStar) && !next.Is(TokenKind::kArrow) &&
      !next.Is(TokenKind::kAssign) && !next.Is(TokenKind::kPlus)) {
    return true;
  }
  return false;
}

}  // namespace

bool Parser::CheckIdentKw(std::string_view kw) const noexcept {
  return Check(TokenKind::kIdent) && Peek().text == kw;
}

Status Parser::ParseSvaRangeBounds(uint32_t& r_min, uint32_t& r_max) {
  auto parse_bound_val = [&](uint32_t& out) -> Status {
    if (Check(TokenKind::kIntLiteral)) {
      const Token tok = Advance();
      out = static_cast<uint32_t>(std::strtoul(tok.text.c_str(), nullptr, 10));
      return OkStatus();
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("expected non-negative integer bound in SVA range, got '{}'", Peek().text),
        Peek().loc));
  };

  SVPP_RETURN_IF_ERROR(parse_bound_val(r_min));
  if (Match(TokenKind::kColon)) {
    if (Match(TokenKind::kDollar)) {
      r_max = kSvaUnbounded;
    } else {
      SVPP_RETURN_IF_ERROR(parse_bound_val(r_max));
    }
  } else {
    r_max = r_min;
  }
  return OkStatus();
}

Status Parser::ParseSvaDelayRange(uint32_t& d_min, uint32_t& d_max) {
  if (Match(TokenKind::kLBracket)) {
    if (Match(TokenKind::kStar)) {
      d_min = 0;
      d_max = kSvaUnbounded;
    } else if (Match(TokenKind::kPlus)) {
      d_min = 1;
      d_max = kSvaUnbounded;
    } else {
      SVPP_RETURN_IF_ERROR(ParseSvaRangeBounds(d_min, d_max));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    return OkStatus();
  }
  if (Match(TokenKind::kLParen)) {
    SVPP_RETURN_IF_ERROR(ParseSvaRangeBounds(d_min, d_max));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return OkStatus();
  }
  if (Check(TokenKind::kIntLiteral)) {
    const Token t0 = Advance();
    d_min = static_cast<uint32_t>(std::strtoul(t0.text.c_str(), nullptr, 10));
    d_max = d_min;
    return OkStatus();
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile, fmt::format("expected cycle delay after '##', got '{}'", Peek().text),
      Peek().loc));
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqExpr() {
  return ParseSvaSeqOr();
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqOr() {
  SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqAnd());
  while (Match(TokenKind::kKwOr)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqAnd());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kOr;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqAnd() {
  SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqIntersect());
  while (Match(TokenKind::kKwAnd)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqIntersect());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kAnd;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqIntersect() {
  SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqWithin());
  while (CheckIdentKw("intersect")) {
    const SourceLoc loc = Advance().loc;
    SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqWithin());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kIntersect;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqWithin() {
  SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqThroughout());
  while (CheckIdentKw("within")) {
    const SourceLoc loc = Advance().loc;
    SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqThroughout());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kWithin;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqThroughout() {
  SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqConcat());
  if (CheckIdentKw("throughout")) {
    const SourceLoc loc = Advance().loc;
    if (lhs->kind != SvaSeqExpr::Kind::kBool || lhs->expr == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kCompile,
                                         "LHS of 'throughout' must be a boolean expression", loc));
    }
    SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqThroughout());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kThroughout;
    node->expr = std::move(lhs->expr);
    node->rhs = std::move(rhs);
    node->loc = loc;
    return node;
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqConcat() {
  SvaSeqExprPtr lhs;
  if (Match(TokenKind::kDoubleHash)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    uint32_t d_min = 0;
    uint32_t d_max = 0;
    SVPP_RETURN_IF_ERROR(ParseSvaDelayRange(d_min, d_max));
    SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqRepeat());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kConcat;
    node->lhs = nullptr;
    node->rhs = std::move(rhs);
    node->min_val = d_min;
    node->max_val = d_max;
    node->loc = loc;
    lhs = std::move(node);
  } else {
    SVPP_ASSIGN_OR_RETURN(lhs, ParseSvaSeqRepeat());
  }

  while (Match(TokenKind::kDoubleHash)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    uint32_t d_min = 0;
    uint32_t d_max = 0;
    SVPP_RETURN_IF_ERROR(ParseSvaDelayRange(d_min, d_max));
    SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqRepeat());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kConcat;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->min_val = d_min;
    node->max_val = d_max;
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqRepeat() {
  SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr atom, ParseSvaSeqAtom());
  while (Check(TokenKind::kLBracket)) {
    const TokenKind k1 = Peek(1).kind;
    const bool is_plus_rep = (k1 == TokenKind::kPlus && Peek(2).Is(TokenKind::kRBracket));
    if (k1 != TokenKind::kStar && k1 != TokenKind::kArrow && k1 != TokenKind::kAssign &&
        !is_plus_rep) {
      break;
    }
    const SourceLoc loc = Advance().loc;  // '['
    SvaRepeatKind rk = SvaRepeatKind::kConsecutive;
    uint32_t r_min = 0;
    uint32_t r_max = 0;
    if (Match(TokenKind::kStar)) {
      rk = SvaRepeatKind::kConsecutive;
      if (Check(TokenKind::kRBracket)) {
        r_min = 0;
        r_max = kSvaUnbounded;
      } else {
        SVPP_RETURN_IF_ERROR(ParseSvaRangeBounds(r_min, r_max));
      }
    } else if (Match(TokenKind::kPlus)) {
      rk = SvaRepeatKind::kConsecutive;
      r_min = 1;
      r_max = kSvaUnbounded;
    } else if (Match(TokenKind::kArrow)) {
      rk = SvaRepeatKind::kGoto;
      SVPP_RETURN_IF_ERROR(ParseSvaRangeBounds(r_min, r_max));
    } else if (Match(TokenKind::kAssign)) {
      rk = SvaRepeatKind::kNonConsecutive;
      SVPP_RETURN_IF_ERROR(ParseSvaRangeBounds(r_min, r_max));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    auto rep = std::make_unique<SvaSeqExpr>();
    rep->kind = SvaSeqExpr::Kind::kRepeat;
    rep->lhs = std::move(atom);
    rep->repeat_kind = rk;
    rep->min_val = r_min;
    rep->max_val = r_max;
    rep->loc = loc;
    atom = std::move(rep);
  }
  return atom;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqAtom() {
  const SourceLoc loc = Peek().loc;
  if (Check(TokenKind::kLParen)) {
    const size_t saved_pos = pos_;
    Advance();  // '('
    auto inner_res = ParseSvaSeqExpr();
    if (inner_res.has_value()) {
      std::vector<SvaLocalAssignAst> match_items;
      bool match_err = false;
      while (Match(TokenKind::kComma)) {
        if (!Check(TokenKind::kIdent)) {
          match_err = true;
          break;
        }
        const SourceLoc mloc = Peek().loc;
        std::string vname = Advance().text;
        SvaLocalAssignAst ma;
        ma.var_name = std::move(vname);
        ma.loc = mloc;
        if (Match(TokenKind::kAssign)) {
          auto rhs_r = ParseExpr();
          if (!rhs_r.has_value()) {
            match_err = true;
            break;
          }
          ma.rhs = std::move(*rhs_r);
        } else if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
          Advance();
          auto rhs_r = ParseExpr();
          if (!rhs_r.has_value()) {
            match_err = true;
            break;
          }
          ma.compound_op = cop;
          ma.rhs = std::move(*rhs_r);
        } else if (Match(TokenKind::kPlusPlus)) {
          ma.compound_op = BinaryOp::kAdd;
          ma.rhs = std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"}, .loc = mloc});
        } else if (Match(TokenKind::kMinusMinus)) {
          ma.compound_op = BinaryOp::kSub;
          ma.rhs = std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"}, .loc = mloc});
        } else {
          match_err = true;
          break;
        }
        match_items.push_back(std::move(ma));
      }
      if (!match_err && Match(TokenKind::kRParen)) {
        const bool is_complex_seq =
            !match_items.empty() || (*inner_res)->kind != SvaSeqExpr::Kind::kBool;
        if (is_complex_seq || !IsExprContinuationAfterParen(Peek(), Peek(1))) {
          if (!match_items.empty()) {
            auto mi = std::make_unique<SvaSeqExpr>();
            mi->kind = SvaSeqExpr::Kind::kMatchItem;
            mi->lhs = std::move(*inner_res);
            mi->match_items = std::move(match_items);
            mi->loc = loc;
            return mi;
          }
          return std::move(*inner_res);
        }
      }
    }
    pos_ = saved_pos;
  }

  SVPP_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
  auto node = std::make_unique<SvaSeqExpr>();
  node->kind = SvaSeqExpr::Kind::kBool;
  node->expr = std::move(e);
  node->loc = loc;
  return node;
}

Result<SvaPropExprPtr> Parser::ParseSvaPropExpr() {
  const SourceLoc loc = Peek().loc;

  if (CheckIdentKw("accept_on") || CheckIdentKw("reject_on") || CheckIdentKw("sync_accept_on") ||
      CheckIdentKw("sync_reject_on")) {
    const std::string kw = Advance().text;
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr sub, ParseSvaPropExpr());
    auto p = std::make_unique<SvaPropExpr>();
    if (kw == "accept_on") {
      p->kind = SvaPropExpr::Kind::kAcceptOn;
    } else if (kw == "reject_on") {
      p->kind = SvaPropExpr::Kind::kRejectOn;
    } else if (kw == "sync_accept_on") {
      p->kind = SvaPropExpr::Kind::kSyncAcceptOn;
    } else {
      p->kind = SvaPropExpr::Kind::kSyncRejectOn;
    }
    p->cond = std::move(cond);
    p->lhs = std::move(sub);
    p->loc = loc;
    return p;
  }

  if (Match(TokenKind::kKwAlways)) {
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kAlways;
    p->loc = loc;
    if (Match(TokenKind::kLBracket)) {
      p->has_range = true;
      SVPP_RETURN_IF_ERROR(ParseSvaRangeBounds(p->range_min, p->range_max));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
    SVPP_ASSIGN_OR_RETURN(p->lhs, ParseSvaPropExpr());
    return p;
  }

  if (CheckIdentKw("s_eventually") || CheckIdentKw("eventually")) {
    const bool is_strong = (Advance().text == "s_eventually");
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = is_strong ? SvaPropExpr::Kind::kSEventually : SvaPropExpr::Kind::kEventually;
    p->is_strong = is_strong;
    p->loc = loc;
    if (Match(TokenKind::kLBracket)) {
      p->has_range = true;
      SVPP_RETURN_IF_ERROR(ParseSvaRangeBounds(p->range_min, p->range_max));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
    SVPP_ASSIGN_OR_RETURN(p->lhs, ParseSvaPropExpr());
    return p;
  }

  if (Match(TokenKind::kKwIf)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr then_p, ParseSvaPropExpr());
    SvaPropExprPtr else_p;
    if (Match(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(else_p, ParseSvaPropExpr());
    }
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kIfElse;
    p->cond = std::move(cond);
    p->lhs = std::move(then_p);
    p->rhs = std::move(else_p);
    p->loc = loc;
    return p;
  }

  return ParseSvaPropOr();
}

Result<SvaPropExprPtr> Parser::ParseSvaPropOr() {
  SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr lhs, ParseSvaPropAnd());
  while (Match(TokenKind::kKwOr) || Match(TokenKind::kKwIff)) {
    const Token op_tok = tokens_[pos_ - 1];
    SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropAnd());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = op_tok.Is(TokenKind::kKwIff) ? SvaPropExpr::Kind::kAnd : SvaPropExpr::Kind::kOr;
    p->lhs = std::move(lhs);
    p->rhs = std::move(rhs);
    p->loc = op_tok.loc;
    lhs = std::move(p);
  }
  return lhs;
}

Result<SvaPropExprPtr> Parser::ParseSvaPropAnd() {
  SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr lhs, ParseSvaPropImpl());
  while (Match(TokenKind::kKwAnd)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropImpl());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kAnd;
    p->lhs = std::move(lhs);
    p->rhs = std::move(rhs);
    p->loc = loc;
    lhs = std::move(p);
  }
  return lhs;
}

Result<SvaPropExprPtr> Parser::ParseSvaPropImpl() {
  const SourceLoc loc = Peek().loc;

  if (Match(TokenKind::kKwNot)) {
    SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr sub, ParseSvaPropImpl());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kNot;
    p->lhs = std::move(sub);
    p->loc = loc;
    return p;
  }

  if (CheckIdentKw("strong") || CheckIdentKw("weak")) {
    const bool is_strong = (Advance().text == "strong");
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr s, ParseSvaSeqExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kSequence;
    p->is_strong = is_strong;
    p->seq = std::move(s);
    p->loc = loc;
    return p;
  }

  // Handle parenthesized property expression `(always p)`, `(req |-> ack)`, `(a s_until b)`, etc.
  if (Check(TokenKind::kLParen)) {
    if (IsSvaPropStartKw(Peek(1))) {
      Advance();  // '('
      SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr inner, ParseSvaPropExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      // Allow trailing `until` / `s_until` / `until_with` / `s_until_with` on parenthesized prop.
      if (IsSvaUntilKw(Peek())) {
        const std::string ukw = Advance().text;
        SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropExpr());
        auto up = std::make_unique<SvaPropExpr>();
        if (ukw == "s_until") {
          up->kind = SvaPropExpr::Kind::kSUntil;
        } else if (ukw == "until_with") {
          up->kind = SvaPropExpr::Kind::kUntilWith;
        } else if (ukw == "s_until_with") {
          up->kind = SvaPropExpr::Kind::kSUntilWith;
        } else {
          up->kind = SvaPropExpr::Kind::kUntil;
        }
        up->lhs = std::move(inner);
        up->rhs = std::move(rhs);
        up->loc = loc;
        return up;
      }
      return inner;
    }

    // Speculatively check if `(` wraps a property-level implication or until (`(a |-> b)`).
    const size_t saved_pos = pos_;
    Advance();  // '('
    auto try_seq = ParseSvaSeqExpr();
    if (try_seq.has_value() &&
        (Check(TokenKind::kPipeArrow) || Check(TokenKind::kPipeEqArrow) || IsSvaUntilKw(Peek()))) {
      pos_ = saved_pos + 1u;
      SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr inner, ParseSvaPropExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (IsSvaUntilKw(Peek())) {
        const std::string ukw = Advance().text;
        SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropExpr());
        auto up = std::make_unique<SvaPropExpr>();
        if (ukw == "s_until") {
          up->kind = SvaPropExpr::Kind::kSUntil;
        } else if (ukw == "until_with") {
          up->kind = SvaPropExpr::Kind::kUntilWith;
        } else if (ukw == "s_until_with") {
          up->kind = SvaPropExpr::Kind::kSUntilWith;
        } else {
          up->kind = SvaPropExpr::Kind::kUntil;
        }
        up->lhs = std::move(inner);
        up->rhs = std::move(rhs);
        up->loc = loc;
        return up;
      }
      return inner;
    }
    pos_ = saved_pos;
  }

  // Otherwise parse a sequence expression, then check for `|->`, `|=>`, or `until*`.
  SVPP_ASSIGN_OR_RETURN(SvaSeqExprPtr seq, ParseSvaSeqExpr());

  if (Match(TokenKind::kPipeArrow) || Match(TokenKind::kPipeEqArrow)) {
    const bool non_overlap = tokens_[pos_ - 1].Is(TokenKind::kPipeEqArrow);
    SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropExpr());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = non_overlap ? SvaPropExpr::Kind::kNonOverlapImpl : SvaPropExpr::Kind::kOverlapImpl;
    p->seq = std::move(seq);
    p->rhs = std::move(rhs);
    p->loc = loc;
    return p;
  }

  auto base = std::make_unique<SvaPropExpr>();
  base->kind = SvaPropExpr::Kind::kSequence;
  base->seq = std::move(seq);
  base->loc = loc;

  if (IsSvaUntilKw(Peek())) {
    const std::string ukw = Advance().text;
    SVPP_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropExpr());
    auto up = std::make_unique<SvaPropExpr>();
    if (ukw == "s_until") {
      up->kind = SvaPropExpr::Kind::kSUntil;
    } else if (ukw == "until_with") {
      up->kind = SvaPropExpr::Kind::kUntilWith;
    } else if (ukw == "s_until_with") {
      up->kind = SvaPropExpr::Kind::kSUntilWith;
    } else {
      up->kind = SvaPropExpr::Kind::kUntil;
    }
    up->lhs = std::move(base);
    up->rhs = std::move(rhs);
    up->loc = loc;
    return up;
  }

  return base;
}

Status Parser::ParseCheckerPortList(std::vector<PortDecl>& out) {
  PortDir sticky_dir = PortDir::kInput;
  DataType sticky_type;
  bool sticky_untyped = true;

  while (!AtEof() && !Check(TokenKind::kRParen)) {
    const SourceLoc loc = Peek().loc;
    if (IsDirectionToken(Peek().kind)) {
      sticky_dir = TokenToPortDir(Advance().kind);
      sticky_type = DataType{};
      sticky_untyped = true;
    }
    if (CheckIdentKw("untyped")) {
      Advance();
      sticky_type = DataType{};
      sticky_untyped = true;
    } else if (IsBuiltinTypeStart(Peek().kind)) {
      SVPP_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      sticky_untyped = false;
    } else if (Check(TokenKind::kLBracket)) {
      sticky_type = DataType{};
      SVPP_RETURN_IF_ERROR(ParsePackedDims(sticky_type.packed_dims));
      sticky_untyped = false;
    } else if (IsNamedTypeBeforeIdent()) {
      SVPP_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      sticky_untyped = false;
    }

    SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("checker formal arg name"));
    PortDecl port;
    port.dir = sticky_dir;
    port.type = CloneDataType(sticky_type);
    port.name = std::move(name);
    port.is_untyped = sticky_untyped;
    port.loc = loc;
    SVPP_RETURN_IF_ERROR(ParseUnpackedDims(port.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SVPP_ASSIGN_OR_RETURN(port.default_value, ParseExpr());
    }
    out.push_back(std::move(port));

    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  return OkStatus();
}

Result<ModuleDecl> Parser::ParseCheckerDecl() {
  const Token kw = Advance();  // contextual keyword 'checker'
  ModuleDecl chk;
  chk.is_checker = true;
  chk.loc = kw.loc;
  SVPP_ASSIGN_OR_RETURN(chk.name, ExpectIdent("checker name"));

  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(ParseCheckerPortList(chk.ports));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  while (!AtEof() && !CheckIdentKw("endchecker")) {
    const size_t loop_pos = pos_;
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (auto ist = ParseModuleItem(chk.items); !ist.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(ist).error());
      }
      RecordError(ist.error());
      Synchronize(SyncScope::kModule);
      if (pos_ == loop_pos && !CheckIdentKw("endchecker")) {
        Advance();
      }
      continue;
    }
  }

  if (!CheckIdentKw("endchecker")) {
    return std::unexpected(Error::Make(ErrorCode::kCompile,
                                       fmt::format("expected 'endchecker', got '{}'", Peek().text),
                                       Peek().loc));
  }
  Advance();  // 'endchecker'
  ConsumeOptionalEndLabel();
  return chk;
}

}  // namespace svpp::lang::detail
