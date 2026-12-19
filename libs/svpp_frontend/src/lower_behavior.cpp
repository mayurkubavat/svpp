#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <unordered_set>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"

namespace svpp::frontend::detail {

namespace {

Result<std::vector<const lang::Expr*>> BindArrayKeys(const ir::SimArray& arr, size_t dim,
                                                     const lang::AssignPatternExpr& pat,
                                                     SourceLoc loc, const lang::Expr*& fallback) {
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
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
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

}  // namespace

Result<ir::BlockIrStmt> Lowerer::LowerFixedArrayPattern(ArrayId aid,
                                                        const lang::AssignPatternExpr& pat,
                                                        size_t sidx, LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx,
                                                        bool non_blocking, SourceLoc loc) {
  const ir::SimArray& arr = design_.arrays[aid.Index()];
  const auto& types = scopes_[arr.scope.Index()].array_elem_types;
  const auto type = types.find(arr.name);
  const auto* hint = type != types.end() ? &type->second : nullptr;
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
      SVPP_ASSIGN_OR_RETURN(values, BindArrayKeys(arr, dim, pattern, site, fallback));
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
                               .lhs = ir::IrLvalue{.target =
                                                       ir::ArrayLval{.array = aid,
                                                                     .indices = std::move(indices),
                                                                     .slice = std::nullopt},
                                                   .width = arr.elem_width,
                                                   .is_signed = arr.elem_signed,
                                                   .four_state = arr.elem_four_state},
                               .rhs = std::move(rhs),
                               .intra_delay = nullptr},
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

