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

}  // namespace svpp::sim
