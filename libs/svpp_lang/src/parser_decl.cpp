#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

Status Parser::ParseParamStmt(std::vector<ModuleItem>& items) {
  const Token kw = Advance();
  const bool is_local = kw.Is(TokenKind::kKwLocalparam);

  if (Match(TokenKind::kKwType)) {
    do {
      const SourceLoc loc = Peek().loc;
      SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("type parameter name"));
      ParamDecl p;
      p.is_localparam = is_local;
      p.is_type_param = true;
      p.name = std::move(name);
      p.loc = loc;
      if (Match(TokenKind::kAssign)) {
        SVPP_ASSIGN_OR_RETURN(p.type, ParseDataType());
      }
      items.push_back(ModuleItem{.node = std::move(p), .loc = loc});
    } while (Match(TokenKind::kComma));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  DataType base_type;
  if (IsDataTypeAheadForParam()) {
    SVPP_ASSIGN_OR_RETURN(base_type, ParseDataType());
  } else if (Check(TokenKind::kLBracket)) {
    SVPP_RETURN_IF_ERROR(ParsePackedDims(base_type.packed_dims));
  }

  do {
    const SourceLoc loc = Peek().loc;
    SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("parameter name"));
    ParamDecl p;
    p.is_localparam = is_local;
    p.type = CloneDataType(base_type);
    p.name = std::move(name);
    p.loc = loc;
    SVPP_RETURN_IF_ERROR(ParseUnpackedDims(p.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SVPP_ASSIGN_OR_RETURN(p.default_value, ParseExpr());
    }
    items.push_back(ModuleItem{.node = std::move(p), .loc = loc});
  } while (Match(TokenKind::kComma));

  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseTypedefDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'typedef'
  // Forward typedef: `typedef class Foo;`, `typedef interface class Foo;`, `typedef struct Foo;`
  if (Check(TokenKind::kKwInterface) && Peek(1).Is(TokenKind::kKwClass) &&
      Peek(2).Is(TokenKind::kIdent) && Peek(3).Is(TokenKind::kSemicolon)) {
    Advance();
    Advance();
    Advance();
    Advance();
    return OkStatus();
  }
  if ((Check(TokenKind::kKwClass) || Check(TokenKind::kKwStruct) || Check(TokenKind::kKwUnion) ||
       Check(TokenKind::kKwEnum) || Check(TokenKind::kKwInterface)) &&
      Peek(1).Is(TokenKind::kIdent) && Peek(2).Is(TokenKind::kSemicolon)) {
    Advance();
    Advance();
    Advance();
    return OkStatus();
  }
  SVPP_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
  SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("typedef name"));
  TypedefDecl td;
  td.type = std::move(dt);
  td.name = std::move(name);
  td.loc = kw.loc;
  SVPP_RETURN_IF_ERROR(ParseUnpackedDims(td.unpacked_dims));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  items.push_back(ModuleItem{.node = std::move(td), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseImportDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'import'
  do {
    SVPP_ASSIGN_OR_RETURN(std::string pkg, ExpectIdent("package name"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kDoubleColon, "'::'"));
    std::string sym;
    if (Match(TokenKind::kStar)) {
      sym = "*";
    } else {
      SVPP_ASSIGN_OR_RETURN(sym, ExpectIdent("imported symbol name"));
    }
    items.push_back(ModuleItem{
        .node =
            ImportDecl{
                .package_name = std::move(pkg), .symbol_name = std::move(sym), .loc = kw.loc},
        .loc = kw.loc,
    });
  } while (Match(TokenKind::kComma));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseDpiDecl(std::vector<ModuleItem>& items, bool is_export) {
  const Token kw = Advance();  // 'import' | 'export'
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kStringLiteral, "\"DPI-C\""));

  DpiImportDecl dpi;
  dpi.is_export = is_export;
  dpi.loc = kw.loc;

  if (Match(TokenKind::kKwPure)) {
    dpi.is_pure = true;
  } else if (Match(TokenKind::kKwContext)) {
    dpi.is_context = true;
  }

  // Optional C identifier alias: `c_name = function ...`
  if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kAssign)) {
    dpi.c_name = Advance().text;
    Advance();  // '='
  }

  if (Match(TokenKind::kKwTask)) {
    dpi.is_task = true;
  } else {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwFunction, "'function' or 'task'"));
  }

  if (is_export) {
    SVPP_ASSIGN_OR_RETURN(dpi.sv_name, ExpectIdent("DPI exported name"));
    if (dpi.c_name.empty()) {
      dpi.c_name = dpi.sv_name;
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    items.push_back(ModuleItem{.node = std::move(dpi), .loc = kw.loc});
    return OkStatus();
  }

  if (!dpi.is_task) {
    if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
      SVPP_ASSIGN_OR_RETURN(dpi.return_type, ParseDataType());
    } else if (Check(TokenKind::kLBracket)) {
      SVPP_RETURN_IF_ERROR(ParsePackedDims(dpi.return_type.packed_dims));
    }
  }
  SVPP_ASSIGN_OR_RETURN(dpi.sv_name, ExpectIdent("DPI function/task name"));
  if (dpi.c_name.empty()) {
    dpi.c_name = dpi.sv_name;
  }
  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(ParseSubprogramArgs(dpi.args));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  items.push_back(ModuleItem{.node = std::move(dpi), .loc = kw.loc});
  return OkStatus();
}

