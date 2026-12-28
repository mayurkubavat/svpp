/// @file kernel_expr_4state.cpp
/// @brief IEEE 1800-2023 §11.4.13 `inside` and §12.5 `case`/`casez`/`casex` 4-state matcher.

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <utility>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

/// IEEE 1800-2023 §6.16: unpacks integral MSB-first 8-bit ASCII bytes, skipping 0x00 bytes.
/// Returns `std::nullopt` if `lv` contains unknown (`X`/`Z`) bits.
[[nodiscard]] std::optional<std::string> UnpackLogicToStringChecked(const Logic4& lv) {
  if (!lv.IsKnown()) {
    return std::nullopt;
  }
  const uint32_t w = lv.Width();
  const uint32_t nbytes = (w + 7u) / 8u;
  std::string out;
  out.reserve(nbytes);
  for (uint32_t bi = nbytes; bi > 0u; --bi) {
    const uint32_t lo = (bi - 1u) * 8u;
    uint8_t ch = 0u;
    for (uint32_t b = 0; b < 8u && (lo + b) < w; ++b) {
      if (lv.Bit(lo + b) == Bit4::kOne) {
        ch |= static_cast<uint8_t>(1u << b);
      }
    }
    if (ch != 0u) {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

[[nodiscard]] std::optional<std::string> EvalValAsStringChecked(const auto& v) {
  if (v.is_string) {
    return v.str;
  }
  return UnpackLogicToStringChecked(v.logic);
}

[[nodiscard]] Logic4 MatchInsideInclusiveRange(const auto& lhs, const auto& lo, const auto& hi,
                                               auto as_double) {
  if (lhs.is_string || lo.is_string || hi.is_string) {
    const auto ls = EvalValAsStringChecked(lhs);
    const auto los = EvalValAsStringChecked(lo);
    const auto his = EvalValAsStringChecked(hi);
    if (!ls.has_value() || !los.has_value() || !his.has_value()) {
      return Bit1(Bit4::kX);
    }
    return Bool1(*ls >= *los && *ls <= *his);
  }
  if (lhs.is_real || lo.is_real || hi.is_real) {
    if ((!lhs.is_real && !lhs.logic.IsKnown()) || (!lo.is_real && !lo.logic.IsKnown()) ||
        (!hi.is_real && !hi.logic.IsKnown())) {
      return Bit1(Bit4::kX);
    }
    const double xd = as_double(lhs);
    const double lod = as_double(lo);
    const double hid = as_double(hi);
    return Bool1(xd >= lod && xd <= hid);
  }
  const uint32_t w = std::max({lhs.logic.Width(), lo.logic.Width(), hi.logic.Width()});
  const bool sg_lo = lhs.logic.IsSigned() && lo.logic.IsSigned();
  const bool sg_hi = lhs.logic.IsSigned() && hi.logic.IsSigned();
  const Logic4 ge =
      EvalBinary(ir::IrBinaryOp::kGe, lhs.logic.Resize(w, sg_lo), lo.logic.Resize(w, sg_lo));
  const Logic4 le =
      EvalBinary(ir::IrBinaryOp::kLe, lhs.logic.Resize(w, sg_hi), hi.logic.Resize(w, sg_hi));
  return EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le);
}

Logic4 EvalTolRange(const auto& lhs, const auto& val, const auto& tol, bool is_pct,
                    auto as_double) {
  if (lhs.is_real || val.is_real || tol.is_real) {
    if ((!lhs.is_real && !lhs.logic.IsKnown()) || (!val.is_real && !val.logic.IsKnown()) ||
        (!tol.is_real && !tol.logic.IsKnown())) {
      return Bit1(Bit4::kX);
    }
    const double xd = as_double(lhs);
    const double vd = as_double(val);
    const double td = as_double(tol);
    const double delta = is_pct ? (std::abs(vd) * td / 100.0) : td;
    const double r_lo = vd - delta;
    const double r_hi = vd + delta;
    return Bool1(xd >= r_lo && xd <= r_hi);
  }
  return detail::EvalTolRangeLogic4(lhs.logic, val.logic, tol.logic, is_pct);
}

}  // namespace

Logic4 Kernel::Impl::MatchInsideScalar(const EvalVal& lhs, const EvalVal& pat) {
  if (lhs.is_string || pat.is_string) {
    const auto ls = EvalValAsStringChecked(lhs);
    const auto ps = EvalValAsStringChecked(pat);
    if (!ls.has_value() || !ps.has_value()) {
      return Bit1(Bit4::kX);
    }
    return Bool1(*ls == *ps);
  }
  if (lhs.is_real || pat.is_real) {
    if ((!lhs.is_real && !lhs.logic.IsKnown()) || (!pat.is_real && !pat.logic.IsKnown())) {
      return Bit1(Bit4::kX);
    }
    return Bool1(EvalValAsDouble(lhs) == EvalValAsDouble(pat));
  }
  return EvalWildEq(lhs.logic, pat.logic, false);
}

Kernel::Impl::EvalVal Kernel::Impl::EvalInsideExpr(const ir::SimDesign& design,
                                                   const StateBuffer& state,
                                                   const ir::InsideIrExpr& ie,
                                                   const std::vector<Logic4>& locals, uint64_t now,
                                                   uint32_t rec_depth) {
  if (ie.value == nullptr) {
    return EvalVal{.is_string = false, .logic = Bool1(false)};
  }
  const EvalVal lhs = EvalExpr(design, state, *ie.value, locals, now, rec_depth + 1);
  const auto as_double = [](const EvalVal& v) { return EvalValAsDouble(v); };
  bool saw_unknown = false;
  for (const ir::InsideIrRange& r : ie.ranges) {
    if (r.low == nullptr) {
      continue;
    }
    if (r.high == nullptr) {
      if (const auto unpacked = TryMatchInsideUnpackedItem(design, state, lhs, *r.low, locals, now,
                                                           rec_depth, saw_unknown);
          unpacked.has_value()) {
        if (*unpacked) {
          return EvalVal{.is_string = false, .logic = Bool1(true)};
        }
        continue;
      }
      const EvalVal pat = EvalExpr(design, state, *r.low, locals, now, rec_depth + 1);
      const Logic4 eq = MatchInsideScalar(lhs, pat);
      if (eq.IsTrue()) {
        return EvalVal{.is_string = false, .logic = Bool1(true)};
      }
      if (eq.HasUnknown()) {
        saw_unknown = true;
      }
    } else if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
      const EvalVal val = EvalExpr(design, state, *r.low, locals, now, rec_depth + 1);
      const EvalVal tol = EvalExpr(design, state, *r.high, locals, now, rec_depth + 1);
      const Logic4 in_r = EvalTolRange(lhs, val, tol, r.is_tol_plus_pct, as_double);
      if (in_r.IsTrue()) {
        return EvalVal{.is_string = false, .logic = Bool1(true)};
      }
      if (in_r.HasUnknown()) {
        saw_unknown = true;
      }
    } else {
      const EvalVal lo = EvalExpr(design, state, *r.low, locals, now, rec_depth + 1);
      const EvalVal hi = EvalExpr(design, state, *r.high, locals, now, rec_depth + 1);
      const Logic4 in_r = MatchInsideInclusiveRange(lhs, lo, hi, as_double);
      if (in_r.IsTrue()) {
        return EvalVal{.is_string = false, .logic = Bool1(true)};
      }
      if (in_r.HasUnknown()) {
        saw_unknown = true;
      }
    }
  }
  return EvalVal{.is_string = false, .logic = saw_unknown ? Bit1(Bit4::kX) : Bool1(false)};
}

