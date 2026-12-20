#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <utility>

#include "config_libmap.hpp"
#include "directive_check.hpp"
#include "elab_bind_gen.hpp"
#include "lower_internal.hpp"
#include "svpp/ir/partition.hpp"
#include "timescale_unit.hpp"
#include "upf_builtin_pkg.hpp"

namespace svpp::frontend {

namespace detail {

ir::SimGateKind ConvertGateKind(lang::GateKind k) noexcept {
  switch (k) {
    case lang::GateKind::kAnd:
      return ir::SimGateKind::kAnd;
    case lang::GateKind::kNand:
      return ir::SimGateKind::kNand;
    case lang::GateKind::kOr:
      return ir::SimGateKind::kOr;
    case lang::GateKind::kNor:
      return ir::SimGateKind::kNor;
    case lang::GateKind::kXor:
      return ir::SimGateKind::kXor;
    case lang::GateKind::kXnor:
      return ir::SimGateKind::kXnor;
    case lang::GateKind::kBuf:
      return ir::SimGateKind::kBuf;
    case lang::GateKind::kNot:
      return ir::SimGateKind::kNot;
    case lang::GateKind::kBufif0:
      return ir::SimGateKind::kBufif0;
    case lang::GateKind::kBufif1:
      return ir::SimGateKind::kBufif1;
    case lang::GateKind::kNotif0:
      return ir::SimGateKind::kNotif0;
    case lang::GateKind::kNotif1:
      return ir::SimGateKind::kNotif1;
    case lang::GateKind::kSwitchBidi:
    case lang::GateKind::kSwitchUni:
    case lang::GateKind::kPull:
      return ir::SimGateKind::kBuf;
  }
  return ir::SimGateKind::kBufif1;
}

Logic4 DefaultInitForType(const lang::ResolvedType& rt) {
  if (rt.net_kind == lang::NetKind::kTri0 || rt.net_kind == lang::NetKind::kSupply0) {
    return Logic4::Zero(rt.width, rt.is_signed);
  }
  if (rt.net_kind == lang::NetKind::kTri1 || rt.net_kind == lang::NetKind::kSupply1) {
    Logic4 v = Logic4::Zero(rt.width, rt.is_signed);
    for (uint32_t b = 0; b < rt.width; ++b) {
      v.SetBit(b, Bit4::kOne);
    }
    return v;
  }
  if (rt.net_kind == lang::NetKind::kTrireg) {
    return Logic4::AllX(rt.width, rt.is_signed);
  }
  if (rt.kind == lang::BaseTypeKind::kReal) {
    return Logic4::Zero(64, false);
  }
  if (rt.net_kind != lang::NetKind::kNone) {
    return Logic4::AllZ(rt.width, rt.is_signed);
  }
  if (!rt.four_state) {
    return Logic4::Zero(rt.width, rt.is_signed);
  }
  return Logic4::AllX(rt.width, rt.is_signed);
}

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
    if (directives->has_any_timescale) {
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
  IndexClassSyntax(tokens, unit_items);
  RegisterAllClassDefinitions();
  PreRegisterAllCovergroups();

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

  // Compute finest global precision across all elaborated scopes and packages (IEEE §3.14.2.3).
  if (!design_.scopes.empty() && design_.scopes[0].has_timescale) {
    design_.timescale.unit_exp = design_.scopes[0].timescale.unit_exp;
  }
  for (const ir::SimScope& sc : design_.scopes) {
    if (sc.has_timescale) {
      design_.timescale.precision_exp =
          std::min(design_.timescale.precision_exp, sc.timescale.precision_exp);
    }
  }
  for (const auto& [ename, ets] : element_timescales_) {
    design_.timescale.precision_exp = std::min(design_.timescale.precision_exp, ets.precision_exp);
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

  // Pass 1b: Pre-register all `clocking` blocks across all scopes so parent modules,
  // subprograms, and `##N` cycle delays see child interface clocking blocks.
  if (auto st = RegisterAllClockingBlocksEnhanced(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // Pass 1c: Lower all `covergroup` bodies (now that scopes & signals are allocated).
  if (auto st = LowerAllCovergroupBodies(); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // Pass 2: Pre-register all package, class & instance subprogram signatures so
  // mutually recursive and cross-instance calls resolve cleanly.
  if (auto st = RegisterAllSubprogramSignatures(); !st.has_value()) {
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

uint32_t Lowerer::InnerQueueCapacity(const lang::DataType& dt,
                                     const lang::CompactVector<lang::RangeDim>& var_udims,
                                     std::optional<size_t> sidx) const {
  const size_t eval_sidx = sidx.value_or(0);
  if (!var_udims.empty()) {
    if (var_udims.size() >= 2u) {
      return QueueCapacity(std::span<const lang::RangeDim>(var_udims).subspan(1u), eval_sidx);
    }
    if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
        td_udims != nullptr && !td_udims->empty()) {
      return QueueCapacity(*td_udims, eval_sidx);
    }
  } else if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
             td_udims != nullptr && td_udims->size() >= 2u) {
    return QueueCapacity(std::span<const lang::RangeDim>(*td_udims).subspan(1u), eval_sidx);
  }
  return 0u;
}

Result<size_t> Lowerer::AllocateScopeTree(const lang::ElaboratedInstance& inst,
                                          ScopeId parent_scope,
                                          std::optional<size_t> parent_ctx_idx,
                                          const PortSyntax& port_syntax) {
  const ScopeId sid(static_cast<uint32_t>(design_.scopes.size()));
  std::vector<std::pair<std::string, Logic4>> scope_lparams;
  scope_lparams.reserve(inst.params.size());
  for (const auto& [pname, pval] : inst.params) {
    if (const auto* lv = std::get_if<Logic4>(&pval); lv != nullptr) {
      scope_lparams.emplace_back(pname, *lv);
    }
  }
  const std::string logical_mod(LogicalModuleName(inst.module_name));
  ir::TimescaleInfo scope_ts = design_.timescale;
  bool scope_has_ts = false;
  if (const auto tsit = element_timescales_.find(logical_mod); tsit != element_timescales_.end()) {
    scope_ts = tsit->second;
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
  design_.scope_by_path.emplace(inst.full_path, sid);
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
  }

  // Resolve `inout` port bindings against parent scope BEFORE creating local signals.
  std::unordered_map<std::string, const lang::Expr*> port_conn_map;
  if (inst.inst_ast != nullptr && parent_ctx_idx.has_value()) {
    const lang::ModuleInstDecl& iast = *inst.inst_ast;
    for (size_t i = 0; i < iast.port_conns.size(); ++i) {
      const lang::NamedConn& nc = iast.port_conns[i];
      if (nc.is_wildcard) {
        // `.*`: connect every unconnected port to same-named signal in parent.
        for (const lang::ElaboratedSignal& p : inst.ports) {
          if (!port_conn_map.contains(p.name)) {
            port_conn_map.emplace(p.name, nullptr);  // nullptr sentinel = same-named parent sig.
          }
        }
      } else if (!nc.port_name.empty()) {
        port_conn_map.insert_or_assign(nc.port_name, nc.expr.get());
      } else if (i < inst.ports.size()) {
        port_conn_map.insert_or_assign(inst.ports[i].name, nc.expr.get());
      }
    }
  }

  // Generated signal names already include their enclosing scope. A second
  // declaration with the same elaborated name cannot be silently dropped.
  std::unordered_map<std::string_view, const lang::ElaboratedSignal*> body_signals;
  for (const auto& sig : inst.signals) {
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
    const ScopedGenCtx inst_gen_guard(active_gen_ctx_, inst.gen_ctx.get());
    for (const lang::ElaboratedSignal& port : inst.ports) {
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
            TryBindInterfacePort(ctx_idx, *parent_ctx_idx, port, cit->second)) {
          continue;
        }
        if (port.port_dir == lang::PortDir::kRef && cit != port_conn_map.end() &&
            TryBindRefPort(ctx_idx, *parent_ctx_idx, port, cit->second, port.loc)) {
          continue;
        }
      }
      if (port.port_dir == lang::PortDir::kInout && parent_ctx_idx.has_value()) {
        const auto cit = port_conn_map.find(port.name);
        if (cit != port_conn_map.end()) {
          std::vector<InoutSlice> slices;
          const uint32_t expected_w =
              (inst.array_elem_index.has_value() && inst.array_total_elems > 1u)
                  ? (port.type.width * inst.array_total_elems)
                  : port.type.width;
          if (cit->second == nullptr) {
            // Implicit `.name` or `.*` connection.
            SVPP_RETURN_IF_ERROR(ResolveParentInoutByName(*parent_ctx_idx, port.name, 0, expected_w,
                                                          port.loc, slices));
          } else {
            SVPP_RETURN_IF_ERROR(
                ResolveParentInoutExpr(*parent_ctx_idx, *cit->second, 0, expected_w, slices));
          }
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
          scopes_[ctx_idx].inout_aliases.emplace(port.name, std::move(slices));
          scopes_[ctx_idx].signal_types.emplace(port.name, port.type);
          continue;
        }
      }
      if (port.is_untyped && parent_ctx_idx.has_value()) {
        const auto cit = port_conn_map.find(port.name);
        const lang::Expr* conn_e = (cit != port_conn_map.end()) ? cit->second : nullptr;
        const lang::ElaboratedSignal resolved_port =
            ResolveCheckerUntypedPort(port, *parent_ctx_idx, conn_e);
        AllocateSignalOrArray(ctx_idx, resolved_port, /*is_port=*/true);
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
          AllocateSignalOrArray(ctx_idx, resolved, /*is_port=*/true);
        } else if (port.type.net_kind == lang::NetKind::kNone && port_syntax.IsNet(decl)) {
          auto resolved = port;
          resolved.type.net_kind = lang::NetKind::kWire;
          AllocateSignalOrArray(ctx_idx, resolved, /*is_port=*/true);
        } else {
          AllocateSignalOrArray(ctx_idx, port, /*is_port=*/true);
        }
      } else {
        AllocateSignalOrArray(ctx_idx, port, /*is_port=*/true);
      }
    }
  }

  // Allocate internal signals & unpacked arrays.
  for (const lang::ElaboratedSignal& sig : inst.signals) {
    if (scopes_[ctx_idx].signals.contains(sig.name) || scopes_[ctx_idx].arrays.contains(sig.name) ||
        scopes_[ctx_idx].inout_aliases.contains(sig.name)) {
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
      const auto sid_it = scopes_[ctx_idx].signals.find(decl->name);
      if (sid_it == scopes_[ctx_idx].signals.end()) {
        continue;
      }
      auto& sig = design_.signals[sid_it->second.Index()];
      const auto* eff_udims = EffectiveUnpackedDims(decl->type, &decl->unpacked_dims, ctx_idx);
      if (eff_udims != nullptr && !eff_udims->empty()) {
        sig.queue_capacity = QueueCapacity(*eff_udims, ctx_idx);
      }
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

void Lowerer::AllocateSignalOrArray(size_t ctx_idx, const lang::ElaboratedSignal& esig,
                                    bool is_port) {
  ScopeContext& ctx = scopes_[ctx_idx];
  const std::string full_path = design_.scopes[ctx.scope_id.Index()].full_path + "." + esig.name;
  ir::HvlKind hvl_kind = ClassifyHvlKind(esig.type, esig.unpacked_dims, ctx_idx);
  ir::HvlKind inner_hvl_kind = ir::HvlKind::kNone;
  if (esig.unpacked_dims.size() >= 2u) {
    const lang::RangeDim::Kind dk = esig.unpacked_dims[1].kind;
    if (dk == lang::RangeDim::Kind::kQueue) {
      inner_hvl_kind = ir::HvlKind::kQueue;
    } else if (dk == lang::RangeDim::Kind::kDynamic) {
      inner_hvl_kind = ir::HvlKind::kDynArray;
    } else if (dk == lang::RangeDim::Kind::kAssociative) {
      inner_hvl_kind = ir::HvlKind::kAssocArray;
    }
  }
  if (inner_hvl_kind == ir::HvlKind::kNone && ctx.elab != nullptr && ctx.elab->decl != nullptr) {
    for (const auto& item : ctx.elab->decl->items) {
      if (const auto* decl = std::get_if<lang::VarDecl>(&item.node);
          decl != nullptr && decl->name == esig.name) {
        inner_hvl_kind = LookupInnerElemHvlKind(decl->type, decl->unpacked_dims, ctx_idx);
        break;
      }
    }
  }
  uint32_t fixed_arr_sz = 0u;
  int64_t fixed_arr_lo = 0;
  bool fixed_arr_desc = false;
  const bool outer_is_fixed_unpacked =
      !esig.unpacked_dims.empty() && (esig.unpacked_dims[0].kind == lang::RangeDim::Kind::kRange ||
                                      esig.unpacked_dims[0].kind == lang::RangeDim::Kind::kSize);
  if (outer_is_fixed_unpacked && inner_hvl_kind != ir::HvlKind::kNone) {
    const lang::ResolvedUnpackedDim& d0 = esig.unpacked_dims[0];
    hvl_kind = ir::HvlKind::kDynArray;
    fixed_arr_sz = std::max<uint32_t>(1u, d0.count);
    fixed_arr_lo = std::min(d0.left, d0.right);
    fixed_arr_desc = (d0.left > d0.right);
  }

  // Fixed dimensions retain the element kind, unlike queues and associative arrays.
  // Allocate a slot per process handle so bounds, indexing and null initialization are preserved.
  const bool process_elem = hvl_kind == ir::HvlKind::kProcess;
  if (!esig.unpacked_dims.empty() && (hvl_kind == ir::HvlKind::kNone || process_elem)) {
    const ArrayId aid(static_cast<uint32_t>(design_.arrays.size()));
    std::vector<ir::ArrayDimInfo> dims;
    uint32_t total = 1;
    for (const lang::ResolvedUnpackedDim& d : esig.unpacked_dims) {
      dims.push_back(ir::ArrayDimInfo{.left = d.left, .right = d.right, .count = d.count});
      total *= std::max<uint32_t>(1, d.count);
    }
    design_.arrays.push_back(ir::SimArray{
        .id = aid,
        .scope = ctx.scope_id,
        .name = esig.name,
        .full_path = full_path,
        .elem_width = process_elem ? 64u : esig.type.width,
        .elem_signed = !process_elem && esig.type.is_signed,
        .elem_four_state = !process_elem && esig.type.four_state,
        .hvl_elem_kind = hvl_kind,
        .dims = std::move(dims),
        .total_elems = total,
        .elem_init = process_elem
                         ? Logic4::Zero(64, false)
                         : ComputeStructDefaultInit(nullptr, esig.type, ctx_idx, esig.name),
        .loc = esig.loc,
    });
    design_.scopes[ctx.scope_id.Index()].arrays.push_back(aid);
    design_.array_by_path.emplace(full_path, aid);
    ctx.arrays.emplace(esig.name, aid);
    ctx.array_elem_types.emplace(esig.name, esig.type);
    return;
  }

  const SignalId sid(static_cast<uint32_t>(design_.signals.size()));
  std::vector<ir::StructFieldInfo> sfields;
  sfields.reserve(esig.type.struct_fields.size());
  for (const lang::ResolvedStructField& f : esig.type.struct_fields) {
    sfields.push_back(ir::StructFieldInfo{
        .name = f.name,
        .lsb_offset = f.lsb_offset,
        .width = f.width,
        .is_signed = f.is_signed,
        .four_state = f.four_state,
        .is_real = f.is_real,
    });
  }
  const NetKind nk = (esig.type.is_user_nettype && esig.type.net_kind == lang::NetKind::kNone)
                         ? NetKind::kWire
                         : ConvertNetKind(esig.type.net_kind);
  ClassId cid = ClassId::Invalid();
  std::optional<uint32_t> cgid;
  if (hvl_kind == ir::HvlKind::kClassObject ||
      ((hvl_kind == ir::HvlKind::kQueue || hvl_kind == ir::HvlKind::kDynArray ||
        hvl_kind == ir::HvlKind::kAssocArray) &&
       esig.type.kind == lang::BaseTypeKind::kNamed)) {
    if (const auto cit = LookupClassByName(esig.type.type_name, ctx_idx); cit.has_value()) {
      cid = *cit;
    }
  } else if (hvl_kind == ir::HvlKind::kCovergroup) {
    cgid = LookupCovergroupByName(esig.type.type_name, ctx_idx);
  }
  const bool key_is_str =
      !esig.unpacked_dims.empty() && esig.unpacked_dims[0].assoc_key_type == "string";
  ClassId key_cid = ClassId::Invalid();
  if (!esig.unpacked_dims.empty() &&
      esig.unpacked_dims[0].kind == lang::RangeDim::Kind::kAssociative) {
    if (const auto kcit = design_.class_by_name.find(esig.unpacked_dims[0].assoc_key_type);
        kcit != design_.class_by_name.end()) {
      key_cid = kcit->second;
    }
  }
  const std::optional<uint32_t> enum_id = RegisterEnumType(esig.type);
  design_.signals.push_back(ir::SimSignal{
      .id = sid,
      .scope = ctx.scope_id,
      .name = esig.name,
      .full_path = full_path,
      .width = (hvl_kind != ir::HvlKind::kNone) ? 64u : esig.type.width,
      .msb = esig.type.msb,
      .lsb = esig.type.lsb,
      .is_signed = esig.type.is_signed,
      .four_state = (hvl_kind != ir::HvlKind::kNone) ? false : esig.type.four_state,
      .net_kind = nk,
      .hvl_kind = hvl_kind,
      .class_id = cid,
      .covergroup_id = cgid,
      .enum_id = enum_id,
      .hvl_key_is_string = key_is_str,
      .hvl_key_class_id = key_cid,
      .hvl_elem_is_string = (esig.type.kind == lang::BaseTypeKind::kString),
      .hvl_elem_is_real =
          (esig.type.kind == lang::BaseTypeKind::kReal && hvl_kind != ir::HvlKind::kNone),
      .hvl_elem_kind = esig.unpacked_dims.size() == 1u &&
                               ClassifyHvlKind(esig.type, {}, ctx_idx) == ir::HvlKind::kProcess
                           ? ir::HvlKind::kProcess
                           : inner_hvl_kind,
      .hvl_elem_width = esig.type.width,
      .hvl_elem_signed = esig.type.is_signed,
      .hvl_elem_four_state = esig.type.four_state,
      .fixed_array_size = fixed_arr_sz,
      .fixed_array_lo = fixed_arr_lo,
      .fixed_array_descending = fixed_arr_desc,
      .is_port = is_port,
      .is_input_port = (is_port && esig.port_dir == lang::PortDir::kInput),
      .is_inout = (esig.port_dir == lang::PortDir::kInout),
      .init_val = (hvl_kind != ir::HvlKind::kNone)
                      ? Logic4::Zero(64, false)
                      : ComputeStructDefaultInit(nullptr, esig.type, ctx_idx, esig.name),
      .backing_net = NetId::Invalid(),
      .struct_fields = std::move(sfields),
      .loc = esig.loc,
      .is_real = (esig.type.kind == lang::BaseTypeKind::kReal && hvl_kind == ir::HvlKind::kNone),
      .is_shortreal = esig.type.is_shortreal,
      .is_user_nettype = esig.type.is_user_nettype,
  });
  if (nk != NetKind::kVar) {
    (void)EnsureBackingNet(sid);
  }
  design_.scopes[ctx.scope_id.Index()].signals.push_back(sid);
  design_.signal_by_path.emplace(full_path, sid);
  ctx.signals.emplace(esig.name, sid);
  ctx.signal_types.emplace(esig.name, esig.type);
}

namespace {

Status ProceduralNetError(const std::string& name, SourceLoc loc) {
  return std::unexpected(Error::Make(
      ErrorCode::kElaboration,
      fmt::format("procedural assignment to net '{}' is illegal (IEEE 1800-2023 §6.5)", name),
      loc));
}

}  // namespace

Status Lowerer::CheckProceduralArrayTarget(ArrayId array, SourceLoc loc) const {
  const auto& arr = design_.arrays[array.Index()];
  const auto& types = scopes_[arr.scope.Index()].array_elem_types;
  if (const auto it = types.find(arr.name);
      it != types.end() && it->second.net_kind != lang::NetKind::kNone) {
    return ProceduralNetError(arr.full_path, loc);
  }
  return OkStatus();
}

Status Lowerer::CheckProceduralTarget(const ir::IrLvalue& target, SourceLoc loc) const {
  if (const auto* sl = std::get_if<ir::SignalLval>(&target.target)) {
    const auto& sig = design_.signals[sl->signal.Index()];
    // A drive through a clocking output uses its own driver (§14.16).
    if (!sl->clocking_block_id && sig.net_kind != NetKind::kVar) {
      return ProceduralNetError(sig.full_path, loc);
    }
  } else if (const auto* arr = std::get_if<ir::ArrayLval>(&target.target)) {
    return CheckProceduralArrayTarget(arr->array, loc);
  } else if (const auto* cat = std::get_if<ir::ConcatLval>(&target.target)) {
    for (const auto& part : cat->parts) {
      SVPP_RETURN_IF_ERROR(CheckProceduralTarget(part, loc));
    }
  } else if (const auto* stream = std::get_if<ir::StreamLval>(&target.target)) {
    for (const auto& item : stream->items) {
      if (item.lval) {
        SVPP_RETURN_IF_ERROR(CheckProceduralTarget(*item.lval, loc));
      } else if (item.fixed_array.IsValid()) {
        SVPP_RETURN_IF_ERROR(CheckProceduralArrayTarget(item.fixed_array, loc));
      }
    }
  }
  return OkStatus();
}

NetId Lowerer::EnsureBackingNet(SignalId sig_id) {
  ir::SimSignal& sig = design_.signals[sig_id.Index()];
  if (sig.backing_net.IsValid()) {
    return sig.backing_net;
  }
  const NetId nid(static_cast<uint32_t>(design_.nets.size()));
  const NetKind nk = (sig.net_kind != NetKind::kVar) ? sig.net_kind : NetKind::kWire;
  design_.nets.push_back(ir::SimNet{
      .id = nid,
      .signal = sig_id,
      .kind = nk,
      .width = sig.width,
      .is_real = sig.is_real,
      .resolution_fn = std::nullopt,
      .drivers = {},
  });
  sig.backing_net = nid;
  return nid;
}

ir::NetDriverTarget Lowerer::AllocNetDriver(SignalId phys_sig, uint32_t slice_lsb, uint32_t width,
                                            SourceLoc loc) {
  const NetId nid = EnsureBackingNet(phys_sig);
  ir::SimNet& net = design_.nets[nid.Index()];
  const DriverId did(static_cast<uint32_t>(net.drivers.size()));
  net.drivers.push_back(ir::NetDriverSlot{
      .id = did,
      .bit_lsb = slice_lsb,
      .width = width,
      .loc = loc,
  });
  return ir::NetDriverTarget{.net = nid, .driver = did, .slice_lsb = slice_lsb, .width = width};
}

Status Lowerer::ResolveParentInoutByName(size_t parent_idx, const std::string& name,
                                         uint32_t child_lsb, uint32_t width, SourceLoc loc,
                                         std::vector<InoutSlice>& out) {
  const ScopeContext& pctx = scopes_[parent_idx];
  if (const auto ait = pctx.inout_aliases.find(name); ait != pctx.inout_aliases.end()) {
    for (const InoutSlice& psl : ait->second) {
      out.push_back(InoutSlice{
          .phys_sig = psl.phys_sig,
          .phys_lsb = psl.phys_lsb,
          .child_lsb = child_lsb + psl.child_lsb,
          .width = psl.width,
      });
    }
    return OkStatus();
  }
  if (const auto sig = LookupScopeSignal(parent_idx, name); sig.has_value()) {
    out.push_back(InoutSlice{
        .phys_sig = *sig,
        .phys_lsb = 0,
        .child_lsb = child_lsb,
        .width = std::min(width, design_.signals[sig->Index()].width),
    });
    return OkStatus();
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  fmt::format("inout port connection '{}' not found in parent scope", name), loc)
          .WithSuggestions(SuggestParentSignal(name, parent_idx)));
}

Status Lowerer::ResolveParentInoutExpr(size_t parent_idx, const lang::Expr& expr,
                                       uint32_t child_lsb, uint32_t expected_width,
                                       std::vector<InoutSlice>& out) {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    return ResolveParentInoutByName(parent_idx, id->name, child_lsb, expected_width, expr.loc, out);
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&sl->base->node); bid != nullptr) {
      SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*sl->lhs, parent_idx));
      SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*sl->rhs, parent_idx));
      const auto w = static_cast<uint32_t>(std::abs(hi - lo) + 1);
      const auto bit_lo = static_cast<uint32_t>(std::min(hi, lo));
      return ResolveParentInoutSlice(parent_idx, bid->name, bit_lo, w, child_lsb, expr.loc, out);
    }
  }
  if (const auto* idx = std::get_if<lang::IndexExpr>(&expr.node); idx != nullptr) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&idx->base->node); bid != nullptr) {
      SVPP_ASSIGN_OR_RETURN(const int64_t bit, EvalStaticI64(*idx->index, parent_idx));
      return ResolveParentInoutSlice(parent_idx, bid->name, static_cast<uint32_t>(bit), 1u,
                                     child_lsb, expr.loc, out);
    }
  }
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
    // Concatenation `{nib_a, nib_b}`: MSB-first elements!
    std::vector<uint32_t> elem_widths;
    uint32_t total = 0;
    for (const lang::ExprPtr& el : cat->elements) {
      const uint32_t ew = InferAstExprWidth(*el, parent_idx, nullptr);
      elem_widths.push_back(ew);
      total += ew;
    }
    uint32_t cur_lsb = child_lsb + total;
    for (size_t i = 0; i < cat->elements.size(); ++i) {
      cur_lsb -= elem_widths[i];
      SVPP_RETURN_IF_ERROR(
          ResolveParentInoutExpr(parent_idx, *cat->elements[i], cur_lsb, elem_widths[i], out));
    }
    return OkStatus();
  }
  return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                     "unsupported inout port connection expression", expr.loc));
}

}  // namespace detail

