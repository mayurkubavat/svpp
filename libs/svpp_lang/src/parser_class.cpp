#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

Result<SubprogramDecl> Parser::ParseSubprogramDecl(bool is_virtual, bool is_static,
                                                   bool is_extern) {
  const Token kw = Advance();  // 'function' | 'task'
  SubprogramDecl sub;
  sub.is_task = kw.Is(TokenKind::kKwTask);
  sub.is_virtual = is_virtual;
  sub.is_static = is_static;
  sub.is_extern = is_extern;
  sub.loc = kw.loc;

  if (Match(TokenKind::kKwAutomatic)) {
    sub.is_automatic = true;
  } else if (Match(TokenKind::kKwStatic)) {
    sub.is_automatic = false;
  }

  if (!sub.is_task) {
    // Constructor `function new(...)` has no return type.
    if (!Check(TokenKind::kKwNew)) {
      if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
        SVPP_ASSIGN_OR_RETURN(sub.return_type, ParseDataType());
      } else if (Check(TokenKind::kLBracket)) {
        SVPP_RETURN_IF_ERROR(ParsePackedDims(sub.return_type.packed_dims));
      }
    } else {
      sub.return_type.kind = BaseTypeKind::kVoid;
    }
  }

  if (Match(TokenKind::kKwNew)) {
    sub.name = "new";
  } else {
    SVPP_ASSIGN_OR_RETURN(sub.name, ExpectIdent("function/task name"));
    // Handle out-of-body method `ClassName::method_name` and `ClassName::new` cleanly.
    if (Match(TokenKind::kDoubleColon)) {
      if (Match(TokenKind::kKwNew)) {
        sub.name = sub.name + "::new";
      } else {
        SVPP_ASSIGN_OR_RETURN(std::string mname, ExpectIdent("method name"));
        sub.name = sub.name + "::" + mname;
      }
    }
  }

  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(ParseSubprogramArgs(sub.args));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  if (is_extern) {
    return sub;
  }

  const TokenKind end_kw = sub.is_task ? TokenKind::kKwEndtask : TokenKind::kKwEndfunction;
  while (!AtEof() && !Check(end_kw)) {
    const size_t loop_pos = pos_;
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kSubprogram);
      if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndclass) ||
          Check(TokenKind::kKwEndpackage)) {
        break;
      }
      if (pos_ == loop_pos && !Check(end_kw)) {
        Advance();
      }
      continue;
    }
    if (IsDirectionToken(Peek().kind)) {
      auto parse_arg = [&]() -> Status {
        const PortDir dir = TokenToPortDir(Advance().kind);
        DataType dt;
        if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
          SVPP_ASSIGN_OR_RETURN(dt, ParseDataType());
        } else if (Check(TokenKind::kLBracket)) {
          SVPP_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
        }
        do {
          const SourceLoc aloc = Peek().loc;
          SVPP_ASSIGN_OR_RETURN(std::string aname, ExpectIdent("argument name"));
          std::vector<RangeDim> unpacked;
          SVPP_RETURN_IF_ERROR(ParseUnpackedDims(unpacked));
          sub.args.push_back(SubprogramArg{
              .dir = dir,
              .type = CloneDataType(dt),
              .name = std::move(aname),
              .unpacked_dims = std::move(unpacked),
              .default_value = nullptr,
              .loc = aloc,
          });
        } while (Match(TokenKind::kComma));
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
        return OkStatus();
      };
      if (auto ast = parse_arg(); !ast.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(ast).error());
        }
        RecordError(ast.error());
        Synchronize(SyncScope::kSubprogram);
      }
      continue;
    }
    if (Check(TokenKind::kKwTypedef)) {
      if (auto td = ParseSingleTypedef(); !td.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(td).error());
        }
        RecordError(td.error());
        Synchronize(SyncScope::kSubprogram);
      } else {
        sub.local_typedefs.push_back(std::move(*td));
      }
      continue;
    }
    if (LooksLikeLocalVarDecl()) {
      if (auto vst = ParseLocalVarDeclList(sub.local_vars); !vst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(vst).error());
        }
        RecordError(vst.error());
        Synchronize(SyncScope::kSubprogram);
      }
      continue;
    }
    auto stmt = ParseStmt();
    if (!stmt.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(stmt).error());
      }
      RecordError(stmt.error());
      Synchronize(SyncScope::kSubprogram);
      if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndclass) ||
          Check(TokenKind::kKwEndpackage)) {
        break;
      }
      if (pos_ == loop_pos && !Check(end_kw)) {
        Advance();
      }
      continue;
    }
    sub.body.push_back(std::move(*stmt));
  }
  SVPP_RETURN_IF_ERROR(Expect(end_kw, sub.is_task ? "'endtask'" : "'endfunction'"));
  if (Match(TokenKind::kColon)) {
    if (Check(TokenKind::kIdent) || Check(TokenKind::kKwNew)) {
      Advance();
    }
  }
  return sub;
}

