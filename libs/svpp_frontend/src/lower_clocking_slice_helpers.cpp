// =============================================================================
// lower_clocking_slice_helpers.cpp — Clocking Struct Roots & HVL Slice Detection
// =============================================================================

/// @file lower_clocking_slice_helpers.cpp
/// @brief Resolves clocking-block struct roots (`cb.s.field`, `bus.cb.s.field`,
///        `vif.cb.s.field`) for packed struct chains and classifies sliceable
///        queue / dynamic-array expressions (`q[a:b]`, `da[a:b]`, `obj.q[a:b]`,
///        `arr[i][a:b]`).

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::optional<Lowerer::ClockingStructRoot> Lowerer::ResolveClockingStructRoot(
    const lang::Expr* cur, std::span<const lang::Expr* const> nodes,
    std::span<const std::string_view> chain, std::optional<size_t> sidx,
    const LocalFrameBuilder* fb) const {
  if (cur == nullptr || chain.size() < 2u || nodes.size() != chain.size()) {
    return std::nullopt;
  }
  auto check_cb_signal = [&](const ir::SimClockingBlock& cb,
                             std::string_view sig_name) -> const lang::ResolvedType* {
    const std::string key(sig_name);
    if (!cb.signals.contains(key)) {
      return nullptr;
    }
    const SignalId csig = cb.signals.at(key);
    if (!csig.IsValid() || csig.Index() >= design_.signals.size()) {
      return nullptr;
    }
    const ir::SimSignal& s = design_.signals[csig.Index()];
    if (s.hvl_kind != ir::HvlKind::kNone) {
      return nullptr;
    }
    const lang::ResolvedType* rt = nullptr;
    if (s.scope.IsValid() && s.scope.Index() < scopes_.size()) {
      rt = scopes_[s.scope.Index()].FindDirectSignalType(s.name);
    }
    if (rt == nullptr && cb.owner_scope.IsValid() && cb.owner_scope.Index() < scopes_.size()) {
      rt = scopes_[cb.owner_scope.Index()].FindDirectSignalType(s.name);
    }
    if (rt != nullptr && !rt->struct_fields.empty() && rt->packed_dims.empty()) {
      return rt;
    }
    return nullptr;
  };

  // 1. Direct clocking block in current scope (`cb.s.field`, `cb.s.sub.field`).
  if (const auto* bid = std::get_if<lang::IdentExpr>(&cur->node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty() &&
      sidx.has_value() && *sidx < scopes_.size()) {
    const ScopeId cur_scope = scopes_[*sidx].scope_id;
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.owner_scope == cur_scope && cb.name == bid->name) {
        if (const auto* rt = check_cb_signal(cb, chain[0]); rt != nullptr) {
          return ClockingStructRoot{.root_expr = nodes[0], .root_rt = rt, .chain_start = 1u};
        }
        break;
      }
    }
  }

  // 2. Interface / hierarchical / virtual-interface clocking block (`bus.cb.s.field`,
  //    `vif.cb.s.field`, `u_sub.if_arr[i].cb.s.field`).
  for (size_t split = 1u; split + 1u < chain.size(); ++split) {
    const lang::Expr* cb_base = (split == 1u) ? cur : nodes[split - 2u];
    const std::string_view cb_name = chain[split - 1u];
    const std::string_view sig_name = chain[split];
    const auto if_res = ResolveHierarchicalIfaceExpr(*cb_base, sidx, fb, true, true);
    const std::optional<size_t> target_sidx =
        (if_res.has_value() && if_res->scope_idx.has_value())
            ? if_res->scope_idx
            : ResolveHierarchicalScopeTarget(*cb_base, sidx, fb);
    if (target_sidx.has_value() && *target_sidx < scopes_.size()) {
      const ScopeId iface_scope = scopes_[*target_sidx].scope_id;
      for (const ir::SimClockingBlock& cb : design_.clockings) {
        if (cb.owner_scope == iface_scope && cb.name == cb_name) {
          if (const auto* rt = check_cb_signal(cb, sig_name); rt != nullptr) {
            return ClockingStructRoot{
                .root_expr = nodes[split], .root_rt = rt, .chain_start = split + 1u};
          }
          break;
        }
      }
    }
    if (const auto vif_cb = LookupVifClocking(*cb_base, cb_name, sig_name, ClockingLookupDir::kAny,
                                              sidx, fb);
        vif_cb.has_value() && vif_cb->ir_cb != nullptr) {
      if (const auto* rt = check_cb_signal(*vif_cb->ir_cb, sig_name); rt != nullptr) {
        return ClockingStructRoot{
            .root_expr = nodes[split], .root_rt = rt, .chain_start = split + 1u};
      }
    }
  }
  return std::nullopt;
}