  // 1. Evaluate constant signal initializers (`logic clk = 0;`), lower net declaration
  //    assignments (`wire [7:0] y = a + b;`, IEEE 1800-2023 §10.3.1) into continuous assigns,
  //    and emit a t=0 initializer process for non-constant module/interface variable initializers
  //    (`cg_t cg = new();`, `cls_t c = new();`, `string s = "hi";`, IEEE 1800-2023 §6.8 / §19.4).
  ir::BlockIrStmt var_init_blk;
  std::vector<ir::LocalSlotMeta> var_init_locals;
  LocalFrameBuilder var_init_fb;
  var_init_fb.assignment_forbidden = true;
  var_init_fb.slots = &var_init_locals;
  for (const lang::ElaboratedSignal& esig : elab.signals) {
    if (esig.init_expr == nullptr) {
      continue;
    }
    // Dynamic arrays and queues have unpacked dimensions but use signal-backed handles.
    const auto sit = ctx.signals.find(esig.name);
    const auto hk = sit == ctx.signals.end() ? ir::HvlKind::kNone
                                             : design_.signals[sit->second.Index()].hvl_kind;
    if (!esig.unpacked_dims.empty() && hk != ir::HvlKind::kDynArray && hk != ir::HvlKind::kQueue &&
        hk != ir::HvlKind::kAssocArray) {
      const auto aid = LookupScopeArray(sidx, esig.name);
      const auto* pat = std::get_if<lang::AssignPatternExpr>(&esig.init_expr->node);
      if (!aid.has_value() || pat == nullptr) {
        continue;
      }
      const ScopedGenCtx gen_guard(active_gen_ctx_, esig.gen_ctx.get());
      auto block =
          LowerFixedArrayPattern(*aid, *pat, sidx, &var_init_fb, "", false, esig.init_expr->loc);
      if (!block.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(block).error());
        }
        RecordLowerError(block.error());
        continue;
      }
      for (auto& stmt : block->stmts) {
        var_init_blk.stmts.push_back(std::move(stmt));
      }
      continue;
    }
    if (sit == ctx.signals.end()) {
      continue;
    }
    const ScopedGenCtx gen_guard(active_gen_ctx_, esig.gen_ctx.get());
    const ir::SimSignal& sig_ref = design_.signals[sit->second.Index()];
    if (esig.type.net_kind != lang::NetKind::kNone) {
      auto rhs = LowerExpr(*esig.init_expr, sidx, nullptr, &esig.type, "");
      if (!rhs.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(rhs).error());
        }
        RecordLowerError(rhs.error());
        continue;
      }
      AddDirectContAssign(ctx.scope_id, sit->second, std::move(*rhs), esig.loc);
    } else if (sig_ref.hvl_kind == ir::HvlKind::kNone &&
               EvalStaticLogic(*esig.init_expr, sidx).has_value()) {
      const auto cv = EvalStaticLogic(*esig.init_expr, sidx);
      ir::SimSignal& s = design_.signals[sit->second.Index()];
      s.init_val = cv->Resize(s.width, s.is_signed);
      if (!s.four_state) {
        s.init_val = s.init_val.ToTwoState();
      }
    } else if (sig_ref.hvl_kind != ir::HvlKind::kNone ||
               !std::holds_alternative<lang::AssignPatternExpr>(esig.init_expr->node) ||
               !esig.type.struct_fields.empty()) {
      ir::IrLvalue lhs{
          .target = ir::SignalLval{.signal = sit->second, .slice = std::nullopt},
          .width = sig_ref.width,
          .is_signed = sig_ref.is_signed,
          .four_state = sig_ref.four_state,
          .is_real = sig_ref.is_real,
          .hvl_kind = sig_ref.hvl_kind,
          .class_id = sig_ref.class_id,
          .covergroup_id = sig_ref.covergroup_id,
          .enum_id = sig_ref.enum_id,
      };
      Result<ir::IrExprPtr> rhs =
          std::unexpected(Error::Make(ErrorCode::kInternal, "unreachable", esig.loc));
      if (const auto* ne = std::get_if<lang::NewExpr>(&esig.init_expr->node); ne != nullptr) {
        rhs = LowerNewExpr(*ne, lhs, *esig.init_expr, sidx, &var_init_fb, "", esig.loc);
      } else if (IsCollectionLiteral(*esig.init_expr, lhs.hvl_kind)) {
        rhs = LowerCollectionLiteral(*esig.init_expr, lhs, sidx, &var_init_fb, "", esig.loc);
      } else {
        rhs = LowerExpr(*esig.init_expr, sidx, &var_init_fb, &esig.type, "");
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
          .node = ir::AssignIrStmt{.non_blocking = false,
                                   .lhs = std::move(lhs),
                                   .rhs = std::move(*rhs),
                                   .intra_delay = nullptr},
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
      if (auto st = LowerUdpInstance(sidx, child_sidx); !st.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(st).error());
        }
        RecordLowerError(st.error());
      }
      continue;
    }
    const ScopedGenCtx child_gen_guard(active_gen_ctx_, celab.gen_ctx.get());
    const lang::ModuleInstDecl& iast = *celab.inst_ast;
    std::unordered_map<std::string, const lang::Expr*> pmap;
    for (size_t i = 0; i < iast.port_conns.size(); ++i) {
      const lang::NamedConn& nc = iast.port_conns[i];
      if (nc.is_unconnected) {
        continue;
      }
      if (nc.is_wildcard) {
        for (const lang::ElaboratedSignal& p : celab.ports) {
          if (!pmap.contains(p.name)) {
            pmap.emplace(p.name, nullptr);
          }
        }
      } else if (!nc.port_name.empty()) {
        pmap.insert_or_assign(nc.port_name, nc.expr.get());
      } else if (i < celab.ports.size()) {
        pmap.insert_or_assign(celab.ports[i].name, nc.expr.get());
      }
    }

    for (const lang::ElaboratedSignal& port : celab.ports) {
      if (port.port_dir == lang::PortDir::kInout || port.port_dir == lang::PortDir::kRef ||
          scopes_[child_sidx].ref_ports.contains(port.name)) {
        continue;  // Already aliased directly to parent physical nets or variables!
      }
      const auto pit = pmap.find(port.name);
      if (pit == pmap.end()) {
        continue;
      }
      const auto csig_it = scopes_[child_sidx].signals.find(port.name);
      if (csig_it == scopes_[child_sidx].signals.end()) {
        continue;
      }
      const SignalId child_sig = csig_it->second;
      lang::IdentExpr implicit_parent_id{.package_scope = {}, .name = port.name};
      lang::Expr implicit_parent_expr{.node = std::move(implicit_parent_id), .loc = iast.loc};
      const lang::Expr& parent_expr =
          (pit->second != nullptr) ? *pit->second : implicit_parent_expr;

      if (celab.array_elem_index.has_value()) {
        if (auto st = LowerInstanceArrayPortConn(sidx, child_sidx, port, parent_expr, iast.loc);
            !st.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(st).error());
          }
          RecordLowerError(st.error());
        }
        continue;
      }

      if (port.port_dir == lang::PortDir::kInput) {
        // `child.port = parent_expr;`
        auto rhs = LowerExpr(parent_expr, sidx, nullptr, &port.type, "");
        if (!rhs.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(rhs).error());
          }
          RecordLowerError(rhs.error());
          continue;
        }
        AddDirectContAssign(ctx.scope_id, child_sig, std::move(*rhs), iast.loc);
      } else if (port.port_dir == lang::PortDir::kOutput) {
        // `parent_lval = child.port;`
        auto lhs = LowerLvalue(parent_expr, sidx, nullptr);
        if (!lhs.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(lhs).error());
          }
          RecordLowerError(lhs.error());
          continue;
        }
        auto rhs = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::SignalReadExpr{.signal = child_sig}, .loc = iast.loc});
        AddLvalContAssign(ctx.scope_id, std::move(*lhs), std::move(rhs), iast.loc);
      }
    }
  }

  // 3. Lower continuous `assign` declarations.
  for (size_t ai = 0; ai < elab.assigns.size(); ++ai) {
    const lang::ContinuousAssignDecl* ca = elab.assigns[ai];
    const lang::GenerateContext* gctx =
        ai < elab.assign_gen_ctxs.size() ? elab.assign_gen_ctxs[ai].get() : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, gctx);
    if (auto st = LowerContinuousAssign(sidx, *ca); !st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st).error());
      }
      RecordLowerError(st.error());
    }
  }

  // 4. Lower gate, switch & pull primitives (`bufif1`, `and`, `nmos`, `tran`, `pullup`, ...).
  for (size_t gi = 0; gi < elab.gates.size(); ++gi) {
    const lang::GateInstDecl* gate = elab.gates[gi];
    const lang::GenerateContext* gctx =
        gi < elab.gate_gen_ctxs.size() ? elab.gate_gen_ctxs[gi].get() : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, gctx);
    if (auto st = LowerGateInst(sidx, *gate); !st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st).error());
      }
      RecordLowerError(st.error());
    }
  }

  // 4a. Lower IEEE 1800-2023 §10.11 net `alias` statements.
  if (auto st = LowerScopeAliases(sidx); !st.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(st).error());
    }
    RecordLowerError(st.error());
  }

  // 5. Lower procedural processes (`initial`, `final`, `always`, `always_ff`, `always_comb`).
  for (size_t pi = 0; pi < elab.processes.size(); ++pi) {
    const lang::ProcessDecl* p = elab.processes[pi];
    const lang::GenerateContext* gctx =
        pi < elab.process_gen_ctxs.size() ? elab.process_gen_ctxs[pi].get() : nullptr;
    const ScopedGenCtx gen_guard(active_gen_ctx_, gctx);
    ir::SimProcess proc;
    proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
    proc.scope = ctx.scope_id;
    proc.is_reactive = elab.is_program;
    proc.loc = p->loc;
    switch (p->kind) {
      case lang::ProcessKind::kInitial:
        proc.kind = ir::SimProcessKind::kInitial;
        break;
      case lang::ProcessKind::kFinal:
        proc.kind = ir::SimProcessKind::kFinal;
        break;
      case lang::ProcessKind::kAlways:
        proc.kind = ir::SimProcessKind::kAlways;
        break;
      case lang::ProcessKind::kAlwaysComb:
        proc.kind = ir::SimProcessKind::kAlwaysComb;
        break;
      case lang::ProcessKind::kAlwaysFf:
        proc.kind = ir::SimProcessKind::kAlwaysFf;
        break;
      case lang::ProcessKind::kAlwaysLatch:
        proc.kind = ir::SimProcessKind::kAlwaysLatch;
        break;
    }
    const auto prev_proc_clock = current_proc_clock_;
    current_proc_clock_.reset();
    if (p->body != nullptr) {
      if (const auto* evc = std::get_if<lang::EventCtrlStmt>(&p->body->node); evc != nullptr) {
        current_proc_clock_ = ResolveSampledFuncClock(&evc->control, sidx);
      }
    }
    LocalFrameBuilder fb;
    fb.slots = &proc.locals;
    auto body = LowerStmt(*p->body, sidx, &fb, "");
    current_proc_clock_ = prev_proc_clock;
    if (!body.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(body).error());
      }
      RecordLowerError(body.error());
      continue;
    }
    proc.body = std::move(*body);
    design_.processes.push_back(std::move(proc));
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
                .intra_delay = nullptr,
            },
        .loc = loc,
    });
  }
  design_.processes.push_back(std::move(proc));
}

