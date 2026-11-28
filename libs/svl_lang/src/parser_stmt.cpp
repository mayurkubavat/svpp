#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"

namespace svl::lang::detail {

Result<StmtPtr> Parser::ParseStmt() {
  SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
  const Token& t = Peek();
  const SourceLoc loc = t.loc;

  // Empty statement `;`
  if (Match(TokenKind::kSemicolon)) {
    return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = loc});
  }

  // `begin [: label] ... end`
  if (Match(TokenKind::kKwBegin)) {
    BlockStmt blk;
    if (Match(TokenKind::kColon)) {
      SVL_ASSIGN_OR_RETURN(blk.label, ExpectIdent("block label"));
    }
    while (!AtEof() && !Check(TokenKind::kKwEnd)) {
      SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
      if (LooksLikeLocalVarDecl()) {
        SVL_RETURN_IF_ERROR(ParseLocalVarDeclList(blk.local_vars));
        continue;
      }
      SVL_ASSIGN_OR_RETURN(StmtPtr s, ParseStmt());
      blk.stmts.push_back(std::move(s));
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEnd, "'end'"));
    ConsumeOptionalEndLabel();
    return std::make_unique<Stmt>(Stmt{.node = std::move(blk), .loc = loc});
  }

  // `fork [: label] ... join | join_any | join_none`
  if (Match(TokenKind::kKwFork)) {
    ForkStmt fk;
    if (Match(TokenKind::kColon)) {
      SVL_ASSIGN_OR_RETURN(fk.label, ExpectIdent("fork label"));
    }
    while (!AtEof() && !Check(TokenKind::kKwJoin) && !Check(TokenKind::kKwJoinAny) &&
           !Check(TokenKind::kKwJoinNone)) {
      SVL_ASSIGN_OR_RETURN(StmtPtr b, ParseStmt());
      fk.branches.push_back(std::move(b));
    }
    if (Match(TokenKind::kKwJoin)) {
      fk.join_kind = ForkJoinKind::kJoin;
    } else if (Match(TokenKind::kKwJoinAny)) {
      fk.join_kind = ForkJoinKind::kJoinAny;
    } else if (Match(TokenKind::kKwJoinNone)) {
      fk.join_kind = ForkJoinKind::kJoinNone;
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, "expected 'join', 'join_any', or 'join_none'", Peek().loc));
    }
    ConsumeOptionalEndLabel();
    return std::make_unique<Stmt>(Stmt{.node = std::move(fk), .loc = loc});
  }

  // Optional `unique` / `unique0` / `priority` prefix on `if` / `case`.
  if (Check(TokenKind::kKwUnique) || Check(TokenKind::kKwUnique0) ||
      Check(TokenKind::kKwPriority)) {
    Advance();
  }

  // `if (cond) stmt [else stmt]`
  if (Match(TokenKind::kKwIf)) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVL_ASSIGN_OR_RETURN(StmtPtr then_b, ParseStmt());
    StmtPtr else_b;
    if (Match(TokenKind::kKwElse)) {
      SVL_ASSIGN_OR_RETURN(else_b, ParseStmt());
    }
    return std::make_unique<Stmt>(Stmt{.node = IfStmt{.cond = std::move(cond),
                                                      .then_branch = std::move(then_b),
                                                      .else_branch = std::move(else_b)},
                                       .loc = loc});
  }

  // `case` / `casex` / `casez` [inside]
  if (Check(TokenKind::kKwCase) || Check(TokenKind::kKwCasex) || Check(TokenKind::kKwCasez)) {
    const Token ckw = Advance();
    CaseStmt cs;
    if (ckw.Is(TokenKind::kKwCasex)) {
      cs.kind = CaseKind::kCasex;
    } else if (ckw.Is(TokenKind::kKwCasez)) {
      cs.kind = CaseKind::kCasez;
    } else {
      cs.kind = CaseKind::kCase;
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(cs.selector, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (Match(TokenKind::kKwInside)) {
      cs.kind = CaseKind::kCaseInside;
    }
    while (!AtEof() && !Check(TokenKind::kKwEndcase)) {
      CaseItem item;
      if (Match(TokenKind::kKwDefault)) {
        item.is_default = true;
        (void)Match(TokenKind::kColon);
      } else {
        do {
          SVL_ASSIGN_OR_RETURN(ExprPtr pat, ParseExpr());
          item.patterns.push_back(std::move(pat));
        } while (Match(TokenKind::kComma));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
      }
      SVL_ASSIGN_OR_RETURN(item.body, ParseStmt());
      cs.items.push_back(std::move(item));
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEndcase, "'endcase'"));
    return std::make_unique<Stmt>(Stmt{.node = std::move(cs), .loc = loc});
  }

  // `for (init; cond; step) body`
  if (Match(TokenKind::kKwFor)) {
    return ParseForStmt(loc);
  }

  // `foreach (arr[i, j]) body`
  if (Match(TokenKind::kKwForeach)) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    ForeachStmt fe;
    SVL_ASSIGN_OR_RETURN(std::string arr_name, ExpectIdent("foreach array"));
    fe.array_expr = std::make_unique<Expr>(
        Expr{.node = IdentExpr{.package_scope = {}, .name = std::move(arr_name)}, .loc = loc});
    while (Match(TokenKind::kDot)) {
      SVL_ASSIGN_OR_RETURN(std::string mem, ExpectIdent("foreach member"));
      fe.array_expr = std::make_unique<Expr>(
          Expr{.node = MemberExpr{.base = std::move(fe.array_expr), .member = std::move(mem)},
               .loc = loc});
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBracket, "'['"));
    do {
      if (Check(TokenKind::kIdent)) {
        fe.loop_vars.push_back(Advance().text);
      } else {
        fe.loop_vars.emplace_back();
      }
    } while (Match(TokenKind::kComma));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVL_ASSIGN_OR_RETURN(fe.body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{.node = std::move(fe), .loc = loc});
  }

  // `while (cond) body`
  if (Match(TokenKind::kKwWhile)) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{
        .node = WhileStmt{.is_do_while = false, .cond = std::move(cond), .body = std::move(body)},
        .loc = loc});
  }

  // `do body while (cond);`
  if (Match(TokenKind::kKwDo)) {
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwWhile, "'while'"));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{
        .node = WhileStmt{.is_do_while = true, .cond = std::move(cond), .body = std::move(body)},
        .loc = loc});
  }

  // `repeat (count) body`
  if (Match(TokenKind::kKwRepeat)) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ExprPtr count, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(
        Stmt{.node = RepeatStmt{.count = std::move(count), .body = std::move(body)}, .loc = loc});
  }

  // `forever body`
  if (Match(TokenKind::kKwForever)) {
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{.node = ForeverStmt{.body = std::move(body)}, .loc = loc});
  }

  // `#delay stmt`
  if (Match(TokenKind::kHash)) {
    SVL_ASSIGN_OR_RETURN(ExprPtr delay, ParseDelayExpr());
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(
        Stmt{.node = DelayStmt{.delay = std::move(delay), .body = std::move(body)}, .loc = loc});
  }

  // `##cycles stmt`
  if (Match(TokenKind::kDoubleHash)) {
    SVL_ASSIGN_OR_RETURN(ExprPtr cycles, ParseDelayExpr());
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{
        .node = CycleDelayStmt{.cycles = std::move(cycles), .body = std::move(body)}, .loc = loc});
  }

  // `@(event) stmt` or `@* stmt`
  if (Match(TokenKind::kAt)) {
    SVL_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(
        Stmt{.node = EventCtrlStmt{.control = std::move(ev), .body = std::move(body)}, .loc = loc});
  }

  // `wait fork;` or `wait (cond) stmt`
  if (Match(TokenKind::kKwWait)) {
    if (Match(TokenKind::kKwFork)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return std::make_unique<Stmt>(Stmt{
          .node = WaitStmt{.is_wait_fork = true, .cond = nullptr, .body = nullptr}, .loc = loc});
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{
        .node = WaitStmt{.is_wait_fork = false, .cond = std::move(cond), .body = std::move(body)},
        .loc = loc});
  }

  // `disable fork;` or `disable block_name;`
  if (Match(TokenKind::kKwDisable)) {
    if (Match(TokenKind::kKwFork)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return std::make_unique<Stmt>(
          Stmt{.node = DisableStmt{.is_disable_fork = true, .target_block = {}}, .loc = loc});
    }
    SVL_ASSIGN_OR_RETURN(std::string target, ExpectIdent("disable target"));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(
        Stmt{.node = DisableStmt{.is_disable_fork = false, .target_block = std::move(target)},
             .loc = loc});
  }

  // `-> ev;` or `->> ev;`
  if (Check(TokenKind::kArrow) || Check(TokenKind::kDoubleArrow)) {
    const bool nb = Advance().Is(TokenKind::kDoubleArrow);
    SVL_ASSIGN_OR_RETURN(ExprPtr ev, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(
        Stmt{.node = TriggerStmt{.non_blocking = nb, .event_expr = std::move(ev)}, .loc = loc});
  }

  // `force` / `release` / procedural `assign` / `deassign`
  if (Check(TokenKind::kKwForce) || Check(TokenKind::kKwRelease) || Check(TokenKind::kKwAssign) ||
      Check(TokenKind::kKwDeassign)) {
    const Token fkw = Advance();
    ForceReleaseStmt fr;
    if (fkw.Is(TokenKind::kKwForce))
      fr.kind = ForceReleaseStmt::Kind::kForce;
    else if (fkw.Is(TokenKind::kKwRelease))
      fr.kind = ForceReleaseStmt::Kind::kRelease;
    else if (fkw.Is(TokenKind::kKwAssign))
      fr.kind = ForceReleaseStmt::Kind::kAssign;
    else
      fr.kind = ForceReleaseStmt::Kind::kDeassign;

    SVL_ASSIGN_OR_RETURN(fr.lhs, ParseExpr());
    if (fr.kind == ForceReleaseStmt::Kind::kForce || fr.kind == ForceReleaseStmt::Kind::kAssign) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
      SVL_ASSIGN_OR_RETURN(fr.rhs, ParseExpr());
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{.node = std::move(fr), .loc = loc});
  }

  // `return [expr];` / `break;` / `continue;`
  if (Match(TokenKind::kKwReturn)) {
    ExprPtr val;
    if (!Check(TokenKind::kSemicolon)) {
      SVL_ASSIGN_OR_RETURN(val, ParseExpr());
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{.node = ReturnStmt{.value = std::move(val)}, .loc = loc});
  }
  if (Match(TokenKind::kKwBreak)) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{.node = BreakStmt{}, .loc = loc});
  }
  if (Match(TokenKind::kKwContinue)) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{.node = ContinueStmt{}, .loc = loc});
  }

  // Optional label before immediate `assert` / `assume` / `cover` (`lbl: assert (c) ...;`)
  if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon) &&
      (Peek(2).Is(TokenKind::kKwAssert) || Peek(2).Is(TokenKind::kKwAssume) ||
       Peek(2).Is(TokenKind::kKwCover))) {
    const std::string lbl = Advance().text;
    Advance();  // ':'
    const Token akw = Advance();
    ImmediateAssertStmt ia;
    ia.label = lbl;
    if (akw.Is(TokenKind::kKwAssume))
      ia.kind = ImmediateAssertStmt::Kind::kAssume;
    else if (akw.Is(TokenKind::kKwCover))
      ia.kind = ImmediateAssertStmt::Kind::kCover;
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ia.cond, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SVL_ASSIGN_OR_RETURN(ia.pass_stmt, ParseStmt());
    } else if (Match(TokenKind::kSemicolon)) {
      return std::make_unique<Stmt>(Stmt{.node = std::move(ia), .loc = loc});
    }
    if (Match(TokenKind::kKwElse)) {
      SVL_ASSIGN_OR_RETURN(ia.fail_stmt, ParseStmt());
    }
    return std::make_unique<Stmt>(Stmt{.node = std::move(ia), .loc = loc});
  }

  // Immediate `assert` / `assume` / `cover`
  if (Check(TokenKind::kKwAssert) || Check(TokenKind::kKwAssume) || Check(TokenKind::kKwCover)) {
    const Token akw = Advance();
    ImmediateAssertStmt ia;
    if (akw.Is(TokenKind::kKwAssume))
      ia.kind = ImmediateAssertStmt::Kind::kAssume;
    else if (akw.Is(TokenKind::kKwCover))
      ia.kind = ImmediateAssertStmt::Kind::kCover;
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ia.cond, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SVL_ASSIGN_OR_RETURN(ia.pass_stmt, ParseStmt());
    } else if (Match(TokenKind::kSemicolon)) {
      return std::make_unique<Stmt>(Stmt{.node = std::move(ia), .loc = loc});
    }
    if (Match(TokenKind::kKwElse)) {
      SVL_ASSIGN_OR_RETURN(ia.fail_stmt, ParseStmt());
    }
    return std::make_unique<Stmt>(Stmt{.node = std::move(ia), .loc = loc});
  }

  // Assignment or expression statement (blocking `=`, NBA `<=`, compound `+=`, call, `i++`).
  // Parse LHS with precedence > `<=` (prec 9) OR parse full LHS then inspect operator!
  // Wait: in SV, `a <= b;` is non-blocking assignment, NOT less-than-or-equal!
  // Parsing LHS via `ParseLhsOrExpr()` stops before `=`/`<=`/compound-assign so `a <= b`
  // is ALWAYS recognized as NBA!
  SVL_ASSIGN_OR_RETURN(StmtPtr stmt, ParseAssignOrExprStmt(loc, /*expect_semi=*/true));
  return stmt;
}

