#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

Result<ExprPtr> Parser::ParseExprPrec(int min_prec) {
  SVPP_ASSIGN_OR_RETURN(ExprPtr lhs, ParseUnary());

  while (!AtEof()) {
    // Logical implication `a -> b` and equivalence `a <-> b` (precedence 0, right-associative).
    if (min_prec <= 0 && ((Check(TokenKind::kArrow) && !Peek(1).Is(TokenKind::kLBrace)) ||
                          Check(TokenKind::kEquiv))) {
      const Token op_tok = Advance();
      const BinaryOp bop = op_tok.Is(TokenKind::kArrow) ? BinaryOp::kImplies : BinaryOp::kIff;
      SVPP_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExprPrec(0));
      lhs = std::make_unique<Expr>(Expr{
          .node = BinaryExpr{.op = bop, .lhs = std::move(lhs), .rhs = std::move(rhs)},
          .loc = op_tok.loc,
      });
      continue;
    }

    // Ternary `cond ? then : else` (precedence 1, right-associative).
    if (min_prec <= 1 && Match(TokenKind::kQuestion)) {
      const SourceLoc loc = tokens_[pos_ - 1].loc;
      SVPP_ASSIGN_OR_RETURN(ExprPtr then_e, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in ternary expression"));
      SVPP_ASSIGN_OR_RETURN(ExprPtr else_e, ParseExprPrec(1));
      lhs = std::make_unique<Expr>(Expr{
          .node = TernaryExpr{.cond = std::move(lhs),
                              .then_expr = std::move(then_e),
                              .else_expr = std::move(else_e)},
          .loc = loc,
      });
      continue;
    }

    // `expr matches tagged Member [.var | .* | pat]` (IEEE 1800-2023 §12.6, precedence 6).
    if (min_prec <= 6 && Match(TokenKind::kKwMatches)) {
      const SourceLoc loc = tokens_[pos_ - 1].loc;
      SVPP_ASSIGN_OR_RETURN(lhs, ParseMatchesExpr(std::move(lhs), loc));
      continue;
    }

    // `expr inside { a, [lo:hi], [v +:- tol], [v +:% pct], b }` (precedence 8).
    if (min_prec <= 8 && Match(TokenKind::kKwInside)) {
      const SourceLoc loc = tokens_[pos_ - 1].loc;
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'inside'"));
      InsideExpr ie;
      ie.value = std::move(lhs);
      while (!AtEof() && !Check(TokenKind::kRBrace)) {
        if (Match(TokenKind::kLBracket)) {
          SVPP_ASSIGN_OR_RETURN(ExprPtr lo, ParseExpr());
          bool tol_pm = false;
          bool tol_pct = false;
          if (Match(TokenKind::kPlusColonMinus)) {
            tol_pm = true;
          } else if (Match(TokenKind::kPlusColonPct)) {
            tol_pct = true;
          } else {
            SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
          }
          SVPP_ASSIGN_OR_RETURN(ExprPtr hi, ParseExpr());
          SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
          ie.ranges.push_back(InsideRange{.low = std::move(lo),
                                          .high = std::move(hi),
                                          .is_tol_plus_minus = tol_pm,
                                          .is_tol_plus_pct = tol_pct});
        } else {
          SVPP_ASSIGN_OR_RETURN(ExprPtr v, ParseExpr());
          ie.ranges.push_back(InsideRange{.low = std::move(v), .high = nullptr});
        }
        if (!Match(TokenKind::kComma)) {
          break;
        }
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      lhs = std::make_unique<Expr>(Expr{.node = std::move(ie), .loc = loc});
      continue;
    }

    const auto info = LookupInfix(Peek().kind);
    if (!info.has_value() || info->prec < min_prec) {
      break;
    }
    const SourceLoc loc = Advance().loc;
    SVPP_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExprPrec(info->prec + 1));
    lhs = std::make_unique<Expr>(Expr{
        .node = BinaryExpr{.op = info->op, .lhs = std::move(lhs), .rhs = std::move(rhs)},
        .loc = loc,
    });
  }
  return lhs;
}

