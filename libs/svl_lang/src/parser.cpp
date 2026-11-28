#include "svl/lang/parser.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <optional>
#include <span>
#include <utility>

namespace svl::lang {

namespace {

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

struct InfixInfo {
  int prec = 0;
  BinaryOp op = BinaryOp::kAdd;
};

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

class Parser {
 public:
  explicit Parser(std::span<const Token> tokens, FeatureFlags features = {})
      : tokens_(tokens), features_(features) {}

  Result<CompilationUnit> ParseCompilationUnit(Timescale timescale) {
    CompilationUnit cu;
    cu.timescale = timescale;

    while (!AtEof()) {
      SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
      if (Check(TokenKind::kKwModule) || Check(TokenKind::kKwInterface) ||
          Check(TokenKind::kKwProgram)) {
        SVL_ASSIGN_OR_RETURN(ModuleDecl mod, ParseModuleDecl());
        cu.modules.push_back(std::move(mod));
      } else if (Check(TokenKind::kKwPackage)) {
        SVL_ASSIGN_OR_RETURN(PackageDecl pkg, ParsePackageDecl());
        cu.packages.push_back(std::move(pkg));
      } else if (Match(TokenKind::kSemicolon)) {
        continue;
      } else {
        SVL_RETURN_IF_ERROR(ParseModuleItem(cu.unit_items));
      }
    }
    return cu;
  }

 private:
  [[nodiscard]] const Token& Peek(size_t offset = 0) const noexcept {
    const size_t idx = pos_ + offset;
    if (idx >= tokens_.size()) {
      return tokens_.back();
    }
    return tokens_[idx];
  }

  [[nodiscard]] bool AtEof() const noexcept { return Peek().IsEof(); }
  [[nodiscard]] bool Check(TokenKind k) const noexcept { return Peek().Is(k); }

  const Token& Advance() noexcept {
    const Token& t = Peek();
    if (!t.IsEof()) {
      ++pos_;
    }
    return t;
  }

  bool Match(TokenKind k) noexcept {
    if (Check(k)) {
      Advance();
      return true;
    }
    return false;
  }

  Result<Token> Expect(TokenKind k, std::string_view what) {
    if (Check(k)) {
      return Advance();
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("expected {}, got '{}' ({})", what, Peek().text, TokenKindName(Peek().kind)),
        Peek().loc));
  }

  Result<std::string> ExpectIdent(std::string_view context) {
    if (Check(TokenKind::kIdent)) {
      return Advance().text;
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("expected identifier for {}, got '{}'", context, Peek().text), Peek().loc));
  }

  Status CheckUnsupportedGuard() const {
    const Token& t = Peek();
    if (!features_.enable_crv &&
        (t.Is(TokenKind::kKwRand) || t.Is(TokenKind::kKwRandc) || t.Is(TokenKind::kKwConstraint))) {
      return std::unexpected(Error::Make(
          ErrorCode::kUnsupportedConstruct,
          fmt::format("'{}' requires CRV support (disabled in --sim-only mode or built with "
                      "SVL_ENABLE_CRAVE=OFF)",
                      t.text),
          t.loc));
    }
    if (!features_.enable_coverage &&
        (t.Is(TokenKind::kKwCovergroup) || t.Is(TokenKind::kKwCoverpoint) ||
         t.Is(TokenKind::kKwCross))) {
      return std::unexpected(Error::Make(
          ErrorCode::kUnsupportedConstruct,
          fmt::format("'{}' requires functional coverage support (disabled in --sim-only mode "
                      "or built with SVL_ENABLE_FC4SC=OFF)",
                      t.text),
          t.loc));
    }
    return OkStatus();
  }

  void ConsumeOptionalEndLabel() {
    if (Match(TokenKind::kColon)) {
      if (Check(TokenKind::kIdent)) {
        Advance();
      }
    }
  }

  // ===========================================================================
  // Top-level Declarations
  // ===========================================================================

  Result<PackageDecl> ParsePackageDecl() {
    const Token kw = Advance();  // 'package'
    // Optional `automatic` / `static` lifetime qualifier on package.
    if (Check(TokenKind::kKwAutomatic) || Check(TokenKind::kKwStatic)) {
      Advance();
    }
    SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("package name"));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

    PackageDecl pkg;
    pkg.name = std::move(name);
    pkg.loc = kw.loc;