bool Lowerer::IsSliceableHvlCollection(const lang::Expr& ast_base, const ir::IrExpr& ir_base,
                                       std::optional<size_t> sidx,
                                       const LocalFrameBuilder* fb) const {
  auto is_seq = [](ir::HvlKind hk) noexcept {
    return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray;
  };
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ir_base.node); sr != nullptr) {
    return sr->signal.IsValid() && sr->signal.Index() < design_.signals.size() &&
           is_seq(design_.signals[sr->signal.Index()].hvl_kind);
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ir_base.node); lr != nullptr) {
    return fb != nullptr && fb->slots != nullptr && lr->slot < fb->slots->size() &&
           is_seq((*fb->slots)[lr->slot].hvl_kind);
  }
  if (const auto* hr = std::get_if<ir::HvlIndexReadIrExpr>(&ir_base.node); hr != nullptr) {
    return is_seq(hr->elem_kind);
  }
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&ir_base.node);
      ar != nullptr && ar->array.IsValid() && ar->array.Index() < design_.arrays.size()) {
    const ir::SimArray& arr = design_.arrays[ar->array.Index()];
    return ar->indices.size() == arr.dims.size() && is_seq(arr.hvl_elem_kind);
  }
  if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&ir_base.node);
      fc != nullptr && fc->subprogram_id < design_.subprograms.size()) {
    const ir::SimSubprogram& sub = design_.subprograms[fc->subprogram_id];
    return !sub.returns_void && sub.return_slot < sub.locals.size() &&
           is_seq(sub.locals[sub.return_slot].hvl_kind);
  }
  if (const auto* mc = std::get_if<std::unique_ptr<ir::HvlMethodCallIrExpr>>(&ir_base.node);
      mc != nullptr && *mc != nullptr) {
    if ((*mc)->method == "__slice") {
      return true;
    }
    if (const auto* call = std::get_if<lang::CallExpr>(&ast_base.node); call != nullptr) {
      if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
          mem != nullptr && mem->base != nullptr) {
        const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
        if (cdef == nullptr) {
          cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
        }
        if (cdef != nullptr) {
          if (const auto mit = cdef->vtable.find(mem->member);
              mit != cdef->vtable.end() && mit->second < design_.subprograms.size()) {
            const ir::SimSubprogram& sub = design_.subprograms[mit->second];
            return !sub.returns_void && sub.return_slot < sub.locals.size() &&
                   is_seq(sub.locals[sub.return_slot].hvl_kind);
          }
        }
      }
    }
    return false;
  }
  if (const auto* am = std::get_if<ir::ArrayMethodIrExpr>(&ir_base.node); am != nullptr) {
    return am->kind != ir::ArrayMethodKind::kSum && am->kind != ir::ArrayMethodKind::kProduct &&
           am->kind != ir::ArrayMethodKind::kAnd && am->kind != ir::ArrayMethodKind::kOr &&
           am->kind != ir::ArrayMethodKind::kXor;
  }
  if (const auto* cl = ir::GetBoxedIf<ir::CollectionLitIrExpr>(ir_base.node); cl != nullptr) {
    return is_seq(cl->kind);
  }
  if (const auto* sl = std::get_if<ir::SliceIrExpr>(&ir_base.node); sl != nullptr) {
    return is_seq(sl->hvl_kind);
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&ir_base.node); of != nullptr) {
    auto check_class_field = [&](const ir::SimClassDef* cdef, const std::string& fname) -> bool {
      if (cdef == nullptr) {
        return false;
      }
      if (const auto fit = cdef->field_index.find(fname); fit != cdef->field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
        return is_seq(fm.hvl_kind) || fm.is_array;
      }
      if (const auto sfit = cdef->static_fields.find(fname);
          sfit != cdef->static_fields.end() && sfit->second.Index() < design_.signals.size()) {
        return is_seq(design_.signals[sfit->second.Index()].hvl_kind);
      }
      if (const auto mit = cdef->vtable.find(fname);
          mit != cdef->vtable.end() && mit->second < design_.subprograms.size()) {
        const ir::SimSubprogram& sub = design_.subprograms[mit->second];
        return !sub.returns_void && sub.return_slot < sub.locals.size() &&
               is_seq(sub.locals[sub.return_slot].hvl_kind);
      }
      return false;
    };
    if (const auto* mem = std::get_if<lang::MemberExpr>(&ast_base.node);
        mem != nullptr && mem->base != nullptr) {
      const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
      if (cdef == nullptr) {
        cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
      }
      if (check_class_field(cdef, mem->member)) {
        return true;
      }
      if (const auto if_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
          if_sidx.has_value() && *if_sidx < scopes_.size()) {
        if (const auto sid = scopes_[*if_sidx].FindDirectSignal(mem->member); sid.has_value()) {
          return is_seq(design_.signals[sid->Index()].hvl_kind);
        }
      }
    } else if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
      return check_class_field(&design_.classes[current_class_.Index()], of->field_name);
    }
  }
  return false;
}

