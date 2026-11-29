#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"

namespace svpp::lang {

namespace detail {

bool IsDirectionToken(TokenKind k) noexcept {
  return k == TokenKind::kKwInput || k == TokenKind::kKwOutput || k == TokenKind::kKwInout ||
         k == TokenKind::kKwRef;
}

PortDir TokenToPortDir(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwInput:
      return PortDir::kInput;
    case TokenKind::kKwOutput:
      return PortDir::kOutput;
    case TokenKind::kKwInout:
      return PortDir::kInout;
    case TokenKind::kKwRef:
      return PortDir::kRef;
    default:
      return PortDir::kNone;
  }
}

bool IsNetKindToken(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwWire:
    case TokenKind::kKwTri:
    case TokenKind::kKwTri0:
    case TokenKind::kKwTri1:
    case TokenKind::kKwWand:
    case TokenKind::kKwWor:
    case TokenKind::kKwSupply0:
    case TokenKind::kKwSupply1:
      return true;
    default:
      return false;
  }
}

NetKind TokenToNetKind(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwWire:
      return NetKind::kWire;
    case TokenKind::kKwTri:
      return NetKind::kTri;
    case TokenKind::kKwTri0:
      return NetKind::kTri0;
    case TokenKind::kKwTri1:
      return NetKind::kTri1;
    case TokenKind::kKwWand:
      return NetKind::kWand;
    case TokenKind::kKwWor:
      return NetKind::kWor;
    case TokenKind::kKwSupply0:
      return NetKind::kSupply0;
    case TokenKind::kKwSupply1:
      return NetKind::kSupply1;
    default:
      return NetKind::kNone;
  }
}

bool IsBuiltinTypeStart(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwLogic:
    case TokenKind::kKwReg:
    case TokenKind::kKwBit:
    case TokenKind::kKwInteger:
    case TokenKind::kKwInt:
    case TokenKind::kKwShortint:
    case TokenKind::kKwLongint:
    case TokenKind::kKwByte:
    case TokenKind::kKwTime:
    case TokenKind::kKwRealtime:
    case TokenKind::kKwReal:
    case TokenKind::kKwShortreal:
    case TokenKind::kKwString:
    case TokenKind::kKwEvent:
    case TokenKind::kKwChandle:
    case TokenKind::kKwVoid:
    case TokenKind::kKwStruct:
    case TokenKind::kKwUnion:
    case TokenKind::kKwEnum:
    case TokenKind::kKwVirtual:
    case TokenKind::kKwVar:
    case TokenKind::kKwSigned:
    case TokenKind::kKwUnsigned:
      return true;
    default:
      return IsNetKindToken(k);
  }
}

bool IsGateKindToken(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwAnd:
    case TokenKind::kKwNand:
    case TokenKind::kKwOr:
    case TokenKind::kKwNor:
    case TokenKind::kKwXor:
    case TokenKind::kKwXnor:
    case TokenKind::kKwBuf:
    case TokenKind::kKwNot:
    case TokenKind::kKwBufif0:
    case TokenKind::kKwBufif1:
    case TokenKind::kKwNotif0:
    case TokenKind::kKwNotif1:
      return true;
    default:
      return false;
  }
}

GateKind TokenToGateKind(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwAnd:
      return GateKind::kAnd;
    case TokenKind::kKwNand:
      return GateKind::kNand;
    case TokenKind::kKwOr:
      return GateKind::kOr;
    case TokenKind::kKwNor:
      return GateKind::kNor;
    case TokenKind::kKwXor:
      return GateKind::kXor;
    case TokenKind::kKwXnor:
      return GateKind::kXnor;
    case TokenKind::kKwBuf:
      return GateKind::kBuf;
    case TokenKind::kKwNot:
      return GateKind::kNot;
    case TokenKind::kKwBufif0:
      return GateKind::kBufif0;
    case TokenKind::kKwBufif1:
      return GateKind::kBufif1;
    case TokenKind::kKwNotif0:
      return GateKind::kNotif0;
    case TokenKind::kKwNotif1:
      return GateKind::kNotif1;
    default:
      return GateKind::kBufif1;
  }
}