Status Parser::ParseSubprogramArgs(std::vector<SubprogramArg>& args) {
  PortDir sticky_dir = PortDir::kInput;
  bool sticky_const = false;
  DataType sticky_type;
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    const SourceLoc loc = Peek().loc;
    if (IsDirectionToken(Peek().kind)) {
      sticky_dir = TokenToPortDir(Advance().kind);
      sticky_const = false;
      sticky_type = DataType{};
    }
    if (Match(TokenKind::kKwConst)) {
      sticky_const = true;
      // `const ref ...`
      if (IsDirectionToken(Peek().kind)) {
        sticky_dir = TokenToPortDir(Advance().kind);
        sticky_type = DataType{};
      }
    }
    if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
      SVPP_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
    } else if (Check(TokenKind::kLBracket)) {
      sticky_type = DataType{};
      SVPP_RETURN_IF_ERROR(ParsePackedDims(sticky_type.packed_dims));
    }

    SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("argument name"));
    SubprogramArg arg;
    arg.dir = sticky_dir;
    arg.is_const = sticky_const;
    arg.type = CloneDataType(sticky_type);
    arg.name = std::move(name);
    arg.loc = loc;
    SVPP_RETURN_IF_ERROR(ParseUnpackedDims(arg.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SVPP_ASSIGN_OR_RETURN(arg.default_value, ParseExpr());
    }
    args.push_back(std::move(arg));

    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  return OkStatus();
}

