/**
 * @file lower_scope.cpp
 * @brief Multi-pass `Lowerer::Run` orchestrator and top-down scope/signal/array allocation.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <map>
#include <utility>

#include "lower_gate_switch_util.hpp"
#include "lower_internal.hpp"
#include "lower_port_conn_util.hpp"
#include "svpp/ir/partition.hpp"
#include "timescale_unit.hpp"

namespace svpp::frontend::detail {

// The AST preserves the type location but normalizes both `signed` and
// `logic signed` to the same data type. Keep just the relevant qualifiers
// from the preprocessed tokens for port kind and split declarations (§23.2.2).
struct Lowerer::PortSyntax {
  PortSyntax(std::span<const lang::Token> tokens,
             const std::unordered_map<std::string, lang::NetKind>& defaults)
      : net_types(defaults) {
    using enum lang::TokenKind;
    for (const auto& t : tokens) {
      if (t.kind == kKwVar || t.kind == kKwSigned || t.kind == kKwUnsigned || t.kind == kKwInput ||
          t.kind == kKwOutput || t.kind == kKwInout || t.kind == kKwRef) {
        kinds[{t.loc.file, t.loc.line, t.loc.column}] = t.kind;
      }
    }
  }

  std::optional<lang::TokenKind> Kind(SourceLoc loc) const {
    const auto it = kinds.find({loc.file, loc.line, loc.column});
    if (it == kinds.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  bool ImplicitType(const lang::PortDecl& port) const {
    const auto kind = Kind(port.type.loc);
    return !port.type.loc.IsKnown() || kind == lang::TokenKind::kKwSigned ||
           kind == lang::TokenKind::kKwUnsigned;
  }

  bool IsNet(const lang::PortDecl& port) const {
    if (Kind(port.type.loc) == lang::TokenKind::kKwVar) {
      return false;
    }
    return port.dir == lang::PortDir::kInout || port.dir == lang::PortDir::kInput ||
           (port.dir == lang::PortDir::kOutput && ImplicitType(port));
  }

  const std::unordered_map<std::string, lang::NetKind>& net_types;
  std::map<std::array<uint32_t, 3>, lang::TokenKind> kinds;
};

Result<ir::SimDesign> Lowerer::Run(std::span<const lang::ModuleItem> unit_items,
                                   std::span<const lang::Token> tokens,
                                   const std::unordered_map<std::string, lang::NetKind>& net_types,
                                   const UnitDirectiveInfo* directives) {
  unit_items_ = unit_items;
  const size_t errs_before = (diags_ != nullptr) ? diags_->ErrorCount() : 0u;
  design_.timescale = ir::TimescaleInfo{
      .unit_exp = elab_.timescale.unit_exp,
      .precision_exp = elab_.timescale.precision_exp,
  };
  if (directives != nullptr) {
    element_timescales_ = directives->element_timescales;
    unit_timescale_ = directives->unit_timescale;
    forced_override_timescale_ = directives->forced_override_timescale;
    if (forced_override_timescale_.has_value()) {
      design_.timescale = *forced_override_timescale_;
    } else if (directives->has_any_timescale) {
      design_.timescale = directives->unit_timescale.value_or(
          ir::TimescaleInfo{.unit_exp = -9, .precision_exp = -9});
      if (directives->finest_precision_exp.has_value()) {
        design_.timescale.precision_exp = *directives->finest_precision_exp;
      }
    }
  }
  for (const lang::SourceFile& f : sources_.Files()) {
    design_.files.push_back(ir::SourceFileInfo{.id = f.id, .path = f.path});
  }

  // Pass 0: Pre-register all OOP `class` definitions & `covergroup` types so handles resolve in
  // Pass 1.
  IndexDelayTokens(tokens);
  PreScanPortCollapse();
  IndexClassSyntax(tokens, unit_items);
  BuildPackageTypedefIndices();
  RegisterAllClassDefinitions();
  PreRegisterAllCovergroups();
  InvalidateExprResolveMemo();

  // Pass 1: Allocate all scopes, signals, arrays, and backing nets top-down
  // so parent signals exist before child `inout` aliases resolve to them.
  const PortSyntax port_syntax(tokens, net_types);
  for (const lang::ElaboratedInstance& root : elab_.roots) {
    if (auto st = AllocateScopeTree(root, ScopeId::Invalid(), std::nullopt, port_syntax);
        !st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st).error());
      }
      RecordLowerError(st.error());
    }
  }
  ResolveDeferredInterfacePorts();
  BuildPostPass1Indices();
  InvalidateExprResolveMemo();

  // Compute finest global precision across all elaborated scopes and packages (IEEE §3.14.2.3).
  if (forced_override_timescale_.has_value()) {
    design_.timescale = *forced_override_timescale_;
  } else {
    for (const ir::SimScope& sc : design_.scopes) {
      if (!sc.parent.IsValid() && sc.has_timescale) {
        design_.timescale.unit_exp = sc.timescale.unit_exp;
        break;
      }
    }
    std::optional<int32_t> min_scope_prec;
    for (const ir::SimScope& sc : design_.scopes) {
      if (sc.has_timescale) {
        min_scope_prec = min_scope_prec.has_value()
                             ? std::min(*min_scope_prec, sc.timescale.precision_exp)
                             : sc.timescale.precision_exp;
      }
    }
    for (const auto& [ename, ets] : element_timescales_) {
      (void)ename;
      min_scope_prec = min_scope_prec.has_value() ? std::min(*min_scope_prec, ets.precision_exp)
                                                  : ets.precision_exp;
    }
    if (min_scope_prec.has_value()) {
      design_.timescale.precision_exp = *min_scope_prec;
    }
  }
  if (design_.timescale.precision_exp > design_.timescale.unit_exp) {
    design_.timescale.precision_exp = design_.timescale.unit_exp;
  }

  if (auto st = CheckEnumDeclarations(unit_items); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // Pass 1a: Allocate package and compilation-unit variables before lowering any method.
  RegisterGlobalVars(unit_items, tokens);
  InvalidateExprResolveMemo();

  // Pass 1b: Pre-register all `clocking` blocks across all scopes so parent modules,
  // subprograms, and `##N` cycle delays see child interface clocking blocks.
  if (auto st = RegisterAllClockingBlocksEnhanced(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }
  ClearHierResolutionCaches();
  InvalidateExprResolveMemo();

  // Pass 2: Pre-register all package, class & instance subprogram signatures so
  // mutually recursive, cross-instance, constraint, and coverpoint calls resolve cleanly.
  if (auto st = RegisterAllSubprogramSignatures(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // Pass 2a-0: Build all CRV `ConstraintClassIR` blocks (now that scopes, package variables,
  // class vtables/static methods, and subprogram signatures are registered so class-body
  // constraints calling pure package/class functions inline cleanly).
  BuildAllConstraintClassIrs();

  // Pass 2a: Lower all `covergroup` bodies (now that scopes, signals, and subprogram signatures
  // are registered so coverpoint expressions calling package/class functions resolve cleanly).
  if (auto st = LowerAllCovergroupBodies(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // Pass 2b: Bind & validate IEEE 1800-2023 §6.6.7 user-defined `nettype ... with <resolve_fn>`.
  if (auto st = BindNettypeResolutionFunctions(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }
  InvalidateExprResolveMemo();

  // Pass 3: Lower all subprogram bodies.
  if (auto st = LowerAllSubprogramBodies(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // Pass 3b: Emit class static property initializers (IEEE 1800 §8.9) BEFORE module `initial`s.
  if (auto st = EmitClassStaticInitProcess(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // Pass 3c: Lower scope variable declaration initializers (IEEE 1800-2023 §6.8) BEFORE any
  // module/interface `initial` or `always` processes start (so e.g. an interface's
  // `concrete_bfm proxy = new();` executes before `top`'s `initial` block reads `u_if.proxy`).
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    if (auto st = LowerScopeVarInits(sidx); !st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st).error());
      }
      RecordLowerError(st.error());
    }
  }

  const size_t first_behavior = design_.processes.size();
  InvalidateExprResolveMemo();
  // Pass 4: Lower port connections (input/output), continuous assigns,
  // gate primitives, clocking blocks, and procedural processes across all scopes.
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    if (auto st = LowerScopeBehavior(sidx); !st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st).error());
      }
      RecordLowerError(st.error());
    }
  }

  // §6.21 static locals are discovered while lowering procedure bodies. Schedule them
  // with the other startup initializers, before user processes receive their final IDs.
  if (!static_stream_inits_.empty()) {
    auto& procs = design_.processes;
    procs.insert(procs.begin() + static_cast<std::ptrdiff_t>(first_behavior),
                 std::make_move_iterator(static_stream_inits_.begin()),
                 std::make_move_iterator(static_stream_inits_.end()));
    for (size_t i = first_behavior; i < procs.size(); ++i) {
      procs[i].id = ProcessId(static_cast<uint32_t>(i));
      if (i - first_behavior < static_stream_inits_.size()) {
        procs[i].is_var_init = true;
        var_init_proc_ids_.insert(static_cast<uint32_t>(i));
      }
    }
    const auto shift = static_cast<uint32_t>(static_stream_inits_.size());
    design_.gate_switch.driver_meta_by_proc.clear();
    for (size_t di = 0; di < design_.gate_switch.driver_meta.size(); ++di) {
      ir::DriverStrengthDelayIR& dm = design_.gate_switch.driver_meta[di];
      if (dm.proc.IsValid() && dm.proc.Index() >= first_behavior) {
        dm.proc = ProcessId(dm.proc.raw + shift);
      }
      if (dm.proc.IsValid()) {
        design_.gate_switch.driver_meta_by_proc.emplace(dm.proc.raw, di);
      }
    }
  }

  // Pass 4b: Lower concurrent SVA assertions (`assert/assume/cover property`).
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    if (auto st = LowerScopeAssertions(sidx); !st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st).error());
      }
      RecordLowerError(st.error());
    }
  }

  // Pass 4c: IEEE 1800-2023 §9.2.2.4 `always_ff` single-driver validation.
  if (auto st = ValidateAlwaysFfMultiDrivers(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // Pass 4d: Lower IEEE 1800-2023 §29 UDP tables and §30-§31 `specify` paths/timing checks.
  LowerGlsSpecifyAndUdps(tokens);
  LowerNetStrengthAndDelays();
  AttachUdpDelaysAndNets();

  if (diags_ != nullptr && diags_->ErrorCount() > errs_before) {
    return std::unexpected(diags_->FirstError());
  }

  // Pass 5: Compute complete read-signal sensitivity lists (including transitive
  // reads through functions called from continuous assigns & always_comb).
  FinalizeProcessSensitivities();

  // Pass 6: Precompute O(1) self-determined expression types bottom-up on immutable IR.
  ir::PrecomputeExprTypes(design_);

  return std::move(design_);
}

uint32_t Lowerer::QueueCapacity(std::span<const lang::RangeDim> dims, size_t sidx) const {
  if (dims.empty() || dims[0].kind != lang::RangeDim::Kind::kQueue || !dims[0].msb) {
    return 0u;
  }
  const auto& bound = *dims[0].msb;
  const auto last = EvalStaticI64(bound, sidx);
  if (!last) {
    RecordLowerError(last.error());
    return 0u;
  }
  if (*last < 0 || std::cmp_greater_equal(*last, UINT32_MAX)) {
    RecordLowerError(Error::Make(ErrorCode::kElaboration, "invalid queue upper bound", bound.loc));
    return 0u;
  }
  return static_cast<uint32_t>(*last + 1);
}

uint32_t Lowerer::OuterQueueCapacity(const lang::DataType& dt,
                                     const lang::CompactVector<lang::RangeDim>& var_udims,
                                     std::optional<size_t> sidx) const {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  if (!var_udims.empty()) {
    return QueueCapacity(var_udims, eval_sidx);
  }
  const auto td = LookupTypedefUnpackedDimsWithPkg(dt, sidx);
  if (td.dims == nullptr || td.dims->empty()) {
    return 0u;
  }
  if (!td.defining_pkg.empty()) {
    const ScopedActiveLocalFrame fb_guard(nullptr);
    const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(active_local_imports_,
                                                                      nullptr);
    const ScopedClassCtx cls_guard(current_class_, ClassId::Invalid());
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, td.defining_pkg);
    return QueueCapacity(*td.dims, scopes_.size());
  }
  return QueueCapacity(*td.dims, eval_sidx);
}

uint32_t Lowerer::InnerQueueCapacity(const lang::DataType& dt,
                                     const lang::CompactVector<lang::RangeDim>& var_udims,
                                     std::optional<size_t> sidx) const {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  auto eval_td_cap = [&](std::span<const lang::RangeDim> dims, const std::string& def_pkg) {
    if (!def_pkg.empty()) {
      const ScopedActiveLocalFrame fb_guard(nullptr);
      const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(active_local_imports_,
                                                                        nullptr);
      const ScopedClassCtx cls_guard(current_class_, ClassId::Invalid());
      const ScopedPkgCtx pkg_guard(current_pkg_ctx_, def_pkg);
      return QueueCapacity(dims, scopes_.size());
    }
    return QueueCapacity(dims, eval_sidx);
  };
  if (!var_udims.empty()) {
    if (var_udims.size() >= 2u) {
      return QueueCapacity(std::span<const lang::RangeDim>(var_udims).subspan(1u), eval_sidx);
    }
    const auto td = LookupTypedefUnpackedDimsWithPkg(dt, sidx);
    if (td.dims != nullptr && !td.dims->empty()) {
      return eval_td_cap(*td.dims, td.defining_pkg);
    }
  } else {
    const auto td = LookupTypedefUnpackedDimsWithPkg(dt, sidx);
    if (td.dims != nullptr && td.dims->size() >= 2u) {
      return eval_td_cap(std::span<const lang::RangeDim>(*td.dims).subspan(1u), td.defining_pkg);
    }
  }
  return 0u;
}

Result<size_t> Lowerer::AllocateScopeTree(const lang::ElaboratedInstance& inst,
                                          ScopeId parent_scope,
                                          std::optional<size_t> parent_ctx_idx,
                                          const PortSyntax& port_syntax) {
  const ScopeId sid(static_cast<uint32_t>(design_.scopes.size()));
  std::vector<std::pair<std::string, Logic4>> scope_lparams;
  scope_lparams.reserve(inst.Params().size());
  for (const auto& [pname, pval] : inst.Params()) {
    if (const auto* lv = std::get_if<Logic4>(&pval); lv != nullptr) {
      scope_lparams.emplace_back(pname, *lv);
    }
  }
  const std::string logical_mod(LogicalModuleName(inst.module_name));
  ir::TimescaleInfo scope_ts = design_.timescale;
  bool scope_has_ts = false;
  if (forced_override_timescale_.has_value()) {
    scope_ts = *forced_override_timescale_;
    scope_has_ts = true;
  } else if (const auto tsit = element_timescales_.find(inst.module_name);
             tsit != element_timescales_.end()) {
    scope_ts = tsit->second;
    scope_has_ts = true;
  } else if (const auto ltsit = element_timescales_.find(logical_mod);
             ltsit != element_timescales_.end()) {
    scope_ts = ltsit->second;
    scope_has_ts = true;
  } else if (unit_timescale_.has_value()) {
    scope_ts = *unit_timescale_;
    scope_has_ts = true;
  }
  design_.scopes.push_back(ir::SimScope{
      .id = sid,
      .parent = parent_scope,
      .name = inst.inst_name,
      .full_path = inst.full_path,
      .module_name = logical_mod,
      .timescale = scope_ts,
      .has_timescale = scope_has_ts,
      .is_program = inst.is_program,
      .is_checker = inst.is_checker,
      .children = {},
      .signals = {},
      .arrays = {},
      .localparams = std::move(scope_lparams),
  });
  design_.InsertScopePath(sid);
  if (parent_scope.IsValid()) {
    design_.scopes[parent_scope.Index()].children.push_back(sid);
  }

  const size_t ctx_idx = scopes_.size();
  scopes_.push_back(ScopeContext{.scope_id = sid, .parent_ctx_idx = parent_ctx_idx, .elab = &inst});
  scope_by_elab_.emplace(&inst, ctx_idx);
  if (const auto lcit = inst_local_classes_.find(&inst); lcit != inst_local_classes_.end()) {
    scopes_[ctx_idx].local_classes = lcit->second;
  }
  if (parent_ctx_idx.has_value()) {
    scopes_[*parent_ctx_idx].child_scopes.emplace(inst.inst_name, ctx_idx);
  } else {
    root_scope_indices_.push_back(ctx_idx);
  }
  if (inst.is_interface) {
    iface_scope_by_module_.try_emplace(inst.module_name, ctx_idx);
  }
  PopulateChildWriterCounts(ctx_idx);

  // Resolve `inout` port bindings against parent scope BEFORE creating local signals.
  std::unordered_map<std::string, PortConnEntry> port_conn_map;
  if (inst.inst_ast != nullptr && parent_ctx_idx.has_value()) {
    port_conn_map = BuildPortConnMap(*inst.inst_ast, inst.Ports());
  }

  // Generated signal names already include their enclosing scope. A second
  // declaration with the same elaborated name cannot be silently dropped.
  std::unordered_map<std::string_view, const lang::ElaboratedSignal*> body_signals;
  for (const auto& sig : inst.Signals()) {
    if (!body_signals.emplace(sig.name, &sig).second) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("redeclaration of '{}' in the same scope (IEEE 1800-2023 §6.5)", sig.name),
          sig.loc));
    }
  }
  std::unordered_map<std::string_view, const lang::PortDecl*> declarations;
  bool ansi = false;
  if (inst.decl && !inst.decl->ports.empty()) {
    const auto& first = inst.decl->ports.front();
    ansi = !first.has_explicit_dir || port_syntax.Kind(first.loc).has_value();
    for (const auto& port : inst.decl->ports) {
      if (!declarations.emplace(port.name, &port).second) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           fmt::format("redeclaration of port '{}'", port.name),
                                           port.loc));
      }
    }
  }

  // Allocate ports (and bind `inout` & interface ports directly to parent physical nets/scopes).
  {
    const ScopedGenCtx inst_gen_guard(active_gen_ctx_, active_gen_scope_, inst.gen_ctx.get(),
                                      parent_ctx_idx);
    for (const lang::ElaboratedSignal& port : inst.Ports()) {
      if (port.port_dir != lang::PortDir::kNone && port.type.kind == lang::BaseTypeKind::kNamed) {
        const size_t ppos = port.type.type_name.find("#(");
        const std::string base_t =
            (ppos == std::string::npos) ? port.type.type_name : port.type.type_name.substr(0, ppos);
        const bool is_iface_type =
            (base_t == "interface") ||
            (elab_.module_decls.contains(base_t) && elab_.module_decls.at(base_t)->is_interface);
        if (is_iface_type) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          fmt::format("interface port '{}' cannot have an explicit port direction "
                                      "(IEEE 1800-2023 §25.3.2); use a modport instead",
                                      port.name),
                          port.loc));
        }
      }
      if (parent_ctx_idx.has_value()) {
        const auto cit = port_conn_map.find(port.name);
        if (cit != port_conn_map.end() &&
            (TryBindInterfacePort(ctx_idx, *parent_ctx_idx, port, cit->second.expr) ||
             DeferInterfacePortIfEligible(ctx_idx, *parent_ctx_idx, port, cit->second.expr,
                                          inst.gen_ctx.get()))) {
          continue;
        }
        if (port.port_dir == lang::PortDir::kRef && cit != port_conn_map.end() &&
            TryBindRefPort(ctx_idx, *parent_ctx_idx, port, cit->second.expr, port.loc)) {
          continue;
        }
      }
      if (port.port_dir == lang::PortDir::kInout && parent_ctx_idx.has_value()) {
        const auto cit = port_conn_map.find(port.name);
        if (cit != port_conn_map.end()) {
          if (cit->second.expr == nullptr && (inst.is_bind || vcs_compat_ops_) &&
              cit->second.from_wildcard && !ParentHasWildcardPortMatch(*parent_ctx_idx, port.name)) {
            const SourceLoc bind_loc = (inst.inst_ast != nullptr) ? inst.inst_ast->loc : inst.loc;
            SVPP_RETURN_IF_ERROR(HandleBindUnmatchedWildcard(inst, port.name, bind_loc));
            AllocateSignalOrArray(ctx_idx, port, /*is_port=*/true);
            continue;
          }
          if (!port.unpacked_dims.empty() &&
              ClassifyHvlKind(port.type, port.unpacked_dims, ctx_idx) == ir::HvlKind::kNone) {
            if (!TryBindRefPort(ctx_idx, *parent_ctx_idx, port, cit->second.expr, port.loc)) {
              AllocateSignalOrArray(ctx_idx, port, /*is_port=*/true);
            }
            continue;
          }
          std::vector<InoutSlice> slices;
          const uint32_t expected_w =
              (inst.array_elem_index.has_value() && inst.array_total_elems > 1u)
                  ? (port.type.width * inst.array_total_elems)
                  : port.type.width;
          bool non_lvalue = false;
          if (cit->second.expr == nullptr) {
            // Implicit `.name` or `.*` connection.
            const ScopeContext& pctx = scopes_[*parent_ctx_idx];
            const bool is_parent_sig = pctx.inout_aliases.contains(port.name) ||
                                       LookupScopeSignal(*parent_ctx_idx, port.name).has_value();
            if (!is_parent_sig && vcs_compat_ops_ &&
                (LookupScopeParam(*parent_ctx_idx, port.name) != nullptr ||
                 (pctx.elab != nullptr && pctx.elab->FindEnumConstant(port.name) != nullptr))) {
              non_lvalue = true;
            } else {
              SVPP_RETURN_IF_ERROR(ResolveParentInoutByName(*parent_ctx_idx, port.name, 0,
                                                            expected_w, port.loc, slices));
            }
          } else {
            SVPP_RETURN_IF_ERROR(ResolveParentInoutExpr(*parent_ctx_idx, *cit->second.expr, 0,
                                                        expected_w, slices,
                                                        vcs_compat_ops_ ? &non_lvalue : nullptr));
          }
          if (!non_lvalue) {
            SVPP_RETURN_IF_ERROR(
                SliceInoutForInstanceArray(*parent_ctx_idx, inst, port.type.width, slices));
            // Merge child port pull kind (`tri0`/`tri1`) onto every backing parent SimNet!
            const NetKind child_nk = ConvertNetKind(port.type.net_kind);
            for (const InoutSlice& sl : slices) {
              ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
              const NetKind merged = MergeNetKind(psig.net_kind, child_nk);
              psig.net_kind = merged;
              const NetId nid = EnsureBackingNet(sl.phys_sig);
              design_.nets[nid.Index()].kind = merged;
              if (merged == NetKind::kTri0 || merged == NetKind::kSupply0) {
                psig.init_val = Logic4::Zero(psig.width, psig.is_signed);
              } else if (merged == NetKind::kTri1 || merged == NetKind::kSupply1) {
                Logic4 ones = Logic4::Zero(psig.width, psig.is_signed);
                for (uint32_t b = 0; b < psig.width; ++b) {
                  ones.SetBit(b, Bit4::kOne);
                }
                psig.init_val = std::move(ones);
              } else if (merged == NetKind::kTrireg) {
                psig.init_val = Logic4::AllX(psig.width, psig.is_signed);
              }
            }
            if (slices.size() == 1u && slices[0].phys_lsb == 0u && slices[0].child_lsb == 0u &&
                slices[0].phys_sig.IsValid() &&
                slices[0].width == design_.signals[slices[0].phys_sig.Index()].width) {
              EmitSignalAlias(ctx_idx, port.name, slices[0].phys_sig, child_nk, /*is_port=*/true,
                              /*is_input_port=*/false, /*is_inout=*/true);
            }
            scopes_[ctx_idx].inout_aliases.emplace(port.name, std::move(slices));
            scopes_[ctx_idx].signal_types.emplace(port.name,
                                                  InternScopeType(port.type, /*is_borrowed=*/true));
            continue;
          }
        }
      }
      auto bind_or_alloc_port = [&](const lang::ElaboratedSignal& eff, const lang::PortDecl* pd,
                                    const lang::ElaboratedSignal* bsig, bool borrowed) {
        if (parent_ctx_idx.has_value()) {
          if (TryBindClockingDrivenInputWire(ctx_idx, *parent_ctx_idx, inst, eff,
                                             ConvertNetKind(eff.type.net_kind), port_conn_map)) {
            return;
          }
          if (TryCollapsePort(ctx_idx, *parent_ctx_idx, eff, port_conn_map, pd, bsig, borrowed)) {
            return;
          }
        }
        AllocateSignalOrArray(ctx_idx, eff, /*is_port=*/true, borrowed);
      };
      if (port.is_untyped && parent_ctx_idx.has_value()) {
        const auto cit = port_conn_map.find(port.name);
        const lang::Expr* conn_e = (cit != port_conn_map.end()) ? cit->second.expr : nullptr;
        const lang::ElaboratedSignal resolved_port =
            ResolveCheckerUntypedPort(port, *parent_ctx_idx, conn_e);
        AllocateSignalOrArray(ctx_idx, resolved_port, /*is_port=*/true,
                              /*esig_is_borrowed=*/false);
      } else if (const auto d = declarations.find(port.name);
                 d != declarations.end() && !inst.is_checker) {
        const auto& decl = *d->second;
        if (const auto body = body_signals.find(port.name); body != body_signals.end()) {
          // Only an incomplete non-ANSI declaration may be completed in the body.
          if (ansi || !port_syntax.ImplicitType(decl) ||
              port.type.net_kind != lang::NetKind::kNone) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                fmt::format("redeclaration of port '{}' (IEEE 1800-2023 §23.2.2)", port.name),
                body->second->loc));
          }
          auto resolved = *body->second;
          resolved.port_dir = port.port_dir;
          resolved.type.is_signed |= port.type.is_signed;
          bind_or_alloc_port(resolved, &decl, body->second, false);
        } else if (port.type.net_kind == lang::NetKind::kNone && port_syntax.IsNet(decl)) {
          auto resolved = port;
          resolved.type.net_kind = lang::NetKind::kWire;
          bind_or_alloc_port(resolved, &decl, nullptr, false);
        } else {
          bind_or_alloc_port(port, &decl, nullptr, true);
        }
      } else {
        bind_or_alloc_port(port, nullptr, nullptr, true);
      }
    }
  }
  if (inst.inst_ast != nullptr && parent_ctx_idx.has_value()) {
    scopes_[ctx_idx].cached_port_conn_map = std::move(port_conn_map);
  }

  // Allocate internal signals & unpacked arrays.
  for (const lang::ElaboratedSignal& sig : inst.Signals()) {
    if (scopes_[ctx_idx].HasDirectBinding(sig.name)) {
      continue;
    }
    AllocateSignalOrArray(ctx_idx, sig, /*is_port=*/false);
  }

  // The SDK flattens queue dimensions without retaining the upper bound.
  // Evaluate outer and nested bounds in this instance so parameter overrides apply.
  if (inst.decl) {
    for (const auto& item : inst.decl->items) {
      const auto* decl = std::get_if<lang::VarDecl>(&item.node);
      if (!decl) {
        continue;
      }
      const auto sig_id = scopes_[ctx_idx].FindDirectSignal(decl->name);
      if (!sig_id.has_value()) {
        continue;
      }
      auto& sig = design_.signals[sig_id->Index()];
      sig.queue_capacity = OuterQueueCapacity(decl->type, decl->unpacked_dims, ctx_idx);
      sig.elem_queue_capacity = InnerQueueCapacity(decl->type, decl->unpacked_dims, ctx_idx);
    }
  }

  // An implicit parent net must exist before binding any child inout.
  const auto type = port_syntax.net_types.find(inst.module_name);
  AllocateImplicitNets(ctx_idx, inst,
                       type == port_syntax.net_types.end() ? lang::NetKind::kWire : type->second);

  // Recursively allocate interface children first so interface ports & arrays resolve regardless
  // of declaration order, then allocate module children and finalize instance arrays.
  for (const lang::ElaboratedInstance& child : inst.children) {
    if (child.is_interface) {
      SVPP_RETURN_IF_ERROR(AllocateScopeTree(child, sid, ctx_idx, port_syntax));
    }
  }
  PopulateInstanceArrays(ctx_idx, inst);
  for (const lang::ElaboratedInstance& child : inst.children) {
    if (!child.is_interface) {
      SVPP_RETURN_IF_ERROR(AllocateScopeTree(child, sid, ctx_idx, port_syntax));
    }
  }
  PopulateInstanceArrays(ctx_idx, inst);

  return ctx_idx;
}

