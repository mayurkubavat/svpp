// =============================================================================
// kernel_debug_force.cpp — Force/Release Runtime & Kernel Stepping/PRNG Facade
// =============================================================================

/// @file kernel_debug_force.cpp
/// @brief Implements IEEE 1800-2023 §10.6.2 procedural/external `force` and
///        `release` (including bit/part-select forces and dynamic RHS fanout),
///        interactive `Kernel` stepping (`RunFor`, `RunUntil`, `StepTime`,
///        `StepDelta`), plusarg queries, and deterministic SplitMix64 PRNG.

#include <fmt/format.h>

#include <algorithm>
#include <deque>
#include <limits>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"
#include "svpp/sim/debug_control.hpp"

namespace svpp::sim {

Status Kernel::Impl::ApplyForce(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                const Logic4& val, ProcessId driver) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const auto prev = state.ReadEffective(sig);
  const ir::SimSignal& meta = design.signals[sig.Index()];
  Logic4 sized = val.Resize(meta.width, meta.is_signed);
  if (!meta.four_state) {
    sized = sized.ToTwoState();
  }
  SVPP_ASSIGN_OR_RETURN(const bool changed, state.Force(sig, sized));
  if (changed && prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      OnSignalChanged(sig, *prev, *cur, driver);
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplyRelease(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                  ProcessId driver) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const auto prev = state.ReadEffective(sig);
  SVPP_ASSIGN_OR_RETURN(const bool changed, state.Release(sig));

  // IEEE 1800-2023 §10.6.2: on release, re-evaluate continuous drivers (assign / gate / comb)
  // and multi-driver nets so the released signal immediately reflects its active drivers.
  const ir::SimSignal& meta = design.signals[sig.Index()];
  if (meta.backing_net.IsValid() && meta.backing_net.Index() < design.nets.size()) {
    const ir::SimNet& net = design.nets[meta.backing_net.Index()];
    const auto& drv_vals = net_drivers[meta.backing_net.Index()];
    Logic4 resolved;
    if (net.resolution_fn.has_value()) {
      const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
      resolved = ResolveUserNettype(design, state, net, drv_vals, cur_now);
    } else if (net.is_real && !drv_vals.empty()) {
      resolved = drv_vals.back().Resize(net.width, false);
    } else {
      std::vector<Logic4> full_drivers;
      full_drivers.reserve(net.drivers.size());
      for (size_t i = 0; i < net.drivers.size(); ++i) {
        const ir::NetDriverSlot& ds = net.drivers[i];
        if (ds.bit_lsb == 0u && ds.width == net.width) {
          full_drivers.push_back(drv_vals[i]);
        } else {
          Logic4 padded = Logic4::AllZ(net.width, false);
          const Logic4& dv = drv_vals[i];
          for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
            padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
          }
          full_drivers.push_back(std::move(padded));
        }
      }
      resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
    }
    const auto dep_st = state.Deposit(sig, resolved);
    (void)dep_st;
  }

  if (sig.Index() < continuous_writers.size()) {
    for (ProcessId cpid : continuous_writers[sig.Index()]) {
      EnqueueActive(cpid);
    }
  }
  ReapplyProcAssignOnRelease(design, state, sig,
                             owner_kernel_ != nullptr ? owner_kernel_->now_ : 0u);

