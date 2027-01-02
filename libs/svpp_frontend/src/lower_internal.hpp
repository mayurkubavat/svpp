/**
 * @file lower_internal.hpp
 * @brief Internal `Lowerer` orchestrator declaration for the 6-pass AST-to-IR lowering pipeline.
 *
 * `Lowerer::Run` transforms an elaborated `sv::sema::ElaboratedDesign` into an immutable
 * `svpp::ir::SimDesign` via six ordered passes (with sub-passes):
 *  - **Pass 0**: Index delay tokens & class syntax; pre-register all OOP `class` definitions and
 *    `covergroup` types so handles resolve during scope allocation.
 *  - **Pass 1 (+ 1a, 1b)**: Allocate the instance scope tree, signals, arrays, and backing nets
 *    top-down (`AllocateScopeTree`); compute global finest timescale precision; validate enum
 *    declarations; allocate `$unit`/package globals (`RegisterGlobalVars`, 1a); register all
 *    `clocking` blocks (`RegisterAllClockingBlocksEnhanced`, 1b).
 *  - **Pass 2 (+ 2a, 2b)**: Pre-register all package, class, and instance subprogram signatures so
 *    mutual recursion, cross-instance calls, and coverpoint calls resolve cleanly
 *    (`RegisterAllSubprogramSignatures`); lower `covergroup` bodies (`LowerAllCovergroupBodies`,
 *    2a); bind IEEE 1800-2023 §6.6.7 user-defined `nettype` resolution functions (2b).
 *  - **Pass 3 (+ 3b, 3c)**: Lower all subprogram bodies (`LowerAllSubprogramBodies`); emit class
 *    static property initializers (3b) and scope variable declaration initializers (3c) ahead of
 *    user `initial`/`always` processes.
 *  - **Pass 4 (+ 4b, 4c, 4d)**: Lower port connections, continuous assigns, gate/switch
 *    primitives, and procedural processes (`LowerScopeBehavior`); splice discovered §6.21 static
 *    stream initializers ahead of user processes; lower concurrent SVA assertions (4b); validate
 *    §9.2.2.4 `always_ff` single-driver rules (4c); lower §29 UDP tables, §30–§31 `specify` paths
 *    and timing checks, and net drive-strength/delay metadata (4d).
 *  - **Pass 5**: Compute complete transitive read-signal and read-array sensitivity lists across
 *    processes and called subprograms (`FinalizeProcessSensitivities`).
 *  - **Pass 6**: Precompute O(1) self-determined expression types bottom-up via
 *    `ir::PrecomputeExprTypes`.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lower_context.hpp"

namespace svpp::frontend::detail {

/// Builds `prefix + "." + leaf` with exact pre-reserved capacity to eliminate 2x growth slack.
[[nodiscard]] inline std::string JoinHierPath(std::string_view prefix, std::string_view leaf) {
  std::string out;
  out.reserve(prefix.size() + 1u + leaf.size());
  out.append(prefix);
  out.push_back('.');
  out.append(leaf);
  return out;
}

/// Discriminated outcome of IEEE 1800-2023 §20.7 array query evaluation.
struct ArrayQueryEvalResult {
  /// One resolved packed or unpacked dimension entry for runtime `dim` dispatch.
  struct DimEntry {
    int64_t left = 0;
    int64_t right = 0;
    bool is_empty = false;
    bool is_assoc = false;
    int64_t assoc_size = 0;
    bool is_dyn = false;
    ir::HvlKind dyn_kind = ir::HvlKind::kNone;
  };

  bool is_query_fn = false;           ///< True when callee is one of the 8 §20.7 query functions.
  bool resolved = false;              ///< True when target dimensions were resolved.
  std::optional<Logic4> const_value;  ///< Static 32-bit signed result (including 32'bx for OOB).
  std::optional<ir::HvlKind>
      dyn_dim1;                    ///< Set when dim 1 requires runtime `.size()`/`.num()`/`.len()`.
  bool needs_runtime_dim = false;  ///< True when dim arg is a non-constant runtime expression.
  std::vector<DimEntry> static_dims;  ///< Per-dimension descriptors for runtime dim dispatch.
  std::string error_msg;              ///< Non-empty when identifier is unknown or arity invalid.
};

/// Resolved outermost packed dimension metadata for a packed expression base.
struct OuterPackedDim {
  uint32_t elem_width = 1;     ///< Bit width of one element in the outermost packed dimension.
  int32_t dim_lsb = 0;         ///< Declared right bound (`lsb`) of the outermost packed dimension.
  bool dim_descending = true;  ///< True when `left >= right` for the outermost packed dimension.
  bool elem_signed = false;    ///< True when indexing this outer dim yields a signed element.
  bool four_state = true;      ///< True when the packed base is 4-state (false for 2-state).
};

/// Computes the outer packed dimension descriptor at @p packed_peeled from raw packed metadata.
[[nodiscard]] OuterPackedDim OuterPackedDimFromDims(
    uint32_t width, uint32_t packed_elem_width, int32_t msb, int32_t lsb,
    const std::vector<std::pair<int32_t, int32_t>>& packed_dims,
    uint64_t packed_elem_signed_mask = 0u, size_t packed_peeled = 0u, bool four_state = true);

/// Computes the outer packed dimension descriptor at @p packed_peeled for a resolved type.
[[nodiscard]] OuterPackedDim OuterPackedDimFromType(const lang::ResolvedType& rt,
                                                    size_t packed_peeled = 0u);

/// Computes the bit width of the innermost packed leaf element after peeling all `packed_dims`.
[[nodiscard]] uint32_t PackedLeafWidth(const lang::ResolvedType& rt) noexcept;

/// Sentinel negative bit LSB guaranteed out-of-bounds for any packed vector.
inline constexpr int64_t kSafeOobBitLsb = -(int64_t{1} << 40);

/// Portable overflow-checked signed 64-bit addition (`false` on overflow).
[[nodiscard]] inline bool CheckedAddI64(int64_t a, int64_t b, int64_t& out) noexcept {
  if ((b > 0 && a > std::numeric_limits<int64_t>::max() - b) ||
      (b < 0 && a < std::numeric_limits<int64_t>::min() - b)) {
    return false;
  }
  out = a + b;
  return true;
}

/// Portable overflow-checked signed 64-bit subtraction (`false` on overflow).
[[nodiscard]] inline bool CheckedSubI64(int64_t a, int64_t b, int64_t& out) noexcept {
  if ((b < 0 && a > std::numeric_limits<int64_t>::max() + b) ||
      (b > 0 && a < std::numeric_limits<int64_t>::min() + b)) {
    return false;
  }
  out = a - b;
  return true;
}

/// Portable overflow-safe constant packed bit-LSB computation using ISO C++23 64-bit checks.
/// Clamps extreme out-of-range results to `kSafeOobBitLsb` so constant OOB indices
/// never trigger signed overflow UB or wrap modulo 2^64 back into range.
[[nodiscard]] inline int64_t SafePackedConstBitLsb(int64_t elem_idx, int32_t dim_lsb, bool dim_desc,
                                                   uint32_t elem_w, int64_t elem_off = 0) noexcept {
  int64_t adj = 0;
  if (!CheckedAddI64(elem_idx, elem_off, adj)) {
    return kSafeOobBitLsb;
  }
  int64_t phys_elem = 0;
  const int64_t lsb64 = static_cast<int64_t>(dim_lsb);
  if (dim_desc ? !CheckedSubI64(adj, lsb64, phys_elem) : !CheckedSubI64(lsb64, adj, phys_elem)) {
    return kSafeOobBitLsb;
  }
  if (elem_w == 0u) {
    return 0;
  }
  constexpr int64_t kMaxSafeBit = int64_t{1} << 40;
  const int64_t max_elem = kMaxSafeBit / static_cast<int64_t>(elem_w);
  if (phys_elem < -max_elem || phys_elem > max_elem) {
    return kSafeOobBitLsb;
  }
  const int64_t bit_lsb = phys_elem * static_cast<int64_t>(elem_w);
  if (bit_lsb < -kMaxSafeBit || bit_lsb > kMaxSafeBit) {
    return kSafeOobBitLsb;
  }
  return bit_lsb;
}

/// Returns the currently active `LocalFrameBuilder` on the thread-local stack (or `nullptr`).
const LocalFrameBuilder* GetActiveLocalFrame() noexcept;

/// Sets the thread-local active `LocalFrameBuilder` and returns the previous pointer.
const LocalFrameBuilder* SetActiveLocalFrame(const LocalFrameBuilder* fb) noexcept;

/// Safe IEEE 1800-2023 §6.12.2 real-to-int64 rounding (guards NaN/Inf/out-of-range).
[[nodiscard]] std::optional<int64_t> SafeRoundDoubleToI64(double d) noexcept;

/// Converts a `ClassConstArrayParam` into a canonical `AggregateConstValue::MakeArray`.
[[nodiscard]] std::shared_ptr<const lang::AggregateConstValue> ClassConstArrayToAggregate(
    const ClassConstArrayParam& ca);

/// Unpacks an integral 4-state bit vector into an ASCII string (MSB-first non-zero bytes).
std::string UnpackLogicToString(const Logic4& lv);

/// Returns true iff @p hk represents a GC-traced HVL handle (excludes `kVirtualInterface` and
/// `kFixedArrayRef`, which store `ScopeId`/`ArrayId` rather than `HvlHeap` handles).
[[nodiscard]] constexpr bool IsGcTracedHvlKind(ir::HvlKind hk) noexcept {
  return hk != ir::HvlKind::kNone && hk != ir::HvlKind::kVirtualInterface &&
         hk != ir::HvlKind::kFixedArrayRef;
}

/// Returns true iff @p hk is an unpacked HVL container or string with an iterable dimension.
[[nodiscard]] constexpr bool IsContainerHvlKind(ir::HvlKind hk) noexcept {
  return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
         hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kString;
}

/// Returns true iff @p hk is a scalar 64-bit HVL handle type (class, virtual interface, event,
/// mailbox, semaphore, covergroup, or process).
[[nodiscard]] constexpr bool IsScalarHandleHvlKind(ir::HvlKind hk) noexcept {
  return hk == ir::HvlKind::kClassObject || hk == ir::HvlKind::kVirtualInterface ||
         hk == ir::HvlKind::kEvent || hk == ir::HvlKind::kMailbox ||
         hk == ir::HvlKind::kSemaphore || hk == ir::HvlKind::kCovergroup ||
         hk == ir::HvlKind::kProcess;
}

/// Leaf HVL handle metadata resolved from a struct member chain's AST field declaration.
struct StructLeafHandleInfo {
  ir::HvlKind hvl_kind = ir::HvlKind::kNone;
  ClassId class_id = ClassId::Invalid();
  std::optional<uint32_t> covergroup_id;
  std::string vif_type_name;
};

/// RAII guard pushing and restoring the thread-local active `LocalFrameBuilder`.
class ScopedActiveLocalFrame {
 public:
  explicit ScopedActiveLocalFrame(const LocalFrameBuilder* next) noexcept
      : prev_(SetActiveLocalFrame(next)) {}
  ~ScopedActiveLocalFrame() noexcept { SetActiveLocalFrame(prev_); }
  ScopedActiveLocalFrame(const ScopedActiveLocalFrame&) = delete;
  ScopedActiveLocalFrame& operator=(const ScopedActiveLocalFrame&) = delete;
  ScopedActiveLocalFrame(ScopedActiveLocalFrame&&) = delete;
  ScopedActiveLocalFrame& operator=(ScopedActiveLocalFrame&&) = delete;

 private:
  const LocalFrameBuilder* prev_;
};

/// RAII guard providing a valid `ScopeContext` index for an elaborated instance even in Pass 0.
struct ScopedTempInstScope {
  std::vector<ScopeContext>& scopes;
  bool pushed = false;
  std::optional<size_t> sidx;
  ScopedTempInstScope(
      std::vector<ScopeContext>& sc,
      const std::unordered_map<const lang::ElaboratedInstance*, size_t>& by_elab,
      const std::unordered_map<const lang::ElaboratedInstance*,
                               std::unordered_map<std::string, ClassId>>& inst_classes,
      const lang::ElaboratedInstance* inst)
      : scopes(sc) {
    if (inst == nullptr) {
      return;
    }
    if (const auto it = by_elab.find(inst); it != by_elab.end()) {
      sidx = it->second;
      return;
    }
    ScopeContext tmp;
    tmp.elab = inst;
    if (const auto cit = inst_classes.find(inst); cit != inst_classes.end()) {
      tmp.local_classes = cit->second;
    }
    sidx = scopes.size();
    scopes.push_back(std::move(tmp));
    pushed = true;
    (void)BumpExprMemoContextEpoch();
  }
  ~ScopedTempInstScope() {
    if (pushed && !scopes.empty()) {
      scopes.pop_back();
      (void)BumpExprMemoContextEpoch();
    }
  }
  ScopedTempInstScope(const ScopedTempInstScope&) = delete;
  ScopedTempInstScope& operator=(const ScopedTempInstScope&) = delete;
};

/// Returns true if `expr` or any nested sub-expression carries a `local::` scope prefix.
[[nodiscard]] bool ExprContainsLocalPrefix(const lang::Expr& expr) noexcept;

/// Visits candidate package names in `imps` matching `sym` in IEEE 1800-2023 §26.3 order:
/// explicit imports (`imp.symbol_name == sym`) before wildcard imports (`imp.symbol_name == "*"`),
/// scanning innermost-first (`rbegin()` -> `rend()`) within each pass.
template <typename Container, typename Fn>
[[nodiscard]] bool ForEachImportPkg(const Container* imps, std::string_view sym, Fn&& fn) {
  if (imps == nullptr || imps->empty()) {
    return false;
  }
  for (const bool wild : {false, true}) {
    for (size_t i = imps->size(); i-- > 0u;) {
      const lang::ImportDecl& imp = (*imps)[i];
      if (wild ? (imp.symbol_name != "*") : (imp.symbol_name != sym)) {
        continue;
      }
      if (fn(imp.package_name)) {
        return true;
      }
    }
  }
  return false;
}

/// Traverses package imports/exports (IEEE 1800-2023 §26.6) up to depth 8, invoking `fn(pkg)`.
template <typename Fn>
[[nodiscard]] bool VisitPackageGraphIndexed(
    const lang::ElaboratedDesign& elab,
    const std::unordered_map<std::string, PkgImportExportIndex>* pkg_imp_idx,
    const std::string& start_pkg, const std::string& sym, std::unordered_set<std::string>& visited,
    uint32_t depth, bool allow_unexported_imports, Fn&& fn) {
  if (start_pkg.empty() || depth > 8u || !visited.insert(start_pkg).second) {
    return false;
  }
  if (fn(start_pkg)) {
    return true;
  }
  if (pkg_imp_idx != nullptr) {
    const auto iit = pkg_imp_idx->find(start_pkg);
    if (iit == pkg_imp_idx->end()) {
      return false;
    }
    const PkgImportExportIndex& ie = iit->second;
    bool follow_imports = allow_unexported_imports;
    for (const lang::PackageExportDecl* exp : ie.exports) {
      if (exp->package_name == "*" && (exp->symbol_name == "*" || exp->symbol_name == sym)) {
        follow_imports = true;
      }
    }
    if (follow_imports) {
      for (const lang::ImportDecl* imp : ie.imports) {
        if ((imp->symbol_name == "*" || imp->symbol_name == sym) &&
            VisitPackageGraphIndexed(elab, pkg_imp_idx, imp->package_name, sym, visited, depth + 1u,
                                     false, fn)) {
          return true;
        }
      }
    }
    for (const lang::PackageExportDecl* exp : ie.exports) {
      if (exp->package_name != "*" && (exp->symbol_name == "*" || exp->symbol_name == sym) &&
          VisitPackageGraphIndexed(elab, pkg_imp_idx, exp->package_name, sym, visited, depth + 1u,
                                   false, fn)) {
        return true;
      }
    }
    return false;
  }
  const auto pit = elab.packages.find(start_pkg);
  if (pit == elab.packages.end() || pit->second == nullptr) {
    return false;
  }
  const auto& items = pit->second->items;
  bool follow_imports = allow_unexported_imports;
  for (const lang::ModuleItem& item : items) {
    if (const auto* exp = std::get_if<lang::PackageExportDecl>(&item.node);
        exp != nullptr && exp->package_name == "*" &&
        (exp->symbol_name == "*" || exp->symbol_name == sym)) {
      follow_imports = true;
    }
  }
  for (const lang::ModuleItem& item : items) {
    if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
        follow_imports && imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == sym)) {
      if (VisitPackageGraphIndexed(elab, nullptr, imp->package_name, sym, visited, depth + 1u,
                                   false, fn)) {
        return true;
      }
    } else if (const auto* exp = std::get_if<lang::PackageExportDecl>(&item.node);
               exp != nullptr && exp->package_name != "*" &&
               (exp->symbol_name == "*" || exp->symbol_name == sym)) {
      if (VisitPackageGraphIndexed(elab, nullptr, exp->package_name, sym, visited, depth + 1u,
                                   false, fn)) {
        return true;
      }
    }
  }
  return false;
}

template <typename Fn>
[[nodiscard]] bool VisitPackageGraph(const lang::ElaboratedDesign& elab,
                                     const std::string& start_pkg, const std::string& sym,
                                     std::unordered_set<std::string>& visited, uint32_t depth,
                                     bool allow_unexported_imports, Fn&& fn) {
  return VisitPackageGraphIndexed(elab, nullptr, start_pkg, sym, visited, depth,
                                  allow_unexported_imports, std::forward<Fn>(fn));
}

/// Stateful multi-pass AST-to-`ir::SimDesign` lowerer (split across `lower_*.cpp` TUs).
class Lowerer {
 public:
  Lowerer(const lang::SourceManager& sources, const lang::ElaboratedDesign& elab,
          DiagnosticBag* diags = nullptr, bool vcs_compat_ops = false,
          bool preserve_port_signals = false,
          std::unordered_set<std::string> protected_modules = {},
          const HrefManifest* href_manifest = nullptr,
          const std::unordered_set<std::string>* stub_port_preserve_modules = nullptr,
          bool force_single_instance_templates = false)
      : sources_(sources),
        elab_(elab),
        diags_(diags),
        vcs_compat_ops_(vcs_compat_ops),
        preserve_port_signals_(preserve_port_signals),
        protected_modules_(std::move(protected_modules)),
        href_manifest_(href_manifest),
        stub_port_preserve_modules_(stub_port_preserve_modules),
        force_single_instance_templates_(force_single_instance_templates) {}

  /// Executes the full 6-pass lowering pipeline and returns the immutable simulation IR.
  Result<ir::SimDesign> Run(std::span<const lang::ModuleItem> unit_items = {},
                            std::span<const lang::Token> tokens = {},
                            const std::unordered_map<std::string, lang::NetKind>& net_types = {},
                            const UnitDirectiveInfo* directives = nullptr);

 private:
  using PendingCovergroup = detail::PendingCovergroup;
  using PendingSubprogram = detail::PendingSubprogram;
  using StructFieldChain = detail::StructFieldChain;
  using ClassParamEnv = detail::ClassParamEnv;
  using CollectedClass = detail::CollectedClass;
  using ConstraintReduceCtx = detail::ConstraintReduceCtx;
  using AssocKeyInfo = detail::AssocKeyInfo;
  using FixedArrayPair = detail::FixedArrayPair;
  using ParsedTimeLiteral = detail::ParsedTimeLiteral;
  using PendingGlobalInit = detail::PendingGlobalInit;
  using SynthesizedCtor = detail::SynthesizedCtor;
  using ScopedGenCtx = detail::ScopedGenCtx;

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

  [[nodiscard]] ir::IrExprPtr ClassParameter(ClassId cid, const std::string& name, SourceLoc loc,
                                             bool search_enclosing = false) const;
  template <typename Fn>
  [[nodiscard]] bool ForEachEnclosingClass(ClassId start, Fn&& fn) const {
    if (!start.IsValid()) {
      return false;
    }
    ClassId enc = (start.Index() < enclosing_class_by_id_.size())
                      ? enclosing_class_by_id_[start.Index()]
                      : ClassId::Invalid();
    for (uint32_t depth = 0u; depth < 32u && enc.IsValid() && enc.Index() < design_.classes.size();
         ++depth) {
      ClassId base_walk = enc;
      for (uint32_t bdepth = 0u;
           bdepth < 32u && base_walk.IsValid() && base_walk.Index() < design_.classes.size();
           ++bdepth) {
        if (fn(base_walk)) {
          return true;
        }
        base_walk = design_.classes[base_walk.Index()].base_class;
      }
      enc = (enc.Index() < enclosing_class_by_id_.size()) ? enclosing_class_by_id_[enc.Index()]
                                                          : ClassId::Invalid();
    }
    return false;
  }
  [[nodiscard]] bool IsEnclosedByClass(ClassId inner, ClassId outer) const noexcept;
  [[nodiscard]] std::optional<lang::ResolvedType> LookupEnclosingClassType(
      ClassId start, const std::string& name) const;
  [[nodiscard]] std::optional<std::pair<ClassId, SignalId>> LookupEnclosingStaticField(
      ClassId start, const std::string& name) const;
  [[nodiscard]] std::optional<std::pair<ClassId, uint32_t>> LookupEnclosingStaticMethod(
      ClassId start, const std::string& name) const;
  [[nodiscard]] std::optional<Logic4> LookupEnclosingValParam(ClassId start,
                                                              const std::string& name) const;
  [[nodiscard]] std::optional<Logic4> LookupClassOrEnclosingValParam(ClassId start,
                                                                     const std::string& name) const;
  [[nodiscard]] std::optional<SignalId> LookupClassOrEnclosingStaticField(
      const ir::SimClassDef* target_cls, const std::string& name) const;
  [[nodiscard]] std::optional<uint32_t> ResolvePureConstraintCallee(
      const lang::Expr& ce, std::optional<size_t> cs, const std::string& cp,
      const LocalFrameBuilder* cfb, const ir::SimClassDef* ccls) const;
  [[nodiscard]] std::optional<double> LookupEnclosingRealParam(ClassId start,
                                                               const std::string& name) const;
  [[nodiscard]] ir::IrExprPtr LookupEnclosingClassParamExpr(ClassId start, const std::string& name,
                                                            SourceLoc loc) const;
  [[nodiscard]] std::optional<ClassConstArrayParam> LookupConstArrayParamForExpr(
      const lang::Expr& rhs, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      const std::string& pkg_ctx) const;
  [[nodiscard]] std::optional<ClassConstArrayParam> LookupModuleScopeConstArrayParam(
      size_t sidx, const std::string& name) const;
  [[nodiscard]] std::optional<ClassConstArrayParam> EvalParamDeclConstArray(
      const lang::ParamDecl& pd, std::optional<size_t> sidx, const std::string& pkg_scope) const;
  [[nodiscard]] std::optional<ClassConstArrayParam> EvalConstArrayLocalParamNd(
      const lang::ResolvedType& ert, std::span<const lang::RangeDim> dims,
      const lang::Expr& init_expr, size_t eval_sidx, const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerSingleEvalConstArrayIndexNd(
      const lang::IndexExpr& node, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx, SourceLoc loc);
  [[nodiscard]] std::vector<ir::ClassFieldDim> BuildUnpackedDimsMeta(
      const lang::DataType* dt, std::span<const lang::RangeDim> var_udims,
      const lang::ResolvedType& rt, std::optional<size_t> owner_sidx, size_t eval_sidx,
      const LocalFrameBuilder* fb = nullptr);
  [[nodiscard]] std::vector<ir::ClassFieldDim> BuildSignalUnpackedDimsMeta(
      const std::vector<lang::ResolvedUnpackedDim>& resolved_udims,
      const lang::VarDecl* var_decl, size_t ctx_idx);
  [[nodiscard]] std::optional<SignalId> LookupScopedStaticHvlSignal(
      const lang::IdentExpr& id, std::optional<size_t> sidx) const;
  struct IndexedArrayReceiverInfo {
    ir::HvlKind collection_kind = ir::HvlKind::kNone;
    uint32_t elem_width = 32u;
    bool elem_signed = true;
    bool elem_four_state = false;
    bool elem_is_string = false;
    bool elem_is_real = false;
    bool index_is_string = false;
    ClassId elem_class_id = ClassId::Invalid();
    lang::ResolvedType elem_rt;
    bool is_assoc = false;
    ir::IrExprPtr prebuilt_collection_expr;
  };
  [[nodiscard]] std::optional<Result<IndexedArrayReceiverInfo>> TryResolveIndexedArrayMethodReceiver(
      const lang::IndexExpr& bix, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx, SourceLoc loc, bool require_write_acl = false);
  [[nodiscard]] std::optional<Result<IndexedArrayReceiverInfo>> TryResolveStaticOrMemberArrayReceiver(
      const lang::Expr& base, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx, bool require_write_acl, SourceLoc loc);
  [[nodiscard]] std::optional<ir::IrExprPtr> HoistSingleEvalIndexSlot(
      const lang::Expr& index_expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx, SourceLoc loc, uint32_t& out_slot);
  [[nodiscard]] bool IsConstArrayIdentShadowedInLocalOrClass(const std::string& name,
                                                             const LocalFrameBuilder* fb) const;
  [[nodiscard]] bool IsConstArrayIdentShadowedInModule(size_t sidx, const std::string& name) const;
  [[nodiscard]] bool ParentHasWildcardPortMatch(size_t parent_sidx, const std::string& name) const;
  [[nodiscard]] Status HandleBindUnmatchedWildcard(const lang::ElaboratedInstance& celab,
                                                   std::string_view port_name, SourceLoc loc) const;
  template <typename Fn>
  [[nodiscard]] bool VisitPackageGraph(const lang::ElaboratedDesign& elab,
                                       const std::string& start_pkg, const std::string& sym,
                                       std::unordered_set<std::string>& visited, uint32_t depth,
                                       bool allow_unexported_imports, Fn&& fn) const {
    return detail::VisitPackageGraphIndexed(elab, &pkg_imports_by_pkg_, start_pkg, sym, visited,
                                            depth, allow_unexported_imports, std::forward<Fn>(fn));
  }
  void BuildPackageTypedefIndices();
  void BuildPostPass1Indices();
  void CollectNestedClasses(const lang::ClassDecl& cls, std::string_view prefix,
                            const lang::ElaboratedInstance* owner_inst, const std::string& pkg_name,
                            uint32_t depth = 0u);
  void CollectClassesFromInstance(const lang::ElaboratedInstance& inst);
  void RegisterAllClassDefinitions();
  [[nodiscard]] bool IsUnspecializedTemplate(ClassId cid) const noexcept;
  [[nodiscard]] std::string_view StripPkgPrefix(std::string_view raw) const;
  [[nodiscard]] std::shared_ptr<const lang::AggregateConstValue> LookupAggregateParam(
      const lang::IdentExpr& id, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::shared_ptr<const lang::AggregateConstValue> EvalStaticAggregateAssignPattern(
      const lang::AssignPatternExpr& pat, const lang::ResolvedType& rt, size_t sidx,
      const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::shared_ptr<const lang::AggregateConstValue> EvalStaticAggregateParam(
      const lang::Expr& expr, const lang::ResolvedType& rt, size_t sidx,
      const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<lang::AggregateConstValue> TryEvalAggregateMember(
      const lang::Expr& expr, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] ir::IrExprPtr TryLowerAggregateParamMember(const lang::Expr& expr,
                                                           std::optional<size_t> sidx,
                                                           LocalFrameBuilder* fb,
                                                           const std::string& pkg_ctx,
                                                           SourceLoc loc);
  [[nodiscard]] ir::IrExprPtr TryLowerDynamicAggregateParamMember(const lang::Expr& expr,
                                                                  std::optional<size_t> sidx,
                                                                  LocalFrameBuilder* fb,
                                                                  const std::string& pkg_ctx,
                                                                  SourceLoc loc);
  void PopulateClassArrayParamFromAggregate(ClassParamEnv& penv, const std::string& name,
                                            const lang::ResolvedType& elem_rt,
                                            const lang::AggregateConstValue& agg) const;
  [[nodiscard]] bool ResolveSingleClassSpecArg(
      const lang::ClassParamArg& arg, const lang::ParamDecl* pdecl, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb, lang::ClassSpecArg& sa,
      const lang::CompactVector<lang::RangeDim>** out_udims = nullptr,
      const std::string& param_owner_pkg = {}) const;
  [[nodiscard]] Result<ir::BlockIrStmt> LowerFixedArrayFromConstParam(
      ArrayId aid, const ClassConstArrayParam& ca, bool non_blocking, SourceLoc loc) const;
  [[nodiscard]] std::optional<ClassId> LookupClassByName(std::string_view name,
                                                         std::optional<size_t> sidx,
                                                         std::string_view explicit_pkg = {}) const;
  void CollectOutOfBlockConstraints(const lang::ElaboratedInstance& inst,
                                    std::vector<const lang::ConstraintDecl*>& out) const;
  void BuildAllConstraintClassIrs();
  Result<ir::ConstraintExprPtr> LowerConstraintExpr(
      const lang::Expr& expr, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures);
  Result<ir::ConstraintExprPtr> CaptureOuterConstraintExpr(
      const lang::Expr& cap_expr, const std::string& hint_name, std::optional<size_t> sidx,
      LocalFrameBuilder* fb, const std::string& pkg_ctx,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc);
  std::optional<Result<ir::ConstraintExprPtr>> TryInlinePureConstraintCall(
      const lang::CallExpr& call, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc);
  Result<ir::ConstraintItem> LowerConstraintItem(
      const lang::AstConstraintItem& item, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures);
  const ir::SimClassDef* InferClassDefOfExpr(const lang::Expr& e, std::optional<size_t> sidx,
                                             const LocalFrameBuilder* fb) const;
  bool IsScalarClassMemberExpr(const lang::Expr& mem_expr, std::optional<size_t> sidx,
                               const LocalFrameBuilder* fb) const;
  std::optional<struct OuterArrayCapture> DetectOuterConstraintArray(
      const lang::Expr& orig_e, const ir::SimClassDef* target_cls, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb) const;
  std::optional<Result<ir::ConstraintExprPtr>> TryLowerOuterConstraintArrayIndex(
      const lang::IndexExpr& ix, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc);
  std::optional<lang::ResolvedType> ResolveCrvBasePackedType(const lang::Expr& base_ast,
                                                             const ir::SimClassDef* target_cls,
                                                             std::optional<size_t> sidx,
                                                             const LocalFrameBuilder* fb) const;
  Result<ir::ConstraintExprPtr> LowerCrvPackedBitOrSlice(
      const lang::Expr& base_ast, ir::ConstraintExprPtr base_e,
      std::optional<lang::SliceKind> slice_kind, ir::ConstraintExprPtr idx_or_lhs,
      ir::ConstraintExprPtr rhs_opt, const ir::SimClassDef* target_cls, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb, SourceLoc loc) const;
  Result<ir::CCastExpr> ResolveCrvCastExpr(const lang::CastExpr& cast, ir::ConstraintExprPtr op,
                                           std::optional<size_t> sidx, size_t eval_sidx,
                                           const LocalFrameBuilder* fb, SourceLoc loc) const;
  const ir::SimClassDef* ResolveExprClassDef(const lang::Expr& e, std::optional<size_t> sidx,
                                             const LocalFrameBuilder* fb) const;
  const ir::SimClassDef* ResolveExprClassDefUncached(const lang::Expr& e,
                                                     std::optional<size_t> sidx,
                                                     const LocalFrameBuilder* fb) const;
  const ir::SimClassDef* ResolveExprClassDefComplex(const lang::Expr& e, std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const;
  const ir::SimClassDef* ResolveMethodReceiverClassDef(const lang::Expr& e,
                                                       std::optional<size_t> sidx,
                                                       const LocalFrameBuilder* fb) const;
  const ir::SimClassDef* ResolveSubprogramReturnClassDef(uint32_t sub_id) const;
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
  void InstantiateBareDefaultClassSpec(std::span<const lang::ScopeSegment> chain, size_t ci,
                                       std::optional<size_t> sidx);
  void InstantiateNestedClassSpec(std::string_view base_name,
                                  const std::vector<lang::ClassParamArg>& ast_args);
  void ScanClassMethodAndFieldSpecs(ClassId cid, const lang::ClassDecl& cls,
                                    std::optional<size_t> owner_sidx);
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
  Status ValidateInterfaceContracts(ClassId cid);
  Status ValidateClassHierarchy();
  Result<ir::RandomizeIrExpr> LowerRandomizeCall(const lang::CallExpr& call,
                                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                 const std::string& pkg_ctx);
  [[nodiscard]] bool HasLocalScopeRoot(const lang::Expr& expr) const;
  Result<ir::ConstraintExprPtr> LowerLocalScopeConstraintExpr(
      const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx, std::vector<std::pair<std::string, ir::IrExprPtr>>& captures);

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
  std::optional<Result<ir::ConstraintExprPtr>> TryLowerConstraintPackedStructMember(
      const lang::Expr& expr, const ir::SimClassDef* target_cls,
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
  void BindDefaultClassParam(ClassParamEnv& penv, const lang::ParamDecl& p) const;
  void BindDefaultClassParams(ClassId cid, const lang::ClassDecl& cls);
  [[nodiscard]] bool IsExplicitIntegralParamType(const lang::DataType& dt,
                                                 std::optional<size_t> sidx = std::nullopt) const;
  [[nodiscard]] Logic4 CoerceClassParamLogic(const lang::DataType& dt, const Logic4& val) const;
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
  [[nodiscard]] ResolvedBaseTypedef ResolveTypedefChainForBase(ClassId cid,
                                                               std::string_view raw_name,
                                                               std::optional<size_t> sidx) const;
  ClassId ResolveOrInstantiateClassSpec(std::string_view base_name,
                                        const std::vector<lang::ClassParamArg>& args,
                                        std::optional<size_t> sidx, bool allow_instantiate);
  ClassId ResolveBaseClassId(ClassId cid, const lang::ClassDecl& cls);
  ClassId ResolveClassBaseRef(const lang::ClassBaseRef& ref, std::optional<size_t> sidx);
  void RegisterClassStaticField(ir::SimClassDef& def, const lang::VarDecl& f);
  SignalId RegisterStaticLocalSignal(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                                     std::string name, std::string full_path,
                                     std::optional<size_t> sidx);
  Status EmitClassStaticInitProcess();
  std::optional<ClassId> ResolveScopedClassChain(const std::vector<lang::ScopeSegment>& scope_chain,
                                                 std::string_view package_scope,
                                                 std::optional<size_t> sidx,
                                                 SourceLoc loc = SourceLoc::Unknown()) const;
  std::optional<ClassId> ResolveScopedClassTarget(const lang::IdentExpr& id,
                                                  std::optional<size_t> sidx,
                                                  SourceLoc loc = SourceLoc::Unknown()) const;
  std::optional<ir::IrExprPtr> TryLowerScopedStaticExpr(const lang::IdentExpr& id,
                                                        std::optional<size_t> sidx,
                                                        SourceLoc loc) const;
  std::optional<ir::IrLvalue> TryLowerScopedStaticLval(const lang::IdentExpr& id,
                                                       std::optional<size_t> sidx,
                                                       SourceLoc loc = SourceLoc::Unknown()) const;
  std::optional<uint32_t> TryResolveScopedClassMethod(const lang::IdentExpr& id,
                                                      std::optional<size_t> sidx,
                                                      SourceLoc loc = SourceLoc::Unknown()) const;
  [[nodiscard]] bool ParseBuiltinAssocKeyType(std::string_view raw, std::optional<size_t> sidx,
                                              uint32_t& out_width, bool& out_signed) const;
  [[nodiscard]] std::optional<AssocKeyInfo> TryResolveAssocKeyDim(
      const lang::RangeDim& ud, std::optional<size_t> sidx = std::nullopt);
  [[nodiscard]] std::optional<AssocKeyInfo> TryResolveAssocArrayExpr(
      const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      const std::string& pkg_ctx) const;
  Result<ir::IrStmtPtr> LowerForeachStmt(const lang::ForeachStmt& node, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                         SourceLoc loc);
  std::optional<uint32_t> RegisterEnumType(const lang::ResolvedType& rt);
  void BindLocalEnumLiterals(const lang::ResolvedType& type, LocalFrameBuilder* fb);
  Status BindBlockLocalTypedefs(std::span<const std::unique_ptr<lang::TypedefDecl>> tds,
                                std::optional<size_t> sidx, LocalFrameBuilder* fb, bool check_enum);
  Status CheckEnumDeclarations(std::span<const lang::ModuleItem> unit_items) const;
  Status CheckLocalEnum(const lang::DataType& type, const lang::ResolvedType& resolved,
                        const lang::Expr* init, std::optional<size_t> sidx,
                        const LocalFrameBuilder* fb);
  Status CheckEnumAssignment(const ir::IrLvalue& lhs, const lang::Expr& rhs, bool compound,
                             std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  uint32_t AddLocalSlot(LocalFrameBuilder& fb, std::string name, const lang::ResolvedType& rt,
                        Logic4 init, const std::vector<lang::RangeDim>& unpacked_dims = {},
                        std::optional<size_t> sidx = std::nullopt,
                        const lang::DataType* ast_dt = nullptr);
  struct ClassFieldUnpackedInfo {
    ir::HvlKind hk = ir::HvlKind::kNone;
    bool is_array = false;
    bool is_dyn_array = false;
    bool key_is_str = false;
    ClassId key_cid = ClassId::Invalid();
    std::optional<uint32_t> key_eid;
    uint32_t fixed_arr_sz = 0u;
    int64_t fixed_arr_lo = 0;
    bool fixed_arr_desc = false;
    std::vector<ir::ClassFieldDim> fm_udims;
    std::vector<lang::ResolvedUnpackedDim> resolved_udims;
  };
  [[nodiscard]] ClassFieldUnpackedInfo ResolveClassFieldUnpackedDims(
      const lang::VarDecl& f, const lang::ResolvedType& frt, std::optional<size_t> owner_sidx,
      size_t eval_sidx);
  uint32_t AddTypedLocalSlot(LocalFrameBuilder& fb, std::string name, const lang::DataType& dt,
                             const lang::CompactVector<lang::RangeDim>& var_udims,
                             const lang::ResolvedType& rt, Logic4 init_val, uint32_t total_udims,
                             std::optional<size_t> sidx);
  uint32_t AddBlockLocalSlot(LocalFrameBuilder& fb, const lang::VarDecl& lv,
                             const lang::ResolvedType& lrt, uint32_t total_udims,
                             std::optional<size_t> sidx);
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
  void PreScanPortCollapse();
  void PopulateChildWriterCounts(size_t ctx_idx);
  [[nodiscard]] bool HasPortDelayToken(SourceLoc name_loc) const noexcept;
  [[nodiscard]] bool IsParentSignalInClocking(size_t parent_ctx_idx, const std::string& parent_name,
                                              SignalId psig_id) const noexcept;
  [[nodiscard]] bool TryCollapsePort(
      size_t ctx_idx, size_t parent_ctx_idx, const lang::ElaboratedSignal& eff_port,
      const std::unordered_map<std::string, PortConnEntry>& port_conn_map,
      const lang::PortDecl* port_decl, const lang::ElaboratedSignal* body_sig,
      bool esig_is_borrowed);
  struct PortSyntax;
  Result<size_t> AllocateScopeTree(const lang::ElaboratedInstance& inst, ScopeId parent_scope,
                                   std::optional<size_t> parent_ctx_idx,
                                   const PortSyntax& port_syntax);
  Status CheckProceduralTarget(const ir::IrLvalue& target, SourceLoc loc) const;
  Status CheckProceduralArrayTarget(ArrayId array, SourceLoc loc) const;
  void AllocateImplicitNets(size_t index, const lang::ElaboratedInstance& inst, lang::NetKind kind);
  void AllocateSignalOrArray(size_t ctx_idx, const lang::ElaboratedSignal& esig, bool is_port,
                             bool esig_is_borrowed = true);
  [[nodiscard]] const lang::ResolvedType* InternScopeType(const lang::ResolvedType& rt,
                                                          bool is_borrowed) {
    const bool needs_norm = !rt.is_packed && !rt.is_union && !rt.struct_fields.empty();
    if (is_borrowed && !needs_norm) {
      return &rt;
    }
    lang::ResolvedType& pooled = owned_types_.emplace_back(rt);
    if (needs_norm) {
      NormalizeUnpackedStructLayout(pooled);
    }
    return &pooled;
  }
  NetId EnsureBackingNet(SignalId sig_id);
  ir::NetDriverTarget AllocNetDriver(SignalId phys_sig, uint32_t slice_lsb, uint32_t width,
                                     SourceLoc loc);
  Status ResolveParentInoutByName(size_t parent_idx, const std::string& name, uint32_t child_lsb,
                                  uint32_t width, SourceLoc loc, std::vector<InoutSlice>& out);
  Status ResolveParentInoutExpr(size_t parent_idx, const lang::Expr& expr, uint32_t child_lsb,
                                uint32_t expected_width, std::vector<InoutSlice>& out,
                                bool* non_lvalue_fallback = nullptr);
  [[nodiscard]] SignalId FollowCanonicalClockingSignal(SignalId sid) const;
  [[nodiscard]] SignalId ResolveNamedClockingSignal(size_t sc_idx, const std::string& name) const;
  [[nodiscard]] SignalId ResolveClockingSignalExpr(size_t sidx, const lang::Expr* expr) const;
  [[nodiscard]] SignalId TryBindPartialInoutClockingSignal(size_t sidx,
                                                           const lang::ClockingSignalDecl& csig,
                                                           SourceLoc loc);
  Status RegisterAllClockingBlocksEnhanced();
  void PopulateInstanceArrays(size_t ctx_idx, const lang::ElaboratedInstance& inst);
  struct ResolvedInstanceArrayBase {
    size_t owner_sidx = 0u;
    const InstanceArrayCtx* array = nullptr;
    std::string key;
    std::string modport;
  };
  struct ResolvedIfaceTarget {
    std::optional<size_t> scope_idx;
    std::optional<InstanceArrayCtx> dyn_array;
    const lang::Expr* dyn_index_expr = nullptr;
    size_t owner_sidx = 0u;
    std::string key;
    std::string modport;
    std::string oob_error;
  };
  struct PendingInterfacePort {
    size_t ctx_idx = 0u;
    size_t parent_ctx_idx = 0u;
    const lang::ElaboratedSignal* port = nullptr;
    const lang::Expr* conn_expr = nullptr;
    const lang::GenerateContext* gen_ctx = nullptr;
    bool is_explicit_iface = false;
  };
  [[nodiscard]] bool IsHierHeadShadowedFull(const std::string& head, std::optional<size_t> sidx,
                                            const LocalFrameBuilder* fb,
                                            bool ignore_implicit_nets = false) const;
  [[nodiscard]] std::optional<ResolvedInstanceArrayBase> ResolveInstanceArrayBase(
      const lang::Expr& base_expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<ResolvedIfaceTarget> ResolveHierarchicalIfaceExpr(
      const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      bool allow_modport_suffix = true, bool require_interface = true) const;
  bool DeferInterfacePortIfEligible(size_t ctx_idx, size_t parent_ctx_idx,
                                    const lang::ElaboratedSignal& port, const lang::Expr* conn_expr,
                                    const lang::GenerateContext* gen_ctx);
  void ResolveDeferredInterfacePorts();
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
  [[nodiscard]] std::optional<size_t> FindInterfaceScopeForExprUncached(
      const lang::Expr& base_expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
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
  enum class ClockingLookupDir : uint8_t {
    kAny = 0,
    kRead,
    kWrite,
  };
  struct ResolvedVifClocking {
    const ir::SimClockingBlock* ir_cb = nullptr;
    uint64_t skew = 0;
    uint32_t signal_width = 64u;
    bool direction_mismatch = false;
  };
  [[nodiscard]] std::string ResolveVifInterfaceType(const lang::Expr& base_expr,
                                                    std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<ResolvedVifClocking> LookupVifClocking(
      const lang::Expr& vif_base, std::string_view cb_name, std::string_view sig_name,
      ClockingLookupDir dir, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<uint32_t> ResolveCycleDelayClocking(std::optional<size_t> sidx) const;
  [[nodiscard]] std::pair<SignalId, ir::IrEdge> ResolveCycleDelayClock(
      std::optional<size_t> sidx) const;
  [[nodiscard]] std::optional<std::pair<SignalId, ir::IrEdge>> ResolveClockingDriveClock(
      const lang::Expr& lhs_expr, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb = nullptr) const;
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
  void LowerSubprogramSignature(const PendingSubprogram& ps, ir::SimSubprogram& ir_sub,
                                LocalFrameBuilder& fb, const std::string& eff_pkg);
  void LowerPureSubprogramStubSignature(const PendingSubprogram& ps);
  Status LowerAllSubprogramBodies();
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
  Result<ir::IrExprPtr> LowerArrayFieldDim(const lang::AssignPatternExpr& pattern,
                                           const lang::ResolvedStructField& field, size_t dim_idx,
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
  [[nodiscard]] SignalId EnsureArrayElemNetBridge(ArrayId aid, uint32_t linear_idx, SourceLoc loc);
  [[nodiscard]] std::optional<ir::NetDriverTarget> TryAllocNetDriverForLval(const ir::IrLvalue& lv,
                                                                            SourceLoc loc);
  [[nodiscard]] bool LvalHasNetDriverTarget(const ir::IrLvalue& lv) const noexcept;
  void EmitSignalAlias(size_t ctx_idx, const std::string& name, SignalId target, NetKind nk,
                       bool is_port, bool is_input_port, bool is_inout);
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
  struct ClockingStructRoot {
    const lang::Expr* root_expr = nullptr;
    const lang::ResolvedType* root_rt = nullptr;
    size_t chain_start = 0u;
  };
  [[nodiscard]] std::optional<ClockingStructRoot> ResolveClockingStructRoot(
      const lang::Expr* cur, std::span<const lang::Expr* const> nodes,
      std::span<const std::string_view> chain, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb) const;
  struct UninstantiatedIfaceMemberInfo {
    lang::ResolvedType leaf_rt;
    std::vector<lang::ResolvedUnpackedDim> udims;
    bool is_string = false;
  };
  [[nodiscard]] const lang::ResolvedType* InferCallReturnStructType(
      const lang::CallExpr& call, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<uint32_t> TryResolveHierarchicalSubprogram(
      const lang::MemberExpr& mem, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<UninstantiatedIfaceMemberInfo> TryResolveUninstantiatedIfaceMember(
      const lang::Expr& base_expr, std::string_view member_name, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerMemberBitsCall(
      const lang::Expr& arg, const lang::MemberExpr& mem, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb, SourceLoc loc) const;
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerSingleEvalConstArrayIndex(
      const lang::IndexExpr& node, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      const std::string& pkg_ctx, SourceLoc loc);
  void TryEmitMixedArrayInnerFixedInit(size_t ctx_idx, SignalId sid,
                                       const std::vector<lang::ResolvedUnpackedDim>& eff_udims,
                                       const lang::ResolvedType& sig_type, SourceLoc loc);
  std::optional<StructFieldChain> TryResolveStructMemberChain(const lang::Expr& expr,
                                                              std::optional<size_t> sidx,
                                                              const LocalFrameBuilder* fb) const;
  Result<FlattenedStructOffset> FlattenStructIndexHops(uint32_t base_lsb,
                                                       std::span<const StructArrayIndexHop> hops,
                                                       std::optional<size_t> sidx,
                                                       LocalFrameBuilder* fb,
                                                       const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerStructMemberChainRead(StructFieldChain chain,
                                                   std::optional<size_t> sidx,
                                                   LocalFrameBuilder* fb,
                                                   const std::string& pkg_ctx, SourceLoc loc,
                                                   const lang::Expr* leaf_expr = nullptr);
  Result<ir::IrLvalue> LowerStructMemberChainLval(const StructFieldChain& chain,
                                                  std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                  SourceLoc loc, bool allow_const_ref,
                                                  const lang::Expr* leaf_expr = nullptr);
  [[nodiscard]] const lang::DataType* ChaseTypedefAst(const lang::DataType* dt,
                                                      std::string& cur_pkg,
                                                      std::optional<size_t>& eff_sidx,
                                                      const LocalFrameBuilder* fb,
                                                      ClassId* active_cls_io = nullptr) const;
  [[nodiscard]] const lang::DataType* ChaseTypedefAstWithBlocks(
      const lang::DataType* dt, std::string& cur_pkg, std::optional<size_t>& eff_sidx,
      const LocalFrameBuilder* fb, ClassId* active_cls_io = nullptr) const;
  [[nodiscard]] const lang::DataType* ResolveSignalAstType(SignalId sid) const;
  [[nodiscard]] const lang::DataType* ResolveClassFieldAstType(ClassId owner,
                                                               std::string_view fname) const;
  void CollectStructFieldSubHandleOffsets(const lang::Expr& lhs_ast, const StructFieldChain& chain,
                                          std::optional<size_t> sidx, const LocalFrameBuilder* fb,
                                          std::vector<uint32_t>& offs,
                                          std::vector<ir::HvlKind>& kinds) const;
  [[nodiscard]] bool HasInnerNonPackageBinding(const lang::IdentExpr& id,
                                               std::optional<size_t> sidx,
                                               const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<ClassId> ResolveArrayElemClassId(ArrayId aid,
                                                               const lang::ResolvedType* elem,
                                                               std::optional<size_t> sidx) const;
  struct StructContainerLazyGuard {
    Lowerer* self = nullptr;
    std::vector<const lang::Expr*> hoisted_keys;
    std::vector<ir::IrStmtPtr> pre_stmts;
    explicit StructContainerLazyGuard(Lowerer* s) noexcept : self(s) {}
    ~StructContainerLazyGuard() {
      if (self != nullptr) {
        for (const lang::Expr* k : hoisted_keys) {
          self->hoisted_expr_slots_.erase(k);
        }
      }
    }
    StructContainerLazyGuard(const StructContainerLazyGuard&) = delete;
    StructContainerLazyGuard& operator=(const StructContainerLazyGuard&) = delete;
  };
  void PopulateIndexedNewContainerMeta(const ir::IrLvalue& lhs, const lang::Expr& lhs_ast,
                                       std::optional<size_t> sidx, const LocalFrameBuilder* fb,
                                       ir::HvlNewIrExpr& hn) const;
  Status PrepareStructContainerLazyInit(const lang::Expr& lhs_expr, StructContainerLazyGuard& guard,
                                        std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                        const std::string& pkg_ctx, SourceLoc loc);
  ir::IrStmtPtr WrapStructContainerLazyInit(std::vector<ir::IrStmtPtr> pre_stmts,
                                            ir::AssignIrStmt asgn, SourceLoc loc) const;
  [[nodiscard]] StructLeafHandleInfo ResolveStructChainLeafHandle(
      const lang::Expr& expr, const StructFieldChain& chain, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb) const;
  void CollectStructHandleOffsets(const lang::DataType* ast_dt, const lang::ResolvedType& rt,
                                  std::optional<size_t> sidx, std::string_view var_name,
                                  std::vector<uint32_t>& out) const;
  [[nodiscard]] const ir::SimClassDef* ResolveIndexExprClassDef(const lang::IndexExpr& idx,
                                                                std::optional<size_t> sidx,
                                                                const LocalFrameBuilder* fb) const;
  void BindFixedScalarHandleSignal(ir::SimSignal& signal, const lang::RangeDim& dim, size_t sidx);
  std::optional<Result<ir::IrExprPtr>> TryLowerStructFieldIndexRead(const lang::Expr& expr,
                                                                    std::optional<size_t> sidx,
                                                                    LocalFrameBuilder* fb,
                                                                    const std::string& pkg_ctx);
  std::optional<Result<ir::IrExprPtr>> TryLowerStructContainerIndexRead(const lang::Expr& expr,
                                                                        const lang::IndexExpr& node,
                                                                        std::optional<size_t> sidx,
                                                                        LocalFrameBuilder* fb,
                                                                        const std::string& pkg_ctx);
  std::optional<Result<ir::IrLvalue>> TryLowerStructFieldIndexLval(const lang::Expr& expr,
                                                                   std::optional<size_t> sidx,
                                                                   LocalFrameBuilder* fb,
                                                                   SourceLoc loc,
                                                                   bool allow_const_ref);
  [[nodiscard]] size_t ComputeExprUnpackedRank(const lang::Expr& base, std::optional<size_t> sidx,
                                               const LocalFrameBuilder* fb) const;
  std::optional<lang::ResolvedType> InferLhsStructTypeOwned(const lang::Expr& lhs,
                                                            std::optional<size_t> sidx,
                                                            const LocalFrameBuilder* fb) const;
  std::optional<Result<ir::IrExprPtr>> TryLowerStructFieldAssignPattern(
      const lang::Expr& lhs, const lang::AssignPatternExpr& pat, std::optional<size_t> sidx,
      LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc);
  std::optional<lang::ResolvedType> InferHvlCollectionHint(const lang::Expr& lhs_expr,
                                                           const ir::IrLvalue& lhs,
                                                           std::optional<size_t> sidx,
                                                           const LocalFrameBuilder* fb) const;
  Result<ir::IrExprPtr> LowerAssignRhsExpr(const lang::Expr& lhs_expr, const ir::IrLvalue& lhs,
                                           const lang::Expr& rhs_expr,
                                           const lang::ResolvedType* struct_hint,
                                           std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                           const std::string& pkg_ctx);
  const lang::ResolvedType* InferBaseStructType(const lang::Expr& expr, std::optional<size_t> sidx,
                                                const LocalFrameBuilder* fb) const;
  const lang::ResolvedType* InferBaseStructTypeUncached(const lang::Expr& expr,
                                                        std::optional<size_t> sidx,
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
  [[nodiscard]] std::optional<Result<ir::IrStmtPtr>> TryLowerHdlXmrStmt(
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
  const lang::ResolvedType* LookupSubprogramArgType(uint32_t sub_id, size_t arg_idx);
  Result<ir::IrLvalue> LowerLvalue(const lang::Expr& expr, std::optional<size_t> sidx,
                                   LocalFrameBuilder* fb, bool allow_const_ref = false);
  void ComposeSliceOntoLval(ir::IrLvalue& lv, uint32_t add_lsb, uint32_t new_width,
                            ir::IrExprPtr dyn_lsb) const;
  Status ComposePackedIndexSelectsOntoLval(ir::IrLvalue& lv, const lang::ResolvedType* elem_rt,
                                           std::span<const lang::Expr* const> packed_idxs,
                                           std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                           const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerAssignmentExpr(const lang::AssignExpr& node,
                                            std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                            const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerExpr(const lang::Expr& expr, std::optional<size_t> sidx,
                                  LocalFrameBuilder* fb, const lang::ResolvedType* struct_hint,
                                  const std::string& pkg_ctx);
  Result<ir::IrExprPtr> LowerExprIndex(const lang::Expr& expr, const lang::IndexExpr& node,
                                       std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                       const std::string& pkg_ctx);
  Result<ir::IrExprPtr> LowerExprCall(const lang::CallExpr& node, std::optional<size_t> sidx,
                                      LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                      SourceLoc loc);
  Result<ir::IrExprPtr> LowerStringLiteralExpr(const lang::StringLiteralExpr& node,
                                               std::optional<size_t> sidx, SourceLoc loc) const;
  std::optional<Result<ir::IrExprPtr>> TryLowerBareClassMethodIdent(std::string_view name,
                                                                    const LocalFrameBuilder* fb,
                                                                    SourceLoc loc) const;
  [[nodiscard]] ir::IrExprPtr TryLowerLocalImportIdent(const lang::IdentExpr& node,
                                                       std::optional<size_t> sidx,
                                                       const LocalFrameBuilder* fb,
                                                       const std::string& pkg_ctx,
                                                       SourceLoc loc) const;
  [[nodiscard]] std::optional<uint32_t> TryResolveLocalImportSubprogram(
      std::string_view name, const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<SignalId> LookupLocalImportHvlSignal(
      std::string_view name, const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::vector<Logic4> LookupConstraintConstArray(const lang::IdentExpr& aid,
                                                               std::optional<size_t> sidx,
                                                               const LocalFrameBuilder* fb,
                                                               const std::string& pkg_ctx) const;
  Result<ir::IrExprPtr> LowerNewExpr(const lang::NewExpr& ne, const ir::IrLvalue& lhs,
                                     const lang::Expr& lhs_ast, std::optional<size_t> sidx,
                                     LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                     SourceLoc loc);
  Result<ir::IrExprPtr> LowerStructAssignPattern(const lang::AssignPatternExpr& pat,
                                                 const lang::ResolvedType& struct_type,
                                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                 const std::string& pkg_ctx, SourceLoc loc);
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
  [[nodiscard]] std::optional<SignalId> LookupStreamPkgSignal(const lang::IdentExpr& id,
                                                              const LocalFrameBuilder* fb,
                                                              const std::string& pkg_ctx) const;
  Result<uint32_t> StreamSliceSize(const lang::StreamExpr& stream, std::optional<size_t> sidx,
                                   const LocalFrameBuilder* fb = nullptr);
  Status CheckStreamAssignment(const ir::IrLvalue& lhs, const ir::IrExpr& rhs,
                               const LocalFrameBuilder* fb = nullptr) const;
  Result<ir::IrExprPtr> LowerStreamExpr(const lang::StreamExpr& se, std::optional<size_t> sidx,
                                        LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                        SourceLoc loc);
  Result<ir::IrLvalue> LowerStreamLvalue(const lang::StreamExpr& se, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb, SourceLoc loc);
  std::optional<Result<ir::IrExprPtr>> TryLowerBitsCall(const lang::CallExpr& call,
                                                        std::optional<size_t> sidx,
                                                        LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx, SourceLoc loc);
  [[nodiscard]] lang::ResolvedUnpackedDim ResolveUnpackedRangeDim(
      const lang::RangeDim& d, size_t eval_sidx, const LocalFrameBuilder* fb = nullptr) const;
  static bool IsCollectionLiteral(const lang::Expr& expr, ir::HvlKind kind);
  Status PopulateCollectionLitPattern(ir::CollectionLitIrExpr& clit,
                                      const lang::AssignPatternExpr& pat,
                                      const lang::ResolvedUnpackedDim* this_dim,
                                      const lang::ResolvedType* elem_hint,
                                      std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                      const std::string& pkg_ctx, SourceLoc loc,
                                      const lang::DataType* leaf_ast_dt = nullptr);
  Result<ir::IrExprPtr> LowerAssignPatternExpr(const lang::AssignPatternExpr& node,
                                               const lang::ResolvedType* struct_hint,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerCollectionLiteral(const lang::Expr& expr, const ir::IrLvalue& lhs,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc,
                                               const lang::Expr* lhs_ast = nullptr);
  Result<ir::IrExprPtr> LowerStructContainerIndexRead(StructFieldChain chain,
                                                      const std::vector<const lang::Expr*>& idxs,
                                                      std::optional<size_t> sidx,
                                                      LocalFrameBuilder* fb,
                                                      const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrLvalue> LowerStructContainerIndexLval(const StructFieldChain& chain,
                                                     const std::vector<const lang::Expr*>& idxs,
                                                     std::optional<size_t> sidx,
                                                     LocalFrameBuilder* fb, SourceLoc loc);
  void PropagateInterfaceVirtualFlags(size_t ci, std::vector<size_t>& chain);
  bool PopulateStructFieldCollectionLit(const lang::Expr& lhs_ast, std::optional<size_t> sidx,
                                        const LocalFrameBuilder* fb, ir::CollectionLitIrExpr& clit,
                                        lang::ResolvedType& elem_rt_out);
  struct FormalDefaultArg {
    const lang::Expr* expr = nullptr;
    const PendingSubprogram* owner_ps = nullptr;
  };
  [[nodiscard]] const PendingSubprogram* FindSubprogramMeta(uint32_t sub_id) const;
  [[nodiscard]] FormalDefaultArg FindFormalDefaultArg(uint32_t sub_id,
                                                      const PendingSubprogram* callee_ps,
                                                      size_t arg_idx) const;
  [[nodiscard]] std::optional<lang::ResolvedType> ResolveFormalCollectionArgHint(
      uint32_t sub_id, const PendingSubprogram* callee_ps, size_t arg_idx);
  Result<ir::IrExprPtr> MaybeMarshalFixedArrayCallArg(uint32_t sub_id,
                                                      const PendingSubprogram* callee_ps,
                                                      size_t arg_idx, ir::IrExprPtr lowered_arg,
                                                      SourceLoc loc);
  struct ResolvedCastTarget {
    enum class Kind { kNone, kType, kWidth, kClassHandle };
    Kind kind = Kind::kNone;
    lang::ResolvedType type;
    int64_t width = 0;
  };
  [[nodiscard]] bool HasDirectScopeTypedef(std::string_view name, std::optional<size_t> sidx,
                                           const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<int64_t> TryEvalCastWidthIdent(const lang::CastExpr& node,
                                                             std::optional<size_t> sidx,
                                                             const LocalFrameBuilder* fb,
                                                             SourceLoc loc) const;
  [[nodiscard]] ResolvedCastTarget ResolveNamedCastTarget(const lang::CastExpr& node,
                                                          std::optional<size_t> sidx,
                                                          const LocalFrameBuilder* fb,
                                                          SourceLoc loc) const;
  [[nodiscard]] std::optional<lang::ResolvedType> ResolveCastPackedType(
      const lang::CastExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      const std::string& pkg_ctx, SourceLoc loc) const;
  [[nodiscard]] Result<Logic4> EvalStaticCastLogic(const lang::CastExpr& cast, size_t sidx,
                                                   const LocalFrameBuilder* fb,
                                                   SourceLoc loc) const;
  [[nodiscard]] bool ResolveCrvPureNamedCast(const lang::CastExpr& ce,
                                             const std::unordered_map<std::string, Logic4>& lparams,
                                             std::optional<size_t> sidx, uint32_t& tw,
                                             std::optional<bool>& ts, SourceLoc loc) const;
  Result<ir::IrExprPtr> LowerCastExprExt(const lang::CastExpr& node, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                         SourceLoc loc);
  [[nodiscard]] bool IsRealOperand(const ir::IrExpr& expr, const LocalFrameBuilder* fb) const;
  [[nodiscard]] bool IsLoweredExprFourState(const ir::IrExpr& e,
                                            const LocalFrameBuilder* fb) const noexcept {
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&e.node); sr != nullptr) {
      return !sr->signal.IsValid() || sr->signal.Index() >= design_.signals.size() ||
             design_.signals[sr->signal.Index()].four_state;
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&e.node); lr != nullptr) {
      return (fb != nullptr && fb->slots != nullptr && lr->slot < fb->slots->size())
                 ? (*fb->slots)[lr->slot].four_state
                 : lr->four_state;
    }
    if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&e.node); ar != nullptr) {
      return !ar->array.IsValid() || ar->array.Index() >= design_.arrays.size() ||
             design_.arrays[ar->array.Index()].elem_four_state;
    }
    if (const auto* sl = std::get_if<ir::SliceIrExpr>(&e.node); sl != nullptr) {
      return sl->four_state;
    }
    if (const auto* ce = std::get_if<ir::CastIrExpr>(&e.node); ce != nullptr) {
      return !ce->to_two_state;
    }
    return true;
  }
  [[nodiscard]] OuterPackedDim ResolveOuterPackedDim(const lang::Expr& base,
                                                     std::optional<size_t> sidx,
                                                     const LocalFrameBuilder* fb,
                                                     const std::string& pkg_ctx) const;
  [[nodiscard]] OuterPackedDim ResolveOuterPackedDimUncached(const lang::Expr& base,
                                                             std::optional<size_t> sidx,
                                                             const LocalFrameBuilder* fb,
                                                             const std::string& pkg_ctx) const;
  [[nodiscard]] ir::IrExprPtr BuildPackedBitLsbExpr(ir::IrExprPtr base_idx,
                                                    const OuterPackedDim& dim, int64_t elem_off,
                                                    SourceLoc loc) const;
  [[nodiscard]] std::pair<int32_t, bool> ResolvePackedBounds(const lang::Expr& base,
                                                             std::optional<size_t> sidx,
                                                             const LocalFrameBuilder* fb,
                                                             const std::string& pkg_ctx) const;
  Result<ir::IrExprPtr> LowerPackedBitSelect(const lang::IndexExpr& node,
                                             std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                             const std::string& pkg_ctx, SourceLoc loc);
  [[nodiscard]] bool IsSliceableHvlCollection(const lang::Expr& ast_base, const ir::IrExpr& ir_base,
                                              std::optional<size_t> sidx,
                                              const LocalFrameBuilder* fb) const;
  [[nodiscard]] bool TryExtractFixedRangeDim(const lang::RangeDim& ud, size_t eval_sidx,
                                             uint32_t& out_size, int64_t& out_lo,
                                             bool& out_desc) const;
  Result<ir::IrExprPtr> LowerPackedSliceExpr(const lang::SliceExpr& node,
                                             std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                             const std::string& pkg_ctx, SourceLoc loc);
  Result<ir::IrExprPtr> LowerInsideExpr(const lang::InsideExpr& node, std::optional<size_t> sidx,
                                        LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                        SourceLoc loc);
  Status CheckNotConstRefWrite(const lang::Expr& expr, const LocalFrameBuilder* fb,
                               SourceLoc loc) const;
  Result<ir::IrExprPtr> LowerCalleeDefaultArg(const PendingSubprogram& ps, const lang::Expr& expr,
                                              const lang::ResolvedType* arg_hint);
  Status LowerOrderedCallArgs(uint32_t sub_id, const std::vector<lang::ExprPtr>& ast_args,
                              const std::vector<std::string>& arg_names, std::optional<size_t> sidx,
                              LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc,
                              std::vector<ir::IrExprPtr>& out_args,
                              std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                              uint64_t* out_default_mask = nullptr);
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
  struct ResolvedSvaNamedDecl {
    const lang::SvaNamedDecl* decl = nullptr;
    const lang::GenerateContext* gen_ctx = nullptr;
  };
  [[nodiscard]] std::optional<std::string> TryFormatGenBlockPrefix(const lang::Expr& expr,
                                                                   size_t sidx) const;
  [[nodiscard]] ResolvedSvaNamedDecl ResolveSvaNamedDecl(
      size_t sidx, std::string_view name, bool expect_sequence,
      const std::unordered_map<std::string, const lang::SvaNamedDecl*>& fallback_named_decls,
      std::string_view explicit_gen_prefix = {}) const;
  [[nodiscard]] ResolvedSvaNamedDecl ResolveSvaNamedDeclExpr(
      const lang::Expr& expr, size_t sidx, bool expect_sequence,
      const std::unordered_map<std::string, const lang::SvaNamedDecl*>& fallback_named_decls,
      const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
      const decltype(lang::CallExpr::args)*& out_call_args) const;
  [[nodiscard]] lang::ExprPtr BuildRootedScopeMember(size_t target_sidx,
                                                     std::string_view member_key,
                                                     SourceLoc loc) const;
  [[nodiscard]] lang::ExprPtr RewriteSvaExprForCallee(
      const lang::Expr& expr, size_t caller_sidx, const lang::GenerateContext* caller_gctx,
      size_t callee_sidx, const lang::GenerateContext* callee_gctx, const LocalFrameBuilder* fb,
      const std::unordered_map<std::string, const lang::Expr*>& subst, bool in_substituted = false,
      bool force_root = false, uint32_t depth = 0) const;
  Result<ir::SvaSeqNodePtr> LowerSvaSeqDeclBody(
      const ResolvedSvaNamedDecl& resolved_seq, size_t sidx, LocalFrameBuilder* fb,
      const std::unordered_map<std::string, const lang::SvaNamedDecl*>& named_decls,
      const std::unordered_map<std::string, const lang::Expr*>& sub_map,
      const lang::GenerateContext* caller_gctx, std::optional<lang::EventControl>& inferred_clk,
      uint32_t depth = 0);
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
  static ir::IrExprPtr MakeConstI64(int64_t v, SourceLoc loc);
  template <typename Fn>
  [[nodiscard]] bool ForEachLocalImportPkg(std::string_view sym, Fn&& fn,
                                           const LocalFrameBuilder* fb = nullptr) const {
    const std::vector<lang::ImportDecl>* imps =
        (active_local_imports_ != nullptr && !active_local_imports_->empty())
            ? active_local_imports_
            : ((fb != nullptr && !fb->local_imports.empty()) ? &fb->local_imports : nullptr);
    return ForEachImportPkg(imps, sym, std::forward<Fn>(fn));
  }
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
  struct TypedefUnpackedDimsResult {
    const lang::CompactVector<lang::RangeDim>* dims = nullptr;
    std::string defining_pkg;
  };
  [[nodiscard]] TypedefUnpackedDimsResult LookupTypedefUnpackedDimsWithPkg(
      const lang::DataType& dt, std::optional<size_t> sidx) const;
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
  void MarkNonLocalRef() const noexcept { saw_nonlocal_ref_ = true; }
  Status ValidateAlwaysFfMultiDrivers() const;
  void CollectTemplatedAlwaysFfDrivers(
      std::unordered_map<size_t, std::vector<FfBitRangeWrite>>& sig_writes,
      std::unordered_map<size_t, std::vector<FfArrayElemWrite>>& arr_writes) const;
  [[nodiscard]] bool IsScopeTemplateEligible(size_t sidx) const noexcept;
  void EnsureScopeTemplateTables(size_t sidx);
  [[nodiscard]] bool TryInstantiateProcessTemplate(size_t sidx, const ProcessTemplateKey& key,
                                                   SourceLoc loc);
  void TryRegisterProcessTemplate(size_t sidx, const ProcessTemplateKey& key, size_t proc_idx);
  Status LowerContinuousAssignWithTemplate(size_t sidx, size_t item_idx,
                                           const lang::ContinuousAssignDecl& ca);
  Status LowerProceduralProcessWithTemplate(size_t sidx, size_t item_idx,
                                            const lang::ProcessDecl& p);
  [[nodiscard]] bool IsSubprogramTemplatePure(uint32_t sub_id);
  Status ValidateForeachTargetDims(const lang::ForeachStmt& node, std::optional<size_t> sidx,
                                   const LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                   SourceLoc loc) const;
  std::optional<Result<ir::IrExprPtr>> TryLowerSystemQuery(const lang::CallExpr& call,
                                                           std::optional<size_t> sidx,
                                                           LocalFrameBuilder* fb,
                                                           const std::string& pkg_ctx,
                                                           SourceLoc loc);
  [[nodiscard]] ArrayQueryEvalResult EvalArrayQuery(const lang::CallExpr& call,
                                                    std::optional<size_t> sidx,
                                                    const LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx) const;
  std::optional<Result<ir::IrExprPtr>> TryLowerArrayQueryCall(const lang::CallExpr& call,
                                                              std::optional<size_t> sidx,
                                                              LocalFrameBuilder* fb,
                                                              const std::string& pkg_ctx,
                                                              SourceLoc loc);
  [[nodiscard]] std::shared_ptr<const std::vector<ir::StructFieldInfo>> InternStructFields(
      const std::vector<lang::ResolvedStructField>& fields);
  void ApplyPackedDims(lang::ResolvedType& rt, const lang::DataType& dt,
                       std::optional<size_t> sidx) const;
  lang::ResolvedType ResolveAstTypeQuick(const lang::DataType& dt,
                                         std::optional<size_t> sidx) const;
  [[nodiscard]] ParsedTimeLiteral EvalTimeLiteral(
      std::string_view raw, std::optional<size_t> sidx = std::nullopt) const noexcept;
  [[nodiscard]] uint64_t EvalTimeLiteralTicks(
      std::string_view raw, std::optional<size_t> sidx = std::nullopt) const noexcept;
  Result<Logic4> EvalStaticLogic(const lang::Expr& e, size_t sidx,
                                 const LocalFrameBuilder* fb = nullptr) const;
  Result<double> EvalStaticReal(const lang::Expr& e, size_t sidx,
                                const LocalFrameBuilder* fb = nullptr) const;
  Result<std::string> EvalStaticString(const lang::Expr& e, size_t sidx,
                                       const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<Result<Logic4>> EvalStaticStringCmpOrLen(
      const lang::Expr& e, size_t sidx, const LocalFrameBuilder* fb = nullptr) const;
  bool TryBindLocalParam(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                         LocalFrameBuilder& fb, size_t eval_sidx) const;
  [[nodiscard]] std::optional<Result<ir::IrLvalue>> TryLowerNestedHvlIndexLval(
      const lang::IndexExpr& ix, std::optional<size_t> sidx, LocalFrameBuilder* fb, SourceLoc loc);
  [[nodiscard]] ir::IrExprPtr LowerClassConstArrayToCollection(const ClassConstArrayParam& arr,
                                                               SourceLoc loc) const;
  Result<Logic4> EvalStaticLogicRealIp(const lang::Expr& e, size_t sidx,
                                       const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<Result<Logic4>> EvalStaticLogicExt(
      const lang::Expr& e, size_t sidx, const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<Result<Logic4>> EvalStaticConcatOrRep(
      const lang::Expr& e, size_t sidx, const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<Result<Logic4>> EvalStaticBitVecSysFunc(
      const lang::CallExpr& call, const lang::IdentExpr& cid, size_t sidx,
      const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<Result<Logic4>> EvalPureConstFuncCall(
      const lang::CallExpr& call, const lang::IdentExpr& cid, size_t sidx,
      const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<Result<Logic4>> EvalStaticAssignPattern(
      const lang::AssignPatternExpr& pat, const lang::ResolvedType* type_hint, size_t sidx,
      const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] std::optional<ClassConstArrayParam> EvalConstArrayLocalParam(
      const lang::ResolvedType& ert, const lang::RangeDim& dim, const lang::Expr& init_expr,
      size_t eval_sidx, const LocalFrameBuilder* fb = nullptr) const;
  void LookupParamPackedBounds(const lang::IdentExpr& id, size_t sidx, int32_t& out_lsb,
                               bool& out_desc) const;
  [[nodiscard]] std::optional<Result<Logic4>> TryEvalConstArrayElem(
      const lang::IdentExpr& bid, const lang::Expr& idx_expr, size_t sidx,
      const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<Result<Logic4>> TryEvalConstArrayElemNd(
      const lang::Expr& root_expr, std::span<const lang::Expr* const> idx_exprs, size_t sidx,
      const LocalFrameBuilder* fb) const;
  [[nodiscard]] uint32_t InferMemberExprWidth(const lang::MemberExpr& mem, const lang::Expr& e,
                                              size_t sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerIfaceMemberArrayIndexExpr(
      const lang::MemberExpr& bmem, std::span<const lang::Expr* const> idxs,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc);
  [[nodiscard]] std::optional<Result<ir::IrLvalue>> TryLowerIfaceMemberArrayIndexLval(
      const lang::MemberExpr& bmem, std::span<const lang::Expr* const> idxs,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, SourceLoc loc);
  [[nodiscard]] std::optional<Result<ir::IrLvalue>> TryLowerIfaceMemberArrayWholeLval(
      const lang::MemberExpr& mem, std::optional<size_t> sidx, LocalFrameBuilder* fb,
      SourceLoc loc);
  [[nodiscard]] bool IsProvablyUndrivenParentVar(size_t parent_ctx_idx,
                                                 const std::string& parent_name,
                                                 SignalId psig_id) const noexcept;
  [[nodiscard]] bool TryBindClockingDrivenInputWire(
      size_t ctx_idx, size_t parent_ctx_idx, const lang::ElaboratedInstance& inst,
      const lang::ElaboratedSignal& port, NetKind eff_net_kind,
      const std::unordered_map<std::string, PortConnEntry>& port_conn_map);
  [[nodiscard]] std::optional<Result<ir::BlockIrStmt>> TryLowerArrayFromStructFieldAssign(
      const ir::ArrayLval& dst_arr, const lang::Expr& rhs_expr, bool non_blocking,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc);
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerStructFieldFromArrayAssign(
      const lang::Expr& lhs_expr, const lang::Expr& rhs_expr, std::optional<size_t> sidx,
      LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc);
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerHvlFromStructFieldAssign(
      const lang::Expr& lhs_expr, const ir::IrLvalue& lhs, const lang::Expr& rhs_expr,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc);
  void UnwindChainedStructLeafRoot(const lang::Expr*& base_e,
                                   std::vector<std::string_view>& field_names,
                                   std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] lang::ResolvedType BuildPartialUnpackedStructType(
      const lang::Expr& base, const lang::ResolvedType& base_rt, size_t depth, size_t urank,
      std::optional<size_t> sidx, const LocalFrameBuilder* fb) const;
  [[nodiscard]] const ClassConstArrayParam* LookupClassConstArrayParam(
      const lang::IdentExpr& id, std::optional<size_t> sidx,
      const LocalFrameBuilder* fb = nullptr) const;
  [[nodiscard]] bool TryResolveConstArrayForeachDims(
      const lang::IdentExpr& id, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      const std::string& pkg_ctx, std::vector<std::pair<int64_t, int64_t>>& bounds) const;
  Result<uint32_t> IndexedPartWidth(const lang::Expr& width, size_t sidx,
                                    const LocalFrameBuilder* fb = nullptr) const;
  Result<int64_t> EvalStaticI64(const lang::Expr& e, size_t sidx,
                                const LocalFrameBuilder* fb = nullptr) const;
  uint32_t QueueCapacity(std::span<const lang::RangeDim> dims, size_t sidx) const;
  uint32_t OuterQueueCapacity(const lang::DataType& dt,
                              const lang::CompactVector<lang::RangeDim>& var_udims,
                              std::optional<size_t> sidx) const;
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
      const lang::IndexExpr& ix, std::optional<size_t> sidx, LocalFrameBuilder* fb, SourceLoc loc,
      bool allow_const_ref = false);
  [[nodiscard]] const std::vector<lang::ConstValue>* LookupScopeArrayParam(
      size_t sidx, const std::string& name) const;
  [[nodiscard]] ir::IrExprPtr TryLowerPackageConstIdent(const lang::IdentExpr& node,
                                                        std::optional<size_t> sidx,
                                                        const std::string& pkg_ctx,
                                                        SourceLoc loc) const;
  void RegisterGlobalVars(std::span<const lang::ModuleItem> unit_items,
                          std::span<const lang::Token> tokens);
  void RegisterPackageVarItems(const std::string& pname, std::span<const lang::ModuleItem> items,
                               ScopeId root_scope);
  [[nodiscard]] std::optional<SignalId> LookupPackageGlobalSignal(const lang::IdentExpr& id,
                                                                  std::optional<size_t> sidx,
                                                                  const LocalFrameBuilder* fb,
                                                                  SourceLoc loc) const;
  [[nodiscard]] std::optional<ArrayId> LookupPackageArray(const lang::IdentExpr& id,
                                                          std::optional<size_t> sidx,
                                                          const LocalFrameBuilder* fb) const;
  [[nodiscard]] const lang::ResolvedType* FindPkgSignalType(SignalId sid) const;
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
                          std::optional<uint32_t> callee_sub_id = std::nullopt,
                          const lang::CompactVector<std::string>* arg_names = nullptr);
  [[nodiscard]] const lang::GenerateContext* ActiveGenCtxForScope(size_t sidx) const noexcept;
  [[nodiscard]] ScopeBinding LookupScopeBinding(size_t sidx, const std::string& name) const;
  [[nodiscard]] std::optional<SignalId> LookupScopeSignal(size_t sidx,
                                                          const std::string& name) const;
  [[nodiscard]] std::optional<ArrayId> LookupScopeArray(size_t sidx, const std::string& name) const;
  [[nodiscard]] const lang::ResolvedType* LookupScopeSignalType(size_t sidx,
                                                                const std::string& name) const;
  [[nodiscard]] const lang::ResolvedType* LookupScopeArrayElemType(size_t sidx,
                                                                   const std::string& name) const;
  [[nodiscard]] const lang::ResolvedType* FindSignalType(SignalId sid) const;
  [[nodiscard]] const lang::ResolvedType* FindArrayElemType(ArrayId aid) const;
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
  Status LowerUnpackedArrayPortConn(size_t sidx, size_t child_sidx,
                                    const lang::ElaboratedSignal& port, ArrayId child_arr,
                                    const lang::Expr* conn_expr, bool from_wildcard, SourceLoc loc);
  struct InoutAssignBitRange {
    std::string port_name;
    uint32_t rel_lo = 0u;
    uint32_t width = 0u;  ///< 0 indicates full port width.
  };
  [[nodiscard]] std::optional<Result<InoutAssignBitRange>> ResolveInoutAssignBitRange(
      size_t sidx, const lang::Expr& lhs, SourceLoc loc) const;
  std::optional<Status> TryLowerInoutAssign(size_t sidx, const lang::ContinuousAssignDecl& ca);
  std::optional<Status> TryLowerInoutGate(size_t sidx, const lang::GateInstDecl& gate,
                                          ir::SimGateKind gk, bool is_tristate);
  [[nodiscard]] bool CollectHierarchicalPath(const lang::Expr& expr, std::optional<size_t> sidx,
                                             std::vector<std::string>& segs, bool& is_rooted) const;
  [[nodiscard]] bool IsHierHeadShadowed(const std::string& head, std::optional<size_t> sidx,
                                        const LocalFrameBuilder* fb) const;
  [[nodiscard]] ScopeBinding ResolveHierOrIfaceMemberBinding(const lang::Expr& base_expr,
                                                             std::string_view member_name,
                                                             std::optional<size_t> sidx,
                                                             const LocalFrameBuilder* fb) const;
  [[nodiscard]] std::optional<Result<ir::IrExprPtr>> TryLowerHierarchicalXmrExpr(
      const lang::MemberExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      SourceLoc loc) const;
  [[nodiscard]] std::optional<Result<ir::IrLvalue>> TryLowerHierarchicalXmrLvalue(
      const lang::MemberExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
      SourceLoc loc) const;

  [[nodiscard]] const lang::VarDecl* LookupModuleVarDecl(const lang::ModuleDecl* mdecl,
                                                         std::string_view name) {
    if (mdecl == nullptr) {
      return nullptr;
    }
    auto [it, inserted] = decl_var_by_name_.try_emplace(mdecl);
    if (inserted) {
      it->second.reserve(mdecl->items.size());
      for (const auto& item : mdecl->items) {
        if (const auto* vd = std::get_if<lang::VarDecl>(&item.node); vd != nullptr) {
          it->second.try_emplace(vd->name, vd);
        }
      }
    }
    const auto vit = it->second.find(name);
    return (vit != it->second.end()) ? vit->second : nullptr;
  }

  const lang::SourceManager& sources_;
  const lang::ElaboratedDesign& elab_;
  DiagnosticBag* diags_ = nullptr;
  bool vcs_compat_ops_ = false;
  bool preserve_port_signals_ = false;
  std::unordered_set<std::string> protected_modules_;
  const HrefManifest* href_manifest_ = nullptr;
  const std::unordered_set<std::string>* stub_port_preserve_modules_ = nullptr;
  bool force_single_instance_templates_ = false;
  PortCollapseAnalysis port_collapse_;
  mutable const lang::GenerateContext* active_gen_ctx_ = nullptr;
  mutable std::optional<size_t> active_gen_scope_;
  ir::SimDesign design_;
  std::deque<lang::ResolvedType> owned_types_;
  std::vector<ScopeContext> scopes_;
  std::unordered_map<const lang::ElaboratedInstance*, size_t> scope_by_elab_;
  std::vector<size_t> root_scope_indices_;
  std::vector<PendingInterfacePort> deferred_iface_ports_;
  /// Active function/task/block-local `import pkg::*;` list (set via RAII guard).
  mutable const std::vector<lang::ImportDecl>* active_local_imports_ = nullptr;
  std::unordered_map<std::string, size_t> iface_scope_by_module_;
  std::unordered_map<std::string, const lang::ResolvedType*> fallback_scope_typedefs_;
  std::unordered_map<std::string, const lang::ResolvedType*> all_package_typedefs_;
  std::unordered_map<std::string, const lang::TypedefDecl*> pkg_typedef_ast_by_name_;
  std::unordered_map<std::string, const lang::TypedefDecl*> pkg_typedef_udims_by_name_;
  std::unordered_map<std::string, std::unordered_map<std::string, const lang::TypedefDecl*>>
      pkg_typedef_asts_by_pkg_;
  std::unordered_map<std::string, PkgImportExportIndex> pkg_imports_by_pkg_;
  std::unordered_map<std::string,
                     std::unordered_map<std::string, std::vector<const lang::SubprogramDecl*>>>
      pkg_oob_methods_by_class_;
  bool class_syntax_indexed_ = false;
  std::set<std::array<uint32_t, 3>> bare_class_scopes_;
  std::map<std::array<uint32_t, 3>, std::string> class_base_pkg_by_loc_;
  std::vector<SourceLoc> class_decl_order_;
  std::unordered_set<std::string> unit_type_names_;
  std::vector<CollectedClass> class_decls_;
  std::vector<const lang::ClassDecl*> class_ast_by_id_;
  std::vector<std::string> class_pkg_by_id_;
  std::vector<const lang::ElaboratedInstance*> class_owner_inst_by_id_;
  std::vector<ClassId> enclosing_class_by_id_;
  std::unordered_map<std::string, std::unordered_map<std::string, ClassId>> pkg_classes_;
  std::unordered_map<std::string, ClassId> unit_classes_by_name_;
  std::unordered_map<const lang::ElaboratedInstance*, std::unordered_map<std::string, ClassId>>
      inst_local_classes_;
  std::unordered_map<const lang::ClassDecl*, std::string> class_decl_pkg_;
  std::vector<PendingCovergroup> pending_covergroups_;
  std::vector<ClassParamEnv> class_param_envs_;
  std::unordered_map<const lang::ModuleDecl*,
                     std::unordered_map<std::string_view, const lang::VarDecl*>>
      decl_var_by_name_;
  std::unordered_map<uint64_t, std::vector<uint32_t>> enum_buckets_by_hash_;
  std::unordered_map<uint64_t, std::vector<std::shared_ptr<const std::vector<ir::StructFieldInfo>>>>
      struct_field_intern_buckets_;
  mutable ClassId current_class_ = ClassId::Invalid();
  mutable std::string current_pkg_ctx_;
  std::optional<std::pair<SignalId, ir::IrEdge>> current_proc_clock_;
  std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> pkg_subprograms_;
  std::unordered_map<std::string, lang::ConstValue> unit_params_;
  std::unordered_map<std::string, std::unordered_map<std::string, SignalId>> pkg_signals_;
  std::unordered_map<uint32_t, const lang::ResolvedType*> pkg_signal_types_;
  std::unordered_map<uint32_t, uint32_t> sig_unpacked_dim_count_;
  std::unordered_map<uint32_t, std::pair<const lang::DataType*, std::string>> pkg_var_ast_types_;
  std::unordered_map<std::string, std::unordered_map<std::string, ArrayId>> pkg_arrays_;
  std::unordered_map<uint32_t, const lang::ResolvedType*> pkg_array_elem_types_;
  std::unordered_map<uint32_t, std::pair<const lang::DataType*, std::string>> pkg_array_ast_types_;
  std::vector<PendingGlobalInit> global_inits_;
  std::set<std::array<uint32_t, 5>> early_unit_uses_;
  std::unordered_map<std::string, uint32_t> unit_subprograms_;
  std::vector<PendingSubprogram> pending_subprograms_;
  std::unordered_map<uint32_t, PendingSubprogram> pure_subprogram_meta_;
  std::unordered_map<uint32_t, const lang::SubprogramDecl*> extern_method_proto_;
  std::vector<SynthesizedCtor> synthesized_ctors_;
  mutable std::unordered_map<std::string, lang::ResolvedType> block_typedefs_;
  mutable std::unordered_map<std::string, const lang::DataType*> block_typedef_asts_;
  std::span<const lang::ModuleItem> unit_items_;
  std::optional<lang::ResolvedType> current_return_type_;
  std::unordered_set<uint32_t> var_init_proc_ids_;
  std::vector<ir::SimProcess> static_stream_inits_;
  std::vector<std::unordered_map<std::string, lang::ResolvedType>> class_field_types_;
  std::vector<ConstraintReduceCtx> reduce_ctx_stack_;
  uint32_t crv_loop_fold_seq_ = 0u;
  std::unordered_map<std::string, uint32_t> seq_event_monitors_;
  std::unordered_map<std::string, ir::TimescaleInfo> element_timescales_;
  std::optional<ir::TimescaleInfo> unit_timescale_;
  std::optional<ir::TimescaleInfo> forced_override_timescale_;
  std::span<const lang::Token> tokens_;
  std::unordered_map<uint64_t, size_t> token_idx_by_loc_;
  mutable bool saw_nonlocal_ref_ = false;
  mutable bool canonical_body_counts_built_ = false;
  mutable std::unordered_map<const lang::CanonicalInstanceBody*, uint32_t> canonical_body_counts_;
  std::unordered_map<const lang::CanonicalInstanceBody*, BodyTemplateSlotLayout>
      body_template_slot_layouts_;
  std::unordered_set<uint32_t> scope_template_tables_built_;
  std::unordered_map<ProcessTemplateKey, ir::TemplateId, ProcessTemplateKeyHash>
      process_template_cache_;
  std::unordered_map<uint32_t, bool> template_pure_subprograms_;

  // Memoized clocking-block and hierarchical/interface member resolution caches (`lower_xmr_hier.cpp`).
  struct HierMemberCacheEntry {
    ScopeBinding binding;
    bool is_nonlocal = false;
  };
  struct CachedHierBase {
    size_t scope_idx = 0u;
    std::string gen_tail;
  };
  struct HierCacheEpoch {
    size_t scopes = 0u;
    size_t signals = 0u;
    size_t pkg_signals = 0u;
    size_t clockings = 0u;
    size_t aliases = 0u;
    bool operator==(const HierCacheEpoch&) const noexcept = default;
  };
  [[nodiscard]] HierCacheEpoch CurrentHierCacheEpoch() const noexcept {
    return {scopes_.size(), design_.signals.size(), pkg_signals_.size(), design_.clockings.size(),
            design_.gate_switch.aliases.size()};
  }
  void ClearHierResolutionCaches() const noexcept {
    hier_member_binding_cache_.clear();
    hier_base_cache_.clear();
  }
  mutable std::unordered_map<uint32_t, std::unordered_map<std::string, size_t>>
      clocking_by_scope_name_;
  mutable size_t clocking_index_size_ = 0u;
  mutable std::unordered_map<std::string, HierMemberCacheEntry> hier_member_binding_cache_;
  mutable HierCacheEpoch hier_member_cache_epoch_{};
  mutable std::unordered_map<std::string, std::optional<CachedHierBase>> hier_base_cache_;
  mutable HierCacheEpoch hier_base_cache_epoch_{};
  mutable std::unordered_map<uint32_t, lang::ResolvedType> sub_return_type_cache_;
  mutable std::deque<lang::ResolvedType> cached_cast_struct_types_;

  // Depth- and context-scoped read-only expression resolution memo (`lower_expr_memo.cpp`).
  struct ExprResolveContext {
    uint32_t pass_epoch = 0u;
    uint64_t ctx_epoch = 0u;
    size_t scopes_size = 0u;
    size_t signals_size = 0u;
    size_t arrays_size = 0u;
    size_t classes_size = 0u;
    size_t class_field_types_size = 0u;
    size_t pkg_signals_size = 0u;
    size_t pkg_arrays_size = 0u;
    size_t clockings_size = 0u;
    size_t subprograms_size = 0u;
    size_t iface_scopes_size = 0u;
    size_t aliases_size = 0u;
    size_t sidx = SIZE_MAX;
    uint32_t current_class_raw = ClassId::Invalid().raw;
    const lang::GenerateContext* active_gen_ctx = nullptr;
    size_t active_gen_scope = SIZE_MAX;
    const std::vector<lang::ImportDecl>* active_local_imports = nullptr;
    size_t active_local_imports_size = 0u;
    const LocalFrameBuilder* fb = nullptr;
    uint64_t fb_id = 0u;
    size_t fb_slots_size = 0u;
    size_t fb_slot_names_size = 0u;
    size_t fb_type_names_size = 0u;
    size_t fb_static_sigs_size = 0u;
    size_t fb_static_types_size = 0u;
    size_t fb_static_arrs_size = 0u;
    size_t fb_local_imports_size = 0u;
    size_t fb_local_params_size = 0u;
    size_t fb_local_real_params_size = 0u;
    size_t fb_local_str_params_size = 0u;
    size_t fb_local_array_params_size = 0u;
    size_t fb_slot_unpacked_dims_size = 0u;
    size_t fb_slot_ast_types_size = 0u;
    size_t fb_static_sig_unpacked_dims_size = 0u;
    std::string current_pkg_ctx;

    bool operator==(const ExprResolveContext&) const noexcept = default;
  };
  struct ExprMemoAstKey {
    const lang::Expr* expr = nullptr;
    uint64_t content_tag = 0u;
    bool operator==(const ExprMemoAstKey&) const noexcept = default;
  };
  struct ExprMemoAstKeyHash {
    [[nodiscard]] size_t operator()(const ExprMemoAstKey& k) const noexcept {
      uint64_t h = reinterpret_cast<std::uintptr_t>(k.expr);
      h ^= k.content_tag + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
      return static_cast<size_t>(h);
    }
  };
  template <typename T>
  struct ExprMemoEntry {
    T value{};
    bool touched_nonlocal = false;
  };
  struct ExprResolveMemo {
    uint32_t pass_epoch = 0u;
    uint32_t ast_depth = 0u;
    ExprResolveContext active_ctx;
    bool has_active_ctx = false;
    std::string outer_dim_pkg_ctx;
    std::unordered_map<std::string, ExprMemoEntry<const lang::ResolvedType*>> ident_struct_type;
    std::unordered_map<std::string, ExprMemoEntry<const ir::SimClassDef*>> ident_class_def;
    std::unordered_map<std::string, ExprMemoEntry<std::optional<size_t>>> ident_iface_scope;
    std::unordered_map<std::string, ExprMemoEntry<OuterPackedDim>> ident_outer_dim;
    std::unordered_map<ExprMemoAstKey, ExprMemoEntry<const lang::ResolvedType*>, ExprMemoAstKeyHash>
        ast_struct_type;
    std::unordered_map<ExprMemoAstKey, ExprMemoEntry<const ir::SimClassDef*>, ExprMemoAstKeyHash>
        ast_class_def;
    std::unordered_map<ExprMemoAstKey, ExprMemoEntry<std::optional<size_t>>, ExprMemoAstKeyHash>
        ast_iface_scope;
    std::unordered_map<ExprMemoAstKey, ExprMemoEntry<OuterPackedDim>, ExprMemoAstKeyHash>
        ast_outer_dim;

    void ClearAstMaps() noexcept {
      ast_struct_type.clear();
      ast_class_def.clear();
      ast_iface_scope.clear();
      ast_outer_dim.clear();
    }
    void ClearOuterDimMaps() noexcept {
      ident_outer_dim.clear();
      ast_outer_dim.clear();
    }
    void ClearAll() noexcept {
      ident_struct_type.clear();
      ident_class_def.clear();
      ident_iface_scope.clear();
      ident_outer_dim.clear();
      ClearAstMaps();
      has_active_ctx = false;
    }
  };
  struct ScopedExprResolveDepth {
    ExprResolveMemo& memo;
    explicit ScopedExprResolveDepth(ExprResolveMemo& m) noexcept : memo(m) { ++memo.ast_depth; }
    ~ScopedExprResolveDepth() noexcept {
      if (memo.ast_depth > 0u) {
        --memo.ast_depth;
        if (memo.ast_depth == 0u) {
          memo.ClearAstMaps();
        }
      }
    }
    ScopedExprResolveDepth(const ScopedExprResolveDepth&) = delete;
    ScopedExprResolveDepth& operator=(const ScopedExprResolveDepth&) = delete;
  };
  [[nodiscard]] ExprResolveContext CaptureExprResolveContext(std::optional<size_t> sidx,
                                                             const LocalFrameBuilder* fb) const;
  [[nodiscard]] bool SyncExprResolveMemo(std::optional<size_t> sidx,
                                         const LocalFrameBuilder* fb) const;
  void InvalidateExprResolveMemo() const noexcept {
    ++expr_resolve_memo_.pass_epoch;
    expr_resolve_memo_.ClearAll();
  }
  mutable ExprResolveMemo expr_resolve_memo_;
  std::unordered_map<const lang::Expr*, uint32_t> hoisted_expr_slots_;
};

/// Expands grouped transition sequence repetitions `(seq)[*m[:n]]` inside covergroup bins.
void NormalizeCovergroupTransitionTokens(lang::PreprocessOutput& pp_out);

/// Normalizes untyped `let`, `checker` `rand` free vars, procedural `checker`, and `expect`.
void NormalizeSvaConstructTokens(lang::PreprocessOutput& pp_out);

/// Rewrites `&&&` guards inside `case (...) matches` arms into comma-separated guard expressions
/// so IEEE 1800-2023 §12.6 guarded pattern arms parse cleanly with zero line shifts.
void NormalizeMatchesCaseGuardTokens(lang::PreprocessOutput& pp_out);

/// Summary of inferred packed/string/real type attributes for a lowered `ir::IrExpr`.
struct IrTypeSummary {
  uint32_t w = 32u;
  bool sgn = false;
  bool is_str = false;
  bool is_real = false;
  std::optional<bool> four_state;
};

/// Infers width, signedness, string/real kind, and 4-state metadata for a lowered `ir::IrExpr`.
[[nodiscard]] IrTypeSummary InferIrType(const ir::SimDesign& d, const ir::IrExpr& e,
                                        const LocalFrameBuilder* fb,
                                        ClassId current_class = ClassId::Invalid());

/// Marks writable/forceable HREF-matched signals in `PortCollapseAnalysis` so connected ports are
/// preserved across cross-snapshot boundaries.
void ApplyHrefManifestToPortCollapse(const lang::ElaboratedDesign& elab, const HrefManifest& href,
                                     PortCollapseAnalysis& analysis);

}  // namespace svpp::frontend::detail