bool Lowerer::TryExtractFixedRangeDim(const lang::RangeDim& ud, size_t eval_sidx,
                                      uint32_t& out_size, int64_t& out_lo, bool& out_desc) const {
  if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
    const int64_t n = EvalStaticI64(*ud.msb, eval_sidx).value_or(0);
    out_size = static_cast<uint32_t>(
        std::clamp<int64_t>(n, 0, static_cast<int64_t>(std::numeric_limits<uint32_t>::max())));
    out_lo = 0;
    out_desc = false;
    return true;
  }
  if (ud.kind == lang::RangeDim::Kind::kRange && ud.msb != nullptr && ud.lsb != nullptr) {
    const int64_t l = EvalStaticI64(*ud.msb, eval_sidx).value_or(0);
    const int64_t r = EvalStaticI64(*ud.lsb, eval_sidx).value_or(0);
    const uint64_t diff = (l >= r) ? (static_cast<uint64_t>(l) - static_cast<uint64_t>(r))
                                   : (static_cast<uint64_t>(r) - static_cast<uint64_t>(l));
    constexpr uint64_t kMaxDiff = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) - 1u;
    out_size = static_cast<uint32_t>(std::min<uint64_t>(diff, kMaxDiff) + 1u);
    out_lo = std::min(l, r);
    out_desc = (l > r);
    return true;
  }
  return false;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerStructContainerIndexRead(
    const lang::Expr& expr, const lang::IndexExpr& node, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx) {
  if (node.base == nullptr || node.index == nullptr) {
    return std::nullopt;
  }
  auto chain = TryResolveStructMemberChain(*node.base, sidx, fb);
  if (!chain.has_value() || chain->leaf_field == nullptr ||
      chain->leaf_field->unpacked_dims.empty()) {
    return std::nullopt;
  }
  const auto d0k = chain->leaf_field->unpacked_dims[0].kind;
  ir::HvlKind hk = ir::HvlKind::kNone;
  if (d0k == lang::RangeDim::Kind::kQueue) {
    hk = ir::HvlKind::kQueue;
  } else if (d0k == lang::RangeDim::Kind::kDynamic) {
    hk = ir::HvlKind::kDynArray;
  } else if (d0k == lang::RangeDim::Kind::kAssociative) {
    hk = ir::HvlKind::kAssocArray;
  } else {
    return std::nullopt;
  }
  ir::HvlKind elem_hk = ir::HvlKind::kNone;
  if (chain->leaf_field->unpacked_dims.size() >= 2u) {
    const auto d1k = chain->leaf_field->unpacked_dims[1].kind;
    if (d1k == lang::RangeDim::Kind::kQueue) {
      elem_hk = ir::HvlKind::kQueue;
    } else if (d1k == lang::RangeDim::Kind::kDynamic || d1k == lang::RangeDim::Kind::kSize ||
               d1k == lang::RangeDim::Kind::kRange) {
      elem_hk = ir::HvlKind::kDynArray;
    } else if (d1k == lang::RangeDim::Kind::kAssociative) {
      elem_hk = ir::HvlKind::kAssocArray;
    }
  }
  auto he = LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx);
  if (!he.has_value()) {
    return Result<ir::IrExprPtr>(std::unexpected(std::move(he).error()));
  }
  auto ke = LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx);
  if (!ke.has_value()) {
    return Result<ir::IrExprPtr>(std::unexpected(std::move(ke).error()));
  }
  return Result<ir::IrExprPtr>(std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::HvlIndexReadIrExpr{
          .handle_sig = SignalId::Invalid(),
          .local_slot = std::nullopt,
          .handle_expr = std::move(*he),
          .kind = hk,
          .elem_kind = elem_hk,
          .elem_is_real =
              chain->leaf_field->is_real && chain->leaf_field->unpacked_dims.size() == 1u,
          .key_expr = std::move(*ke),
      },
      .loc = expr.loc,
  }));
}