  if (prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      if (changed || !detail::EvalCaseEq(*prev, *cur, false).IsTrue()) {
        OnSignalChanged(sig, *prev, *cur, driver);
      }
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplyForceSlice(const ir::SimDesign& design, StateBuffer& state, SignalId sig,
                                     uint32_t lsb, uint32_t width, const Logic4& val,
                                     ProcessId driver) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  if (width == 0u || lsb >= meta.width) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "invalid force slice bounds"));
  }
  const uint32_t clamped_w = std::min<uint32_t>(width, meta.width - lsb);
  const auto prev = state.ReadEffective(sig);
  Logic4 sized = val.Resize(clamped_w, false);
  if (!meta.four_state) {
    sized = sized.ToTwoState();
  }
  SVPP_ASSIGN_OR_RETURN(const bool changed, state.ForceSlice(sig, lsb, clamped_w, sized));
  if (changed && prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      OnSignalChanged(sig, *prev, *cur, driver);
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplyReleaseSlice(const ir::SimDesign& design, StateBuffer& state,
                                       SignalId sig, uint32_t lsb, uint32_t width,
                                       ProcessId driver) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid SignalId"));
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  if (width == 0u || lsb >= meta.width) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "invalid release slice bounds"));
  }
  const uint32_t clamped_w = std::min<uint32_t>(width, meta.width - lsb);
  const auto prev = state.ReadEffective(sig);
  SVPP_ASSIGN_OR_RETURN(const bool changed, state.ReleaseSlice(sig, lsb, clamped_w));

  if (meta.backing_net.IsValid() && meta.backing_net.Index() < design.nets.size()) {
    const ir::SimNet& net = design.nets[meta.backing_net.Index()];
    const auto& drv_vals = net_drivers[meta.backing_net.Index()];
    Logic4 resolved;
    if (net.resolution_fn.has_value()) {
      const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
      resolved = ResolveUserNettype(design, state, net, drv_vals, cur_now);
    } else if (net.is_real && !drv_vals.empty()) {
      resolved = drv_vals.back().Resize(net.width, false);
    } else {
      std::vector<Logic4> full_drivers;
      full_drivers.reserve(net.drivers.size());
      for (size_t i = 0; i < net.drivers.size(); ++i) {
        const ir::NetDriverSlot& ds = net.drivers[i];
        if (ds.bit_lsb == 0u && ds.width == net.width) {
          full_drivers.push_back(drv_vals[i]);
        } else {
          Logic4 padded = Logic4::AllZ(net.width, false);
          const Logic4& dv = drv_vals[i];
          for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
            padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
          }
          full_drivers.push_back(std::move(padded));
        }
      }
      resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
    }
    const auto dep_st = state.Deposit(sig, resolved);
    (void)dep_st;
  }

  if (sig.Index() < continuous_writers.size()) {
    for (ProcessId cpid : continuous_writers[sig.Index()]) {
      EnqueueActive(cpid);
    }
  }
  ReapplyProcAssignOnRelease(design, state, sig,
                             owner_kernel_ != nullptr ? owner_kernel_->now_ : 0u);

  if (prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      if (changed || !detail::EvalCaseEq(*prev, *cur, false).IsTrue()) {
        OnSignalChanged(sig, *prev, *cur, driver);
      }
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplyForceArrayElem(const ir::SimDesign& design, StateBuffer& state,
                                         ArrayId arr, uint32_t linear_idx, const Logic4& val) {
  if (!arr.IsValid() || arr.Index() >= design.arrays.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid ArrayId"));
  }
  const ir::SimArray& meta = design.arrays[arr.Index()];
  if (linear_idx >= meta.total_elems) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "array element index out of bounds"));
  }
  Logic4 sized = val.Resize(meta.elem_width, meta.elem_signed);
  if (!meta.elem_four_state) {
    sized = sized.ToTwoState();
  }
  SVPP_ASSIGN_OR_RETURN(const bool changed, state.ForceArrayElem(arr, linear_idx, sized));
  if (changed) {
    if (const auto after = state.ReadArrayElem(arr, linear_idx); after.has_value()) {
      NotifyArrayElemChanged(arr, linear_idx, &*after);
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplyReleaseArrayElem(const ir::SimDesign& design, StateBuffer& state,
                                           ArrayId arr, uint32_t linear_idx) {
  if (!arr.IsValid() || arr.Index() >= design.arrays.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid ArrayId"));
  }
  const ir::SimArray& meta = design.arrays[arr.Index()];
  if (linear_idx >= meta.total_elems) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "array element index out of bounds"));
  }
  const auto prev = state.ReadArrayElem(arr, linear_idx);
  SVPP_ASSIGN_OR_RETURN(const bool changed, state.ReleaseArrayElem(arr, linear_idx));
  if (const auto bit = array_bridge_by_elem_.find(MakeArrayBridgeKey(arr, linear_idx));
      bit != array_bridge_by_elem_.end() && bit->second < design.gate_switch.array_bridges.size()) {
    const ir::ArrayElemNetBridgeIR& b = design.gate_switch.array_bridges[bit->second];
    if (const auto resolved = state.ReadEffective(b.proxy_signal); resolved.has_value()) {
      const auto wr = state.WriteArrayElem(arr, linear_idx, *resolved);
      (void)wr;
    }
  }
  if (const auto after = state.ReadArrayElem(arr, linear_idx); after.has_value()) {
    if (changed || (prev.has_value() && *after != *prev)) {
      NotifyArrayElemChanged(arr, linear_idx, &*after);
    }
  }
  return OkStatus();
}