    while (!AtEof() && !Check(TokenKind::kKwEndpackage)) {
      SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      SVL_RETURN_IF_ERROR(ParseModuleItem(pkg.items));
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEndpackage, "'endpackage'"));
    ConsumeOptionalEndLabel();
    return pkg;
  }

  Result<ModuleDecl> ParseModuleDecl() {
    const Token kw = Advance();  // 'module' | 'interface' | 'program'
    ModuleDecl mod;
    mod.is_interface = kw.Is(TokenKind::kKwInterface);
    mod.is_program = kw.Is(TokenKind::kKwProgram);
    mod.loc = kw.loc;

    if (Check(TokenKind::kKwStatic) || Check(TokenKind::kKwAutomatic)) {
      Advance();
    }
    SVL_ASSIGN_OR_RETURN(mod.name, ExpectIdent("module/interface name"));

    // Optional package imports in header: `module m import pkg::*; #(...) (...);`
    while (Check(TokenKind::kKwImport)) {
      SVL_RETURN_IF_ERROR(ParseImportDecl(mod.items));
    }

    // Optional parameter port list: `#(parameter ...)`
    if (Match(TokenKind::kHash)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SVL_RETURN_IF_ERROR(ParseParamPortList(mod.params));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }

    // Optional port list: `(...)`
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SVL_RETURN_IF_ERROR(ParsePortList(mod.ports));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

    const TokenKind end_kw =
        mod.is_interface ? TokenKind::kKwEndinterface
                         : (mod.is_program ? TokenKind::kKwEndprogram : TokenKind::kKwEndmodule);
    while (!AtEof() && !Check(end_kw)) {
      SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      // Handle non-ANSI port declarations inside module body (`input logic a;`).
      if (IsDirectionToken(Peek().kind)) {
        SVL_RETURN_IF_ERROR(ParseNonAnsiPortDecl(mod));
        continue;
      }
      SVL_RETURN_IF_ERROR(ParseModuleItem(mod.items));
    }
    SVL_RETURN_IF_ERROR(Expect(end_kw, mod.is_interface ? "'endinterface'" : "'endmodule'"));
    ConsumeOptionalEndLabel();
    return mod;
  }

  Status ParseParamPortList(std::vector<ParamDecl>& out) {
    bool last_local = false;
    DataType last_type;
    while (!AtEof() && !Check(TokenKind::kRParen)) {
      const SourceLoc loc = Peek().loc;
      if (Match(TokenKind::kKwParameter)) {
        last_local = false;
        last_type = DataType{};
      } else if (Match(TokenKind::kKwLocalparam)) {
        last_local = true;
        last_type = DataType{};
      }

      if (Match(TokenKind::kKwType)) {
        SVL_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("type parameter name"));
        ParamDecl p;
        p.is_localparam = last_local;
        p.is_type_param = true;
        p.name = std::move(pname);
        p.loc = loc;
        if (Match(TokenKind::kAssign)) {
          SVL_ASSIGN_OR_RETURN(p.type, ParseDataType());
        }
        out.push_back(std::move(p));
      } else {
        if (IsDataTypeAheadForParam()) {
          SVL_ASSIGN_OR_RETURN(last_type, ParseDataType());
        } else if (Check(TokenKind::kLBracket)) {
          last_type = DataType{};
          SVL_RETURN_IF_ERROR(ParsePackedDims(last_type.packed_dims));
        }
        SVL_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("parameter name"));
        ParamDecl p;
        p.is_localparam = last_local;
        p.type = CloneDataType(last_type);
        p.name = std::move(pname);
        p.loc = loc;
        if (Match(TokenKind::kAssign)) {
          SVL_ASSIGN_OR_RETURN(p.default_value, ParseExpr());
        }
        out.push_back(std::move(p));
      }

      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    return OkStatus();
  }

  Status ParsePortList(std::vector<PortDecl>& out) {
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
        SVL_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
        saw_header = true;
      } else if (Check(TokenKind::kLBracket)) {
        sticky_type = DataType{};
        SVL_RETURN_IF_ERROR(ParsePackedDims(sticky_type.packed_dims));
        saw_header = true;
      } else if (IsNamedTypeBeforeIdent()) {
        SVL_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
        saw_header = true;
      }

      SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("port name"));
      PortDecl port;
      port.dir = sticky_dir;
      port.type = CloneDataType(sticky_type);
      port.name = std::move(name);
      port.loc = loc;
      SVL_RETURN_IF_ERROR(ParseUnpackedDims(port.unpacked_dims));
      if (Match(TokenKind::kAssign)) {
        SVL_ASSIGN_OR_RETURN(port.default_value, ParseExpr());
      }
      out.push_back(std::move(port));
      (void)saw_header;

      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    return OkStatus();
  }

  Status ParseNonAnsiPortDecl(ModuleDecl& mod) {
    const PortDir dir = TokenToPortDir(Advance().kind);
    DataType base_type;
    if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
      SVL_ASSIGN_OR_RETURN(base_type, ParseDataType());
    } else if (Check(TokenKind::kLBracket)) {
      SVL_RETURN_IF_ERROR(ParsePackedDims(base_type.packed_dims));
    }

    do {
      const SourceLoc loc = Peek().loc;
      SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("port name"));
      std::vector<RangeDim> unpacked;
      SVL_RETURN_IF_ERROR(ParseUnpackedDims(unpacked));
      ExprPtr init;
      if (Match(TokenKind::kAssign)) {
        SVL_ASSIGN_OR_RETURN(init, ParseExpr());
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

    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  // ===========================================================================
  // Module / Package / Interface Items
  // ===========================================================================

  Status ParseModuleItem(std::vector<ModuleItem>& items) {
    SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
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
      SVL_ASSIGN_OR_RETURN(SubprogramDecl sub, ParseSubprogramDecl(false, false, false));
      const SourceLoc loc = sub.loc;
      items.push_back(ModuleItem{.node = std::move(sub), .loc = loc});
      return OkStatus();
    }
    if (t.Is(TokenKind::kKwClass) ||
        (t.Is(TokenKind::kKwVirtual) && Peek(1).Is(TokenKind::kKwClass))) {
      SVL_ASSIGN_OR_RETURN(ClassDecl cls, ParseClassDecl());
      const SourceLoc loc = cls.loc;
      items.push_back(ModuleItem{.node = std::move(cls), .loc = loc});
      return OkStatus();
    }
    if (t.Is(TokenKind::kKwConstraint) ||
        (t.Is(TokenKind::kKwStatic) && Peek(1).Is(TokenKind::kKwConstraint))) {
      const bool is_static = Match(TokenKind::kKwStatic);
      SVL_ASSIGN_OR_RETURN(ConstraintDecl cdecl, ParseConstraintDecl(is_static, false));
      const SourceLoc loc = cdecl.loc;
      items.push_back(ModuleItem{.node = std::move(cdecl), .loc = loc});
      return OkStatus();
    }
    if (t.Is(TokenKind::kKwCovergroup)) {
      SVL_ASSIGN_OR_RETURN(CovergroupDecl cg, ParseCovergroupDecl());
      const SourceLoc loc = cg.loc;
      items.push_back(ModuleItem{.node = std::move(cg), .loc = loc});
      return OkStatus();
    }
    if (t.Is(TokenKind::kKwModport)) {
      return ParseModportDecl(items);
    }
    if (t.Is(TokenKind::kKwClocking) ||
        (t.Is(TokenKind::kKwDefault) && Peek(1).Is(TokenKind::kKwClocking))) {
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
        SVL_RETURN_IF_ERROR(ParseModuleItem(items));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEndgenerate, "'endgenerate'"));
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

  Status ParseSvaSeqSteps(std::vector<SvaSeqStep>& out) {
    auto parse_delay = [&](uint32_t& d_min, uint32_t& d_max) -> Status {
      if (Match(TokenKind::kLBracket)) {
        const Token t0 = Advance();
        d_min = static_cast<uint32_t>(std::strtoul(t0.text.c_str(), nullptr, 10));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
        if (Match(TokenKind::kDollar)) {
          d_max = d_min + 64u;
        } else {
          const Token t1 = Advance();
          d_max = static_cast<uint32_t>(std::strtoul(t1.text.c_str(), nullptr, 10));
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      } else {
        const Token t0 = Advance();
        d_min = static_cast<uint32_t>(std::strtoul(t0.text.c_str(), nullptr, 10));
        d_max = d_min;
      }
      return OkStatus();
    };

    auto parse_one_step = [&](uint32_t min_d, uint32_t max_d) -> Status {
      SVL_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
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
      SVL_RETURN_IF_ERROR(parse_delay(init_min, init_max));
    }
    SVL_RETURN_IF_ERROR(parse_one_step(init_min, init_max));
    while (Match(TokenKind::kDoubleHash)) {
      uint32_t d_min = 0;
      uint32_t d_max = 0;
      SVL_RETURN_IF_ERROR(parse_delay(d_min, d_max));
      SVL_RETURN_IF_ERROR(parse_one_step(d_min, d_max));
    }
    return OkStatus();
  }

  Result<SvaPropertyExpr> ParseSvaPropertyExpr() {
    SvaPropertyExpr prop;
    if (Match(TokenKind::kAt)) {
      SVL_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
      prop.clock_event = std::move(ev);
    }
    if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
      Advance();  // 'disable'
      Advance();  // 'iff'
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SVL_ASSIGN_OR_RETURN(prop.disable_iff, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }

    // Optional parenthesized property body (only when wrapping `@(...)` / `disable iff`).
    const bool outer_paren = Check(TokenKind::kLParen) &&
                             (Peek(1).Is(TokenKind::kAt) || Peek(1).Is(TokenKind::kKwDisable));
    if (outer_paren) {
      Advance();  // '('
      if (Match(TokenKind::kAt)) {
        SVL_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
        prop.clock_event = std::move(ev);
      }
      if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
        Advance();
        Advance();
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
        SVL_ASSIGN_OR_RETURN(prop.disable_iff, ParseExpr());
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      }
    }

    std::vector<SvaSeqStep> lhs;
    SVL_RETURN_IF_ERROR(ParseSvaSeqSteps(lhs));
    if (Match(TokenKind::kPipeArrow)) {
      prop.implication = SvaImplicationKind::kOverlap;
      prop.antecedent = std::move(lhs);
      SVL_RETURN_IF_ERROR(ParseSvaSeqSteps(prop.consequent));
    } else if (Match(TokenKind::kPipeEqArrow)) {
      prop.implication = SvaImplicationKind::kNonOverlap;
      prop.antecedent = std::move(lhs);
      SVL_RETURN_IF_ERROR(ParseSvaSeqSteps(prop.consequent));
    } else {
      prop.implication = SvaImplicationKind::kNone;
      prop.consequent = std::move(lhs);
    }

    if (outer_paren) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    return prop;
  }

  Status ParseSvaNamedDecl(std::vector<ModuleItem>& items) {
    const Token kw = Advance();  // 'property' | 'sequence'
    SvaNamedDecl decl;
    decl.is_sequence = kw.Is(TokenKind::kKwSequence);
    decl.loc = kw.loc;
    SVL_ASSIGN_OR_RETURN(decl.name, ExpectIdent("property/sequence name"));
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        do {
          if (IsBuiltinTypeStart(Peek().kind)) {
            SVL_ASSIGN_OR_RETURN(DataType ignored_dt, ParseDataType());
            (void)ignored_dt;
          }
          SVL_ASSIGN_OR_RETURN(std::string arg_name, ExpectIdent("formal arg name"));
          decl.formal_args.push_back(std::move(arg_name));
        } while (Match(TokenKind::kComma));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    SVL_ASSIGN_OR_RETURN(decl.body, ParseSvaPropertyExpr());
    (void)Match(TokenKind::kSemicolon);
    if (decl.is_sequence) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEndsequence, "'endsequence'"));
    } else {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEndproperty, "'endproperty'"));
    }
    if (Match(TokenKind::kColon)) {
      SVL_ASSIGN_OR_RETURN(std::string end_lbl, ExpectIdent("end label"));
      (void)end_lbl;
    }
    items.push_back(ModuleItem{.node = std::move(decl), .loc = kw.loc});
    return OkStatus();
  }

  Status ParseConcurrentAssertDecl(std::vector<ModuleItem>& items, std::string label) {
    const Token kw = Advance();  // 'assert' | 'assume' | 'cover'
    ConcurrentAssertDecl ca;
    ca.loc = kw.loc;
    ca.label = std::move(label);
    if (kw.Is(TokenKind::kKwAssume)) {
      ca.kind = ConcurrentAssertDecl::Kind::kAssume;
    } else if (kw.Is(TokenKind::kKwCover)) {
      ca.kind = ConcurrentAssertDecl::Kind::kCover;
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwProperty, "'property'"));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ca.prop, ParseSvaPropertyExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SVL_ASSIGN_OR_RETURN(ca.pass_stmt, ParseStmt());
    } else if (Match(TokenKind::kSemicolon)) {
      items.push_back(ModuleItem{.node = std::move(ca), .loc = kw.loc});
      return OkStatus();
    }
    if (Match(TokenKind::kKwElse)) {
      SVL_ASSIGN_OR_RETURN(ca.fail_stmt, ParseStmt());
    }
    items.push_back(ModuleItem{.node = std::move(ca), .loc = kw.loc});
    return OkStatus();
  }

  Status ParseParamStmt(std::vector<ModuleItem>& items) {
    const Token kw = Advance();
    const bool is_local = kw.Is(TokenKind::kKwLocalparam);

    if (Match(TokenKind::kKwType)) {
      do {
        const SourceLoc loc = Peek().loc;
        SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("type parameter name"));
        ParamDecl p;
        p.is_localparam = is_local;
        p.is_type_param = true;
        p.name = std::move(name);
        p.loc = loc;
        if (Match(TokenKind::kAssign)) {
          SVL_ASSIGN_OR_RETURN(p.type, ParseDataType());
        }
        items.push_back(ModuleItem{.node = std::move(p), .loc = loc});
      } while (Match(TokenKind::kComma));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return OkStatus();
    }

    DataType base_type;
    if (IsDataTypeAheadForParam()) {
      SVL_ASSIGN_OR_RETURN(base_type, ParseDataType());
    } else if (Check(TokenKind::kLBracket)) {
      SVL_RETURN_IF_ERROR(ParsePackedDims(base_type.packed_dims));
    }

    do {
      const SourceLoc loc = Peek().loc;
      SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("parameter name"));
      ParamDecl p;
      p.is_localparam = is_local;
      p.type = CloneDataType(base_type);
      p.name = std::move(name);
      p.loc = loc;
      if (Match(TokenKind::kAssign)) {
        SVL_ASSIGN_OR_RETURN(p.default_value, ParseExpr());
      }
      items.push_back(ModuleItem{.node = std::move(p), .loc = loc});
    } while (Match(TokenKind::kComma));

    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  Status ParseTypedefDecl(std::vector<ModuleItem>& items) {
    const Token kw = Advance();  // 'typedef'
    // Forward typedef: `typedef class Foo;` or `typedef struct Foo;`
    if ((Check(TokenKind::kKwClass) || Check(TokenKind::kKwStruct) || Check(TokenKind::kKwEnum) ||
         Check(TokenKind::kKwInterface)) &&
        Peek(1).Is(TokenKind::kIdent) && Peek(2).Is(TokenKind::kSemicolon)) {
      Advance();
      Advance();
      Advance();
      return OkStatus();
    }
    SVL_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
    SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("typedef name"));
    TypedefDecl td;
    td.type = std::move(dt);
    td.name = std::move(name);
    td.loc = kw.loc;
    SVL_RETURN_IF_ERROR(ParseUnpackedDims(td.unpacked_dims));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    items.push_back(ModuleItem{.node = std::move(td), .loc = kw.loc});
    return OkStatus();
  }

  Status ParseImportDecl(std::vector<ModuleItem>& items) {
    const Token kw = Advance();  // 'import'
    do {
      SVL_ASSIGN_OR_RETURN(std::string pkg, ExpectIdent("package name"));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kDoubleColon, "'::'"));
      std::string sym;
      if (Match(TokenKind::kStar)) {
        sym = "*";
      } else {
        SVL_ASSIGN_OR_RETURN(sym, ExpectIdent("imported symbol name"));
      }
      items.push_back(ModuleItem{
          .node =
              ImportDecl{
                  .package_name = std::move(pkg), .symbol_name = std::move(sym), .loc = kw.loc},
          .loc = kw.loc,
      });
    } while (Match(TokenKind::kComma));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  Status ParseDpiDecl(std::vector<ModuleItem>& items, bool is_export) {
    const Token kw = Advance();  // 'import' | 'export'
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kStringLiteral, "\"DPI-C\""));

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
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwFunction, "'function' or 'task'"));
    }

    if (is_export) {
      SVL_ASSIGN_OR_RETURN(dpi.sv_name, ExpectIdent("DPI exported name"));
      if (dpi.c_name.empty()) {
        dpi.c_name = dpi.sv_name;
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      items.push_back(ModuleItem{.node = std::move(dpi), .loc = kw.loc});
      return OkStatus();
    }

    if (!dpi.is_task) {
      if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
        SVL_ASSIGN_OR_RETURN(dpi.return_type, ParseDataType());
      } else if (Check(TokenKind::kLBracket)) {
        SVL_RETURN_IF_ERROR(ParsePackedDims(dpi.return_type.packed_dims));
      }
    }
    SVL_ASSIGN_OR_RETURN(dpi.sv_name, ExpectIdent("DPI function/task name"));
    if (dpi.c_name.empty()) {
      dpi.c_name = dpi.sv_name;
    }
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SVL_RETURN_IF_ERROR(ParseSubprogramArgs(dpi.args));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    items.push_back(ModuleItem{.node = std::move(dpi), .loc = kw.loc});
    return OkStatus();
  }

  Result<SubprogramDecl> ParseSubprogramDecl(bool is_virtual, bool is_static, bool is_extern) {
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
          SVL_ASSIGN_OR_RETURN(sub.return_type, ParseDataType());
        } else if (Check(TokenKind::kLBracket)) {
          SVL_RETURN_IF_ERROR(ParsePackedDims(sub.return_type.packed_dims));
        }
      } else {
        sub.return_type.kind = BaseTypeKind::kVoid;
      }
    }

    if (Match(TokenKind::kKwNew)) {
      sub.name = "new";
    } else {
      SVL_ASSIGN_OR_RETURN(sub.name, ExpectIdent("function/task name"));
      // Handle out-of-body method `ClassName::method_name` and `ClassName::new` cleanly.
      if (Match(TokenKind::kDoubleColon)) {
        if (Match(TokenKind::kKwNew)) {
          sub.name = sub.name + "::new";
        } else {
          SVL_ASSIGN_OR_RETURN(std::string mname, ExpectIdent("method name"));
          sub.name = sub.name + "::" + mname;
        }
      }
    }

    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SVL_RETURN_IF_ERROR(ParseSubprogramArgs(sub.args));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

    if (is_extern) {
      return sub;
    }

    const TokenKind end_kw = sub.is_task ? TokenKind::kKwEndtask : TokenKind::kKwEndfunction;
    while (!AtEof() && !Check(end_kw)) {
      SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
      if (IsDirectionToken(Peek().kind)) {
        // Non-ANSI task/function arg declaration inside body.
        const PortDir dir = TokenToPortDir(Advance().kind);
        DataType dt;
        if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
          SVL_ASSIGN_OR_RETURN(dt, ParseDataType());
        } else if (Check(TokenKind::kLBracket)) {
          SVL_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
        }
        do {
          const SourceLoc aloc = Peek().loc;
          SVL_ASSIGN_OR_RETURN(std::string aname, ExpectIdent("argument name"));
          std::vector<RangeDim> unpacked;
          SVL_RETURN_IF_ERROR(ParseUnpackedDims(unpacked));
          sub.args.push_back(SubprogramArg{
              .dir = dir,
              .type = CloneDataType(dt),
              .name = std::move(aname),
              .unpacked_dims = std::move(unpacked),
              .default_value = nullptr,
              .loc = aloc,
          });
        } while (Match(TokenKind::kComma));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
        continue;
      }
      if (LooksLikeLocalVarDecl()) {
        SVL_RETURN_IF_ERROR(ParseLocalVarDeclList(sub.local_vars));
        continue;
      }
      SVL_ASSIGN_OR_RETURN(StmtPtr stmt, ParseStmt());
      sub.body.push_back(std::move(stmt));
    }
    SVL_RETURN_IF_ERROR(Expect(end_kw, sub.is_task ? "'endtask'" : "'endfunction'"));
    ConsumeOptionalEndLabel();
    return sub;
  }

  Status ParseSubprogramArgs(std::vector<SubprogramArg>& args) {
    PortDir sticky_dir = PortDir::kInput;
    DataType sticky_type;
    while (!AtEof() && !Check(TokenKind::kRParen)) {
      const SourceLoc loc = Peek().loc;
      if (IsDirectionToken(Peek().kind)) {
        sticky_dir = TokenToPortDir(Advance().kind);
        sticky_type = DataType{};
      }
      if (Match(TokenKind::kKwConst)) {
        // `const ref ...`
        if (IsDirectionToken(Peek().kind)) {
          sticky_dir = TokenToPortDir(Advance().kind);
        }
      }
      if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
        SVL_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      } else if (Check(TokenKind::kLBracket)) {
        sticky_type = DataType{};
        SVL_RETURN_IF_ERROR(ParsePackedDims(sticky_type.packed_dims));
      }

      SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("argument name"));
      SubprogramArg arg;
      arg.dir = sticky_dir;
      arg.type = CloneDataType(sticky_type);
      arg.name = std::move(name);
      arg.loc = loc;
      SVL_RETURN_IF_ERROR(ParseUnpackedDims(arg.unpacked_dims));
      if (Match(TokenKind::kAssign)) {
        SVL_ASSIGN_OR_RETURN(arg.default_value, ParseExpr());
      }
      args.push_back(std::move(arg));

      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    return OkStatus();
  }

  Result<ClassDecl> ParseClassDecl() {
    ClassDecl cls;
    cls.loc = Peek().loc;
    if (Match(TokenKind::kKwVirtual)) {
      cls.is_virtual = true;
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwClass, "'class'"));
    if (Check(TokenKind::kKwAutomatic) || Check(TokenKind::kKwStatic)) {
      Advance();
    }
    SVL_ASSIGN_OR_RETURN(cls.name, ExpectIdent("class name"));
    if (Match(TokenKind::kHash)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SVL_RETURN_IF_ERROR(ParseParamPortList(cls.params));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    if (Match(TokenKind::kKwExtends)) {
      SVL_ASSIGN_OR_RETURN(cls.base_name, ExpectIdent("base class name"));
      if (Match(TokenKind::kHash)) {
        SVL_RETURN_IF_ERROR(ParseClassParamArgs(cls.base_param_args));
      }
      if (Check(TokenKind::kLParen)) {
        SVL_RETURN_IF_ERROR(SkipBalancedParens());
      }
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

    while (!AtEof() && !Check(TokenKind::kKwEndclass)) {
      SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      bool is_virtual = false;
      bool is_static = false;
      bool is_extern = false;
      bool is_local = false;
      bool is_protected = false;
      bool is_const = false;
      AstRandQual rand_qual = AstRandQual::kNone;
      while (true) {
        SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
        if (Match(TokenKind::kKwVirtual)) {
          // Careful: `virtual bus_if vif;` is a virtual interface field, not a virtual method!
          if (Check(TokenKind::kKwFunction) || Check(TokenKind::kKwTask)) {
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
          is_extern = true;
        } else if (features_.enable_crv && Match(TokenKind::kKwRand)) {
          rand_qual = AstRandQual::kRand;
        } else if (features_.enable_crv && Match(TokenKind::kKwRandc)) {
          rand_qual = AstRandQual::kRandc;
        } else {
          break;
        }
      }
      if (Check(TokenKind::kKwConstraint)) {
        SVL_ASSIGN_OR_RETURN(ConstraintDecl cdecl, ParseConstraintDecl(is_static, is_extern));
        cls.constraints.push_back(std::move(cdecl));
      } else if (Check(TokenKind::kKwCovergroup)) {
        SVL_ASSIGN_OR_RETURN(CovergroupDecl cg, ParseCovergroupDecl());
        cls.covergroups.push_back(std::move(cg));
      } else if (Check(TokenKind::kKwFunction) || Check(TokenKind::kKwTask)) {
        SVL_ASSIGN_OR_RETURN(SubprogramDecl method,
                             ParseSubprogramDecl(is_virtual, is_static, is_extern));
        cls.methods.push_back(std::move(method));
      } else {
        std::vector<VarDecl> decls;
        SVL_RETURN_IF_ERROR(ParseLocalVarDeclList(decls));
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
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEndclass, "'endclass'"));
    ConsumeOptionalEndLabel();
    return cls;
  }

  // ===========================================================================
  // IEEE 1800-2023 §18 Constraint Declarations & Items
  // ===========================================================================

  Result<ConstraintDecl> ParseConstraintDecl(bool is_static, bool is_extern) {
    const SourceLoc loc = Peek().loc;
    SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwConstraint, "'constraint'"));
    ConstraintDecl cdecl;
    cdecl.loc = loc;
    cdecl.is_static = is_static;
    cdecl.is_extern = is_extern;
    SVL_ASSIGN_OR_RETURN(std::string first_name, ExpectIdent("constraint name"));
    if (Match(TokenKind::kDoubleColon)) {
      cdecl.class_scope = std::move(first_name);
      SVL_ASSIGN_OR_RETURN(cdecl.name, ExpectIdent("constraint name after '::'"));
    } else {
      cdecl.name = std::move(first_name);
    }
    if (Match(TokenKind::kSemicolon)) {
      cdecl.is_extern = true;
      return cdecl;
    }
    SVL_RETURN_IF_ERROR(ParseConstraintBlockItems(cdecl.items));
    return cdecl;
  }

  Status ParseConstraintBlockItems(std::vector<AstConstraintItem>& out) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in constraint block"));
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      SVL_ASSIGN_OR_RETURN(AstConstraintItem item, ParseConstraintItem());
      out.push_back(std::move(item));
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' in constraint block"));
    return OkStatus();
  }

  Result<AstConstraintItem> ParseConstraintItem() {
    const SourceLoc loc = Peek().loc;

    // 1. `solve a, b before c, d;` (IEEE 1800 §18.5.10)
    if (Check(TokenKind::kIdent) && Peek().text == "solve") {
      Advance();
      AstSolveOrder so;
      do {
        SVL_ASSIGN_OR_RETURN(std::string b, ExpectIdent("variable name in 'solve ... before'"));
        so.before.push_back(std::move(b));
      } while (Match(TokenKind::kComma));
      if (!Check(TokenKind::kIdent) || Peek().text != "before") {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, "expected 'before' in 'solve ... before' constraint", Peek().loc));
      }
      Advance();  // 'before'
      do {
        SVL_ASSIGN_OR_RETURN(std::string a, ExpectIdent("variable name after 'before'"));
        so.after.push_back(std::move(a));
      } while (Match(TokenKind::kComma));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return AstConstraintItem{.node = std::move(so), .loc = loc};
    }

    // 2. `unique { a, b, c };` (IEEE 1800 §18.5.5)
    if (Match(TokenKind::kKwUnique)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'unique'"));
      AstUniqueConstraint uq;
      if (!Check(TokenKind::kRBrace)) {
        do {
          SVL_ASSIGN_OR_RETURN(ExprPtr t, ParseExpr());
          uq.targets.push_back(std::move(t));
        } while (Match(TokenKind::kComma));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return AstConstraintItem{.node = std::move(uq), .loc = loc};
    }

    // 3. `foreach (arr[i]) { ... }` or `foreach (arr[i]) item;` (IEEE 1800 §18.5.8)
    if (Match(TokenKind::kKwForeach)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'foreach'"));
      SVL_ASSIGN_OR_RETURN(std::string arr_name, ExpectIdent("array name in 'foreach'"));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBracket, "'[' in 'foreach'"));
      SVL_ASSIGN_OR_RETURN(std::string iter_var, ExpectIdent("iterator name in 'foreach'"));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in 'foreach'"));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' after 'foreach'"));
      AstForeachConstraint fe;
      fe.array_name = std::move(arr_name);
      fe.iter_var = std::move(iter_var);
      if (Check(TokenKind::kLBrace)) {
        SVL_RETURN_IF_ERROR(ParseConstraintBlockItems(fe.body));
      } else {
        SVL_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
        fe.body.push_back(std::move(single));
      }
      return AstConstraintItem{.node = std::move(fe), .loc = loc};
    }

    // 4. `if (cond) { ... } [else { ... }]` (IEEE 1800 §18.5.6)
    if (Match(TokenKind::kKwIf)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'if'"));
      SVL_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      AstIfElseConstraint ie;
      ie.cond = std::move(cond);
      if (Check(TokenKind::kLBrace)) {
        SVL_RETURN_IF_ERROR(ParseConstraintBlockItems(ie.then_body));
      } else {
        SVL_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
        ie.then_body.push_back(std::move(single));
      }
      if (Match(TokenKind::kKwElse)) {
        if (Check(TokenKind::kLBrace)) {
          SVL_RETURN_IF_ERROR(ParseConstraintBlockItems(ie.else_body));
        } else {
          SVL_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
          ie.else_body.push_back(std::move(single));
        }
      }
      return AstConstraintItem{.node = std::move(ie), .loc = loc};
    }

    // 5. Optional `soft` prefix (IEEE 1800 §18.5.14)
    bool is_soft = false;
    if (Check(TokenKind::kIdent) && Peek().text == "soft" && !Peek(1).Is(TokenKind::kSemicolon) &&
        !Peek(1).Is(TokenKind::kAssign)) {
      Advance();
      is_soft = true;
    }

    // Parse left-hand expression without consuming `->` so `cond -> { ... }` works cleanly.
    SVL_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExprPrec(1));

    // 6. Implication `cond -> { ... }` or `cond -> item;`
    if (Match(TokenKind::kArrow)) {
      AstImplicationConstraint imp;
      imp.cond = std::move(lhs);
      if (Check(TokenKind::kLBrace)) {
        SVL_RETURN_IF_ERROR(ParseConstraintBlockItems(imp.body));
      } else {
        SVL_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
        imp.body.push_back(std::move(single));
      }
      return AstConstraintItem{.node = std::move(imp), .loc = loc};
    }

    // 7. Biconditional `a <-> b;`
    if (Match(TokenKind::kEquiv)) {
      SVL_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
      lhs = std::make_unique<Expr>(Expr{
          .node = BinaryExpr{.op = BinaryOp::kIff, .lhs = std::move(lhs), .rhs = std::move(rhs)},
          .loc = loc,
      });
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return AstConstraintItem{
          .node = AstConstraintExpr{.expr = std::move(lhs), .is_soft = is_soft},
          .loc = loc,
      };
    }

    // 8. Weighted distribution `x dist { v := w, [lo:hi] :/ w };` (IEEE 1800 §18.5.4)
    if (Check(TokenKind::kIdent) && Peek().text == "dist") {
      Advance();  // 'dist'
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'dist'"));
      AstDistConstraint dc;
      dc.target = std::move(lhs);
      dc.is_soft = is_soft;
      while (!AtEof() && !Check(TokenKind::kRBrace)) {
        AstDistItem item;
        if (Match(TokenKind::kLBracket)) {
          SVL_ASSIGN_OR_RETURN(item.low, ParseExpr());
          SVL_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in dist range"));
          SVL_ASSIGN_OR_RETURN(item.high, ParseExpr());
          SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in dist range"));
        } else {
          SVL_ASSIGN_OR_RETURN(item.low, ParseExpr());
        }
        if (Match(TokenKind::kColonEq)) {
          item.is_per_range = false;
          SVL_ASSIGN_OR_RETURN(item.weight, ParseExpr());
        } else if (Match(TokenKind::kColonSlash)) {
          item.is_per_range = true;
          SVL_ASSIGN_OR_RETURN(item.weight, ParseExpr());
        } else {
          // Default weight `:= 1` per IEEE 1800 §18.5.4.
          item.is_per_range = false;
          item.weight =
              std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"}, .loc = Peek().loc});
        }
        dc.items.push_back(std::move(item));
        if (!Match(TokenKind::kComma)) {
          break;
        }
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' after 'dist' items"));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return AstConstraintItem{.node = std::move(dc), .loc = loc};
    }

    // 9. Standard constraint expression `expr;`
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';' in constraint block"));
    return AstConstraintItem{
        .node = AstConstraintExpr{.expr = std::move(lhs), .is_soft = is_soft},
        .loc = loc,
    };
  }

  // ===========================================================================
  // IEEE 1800-2023 §19 Functional Coverage (`covergroup`, `coverpoint`, `cross`)
  // ===========================================================================

  Result<CovergroupDecl> ParseCovergroupDecl() {
    const SourceLoc loc = Peek().loc;
    SVL_RETURN_IF_ERROR(CheckUnsupportedGuard());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwCovergroup, "'covergroup'"));
    CovergroupDecl cg;
    cg.loc = loc;
    SVL_ASSIGN_OR_RETURN(cg.name, ExpectIdent("covergroup name"));

    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SVL_RETURN_IF_ERROR(ParseSubprogramArgs(cg.args));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }

    if (Match(TokenKind::kAt)) {
      SVL_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
      cg.event = std::move(ev);
    } else if (Match(TokenKind::kKwWith)) {
      // `with function sample(int x, ...)` (IEEE 1800 §19.8.1)
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwFunction, "'function' after 'with'"));
      SVL_ASSIGN_OR_RETURN(std::string fname, ExpectIdent("'sample'"));
      (void)fname;
      if (Match(TokenKind::kLParen)) {
        if (!Check(TokenKind::kRParen)) {
          SVL_RETURN_IF_ERROR(ParseSubprogramArgs(cg.sample_args));
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      }
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

    uint32_t anon_cp = 0;
    uint32_t anon_cx = 0;
    while (!AtEof() && !Check(TokenKind::kKwEndgroup)) {
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      // `option.<name> = <expr>;` or `type_option.<name> = <expr>;`
      if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
          Peek(1).Is(TokenKind::kDot)) {
        SVL_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
        cg.options.push_back(std::move(opt));
        continue;
      }
      // Optional `label :` prefix before `coverpoint` or `cross`
      std::string label;
      if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
        label = Advance().text;
        Advance();  // ':'
      }
      if (Check(TokenKind::kKwCoverpoint)) {
        SVL_ASSIGN_OR_RETURN(AstCoverpointDecl cp, ParseCoverpointDecl(std::move(label), anon_cp));
        cg.coverpoints.push_back(std::move(cp));
      } else if (Check(TokenKind::kKwCross)) {
        SVL_ASSIGN_OR_RETURN(AstCrossDecl cx, ParseCrossDecl(std::move(label), anon_cx));
        cg.crosses.push_back(std::move(cx));
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            fmt::format("unexpected token '{}' inside covergroup '{}'", Peek().text, cg.name),
            Peek().loc));
      }
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEndgroup, "'endgroup'"));
    ConsumeOptionalEndLabel();
    return cg;
  }

  Result<AstCovOptionAssign> ParseCovOptionAssign() {
    AstCovOptionAssign opt;
    opt.loc = Peek().loc;
    opt.is_type_option = (Advance().text == "type_option");
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kDot, "'.'"));
    SVL_ASSIGN_OR_RETURN(opt.name, ExpectIdent("coverage option name"));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
    SVL_ASSIGN_OR_RETURN(opt.value, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return opt;
  }

  Status ParseBinRangeList(std::vector<AstBinRange>& out) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in bin range list"));
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      if (Match(TokenKind::kLBracket)) {
        AstBinRange r;
        r.is_range = true;
        if (Match(TokenKind::kDollar)) {
          r.is_open_low = true;
        } else {
          SVL_ASSIGN_OR_RETURN(r.low, ParseExpr());
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in bin range"));
        if (Match(TokenKind::kDollar)) {
          r.is_open_high = true;
        } else {
          SVL_ASSIGN_OR_RETURN(r.high, ParseExpr());
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in bin range"));
        out.push_back(std::move(r));
      } else {
        AstBinRange r;
        r.is_range = false;
        SVL_ASSIGN_OR_RETURN(r.low, ParseExpr());
        out.push_back(std::move(r));
      }
      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' in bin range list"));
    return OkStatus();
  }

  Result<AstTransStep> ParseTransStep() {
    AstTransStep step;
    if (Check(TokenKind::kLBrace)) {
      SVL_RETURN_IF_ERROR(ParseBinRangeList(step.values));
    } else if (Match(TokenKind::kLBracket)) {
      AstBinRange r;
      r.is_range = true;
      SVL_ASSIGN_OR_RETURN(r.low, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
      SVL_ASSIGN_OR_RETURN(r.high, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      step.values.push_back(std::move(r));
    } else {
      AstBinRange r;
      r.is_range = false;
      SVL_ASSIGN_OR_RETURN(r.low, ParseExpr());
      step.values.push_back(std::move(r));
    }
    // Optional repetition `[* m[:n]]`, `[-> m[:n]]`, `[= m[:n]]`
    if (Match(TokenKind::kLBracket)) {
      if (Match(TokenKind::kStar)) {
        step.repeat_kind = 1;
      } else if (Match(TokenKind::kArrow)) {
        step.repeat_kind = 2;
      } else if (Match(TokenKind::kAssign)) {
        step.repeat_kind = 3;
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, "expected '*', '->', or '=' in transition repeat", Peek().loc));
      }
      SVL_ASSIGN_OR_RETURN(step.min_rep, ParseExpr());
      if (Match(TokenKind::kColon)) {
        SVL_ASSIGN_OR_RETURN(step.max_rep, ParseExpr());
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
    return step;
  }

  Result<AstBinDecl> ParseBinDecl() {
    AstBinDecl bd;
    bd.loc = Peek().loc;
    const std::string kw = Advance().text;  // "bins" | "ignore_bins" | "illegal_bins"
    bool is_ignore = (kw == "ignore_bins");
    bool is_illegal = (kw == "illegal_bins");
    bool is_array = false;
    bool is_fixed_array = false;

    SVL_ASSIGN_OR_RETURN(bd.name, ExpectIdent("bin name"));
    if (Match(TokenKind::kLBracket)) {
      if (Match(TokenKind::kRBracket)) {
        is_array = true;
      } else {
        is_fixed_array = true;
        SVL_ASSIGN_OR_RETURN(bd.fixed_count, ParseExpr());
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      }
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'=' in bin declaration"));

    if (Match(TokenKind::kKwDefault)) {
      if (Check(TokenKind::kKwSequence)) {
        Advance();
        bd.kind = 10;  // BinKind::kDefaultSequence
      } else {
        bd.kind = 3;  // BinKind::kDefault
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return bd;
    }

    if (Check(TokenKind::kLParen)) {
      // Transition bin list: `(a => b => c), (d => e);`
      do {
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in transition bin"));
        std::vector<AstTransStep> seq;
        do {
          SVL_ASSIGN_OR_RETURN(AstTransStep step, ParseTransStep());
          seq.push_back(std::move(step));
        } while (Match(TokenKind::kEqArrow));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' in transition bin"));
        bd.transitions.push_back(std::move(seq));
      } while (Match(TokenKind::kComma));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      if (is_ignore) {
        bd.kind = 8;  // kIgnoreTransition
      } else if (is_illegal) {
        bd.kind = 9;  // kIllegalTransition
      } else if (is_array) {
        bd.kind = 7;  // kTransitionArray
      } else {
        bd.kind = 6;  // kTransition
      }
      return bd;
    }

    SVL_RETURN_IF_ERROR(ParseBinRangeList(bd.ranges));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    if (is_ignore) {
      bd.kind = 4;  // kIgnore
    } else if (is_illegal) {
      bd.kind = 5;  // kIllegal
    } else if (is_array) {
      bd.kind = 1;  // kArray
    } else if (is_fixed_array) {
      bd.kind = 2;  // kFixedArray
    } else {
      bd.kind = 0;  // kExplicit
    }
    return bd;
  }

  Result<AstCoverpointDecl> ParseCoverpointDecl(std::string label, uint32_t& anon_counter) {
    AstCoverpointDecl cp;
    cp.loc = Peek().loc;
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwCoverpoint, "'coverpoint'"));
    SVL_ASSIGN_OR_RETURN(cp.expr, ParseExpr());
    if (label.empty()) {
      if (const auto* id = std::get_if<IdentExpr>(&cp.expr->node); id != nullptr) {
        cp.name = id->name;
      } else if (const auto* mem = std::get_if<MemberExpr>(&cp.expr->node); mem != nullptr) {
        cp.name = mem->member;
      } else {
        cp.name = fmt::format("cp_{}", anon_counter++);
      }
    } else {
      cp.name = std::move(label);
    }
    if (Match(TokenKind::kKwIff)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
      SVL_ASSIGN_OR_RETURN(cp.iff_expr, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    if (Match(TokenKind::kSemicolon)) {
      return cp;
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' or ';' after coverpoint"));
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
          Peek(1).Is(TokenKind::kDot)) {
        SVL_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
        cp.options.push_back(std::move(opt));
      } else if (Check(TokenKind::kIdent) &&
                 (Peek().text == "bins" || Peek().text == "ignore_bins" ||
                  Peek().text == "illegal_bins")) {
        SVL_ASSIGN_OR_RETURN(AstBinDecl bd, ParseBinDecl());
        cp.bins.push_back(std::move(bd));
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            fmt::format("unexpected token '{}' in coverpoint '{}'", Peek().text, cp.name),
            Peek().loc));
      }
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    return cp;
  }

  Result<AstCrossSelectExprPtr> ParseCrossSelectOr() {
    SVL_ASSIGN_OR_RETURN(AstCrossSelectExprPtr lhs, ParseCrossSelectAnd());
    while (Match(TokenKind::kPipePipe)) {
      SVL_ASSIGN_OR_RETURN(AstCrossSelectExprPtr rhs, ParseCrossSelectAnd());
      lhs = std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{
          .node = AstCrossBinOp{.is_or = true, .lhs = std::move(lhs), .rhs = std::move(rhs)}});
    }
    return lhs;
  }

  Result<AstCrossSelectExprPtr> ParseCrossSelectAnd() {
    SVL_ASSIGN_OR_RETURN(AstCrossSelectExprPtr lhs, ParseCrossSelectAtom());
    while (Match(TokenKind::kAmpAmp)) {
      SVL_ASSIGN_OR_RETURN(AstCrossSelectExprPtr rhs, ParseCrossSelectAtom());
      lhs = std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{
          .node = AstCrossBinOp{.is_or = false, .lhs = std::move(lhs), .rhs = std::move(rhs)}});
    }
    return lhs;
  }

  Result<AstCrossSelectExprPtr> ParseCrossSelectAtom() {
    if (Match(TokenKind::kBang)) {
      SVL_ASSIGN_OR_RETURN(AstCrossSelectExprPtr op, ParseCrossSelectAtom());
      return std::make_unique<AstCrossSelectExpr>(
          AstCrossSelectExpr{.node = AstCrossNot{.operand = std::move(op)}});
    }
    if (Match(TokenKind::kLParen)) {
      SVL_ASSIGN_OR_RETURN(AstCrossSelectExprPtr inner, ParseCrossSelectOr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return inner;
    }
    if (Check(TokenKind::kIdent) && Peek().text == "binsof") {
      Advance();  // 'binsof'
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'binsof'"));
      AstCrossBinsof bs;
      SVL_ASSIGN_OR_RETURN(bs.coverpoint, ExpectIdent("coverpoint name in binsof()"));
      if (Match(TokenKind::kDot)) {
        SVL_ASSIGN_OR_RETURN(bs.bin_name, ExpectIdent("bin name in binsof()"));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (Check(TokenKind::kIdent) && Peek().text == "intersect") {
        Advance();  // 'intersect'
        bs.has_intersect = true;
        SVL_RETURN_IF_ERROR(ParseBinRangeList(bs.intersect_ranges));
      }
      return std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{.node = std::move(bs)});
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        fmt::format("expected 'binsof(...)' in cross bin select, got '{}'", Peek().text),
        Peek().loc));
  }

  Result<AstCrossDecl> ParseCrossDecl(std::string label, uint32_t& anon_counter) {
    AstCrossDecl cx;
    cx.loc = Peek().loc;
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwCross, "'cross'"));
    do {
      SVL_ASSIGN_OR_RETURN(std::string cpname, ExpectIdent("coverpoint name in cross"));
      cx.coverpoints.push_back(std::move(cpname));
    } while (Match(TokenKind::kComma));
    cx.name = label.empty() ? fmt::format("cross_{}", anon_counter++) : std::move(label);
    if (Match(TokenKind::kKwIff)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
      SVL_ASSIGN_OR_RETURN(cx.iff_expr, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    if (Match(TokenKind::kSemicolon)) {
      return cx;
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' or ';' after cross"));
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
          Peek(1).Is(TokenKind::kDot)) {
        SVL_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
        cx.options.push_back(std::move(opt));
      } else if (Check(TokenKind::kIdent) &&
                 (Peek().text == "bins" || Peek().text == "ignore_bins" ||
                  Peek().text == "illegal_bins")) {
        AstCrossBinDecl cbd;
        cbd.loc = Peek().loc;
        const std::string kw = Advance().text;
        cbd.kind = (kw == "ignore_bins") ? 4 : ((kw == "illegal_bins") ? 5 : 0);
        SVL_ASSIGN_OR_RETURN(cbd.name, ExpectIdent("cross bin name"));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
        SVL_ASSIGN_OR_RETURN(cbd.select, ParseCrossSelectOr());
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
        cx.bins.push_back(std::move(cbd));
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            fmt::format("unexpected token '{}' in cross '{}'", Peek().text, cx.name), Peek().loc));
      }
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    return cx;
  }

  Status ParseModportDecl(std::vector<ModuleItem>& items) {
    const Token kw = Advance();  // 'modport'
    do {
      ModportDecl mp;
      mp.loc = kw.loc;
      SVL_ASSIGN_OR_RETURN(mp.name, ExpectIdent("modport name"));
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      PortDir sticky = PortDir::kInput;
      while (!AtEof() && !Check(TokenKind::kRParen)) {
        if (IsDirectionToken(Peek().kind)) {
          sticky = TokenToPortDir(Advance().kind);
        } else if (Match(TokenKind::kKwClocking)) {
          sticky = PortDir::kNone;
        }
        SVL_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("modport signal"));
        mp.ports.push_back(ModportPort{.dir = sticky, .name = std::move(pname)});
        if (!Match(TokenKind::kComma)) {
          break;
        }
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      items.push_back(ModuleItem{.node = std::move(mp), .loc = kw.loc});
    } while (Match(TokenKind::kComma));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  Status ParseClockingDecl(std::vector<ModuleItem>& items) {
    const SourceLoc loc = Peek().loc;
    (void)Match(TokenKind::kKwDefault);
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwClocking, "'clocking'"));

    ClockingDecl cb;
    cb.loc = loc;
    if (Check(TokenKind::kIdent)) {
      cb.name = Advance().text;
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kAt, "'@'"));
    SVL_ASSIGN_OR_RETURN(cb.event, ParseEventControl());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

    while (!AtEof() && !Check(TokenKind::kKwEndclocking)) {
      if (Match(TokenKind::kKwDefault)) {
        while (!AtEof() && !Check(TokenKind::kSemicolon)) {
          if (Match(TokenKind::kKwInput)) {
            if (Match(TokenKind::kHash)) {
              cb.default_input_skew = Advance().text;
            }
          } else if (Match(TokenKind::kKwOutput)) {
            if (Match(TokenKind::kHash)) {
              cb.default_output_skew = Advance().text;
            }
          } else {
            Advance();
          }
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
        continue;
      }
      if (IsDirectionToken(Peek().kind)) {
        const PortDir dir = TokenToPortDir(Advance().kind);
        std::string skew;
        if (Match(TokenKind::kHash)) {
          skew = "#" + Advance().text;
        }
        do {
          SVL_ASSIGN_OR_RETURN(std::string sname, ExpectIdent("clocking signal"));
          cb.signals.push_back(
              ClockingSignalDecl{.dir = dir, .skew_text = skew, .name = std::move(sname)});
        } while (Match(TokenKind::kComma));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
        continue;
      }
      Advance();
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEndclocking, "'endclocking'"));
    ConsumeOptionalEndLabel();
    items.push_back(ModuleItem{.node = std::move(cb), .loc = loc});
    return OkStatus();
  }

  Status ParseContinuousAssign(std::vector<ModuleItem>& items) {
    const Token kw = Advance();  // 'assign'
    ExprPtr delay;
    if (Match(TokenKind::kHash)) {
      SVL_ASSIGN_OR_RETURN(delay, ParseDelayExpr());
    }
    do {
      SVL_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
      SVL_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
      items.push_back(ModuleItem{
          .node = ContinuousAssignDecl{.lhs = std::move(lhs),
                                       .rhs = std::move(rhs),
                                       .delay = std::move(delay),
                                       .loc = kw.loc},
          .loc = kw.loc,
      });
    } while (Match(TokenKind::kComma));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  Status ParseProcessDecl(std::vector<ModuleItem>& items) {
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
    SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    items.push_back(ModuleItem{
        .node = ProcessDecl{.kind = kind, .body = std::move(body), .loc = kw.loc},
        .loc = kw.loc,
    });
    return OkStatus();
  }

  Status ParseGateInstDecl(std::vector<ModuleItem>& items) {
    const Token kw = Advance();
    const GateKind gk = TokenToGateKind(kw.kind);
    // Optional delay `#(...)`
    if (Match(TokenKind::kHash)) {
      SVL_ASSIGN_OR_RETURN(ExprPtr ignored_delay, ParseDelayExpr());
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
        SVL_ASSIGN_OR_RETURN(RangeDim r, ParseSingleDim());
        g.array_range = std::move(r);
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      if (!Check(TokenKind::kRParen)) {
        do {
          SVL_ASSIGN_OR_RETURN(ExprPtr term, ParseExpr());
          g.terminals.push_back(std::move(term));
        } while (Match(TokenKind::kComma));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      items.push_back(ModuleItem{.node = std::move(g), .loc = kw.loc});
    } while (Match(TokenKind::kComma));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  Status ParseGenvarDecl(std::vector<ModuleItem>& items) {
    const Token kw = Advance();
    GenvarDecl gv;
    gv.loc = kw.loc;
    do {
      SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("genvar name"));
      gv.names.push_back(std::move(name));
    } while (Match(TokenKind::kComma));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    items.push_back(ModuleItem{.node = std::move(gv), .loc = kw.loc});
    return OkStatus();
  }

  Status ParseGenerateBlockItems(std::vector<ModuleItem>& out, std::string& label) {
    if (Match(TokenKind::kKwBegin)) {
      if (Match(TokenKind::kColon)) {
        SVL_ASSIGN_OR_RETURN(label, ExpectIdent("generate block label"));
      }
      while (!AtEof() && !Check(TokenKind::kKwEnd)) {
        if (Match(TokenKind::kSemicolon)) {
          continue;
        }
        SVL_RETURN_IF_ERROR(ParseModuleItem(out));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kKwEnd, "'end'"));
      ConsumeOptionalEndLabel();
      return OkStatus();
    }
    return ParseModuleItem(out);
  }

  Status ParseGenerateIf(std::vector<ModuleItem>& items) {
    const Token kw = Advance();  // 'if'
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SVL_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));

    GenerateIfDecl gif;
    gif.cond = std::move(cond);
    gif.loc = kw.loc;
    SVL_RETURN_IF_ERROR(ParseGenerateBlockItems(gif.then_items, gif.then_label));
    if (Match(TokenKind::kKwElse)) {
      SVL_RETURN_IF_ERROR(ParseGenerateBlockItems(gif.else_items, gif.else_label));
    }
    items.push_back(ModuleItem{.node = std::move(gif), .loc = kw.loc});
    return OkStatus();
  }

  Status ParseGenerateFor(std::vector<ModuleItem>& items) {
    const Token kw = Advance();  // 'for'
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    (void)Match(TokenKind::kKwGenvar);

    GenerateForDecl gfor;
    gfor.loc = kw.loc;
    SVL_ASSIGN_OR_RETURN(gfor.var_name, ExpectIdent("generate loop variable"));
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
    SVL_ASSIGN_OR_RETURN(gfor.init_expr, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    SVL_ASSIGN_OR_RETURN(gfor.cond_expr, ParseExpr());
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

    // Step expression: `i = i + 1` or `i++` or `i += 1`.
    SVL_ASSIGN_OR_RETURN(ExprPtr step_lhs, ParseExpr());
    if (Match(TokenKind::kAssign)) {
      SVL_ASSIGN_OR_RETURN(gfor.step_expr, ParseExpr());
    } else if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
      Advance();
      SVL_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
      gfor.step_expr = std::make_unique<Expr>(Expr{
          .node = BinaryExpr{.op = *cop, .lhs = std::move(step_lhs), .rhs = std::move(rhs)},
          .loc = kw.loc,
      });
    } else {
      gfor.step_expr = std::move(step_lhs);
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SVL_RETURN_IF_ERROR(ParseGenerateBlockItems(gfor.body_items, gfor.block_label));
    items.push_back(ModuleItem{.node = std::move(gfor), .loc = kw.loc});
    return OkStatus();
  }

  Status ParseModuleInstDecl(std::vector<ModuleItem>& items) {
    const SourceLoc loc = Peek().loc;
    SVL_ASSIGN_OR_RETURN(std::string mod_type, ExpectIdent("module type"));

    std::vector<NamedConn> param_overrides;
    if (Match(TokenKind::kHash)) {
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      if (!Check(TokenKind::kRParen)) {
        SVL_RETURN_IF_ERROR(ParseConnList(param_overrides));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }

    do {
      ModuleInstDecl inst;
      inst.module_type = mod_type;
      inst.loc = loc;
      // Copy parameter overrides for each comma-separated instance.
      // (For the common single-instance case we move directly.)
      SVL_ASSIGN_OR_RETURN(inst.inst_name, ExpectIdent("instance name"));
      if (Check(TokenKind::kLBracket)) {
        SVL_ASSIGN_OR_RETURN(RangeDim r, ParseSingleDim());
        inst.array_range = std::move(r);
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      if (!Check(TokenKind::kRParen)) {
        SVL_RETURN_IF_ERROR(ParseConnList(inst.port_conns));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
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

    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  Status ParseConnList(std::vector<NamedConn>& out) {
    while (!AtEof() && !Check(TokenKind::kRParen)) {
      if (Match(TokenKind::kDotStar)) {
        out.push_back(NamedConn{.is_wildcard = true, .port_name = {}, .expr = nullptr});
      } else if (Match(TokenKind::kDot)) {
        SVL_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("named port/parameter"));
        ExprPtr expr;
        if (Match(TokenKind::kLParen)) {
          if (!Check(TokenKind::kRParen)) {
            SVL_ASSIGN_OR_RETURN(expr, ParseExpr());
          }
          SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        }
        out.push_back(NamedConn{
            .is_wildcard = false, .port_name = std::move(pname), .expr = std::move(expr)});
      } else {
        SVL_ASSIGN_OR_RETURN(ExprPtr expr, ParseExpr());
        out.push_back(NamedConn{.is_wildcard = false, .port_name = {}, .expr = std::move(expr)});
      }
      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    return OkStatus();
  }

  // ===========================================================================
  // Data Types & Variable Declarations
  // ===========================================================================

  Status ParseVarDeclListInto(std::vector<ModuleItem>& items) {
    std::vector<VarDecl> decls;
    SVL_RETURN_IF_ERROR(ParseLocalVarDeclList(decls));
    for (VarDecl& d : decls) {
      const SourceLoc loc = d.loc;
      items.push_back(ModuleItem{.node = std::move(d), .loc = loc});
    }
    return OkStatus();
  }

  Status ParseLocalVarDeclList(std::vector<VarDecl>& out) {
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

    SVL_ASSIGN_OR_RETURN(DataType base_type, ParseDataType());

    do {
      const SourceLoc loc = Peek().loc;
      SVL_ASSIGN_OR_RETURN(std::string name, ExpectIdent("variable/net name"));
      VarDecl v;
      v.type = CloneDataType(base_type);
      v.name = std::move(name);
      v.is_static = is_static;
      v.is_automatic = is_automatic;
      v.is_const = is_const;
      v.loc = loc;
      SVL_RETURN_IF_ERROR(ParseUnpackedDims(v.unpacked_dims));
      if (Match(TokenKind::kAssign)) {
        SVL_ASSIGN_OR_RETURN(v.init, ParseExpr());
      }
      out.push_back(std::move(v));
    } while (Match(TokenKind::kComma));

    SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  Result<DataType> ParseDataType() {
    DataType dt;
    dt.loc = Peek().loc;

    // Optional `var` keyword (`var logic [7:0] x;`).
    (void)Match(TokenKind::kKwVar);

    // Optional net kind (`wire`, `tri`, `tri0`, `tri1`, ...).
    if (IsNetKindToken(Peek().kind)) {
      dt.net_kind = TokenToNetKind(Advance().kind);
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
      SVL_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
      return dt;
    }

    // `virtual [interface] if_name[.modport]`
    if (Match(TokenKind::kKwVirtual)) {
      (void)Match(TokenKind::kKwInterface);
      dt.kind = BaseTypeKind::kVirtualInterface;
      SVL_ASSIGN_OR_RETURN(dt.type_name, ExpectIdent("virtual interface type"));
      if (Match(TokenKind::kDot)) {
        SVL_ASSIGN_OR_RETURN(dt.modport_name, ExpectIdent("modport name"));
      }
      return dt;
    }

    // `struct [packed] [signed|unsigned] { ... }`
    if (Match(TokenKind::kKwStruct) || Match(TokenKind::kKwUnion)) {
      (void)Match(TokenKind::kKwPacked);
      dt.kind = BaseTypeKind::kStructPacked;
      ParseOptionalSigning(dt);
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{'"));
      while (!AtEof() && !Check(TokenKind::kRBrace)) {
        SVL_ASSIGN_OR_RETURN(DataType ftype, ParseDataType());
        do {
          const SourceLoc floc = Peek().loc;
          SVL_ASSIGN_OR_RETURN(std::string fname, ExpectIdent("struct field name"));
          dt.struct_fields.push_back(StructFieldDecl{
              .type = std::make_unique<DataType>(CloneDataType(ftype)),
              .name = std::move(fname),
              .loc = floc,
          });
        } while (Match(TokenKind::kComma));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      SVL_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
      return dt;
    }

    // `enum [base_type] { A = 0, B, C }`
    if (Match(TokenKind::kKwEnum)) {
      dt.kind = BaseTypeKind::kEnum;
      if (!Check(TokenKind::kLBrace)) {
        SVL_ASSIGN_OR_RETURN(DataType eb, ParseDataType());
        dt.enum_base = std::make_unique<DataType>(std::move(eb));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{'"));
      while (!AtEof() && !Check(TokenKind::kRBrace)) {
        const SourceLoc eloc = Peek().loc;
        SVL_ASSIGN_OR_RETURN(std::string ename, ExpectIdent("enum member name"));
        ExprPtr val;
        if (Match(TokenKind::kAssign)) {
          SVL_ASSIGN_OR_RETURN(val, ParseExpr());
        }
        dt.enum_members.push_back(
            EnumMemberDecl{.name = std::move(ename), .value = std::move(val), .loc = eloc});
        if (!Match(TokenKind::kComma)) {
          break;
        }
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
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
          SVL_ASSIGN_OR_RETURN(dt.type_name, ExpectIdent("scoped type name"));
        } else {
          dt.type_name = std::move(first);
        }
        // Optional parameterized class/mailbox type args `#(T, N)`.
        if (Match(TokenKind::kHash)) {
          SVL_RETURN_IF_ERROR(ParseClassParamArgs(dt.class_param_args));
        }
        // Optional interface modport `bus_if.master`.
        if (Match(TokenKind::kDot)) {
          SVL_ASSIGN_OR_RETURN(dt.modport_name, ExpectIdent("modport name"));
        }
        break;
      }
      default:
        return std::unexpected(Error::Make(ErrorCode::kCompile,
                                           fmt::format("expected data type, got '{}'", Peek().text),
                                           Peek().loc));
    }

    ParseOptionalSigning(dt);
    SVL_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
    return dt;
  }

  void ParseOptionalSigning(DataType& dt) noexcept {
    if (Match(TokenKind::kKwSigned)) {
      dt.is_signed = true;
    } else if (Match(TokenKind::kKwUnsigned)) {
      dt.is_signed = false;
      dt.explicit_unsigned = true;
    }
  }

  Status ParsePackedDims(std::vector<RangeDim>& dims) {
    while (Check(TokenKind::kLBracket)) {
      SVL_ASSIGN_OR_RETURN(RangeDim d, ParseSingleDim());
      dims.push_back(std::move(d));
    }
    return OkStatus();
  }

  Status ParseUnpackedDims(std::vector<RangeDim>& dims) {
    while (Check(TokenKind::kLBracket)) {
      SVL_ASSIGN_OR_RETURN(RangeDim d, ParseSingleDim());
      dims.push_back(std::move(d));
    }
    return OkStatus();
  }

  Result<RangeDim> ParseSingleDim() {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBracket, "'['"));
    RangeDim d;
    if (Match(TokenKind::kRBracket)) {
      d.kind = RangeDim::Kind::kDynamic;
      return d;
    }
    if (Match(TokenKind::kDollar)) {
      d.kind = RangeDim::Kind::kQueue;
      if (Match(TokenKind::kColon)) {
        SVL_ASSIGN_OR_RETURN(d.msb, ParseExpr());
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      return d;
    }
    if (Match(TokenKind::kStar)) {
      d.kind = RangeDim::Kind::kAssociative;
      d.assoc_key_type = "*";
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      return d;
    }
    // Associative array keyed by built-in type (`[int]`, `[string]`, `[logic [7:0]]`).
    if (IsBuiltinTypeStart(Peek().kind)) {
      SVL_ASSIGN_OR_RETURN(DataType kt, ParseDataType());
      d.kind = RangeDim::Kind::kAssociative;
      d.assoc_key_type = (kt.kind == BaseTypeKind::kString) ? "string" : "int";
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      return d;
    }

    SVL_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
    if (Match(TokenKind::kColon)) {
      d.kind = RangeDim::Kind::kRange;
      d.msb = std::move(first);
      SVL_ASSIGN_OR_RETURN(d.lsb, ParseExpr());
    } else {
      d.kind = RangeDim::Kind::kSize;
      d.msb = std::move(first);
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    return d;
  }

  // ===========================================================================
  // Statements (IEEE 1800-2023 §9, §10, §12)
  // ===========================================================================

  Result<StmtPtr> ParseStmt() {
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
      return std::make_unique<Stmt>(
          Stmt{.node = CycleDelayStmt{.cycles = std::move(cycles), .body = std::move(body)},
               .loc = loc});
    }

    // `@(event) stmt` or `@* stmt`
    if (Match(TokenKind::kAt)) {
      SVL_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
      SVL_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
      return std::make_unique<Stmt>(Stmt{
          .node = EventCtrlStmt{.control = std::move(ev), .body = std::move(body)}, .loc = loc});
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

  Result<StmtPtr> ParseForStmt(SourceLoc loc) {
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

  Result<StmtPtr> ParseAssignOrExprStmt(SourceLoc loc, bool expect_semi) {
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

  Result<EventControl> ParseEventControl() {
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

  Result<ExprPtr> ParseDelayExpr() {
    if (Match(TokenKind::kLParen)) {
      SVL_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return e;
    }
    return ParsePrimaryAndPostfix();
  }

  // ===========================================================================
  // Expressions — IEEE 1800-2023 Table 11-2 Pratt Precedence Climbing
  // ===========================================================================

  Result<ExprPtr> ParseExpr() { return ParseExprPrec(0); }

  Result<ExprPtr> ParseExprPrec(int min_prec) {
    SVL_ASSIGN_OR_RETURN(ExprPtr lhs, ParseUnary());

    while (!AtEof()) {
      // Logical implication `a -> b` and equivalence `a <-> b` (precedence 0, right-associative).
      if (min_prec <= 0 && ((Check(TokenKind::kArrow) && !Peek(1).Is(TokenKind::kLBrace)) ||
                            Check(TokenKind::kEquiv))) {
        const Token op_tok = Advance();
        const BinaryOp bop = op_tok.Is(TokenKind::kArrow) ? BinaryOp::kImplies : BinaryOp::kIff;
        SVL_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExprPrec(0));
        lhs = std::make_unique<Expr>(Expr{
            .node = BinaryExpr{.op = bop, .lhs = std::move(lhs), .rhs = std::move(rhs)},
            .loc = op_tok.loc,
        });
        continue;
      }

      // Ternary `cond ? then : else` (precedence 1, right-associative).
      if (min_prec <= 1 && Match(TokenKind::kQuestion)) {
        const SourceLoc loc = tokens_[pos_ - 1].loc;
        SVL_ASSIGN_OR_RETURN(ExprPtr then_e, ParseExpr());
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in ternary expression"));
        SVL_ASSIGN_OR_RETURN(ExprPtr else_e, ParseExprPrec(1));
        lhs = std::make_unique<Expr>(Expr{
            .node = TernaryExpr{.cond = std::move(lhs),
                                .then_expr = std::move(then_e),
                                .else_expr = std::move(else_e)},
            .loc = loc,
        });
        continue;
      }

      // `expr inside { a, [lo:hi], [v +:- tol], [v +:% pct], b }` (precedence 8).
      if (min_prec <= 8 && Match(TokenKind::kKwInside)) {
        const SourceLoc loc = tokens_[pos_ - 1].loc;
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'inside'"));
        InsideExpr ie;
        ie.value = std::move(lhs);
        while (!AtEof() && !Check(TokenKind::kRBrace)) {
          if (Match(TokenKind::kLBracket)) {
            SVL_ASSIGN_OR_RETURN(ExprPtr lo, ParseExpr());
            bool tol_pm = false;
            bool tol_pct = false;
            if (Match(TokenKind::kPlusColonMinus)) {
              tol_pm = true;
            } else if (Match(TokenKind::kPlusColonPct)) {
              tol_pct = true;
            } else {
              SVL_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
            }
            SVL_ASSIGN_OR_RETURN(ExprPtr hi, ParseExpr());
            SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
            ie.ranges.push_back(InsideRange{.low = std::move(lo),
                                            .high = std::move(hi),
                                            .is_tol_plus_minus = tol_pm,
                                            .is_tol_plus_pct = tol_pct});
          } else {
            SVL_ASSIGN_OR_RETURN(ExprPtr v, ParseExpr());
            ie.ranges.push_back(InsideRange{.low = std::move(v), .high = nullptr});
          }
          if (!Match(TokenKind::kComma)) {
            break;
          }
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
        lhs = std::make_unique<Expr>(Expr{.node = std::move(ie), .loc = loc});
        continue;
      }

      const auto info = LookupInfix(Peek().kind);
      if (!info.has_value() || info->prec < min_prec) {
        break;
      }
      const SourceLoc loc = Advance().loc;
      SVL_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExprPrec(info->prec + 1));
      lhs = std::make_unique<Expr>(Expr{
          .node = BinaryExpr{.op = info->op, .lhs = std::move(lhs), .rhs = std::move(rhs)},
          .loc = loc,
      });
    }
    return lhs;
  }

  Result<ExprPtr> ParseUnary() {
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
      SVL_ASSIGN_OR_RETURN(ExprPtr operand, ParseUnary());
      return std::make_unique<Expr>(
          Expr{.node = UnaryExpr{.op = *uop, .operand = std::move(operand)}, .loc = loc});
    }
    return ParsePrimaryAndPostfix();
  }

  Result<ExprPtr> ParsePrimaryAndPostfix() {
    SVL_ASSIGN_OR_RETURN(ExprPtr expr, ParsePrimary());

    while (!AtEof()) {
      const SourceLoc loc = Peek().loc;
      // Member access `.field` (including `super.new(...)` and `obj.randomize with { ... }`)
      if (Match(TokenKind::kDot)) {
        std::string mem;
        if (Match(TokenKind::kKwNew)) {
          mem = "new";
        } else {
          SVL_ASSIGN_OR_RETURN(mem, ExpectIdent("member name"));
        }
        expr = std::make_unique<Expr>(Expr{
            .node = MemberExpr{.base = std::move(expr), .member = std::move(mem)}, .loc = loc});
        if (const auto* m = std::get_if<MemberExpr>(&expr->node);
            m != nullptr && m->member == "randomize" && Check(TokenKind::kKwWith)) {
          if (!features_.enable_crv) {
            return std::unexpected(Error::Make(
                ErrorCode::kUnsupportedConstruct,
                "'randomize with' requires CRV support (disabled in --sim-only mode or built with "
                "SVL_ENABLE_CRAVE=OFF)",
                loc));
          }
          Advance();  // 'with'
          if (Check(TokenKind::kLParen)) {
            SVL_RETURN_IF_ERROR(SkipBalancedParens());
          }
          CallExpr call;
          call.callee = std::move(expr);
          call.has_with_clause = true;
          SVL_RETURN_IF_ERROR(ParseConstraintBlockItems(call.with_constraints));
          expr = std::make_unique<Expr>(Expr{.node = std::move(call), .loc = loc});
        }
        continue;
      }
      // Index / slice `[i]`, `[hi:lo]`, `[base+:w]`, `[base-:w]`
      // (leave `[*`, `[->`, `[=` for transition-bin repetition operators).
      if (Check(TokenKind::kLBracket) && !Peek(1).Is(TokenKind::kStar) &&
          !Peek(1).Is(TokenKind::kArrow) && !Peek(1).Is(TokenKind::kAssign)) {
        Advance();
        SVL_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
        if (Match(TokenKind::kColon)) {
          SVL_ASSIGN_OR_RETURN(ExprPtr second, ParseExpr());
          SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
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
          SVL_ASSIGN_OR_RETURN(ExprPtr width, ParseExpr());
          SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
          expr = std::make_unique<Expr>(Expr{
              .node = SliceExpr{.base = std::move(expr),
                                .kind = sk,
                                .lhs = std::move(first),
                                .rhs = std::move(width)},
              .loc = loc,
          });
        } else {
          SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
          expr = std::make_unique<Expr>(Expr{
              .node = IndexExpr{.base = std::move(expr), .index = std::move(first)}, .loc = loc});
        }
        continue;
      }
      // Function / method / system call `(args...)` (+ optional `with { ... }` on `randomize()`)
      if (Match(TokenKind::kLParen)) {
        CallExpr call;
        call.callee = std::move(expr);
        if (!Check(TokenKind::kRParen)) {
          do {
            SVL_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
            call.args.push_back(std::move(arg));
          } while (Match(TokenKind::kComma));
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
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
              "SVL_ENABLE_CRAVE=OFF)",
              loc));
        }
        if (is_randomize_call && Match(TokenKind::kKwWith)) {
          if (Check(TokenKind::kLParen)) {
            SVL_RETURN_IF_ERROR(SkipBalancedParens());
          }
          call.has_with_clause = true;
          SVL_RETURN_IF_ERROR(ParseConstraintBlockItems(call.with_constraints));
        }
        expr = std::make_unique<Expr>(Expr{.node = std::move(call), .loc = loc});
        continue;
      }
      // Width/type cast `expr'(operand)` (e.g. `8'(x)` or `pkt_t'(raw)`).
      if (Match(TokenKind::kTick)) {
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in cast"));
        SVL_ASSIGN_OR_RETURN(ExprPtr operand, ParseExpr());
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        if (const auto* id = std::get_if<IdentExpr>(&expr->node); id != nullptr) {
          expr = std::make_unique<Expr>(Expr{
              .node = CastExpr{.target_type = id->name,
                               .width_expr = nullptr,
                               .operand = std::move(operand)},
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
        expr = std::make_unique<Expr>(Expr{
            .node = UnaryExpr{.op = UnaryOp::kPostInc, .operand = std::move(expr)}, .loc = loc});
        continue;
      }
      if (Match(TokenKind::kMinusMinus)) {
        expr = std::make_unique<Expr>(Expr{
            .node = UnaryExpr{.op = UnaryOp::kPostDec, .operand = std::move(expr)}, .loc = loc});
        continue;
      }
      break;
    }
    return expr;
  }

  Result<ExprPtr> ParsePrimary() {
    const Token& t = Peek();
    const SourceLoc loc = t.loc;

    if (t.Is(TokenKind::kIntLiteral)) {
      Advance();
      return std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = t.text}, .loc = loc});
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

    // `new(...)` or `new[size]`
    if (Match(TokenKind::kKwNew)) {
      NewExpr ne;
      if (Match(TokenKind::kLBracket)) {
        SVL_ASSIGN_OR_RETURN(ne.array_size, ParseExpr());
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      }
      if (Match(TokenKind::kLParen)) {
        if (!Check(TokenKind::kRParen)) {
          do {
            SVL_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
            ne.args.push_back(std::move(arg));
          } while (Match(TokenKind::kComma));
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      }
      return std::make_unique<Expr>(Expr{.node = std::move(ne), .loc = loc});
    }

    // Keyword type cast: `signed'(x)`, `unsigned'(x)`, `int'(x)`, `logic'(x)`, `void'(x)`, ...
    if ((IsBuiltinTypeStart(t.kind) || t.Is(TokenKind::kKwSigned) ||
         t.Is(TokenKind::kKwUnsigned)) &&
        Peek(1).Is(TokenKind::kTick)) {
      std::string tname = Advance().text;
      Advance();  // '\''
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in type cast"));
      SVL_ASSIGN_OR_RETURN(ExprPtr op, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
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

    // Simple or package-scoped identifier (`foo`, `math_pkg::pkg_parity`)
    if (t.Is(TokenKind::kIdent)) {
      std::string name = Advance().text;
      if (Match(TokenKind::kDoubleColon)) {
        SVL_ASSIGN_OR_RETURN(std::string sym, ExpectIdent("scoped identifier"));
        return std::make_unique<Expr>(
            Expr{.node = IdentExpr{.package_scope = std::move(name), .name = std::move(sym)},
                 .loc = loc});
      }
      return std::make_unique<Expr>(
          Expr{.node = IdentExpr{.package_scope = {}, .name = std::move(name)}, .loc = loc});
    }

    // Parenthesized expression `(expr)`
    if (Match(TokenKind::kLParen)) {
      SVL_ASSIGN_OR_RETURN(ExprPtr inner, ParseExpr());
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return inner;
    }

    // Assignment pattern `'{a, b}` or `'{tag: 4'h5, default: '0}`
    if (Match(TokenKind::kTickLBrace)) {
      AssignPatternExpr pat;
      if (!Check(TokenKind::kRBrace)) {
        do {
          if (Match(TokenKind::kKwDefault)) {
            SVL_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' after 'default'"));
            SVL_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
            pat.items.push_back(PatternItem{.key = "default", .value = std::move(val)});
          } else if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
            std::string key = Advance().text;
            Advance();  // ':'
            SVL_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
            pat.items.push_back(PatternItem{.key = std::move(key), .value = std::move(val)});
          } else {
            SVL_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
            pat.items.push_back(PatternItem{.key = std::nullopt, .value = std::move(val)});
          }
        } while (Match(TokenKind::kComma));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      return std::make_unique<Expr>(Expr{.node = std::move(pat), .loc = loc});
    }

    // Concatenation `{a, b}` or replication `{N{a, b}}`
    if (Match(TokenKind::kLBrace)) {
      if (Match(TokenKind::kRBrace)) {
        return std::make_unique<Expr>(Expr{.node = ConcatExpr{}, .loc = loc});
      }
      SVL_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
      if (Match(TokenKind::kLBrace)) {
        ReplicateExpr rep;
        rep.count = std::move(first);
        if (!Check(TokenKind::kRBrace)) {
          do {
            SVL_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
            rep.elements.push_back(std::move(elem));
          } while (Match(TokenKind::kComma));
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
        return std::make_unique<Expr>(Expr{.node = std::move(rep), .loc = loc});
      }
      ConcatExpr cat;
      cat.elements.push_back(std::move(first));
      while (Match(TokenKind::kComma)) {
        SVL_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
        cat.elements.push_back(std::move(elem));
      }
      SVL_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      return std::make_unique<Expr>(Expr{.node = std::move(cat), .loc = loc});
    }

    return std::unexpected(Error::Make(
        ErrorCode::kCompile, fmt::format("expected expression, got '{}'", t.text), t.loc));
  }

  // ===========================================================================
  // Lookahead Disambiguators & Utilities
  // ===========================================================================

  /// Returns true if tokens at `pos_` match `<TypeName> [:: <Type>] [#(...)] [.<mp>] <Ident>`
  /// where `<Ident>` is the variable/port name.
  [[nodiscard]] bool IsNamedTypeBeforeIdent() const noexcept {
    if (!Peek(0).Is(TokenKind::kIdent)) {
      return false;
    }
    size_t i = 1;
    if (Peek(i).Is(TokenKind::kDoubleColon) && Peek(i + 1).Is(TokenKind::kIdent)) {
      i += 2;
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
    }
    if (Peek(i).Is(TokenKind::kDot) && Peek(i + 1).Is(TokenKind::kIdent)) {
      i += 2;
    }
    return Peek(i).Is(TokenKind::kIdent);
  }

  [[nodiscard]] bool IsDataTypeAheadForParam() const noexcept {
    if (IsBuiltinTypeStart(Peek(0).kind)) {
      return true;
    }
    return IsNamedTypeBeforeIdent();
  }

  [[nodiscard]] bool LooksLikeLocalVarDecl() const noexcept {
    const TokenKind k = Peek(0).kind;
    if (k == TokenKind::kKwStatic || k == TokenKind::kKwAutomatic || k == TokenKind::kKwConst ||
        IsBuiltinTypeStart(k)) {
      // Distinguish `int'(x)` cast expression from `int x;` declaration.
      return !Peek(1).Is(TokenKind::kTick);
    }
    return IsNamedTypeBeforeIdent();
  }

  /// Disambiguates `ModType [#(...)] inst_name [[range]] (` from `TypeName var_name [= ...];`.
  [[nodiscard]] bool LooksLikeModuleInst() const noexcept {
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

  Status ParseClassParamArgs(std::vector<ClassParamArg>& out) {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    while (!AtEof() && !Check(TokenKind::kRParen)) {
      ClassParamArg arg;
      if (Match(TokenKind::kDot)) {
        SVL_ASSIGN_OR_RETURN(arg.param_name, ExpectIdent("parameter name"));
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
        if (!Check(TokenKind::kRParen)) {
          if (IsBuiltinTypeStart(Peek().kind) ||
              (Peek().Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kHash))) {
            arg.is_type = true;
            SVL_ASSIGN_OR_RETURN(DataType tv, ParseDataType());
            arg.type_val = std::make_unique<DataType>(std::move(tv));
          } else {
            SVL_ASSIGN_OR_RETURN(arg.expr_val, ParseExpr());
          }
        }
        SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      } else {
        if (IsBuiltinTypeStart(Peek().kind) ||
            (Peek().Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kHash))) {
          arg.is_type = true;
          SVL_ASSIGN_OR_RETURN(DataType tv, ParseDataType());
          arg.type_val = std::make_unique<DataType>(std::move(tv));
        } else {
          SVL_ASSIGN_OR_RETURN(arg.expr_val, ParseExpr());
        }
      }
      out.push_back(std::move(arg));
      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return OkStatus();
  }

  Status SkipBalancedParens() {
    SVL_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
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

  static ExprPtr CloneExprSimple(const Expr* e) {
    if (e == nullptr) {
      return nullptr;
    }
    return std::visit(
        [&](const auto& node) -> ExprPtr {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IntLiteralExpr> || std::is_same_v<T, RealLiteralExpr> ||
                        std::is_same_v<T, TimeLiteralExpr> ||
                        std::is_same_v<T, StringLiteralExpr> || std::is_same_v<T, DollarExpr> ||
                        std::is_same_v<T, NullExpr> || std::is_same_v<T, ThisExpr> ||
                        std::is_same_v<T, SuperExpr> || std::is_same_v<T, IdentExpr>) {
            return std::make_unique<Expr>(Expr{.node = node, .loc = e->loc});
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

  static RangeDim CloneRangeDim(const RangeDim& d) {
    return RangeDim{
        .kind = d.kind,
        .msb = CloneExprSimple(d.msb.get()),
        .lsb = CloneExprSimple(d.lsb.get()),
        .assoc_key_type = d.assoc_key_type,
    };
  }

  static DataType CloneDataType(const DataType& dt) {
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

  std::span<const Token> tokens_;
  size_t pos_ = 0;
  FeatureFlags features_{};
};

}  // namespace

Result<CompilationUnit> ParseTokens(const PreprocessOutput& preprocessed, FeatureFlags features) {
  Parser parser(preprocessed.tokens, features);
  return parser.ParseCompilationUnit(preprocessed.timescale);
}

Result<CompilationUnit> ParseSourceString(SourceManager& sources, std::string virtual_path,
                                          std::string content, PreprocessOptions pp_opts,
                                          FeatureFlags features) {
  const uint32_t fid = sources.AddBuffer(std::move(virtual_path), std::move(content));
  Preprocessor pp(sources, std::move(pp_opts));
  SVL_ASSIGN_OR_RETURN(PreprocessOutput out, pp.PreprocessFiles({fid}));
  return ParseTokens(out, features);
}

}  // namespace svl::lang