std::optional<BinaryOp> TokenToCompoundOp(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kPlusEq:
      return BinaryOp::kAdd;
    case TokenKind::kMinusEq:
      return BinaryOp::kSub;
    case TokenKind::kStarEq:
      return BinaryOp::kMul;
    case TokenKind::kSlashEq:
      return BinaryOp::kDiv;
    case TokenKind::kPercentEq:
      return BinaryOp::kMod;
    case TokenKind::kAmpEq:
      return BinaryOp::kBitAnd;
    case TokenKind::kPipeEq:
      return BinaryOp::kBitOr;
    case TokenKind::kCaretEq:
      return BinaryOp::kBitXor;
    case TokenKind::kShlEq:
      return BinaryOp::kShl;
    case TokenKind::kShrEq:
      return BinaryOp::kShr;
    case TokenKind::kAShlEq:
      return BinaryOp::kAShl;
    case TokenKind::kAShrEq:
      return BinaryOp::kAShr;
    default:
      return std::nullopt;
  }
}

std::optional<InfixInfo> LookupInfix(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kPipePipe:
      return InfixInfo{.prec = 2, .op = BinaryOp::kLogOr};
    case TokenKind::kAmpAmp:
      return InfixInfo{.prec = 3, .op = BinaryOp::kLogAnd};
    case TokenKind::kPipe:
      return InfixInfo{.prec = 4, .op = BinaryOp::kBitOr};
    case TokenKind::kCaret:
      return InfixInfo{.prec = 5, .op = BinaryOp::kBitXor};
    case TokenKind::kTildeCaret:
      return InfixInfo{.prec = 5, .op = BinaryOp::kBitXnor};
    case TokenKind::kAmp:
      return InfixInfo{.prec = 6, .op = BinaryOp::kBitAnd};
    case TokenKind::kEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kEq};
    case TokenKind::kBangEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kNeq};
    case TokenKind::kEqEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kCaseEq};
    case TokenKind::kBangEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kCaseNeq};
    case TokenKind::kEqEqQ:
      return InfixInfo{.prec = 7, .op = BinaryOp::kWildEq};
    case TokenKind::kBangEqQ:
      return InfixInfo{.prec = 7, .op = BinaryOp::kWildNeq};
    case TokenKind::kLt:
      return InfixInfo{.prec = 8, .op = BinaryOp::kLt};
    case TokenKind::kLe:
      return InfixInfo{.prec = 8, .op = BinaryOp::kLe};
    case TokenKind::kGt:
      return InfixInfo{.prec = 8, .op = BinaryOp::kGt};
    case TokenKind::kGe:
      return InfixInfo{.prec = 8, .op = BinaryOp::kGe};
    case TokenKind::kShl:
      return InfixInfo{.prec = 9, .op = BinaryOp::kShl};
    case TokenKind::kShr:
      return InfixInfo{.prec = 9, .op = BinaryOp::kShr};
    case TokenKind::kAShl:
      return InfixInfo{.prec = 9, .op = BinaryOp::kAShl};
    case TokenKind::kAShr:
      return InfixInfo{.prec = 9, .op = BinaryOp::kAShr};
    case TokenKind::kPlus:
      return InfixInfo{.prec = 10, .op = BinaryOp::kAdd};
    case TokenKind::kMinus:
      return InfixInfo{.prec = 10, .op = BinaryOp::kSub};
    case TokenKind::kStar:
      return InfixInfo{.prec = 11, .op = BinaryOp::kMul};
    case TokenKind::kSlash:
      return InfixInfo{.prec = 11, .op = BinaryOp::kDiv};
    case TokenKind::kPercent:
      return InfixInfo{.prec = 11, .op = BinaryOp::kMod};
    case TokenKind::kPower:
      return InfixInfo{.prec = 12, .op = BinaryOp::kPow};
    default:
      return std::nullopt;
  }
}

