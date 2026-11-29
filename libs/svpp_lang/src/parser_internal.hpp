#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/lang/parser.hpp"

namespace svpp::lang::detail {

bool IsDirectionToken(TokenKind k) noexcept;
PortDir TokenToPortDir(TokenKind k) noexcept;
bool IsNetKindToken(TokenKind k) noexcept;
NetKind TokenToNetKind(TokenKind k) noexcept;
bool IsBuiltinTypeStart(TokenKind k) noexcept;
bool IsGateKindToken(TokenKind k) noexcept;
GateKind TokenToGateKind(TokenKind k) noexcept;
std::optional<BinaryOp> TokenToCompoundOp(TokenKind k) noexcept;

struct InfixInfo {
  int prec = 0;
  BinaryOp op = BinaryOp::kAdd;
};

std::optional<InfixInfo> LookupInfix(TokenKind k) noexcept;

enum class SyncScope : uint8_t {
  kTopLevel,
  kModule,
  kGenerate,
  kPackage,
  kClass,
  kSubprogram,
  kStmtBlock,
  kBraceBlock,
};

class Parser {
 public:
  explicit Parser(std::span<const Token> tokens, FeatureFlags features = {},
                  const SourceManager* sources = nullptr, DiagnosticBag* diags = nullptr)
      : tokens_(tokens), features_(features), sources_(sources), diags_(diags) {}

  Result<CompilationUnit> ParseCompilationUnit(Timescale timescale);

 private:
  [[nodiscard]] bool Recovering() const noexcept { return diags_ != nullptr; }
  void RecordError(const Error& err);
  void Synchronize(SyncScope scope) noexcept;
  [[nodiscard]] bool IsOuterClosingToken(SyncScope scope, TokenKind k) const noexcept;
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

  Result<ExprPtr> ParseExpr() { return ParseExprPrec(0); }