// Note: `ParseModportDecl`, `ParseClockingDecl`, and `ParseBindDecl` live in
// `parser_clocking_bind.cpp`.

Status Parser::ParseContinuousAssign(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'assign'
  ExprPtr delay;
  if (Match(TokenKind::kHash)) {
    SVPP_ASSIGN_OR_RETURN(delay, ParseDelayExpr());
  }
  do {
    SVPP_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExpr());
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
    SVPP_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    items.push_back(ModuleItem{
        .node = ContinuousAssignDecl{.lhs = std::move(lhs),
                                     .rhs = std::move(rhs),
                                     .delay = std::move(delay),
                                     .loc = kw.loc},
        .loc = kw.loc,
    });
  } while (Match(TokenKind::kComma));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseProcessDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();
  ProcessKind kind = ProcessKind::kInitial;
  switch (kw.kind) {
    case TokenKind::kKwInitial:
      kind = ProcessKind::kInitial;
      break;
    case TokenKind::kKwFinal:
      kind = ProcessKind::kFinal;
      break;
    case TokenKind::kKwAlways:
      kind = ProcessKind::kAlways;
      break;
    case TokenKind::kKwAlwaysComb:
      kind = ProcessKind::kAlwaysComb;
      break;
    case TokenKind::kKwAlwaysFf:
      kind = ProcessKind::kAlwaysFf;
      break;
    case TokenKind::kKwAlwaysLatch:
      kind = ProcessKind::kAlwaysLatch;
      break;
    default:
      break;
  }
  SVPP_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
  items.push_back(ModuleItem{
      .node = ProcessDecl{.kind = kind, .body = std::move(body), .loc = kw.loc},
      .loc = kw.loc,
  });
  return OkStatus();
}

