// =============================================================================
// svpp_sim/src/kernel_xprop_eval.cpp — Speculative Eval, If/Loop/Edge & Writes
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Executes X-Propagation speculative control flow and dynamic-index writes:
//   1. `EvalXPropSpeculativeStmt`: interprets a mergeable IR statement tree
//      under an active `XPropOverlay`, capturing all blocking, NBA, and local
//      writes without mutating global simulation state. Supports arbitrarily
//      nested `if`/`case`/loop X-Prop merges via parent overlay chaining.
//   2. `TryExecXPropIf`, `TryExecXPropLoop`, `TryExecXPropAmbiguousEdge`:
//      evaluates both candidate paths (taken vs not-taken) in isolated overlays
//      and reconciles them via `MergeXPropOverlaysAndCommit`.
//   3. `ApplyXPropUnknownSliceWrite`, `ApplyXPropUnknownLocalSliceWrite`, and
//      `ApplyXPropUnknownArrayWrite`: enumerates all concrete indices matching
//      the known bits of an `X`/`Z`-containing dynamic index and applies either
//      `kXMerge` (`X`) or `kTMerge` (bitwise consensus with the RHS) to every
//      reachable bit or array element.
//
// Invariants:
// - If speculative evaluation triggers `runtime_error`, `xprop_overlay_` and
//   `current_shared_cells_` are always restored and the partial speculative
//   writes are discarded (never committed to state or outer overlays).
// - Writing into a nested overlay (`xprop_overlay_ != nullptr`) clamps 2-state
//   signals via `ToTwoState()` so `X` bits cannot leak into 2-state overlays.
// - All signed slice/index arithmetic uses `detail::AddI64Wrap`/`SubI64Wrap`
//   to prevent signed overflow UB on arbitrary 64-bit offsets.
// =============================================================================

/// @file kernel_xprop_eval.cpp
/// @brief Speculative X-Prop statement evaluator, `if`/loop/ambiguous-edge
///        merge drivers, and unknown-index slice/array write propagation.

#include <fmt/format.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_xprop_internal.hpp"