void Parser::RecordError(const Error& err) {
  if (diags_ == nullptr) {
    return;
  }
  if (pos_ == last_error_pos_ && err.code != ErrorCode::kUnsupportedConstruct) {
    return;
  }
  last_error_pos_ = pos_;

  DiagnosticCode code = DiagnosticCode::kParseUnexpectedToken;
  if (err.code == ErrorCode::kUnsupportedConstruct) {
    code = DiagnosticCode::kParseUnsupportedConstruct;
  } else if (err.message.starts_with("expected identifier")) {
    code = DiagnosticCode::kParseExpectedIdent;
  } else if (err.message.starts_with("expected ")) {
    code = DiagnosticCode::kParseExpectedToken;
  }

  const Token& tok = Peek();
  uint32_t span_len = 1;
  uint32_t exp_id = tok.expansion_id;
  if (tok.loc == err.loc && !tok.text.empty()) {
    span_len = static_cast<uint32_t>(tok.text.size());
  } else if (pos_ > 0 && tokens_[pos_ - 1].loc == err.loc) {
    const Token& prev = tokens_[pos_ - 1];
    span_len = static_cast<uint32_t>(std::max<size_t>(1u, prev.text.size()));
    exp_id = prev.expansion_id;
  }

  Diagnostic d =
      Diagnostic::MakeError(code, err.message,
                            sources_ != nullptr ? sources_->MakeSpan(err.loc, span_len)
                                                : DiagnosticSpan::FromSourceLoc(err.loc, span_len));
  d.suggestions = err.suggestions;
  if (sources_ != nullptr) {
    sources_->EnrichDiagnostic(d, err.loc, exp_id);
  }
  diags_->Emit(std::move(d));
}

bool Parser::IsOuterClosingToken(SyncScope scope, TokenKind k) const noexcept {
  switch (scope) {
    case SyncScope::kTopLevel:
      return false;
    case SyncScope::kModule:
      return k == TokenKind::kKwEndmodule || k == TokenKind::kKwEndinterface ||
             k == TokenKind::kKwEndprogram;
    case SyncScope::kGenerate:
      return k == TokenKind::kKwEndgenerate || k == TokenKind::kKwEndmodule ||
             k == TokenKind::kKwEndinterface || k == TokenKind::kKwEndprogram;
    case SyncScope::kPackage:
      return k == TokenKind::kKwEndpackage;
    case SyncScope::kClass:
      return k == TokenKind::kKwEndclass;
    case SyncScope::kSubprogram:
      return k == TokenKind::kKwEndfunction || k == TokenKind::kKwEndtask ||
             k == TokenKind::kKwEndmodule || k == TokenKind::kKwEndclass ||
             k == TokenKind::kKwEndpackage;
    case SyncScope::kStmtBlock:
      return k == TokenKind::kKwEnd || k == TokenKind::kKwEndmodule ||
             k == TokenKind::kKwEndfunction || k == TokenKind::kKwEndtask ||
             k == TokenKind::kKwEndclass || k == TokenKind::kKwEndpackage;
    case SyncScope::kBraceBlock:
      return k == TokenKind::kKwEndclass || k == TokenKind::kKwEndmodule;
  }
  return false;
}

void Parser::Synchronize(SyncScope scope) noexcept {
  const size_t start_pos = pos_;
  while (!AtEof()) {
    const TokenKind k = Peek().kind;
    if (k == TokenKind::kSemicolon) {
      Advance();
      return;
    }
    if (k == TokenKind::kRBrace) {
      if (scope == SyncScope::kBraceBlock) {
        return;
      }
      Advance();
      return;
    }
    if (IsOuterClosingToken(scope, k)) {
      return;
    }
    if (pos_ > start_pos) {
      switch (k) {
        case TokenKind::kKwModule:
        case TokenKind::kKwInterface:
        case TokenKind::kKwProgram:
        case TokenKind::kKwPackage:
        case TokenKind::kKwClass:
        case TokenKind::kKwFunction:
        case TokenKind::kKwTask:
        case TokenKind::kKwInitial:
        case TokenKind::kKwFinal:
        case TokenKind::kKwAlways:
        case TokenKind::kKwAlwaysComb:
        case TokenKind::kKwAlwaysFf:
        case TokenKind::kKwAlwaysLatch:
        case TokenKind::kKwAssign:
        case TokenKind::kKwParameter:
        case TokenKind::kKwLocalparam:
        case TokenKind::kKwTypedef:
        case TokenKind::kKwCovergroup:
        case TokenKind::kKwConstraint:
          return;
        default:
          break;
      }
    }
    Advance();
  }
}