Result<StmtPtr> Parser::ParseForStmt(SourceLoc loc) {
  SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  ForStmt fs;

  // 1. Init clause (may be empty, typed decl `int i = 0, j = 1`, or assignment list).
  if (!Check(TokenKind::kSemicolon)) {
    if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
      SVL_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
      do {
        const SourceLoc vloc = Peek().loc;
        SVL_ASSIGN_OR_RETURN(std::string vname, ExpectIdent("for-loop variable"));
        ExprPtr init;
        if (Match(TokenKind::kAssign)) {
          SVL_ASSIGN_OR_RETURN(init, ParseExpr());
        }
        fs.init_vars.push_back(VarDecl{
            .type = CloneDataType(dt),
            .name = std::move(vname),
            .unpacked_dims = {},
            .init = std::move(init),
            .loc = vloc,
        });
      } while (Match(TokenKind::kComma));
    } else {
      do {
        SVL_ASSIGN_OR_RETURN(StmtPtr s, ParseAssignOrExprStmt(Peek().loc, /*expect_semi=*/false));
        fs.init_stmts.push_back(std::move(s));
      } while (Match(TokenKind::kComma));
    }
  }
  SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // 2. Condition clause.
  if (!Check(TokenKind::kSemicolon)) {
    SVL_ASSIGN_OR_RETURN(fs.cond, ParseExpr());
  }
  SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // 3. Step clause.
  if (!Check(TokenKind::kRParen)) {
    do {
      SVL_ASSIGN_OR_RETURN(StmtPtr s, ParseAssignOrExprStmt(Peek().loc, /*expect_semi=*/false));
      fs.step_stmts.push_back(std::move(s));
    } while (Match(TokenKind::kComma));
  }
  SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  SVL_ASSIGN_OR_RETURN(fs.body, ParseStmt());
  return std::make_unique<Stmt>(Stmt{.node = std::move(fs), .loc = loc});
}

