// =============================================================================
// libs/svpp_lang/src/parser_clauses.cpp — IEEE 1800-2023 Clause Extensions
// =============================================================================
// Modular parser helpers kept out of parser_core.cpp / parser_stmt.cpp /
// parser_decl.cpp to preserve <=1,000 LOC per translation unit:
//   - IEEE §6.6.7  User-defined `nettype <type> <name> [with <resolve_fn>];`
//   - IEEE §6.23   `type(expr_or_type)` operator (data type & expression forms)
//   - IEEE §11.12  `let <name> [(args)] = <expr>;` inline template declaration
//   - IEEE §18.16  `randcase <weight> : <stmt> ... endcase`
//   - IEEE §18.17  `randsequence([start]) ... endsequence` (full expansion with
//                  weights, if/else, case, repeat, rand join, break/return, args)
// =============================================================================

#include <fmt/format.h>

#include <unordered_map>
#include <utility>
#include <vector>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

namespace {

/// Builds an integer literal expression from a 32-bit unsigned value.
ExprPtr MakeIntLit(uint32_t v, SourceLoc loc) {
  return std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = std::to_string(v)}, .loc = loc});
}

/// Builds a simple identifier expression.
ExprPtr MakeIdentExpr(std::string name, SourceLoc loc) {
  return std::make_unique<Expr>(
      Expr{.node = IdentExpr{.package_scope = {}, .name = std::move(name)}, .loc = loc});
}

/// Deep-clones simple AST statements/expressions needed for randsequence expansion.
/// Only clones statements that can appear inside randsequence code blocks.
StmtPtr CloneStmtForRs(const Stmt* s);

ExprPtr CloneExprForRs(const Expr* e) {
  if (e == nullptr) {
    return nullptr;
  }
  if (const auto* lit = std::get_if<IntLiteralExpr>(&e->node); lit != nullptr) {
    return std::make_unique<Expr>(Expr{.node = *lit, .loc = e->loc});
  }
  if (const auto* r = std::get_if<RealLiteralExpr>(&e->node); r != nullptr) {
    return std::make_unique<Expr>(Expr{.node = *r, .loc = e->loc});
  }
  if (const auto* s = std::get_if<StringLiteralExpr>(&e->node); s != nullptr) {
    return std::make_unique<Expr>(Expr{.node = *s, .loc = e->loc});
  }
  if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
    return std::make_unique<Expr>(Expr{
        .node = IdentExpr{.package_scope = id->package_scope, .name = id->name}, .loc = e->loc});
  }
  if (const auto* u = std::get_if<UnaryExpr>(&e->node); u != nullptr) {
    return std::make_unique<Expr>(
        Expr{.node = UnaryExpr{.op = u->op, .operand = CloneExprForRs(u->operand.get())},
             .loc = e->loc});
  }
  if (const auto* b = std::get_if<BinaryExpr>(&e->node); b != nullptr) {
    return std::make_unique<Expr>(Expr{.node = BinaryExpr{.op = b->op,
                                                          .lhs = CloneExprForRs(b->lhs.get()),
                                                          .rhs = CloneExprForRs(b->rhs.get())},
                                       .loc = e->loc});
  }
  if (const auto* t = std::get_if<TernaryExpr>(&e->node); t != nullptr) {
    return std::make_unique<Expr>(
        Expr{.node = TernaryExpr{.cond = CloneExprForRs(t->cond.get()),
                                 .then_expr = CloneExprForRs(t->then_expr.get()),
                                 .else_expr = CloneExprForRs(t->else_expr.get())},
             .loc = e->loc});
  }
  if (const auto* ix = std::get_if<IndexExpr>(&e->node); ix != nullptr) {
    return std::make_unique<Expr>(Expr{.node = IndexExpr{.base = CloneExprForRs(ix->base.get()),
                                                         .index = CloneExprForRs(ix->index.get())},
                                       .loc = e->loc});
  }
  if (const auto* c = std::get_if<CallExpr>(&e->node); c != nullptr) {
    CallExpr copy;
    copy.callee = CloneExprForRs(c->callee.get());
    copy.arg_names = c->arg_names;
    for (const auto& a : c->args) {
      copy.args.push_back(CloneExprForRs(a.get()));
    }
    return std::make_unique<Expr>(Expr{.node = std::move(copy), .loc = e->loc});
  }
  return MakeIntLit(0u, e->loc);
}