Result<CompilationUnit> Parser::ParseCompilationUnit(Timescale timescale) {
  CompilationUnit cu;
  cu.timescale = timescale;
  const size_t errs_before = (diags_ != nullptr) ? diags_->ErrorCount() : 0u;

  while (!AtEof()) {
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kTopLevel);
      continue;
    }
    if (Check(TokenKind::kKwModule) || CheckIdentKw("macromodule") ||
        (Check(TokenKind::kKwInterface) && !Peek(1).Is(TokenKind::kKwClass)) ||
        Check(TokenKind::kKwProgram)) {
      auto mod = ParseModuleDecl();
      if (!mod.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(mod).error());
        }
        RecordError(mod.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
      cu.modules.push_back(std::move(*mod));
    } else if (CheckIdentKw("checker")) {
      auto chk = ParseCheckerDecl();
      if (!chk.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(chk).error());
        }
        RecordError(chk.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
      cu.modules.push_back(std::move(*chk));
    } else if (Check(TokenKind::kKwPackage)) {
      auto pkg = ParsePackageDecl();
      if (!pkg.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(pkg).error());
        }
        RecordError(pkg.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
      cu.packages.push_back(std::move(*pkg));
    } else if (Match(TokenKind::kSemicolon)) {
      continue;
    } else {
      auto st = ParseModuleItem(cu.unit_items);
      if (!st.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(st).error());
        }
        RecordError(st.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
    }
  }
  if (diags_ != nullptr && diags_->ErrorCount() > errs_before) {
    return std::unexpected(diags_->FirstError());
  }
  return cu;
}

Result<Token> Parser::Expect(TokenKind k, std::string_view what) {
  if (Check(k)) {
    return Advance();
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile,
      fmt::format("expected {}, got '{}' ({})", what, Peek().text, TokenKindName(Peek().kind)),
      Peek().loc));
}

Result<std::string> Parser::ExpectIdent(std::string_view context) {
  if (Check(TokenKind::kIdent)) {
    return Advance().text;
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile,
      fmt::format("expected identifier for {}, got '{}'", context, Peek().text), Peek().loc));
}

Status Parser::CheckUnsupportedGuard() const {
  const Token& t = Peek();
  if (!features_.enable_crv &&
      (t.Is(TokenKind::kKwRand) || t.Is(TokenKind::kKwRandc) || t.Is(TokenKind::kKwConstraint))) {
    return std::unexpected(Error::Make(
        ErrorCode::kUnsupportedConstruct,
        fmt::format("'{}' requires CRV support (disabled in --sim-only mode or built with "
                    "SVPP_ENABLE_CRAVE=OFF)",
                    t.text),
        t.loc));
  }
  if (!features_.enable_coverage && (t.Is(TokenKind::kKwCovergroup) ||
                                     t.Is(TokenKind::kKwCoverpoint) || t.Is(TokenKind::kKwCross))) {
    return std::unexpected(Error::Make(
        ErrorCode::kUnsupportedConstruct,
        fmt::format("'{}' requires functional coverage support (disabled in --sim-only mode "
                    "or built with SVPP_ENABLE_FC4SC=OFF)",
                    t.text),
        t.loc));
  }
  return OkStatus();
}

void Parser::ConsumeOptionalEndLabel() {
  if (Match(TokenKind::kColon)) {
    if (Check(TokenKind::kIdent)) {
      Advance();
    }
  }
}

