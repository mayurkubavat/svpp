#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

struct UnitDirectiveInfo;

Status ResolveClassConstants(lang::CompilationUnit& unit, std::span<const lang::Token> tokens);
void NormalizeSequenceEvents(lang::CompilationUnit& unit);

ir::IrUnaryOp ConvertUnaryOp(lang::UnaryOp op) noexcept;
ir::IrBinaryOp ConvertBinaryOp(lang::BinaryOp op) noexcept;
ir::SimGateKind ConvertGateKind(lang::GateKind k) noexcept;
NetKind ConvertNetKind(lang::NetKind nk) noexcept;
NetKind MergeNetKind(NetKind a, NetKind b) noexcept;
Logic4 DefaultInitForType(const lang::ResolvedType& rt);

/// One physical slice backing a child `inout` port (ordered MSB-first).
struct InoutSlice {
  SignalId phys_sig = SignalId::Invalid();
  uint32_t phys_lsb = 0;   ///< 0-based LSB bit offset in `phys_sig`.
  uint32_t child_lsb = 0;  ///< 0-based LSB bit offset in the child port.
  uint32_t width = 1;
};

/// Runtime lowering metadata for a module/interface instance array (`my_if ifs[4](clk);`).
struct InstanceArrayCtx {
  int32_t left = 0;
  int32_t right = 0;
  bool is_interface = false;
  std::vector<size_t> elem_scope_indices;
};

struct ScopeContext {
  ScopeId scope_id = ScopeId::Invalid();
  std::optional<size_t> parent_ctx_idx;
  const lang::ElaboratedInstance* elab = nullptr;
  std::unordered_map<std::string, SignalId> signals;
  std::unordered_map<std::string, ArrayId> arrays;
  std::unordered_map<std::string, lang::ResolvedType> signal_types;
  std::unordered_map<std::string, lang::ResolvedType> array_elem_types;
  /// Non-empty when a child `inout` port is aliased directly to parent physical net slices.
  std::unordered_map<std::string, std::vector<InoutSlice>> inout_aliases;
  /// Child instance name -> ScopeContext index.
  std::unordered_map<std::string, size_t> child_scopes;
  /// Instance array base name -> element scope indices (`ifs` -> `ifs[0..N-1]`).
  std::unordered_map<std::string, InstanceArrayCtx> instance_arrays;
  /// Interface port name -> active `modport` name (from port decl or connection `.modport`).
  std::unordered_map<std::string, std::string> interface_port_modports;
  /// Scope's default clocking block index into `design_.clockings` (for `##N` cycle delays).
  std::optional<uint32_t> default_clocking_idx;
  /// Local or imported subprogram name -> subprogram ID.
  std::unordered_map<std::string, uint32_t> subprograms;
  /// Instance-local classes declared directly inside this module/interface (`class C ...`).
  std::unordered_map<std::string, ClassId> local_classes;
  /// `ref` port names aliased directly to parent signals or arrays (IEEE 1800-2023 §23.3.2.2).
  std::unordered_set<std::string> ref_ports;
};

struct LocalFrameBuilder {
  const lang::SubprogramDecl* subprogram = nullptr;
  bool assignment_forbidden = false;
  bool inside_fork = false;
  std::vector<ir::LocalSlotMeta>* slots = nullptr;
  std::unordered_map<std::string, uint32_t> slot_by_name;
  std::unordered_map<std::string, lang::ResolvedType> type_by_name;
  /// Static locals inside a non-automatic/static subprogram map to real `SignalId`s.
  std::unordered_map<std::string, SignalId> static_signals;
  std::unordered_map<std::string, ArrayId> static_arrays;
  std::unordered_map<std::string, lang::ResolvedType> static_types;
  /// `const ref` formal argument names rejected as write targets (IEEE 1800 §13.5.2).
  std::unordered_set<std::string> const_ref_names;
  /// Active §7.12 `with (...)` iterator name -> local slot holding `item.index`.
  std::unordered_map<std::string, uint32_t> array_with_index_slots;

  uint32_t AddSlot(std::string name, const lang::ResolvedType& rt, Logic4 init,
                   ir::HvlKind hk = ir::HvlKind::kNone, ClassId cid = ClassId::Invalid(),
                   std::optional<uint32_t> enum_id = std::nullopt,
                   std::optional<uint32_t> covergroup_id = std::nullopt) {
    const auto idx = static_cast<uint32_t>(slots->size());
    slots->push_back(ir::LocalSlotMeta{
        .name = name,
        .width = (hk != ir::HvlKind::kNone) ? 64u : rt.width,
        .is_signed = rt.is_signed,
        .four_state = (hk != ir::HvlKind::kNone) ? false : rt.four_state,
        .hvl_kind = hk,
        .class_id = cid,
        .covergroup_id = covergroup_id,
        .enum_id = enum_id,
        .init_val = (hk != ir::HvlKind::kNone) ? Logic4::Zero(64, false) : std::move(init),
    });
    slot_by_name.insert_or_assign(name, idx);
    type_by_name.insert_or_assign(std::move(name), rt);
    return idx;
  }
};

class Lowerer {
 public:
  Lowerer(const lang::SourceManager& sources, const lang::ElaboratedDesign& elab,
          DiagnosticBag* diags = nullptr)
      : sources_(sources), elab_(elab), diags_(diags) {}

  Result<ir::SimDesign> Run(std::span<const lang::ModuleItem> unit_items = {},
                            std::span<const lang::Token> tokens = {},
                            const std::unordered_map<std::string, lang::NetKind>& net_types = {},
                            const UnitDirectiveInfo* directives = nullptr);