namespace svpp::sim {

using namespace detail;

void Kernel::Impl::EvalXPropSpeculativeStmt(const ir::SimDesign& design, StateBuffer& state,
                                            ProcessId pid, const ir::IrStmt* stmt,
                                            std::vector<Logic4>& locals, uint64_t now,
                                            uint64_t& loop_iters) {
  if (stmt == nullptr || runtime_error.has_value()) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            EvalXPropSpeculativeStmt(design, state, pid, s.get(), locals, now, loop_iters);
            if (runtime_error.has_value()) {
              return;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          EvalVal rhs = EvalExpr(design, state, *node.rhs, locals, now, 0, node.lhs.width);
          CoerceAssignRhs(design, node.lhs, rhs);
          if (node.non_blocking) {
            ScheduleNbaLvalue(design, state, node.lhs, rhs.logic, locals, now, pid);
          } else {
            CommitBlockingLvalue(
                design, state, node.lhs, rhs.logic, locals, now, pid,
                rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt);
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, 0);
          if (xprop_detail::IsUnknownCond(c.logic) &&
              TryExecXPropIf(design, state, pid, stmt, node, c.logic, locals, now)) {
            return;
          }
          if (c.logic.IsTrue()) {
            EvalXPropSpeculativeStmt(design, state, pid, node.then_branch.get(), locals, now,
                                     loop_iters);
          } else if (node.else_branch != nullptr) {
            EvalXPropSpeculativeStmt(design, state, pid, node.else_branch.get(), locals, now,
                                     loop_iters);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          if (TryExecXPropCase(design, state, pid, stmt, node, locals, now)) {
            return;
          }
          const CaseSelectResult cs = EvalCaseSelect(design, state, node, locals, now, 0);
          if (cs.chosen_body != nullptr) {
            EvalXPropSpeculativeStmt(design, state, pid, cs.chosen_body, locals, now, loop_iters);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& init_s : node.init) {
            EvalXPropSpeculativeStmt(design, state, pid, init_s.get(), locals, now, loop_iters);
          }
          while (!runtime_error.has_value()) {
            if (node.cond != nullptr) {
              const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, 0);
              if (xprop_detail::IsUnknownCond(c.logic)) {
                (void)TryExecXPropLoop(design, state, pid, node.body.get(), &node.step, stmt->loc,
                                       "for", "", c.logic, locals, now);
                break;
              }
              if (!c.logic.IsTrue()) {
                break;
              }
            }
            if (!CheckLoopBudget(loop_iters, stmt->loc)) {
              break;
            }
            EvalXPropSpeculativeStmt(design, state, pid, node.body.get(), locals, now, loop_iters);
            for (const ir::IrStmtPtr& step_s : node.step) {
              EvalXPropSpeculativeStmt(design, state, pid, step_s.get(), locals, now, loop_iters);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          bool first = true;
          while (!runtime_error.has_value()) {
            if (!(first && node.is_do_while)) {
              const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, 0);
              if (xprop_detail::IsUnknownCond(c.logic)) {
                (void)TryExecXPropLoop(design, state, pid, node.body.get(), nullptr, stmt->loc,
                                       "while", "", c.logic, locals, now);
                break;
              }
              if (!c.logic.IsTrue()) {
                break;
              }
            }
            first = false;
            if (!CheckLoopBudget(loop_iters, stmt->loc)) {
              break;
            }
            EvalXPropSpeculativeStmt(design, state, pid, node.body.get(), locals, now, loop_iters);
          }
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          const EvalVal cnt = EvalExpr(design, state, *node.count, locals, now, 0);
          if (!cnt.logic.IsKnown()) {
            (void)TryExecXPropLoop(design, state, pid, node.body.get(), nullptr, stmt->loc,
                                   "repeat", "", cnt.logic, locals, now);
            return;
          }
          const auto n =
              static_cast<int64_t>(cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
          for (int64_t k = 0; k < n && !runtime_error.has_value(); ++k) {
            if (!CheckLoopBudget(loop_iters, stmt->loc)) {
              break;
            }
            EvalXPropSpeculativeStmt(design, state, pid, node.body.get(), locals, now, loop_iters);
          }
        }
      },
      stmt->node);
}

bool Kernel::Impl::TryExecXPropIf(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                  const ir::IrStmt* cur_stmt, const ir::IfIrStmt& node,
                                  const Logic4& cond_val, std::vector<Logic4>& locals,
                                  uint64_t now) {
  const XPropMode mode = ActiveXPropMode(pid);
  if (mode == XPropMode::kOff || !xprop_detail::IsUnknownCond(cond_val)) {
    return false;
  }
  if (!xprop_detail::IsStmtXPropMergeable(node.then_branch.get()) ||
      !xprop_detail::IsStmtXPropMergeable(node.else_branch.get())) {
    return false;
  }

  std::vector<Logic4> base_locals = (xprop_overlay_ != nullptr || current_shared_cells_ == nullptr)
                                        ? locals
                                        : SnapshotEffectiveLocals(locals, *current_shared_cells_);

  std::vector<XPropOverlay> arm_ovs(2u);
  std::vector<std::vector<Logic4>> arm_locals(2u, base_locals);

  XPropOverlay* saved_ov = xprop_overlay_;
  std::vector<uint32_t>* saved_shared = current_shared_cells_;
  current_shared_cells_ = nullptr;
  uint64_t spec_iters = 0;

  arm_ovs[0].parent = saved_ov;
  xprop_overlay_ = &arm_ovs[0];
  EvalXPropSpeculativeStmt(design, state, pid, node.then_branch.get(), arm_locals[0], now,
                           spec_iters);

  if (!runtime_error.has_value()) {
    arm_ovs[1].parent = saved_ov;
    xprop_overlay_ = &arm_ovs[1];
    EvalXPropSpeculativeStmt(design, state, pid, node.else_branch.get(), arm_locals[1], now,
                             spec_iters);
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
        .kind = (mode == XPropMode::kTMerge) ? "if (xprop-tmerge)" : "if (xprop-xmerge)",
        .condition = node.cond_text,
        .evaluated = cond_val.FormatCompactSv(),
        .taken = true,
        .xprop_merged = true,
        .arm_index = -1,
    });
  }

  MergeXPropOverlaysAndCommit(design, state, pid, mode, arm_ovs, arm_locals, locals, now);
  return true;
}

