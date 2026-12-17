// =============================================================================
// svpp_sim/src/kernel_xprop.cpp — X-Prop Runtime Init, Overlay, If/Loop/Edge
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "kernel_xprop_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

uint64_t PackArrKey(ArrayId arr, uint32_t linear_idx) noexcept {
  return (static_cast<uint64_t>(arr.Index()) << 32u) | static_cast<uint64_t>(linear_idx);
}

bool MatchGlobText(std::string_view pat, std::string_view text) noexcept {
  size_t pi = 0;
  size_t ti = 0;
  size_t star_pi = std::string_view::npos;
  size_t star_ti = 0;
  while (ti < text.size()) {
    if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_pi = pi++;
      star_ti = ti;
    } else if (star_pi != std::string_view::npos) {
      pi = star_pi + 1u;
      ti = ++star_ti;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') {
    ++pi;
  }
  return pi == pat.size();
}

bool MatchScopeOrDescendant(std::string_view pat, std::string_view full_path) noexcept {
  if (MatchGlobText(pat, full_path)) {
    return true;
  }
  if (full_path.size() > pat.size() && full_path.starts_with(pat) && full_path[pat.size()] == '.') {
    return true;
  }
  return false;
}

Logic4 MergeArmValues(const Logic4& base_val, const std::vector<Logic4>& arm_vals,
                      const Logic4& any_written_mask, XPropMode mode, uint32_t width,
                      bool is_signed) {
  Logic4 out = base_val.Resize(width, is_signed);
  if (mode == XPropMode::kXMerge) {
    for (uint32_t b = 0; b < width; ++b) {
      if (b < any_written_mask.Width() && any_written_mask.Bit(b) == Bit4::kOne) {
        out.SetBit(b, Bit4::kX);
      }
    }
    return out;
  }
  if (arm_vals.empty()) {
    return out;
  }
  for (uint32_t b = 0; b < width; ++b) {
    if (b >= any_written_mask.Width() || any_written_mask.Bit(b) != Bit4::kOne) {
      continue;
    }
    Bit4 acc = (b < arm_vals[0].Width()) ? arm_vals[0].Bit(b) : Bit4::kZero;
    if (acc == Bit4::kZ) {
      acc = Bit4::kX;
    }
    for (size_t k = 1u; k < arm_vals.size(); ++k) {
      const Bit4 bk = (b < arm_vals[k].Width()) ? arm_vals[k].Bit(b) : Bit4::kZero;
      acc = MergeTMergeBit(acc, bk);
    }
    out.SetBit(b, acc);
  }
  return out;
}

}  // namespace

namespace xprop_detail {

bool IsUnknownCond(const Logic4& v) noexcept {
  return !v.IsTrue() && !v.IsKnown();
}

Logic4 MakeSliceMask(uint32_t total_width, std::optional<int64_t> slice_lsb, uint32_t slice_width) {
  if (!slice_lsb.has_value()) {
    return FillBits(total_width, Bit4::kOne, false);
  }
  Logic4 mask = Logic4::Zero(total_width, false);
  for (uint32_t i = 0; i < slice_width; ++i) {
    const int64_t dst = *slice_lsb + static_cast<int64_t>(i);
    if (dst >= 0 && std::cmp_less(dst, total_width)) {
      mask.SetBit(static_cast<uint32_t>(dst), Bit4::kOne);
    }
  }
  return mask;
}

Logic4 OrMask(const Logic4& a, const Logic4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  Logic4 out(w, false);
  for (uint32_t i = 0; i < w; ++i) {
    const bool ba = (i < a.Width()) && (a.Bit(i) == Bit4::kOne);
    const bool bb = (i < b.Width()) && (b.Bit(i) == Bit4::kOne);
    out.SetBit(i, (ba || bb) ? Bit4::kOne : Bit4::kZero);
  }
  return out;
}

bool IsStmtXPropMergeable(const ir::IrStmt* stmt, uint32_t depth) noexcept {
  if (stmt == nullptr) {
    return true;
  }
  if (depth > 64u) {
    return false;
  }
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          return node.intra_delay == nullptr && node.intra_cycle_delay == nullptr;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (!IsStmtXPropMergeable(s.get(), depth + 1u)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          return IsStmtXPropMergeable(node.then_branch.get(), depth + 1u) &&
                 IsStmtXPropMergeable(node.else_branch.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& it : node.items) {
            if (!IsStmtXPropMergeable(it.body.get(), depth + 1u)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& s : node.init) {
            if (!IsStmtXPropMergeable(s.get(), depth + 1u)) {
              return false;
            }
          }
          for (const ir::IrStmtPtr& s : node.step) {
            if (!IsStmtXPropMergeable(s.get(), depth + 1u)) {
              return false;
            }
          }
          return IsStmtXPropMergeable(node.body.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt>) {
          return IsStmtXPropMergeable(node.body.get(), depth + 1u);
        } else {
          return false;
        }
      },
      stmt->node);
}

}  // namespace xprop_detail