Result<ClassDecl> Parser::ParseClassDecl() {
  ClassDecl cls;
  cls.loc = Peek().loc;
  if (Match(TokenKind::kKwVirtual) || Match(TokenKind::kKwInterface)) {
    cls.is_virtual = true;
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwClass, "'class'"));
  if (Check(TokenKind::kKwAutomatic) || Check(TokenKind::kKwStatic)) {
    Advance();
  }
  SVPP_ASSIGN_OR_RETURN(cls.name, ExpectIdent("class name"));
  if (Match(TokenKind::kHash)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVPP_RETURN_IF_ERROR(ParseParamPortList(cls.params));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  if (Match(TokenKind::kKwExtends)) {
    SVPP_ASSIGN_OR_RETURN(cls.base_name, ExpectIdent("base class name"));
    if (Match(TokenKind::kDoubleColon)) {
      SVPP_ASSIGN_OR_RETURN(std::string scoped_base, ExpectIdent("scoped base class name"));
      cls.base_name = scoped_base;
    }
    if (Match(TokenKind::kHash)) {
      SVPP_RETURN_IF_ERROR(ParseClassParamArgs(cls.base_param_args));
    }
    if (Check(TokenKind::kLParen)) {
      SVPP_RETURN_IF_ERROR(SkipBalancedParens());
    }
    // IEEE 1800 §8.26: `interface class C extends A, B;` multiple base interfaces.
    while (Match(TokenKind::kComma)) {
      SVPP_ASSIGN_OR_RETURN(std::string extra_base, ExpectIdent("base interface class name"));
      (void)extra_base;
      if (Match(TokenKind::kDoubleColon)) {
        SVPP_ASSIGN_OR_RETURN(std::string scoped_extra, ExpectIdent("scoped base class name"));
        (void)scoped_extra;
      }
      if (Match(TokenKind::kHash)) {
        std::vector<ClassParamArg> ignored_args;
        SVPP_RETURN_IF_ERROR(ParseClassParamArgs(ignored_args));
      }
    }
  }
  // IEEE 1800 §8.26.2: `class C [extends Base] implements I1, I2#(T);`
  if (CheckIdentKw("implements")) {
    Advance();
    do {
      SVPP_ASSIGN_OR_RETURN(std::string iface_name, ExpectIdent("implemented interface class"));
      (void)iface_name;
      if (Match(TokenKind::kDoubleColon)) {
        SVPP_ASSIGN_OR_RETURN(std::string scoped_if, ExpectIdent("scoped interface class"));
        (void)scoped_if;
      }
      if (Match(TokenKind::kHash)) {
        std::vector<ClassParamArg> ignored_args;
        SVPP_RETURN_IF_ERROR(ParseClassParamArgs(ignored_args));
      }
    } while (Match(TokenKind::kComma));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  while (!AtEof() && !Check(TokenKind::kKwEndclass)) {
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kClass);
      continue;
    }
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    bool is_virtual = false;
    bool is_static = false;
    bool is_extern = false;
    bool is_pure = false;
    bool is_local = false;
    bool is_protected = false;
    bool is_const = false;
    AstRandQual rand_qual = AstRandQual::kNone;
    bool hit_unsupported = false;
    while (true) {
      if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(g).error());
        }
        RecordError(g.error());
        Synchronize(SyncScope::kClass);
        hit_unsupported = true;
        break;
      }
      if (Match(TokenKind::kKwVirtual)) {
        // Careful: `virtual bus_if vif;` is a virtual interface field, not a virtual method!
        // Look ahead past any intervening method qualifiers (`protected`, `local`, `static`,
        // `extern`, `pure`, `automatic`) to detect `extern virtual protected function ...`.
        size_t la = 0;
        while (Peek(la).Is(TokenKind::kKwProtected) || Peek(la).Is(TokenKind::kKwLocal) ||
               Peek(la).Is(TokenKind::kKwStatic) || Peek(la).Is(TokenKind::kKwExtern) ||
               Peek(la).Is(TokenKind::kKwPure) || Peek(la).Is(TokenKind::kKwAutomatic)) {
          ++la;
        }
        if (Peek(la).Is(TokenKind::kKwFunction) || Peek(la).Is(TokenKind::kKwTask)) {
          is_virtual = true;
        } else {
          --pos_;
          break;
        }
      } else if (Match(TokenKind::kKwStatic)) {
        is_static = true;
      } else if (Match(TokenKind::kKwExtern)) {
        is_extern = true;
      } else if (Match(TokenKind::kKwLocal)) {
        is_local = true;
      } else if (Match(TokenKind::kKwProtected)) {
        is_protected = true;
      } else if (Match(TokenKind::kKwConst)) {
        is_const = true;
      } else if (Match(TokenKind::kKwPure)) {
        is_pure = true;
        is_extern = true;
      } else if (features_.enable_crv && Match(TokenKind::kKwRand)) {
        rand_qual = AstRandQual::kRand;
      } else if (features_.enable_crv && Match(TokenKind::kKwRandc)) {
        rand_qual = AstRandQual::kRandc;
      } else {
        break;
      }
    }
    if (hit_unsupported) {
      continue;
    }
    if (Check(TokenKind::kKwTypedef)) {
      std::vector<ModuleItem> tmp_items;
      if (auto tst = ParseTypedefDecl(tmp_items); !tst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(tst).error());
        }
        RecordError(tst.error());
        Synchronize(SyncScope::kClass);
        continue;
      }
      for (ModuleItem& mi : tmp_items) {
        if (auto* td = std::get_if<TypedefDecl>(&mi.node); td != nullptr) {
          cls.typedefs.push_back(std::move(*td));
        }
      }
    } else if (Check(TokenKind::kKwParameter) || Check(TokenKind::kKwLocalparam)) {
      std::vector<ModuleItem> tmp_items;
      if (auto pst = ParseParamStmt(tmp_items); !pst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(pst).error());
        }
        RecordError(pst.error());
        Synchronize(SyncScope::kClass);
        continue;
      }
      for (ModuleItem& mi : tmp_items) {
        if (auto* pd = std::get_if<ParamDecl>(&mi.node); pd != nullptr) {
          cls.local_params.push_back(std::move(*pd));
        }
      }
    } else if (Check(TokenKind::kKwConstraint)) {
      auto cdecl = ParseConstraintDecl(is_static, is_extern);
      if (!cdecl.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(cdecl).error());
        }
        RecordError(cdecl.error());
        Synchronize(SyncScope::kClass);
        continue;
      }
      cls.constraints.push_back(std::move(*cdecl));
    } else if (Check(TokenKind::kKwCovergroup)) {
      auto cg = ParseCovergroupDecl();
      if (!cg.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(cg).error());
        }
        RecordError(cg.error());
        Synchronize(SyncScope::kClass);
        continue;
      }
      cls.covergroups.push_back(std::move(*cg));
    } else if (Check(TokenKind::kKwFunction) || Check(TokenKind::kKwTask)) {
      auto method = ParseSubprogramDecl(is_virtual, is_static, is_extern);
      if (!method.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(method).error());
        }
        RecordError(method.error());
        Synchronize(SyncScope::kClass);
        continue;
      }
      method->is_pure = is_pure;
      method->is_local = is_local;
      method->is_protected = is_protected;
      cls.methods.push_back(std::move(*method));
    } else {
      std::vector<VarDecl> decls;
      if (auto dst = ParseLocalVarDeclList(decls); !dst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(dst).error());
        }
        RecordError(dst.error());
        Synchronize(SyncScope::kClass);
        continue;
      }
      for (VarDecl& d : decls) {
        d.rand_qual = rand_qual;
        d.is_static = d.is_static || is_static;
        d.is_local = is_local;
        d.is_protected = is_protected;
        d.is_const = d.is_const || is_const;
        cls.fields.push_back(std::move(d));
      }
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndclass, "'endclass'"));
  ConsumeOptionalEndLabel();
  return cls;
}