void Kernel::Impl::ComputeCaseContextType(const ir::SimDesign& design, const ir::CaseIrStmt& stmt,
                                          const std::vector<Logic4>& locals, uint32_t& ctx_w,
                                          bool& all_signed) const {
  const ExprTypeInfo sel_info = InferExprTypeInfo(design, *stmt.selector, locals);
  ctx_w = sel_info.width;
  all_signed = sel_info.is_signed;
  for (const ir::CaseIrItem& item : stmt.items) {
    if (item.is_default) {
      continue;
    }
    for (const ir::IrExprPtr& pat : item.patterns) {
      if (const auto* range_pat = std::get_if<ir::InsideIrExpr>(&pat->node);
          range_pat != nullptr && range_pat->value == nullptr) {
        for (const ir::InsideIrRange& r : range_pat->ranges) {
          if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
            continue;
          }
          if (r.high == nullptr && r.low != nullptr && IsUnpackedInsidePattern(design, *r.low)) {
            continue;
          }
          if (r.low != nullptr) {
            const ExprTypeInfo li = InferExprTypeInfo(design, *r.low, locals);
            ctx_w = std::max(ctx_w, li.width);
            all_signed = all_signed && li.is_signed;
          }
          if (r.high != nullptr) {
            const ExprTypeInfo hi = InferExprTypeInfo(design, *r.high, locals);
            ctx_w = std::max(ctx_w, hi.width);
            all_signed = all_signed && hi.is_signed;
          }
        }
        continue;
      }
      if (stmt.kind == ir::IrCaseKind::kCaseInside && IsUnpackedInsidePattern(design, *pat)) {
        continue;
      }
      const ExprTypeInfo pi = InferExprTypeInfo(design, *pat, locals);
      ctx_w = std::max(ctx_w, pi.width);
      all_signed = all_signed && pi.is_signed;
    }
  }
}

