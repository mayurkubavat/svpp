#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

Result<StmtPtr> Parser::ParseStmt() {
  SVPP_RETURN_IF_ERROR(CheckUnsupportedGuard());
  const Token& t = Peek();
  const SourceLoc loc = t.loc;

  // Empty statement `;`
  if (Match(TokenKind::kSemicolon)) {
    return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = loc});
  }

  // IEEE 1800-2023 §9.3.5 statement label prefix `label : stmt` (`name: begin`, `name: fork`, ...).
  if (t.Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
    const std::string stmt_label = Advance().text;
    Advance();  // ':'
    SVPP_ASSIGN_OR_RETURN(StmtPtr labeled, ParseStmt());
    if (auto* blk = std::get_if<BlockStmt>(&labeled->node); blk != nullptr && blk->label.empty()) {
      blk->label = stmt_label;
    } else if (auto* fk = std::get_if<ForkStmt>(&labeled->node);
               fk != nullptr && fk->label.empty()) {
      fk->label = stmt_label;
    } else if (auto* ia = std::get_if<ImmediateAssertStmt>(&labeled->node);
               ia != nullptr && ia->label.empty()) {
      ia->label = stmt_label;
    }
    return labeled;
  }

  // IEEE 1800-2023 §18.16 `randcase` & §18.17 `randsequence` statements.
  if (CheckIdentKw("randcase")) {
    return ParseRandcaseStmt(loc);
  }
  if (CheckIdentKw("randsequence")) {
    return ParseRandsequenceStmt(loc);
  }

  // IEEE 1800-2023 §16.17 procedural `expect (property_spec) [pass_stmt] [else fail_stmt]`.
  if (CheckIdentKw("expect") && Peek(1).Is(TokenKind::kLParen)) {
    Advance();  // 'expect'
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'expect'"));
    SVPP_ASSIGN_OR_RETURN(SvaPropertyExpr ignored_prop, ParseSvaPropertyExpr());
    (void)ignored_prop;
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(StmtPtr pass_s, ParseStmt());
      (void)pass_s;
    } else {
      (void)Match(TokenKind::kSemicolon);
    }
    if (Match(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(StmtPtr fail_s, ParseStmt());
      (void)fail_s;
    }
    return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = loc});
  }

  // `begin [: label] ... end`
  if (Match(TokenKind::kKwBegin)) {
    BlockStmt blk;
    if (Match(TokenKind::kColon)) {
      SVPP_ASSIGN_OR_RETURN(blk.label, ExpectIdent("block label"));
    }
    while (!AtEof() && !Check(TokenKind::kKwEnd)) {
      if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(g).error());
        }
        RecordError(g.error());
        Synchronize(SyncScope::kStmtBlock);
        if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndfunction) ||
            Check(TokenKind::kKwEndtask) || Check(TokenKind::kKwEndclass) ||
            Check(TokenKind::kKwEndpackage)) {
          break;
        }
        continue;
      }
      if (Check(TokenKind::kKwTypedef)) {
        if (auto td = ParseSingleTypedef(); !td.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(td).error());
          }
          RecordError(td.error());
          Synchronize(SyncScope::kStmtBlock);
        } else {
          blk.local_typedefs.push_back(std::make_unique<TypedefDecl>(std::move(*td)));
        }
        continue;
      }
      if (LooksLikeLocalVarDecl()) {
        if (auto vst = ParseLocalVarDeclList(blk.local_vars); !vst.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(vst).error());
          }
          RecordError(vst.error());
          Synchronize(SyncScope::kStmtBlock);
          if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndfunction) ||
              Check(TokenKind::kKwEndtask) || Check(TokenKind::kKwEndclass) ||
              Check(TokenKind::kKwEndpackage)) {
            break;
          }
        }
        continue;
      }
      auto s = ParseStmt();
      if (!s.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(s).error());
        }
        RecordError(s.error());
        Synchronize(SyncScope::kStmtBlock);
        if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndfunction) ||
            Check(TokenKind::kKwEndtask) || Check(TokenKind::kKwEndclass) ||
            Check(TokenKind::kKwEndpackage)) {
          break;
        }
        continue;
      }
      blk.stmts.push_back(std::move(*s));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEnd, "'end'"));
    ConsumeOptionalEndLabel();
    return std::make_unique<Stmt>(Stmt{.node = std::move(blk), .loc = loc});
  }

  // `fork [: label] ... join | join_any | join_none`
  if (Match(TokenKind::kKwFork)) {
    ForkStmt fk;
    if (Match(TokenKind::kColon)) {
      SVPP_ASSIGN_OR_RETURN(fk.label, ExpectIdent("fork label"));
    }
    std::vector<VarDecl> fork_locals;
    while (!AtEof() && !Check(TokenKind::kKwJoin) && !Check(TokenKind::kKwJoinAny) &&
           !Check(TokenKind::kKwJoinNone)) {
      if (Check(TokenKind::kKwTypedef)) {
        SVPP_ASSIGN_OR_RETURN(TypedefDecl td, ParseSingleTypedef());
        (void)td;
        continue;
      }
      if (LooksLikeLocalVarDecl()) {
        SVPP_RETURN_IF_ERROR(ParseLocalVarDeclList(fork_locals));
        continue;
      }
      SVPP_ASSIGN_OR_RETURN(StmtPtr b, ParseStmt());
      fk.branches.push_back(std::move(b));
    }
    fk.locals = std::move(fork_locals);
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
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVPP_ASSIGN_OR_RETURN(StmtPtr then_b, ParseStmt());
    StmtPtr else_b;
    if (Match(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(else_b, ParseStmt());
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
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(cs.selector, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (Match(TokenKind::kKwInside)) {
      cs.kind = CaseKind::kCaseInside;
    } else if (Match(TokenKind::kKwMatches)) {
      cs.kind = CaseKind::kCaseMatches;
    }
    while (!AtEof() && !Check(TokenKind::kKwEndcase)) {
      CaseItem item;
      if (Match(TokenKind::kKwDefault)) {
        item.is_default = true;
        (void)Match(TokenKind::kColon);
      } else {
        do {
          if (cs.kind == CaseKind::kCaseMatches && Check(TokenKind::kKwTagged)) {
            SVPP_ASSIGN_OR_RETURN(ExprPtr pat, ParseMatchesExpr(nullptr, Peek().loc));
            item.patterns.push_back(std::move(pat));
          } else if (cs.kind == CaseKind::kCaseInside && Match(TokenKind::kLBracket)) {
            const SourceLoc rloc = tokens_[pos_ - 1].loc;
            SVPP_ASSIGN_OR_RETURN(ExprPtr lo, ParseExpr());
            SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
            SVPP_ASSIGN_OR_RETURN(ExprPtr hi, ParseExpr());
            SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
            InsideExpr ie;
            ie.ranges.push_back(InsideRange{.low = std::move(lo), .high = std::move(hi)});
            item.patterns.push_back(
                std::make_unique<Expr>(Expr{.node = std::move(ie), .loc = rloc}));
          } else {
            SVPP_ASSIGN_OR_RETURN(ExprPtr pat, ParseExpr());
            item.patterns.push_back(std::move(pat));
          }
        } while (Match(TokenKind::kComma));
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
      }
      SVPP_ASSIGN_OR_RETURN(item.body, ParseStmt());
      cs.items.push_back(std::move(item));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndcase, "'endcase'"));
    return std::make_unique<Stmt>(Stmt{.node = std::move(cs), .loc = loc});
  }

  // `for (init; cond; step) body`
  if (Match(TokenKind::kKwFor)) {
    return ParseForStmt(loc);
  }

  // `foreach (arr[i, j]) body` (supports `this.arr[i]`, `pkg::arr[i]`, `a[i].b[j]`)
  if (Match(TokenKind::kKwForeach)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    ForeachStmt fe;
    if (Match(TokenKind::kKwThis)) {
      fe.array_expr = std::make_unique<Expr>(Expr{.node = ThisExpr{}, .loc = loc});
    } else if (Match(TokenKind::kKwSuper)) {
      fe.array_expr = std::make_unique<Expr>(Expr{.node = SuperExpr{}, .loc = loc});
    } else {
      SVPP_ASSIGN_OR_RETURN(std::string arr_name, ExpectIdent("foreach array"));
      std::string pkg_scope;
      if (Match(TokenKind::kDoubleColon)) {
        pkg_scope = std::move(arr_name);
        SVPP_ASSIGN_OR_RETURN(arr_name, ExpectIdent("foreach scoped array"));
      }
      fe.array_expr = std::make_unique<Expr>(Expr{
          .node = IdentExpr{.package_scope = std::move(pkg_scope), .name = std::move(arr_name)},
          .loc = loc});
    }
    while (true) {
      if (Match(TokenKind::kDot)) {
        SVPP_ASSIGN_OR_RETURN(std::string mem, ExpectMemberName());
        fe.array_expr = std::make_unique<Expr>(
            Expr{.node = MemberExpr{.base = std::move(fe.array_expr), .member = std::move(mem)},
                 .loc = loc});
        continue;
      }
      if (Check(TokenKind::kLBracket)) {
        // Peek past matching `]` to see if `.member` follows (e.g. `successors[s].preds[p]`).
        size_t look = 1;
        int depth = 1;
        while (pos_ + look < tokens_.size() && depth > 0) {
          if (Peek(look).Is(TokenKind::kLBracket)) {
            ++depth;
          } else if (Peek(look).Is(TokenKind::kRBracket)) {
            --depth;
          }
          ++look;
        }
        if (depth == 0 && Peek(look).Is(TokenKind::kDot)) {
          Advance();  // '['
          SVPP_ASSIGN_OR_RETURN(ExprPtr idx, ParseExpr());
          SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
          fe.array_expr = std::make_unique<Expr>(
              Expr{.node = IndexExpr{.base = std::move(fe.array_expr), .index = std::move(idx)},
                   .loc = loc});
          continue;
        }
      }
      break;
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBracket, "'['"));
    do {
      if (Check(TokenKind::kIdent)) {
        fe.loop_vars.push_back(Advance().text);
      } else {
        fe.loop_vars.emplace_back();
      }
    } while (Match(TokenKind::kComma));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVPP_ASSIGN_OR_RETURN(fe.body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{.node = std::move(fe), .loc = loc});
  }

  // `while (cond) body`
  if (Match(TokenKind::kKwWhile)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{
        .node = WhileStmt{.is_do_while = false, .cond = std::move(cond), .body = std::move(body)},
        .loc = loc});
  }

  // `do body while (cond);`
  if (Match(TokenKind::kKwDo)) {
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwWhile, "'while'"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{
        .node = WhileStmt{.is_do_while = true, .cond = std::move(cond), .body = std::move(body)},
        .loc = loc});
  }

  // `repeat (count) body`
  if (Match(TokenKind::kKwRepeat)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr count, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(
        Stmt{.node = RepeatStmt{.count = std::move(count), .body = std::move(body)}, .loc = loc});
  }

  // `forever body`
  if (Match(TokenKind::kKwForever)) {
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{.node = ForeverStmt{.body = std::move(body)}, .loc = loc});
  }

  // `#delay stmt`
  if (Match(TokenKind::kHash)) {
    SVPP_ASSIGN_OR_RETURN(ExprPtr delay, ParseDelayExpr());
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(
        Stmt{.node = DelayStmt{.delay = std::move(delay), .body = std::move(body)}, .loc = loc});
  }

  // `##cycles stmt`
  if (Match(TokenKind::kDoubleHash)) {
    SVPP_ASSIGN_OR_RETURN(ExprPtr cycles, ParseDelayExpr());
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{
        .node = CycleDelayStmt{.cycles = std::move(cycles), .body = std::move(body)}, .loc = loc});
  }

  // `@(event) stmt` or `@* stmt`
  if (Match(TokenKind::kAt)) {
    SVPP_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(
        Stmt{.node = EventCtrlStmt{.control = std::move(ev), .body = std::move(body)}, .loc = loc});
  }

  // `wait fork;` or `wait (cond) stmt`
  if (Match(TokenKind::kKwWait)) {
    if (Match(TokenKind::kKwFork)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return std::make_unique<Stmt>(Stmt{
          .node = WaitStmt{.is_wait_fork = true, .cond = nullptr, .body = nullptr}, .loc = loc});
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return std::make_unique<Stmt>(Stmt{
        .node = WaitStmt{.is_wait_fork = false, .cond = std::move(cond), .body = std::move(body)},
        .loc = loc});
  }

  // `disable fork;` or `disable block_name;`
  if (Match(TokenKind::kKwDisable)) {
    if (Match(TokenKind::kKwFork)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return std::make_unique<Stmt>(
          Stmt{.node = DisableStmt{.is_disable_fork = true, .target_block = {}}, .loc = loc});
    }
    SVPP_ASSIGN_OR_RETURN(std::string target, ExpectIdent("disable target"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(
        Stmt{.node = DisableStmt{.is_disable_fork = false, .target_block = std::move(target)},
             .loc = loc});
  }

  // `-> ev;` or `->> ev;`
  if (Check(TokenKind::kArrow) || Check(TokenKind::kDoubleArrow)) {
    const bool nb = Advance().Is(TokenKind::kDoubleArrow);
    SVPP_ASSIGN_OR_RETURN(ExprPtr ev, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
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

    SVPP_ASSIGN_OR_RETURN(fr.lhs, ParseExpr());
    if (fr.kind == ForceReleaseStmt::Kind::kForce || fr.kind == ForceReleaseStmt::Kind::kAssign) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
      SVPP_ASSIGN_OR_RETURN(fr.rhs, ParseExpr());
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{.node = std::move(fr), .loc = loc});
  }

  // `return [expr];` / `break;` / `continue;`
  if (Match(TokenKind::kKwReturn)) {
    ExprPtr val;
    if (!Check(TokenKind::kSemicolon)) {
      SVPP_ASSIGN_OR_RETURN(val, ParseExpr());
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{.node = ReturnStmt{.value = std::move(val)}, .loc = loc});
  }
  if (Match(TokenKind::kKwBreak)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{.node = BreakStmt{}, .loc = loc});
  }
  if (Match(TokenKind::kKwContinue)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return std::make_unique<Stmt>(Stmt{.node = ContinueStmt{}, .loc = loc});
  }

  // Optional label before immediate/deferred `assert` / `assume` / `cover`
  // (`lbl: assert [#0 | final] (c) ...;`)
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
    if (Match(TokenKind::kHash)) {
      SVPP_ASSIGN_OR_RETURN(Token ztok, Expect(TokenKind::kIntLiteral, "'0'"));
      (void)ztok;
      ia.defer_kind = ImmediateAssertStmt::DeferKind::kObserved;
    } else if (Match(TokenKind::kKwFinal)) {
      ia.defer_kind = ImmediateAssertStmt::DeferKind::kFinal;
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ia.cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(ia.pass_stmt, ParseStmt());
    } else if (Match(TokenKind::kSemicolon)) {
      return std::make_unique<Stmt>(Stmt{.node = std::move(ia), .loc = loc});
    }
    if (Match(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(ia.fail_stmt, ParseStmt());
    }
    return std::make_unique<Stmt>(Stmt{.node = std::move(ia), .loc = loc});
  }

  // Immediate or deferred (`#0` / `final`) `assert` / `assume` / `cover`
  if (Check(TokenKind::kKwAssert) || Check(TokenKind::kKwAssume) || Check(TokenKind::kKwCover)) {
    const Token akw = Advance();
    ImmediateAssertStmt ia;
    if (akw.Is(TokenKind::kKwAssume))
      ia.kind = ImmediateAssertStmt::Kind::kAssume;
    else if (akw.Is(TokenKind::kKwCover))
      ia.kind = ImmediateAssertStmt::Kind::kCover;
    if (Match(TokenKind::kHash)) {
      SVPP_ASSIGN_OR_RETURN(Token ztok, Expect(TokenKind::kIntLiteral, "'0'"));
      (void)ztok;
      ia.defer_kind = ImmediateAssertStmt::DeferKind::kObserved;
    } else if (Match(TokenKind::kKwFinal)) {
      ia.defer_kind = ImmediateAssertStmt::DeferKind::kFinal;
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(ia.cond, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(ia.pass_stmt, ParseStmt());
    } else if (Match(TokenKind::kSemicolon)) {
      return std::make_unique<Stmt>(Stmt{.node = std::move(ia), .loc = loc});
    }
    if (Match(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(ia.fail_stmt, ParseStmt());
    }
    return std::make_unique<Stmt>(Stmt{.node = std::move(ia), .loc = loc});
  }

  // Assignment or expression statement (blocking `=`, NBA `<=`, compound `+=`, call, `i++`).
  // Parse LHS with precedence > `<=` (prec 9) OR parse full LHS then inspect operator!
  // Wait: in SV, `a <= b;` is non-blocking assignment, NOT less-than-or-equal!
  // Parsing LHS via `ParseLhsOrExpr()` stops before `=`/`<=`/compound-assign so `a <= b`
  // is ALWAYS recognized as NBA!
  SVPP_ASSIGN_OR_RETURN(StmtPtr stmt, ParseAssignOrExprStmt(loc, /*expect_semi=*/true));
  return stmt;
}

Result<StmtPtr> Parser::ParseForStmt(SourceLoc loc) {
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  ForStmt fs;

  // 1. Init clause (may be empty, typed decl `int i = 0, j = 1`, or assignment list).
  if (!Check(TokenKind::kSemicolon)) {
    if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
      SVPP_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
      do {
        const SourceLoc vloc = Peek().loc;
        SVPP_ASSIGN_OR_RETURN(std::string vname, ExpectIdent("for-loop variable"));
        ExprPtr init;
        if (Match(TokenKind::kAssign)) {
          SVPP_ASSIGN_OR_RETURN(init, ParseExpr());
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
        SVPP_ASSIGN_OR_RETURN(StmtPtr s, ParseAssignOrExprStmt(Peek().loc, /*expect_semi=*/false));
        fs.init_stmts.push_back(std::move(s));
      } while (Match(TokenKind::kComma));
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // 2. Condition clause.
  if (!Check(TokenKind::kSemicolon)) {
    SVPP_ASSIGN_OR_RETURN(fs.cond, ParseExpr());
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // 3. Step clause.
  if (!Check(TokenKind::kRParen)) {
    do {
      SVPP_ASSIGN_OR_RETURN(StmtPtr s, ParseAssignOrExprStmt(Peek().loc, /*expect_semi=*/false));
      fs.step_stmts.push_back(std::move(s));
    } while (Match(TokenKind::kComma));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  SVPP_ASSIGN_OR_RETURN(fs.body, ParseStmt());
  return std::make_unique<Stmt>(Stmt{.node = std::move(fs), .loc = loc});
}

Result<StmtPtr> Parser::ParseAssignOrExprStmt(SourceLoc loc, bool expect_semi) {
  // Parse LHS/prefix expression stopping before `=`, `<=`, or compound assignment ops.
  SVPP_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExprPrec(9));

  if (Match(TokenKind::kAssign) || Match(TokenKind::kLe)) {
    const AssignKind ak =
        (tokens_[pos_ - 1].Is(TokenKind::kLe)) ? AssignKind::kNonBlocking : AssignKind::kBlocking;
    ExprPtr intra_delay;
    ExprPtr intra_cycle_delay;
    std::optional<EventControl> intra_ev;
    if (Match(TokenKind::kHash)) {
      SVPP_ASSIGN_OR_RETURN(intra_delay, ParseDelayExpr());
    } else if (Match(TokenKind::kDoubleHash)) {
      SVPP_ASSIGN_OR_RETURN(intra_cycle_delay, ParseDelayExpr());
    } else if (Match(TokenKind::kAt)) {
      SVPP_ASSIGN_OR_RETURN(intra_ev, ParseEventControl());
    } else if (Match(TokenKind::kKwRepeat)) {
      // IEEE 1800-2023 §9.4.5 intra-assignment `repeat (expr) @(event)`.
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'repeat'"));
      SVPP_ASSIGN_OR_RETURN(ExprPtr ignored_cnt, ParseExpr());
      (void)ignored_cnt;
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (Match(TokenKind::kAt)) {
        SVPP_ASSIGN_OR_RETURN(intra_ev, ParseEventControl());
      }
    }
    SVPP_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    if (expect_semi) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    }
    return std::make_unique<Stmt>(Stmt{
        .node = AssignStmt{.kind = ak,
                           .compound_op = std::nullopt,
                           .lhs = std::move(lhs),
                           .rhs = std::move(rhs),
                           .intra_delay = std::move(intra_delay),
                           .intra_cycle_delay = std::move(intra_cycle_delay),
                           .intra_ev = std::move(intra_ev)},
        .loc = loc,
    });
  }

  if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
    Advance();
    SVPP_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    if (expect_semi) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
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
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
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
    SVPP_ASSIGN_OR_RETURN(ExprPtr e, ParseExprPrec(13));
    ec.terms.push_back(EventTerm{.edge = EdgeKind::kLevel, .expr = std::move(e)});
    return ec;
  }
  if (Match(TokenKind::kStar)) {
    ec.is_star = true;
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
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
    SVPP_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
    // IEEE 1800-2023 §9.4.2.3 conditional event control: `@(posedge clk iff cond)`.
    if (Match(TokenKind::kKwIff)) {
      SVPP_ASSIGN_OR_RETURN(ExprPtr ignored_iff, ParseExpr());
      (void)ignored_iff;
    }
    ec.terms.push_back(EventTerm{.edge = edge, .expr = std::move(e)});
    if (!Match(TokenKind::kKwOr) && !Match(TokenKind::kComma)) {
      break;
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  return ec;
}

Result<ExprPtr> Parser::ParseDelayExpr() {
  if (Match(TokenKind::kLParen)) {
    SVPP_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
    if (Match(TokenKind::kColon)) {
      SVPP_ASSIGN_OR_RETURN(ExprPtr typ, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in min:typ:max delay"));
      SVPP_ASSIGN_OR_RETURN(ExprPtr max_e, ParseExpr());
      (void)max_e;
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return typ;
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return e;
  }
  return ParsePrimaryAndPostfix();
}

}  // namespace svpp::lang::detail