[[nodiscard]] bool Parser::IsNamedTypeBeforeIdent() const noexcept {
  if (!Peek(0).Is(TokenKind::kIdent)) {
    return false;
  }
  size_t i = 1;
  while (pos_ + i < tokens_.size()) {
    if (Peek(i).Is(TokenKind::kDoubleColon) && Peek(i + 1).Is(TokenKind::kIdent)) {
      i += 2;
      continue;
    }
    if (Peek(i).Is(TokenKind::kHash) && Peek(i + 1).Is(TokenKind::kLParen)) {
      i += 2;
      int depth = 1;
      while (pos_ + i < tokens_.size() && depth > 0) {
        if (Peek(i).Is(TokenKind::kLParen))
          ++depth;
        else if (Peek(i).Is(TokenKind::kRParen))
          --depth;
        ++i;
      }
      continue;
    }
    break;
  }
  if (Peek(i).Is(TokenKind::kDot) && Peek(i + 1).Is(TokenKind::kIdent)) {
    i += 2;
  }
  // Skip optional signing and packed dimensions after a named type (e.g., `data_t [N-1:0] x`).
  if (Peek(i).Is(TokenKind::kKwSigned) || Peek(i).Is(TokenKind::kKwUnsigned)) {
    ++i;
  }
  while (pos_ + i < tokens_.size() && Peek(i).Is(TokenKind::kLBracket)) {
    ++i;
    int depth = 1;
    while (pos_ + i < tokens_.size() && depth > 0) {
      if (Peek(i).Is(TokenKind::kLBracket)) {
        ++depth;
      } else if (Peek(i).Is(TokenKind::kRBracket)) {
        --depth;
      }
      ++i;
    }
  }
  return Peek(i).Is(TokenKind::kIdent);
}

[[nodiscard]] bool Parser::IsDataTypeAheadForParam() const noexcept {
  if (IsBuiltinTypeStart(Peek(0).kind)) {
    return true;
  }
  return IsNamedTypeBeforeIdent();
}

