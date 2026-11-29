// =============================================================================
// libs/svpp_lang/src/parser_types_ext.cpp — IEEE 1800 §7.3/§7.12/§11.4.14/§11.9
//                                           & Upstream UVM 1.2 Parser Extensions
// =============================================================================
// Modular parser helpers kept out of parser_expr.cpp / parser_decl.cpp /
// parser_stmt.cpp to preserve <=1,000 LOC per translation unit:
//   - Packed & tagged unions (`union [tagged] [packed] { ... }`, §7.3)
//   - Tagged union expressions (`tagged Valid 42`, `tagged Invalid`, §11.9)
//   - Pattern matching (`u matches tagged Valid .v`, §12.6)
//   - Streaming operators (`{>>{...}}`, `{<<8{...}}`, `{<<byte{...}}`, §11.4.14)
//   - Array locator/order/reduction `with (expr)` clauses (§7.12)
//   - Named call/constructor args `.arg(val)`, omitted default args, `$bits(type)`
//   - Block-local & subprogram-local `typedef` declarations
// =============================================================================

#include <fmt/format.h>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

Result<std::string> Parser::ExpectMemberName() {
  switch (Peek().kind) {
    case TokenKind::kIdent:
    case TokenKind::kKwNew:
    case TokenKind::kKwUnique:
    case TokenKind::kKwAnd:
    case TokenKind::kKwOr:
    case TokenKind::kKwXor:
      return Advance().text;
    default:
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          fmt::format("expected identifier for member name, got '{}'", Peek().text), Peek().loc));
  }
}

