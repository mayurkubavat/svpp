#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

Status Parser::ParseSvaSeqSteps(std::vector<SvaSeqStep>& out) {
  auto parse_delay = [&](uint32_t& d_min, uint32_t& d_max) -> Status {
    if (Match(TokenKind::kLBracket)) {
      const Token t0 = Advance();
      d_min = static_cast<uint32_t>(std::strtoul(t0.text.c_str(), nullptr, 10));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
      if (Match(TokenKind::kDollar)) {
        d_max = d_min + 64u;
      } else {
        const Token t1 = Advance();
        d_max = static_cast<uint32_t>(std::strtoul(t1.text.c_str(), nullptr, 10));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    } else {
      const Token t0 = Advance();
      d_min = static_cast<uint32_t>(std::strtoul(t0.text.c_str(), nullptr, 10));
      d_max = d_min;
    }
    return OkStatus();
  };

  auto parse_one_step = [&](uint32_t min_d, uint32_t max_d) -> Status {
    SVPP_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
    SvaSeqStep step;
    step.min_delay = min_d;
    step.max_delay = max_d;
    step.expr = std::move(e);
    out.push_back(std::move(step));
    return OkStatus();
  };

  uint32_t init_min = 0;
  uint32_t init_max = 0;
  if (Match(TokenKind::kDoubleHash)) {
    SVPP_RETURN_IF_ERROR(parse_delay(init_min, init_max));
  }
  SVPP_RETURN_IF_ERROR(parse_one_step(init_min, init_max));
  while (Match(TokenKind::kDoubleHash)) {
    uint32_t d_min = 0;
    uint32_t d_max = 0;
    SVPP_RETURN_IF_ERROR(parse_delay(d_min, d_max));
    SVPP_RETURN_IF_ERROR(parse_one_step(d_min, d_max));
  }
  return OkStatus();
}

Result<SvaPropertyExpr> Parser::ParseSvaPropertyExpr() {
  SvaPropertyExpr prop;
  if (Match(TokenKind::kAt)) {
    SVPP_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    prop.clock_event = std::move(ev);
  }
  if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
    Advance();  // 'disable'
    Advance();  // 'iff'
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_ASSIGN_OR_RETURN(prop.disable_iff, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }

  // Optional parenthesized property body (when wrapping `@(...)` / `disable iff`).
  const bool outer_paren = Check(TokenKind::kLParen) &&
                           (Peek(1).Is(TokenKind::kAt) || Peek(1).Is(TokenKind::kKwDisable));
  if (outer_paren) {
    Advance();  // '('
    if (Match(TokenKind::kAt)) {
      SVPP_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
      prop.clock_event = std::move(ev);
    }
    if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
      Advance();
      Advance();
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SVPP_ASSIGN_OR_RETURN(prop.disable_iff, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
  }

  SVPP_ASSIGN_OR_RETURN(prop.root_prop, ParseSvaPropExpr());

  if (outer_paren) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  return prop;
}

Status Parser::ParseSvaNamedDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'property' | 'sequence'
  SvaNamedDecl decl;
  decl.is_sequence = kw.Is(TokenKind::kKwSequence);
  decl.loc = kw.loc;
  SVPP_ASSIGN_OR_RETURN(decl.name, ExpectIdent("property/sequence name"));
  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      do {
        if (CheckIdentKw("untyped")) {
          Advance();
        } else if (IsBuiltinTypeStart(Peek().kind)) {
          SVPP_ASSIGN_OR_RETURN(DataType ignored_dt, ParseDataType());
          (void)ignored_dt;
        }
        SVPP_ASSIGN_OR_RETURN(std::string arg_name, ExpectIdent("formal arg name"));
        decl.formal_args.push_back(std::move(arg_name));
      } while (Match(TokenKind::kComma));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // Optional sequence/property local variable declarations (IEEE 1800 §16.10).
  auto is_sva_local_var_start = [&]() noexcept -> bool {
    const TokenKind k0 = Peek(0).kind;
    if (k0 == TokenKind::kKwStatic || k0 == TokenKind::kKwAutomatic || k0 == TokenKind::kKwConst ||
        IsBuiltinTypeStart(k0)) {
      return !Peek(1).Is(TokenKind::kTick);
    }
    if (!IsNamedTypeBeforeIdent()) {
      return false;
    }
    const std::string_view t0 = Peek(0).text;
    const std::string_view t1 = Peek(1).text;
    if (t0 == "accept_on" || t0 == "reject_on" || t0 == "sync_accept_on" ||
        t0 == "sync_reject_on" || t0 == "s_eventually" || t0 == "eventually" || t0 == "strong" ||
        t0 == "weak") {
      return false;
    }
    if (t1 == "throughout" || t1 == "within" || t1 == "intersect" || t1 == "until" ||
        t1 == "s_until" || t1 == "until_with" || t1 == "s_until_with") {
      return false;
    }
    return true;
  };
  while (!AtEof() && is_sva_local_var_start()) {
    SVPP_RETURN_IF_ERROR(ParseLocalVarDeclList(decl.local_vars));
  }

  if (decl.is_sequence) {
    if (Match(TokenKind::kAt)) {
      SVPP_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
      decl.body.clock_event = std::move(ev);
    }
    SVPP_ASSIGN_OR_RETURN(decl.body.root_seq, ParseSvaSeqExpr());
  } else {
    SVPP_ASSIGN_OR_RETURN(decl.body, ParseSvaPropertyExpr());
  }
  (void)Match(TokenKind::kSemicolon);
  if (decl.is_sequence) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndsequence, "'endsequence'"));
  } else {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndproperty, "'endproperty'"));
  }
  if (Match(TokenKind::kColon)) {
    SVPP_ASSIGN_OR_RETURN(std::string end_lbl, ExpectIdent("end label"));
    (void)end_lbl;
  }
  items.push_back(ModuleItem{.node = std::move(decl), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseConcurrentAssertDecl(std::vector<ModuleItem>& items, std::string label) {
  const Token kw = Advance();  // 'assert' | 'assume' | 'cover'
  ConcurrentAssertDecl ca;
  ca.loc = kw.loc;
  ca.label = std::move(label);
  if (kw.Is(TokenKind::kKwAssume)) {
    ca.kind = ConcurrentAssertDecl::Kind::kAssume;
  } else if (kw.Is(TokenKind::kKwCover)) {
    ca.kind = ConcurrentAssertDecl::Kind::kCover;
  }
  // IEEE 1800-2023 §16.4 module-level deferred immediate assertion:
  // `assert #0 (cond) ...`, `assert final (cond) ...`, `assume final (cond)`, `cover #0 (cond)`.
  if (Check(TokenKind::kHash) || Check(TokenKind::kKwFinal) || Check(TokenKind::kLParen)) {
    ImmediateAssertStmt ia;
    if (kw.Is(TokenKind::kKwAssume)) {
      ia.kind = ImmediateAssertStmt::Kind::kAssume;
    } else if (kw.Is(TokenKind::kKwCover)) {
      ia.kind = ImmediateAssertStmt::Kind::kCover;
    }
    if (Match(TokenKind::kHash)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kIntLiteral, "'0' after '#'"));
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
      items.push_back(ModuleItem{.node = ProcessDecl{.kind = ProcessKind::kAlwaysComb,
                                                     .body = std::make_unique<Stmt>(Stmt{
                                                         .node = std::move(ia), .loc = kw.loc}),
                                                     .loc = kw.loc},
                                 .loc = kw.loc});
      return OkStatus();
    }
    if (Match(TokenKind::kKwElse)) {
      SVPP_ASSIGN_OR_RETURN(ia.fail_stmt, ParseStmt());
    }
    items.push_back(ModuleItem{.node = ProcessDecl{.kind = ProcessKind::kAlwaysComb,
                                                   .body = std::make_unique<Stmt>(
                                                       Stmt{.node = std::move(ia), .loc = kw.loc}),
                                                   .loc = kw.loc},
                               .loc = kw.loc});
    return OkStatus();
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwProperty, "'property'"));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  SVPP_ASSIGN_OR_RETURN(ca.prop, ParseSvaPropertyExpr());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
    SVPP_ASSIGN_OR_RETURN(ca.pass_stmt, ParseStmt());
  } else if (Match(TokenKind::kSemicolon)) {
    items.push_back(ModuleItem{.node = std::move(ca), .loc = kw.loc});
    return OkStatus();
  }
  if (Match(TokenKind::kKwElse)) {
    SVPP_ASSIGN_OR_RETURN(ca.fail_stmt, ParseStmt());
  }
  items.push_back(ModuleItem{.node = std::move(ca), .loc = kw.loc});
  return OkStatus();
}

}  // namespace svpp::lang::detail
