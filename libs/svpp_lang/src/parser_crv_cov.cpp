#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

Result<ConstraintDecl> Parser::ParseConstraintDecl(bool is_static, bool is_extern) {
  const SourceLoc loc = Peek().loc;
  SVPP_RETURN_IF_ERROR(CheckUnsupportedGuard());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwConstraint, "'constraint'"));
  ConstraintDecl cdecl;
  cdecl.loc = loc;
  cdecl.is_static = is_static;
  cdecl.is_extern = is_extern;
  SVPP_ASSIGN_OR_RETURN(std::string first_name, ExpectIdent("constraint name"));
  if (Match(TokenKind::kDoubleColon)) {
    cdecl.class_scope = std::move(first_name);
    SVPP_ASSIGN_OR_RETURN(cdecl.name, ExpectIdent("constraint name after '::'"));
  } else {
    cdecl.name = std::move(first_name);
  }
  if (Match(TokenKind::kSemicolon)) {
    cdecl.is_extern = true;
    return cdecl;
  }
  SVPP_RETURN_IF_ERROR(ParseConstraintBlockItems(cdecl.items));
  return cdecl;
}

Status Parser::ParseConstraintBlockItems(std::vector<AstConstraintItem>& out) {
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in constraint block"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    auto item = ParseConstraintItem();
    if (!item.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(item).error());
      }
      RecordError(item.error());
      Synchronize(SyncScope::kBraceBlock);
      if (Check(TokenKind::kKwEndclass) || Check(TokenKind::kKwEndmodule)) {
        break;
      }
      continue;
    }
    out.push_back(std::move(*item));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' in constraint block"));
  return OkStatus();
}

