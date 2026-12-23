// =============================================================================
// svpp_sim/src/kernel_xprop_ext.cpp — X-Prop Case Cube-Splitting & Qualifiers
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements SystemVerilog branch-qualifier checking, 2-state X-loss warnings,
// and `case` / `casez` / `casex` / `case inside` X-Propagation:
//   1. `WarnTwoStateXLoss`: emits a once-per-signal/array diagnostic when a
//      4-state value containing `X`/`Z` is truncated to a 2-state target.
//   2. `CheckIfQualifierViolations` & `CheckCaseQualifierViolations`: enforces
//      IEEE 1800-2023 §12.4.2 / §12.5.3 `unique`, `unique0`, and `priority`
//      overlap and no-match checks outside speculative overlays.
//   3. `TryExecXPropCase`: determines the set of reachable case arms when the
//      selector contains unknown (`X`/`Z`) bits:
//      - Projects unknown selector bits down to care bits (bits that are not
//        wildcard `?` across every candidate pattern).
//      - Enumerates all `2^k` concrete resolutions exactly when `k <= 8`.
//      - Falls back to bounded recursive cube-splitting (`512` splits) over
//        priority-ordered implicants to prove joint exhaustiveness without
//        over-approximating unless budget is exhausted or range items exist.
//      - Evaluates all reachable arms in isolated `XPropOverlay` frames and
//        reconciles them via `MergeXPropOverlaysAndCommit`.
//
// Invariants:
// - If selector/pattern evaluation or any speculative arm triggers
//   `runtime_error`, overlay state is restored and partial writes are aborted.
// - Qualifier checks and 2-state warnings are suppressed while inside an active
//   speculative overlay (`xprop_overlay_ != nullptr`).
// =============================================================================

/// @file kernel_xprop_ext.cpp
/// @brief 2-state X-loss warnings, `unique`/`unique0`/`priority` branch
///        qualifier diagnostics, and X-Prop `case` reachability + arm merging.

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_xprop_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

std::string_view QualifierName(ir::IrBranchQualifier q) noexcept {
  switch (q) {
    case ir::IrBranchQualifier::kUnique:
      return "unique";
    case ir::IrBranchQualifier::kUnique0:
      return "unique0";
    case ir::IrBranchQualifier::kPriority:
      return "priority";
    case ir::IrBranchQualifier::kNone:
      return "";
  }
  return "";
}

std::vector<uint32_t> CollectUnknownBitPositions(const Logic4& v) {
  std::vector<uint32_t> pos;
  for (uint32_t i = 0; i < v.Width(); ++i) {
    const Bit4 b = v.Bit(i);
    if (b == Bit4::kX || b == Bit4::kZ) {
      pos.push_back(i);
    }
  }
  return pos;
}

bool PatternPossiblyMatchesKnownBits(const Logic4& sel, const Logic4& pat, ir::IrCaseKind kind) {
  const uint32_t w = std::max(sel.Width(), pat.Width());
  const bool sg = sel.IsSigned() && pat.IsSigned();
  const Logic4 ss = sel.Resize(w, sg);
  const Logic4 sp = pat.Resize(w, sg);
  for (uint32_t i = 0; i < w; ++i) {
    const Bit4 sb = ss.Bit(i);
    const Bit4 pb = sp.Bit(i);
    if (sb == Bit4::kX || sb == Bit4::kZ) {
      continue;
    }
    if (kind == ir::IrCaseKind::kCasez && pb == Bit4::kZ) {
      continue;
    }
    if ((kind == ir::IrCaseKind::kCasex || kind == ir::IrCaseKind::kCaseInside) &&
        (pb == Bit4::kX || pb == Bit4::kZ)) {
      continue;
    }
    if (kind == ir::IrCaseKind::kCase && (pb == Bit4::kX || pb == Bit4::kZ)) {
      continue;
    }
    if (sb != pb) {
      return false;
    }
  }
  return true;
}