bool Kernel::Impl::EvalCaseInsidePatternMatch(const ir::SimDesign& design, const StateBuffer& state,
                                              const EvalVal& sel_raw, const EvalVal& sel_cmp,
                                              const ir::IrExpr& pat,
                                              const std::vector<Logic4>& locals, uint64_t now,
                                              uint32_t rec_depth, uint32_t ctx_w, bool all_signed) {
  const auto as_double = [](const EvalVal& v) { return EvalValAsDouble(v); };
  const auto match_single = [&](const ir::IrExpr& pat_expr) -> bool {
    bool dummy_unk = false;
    if (const auto unpacked = TryMatchInsideUnpackedItem(design, state, sel_raw, pat_expr, locals,
                                                         now, rec_depth, dummy_unk);
        unpacked.has_value()) {
      return *unpacked;
    }
    EvalVal pv = EvalExpr(design, state, pat_expr, locals, now, rec_depth, ctx_w, all_signed);
    if (sel_raw.is_string || pv.is_string || sel_raw.is_real || pv.is_real) {
      return MatchInsideScalar(sel_raw, pv).IsTrue();
    }
    pv.logic = pv.logic.Resize(std::max(ctx_w, pv.logic.Width()), all_signed);
    return EvalWildEq(sel_cmp.logic, pv.logic, false).IsTrue();
  };

  if (const auto* range_pat = std::get_if<ir::InsideIrExpr>(&pat.node);
      range_pat != nullptr && range_pat->value == nullptr) {
    for (const ir::InsideIrRange& r : range_pat->ranges) {
      if (r.low == nullptr) {
        continue;
      }
      if (r.high == nullptr) {
        if (match_single(*r.low)) {
          return true;
        }
        continue;
      }
      if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
        const EvalVal val = EvalExpr(design, state, *r.low, locals, now, rec_depth);
        const EvalVal tol = EvalExpr(design, state, *r.high, locals, now, rec_depth);
        if (EvalTolRange(sel_raw, val, tol, r.is_tol_plus_pct, as_double).IsTrue()) {
          return true;
        }
        continue;
      }
      const EvalVal lo = EvalExpr(design, state, *r.low, locals, now, rec_depth, ctx_w, all_signed);
      const EvalVal hi =
          EvalExpr(design, state, *r.high, locals, now, rec_depth, ctx_w, all_signed);
      if (sel_raw.is_string || lo.is_string || hi.is_string || sel_raw.is_real || lo.is_real ||
          hi.is_real) {
        if (MatchInsideInclusiveRange(sel_raw, lo, hi, as_double).IsTrue()) {
          return true;
        }
        continue;
      }
      const uint32_t w = std::max({sel_cmp.logic.Width(), lo.logic.Width(), hi.logic.Width()});
      const Logic4 ge = EvalBinary(ir::IrBinaryOp::kGe, sel_cmp.logic.Resize(w, all_signed),
                                   lo.logic.Resize(w, all_signed));
      const Logic4 le = EvalBinary(ir::IrBinaryOp::kLe, sel_cmp.logic.Resize(w, all_signed),
                                   hi.logic.Resize(w, all_signed));
      if (EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le).IsTrue()) {
        return true;
      }
    }
    return false;
  }
  return match_single(pat);
}