void Kernel::Impl::MergeXPropOverlaysAndCommit(const ir::SimDesign& design, StateBuffer& state,
                                               ProcessId pid, XPropMode mode,
                                               const std::vector<XPropOverlay>& arm_ovs,
                                               const std::vector<std::vector<Logic4>>& arm_locals,
                                               std::vector<Logic4>& target_locals, uint64_t now) {
  (void)now;
  const bool is_reactive =
      pid.IsValid() && pid.Index() < procs.size() && procs[pid.Index()].is_reactive;

  // 1. Blocking signal writes.
  std::vector<uint32_t> blk_sigs;
  std::unordered_set<uint32_t> seen_blk_sigs;
  for (const auto& ov : arm_ovs) {
    for (uint32_t sraw : ov.sig_blocking_order) {
      if (seen_blk_sigs.insert(sraw).second) {
        blk_sigs.push_back(sraw);
      }
    }
  }
  for (uint32_t sraw : blk_sigs) {
    const SignalId sid(sraw);
    const ir::SimSignal& meta = design.signals[sid.Index()];
    const auto ov_base = ReadXPropOverlaySig(sid);
    const Logic4 base =
        ov_base.has_value()
            ? *ov_base
            : state.ReadDriven(sid).value_or(Logic4::AllX(meta.width, meta.is_signed));
    Logic4 any_mask = Logic4::Zero(meta.width, false);
    std::vector<Logic4> vals;
    vals.reserve(arm_ovs.size());
    for (const auto& ov : arm_ovs) {
      if (const auto it = ov.sig_blocking.find(sraw); it != ov.sig_blocking.end()) {
        vals.push_back(it->second.value);
        any_mask = xprop_detail::OrMask(any_mask, it->second.written_mask);
      } else {
        vals.push_back(base);
      }
    }
    const Logic4 merged = MergeArmValues(base, vals, any_mask, mode, meta.width, meta.is_signed);
    if (xprop_overlay_ != nullptr) {
      auto& dst_tbl = xprop_overlay_->sig_blocking;
      auto it = dst_tbl.find(sraw);
      if (it == dst_tbl.end()) {
        xprop_overlay_->sig_blocking_order.push_back(sraw);
        dst_tbl.emplace(sraw, XPropOverlay::Entry{.value = merged, .written_mask = any_mask});
      } else {
        it->second.value = merged;
        it->second.written_mask = xprop_detail::OrMask(it->second.written_mask, any_mask);
      }
    } else {
      CommitSignalWrite(design, state, sid, merged, pid);
    }
  }

  // 2. NBA signal writes.
  std::vector<uint32_t> nba_sigs;
  std::unordered_set<uint32_t> seen_nba_sigs;
  for (const auto& ov : arm_ovs) {
    for (uint32_t sraw : ov.sig_nba_order) {
      if (seen_nba_sigs.insert(sraw).second) {
        nba_sigs.push_back(sraw);
      }
    }
  }
  auto& sig_q = is_reactive ? re_nba_signal_queue : nba_signal_queue;
  for (uint32_t sraw : nba_sigs) {
    const SignalId sid(sraw);
    const ir::SimSignal& meta = design.signals[sid.Index()];
    Logic4 base = state.ReadDriven(sid).value_or(Logic4::AllX(meta.width, meta.is_signed));
    for (const XPropOverlay* p = xprop_overlay_; p != nullptr; p = p->parent) {
      if (const auto pit = p->sig_nba.find(sraw); pit != p->sig_nba.end()) {
        base = pit->second.value;
        break;
      }
    }
    Logic4 any_mask = Logic4::Zero(meta.width, false);
    std::vector<Logic4> vals;
    vals.reserve(arm_ovs.size());
    for (const auto& ov : arm_ovs) {
      if (const auto it = ov.sig_nba.find(sraw); it != ov.sig_nba.end()) {
        vals.push_back(it->second.value);
        any_mask = xprop_detail::OrMask(any_mask, it->second.written_mask);
      } else {
        vals.push_back(base);
      }
    }
    const Logic4 merged = MergeArmValues(base, vals, any_mask, mode, meta.width, meta.is_signed);
    if (xprop_overlay_ != nullptr) {
      auto& dst_tbl = xprop_overlay_->sig_nba;
      auto it = dst_tbl.find(sraw);
      if (it == dst_tbl.end()) {
        xprop_overlay_->sig_nba_order.push_back(sraw);
        dst_tbl.emplace(sraw, XPropOverlay::Entry{.value = merged, .written_mask = any_mask});
      } else {
        it->second.value = merged;
        it->second.written_mask = xprop_detail::OrMask(it->second.written_mask, any_mask);
      }
    } else {
      sig_q.push_back(NbaSignalWrite{
          .sig = sid,
          .slice_lsb = std::nullopt,
          .slice_width = 0,
          .value = merged,
          .driver = pid,
      });
    }
  }

  // 3. Blocking array writes.
  std::vector<uint64_t> blk_arrs;
  std::unordered_set<uint64_t> seen_blk_arrs;
  for (const auto& ov : arm_ovs) {
    for (uint64_t key : ov.arr_blocking_order) {
      if (seen_blk_arrs.insert(key).second) {
        blk_arrs.push_back(key);
      }
    }
  }
  for (uint64_t key : blk_arrs) {
    const ArrayId aid(static_cast<uint32_t>(key >> 32u));
    const auto lin = static_cast<uint32_t>(key & 0xFFFF'FFFFULL);
    const ir::SimArray& am = design.arrays[aid.Index()];
    const auto ov_base = ReadXPropOverlayArr(aid, lin);
    const Logic4 base =
        ov_base.has_value()
            ? *ov_base
            : state.ReadArrayElem(aid, lin).value_or(Logic4::AllX(am.elem_width, am.elem_signed));
    Logic4 any_mask = Logic4::Zero(am.elem_width, false);
    std::vector<Logic4> vals;
    vals.reserve(arm_ovs.size());
    for (const auto& ov : arm_ovs) {
      if (const auto it = ov.arr_blocking.find(key); it != ov.arr_blocking.end()) {
        vals.push_back(it->second.value);
        any_mask = xprop_detail::OrMask(any_mask, it->second.written_mask);
      } else {
        vals.push_back(base);
      }
    }
    const Logic4 merged = MergeArmValues(base, vals, any_mask, mode, am.elem_width, am.elem_signed);
    if (xprop_overlay_ != nullptr) {
      auto& dst_tbl = xprop_overlay_->arr_blocking;
      auto it = dst_tbl.find(key);
      if (it == dst_tbl.end()) {
        xprop_overlay_->arr_blocking_order.push_back(key);
        dst_tbl.emplace(key, XPropOverlay::Entry{.value = merged, .written_mask = any_mask});
      } else {
        it->second.value = merged;
        it->second.written_mask = xprop_detail::OrMask(it->second.written_mask, any_mask);
      }
    } else {
      CommitArrayWrite(state, aid, lin, merged);
    }
  }

  // 4. NBA array writes.
  std::vector<uint64_t> nba_arrs;
  std::unordered_set<uint64_t> seen_nba_arrs;
  for (const auto& ov : arm_ovs) {
    for (uint64_t key : ov.arr_nba_order) {
      if (seen_nba_arrs.insert(key).second) {
        nba_arrs.push_back(key);
      }
    }
  }
  auto& arr_q = is_reactive ? re_nba_array_queue : nba_array_queue;
  for (uint64_t key : nba_arrs) {
    const ArrayId aid(static_cast<uint32_t>(key >> 32u));
    const auto lin = static_cast<uint32_t>(key & 0xFFFF'FFFFULL);
    const ir::SimArray& am = design.arrays[aid.Index()];
    Logic4 base =
        state.ReadArrayElem(aid, lin).value_or(Logic4::AllX(am.elem_width, am.elem_signed));
    for (const XPropOverlay* p = xprop_overlay_; p != nullptr; p = p->parent) {
      if (const auto pit = p->arr_nba.find(key); pit != p->arr_nba.end()) {
        base = pit->second.value;
        break;
      }
    }
    Logic4 any_mask = Logic4::Zero(am.elem_width, false);
    std::vector<Logic4> vals;
    vals.reserve(arm_ovs.size());
    for (const auto& ov : arm_ovs) {
      if (const auto it = ov.arr_nba.find(key); it != ov.arr_nba.end()) {
        vals.push_back(it->second.value);
        any_mask = xprop_detail::OrMask(any_mask, it->second.written_mask);
      } else {
        vals.push_back(base);
      }
    }
    const Logic4 merged = MergeArmValues(base, vals, any_mask, mode, am.elem_width, am.elem_signed);
    if (xprop_overlay_ != nullptr) {
      auto& dst_tbl = xprop_overlay_->arr_nba;
      auto it = dst_tbl.find(key);
      if (it == dst_tbl.end()) {
        xprop_overlay_->arr_nba_order.push_back(key);
        dst_tbl.emplace(key, XPropOverlay::Entry{.value = merged, .written_mask = any_mask});
      } else {
        it->second.value = merged;
        it->second.written_mask = xprop_detail::OrMask(it->second.written_mask, any_mask);
      }
    } else {
      arr_q.push_back(NbaArrayWrite{
          .arr = aid,
          .linear_idx = lin,
          .slice_lsb = std::nullopt,
          .slice_width = 0,
          .value = merged,
      });
    }
  }

  // 5. Local variable writes.
  std::unordered_set<uint32_t> touched_locals;
  for (const auto& ov : arm_ovs) {
    for (const auto& [slot, _] : ov.local_written_mask) {
      touched_locals.insert(slot);
    }
  }
  for (uint32_t slot : touched_locals) {
    if (slot >= target_locals.size()) {
      continue;
    }
    const Logic4& base = ReadLocalSlot(slot, target_locals);
    const uint32_t w = base.Width();
    const bool sg = base.IsSigned();
    Logic4 any_mask = Logic4::Zero(w, false);
    std::vector<Logic4> vals;
    vals.reserve(arm_locals.size());
    for (size_t k = 0; k < arm_locals.size(); ++k) {
      vals.push_back(arm_locals[k][slot]);
      if (const auto mit = arm_ovs[k].local_written_mask.find(slot);
          mit != arm_ovs[k].local_written_mask.end()) {
        any_mask = xprop_detail::OrMask(any_mask, mit->second);
      }
    }
    Logic4 merged = MergeArmValues(base, vals, any_mask, mode, w, sg);
    if (current_local_metas_ != nullptr && slot < current_local_metas_->size() &&
        !(*current_local_metas_)[slot].four_state) {
      merged = merged.ToTwoState();
    }
    if (xprop_overlay_ != nullptr) {
      target_locals[slot] = std::move(merged);
      RecordXPropOverlayLocalWrite(slot, w, std::nullopt, 0u);
    } else {
      Logic4& dst = MutLocalSlot(slot, target_locals);
      dst = merged;
      if (&dst != &target_locals[slot]) {
        target_locals[slot] = std::move(merged);
      }
    }
  }
}

void Kernel::Impl::InitXPropRuntime(const ir::SimDesign& design) {
  proc_xprop_enabled.assign(design.processes.size(), 0u);
  xprop_warned_2state_sigs.assign(design.signals.size(), 0u);
  xprop_warned_2state_arrs.assign(design.arrays.size(), 0u);
  if (owner_kernel_ == nullptr) {
    return;
  }
  const XPropOptions& xopt = owner_kernel_->options_.xprop;
  if (xopt.mode == XPropMode::kOff && !xopt.warn_two_state) {
    return;
  }
  const bool has_includes = !xopt.scopes.empty() || !xopt.modules.empty();

  auto scope_matches_exclude = [&](ScopeId sid) -> bool {
    if (xopt.exclude.empty()) {
      return false;
    }
    ScopeId cur = sid;
    for (uint32_t guard = 0; guard < 64u && cur.IsValid() && cur.Index() < design.scopes.size();
         ++guard) {
      const ir::SimScope& sc = design.scopes[cur.Index()];
      for (const std::string& pat : xopt.exclude) {
        if (MatchScopeOrDescendant(pat, sc.full_path) || MatchGlobText(pat, sc.module_name)) {
          return true;
        }
      }
      cur = sc.parent;
    }
    return false;
  };

  auto scope_matches_include = [&](ScopeId sid) -> bool {
    if (!sid.IsValid() || sid.Index() >= design.scopes.size()) {
      return !has_includes;
    }
    const ir::SimScope& leaf = design.scopes[sid.Index()];
    if (!has_includes) {
      return !leaf.is_program;
    }
    ScopeId cur = sid;
    for (uint32_t guard = 0; guard < 64u && cur.IsValid() && cur.Index() < design.scopes.size();
         ++guard) {
      const ir::SimScope& sc = design.scopes[cur.Index()];
      for (const std::string& pat : xopt.scopes) {
        if (MatchScopeOrDescendant(pat, sc.full_path)) {
          return true;
        }
      }
      for (const std::string& mpat : xopt.modules) {
        if (MatchGlobText(mpat, sc.module_name)) {
          return true;
        }
      }
      cur = sc.parent;
    }
    return false;
  };

  for (size_t i = 0; i < design.processes.size(); ++i) {
    const ir::SimProcess& proc = design.processes[i];
    if (proc.kind == ir::SimProcessKind::kFinal) {
      continue;
    }
    if (scope_matches_include(proc.scope) && !scope_matches_exclude(proc.scope)) {
      proc_xprop_enabled[i] = 1u;
    }
  }
}

bool Kernel::Impl::IsXPropEnabled(ProcessId pid) const noexcept {
  if (owner_kernel_ == nullptr || owner_kernel_->options_.xprop.mode == XPropMode::kOff) {
    return false;
  }
  if (!pid.IsValid()) {
    return false;
  }
  if (pid.Index() < proc_xprop_enabled.size()) {
    return proc_xprop_enabled[pid.Index()] != 0u;
  }
  ProcessId cur = pid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    if (cur.Index() < proc_xprop_enabled.size()) {
      return proc_xprop_enabled[cur.Index()] != 0u;
    }
    if (cur.Index() >= procs.size()) {
      break;
    }
    cur = procs[cur.Index()].parent_proc;
  }
  return false;
}

XPropMode Kernel::Impl::ActiveXPropMode(ProcessId pid) const noexcept {
  if (!IsXPropEnabled(pid)) {
    return XPropMode::kOff;
  }
  return owner_kernel_->options_.xprop.mode;
}

bool Kernel::Impl::IsXPropClockEnabled(ProcessId pid) const noexcept {
  return IsXPropEnabled(pid) && owner_kernel_ != nullptr &&
         owner_kernel_->options_.xprop.clock_edges;
}

std::optional<Logic4> Kernel::Impl::ReadXPropOverlaySig(SignalId sig) const {
  for (const XPropOverlay* ov = xprop_overlay_; ov != nullptr; ov = ov->parent) {
    if (const auto it = ov->sig_blocking.find(sig.raw); it != ov->sig_blocking.end()) {
      return it->second.value;
    }
  }
  return std::nullopt;
}

std::optional<Logic4> Kernel::Impl::ReadXPropOverlayArr(ArrayId arr, uint32_t linear_idx) const {
  const uint64_t key = PackArrKey(arr, linear_idx);
  for (const XPropOverlay* ov = xprop_overlay_; ov != nullptr; ov = ov->parent) {
    if (const auto it = ov->arr_blocking.find(key); it != ov->arr_blocking.end()) {
      return it->second.value;
    }
  }
  return std::nullopt;
}

void Kernel::Impl::RecordXPropOverlaySigWrite(const ir::SimDesign& design, const StateBuffer& state,
                                              SignalId sig, const Logic4& val,
                                              std::optional<int64_t> slice_lsb,
                                              uint32_t slice_width, bool non_blocking) {
  if (xprop_overlay_ == nullptr || !sig.IsValid() || sig.Index() >= design.signals.size()) {
    return;
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  auto& tbl = non_blocking ? xprop_overlay_->sig_nba : xprop_overlay_->sig_blocking;
  auto& order = non_blocking ? xprop_overlay_->sig_nba_order : xprop_overlay_->sig_blocking_order;

  auto it = tbl.find(sig.raw);
  if (it == tbl.end()) {
    Logic4 base = Logic4::AllX(meta.width, meta.is_signed);
    if (non_blocking) {
      bool found = false;
      for (const XPropOverlay* p = xprop_overlay_->parent; p != nullptr; p = p->parent) {
        if (const auto pit = p->sig_nba.find(sig.raw); pit != p->sig_nba.end()) {
          base = pit->second.value;
          found = true;
          break;
        }
      }
      if (!found) {
        base = state.ReadDriven(sig).value_or(Logic4::AllX(meta.width, meta.is_signed));
      }
    } else {
      const auto ov_prev = ReadXPropOverlaySig(sig);
      base = ov_prev.has_value()
                 ? *ov_prev
                 : state.ReadDriven(sig).value_or(Logic4::AllX(meta.width, meta.is_signed));
    }
    order.push_back(sig.raw);
    it = tbl.emplace(sig.raw, XPropOverlay::Entry{.value = std::move(base),
                                                  .written_mask = Logic4::Zero(meta.width, false)})
             .first;
  }
  if (!slice_lsb.has_value()) {
    Logic4 sized = ResizeForAssign(val, meta.width, meta.is_signed);
    if (!meta.four_state) {
      sized = sized.ToTwoState();
    }
    it->second.value = std::move(sized);
    it->second.written_mask = FillBits(meta.width, Bit4::kOne, false);
  } else {
    Logic4 updated = ApplySliceWrite(it->second.value, val, *slice_lsb, slice_width);
    if (!meta.four_state) {
      updated = updated.ToTwoState();
    }
    it->second.value = std::move(updated);
    it->second.written_mask = xprop_detail::OrMask(
        it->second.written_mask, xprop_detail::MakeSliceMask(meta.width, slice_lsb, slice_width));
  }
}

void Kernel::Impl::RecordXPropOverlayArrWrite(const ir::SimDesign& design, const StateBuffer& state,
                                              ArrayId arr, uint32_t linear_idx, const Logic4& val,
                                              std::optional<int64_t> slice_lsb,
                                              uint32_t slice_width, bool non_blocking) {
  if (xprop_overlay_ == nullptr || !arr.IsValid() || arr.Index() >= design.arrays.size()) {
    return;
  }
  const ir::SimArray& am = design.arrays[arr.Index()];
  const uint64_t key = PackArrKey(arr, linear_idx);
  auto& tbl = non_blocking ? xprop_overlay_->arr_nba : xprop_overlay_->arr_blocking;
  auto& order = non_blocking ? xprop_overlay_->arr_nba_order : xprop_overlay_->arr_blocking_order;

  auto it = tbl.find(key);
  if (it == tbl.end()) {
    Logic4 base = Logic4::AllX(am.elem_width, am.elem_signed);
    if (non_blocking) {
      bool found = false;
      for (const XPropOverlay* p = xprop_overlay_->parent; p != nullptr; p = p->parent) {
        if (const auto pit = p->arr_nba.find(key); pit != p->arr_nba.end()) {
          base = pit->second.value;
          found = true;
          break;
        }
      }
      if (!found) {
        base = state.ReadArrayElem(arr, linear_idx)
                   .value_or(Logic4::AllX(am.elem_width, am.elem_signed));
      }
    } else {
      const auto ov_prev = ReadXPropOverlayArr(arr, linear_idx);
      base = ov_prev.has_value() ? *ov_prev
                                 : state.ReadArrayElem(arr, linear_idx)
                                       .value_or(Logic4::AllX(am.elem_width, am.elem_signed));
    }
    order.push_back(key);
    it = tbl.emplace(key, XPropOverlay::Entry{.value = std::move(base),
                                              .written_mask = Logic4::Zero(am.elem_width, false)})
             .first;
  }
  if (!slice_lsb.has_value()) {
    Logic4 sized = ResizeForAssign(val, am.elem_width, am.elem_signed);
    if (!am.elem_four_state) {
      sized = sized.ToTwoState();
    }
    it->second.value = std::move(sized);
    it->second.written_mask = FillBits(am.elem_width, Bit4::kOne, false);
  } else {
    Logic4 updated = ApplySliceWrite(it->second.value, val, *slice_lsb, slice_width);
    if (!am.elem_four_state) {
      updated = updated.ToTwoState();
    }
    it->second.value = std::move(updated);
    it->second.written_mask =
        xprop_detail::OrMask(it->second.written_mask,
                             xprop_detail::MakeSliceMask(am.elem_width, slice_lsb, slice_width));
  }
}

void Kernel::Impl::RecordXPropOverlayLocalWrite(uint32_t slot, uint32_t width,
                                                std::optional<int64_t> slice_lsb,
                                                uint32_t slice_width) {
  if (xprop_overlay_ == nullptr) {
    return;
  }
  const Logic4 sm = xprop_detail::MakeSliceMask(width, slice_lsb, slice_width);
  auto it = xprop_overlay_->local_written_mask.find(slot);
  if (it == xprop_overlay_->local_written_mask.end()) {
    xprop_overlay_->local_written_mask.emplace(slot, sm);
  } else {
    it->second = xprop_detail::OrMask(it->second, sm);
  }
}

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

  arm_ovs[1].parent = saved_ov;
  xprop_overlay_ = &arm_ovs[1];
  EvalXPropSpeculativeStmt(design, state, pid, node.else_branch.get(), arm_locals[1], now,
                           spec_iters);

  xprop_overlay_ = saved_ov;
  current_shared_cells_ = saved_shared;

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
  if (step != nullptr) {
    for (const ir::IrStmtPtr& st : *step) {
      EvalXPropSpeculativeStmt(design, state, pid, st.get(), arm_locals[1], now, spec_iters);
    }
  }

  xprop_overlay_ = saved_ov;
  current_shared_cells_ = saved_shared;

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

}  // namespace svpp::sim