Status Kernel::ExternalForceArrayElem(ArrayId arr, uint32_t linear_idx, const Logic4& val) {
  SVPP_RETURN_IF_ERROR(impl_->ApplyForceArrayElem(design_, state_, arr, linear_idx, val));
  impl_->time_slot_settled = false;
  return OkStatus();
}

Status Kernel::ExternalReleaseArrayElem(ArrayId arr, uint32_t linear_idx) {
  SVPP_RETURN_IF_ERROR(impl_->ApplyReleaseArrayElem(design_, state_, arr, linear_idx));
  impl_->time_slot_settled = false;
  return OkStatus();
}

Status Kernel::Impl::ApplySvForce(const ir::SimDesign& design, StateBuffer& state,
                                  const ir::ForceReleaseIrStmt& node,
                                  const std::vector<Logic4>& locals, uint64_t now,
                                  ProcessId driver) {
  const SignalId sig = node.signal;
  if (!sig.IsValid() || sig.Index() >= design.signals.size() || node.rhs == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid force target"));
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  uint32_t slice_lsb = 0u;
  uint32_t slice_w = 0u;
  uint32_t src_bit_off = 0u;
  uint32_t full_slice_w = 0u;
  if (node.slice.has_value()) {
    const detail::ResolvedBitSlice r = detail::ResolveBitSliceChain(
        *node.slice, meta.width,
        [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
    if (r.unknown) {
      return OkStatus();
    }
    const auto cl = detail::ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
    if (!cl.has_value()) {
      return OkStatus();
    }
    slice_lsb = cl->dst_bit_offset;
    slice_w = cl->write_width;
    src_bit_off = cl->src_bit_offset;
    full_slice_w = r.width;
  }

  const uint32_t target_w = (slice_w > 0u) ? full_slice_w : meta.width;
  const EvalVal v = EvalExpr(design, state, *node.rhs, locals, now, 0, target_w);
  Logic4 force_val = v.logic;
  if (slice_w > 0u && (src_bit_off > 0u || slice_w < full_slice_w)) {
    force_val =
        detail::ExtractSlice(v.logic.Resize(full_slice_w, false), src_bit_off, slice_w, false);
  }

  if (const auto it = active_dynamic_forces.find(sig.raw); it != active_dynamic_forces.end()) {
    auto& entries = it->second;
    std::erase_if(entries, [&](const ActiveForceEntry& e) {
      if (slice_w == 0u) {
        return true;
      }
      if (e.width == 0u) {
        return false;
      }
      return e.lsb >= slice_lsb && (e.lsb + e.width) <= (slice_lsb + slice_w);
    });
    if (entries.empty()) {
      active_dynamic_forces.erase(it);
    }
  }

  if (!node.rhs_reads.empty()) {
    if (force_fanout.size() < design.signals.size()) {
      force_fanout.resize(design.signals.size());
    }
    active_dynamic_forces[sig.raw].push_back(ActiveForceEntry{
        .lsb = slice_lsb,
        .width = slice_w,
        .src_bit_offset = src_bit_off,
        .full_slice_width = full_slice_w,
        .rhs = node.rhs.get(),
        .locals_snapshot = locals,
        .rhs_reads = node.rhs_reads,
    });
    for (SignalId dep : node.rhs_reads) {
      if (dep.IsValid() && dep.Index() < force_fanout.size()) {
        auto& fans = force_fanout[dep.Index()];
        if (std::ranges::find(fans, sig) == fans.end()) {
          fans.push_back(sig);
        }
        SetSignalHookFlag(dep, kHookDynamicWaiterOrAssignForce);
      }
    }
  }

  const auto prev = state.ReadEffective(sig);
  bool changed = false;
  if (slice_w == 0u) {
    Logic4 sized = ResizeForAssign(force_val, meta.width, meta.is_signed);
    if (!meta.four_state) {
      sized = sized.ToTwoState();
    }
    SVPP_ASSIGN_OR_RETURN(changed, state.Force(sig, sized));
  } else {
    SVPP_ASSIGN_OR_RETURN(changed, state.ForceSlice(sig, slice_lsb, slice_w, force_val));
  }
  if (changed && prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      OnSignalChanged(sig, *prev, *cur, driver);
    }
  }
  return OkStatus();
}

Status Kernel::Impl::ApplySvRelease(const ir::SimDesign& design, StateBuffer& state,
                                    const ir::ForceReleaseIrStmt& node,
                                    const std::vector<Logic4>& locals, uint64_t now,
                                    ProcessId driver) {
  const SignalId sig = node.signal;
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return std::unexpected(Error::Make(ErrorCode::kSignalNotFound, "invalid release target"));
  }
  const ir::SimSignal& meta = design.signals[sig.Index()];
  uint32_t slice_lsb = 0u;
  uint32_t slice_w = 0u;
  if (node.slice.has_value()) {
    const detail::ResolvedBitSlice r = detail::ResolveBitSliceChain(
        *node.slice, meta.width,
        [&](const ir::IrExpr& e) { return EvalExpr(design, state, e, locals, now, 0).logic; });
    if (r.unknown) {
      return OkStatus();
    }
    const auto cl = detail::ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
    if (!cl.has_value()) {
      return OkStatus();
    }
    slice_lsb = cl->dst_bit_offset;
    slice_w = cl->write_width;
  }

  if (const auto it = active_dynamic_forces.find(sig.raw); it != active_dynamic_forces.end()) {
    auto& entries = it->second;
    std::erase_if(entries, [&](const ActiveForceEntry& e) {
      if (slice_w == 0u) {
        return true;
      }
      if (e.width == 0u) {
        return false;
      }
      return e.lsb >= slice_lsb && (e.lsb + e.width) <= (slice_lsb + slice_w);
    });
    if (entries.empty()) {
      active_dynamic_forces.erase(it);
    }
  }

  const bool has_proc_assign = proc_assigns.contains(sig.raw);
  bool has_cont_driver = false;
  if (sig.Index() < continuous_writers.size()) {
    for (ProcessId cpid : continuous_writers[sig.Index()]) {
      if (cpid.Index() < design.processes.size()) {
        const ir::SimProcessKind pk = design.processes[cpid.Index()].kind;
        if (pk == ir::SimProcessKind::kContinuousAssign ||
            pk == ir::SimProcessKind::kGatePrimitive) {
          has_cont_driver = true;
          break;
        }
      }
    }
  }
  const bool is_net_or_cont =
      (meta.net_kind != NetKind::kVar) || meta.backing_net.IsValid() || has_cont_driver;
  const bool hold_var_forced = !has_proc_assign && !is_net_or_cont;

  const auto prev = state.ReadEffective(sig);
  bool changed = false;
  if (slice_w == 0u) {
    SVPP_ASSIGN_OR_RETURN(changed, state.Release(sig, hold_var_forced));
  } else {
    SVPP_ASSIGN_OR_RETURN(changed, state.ReleaseSlice(sig, slice_lsb, slice_w, hold_var_forced));
  }

  if (is_net_or_cont) {
    if (meta.backing_net.IsValid() && meta.backing_net.Index() < design.nets.size()) {
      const ir::SimNet& net = design.nets[meta.backing_net.Index()];
      const auto& drv_vals = net_drivers[meta.backing_net.Index()];
      Logic4 resolved;
      if (net.resolution_fn.has_value()) {
        const uint64_t cur_now = (owner_kernel_ != nullptr) ? owner_kernel_->now_ : 0u;
        resolved = ResolveUserNettype(design, state, net, drv_vals, cur_now);
      } else if (net.is_real && !drv_vals.empty()) {
        resolved = drv_vals.back().Resize(net.width, false);
      } else {
        std::vector<Logic4> full_drivers;
        full_drivers.reserve(net.drivers.size());
        for (size_t i = 0; i < net.drivers.size(); ++i) {
          const ir::NetDriverSlot& ds = net.drivers[i];
          if (ds.bit_lsb == 0u && ds.width == net.width) {
            full_drivers.push_back(drv_vals[i]);
          } else {
            Logic4 padded = Logic4::AllZ(net.width, false);
            const Logic4& dv = drv_vals[i];
            for (uint32_t b = 0; b < ds.width && (ds.bit_lsb + b) < net.width; ++b) {
              padded.SetBit(ds.bit_lsb + b, dv.Bit(b));
            }
            full_drivers.push_back(std::move(padded));
          }
        }
        resolved = Logic4::ResolveTri(full_drivers, net.width, net.kind);
      }
      const auto dep_st = state.Deposit(sig, resolved);
      (void)dep_st;
    } else if (has_cont_driver && sig.Index() < continuous_writers.size()) {
      for (ProcessId cpid : continuous_writers[sig.Index()]) {
        if (cpid.Index() >= design.processes.size()) {
          continue;
        }
        const ir::SimProcess& cproc = design.processes[cpid.Index()];
        const ir::IrStmt* cbody = design.ProcessBody(cproc);
        if (cproc.kind == ir::SimProcessKind::kContinuousAssign && cbody != nullptr) {
          if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&cbody->node);
              asgn != nullptr && asgn->rhs != nullptr) {
            if (const auto* sl = std::get_if<ir::SignalLval>(&asgn->lhs.target);
                sl != nullptr && design.ResolveProcessSignal(cproc, sl->signal) == sig &&
                !sl->slice.has_value()) {
              const ScopedTemplateContext tmpl_guard(*this, design, cproc);
              const EvalVal cv = EvalExpr(design, state, *asgn->rhs, {}, now, 0, meta.width);
              Logic4 sized = ResizeForAssign(cv.logic, meta.width, meta.is_signed);
              if (!meta.four_state) {
                sized = sized.ToTwoState();
              }
              const auto dep_st = state.Deposit(sig, sized);
              (void)dep_st;
              continue;
            }
          }
          EnqueueActive(cpid);
        } else if (cproc.kind == ir::SimProcessKind::kContinuousAssign ||
                   cproc.kind == ir::SimProcessKind::kGatePrimitive) {
          EnqueueActive(cpid);
        }
      }
    }
  }

  if (has_proc_assign) {
    ReapplyProcAssignOnRelease(design, state, sig, now);
  }

  if (prev.has_value()) {
    if (const auto cur = state.ReadEffective(sig); cur.has_value()) {
      if (changed || !detail::EvalCaseEq(*prev, *cur, false).IsTrue()) {
        OnSignalChanged(sig, *prev, *cur, driver);
      }
    }
  }
  return OkStatus();
}

