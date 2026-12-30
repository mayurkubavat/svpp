// =============================================================================
// lower_clocking_slice_helpers.cpp — Clocking Struct Roots & HVL Slice Detection
// =============================================================================

/// @file lower_clocking_slice_helpers.cpp
/// @brief Resolves clocking-block struct roots (`cb.s.field`, `bus.cb.s.field`,
///        `vif.cb.s.field`) for packed struct chains and classifies sliceable
///        queue / dynamic-array expressions (`q[a:b]`, `da[a:b]`, `obj.q[a:b]`,
///        `arr[i][a:b]`).

#include <algorithm>
#include <span>
#include <string>
#include <string_view>
#include <variant>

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
    out_size = static_cast<uint32_t>(std::clamp<int64_t>(n, 0, 1'048'576));
    out_lo = 0;
    out_desc = false;
    return true;
  }
  if (ud.kind == lang::RangeDim::Kind::kRange && ud.msb != nullptr && ud.lsb != nullptr) {
    const int64_t l = EvalStaticI64(*ud.msb, eval_sidx).value_or(0);
    const int64_t r = EvalStaticI64(*ud.lsb, eval_sidx).value_or(0);
    const uint64_t diff = (l >= r) ? (static_cast<uint64_t>(l) - static_cast<uint64_t>(r))
                                   : (static_cast<uint64_t>(r) - static_cast<uint64_t>(l));
    out_size = static_cast<uint32_t>(std::min<uint64_t>(diff, 1'048'575u) + 1u);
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

}  // namespace svpp::frontend::detail