void Lowerer::AddLvalContAssign(ScopeId scope, ir::IrLvalue lhs, ir::IrExprPtr rhs, SourceLoc loc) {
  if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
    const ir::SimSignal& s = design_.signals[sl->signal.Index()];
    if (s.backing_net.IsValid()) {
      uint32_t slice_lsb = 0;
      uint32_t width = s.width;
      if (sl->slice.has_value() && sl->slice->lsb_expr == nullptr) {
        slice_lsb = sl->slice->const_lsb;
        width = sl->slice->width;
      }
      ir::SimProcess proc;
      proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
      proc.scope = scope;
      proc.kind = ir::SimProcessKind::kContinuousAssign;
      proc.loc = loc;
      proc.cont_net_target = AllocNetDriver(sl->signal, slice_lsb, width, loc);
      proc.cont_rhs = std::move(rhs);
      design_.processes.push_back(std::move(proc));
      return;
    }
  }
  ir::SimProcess proc;
  proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
  proc.scope = scope;
  proc.kind = ir::SimProcessKind::kContinuousAssign;
  proc.loc = loc;
  proc.body = std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::AssignIrStmt{.non_blocking = false,
                               .lhs = std::move(lhs),
                               .rhs = std::move(rhs),
                               .intra_delay = nullptr},
      .loc = loc,
  });
  design_.processes.push_back(std::move(proc));
}