  Result<Token> Expect(TokenKind k, std::string_view what);
  Result<std::string> ExpectIdent(std::string_view context);
  Status CheckUnsupportedGuard() const;
  void ConsumeOptionalEndLabel();
  Result<PackageDecl> ParsePackageDecl();
  Result<ModuleDecl> ParseModuleDecl();
  Result<ModuleDecl> ParseCheckerDecl();
  Status ParseCheckerPortList(std::vector<PortDecl>& out);
  Status ParseParamPortList(std::vector<ParamDecl>& out);
  Status ParsePortList(std::vector<PortDecl>& out);
  Status ParseNonAnsiPortDecl(ModuleDecl& mod);
  Status ParseModuleItem(std::vector<ModuleItem>& items);
  Status ParseSvaSeqSteps(std::vector<SvaSeqStep>& out);
  Status ParseSvaDelayRange(uint32_t& d_min, uint32_t& d_max);
  Status ParseSvaRangeBounds(uint32_t& r_min, uint32_t& r_max);
  Result<SvaSeqExprPtr> ParseSvaSeqExpr();
  Result<SvaSeqExprPtr> ParseSvaSeqOr();
  Result<SvaSeqExprPtr> ParseSvaSeqAnd();
  Result<SvaSeqExprPtr> ParseSvaSeqIntersect();
  Result<SvaSeqExprPtr> ParseSvaSeqWithin();
  Result<SvaSeqExprPtr> ParseSvaSeqThroughout();
  Result<SvaSeqExprPtr> ParseSvaSeqConcat();
  Result<SvaSeqExprPtr> ParseSvaSeqRepeat();
  Result<SvaSeqExprPtr> ParseSvaSeqAtom();
  Result<SvaPropExprPtr> ParseSvaPropExpr();
  Result<SvaPropExprPtr> ParseSvaPropOr();
  Result<SvaPropExprPtr> ParseSvaPropAnd();
  Result<SvaPropExprPtr> ParseSvaPropImpl();
  [[nodiscard]] bool CheckIdentKw(std::string_view kw) const noexcept;
  Result<SvaPropertyExpr> ParseSvaPropertyExpr();
  Status ParseSvaNamedDecl(std::vector<ModuleItem>& items);
  Status ParseConcurrentAssertDecl(std::vector<ModuleItem>& items, std::string label);
  Status ParseParamStmt(std::vector<ModuleItem>& items);
  Status ParseTypedefDecl(std::vector<ModuleItem>& items);
  Status ParseImportDecl(std::vector<ModuleItem>& items);
  Status ParseDpiDecl(std::vector<ModuleItem>& items, bool is_export);
  Result<SubprogramDecl> ParseSubprogramDecl(bool is_virtual, bool is_static, bool is_extern);
  Status ParseSubprogramArgs(std::vector<SubprogramArg>& args);
  Result<ClassDecl> ParseClassDecl();
  Result<ConstraintDecl> ParseConstraintDecl(bool is_static, bool is_extern);
  Status ParseConstraintBlockItems(std::vector<AstConstraintItem>& out);
  Result<AstConstraintItem> ParseConstraintItem();
  Result<CovergroupDecl> ParseCovergroupDecl();
  Result<AstCovOptionAssign> ParseCovOptionAssign();
  Status ParseBinRangeList(std::vector<AstBinRange>& out);
  Result<AstTransStep> ParseTransStep();
  Result<AstBinDecl> ParseBinDecl();
  Result<AstCoverpointDecl> ParseCoverpointDecl(std::string label, uint32_t& anon_counter);
  Result<AstCrossSelectExprPtr> ParseCrossSelectOr();
  Result<AstCrossSelectExprPtr> ParseCrossSelectAnd();
  Result<AstCrossSelectExprPtr> ParseCrossSelectAtom();
  Result<AstCrossDecl> ParseCrossDecl(std::string label, uint32_t& anon_counter);
  Status ParseModportDecl(std::vector<ModuleItem>& items);
  Status ParseClockingDecl(std::vector<ModuleItem>& items);
  [[nodiscard]] bool LooksLikeBindDecl() const noexcept;
  Status ParseBindDecl(std::vector<ModuleItem>& items);
  Status ParseContinuousAssign(std::vector<ModuleItem>& items);
  Status ParseProcessDecl(std::vector<ModuleItem>& items);
  Status ParseGateInstDecl(std::vector<ModuleItem>& items);
  Status ParseGenvarDecl(std::vector<ModuleItem>& items);
  Status ParseGenerateBlockItems(std::vector<ModuleItem>& out, std::string& label);
  Status ParseGenerateIf(std::vector<ModuleItem>& items);
  Status ParseGenerateFor(std::vector<ModuleItem>& items);
  Status ParseModuleInstDecl(std::vector<ModuleItem>& items);
  Status ParseConnList(std::vector<NamedConn>& out);
  Status ParseVarDeclListInto(std::vector<ModuleItem>& items);
  Status ParseLocalVarDeclList(std::vector<VarDecl>& out);
  Result<DataType> ParseDataType();
  void ParseOptionalSigning(DataType& dt) noexcept;
  Status ParsePackedDims(std::vector<RangeDim>& dims);
  Status ParseUnpackedDims(std::vector<RangeDim>& dims);
  Result<RangeDim> ParseSingleDim();
  Result<StmtPtr> ParseStmt();
  Result<StmtPtr> ParseForStmt(SourceLoc loc);
  Result<StmtPtr> ParseAssignOrExprStmt(SourceLoc loc, bool expect_semi);
  Result<EventControl> ParseEventControl();
  Result<ExprPtr> ParseDelayExpr();
  Result<ExprPtr> ParseExprPrec(int min_prec);
  Result<ExprPtr> ParseUnary();
  Result<ExprPtr> ParsePrimaryAndPostfix();
  Result<ExprPtr> ParsePrimary();
  // IEEE 1800 §7.3/§7.12/§11.4.14/§11.9 & UVM 1.2 extensions (`parser_types_ext.cpp`).
  Result<DataType> ParseUnionType();
  Result<ExprPtr> ParseTaggedExpr(SourceLoc loc);
  Result<ExprPtr> ParseMatchesExpr(ExprPtr lhs, SourceLoc loc);
  Result<ExprPtr> ParseStreamExpr(SourceLoc loc);
  Status ParseCallArgList(std::vector<ExprPtr>& args, std::vector<std::string>& arg_names,
                          bool allow_type_arg);
  Status ParseArrayWithClause(CallExpr& call);
  // IEEE 1800 §6.6.7/§6.23/§11.12/§18.16/§18.17 clause extensions (`parser_clauses.cpp`).
  Status ParseNettypeDecl(std::vector<ModuleItem>& items);
  Status ParseLetDecl(std::vector<ModuleItem>& items);
  Result<DataType> ParseTypeOpDataType();
  Result<ExprPtr> ParseTypeOpExpr(SourceLoc loc);
  Result<StmtPtr> ParseRandcaseStmt(SourceLoc loc);
  Result<StmtPtr> ParseRandsequenceStmt(SourceLoc loc);
  Result<std::string> ExpectMemberName();
  Result<TypedefDecl> ParseSingleTypedef();
  [[nodiscard]] bool CanStartTaggedOperand() const noexcept;
  [[nodiscard]] bool IsNamedTypeBeforeIdent() const noexcept;
  [[nodiscard]] bool IsDataTypeAheadForParam() const noexcept;
  [[nodiscard]] bool LooksLikeLocalVarDecl() const noexcept;
  [[nodiscard]] bool LooksLikeModuleInst() const noexcept;
  Status ParseClassParamArgs(std::vector<ClassParamArg>& out);
  Status SkipBalancedParens();
  static ExprPtr CloneExprSimple(const Expr* e);
  static RangeDim CloneRangeDim(const RangeDim& d);
  static DataType CloneDataType(const DataType& dt);

  std::span<const Token> tokens_;
  size_t pos_ = 0;
  FeatureFlags features_{};
  const SourceManager* sources_ = nullptr;
  DiagnosticBag* diags_ = nullptr;
  size_t last_error_pos_ = static_cast<size_t>(-1);
};

}  // namespace svpp::lang::detail
