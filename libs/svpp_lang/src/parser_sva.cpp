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

  // Optional parenthesized property body (only when wrapping `@(...)` / `disable iff`).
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

  std::vector<SvaSeqStep> lhs;
  SVPP_RETURN_IF_ERROR(ParseSvaSeqSteps(lhs));
  if (Match(TokenKind::kPipeArrow)) {
    prop.implication = SvaImplicationKind::kOverlap;
    prop.antecedent = std::move(lhs);
    SVPP_RETURN_IF_ERROR(ParseSvaSeqSteps(prop.consequent));
  } else if (Match(TokenKind::kPipeEqArrow)) {
    prop.implication = SvaImplicationKind::kNonOverlap;
    prop.antecedent = std::move(lhs);
    SVPP_RETURN_IF_ERROR(ParseSvaSeqSteps(prop.consequent));
  } else {
    prop.implication = SvaImplicationKind::kNone;
    prop.consequent = std::move(lhs);
  }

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
        if (IsBuiltinTypeStart(Peek().kind)) {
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
  SVPP_ASSIGN_OR_RETURN(decl.body, ParseSvaPropertyExpr());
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