Result<StmtPtr> Parser::ParseAssignOrExprStmt(SourceLoc loc, bool expect_semi) {
  // Parse LHS/prefix expression stopping before `=`, `<=`, or compound assignment ops.
  SVL_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExprPrec(9));

  if (Match(TokenKind::kAssign) || Match(TokenKind::kLe)) {
    const AssignKind ak =
        (tokens_[pos_ - 1].Is(TokenKind::kLe)) ? AssignKind::kNonBlocking : AssignKind::kBlocking;
    ExprPtr intra_delay;
    std::optional<EventControl> intra_ev;
    if (Match(TokenKind::kHash)) {
      SVL_ASSIGN_OR_RETURN(intra_delay, ParseDelayExpr());
    } else if (Match(TokenKind::kAt)) {
      SVL_ASSIGN_OR_RETURN(intra_ev, ParseEventControl());
    }
    SVL_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    if (expect_semi) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    }
    return std::make_unique<Stmt>(Stmt{
        .node = AssignStmt{.kind = ak,
                           .compound_op = std::nullopt,
                           .lhs = std::move(lhs),
                           .rhs = std::move(rhs),
                           .intra_delay = std::move(intra_delay),
                           .intra_ev = std::move(intra_ev)},
        .loc = loc,
    });
  }

  if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
    Advance();
    SVL_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    if (expect_semi) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    }
    return std::make_unique<Stmt>(Stmt{
        .node = AssignStmt{.kind = AssignKind::kBlocking,
                           .compound_op = cop,
                           .lhs = std::move(lhs),
                           .rhs = std::move(rhs),
                           .intra_delay = nullptr,
                           .intra_ev = std::nullopt},
        .loc = loc,
    });
  }

  // Bare void-cast `void'(call());` or task/system call without parens `$finish;`.
  if (expect_semi) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  }
  return std::make_unique<Stmt>(Stmt{.node = ExprStmt{.expr = std::move(lhs)}, .loc = loc});
}