 private:
  Status LowerUdpInstance(size_t parent_sidx, size_t child_sidx);
  void LowerGlsSpecifyAndUdps(std::span<const lang::Token> tokens);
  void IndexDelayTokens(std::span<const lang::Token> tokens);
  [[nodiscard]] ir::DelayTuple ExtractDelayTupleAfterLoc(SourceLoc loc, size_t sidx,
                                                         bool stop_at_lparen_non_strength) const;
  Status ResolveSignalBitRef(size_t sidx, const lang::Expr& expr, bool ensure_net,
                             ir::SignalBitRef& out);
  void RegisterDriverStrengthDelay(NetId net, DriverId driver, SignalId direct_sig, ProcessId proc,
                                   ScopeId scope, std::string prim_name,
                                   const lang::DriveStrengthSpec& drive_str, ir::DelayTuple delays,
                                   double scale);
  Status LowerSwitchOrPullInst(size_t sidx, const lang::GateInstDecl& gate);
  Status LowerScopeAliases(size_t sidx);
  void LowerNetStrengthAndDelays();
  void AttachUdpDelaysAndNets();
  [[nodiscard]] bool Recovering() const noexcept { return diags_ != nullptr; }
  void RecordLowerError(const Error& err, DiagnosticCode code = DiagnosticCode::kElabGeneral,
                        uint32_t span_len = 1) const;
  [[nodiscard]] std::vector<std::string> SuggestIdentifier(std::string_view needle,
                                                           std::optional<size_t> sidx,
                                                           const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::vector<std::string> SuggestSubprogram(std::string_view needle,
                                                           std::optional<size_t> sidx,
                                                           const std::string& pkg_ctx) const;
  [[nodiscard]] std::vector<std::string> SuggestParentSignal(std::string_view needle,
                                                             size_t parent_idx) const;
  struct PendingCovergroup {
    uint32_t id = 0;
    const lang::CovergroupDecl* decl = nullptr;
    const lang::ElaboratedInstance* owner_inst = nullptr;
    ClassId owner_class = ClassId::Invalid();
  };

  struct PendingSubprogram {
    uint32_t id = 0;
    std::optional<size_t> scope_idx;  ///< `std::nullopt` for package/class subprogram.
    std::string pkg_name;
    ClassId owner_class = ClassId::Invalid();
    const lang::SubprogramDecl* decl = nullptr;
  };

  struct StructFieldChain {
    const lang::Expr* root_expr = nullptr;
    uint32_t lsb_offset = 0;
    uint32_t width = 1;
    bool is_signed = false;
    bool four_state = true;
    const lang::ResolvedStructField* leaf_field = nullptr;
    std::unique_ptr<ir::TaggedMemberCheck> tag_check;
  };

  struct ClassParamEnv {
    std::unordered_map<std::string, lang::ResolvedType> type_params;
    std::unordered_map<std::string, const lang::CompactVector<lang::RangeDim>*>
        type_param_unpacked_dims;
    std::unordered_map<std::string, Logic4> val_params;
    std::unordered_map<std::string, std::string> str_params;
    std::unordered_map<std::string, lang::ResolvedType> typedefs;
  };

  struct CollectedClass {
    const lang::ClassDecl* decl = nullptr;
    const lang::ElaboratedInstance* owner_inst = nullptr;
    std::string pkg_name;
  };

  [[nodiscard]] ir::IrExprPtr ClassParameter(ClassId cid, const std::string& name,
                                             SourceLoc loc) const;
  void CollectClassesFromInstance(const lang::ElaboratedInstance& inst);
  void RegisterAllClassDefinitions();
  [[nodiscard]] std::optional<ClassId> LookupClassByName(std::string_view name,
                                                         std::optional<size_t> sidx) const;
  void CollectOutOfBlockConstraints(const lang::ElaboratedInstance& inst,
                                    std::vector<const lang::ConstraintDecl*>& out) const;
  void BuildAllConstraintClassIrs();
  Result<ir::ConstraintExprPtr> LowerConstraintExpr(
      const lang::Expr& expr, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures);
  Result<ir::ConstraintItem> LowerConstraintItem(
      const lang::AstConstraintItem& item, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures);
  const ir::SimClassDef* InferClassDefOfExpr(const lang::Expr& e, std::optional<size_t> sidx,
                                             const LocalFrameBuilder* fb) const;
  const ir::SimClassDef* ResolveExprClassDef(const lang::Expr& e, std::optional<size_t> sidx,
                                             const LocalFrameBuilder* fb) const;
  [[nodiscard]] bool IsSubclassOrSame(ClassId derived, ClassId base) const noexcept;
  Status CheckMemberVisibility(std::string_view member_name, const ir::ClassMemberAccess& access,
                               SourceLoc loc) const;
  Status CheckFieldAccess(const ir::SimClassDef& cdef, std::string_view field_name,
                          SourceLoc loc) const;
  Status CheckFieldWriteAccess(const ir::SimClassDef& cdef, std::string_view field_name,
                               bool via_this, const LocalFrameBuilder* fb, SourceLoc loc) const;
  Status CheckMethodAccess(const ir::SimClassDef& cdef, std::string_view method_name,
                           SourceLoc loc) const;
  void DiscoverInstanceClassSpecs();
  void InstantiateNestedClassSpec(std::string_view base_name,
                                  const std::vector<lang::ClassParamArg>& ast_args);
  void SynthesizeDefaultConstructors();
  Status EmitOwnClassFieldInits(ClassId cid, std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                const std::string& pkg_ctx, std::vector<ir::IrStmtPtr>& out_stmts);
  Status LowerConstructorBody(const PendingSubprogram& ps, LocalFrameBuilder& fb,
                              ir::SimSubprogram& ir_sub);
  Status LowerSynthesizedConstructors();
  void IndexClassSyntax(std::span<const lang::Token> tokens,
                        std::span<const lang::ModuleItem> unit_items);
  Status CheckClassScope(const lang::IdentExpr& id, std::optional<size_t> sidx,
                         SourceLoc loc) const;
  Status ValidateInterfaceContracts(ClassId cid) const;
  Status ValidateClassHierarchy();
  Result<ir::RandomizeIrExpr> LowerRandomizeCall(const lang::CallExpr& call,
                                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                 const std::string& pkg_ctx);
  [[nodiscard]] bool HasLocalScopeRoot(const lang::Expr& expr) const;
  Result<ir::ConstraintExprPtr> LowerLocalScopeConstraintExpr(
      const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx, std::vector<std::pair<std::string, ir::IrExprPtr>>& captures);
  struct ConstraintReduceCtx {
    std::string iter_name;
    std::string index_var;
    std::string array_name;
    uint32_t elem_width = 32;
    bool elem_signed = false;
    ClassId elem_class_id = ClassId::Invalid();
  };

  std::optional<Result<ir::ConstraintExprPtr>> TryLowerConstraintReduceIterExpr(
      const lang::Expr& expr,
      const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars) const;
  std::optional<Result<ir::ConstraintExprPtr>> TryLowerConstraintArrayReduce(
      const lang::Expr& base_expr, std::string_view method_name, const lang::CallExpr* call,
      const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc);
  std::optional<Result<ir::ConstraintExprPtr>> TryLowerConstraintObjArrayMember(
      const lang::MemberExpr& mem, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc);
  std::optional<Result<ir::IrStmtPtr>> TryLowerCrvModeStmt(const lang::CallExpr& call,
                                                           std::optional<size_t> sidx,
                                                           LocalFrameBuilder* fb,
                                                           const std::string& pkg_ctx,
                                                           SourceLoc loc);
  std::optional<Result<ir::IrExprPtr>> TryLowerCrvModeExpr(const lang::CallExpr& call,
                                                           std::optional<size_t> sidx,
                                                           LocalFrameBuilder* fb,
                                                           const std::string& pkg_ctx,
                                                           SourceLoc loc);
  void BindDefaultClassParams(ClassId cid, const lang::ClassDecl& cls);
  static Logic4 PackStringLiteralToLogic4(std::string_view text, uint32_t width, bool is_signed);
  std::string FormatCanonicalClassSpecName(std::string_view base_name, const lang::ClassDecl& cls,
                                           const ClassParamEnv& penv) const;
  void InstantiateClassSpecialization(const std::string& mangled,
                                      const lang::ClassSpecialization& spec);
  std::string ResolveClassSpecMangledName(std::string_view base_name,
                                          const std::vector<lang::ClassParamArg>& ast_args,
                                          std::optional<size_t> sidx) const;
  void ApplyClassSpecOverrides(ClassId cid, const lang::ClassDecl& cls,
                               const lang::ClassSpecialization& spec);
  Result<std::optional<uint32_t>> TryResolveStaticMethodOnHandle(const lang::MemberExpr& mem,
                                                                 std::optional<size_t> sidx,
                                                                 const LocalFrameBuilder* fb,
                                                                 SourceLoc loc) const;
  Result<std::optional<ir::IrStmtPtr>> TryLowerStaticHandleMethodStmt(
      const lang::CallExpr& call, const lang::MemberExpr& mem, std::optional<size_t> sidx,
      LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc);
  void PopulateClassLocalParamsAndTypedefs(ClassId cid, const lang::ClassDecl& cls);
  ClassId ResolveBaseClassId(ClassId cid, const lang::ClassDecl& cls) const;
  ClassId ResolveClassBaseRef(const lang::ClassBaseRef& ref, std::optional<size_t> sidx) const;
  void RegisterClassStaticField(ir::SimClassDef& def, const lang::VarDecl& f);
  SignalId RegisterStaticLocalSignal(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                                     std::string name, std::string full_path,
                                     std::optional<size_t> sidx);
  Status EmitClassStaticInitProcess();
  std::optional<ClassId> ResolveScopedClassChain(const std::vector<lang::ScopeSegment>& scope_chain,
                                                 std::string_view package_scope,
                                                 std::optional<size_t> sidx) const;
  std::optional<ClassId> ResolveScopedClassTarget(const lang::IdentExpr& id,
                                                  std::optional<size_t> sidx) const;
  std::optional<ir::IrExprPtr> TryLowerScopedStaticExpr(const lang::IdentExpr& id,
                                                        std::optional<size_t> sidx,
                                                        SourceLoc loc) const;
  std::optional<ir::IrLvalue> TryLowerScopedStaticLval(const lang::IdentExpr& id,
                                                       std::optional<size_t> sidx) const;
  std::optional<uint32_t> TryResolveScopedClassMethod(const lang::IdentExpr& id,
                                                      std::optional<size_t> sidx) const;
  struct AssocKeyInfo {
    bool is_string = false;
    ClassId key_class_id = ClassId::Invalid();
    std::optional<uint32_t> key_enum_id;
    ir::HvlKind elem_kind = ir::HvlKind::kNone;
  };
  [[nodiscard]] std::optional<AssocKeyInfo> TryResolveAssocKeyDim(const lang::RangeDim& ud);
  [[nodiscard]] std::optional<AssocKeyInfo> TryResolveAssocArrayExpr(
      const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      const std::string& pkg_ctx) const;
  Result<ir::IrStmtPtr> LowerForeachStmt(const lang::ForeachStmt& node, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                         SourceLoc loc);
  std::optional<uint32_t> RegisterEnumType(const lang::ResolvedType& rt);
  Status CheckEnumDeclarations(std::span<const lang::ModuleItem> unit_items) const;
  Status CheckLocalEnum(const lang::DataType& type, const lang::ResolvedType& resolved,
                        const lang::Expr* init, std::optional<size_t> sidx,
                        const LocalFrameBuilder* fb);
  Status CheckEnumAssignment(const ir::IrLvalue& lhs, const lang::Expr& rhs, bool compound,
                             std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  uint32_t AddLocalSlot(LocalFrameBuilder& fb, std::string name, const lang::ResolvedType& rt,
                        Logic4 init, const std::vector<lang::RangeDim>& unpacked_dims = {},
                        std::optional<size_t> sidx = std::nullopt);
  ir::HvlKind ClassifyHvlKind(const lang::ResolvedType& rt,
                              const std::vector<lang::ResolvedUnpackedDim>& udims,
                              std::optional<size_t> sidx = std::nullopt) const;
  void CollectCovergroupsFromInstance(const lang::ElaboratedInstance& inst);
  void RegisterCovergroupEntry(const lang::CovergroupDecl* cg,
                               const lang::ElaboratedInstance* owner_inst, ClassId owner_class);
  void PreRegisterAllCovergroups();
  [[nodiscard]] std::optional<uint32_t> LookupCovergroupByName(std::string_view name,
                                                               size_t scope_idx) const;
  void ApplyCovOptions(const std::vector<lang::AstCovOptionAssign>& ast_opts,
                       std::optional<size_t> sidx, ir::CoverageOptionsIR& inst_opts,
                       ir::CoverageOptionsIR& type_opts);
  ir::BinRangeIR LowerBinRange(const lang::AstBinRange& r, std::optional<size_t> sidx);
  ir::CrossSelectExprPtr LowerCrossSelect(const lang::AstCrossSelectExpr& sel,
                                          std::optional<size_t> sidx);
  void ExpandWildcardBin(const lang::AstBinDecl& b, uint32_t cp_w, bool cp_signed,
                         std::optional<size_t> sidx, ir::BinSpecIR& out);
  void FilterBinRangesWithExpr(const lang::Expr& with_expr, uint32_t cp_w, bool cp_signed,
                               std::optional<size_t> sidx, std::vector<ir::BinRangeIR>& ranges);
  Status LowerAllCovergroupBodies();
  struct PortSyntax;
  Result<size_t> AllocateScopeTree(const lang::ElaboratedInstance& inst, ScopeId parent_scope,
                                   std::optional<size_t> parent_ctx_idx,
                                   const PortSyntax& port_syntax);
  Status CheckProceduralTarget(const ir::IrLvalue& target, SourceLoc loc) const;
  Status CheckProceduralArrayTarget(ArrayId array, SourceLoc loc) const;
  void AllocateImplicitNets(size_t index, const lang::ElaboratedInstance& inst, lang::NetKind kind);
  void AllocateSignalOrArray(size_t ctx_idx, const lang::ElaboratedSignal& esig, bool is_port);
  NetId EnsureBackingNet(SignalId sig_id);
  ir::NetDriverTarget AllocNetDriver(SignalId phys_sig, uint32_t slice_lsb, uint32_t width,
                                     SourceLoc loc);
  Status ResolveParentInoutByName(size_t parent_idx, const std::string& name, uint32_t child_lsb,
                                  uint32_t width, SourceLoc loc, std::vector<InoutSlice>& out);
  Status ResolveParentInoutExpr(size_t parent_idx, const lang::Expr& expr, uint32_t child_lsb,
                                uint32_t expected_width, std::vector<InoutSlice>& out);
  static uint64_t ParseClockingSkewText(std::string_view text);
  void RegisterAllClockingBlocks();
  Status RegisterAllClockingBlocksEnhanced();
  void PopulateInstanceArrays(size_t ctx_idx, const lang::ElaboratedInstance& inst);
  bool TryBindInterfacePort(size_t ctx_idx, size_t parent_ctx_idx,
                            const lang::ElaboratedSignal& port, const lang::Expr* conn_expr);
  [[nodiscard]] Status ValidateModportAccess(std::string_view iface_name,
                                             std::string_view modport_name,
                                             std::string_view member_name, bool is_write,
                                             SourceLoc loc) const;
  [[nodiscard]] Status ValidateModportExprAccess(const lang::Expr& base_expr,
                                                 std::string_view member_name, bool is_write,
                                                 std::optional<size_t> sidx,
                                                 const LocalFrameBuilder* fb, SourceLoc loc) const;
  [[nodiscard]] std::optional<size_t> FindInterfaceScopeForExpr(const lang::Expr& base_expr,
                                                                std::optional<size_t> sidx,
                                                                const LocalFrameBuilder* fb) const;
  [[nodiscard]] Status ValidateVifAssignment(const lang::Expr& lhs_expr, const lang::Expr& rhs_expr,
                                             std::optional<size_t> sidx,
                                             const LocalFrameBuilder* fb, SourceLoc loc) const;
  std::optional<Result<ir::IrExprPtr>> TryLowerClockingOrArrayExpr(const lang::Expr& expr,
                                                                   std::optional<size_t> sidx,
                                                                   LocalFrameBuilder* fb,
                                                                   const std::string& pkg_ctx);
  std::optional<Result<ir::IrLvalue>> TryLowerClockingOrArrayLvalue(const lang::Expr& expr,
                                                                    std::optional<size_t> sidx,
                                                                    LocalFrameBuilder* fb);
  std::optional<Result<ir::IrStmtPtr>> TryLowerClockingEventCtrl(const lang::EventCtrlStmt& node,
                                                                 std::optional<size_t> sidx,
                                                                 LocalFrameBuilder* fb,
                                                                 const std::string& pkg_ctx,
                                                                 SourceLoc loc);
  [[nodiscard]] std::pair<SignalId, ir::IrEdge> ResolveCycleDelayClock(
      std::optional<size_t> sidx) const;
  [[nodiscard]] std::optional<std::pair<SignalId, ir::IrEdge>> ResolveClockingDriveClock(
      const lang::Expr& lhs_expr, std::optional<size_t> sidx) const;
  [[nodiscard]] std::string FormatVirtualInterfaceTypeQuick(const lang::DataType& dt,
                                                            std::optional<size_t> sidx) const;
  Status RegisterAllSubprogramSignatures();
  Status BindNettypeResolutionFunctions();
  static std::optional<ir::SysFuncKind> TryClassifyRnmSysFunc(std::string_view name) noexcept;
  static ir::DpiTypeKind ClassifyDpiType(const lang::DataType& dt, const lang::ResolvedType& rt);
  uint32_t RegisterDpiImportStub(std::string full_path, std::optional<size_t> scope_idx,
                                 const lang::DpiImportDecl& dpi);
  uint32_t RegisterSubprogramStub(std::string full_path, std::optional<size_t> scope_idx,
                                  const lang::SubprogramDecl& sub);
  Status LowerAllSubprogramBodies();
  struct FixedArrayPair {
    ir::IrLvalue target;
    ir::IrExprPtr left;
    ir::IrExprPtr right;
  };
  std::optional<Result<FixedArrayPair>> TryLowerArrayPair(const lang::Expr& lhs,
                                                          const lang::Expr& rhs, bool writing,
                                                          std::optional<size_t> sidx,
                                                          LocalFrameBuilder* fb,
                                                          const std::string& pkg_ctx);
  std::optional<ArrayId> LookupFrameArray(size_t sidx, const std::string& name,
                                          const LocalFrameBuilder* fb) const;
  Result<ir::ArrayDimInfo> FixedArrayBounds(const lang::RangeDim& dim, size_t sidx,
                                            SourceLoc loc) const;
  void BindStaticProcessArray(ir::SimSignal& signal, const lang::RangeDim& dim, size_t sidx);
  Result<bool> BindBlockArray(const lang::VarDecl& var, lang::ResolvedType type, size_t sidx,
                              LocalFrameBuilder& fb, ir::BlockIrStmt& block);
  Result<ir::IrExprPtr> LowerArrayField(const lang::AssignPatternExpr& pattern,
                                        const lang::ResolvedStructField& field,
                                        std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                        const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::BlockIrStmt> LowerFixedArrayPattern(ArrayId aid, const lang::AssignPatternExpr& pat,
                                                 size_t sidx, LocalFrameBuilder* fb,
                                                 const std::string& pkg_ctx, bool non_blocking,
                                                 SourceLoc loc);
  Status LowerScopeVarInits(size_t sidx);
  Status LowerScopeBehavior(size_t sidx);
  void AddDirectContAssign(ScopeId scope, SignalId target_sig, ir::IrExprPtr rhs, SourceLoc loc);
  void AddLvalContAssign(ScopeId scope, ir::IrLvalue lhs, ir::IrExprPtr rhs, SourceLoc loc);
  Status LowerContinuousAssign(size_t sidx, const lang::ContinuousAssignDecl& ca);
  Status LowerGateInst(size_t sidx, const lang::GateInstDecl& gate);
  Result<ir::IrStmtPtr> LowerStmt(const lang::Stmt& stmt, std::optional<size_t> sidx,
                                  LocalFrameBuilder* fb, const std::string& pkg_ctx);
  Result<ir::IrStmtPtr> LowerExprAsStmt(const lang::Expr& expr, std::optional<size_t> sidx,
                                        LocalFrameBuilder* fb, const std::string& pkg_ctx);
  std::optional<Result<ir::IrStmtPtr>> TryLowerParenlessExprAsStmt(const lang::Expr& expr,
                                                                   std::optional<size_t> sidx,
                                                                   LocalFrameBuilder* fb,
                                                                   const std::string& pkg_ctx);
  std::optional<Result<ir::IrStmtPtr>> TryLowerAssertControlStmt(const lang::Expr& expr,
                                                                 std::optional<size_t> sidx,
                                                                 LocalFrameBuilder* fb,
                                                                 const std::string& pkg_ctx);
  std::optional<Result<ir::IrStmtPtr>> TryLowerExpectStmt(const lang::IfStmt& node,
                                                          std::optional<size_t> sidx,
                                                          LocalFrameBuilder* fb,
                                                          const std::string& pkg_ctx,
                                                          SourceLoc loc);
  Result<ir::IrStmtPtr> LowerWaitOrderStmt(const lang::WaitOrderStmt& node, SourceLoc loc,
                                           std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                           const std::string& pkg_ctx);
  Result<ir::IrStmtPtr> LowerForceReleaseStmt(const lang::ForceReleaseStmt& node, SourceLoc loc,
                                              std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                              const std::string& pkg_ctx);
  [[nodiscard]] std::optional<ir::IrLvalue> TryLowerHierarchicalSignalLvalue(
      const lang::MemberExpr& mem, std::optional<size_t> sidx, LocalFrameBuilder* fb) const;
  [[nodiscard]] static bool IsProcessScopeIdent(const lang::IdentExpr& id) noexcept;
  [[nodiscard]] static std::optional<int64_t> LookupProcessStateEnum(
      const lang::IdentExpr& id) noexcept;
  std::optional<StructFieldChain> TryResolveStructMemberChain(const lang::Expr& expr,
                                                              std::optional<size_t> sidx,
                                                              const LocalFrameBuilder* fb) const;
  const lang::ResolvedType* InferBaseStructType(const lang::Expr& expr, std::optional<size_t> sidx,
                                                const LocalFrameBuilder* fb) const;
  void AttachFormatPrintInfo(ir::IrExpr& arg, const lang::Expr& source, std::optional<size_t> sidx,
                             const LocalFrameBuilder* fb) const;
  [[nodiscard]] ir::TimescaleInfo ActiveScopeTimescale(std::optional<size_t> sidx) const noexcept;
  void AssignSubprogramTimescale(ir::SimSubprogram& ir_sub, std::optional<size_t> scope_idx,
                                 const std::string& pkg_name) const noexcept;
  [[nodiscard]] std::optional<ArrayId> TryLookupUnpackedArrayArg(const lang::Expr& expr,
                                                                 std::optional<size_t> sidx,
                                                                 const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerFormatArgExpr(
      const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx);
  [[nodiscard]] std::optional<uint32_t> LookupEnumIdByMembers(
      const std::vector<std::pair<std::string, Logic4>>& members) const noexcept;
  [[nodiscard]] std::optional<Result<ir::IrStmtPtr>> TryLowerIoAndTimeStmt(
      const lang::CallExpr& call, std::string_view name, std::optional<size_t> sidx,
      LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc);
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerIoSysFunc(
      const lang::CallExpr& call, std::string_view name, std::optional<size_t> sidx,
      LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc);
  Status LowerStaticStreamInit(const lang::VarDecl& lv, const lang::ResolvedType& rt,
                               SignalId target, std::optional<size_t> sidx,
                               const LocalFrameBuilder& fb, const std::string& pkg_ctx);
  const lang::ResolvedType* InferLhsStructType(const lang::Expr& lhs, std::optional<size_t> sidx,
                                               const LocalFrameBuilder* fb) const;
  const lang::ResolvedType* LookupSubprogramArgType(uint32_t sub_id, size_t arg_idx) const;
  Result<ir::IrLvalue> LowerLvalue(const lang::Expr& expr, std::optional<size_t> sidx,
                                   LocalFrameBuilder* fb);
  void ComposeSliceOntoLval(ir::IrLvalue& lv, uint32_t add_lsb, uint32_t new_width,
                            ir::IrExprPtr dyn_lsb) const;
  Result<ir::IrExprPtr> LowerAssignmentExpr(const lang::AssignExpr& node,
                                            std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                            const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerExpr(const lang::Expr& expr, std::optional<size_t> sidx,
                                  LocalFrameBuilder* fb, const lang::ResolvedType* struct_hint,
                                  const std::string& pkg_ctx);
  Result<ir::IrExprPtr> LowerStringLiteralExpr(const lang::StringLiteralExpr& node,
                                               std::optional<size_t> sidx, SourceLoc loc) const;
  Result<ir::IrExprPtr> LowerNewExpr(const lang::NewExpr& ne, const ir::IrLvalue& lhs,
                                     const lang::Expr& lhs_ast, std::optional<size_t> sidx,
                                     LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                     SourceLoc loc);
  Result<ir::IrExprPtr> LowerStructAssignPattern(const lang::AssignPatternExpr& pat,
                                                 const lang::ResolvedType& struct_type,
                                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                 const std::string& pkg_ctx, SourceLoc loc);
  // IEEE 1800 §7.3/§7.12/§11.4.14/§13.5.2 extensions (`lower_types_ext.cpp`,
  // `lower_array_methods.cpp`).
  lang::ResolvedType ResolveDataTypeFull(const lang::DataType& dt,
                                         std::optional<size_t> sidx) const;
  Result<ir::IrExprPtr> LowerTaggedExpr(const lang::TaggedExpr& te,
                                        const lang::ResolvedType* type_hint,
                                        std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                        const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerMatchesExpr(const lang::MatchesExpr& me, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                         SourceLoc loc);
  Result<ir::IrStmtPtr> LowerMatchesIfStmt(const lang::IfStmt& node, std::optional<size_t> sidx,
                                           LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                           SourceLoc loc);
  Result<ir::IrStmtPtr> LowerMatchesCaseStmt(const lang::CaseStmt& node, std::optional<size_t> sidx,
                                             LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                             SourceLoc loc);
  Result<uint32_t> StreamSliceSize(const lang::StreamExpr& stream, std::optional<size_t> sidx);
  Status CheckStreamAssignment(const ir::IrLvalue& lhs, const ir::IrExpr& rhs) const;
  Result<ir::IrExprPtr> LowerStreamExpr(const lang::StreamExpr& se, std::optional<size_t> sidx,
                                        LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                        SourceLoc loc);
  Result<ir::IrLvalue> LowerStreamLvalue(const lang::StreamExpr& se, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb, SourceLoc loc);
  std::optional<Result<ir::IrExprPtr>> TryLowerBitsCall(const lang::CallExpr& call,
                                                        std::optional<size_t> sidx,
                                                        LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx, SourceLoc loc);
  static bool IsCollectionLiteral(const lang::Expr& expr, ir::HvlKind kind);
  Result<ir::IrExprPtr> LowerCollectionLiteral(const lang::Expr& expr, const ir::IrLvalue& lhs,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerCastExprExt(const lang::CastExpr& node, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                         SourceLoc loc);
  [[nodiscard]] bool IsRealOperand(const ir::IrExpr& expr, const LocalFrameBuilder* fb) const;
  Result<ir::IrExprPtr> LowerPackedBitSelect(const lang::IndexExpr& node,
                                             std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                             const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerPackedSliceExpr(const lang::SliceExpr& node,
                                             std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                             const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerInsideExpr(const lang::InsideExpr& node, std::optional<size_t> sidx,
                                        LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                        SourceLoc loc);
  Status CheckNotConstRefWrite(const lang::Expr& expr, const LocalFrameBuilder* fb,
                               SourceLoc loc) const;
  Status LowerOrderedCallArgs(uint32_t sub_id, const std::vector<lang::ExprPtr>& ast_args,
                              const std::vector<std::string>& arg_names, std::optional<size_t> sidx,
                              LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc,
                              std::vector<ir::IrExprPtr>& out_args,
                              std::vector<std::optional<ir::IrLvalue>>& out_lvals);
  std::optional<Result<ir::IrExprPtr>> TryLowerArrayMethodExpr(const lang::CallExpr& call,
                                                               std::optional<size_t> sidx,
                                                               LocalFrameBuilder* fb,
                                                               const std::string& pkg_ctx,
                                                               SourceLoc loc);
  std::optional<Result<ir::IrExprPtr>> TryLowerBareArrayMethodExpr(const lang::MemberExpr& mem,
                                                                   std::optional<size_t> sidx,
                                                                   LocalFrameBuilder* fb,
                                                                   const std::string& pkg_ctx,
                                                                   SourceLoc loc);
  std::optional<Result<ir::IrStmtPtr>> TryLowerArrayMethodStmt(const lang::Expr& expr,
                                                               std::optional<size_t> sidx,
                                                               LocalFrameBuilder* fb,
                                                               const std::string& pkg_ctx,
                                                               SourceLoc loc);
  ir::IrExprPtr BuildInoutReadExpr(const std::vector<InoutSlice>& slices, SourceLoc loc) const;
  lang::ElaboratedSignal ResolveCheckerUntypedPort(const lang::ElaboratedSignal& port,
                                                   size_t parent_ctx_idx,
                                                   const lang::Expr* conn_expr) const;
  std::optional<std::pair<SignalId, ir::IrEdge>> ResolveSampledFuncClock(
      const lang::EventControl* explicit_ev, std::optional<size_t> sidx) const;
  Result<std::optional<uint32_t>> LowerSequenceEvent(const lang::Expr& expr, size_t sidx,
                                                     const LocalFrameBuilder* caller);
  Result<ir::IrExprPtr> LowerSvaExprWithSubst(
      const lang::Expr& expr, size_t sidx, LocalFrameBuilder* fb,
      const std::unordered_map<std::string, const lang::Expr*>& arg_subst);
  Result<ir::SvaSeqNodePtr> LowerSvaSeqNode(
      const lang::SvaSeqExpr& seq, size_t sidx, LocalFrameBuilder* fb,
      const std::unordered_map<std::string, const lang::SvaNamedDecl*>& named_decls,
      const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
      std::optional<lang::EventControl>& inferred_clk, uint32_t depth = 0);
  Result<ir::SvaPropNodePtr> LowerSvaPropNode(
      const lang::SvaPropExpr& prop, size_t sidx, LocalFrameBuilder* fb,
      const std::unordered_map<std::string, const lang::SvaNamedDecl*>& named_decls,
      const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
      std::optional<lang::EventControl>& inferred_clk, lang::ExprPtr& inferred_disable,
      std::vector<SignalId>& async_abort_signals, uint32_t depth = 0);
  Status LowerSvaStepList(
      const std::vector<lang::SvaSeqStep>& steps, size_t sidx,
      const std::unordered_map<std::string, const lang::SvaNamedDecl*>& named_decls,
      const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
      std::vector<ir::SimSvaSeqStep>& out, uint32_t depth = 0);
  Status LowerScopeAssertions(size_t sidx);
  Status LowerScopeAssertionsFull(size_t sidx);
  void FinalizeProcessSensitivities();
  void CollectExprReads(const ir::IrExpr& e, std::vector<SignalId>& out,
                        const std::vector<std::vector<SignalId>>* sub_reads = nullptr,
                        std::vector<ArrayId>* out_arrays = nullptr,
                        const std::vector<std::vector<ArrayId>>* sub_array_reads = nullptr) const;
  void CollectStmtReads(const ir::IrStmt& s, std::vector<SignalId>& out,
                        const std::vector<std::vector<SignalId>>* sub_reads = nullptr,
                        std::vector<ArrayId>* out_arrays = nullptr,
                        const std::vector<std::vector<ArrayId>>* sub_array_reads = nullptr) const;
  void CollectLvalWrites(const ir::IrLvalue& lv, std::vector<SignalId>& out,
                         std::vector<ArrayId>* out_arrays = nullptr) const;
  void CollectStmtWrites(const ir::IrStmt& s, std::vector<SignalId>& out,
                         std::vector<ArrayId>* out_arrays = nullptr) const;
  static std::string FormatAstExpr(const lang::Expr& expr, uint32_t depth = 0);
  static ir::IrExprPtr MakeConstU32(uint32_t v, SourceLoc loc);
  std::optional<uint32_t> ResolveSubprogram(const std::string& pkg_scope, const std::string& name,
                                            std::optional<size_t> sidx,
                                            const std::string& pkg_ctx) const;
  Result<uint32_t> ResolveCallee(const lang::Expr& callee, std::optional<size_t> sidx,
                                 const std::string& pkg_ctx) const;
  [[nodiscard]] std::optional<size_t> ResolveHierarchicalScopeTarget(
      const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] const lang::DataType* FindStructAstDataType(const lang::DataType* ast_dt,
                                                            const lang::ResolvedType& rt,
                                                            std::optional<size_t> sidx,
                                                            std::string_view var_name) const;
  [[nodiscard]] const lang::CompactVector<lang::RangeDim>* LookupTypedefUnpackedDims(
      const lang::DataType& dt, std::optional<size_t> sidx) const;
  [[nodiscard]] const lang::CompactVector<lang::RangeDim>* EffectiveUnpackedDims(
      const lang::DataType& dt, const lang::CompactVector<lang::RangeDim>* var_udims,
      std::optional<size_t> sidx) const;
  [[nodiscard]] ir::HvlKind LookupInnerElemHvlKind(
      const lang::DataType& dt, const lang::CompactVector<lang::RangeDim>& var_udims,
      std::optional<size_t> sidx) const;
  [[nodiscard]] Logic4 ComputeStructDefaultInit(const lang::DataType* ast_dt,
                                                const lang::ResolvedType& rt,
                                                std::optional<size_t> sidx,
                                                std::string_view var_name = {}) const;
  Status ValidateAlwaysFfMultiDrivers() const;
  Status ValidateForeachTargetDims(const lang::ForeachStmt& node, std::optional<size_t> sidx,
                                   const LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                   SourceLoc loc) const;
  std::optional<Result<ir::IrExprPtr>> TryLowerSystemQuery(const lang::CallExpr& call,
                                                           std::optional<size_t> sidx,
                                                           LocalFrameBuilder* fb,
                                                           const std::string& pkg_ctx,
                                                           SourceLoc loc);
  std::optional<Result<ir::IrExprPtr>> TryLowerArrayQueryCall(const lang::CallExpr& call,
                                                              std::optional<size_t> sidx,
                                                              LocalFrameBuilder* fb,
                                                              const std::string& pkg_ctx,
                                                              SourceLoc loc);
  lang::ResolvedType ResolveAstTypeQuick(const lang::DataType& dt,
                                         std::optional<size_t> sidx) const;
  struct ParsedTimeLiteral {
    uint64_t int_units = 0;
    double real_units = 0.0;
    bool is_real = false;
    bool is_step = false;
  };
  [[nodiscard]] ParsedTimeLiteral EvalTimeLiteral(
      std::string_view raw, std::optional<size_t> sidx = std::nullopt) const noexcept;
  [[nodiscard]] uint64_t EvalTimeLiteralTicks(
      std::string_view raw, std::optional<size_t> sidx = std::nullopt) const noexcept;
  Result<Logic4> EvalStaticLogic(const lang::Expr& e, size_t sidx) const;
  Result<Logic4> EvalStaticLogicRealIp(const lang::Expr& e, size_t sidx) const;
  Result<uint32_t> IndexedPartWidth(const lang::Expr& width, size_t sidx) const;
  Result<int64_t> EvalStaticI64(const lang::Expr& e, size_t sidx) const;
  uint32_t QueueCapacity(std::span<const lang::RangeDim> dims, size_t sidx) const;
  uint32_t InnerQueueCapacity(const lang::DataType& dt,
                              const lang::CompactVector<lang::RangeDim>& var_udims,
                              std::optional<size_t> sidx) const;
  uint32_t InferAstExprWidth(const lang::Expr& e, size_t sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] uint32_t LookupPackedElemWidth(const lang::Expr& base, std::optional<size_t> sidx,
                                               const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLower2dPackedOrArrayParamRval(
      const lang::IndexExpr& node, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx, SourceLoc loc);
  [[nodiscard]] std::optional<Result<ir::IrLvalue>> TryLower2dPackedIndexLval(
      const lang::IndexExpr& ix, std::optional<size_t> sidx, LocalFrameBuilder* fb, SourceLoc loc);
  [[nodiscard]] const std::vector<lang::ConstValue>* LookupScopeArrayParam(
      size_t sidx, const std::string& name) const;
  [[nodiscard]] ir::IrExprPtr TryLowerPackageConstIdent(const lang::IdentExpr& node,
                                                        std::optional<size_t> sidx,
                                                        const std::string& pkg_ctx,
                                                        SourceLoc loc) const;
  void RegisterGlobalVars(std::span<const lang::ModuleItem> unit_items,
                          std::span<const lang::Token> tokens);
  [[nodiscard]] std::optional<SignalId> LookupUnitVariable(const lang::IdentExpr& id,
                                                           SourceLoc use) const;
  [[nodiscard]] std::optional<ir::IrLvalue> TryLowerPackageVarLval(const lang::IdentExpr& id,
                                                                   std::optional<size_t> sidx,
                                                                   SourceLoc loc) const;
  Status LowerHvlCallArgs(const std::vector<lang::ExprPtr>& ast_args, std::optional<size_t> sidx,
                          LocalFrameBuilder* fb, const std::string& pkg_ctx,
                          const lang::ResolvedType* elem_hint, bool insert_shift, SourceLoc loc,
                          std::vector<ir::IrExprPtr>& out_args,
                          std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                          std::optional<uint32_t> callee_sub_id = std::nullopt);
  [[nodiscard]] std::optional<SignalId> LookupScopeSignal(size_t sidx,
                                                          const std::string& name) const;
  [[nodiscard]] std::optional<ArrayId> LookupScopeArray(size_t sidx, const std::string& name) const;
  [[nodiscard]] const lang::ConstValue* LookupScopeParam(size_t sidx,
                                                         const std::string& name) const;
  [[nodiscard]] static std::string_view LogicalModuleName(std::string_view raw) noexcept;
  [[nodiscard]] bool TryBindRefPort(size_t ctx_idx, size_t parent_ctx_idx,
                                    const lang::ElaboratedSignal& port, const lang::Expr* conn_expr,
                                    SourceLoc loc);
  [[nodiscard]] std::optional<std::pair<uint32_t, uint32_t>> ResolveInstanceArrayElemSlice(
      size_t parent_ctx_idx, const lang::ElaboratedInstance& celab) const;
  Status SliceInoutForInstanceArray(size_t parent_ctx_idx, const lang::ElaboratedInstance& inst,
                                    uint32_t port_width, std::vector<InoutSlice>& slices) const;
  Status ResolveParentInoutSlice(size_t parent_idx, const std::string& name, uint32_t bit_lo,
                                 uint32_t width, uint32_t child_lsb, SourceLoc loc,
                                 std::vector<InoutSlice>& out);
  Status LowerInstanceArrayPortConn(size_t sidx, size_t child_sidx,
                                    const lang::ElaboratedSignal& port,
                                    const lang::Expr& parent_expr, SourceLoc loc);
  std::optional<Status> TryLowerInoutAssign(size_t sidx, const lang::ContinuousAssignDecl& ca);
  std::optional<Status> TryLowerInoutGate(size_t sidx, const lang::GateInstDecl& gate,
                                          ir::SimGateKind gk, bool is_tristate);
  [[nodiscard]] bool CollectHierarchicalPath(const lang::Expr& expr, std::optional<size_t> sidx,
                                             std::vector<std::string>& segs, bool& is_rooted) const;
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerHierarchicalXmrExpr(
      const lang::MemberExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      SourceLoc loc) const;
  [[nodiscard]] std::optional<Result<ir::IrLvalue>> TryLowerHierarchicalXmrLvalue(
      const lang::MemberExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      SourceLoc loc) const;

  struct ScopedGenCtx {
    const lang::GenerateContext*& slot;
    const lang::GenerateContext* prev;
    ScopedGenCtx(const lang::GenerateContext*& s, const lang::GenerateContext* next) noexcept
        : slot(s), prev(s) {
      slot = next;
    }
    ~ScopedGenCtx() noexcept { slot = prev; }
    ScopedGenCtx(const ScopedGenCtx&) = delete;
    ScopedGenCtx& operator=(const ScopedGenCtx&) = delete;
  };

  const lang::SourceManager& sources_;
  const lang::ElaboratedDesign& elab_;
  DiagnosticBag* diags_ = nullptr;
  const lang::GenerateContext* active_gen_ctx_ = nullptr;
  ir::SimDesign design_;
  std::vector<ScopeContext> scopes_;
  std::unordered_map<const lang::ElaboratedInstance*, size_t> scope_by_elab_;
  std::set<std::array<uint32_t, 3>> bare_class_scopes_;
  std::vector<SourceLoc> class_decl_order_;
  std::unordered_set<std::string> unit_type_names_;
  std::vector<CollectedClass> class_decls_;
  std::vector<const lang::ClassDecl*> class_ast_by_id_;
  std::vector<std::string> class_pkg_by_id_;
  std::vector<const lang::ElaboratedInstance*> class_owner_inst_by_id_;
  std::unordered_map<const lang::ElaboratedInstance*, std::unordered_map<std::string, ClassId>>
      inst_local_classes_;
  std::unordered_map<const lang::ClassDecl*, std::string> class_decl_pkg_;
  std::vector<PendingCovergroup> pending_covergroups_;
  std::vector<ClassParamEnv> class_param_envs_;
  std::unordered_map<std::string, uint32_t> enum_by_key_;
  ClassId current_class_ = ClassId::Invalid();
  std::string current_pkg_ctx_;
  std::optional<std::pair<SignalId, ir::IrEdge>> current_proc_clock_;
  std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> pkg_subprograms_;
  std::unordered_map<std::string, lang::ConstValue> unit_params_;
  std::unordered_map<std::string, std::unordered_map<std::string, SignalId>> pkg_signals_;
  struct PendingGlobalInit {
    const lang::VarDecl* decl;
    SignalId signal;
    std::string pkg_name;
    ClassId owner_class = ClassId::Invalid();
    std::optional<size_t> scope_idx;
  };
  std::vector<PendingGlobalInit> global_inits_;
  std::set<std::array<uint32_t, 5>> early_unit_uses_;
  std::unordered_map<std::string, uint32_t> unit_subprograms_;
  std::vector<PendingSubprogram> pending_subprograms_;
  struct SynthesizedCtor {
    uint32_t sub_id = 0;
    ClassId class_id = ClassId::Invalid();
    std::optional<size_t> scope_idx;
    std::string pkg_name;
  };
  std::vector<SynthesizedCtor> synthesized_ctors_;
  std::unordered_map<std::string, lang::ResolvedType> block_typedefs_;
  std::span<const lang::ModuleItem> unit_items_;
  std::optional<lang::ResolvedType> current_return_type_;
  std::unordered_set<uint32_t> var_init_proc_ids_;
  std::vector<ir::SimProcess> static_stream_inits_;
  std::vector<std::unordered_map<std::string, lang::ResolvedType>> class_field_types_;
  std::vector<ConstraintReduceCtx> reduce_ctx_stack_;
  std::unordered_map<std::string, uint32_t> seq_event_monitors_;
  std::unordered_map<std::string, ir::TimescaleInfo> element_timescales_;
  std::optional<ir::TimescaleInfo> unit_timescale_;
  std::span<const lang::Token> tokens_;
  std::unordered_map<uint64_t, size_t> token_idx_by_loc_;
};

/// Expands grouped transition sequence repetitions `(seq)[*m[:n]]` inside covergroup bins.
void NormalizeCovergroupTransitionTokens(lang::PreprocessOutput& pp_out);

/// Normalizes untyped `let`, `checker` `rand` free vars, procedural `checker`, and `expect`.
void NormalizeSvaConstructTokens(lang::PreprocessOutput& pp_out);

/// Rewrites `&&&` guards inside `case (...) matches` arms into comma-separated guard expressions
/// so IEEE 1800-2023 §12.6 guarded pattern arms parse cleanly with zero line shifts.
void NormalizeMatchesCaseGuardTokens(lang::PreprocessOutput& pp_out);

}  // namespace svpp::frontend::detail