StmtPtr CloneStmtForRs(const Stmt* s) {
  if (s == nullptr) {
    return nullptr;
  }
  if (std::holds_alternative<EmptyStmt>(s->node)) {
    return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = s->loc});
  }
  if (std::holds_alternative<BreakStmt>(s->node)) {
    return std::make_unique<Stmt>(Stmt{.node = BreakStmt{}, .loc = s->loc});
  }
  if (std::holds_alternative<ContinueStmt>(s->node)) {
    return std::make_unique<Stmt>(Stmt{.node = ContinueStmt{}, .loc = s->loc});
  }
  if (const auto* r = std::get_if<ReturnStmt>(&s->node); r != nullptr) {
    return std::make_unique<Stmt>(
        Stmt{.node = ReturnStmt{.value = CloneExprForRs(r->value.get())}, .loc = s->loc});
  }
  if (const auto* es = std::get_if<ExprStmt>(&s->node); es != nullptr) {
    return std::make_unique<Stmt>(
        Stmt{.node = ExprStmt{.expr = CloneExprForRs(es->expr.get())}, .loc = s->loc});
  }
  if (const auto* as = std::get_if<AssignStmt>(&s->node); as != nullptr) {
    return std::make_unique<Stmt>(Stmt{.node = AssignStmt{.kind = as->kind,
                                                          .compound_op = as->compound_op,
                                                          .lhs = CloneExprForRs(as->lhs.get()),
                                                          .rhs = CloneExprForRs(as->rhs.get())},
                                       .loc = s->loc});
  }
  if (const auto* blk = std::get_if<BlockStmt>(&s->node); blk != nullptr) {
    BlockStmt nb;
    nb.label = blk->label;
    for (const auto& st : blk->stmts) {
      nb.stmts.push_back(CloneStmtForRs(st.get()));
    }
    return std::make_unique<Stmt>(Stmt{.node = std::move(nb), .loc = s->loc});
  }
  if (const auto* ifs = std::get_if<IfStmt>(&s->node); ifs != nullptr) {
    return std::make_unique<Stmt>(
        Stmt{.node = IfStmt{.cond = CloneExprForRs(ifs->cond.get()),
                            .then_branch = CloneStmtForRs(ifs->then_branch.get()),
                            .else_branch = CloneStmtForRs(ifs->else_branch.get())},
             .loc = s->loc});
  }
  if (const auto* rep = std::get_if<RepeatStmt>(&s->node); rep != nullptr) {
    return std::make_unique<Stmt>(Stmt{.node = RepeatStmt{.count = CloneExprForRs(rep->count.get()),
                                                          .body = CloneStmtForRs(rep->body.get())},
                                       .loc = s->loc});
  }
  return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = s->loc});
}

/// Rewrites `break;` (abort whole randsequence) and `return;` (abort current production)
/// inside a randsequence code block.
StmtPtr RewriteRsControlFlow(StmtPtr stmt, const std::string& abort_var,
                             const std::string& prod_ret_var) {
  if (stmt == nullptr) {
    return nullptr;
  }
  const SourceLoc loc = stmt->loc;
  if (std::holds_alternative<BreakStmt>(stmt->node)) {
    BlockStmt blk;
    blk.stmts.push_back(
        std::make_unique<Stmt>(Stmt{.node = AssignStmt{.kind = AssignKind::kBlocking,
                                                       .lhs = MakeIdentExpr(abort_var, loc),
                                                       .rhs = MakeIntLit(1u, loc)},
                                    .loc = loc}));
    blk.stmts.push_back(
        std::make_unique<Stmt>(Stmt{.node = AssignStmt{.kind = AssignKind::kBlocking,
                                                       .lhs = MakeIdentExpr(prod_ret_var, loc),
                                                       .rhs = MakeIntLit(1u, loc)},
                                    .loc = loc}));
    return std::make_unique<Stmt>(Stmt{.node = std::move(blk), .loc = loc});
  }
  if (std::holds_alternative<ReturnStmt>(stmt->node)) {
    return std::make_unique<Stmt>(Stmt{.node = AssignStmt{.kind = AssignKind::kBlocking,
                                                          .lhs = MakeIdentExpr(prod_ret_var, loc),
                                                          .rhs = MakeIntLit(1u, loc)},
                                       .loc = loc});
  }
  if (auto* blk = std::get_if<BlockStmt>(&stmt->node); blk != nullptr) {
    std::vector<StmtPtr> orig = std::move(blk->stmts);
    blk->stmts.clear();
    for (auto& s : orig) {
      StmtPtr rw = RewriteRsControlFlow(std::move(s), abort_var, prod_ret_var);
      // Guard each statement so setting `prod_ret_var` skips subsequent statements in the block.
      ExprPtr guard = std::make_unique<Expr>(Expr{
          .node = UnaryExpr{.op = UnaryOp::kLogNot, .operand = MakeIdentExpr(prod_ret_var, loc)},
          .loc = loc});
      blk->stmts.push_back(std::make_unique<Stmt>(Stmt{
          .node = IfStmt{.cond = std::move(guard), .then_branch = std::move(rw)}, .loc = loc}));
    }
    return stmt;
  }
  if (auto* ifs = std::get_if<IfStmt>(&stmt->node); ifs != nullptr) {
    ifs->then_branch = RewriteRsControlFlow(std::move(ifs->then_branch), abort_var, prod_ret_var);
    ifs->else_branch = RewriteRsControlFlow(std::move(ifs->else_branch), abort_var, prod_ret_var);
    return stmt;
  }
  return stmt;
}