Result<DataType> Parser::ParseUnionType() {
  DataType dt;
  dt.loc = tokens_[pos_ - 1].loc;
  bool is_tagged = false;
  while (true) {
    if (Match(TokenKind::kKwTagged)) {
      is_tagged = true;
    } else if (Match(TokenKind::kKwPacked)) {
      // Optional `packed` qualifier.
    } else if (Check(TokenKind::kIdent) && Peek().text == "soft") {
      Advance();  // IEEE 1800-2023 §7.3.1 `union soft packed`
    } else if (Check(TokenKind::kKwSigned) || Check(TokenKind::kKwUnsigned)) {
      ParseOptionalSigning(dt);
    } else {
      break;
    }
  }
  dt.kind = is_tagged ? BaseTypeKind::kUnionTagged : BaseTypeKind::kUnionPacked;
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{'"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    SVPP_ASSIGN_OR_RETURN(DataType ftype, ParseDataType());
    do {
      const SourceLoc floc = Peek().loc;
      SVPP_ASSIGN_OR_RETURN(std::string fname, ExpectIdent("union field name"));
      dt.struct_fields.push_back(StructFieldDecl{
          .type = std::make_unique<DataType>(CloneDataType(ftype)),
          .name = std::move(fname),
          .loc = floc,
      });
    } while (Match(TokenKind::kComma));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  SVPP_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
  return dt;
}

bool Parser::CanStartTaggedOperand() const noexcept {
  const TokenKind k = Peek().kind;
  switch (k) {
    case TokenKind::kIntLiteral:
    case TokenKind::kRealLiteral:
    case TokenKind::kTimeLiteral:
    case TokenKind::kStringLiteral:
    case TokenKind::kIdent:
    case TokenKind::kSystemIdent:
    case TokenKind::kLParen:
    case TokenKind::kLBrace:
    case TokenKind::kTickLBrace:
    case TokenKind::kDollar:
    case TokenKind::kKwNull:
    case TokenKind::kKwThis:
    case TokenKind::kKwSuper:
    case TokenKind::kKwTagged:
    case TokenKind::kPlus:
    case TokenKind::kMinus:
    case TokenKind::kTilde:
    case TokenKind::kBang:
    case TokenKind::kAmp:
    case TokenKind::kPipe:
    case TokenKind::kCaret:
    case TokenKind::kTildeAmp:
    case TokenKind::kTildePipe:
    case TokenKind::kTildeCaret:
      return true;
    default:
      return (IsBuiltinTypeStart(k) || k == TokenKind::kKwSigned || k == TokenKind::kKwUnsigned) &&
             Peek(1).Is(TokenKind::kTick);
  }
}

Result<ExprPtr> Parser::ParseTaggedExpr(SourceLoc loc) {
  SVPP_ASSIGN_OR_RETURN(std::string member, ExpectIdent("tagged union member"));
  ExprPtr val;
  if (CanStartTaggedOperand()) {
    SVPP_ASSIGN_OR_RETURN(val, ParseExprPrec(9));
  }
  return std::make_unique<Expr>(Expr{
      .node = TaggedExpr{.member = std::move(member), .value = std::move(val)},
      .loc = loc,
  });
}

Result<ExprPtr> Parser::ParseMatchesExpr(ExprPtr lhs, SourceLoc loc) {
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwTagged, "'tagged' in matches pattern"));
  SVPP_ASSIGN_OR_RETURN(std::string member, ExpectIdent("tagged union member"));
  MatchesExpr me;
  me.expr = std::move(lhs);
  me.member = std::move(member);
  if (Match(TokenKind::kDotStar)) {
    me.is_wildcard = true;
  } else if (Match(TokenKind::kDot)) {
    if (Match(TokenKind::kStar)) {
      me.is_wildcard = true;
    } else {
      SVPP_ASSIGN_OR_RETURN(me.bind_var, ExpectIdent("pattern variable name"));
    }
  } else if (Match(TokenKind::kTickLBrace)) {
    // IEEE 1800-2023 §12.6 structure/array pattern inside `tagged m '{.v1, 0}`:
    me.is_wildcard = true;
    if (!Check(TokenKind::kRBrace)) {
      do {
        if (Match(TokenKind::kDotStar)) {
          // wildcard element
        } else if (Match(TokenKind::kDot)) {
          if (!Match(TokenKind::kStar)) {
            SVPP_ASSIGN_OR_RETURN(std::string bname, ExpectIdent("pattern bind variable"));
            if (me.bind_var.empty()) {
              me.bind_var = std::move(bname);
            } else {
              me.extra_bind_vars.push_back(std::move(bname));
            }
          }
        } else if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
          Advance();
          Advance();
          if (Match(TokenKind::kDot)) {
            if (!Match(TokenKind::kStar)) {
              SVPP_ASSIGN_OR_RETURN(std::string bname, ExpectIdent("pattern bind variable"));
              if (me.bind_var.empty()) {
                me.bind_var = std::move(bname);
              } else {
                me.extra_bind_vars.push_back(std::move(bname));
              }
            }
          } else {
            SVPP_ASSIGN_OR_RETURN(ExprPtr ignored_p, ParseExpr());
            (void)ignored_p;
          }
        } else {
          SVPP_ASSIGN_OR_RETURN(ExprPtr ignored_p, ParseExpr());
          (void)ignored_p;
        }
      } while (Match(TokenKind::kComma));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' in pattern"));
  } else if (CanStartTaggedOperand()) {
    SVPP_ASSIGN_OR_RETURN(me.literal_pat, ParseExprPrec(9));
  } else {
    me.is_wildcard = true;
  }
  return std::make_unique<Expr>(Expr{.node = std::move(me), .loc = loc});
}