namespace {

bool IsPredefinedAtomType(lang::BaseTypeKind k) noexcept {
  return k == lang::BaseTypeKind::kByte || k == lang::BaseTypeKind::kShortint ||
         k == lang::BaseTypeKind::kInt || k == lang::BaseTypeKind::kLongint ||
         k == lang::BaseTypeKind::kInteger || k == lang::BaseTypeKind::kTime ||
         k == lang::BaseTypeKind::kReal || k == lang::BaseTypeKind::kString ||
         k == lang::BaseTypeKind::kChandle || k == lang::BaseTypeKind::kEvent ||
         k == lang::BaseTypeKind::kVirtualInterface || k == lang::BaseTypeKind::kVoid;
}

}  // namespace

void AppendExplicitPackedBounds(const lang::ResolvedType* rt,
                                std::vector<std::pair<int64_t, int64_t>>& out) {
  if (rt == nullptr) {
    return;
  }
  if (!rt->packed_dims.empty()) {
    for (const auto& [msb, lsb] : rt->packed_dims) {
      out.emplace_back(msb, lsb);
    }
  } else if (!IsPredefinedAtomType(rt->kind) &&
             !(rt->kind == lang::BaseTypeKind::kNamed && !rt->is_packed &&
               rt->struct_fields.empty()) &&
             (rt->width > 1u || rt->msb != 0 || rt->lsb != 0)) {
    out.emplace_back(rt->msb, rt->lsb);
  }
}

void AppendStructFieldPackedBounds(const lang::ResolvedStructField& sf, size_t pskip,
                                   std::vector<std::pair<int64_t, int64_t>>& out) {
  const uint32_t ew =
      (!sf.unpacked_dims.empty() && sf.packed_elem_width > 0u) ? sf.packed_elem_width : sf.width;
  if (!sf.packed_dims.empty()) {
    for (size_t p = pskip; p < sf.packed_dims.size(); ++p) {
      out.emplace_back(sf.packed_dims[p].first, sf.packed_dims[p].second);
    }
    if (sf.is_packed && !sf.sub_fields.empty() && pskip <= sf.packed_dims.size()) {
      uint64_t prod = 1u;
      for (const auto& [hi, lo] : sf.packed_dims) {
        const uint64_t span = static_cast<uint64_t>((hi >= lo) ? (static_cast<int64_t>(hi) - lo)
                                                               : (static_cast<int64_t>(lo) - hi)) +
                              1u;
        if (span == 0u || prod > static_cast<uint64_t>(ew) / span) {
          prod = 0u;
          break;
        }
        prod *= span;
      }
      if (prod > 0u && ew > prod && (ew % prod) == 0u) {
        out.emplace_back(static_cast<int64_t>(ew / prod) - 1, 0);
      }
    }
  } else if (sf.is_packed && !sf.sub_fields.empty() && !sf.is_real && !sf.is_void &&
             !sf.is_string && pskip == 0u && ew > 1u) {
    out.emplace_back(static_cast<int64_t>(ew) - 1, 0);
  }
}

SignalId PeelSliceSignal(const ir::IrExpr* cur_ir, size_t depth) noexcept {
  for (size_t peeled = 0u; peeled < depth; ++peeled) {
    const auto* sl = cur_ir ? std::get_if<ir::SliceIrExpr>(&cur_ir->node) : nullptr;
    if (sl == nullptr || sl->base == nullptr) {
      return SignalId::Invalid();
    }
    cur_ir = sl->base.get();
  }
  const auto* sr = cur_ir ? std::get_if<ir::SignalReadExpr>(&cur_ir->node) : nullptr;
  return sr ? sr->signal : SignalId::Invalid();
}