Result<ir::SimDesign> LowerToIr(const lang::SourceManager& sources,
                                const lang::ElaboratedDesign& elaborated, DiagnosticBag* diags) {
  detail::Lowerer lowerer(sources, elaborated, diags);
  return lowerer.Run();
}

namespace {

CompileResult RunCompilePipeline(std::shared_ptr<lang::SourceManager> sm,
                                 const std::vector<uint32_t>& fids, const CompileOptions& options,
                                 DiagnosticBag diags, bool preprocess_only = false) {
  CompileResult res;
  res.sources = std::move(sm);
  res.diagnostics = std::move(diags);
  if (res.diagnostics.HasErrors()) {
    return res;
  }

  lang::LrmEdition effective_edition = options.lrm_edition;
  if (effective_edition == lang::LrmEdition::kSv2023 &&
      options.features.edition != lang::LrmEdition::kSv2023) {
    effective_edition = options.features.edition;
  }
  lang::EditionPolicy effective_policy = options.edition_policy;
  if (effective_policy == lang::EditionPolicy::All() &&
      options.features.edition_policy != lang::EditionPolicy::All()) {
    effective_policy = options.features.edition_policy;
  }
  effective_policy.default_edition = effective_edition;

  lang::PreprocessOptions pp_opts;
  pp_opts.initial_defines = options.defines;
  pp_opts.max_macro_expansions = options.max_macro_expansions;
  pp_opts.max_expanded_bytes = options.max_expanded_bytes;
  pp_opts.vcs_compat_ops = options.vcs_compat_ops;
  pp_opts.edition_policy = effective_policy;
  pp_opts.diagnostics = &res.diagnostics;

  lang::FeatureFlags parse_features = options.features;
  parse_features.edition = effective_edition;
  parse_features.edition_policy = effective_policy;

  detail::PreparedCompilationUnits prepared;
  if (!detail::PrepareCompilationUnits(res, fids, options, pp_opts, parse_features, preprocess_only,
                                       prepared)) {
    return res;
  }
  auto& cu_ref = prepared.cu;
  auto* cu = &cu_ref;
  const auto& net_types = prepared.directives.net_types;
  // The SDK only retains the last directive. Mixed compilation units are
  // checked per design element when implicit nets are allocated.
  if (std::ranges::any_of(net_types,
                          [](const auto& entry) { return entry.second != lang::NetKind::kNone; })) {
    cu->default_nettype = "wire";
  }
  detail::NormalizeSequenceEvents(*cu);
  detail::ConfigLibState cfg_state;
  if (auto st = detail::PrepareConfigAndLibraries(*res.sources, fids, *cu, options, pp_opts,
                                                  parse_features, res.diagnostics, cfg_state);
      !st.has_value() || res.diagnostics.HasErrors()) {
    if (!res.diagnostics.HasErrors() && !st.has_value()) {
      Diagnostic d = Diagnostic::FromError(st.error());
      res.sources->EnrichDiagnostic(d, st.error().loc);
      res.diagnostics.Emit(std::move(d));
    }
    return res;
  }
  detail::NormalizeUnnamedGenerateBlocks(*cu);
  detail::StashedGenerateBinds stashed_gen_binds;
  detail::ExtractGenerateNestedBinds(*cu, stashed_gen_binds);
  if (auto st = detail::InjectBuiltinUpfPackageIfNeeded(*res.sources, *cu, prepared.tokens, pp_opts,
                                                        parse_features, res.diagnostics);
      !st.has_value() || res.diagnostics.HasErrors()) {
    if (!res.diagnostics.HasErrors() && !st.has_value()) {
      Diagnostic d = Diagnostic::FromError(st.error());
      res.sources->EnrichDiagnostic(d, st.error().loc);
      res.diagnostics.Emit(std::move(d));
    }
    return res;
  }

  lang::ElaborateOptions elab_opts;
  elab_opts.top_module = options.top_module;
  elab_opts.config_name = options.config_name;
  elab_opts.param_overrides = options.param_overrides;
  elab_opts.allow_no_modules = options.allow_no_modules;
  elab_opts.sources = res.sources.get();

  std::optional<lang::ElaboratedDesign> elab_opt;
  DiagnosticBag final_elab_diags(options.diag_filter);
  for (uint32_t pass = 0u; pass < 6u; ++pass) {
    DiagnosticBag pass_diags(options.diag_filter);
    elab_opts.diagnostics = &pass_diags;
    auto elab = lang::Elaborate(*cu, elab_opts);
    if (!elab.has_value() || pass_diags.HasErrors()) {
      for (const Diagnostic& d : pass_diags.Diagnostics()) {
        res.diagnostics.Emit(d);
      }
      if (!res.diagnostics.HasErrors() && !elab.has_value()) {
        Diagnostic d = Diagnostic::FromError(elab.error());
        res.sources->EnrichDiagnostic(d, elab.error().loc);
        res.diagnostics.Emit(std::move(d));
      }
      return res;
    }
    bool need_reelab = false;
    if (detail::HoistCrossBranchDefparams(*elab, *cu)) {
      need_reelab = true;
    }
    if (detail::RefineConfigBindingsFromElab(*elab, *cu, cfg_state)) {
      need_reelab = true;
    }
    if (!need_reelab) {
      if (detail::MaterializeGenerateNestedBinds(*elab, stashed_gen_binds, *cu)) {
        need_reelab = true;
      }
      if (detail::ExpandMultiLibraryBinds(*elab, *cu, cfg_state)) {
        need_reelab = true;
      }
    }
    if (!need_reelab || pass == 5u) {
      elab_opt = std::move(*elab);
      final_elab_diags = std::move(pass_diags);
      break;
    }
  }
  for (const Diagnostic& d : final_elab_diags.Diagnostics()) {
    res.diagnostics.Emit(d);
  }
  auto& elab = elab_opt;

  if (!elab.has_value()) {
    return res;
  }

  detail::ValidateSfcuForeignTypedefs(res, *elab, prepared.directives);
  if (res.diagnostics.HasErrors()) {
    return res;
  }

  if (options.timescale_override.has_value() && !prepared.directives.has_any_timescale) {
    elab->timescale = lang::Timescale{
        .unit_exp = options.timescale_override->unit_exp,
        .precision_exp = options.timescale_override->precision_exp,
    };
  }
  // ElaboratedDesign retains $unit classes and subprograms but omits variable declarations.
  // Borrow the parsed items for lowering while the compilation unit is still alive.
  detail::Lowerer lowerer(*res.sources, *elab, &res.diagnostics);
  auto design = lowerer.Run(cu->unit_items, prepared.tokens, net_types, &prepared.directives);
  if (!design.has_value() || res.diagnostics.HasErrors()) {
    if (!res.diagnostics.HasErrors() && !design.has_value()) {
      Diagnostic d = Diagnostic::FromError(design.error());
      res.sources->EnrichDiagnostic(d, design.error().loc);
      res.diagnostics.Emit(std::move(d));
    }
    return res;
  }

  res.design = std::move(*design);
  return res;
}

CompileResult RunFilePipeline(const std::vector<std::filesystem::path>& files,
                              const CompileOptions& options, bool preprocess_only) {
  auto sm = std::make_shared<lang::SourceManager>();
  for (const auto& dir : options.include_dirs) {
    sm->AddIncludeDir(dir);
  }
  DiagnosticBag diags(options.diag_filter);
  std::vector<uint32_t> fids;
  fids.reserve(files.size());
  std::vector<ProtectedEnvelopeMeta> ip_envelopes;
  std::vector<std::pair<std::string, std::string>> redacted_buffers;
  for (const auto& path : files) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
      diags.EmitError(DiagnosticCode::kIoError, fmt::format("failed to open '{}'", path.string()),
                      DiagnosticSpan{.file_path = path.string()});
      continue;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    std::string raw = ss.str();
    if (raw.contains("`pragma protect")) {
      auto dec = DecryptSource1735(path.string(), raw, options.ip_key_resolver);
      if (!dec.has_value()) {
        diags.EmitError(DiagnosticCode::kParseInvalidDecl, dec.error().message,
                        DiagnosticSpan{.file_path = path.string()});
        continue;
      }
      const uint32_t fid = sm->AddBuffer(path.string(), std::move(dec->decrypted_source));
      fids.push_back(fid);
      for (ProtectedEnvelopeMeta& env : dec->envelopes) {
        env.file_id = fid;
        ip_envelopes.push_back(std::move(env));
      }
      redacted_buffers.emplace_back(path.string(), std::move(dec->redacted_source));
    } else {
      const uint32_t fid = sm->AddBuffer(path.string(), raw);
      fids.push_back(fid);
      redacted_buffers.emplace_back(path.string(), std::move(raw));
    }
  }
  CompileResult res =
      RunCompilePipeline(std::move(sm), fids, options, std::move(diags), preprocess_only);
  FinalizeProtectedCompilation(res, ip_envelopes, redacted_buffers);
  return res;
}

}  // namespace