void Kernel::Impl::ReevalDynamicForcesOnDepChange(const ir::SimDesign& design, StateBuffer& state,
                                                  SignalId dep_sig, uint64_t now) {
  if (!dep_sig.IsValid() || dep_sig.Index() >= force_fanout.size() ||
      force_fanout[dep_sig.Index()].empty()) {
    return;
  }
  constexpr uint32_t kMaxForceReevalSteps = 1024u;
  if (in_force_reeval_) {
    if (force_reeval_queue_.size() < kMaxForceReevalSteps) {
      force_reeval_queue_.push_back(dep_sig);
    }
    return;
  }

  struct ScopedForceReeval {
    bool& active;
    std::deque<SignalId>& queue;
    ScopedForceReeval(bool& a, std::deque<SignalId>& q) noexcept : active(a), queue(q) {
      queue.clear();
      active = true;
    }
    ~ScopedForceReeval() noexcept {
      queue.clear();
      active = false;
    }
    ScopedForceReeval(const ScopedForceReeval&) = delete;
    ScopedForceReeval& operator=(const ScopedForceReeval&) = delete;
  };

  const ScopedForceReeval reeval_guard(in_force_reeval_, force_reeval_queue_);
  force_reeval_queue_.push_back(dep_sig);

  uint32_t steps = 0u;
  while (!force_reeval_queue_.empty() && steps < kMaxForceReevalSteps) {
    const SignalId cur_dep = force_reeval_queue_.front();
    force_reeval_queue_.pop_front();
    ++steps;
    if (!cur_dep.IsValid() || cur_dep.Index() >= force_fanout.size() ||
        force_fanout[cur_dep.Index()].empty()) {
      continue;
    }
    const std::vector<SignalId> targets = force_fanout[cur_dep.Index()];
    for (SignalId target : targets) {
      if (!target.IsValid() || target.Index() >= design.signals.size()) {
        continue;
      }
      const auto it = active_dynamic_forces.find(target.raw);
      if (it == active_dynamic_forces.end()) {
        continue;
      }
      const ir::SimSignal& meta = design.signals[target.Index()];
      const std::vector<ActiveForceEntry> snap = it->second;
      for (const ActiveForceEntry& e : snap) {
        if (e.rhs == nullptr) {
          continue;
        }
        if (std::ranges::find(e.rhs_reads, cur_dep) == e.rhs_reads.end()) {
          continue;
        }
        const uint32_t target_w =
            (e.width > 0u) ? (e.full_slice_width > 0u ? e.full_slice_width : e.width) : meta.width;
        std::vector<Logic4> scratch_locals = e.locals_snapshot;
        const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &scratch_locals);
        const EvalVal v = EvalExpr(design, state, *e.rhs, scratch_locals, now, 0, target_w);
        const auto prev = state.ReadEffective(target);
        Result<bool> ch = false;
        if (e.width == 0u) {
          Logic4 sized = ResizeForAssign(v.logic, meta.width, meta.is_signed);
          if (!meta.four_state) {
            sized = sized.ToTwoState();
          }
          ch = state.Force(target, sized);
        } else {
          Logic4 fv = v.logic;
          if (e.full_slice_width > 0u && (e.src_bit_offset > 0u || e.width < e.full_slice_width)) {
            fv = detail::ExtractSlice(v.logic.Resize(e.full_slice_width, false), e.src_bit_offset,
                                      e.width, false);
          }
          ch = state.ForceSlice(target, e.lsb, e.width, fv);
        }
        if (ch.has_value() && *ch && prev.has_value()) {
          if (const auto cur = state.ReadEffective(target); cur.has_value()) {
            OnSignalChanged(target, *prev, *cur, ProcessId::Invalid());
          }
        }
      }
    }
  }
}

