// =============================================================================
// kernel_expr_type_infer.cpp — Dynamic Expression & Virtual Interface Type Info
// =============================================================================

/// @file kernel_expr_type_infer.cpp
/// @brief Dynamic-leaf detection (`ExprHasDynamicTypedLeaf`), unsized-fill
///        width reconciliation (`AdjustDynamicUnsizedFillPair`), and chained
///        member/method type inference (`InferObjFieldTypeInfo`,
///        `InferHvlMethodCallTypeInfo`) per IEEE 1800-2023 §5.7.1, §11.6, §25.9.

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

bool Kernel::Impl::ExprHasDynamicTypedLeaf(const ir::IrExpr& expr, uint32_t depth) noexcept {
  if (depth >= 32u) {
    return false;
  }
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return node.is_unsized_fill;
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr> ||
                             std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          if (node.kind == ir::HvlKind::kString) {
            return false;
          }
          return node.handle_expr != nullptr ||
                 (!node.handle_sig.IsValid() && !node.local_slot.has_value());
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPlus || node.op == ir::IrUnaryOp::kMinus ||
              node.op == ir::IrUnaryOp::kBitNot || node.op == ir::IrUnaryOp::kPostInc ||
              node.op == ir::IrUnaryOp::kPreInc || node.op == ir::IrUnaryOp::kPostDec ||
              node.op == ir::IrUnaryOp::kPreDec) {
            return node.operand != nullptr && ExprHasDynamicTypedLeaf(*node.operand, depth + 1u);
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          switch (node.op) {
            case ir::IrBinaryOp::kLogAnd:
            case ir::IrBinaryOp::kLogOr:
            case ir::IrBinaryOp::kImplies:
            case ir::IrBinaryOp::kIff:
            case ir::IrBinaryOp::kEq:
            case ir::IrBinaryOp::kNeq:
            case ir::IrBinaryOp::kCaseEq:
            case ir::IrBinaryOp::kCaseNeq:
            case ir::IrBinaryOp::kWildEq:
            case ir::IrBinaryOp::kWildNeq:
            case ir::IrBinaryOp::kLt:
            case ir::IrBinaryOp::kLe:
            case ir::IrBinaryOp::kGt:
            case ir::IrBinaryOp::kGe:
              return false;
            case ir::IrBinaryOp::kShl:
            case ir::IrBinaryOp::kShr:
            case ir::IrBinaryOp::kAShl:
            case ir::IrBinaryOp::kAShr:
            case ir::IrBinaryOp::kPow:
              return node.lhs != nullptr && ExprHasDynamicTypedLeaf(*node.lhs, depth + 1u);
            default:
              return (node.lhs != nullptr && ExprHasDynamicTypedLeaf(*node.lhs, depth + 1u)) ||
                     (node.rhs != nullptr && ExprHasDynamicTypedLeaf(*node.rhs, depth + 1u));
          }
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          return (node.then_expr != nullptr &&
                  ExprHasDynamicTypedLeaf(*node.then_expr, depth + 1u)) ||
                 (node.else_expr != nullptr &&
                  ExprHasDynamicTypedLeaf(*node.else_expr, depth + 1u));
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          if (node.target_signed.has_value() || node.to_real || node.to_string ||
              node.to_string_id) {
            return false;
          }
          return node.operand != nullptr && ExprHasDynamicTypedLeaf(*node.operand, depth + 1u);
        } else {
          return false;
        }
      },
      expr.node);
}

void Kernel::Impl::AdjustDynamicUnsizedFillPair(const ir::IrExpr& lhs_expr,
                                                const ir::IrExpr& rhs_expr, bool dyn_l, bool dyn_r,
                                                uint32_t base_ctx_w, EvalVal& l, EvalVal& r,
                                                uint32_t& eff_w) noexcept {
  const auto* fl = std::get_if<ir::ConstExpr>(&lhs_expr.node);
  const auto* fr = std::get_if<ir::ConstExpr>(&rhs_expr.node);
  const bool l_fill = (fl != nullptr && fl->is_unsized_fill);
  const bool r_fill = (fr != nullptr && fr->is_unsized_fill);
  if (l_fill == r_fill) {
    return;
  }
  const EvalVal& other = l_fill ? r : l;
  const bool other_dyn = l_fill ? dyn_r : dyn_l;
  if (other_dyn) {
    eff_w = std::max(base_ctx_w, other.logic.Width());
  }
  if (l_fill && l.logic.Width() != eff_w) {
    l.logic = FillBits(eff_w, fl->fill_bit);
  } else if (r_fill && r.logic.Width() != eff_w) {
    r.logic = FillBits(eff_w, fr->fill_bit);
  }
}