bool CollectEnclosingLocalVars(const lang::Stmt* stmt, const lang::ForeachStmt* target,
                               std::vector<const lang::VarDecl*>& out) {
  if (stmt == nullptr) {
    return false;
  }
  auto visit_scoped = [&](const auto& vars, const auto& children) {
    const size_t saved = out.size();
    for (const lang::VarDecl& lv : vars) {
      out.push_back(&lv);
    }
    for (const lang::StmtPtr& s : children) {
      if (CollectEnclosingLocalVars(s.get(), target, out)) {
        return true;
      }
    }
    out.resize(saved);
    return false;
  };
  return std::visit(
      [&](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::ForeachStmt>) {
          return (&n == target) || CollectEnclosingLocalVars(n.body.get(), target, out);
        } else if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          return visit_scoped(n.local_vars, n.stmts);
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          return visit_scoped(n.locals, n.branches);
        } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
          return CollectEnclosingLocalVars(n.then_branch.get(), target, out) ||
                 CollectEnclosingLocalVars(n.else_branch.get(), target, out);
        } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
          return std::ranges::any_of(n.items, [&](const lang::CaseItem& ci) {
            return CollectEnclosingLocalVars(ci.body.get(), target, out);
          });
        } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          const size_t saved = out.size();
          for (const lang::VarDecl& iv : n.init_vars) {
            out.push_back(&iv);
          }
          if (CollectEnclosingLocalVars(n.body.get(), target, out)) {
            return true;
          }
          out.resize(saved);
          return false;
        } else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                             std::is_same_v<T, lang::RepeatStmt> ||
                             std::is_same_v<T, lang::ForeverStmt> ||
                             std::is_same_v<T, lang::DelayStmt> ||
                             std::is_same_v<T, lang::EventCtrlStmt> ||
                             std::is_same_v<T, lang::WaitStmt> ||
                             std::is_same_v<T, lang::CycleDelayStmt>) {
          return CollectEnclosingLocalVars(n.body.get(), target, out);
        } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt> ||
                             std::is_same_v<T, lang::ExpectStmt> ||
                             std::is_same_v<T, lang::WaitOrderStmt>) {
          return CollectEnclosingLocalVars(n.pass_stmt.get(), target, out) ||
                 CollectEnclosingLocalVars(n.fail_stmt.get(), target, out);
        } else {
          return false;
        }
      },
      stmt->node);
}

Result<ir::IrLvalue> Lowerer::LowerStructContainerIndexLval(
    const StructFieldChain& chain, const std::vector<const lang::Expr*>& idxs,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, SourceLoc loc) {
  const lang::ResolvedStructField& lf = *chain.leaf_field;
  auto dim_hk = [&](size_t d) -> ir::HvlKind {
    if (d >= lf.unpacked_dims.size()) {
      return lf.is_string ? ir::HvlKind::kString : ir::HvlKind::kNone;
    }
    const auto k = lf.unpacked_dims[d].kind;
    return (k == lang::RangeDim::Kind::kQueue)         ? ir::HvlKind::kQueue
           : (k == lang::RangeDim::Kind::kDynamic)     ? ir::HvlKind::kDynArray
           : (k == lang::RangeDim::Kind::kAssociative) ? ir::HvlKind::kAssocArray
                                                       : ir::HvlKind::kDynArray;
  };
  StructFieldChain copy{
      .root_expr = chain.root_expr,
      .lsb_offset = chain.lsb_offset,
      .width = chain.width,
      .is_signed = chain.is_signed,
      .four_state = chain.four_state,
      .static_oob = chain.static_oob,
      .index_hops = chain.index_hops,
      .leaf_field = chain.leaf_field,
  };
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur, LowerStructMemberChainRead(std::move(copy), sidx, fb,
                                                                      current_pkg_ctx_, loc));
  const size_t n = std::min(idxs.size(), lf.unpacked_dims.size());
  for (size_t d = 0u; d + 1u < n; ++d) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                          LowerExpr(*idxs[d], sidx, fb, nullptr, current_pkg_ctx_));
    cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                       .kind = dim_hk(d),
                                       .elem_kind = dim_hk(d + 1u),
                                       .elem_is_real = false,
                                       .key_expr = std::move(ke)},
        .loc = loc,
    });
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr last_ke,
                        LowerExpr(*idxs[n - 1u], sidx, fb, nullptr, current_pkg_ctx_));
  const ir::HvlKind elem_hk = dim_hk(n);
  const bool is_leaf = (n == lf.unpacked_dims.size());
  const uint32_t elem_w = (lf.packed_elem_width > 0u) ? lf.packed_elem_width : lf.width;
  return ir::IrLvalue{
      .target = std::make_unique<ir::HvlIndexLval>(ir::HvlIndexLval{
          .handle_expr = std::move(cur),
          .kind = dim_hk(n - 1u),
          .elem_is_real = is_leaf && lf.is_real,
          .key_expr = std::move(last_ke)}),
      .width = (elem_hk != ir::HvlKind::kNone) ? 64u : elem_w,
      .is_signed = (elem_hk != ir::HvlKind::kNone) ? false : lf.is_signed,
      .four_state = (elem_hk != ir::HvlKind::kNone) ? false : lf.four_state,
      .is_real = is_leaf && lf.is_real,
      .hvl_kind = elem_hk,
  };
}