PreprocessResult PreprocessFilesWithDiagnostics(const std::vector<std::filesystem::path>& files,
                                                const CompileOptions& options) {
  auto result = RunFilePipeline(files, options, true);
  return {.diagnostics = std::move(result.diagnostics), .sources = std::move(result.sources)};
}

CompileResult CompileFilesWithDiagnostics(const std::vector<std::filesystem::path>& files,
                                          const CompileOptions& options) {
  return RunFilePipeline(files, options, false);
}

CompileResult CompileStringWithDiagnostics(std::string virtual_path, std::string content,
                                           const CompileOptions& options) {
  auto sm = std::make_shared<lang::SourceManager>();
  for (const auto& dir : options.include_dirs) {
    sm->AddIncludeDir(dir);
  }
  if (content.contains("`pragma protect")) {
    DiagnosticBag diags(options.diag_filter);
    auto dec = DecryptSource1735(virtual_path, content, options.ip_key_resolver);
    if (!dec.has_value()) {
      diags.EmitError(DiagnosticCode::kParseInvalidDecl, dec.error().message,
                      DiagnosticSpan{.file_path = virtual_path});
      return CompileResult{.design = std::nullopt, .diagnostics = std::move(diags), .sources = sm};
    }
    const uint32_t fid = sm->AddBuffer(virtual_path, std::move(dec->decrypted_source));
    for (ProtectedEnvelopeMeta& env : dec->envelopes) {
      env.file_id = fid;
    }
    std::vector<std::pair<std::string, std::string>> redacted;
    redacted.emplace_back(virtual_path, std::move(dec->redacted_source));
    CompileResult res = RunCompilePipeline(std::move(sm), {fid}, options, std::move(diags));
    FinalizeProtectedCompilation(res, dec->envelopes, redacted);
    return res;
  }
  const uint32_t fid = sm->AddBuffer(std::move(virtual_path), std::move(content));
  return RunCompilePipeline(std::move(sm), {fid}, options, DiagnosticBag(options.diag_filter));
}

Result<ir::SimDesign> CompileFiles(const std::vector<std::filesystem::path>& files,
                                   const CompileOptions& options) {
  CompileResult res = CompileFilesWithDiagnostics(files, options);
  if (!res.design.has_value() || res.diagnostics.HasErrors()) {
    return std::unexpected(res.diagnostics.FirstError());
  }
  return std::move(*res.design);
}

Result<ir::SimDesign> CompileString(std::string virtual_path, std::string content,
                                    const CompileOptions& options) {
  CompileResult res =
      CompileStringWithDiagnostics(std::move(virtual_path), std::move(content), options);
  if (!res.design.has_value() || res.diagnostics.HasErrors()) {
    return std::unexpected(res.diagnostics.FirstError());
  }
  return std::move(*res.design);
}

}  // namespace svpp::frontend