Result<EventControl> Parser::ParseEventControl() {
  EventControl ec;
  if (Match(TokenKind::kStar)) {
    ec.is_star = true;
    return ec;
  }
  if (!Match(TokenKind::kLParen)) {
    // Bare `@clk` or `@ev`
    SVL_ASSIGN_OR_RETURN(ExprPtr e, ParseExprPrec(13));
    ec.terms.push_back(EventTerm{.edge = EdgeKind::kLevel, .expr = std::move(e)});
    return ec;
  }
  if (Match(TokenKind::kStar)) {
    ec.is_star = true;
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return ec;
  }
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    EdgeKind edge = EdgeKind::kLevel;
    if (Match(TokenKind::kKwPosedge))
      edge = EdgeKind::kPosedge;
    else if (Match(TokenKind::kKwNegedge))
      edge = EdgeKind::kNegedge;
    else if (Match(TokenKind::kKwEdge))
      edge = EdgeKind::kEdge;
    SVL_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
    ec.terms.push_back(EventTerm{.edge = edge, .expr = std::move(e)});
    if (!Match(TokenKind::kKwOr) && !Match(TokenKind::kComma)) {
      break;
    }
  }
  SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  return ec;
}

Result<ExprPtr> Parser::ParseDelayExpr() {
  if (Match(TokenKind::kLParen)) {
    SVL_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return e;
  }
  return ParsePrimaryAndPostfix();
}

}  // namespace svl::lang::detail