bool PatternDefinitelyMatchesAllResolutions(const Logic4& sel, const Logic4& pat,
                                            ir::IrCaseKind kind) {
  const uint32_t w = std::max(sel.Width(), pat.Width());
  const bool sg = sel.IsSigned() && pat.IsSigned();
  const Logic4 ss = sel.Resize(w, sg);
  const Logic4 sp = pat.Resize(w, sg);
  for (uint32_t i = 0; i < w; ++i) {
    const Bit4 sb = ss.Bit(i);
    const Bit4 pb = sp.Bit(i);
    if (kind == ir::IrCaseKind::kCasez && pb == Bit4::kZ) {
      continue;
    }
    if ((kind == ir::IrCaseKind::kCasex || kind == ir::IrCaseKind::kCaseInside) &&
        (pb == Bit4::kX || pb == Bit4::kZ)) {
      continue;
    }
    if (sb == Bit4::kX || sb == Bit4::kZ || sb != pb) {
      return false;
    }
  }
  return true;
}

}  // namespace

void Kernel::Impl::WarnTwoStateXLoss(const ir::SimDesign& design, std::string_view target_name,
                                     std::optional<SignalId> sig, std::optional<ArrayId> arr,
                                     const Logic4& raw_val, uint64_t now) {
  if (owner_kernel_ == nullptr || !owner_kernel_->options_.xprop.warn_two_state ||
      xprop_overlay_ != nullptr || raw_val.IsKnown()) {
    return;
  }
  (void)design;
  ++xprop_2state_losses;
  bool already_warned = false;
  if (sig.has_value() && sig->Index() < xprop_warned_2state_sigs.size()) {
    already_warned = (xprop_warned_2state_sigs[sig->Index()] != 0u);
    xprop_warned_2state_sigs[sig->Index()] = 1u;
  } else if (arr.has_value() && arr->Index() < xprop_warned_2state_arrs.size()) {
    already_warned = (xprop_warned_2state_arrs[arr->Index()] != 0u);
    xprop_warned_2state_arrs[arr->Index()] = 1u;
  }
  if (!already_warned) {
    stdout_buf += fmt::format(
        "Warning: [XPROP-2STATE] 4-state value '{}' truncated to 2-state on '{}' at t={}\n",
        raw_val.FormatCompactSv(), target_name, now);
  }
}

void Kernel::Impl::CheckIfQualifierViolations(const ir::SimDesign& design, const StateBuffer& state,
                                              const ir::IrStmt* cur_stmt, const ir::IfIrStmt& node,
                                              const std::vector<Logic4>& locals, uint64_t now) {
  if (node.qualifier == ir::IrBranchQualifier::kNone || xprop_overlay_ != nullptr) {
    return;
  }
  const ir::IfIrStmt* cur = &node;
  uint32_t true_count = 0;
  bool has_final_else = false;
  bool any_unknown = false;
  while (cur != nullptr) {
    const EvalVal cv = EvalExpr(design, state, *cur->cond, locals, now, 0);
    if (cv.logic.IsTrue()) {
      ++true_count;
    } else if (!cv.logic.IsKnown()) {
      any_unknown = true;
    }
    if (cur->else_branch == nullptr) {
      break;
    }
    if (const auto* next_if = std::get_if<ir::IfIrStmt>(&cur->else_branch->node);
        next_if != nullptr) {
      cur = next_if;
    } else {
      has_final_else = true;
      break;
    }
  }
  const std::string_view qname = QualifierName(node.qualifier);
  const uint32_t line = (cur_stmt != nullptr) ? cur_stmt->loc.line : 0u;
  if ((node.qualifier == ir::IrBranchQualifier::kUnique ||
       node.qualifier == ir::IrBranchQualifier::kUnique0) &&
      true_count > 1u) {
    stdout_buf +=
        fmt::format("Warning: {} if overlap violation ({} conditions true) at line {} t={}\n",
                    qname, true_count, line, now);
  } else if ((node.qualifier == ir::IrBranchQualifier::kUnique ||
              node.qualifier == ir::IrBranchQualifier::kPriority) &&
             true_count == 0u && !has_final_else && !any_unknown) {
    stdout_buf +=
        fmt::format("Warning: {} if no-match violation at line {} t={}\n", qname, line, now);
  }
}