Status Lowerer::LowerContinuousAssign(size_t sidx, const lang::ContinuousAssignDecl& ca) {
  const ScopeContext& ctx = scopes_[sidx];
  const size_t proc_start = design_.processes.size();
  const ir::SimScope& sc = design_.scopes[ctx.scope_id.Index()];
  const int32_t scope_unit = sc.has_timescale ? sc.timescale.unit_exp : design_.timescale.unit_exp;
  const double scale =
      std::pow(10.0, static_cast<double>(scope_unit - design_.timescale.precision_exp));
  const ir::DelayTuple ca_delays =
      ExtractDelayTupleAfterLoc(ca.loc, sidx, /*stop_at_lparen_non_strength=*/true);

  // Check if LHS is an `inout` aliased port (whole vector, slice, or bit-select).
  if (auto st = TryLowerInoutAssign(sidx, ca); st.has_value()) {
    if (st->has_value() && (!ca.drive_strength.Empty() || !ca_delays.Empty())) {
      for (size_t pi = proc_start; pi < design_.processes.size(); ++pi) {
        const ir::SimProcess& p = design_.processes[pi];
        if (p.cont_net_target.has_value()) {
          RegisterDriverStrengthDelay(p.cont_net_target->net, p.cont_net_target->driver,
                                      SignalId::Invalid(), p.id, ctx.scope_id, "assign",
                                      ca.drive_strength, ca_delays, scale);
        }
      }
    }
    return std::move(*st);
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*ca.lhs, sidx, nullptr));
  const lang::ResolvedType* struct_hint = InferLhsStructType(*ca.lhs, sidx, nullptr);
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr rhs, LowerExpr(*ca.rhs, sidx, nullptr, struct_hint, ""));
  AddLvalContAssign(ctx.scope_id, std::move(lhs), std::move(rhs), ca.loc);
  if ((!ca.drive_strength.Empty() || !ca_delays.Empty()) && design_.processes.size() > proc_start) {
    const ir::SimProcess& p = design_.processes.back();
    NetId nid = NetId::Invalid();
    DriverId did = DriverId::Invalid();
    SignalId direct_sig = SignalId::Invalid();
    if (p.cont_net_target.has_value()) {
      nid = p.cont_net_target->net;
      did = p.cont_net_target->driver;
    } else if (p.body != nullptr) {
      if (const auto* as = std::get_if<ir::AssignIrStmt>(&p.body->node); as != nullptr) {
        if (const auto* sl = std::get_if<ir::SignalLval>(&as->lhs.target); sl != nullptr) {
          direct_sig = sl->signal;
        }
      }
    }
    RegisterDriverStrengthDelay(nid, did, direct_sig, p.id, ctx.scope_id, "assign",
                                ca.drive_strength, ca_delays, scale);
  }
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
  const ir::SimScope& sc = design_.scopes[ctx.scope_id.Index()];
  const int32_t scope_unit = sc.has_timescale ? sc.timescale.unit_exp : design_.timescale.unit_exp;
  const double scale =
      std::pow(10.0, static_cast<double>(scope_unit - design_.timescale.precision_exp));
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

  if (const auto* sl = std::get_if<ir::SignalLval>(&out_lval.target); sl != nullptr) {
    const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
    if (sig.backing_net.IsValid()) {
      uint32_t lsb = 0;
      uint32_t w = gate_width;
      if (sl->slice.has_value() && sl->slice->lsb_expr == nullptr) {
        lsb = sl->slice->const_lsb;
        w = sl->slice->width;
      }
      spec.net_target = AllocNetDriver(sl->signal, lsb, w, gate.loc);
    } else {
      spec.direct_target = std::move(out_lval);
    }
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

void Lowerer::FinalizeProcessSensitivities() {
  // 1. Collect signals & unpacked arrays directly read by every subprogram.
  std::vector<std::vector<SignalId>> sub_reads(design_.subprograms.size());
  std::vector<std::vector<ArrayId>> sub_array_reads(design_.subprograms.size());
  for (size_t i = 0; i < design_.subprograms.size(); ++i) {
    for (const ir::IrStmtPtr& st : design_.subprograms[i].body) {
      CollectStmtReads(*st, sub_reads[i], nullptr, &sub_array_reads[i], nullptr);
    }
  }

  // 2. Populate `read_signals`, `read_arrays`, `write_signals`, and sensitivity lists for
  // continuous assigns, gates, and always_comb.
  for (ir::SimProcess& proc : design_.processes) {
    std::vector<SignalId> reads;
    std::vector<ArrayId> array_reads;
    std::vector<SignalId> writes;
    std::vector<ArrayId> array_writes;
    if (proc.cont_rhs != nullptr) {
      CollectExprReads(*proc.cont_rhs, reads, &sub_reads, &array_reads, &sub_array_reads);
    }
    if (proc.cont_net_target.has_value() && proc.cont_net_target->net.IsValid() &&
        proc.cont_net_target->net.Index() < design_.nets.size()) {
      const SignalId s = design_.nets[proc.cont_net_target->net.Index()].signal;
      if (s.IsValid()) {
        writes.push_back(s);
      }
    }
    if (proc.gate_spec.has_value()) {
      const auto& gs = *proc.gate_spec;
      if (gs.data_expr != nullptr) {
        CollectExprReads(*gs.data_expr, reads, &sub_reads, &array_reads, &sub_array_reads);
      }
      if (gs.ctrl_expr != nullptr) {
        CollectExprReads(*gs.ctrl_expr, reads, &sub_reads, &array_reads, &sub_array_reads);
      }
      for (const ir::IrExprPtr& ex : gs.extra_inputs) {
        CollectExprReads(*ex, reads, &sub_reads, &array_reads, &sub_array_reads);
      }
      if (const auto& dt = gs.direct_target; dt.has_value()) {
        CollectLvalWrites(*dt, writes);
      }
      if (const auto& nt = gs.net_target; nt.has_value()) {
        if (nt->net.IsValid() && nt->net.Index() < design_.nets.size()) {
          const SignalId s = design_.nets[nt->net.Index()].signal;
          if (s.IsValid()) {
            writes.push_back(s);
          }
        }
      }
    }
    if (proc.body != nullptr) {
      CollectStmtReads(*proc.body, reads, &sub_reads, &array_reads, &sub_array_reads);
      CollectStmtWrites(*proc.body, writes, &array_writes);
    }
    std::ranges::sort(reads);
    reads.erase(std::ranges::unique(reads).begin(), reads.end());
    proc.read_signals = reads;

    std::ranges::sort(array_writes);
    array_writes.erase(std::ranges::unique(array_writes).begin(), array_writes.end());
    std::ranges::sort(array_reads);
    array_reads.erase(std::ranges::unique(array_reads).begin(), array_reads.end());
    if ((proc.kind == ir::SimProcessKind::kAlwaysComb ||
         proc.kind == ir::SimProcessKind::kAlwaysLatch) &&
        !array_writes.empty()) {
      // IEEE 1800-2023 §9.2.2.2.1(b) / §9.2.2.3: exclude unpacked arrays written within the same
      // `always_comb` or `always_latch`.
      std::erase_if(array_reads,
                    [&](ArrayId aid) { return std::ranges::binary_search(array_writes, aid); });
    }
    proc.read_arrays = array_reads;

    std::ranges::sort(writes);
    writes.erase(std::ranges::unique(writes).begin(), writes.end());
    proc.write_signals = writes;

    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kGatePrimitive ||
        proc.kind == ir::SimProcessKind::kAlwaysComb ||
        proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      proc.sensitivity.clear();
      for (SignalId sid : proc.read_signals) {
        // IEEE 1800-2023 §9.2.2.2.1(b) / §9.2.2.3: exclude signals written within the same block.
        if ((proc.kind == ir::SimProcessKind::kAlwaysComb ||
             proc.kind == ir::SimProcessKind::kAlwaysLatch) &&
            std::ranges::binary_search(proc.write_signals, sid)) {
          continue;
        }
        proc.sensitivity.push_back(ir::Sensitivity{.signal = sid, .edge = ir::IrEdge::kLevel});
      }
    }
  }
}

