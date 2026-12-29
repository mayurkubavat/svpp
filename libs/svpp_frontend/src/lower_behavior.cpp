/**
 * @file lower_behavior.cpp
 * @brief Scope variable initializers, continuous assignments, gate primitives, and procedural
 * process lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <unordered_set>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"
#include "lower_port_conn_util.hpp"

namespace svpp::frontend::detail {

namespace {

template <typename EvalKey>
Result<std::vector<const lang::Expr*>> BindArrayKeys(const ir::SimArray& arr, size_t dim,
                                                     const lang::AssignPatternExpr& pat,
                                                     SourceLoc loc, const lang::Expr*& fallback,
                                                     EvalKey eval_key) {
  std::vector<const lang::Expr*> values(arr.dims[dim].count, nullptr);
  bool has_other_key = false;
  for (const auto& item : pat.items) {
    if (!item.key) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, "assignment pattern mixes positional and keyed items", loc));
    }
    if (*item.key == "default") {
      if (fallback) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "duplicate default in array assignment pattern", loc));
      }
      fallback = item.value.get();
      continue;
    }
    int64_t key = 0;
    const char* end = item.key->data() + item.key->size();
    const auto parsed = std::from_chars(item.key->data(), end, key);
    bool resolved_key = (parsed.ec == std::errc{} && parsed.ptr == end);
    if (!resolved_key && item.key_expr != nullptr) {
      if (auto ev = eval_key(*item.key_expr); ev.has_value()) {
        key = *ev;
        resolved_key = true;
      }
    }
    if (!resolved_key) {
      // The SDK also represents type keys and non-literal indices as strings.
      // Don't diagnose missing numeric keys when they could cover more elements.
      has_other_key = true;
      continue;
    }
    const auto index = arr.NormalizeIndex(dim, key);
    if (!index || values[*index]) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         fmt::format("array assignment pattern index {} is {}", key,
                                                     !index ? "out of bounds" : "duplicated"),
                                         loc));
    }
    values[*index] = item.value.get();
  }
  for (auto& value : values) {
    if (!value) {
      if (!fallback && !has_other_key) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "array assignment pattern does not cover every index", loc));
      }
      value = fallback;
    }
  }
  return values;
}

double ScopeScale(const ir::SimDesign& design, ScopeId scope) {
  const ir::SimScope& sc = design.scopes[scope.Index()];
  const int32_t unit = sc.has_timescale ? sc.timescale.unit_exp : design.timescale.unit_exp;
  return std::pow(10.0, static_cast<double>(unit - design.timescale.precision_exp));
}

}  // namespace

Result<ir::BlockIrStmt> Lowerer::LowerFixedArrayPattern(ArrayId aid,
                                                        const lang::AssignPatternExpr& pat,
                                                        size_t sidx, LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx,
                                                        bool non_blocking, SourceLoc loc) {
  const ir::SimArray& arr = design_.arrays[aid.Index()];
  const auto* hint = scopes_[arr.scope.Index()].FindDirectArrayElemType(arr.name);
  const bool elem_is_real = hint != nullptr && hint->kind == lang::BaseTypeKind::kReal;
  ir::BlockIrStmt block;
  std::vector<int64_t> path(arr.dims.size());
  const auto walk = [&](auto&& self, const lang::AssignPatternExpr& pattern, size_t dim,
                        SourceLoc site, const lang::Expr* fallback) -> Status {
    const auto& bounds = arr.dims[dim];
    std::vector<const lang::Expr*> values;
    if (fallback) {
      // Recursively apply a default to an unmatched subarray. Explicit
      // index keys on the parent dimension must not be repeated here.
      values.assign(bounds.count, fallback);
    } else if (!pattern.items.empty() && pattern.items[0].key.has_value()) {
      SVPP_ASSIGN_OR_RETURN(
          values, BindArrayKeys(arr, dim, pattern, site, fallback,
                                [&](const lang::Expr& e) { return EvalStaticI64(e, sidx); }));
    } else {
      SVPP_ASSIGN_OR_RETURN(values, BindPositionalPattern(pattern, bounds.count, "array dimension",
                                                          site, [&](const lang::Expr& e) {
                                                            return EvalStaticI64(e, sidx);
                                                          }));
    }
    const int64_t step = bounds.left > bounds.right ? -1 : 1;
    for (size_t i = 0; i < values.size(); ++i) {
      const auto* value = values[i];
      if (!value) {
        continue;
      }
      path[dim] = bounds.left + static_cast<int64_t>(i) * step;
      const auto* nested = std::get_if<lang::AssignPatternExpr>(&value->node);
      const bool scalar_literal = std::holds_alternative<lang::IntLiteralExpr>(value->node) ||
                                  std::holds_alternative<lang::RealLiteralExpr>(value->node) ||
                                  std::holds_alternative<lang::TimeLiteralExpr>(value->node) ||
                                  std::holds_alternative<lang::StringLiteralExpr>(value->node);
      if (dim + 1u < path.size()) {
        if (nested) {
          SVPP_RETURN_IF_ERROR(self(self, *nested, dim + 1u, value->loc, nullptr));
        } else if (value == fallback) {
          SVPP_RETURN_IF_ERROR(self(self, pattern, dim + 1u, value->loc, fallback));
        } else if (scalar_literal) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              "array assignment pattern requires a subarray for this dimension", value->loc));
        }
        continue;
      }
      if (scalar_literal && value != fallback && hint && !hint->is_packed && !hint->is_union &&
          !hint->struct_fields.empty()) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            "array assignment pattern requires an unpacked structure value for each element",
            value->loc));
      }
      if (nested != nullptr && (hint == nullptr || hint->struct_fields.empty())) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            "array assignment pattern does not allow a nested pattern for a scalar element",
            value->loc));
      }
      SVPP_ASSIGN_OR_RETURN(auto rhs, LowerExpr(*value, sidx, fb, hint, pkg_ctx));
      std::vector<ir::IrExprPtr> indices;
      indices.reserve(path.size());
      for (const int64_t index : path) {
        indices.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromI64(32, index, true)}, .loc = site}));
      }
      block.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::AssignIrStmt{.non_blocking = non_blocking,
                               .lhs = ir::IrLvalue{.target = std::make_unique<ir::ArrayLval>(
                                                       ir::ArrayLval{.array = aid,
                                                                     .indices = std::move(indices),
                                                                     .slice = std::nullopt}),
                                                   .width = arr.elem_width,
                                                   .is_signed = arr.elem_signed,
                                                   .four_state = arr.elem_four_state,
                                                   .is_real = elem_is_real},
                               .rhs = std::move(rhs)},
          .loc = site}));
    }
    return OkStatus();
  };
  SVPP_RETURN_IF_ERROR(walk(walk, pat, 0u, loc, nullptr));
  return block;
}

Status Lowerer::LowerScopeVarInits(size_t sidx) {
  const ScopeContext& ctx = scopes_[sidx];
  const lang::ElaboratedInstance& elab = *ctx.elab;
  const double scale = ScopeScale(design_, ctx.scope_id);
  auto register_net_strength = [&](size_t proc_start, const lang::DriveStrengthSpec& drive_str) {
    if (drive_str.Empty()) {
      return;
    }
    for (size_t pi = proc_start; pi < design_.processes.size(); ++pi) {
      if (const auto& p = design_.processes[pi]; p.cont_net_target.has_value()) {
        RegisterDriverStrengthDelay(p.cont_net_target->net, p.cont_net_target->driver,
                                    SignalId::Invalid(), p.id, ctx.scope_id, "assign", drive_str,
                                    ir::DelayTuple{}, scale);
      }
    }
  };
  auto struct_hint_of = [&](const lang::ElaboratedSignal& esig) -> const lang::ResolvedType* {
    if (const auto* rt = ctx.FindDirectSignalType(esig.name); rt != nullptr) {
      return rt;
    }
    return &esig.type;
  };
  auto make_sig_lval = [&](SignalId sid, const ir::SimSignal& s) -> ir::IrLvalue {
    return ir::IrLvalue{.target = ir::SignalLval{.signal = sid, .slice = std::nullopt},
                        .width = s.width,
                        .is_signed = s.is_signed,
                        .four_state = s.four_state,
                        .is_real = s.is_real,
                        .hvl_kind = s.hvl_kind,
                        .class_id = s.class_id,
                        .covergroup_id = s.covergroup_id,
                        .enum_id = s.enum_id};
  };

  // 1. Evaluate constant signal initializers (`logic clk = 0;`), lower net declaration
  //    assignments (`wire [7:0] y = a + b;`, IEEE 1800-2023 §10.3.1) into continuous assigns,
  //    and emit a t=0 initializer process for non-constant module/interface variable initializers
  //    (`cg_t cg = new();`, `cls_t c = new();`, `string s = "hi";`, IEEE 1800-2023 §6.8 / §19.4).
  ir::BlockIrStmt var_init_blk;
  std::vector<ir::LocalSlotMeta> var_init_locals;
  LocalFrameBuilder var_init_fb;
  var_init_fb.assignment_forbidden = true;
  var_init_fb.slots = &var_init_locals;
  for (const lang::ElaboratedSignal& esig : elab.Signals()) {
    if (esig.init_expr == nullptr) {
      continue;
    }
    const bool is_net_decl =
        esig.type.net_kind != lang::NetKind::kNone || esig.type.is_user_nettype;
    // Dynamic arrays and queues have unpacked dimensions but use signal-backed handles.
    const auto sid = ctx.FindDirectSignal(esig.name);
    const auto hk = !sid.has_value() ? ir::HvlKind::kNone : design_.signals[sid->Index()].hvl_kind;
    if ((!esig.unpacked_dims.empty() || !esig.type.unpacked_dims.empty()) &&
        hk != ir::HvlKind::kDynArray && hk != ir::HvlKind::kQueue &&
        hk != ir::HvlKind::kAssocArray) {
      const auto aid = LookupScopeArray(sidx, esig.name);
      const auto* pat = std::get_if<lang::AssignPatternExpr>(&esig.init_expr->node);
      if (!aid.has_value() || pat == nullptr) {
        continue;
      }
      const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, esig.gen_ctx.get(), sidx);
      auto block = LowerFixedArrayPattern(*aid, *pat, sidx, is_net_decl ? nullptr : &var_init_fb,
                                          "", false, esig.init_expr->loc);
      if (!block.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(block).error());
        }
        RecordLowerError(block.error());
        continue;
      }
      const size_t proc_start = design_.processes.size();
      for (auto& stmt : block->stmts) {
        if (is_net_decl) {
          if (auto* as = std::get_if<ir::AssignIrStmt>(&stmt->node); as != nullptr) {
            AddLvalContAssign(ctx.scope_id, std::move(as->lhs), std::move(as->rhs), stmt->loc);
          }
        } else {
          var_init_blk.stmts.push_back(std::move(stmt));
        }
      }
      if (is_net_decl) {
        register_net_strength(proc_start, esig.type.drive_strength);
      }
      continue;
    }
    if (!sid.has_value()) {
      const auto ait = ctx.inout_aliases.find(esig.name);
      if (!is_net_decl || ait == ctx.inout_aliases.end()) {
        continue;
      }
      const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, esig.gen_ctx.get(), sidx);
      const lang::ResolvedType* struct_hint = struct_hint_of(esig);
      const size_t proc_start = design_.processes.size();
      for (const InoutSlice& sl : ait->second) {
        auto rhs_full = LowerExpr(*esig.init_expr, sidx, nullptr, struct_hint, "");
        if (!rhs_full.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(rhs_full).error());
          }
          RecordLowerError(rhs_full.error());
          break;
        }
        ir::IrExprPtr piece = std::move(*rhs_full);
        if (sl.child_lsb != 0u || ait->second.size() > 1u) {
          piece = std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::SliceIrExpr{.base = std::move(piece),
                                                 .lsb_expr = MakeConstU32(sl.child_lsb, esig.loc),
                                                 .width = sl.width,
                                                 .result_signed = false,
                                                 .base_lsb = 0,
                                                 .base_descending = true,
                                                 .raw_zero_based = true},
                         .loc = esig.loc});
        }
        design_.processes.push_back(ir::SimProcess{
            .id = ProcessId(static_cast<uint32_t>(design_.processes.size())),
            .scope = ctx.scope_id,
            .kind = ir::SimProcessKind::kContinuousAssign,
            .cont_rhs = std::move(piece),
            .cont_net_target = AllocNetDriver(sl.phys_sig, sl.phys_lsb, sl.width, esig.loc),
            .loc = esig.loc});
      }
      register_net_strength(proc_start, esig.type.drive_strength);
      continue;
    }
    const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, esig.gen_ctx.get(), sidx);
    const ir::SimSignal& sig_ref = design_.signals[sid->Index()];
    if (is_net_decl || sig_ref.net_kind != NetKind::kVar) {
      auto rhs = LowerExpr(*esig.init_expr, sidx, nullptr, struct_hint_of(esig), "");
      if (!rhs.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(rhs).error());
        }
        RecordLowerError(rhs.error());
        continue;
      }
      SVPP_RETURN_IF_ERROR(CheckStreamAssignment(make_sig_lval(*sid, sig_ref), **rhs));
      const size_t proc_start = design_.processes.size();
      AddDirectContAssign(ctx.scope_id, *sid, std::move(*rhs), esig.loc);
      register_net_strength(proc_start, esig.type.drive_strength);
    } else if (sig_ref.hvl_kind == ir::HvlKind::kNone &&
               EvalStaticLogic(*esig.init_expr, sidx).has_value()) {
      const auto cv = EvalStaticLogic(*esig.init_expr, sidx);
      ir::SimSignal& s = design_.signals[sid->Index()];
      s.init_val = cv->Resize(s.width, s.is_signed);
      if (!s.four_state) {
        s.init_val = s.init_val.ToTwoState();
      }
    } else if (sig_ref.hvl_kind != ir::HvlKind::kNone ||
               !std::holds_alternative<lang::AssignPatternExpr>(esig.init_expr->node) ||
               !esig.type.struct_fields.empty()) {
      ir::IrLvalue lhs = make_sig_lval(*sid, sig_ref);
      Result<ir::IrExprPtr> rhs =
          std::unexpected(Error::Make(ErrorCode::kInternal, "unreachable", esig.loc));
      if (const auto* ne = std::get_if<lang::NewExpr>(&esig.init_expr->node); ne != nullptr) {
        rhs = LowerNewExpr(*ne, lhs, *esig.init_expr, sidx, &var_init_fb, "", esig.loc);
      } else if (IsCollectionLiteral(*esig.init_expr, lhs.hvl_kind)) {
        rhs = LowerCollectionLiteral(*esig.init_expr, lhs, sidx, &var_init_fb, "", esig.loc);
      } else {
        rhs = LowerExpr(*esig.init_expr, sidx, &var_init_fb, &esig.type, "");
        if (rhs.has_value() && lhs.hvl_kind == ir::HvlKind::kQueue && *rhs != nullptr) {
          if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>((*rhs)->node); clit != nullptr) {
            clit->kind = ir::HvlKind::kQueue;
          }
        }
      }
      if (!rhs.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(rhs).error());
        }
        RecordLowerError(rhs.error());
        continue;
      }
      SVPP_RETURN_IF_ERROR(CheckStreamAssignment(lhs, **rhs));
      var_init_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::AssignIrStmt{
                  .non_blocking = false, .lhs = std::move(lhs), .rhs = std::move(*rhs)},
          .loc = esig.loc,
      }));
    }
  }
  if (!var_init_blk.stmts.empty()) {
    const ProcessId pid(static_cast<uint32_t>(design_.processes.size()));
    var_init_proc_ids_.insert(static_cast<uint32_t>(pid.Index()));
    design_.processes.push_back(ir::SimProcess{
        .id = pid,
        .scope = ctx.scope_id,
        .kind = ir::SimProcessKind::kInitial,
        .is_var_init = true,
        .locals = std::move(var_init_locals),
        .body = std::make_unique<ir::IrStmt>(
            ir::IrStmt{.node = std::move(var_init_blk), .loc = elab.loc}),
        .loc = elab.loc,
    });
  }
  return OkStatus();
}

Status Lowerer::LowerScopeBehavior(size_t sidx) {
  const ScopeContext& ctx = scopes_[sidx];
  const lang::ElaboratedInstance& elab = *ctx.elab;
  auto handle_err = [&](Status st) -> Status {
    if (st.has_value()) {
      return OkStatus();
    }
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
    return OkStatus();
  };

  // 2. Lower child module `input` / `output` port connections into continuous assigns.
  for (const auto& [cname, child_sidx] : ctx.child_scopes) {
    if (design_.scopes[scopes_[child_sidx].scope_id.Index()].parent != ctx.scope_id) {
      continue;  // Skip aliased interface port references.
    }
    const lang::ElaboratedInstance& celab = *scopes_[child_sidx].elab;
    if (celab.inst_ast == nullptr) {
      continue;
    }
    if (celab.decl != nullptr && celab.decl->is_primitive) {
      scopes_[child_sidx].cached_port_conn_map.reset();
      SVPP_RETURN_IF_ERROR(handle_err(LowerUdpInstance(sidx, child_sidx)));
      continue;
    }
    const ScopedGenCtx child_gen_guard(active_gen_ctx_, active_gen_scope_, celab.gen_ctx.get(),
                                       sidx);
    const lang::ModuleInstDecl& iast = *celab.inst_ast;
    std::unordered_map<std::string, PortConnEntry> pmap;
    if (scopes_[child_sidx].cached_port_conn_map.has_value()) {
      pmap = std::move(*scopes_[child_sidx].cached_port_conn_map);
      scopes_[child_sidx].cached_port_conn_map.reset();
    } else {
      pmap = BuildPortConnMap(iast, celab.Ports());
    }

    for (const lang::ElaboratedSignal& port : celab.Ports()) {
      if ((port.port_dir == lang::PortDir::kInout &&
           scopes_[child_sidx].inout_aliases.contains(port.name)) ||
          port.port_dir == lang::PortDir::kRef ||
          scopes_[child_sidx].ref_ports.contains(port.name) ||
          scopes_[child_sidx].collapsed_ports.contains(port.name)) {
        continue;  // Already aliased directly to parent physical nets or variables!
      }
      const auto pit = pmap.find(port.name);
      if (pit == pmap.end()) {
        continue;
      }
      const PortConnEntry& entry = pit->second;
      const auto csig = scopes_[child_sidx].FindDirectSignal(port.name);
      if (!csig.has_value()) {
        if (const auto carr = scopes_[child_sidx].FindDirectArray(port.name); carr.has_value()) {
          SVPP_RETURN_IF_ERROR(handle_err(LowerUnpackedArrayPortConn(
              sidx, child_sidx, port, *carr, entry.expr, entry.from_wildcard, iast.loc)));
        }
        continue;
      }
      if (entry.expr == nullptr && celab.is_bind && entry.from_wildcard &&
          !ParentHasWildcardPortMatch(sidx, port.name)) {
        SVPP_RETURN_IF_ERROR(HandleBindUnmatchedWildcard(celab, port.name, iast.loc));
        continue;
      }
      const SignalId child_sig = *csig;
      lang::IdentExpr implicit_parent_id{.package_scope = {}, .name = port.name};
      lang::Expr implicit_parent_expr{.node = std::move(implicit_parent_id), .loc = iast.loc};
      const lang::Expr& parent_expr = (entry.expr != nullptr) ? *entry.expr : implicit_parent_expr;

      if (celab.array_elem_index.has_value()) {
        SVPP_RETURN_IF_ERROR(
            handle_err(LowerInstanceArrayPortConn(sidx, child_sidx, port, parent_expr, iast.loc)));
        continue;
      }

      if (port.port_dir == lang::PortDir::kInput || port.port_dir == lang::PortDir::kInout) {
        // `child.port = parent_expr;` (also drives unaliased non-lvalue `inout` ports)
        auto rhs = LowerExpr(parent_expr, sidx, nullptr, &port.type, "");
        if (!rhs.has_value()) {
          SVPP_RETURN_IF_ERROR(handle_err(std::unexpected(std::move(rhs).error())));
          continue;
        }
        AddDirectContAssign(ctx.scope_id, child_sig, std::move(*rhs), iast.loc);
      } else if (port.port_dir == lang::PortDir::kOutput) {
        // `parent_lval = child.port;`
        auto lhs = LowerLvalue(parent_expr, sidx, nullptr);
        if (!lhs.has_value()) {
          SVPP_RETURN_IF_ERROR(handle_err(std::unexpected(std::move(lhs).error())));
          continue;
        }
        auto rhs = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::SignalReadExpr{.signal = child_sig}, .loc = iast.loc});
        AddLvalContAssign(ctx.scope_id, std::move(*lhs), std::move(rhs), iast.loc);
      }
    }
  }

  // 3. Lower continuous `assign` declarations.
  const auto& assigns = elab.Assigns();
  const auto& assign_gen_ctxs = elab.AssignGenCtxs();
  for (size_t ai = 0; ai < assigns.size(); ++ai) {
    const lang::ContinuousAssignDecl* ca = assigns[ai];
    const lang::GenerateContext* gctx =
        ai < assign_gen_ctxs.size() ? assign_gen_ctxs[ai].get() : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, gctx, sidx);
    SVPP_RETURN_IF_ERROR(handle_err(LowerContinuousAssignWithTemplate(sidx, ai, *ca)));
  }

  // 4. Lower gate, switch & pull primitives (`bufif1`, `and`, `nmos`, `tran`, `pullup`, ...).
  const auto& gates = elab.Gates();
  const auto& gate_gen_ctxs = elab.GateGenCtxs();
  for (size_t gi = 0; gi < gates.size(); ++gi) {
    const lang::GateInstDecl* gate = gates[gi];
    const lang::GenerateContext* gctx =
        gi < gate_gen_ctxs.size() ? gate_gen_ctxs[gi].get() : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, gctx, sidx);
    SVPP_RETURN_IF_ERROR(handle_err(LowerGateInst(sidx, *gate)));
  }

  // 4a. Lower IEEE 1800-2023 §10.11 net `alias` statements.
  SVPP_RETURN_IF_ERROR(handle_err(LowerScopeAliases(sidx)));

  // 5. Lower procedural processes (`initial`, `final`, `always`, `always_ff`, `always_comb`).
  const auto& processes = elab.Processes();
  const auto& process_gen_ctxs = elab.ProcessGenCtxs();
  for (size_t pi = 0; pi < processes.size(); ++pi) {
    const lang::ProcessDecl* p = processes[pi];
    const lang::GenerateContext* gctx =
        pi < process_gen_ctxs.size() ? process_gen_ctxs[pi].get() : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, gctx, sidx);
    SVPP_RETURN_IF_ERROR(handle_err(LowerProceduralProcessWithTemplate(sidx, pi, *p)));
  }

  return OkStatus();
}

void Lowerer::AddDirectContAssign(ScopeId scope, SignalId target_sig, ir::IrExprPtr rhs,
                                  SourceLoc loc) {
  const ir::SimSignal& s = design_.signals[target_sig.Index()];
  ir::SimProcess proc;
  proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
  proc.scope = scope;
  proc.kind = ir::SimProcessKind::kContinuousAssign;
  proc.loc = loc;
  if (s.backing_net.IsValid()) {
    proc.cont_net_target = AllocNetDriver(target_sig, 0, s.width, loc);
    proc.cont_rhs = std::move(rhs);
  } else {
    proc.body = std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node =
            ir::AssignIrStmt{
                .non_blocking = false,
                .lhs = ir::IrLvalue{.target =
                                        ir::SignalLval{.signal = target_sig, .slice = std::nullopt},
                                    .width = s.width,
                                    .is_signed = s.is_signed,
                                    .four_state = s.four_state},
                .rhs = std::move(rhs),
            },
        .loc = loc,
    });
  }
  design_.processes.push_back(std::move(proc));
}

void Lowerer::AddLvalContAssign(ScopeId scope, ir::IrLvalue lhs, ir::IrExprPtr rhs, SourceLoc loc) {
  if (auto* cl = std::get_if<ir::ConcatLval>(&lhs.target);
      cl != nullptr && !cl->parts.empty() && LvalHasNetDriverTarget(lhs)) {
    if (cl->parts.size() == 1u) {
      AddLvalContAssign(scope, std::move(cl->parts[0]), std::move(rhs), loc);
      return;
    }
    uint32_t total_w = 0u;
    for (const ir::IrLvalue& part : cl->parts) {
      total_w += std::max<uint32_t>(1u, part.width);
    }
    SignalId base_sig = SignalId::Invalid();
    uint32_t base_off = 0u;
    if (rhs != nullptr) {
      if (const auto* sr = std::get_if<ir::SignalReadExpr>(&rhs->node);
          sr != nullptr && sr->signal.IsValid() &&
          design_.signals[sr->signal.Index()].width >= total_w) {
        base_sig = sr->signal;
      } else if (const auto* sl = std::get_if<ir::SliceIrExpr>(&rhs->node);
                 sl != nullptr && sl->raw_zero_based && sl->width >= total_w &&
                 sl->base != nullptr && sl->lsb_expr != nullptr) {
        const auto* bsr = std::get_if<ir::SignalReadExpr>(&sl->base->node);
        const auto* lce = std::get_if<ir::ConstExpr>(&sl->lsb_expr->node);
        if (bsr != nullptr && bsr->signal.IsValid() && lce != nullptr && lce->value.IsKnown()) {
          const auto off_i64 = static_cast<int64_t>(
              lce->value.Resize(64u, lce->value.IsSigned()).ToU64().value_or(0u));
          const uint32_t bsig_w = design_.signals[bsr->signal.Index()].width;
          if (off_i64 >= 0 && static_cast<uint64_t>(off_i64) + total_w <= bsig_w) {
            base_sig = bsr->signal;
            base_off = static_cast<uint32_t>(off_i64);
          }
        }
      }
    }
    if (!base_sig.IsValid()) {
      base_sig = SignalId(static_cast<uint32_t>(design_.signals.size()));
      const std::string tname = fmt::format("__concat_ca_{}", base_sig.raw);
      design_.signals.push_back(ir::SimSignal{
          .id = base_sig,
          .scope = scope,
          .name = tname,
          .full_path = fmt::format("{}.{}", design_.scopes[scope.Index()].full_path, tname),
          .width = total_w,
          .msb = static_cast<int32_t>(total_w > 0u ? total_w - 1u : 0u),
          .lsb = 0,
          .is_signed = false,
          .four_state = true,
          .net_kind = NetKind::kVar,
          .init_val = Logic4::AllX(total_w, false),
          .loc = loc,
      });
      AddDirectContAssign(scope, base_sig, std::move(rhs), loc);
    }
    uint32_t bit_off = 0u;
    for (size_t i = cl->parts.size(); i-- > 0;) {
      ir::IrLvalue part = std::move(cl->parts[i]);
      const uint32_t pw = std::max<uint32_t>(1u, part.width);
      auto part_rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                      .node = ir::SignalReadExpr{.signal = base_sig}, .loc = loc}),
                                  .lsb_expr = MakeConstU32(base_off + bit_off, loc),
                                  .width = pw,
                                  .result_signed = part.is_signed,
                                  .base_lsb = 0,
                                  .base_descending = true,
                                  .raw_zero_based = true},
          .loc = loc,
      });
      AddLvalContAssign(scope, std::move(part), std::move(part_rhs), loc);
      bit_off += pw;
    }
    return;
  }
  if (auto ndt = TryAllocNetDriverForLval(lhs, loc); ndt.has_value()) {
    ir::SimProcess proc;
    proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
    proc.scope = scope;
    proc.kind = ir::SimProcessKind::kContinuousAssign;
    proc.loc = loc;
    proc.cont_net_target = *ndt;
    proc.cont_rhs = std::move(rhs);
    design_.processes.push_back(std::move(proc));
    return;
  }
  ir::SimProcess proc;
  proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
  proc.scope = scope;
  proc.kind = ir::SimProcessKind::kContinuousAssign;
  proc.loc = loc;
  proc.body = std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::AssignIrStmt{.non_blocking = false, .lhs = std::move(lhs), .rhs = std::move(rhs)},
      .loc = loc,
  });
  design_.processes.push_back(std::move(proc));
}

Status Lowerer::LowerContinuousAssign(size_t sidx, const lang::ContinuousAssignDecl& ca) {
  const ScopeContext& ctx = scopes_[sidx];
  const size_t proc_start = design_.processes.size();
  const double scale = ScopeScale(design_, ctx.scope_id);
  const ir::DelayTuple ca_delays =
      ExtractDelayTupleAfterLoc(ca.loc, sidx, /*stop_at_lparen_non_strength=*/true);

  auto register_strength_delay = [&]() {
    if (ca.drive_strength.Empty() && ca_delays.Empty()) {
      return;
    }
    for (size_t pi = proc_start; pi < design_.processes.size(); ++pi) {
      const ir::SimProcess& p = design_.processes[pi];
      const NetId nid = p.cont_net_target ? p.cont_net_target->net : NetId::Invalid();
      const DriverId did = p.cont_net_target ? p.cont_net_target->driver : DriverId::Invalid();
      SignalId direct_sig = SignalId::Invalid();
      if (!p.cont_net_target && p.body != nullptr) {
        if (const auto* as = std::get_if<ir::AssignIrStmt>(&p.body->node)) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&as->lhs.target)) {
            direct_sig = sl->signal;
          }
        }
      }
      if (direct_sig.IsValid() &&
          design_.signals[direct_sig.Index()].name.starts_with("__concat_ca_")) {
        continue;
      }
      if (nid.IsValid() || direct_sig.IsValid()) {
        RegisterDriverStrengthDelay(nid, did, direct_sig, p.id, ctx.scope_id, "assign",
                                    ca.drive_strength, ca_delays, scale);
      }
    }
  };

  // Check if LHS is an `inout` aliased port (whole vector, slice, or bit-select).
  if (auto st = TryLowerInoutAssign(sidx, ca); st.has_value()) {
    if (st->has_value()) {
      register_strength_delay();
    }
    return std::move(*st);
  }

  // Whole or sliced fixed unpacked array continuous assigns (`assign dst = src;`,
  // `assign dst[1:2] = src[0:1];`).
  if (auto pair = TryLowerArrayPair(*ca.lhs, *ca.rhs, /*writing=*/false, sidx, nullptr, "")) {
    SVPP_ASSIGN_OR_RETURN(auto arrays, std::move(*pair));
    auto* dst_cat = std::get_if<ir::ConcatIrExpr>(&arrays.left->node);
    auto* src_cat = std::get_if<ir::ConcatIrExpr>(&arrays.right->node);
    if (dst_cat && src_cat && dst_cat->parts.size() == src_cat->parts.size()) {
      for (size_t i = 0; i < dst_cat->parts.size(); ++i) {
        if (auto* ar = std::get_if<ir::ArrayReadExpr>(&dst_cat->parts[i]->node)) {
          const ir::SimArray& arr = design_.arrays[ar->array.Index()];
          const auto* elem = scopes_[arr.scope.Index()].FindDirectArrayElemType(arr.name);
          AddLvalContAssign(
              ctx.scope_id,
              ir::IrLvalue{.target = std::make_unique<ir::ArrayLval>(ir::ArrayLval{
                               .array = ar->array, .indices = std::move(ar->indices)}),
                           .width = arr.elem_width,
                           .is_signed = arr.elem_signed,
                           .four_state = arr.elem_four_state,
                           .is_real = elem != nullptr && elem->kind == lang::BaseTypeKind::kReal},
              std::move(src_cat->parts[i]), ca.loc);
        }
      }
      register_strength_delay();
      return OkStatus();
    }
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*ca.lhs, sidx, nullptr));
  // Whole fixed unpacked array assignment patterns (`assign dst = '{...};`) and constant arrays.
  if (const auto* arr = ir::GetBoxedIf<ir::ArrayLval>(lhs.target);
      arr != nullptr && arr->indices.empty() && !arr->slice.has_value()) {
    std::optional<ir::BlockIrStmt> blk;
    if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&ca.rhs->node); pat != nullptr) {
      SVPP_ASSIGN_OR_RETURN(
          blk, LowerFixedArrayPattern(arr->array, *pat, sidx, nullptr, "", false, ca.rhs->loc));
    } else if (const auto cparam = LookupConstArrayParamForExpr(*ca.rhs, sidx, nullptr, "");
               cparam.has_value()) {
      SVPP_ASSIGN_OR_RETURN(
          blk, LowerFixedArrayFromConstParam(arr->array, *cparam, false, ca.rhs->loc));
    }
    if (blk.has_value()) {
      for (auto& stmt : blk->stmts) {
        if (auto* as = std::get_if<ir::AssignIrStmt>(&stmt->node); as != nullptr) {
          AddLvalContAssign(ctx.scope_id, std::move(as->lhs), std::move(as->rhs), ca.loc);
        }
      }
      register_strength_delay();
      return OkStatus();
    }
  }

  const lang::ResolvedType* struct_hint = InferLhsStructType(*ca.lhs, sidx, nullptr);
  std::optional<lang::ResolvedType> owned_hint;
  if (struct_hint == nullptr) {
    owned_hint = InferLhsStructTypeOwned(*ca.lhs, sidx, nullptr);
    struct_hint = owned_hint.has_value() ? &(*owned_hint) : nullptr;
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr rhs,
                        LowerAssignRhsExpr(*ca.lhs, lhs, *ca.rhs, struct_hint, sidx, nullptr, ""));
  AddLvalContAssign(ctx.scope_id, std::move(lhs), std::move(rhs), ca.loc);
  register_strength_delay();
  return OkStatus();
}