std::optional<Kernel::Impl::ExprTypeInfo> Kernel::Impl::InferHvlMethodCallTypeInfo(
    const ir::SimDesign& design, const ir::HvlMethodCallIrExpr& mc,
    const std::vector<Logic4>& locals) const {
  (void)locals;
  if (mc.static_subprogram_id.has_value() && *mc.static_subprogram_id < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[*mc.static_subprogram_id];
    if (!sub.returns_void) {
      return ExprTypeInfo{.width = sub.return_width, .is_signed = sub.return_signed};
    }
  }
  if (mc.receiver != nullptr) {
    const ClassId cid = InferReceiverClassId(design, *mc.receiver);
    if (cid.IsValid() && cid.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[cid.Index()];
      if (const auto mit = cdef.vtable.find(mc.method);
          mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
        const ir::SimSubprogram& sub = design.subprograms[mit->second];
        if (!sub.returns_void) {
          return ExprTypeInfo{.width = sub.return_width, .is_signed = sub.return_signed};
        }
      }
    }
  }
  return std::nullopt;
}

std::optional<Kernel::Impl::ExprTypeInfo> Kernel::Impl::InferObjFieldTypeInfo(
    const ir::SimDesign& design, const ir::ObjFieldReadIrExpr& of,
    const std::vector<Logic4>& locals, bool want_elem, uint32_t depth) const {
  if (of.obj_expr == nullptr || depth >= 8u) {
    return std::nullopt;
  }
  const StateBuffer* read_state =
      (mut_state_for_calls_ != nullptr)
          ? mut_state_for_calls_
          : (owner_kernel_ != nullptr ? &owner_kernel_->state_ : nullptr);
  auto scope_sig_info = [&](ScopeId sc) -> std::optional<ExprTypeInfo> {
    if (!sc.IsValid() || sc.Index() >= design.scopes.size()) {
      return std::nullopt;
    }
    if (!of.clocking_name.empty() && of.clocking_name != "$vif_arr") {
      if (const auto cb_opt = LookupScopeClocking(sc, of.clocking_name); cb_opt.has_value()) {
        const ir::SimClockingBlock& cb = design.clockings[*cb_opt];
        if (const auto sit = cb.signals.find(of.field_name);
            sit != cb.signals.end() && sit->second.IsValid() &&
            sit->second.Index() < design.signals.size()) {
          const ir::SimSignal& s = design.signals[sit->second.Index()];
          return want_elem ? ExprTypeInfo{.width = s.hvl_elem_width, .is_signed = s.hvl_elem_signed}
                           : ExprTypeInfo{.width = s.width, .is_signed = s.is_signed};
        }
        if (const ArrayId aid = ResolveClockingArray(cb, of.field_name);
            aid.IsValid() && aid.Index() < design.arrays.size()) {
          const ir::SimArray& a = design.arrays[aid.Index()];
          return want_elem ? ExprTypeInfo{.width = a.elem_width, .is_signed = a.elem_signed}
                           : ExprTypeInfo{.width = 64u, .is_signed = false};
        }
      }
    }
    if (const SignalId sid = LookupScopeSignal(sc, of.field_name);
        sid.IsValid() && sid.Index() < design.signals.size()) {
      const ir::SimSignal& s = design.signals[sid.Index()];
      return want_elem ? ExprTypeInfo{.width = s.hvl_elem_width, .is_signed = s.hvl_elem_signed}
                       : ExprTypeInfo{.width = s.width, .is_signed = s.is_signed};
    }
    if (want_elem) {
      if (const ArrayId aid = LookupScopeArray(sc, of.field_name);
          aid.IsValid() && aid.Index() < design.arrays.size()) {
        const ir::SimArray& a = design.arrays[aid.Index()];
        return ExprTypeInfo{.width = a.elem_width, .is_signed = a.elem_signed};
      }
    }
    return std::nullopt;
  };
  auto eval_pure_i64 = [&](const ir::IrExpr* ke) -> std::optional<int64_t> {
    if (ke == nullptr) return std::nullopt;
    if (const auto* ce = std::get_if<ir::ConstExpr>(&ke->node);
        ce != nullptr && !ce->is_real && !ce->is_unsized_fill && ce->value.IsKnown()) {
      return static_cast<int64_t>(ce->value.Resize(64, ce->value.IsSigned()).ToU64().value_or(0));
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ke->node);
        lr != nullptr && lr->slot < locals.size()) {
      const Logic4& lv = ReadLocalSlot(lr->slot, locals);
      if (lv.IsKnown()) {
        return static_cast<int64_t>(lv.Resize(64, lv.IsSigned()).ToU64().value_or(0));
      }
    }
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ke->node);
        sr != nullptr && read_state != nullptr) {
      const SignalId rs = ResolveActiveSignal(sr->signal);
      if (const auto v = ReadEffectiveSignal(*read_state, rs); v.has_value() && v->IsKnown()) {
        return static_cast<int64_t>(v->Resize(64, v->IsSigned()).ToU64().value_or(0));
      }
    }
    return std::nullopt;
  };
  auto read_container_handle = [&](auto&& obj_fn, const ir::HvlIndexReadIrExpr& hi,
                                   uint32_t d) -> uint32_t {
    if (hi.handle_sig.IsValid() && read_state != nullptr) {
      const SignalId rs = ResolveActiveSignal(hi.handle_sig);
      if (const auto v = ReadEffectiveSignal(*read_state, rs); v.has_value()) {
        return static_cast<uint32_t>(v->ToU64().value_or(0));
      }
    } else if (hi.local_slot.has_value() && *hi.local_slot < locals.size()) {
      return static_cast<uint32_t>(ReadLocalSlot(*hi.local_slot, locals).ToU64().value_or(0));
    } else if (hi.handle_expr != nullptr) {
      if (const auto* hof = std::get_if<ir::ObjFieldReadIrExpr>(&hi.handle_expr->node);
          hof != nullptr && hof->obj_expr != nullptr) {
        const ObjectId poid = obj_fn(obj_fn, *hof->obj_expr, d + 1u);
        if (const auto* obj = hvl_heap.GetObject(poid);
            obj != nullptr && obj->class_id.Index() < design.classes.size()) {
          const ir::SimClassDef& pc = design.classes[obj->class_id.Index()];
          if (const auto fit = pc.field_index.find(hof->field_name);
              fit != pc.field_index.end() && fit->second < obj->fields.size()) {
            return static_cast<uint32_t>(obj->fields[fit->second].bits.ToU64().value_or(0));
          }
          if (const auto sfit = pc.static_fields.find(hof->field_name);
              sfit != pc.static_fields.end() && read_state != nullptr) {
            if (const auto v = ReadEffectiveSignal(*read_state, sfit->second); v.has_value()) {
              return static_cast<uint32_t>(v->ToU64().value_or(0));
            }
          }
        }
      }
    }
    return 0u;
  };
  auto read_indexed_u32 = [&](const ir::HvlIndexReadIrExpr& hi, uint32_t h,
                              bool fallback_first_nonzero) -> uint32_t {
    if (h == 0u) return 0u;
    const auto idx_opt = eval_pure_i64(hi.key_expr.get());
    if (hi.kind == ir::HvlKind::kDynArray || hi.kind == ir::HvlKind::kFixedArrayRef) {
      if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        if (idx_opt.has_value()) {
          if (const auto pos = da->ResolveIndex(*idx_opt); pos.has_value()) {
            return static_cast<uint32_t>(da->Get(*pos).bits.ToU64().value_or(0));
          }
        }
        if (fallback_first_nonzero) {
          for (size_t i = 0u; i < da->Size(); ++i) {
            if (const auto v = static_cast<uint32_t>(da->Get(i).bits.ToU64().value_or(0)); v != 0u)
              return v;
          }
        }
      }
    } else if (hi.kind == ir::HvlKind::kQueue) {
      if (const auto* q = hvl_heap.GetQueue(h); q != nullptr) {
        if (idx_opt.has_value() && *idx_opt >= 0 && static_cast<size_t>(*idx_opt) < q->Size()) {
          return static_cast<uint32_t>(
              q->Get(static_cast<size_t>(*idx_opt)).bits.ToU64().value_or(0));
        }
        if (fallback_first_nonzero) {
          for (size_t i = 0u; i < q->Size(); ++i) {
            if (const auto v = static_cast<uint32_t>(q->Get(i).bits.ToU64().value_or(0)); v != 0u)
              return v;
          }
        }
      }
    } else if (hi.kind == ir::HvlKind::kAssocArray) {
      if (const auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
        if (aa->key_is_string) {
          if (hi.key_expr != nullptr) {
            if (const auto* sc = std::get_if<ir::StringConstExpr>(&hi.key_expr->node);
                sc != nullptr) {
              if (const auto it = aa->str_map.find(sc->value); it != aa->str_map.end()) {
                return static_cast<uint32_t>(it->second.bits.ToU64().value_or(0));
              }
            }
          }
          if (fallback_first_nonzero) {
            for (const auto& [k, v] : aa->str_map) {
              (void)k;
              if (const auto vh = static_cast<uint32_t>(v.bits.ToU64().value_or(0)); vh != 0u)
                return vh;
            }
          }
        } else {
          if (idx_opt.has_value()) {
            const int64_t nk = aa->NormalizeIntKey(Logic4::FromI64(64u, *idx_opt, true));
            if (const auto it = aa->int_map.find(nk); it != aa->int_map.end()) {
              return static_cast<uint32_t>(it->second.bits.ToU64().value_or(0));
            }
          }
          if (fallback_first_nonzero) {
            for (const auto& [k, v] : aa->int_map) {
              (void)k;
              if (const auto vh = static_cast<uint32_t>(v.bits.ToU64().value_or(0)); vh != 0u)
                return vh;
            }
          }
        }
      }
    }
    return 0u;
  };
  auto resolve_object_id = [&](auto&& self, const ir::IrExpr& e, uint32_t d) -> ObjectId {
    if (d >= 8u) return ObjectId::Invalid();
    if (std::holds_alternative<ir::ThisIrExpr>(e.node)) return current_this_;
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&e.node);
        lr != nullptr && lr->slot < locals.size() && current_local_metas_ != nullptr &&
        lr->slot < current_local_metas_->size() &&
        (*current_local_metas_)[lr->slot].hvl_kind == ir::HvlKind::kClassObject) {
      return ObjectId(static_cast<uint32_t>(ReadLocalSlot(lr->slot, locals).ToU64().value_or(0)));
    }
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&e.node);
        sr != nullptr && read_state != nullptr) {
      const SignalId rs = ResolveActiveSignal(sr->signal);
      if (rs.IsValid() && rs.Index() < design.signals.size() &&
          design.signals[rs.Index()].hvl_kind == ir::HvlKind::kClassObject) {
        if (const auto v = ReadEffectiveSignal(*read_state, rs); v.has_value()) {
          return ObjectId(static_cast<uint32_t>(v->ToU64().value_or(0)));
        }
      }
    }
    if (const auto* inner_of = std::get_if<ir::ObjFieldReadIrExpr>(&e.node);
        inner_of != nullptr && inner_of->obj_expr != nullptr) {
      const ObjectId poid = self(self, *inner_of->obj_expr, d + 1u);
      if (const auto* obj = hvl_heap.GetObject(poid);
          obj != nullptr && obj->class_id.Index() < design.classes.size()) {
        const ir::SimClassDef& pc = design.classes[obj->class_id.Index()];
        if (const auto fit = pc.field_index.find(inner_of->field_name);
            fit != pc.field_index.end() && fit->second < pc.fields.size() &&
            fit->second < obj->fields.size() &&
            pc.fields[fit->second].hvl_kind == ir::HvlKind::kClassObject) {
          return ObjectId(static_cast<uint32_t>(obj->fields[fit->second].bits.ToU64().value_or(0)));
        }
        if (const auto sfit = pc.static_fields.find(inner_of->field_name);
            sfit != pc.static_fields.end() && sfit->second.IsValid() &&
            sfit->second.Index() < design.signals.size() &&
            design.signals[sfit->second.Index()].hvl_kind == ir::HvlKind::kClassObject &&
            read_state != nullptr) {
          if (const auto v = ReadEffectiveSignal(*read_state, sfit->second); v.has_value()) {
            return ObjectId(static_cast<uint32_t>(v->ToU64().value_or(0)));
          }
        }
      }
    }
    if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&e.node);
        hi != nullptr &&
        (hi->elem_kind == ir::HvlKind::kNone || hi->elem_kind == ir::HvlKind::kClassObject)) {
      const uint32_t h = read_container_handle(self, *hi, d);
      if (const uint32_t oh = read_indexed_u32(*hi, h, false); oh != 0u) {
        return ObjectId(oh);
      }
    }
    return ObjectId::Invalid();
  };
  auto resolve_scope_id = [&](auto&& self, const ir::IrExpr& e, uint32_t d) -> ScopeId {
    if (d >= 8u) return ScopeId::Invalid();
    auto scope_from_raw = [&](uint32_t raw_h) noexcept -> ScopeId {
      return (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) ? ScopeId(raw_h - 1u)
                                                                 : ScopeId::Invalid();
    };
    if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&e.node); sh != nullptr) {
      return sh->interface_scope;
    }
    if (const auto* sa = std::get_if<ir::ScopeArrayIndexIrExpr>(&e.node); sa != nullptr) {
      for (ScopeId es : sa->elem_scopes) {
        if (es.IsValid() && es.Index() < design.scopes.size()) return es;
      }
      return ScopeId::Invalid();
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&e.node);
        lr != nullptr && lr->slot < locals.size() && current_local_metas_ != nullptr &&
        lr->slot < current_local_metas_->size() &&
        (*current_local_metas_)[lr->slot].hvl_kind == ir::HvlKind::kVirtualInterface) {
      return scope_from_raw(
          static_cast<uint32_t>(ReadLocalSlot(lr->slot, locals).ToU64().value_or(0)));
    }
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&e.node);
        sr != nullptr && read_state != nullptr) {
      const SignalId rs = ResolveActiveSignal(sr->signal);
      if (rs.IsValid() && rs.Index() < design.signals.size() &&
          design.signals[rs.Index()].hvl_kind == ir::HvlKind::kVirtualInterface) {
        if (const auto v = ReadEffectiveSignal(*read_state, rs); v.has_value()) {
          return scope_from_raw(static_cast<uint32_t>(v->ToU64().value_or(0)));
        }
      }
    }
    if (const auto* inner_of = std::get_if<ir::ObjFieldReadIrExpr>(&e.node);
        inner_of != nullptr && inner_of->obj_expr != nullptr) {
      if (const ScopeId psc = self(self, *inner_of->obj_expr, d + 1u); psc.IsValid()) {
        if (const ScopeId csc = LookupScopeChild(psc, inner_of->field_name); csc.IsValid()) {
          return csc;
        }
        if (const SignalId sid = LookupScopeSignal(psc, inner_of->field_name);
            sid.IsValid() && sid.Index() < design.signals.size() &&
            design.signals[sid.Index()].hvl_kind == ir::HvlKind::kVirtualInterface &&
            read_state != nullptr) {
          if (const auto v = ReadEffectiveSignal(*read_state, sid); v.has_value()) {
            return scope_from_raw(static_cast<uint32_t>(v->ToU64().value_or(0)));
          }
        }
      }
      const ObjectId oid = resolve_object_id(resolve_object_id, *inner_of->obj_expr, d + 1u);
      if (const auto* obj = hvl_heap.GetObject(oid);
          obj != nullptr && obj->class_id.Index() < design.classes.size()) {
        const ir::SimClassDef& pc = design.classes[obj->class_id.Index()];
        if (const auto fit = pc.field_index.find(inner_of->field_name);
            fit != pc.field_index.end() && fit->second < pc.fields.size() &&
            fit->second < obj->fields.size() &&
            pc.fields[fit->second].hvl_kind == ir::HvlKind::kVirtualInterface) {
          return scope_from_raw(
              static_cast<uint32_t>(obj->fields[fit->second].bits.ToU64().value_or(0)));
        }
        if (const auto sfit = pc.static_fields.find(inner_of->field_name);
            sfit != pc.static_fields.end() && sfit->second.IsValid() &&
            sfit->second.Index() < design.signals.size() &&
            design.signals[sfit->second.Index()].hvl_kind == ir::HvlKind::kVirtualInterface &&
            read_state != nullptr) {
          if (const auto v = ReadEffectiveSignal(*read_state, sfit->second); v.has_value()) {
            return scope_from_raw(static_cast<uint32_t>(v->ToU64().value_or(0)));
          }
        }
      }
    }
    if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&e.node);
        hi != nullptr && hi->elem_kind == ir::HvlKind::kVirtualInterface) {
      const uint32_t h = read_container_handle(resolve_object_id, *hi, d);
      return scope_from_raw(read_indexed_u32(*hi, h, true));
    }
    if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&e.node);
        ar != nullptr && read_state != nullptr) {
      const ArrayId ra = ResolveActiveArray(ar->array);
      if (ra.IsValid() && ra.Index() < design.arrays.size() &&
          design.arrays[ra.Index()].hvl_elem_kind == ir::HvlKind::kVirtualInterface) {
        const ir::SimArray& arr = design.arrays[ra.Index()];
        if (ar->indices.size() == arr.dims.size()) {
          uint32_t lin = 0u;
          bool ok = true;
          for (size_t di = 0u; di < ar->indices.size(); ++di) {
            const auto ix = eval_pure_i64(ar->indices[di].get());
            const auto norm = ix.has_value() ? arr.NormalizeIndex(di, *ix) : std::nullopt;
            if (!norm.has_value()) {
              ok = false;
              break;
            }
            lin = lin * arr.dims[di].count + *norm;
          }
          if (ok) {
            if (const auto v = ReadArrayElemWithOverlay(*read_state, ra, lin); v.has_value()) {
              if (const ScopeId sc = scope_from_raw(static_cast<uint32_t>(v->ToU64().value_or(0)));
                  sc.IsValid()) {
                return sc;
              }
            }
          }
        }
        for (uint32_t li = 0u; li < arr.total_elems; ++li) {
          if (const auto v = ReadArrayElemWithOverlay(*read_state, ra, li); v.has_value()) {
            if (const ScopeId sc = scope_from_raw(static_cast<uint32_t>(v->ToU64().value_or(0)));
                sc.IsValid()) {
              return sc;
            }
          }
        }
      }
    }
    return ScopeId::Invalid();
  };
  if (const ScopeId sc = resolve_scope_id(resolve_scope_id, *of.obj_expr, depth); sc.IsValid()) {
    return scope_sig_info(sc);
  }
  auto is_hvl_container = [](ir::HvlKind hk) noexcept {
    return hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kQueue ||
           hk == ir::HvlKind::kAssocArray;
  };
  auto resolve_class_id = [&](auto&& self, const ir::IrExpr& obj_e, uint32_t d) -> ClassId {
    if (d >= 8u) {
      return ClassId::Invalid();
    }
    ObjectId oid = ObjectId::Invalid();
    ClassId static_cid = ClassId::Invalid();
    if (std::holds_alternative<ir::ThisIrExpr>(obj_e.node)) {
      oid = current_this_;
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&obj_e.node); lr != nullptr) {
      if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
        const ir::LocalSlotMeta& lm = (*current_local_metas_)[lr->slot];
        if (lm.hvl_kind == ir::HvlKind::kClassObject) {
          static_cid = lm.class_id;
          if (lr->slot < locals.size()) {
            oid = ObjectId(
                static_cast<uint32_t>(ReadLocalSlot(lr->slot, locals).ToU64().value_or(0)));
          }
        }
      }
    } else if (const auto* sr = std::get_if<ir::SignalReadExpr>(&obj_e.node);
               sr != nullptr && sr->signal.IsValid() &&
               sr->signal.Index() < design.signals.size()) {
      const ir::SimSignal& s = design.signals[sr->signal.Index()];
      if (s.hvl_kind == ir::HvlKind::kClassObject) {
        static_cid = s.class_id;
        if (read_state != nullptr) {
          if (const auto v = ReadEffectiveSignal(*read_state, sr->signal); v.has_value()) {
            oid = ObjectId(static_cast<uint32_t>(v->ToU64().value_or(0)));
          }
        }
      }
    } else if (const auto* inner_of = std::get_if<ir::ObjFieldReadIrExpr>(&obj_e.node);
               inner_of != nullptr && inner_of->obj_expr != nullptr) {
      const ClassId parent_cid = self(self, *inner_of->obj_expr, d + 1u);
      if (parent_cid.IsValid() && parent_cid.Index() < design.classes.size()) {
        const ir::SimClassDef& pc = design.classes[parent_cid.Index()];
        if (const auto fit = pc.field_index.find(inner_of->field_name);
            fit != pc.field_index.end() && fit->second < pc.fields.size()) {
          const ir::ClassFieldMeta& fm = pc.fields[fit->second];
          if (fm.hvl_kind == ir::HvlKind::kClassObject) {
            static_cid = fm.class_id;
          }
        } else if (const auto sfit = pc.static_fields.find(inner_of->field_name);
                   sfit != pc.static_fields.end() && sfit->second.IsValid() &&
                   sfit->second.Index() < design.signals.size()) {
          const ir::SimSignal& ss = design.signals[sfit->second.Index()];
          if (ss.hvl_kind == ir::HvlKind::kClassObject) {
            static_cid = ss.class_id;
          }
        } else if (const auto mit = pc.vtable.find(inner_of->field_name);
                   mit != pc.vtable.end() && mit->second < design.subprograms.size()) {
          const ir::SimSubprogram& sub = design.subprograms[mit->second];
          if (!sub.returns_void && sub.return_slot < sub.locals.size() &&
              sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kClassObject) {
            static_cid = sub.locals[sub.return_slot].class_id;
          }
        }
      }
    } else if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&obj_e.node);
               fc != nullptr && fc->subprogram_id < design.subprograms.size()) {
      const ir::SimSubprogram& sub = design.subprograms[fc->subprogram_id];
      if (!sub.returns_void && sub.return_slot < sub.locals.size() &&
          sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kClassObject) {
        static_cid = sub.locals[sub.return_slot].class_id;
      }
    } else if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(obj_e.node);
               mc != nullptr && mc->receiver != nullptr) {
      const ClassId parent_cid = self(self, *mc->receiver, d + 1u);
      if (parent_cid.IsValid() && parent_cid.Index() < design.classes.size()) {
        const ir::SimClassDef& pc = design.classes[parent_cid.Index()];
        if (const auto mit = pc.vtable.find(mc->method);
            mit != pc.vtable.end() && mit->second < design.subprograms.size()) {
          const ir::SimSubprogram& sub = design.subprograms[mit->second];
          if (!sub.returns_void && sub.return_slot < sub.locals.size() &&
              sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kClassObject) {
            static_cid = sub.locals[sub.return_slot].class_id;
          }
        }
      }
    } else if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&obj_e.node); hi != nullptr) {
      if (hi->elem_kind == ir::HvlKind::kNone || hi->elem_kind == ir::HvlKind::kClassObject) {
        const ir::HvlIndexReadIrExpr* cur = hi;
        for (uint32_t hop = 0u; hop < 8u && cur != nullptr; ++hop) {
          if (cur->local_slot.has_value() && current_local_metas_ != nullptr &&
              *cur->local_slot < current_local_metas_->size()) {
            const ir::LocalSlotMeta& lm = (*current_local_metas_)[*cur->local_slot];
            if (is_hvl_container(lm.hvl_kind) || lm.fixed_array_size > 0u) {
              static_cid = lm.class_id;
            }
            break;
          }
          if (cur->handle_sig.IsValid() && cur->handle_sig.Index() < design.signals.size()) {
            const ir::SimSignal& s = design.signals[cur->handle_sig.Index()];
            if (is_hvl_container(s.hvl_kind) || s.fixed_array_size > 0u) {
              static_cid = s.class_id;
            }
            break;
          }
          if (cur->handle_expr == nullptr) {
            break;
          }
          if (const auto* inner_hi = std::get_if<ir::HvlIndexReadIrExpr>(&cur->handle_expr->node);
              inner_hi != nullptr) {
            cur = inner_hi;
            continue;
          }
          if (const auto* h_of = std::get_if<ir::ObjFieldReadIrExpr>(&cur->handle_expr->node);
              h_of != nullptr && h_of->obj_expr != nullptr) {
            const ClassId parent_cid = self(self, *h_of->obj_expr, d + 1u);
            if (parent_cid.IsValid() && parent_cid.Index() < design.classes.size()) {
              const ir::SimClassDef& pc = design.classes[parent_cid.Index()];
              if (const auto fit = pc.field_index.find(h_of->field_name);
                  fit != pc.field_index.end() && fit->second < pc.fields.size()) {
                const ir::ClassFieldMeta& fm = pc.fields[fit->second];
                if (fm.is_array || fm.fixed_array_size > 0u || is_hvl_container(fm.hvl_kind)) {
                  static_cid = fm.class_id;
                }
              } else if (const auto sfit = pc.static_fields.find(h_of->field_name);
                         sfit != pc.static_fields.end() && sfit->second.IsValid() &&
                         sfit->second.Index() < design.signals.size()) {
                const ir::SimSignal& ss = design.signals[sfit->second.Index()];
                if (is_hvl_container(ss.hvl_kind) || ss.fixed_array_size > 0u) {
                  static_cid = ss.class_id;
                }
              }
            }
          } else if (const auto* h_lr = std::get_if<ir::LocalReadExpr>(&cur->handle_expr->node);
                     h_lr != nullptr && current_local_metas_ != nullptr &&
                     h_lr->slot < current_local_metas_->size()) {
            const ir::LocalSlotMeta& lm = (*current_local_metas_)[h_lr->slot];
            if (is_hvl_container(lm.hvl_kind) || lm.fixed_array_size > 0u) {
              static_cid = lm.class_id;
            }
          } else if (const auto* h_sr = std::get_if<ir::SignalReadExpr>(&cur->handle_expr->node);
                     h_sr != nullptr && h_sr->signal.IsValid() &&
                     h_sr->signal.Index() < design.signals.size()) {
            const ir::SimSignal& s = design.signals[h_sr->signal.Index()];
            if (is_hvl_container(s.hvl_kind) || s.fixed_array_size > 0u) {
              static_cid = s.class_id;
            }
          }
          break;
        }
      }
    }
    if (oid.IsValid()) {
      if (const auto* obj = hvl_heap.GetObject(oid);
          obj != nullptr && obj->class_id.IsValid() &&
          obj->class_id.Index() < design.classes.size()) {
        return obj->class_id;
      }
    }
    return static_cid;
  };
  const ClassId cid = resolve_class_id(resolve_class_id, *of.obj_expr, depth);
  if (!cid.IsValid() || cid.Index() >= design.classes.size()) {
    return std::nullopt;
  }
  const ir::SimClassDef& cdef = design.classes[cid.Index()];
  if (const auto fit = cdef.field_index.find(of.field_name);
      fit != cdef.field_index.end() && fit->second < cdef.fields.size()) {
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    return want_elem ? ExprTypeInfo{.width = fm.elem_width, .is_signed = fm.elem_signed}
                     : ExprTypeInfo{.width = fm.width, .is_signed = fm.is_signed};
  }
  if (const auto sfit = cdef.static_fields.find(of.field_name);
      sfit != cdef.static_fields.end() && sfit->second.IsValid() &&
      sfit->second.Index() < design.signals.size()) {
    const ir::SimSignal& s = design.signals[sfit->second.Index()];
    return want_elem ? ExprTypeInfo{.width = s.hvl_elem_width, .is_signed = s.hvl_elem_signed}
                     : ExprTypeInfo{.width = s.width, .is_signed = s.is_signed};
  }
  return std::nullopt;
}

}  // namespace svpp::sim
