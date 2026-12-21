/// @file kernel_expr_4state.cpp
/// @brief IEEE 1800-2023 §11.4.13 `inside` and §12.5 `case`/`casez`/`casex` 4-state matcher.

#include <algorithm>
#include <utility>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::EvalVal Kernel::Impl::EvalInsideExpr(const ir::SimDesign& design,
                                                   const StateBuffer& state,
                                                   const ir::InsideIrExpr& ie,
                                                   const std::vector<Logic4>& locals, uint64_t now,
                                                   uint32_t rec_depth) {
  if (ie.value == nullptr) {
    return EvalVal{.is_string = false, .logic = Bool1(false)};
  }
  const EvalVal lhs = EvalExpr(design, state, *ie.value, locals, now, rec_depth + 1);
  bool saw_unknown = false;
  for (const ir::InsideIrRange& r : ie.ranges) {
    if (r.low == nullptr) {
      continue;
    }
    if (r.high == nullptr) {
      // IEEE 1800-2023 §11.4.13: asymmetric wildcard equality (`==?`) against each set element.
      const EvalVal pat = EvalExpr(design, state, *r.low, locals, now, rec_depth + 1);
      const Logic4 eq = EvalWildEq(lhs.logic, pat.logic, false);
      if (eq.IsTrue()) {
        return EvalVal{.is_string = false, .logic = Bool1(true)};
      }
      if (eq.HasUnknown()) {
        saw_unknown = true;
      }
    } else {
      // Inclusive range `[lo:hi]`: `(lhs >= lo) && (lhs <= hi)` with unified width/signedness.
      const EvalVal lo = EvalExpr(design, state, *r.low, locals, now, rec_depth + 1);
      const EvalVal hi = EvalExpr(design, state, *r.high, locals, now, rec_depth + 1);
      const uint32_t w = std::max({lhs.logic.Width(), lo.logic.Width(), hi.logic.Width()});
      const bool sg_lo = lhs.logic.IsSigned() && lo.logic.IsSigned();
      const bool sg_hi = lhs.logic.IsSigned() && hi.logic.IsSigned();
      const Logic4 ge =
          EvalBinary(ir::IrBinaryOp::kGe, lhs.logic.Resize(w, sg_lo), lo.logic.Resize(w, sg_lo));
      const Logic4 le =
          EvalBinary(ir::IrBinaryOp::kLe, lhs.logic.Resize(w, sg_hi), hi.logic.Resize(w, sg_hi));
      const Logic4 in_r = EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le);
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

Kernel::Impl::CaseSelectResult Kernel::Impl::EvalCaseSelect(const ir::SimDesign& design,
                                                            const StateBuffer& state,
                                                            const ir::CaseIrStmt& stmt,
                                                            const std::vector<Logic4>& locals,
                                                            uint64_t now, uint32_t rec_depth) {
  // IEEE 1800-2023 §12.5: compute unified context width and signedness across the case
  // selector and all case item expressions before evaluating them.
  const ExprTypeInfo sel_info = InferExprTypeInfo(design, *stmt.selector, locals);
  uint32_t ctx_w = sel_info.width;
  bool all_signed = sel_info.is_signed;
  for (const ir::CaseIrItem& item : stmt.items) {
    if (item.is_default) {
      continue;
    }
    for (const ir::IrExprPtr& pat : item.patterns) {
      if (const auto* range_pat = std::get_if<ir::InsideIrExpr>(&pat->node);
          range_pat != nullptr && range_pat->value == nullptr) {
        for (const ir::InsideIrRange& r : range_pat->ranges) {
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
      const ExprTypeInfo pi = InferExprTypeInfo(design, *pat, locals);
      ctx_w = std::max(ctx_w, pi.width);
      all_signed = all_signed && pi.is_signed;
    }
  }

  EvalVal sel = EvalExpr(design, state, *stmt.selector, locals, now, rec_depth, ctx_w, all_signed);
  if (!sel.is_string && !sel.is_real) {
    sel.logic = sel.logic.Resize(std::max(ctx_w, sel.logic.Width()), all_signed);
  }

  CaseSelectResult out;
  out.selector_val = sel;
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
        if (const auto* range_pat = std::get_if<ir::InsideIrExpr>(&pat->node);
            range_pat != nullptr && range_pat->value == nullptr) {
          for (const ir::InsideIrRange& r : range_pat->ranges) {
            if (r.low == nullptr || r.high == nullptr) {
              continue;
            }
            const EvalVal lo =
                EvalExpr(design, state, *r.low, locals, now, rec_depth, ctx_w, all_signed);
            const EvalVal hi =
                EvalExpr(design, state, *r.high, locals, now, rec_depth, ctx_w, all_signed);
            const uint32_t w = std::max({sel.logic.Width(), lo.logic.Width(), hi.logic.Width()});
            const Logic4 ge = EvalBinary(ir::IrBinaryOp::kGe, sel.logic.Resize(w, all_signed),
                                         lo.logic.Resize(w, all_signed));
            const Logic4 le = EvalBinary(ir::IrBinaryOp::kLe, sel.logic.Resize(w, all_signed),
                                         hi.logic.Resize(w, all_signed));
            if (EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le).IsTrue()) {
              eq = true;
              break;
            }
          }
        } else {
          EvalVal pv = EvalExpr(design, state, *pat, locals, now, rec_depth, ctx_w, all_signed);
          if (!pv.is_string && !pv.is_real) {
            pv.logic = pv.logic.Resize(std::max(ctx_w, pv.logic.Width()), all_signed);
          }
          eq = EvalWildEq(sel.logic, pv.logic, false).IsTrue();
        }
      } else {
        EvalVal pv = EvalExpr(design, state, *pat, locals, now, rec_depth, ctx_w, all_signed);
        if (!pv.is_string && !pv.is_real) {
          pv.logic = pv.logic.Resize(std::max(ctx_w, pv.logic.Width()), all_signed);
        }
        if (stmt.kind == ir::IrCaseKind::kCase) {
          eq = (sel.is_string && pv.is_string) ? (sel.str == pv.str)
                                               : EvalCaseEq(sel.logic, pv.logic, false).IsTrue();
        } else if (stmt.kind == ir::IrCaseKind::kCasez) {
          eq = EvalCaseZEq(sel.logic, pv.logic).IsTrue();
        } else {
          eq = EvalCaseXEq(sel.logic, pv.logic).IsTrue();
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

}  // namespace svpp::sim