void Lowerer::CollectExprReads(const ir::IrExpr& e, std::vector<SignalId>& out,
                               const std::vector<std::vector<SignalId>>* sub_reads,
                               std::vector<ArrayId>* out_arrays,
                               const std::vector<std::vector<ArrayId>>* sub_array_reads) const {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          out.push_back(node.signal);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          if (out_arrays != nullptr && node.array.IsValid()) {
            out_arrays->push_back(node.array);
          }
          for (const ir::IrExprPtr& idx : node.indices) {
            CollectExprReads(*idx, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          CollectExprReads(*node.rhs, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          CollectExprReads(*node.operand, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          CollectExprReads(*node.lhs, out, sub_reads, out_arrays, sub_array_reads);
          CollectExprReads(*node.rhs, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          CollectExprReads(*node.then_expr, out, sub_reads, out_arrays, sub_array_reads);
          CollectExprReads(*node.else_expr, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                             std::is_same_v<T, ir::ReplicateIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) {
            CollectExprReads(*p, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          CollectExprReads(*node.base, out, sub_reads, out_arrays, sub_array_reads);
          if (node.lsb_expr != nullptr) {
            CollectExprReads(*node.lsb_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          if (node.index_expr != nullptr) {
            CollectExprReads(*node.index_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          CollectExprReads(*node.operand, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          for (const ir::IrExprPtr& a : node.args) {
            CollectExprReads(*a, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          if (node.slice_size_expr != nullptr) {
            CollectExprReads(*node.slice_size_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
          for (const ir::StreamIrItem& it : node.items) {
            if (it.fixed_array.IsValid() && out_arrays != nullptr) {
              out_arrays->push_back(it.fixed_array);
            }
            if (it.expr != nullptr) {
              CollectExprReads(*it.expr, out, sub_reads, out_arrays, sub_array_reads);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          if (node.fixed_array.IsValid() && out_arrays != nullptr) {
            out_arrays->push_back(node.fixed_array);
          }
          if (node.collection_expr != nullptr) {
            CollectExprReads(*node.collection_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
          if (node.with_expr != nullptr) {
            CollectExprReads(*node.with_expr, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::CollectionLitIrExpr>) {
          for (const ir::IrExprPtr& el : node.elems) {
            if (el != nullptr) {
              CollectExprReads(*el, out, sub_reads, out_arrays, sub_array_reads);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          if (node.value != nullptr) {
            CollectExprReads(*node.value, out, sub_reads, out_arrays, sub_array_reads);
          }
          for (const ir::InsideIrRange& r : node.ranges) {
            if (r.low != nullptr) {
              CollectExprReads(*r.low, out, sub_reads, out_arrays, sub_array_reads);
            }
            if (r.high != nullptr) {
              CollectExprReads(*r.high, out, sub_reads, out_arrays, sub_array_reads);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          for (const ir::IrExprPtr& a : node.args) {
            CollectExprReads(*a, out, sub_reads, out_arrays, sub_array_reads);
          }
          if (sub_reads != nullptr && node.subprogram_id < sub_reads->size()) {
            for (SignalId sr : (*sub_reads)[node.subprogram_id]) {
              out.push_back(sr);
            }
          }
          if (out_arrays != nullptr && sub_array_reads != nullptr &&
              node.subprogram_id < sub_array_reads->size()) {
            for (ArrayId ar : (*sub_array_reads)[node.subprogram_id]) {
              out_arrays->push_back(ar);
            }
          }
        }
      },
      e.node);
}

void Lowerer::CollectStmtReads(const ir::IrStmt& s, std::vector<SignalId>& out,
                               const std::vector<std::vector<SignalId>>* sub_reads,
                               std::vector<ArrayId>* out_arrays,
                               const std::vector<std::vector<ArrayId>>* sub_array_reads) const {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : node.stmts)
            CollectStmtReads(*st, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectExprReads(*node.rhs, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          CollectStmtReads(*node.then_branch, out, sub_reads, out_arrays, sub_array_reads);
          if (node.else_branch != nullptr)
            CollectStmtReads(*node.else_branch, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          CollectExprReads(*node.selector, out, sub_reads, out_arrays, sub_array_reads);
          for (const ir::CaseIrItem& ci : node.items) {
            for (const ir::IrExprPtr& p : ci.patterns)
              CollectExprReads(*p, out, sub_reads, out_arrays, sub_array_reads);
            CollectStmtReads(*ci.body, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : node.init)
            CollectStmtReads(*st, out, sub_reads, out_arrays, sub_array_reads);
          if (node.cond != nullptr)
            CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          for (const ir::IrStmtPtr& st : node.step)
            CollectStmtReads(*st, out, sub_reads, out_arrays, sub_array_reads);
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          CollectExprReads(*node.count, out, sub_reads, out_arrays, sub_array_reads);
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          CollectStmtReads(*node.body, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          if (node.value != nullptr)
            CollectExprReads(*node.value, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
          for (const ir::IrExprPtr& a : node.args)
            CollectExprReads(*a, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::AssertIrStmt>) {
          if (node.cond != nullptr)
            CollectExprReads(*node.cond, out, sub_reads, out_arrays, sub_array_reads);
          // IEEE 1800-2023 §9.2.2.2 & §16.4: deferred assertion action blocks execute in
          // Observed/Postponed and must not add combinational feedback to `always_comb`.
          if (node.defer_kind == ir::AssertDeferKind::kImmediate) {
            if (node.pass_stmt != nullptr)
              CollectStmtReads(*node.pass_stmt, out, sub_reads, out_arrays, sub_array_reads);
            if (node.fail_stmt != nullptr)
              CollectStmtReads(*node.fail_stmt, out, sub_reads, out_arrays, sub_array_reads);
          }
        } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
          if (node.pass_stmt != nullptr)
            CollectStmtReads(*node.pass_stmt, out, sub_reads, out_arrays, sub_array_reads);
          if (node.fail_stmt != nullptr)
            CollectStmtReads(*node.fail_stmt, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
          if (node.control_type != nullptr)
            CollectExprReads(*node.control_type, out, sub_reads, out_arrays, sub_array_reads);
          if (node.assertion_type != nullptr)
            CollectExprReads(*node.assertion_type, out, sub_reads, out_arrays, sub_array_reads);
          if (node.directive_type != nullptr)
            CollectExprReads(*node.directive_type, out, sub_reads, out_arrays, sub_array_reads);
          if (node.levels != nullptr)
            CollectExprReads(*node.levels, out, sub_reads, out_arrays, sub_array_reads);
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          for (const ir::IrExprPtr& a : node.args)
            CollectExprReads(*a, out, sub_reads, out_arrays, sub_array_reads);
          if (sub_reads != nullptr && node.subprogram_id < sub_reads->size()) {
            for (SignalId sr : (*sub_reads)[node.subprogram_id]) {
              out.push_back(sr);
            }
          }
          if (out_arrays != nullptr && sub_array_reads != nullptr &&
              node.subprogram_id < sub_array_reads->size()) {
            for (ArrayId ar : (*sub_array_reads)[node.subprogram_id]) {
              out_arrays->push_back(ar);
            }
          }
        }
      },
      s.node);
}

void Lowerer::CollectLvalWrites(const ir::IrLvalue& lv, std::vector<SignalId>& out,
                                std::vector<ArrayId>* out_arrays) const {
  std::visit(
      [&](const auto& t) {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (t.signal.IsValid()) {
            out.push_back(t.signal);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayLval> ||
                             std::is_same_v<T, ir::ArrayRefLval>) {
          if (out_arrays != nullptr && t.array.IsValid()) {
            out_arrays->push_back(t.array);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& p : t.parts) {
            CollectLvalWrites(p, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::StreamLval>) {
          for (const ir::StreamLvalItem& it : t.items) {
            if (it.lval != nullptr) {
              CollectLvalWrites(*it.lval, out, out_arrays);
            }
          }
        }
      },
      lv.target);
}

void Lowerer::CollectStmtWrites(const ir::IrStmt& s, std::vector<SignalId>& out,
                                std::vector<ArrayId>* out_arrays) const {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : node.stmts) {
            CollectStmtWrites(*st, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectLvalWrites(node.lhs, out, out_arrays);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          CollectStmtWrites(*node.then_branch, out, out_arrays);
          if (node.else_branch != nullptr) {
            CollectStmtWrites(*node.else_branch, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& ci : node.items) {
            CollectStmtWrites(*ci.body, out, out_arrays);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : node.init) {
            CollectStmtWrites(*st, out, out_arrays);
          }
          for (const ir::IrStmtPtr& st : node.step) {
            CollectStmtWrites(*st, out, out_arrays);
          }
          CollectStmtWrites(*node.body, out, out_arrays);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::EventWaitIrStmt>) {
          CollectStmtWrites(*node.body, out, out_arrays);
        }
      },
      s.node);
}

}  // namespace svpp::frontend::detail