Kernel::Impl::CaseSelectResult Kernel::Impl::EvalCaseSelect(const ir::SimDesign& design,
                                                            const StateBuffer& state,
                                                            const ir::CaseIrStmt& stmt,
                                                            const std::vector<Logic4>& locals,
                                                            uint64_t now, uint32_t rec_depth) {
  uint32_t ctx_w = 1;
  bool all_signed = false;
  ComputeCaseContextType(design, stmt, locals, ctx_w, all_signed);

  const EvalVal sel_raw =
      (stmt.kind == ir::IrCaseKind::kCaseInside)
          ? EvalExpr(design, state, *stmt.selector, locals, now, rec_depth)
          : EvalExpr(design, state, *stmt.selector, locals, now, rec_depth, ctx_w, all_signed);
  EvalVal sel_cmp = sel_raw;
  if (!sel_cmp.is_string && !sel_cmp.is_real) {
    sel_cmp.logic = sel_cmp.logic.Resize(std::max(ctx_w, sel_cmp.logic.Width()), all_signed);
  }

  CaseSelectResult out;
  out.selector_val = sel_cmp;
  const ir::CaseIrItem* def_item = nullptr;
  int32_t def_item_idx = -1;
  int32_t arm_idx = 0;

  for (size_t ii = 0; ii < stmt.items.size(); ++ii) {
    const ir::CaseIrItem& item = stmt.items[ii];
    if (item.is_default) {
      def_item = &item;
      def_item_idx = static_cast<int32_t>(ii);
      continue;
    }
    for (const ir::IrExprPtr& pat : item.patterns) {
      bool eq = false;
      if (stmt.kind == ir::IrCaseKind::kCaseInside) {
        eq = EvalCaseInsidePatternMatch(design, state, sel_raw, sel_cmp, *pat, locals, now,
                                        rec_depth, ctx_w, all_signed);
      } else {
        EvalVal pv = EvalExpr(design, state, *pat, locals, now, rec_depth, ctx_w, all_signed);
        if (!pv.is_string && !pv.is_real) {
          pv.logic = pv.logic.Resize(std::max(ctx_w, pv.logic.Width()), all_signed);
        }
        if (stmt.kind == ir::IrCaseKind::kCase) {
          eq = (sel_cmp.is_string && pv.is_string)
                   ? (sel_cmp.str == pv.str)
                   : EvalCaseEq(sel_cmp.logic, pv.logic, false).IsTrue();
        } else if (stmt.kind == ir::IrCaseKind::kCasez) {
          eq = EvalCaseZEq(sel_cmp.logic, pv.logic).IsTrue();
        } else {
          eq = EvalCaseXEq(sel_cmp.logic, pv.logic).IsTrue();
        }
      }
      if (eq) {
        out.matched = true;
        out.matched_arm = arm_idx;
        out.matched_item_idx = static_cast<int32_t>(ii);
        out.chosen_body = item.body.get();
        return out;
      }
    }
    ++arm_idx;
  }

  if (def_item != nullptr) {
    out.matched_item_idx = def_item_idx;
    out.chosen_body = def_item->body.get();
  }
  return out;
}

bool Kernel::Impl::ExprHasDynamicTypedLeaf(const ir::IrExpr& expr, uint32_t depth) noexcept {
  if (depth >= 32u) {
    return false;
  }
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr> ||
                      std::is_same_v<T, ir::HvlMethodCallIrExpr>) {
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

std::optional<Kernel::Impl::ExprTypeInfo> Kernel::Impl::InferObjFieldTypeInfo(
    const ir::SimDesign& design, const ir::ObjFieldReadIrExpr& of,
    const std::vector<Logic4>& locals, bool want_elem, uint32_t depth) const {
  if (of.obj_expr == nullptr || depth >= 8u) {
    return std::nullopt;
  }
  auto scope_sig_info = [&](ScopeId sc) -> std::optional<ExprTypeInfo> {
    if (const SignalId sid = LookupScopeSignal(sc, of.field_name);
        sid.IsValid() && sid.Index() < design.signals.size()) {
      const ir::SimSignal& s = design.signals[sid.Index()];
      return want_elem ? ExprTypeInfo{.width = s.hvl_elem_width, .is_signed = s.hvl_elem_signed}
                       : ExprTypeInfo{.width = s.width, .is_signed = s.is_signed};
    }
    return std::nullopt;
  };
  if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&of.obj_expr->node); sh != nullptr) {
    return scope_sig_info(sh->interface_scope);
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&of.obj_expr->node);
      lr != nullptr && lr->slot < locals.size() && current_local_metas_ != nullptr &&
      lr->slot < current_local_metas_->size() &&
      (*current_local_metas_)[lr->slot].hvl_kind == ir::HvlKind::kVirtualInterface) {
    const auto raw_h = static_cast<uint32_t>(ReadLocalSlot(lr->slot, locals).ToU64().value_or(0));
    if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
      return scope_sig_info(ScopeId(raw_h - 1u));
    }
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&of.obj_expr->node);
      sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design.signals.size() &&
      design.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kVirtualInterface &&
      mut_state_for_calls_ != nullptr) {
    if (const auto v = ReadEffectiveSignal(*mut_state_for_calls_, sr->signal); v.has_value()) {
      const auto raw_h = static_cast<uint32_t>(v->ToU64().value_or(0));
      if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
        return scope_sig_info(ScopeId(raw_h - 1u));
      }
    }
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
        if (mut_state_for_calls_ != nullptr) {
          if (const auto v = ReadEffectiveSignal(*mut_state_for_calls_, sr->signal);
              v.has_value()) {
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
    } else if (const auto* mc = std::get_if<ir::HvlMethodCallIrExpr>(&obj_e.node);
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