bool Kernel::Impl::TryExecXPropLoop(const ir::SimDesign& design, StateBuffer& state, ProcessId pid,
                                    const ir::IrStmt* body, const std::vector<ir::IrStmtPtr>* step,
                                    SourceLoc loc, std::string_view kind,
                                    std::string_view cond_text, const Logic4& cond_val,
                                    std::vector<Logic4>& locals, uint64_t now) {
  const XPropMode mode = ActiveXPropMode(pid);
  if (mode == XPropMode::kOff || !xprop_detail::IsStmtXPropMergeable(body)) {
    return false;
  }
  if (step != nullptr) {
    for (const ir::IrStmtPtr& st : *step) {
      if (!xprop_detail::IsStmtXPropMergeable(st.get())) {
        return false;
      }
    }
  }

  std::vector<Logic4> base_locals = (xprop_overlay_ != nullptr || current_shared_cells_ == nullptr)
                                        ? locals
                                        : SnapshotEffectiveLocals(locals, *current_shared_cells_);

  std::vector<XPropOverlay> arm_ovs(2u);
  std::vector<std::vector<Logic4>> arm_locals(2u, base_locals);

  XPropOverlay* saved_ov = xprop_overlay_;
  std::vector<uint32_t>* saved_shared = current_shared_cells_;
  current_shared_cells_ = nullptr;
  uint64_t spec_iters = 0;

  arm_ovs[0].parent = saved_ov;
  arm_ovs[1].parent = saved_ov;
  xprop_overlay_ = &arm_ovs[1];
  EvalXPropSpeculativeStmt(design, state, pid, body, arm_locals[1], now, spec_iters);
  if (step != nullptr && !runtime_error.has_value()) {
    for (const ir::IrStmtPtr& st : *step) {
      EvalXPropSpeculativeStmt(design, state, pid, st.get(), arm_locals[1], now, spec_iters);
      if (runtime_error.has_value()) {
        break;
      }
    }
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
        .loc = loc,
        .kind = fmt::format("{} (xprop-{})", kind, XPropModeName(mode)),
        .condition = std::string(cond_text),
        .evaluated = cond_val.FormatCompactSv(),
        .taken = true,
        .xprop_merged = true,
        .arm_index = -1,
    });
  }

  MergeXPropOverlaysAndCommit(design, state, pid, mode, arm_ovs, arm_locals, locals, now);
  return true;
}

bool Kernel::Impl::TryExecXPropAmbiguousEdge(const ir::SimDesign& design, StateBuffer& state,
                                             ProcessId pid, const ir::IrStmt* body,
                                             std::vector<Logic4>& locals, uint64_t now) {
  const XPropMode mode = ActiveXPropMode(pid);
  if (mode == XPropMode::kOff || !IsXPropClockEnabled(pid) ||
      !xprop_detail::IsStmtXPropMergeable(body)) {
    return false;
  }

  std::vector<Logic4> base_locals = (xprop_overlay_ != nullptr || current_shared_cells_ == nullptr)
                                        ? locals
                                        : SnapshotEffectiveLocals(locals, *current_shared_cells_);

  std::vector<XPropOverlay> arm_ovs(2u);
  std::vector<std::vector<Logic4>> arm_locals(2u, base_locals);

  XPropOverlay* saved_ov = xprop_overlay_;
  std::vector<uint32_t>* saved_shared = current_shared_cells_;
  current_shared_cells_ = nullptr;
  uint64_t spec_iters = 0;

  arm_ovs[0].parent = saved_ov;
  arm_ovs[1].parent = saved_ov;
  xprop_overlay_ = &arm_ovs[1];
  EvalXPropSpeculativeStmt(design, state, pid, body, arm_locals[1], now, spec_iters);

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
        .loc = (body != nullptr) ? body->loc : SourceLoc::Unknown(),
        .kind = (mode == XPropMode::kTMerge) ? "edge (xprop-tmerge)" : "edge (xprop-xmerge)",
        .condition = "ambiguous clock/reset edge",
        .evaluated = "x",
        .taken = true,
        .xprop_merged = true,
        .arm_index = -1,
    });
  }

  MergeXPropOverlaysAndCommit(design, state, pid, mode, arm_ovs, arm_locals, locals, now);
  return true;
}