void Kernel::Impl::RequeueActiveFront(ProcessId pid) {
  if (!pid.IsValid() || pid.Index() >= procs.size()) {
    return;
  }
  ProcRuntime& pr = procs[pid.Index()];
  if (!pr.queued_active && !pr.IsTerminal() && !pr.IsBlocked() && !pr.suspended) {
    pr.queued_active = true;
    if (pr.is_reactive) {
      reactive_queue.push_front(pid);
    } else {
      active_queue.push_front(pid);
    }
  }
}

Status Kernel::ForceSignal(std::string_view path, const Logic4& val) {
  if (const auto aidx = design_.FindSignalAlias(path);
      aidx.has_value() && *aidx < design_.signal_aliases.size() &&
      design_.signal_aliases[*aidx].is_input_port) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("cannot force collapsed input port alias '{}'; recompile with "
                                "preserve_port_signals enabled",
                                path)));
  }
  const auto sid = design_.FindSignal(path);
  if (!sid.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", path)));
  }
  if (!design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "force denied by IEEE 1735 IP protection debug rights"));
  }
  return impl_->ApplyForce(design_, state_, *sid, val, ProcessId::Invalid());
}

Status Kernel::ReleaseSignal(std::string_view path) {
  if (const auto aidx = design_.FindSignalAlias(path);
      aidx.has_value() && *aidx < design_.signal_aliases.size() &&
      design_.signal_aliases[*aidx].is_input_port) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("cannot release collapsed input port alias '{}'; recompile with "
                                "preserve_port_signals enabled",
                                path)));
  }
  const auto sid = design_.FindSignal(path);
  if (!sid.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", path)));
  }
  if (!design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "release denied by IEEE 1735 IP protection debug rights"));
  }
  return impl_->ApplyRelease(design_, state_, *sid, ProcessId::Invalid());
}