Result<AstConstraintItem> Parser::ParseConstraintItem() {
  const SourceLoc loc = Peek().loc;

  // 1. `solve a, b before c, d;` (IEEE 1800 §18.5.10)
  if (Check(TokenKind::kIdent) && Peek().text == "solve") {
    Advance();
    AstSolveOrder so;
    do {
      SVPP_ASSIGN_OR_RETURN(std::string b, ExpectIdent("variable name in 'solve ... before'"));
      so.before.push_back(std::move(b));
    } while (Match(TokenKind::kComma));
    if (!Check(TokenKind::kIdent) || Peek().text != "before") {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, "expected 'before' in 'solve ... before' constraint", Peek().loc));
    }
    Advance();  // 'before'
    do {
      SVPP_ASSIGN_OR_RETURN(std::string a, ExpectIdent("variable name after 'before'"));
      so.after.push_back(std::move(a));
    } while (Match(TokenKind::kComma));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return AstConstraintItem{.node = std::move(so), .loc = loc};
  }

  // 2. `unique { a, b, c };` (IEEE 1800 §18.5.5)
  if (Match(TokenKind::kKwUnique)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'unique'"));
    AstUniqueConstraint uq;
    if (!Check(TokenKind::kRBrace)) {
      do {
        SVPP_ASSIGN_OR_RETURN(ExprPtr t, ParseExpr());
        uq.targets.push_back(std::move(t));
      } while (Match(TokenKind::kComma));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return AstConstraintItem{.node = std::move(uq), .loc = loc};
  }

  // 3. `foreach (arr[i]) { ... }` or `foreach (arr[i]) item;` (IEEE 1800 §18.5.8)
  if (Match(TokenKind::kKwForeach)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'foreach'"));
    SVPP_ASSIGN_OR_RETURN(std::string arr_name, ExpectIdent("array name in 'foreach'"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBracket, "'[' in 'foreach'"));
    SVPP_ASSIGN_OR_RETURN(std::string iter_var, ExpectIdent("iterator name in 'foreach'"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in 'foreach'"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' after 'foreach'"));
    AstForeachConstraint fe;
    fe.array_name = std::move(arr_name);
    fe.iter_var = std::move(iter_var);
    if (Check(TokenKind::kLBrace)) {
      SVPP_RETURN_IF_ERROR(ParseConstraintBlockItems(fe.body));
    } else {
      SVPP_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
      fe.body.push_back(std::move(single));
    }
    return AstConstraintItem{.node = std::move(fe), .loc = loc};
  }

  // 4. `if (cond) { ... } [else { ... }]` (IEEE 1800 §18.5.6)
  if (Match(TokenKind::kKwIf)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'if'"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    AstIfElseConstraint ie;
    ie.cond = std::move(cond);
    if (Check(TokenKind::kLBrace)) {
      SVPP_RETURN_IF_ERROR(ParseConstraintBlockItems(ie.then_body));
    } else {
      SVPP_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
      ie.then_body.push_back(std::move(single));
    }
    if (Match(TokenKind::kKwElse)) {
      if (Check(TokenKind::kLBrace)) {
        SVPP_RETURN_IF_ERROR(ParseConstraintBlockItems(ie.else_body));
      } else {
        SVPP_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
        ie.else_body.push_back(std::move(single));
      }
    }
    return AstConstraintItem{.node = std::move(ie), .loc = loc};
  }

  // 5. `disable soft <ref>;` (IEEE 1800 §18.5.14.2) & optional `soft` prefix (§18.5.14)
  if (Match(TokenKind::kKwDisable)) {
    if (!CheckIdentKw("soft")) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "expected 'soft' after 'disable' in constraint", loc));
    }
    Advance();  // 'soft'
    SVPP_ASSIGN_OR_RETURN(ExprPtr target, ParseExpr());
    (void)target;
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    AstConstraintExpr nop;
    nop.expr = std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"}, .loc = loc});
    return AstConstraintItem{.node = std::move(nop), .loc = loc};
  }
  // 5b. Optional `soft` prefix (IEEE 1800 §18.5.14)
  bool is_soft = false;
  if (Check(TokenKind::kIdent) && Peek().text == "soft" && !Peek(1).Is(TokenKind::kSemicolon) &&
      !Peek(1).Is(TokenKind::kAssign)) {
    Advance();
    is_soft = true;
  }

  // Parse left-hand expression without consuming `->` so `cond -> { ... }` works cleanly.
  SVPP_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExprPrec(1));

  // 6. Implication `cond -> { ... }` or `cond -> item;`
  if (Match(TokenKind::kArrow)) {
    AstImplicationConstraint imp;
    imp.cond = std::move(lhs);
    if (Check(TokenKind::kLBrace)) {
      SVPP_RETURN_IF_ERROR(ParseConstraintBlockItems(imp.body));
    } else {
      SVPP_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
      imp.body.push_back(std::move(single));
    }
    return AstConstraintItem{.node = std::move(imp), .loc = loc};
  }

  // 7. Biconditional `a <-> b;`
  if (Match(TokenKind::kEquiv)) {
    SVPP_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    lhs = std::make_unique<Expr>(Expr{
        .node = BinaryExpr{.op = BinaryOp::kIff, .lhs = std::move(lhs), .rhs = std::move(rhs)},
        .loc = loc,
    });
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return AstConstraintItem{
        .node = AstConstraintExpr{.expr = std::move(lhs), .is_soft = is_soft},
        .loc = loc,
    };
  }

  // 8. Weighted distribution `x dist { v := w, [lo:hi] :/ w };` (IEEE 1800 §18.5.4)
  if (Check(TokenKind::kIdent) && Peek().text == "dist") {
    Advance();  // 'dist'
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'dist'"));
    AstDistConstraint dc;
    dc.target = std::move(lhs);
    dc.is_soft = is_soft;
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      AstDistItem item;
      if (Match(TokenKind::kLBracket)) {
        SVPP_ASSIGN_OR_RETURN(item.low, ParseExpr());
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in dist range"));
        SVPP_ASSIGN_OR_RETURN(item.high, ParseExpr());
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in dist range"));
      } else {
        SVPP_ASSIGN_OR_RETURN(item.low, ParseExpr());
      }
      if (Match(TokenKind::kColonEq)) {
        item.is_per_range = false;
        SVPP_ASSIGN_OR_RETURN(item.weight, ParseExpr());
      } else if (Match(TokenKind::kColonSlash)) {
        item.is_per_range = true;
        SVPP_ASSIGN_OR_RETURN(item.weight, ParseExpr());
      } else {
        // Default weight `:= 1` per IEEE 1800 §18.5.4.
        item.is_per_range = false;
        item.weight =
            std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"}, .loc = Peek().loc});
      }
      dc.items.push_back(std::move(item));
      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' after 'dist' items"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return AstConstraintItem{.node = std::move(dc), .loc = loc};
  }

  // 9. Standard constraint expression `expr;`
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';' in constraint block"));
  return AstConstraintItem{
      .node = AstConstraintExpr{.expr = std::move(lhs), .is_soft = is_soft},
      .loc = loc,
  };
}