std::optional<ArrayId> Lowerer::LookupPackageArray(const lang::IdentExpr& id,
                                                   std::optional<size_t> sidx,
                                                   const LocalFrameBuilder* fb) const {
  if (pkg_arrays_.empty()) {
    return std::nullopt;
  }
  if (!id.scope_chain.empty() && (id.package_scope.empty() || id.scope_chain.size() > 1u)) {
    return std::nullopt;
  }
  auto probe = [&](const std::string& pname) -> std::optional<ArrayId> {
    if (const auto pit = pkg_arrays_.find(pname); pit != pkg_arrays_.end()) {
      if (const auto ait = pit->second.find(id.name); ait != pit->second.end()) {
        return ait->second;
      }
    }
    return std::nullopt;
  };
  auto visit_pkg = [&](const std::string& start_pkg, bool allow_unexp) -> std::optional<ArrayId> {
    std::optional<ArrayId> hit;
    std::unordered_set<std::string> visited;
    (void)VisitPackageGraph(elab_, start_pkg, id.name, visited, 0u, allow_unexp,
                            [&](const std::string& p) {
                              hit = probe(p);
                              return hit.has_value();
                            });
    return hit;
  };
  if (!id.package_scope.empty()) {
    return visit_pkg(id.package_scope, false);
  }
  std::optional<ArrayId> found;
  if (ForEachLocalImportPkg(
          id.name,
          [&](const std::string& p) {
            found = visit_pkg(p, false);
            return found.has_value();
          },
          fb)) {
    return found;
  }
  if (!current_pkg_ctx_.empty()) {
    if (auto r = visit_pkg(current_pkg_ctx_, true); r.has_value()) {
      return r;
    }
  }
  if (current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size() &&
      !class_pkg_by_id_[current_class_.Index()].empty()) {
    if (auto r = visit_pkg(class_pkg_by_id_[current_class_.Index()], true); r.has_value()) {
      return r;
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
      scopes_[*sidx].elab->decl != nullptr) {
    for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
      if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
          imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id.name)) {
        if (auto r = visit_pkg(imp->package_name, false); r.has_value()) {
          return r;
        }
      }
    }
  }
  for (const lang::ImportDecl& imp : elab_.unit_imports) {
    if (imp.symbol_name == "*" || imp.symbol_name == id.name) {
      if (auto r = visit_pkg(imp.package_name, false); r.has_value()) {
        return r;
      }
    }
  }
  return std::nullopt;
}

std::optional<ArrayId> Lowerer::LookupFrameArray(size_t sidx, const std::string& name,
                                                 const LocalFrameBuilder* fb) const {
  if (fb) {
    if (fb->slot_by_name.contains(name) || fb->static_signals.contains(name)) {
      return std::nullopt;
    }
    if (const auto it = fb->static_arrays.find(name); it != fb->static_arrays.end()) {
      MarkNonLocalRef();
      return it->second;
    }
  }
  return LookupScopeArray(sidx, name);
}

Result<ir::ArrayDimInfo> Lowerer::FixedArrayBounds(const lang::RangeDim& dim, size_t sidx,
                                                   SourceLoc loc) const {
  if (!dim.msb ||
      (dim.kind != lang::RangeDim::Kind::kSize && dim.kind != lang::RangeDim::Kind::kRange)) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "invalid unpacked dimension", loc));
  }
  SVPP_ASSIGN_OR_RETURN(int64_t left, EvalStaticI64(*dim.msb, sidx));
  int64_t right = 0;
  if (dim.lsb) {
    SVPP_ASSIGN_OR_RETURN(right, EvalStaticI64(*dim.lsb, sidx));
  } else {
    if (left <= 0) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "invalid unpacked array size", loc));
    }
    right = left - 1;
    left = 0;
  }
  if (!std::in_range<int32_t>(left) || !std::in_range<int32_t>(right) ||
      !std::in_range<uint32_t>(std::abs(left - right) + 1)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unpacked array bounds overflow", loc));
  }
  return ir::ArrayDimInfo{.left = static_cast<int32_t>(left),
                          .right = static_cast<int32_t>(right),
                          .count = static_cast<uint32_t>(std::abs(left - right) + 1)};
}