Result<PackageDecl> Parser::ParsePackageDecl() {
  const Token kw = Advance();  // 'package'
  // Optional `automatic` / `static` lifetime qualifier on package.
  if (Check(TokenKind::kKwAutomatic) || Check(TokenKind::kKwStatic)) {
    Advance();
  }
  SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("package name"));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  PackageDecl pkg;
  pkg.name = std::move(name);
  pkg.loc = kw.loc;

  while (!AtEof() && !Check(TokenKind::kKwEndpackage)) {
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kPackage);
      continue;
    }
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (auto st = ParseModuleItem(pkg.items); !st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st).error());
      }
      RecordError(st.error());
      Synchronize(SyncScope::kPackage);
      continue;
    }
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndpackage, "'endpackage'"));
  ConsumeOptionalEndLabel();
  return pkg;
}

Result<ModuleDecl> Parser::ParseModuleDecl() {
  const Token kw = Advance();  // 'module' | 'interface' | 'program'
  ModuleDecl mod;
  mod.is_interface = kw.Is(TokenKind::kKwInterface);
  mod.is_program = kw.Is(TokenKind::kKwProgram);
  mod.loc = kw.loc;

  if (Check(TokenKind::kKwStatic) || Check(TokenKind::kKwAutomatic)) {
    Advance();
  }
  SVPP_ASSIGN_OR_RETURN(mod.name, ExpectIdent("module/interface name"));

  const TokenKind end_kw =
      mod.is_interface ? TokenKind::kKwEndinterface
                       : (mod.is_program ? TokenKind::kKwEndprogram : TokenKind::kKwEndmodule);

  auto parse_header = [&]() -> Status {
    // Optional package imports in header: `module m import pkg::*; #(...) (...);`
    while (Check(TokenKind::kKwImport)) {
      SVPP_RETURN_IF_ERROR(ParseImportDecl(mod.items));
    }
    // Optional parameter port list: `#(parameter ...)`
    if (Match(TokenKind::kHash)) {
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SVPP_RETURN_IF_ERROR(ParseParamPortList(mod.params));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    // Optional port list: `(...)`
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SVPP_RETURN_IF_ERROR(ParsePortList(mod.ports));
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  };

  if (auto hst = parse_header(); !hst.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(hst).error());
    }
    RecordError(hst.error());
    Synchronize(SyncScope::kModule);
  }

  while (!AtEof() && !Check(end_kw)) {
    const size_t loop_pos = pos_;
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kModule);
      if (pos_ == loop_pos && !Check(end_kw)) {
        Advance();
      }
      continue;
    }
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    // Handle non-ANSI port declarations inside module body (`input logic a;`).
    if (IsDirectionToken(Peek().kind)) {
      if (auto pst = ParseNonAnsiPortDecl(mod); !pst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(pst).error());
        }
        RecordError(pst.error());
        Synchronize(SyncScope::kModule);
        if (pos_ == loop_pos && !Check(end_kw)) {
          Advance();
        }
      }
      continue;
    }
    if (auto ist = ParseModuleItem(mod.items); !ist.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(ist).error());
      }
      RecordError(ist.error());
      Synchronize(SyncScope::kModule);
      if (pos_ == loop_pos && !Check(end_kw)) {
        Advance();
      }
      continue;
    }
  }
  if (auto est =
          Expect(end_kw, mod.is_interface ? "'endinterface'"
                                          : (mod.is_program ? "'endprogram'" : "'endmodule'"));
      !est.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(est).error());
    }
    RecordError(est.error());
    return mod;
  }
  ConsumeOptionalEndLabel();
  return mod;
}