Status Kernel::DepositSignal(std::string_view path, const Logic4& val) {
  if (const auto aidx = design_.FindSignalAlias(path);
      aidx.has_value() && *aidx < design_.signal_aliases.size() &&
      design_.signal_aliases[*aidx].is_input_port) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("cannot deposit collapsed input port alias '{}'; recompile with "
                                "preserve_port_signals enabled",
                                path)));
  }
  const auto sid = design_.FindSignal(path);
  if (!sid.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", path)));
  }
  if (!design_.IsSignalDebugAllowed(*sid)) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "deposit denied by IEEE 1735 IP protection debug rights"));
  }
  return ExternalDeposit(*sid, val);
}

std::vector<ActiveForceInfo> Kernel::ActiveForces() const {
  std::vector<ActiveForceInfo> out;
  for (const ir::SimSignal& s : design_.signals) {
    if (state_.IsForced(s.id)) {
      const auto eff = state_.ReadEffective(s.id);
      out.push_back(ActiveForceInfo{
          .id = s.id,
          .path = s.full_path,
          .value = eff.has_value() ? eff->FormatCompactSv() : "unknown",
      });
    }
  }
  return out;
}

DebugController& Kernel::Debugger() noexcept {
  return impl_->debugger;
}

const DebugController& Kernel::Debugger() const noexcept {
  return impl_->debugger;
}