Result<ExprPtr> Parser::ParseStreamExpr(SourceLoc loc) {
  StreamExpr se;
  se.is_left = Advance().Is(TokenKind::kShl);  // '<<' or '>>'
  if (!Check(TokenKind::kLBrace)) {
    if (IsBuiltinTypeStart(Peek().kind)) {
      SVPP_ASSIGN_OR_RETURN(DataType st, ParseDataType());
      se.slice_type = std::make_unique<DataType>(std::move(st));
    } else {
      SVPP_ASSIGN_OR_RETURN(se.slice_expr, ParseExpr());
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in streaming concatenation"));
  if (!Check(TokenKind::kRBrace)) {
    do {
      SVPP_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
      // Optional `with [range]` slice suffix on streaming array items (§11.4.14.4).
      if (Match(TokenKind::kKwWith) && Check(TokenKind::kLBracket)) {
        Advance();  // '['
        int depth = 1;
        while (!AtEof() && depth > 0) {
          if (Check(TokenKind::kLBracket)) {
            ++depth;
          } else if (Check(TokenKind::kRBracket)) {
            --depth;
          }
          Advance();
        }
      }
      se.elements.push_back(std::move(elem));
    } while (Match(TokenKind::kComma));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  return std::make_unique<Expr>(Expr{.node = std::move(se), .loc = loc});
}

Status Parser::ParseCallArgList(std::vector<ExprPtr>& args, std::vector<std::string>& arg_names,
                                bool allow_type_arg) {
  if (Check(TokenKind::kRParen)) {
    return OkStatus();
  }
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    if (Check(TokenKind::kComma)) {
      // Omitted positional default argument: `foo(a, , c)` (IEEE 1800 §13.5.3).
      args.push_back(nullptr);
      arg_names.emplace_back();
    } else if (Match(TokenKind::kDot)) {
      // Named argument: `.formal_name(expr)` or `.formal_name()` (IEEE 1800 §13.5.4).
      SVPP_ASSIGN_OR_RETURN(std::string aname, ExpectIdent("named argument"));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      ExprPtr aval;
      if (!Check(TokenKind::kRParen)) {
        SVPP_ASSIGN_OR_RETURN(aval, ParseExpr());
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      args.push_back(std::move(aval));
      arg_names.push_back(std::move(aname));
    } else if (allow_type_arg && IsBuiltinTypeStart(Peek().kind) && !Peek(1).Is(TokenKind::kTick)) {
      // Type argument to `$bits(byte)`, `$bits(int)`, `$bits(logic [15:0])`, etc.
      const SourceLoc tloc = Peek().loc;
      SVPP_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
      args.push_back(std::make_unique<Expr>(Expr{
          .node = TypeArgExpr{.type = std::make_unique<DataType>(std::move(dt))},
          .loc = tloc,
      }));
      arg_names.emplace_back();
    } else {
      SVPP_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
      args.push_back(std::move(arg));
      arg_names.emplace_back();
    }
    if (!Match(TokenKind::kComma)) {
      break;
    }
    if (Check(TokenKind::kRParen)) {
      // Trailing omitted default arg `foo(a,)`.
      args.push_back(nullptr);
      arg_names.emplace_back();
      break;
    }
  }
  return OkStatus();
}

Status Parser::ParseArrayWithClause(CallExpr& call) {
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'with'"));
  SVPP_ASSIGN_OR_RETURN(call.array_with_expr, ParseExpr());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  call.has_array_with = true;
  if (call.args.size() == 1u && call.args[0] != nullptr &&
      (call.arg_names.empty() || call.arg_names[0].empty())) {
    if (const auto* id = std::get_if<IdentExpr>(&call.args[0]->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      call.array_with_iter = id->name;
      call.args.clear();
      call.arg_names.clear();
      return OkStatus();
    }
  }
  call.array_with_iter = "item";
  return OkStatus();
}

Result<TypedefDecl> Parser::ParseSingleTypedef() {
  const Token kw = Advance();  // 'typedef'
  // Forward typedef: `typedef [interface] class|struct|union|enum Foo;`
  if (Check(TokenKind::kKwInterface) && Peek(1).Is(TokenKind::kKwClass) &&
      Peek(2).Is(TokenKind::kIdent) && Peek(3).Is(TokenKind::kSemicolon)) {
    Advance();
    Advance();
    std::string fname = Advance().text;
    Advance();
    return TypedefDecl{.type = DataType{}, .name = std::move(fname), .loc = kw.loc};
  }
  if ((Check(TokenKind::kKwClass) || Check(TokenKind::kKwStruct) || Check(TokenKind::kKwUnion) ||
       Check(TokenKind::kKwEnum) || Check(TokenKind::kKwInterface)) &&
      Peek(1).Is(TokenKind::kIdent) && Peek(2).Is(TokenKind::kSemicolon)) {
    Advance();
    std::string fname = Advance().text;
    Advance();
    return TypedefDecl{.type = DataType{}, .name = std::move(fname), .loc = kw.loc};
  }
  SVPP_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
  SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("typedef name"));
  TypedefDecl td;
  td.type = std::move(dt);
  td.name = std::move(name);
  td.loc = kw.loc;
  SVPP_RETURN_IF_ERROR(ParseUnpackedDims(td.unpacked_dims));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return td;
}

}  // namespace svpp::lang::detail