Result<ExprPtr> Parser::ParseUnary() {
  const SourceLoc loc = Peek().loc;
  std::optional<UnaryOp> uop;
  switch (Peek().kind) {
    case TokenKind::kPlus:
      uop = UnaryOp::kPlus;
      break;
    case TokenKind::kMinus:
      uop = UnaryOp::kMinus;
      break;
    case TokenKind::kTilde:
      uop = UnaryOp::kBitNot;
      break;
    case TokenKind::kBang:
      uop = UnaryOp::kLogNot;
      break;
    case TokenKind::kAmp:
      uop = UnaryOp::kRedAnd;
      break;
    case TokenKind::kTildeAmp:
      uop = UnaryOp::kRedNand;
      break;
    case TokenKind::kPipe:
      uop = UnaryOp::kRedOr;
      break;
    case TokenKind::kTildePipe:
      uop = UnaryOp::kRedNor;
      break;
    case TokenKind::kCaret:
      uop = UnaryOp::kRedXor;
      break;
    case TokenKind::kTildeCaret:
      uop = UnaryOp::kRedXnor;
      break;
    case TokenKind::kPlusPlus:
      uop = UnaryOp::kPreInc;
      break;
    case TokenKind::kMinusMinus:
      uop = UnaryOp::kPreDec;
      break;
    default:
      break;
  }
  if (uop.has_value()) {
    Advance();
    SVPP_ASSIGN_OR_RETURN(ExprPtr operand, ParseUnary());
    return std::make_unique<Expr>(
        Expr{.node = UnaryExpr{.op = *uop, .operand = std::move(operand)}, .loc = loc});
  }
  return ParsePrimaryAndPostfix();
}