Result<CovergroupDecl> Parser::ParseCovergroupDecl() {
  const SourceLoc loc = Peek().loc;
  SVPP_RETURN_IF_ERROR(CheckUnsupportedGuard());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwCovergroup, "'covergroup'"));
  CovergroupDecl cg;
  cg.loc = loc;
  SVPP_ASSIGN_OR_RETURN(cg.name, ExpectIdent("covergroup name"));

  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(ParseSubprogramArgs(cg.args));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }

  if (Match(TokenKind::kAt)) {
    SVPP_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    cg.event = std::move(ev);
  } else if (Match(TokenKind::kKwWith)) {
    // `with function sample(int x, ...)` (IEEE 1800 §19.8.1)
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwFunction, "'function' after 'with'"));
    SVPP_ASSIGN_OR_RETURN(std::string fname, ExpectIdent("'sample'"));
    (void)fname;
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SVPP_RETURN_IF_ERROR(ParseSubprogramArgs(cg.sample_args));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  uint32_t anon_cp = 0;
  uint32_t anon_cx = 0;
  while (!AtEof() && !Check(TokenKind::kKwEndgroup)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    // `option.<name> = <expr>;` or `type_option.<name> = <expr>;`
    if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
        Peek(1).Is(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
      cg.options.push_back(std::move(opt));
      continue;
    }
    // Optional `label :` prefix before `coverpoint` or `cross`
    std::string label;
    if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
      label = Advance().text;
      Advance();  // ':'
    }
    if (Check(TokenKind::kKwCoverpoint)) {
      SVPP_ASSIGN_OR_RETURN(AstCoverpointDecl cp, ParseCoverpointDecl(std::move(label), anon_cp));
      cg.coverpoints.push_back(std::move(cp));
    } else if (Check(TokenKind::kKwCross)) {
      SVPP_ASSIGN_OR_RETURN(AstCrossDecl cx, ParseCrossDecl(std::move(label), anon_cx));
      cg.crosses.push_back(std::move(cx));
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          fmt::format("unexpected token '{}' inside covergroup '{}'", Peek().text, cg.name),
          Peek().loc));
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndgroup, "'endgroup'"));
  ConsumeOptionalEndLabel();
  return cg;
}

Result<AstCovOptionAssign> Parser::ParseCovOptionAssign() {
  AstCovOptionAssign opt;
  opt.loc = Peek().loc;
  opt.is_type_option = (Advance().text == "type_option");
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kDot, "'.'"));
  SVPP_ASSIGN_OR_RETURN(opt.name, ExpectIdent("coverage option name"));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
  SVPP_ASSIGN_OR_RETURN(opt.value, ParseExpr());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return opt;
}