bool Lowerer::HasPortDelayToken(SourceLoc name_loc) const noexcept {
  if (!name_loc.IsKnown() || tokens_.empty()) {
    return false;
  }
  const auto lit = token_idx_by_loc_.find(PackLocKey(name_loc));
  if (lit == token_idx_by_loc_.end()) {
    return false;
  }
  int paren_depth = 0;
  int bracket_depth = 0;
  for (size_t back = lit->second; back > 0u;) {
    const lang::Token& prev = tokens_[--back];
    if (prev.kind == lang::TokenKind::kRParen) {
      ++paren_depth;
    } else if (prev.kind == lang::TokenKind::kLParen) {
      if (paren_depth-- == 0) {
        break;
      }
    } else if (prev.kind == lang::TokenKind::kRBracket) {
      ++bracket_depth;
    } else if (prev.kind == lang::TokenKind::kLBracket && bracket_depth > 0) {
      --bracket_depth;
    } else if (paren_depth == 0 && bracket_depth == 0) {
      if (prev.kind == lang::TokenKind::kHash || prev.text == "#") {
        return true;
      }
      if (prev.kind == lang::TokenKind::kSemicolon || prev.kind == lang::TokenKind::kKwInput ||
          prev.kind == lang::TokenKind::kKwOutput || prev.kind == lang::TokenKind::kKwInout ||
          prev.kind == lang::TokenKind::kKwModule || prev.kind == lang::TokenKind::kKwBegin ||
          prev.kind == lang::TokenKind::kKwEnd) {
        break;
      }
    }
  }
  int fwd_paren = 0;
  int fwd_bracket = 0;
  const size_t fwd_end = std::min(tokens_.size(), lit->second + 32u);
  for (size_t fwd = lit->second + 1u; fwd < fwd_end; ++fwd) {
    const lang::Token& tok = tokens_[fwd];
    if (tok.kind == lang::TokenKind::kLParen) {
      ++fwd_paren;
    } else if (tok.kind == lang::TokenKind::kRParen) {
      if (fwd_paren-- == 0) {
        break;
      }
    } else if (tok.kind == lang::TokenKind::kLBracket) {
      ++fwd_bracket;
    } else if (tok.kind == lang::TokenKind::kRBracket && fwd_bracket > 0) {
      --fwd_bracket;
    } else if (fwd_paren == 0 && fwd_bracket == 0) {
      if (tok.kind == lang::TokenKind::kHash || tok.text == "#") {
        return true;
      }
      if (tok.kind == lang::TokenKind::kSemicolon || tok.kind == lang::TokenKind::kComma ||
          tok.text == "=" || tok.kind == lang::TokenKind::kIdent) {
        break;
      }
    }
  }
  return false;
}

uint32_t Lowerer::AddBlockLocalSlot(LocalFrameBuilder& fb, const lang::VarDecl& lv,
                                    const lang::ResolvedType& lrt, uint32_t total_udims,
                                    std::optional<size_t> sidx) {
  return AddTypedLocalSlot(fb, lv.name, lv.type, lv.unpacked_dims, lrt,
                           ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name), total_udims,
                           sidx);
}

}  // namespace svpp::frontend::detail