Status Parser::ParseParamPortList(std::vector<ParamDecl>& out) {
  bool last_local = false;
  bool last_is_type = false;
  DataType last_type;
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    const SourceLoc loc = Peek().loc;
    if (Match(TokenKind::kKwParameter)) {
      last_local = false;
      last_is_type = false;
      last_type = DataType{};
    } else if (Match(TokenKind::kKwLocalparam)) {
      last_local = true;
      last_is_type = false;
      last_type = DataType{};
    }

    if (Match(TokenKind::kKwType)) {
      last_is_type = true;
    } else if (last_is_type && (IsBuiltinTypeStart(Peek().kind) || Check(TokenKind::kLBracket))) {
      last_is_type = false;
    }

    if (last_is_type) {
      SVPP_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("type parameter name"));
      ParamDecl p;
      p.is_localparam = last_local;
      p.is_type_param = true;
      p.name = std::move(pname);
      p.loc = loc;
      if (Match(TokenKind::kAssign)) {
        SVPP_ASSIGN_OR_RETURN(p.type, ParseDataType());
      }
      out.push_back(std::move(p));
    } else {
      if (IsDataTypeAheadForParam()) {
        SVPP_ASSIGN_OR_RETURN(last_type, ParseDataType());
      } else if (Check(TokenKind::kLBracket)) {
        last_type = DataType{};
        SVPP_RETURN_IF_ERROR(ParsePackedDims(last_type.packed_dims));
      }
      SVPP_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("parameter name"));
      ParamDecl p;
      p.is_localparam = last_local;
      p.type = CloneDataType(last_type);
      p.name = std::move(pname);
      p.loc = loc;
      SVPP_RETURN_IF_ERROR(ParseUnpackedDims(p.unpacked_dims));
      if (Match(TokenKind::kAssign)) {
        SVPP_ASSIGN_OR_RETURN(p.default_value, ParseExpr());
      }
      out.push_back(std::move(p));
    }

    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  return OkStatus();
}