void Kernel::Impl::CheckCaseQualifierViolations(const ir::SimDesign& design,
                                                const StateBuffer& state,
                                                const ir::IrStmt* cur_stmt,
                                                const ir::CaseIrStmt& node,
                                                const std::vector<Logic4>& locals, uint64_t now) {
  if (node.qualifier == ir::IrBranchQualifier::kNone || xprop_overlay_ != nullptr) {
    return;
  }
  const ExprTypeInfo sel_info = InferExprTypeInfo(design, *node.selector, locals);
  uint32_t ctx_w = sel_info.width;
  bool all_signed = sel_info.is_signed;
  for (const ir::CaseIrItem& item : node.items) {
    if (item.is_default) {
      continue;
    }
    for (const ir::IrExprPtr& pat : item.patterns) {
      if (const auto* rp = std::get_if<ir::InsideIrExpr>(&pat->node);
          rp != nullptr && rp->value == nullptr) {
        for (const ir::InsideIrRange& r : rp->ranges) {
          if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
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
      const ExprTypeInfo pi = InferExprTypeInfo(design, *pat, locals);
      ctx_w = std::max(ctx_w, pi.width);
      all_signed = all_signed && pi.is_signed;
    }
  }
  const EvalVal sel_raw =
      (node.kind == ir::IrCaseKind::kCaseInside)
          ? EvalExpr(design, state, *node.selector, locals, now, 0)
          : EvalExpr(design, state, *node.selector, locals, now, 0, ctx_w, all_signed);
  EvalVal sel = sel_raw;
  if (!sel.is_string && !sel.is_real) {
    sel.logic = sel.logic.Resize(std::max(ctx_w, sel.logic.Width()), all_signed);
  }
  if (!sel.is_string && !sel.is_real && !sel.logic.IsKnown() &&
      ActiveXPropMode(current_proc_) != XPropMode::kOff) {
    return;
  }

  uint32_t match_count = 0;
  bool has_default = false;
  for (const ir::CaseIrItem& item : node.items) {
    if (item.is_default) {
      has_default = true;
      continue;
    }
    bool item_matched = false;
    for (const ir::IrExprPtr& pat : item.patterns) {
      if (node.kind == ir::IrCaseKind::kCaseInside) {
        if (const auto* rp = std::get_if<ir::InsideIrExpr>(&pat->node);
            rp != nullptr && rp->value == nullptr) {
          for (const ir::InsideIrRange& r : rp->ranges) {
            if (r.low == nullptr || r.high == nullptr) {
              continue;
            }
            if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
              const EvalVal val = EvalExpr(design, state, *r.low, locals, now, 0);
              const EvalVal tol = EvalExpr(design, state, *r.high, locals, now, 0);
              bool tol_hit = false;
              if (sel_raw.is_real || val.is_real || tol.is_real) {
                if ((sel_raw.is_real || sel_raw.logic.IsKnown()) &&
                    (val.is_real || val.logic.IsKnown()) && (tol.is_real || tol.logic.IsKnown())) {
                  const double xd = EvalValAsDouble(sel_raw);
                  const double vd = EvalValAsDouble(val);
                  const double td = EvalValAsDouble(tol);
                  const double delta = r.is_tol_plus_pct ? (std::abs(vd) * td / 100.0) : td;
                  tol_hit = (xd >= vd - delta && xd <= vd + delta);
                }
              } else {
                tol_hit = detail::EvalTolRangeLogic4(sel_raw.logic, val.logic, tol.logic,
                                                     r.is_tol_plus_pct)
                              .IsTrue();
              }
              if (tol_hit) {
                item_matched = true;
                break;
              }
              continue;
            }
            const EvalVal lo = EvalExpr(design, state, *r.low, locals, now, 0, ctx_w, all_signed);
            const EvalVal hi = EvalExpr(design, state, *r.high, locals, now, 0, ctx_w, all_signed);
            const uint32_t w = std::max({sel.logic.Width(), lo.logic.Width(), hi.logic.Width()});
            const Logic4 ge = EvalBinary(ir::IrBinaryOp::kGe, sel.logic.Resize(w, all_signed),
                                         lo.logic.Resize(w, all_signed));
            const Logic4 le = EvalBinary(ir::IrBinaryOp::kLe, sel.logic.Resize(w, all_signed),
                                         hi.logic.Resize(w, all_signed));
            if (EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le).IsTrue()) {
              item_matched = true;
              break;
            }
          }
        } else {
          EvalVal pv = EvalExpr(design, state, *pat, locals, now, 0, ctx_w, all_signed);
          pv.logic = pv.logic.Resize(std::max(ctx_w, pv.logic.Width()), all_signed);
          item_matched = EvalWildEq(sel.logic, pv.logic, false).IsTrue();
        }
      } else {
        EvalVal pv = EvalExpr(design, state, *pat, locals, now, 0, ctx_w, all_signed);
        if (!pv.is_string && !pv.is_real) {
          pv.logic = pv.logic.Resize(std::max(ctx_w, pv.logic.Width()), all_signed);
        }
        if (node.kind == ir::IrCaseKind::kCase) {
          item_matched = (sel.is_string && pv.is_string)
                             ? (sel.str == pv.str)
                             : EvalCaseEq(sel.logic, pv.logic, false).IsTrue();
        } else if (node.kind == ir::IrCaseKind::kCasez) {
          item_matched = EvalCaseZEq(sel.logic, pv.logic).IsTrue();
        } else {
          item_matched = EvalCaseXEq(sel.logic, pv.logic).IsTrue();
        }
      }
      if (item_matched) {
        break;
      }
    }
    if (item_matched) {
      ++match_count;
    }
  }

  const std::string_view qname = QualifierName(node.qualifier);
  const uint32_t line = (cur_stmt != nullptr) ? cur_stmt->loc.line : 0u;
  if ((node.qualifier == ir::IrBranchQualifier::kUnique ||
       node.qualifier == ir::IrBranchQualifier::kUnique0) &&
      match_count > 1u) {
    stdout_buf +=
        fmt::format("Warning: {} case overlap violation ({} items matched) at line {} t={}\n",
                    qname, match_count, line, now);
  } else if ((node.qualifier == ir::IrBranchQualifier::kUnique ||
              node.qualifier == ir::IrBranchQualifier::kPriority) &&
             match_count == 0u && !has_default) {
    stdout_buf +=
        fmt::format("Warning: {} case no-match violation at line {} t={}\n", qname, line, now);
  }
}