[[nodiscard]] bool Parser::LooksLikeLocalVarDecl() const noexcept {
  const TokenKind k = Peek(0).kind;
  if (k == TokenKind::kIdent &&
      (Peek(0).text == "randcase" || Peek(0).text == "randsequence" || Peek(0).text == "expect")) {
    return false;
  }
  if (k == TokenKind::kKwStatic || k == TokenKind::kKwAutomatic || k == TokenKind::kKwConst ||
      IsBuiltinTypeStart(k)) {
    // Distinguish `int'(x)` cast expression from `int x;` declaration.
    return !Peek(1).Is(TokenKind::kTick);
  }
  return IsNamedTypeBeforeIdent();
}

[[nodiscard]] bool Parser::LooksLikeModuleInst() const noexcept {
  if (!Peek(0).Is(TokenKind::kIdent)) {
    return false;
  }
  size_t i = 1;
  // Skip optional `#(...)`
  if (Peek(i).Is(TokenKind::kHash) && Peek(i + 1).Is(TokenKind::kLParen)) {
    i += 2;
    int depth = 1;
    while (pos_ + i < tokens_.size() && depth > 0) {
      if (Peek(i).Is(TokenKind::kLParen))
        ++depth;
      else if (Peek(i).Is(TokenKind::kRParen))
        --depth;
      ++i;
    }
  }
  // Must have instance name.
  if (!Peek(i).Is(TokenKind::kIdent)) {
    return false;
  }
  ++i;
  // Skip optional instance array `[msb:lsb]`
  if (Peek(i).Is(TokenKind::kLBracket)) {
    ++i;
    int depth = 1;
    while (pos_ + i < tokens_.size() && depth > 0) {
      if (Peek(i).Is(TokenKind::kLBracket))
        ++depth;
      else if (Peek(i).Is(TokenKind::kRBracket))
        --depth;
      ++i;
    }
  }
  return Peek(i).Is(TokenKind::kLParen);
}

Status Parser::ParseClassParamArgs(std::vector<ClassParamArg>& out) {
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    ClassParamArg arg;
    if (Match(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(arg.param_name, ExpectIdent("parameter name"));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      if (!Check(TokenKind::kRParen)) {
        if (IsBuiltinTypeStart(Peek().kind) || Check(TokenKind::kKwVirtual) ||
            (Peek().Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kHash))) {
          arg.is_type = true;
          SVPP_ASSIGN_OR_RETURN(DataType tv, ParseDataType());
          arg.type_val = std::make_unique<DataType>(std::move(tv));
        } else {
          SVPP_ASSIGN_OR_RETURN(arg.expr_val, ParseExpr());
        }
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    } else {
      if (IsBuiltinTypeStart(Peek().kind) || Check(TokenKind::kKwVirtual) ||
          (Peek().Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kHash))) {
        arg.is_type = true;
        SVPP_ASSIGN_OR_RETURN(DataType tv, ParseDataType());
        arg.type_val = std::make_unique<DataType>(std::move(tv));
      } else {
        SVPP_ASSIGN_OR_RETURN(arg.expr_val, ParseExpr());
      }
    }
    out.push_back(std::move(arg));
    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  return OkStatus();
}

Status Parser::SkipBalancedParens() {
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  int depth = 1;
  while (!AtEof() && depth > 0) {
    if (Check(TokenKind::kLParen))
      ++depth;
    else if (Check(TokenKind::kRParen))
      --depth;
    Advance();
  }
  return OkStatus();
}