Result<ExprPtr> Parser::ParsePrimaryAndPostfix() {
  SVPP_ASSIGN_OR_RETURN(ExprPtr expr, ParsePrimary());

  while (!AtEof()) {
    const SourceLoc loc = Peek().loc;
    // Member access `.field` (including `super.new(...)`, `.unique`, `.and`/`.or`/`.xor`,
    // `obj.randomize with { ... }`, and `arr.find with (expr)`).
    if (Match(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(std::string mem, ExpectMemberName());
      expr = std::make_unique<Expr>(
          Expr{.node = MemberExpr{.base = std::move(expr), .member = std::move(mem)}, .loc = loc});
      if (const auto* m = std::get_if<MemberExpr>(&expr->node);
          m != nullptr && m->member == "randomize" && Check(TokenKind::kKwWith)) {
        if (!features_.enable_crv) {
          return std::unexpected(Error::Make(
              ErrorCode::kUnsupportedConstruct,
              "'randomize with' requires CRV support (disabled in --sim-only mode or built with "
              "SVPP_ENABLE_CRAVE=OFF)",
              loc));
        }
        Advance();  // 'with'
        if (Check(TokenKind::kLParen)) {
          SVPP_RETURN_IF_ERROR(SkipBalancedParens());
        }
        CallExpr call;
        call.callee = std::move(expr);
        call.has_with_clause = true;
        SVPP_RETURN_IF_ERROR(ParseConstraintBlockItems(call.with_constraints));
        expr = std::make_unique<Expr>(Expr{.node = std::move(call), .loc = loc});
      } else if (Check(TokenKind::kKwWith) && Peek(1).Is(TokenKind::kLParen)) {
        Advance();  // 'with'
        CallExpr call;
        call.callee = std::move(expr);
        SVPP_RETURN_IF_ERROR(ParseArrayWithClause(call));
        expr = std::make_unique<Expr>(Expr{.node = std::move(call), .loc = loc});
      }
      continue;
    }
    // Index / slice `[i]`, `[hi:lo]`, `[base+:w]`, `[base-:w]`
    // (leave `[*`, `[->`, `[=` for transition-bin repetition operators).
    if (Check(TokenKind::kLBracket) && !Peek(1).Is(TokenKind::kStar) &&
        !Peek(1).Is(TokenKind::kArrow) && !Peek(1).Is(TokenKind::kAssign)) {
      Advance();
      SVPP_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
      if (Match(TokenKind::kColon)) {
        SVPP_ASSIGN_OR_RETURN(ExprPtr second, ParseExpr());
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
        expr = std::make_unique<Expr>(Expr{
            .node = SliceExpr{.base = std::move(expr),
                              .kind = SliceKind::kConstRange,
                              .lhs = std::move(first),
                              .rhs = std::move(second)},
            .loc = loc,
        });
      } else if (Match(TokenKind::kPlusColon) || Match(TokenKind::kMinusColon)) {
        const SliceKind sk = (tokens_[pos_ - 1].Is(TokenKind::kPlusColon))
                                 ? SliceKind::kIndexedPlus
                                 : SliceKind::kIndexedMinus;
        SVPP_ASSIGN_OR_RETURN(ExprPtr width, ParseExpr());
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
        expr = std::make_unique<Expr>(Expr{
            .node = SliceExpr{.base = std::move(expr),
                              .kind = sk,
                              .lhs = std::move(first),
                              .rhs = std::move(width)},
            .loc = loc,
        });
      } else {
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
        expr = std::make_unique<Expr>(Expr{
            .node = IndexExpr{.base = std::move(expr), .index = std::move(first)}, .loc = loc});
      }
      continue;
    }
    // Function / method / system call `(args...)` (+ optional `with { ... }` or `with (expr)`)
    if (Match(TokenKind::kLParen)) {
      CallExpr call;
      call.callee = std::move(expr);
      const bool is_sampled_sys = [&]() {
        if (const auto* id = std::get_if<IdentExpr>(&call.callee->node); id != nullptr) {
          return id->name == "$past" || id->name == "$rose" || id->name == "$fell" ||
                 id->name == "$stable" || id->name == "$changed";
        }
        return false;
      }();
      if (is_sampled_sys) {
        if (!Check(TokenKind::kRParen)) {
          do {
            if (Match(TokenKind::kAt)) {
              SVPP_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
              call.clocking_arg = std::make_unique<EventControl>(std::move(ev));
            } else if (Check(TokenKind::kComma) || Check(TokenKind::kRParen)) {
              call.args.push_back(nullptr);
            } else {
              SVPP_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
              call.args.push_back(std::move(arg));
            }
          } while (Match(TokenKind::kComma));
        }
      } else {
        const bool allow_type_arg = [&]() {
          if (const auto* id = std::get_if<IdentExpr>(&call.callee->node); id != nullptr) {
            return id->name == "$bits" || id->name == "$typename";
          }
          return false;
        }();
        SVPP_RETURN_IF_ERROR(ParseCallArgList(call.args, call.arg_names, allow_type_arg));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      const bool is_randomize_call = [&]() {
        if (const auto* mem = std::get_if<MemberExpr>(&call.callee->node); mem != nullptr) {
          return mem->member == "randomize";
        }
        if (const auto* id = std::get_if<IdentExpr>(&call.callee->node); id != nullptr) {
          return id->name == "randomize";
        }
        return false;
      }();
      if (is_randomize_call && !features_.enable_crv) {
        return std::unexpected(Error::Make(
            ErrorCode::kUnsupportedConstruct,
            "'randomize()' requires CRV support (disabled in --sim-only mode or built with "
            "SVPP_ENABLE_CRAVE=OFF)",
            loc));
      }
      if (is_randomize_call && Match(TokenKind::kKwWith)) {
        if (Check(TokenKind::kLParen)) {
          SVPP_RETURN_IF_ERROR(SkipBalancedParens());
        }
        call.has_with_clause = true;
        SVPP_RETURN_IF_ERROR(ParseConstraintBlockItems(call.with_constraints));
      } else if (!is_randomize_call && Check(TokenKind::kKwWith) &&
                 Peek(1).Is(TokenKind::kLParen)) {
        Advance();  // 'with'
        SVPP_RETURN_IF_ERROR(ParseArrayWithClause(call));
      }
      expr = std::make_unique<Expr>(Expr{.node = std::move(call), .loc = loc});
      continue;
    }
    // Width/type cast `expr'(operand)` (e.g. `8'(x)` or `pkt_t'(raw)`).
    if (Match(TokenKind::kTick)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in cast"));
      SVPP_ASSIGN_OR_RETURN(ExprPtr operand, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (const auto* id = std::get_if<IdentExpr>(&expr->node); id != nullptr) {
        expr = std::make_unique<Expr>(Expr{
            .node =
                CastExpr{
                    .target_type = id->name, .width_expr = nullptr, .operand = std::move(operand)},
            .loc = loc,
        });
      } else {
        expr = std::make_unique<Expr>(Expr{
            .node = CastExpr{.target_type = {},
                             .width_expr = std::move(expr),
                             .operand = std::move(operand)},
            .loc = loc,
        });
      }
      continue;
    }
    // Postfix `++` / `--`
    if (Match(TokenKind::kPlusPlus)) {
      expr = std::make_unique<Expr>(
          Expr{.node = UnaryExpr{.op = UnaryOp::kPostInc, .operand = std::move(expr)}, .loc = loc});
      continue;
    }
    if (Match(TokenKind::kMinusMinus)) {
      expr = std::make_unique<Expr>(
          Expr{.node = UnaryExpr{.op = UnaryOp::kPostDec, .operand = std::move(expr)}, .loc = loc});
      continue;
    }
    break;
  }
  return expr;
}

Result<ExprPtr> Parser::ParsePrimary() {
  const Token& t = Peek();
  const SourceLoc loc = t.loc;

  if (t.Is(TokenKind::kIntLiteral)) {
    std::string raw = Advance().text;
    // Macro-expanded sized literal: `` `WIDTH'h1 `` produces `64` followed by `'h1`.
    if (Check(TokenKind::kIntLiteral) && !Peek().text.empty() && Peek().text[0] == '\'') {
      raw += Advance().text;
    }
    return std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = std::move(raw)}, .loc = loc});
  }
  if (t.Is(TokenKind::kRealLiteral)) {
    Advance();
    const double v = std::strtod(t.text.c_str(), nullptr);
    return std::make_unique<Expr>(Expr{.node = RealLiteralExpr{.value = v}, .loc = loc});
  }
  if (t.Is(TokenKind::kTimeLiteral)) {
    Advance();
    return std::make_unique<Expr>(Expr{.node = TimeLiteralExpr{.raw = t.text}, .loc = loc});
  }
  if (t.Is(TokenKind::kStringLiteral)) {
    Advance();
    return std::make_unique<Expr>(Expr{.node = StringLiteralExpr{.value = t.text}, .loc = loc});
  }
  if (Match(TokenKind::kDollar)) {
    return std::make_unique<Expr>(Expr{.node = DollarExpr{}, .loc = loc});
  }
  if (Match(TokenKind::kKwNull)) {
    return std::make_unique<Expr>(Expr{.node = NullExpr{}, .loc = loc});
  }
  if (Match(TokenKind::kKwThis)) {
    return std::make_unique<Expr>(Expr{.node = ThisExpr{}, .loc = loc});
  }
  if (Match(TokenKind::kKwSuper)) {
    return std::make_unique<Expr>(Expr{.node = SuperExpr{}, .loc = loc});
  }
  if (Match(TokenKind::kKwTagged)) {
    return ParseTaggedExpr(loc);
  }

  // `new(...)` (including named `new(.field(val))`), `new[size]`, or shallow copy `new orig`
  // (§8.12)
  if (Match(TokenKind::kKwNew)) {
    NewExpr ne;
    if (Match(TokenKind::kLBracket)) {
      SVPP_ASSIGN_OR_RETURN(ne.array_size, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
    if (Match(TokenKind::kLParen)) {
      SVPP_RETURN_IF_ERROR(ParseCallArgList(ne.args, ne.arg_names, /*allow_type_arg=*/false));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    } else if (Check(TokenKind::kIdent)) {
      SVPP_ASSIGN_OR_RETURN(ExprPtr copy_src, ParsePrimaryAndPostfix());
      ne.args.push_back(std::move(copy_src));
      ne.arg_names.emplace_back();
    }
    return std::make_unique<Expr>(Expr{.node = std::move(ne), .loc = loc});
  }

  // IEEE 1800-2023 §6.23 `type(expr_or_type)` operator in expressions.
  if (t.Is(TokenKind::kKwType) && Peek(1).Is(TokenKind::kLParen)) {
    return ParseTypeOpExpr(loc);
  }

  // Keyword type cast: `signed'(x)`, `unsigned'(x)`, `int'(x)`, `logic'(x)`, `void'(x)`, ...
  if ((IsBuiltinTypeStart(t.kind) || t.Is(TokenKind::kKwSigned) || t.Is(TokenKind::kKwUnsigned)) &&
      Peek(1).Is(TokenKind::kTick)) {
    std::string tname = Advance().text;
    Advance();  // '\''
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in type cast"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr op, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return std::make_unique<Expr>(Expr{
        .node =
            CastExpr{
                .target_type = std::move(tname), .width_expr = nullptr, .operand = std::move(op)},
        .loc = loc,
    });
  }

  // System identifier (`$display`, `$clog2`, `$time`, ...)
  if (t.Is(TokenKind::kSystemIdent)) {
    Advance();
    return std::make_unique<Expr>(
        Expr{.node = IdentExpr{.package_scope = {}, .name = t.text}, .loc = loc});
  }

  // `local::ident` or `local::this` caller-scope escape inside `randomize() with { ... }`
  // (IEEE 1800-2023 §18.7.1).
  if (t.Is(TokenKind::kKwLocal) && Peek(1).Is(TokenKind::kDoubleColon)) {
    Advance();  // 'local'
    Advance();  // '::'
    std::string target;
    if (Match(TokenKind::kKwThis)) {
      target = "this";
    } else {
      SVPP_ASSIGN_OR_RETURN(target, ExpectIdent("identifier after 'local::'"));
    }
    IdentExpr id;
    id.package_scope = "local";
    id.name = std::move(target);
    return std::make_unique<Expr>(Expr{.node = std::move(id), .loc = loc});
  }

  // Simple, package-scoped, or parameterized class-scoped identifier:
  // `foo`, `math_pkg::pkg_parity`, `uvm_config_db#(virtual bus_if)::set`, `my_tx::type_id::create`
  if (t.Is(TokenKind::kIdent)) {
    std::string cur_name = Advance().text;
    auto param_args_followed_by_scope = [&]() -> bool {
      if (!Check(TokenKind::kHash) || !Peek(1).Is(TokenKind::kLParen)) {
        return false;
      }
      size_t look = 2;
      int depth = 1;
      while (pos_ + look < tokens_.size() && depth > 0) {
        if (Peek(look).Is(TokenKind::kLParen)) {
          ++depth;
        } else if (Peek(look).Is(TokenKind::kRParen)) {
          --depth;
        }
        ++look;
      }
      return depth == 0 && Peek(look).Is(TokenKind::kDoubleColon);
    };

    std::vector<ScopeSegment> chain;
    while (true) {
      std::vector<ClassParamArg> seg_args;
      if (param_args_followed_by_scope()) {
        Advance();  // '#'
        SVPP_RETURN_IF_ERROR(ParseClassParamArgs(seg_args));
      }
      if (!Match(TokenKind::kDoubleColon)) {
        break;
      }
      chain.push_back(ScopeSegment{.name = std::move(cur_name), .param_args = std::move(seg_args)});
      if (Match(TokenKind::kKwNew)) {
        cur_name = "new";
        break;
      }
      SVPP_ASSIGN_OR_RETURN(cur_name, ExpectIdent("scoped identifier"));
    }

    IdentExpr id;
    id.name = std::move(cur_name);
    if (chain.size() == 1u && chain[0].param_args.empty()) {
      id.package_scope = chain[0].name;
    }
    id.scope_chain = std::move(chain);
    return std::make_unique<Expr>(Expr{.node = std::move(id), .loc = loc});
  }

  // Parenthesized expression `(expr)` or min:typ:max `(min : typ : max)` (§11.11)
  if (Match(TokenKind::kLParen)) {
    SVPP_ASSIGN_OR_RETURN(ExprPtr inner, ParseExpr());
    if (Match(TokenKind::kColon)) {
      SVPP_ASSIGN_OR_RETURN(ExprPtr typ, ParseExpr());
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in min:typ:max expression"));
      SVPP_ASSIGN_OR_RETURN(ExprPtr max_e, ParseExpr());
      (void)max_e;
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return typ;
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return inner;
  }

  // Assignment pattern `'{a, b}`, `'{tag: 4'h5, default: '0}`, `'{int: 0}`, `'{1: 1}`, `'{N{a, b}}`
  if (Match(TokenKind::kTickLBrace)) {
    AssignPatternExpr pat;
    if (!Check(TokenKind::kRBrace)) {
      do {
        if (Match(TokenKind::kKwDefault)) {
          SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' after 'default'"));
          SVPP_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
          pat.items.push_back(PatternItem{.key = "default", .value = std::move(val)});
        } else if (IsBuiltinTypeStart(Peek().kind) && !Peek(1).Is(TokenKind::kTick)) {
          // Type-keyed assignment pattern item (`int: 0`, `logic [3:0]: '1`, §5.10).
          const std::string tkey = Peek().text;
          SVPP_ASSIGN_OR_RETURN(DataType ignored_dt, ParseDataType());
          (void)ignored_dt;
          SVPP_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' after type key"));
          SVPP_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
          pat.items.push_back(PatternItem{.key = tkey, .value = std::move(val)});
        } else if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
          std::string key = Advance().text;
          Advance();  // ':'
          SVPP_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
          pat.items.push_back(PatternItem{.key = std::move(key), .value = std::move(val)});
        } else {
          SVPP_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
          if (Match(TokenKind::kColon)) {
            // Expression/index-keyed assignment pattern item (`1: 1`, `2+1: x`, §5.11).
            SVPP_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
            std::string kstr;
            if (const auto* il = std::get_if<IntLiteralExpr>(&first->node); il != nullptr) {
              kstr = il->raw;
            }
            pat.items.push_back(PatternItem{.key = std::move(kstr), .value = std::move(val)});
          } else if (Match(TokenKind::kLBrace)) {
            // Replicated assignment pattern `'{N{a, b}}` (§5.10 / §5.11).
            ReplicateExpr rep;
            rep.count = std::move(first);
            if (!Check(TokenKind::kRBrace)) {
              do {
                SVPP_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
                rep.elements.push_back(std::move(elem));
              } while (Match(TokenKind::kComma));
            }
            SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
            pat.items.push_back(PatternItem{
                .key = std::nullopt,
                .value = std::make_unique<Expr>(Expr{.node = std::move(rep), .loc = loc}),
            });
          } else {
            pat.items.push_back(PatternItem{.key = std::nullopt, .value = std::move(first)});
          }
        }
      } while (Match(TokenKind::kComma));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    return std::make_unique<Expr>(Expr{.node = std::move(pat), .loc = loc});
  }

  // Streaming concatenation `{>>[slice]{...}}` / `{<<[slice]{...}}`,
  // normal concatenation `{a, b}`, or replication `{N{a, b}}`
  if (Match(TokenKind::kLBrace)) {
    if (Check(TokenKind::kShr) || Check(TokenKind::kShl)) {
      return ParseStreamExpr(loc);
    }
    if (Match(TokenKind::kRBrace)) {
      return std::make_unique<Expr>(Expr{.node = ConcatExpr{}, .loc = loc});
    }
    SVPP_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
    if (Match(TokenKind::kLBrace)) {
      ReplicateExpr rep;
      rep.count = std::move(first);
      if (!Check(TokenKind::kRBrace)) {
        do {
          SVPP_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
          rep.elements.push_back(std::move(elem));
        } while (Match(TokenKind::kComma));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      return std::make_unique<Expr>(Expr{.node = std::move(rep), .loc = loc});
    }
    ConcatExpr cat;
    cat.elements.push_back(std::move(first));
    while (Match(TokenKind::kComma)) {
      SVPP_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
      cat.elements.push_back(std::move(elem));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    return std::make_unique<Expr>(Expr{.node = std::move(cat), .loc = loc});
  }

  return std::unexpected(Error::Make(ErrorCode::kCompile,
                                     fmt::format("expected expression, got '{}'", t.text), t.loc));
}

}  // namespace svpp::lang::detail