Status Parser::ParseBinRangeList(std::vector<AstBinRange>& out) {
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in bin range list"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    if (Match(TokenKind::kLBracket)) {
      AstBinRange r;
      r.is_range = true;
      if (Match(TokenKind::kDollar)) {
        r.is_open_low = true;
      } else {
        SVPP_ASSIGN_OR_RETURN(r.low, ParseExpr());
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in bin range"));
      if (Match(TokenKind::kDollar)) {
        r.is_open_high = true;
      } else {
        SVPP_ASSIGN_OR_RETURN(r.high, ParseExpr());
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in bin range"));
      out.push_back(std::move(r));
    } else {
      AstBinRange r;
      r.is_range = false;
      SVPP_ASSIGN_OR_RETURN(r.low, ParseExpr());
      out.push_back(std::move(r));
    }
    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' in bin range list"));
  return OkStatus();
}

Result<AstTransStep> Parser::ParseTransStep() {
  AstTransStep step;
  if (Check(TokenKind::kLBrace)) {
    SVPP_RETURN_IF_ERROR(ParseBinRangeList(step.values));
  } else if (Match(TokenKind::kLBracket)) {
    AstBinRange r;
    r.is_range = true;
    SVPP_ASSIGN_OR_RETURN(r.low, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
    SVPP_ASSIGN_OR_RETURN(r.high, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    step.values.push_back(std::move(r));
  } else {
    AstBinRange r;
    r.is_range = false;
    SVPP_ASSIGN_OR_RETURN(r.low, ParseExpr());
    step.values.push_back(std::move(r));
  }
  // Optional repetition `[* m[:n]]`, `[-> m[:n]]`, `[= m[:n]]`
  if (Match(TokenKind::kLBracket)) {
    if (Match(TokenKind::kStar)) {
      step.repeat_kind = 1;
    } else if (Match(TokenKind::kArrow)) {
      step.repeat_kind = 2;
    } else if (Match(TokenKind::kAssign)) {
      step.repeat_kind = 3;
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, "expected '*', '->', or '=' in transition repeat", Peek().loc));
    }
    SVPP_ASSIGN_OR_RETURN(step.min_rep, ParseExpr());
    if (Match(TokenKind::kColon)) {
      SVPP_ASSIGN_OR_RETURN(step.max_rep, ParseExpr());
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
  }
  return step;
}

Result<AstBinDecl> Parser::ParseBinDecl() {
  AstBinDecl bd;
  bd.loc = Peek().loc;
  if (Check(TokenKind::kIdent) && Peek().text == "wildcard") {
    Advance();
    bd.is_wildcard = true;
  }
  const std::string kw = Advance().text;  // "bins" | "ignore_bins" | "illegal_bins"
  bool is_ignore = (kw == "ignore_bins");
  bool is_illegal = (kw == "illegal_bins");
  bool is_array = false;
  bool is_fixed_array = false;

  SVPP_ASSIGN_OR_RETURN(bd.name, ExpectIdent("bin name"));
  if (Match(TokenKind::kLBracket)) {
    if (Match(TokenKind::kRBracket)) {
      is_array = true;
    } else {
      is_fixed_array = true;
      SVPP_ASSIGN_OR_RETURN(bd.fixed_count, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'=' in bin declaration"));

  if (Match(TokenKind::kKwDefault)) {
    if (Check(TokenKind::kKwSequence)) {
      Advance();
      bd.kind = 10;  // BinKind::kDefaultSequence
    } else {
      bd.kind = 3;  // BinKind::kDefault
    }
    if (Match(TokenKind::kKwIff)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
      SVPP_ASSIGN_OR_RETURN(bd.iff_expr, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return bd;
  }

  if (Check(TokenKind::kLParen)) {
    // Transition bin list: `(a => b => c), (d => e) [iff (expr)];`
    do {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in transition bin"));
      std::vector<AstTransStep> seq;
      do {
        SVPP_ASSIGN_OR_RETURN(AstTransStep step, ParseTransStep());
        seq.push_back(std::move(step));
      } while (Match(TokenKind::kEqArrow));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' in transition bin"));
      bd.transitions.push_back(std::move(seq));
    } while (Match(TokenKind::kComma));
    if (Match(TokenKind::kKwIff)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
      SVPP_ASSIGN_OR_RETURN(bd.iff_expr, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    if (is_ignore) {
      bd.kind = 8;  // kIgnoreTransition
    } else if (is_illegal) {
      bd.kind = 9;  // kIllegalTransition
    } else if (is_array) {
      bd.kind = 7;  // kTransitionArray
    } else {
      bd.kind = 6;  // kTransition
    }
    return bd;
  }

  SVPP_RETURN_IF_ERROR(ParseBinRangeList(bd.ranges));
  // Optional `with (item ...)` bin filter (IEEE 1800-2023 §19.5.1.1) and/or `iff (expr)`.
  while (Check(TokenKind::kKwWith) || Check(TokenKind::kKwIff)) {
    if (Match(TokenKind::kKwWith)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'with'"));
      SVPP_ASSIGN_OR_RETURN(bd.with_expr, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    } else if (Match(TokenKind::kKwIff)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
      SVPP_ASSIGN_OR_RETURN(bd.iff_expr, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  if (is_ignore) {
    bd.kind = 4;  // kIgnore
  } else if (is_illegal) {
    bd.kind = 5;  // kIllegal
  } else if (is_array) {
    bd.kind = 1;  // kArray
  } else if (is_fixed_array) {
    bd.kind = 2;  // kFixedArray
  } else {
    bd.kind = 0;  // kExplicit
  }
  return bd;
}

Result<AstCoverpointDecl> Parser::ParseCoverpointDecl(std::string label, uint32_t& anon_counter) {
  AstCoverpointDecl cp;
  cp.loc = Peek().loc;
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwCoverpoint, "'coverpoint'"));
  SVPP_ASSIGN_OR_RETURN(cp.expr, ParseExpr());
  if (label.empty()) {
    if (const auto* id = std::get_if<IdentExpr>(&cp.expr->node); id != nullptr) {
      cp.name = id->name;
    } else if (const auto* mem = std::get_if<MemberExpr>(&cp.expr->node); mem != nullptr) {
      cp.name = mem->member;
    } else {
      cp.name = fmt::format("cp_{}", anon_counter++);
    }
  } else {
    cp.name = std::move(label);
  }
  if (Match(TokenKind::kKwIff)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
    SVPP_ASSIGN_OR_RETURN(cp.iff_expr, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  if (Match(TokenKind::kSemicolon)) {
    return cp;
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' or ';' after coverpoint"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
        Peek(1).Is(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
      cp.options.push_back(std::move(opt));
    } else if (Check(TokenKind::kIdent) &&
               (Peek().text == "bins" || Peek().text == "ignore_bins" ||
                Peek().text == "illegal_bins" ||
                (Peek().text == "wildcard" && Peek(1).Is(TokenKind::kIdent) &&
                 (Peek(1).text == "bins" || Peek(1).text == "ignore_bins" ||
                  Peek(1).text == "illegal_bins")))) {
      SVPP_ASSIGN_OR_RETURN(AstBinDecl bd, ParseBinDecl());
      cp.bins.push_back(std::move(bd));
    } else {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("unexpected token '{}' in coverpoint '{}'", Peek().text, cp.name),
                      Peek().loc));
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  return cp;
}

Result<AstCrossSelectExprPtr> Parser::ParseCrossSelectOr() {
  SVPP_ASSIGN_OR_RETURN(AstCrossSelectExprPtr lhs, ParseCrossSelectAnd());
  while (Match(TokenKind::kPipePipe)) {
    SVPP_ASSIGN_OR_RETURN(AstCrossSelectExprPtr rhs, ParseCrossSelectAnd());
    lhs = std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{
        .node = AstCrossBinOp{.is_or = true, .lhs = std::move(lhs), .rhs = std::move(rhs)}});
  }
  return lhs;
}

Result<AstCrossSelectExprPtr> Parser::ParseCrossSelectAnd() {
  SVPP_ASSIGN_OR_RETURN(AstCrossSelectExprPtr lhs, ParseCrossSelectAtom());
  while (Match(TokenKind::kAmpAmp)) {
    SVPP_ASSIGN_OR_RETURN(AstCrossSelectExprPtr rhs, ParseCrossSelectAtom());
    lhs = std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{
        .node = AstCrossBinOp{.is_or = false, .lhs = std::move(lhs), .rhs = std::move(rhs)}});
  }
  return lhs;
}

Result<AstCrossSelectExprPtr> Parser::ParseCrossSelectAtom() {
  if (Match(TokenKind::kBang)) {
    SVPP_ASSIGN_OR_RETURN(AstCrossSelectExprPtr op, ParseCrossSelectAtom());
    return std::make_unique<AstCrossSelectExpr>(
        AstCrossSelectExpr{.node = AstCrossNot{.operand = std::move(op)}});
  }
  if (Match(TokenKind::kLParen)) {
    SVPP_ASSIGN_OR_RETURN(AstCrossSelectExprPtr inner, ParseCrossSelectOr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return inner;
  }
  if (Check(TokenKind::kIdent) && Peek().text == "binsof") {
    Advance();  // 'binsof'
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'binsof'"));
    AstCrossBinsof bs;
    SVPP_ASSIGN_OR_RETURN(bs.coverpoint, ExpectIdent("coverpoint name in binsof()"));
    if (Match(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(bs.bin_name, ExpectIdent("bin name in binsof()"));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (Check(TokenKind::kIdent) && Peek().text == "intersect") {
      Advance();  // 'intersect'
      bs.has_intersect = true;
      SVPP_RETURN_IF_ERROR(ParseBinRangeList(bs.intersect_ranges));
    }
    return std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{.node = std::move(bs)});
  }
  return std::unexpected(
      Error::Make(ErrorCode::kCompile,
                  fmt::format("expected 'binsof(...)' in cross bin select, got '{}'", Peek().text),
                  Peek().loc));
}

Result<AstCrossDecl> Parser::ParseCrossDecl(std::string label, uint32_t& anon_counter) {
  AstCrossDecl cx;
  cx.loc = Peek().loc;
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwCross, "'cross'"));
  do {
    SVPP_ASSIGN_OR_RETURN(std::string cpname, ExpectIdent("coverpoint name in cross"));
    cx.coverpoints.push_back(std::move(cpname));
  } while (Match(TokenKind::kComma));
  cx.name = label.empty() ? fmt::format("cross_{}", anon_counter++) : std::move(label);
  if (Match(TokenKind::kKwIff)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
    SVPP_ASSIGN_OR_RETURN(cx.iff_expr, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  if (Match(TokenKind::kSemicolon)) {
    return cx;
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' or ';' after cross"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
        Peek(1).Is(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
      cx.options.push_back(std::move(opt));
    } else if (Check(TokenKind::kIdent) && (Peek().text == "bins" || Peek().text == "ignore_bins" ||
                                            Peek().text == "illegal_bins")) {
      AstCrossBinDecl cbd;
      cbd.loc = Peek().loc;
      const std::string kw = Advance().text;
      cbd.kind = (kw == "ignore_bins") ? 4 : ((kw == "illegal_bins") ? 5 : 0);
      SVPP_ASSIGN_OR_RETURN(cbd.name, ExpectIdent("cross bin name"));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
      SVPP_ASSIGN_OR_RETURN(cbd.select, ParseCrossSelectOr());
      if (Match(TokenKind::kKwIff)) {
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
        SVPP_ASSIGN_OR_RETURN(cbd.iff_expr, ParseExpr());
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      cx.bins.push_back(std::move(cbd));
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          fmt::format("unexpected token '{}' in cross '{}'", Peek().text, cx.name), Peek().loc));
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  return cx;
}

}  // namespace svpp::lang::detail