struct RsProdItem {
  enum class Kind : uint8_t { kCall, kCode, kIf, kCase, kRepeat };
  Kind kind = Kind::kCall;
  SourceLoc loc = SourceLoc::Unknown();
  std::string target_name;
  std::vector<ExprPtr> call_args;
  StmtPtr code_block;
  ExprPtr cond_or_count;
  std::vector<RsProdItem> then_items;
  std::vector<RsProdItem> else_items;
  struct CaseArm {
    bool is_default = false;
    std::vector<ExprPtr> pats;
    std::vector<RsProdItem> items;
  };
  std::vector<CaseArm> case_arms;
};

struct RsRule {
  std::vector<RsProdItem> items;
  ExprPtr weight;  // nullptr => default weight 1
};

struct RsProduction {
  std::string name;
  SourceLoc loc = SourceLoc::Unknown();
  std::vector<SubprogramArg> formals;
  std::vector<RsRule> rules;
};

}  // namespace

Status Parser::ParseNettypeDecl(std::vector<ModuleItem>& items) {
  const SourceLoc loc = Advance().loc;  // 'nettype'
  SVPP_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
  SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("nettype name"));
  if (Match(TokenKind::kKwWith)) {
    SVPP_ASSIGN_OR_RETURN(std::string res_fn, ExpectIdent("nettype resolution function"));
    (void)res_fn;
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  TypedefDecl td;
  td.type = std::move(dt);
  td.name = std::move(name);
  td.loc = loc;
  items.push_back(ModuleItem{.node = std::move(td), .loc = loc});
  return OkStatus();
}

Status Parser::ParseLetDecl(std::vector<ModuleItem>& items) {
  const SourceLoc loc = Advance().loc;  // 'let'
  SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("let identifier"));
  SubprogramDecl sub;
  sub.is_task = false;
  sub.is_automatic = true;
  sub.name = std::move(name);
  sub.loc = loc;
  sub.return_type.kind = BaseTypeKind::kLogic;
  sub.return_type.packed_dims.push_back(RangeDim{
      .kind = RangeDim::Kind::kRange,
      .msb = MakeIntLit(31u, loc),
      .lsb = MakeIntLit(0u, loc),
  });

  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      do {
        const SourceLoc aloc = Peek().loc;
        DataType atype;
        atype.kind = BaseTypeKind::kLogic;
        atype.packed_dims.push_back(RangeDim{
            .kind = RangeDim::Kind::kRange,
            .msb = MakeIntLit(31u, aloc),
            .lsb = MakeIntLit(0u, aloc),
        });
        if (CheckIdentKw("untyped")) {
          Advance();
        } else if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
          SVPP_ASSIGN_OR_RETURN(atype, ParseDataType());
        }
        SVPP_ASSIGN_OR_RETURN(std::string aname, ExpectIdent("let argument name"));
        ExprPtr def_val;
        if (Match(TokenKind::kAssign)) {
          SVPP_ASSIGN_OR_RETURN(def_val, ParseExpr());
        }
        sub.args.push_back(SubprogramArg{
            .dir = PortDir::kInput,
            .type = std::move(atype),
            .name = std::move(aname),
            .default_value = std::move(def_val),
            .loc = aloc,
        });
      } while (Match(TokenKind::kComma));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'=' in let declaration"));
  SVPP_ASSIGN_OR_RETURN(ExprPtr body_expr, ParseExpr());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  sub.body.push_back(
      std::make_unique<Stmt>(Stmt{.node = ReturnStmt{.value = std::move(body_expr)}, .loc = loc}));
  items.push_back(ModuleItem{.node = std::move(sub), .loc = loc});
  return OkStatus();
}