Result<RunResult> Kernel::RunFor(uint64_t duration) {
  const uint64_t target = (std::numeric_limits<uint64_t>::max() - now_ < duration)
                              ? std::numeric_limits<uint64_t>::max()
                              : (now_ + duration);
  return RunUntil(target);
}

Result<RunResult> Kernel::RunUntil(uint64_t target_time) {
  return impl_->RunSlice(Impl::RunSliceOpts{
      .max_time = target_time,
      .strict_time_limit = false,
      .run_final_on_done = true,
      .stop_on_time_limit_pauses = true,
  });
}

Result<RunResult> Kernel::StepTime(uint64_t steps) {
  return impl_->RunSlice(Impl::RunSliceOpts{
      .max_time = options_.max_time,
      .strict_time_limit = false,
      .run_final_on_done = true,
      .stop_on_time_limit_pauses = true,
      .max_time_steps = std::max<uint64_t>(1u, steps),
  });
}

Result<RunResult> Kernel::StepDelta(uint64_t deltas) {
  return impl_->RunSlice(Impl::RunSliceOpts{
      .max_time = options_.max_time,
      .strict_time_limit = false,
      .run_final_on_done = true,
      .stop_on_time_limit_pauses = true,
      .max_deltas = std::max<uint64_t>(1u, deltas),
  });
}

bool Kernel::TestPlusarg(std::string_view prefix) const noexcept {
  return MatchTestPlusarg(options_.plusargs, prefix);
}

std::optional<ParsedPlusargValue> Kernel::ValuePlusarg(std::string_view fmt_str, uint32_t width,
                                                       bool is_signed) const {
  return MatchValuePlusarg(options_.plusargs, fmt_str, width, is_signed);
}

uint64_t Kernel::PrngState() const noexcept {
  return impl_->prng_state;
}

void Kernel::SetPrngState(uint64_t state) noexcept {
  impl_->prng_state = state;
}

uint64_t Kernel::NextPrng() noexcept {
  uint64_t z = (impl_->prng_state += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31u);
}

bool Kernel::IsFinished() const noexcept {
  return impl_->term_state == Impl::SimTermState::kFinishedBySysTask ||
         impl_->term_state == Impl::SimTermState::kStoppedBySvStop ||
         impl_->term_state == Impl::SimTermState::kEventExhausted;
}

uint32_t Kernel::CurrentDelta() const noexcept {
  return impl_->current_delta;
}

uint64_t Kernel::TotalDeltas() const noexcept {
  return impl_->delta_count;
}

}  // namespace svpp::sim