Status Parser::ParsePortList(std::vector<PortDecl>& out) {
  PortDir sticky_dir = PortDir::kNone;
  DataType sticky_type;

  while (!AtEof() && !Check(TokenKind::kRParen)) {
    const SourceLoc loc = Peek().loc;
    bool saw_header = false;
    if (IsDirectionToken(Peek().kind)) {
      sticky_dir = TokenToPortDir(Advance().kind);
      sticky_type = DataType{};
      saw_header = true;
    }

    // Check for explicit type, net kind, packed range, or interface port (`bus_if.master p`).
    if (IsBuiltinTypeStart(Peek().kind)) {
      SVPP_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      saw_header = true;
    } else if (Check(TokenKind::kLBracket)) {
      sticky_type = DataType{};
      SVPP_RETURN_IF_ERROR(ParsePackedDims(sticky_type.packed_dims));
      saw_header = true;
    } else if (IsNamedTypeBeforeIdent()) {
      SVPP_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      saw_header = true;
    }

    SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("port name"));
    PortDecl port;
    port.dir = sticky_dir;
    port.type = CloneDataType(sticky_type);
    port.name = std::move(name);
    port.loc = loc;
    SVPP_RETURN_IF_ERROR(ParseUnpackedDims(port.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SVPP_ASSIGN_OR_RETURN(port.default_value, ParseExpr());
    }
    out.push_back(std::move(port));
    (void)saw_header;

    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  return OkStatus();
}

Status Parser::ParseNonAnsiPortDecl(ModuleDecl& mod) {
  const PortDir dir = TokenToPortDir(Advance().kind);
  DataType base_type;
  if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
    SVPP_ASSIGN_OR_RETURN(base_type, ParseDataType());
  } else if (Check(TokenKind::kLBracket)) {
    SVPP_RETURN_IF_ERROR(ParsePackedDims(base_type.packed_dims));
  }

  do {
    const SourceLoc loc = Peek().loc;
    SVPP_ASSIGN_OR_RETURN(std::string name, ExpectIdent("port name"));
    std::vector<RangeDim> unpacked;
    SVPP_RETURN_IF_ERROR(ParseUnpackedDims(unpacked));
    ExprPtr init;
    if (Match(TokenKind::kAssign)) {
      SVPP_ASSIGN_OR_RETURN(init, ParseExpr());
    }
    auto it = std::ranges::find_if(mod.ports, [&](const PortDecl& p) { return p.name == name; });
    if (it != mod.ports.end()) {
      it->dir = dir;
      it->type = CloneDataType(base_type);
      it->unpacked_dims = std::move(unpacked);
      it->default_value = std::move(init);
    } else {
      mod.ports.push_back(PortDecl{
          .dir = dir,
          .type = CloneDataType(base_type),
          .name = std::move(name),
          .unpacked_dims = std::move(unpacked),
          .default_value = std::move(init),
          .loc = loc,
      });
    }
  } while (Match(TokenKind::kComma));

  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseModuleItem(std::vector<ModuleItem>& items) {
  SVPP_RETURN_IF_ERROR(CheckUnsupportedGuard());
  const Token& t = Peek();

  if (t.Is(TokenKind::kKwParameter) || t.Is(TokenKind::kKwLocalparam)) {
    return ParseParamStmt(items);
  }
  if (t.Is(TokenKind::kKwTypedef)) {
    return ParseTypedefDecl(items);
  }
  if (t.Is(TokenKind::kKwImport)) {
    if (Peek(1).Is(TokenKind::kStringLiteral)) {
      return ParseDpiDecl(items, /*is_export=*/false);
    }
    return ParseImportDecl(items);
  }
  if (t.Is(TokenKind::kKwExport)) {
    if (Peek(1).Is(TokenKind::kStringLiteral)) {
      return ParseDpiDecl(items, /*is_export=*/true);
    }
    // Package export: skip to semicolon.
    while (!AtEof() && !Match(TokenKind::kSemicolon)) {
      Advance();
    }
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwFunction) || t.Is(TokenKind::kKwTask)) {
    SVPP_ASSIGN_OR_RETURN(SubprogramDecl sub, ParseSubprogramDecl(false, false, false));
    const SourceLoc loc = sub.loc;
    items.push_back(ModuleItem{.node = std::move(sub), .loc = loc});
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwClass) ||
      ((t.Is(TokenKind::kKwVirtual) || t.Is(TokenKind::kKwInterface)) &&
       Peek(1).Is(TokenKind::kKwClass))) {
    SVPP_ASSIGN_OR_RETURN(ClassDecl cls, ParseClassDecl());
    const SourceLoc loc = cls.loc;
    items.push_back(ModuleItem{.node = std::move(cls), .loc = loc});
    return OkStatus();
  }
  if (CheckIdentKw("nettype")) {
    return ParseNettypeDecl(items);
  }
  if (CheckIdentKw("let") && Peek(1).Is(TokenKind::kIdent)) {
    return ParseLetDecl(items);
  }
  if (t.Is(TokenKind::kKwConstraint) ||
      (t.Is(TokenKind::kKwStatic) && Peek(1).Is(TokenKind::kKwConstraint))) {
    const bool is_static = Match(TokenKind::kKwStatic);
    SVPP_ASSIGN_OR_RETURN(ConstraintDecl cdecl, ParseConstraintDecl(is_static, false));
    const SourceLoc loc = cdecl.loc;
    items.push_back(ModuleItem{.node = std::move(cdecl), .loc = loc});
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwCovergroup)) {
    SVPP_ASSIGN_OR_RETURN(CovergroupDecl cg, ParseCovergroupDecl());
    const SourceLoc loc = cg.loc;
    items.push_back(ModuleItem{.node = std::move(cg), .loc = loc});
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwModport)) {
    return ParseModportDecl(items);
  }
  if (t.Is(TokenKind::kKwClocking) || ((t.Is(TokenKind::kKwDefault) || CheckIdentKw("global")) &&
                                       Peek(1).Is(TokenKind::kKwClocking))) {
    return ParseClockingDecl(items);
  }
  if (t.Is(TokenKind::kKwAssign)) {
    return ParseContinuousAssign(items);
  }
  if (t.Is(TokenKind::kKwInitial) || t.Is(TokenKind::kKwFinal) || t.Is(TokenKind::kKwAlways) ||
      t.Is(TokenKind::kKwAlwaysComb) || t.Is(TokenKind::kKwAlwaysFf) ||
      t.Is(TokenKind::kKwAlwaysLatch)) {
    return ParseProcessDecl(items);
  }
  if (IsGateKindToken(t.kind)) {
    return ParseGateInstDecl(items);
  }
  if (t.Is(TokenKind::kKwGenvar)) {
    return ParseGenvarDecl(items);
  }
  if (t.Is(TokenKind::kKwGenerate)) {
    Advance();
    while (!AtEof() && !Check(TokenKind::kKwEndgenerate)) {
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      if (auto gst = ParseModuleItem(items); !gst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(gst).error());
        }
        RecordError(gst.error());
        Synchronize(SyncScope::kGenerate);
        if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndinterface) ||
            Check(TokenKind::kKwEndprogram)) {
          break;
        }
      }
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndgenerate, "'endgenerate'"));
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwIf)) {
    return ParseGenerateIf(items);
  }
  if (t.Is(TokenKind::kKwFor)) {
    return ParseGenerateFor(items);
  }

  if (t.Is(TokenKind::kKwProperty) || t.Is(TokenKind::kKwSequence)) {
    return ParseSvaNamedDecl(items);
  }
  if (t.Is(TokenKind::kKwAssert) || t.Is(TokenKind::kKwAssume) || t.Is(TokenKind::kKwCover)) {
    return ParseConcurrentAssertDecl(items, "");
  }
  if (t.Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon) &&
      (Peek(2).Is(TokenKind::kKwAssert) || Peek(2).Is(TokenKind::kKwAssume) ||
       Peek(2).Is(TokenKind::kKwCover))) {
    const std::string lbl = Advance().text;
    Advance();  // ':'
    return ParseConcurrentAssertDecl(items, lbl);
  }

  // Variable / net declaration starting with qualifier or built-in type.
  if (t.Is(TokenKind::kKwConst) || t.Is(TokenKind::kKwStatic) || t.Is(TokenKind::kKwAutomatic) ||
      IsBuiltinTypeStart(t.kind)) {
    return ParseVarDeclListInto(items);
  }

  // IEEE 1800-2023 §23.11 `bind target [: inst_list] checker_or_mod #(...) inst (...);`
  if (LooksLikeBindDecl()) {
    return ParseBindDecl(items);
  }

  // Disambiguate module/interface instantiation vs named-type variable declaration.
  if (t.Is(TokenKind::kIdent)) {
    if (LooksLikeModuleInst()) {
      return ParseModuleInstDecl(items);
    }
    return ParseVarDeclListInto(items);
  }

  return std::unexpected(
      Error::Make(ErrorCode::kCompile,
                  fmt::format("unexpected token '{}' in module/package body", t.text), t.loc));
}

}  // namespace detail

Result<CompilationUnit> ParseTokens(const PreprocessOutput& preprocessed, FeatureFlags features,
                                    const SourceManager* sources, DiagnosticBag* diags) {
  detail::Parser parser(preprocessed.tokens, features, sources, diags);
  return parser.ParseCompilationUnit(preprocessed.timescale);
}

Result<CompilationUnit> ParseSourceString(SourceManager& sources, std::string virtual_path,
                                          std::string content, PreprocessOptions pp_opts,
                                          FeatureFlags features, DiagnosticBag* diags) {
  const uint32_t fid = sources.AddBuffer(std::move(virtual_path), std::move(content));
  if (diags != nullptr && pp_opts.diagnostics == nullptr) {
    pp_opts.diagnostics = diags;
  }
  Preprocessor pp(sources, std::move(pp_opts));
  SVPP_ASSIGN_OR_RETURN(PreprocessOutput out, pp.PreprocessFiles({fid}));
  auto cu = ParseTokens(out, features, &sources, diags);
  if (diags != nullptr && diags->HasErrors()) {
    return std::unexpected(diags->FirstError());
  }
  return cu;
}

}  // namespace svpp::lang