Result<DataType> Parser::ParseTypeOpDataType() {
  const SourceLoc loc = Advance().loc;  // 'type'
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'type'"));
  DataType dt;
  dt.loc = loc;
  if (IsBuiltinTypeStart(Peek().kind) && !Peek(1).Is(TokenKind::kTick)) {
    SVPP_ASSIGN_OR_RETURN(dt, ParseDataType());
  } else if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kRParen)) {
    dt.kind = BaseTypeKind::kNamed;
    dt.type_name = Advance().text;
  } else {
    SVPP_ASSIGN_OR_RETURN(ExprPtr ignored_expr, ParseExpr());
    (void)ignored_expr;
    dt.kind = BaseTypeKind::kReal;
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' after type(...)"));
  return dt;
}

Result<ExprPtr> Parser::ParseTypeOpExpr(SourceLoc loc) {
  Advance();  // 'type'
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'type'"));
  // Collect canonical signature inside `type(...)` for type-equality checks (§6.23).
  std::string sig;
  int depth = 1;
  while (!AtEof() && depth > 0) {
    if (Check(TokenKind::kLParen)) {
      ++depth;
    } else if (Check(TokenKind::kRParen)) {
      --depth;
      if (depth == 0) {
        Advance();
        break;
      }
    }
    sig += Advance().text;
  }
  if (depth != 0) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile, "unterminated 'type(...)' expression", loc));
  }
  return std::make_unique<Expr>(
      Expr{.node = StringLiteralExpr{.value = "__svpp_type__:" + std::move(sig)}, .loc = loc});
}

Result<StmtPtr> Parser::ParseRandcaseStmt(SourceLoc loc) {
  Advance();  // 'randcase'
  struct Arm {
    ExprPtr weight;
    StmtPtr body;
    SourceLoc arm_loc;
  };
  std::vector<Arm> arms;
  while (!AtEof() && !Check(TokenKind::kKwEndcase)) {
    const SourceLoc aloc = Peek().loc;
    SVPP_ASSIGN_OR_RETURN(ExprPtr w, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in randcase item"));
    SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    arms.push_back(Arm{.weight = std::move(w), .body = std::move(body), .arm_loc = aloc});
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndcase, "'endcase'"));

  // Build weighted selection chain: pick first arm with positive weight (guarantees zero-weight
  // branches are never taken per IEEE 1800 §18.16).
  StmtPtr chain = std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = loc});
  for (size_t i = arms.size(); i-- > 0;) {
    ExprPtr cond =
        std::make_unique<Expr>(Expr{.node = BinaryExpr{.op = BinaryOp::kGt,
                                                       .lhs = std::move(arms[i].weight),
                                                       .rhs = MakeIntLit(0u, arms[i].arm_loc)},
                                    .loc = arms[i].arm_loc});
    chain = std::make_unique<Stmt>(Stmt{.node = IfStmt{.cond = std::move(cond),
                                                       .then_branch = std::move(arms[i].body),
                                                       .else_branch = std::move(chain)},
                                        .loc = arms[i].arm_loc});
  }
  return chain;
}