bool Kernel::Impl::TryExecXPropCase(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                    const ir::IrStmt* cur_stmt, const ir::CaseIrStmt& node,
                                    std::vector<Logic4>& locals, uint64_t now) {
  const XPropMode mode = ActiveXPropMode(pid);
  if (mode == XPropMode::kOff) {
    return false;
  }

  const ExprTypeInfo sel_info = InferExprTypeInfo(design, *node.selector, locals);
  uint32_t ctx_w = sel_info.width;
  bool all_signed = sel_info.is_signed;
  for (const ir::CaseIrItem& item : node.items) {
    if (item.is_default) {
      continue;
    }
    for (const ir::IrExprPtr& pat : item.patterns) {
      if (const auto* rp = std::get_if<ir::InsideIrExpr>(&pat->node);
          rp != nullptr && rp->value == nullptr) {
        for (const ir::InsideIrRange& r : rp->ranges) {
          if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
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
      const ExprTypeInfo pi = InferExprTypeInfo(design, *pat, locals);
      ctx_w = std::max(ctx_w, pi.width);
      all_signed = all_signed && pi.is_signed;
    }
  }

  const EvalVal sel_raw =
      (node.kind == ir::IrCaseKind::kCaseInside)
          ? EvalExpr(design, state, *node.selector, locals, now, 0)
          : EvalExpr(design, state, *node.selector, locals, now, 0, ctx_w, all_signed);
  if (runtime_error.has_value()) {
    return true;
  }
  if (sel_raw.is_string || sel_raw.is_real) {
    return false;
  }
  EvalVal sel = sel_raw;
  sel.logic = sel.logic.Resize(std::max(ctx_w, sel.logic.Width()), all_signed);
  if (sel.logic.IsKnown()) {
    return false;
  }

  struct RangeEntry {
    Logic4 lo = Logic4::Zero(1);
    Logic4 hi = Logic4::Zero(1);
    bool is_tol_plus_minus = false;
    bool is_tol_plus_pct = false;
    bool is_real = false;
    bool has_unknown_bound = false;
    double lo_real = 0.0;
    double hi_real = 0.0;
  };
  struct EvalPattern {
    bool is_range = false;
    Logic4 val = Logic4::Zero(1);
    std::vector<RangeEntry> ranges;
  };
  std::vector<std::vector<EvalPattern>> item_pats(node.items.size());
  int32_t def_idx = -1;
  for (size_t ii = 0; ii < node.items.size(); ++ii) {
    const ir::CaseIrItem& item = node.items[ii];
    if (item.is_default) {
      def_idx = static_cast<int32_t>(ii);
      continue;
    }
    for (const ir::IrExprPtr& pat : item.patterns) {
      if (node.kind == ir::IrCaseKind::kCaseInside) {
        if (const auto* rp = std::get_if<ir::InsideIrExpr>(&pat->node);
            rp != nullptr && rp->value == nullptr) {
          EvalPattern ep;
          ep.is_range = true;
          for (const ir::InsideIrRange& r : rp->ranges) {
            if (r.low == nullptr || r.high == nullptr) {
              continue;
            }
            if (r.is_tol_plus_minus || r.is_tol_plus_pct) {
              const EvalVal val = EvalExpr(design, state, *r.low, locals, now, 0);
              const EvalVal tol = EvalExpr(design, state, *r.high, locals, now, 0);
              ep.ranges.push_back(RangeEntry{
                  .lo = val.logic,
                  .hi = tol.logic,
                  .is_tol_plus_minus = r.is_tol_plus_minus,
                  .is_tol_plus_pct = r.is_tol_plus_pct,
                  .is_real = val.is_real || tol.is_real,
                  .has_unknown_bound = (!val.is_real && !val.logic.IsKnown()) ||
                                       (!tol.is_real && !tol.logic.IsKnown()),
                  .lo_real = EvalValAsDouble(val),
                  .hi_real = EvalValAsDouble(tol),
              });
              continue;
            }
            const EvalVal lo = EvalExpr(design, state, *r.low, locals, now, 0, ctx_w, all_signed);
            const EvalVal hi = EvalExpr(design, state, *r.high, locals, now, 0, ctx_w, all_signed);
            ep.ranges.push_back(RangeEntry{.lo = lo.logic, .hi = hi.logic});
          }
          item_pats[ii].push_back(std::move(ep));
          continue;
        }
      }
      EvalVal pv = EvalExpr(design, state, *pat, locals, now, 0, ctx_w, all_signed);
      pv.logic = pv.logic.Resize(std::max(ctx_w, pv.logic.Width()), all_signed);
      item_pats[ii].push_back(EvalPattern{.is_range = false, .val = std::move(pv.logic)});
    }
  }
  if (runtime_error.has_value()) {
    return true;
  }

  std::vector<int32_t> reachable_arms;
  std::unordered_set<int32_t> seen_arms;
  auto record_arm = [&](int32_t arm) {
    if (seen_arms.insert(arm).second) {
      reachable_arms.push_back(arm);
    }
  };
  auto collect_concrete_arms = [&](const Logic4& csel) {
    const Logic4 csel_raw = csel.Resize(sel_raw.logic.Width(), sel_raw.logic.IsSigned());
    for (size_t ii = 0; ii < node.items.size(); ++ii) {
      if (node.items[ii].is_default) {
        continue;
      }
      bool def_hit = false;
      bool maybe_hit = false;
      for (const EvalPattern& ep : item_pats[ii]) {
        if (ep.is_range) {
          for (const RangeEntry& re : ep.ranges) {
            if (re.is_tol_plus_minus || re.is_tol_plus_pct) {
              if (re.has_unknown_bound) {
                maybe_hit = true;
                continue;
              }
              if (re.is_real) {
                const double xd = EvalValAsDouble(EvalVal{.logic = csel_raw});
                const double delta =
                    re.is_tol_plus_pct ? (std::abs(re.lo_real) * re.hi_real / 100.0) : re.hi_real;
                if (xd >= re.lo_real - delta && xd <= re.lo_real + delta) {
                  def_hit = true;
                  break;
                }
                continue;
              }
              const Logic4 in_r =
                  detail::EvalTolRangeLogic4(csel_raw, re.lo, re.hi, re.is_tol_plus_pct);
              if (in_r.IsTrue()) {
                def_hit = true;
                break;
              }
              if (in_r.HasUnknown()) {
                maybe_hit = true;
              }
              continue;
            }
            const uint32_t w = std::max({csel.Width(), re.lo.Width(), re.hi.Width()});
            const Logic4 ge = EvalBinary(ir::IrBinaryOp::kGe, csel.Resize(w, all_signed),
                                         re.lo.Resize(w, all_signed));
            const Logic4 le = EvalBinary(ir::IrBinaryOp::kLe, csel.Resize(w, all_signed),
                                         re.hi.Resize(w, all_signed));
            if (EvalBinary(ir::IrBinaryOp::kLogAnd, ge, le).IsTrue()) {
              def_hit = true;
              break;
            }
          }
        } else if (node.kind == ir::IrCaseKind::kCase) {
          def_hit = EvalCaseEq(csel, ep.val, false).IsTrue();
        } else if (node.kind == ir::IrCaseKind::kCasez) {
          def_hit = EvalCaseZEq(csel, ep.val).IsTrue();
        } else if (node.kind == ir::IrCaseKind::kCasex ||
                   node.kind == ir::IrCaseKind::kCaseInside) {
          def_hit = EvalWildEq(csel, ep.val, false).IsTrue();
        }
        if (def_hit) {
          break;
        }
      }
      if (def_hit) {
        record_arm(static_cast<int32_t>(ii));
        return;
      }
      if (maybe_hit) {
        record_arm(static_cast<int32_t>(ii));
      }
    }
    record_arm(def_idx);
  };
  const std::vector<uint32_t> unk_bits = CollectUnknownBitPositions(sel.logic);

  // Project unknown selector bits to the subset that can actually influence at least one pattern
  // (bits that are wildcard `?` across every candidate pattern are irrelevant to arm selection).
  auto is_care_bit = [&](uint32_t bit) -> bool {
    for (size_t ii = 0; ii < node.items.size(); ++ii) {
      if (node.items[ii].is_default) {
        continue;
      }
      for (const EvalPattern& ep : item_pats[ii]) {
        if (ep.is_range) {
          return true;
        }
        if (node.kind == ir::IrCaseKind::kCase) {
          return true;
        }
        const Bit4 pb = (bit < ep.val.Width()) ? ep.val.Bit(bit) : Bit4::kZero;
        if (node.kind == ir::IrCaseKind::kCasez) {
          if (pb != Bit4::kZ) {
            return true;
          }
        } else if (node.kind == ir::IrCaseKind::kCasex ||
                   node.kind == ir::IrCaseKind::kCaseInside) {
          if (pb != Bit4::kZ && pb != Bit4::kX) {
            return true;
          }
        }
      }
    }
    return false;
  };
  std::vector<uint32_t> eff_unk_bits;
  eff_unk_bits.reserve(unk_bits.size());
  for (const uint32_t bit : unk_bits) {
    if (is_care_bit(bit)) {
      eff_unk_bits.push_back(bit);
    }
  }

  if (eff_unk_bits.size() <= 8u) {
    const uint32_t combos = 1u << eff_unk_bits.size();
    Logic4 base_sel = sel.logic;
    for (const uint32_t bit : unk_bits) {
      base_sel.SetBit(bit, Bit4::kZero);
    }
    for (uint32_t mask = 0; mask < combos; ++mask) {
      Logic4 csel = base_sel;
      for (size_t bi = 0; bi < eff_unk_bits.size(); ++bi) {
        csel.SetBit(eff_unk_bits[bi], ((mask >> bi) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
      }
      collect_concrete_arms(csel);
    }
  } else {
    // Bounded recursive cube-splitting over priority-ordered implicants: proves joint
    // exhaustiveness across arms without hitting the conservative fallback unless budget runs out.
    size_t split_budget = 512u;
    auto explore_cube = [&](auto& self, const Logic4& cube) -> void {
      int32_t first_poss_arm = -1;
      uint32_t split_bit = UINT32_MAX;
      for (size_t ii = 0; ii < node.items.size(); ++ii) {
        if (node.items[ii].is_default) {
          continue;
        }
        bool poss = false;
        bool def = false;
        for (const EvalPattern& ep : item_pats[ii]) {
          if (ep.is_range) {
            poss = true;
          } else {
            if (PatternPossiblyMatchesKnownBits(cube, ep.val, node.kind)) {
              poss = true;
              if (split_bit == UINT32_MAX) {
                for (const uint32_t bit : eff_unk_bits) {
                  if (cube.Bit(bit) == Bit4::kZero || cube.Bit(bit) == Bit4::kOne) {
                    continue;
                  }
                  const Bit4 pb = (bit < ep.val.Width()) ? ep.val.Bit(bit) : Bit4::kZero;
                  const bool is_dc = (node.kind == ir::IrCaseKind::kCasez && pb == Bit4::kZ) ||
                                     ((node.kind == ir::IrCaseKind::kCasex ||
                                       node.kind == ir::IrCaseKind::kCaseInside) &&
                                      (pb == Bit4::kZ || pb == Bit4::kX));
                  if (!is_dc) {
                    split_bit = bit;
                    break;
                  }
                }
              }
            }
            if (PatternDefinitelyMatchesAllResolutions(cube, ep.val, node.kind)) {
              def = true;
            }
          }
        }
        if (def) {
          if (seen_arms.insert(static_cast<int32_t>(ii)).second) {
            reachable_arms.push_back(static_cast<int32_t>(ii));
          }
          return;
        }
        if (poss && first_poss_arm < 0) {
          first_poss_arm = static_cast<int32_t>(ii);
        }
      }
      if (first_poss_arm < 0) {
        if (seen_arms.insert(def_idx).second) {
          reachable_arms.push_back(def_idx);
        }
        return;
      }
      if (split_bit != UINT32_MAX && split_budget > 0u) {
        --split_budget;
        Logic4 c0 = cube;
        c0.SetBit(split_bit, Bit4::kZero);
        self(self, c0);
        Logic4 c1 = cube;
        c1.SetBit(split_bit, Bit4::kOne);
        self(self, c1);
        return;
      }
      // Conservative over-approximation only when split budget is exhausted or ranges are present.
      bool definite_found = false;
      for (size_t ii = 0; ii < node.items.size(); ++ii) {
        if (node.items[ii].is_default) {
          continue;
        }
        bool poss = false;
        bool def = false;
        for (const EvalPattern& ep : item_pats[ii]) {
          if (ep.is_range) {
            poss = true;
          } else {
            if (PatternPossiblyMatchesKnownBits(cube, ep.val, node.kind)) {
              poss = true;
            }
            if (PatternDefinitelyMatchesAllResolutions(cube, ep.val, node.kind)) {
              def = true;
            }
          }
        }
        if (poss && seen_arms.insert(static_cast<int32_t>(ii)).second) {
          reachable_arms.push_back(static_cast<int32_t>(ii));
        }
        if (def) {
          definite_found = true;
          break;
        }
      }
      if (!definite_found && seen_arms.insert(def_idx).second) {
        reachable_arms.push_back(def_idx);
      }
    };
    explore_cube(explore_cube, sel.logic);
  }

  if (reachable_arms.empty()) {
    return false;
  }

  if (reachable_arms.size() == 1u) {
    const int32_t only = reachable_arms[0];
    const ir::IrStmt* body =
        (only >= 0) ? node.items[static_cast<size_t>(only)].body.get() : nullptr;
    if (xprop_overlay_ != nullptr) {
      uint64_t spec_iters = 0;
      EvalXPropSpeculativeStmt(design, state, pid, body, locals, now, spec_iters);
      return true;
    }
    if (body != nullptr) {
      procs[pid.Index()].frames.push_back(ExecFrame{.kind = ExecFrame::Kind::kStmt, .stmt = body});
    }
    return true;
  }

  for (int32_t arm : reachable_arms) {
    const ir::IrStmt* body = (arm >= 0) ? node.items[static_cast<size_t>(arm)].body.get() : nullptr;
    if (!xprop_detail::IsStmtXPropMergeable(body)) {
      return false;
    }
  }

  std::vector<Logic4> base_locals = (xprop_overlay_ != nullptr || current_shared_cells_ == nullptr)
                                        ? locals
                                        : SnapshotEffectiveLocals(locals, *current_shared_cells_);

  std::vector<XPropOverlay> arm_ovs(reachable_arms.size());
  std::vector<std::vector<Logic4>> arm_locals(reachable_arms.size(), base_locals);

  XPropOverlay* saved_ov = xprop_overlay_;
  std::vector<uint32_t>* saved_shared = current_shared_cells_;
  current_shared_cells_ = nullptr;
  uint64_t spec_iters = 0;

  for (size_t k = 0; k < reachable_arms.size() && !runtime_error.has_value(); ++k) {
    arm_ovs[k].parent = saved_ov;
    xprop_overlay_ = &arm_ovs[k];
    const int32_t arm = reachable_arms[k];
    const ir::IrStmt* body = (arm >= 0) ? node.items[static_cast<size_t>(arm)].body.get() : nullptr;
    EvalXPropSpeculativeStmt(design, state, pid, body, arm_locals[k], now, spec_iters);
  }

  xprop_overlay_ = saved_ov;
  current_shared_cells_ = saved_shared;
  if (runtime_error.has_value()) {
    return true;
  }

  ++xprop_merges;
  if (saved_ov == nullptr && owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
    owner_kernel_->hook_->OnBranchDecision(BranchDecision{
        .time = now,
        .delta = current_delta,
        .process = pid,
        .loc = (cur_stmt != nullptr) ? cur_stmt->loc : SourceLoc::Unknown(),
        .kind = (mode == XPropMode::kTMerge) ? "case (xprop-tmerge)" : "case (xprop-xmerge)",
        .condition = node.selector_text,
        .evaluated = sel.logic.FormatCompactSv(),
        .taken = true,
        .xprop_merged = true,
        .arm_index = -1,
    });
  }

  MergeXPropOverlaysAndCommit(design, state, pid, mode, arm_ovs, arm_locals, locals, now);
  return true;
}

}  // namespace svpp::sim