Status Parser::ParseGateInstDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();
  const GateKind gk = TokenToGateKind(kw.kind);
  // Optional delay `#(...)`
  if (Match(TokenKind::kHash)) {
    SVPP_ASSIGN_OR_RETURN(ExprPtr ignored_delay, ParseDelayExpr());
    (void)ignored_delay;
  }
  do {
    GateInstDecl g;
    g.kind = gk;
    g.loc = kw.loc;
    if (Check(TokenKind::kIdent)) {
      g.inst_name = Advance().text;
    }
    if (Check(TokenKind::kLBracket)) {
      SVPP_ASSIGN_OR_RETURN(RangeDim r, ParseSingleDim());
      g.array_range = std::move(r);
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (!Check(TokenKind::kRParen)) {
      do {
        SVPP_ASSIGN_OR_RETURN(ExprPtr term, ParseExpr());
        g.terminals.push_back(std::move(term));
      } while (Match(TokenKind::kComma));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    items.push_back(ModuleItem{.node = std::move(g), .loc = kw.loc});
  } while (Match(TokenKind::kComma));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseGenvarDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();
  GenvarDecl gv;
  gv.loc = kw.loc;
  do {
    SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("genvar name"));
    gv.names.push_back(std::move(name));
  } while (Match(TokenKind::kComma));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  items.push_back(ModuleItem{.node = std::move(gv), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseGenerateBlockItems(std::vector<ModuleItem>& out, std::string& label) {
  if (Match(TokenKind::kKwBegin)) {
    if (Match(TokenKind::kColon)) {
      SVPP_ASSIGN_OR_RETURN(label, ExpectIdent("generate block label"));
    }
    while (!AtEof() && !Check(TokenKind::kKwEnd)) {
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      SVPP_RETURN_IF_ERROR(ParseModuleItem(out));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEnd, "'end'"));
    ConsumeOptionalEndLabel();
    return OkStatus();
  }
  return ParseModuleItem(out);
}

Status Parser::ParseGenerateIf(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'if'
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  SVPP_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));

  GenerateIfDecl gif;
  gif.cond = std::move(cond);
  gif.loc = kw.loc;
  SVPP_RETURN_IF_ERROR(ParseGenerateBlockItems(gif.then_items, gif.then_label));
  if (Match(TokenKind::kKwElse)) {
    SVPP_RETURN_IF_ERROR(ParseGenerateBlockItems(gif.else_items, gif.else_label));
  }
  items.push_back(ModuleItem{.node = std::move(gif), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseGenerateFor(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'for'
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  (void)Match(TokenKind::kKwGenvar);

  GenerateForDecl gfor;
  gfor.loc = kw.loc;
  SVPP_ASSIGN_OR_RETURN(gfor.var_name, ExpectIdent("generate loop variable"));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
  SVPP_ASSIGN_OR_RETURN(gfor.init_expr, ParseExpr());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  SVPP_ASSIGN_OR_RETURN(gfor.cond_expr, ParseExpr());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // Step expression: `i = i + 1` or `i++` or `i += 1`.
  SVPP_ASSIGN_OR_RETURN(ExprPtr step_lhs, ParseExpr());
  if (Match(TokenKind::kAssign)) {
    SVPP_ASSIGN_OR_RETURN(gfor.step_expr, ParseExpr());
  } else if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
    Advance();
    SVPP_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    gfor.step_expr = std::make_unique<Expr>(Expr{
        .node = BinaryExpr{.op = *cop, .lhs = std::move(step_lhs), .rhs = std::move(rhs)},
        .loc = kw.loc,
    });
  } else {
    gfor.step_expr = std::move(step_lhs);
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  SVPP_RETURN_IF_ERROR(ParseGenerateBlockItems(gfor.body_items, gfor.block_label));
  items.push_back(ModuleItem{.node = std::move(gfor), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseModuleInstDecl(std::vector<ModuleItem>& items) {
  const SourceLoc loc = Peek().loc;
  SVPP_ASSIGN_OR_RETURN(std::string mod_type, ExpectIdent("module type"));

  std::vector<NamedConn> param_overrides;
  if (Match(TokenKind::kHash)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (!Check(TokenKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(ParseConnList(param_overrides));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }

  do {
    ModuleInstDecl inst;
    inst.module_type = mod_type;
    inst.loc = loc;
    // Copy parameter overrides for each comma-separated instance.
    // (For the common single-instance case we move directly.)
    SVPP_ASSIGN_OR_RETURN(inst.inst_name, ExpectIdent("instance name"));
    if (Check(TokenKind::kLBracket)) {
      SVPP_ASSIGN_OR_RETURN(RangeDim r, ParseSingleDim());
      inst.array_range = std::move(r);
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (!Check(TokenKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(ParseConnList(inst.port_conns));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    inst.param_overrides.reserve(param_overrides.size());
    for (const NamedConn& ov : param_overrides) {
      inst.param_overrides.push_back(NamedConn{
          .is_wildcard = ov.is_wildcard,
          .port_name = ov.port_name,
          .expr = CloneExprSimple(ov.expr.get()),
      });
    }
    items.push_back(ModuleItem{.node = std::move(inst), .loc = loc});
  } while (Match(TokenKind::kComma));

  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseConnList(std::vector<NamedConn>& out) {
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    if (Match(TokenKind::kDotStar)) {
      out.push_back(NamedConn{.is_wildcard = true, .port_name = {}, .expr = nullptr});
    } else if (Match(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("named port/parameter"));
      ExprPtr expr;
      bool is_unconnected = false;
      if (Match(TokenKind::kLParen)) {
        if (Check(TokenKind::kRParen)) {
          is_unconnected = true;
        } else {
          SVPP_ASSIGN_OR_RETURN(expr, ParseExpr());
        }
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      }
      out.push_back(NamedConn{.is_wildcard = false,
                              .is_unconnected = is_unconnected,
                              .port_name = std::move(pname),
                              .expr = std::move(expr)});
    } else {
      SVPP_ASSIGN_OR_RETURN(ExprPtr expr, ParseExpr());
      out.push_back(NamedConn{.is_wildcard = false, .port_name = {}, .expr = std::move(expr)});
    }
    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  return OkStatus();
}

Status Parser::ParseVarDeclListInto(std::vector<ModuleItem>& items) {
  std::vector<VarDecl> decls;
  SVPP_RETURN_IF_ERROR(ParseLocalVarDeclList(decls));
  for (VarDecl& d : decls) {
    const SourceLoc loc = d.loc;
    items.push_back(ModuleItem{.node = std::move(d), .loc = loc});
  }
  return OkStatus();
}

Status Parser::ParseLocalVarDeclList(std::vector<VarDecl>& out) {
  bool is_static = false;
  bool is_automatic = false;
  bool is_const = false;
  while (true) {
    if (Match(TokenKind::kKwStatic)) {
      is_static = true;
    } else if (Match(TokenKind::kKwAutomatic)) {
      is_automatic = true;
    } else if (Match(TokenKind::kKwConst)) {
      is_const = true;
    } else {
      break;
    }
  }

  SVPP_ASSIGN_OR_RETURN(DataType base_type, ParseDataType());

  do {
    const SourceLoc loc = Peek().loc;
    SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("variable/net name"));
    VarDecl v;
    v.type = CloneDataType(base_type);
    v.name = std::move(name);
    v.is_static = is_static;
    v.is_automatic = is_automatic;
    v.is_const = is_const;
    v.loc = loc;
    SVPP_RETURN_IF_ERROR(ParseUnpackedDims(v.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SVPP_ASSIGN_OR_RETURN(v.init, ParseExpr());
    }
    out.push_back(std::move(v));
  } while (Match(TokenKind::kComma));

  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Result<DataType> Parser::ParseDataType() {
  DataType dt;
  dt.loc = Peek().loc;

  // Optional `var` keyword (`var logic [7:0] x;`, `var type(a+b) c;`).
  (void)Match(TokenKind::kKwVar);

  // IEEE 1800-2023 §6.23 `type(expr_or_type)` data type operator.
  if (Check(TokenKind::kKwType) && Peek(1).Is(TokenKind::kLParen)) {
    return ParseTypeOpDataType();
  }

  // Optional net kind (`wire`, `tri`, `tri0`, `tri1`, ...).
  if (IsNetKindToken(Peek().kind)) {
    dt.net_kind = TokenToNetKind(Advance().kind);
    // Optional `scalared` / `vectored` qualifier (IEEE 1800 §6.9.2).
    if (CheckIdentKw("scalared") || CheckIdentKw("vectored")) {
      Advance();
    }
    // Net may optionally be followed by `logic`/`reg`/`bit`/named type/signing/dims.
    if (Check(TokenKind::kKwLogic) || Check(TokenKind::kKwReg)) {
      Advance();
      dt.kind = BaseTypeKind::kLogic;
    } else if (Check(TokenKind::kKwBit)) {
      Advance();
      dt.kind = BaseTypeKind::kBit;
    } else if (IsNamedTypeBeforeIdent()) {
      dt.kind = BaseTypeKind::kNamed;
      dt.type_name = Advance().text;
    }
    ParseOptionalSigning(dt);
    if (CheckIdentKw("scalared") || CheckIdentKw("vectored")) {
      Advance();
    }
    SVPP_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
    // Optional net declaration delay: `wire #10 w;` or `wire #(1,2) [7:0] w;` (IEEE 1800 §10.3.3).
    if (Match(TokenKind::kHash)) {
      SVPP_ASSIGN_OR_RETURN(ExprPtr ignored_delay, ParseDelayExpr());
      (void)ignored_delay;
    }
    return dt;
  }

  // `virtual [interface] if_name [#(params)] [.modport]`
  if (Match(TokenKind::kKwVirtual)) {
    (void)Match(TokenKind::kKwInterface);
    dt.kind = BaseTypeKind::kVirtualInterface;
    SVPP_ASSIGN_OR_RETURN(dt.type_name, ExpectIdent("virtual interface type"));
    if (Match(TokenKind::kHash)) {
      SVPP_RETURN_IF_ERROR(ParseClassParamArgs(dt.class_param_args));
    }
    if (Match(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(dt.modport_name, ExpectIdent("modport name"));
    }
    return dt;
  }

  // `union [tagged] [packed] [signed|unsigned] { ... }` (IEEE 1800-2023 §7.3)
  if (Match(TokenKind::kKwUnion)) {
    return ParseUnionType();
  }

  // `struct [packed] [signed|unsigned] { ... }`
  if (Match(TokenKind::kKwStruct)) {
    (void)Match(TokenKind::kKwPacked);
    dt.kind = BaseTypeKind::kStructPacked;
    ParseOptionalSigning(dt);
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{'"));
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      SVPP_ASSIGN_OR_RETURN(DataType ftype, ParseDataType());
      do {
        const SourceLoc floc = Peek().loc;
        SVPP_ASSIGN_OR_RETURN(std::string fname, ExpectIdent("struct field name"));
        std::vector<RangeDim> field_unpacked;
        SVPP_RETURN_IF_ERROR(ParseUnpackedDims(field_unpacked));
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

  // `enum [base_type] { A = 0, B, C }`
  if (Match(TokenKind::kKwEnum)) {
    dt.kind = BaseTypeKind::kEnum;
    if (!Check(TokenKind::kLBrace)) {
      SVPP_ASSIGN_OR_RETURN(DataType eb, ParseDataType());
      dt.enum_base = std::make_unique<DataType>(std::move(eb));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{'"));
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      const SourceLoc eloc = Peek().loc;
      SVPP_ASSIGN_OR_RETURN(std::string ename, ExpectIdent("enum member name"));
      // IEEE 1800-2023 §6.19.2 enum name sequence / range: `step[10]`, `stop[11:13]`.
      std::optional<std::pair<int64_t, int64_t>> seq_range;
      if (Match(TokenKind::kLBracket)) {
        const Token t0 = Expect(TokenKind::kIntLiteral, "enum sequence bound").value_or(Token{});
        if (!t0.Is(TokenKind::kIntLiteral)) {
          return std::unexpected(
              Error::Make(ErrorCode::kCompile, "expected integer in enum range", eloc));
        }
        const int64_t first_n = std::strtoll(t0.text.c_str(), nullptr, 10);
        if (Match(TokenKind::kColon)) {
          SVPP_ASSIGN_OR_RETURN(Token t1, Expect(TokenKind::kIntLiteral, "enum upper bound"));
          const int64_t second_n = std::strtoll(t1.text.c_str(), nullptr, 10);
          seq_range = std::make_pair(first_n, second_n);
        } else {
          seq_range = std::make_pair(int64_t{0}, first_n - 1);
        }
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      }
      ExprPtr val;
      if (Match(TokenKind::kAssign)) {
        SVPP_ASSIGN_OR_RETURN(val, ParseExpr());
      }
      if (seq_range.has_value()) {
        const int64_t lo = seq_range->first;
        const int64_t hi = seq_range->second;
        const int64_t step = (lo <= hi) ? 1 : -1;
        bool first_elem = true;
        for (int64_t k = lo;; k += step) {
          dt.enum_members.push_back(EnumMemberDecl{
              .name = ename + std::to_string(k),
              .value = first_elem ? std::move(val) : nullptr,
              .loc = eloc,
          });
          first_elem = false;
          if (k == hi) {
            break;
          }
        }
      } else {
        dt.enum_members.push_back(
            EnumMemberDecl{.name = std::move(ename), .value = std::move(val), .loc = eloc});
      }
      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    return dt;
  }

  // Built-in scalar/integer/string/event types.
  switch (Peek().kind) {
    case TokenKind::kKwLogic:
    case TokenKind::kKwReg:
      Advance();
      dt.kind = BaseTypeKind::kLogic;
      break;
    case TokenKind::kKwBit:
      Advance();
      dt.kind = BaseTypeKind::kBit;
      break;
    case TokenKind::kKwInt:
      Advance();
      dt.kind = BaseTypeKind::kInt;
      dt.is_signed = true;
      break;
    case TokenKind::kKwInteger:
      Advance();
      dt.kind = BaseTypeKind::kInteger;
      dt.is_signed = true;
      break;
    case TokenKind::kKwShortint:
      Advance();
      dt.kind = BaseTypeKind::kShortint;
      dt.is_signed = true;
      break;
    case TokenKind::kKwLongint:
      Advance();
      dt.kind = BaseTypeKind::kLongint;
      dt.is_signed = true;
      break;
    case TokenKind::kKwByte:
      Advance();
      dt.kind = BaseTypeKind::kByte;
      dt.is_signed = true;
      break;
    case TokenKind::kKwTime:
      Advance();
      dt.kind = BaseTypeKind::kTime;
      break;
    case TokenKind::kKwReal:
    case TokenKind::kKwShortreal:
    case TokenKind::kKwRealtime:
      Advance();
      dt.kind = BaseTypeKind::kReal;
      break;
    case TokenKind::kKwString:
      Advance();
      dt.kind = BaseTypeKind::kString;
      break;
    case TokenKind::kKwEvent:
      Advance();
      dt.kind = BaseTypeKind::kEvent;
      break;
    case TokenKind::kKwChandle:
      Advance();
      dt.kind = BaseTypeKind::kChandle;
      break;
    case TokenKind::kKwVoid:
      Advance();
      dt.kind = BaseTypeKind::kVoid;
      break;
    case TokenKind::kKwSigned:
    case TokenKind::kKwUnsigned:
      dt.kind = BaseTypeKind::kLogic;
      break;
    case TokenKind::kIdent: {
      dt.kind = BaseTypeKind::kNamed;
      std::string first = Advance().text;
      if (Match(TokenKind::kDoubleColon)) {
        dt.package_name = std::move(first);
        SVPP_ASSIGN_OR_RETURN(dt.type_name, ExpectIdent("scoped type name"));
      } else {
        dt.type_name = std::move(first);
      }
      // Optional parameterized class/mailbox type args `#(T, N)`.
      if (Match(TokenKind::kHash)) {
        SVPP_RETURN_IF_ERROR(ParseClassParamArgs(dt.class_param_args));
      }
      // Optional interface modport `bus_if.master`.
      if (Match(TokenKind::kDot)) {
        SVPP_ASSIGN_OR_RETURN(dt.modport_name, ExpectIdent("modport name"));
      }
      break;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kCompile,
                                         fmt::format("expected data type, got '{}'", Peek().text),
                                         Peek().loc));
  }

  ParseOptionalSigning(dt);
  SVPP_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
  return dt;
}

void Parser::ParseOptionalSigning(DataType& dt) noexcept {
  if (Match(TokenKind::kKwSigned)) {
    dt.is_signed = true;
  } else if (Match(TokenKind::kKwUnsigned)) {
    dt.is_signed = false;
    dt.explicit_unsigned = true;
  }
}

Status Parser::ParsePackedDims(std::vector<RangeDim>& dims) {
  while (Check(TokenKind::kLBracket)) {
    SVPP_ASSIGN_OR_RETURN(RangeDim d, ParseSingleDim());
    dims.push_back(std::move(d));
  }
  return OkStatus();
}

Status Parser::ParseUnpackedDims(std::vector<RangeDim>& dims) {
  while (Check(TokenKind::kLBracket)) {
    SVPP_ASSIGN_OR_RETURN(RangeDim d, ParseSingleDim());
    dims.push_back(std::move(d));
  }
  return OkStatus();
}

Result<RangeDim> Parser::ParseSingleDim() {
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLBracket, "'['"));
  RangeDim d;
  if (Match(TokenKind::kRBracket)) {
    d.kind = RangeDim::Kind::kDynamic;
    return d;
  }
  if (Match(TokenKind::kDollar)) {
    d.kind = RangeDim::Kind::kQueue;
    if (Match(TokenKind::kColon)) {
      SVPP_ASSIGN_OR_RETURN(d.msb, ParseExpr());
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    return d;
  }
  if (Match(TokenKind::kStar)) {
    d.kind = RangeDim::Kind::kAssociative;
    d.assoc_key_type = "*";
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    return d;
  }
  // Associative array keyed by built-in type (`[int]`, `[string]`, `[logic [7:0]]`).
  if (IsBuiltinTypeStart(Peek().kind)) {
    SVPP_ASSIGN_OR_RETURN(DataType kt, ParseDataType());
    d.kind = RangeDim::Kind::kAssociative;
    d.assoc_key_type = (kt.kind == BaseTypeKind::kString) ? "string" : "int";
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    return d;
  }

  SVPP_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
  if (Match(TokenKind::kColon)) {
    d.kind = RangeDim::Kind::kRange;
    d.msb = std::move(first);
    SVPP_ASSIGN_OR_RETURN(d.lsb, ParseExpr());
  } else {
    d.kind = RangeDim::Kind::kSize;
    d.msb = std::move(first);
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
  return d;
}

}  // namespace svpp::lang::detail