// Package and class-static symbols resolve through SignalId. Allocate fixed slots in
// the same array arena used for automatic variables while preserving declared bounds.
void Lowerer::BindStaticProcessArray(ir::SimSignal& signal, const lang::RangeDim& dim,
                                     size_t sidx) {
  if (signal.hvl_elem_kind != ir::HvlKind::kProcess ||
      (signal.hvl_kind != ir::HvlKind::kProcess && signal.hvl_kind != ir::HvlKind::kNone)) {
    return;
  }
  auto bounds = FixedArrayBounds(dim, sidx, signal.loc);
  if (!bounds) {
    RecordLowerError(bounds.error());
    return;
  }
  signal.fixed_array_size = bounds->count;
  signal.fixed_array_lo = std::min(bounds->left, bounds->right);
  signal.fixed_array_descending = bounds->left > bounds->right;
  signal.hvl_kind = ir::HvlKind::kDynArray;
  signal.width = signal.hvl_elem_width = 64u;
  signal.is_signed = signal.hvl_elem_signed = false;
  signal.four_state = false;
  signal.init_val = Logic4::Zero(64, false);
}

void Lowerer::PopulateIndexedNewContainerMeta(const ir::IrLvalue& lhs, const lang::Expr& lhs_ast,
                                              std::optional<size_t> sidx,
                                              const LocalFrameBuilder* fb,
                                              ir::HvlNewIrExpr& hn) const {
  const auto* hil = ir::GetBoxedIf<ir::HvlIndexLval>(lhs.target);
  if (hil == nullptr) {
    return;
  }
  size_t idx_depth = 0u;
  const lang::Expr* base_e = &lhs_ast;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&base_e->node)) {
    if (!ix->base) {
      break;
    }
    ++idx_depth;
    base_e = ix->base.get();
  }
  uint32_t leaf_w = hn.elem_width;
  bool leaf_sg = hn.elem_signed, leaf_4s = false, leaf_str = hn.elem_is_string, leaf_gc = false;
  const lang::ResolvedType* leaf_rt = nullptr;
  std::string leaf_name;
  size_t total_udims = 0u;
  auto apply_sig = [&](SignalId sid) {
    if (!sid.IsValid() || sid.Index() >= design_.signals.size()) return;
    const ir::SimSignal& s = design_.signals[sid.Index()];
    leaf_w = s.hvl_elem_width, leaf_sg = s.hvl_elem_signed, leaf_4s = s.hvl_elem_four_state;
    leaf_str = s.hvl_elem_is_string, leaf_name = s.name;
    hn.elem_max_bound = s.elem_queue_capacity;
    hn.elem_handle_offsets = s.embedded_handle_offsets;
    hn.elem_handle_kinds = s.embedded_handle_kinds;
    if (const auto dit = sig_unpacked_dim_count_.find(sid.raw);
        dit != sig_unpacked_dim_count_.end() && dit->second > 0u)
      total_udims = dit->second;
    if (total_udims == 0u && fb != nullptr)
      if (const auto dit = fb->static_sig_unpacked_dims.find(sid.raw);
          dit != fb->static_sig_unpacked_dims.end())
        total_udims = dit->second;
    const lang::ResolvedType* rt = FindSignalType(sid);
    if (rt == nullptr && fb != nullptr)
      if (const auto sit = fb->static_types.find(s.name); sit != fb->static_types.end())
        rt = &sit->second;
    leaf_rt = rt;
    if (rt != nullptr && total_udims == 0u) total_udims = rt->unpacked_dims.size();
    if (s.class_id.IsValid() || s.covergroup_id.has_value()) {
      leaf_gc = true;
    } else if (rt != nullptr) {
      const ir::HvlKind lhk = ClassifyHvlKind(*rt, {}, sidx);
      leaf_gc = IsGcTracedHvlKind(lhk) && lhk != ir::HvlKind::kString;
    }
    if (total_udims == 0u && s.scope.IsValid() && s.scope.Index() < scopes_.size() &&
        scopes_[s.scope.Index()].elab != nullptr) {
      for (const lang::ElaboratedSignal& es : scopes_[s.scope.Index()].elab->Signals()) {
        if (es.name == s.name) {
          total_udims = es.unpacked_dims.size() + es.type.unpacked_dims.size();
          break;
        }
      }
    }
  };
  auto apply_local = [&](uint32_t slot) {
    if (fb == nullptr || slot >= fb->slots->size()) return;
    const ir::LocalSlotMeta& lm = (*fb->slots)[slot];
    leaf_w = lm.hvl_elem_width, leaf_sg = lm.hvl_elem_signed, leaf_4s = lm.hvl_elem_four_state;
    leaf_str = lm.hvl_elem_is_string, leaf_name = lm.name;
    hn.elem_max_bound = lm.elem_queue_capacity;
    hn.elem_handle_offsets = lm.embedded_handle_offsets;
    hn.elem_handle_kinds = lm.embedded_handle_kinds;
    if (const auto dit = fb->slot_unpacked_dims.find(slot); dit != fb->slot_unpacked_dims.end())
      total_udims = dit->second;
    const auto tit = fb->type_by_name.find(lm.name);
    if (tit != fb->type_by_name.end()) leaf_rt = &tit->second;
    if (lm.class_id.IsValid() || lm.covergroup_id.has_value()) {
      leaf_gc = true;
    } else if (leaf_rt != nullptr) {
      const ir::HvlKind lhk = ClassifyHvlKind(*leaf_rt, {}, sidx);
      leaf_gc = IsGcTracedHvlKind(lhk) && lhk != ir::HvlKind::kString;
    }
  };
  auto apply_class_field = [&](const ir::ClassFieldMeta& fm) {
    leaf_w = fm.elem_width, leaf_sg = fm.elem_signed, leaf_4s = fm.four_state;
    leaf_str = fm.hvl_elem_is_string, leaf_name = fm.name;
    hn.elem_max_bound = fm.elem_queue_capacity;
    hn.elem_handle_offsets = fm.embedded_handle_offsets;
    hn.elem_handle_kinds = fm.embedded_handle_kinds;
    total_udims = fm.unpacked_dims.size();
    leaf_gc = fm.class_id.IsValid() || fm.hvl_elem_is_handle;
    if (fm.owner_class.IsValid() && fm.owner_class.Index() < class_field_types_.size())
      if (const auto cfit = class_field_types_[fm.owner_class.Index()].find(fm.name);
          cfit != class_field_types_[fm.owner_class.Index()].end()) {
        leaf_rt = &cfit->second;
        leaf_4s = leaf_4s || leaf_rt->four_state;
      }
  };
  if (hil->handle_sig.IsValid()) {
    apply_sig(hil->handle_sig);
  } else if (hil->local_slot.has_value()) {
    apply_local(*hil->local_slot);
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&base_e->node);
             mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
        apply_class_field(cdef->fields[fit->second]);
      } else if (const auto sfit = cdef->static_fields.find(mem->member);
                 sfit != cdef->static_fields.end()) {
        apply_sig(sfit->second);
      }
    }
  } else if (const auto* id = std::get_if<lang::IdentExpr>(&base_e->node); id != nullptr) {
    const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
    bool resolved = false;
    if (unqual && fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        apply_local(lit->second);
        resolved = true;
      } else if (const auto stit = fb->static_signals.find(id->name);
                 stit != fb->static_signals.end()) {
        apply_sig(stit->second);
        resolved = true;
      }
    }
    if (!resolved && unqual && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        apply_class_field(cdef.fields[fit->second]);
        resolved = true;
      } else if (const auto sfit = cdef.static_fields.find(id->name);
                 sfit != cdef.static_fields.end()) {
        apply_sig(sfit->second);
        resolved = true;
      }
    }
    if (!resolved && unqual && sidx.has_value()) {
      if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
        apply_sig(*sid);
        resolved = true;
      }
    }
    if (!resolved && !HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base_e->loc);
          psid.has_value()) {
        apply_sig(*psid);
      }
    }
  }
  const bool has_deeper = (total_udims > idx_depth + 1u);
  hn.elem_width = has_deeper ? 64u : leaf_w;
  hn.elem_signed = !has_deeper && leaf_sg;
  hn.elem_is_string = !has_deeper && leaf_str;
  hn.elem_is_handle = has_deeper || leaf_gc;
  if (has_deeper) {
    hn.elem_handle_offsets.clear();
    hn.elem_handle_kinds.clear();
  } else if (!hn.elem_is_handle && !hn.elem_is_string) {
    if (leaf_rt != nullptr && !leaf_rt->struct_fields.empty()) {
      hn.elem_default_val = ComputeStructDefaultInit(nullptr, *leaf_rt, sidx, leaf_name);
    } else if (leaf_4s) {
      hn.elem_default_val = Logic4::AllX(hn.elem_width, hn.elem_signed);
    }
  }
}

}  // namespace svpp::frontend::detail