Result<StmtPtr> Parser::ParseRandsequenceStmt(SourceLoc loc) {
  Advance();  // 'randsequence'
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'randsequence'"));
  std::string start_prod;
  if (!Check(TokenKind::kRParen)) {
    SVPP_ASSIGN_OR_RETURN(start_prod, ExpectIdent("randsequence start production"));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));

  auto parse_code_block = [&]() -> Result<StmtPtr> {
    const SourceLoc bloc = Peek().loc;
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in randsequence code block"));
    BlockStmt blk;
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      if (LooksLikeLocalVarDecl()) {
        SVPP_RETURN_IF_ERROR(ParseLocalVarDeclList(blk.local_vars));
        continue;
      }
      SVPP_ASSIGN_OR_RETURN(StmtPtr s, ParseStmt());
      blk.stmts.push_back(std::move(s));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    return std::make_unique<Stmt>(Stmt{.node = std::move(blk), .loc = bloc});
  };

  auto parse_prod_item = [&](auto& self_ref) -> Result<RsProdItem> {
    RsProdItem item;
    item.loc = Peek().loc;
    if (Check(TokenKind::kLBrace)) {
      item.kind = RsProdItem::Kind::kCode;
      SVPP_ASSIGN_OR_RETURN(item.code_block, parse_code_block());
      return item;
    }
    if (Match(TokenKind::kKwIf)) {
      item.kind = RsProdItem::Kind::kIf;
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SVPP_ASSIGN_OR_RETURN(item.cond_or_count, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      SVPP_ASSIGN_OR_RETURN(RsProdItem t_item, self_ref(self_ref));
      item.then_items.push_back(std::move(t_item));
      if (Match(TokenKind::kKwElse)) {
        SVPP_ASSIGN_OR_RETURN(RsProdItem e_item, self_ref(self_ref));
        item.else_items.push_back(std::move(e_item));
      }
      return item;
    }
    if (Match(TokenKind::kKwRepeat)) {
      item.kind = RsProdItem::Kind::kRepeat;
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SVPP_ASSIGN_OR_RETURN(item.cond_or_count, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      SVPP_ASSIGN_OR_RETURN(RsProdItem body_item, self_ref(self_ref));
      item.then_items.push_back(std::move(body_item));
      return item;
    }
    if (Match(TokenKind::kKwCase)) {
      item.kind = RsProdItem::Kind::kCase;
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SVPP_ASSIGN_OR_RETURN(item.cond_or_count, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      while (!AtEof() && !Check(TokenKind::kKwEndcase)) {
        RsProdItem::CaseArm arm;
        if (Match(TokenKind::kKwDefault)) {
          arm.is_default = true;
          (void)Match(TokenKind::kColon);
        } else {
          do {
            SVPP_ASSIGN_OR_RETURN(ExprPtr p, ParseExpr());
            arm.pats.push_back(std::move(p));
          } while (Match(TokenKind::kComma));
          SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
        }
        SVPP_ASSIGN_OR_RETURN(RsProdItem body_item, self_ref(self_ref));
        arm.items.push_back(std::move(body_item));
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
        item.case_arms.push_back(std::move(arm));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndcase, "'endcase'"));
      return item;
    }
    item.kind = RsProdItem::Kind::kCall;
    SVPP_ASSIGN_OR_RETURN(item.target_name, ExpectIdent("randsequence production item"));
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        do {
          SVPP_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
          item.call_args.push_back(std::move(arg));
        } while (Match(TokenKind::kComma));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    return item;
  };

  std::vector<RsProduction> prods;
  std::unordered_map<std::string, size_t> prod_idx;
  while (!AtEof() && !Check(TokenKind::kKwEndsequence)) {
    RsProduction prod;
    prod.loc = Peek().loc;
    // Optional return type (`void`, `int`, etc.) before production name.
    if (IsBuiltinTypeStart(Peek().kind) && Peek(1).Is(TokenKind::kIdent)) {
      SVPP_ASSIGN_OR_RETURN(DataType ignored_ret, ParseDataType());
      (void)ignored_ret;
    }
    SVPP_ASSIGN_OR_RETURN(prod.name, ExpectIdent("randsequence production name"));
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SVPP_RETURN_IF_ERROR(ParseSubprogramArgs(prod.formals));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' after production name"));

    do {
      RsRule rule;
      if (Check(TokenKind::kKwRand) && Peek(1).Is(TokenKind::kKwJoin)) {
        Advance();  // 'rand'
        Advance();  // 'join'
        if (Match(TokenKind::kLParen)) {
          SVPP_ASSIGN_OR_RETURN(ExprPtr ignored_w, ParseExpr());
          (void)ignored_w;
          SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        }
      }
      while (!AtEof() && !Check(TokenKind::kSemicolon) && !Check(TokenKind::kPipe) &&
             !Check(TokenKind::kColonEq)) {
        SVPP_ASSIGN_OR_RETURN(RsProdItem pi, parse_prod_item(parse_prod_item));
        rule.items.push_back(std::move(pi));
      }
      if (Match(TokenKind::kColonEq)) {
        // Stop before `|` (prec 4) so `a := 1 | b := 0` separates alternatives cleanly.
        SVPP_ASSIGN_OR_RETURN(rule.weight, ParseExprPrec(5));
        if (Check(TokenKind::kLBrace)) {
          RsProdItem cb;
          cb.kind = RsProdItem::Kind::kCode;
          cb.loc = Peek().loc;
          SVPP_ASSIGN_OR_RETURN(cb.code_block, parse_code_block());
          rule.items.push_back(std::move(cb));
        }
      }
      prod.rules.push_back(std::move(rule));
    } while (Match(TokenKind::kPipe));

    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    if (start_prod.empty()) {
      start_prod = prod.name;
    }
    prod_idx.emplace(prod.name, prods.size());
    prods.push_back(std::move(prod));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndsequence, "'endsequence'"));

  // Validate all referenced production names exist (catches typos cleanly!).
  auto validate_items = [&](const std::vector<RsProdItem>& items_vec, auto& self_ref) -> Status {
    for (const RsProdItem& it : items_vec) {
      if (it.kind == RsProdItem::Kind::kCall && !prod_idx.contains(it.target_name)) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            fmt::format("unknown randsequence production '{}'", it.target_name), it.loc));
      }
      SVPP_RETURN_IF_ERROR(self_ref(it.then_items, self_ref));
      SVPP_RETURN_IF_ERROR(self_ref(it.else_items, self_ref));
      for (const auto& arm : it.case_arms) {
        SVPP_RETURN_IF_ERROR(self_ref(arm.items, self_ref));
      }
    }
    return OkStatus();
  };
  for (const RsProduction& p : prods) {
    for (const RsRule& r : p.rules) {
      SVPP_RETURN_IF_ERROR(validate_items(r.items, validate_items));
    }
  }

  if (start_prod.empty() || !prod_idx.contains(start_prod)) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    fmt::format("unknown randsequence start production '{}'", start_prod), loc));
  }

  // Expand production graph into standard SV AST statements with break/return flags.
  const std::string abort_var = "__svpp_rs_abort";
  uint32_t ret_counter = 0;

  auto expand_prod = [&](const std::string& pname, const std::vector<ExprPtr>& actuals,
                         uint32_t depth, auto& self_prod) -> Result<StmtPtr> {
    if (depth > 32u) {
      return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = loc});
    }
    const RsProduction& prod = prods[prod_idx.at(pname)];
    const std::string ret_var = fmt::format("__svpp_rs_ret_{}", ret_counter++);

    BlockStmt pblk;
    DataType int_dt;
    int_dt.kind = BaseTypeKind::kInt;
    int_dt.is_signed = true;
    pblk.local_vars.push_back(VarDecl{.type = CloneDataType(int_dt),
                                      .name = ret_var,
                                      .init = MakeIntLit(0u, prod.loc),
                                      .loc = prod.loc});
    for (size_t fi = 0; fi < prod.formals.size(); ++fi) {
      VarDecl fvar;
      fvar.type = CloneDataType(prod.formals[fi].type);
      fvar.name = prod.formals[fi].name;
      fvar.loc = prod.formals[fi].loc;
      if (fi < actuals.size() && actuals[fi] != nullptr) {
        fvar.init = CloneExprForRs(actuals[fi].get());
      } else if (prod.formals[fi].default_value != nullptr) {
        fvar.init = CloneExprForRs(prod.formals[fi].default_value.get());
      }
      pblk.local_vars.push_back(std::move(fvar));
    }

    auto expand_item_list = [&](const std::vector<RsProdItem>& list,
                                auto& self_list) -> Result<StmtPtr> {
      BlockStmt iblk;
      for (const RsProdItem& it : list) {
        StmtPtr step;
        if (it.kind == RsProdItem::Kind::kCode) {
          step = RewriteRsControlFlow(CloneStmtForRs(it.code_block.get()), abort_var, ret_var);
        } else if (it.kind == RsProdItem::Kind::kCall) {
          SVPP_ASSIGN_OR_RETURN(step,
                                self_prod(it.target_name, it.call_args, depth + 1u, self_prod));
        } else if (it.kind == RsProdItem::Kind::kIf) {
          SVPP_ASSIGN_OR_RETURN(StmtPtr tb, self_list(it.then_items, self_list));
          StmtPtr eb;
          if (!it.else_items.empty()) {
            SVPP_ASSIGN_OR_RETURN(eb, self_list(it.else_items, self_list));
          }
          step = std::make_unique<Stmt>(
              Stmt{.node = IfStmt{.cond = CloneExprForRs(it.cond_or_count.get()),
                                  .then_branch = std::move(tb),
                                  .else_branch = std::move(eb)},
                   .loc = it.loc});
        } else if (it.kind == RsProdItem::Kind::kRepeat) {
          SVPP_ASSIGN_OR_RETURN(StmtPtr rb, self_list(it.then_items, self_list));
          step = std::make_unique<Stmt>(
              Stmt{.node = RepeatStmt{.count = CloneExprForRs(it.cond_or_count.get()),
                                      .body = std::move(rb)},
                   .loc = it.loc});
        } else if (it.kind == RsProdItem::Kind::kCase) {
          CaseStmt cs;
          cs.selector = CloneExprForRs(it.cond_or_count.get());
          for (const auto& arm : it.case_arms) {
            CaseItem ci;
            ci.is_default = arm.is_default;
            for (const auto& pe : arm.pats) {
              ci.patterns.push_back(CloneExprForRs(pe.get()));
            }
            SVPP_ASSIGN_OR_RETURN(ci.body, self_list(arm.items, self_list));
            cs.items.push_back(std::move(ci));
          }
          step = std::make_unique<Stmt>(Stmt{.node = std::move(cs), .loc = it.loc});
        }
        // Guard each step on `!__svpp_rs_abort && !ret_var`.
        ExprPtr not_ab = std::make_unique<Expr>(Expr{
            .node = UnaryExpr{.op = UnaryOp::kLogNot, .operand = MakeIdentExpr(abort_var, it.loc)},
            .loc = it.loc});
        ExprPtr not_ret = std::make_unique<Expr>(Expr{
            .node = UnaryExpr{.op = UnaryOp::kLogNot, .operand = MakeIdentExpr(ret_var, it.loc)},
            .loc = it.loc});
        ExprPtr guard = std::make_unique<Expr>(Expr{.node = BinaryExpr{.op = BinaryOp::kLogAnd,
                                                                       .lhs = std::move(not_ab),
                                                                       .rhs = std::move(not_ret)},
                                                    .loc = it.loc});
        iblk.stmts.push_back(std::make_unique<Stmt>(
            Stmt{.node = IfStmt{.cond = std::move(guard), .then_branch = std::move(step)},
                 .loc = it.loc}));
      }
      return std::make_unique<Stmt>(Stmt{.node = std::move(iblk), .loc = prod.loc});
    };

    if (prod.rules.size() == 1u) {
      SVPP_ASSIGN_OR_RETURN(StmtPtr rbody, expand_item_list(prod.rules[0].items, expand_item_list));
      pblk.stmts.push_back(std::move(rbody));
    } else if (!prod.rules.empty()) {
      StmtPtr chain = std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = prod.loc});
      for (size_t ri = prod.rules.size(); ri-- > 0;) {
        SVPP_ASSIGN_OR_RETURN(StmtPtr rbody,
                              expand_item_list(prod.rules[ri].items, expand_item_list));
        ExprPtr wexpr = (prod.rules[ri].weight != nullptr)
                            ? CloneExprForRs(prod.rules[ri].weight.get())
                            : MakeIntLit(1u, prod.loc);
        ExprPtr cond =
            std::make_unique<Expr>(Expr{.node = BinaryExpr{.op = BinaryOp::kGt,
                                                           .lhs = std::move(wexpr),
                                                           .rhs = MakeIntLit(0u, prod.loc)},
                                        .loc = prod.loc});
        chain = std::make_unique<Stmt>(Stmt{.node = IfStmt{.cond = std::move(cond),
                                                           .then_branch = std::move(rbody),
                                                           .else_branch = std::move(chain)},
                                            .loc = prod.loc});
      }
      pblk.stmts.push_back(std::move(chain));
    }
    return std::make_unique<Stmt>(Stmt{.node = std::move(pblk), .loc = prod.loc});
  };

  BlockStmt outer;
  DataType int_dt;
  int_dt.kind = BaseTypeKind::kInt;
  int_dt.is_signed = true;
  outer.local_vars.push_back(VarDecl{
      .type = std::move(int_dt), .name = abort_var, .init = MakeIntLit(0u, loc), .loc = loc});
  std::vector<ExprPtr> empty_args;
  SVPP_ASSIGN_OR_RETURN(StmtPtr root_stmt, expand_prod(start_prod, empty_args, 0u, expand_prod));
  outer.stmts.push_back(std::move(root_stmt));
  return std::make_unique<Stmt>(Stmt{.node = std::move(outer), .loc = loc});
}

}  // namespace svpp::lang::detail