void Kernel::Impl::ApplyXPropUnknownSliceWrite(const ir::SimDesign& design, StateBuffer& state,
                                               SignalId sig, const Logic4& idx_val,
                                               const Logic4& rhs, uint32_t slice_width,
                                               bool non_blocking, ProcessId driver,
                                               uint32_t clip_lo, uint32_t clip_hi,
                                               int64_t slice_base) {
  const XPropMode mode = ActiveXPropMode(driver);
  if (mode == XPropMode::kOff || slice_width == 0u || !sig.IsValid() ||
      sig.Index() >= design.signals.size()) {
    return;
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  const uint32_t eff_lo = std::min<uint32_t>(clip_lo, meta.width);
  const uint32_t eff_hi = std::min<uint32_t>(clip_hi, meta.width);
  if (eff_lo >= eff_hi) {
    return;
  }
  const auto ov_cur = ReadXPropOverlaySig(sig);
  const Logic4 cur = ov_cur.has_value()
                         ? *ov_cur
                         : state.ReadDriven(sig).value_or(Logic4::AllX(meta.width, meta.is_signed));
  const Logic4 sized_rhs = rhs.Resize(slice_width, false);
  Logic4 updated = cur;
  Logic4 mask = Logic4::Zero(meta.width, false);
  bool any_hit = false;

  const int64_t min_abs = static_cast<int64_t>(eff_lo) - static_cast<int64_t>(slice_width) + 1;
  const int64_t max_abs = static_cast<int64_t>(eff_hi) - 1;
  for (int64_t abs_lsb = min_abs; abs_lsb <= max_abs; ++abs_lsb) {
    if (!MatchesKnownBits(idx_val, SubI64Wrap(abs_lsb, slice_base))) {
      continue;
    }
    for (uint32_t b = 0; b < slice_width; ++b) {
      const int64_t dst = abs_lsb + static_cast<int64_t>(b);
      if (dst < static_cast<int64_t>(eff_lo) || dst >= static_cast<int64_t>(eff_hi)) {
        continue;
      }
      any_hit = true;
      const auto db = static_cast<uint32_t>(dst);
      mask.SetBit(db, Bit4::kOne);
      updated.SetBit(db, (mode == XPropMode::kXMerge)
                             ? Bit4::kX
                             : MergeTMergeBit(updated.Bit(db), sized_rhs.Bit(b)));
    }
  }
  if (!any_hit) {
    return;
  }
  ++xprop_merges;
  if (xprop_overlay_ != nullptr) {
    if (!meta.four_state) {
      updated = updated.ToTwoState();
    }
    auto& tbl = non_blocking ? xprop_overlay_->sig_nba : xprop_overlay_->sig_blocking;
    auto& order = non_blocking ? xprop_overlay_->sig_nba_order : xprop_overlay_->sig_blocking_order;
    auto it = tbl.find(sig.raw);
    if (it == tbl.end()) {
      order.push_back(sig.raw);
      tbl.emplace(sig.raw, XPropOverlay::Entry{.value = std::move(updated), .written_mask = mask});
    } else {
      it->second.value = std::move(updated);
      it->second.written_mask = xprop_detail::OrMask(it->second.written_mask, mask);
    }
    return;
  }
  if (non_blocking) {
    const bool is_reactive =
        driver.IsValid() && driver.Index() < procs.size() && procs[driver.Index()].is_reactive;
    auto& sig_q = is_reactive ? re_nba_signal_queue : nba_signal_queue;
    sig_q.push_back(NbaSignalWrite{
        .sig = sig,
        .slice_lsb = std::nullopt,
        .slice_width = 0,
        .value = std::move(updated),
        .driver = driver,
    });
  } else {
    CommitSignalWrite(design, state, sig, updated, driver);
  }
}

void Kernel::Impl::ApplyXPropUnknownLocalSliceWrite(const ir::LocalLval& lv, const Logic4& idx_val,
                                                    const Logic4& rhs, uint32_t slice_width,
                                                    std::vector<Logic4>& locals, uint32_t clip_lo,
                                                    uint32_t clip_hi, int64_t slice_base) {
  const XPropMode mode = ActiveXPropMode(current_proc_);
  if (mode == XPropMode::kOff || slice_width == 0u || lv.slot >= locals.size()) {
    return;
  }
  const Logic4 cur = ReadLocalSlot(lv.slot, locals);
  const uint32_t eff_lo = std::min<uint32_t>(clip_lo, cur.Width());
  const uint32_t eff_hi = std::min<uint32_t>(clip_hi, cur.Width());
  if (eff_lo >= eff_hi) {
    return;
  }
  const Logic4 sized_rhs = rhs.Resize(slice_width, false);
  Logic4 updated = cur;
  bool any_hit = false;
  const int64_t min_abs = static_cast<int64_t>(eff_lo) - static_cast<int64_t>(slice_width) + 1;
  const int64_t max_abs = static_cast<int64_t>(eff_hi) - 1;
  for (int64_t abs_lsb = min_abs; abs_lsb <= max_abs; ++abs_lsb) {
    if (!MatchesKnownBits(idx_val, SubI64Wrap(abs_lsb, slice_base))) {
      continue;
    }
    for (uint32_t b = 0; b < slice_width; ++b) {
      const int64_t dst = abs_lsb + static_cast<int64_t>(b);
      if (dst < static_cast<int64_t>(eff_lo) || dst >= static_cast<int64_t>(eff_hi)) {
        continue;
      }
      any_hit = true;
      const auto db = static_cast<uint32_t>(dst);
      updated.SetBit(db, (mode == XPropMode::kXMerge)
                             ? Bit4::kX
                             : MergeTMergeBit(updated.Bit(db), sized_rhs.Bit(b)));
    }
  }
  if (!any_hit) {
    return;
  }
  ++xprop_merges;
  if (!lv.four_state) {
    updated = updated.ToTwoState();
  }
  if (xprop_overlay_ != nullptr) {
    locals[lv.slot] = std::move(updated);
    RecordXPropOverlayLocalWrite(lv.slot, cur.Width(), std::nullopt, 0u);
  } else {
    Logic4& dst = MutLocalSlot(lv.slot, locals);
    dst = updated;
    if (&dst != &locals[lv.slot]) {
      locals[lv.slot] = std::move(updated);
    }
  }
}

void Kernel::Impl::ApplyXPropUnknownArrayWrite(
    const ir::SimDesign& design, StateBuffer& state, const ir::ArrayLval& target, const Logic4& rhs,
    std::optional<int64_t> slice_lsb, uint32_t slice_width,
    const std::optional<Logic4>& unknown_slice_idx, const std::vector<Logic4>& locals, uint64_t now,
    bool non_blocking, ProcessId driver, uint32_t clip_lo, uint32_t clip_hi, int64_t slice_base) {
  const XPropMode mode = ActiveXPropMode(driver);
  if (mode == XPropMode::kOff || !target.array.IsValid() ||
      target.array.Index() >= design.arrays.size()) {
    return;
  }
  const ir::SimArray& arr = design.arrays[target.array.Index()];
  if (target.indices.size() != arr.dims.size() || arr.total_elems == 0u ||
      arr.total_elems > 65536u) {
    return;
  }

  std::vector<std::vector<uint32_t>> dim_reachable(arr.dims.size());
  for (size_t d = 0; d < arr.dims.size(); ++d) {
    const EvalVal iv = EvalExpr(design, state, *target.indices[d], locals, now, 0);
    const ir::ArrayDimInfo& di = arr.dims[d];
    if (iv.logic.IsKnown()) {
      const auto idx_i64 =
          static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
      if (const auto norm = arr.NormalizeIndex(d, idx_i64); norm.has_value()) {
        dim_reachable[d].push_back(*norm);
      } else {
        return;
      }
    } else {
      const int64_t step = (di.left <= di.right) ? 1 : -1;
      for (uint32_t off = 0; off < di.count; ++off) {
        const int64_t sv_idx =
            AddI64Wrap(static_cast<int64_t>(di.left), static_cast<int64_t>(off) * step);
        if (MatchesKnownBits(iv.logic, sv_idx)) {
          dim_reachable[d].push_back(off);
        }
      }
      if (dim_reachable[d].empty()) {
        return;
      }
    }
  }

  std::vector<uint32_t> linear_targets{0u};
  for (size_t d = 0; d < arr.dims.size(); ++d) {
    std::vector<uint32_t> next;
    next.reserve(linear_targets.size() * dim_reachable[d].size());
    for (uint32_t pref : linear_targets) {
      for (uint32_t off : dim_reachable[d]) {
        next.push_back(pref * arr.dims[d].count + off);
      }
    }
    linear_targets = std::move(next);
  }
  if (linear_targets.empty()) {
    return;
  }

  ++xprop_merges;
  const bool is_reactive =
      driver.IsValid() && driver.Index() < procs.size() && procs[driver.Index()].is_reactive;
  auto& arr_q = is_reactive ? re_nba_array_queue : nba_array_queue;

  for (uint32_t lin : linear_targets) {
    const auto ov_old = ReadXPropOverlayArr(target.array, lin);
    const Logic4 old_val = ov_old.has_value()
                               ? *ov_old
                               : state.ReadArrayElem(target.array, lin)
                                     .value_or(Logic4::AllX(arr.elem_width, arr.elem_signed));
    Logic4 updated = old_val;
    const uint32_t eff_lo = std::min<uint32_t>(clip_lo, arr.elem_width);
    const uint32_t eff_hi = std::min<uint32_t>(clip_hi, arr.elem_width);
    if (unknown_slice_idx.has_value()) {
      if (slice_width > 0u && eff_lo < eff_hi) {
        const Logic4 sized_rhs = rhs.Resize(slice_width, false);
        const int64_t min_abs =
            static_cast<int64_t>(eff_lo) - static_cast<int64_t>(slice_width) + 1;
        const int64_t max_abs = static_cast<int64_t>(eff_hi) - 1;
        for (int64_t abs_lsb = min_abs; abs_lsb <= max_abs; ++abs_lsb) {
          if (!MatchesKnownBits(*unknown_slice_idx, SubI64Wrap(abs_lsb, slice_base))) {
            continue;
          }
          for (uint32_t b = 0; b < slice_width; ++b) {
            const int64_t dst = abs_lsb + static_cast<int64_t>(b);
            if (dst >= static_cast<int64_t>(eff_lo) && dst < static_cast<int64_t>(eff_hi)) {
              const auto db = static_cast<uint32_t>(dst);
              updated.SetBit(db, (mode == XPropMode::kXMerge)
                                     ? Bit4::kX
                                     : MergeTMergeBit(updated.Bit(db), sized_rhs.Bit(b)));
            }
          }
        }
      }
    } else if (slice_lsb.has_value()) {
      if (const auto cl = ClipSliceWrite(*slice_lsb, slice_width, static_cast<int64_t>(eff_lo),
                                         static_cast<int64_t>(eff_hi));
          cl.has_value()) {
        if (mode == XPropMode::kXMerge) {
          updated = old_val;
          for (uint32_t b = 0; b < cl->write_width; ++b) {
            updated.SetBit(cl->dst_bit_offset + b, Bit4::kX);
          }
        } else {
          const Logic4 after =
              ApplySliceWrite(old_val, rhs, *slice_lsb, slice_width, static_cast<int64_t>(eff_lo),
                              static_cast<int64_t>(eff_hi));
          updated = MergeTMergeLogic4(old_val, after);
        }
      }
    } else {
      const Logic4 sized_rhs = ResizeForAssign(rhs, arr.elem_width, arr.elem_signed);
      updated = (mode == XPropMode::kXMerge) ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                             : MergeTMergeLogic4(old_val, sized_rhs);
    }

    if (xprop_overlay_ != nullptr) {
      RecordXPropOverlayArrWrite(design, state, target.array, lin, updated, std::nullopt, 0u,
                                 non_blocking);
    } else if (non_blocking) {
      arr_q.push_back(NbaArrayWrite{
          .arr = target.array,
          .linear_idx = lin,
          .slice_lsb = std::nullopt,
          .slice_width = 0,
          .value = std::move(updated),
      });
    } else {
      CommitArrayWrite(state, target.array, lin, updated);
    }
  }
}

}  // namespace svpp::sim