ExprPtr Parser::CloneExprSimple(const Expr* e) {
  if (e == nullptr) {
    return nullptr;
  }
  return std::visit(
      [&](const auto& node) -> ExprPtr {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr> || std::is_same_v<T, RealLiteralExpr> ||
                      std::is_same_v<T, TimeLiteralExpr> || std::is_same_v<T, StringLiteralExpr> ||
                      std::is_same_v<T, DollarExpr> || std::is_same_v<T, NullExpr> ||
                      std::is_same_v<T, ThisExpr> || std::is_same_v<T, SuperExpr>) {
          return std::make_unique<Expr>(Expr{.node = node, .loc = e->loc});
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          IdentExpr cid;
          cid.package_scope = node.package_scope;
          cid.name = node.name;
          for (const ScopeSegment& seg : node.scope_chain) {
            ScopeSegment cseg;
            cseg.name = seg.name;
            for (const ClassParamArg& a : seg.param_args) {
              ClassParamArg ca;
              ca.param_name = a.param_name;
              ca.is_type = a.is_type;
              if (a.type_val != nullptr) {
                ca.type_val = std::make_unique<DataType>(CloneDataType(*a.type_val));
              }
              ca.expr_val = CloneExprSimple(a.expr_val.get());
              cseg.param_args.push_back(std::move(ca));
            }
            cid.scope_chain.push_back(std::move(cseg));
          }
          return std::make_unique<Expr>(Expr{.node = std::move(cid), .loc = e->loc});
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          return std::make_unique<Expr>(Expr{
              .node = UnaryExpr{.op = node.op, .operand = CloneExprSimple(node.operand.get())},
              .loc = e->loc,
          });
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          return std::make_unique<Expr>(Expr{
              .node = BinaryExpr{.op = node.op,
                                 .lhs = CloneExprSimple(node.lhs.get()),
                                 .rhs = CloneExprSimple(node.rhs.get())},
              .loc = e->loc,
          });
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          return std::make_unique<Expr>(Expr{
              .node = TernaryExpr{.cond = CloneExprSimple(node.cond.get()),
                                  .then_expr = CloneExprSimple(node.then_expr.get()),
                                  .else_expr = CloneExprSimple(node.else_expr.get())},
              .loc = e->loc,
          });
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          CallExpr c;
          c.callee = CloneExprSimple(node.callee.get());
          for (const ExprPtr& a : node.args) {
            c.args.push_back(CloneExprSimple(a.get()));
          }
          return std::make_unique<Expr>(Expr{.node = std::move(c), .loc = e->loc});
        } else {
          return std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "0"}, .loc = e->loc});
        }
      },
      e->node);
}

RangeDim Parser::CloneRangeDim(const RangeDim& d) {
  return RangeDim{
      .kind = d.kind,
      .msb = CloneExprSimple(d.msb.get()),
      .lsb = CloneExprSimple(d.lsb.get()),
      .assoc_key_type = d.assoc_key_type,
  };
}

DataType Parser::CloneDataType(const DataType& dt) {
  DataType out;
  out.kind = dt.kind;
  out.net_kind = dt.net_kind;
  out.is_signed = dt.is_signed;
  out.explicit_unsigned = dt.explicit_unsigned;
  out.type_name = dt.type_name;
  out.modport_name = dt.modport_name;
  out.package_name = dt.package_name;
  out.loc = dt.loc;
  for (const ClassParamArg& a : dt.class_param_args) {
    ClassParamArg ca;
    ca.param_name = a.param_name;
    ca.is_type = a.is_type;
    if (a.type_val != nullptr) {
      ca.type_val = std::make_unique<DataType>(CloneDataType(*a.type_val));
    }
    ca.expr_val = CloneExprSimple(a.expr_val.get());
    out.class_param_args.push_back(std::move(ca));
  }
  for (const RangeDim& d : dt.packed_dims) {
    out.packed_dims.push_back(CloneRangeDim(d));
  }
  for (const StructFieldDecl& f : dt.struct_fields) {
    out.struct_fields.push_back(StructFieldDecl{
        .type = std::make_unique<DataType>(CloneDataType(*f.type)),
        .name = f.name,
        .loc = f.loc,
    });
  }
  for (const EnumMemberDecl& em : dt.enum_members) {
    out.enum_members.push_back(EnumMemberDecl{
        .name = em.name,
        .value = CloneExprSimple(em.value.get()),
        .loc = em.loc,
    });
  }
  if (dt.enum_base != nullptr) {
    out.enum_base = std::make_unique<DataType>(CloneDataType(*dt.enum_base));
  }
  return out;
}

}  // namespace svpp::lang::detail