Status Lowerer::LowerGateInst(size_t sidx, const lang::GateInstDecl& gate) {
  if (gate.kind == lang::GateKind::kSwitchUni || gate.kind == lang::GateKind::kSwitchBidi ||
      gate.kind == lang::GateKind::kPull) {
    return LowerSwitchOrPullInst(sidx, gate);
  }
  if (gate.terminals.size() < 2) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "gate primitive requires at least 2 terminals", gate.loc));
  }
  const ScopeContext& ctx = scopes_[sidx];
  const ir::SimGateKind gk = ConvertGateKind(gate.kind);
  const bool is_tristate = (gk == ir::SimGateKind::kBufif0 || gk == ir::SimGateKind::kBufif1 ||
                            gk == ir::SimGateKind::kNotif0 || gk == ir::SimGateKind::kNotif1);
  const double scale = ScopeScale(design_, ctx.scope_id);
  const ir::DelayTuple gate_delays =
      ExtractDelayTupleAfterLoc(gate.loc, sidx, /*stop_at_lparen_non_strength=*/true);
  const std::string prim_label = gate.inst_name.empty() ? gate.primitive_kw : gate.inst_name;
  const size_t proc_start = design_.processes.size();

  uint32_t gate_width = 1;
  if (gate.array_range.has_value() && gate.array_range->msb != nullptr &&
      gate.array_range->lsb != nullptr) {
    SVPP_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*gate.array_range->msb, sidx));
    SVPP_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*gate.array_range->lsb, sidx));
    gate_width = static_cast<uint32_t>(std::abs(hi - lo) + 1);
  }

  // Check if terminal[0] (output) is an `inout` aliased port (whole vector or bit-select).
  if (auto st = TryLowerInoutGate(sidx, gate, gk, is_tristate); st.has_value()) {
    if (st->has_value() && (!gate.drive_strength.Empty() || !gate_delays.Empty())) {
      for (size_t pi = proc_start; pi < design_.processes.size(); ++pi) {
        const ir::SimProcess& p = design_.processes[pi];
        if (p.gate_spec.has_value() && p.gate_spec->net_target.has_value()) {
          RegisterDriverStrengthDelay(p.gate_spec->net_target->net, p.gate_spec->net_target->driver,
                                      SignalId::Invalid(), p.id, ctx.scope_id, prim_label,
                                      gate.drive_strength, gate_delays, scale);
        }
      }
    }
    return std::move(*st);
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue out_lval, LowerLvalue(*gate.terminals[0], sidx, nullptr));
  if (!gate.array_range.has_value()) {
    gate_width = out_lval.width;
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr data_e,
                        LowerExpr(*gate.terminals[1], sidx, nullptr, nullptr, ""));
  ir::IrExprPtr ctrl_e;
  std::vector<ir::IrExprPtr> extra;
  if (is_tristate) {
    if (gate.terminals.size() < 3) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "tri-state gate requires control terminal", gate.loc));
    }
    SVPP_ASSIGN_OR_RETURN(ctrl_e, LowerExpr(*gate.terminals[2], sidx, nullptr, nullptr, ""));
  } else {
    for (size_t i = 2; i < gate.terminals.size(); ++i) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ei,
                            LowerExpr(*gate.terminals[i], sidx, nullptr, nullptr, ""));
      extra.push_back(std::move(ei));
    }
  }

  ir::GateEvalSpec spec;
  spec.kind = gk;
  spec.width = gate_width;
  spec.data_expr = std::move(data_e);
  spec.ctrl_expr = std::move(ctrl_e);
  spec.extra_inputs = std::move(extra);

  if (auto ndt = TryAllocNetDriverForLval(out_lval, gate.loc); ndt.has_value()) {
    spec.net_target = *ndt;
  } else {
    spec.direct_target = std::move(out_lval);
  }

  ir::SimProcess proc;
  proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
  proc.scope = ctx.scope_id;
  proc.kind = ir::SimProcessKind::kGatePrimitive;
  proc.loc = gate.loc;
  const NetId drv_net = spec.net_target.has_value() ? spec.net_target->net : NetId::Invalid();
  const DriverId drv_id =
      spec.net_target.has_value() ? spec.net_target->driver : DriverId::Invalid();
  SignalId direct_sig = SignalId::Invalid();
  if (!drv_net.IsValid() && spec.direct_target.has_value()) {
    if (const auto* sl = std::get_if<ir::SignalLval>(&spec.direct_target->target); sl != nullptr) {
      direct_sig = sl->signal;
    }
  }
  proc.gate_spec = std::move(spec);
  design_.processes.push_back(std::move(proc));
  RegisterDriverStrengthDelay(drv_net, drv_id, direct_sig, design_.processes.back().id,
                              ctx.scope_id, prim_label, gate.drive_strength, gate_delays, scale);
  return OkStatus();
}

}  // namespace svpp::frontend::detail
