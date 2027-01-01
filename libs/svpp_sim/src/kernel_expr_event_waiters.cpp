// =============================================================================
// kernel_expr_event_waiters.cpp — Push-Based Expression & Object-Field Event Waiters
// =============================================================================

/// @file kernel_expr_event_waiters.cpp
/// @brief Implements IEEE 1800-2023 §9.4.2 general expression event waiters
///        with push-based indexing for signals, arrays, clocking blocks,
///        class object fields (`@(obj.field)` / `@(this.is_on)`), and shared
///        lexical local cells (`fork..join*`).

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

void Kernel::Impl::UnregisterObjFieldEventWaitersForProc(ProcessId pid) {
  const auto pit = proc_waiting_obj_field_keys_.find(pid.raw);
  if (pit == proc_waiting_obj_field_keys_.end()) {
    return;
  }
  std::vector<uint64_t> keys = std::move(pit->second);
  proc_waiting_obj_field_keys_.erase(pit);
  for (uint64_t key : keys) {
    const auto bit = expr_waiters_by_obj_field_.find(key);
    if (bit == expr_waiters_by_obj_field_.end()) {
      continue;
    }
    std::erase_if(bit->second, [&](const std::shared_ptr<ExprEventWaiter>& ew) {
      return !ew || ew->proc == pid || !ew->proc.IsValid() || ew->proc.Index() >= procs.size() ||
             procs[ew->proc.Index()].wait_gen != ew->wait_gen ||
             !procs[ew->proc.Index()].IsBlockedOn(ProcWaitKind::kEvent);
    });
    if (bit->second.empty()) {
      expr_waiters_by_obj_field_.erase(bit);
    }
  }
}

void Kernel::Impl::CollectAndIndexExprEventWaiter(const ir::SimDesign& design,
                                                  const StateBuffer& state,
                                                  std::shared_ptr<ExprEventWaiter> w,
                                                  const std::vector<Logic4>& locals, uint64_t now,
                                                  bool reindex_obj_only) {
  if (!w || !w->proc.IsValid() || w->proc.Index() >= procs.size() || w->expr == nullptr) {
    return;
  }
  const ProcessId pid = w->proc;
  auto is_live = [&](const ExprEventWaiter& ew) noexcept -> bool {
    return ew.proc.IsValid() && ew.proc.Index() < procs.size() &&
           procs[ew.proc.Index()].wait_gen == ew.wait_gen &&
           procs[ew.proc.Index()].IsBlockedOn(ProcWaitKind::kEvent);
  };
  if (reindex_obj_only) {
    for (uint64_t key : w->registered_obj_fields) {
      bool proc_still_in_key = false;
      if (const auto bit = expr_waiters_by_obj_field_.find(key);
          bit != expr_waiters_by_obj_field_.end()) {
        std::erase_if(bit->second, [&](const std::shared_ptr<ExprEventWaiter>& ew) {
          return !ew || ew.get() == w.get() || !is_live(*ew);
        });
        if (bit->second.empty()) {
          expr_waiters_by_obj_field_.erase(bit);
        } else {
          proc_still_in_key = std::ranges::any_of(
              bit->second,
              [&](const std::shared_ptr<ExprEventWaiter>& ew) { return ew && ew->proc == pid; });
        }
      }
      if (!proc_still_in_key) {
        if (const auto pit = proc_waiting_obj_field_keys_.find(pid.raw);
            pit != proc_waiting_obj_field_keys_.end()) {
          std::erase(pit->second, key);
          if (pit->second.empty()) {
            proc_waiting_obj_field_keys_.erase(pit);
          }
        }
      }
    }
    w->registered_obj_fields.clear();
    w->direct_obj_field_key = 0u;
  } else {
    w->direct_obj_field_key = 0u;
    w->needs_reindex_on_base_change = false;
    w->registered_obj_fields.clear();
  }

  std::vector<SignalId> dep_sigs;
  std::vector<ArrayId> dep_arrs;
  std::vector<uint32_t> dep_cbs;
  std::vector<uint64_t> dep_obj_fields;
  std::vector<uint64_t> base_obj_field_keys;
  uint64_t candidate_direct_key = 0u;
  size_t tracked_dep_hits = 0u;
  bool need_always_poll = false;

  auto add_sig = [&](SignalId s) {
    const SignalId rs = ResolveActiveSignal(s);
    if (rs.IsValid() && rs.Index() < expr_waiters_by_sig_.size()) {
      ++tracked_dep_hits;
      if (std::ranges::find(dep_sigs, rs) == dep_sigs.end()) {
        dep_sigs.push_back(rs);
      }
    }
  };
  auto add_arr = [&](ArrayId a) {
    const ArrayId ra = ResolveActiveArray(a);
    if (ra.IsValid() && ra.Index() < expr_waiters_by_arr_.size()) {
      ++tracked_dep_hits;
      if (std::ranges::find(dep_arrs, ra) == dep_arrs.end()) {
        dep_arrs.push_back(ra);
      }
    }
  };
  auto add_cb = [&](uint32_t ci) {
    if (ci < expr_waiters_by_clocking_.size()) {
      ++tracked_dep_hits;
      if (std::ranges::find(dep_cbs, ci) == dep_cbs.end()) {
        dep_cbs.push_back(ci);
      }
    }
  };
  auto add_obj_field = [&](uint64_t key) {
    if (key != 0u) {
      ++tracked_dep_hits;
      if (std::ranges::find(dep_obj_fields, key) == dep_obj_fields.end()) {
        dep_obj_fields.push_back(key);
      }
    }
  };

  auto collect = [&](auto&& self, const ir::IrExpr* e) -> void {
    if (e == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& nd) {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            add_sig(nd.signal);
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            add_arr(nd.array);
            for (const auto& ix : nd.indices) self(self, ix.get());
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            self(self, nd.base.get());
            self(self, nd.lsb_expr.get());
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr> ||
                               std::is_same_v<T, ir::CastIrExpr>) {
            self(self, nd.operand.get());
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            self(self, nd.lhs.get());
            self(self, nd.rhs.get());
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            self(self, nd.cond.get());
            self(self, nd.then_expr.get());
            self(self, nd.else_expr.get());
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            for (const auto& p : nd.parts) self(self, p.get());
          } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            self(self, nd.dyn_count.get());
            for (const auto& p : nd.parts) self(self, p.get());
          } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
            self(self, nd.value.get());
            for (const auto& r : nd.ranges) {
              self(self, r.low.get());
              self(self, r.high.get());
            }
          } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
            const size_t hits_before = tracked_dep_hits;
            const size_t objs_before = dep_obj_fields.size();
            self(self, nd.obj_expr.get());
            const bool base_has_tracked_dep = (tracked_dep_hits > hits_before);
            if (base_has_tracked_dep || need_always_poll) {
              w->needs_reindex_on_base_change = true;
            }
            for (size_t k = objs_before; k < dep_obj_fields.size(); ++k) {
              base_obj_field_keys.push_back(dep_obj_fields[k]);
            }
            if (!nd.clocking_name.empty() && nd.clocking_name != "$vif_arr") {
              bool bound_cb = false;
              if (nd.obj_expr != nullptr) {
                if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&nd.obj_expr->node)) {
                  if (const auto cb_opt =
                          LookupScopeClocking(sh->interface_scope, nd.clocking_name)) {
                    add_cb(*cb_opt);
                    bound_cb = true;
                  }
                }
              }
              if (!bound_cb) {
                for (uint32_t ci = 0u; ci < design.clockings.size(); ++ci) {
                  if (design.clockings[ci].name == nd.clocking_name) {
                    add_cb(ci);
                    bound_cb = true;
                  }
                }
              }
              if (!bound_cb) need_always_poll = true;
            } else if (nd.obj_expr != nullptr) {
              const EvalVal b = EvalExpr(design, state, *nd.obj_expr, locals, now, 0);
              const auto rh = static_cast<uint32_t>(b.logic.ToU64().value_or(0));
              const ir::HvlKind rk = ResolveReceiverHvlKind(design, b, *nd.obj_expr);
              if (std::holds_alternative<ir::ScopeHandleIrExpr>(nd.obj_expr->node) ||
                  rk == ir::HvlKind::kVirtualInterface) {
                if (rh > 0u && (rh - 1u) < design.scopes.size()) {
                  const ScopeId sc(rh - 1u);
                  if (const SignalId sid = LookupScopeSignal(sc, nd.field_name); sid.IsValid()) {
                    add_sig(sid);
                  } else if (const ArrayId aid = LookupScopeArray(sc, nd.field_name);
                             aid.IsValid()) {
                    add_arr(aid);
                  } else {
                    need_always_poll = true;
                  }
                } else if (!base_has_tracked_dep) {
                  need_always_poll = true;
                }
              } else if (detail::CanBeClassObjectKind(rk) && !b.is_string && !b.is_real) {
                if (const auto* obj = hvl_heap.GetObject(ObjectId(rh));
                    obj != nullptr && obj->class_id.IsValid() &&
                    obj->class_id.Index() < design.classes.size()) {
                  const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
                  if (const auto fit = cdef.field_index.find(nd.field_name);
                      fit != cdef.field_index.end()) {
                    const uint64_t key =
                        MakeObjFieldWaitKey(rh, static_cast<uint32_t>(fit->second));
                    add_obj_field(key);
                    if (e == w->expr) {
                      candidate_direct_key = key;
                    }
                  } else if (const auto sfit = cdef.static_fields.find(nd.field_name);
                             sfit != cdef.static_fields.end()) {
                    add_sig(sfit->second);
                  } else {
                    need_always_poll = true;
                  }
                } else if (!base_has_tracked_dep) {
                  need_always_poll = true;
                }
              } else {
                need_always_poll = true;
              }
            }
          } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
            if (nd.handle_sig.IsValid()) add_sig(nd.handle_sig);
            self(self, nd.handle_expr.get());
            self(self, nd.key_expr.get());
            const ir::IrExpr* root = nd.handle_expr.get();
            while (root != nullptr) {
              if (const auto* hi = std::get_if<ir::HvlIndexReadIrExpr>(&root->node))
                root = hi->handle_expr.get();
              else
                break;
            }
            const auto* rof = root ? std::get_if<ir::ObjFieldReadIrExpr>(&root->node) : nullptr;
            if (nd.kind != ir::HvlKind::kFixedArrayRef &&
                !(rof != nullptr && !rof->clocking_name.empty()))
              need_always_poll = true;
          } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
            const auto* rb = ActiveRefBindingsForProc(pid);
            if (rb != nullptr && nd.slot < rb->size() && (*rb)[nd.slot].has_value()) {
              need_always_poll = true;
            } else if (nd.slot < procs[pid.Index()].shared_local_cells.size() &&
                       procs[pid.Index()].shared_local_cells[nd.slot] != 0u) {
              add_obj_field(MakeLocalCellWaitKey(procs[pid.Index()].shared_local_cells[nd.slot]));
            }
          } else if constexpr (std::is_same_v<T, ir::ConstExpr> ||
                               std::is_same_v<T, ir::StringConstExpr> ||
                               std::is_same_v<T, ir::ScopeHandleIrExpr> ||
                               std::is_same_v<T, ir::ThisIrExpr>) {
          } else {
            need_always_poll = true;
          }
        },
        e->node);
  };
  collect(collect, w->expr);

  if (!need_always_poll && candidate_direct_key != 0u &&
      std::ranges::find(base_obj_field_keys, candidate_direct_key) == base_obj_field_keys.end()) {
    w->direct_obj_field_key = candidate_direct_key;
  } else {
    w->direct_obj_field_key = 0u;
  }

  auto push_waiter = [&](std::vector<std::shared_ptr<ExprEventWaiter>>& vec, bool check_dup) {
    if (check_dup && std::ranges::find(vec, w) != vec.end()) {
      return;
    }
    if (vec.size() >= 8u && vec.size() == vec.capacity()) {
      std::erase_if(vec, [&](const std::shared_ptr<ExprEventWaiter>& ew) {
        return !ew || !is_live(*ew);
      });
    }
    vec.push_back(w);
  };
  for (SignalId s : dep_sigs) {
    push_waiter(expr_waiters_by_sig_[s.Index()], reindex_obj_only);
    SetSignalHookFlag(s, kHookDynamicWaiterOrAssignForce);
  }
  for (ArrayId a : dep_arrs) {
    push_waiter(expr_waiters_by_arr_[a.Index()], reindex_obj_only);
  }
  for (uint32_t ci : dep_cbs) {
    push_waiter(expr_waiters_by_clocking_[ci], reindex_obj_only);
  }
  for (uint64_t key : dep_obj_fields) {
    push_waiter(expr_waiters_by_obj_field_[key], /*check_dup=*/true);
    w->registered_obj_fields.push_back(key);
    auto& pkeys = proc_waiting_obj_field_keys_[pid.raw];
    if (std::ranges::find(pkeys, key) == pkeys.end()) {
      pkeys.push_back(key);
    }
  }
  if (need_always_poll || (dep_sigs.empty() && dep_arrs.empty() && dep_cbs.empty() &&
                           dep_obj_fields.empty())) {
    push_waiter(expr_event_waiters_always_poll_, reindex_obj_only);
  }
}

void Kernel::Impl::IndexExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                        std::shared_ptr<ExprEventWaiter> w,
                                        const std::vector<Logic4>& locals, uint64_t now) {
  CollectAndIndexExprEventWaiter(design, state, std::move(w), locals, now,
                                 /*reindex_obj_only=*/false);
}

void Kernel::Impl::ReindexObjFieldDepsForWaiter(const ir::SimDesign& design,
                                                const StateBuffer& state,
                                                std::shared_ptr<ExprEventWaiter> w, uint64_t now) {
  if (!w || !w->proc.IsValid() || w->proc.Index() >= procs.size() ||
      procs[w->proc.Index()].wait_gen != w->wait_gen ||
      !procs[w->proc.Index()].IsBlockedOn(ProcWaitKind::kEvent) || w->expr == nullptr) {
    return;
  }
  const ProcessId pid = w->proc;
  const ObjectId saved_this = current_this_;
  const ProcessId saved_proc = current_proc_;
  const auto* saved_locals_base = current_locals_base_;
  auto* saved_caller_locals = caller_locals_for_calls_;
  auto* saved_shared_cells = current_shared_cells_;
  const auto* saved_local_metas = current_local_metas_;
  const auto* saved_ref_bindings = active_ref_bindings_;

  const bool sp_valid = saved_proc.IsValid() && saved_proc.Index() < procs.size();
  const bool sl_from_p = sp_valid && saved_locals_base == &procs[saved_proc.Index()].locals;
  const bool sc_from_p = sp_valid && saved_caller_locals == &procs[saved_proc.Index()].locals;
  const bool ss_from_p =
      sp_valid && saved_shared_cells == &procs[saved_proc.Index()].shared_local_cells;
  const bool sr_from_p = sp_valid && saved_ref_bindings == ActiveRefBindingsForProc(saved_proc);

  std::vector<Logic4> w_locals = procs[pid.Index()].locals;
  std::vector<uint32_t> w_shared = procs[pid.Index()].shared_local_cells;
  std::vector<std::optional<RefBinding>> w_refs;
  if (const auto* rb = ActiveRefBindingsForProc(pid); rb != nullptr) {
    w_refs = *rb;
  }

  current_proc_ = pid;
  current_this_ = procs[pid.Index()].current_this;
  current_locals_base_ = &w_locals;
  caller_locals_for_calls_ = &w_locals;
  current_shared_cells_ = &w_shared;
  current_local_metas_ = ActiveLocalMetasForProc(design, pid);
  active_ref_bindings_ = w_refs.empty() ? nullptr : &w_refs;

  const ScopedTemplateContext tmpl_guard(
      *this,
      (pid.Index() < design.processes.size()) ? design.ProcessSigTable(design.processes[pid.Index()])
                                              : std::span<const SignalId>{},
      (pid.Index() < design.processes.size()) ? design.ProcessArrTable(design.processes[pid.Index()])
                                              : std::span<const ArrayId>{});
  CollectAndIndexExprEventWaiter(design, state, std::move(w), w_locals, now,
                                 /*reindex_obj_only=*/true);

  current_proc_ = saved_proc;
  current_this_ = saved_this;
  current_locals_base_ = sl_from_p ? &procs[saved_proc.Index()].locals : saved_locals_base;
  caller_locals_for_calls_ = sc_from_p ? &procs[saved_proc.Index()].locals : saved_caller_locals;
  current_shared_cells_ =
      ss_from_p ? &procs[saved_proc.Index()].shared_local_cells : saved_shared_cells;
  current_local_metas_ = saved_local_metas;
  active_ref_bindings_ = sr_from_p ? ActiveRefBindingsForProc(saved_proc) : saved_ref_bindings;
}

void Kernel::Impl::RegisterExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                           ProcessId pid, const ir::DynamicSensitivity& dev,
                                           const std::vector<Logic4>& locals, uint64_t now) {
  if (!pid.IsValid() || pid.Index() >= procs.size() || dev.target_expr == nullptr) {
    return;
  }
  const EvalVal init = EvalExpr(design, state, *dev.target_expr, locals, now, 0);
  auto w = std::make_shared<ExprEventWaiter>(ExprEventWaiter{
      .proc = pid,
      .wait_gen = procs[pid.Index()].wait_gen,
      .expr = dev.target_expr.get(),
      .edge = dev.edge,
      .iff_expr = dev.iff_expr.get(),
      .prev_val = init.logic,
      .prev_str = init.str,
      .prev_is_string = init.is_string,
  });
  IndexExprEventWaiter(design, state, std::move(w), locals, now);
}

void Kernel::Impl::NotifyObjFieldKeyChanged(uint64_t key, uint32_t obj_handle, uint32_t field_idx) {
  if (owner_kernel_ == nullptr || expr_waiters_by_obj_field_.empty() ||
      xprop_overlay_ != nullptr) {
    return;
  }
  const auto it = expr_waiters_by_obj_field_.find(key);
  if (it == expr_waiters_by_obj_field_.end()) {
    return;
  }
  auto snap = std::move(it->second);
  expr_waiters_by_obj_field_.erase(it);

  const ir::SimDesign& design = owner_kernel_->design_;
  const StateBuffer& state = owner_kernel_->state_;
  const uint64_t now = owner_kernel_->now_;

  auto is_live = [&](const ExprEventWaiter& ew) noexcept -> bool {
    return ew.proc.IsValid() && ew.proc.Index() < procs.size() &&
           procs[ew.proc.Index()].wait_gen == ew.wait_gen &&
           procs[ew.proc.Index()].IsBlockedOn(ProcWaitKind::kEvent);
  };

  std::vector<std::shared_ptr<ExprEventWaiter>> rem;
  rem.reserve(snap.size());
  for (auto& w : snap) {
    if (!w || !is_live(*w)) {
      continue;
    }
    const ProcessId pid = w->proc;
    if (obj_handle != 0u && w->direct_obj_field_key == key) {
      // Zero-copy direct fast path: compare field value directly against `w->prev_val` without
      // deep-copying `procs[pid].locals`, `shared_local_cells`, or `ref_bindings`.
      const auto* obj = hvl_heap.GetObject(ObjectId(obj_handle));
      if (obj != nullptr && field_idx < obj->fields.size()) {
        const HvlValue& fv = obj->fields[field_idx];
        const bool changed = (fv.is_string || w->prev_is_string)
                                 ? (fv.is_string != w->prev_is_string || fv.str != w->prev_str)
                                 : (w->prev_val != fv.bits);
        if (changed) {
          const Bit4 old_lsb = w->prev_val.Bit(0);
          const Bit4 new_lsb = fv.bits.Bit(0);
          w->prev_val = fv.bits;
          w->prev_str = fv.str;
          w->prev_is_string = fv.is_string;
          bool fire = (w->edge == ir::IrEdge::kLevel) || MatchesEdge(w->edge, old_lsb, new_lsb);
          if (fire && w->iff_expr != nullptr) {
            fire = EvalEventIffGuard(design, state, w->iff_expr, now, pid);
          }
          if (fire && is_live(*w)) {
            if (w->edge != ir::IrEdge::kLevel && IsAmbiguousEdge(w->edge, old_lsb, new_lsb)) {
              procs[pid.Index()].pending_ambiguous_edge = true;
            } else {
              procs[pid.Index()].pending_definite_edge = true;
            }
            if (procs[pid.Index()].last_deferred_assert_time == now &&
                pid.Index() < design.processes.size()) {
              const auto pk = design.processes[pid.Index()].kind;
              if (pk == ir::SimProcessKind::kAlways || pk == ir::SimProcessKind::kAlwaysComb ||
                  pk == ir::SimProcessKind::kAlwaysFf || pk == ir::SimProcessKind::kAlwaysLatch) {
                FlushDeferredAssertionsForProcess(pid);
              }
            }
            (void)WakeBlockedProcess(pid);
          }
        }
      }
      if (is_live(*w)) {
        rem.push_back(std::move(w));
      }
    } else {
      if (EvalOneExprEventWaiter(design, state, *w, now)) {
        continue;
      }
      if (is_live(*w)) {
        if (w->needs_reindex_on_base_change) {
          ReindexObjFieldDepsForWaiter(design, state, std::move(w), now);
        } else {
          rem.push_back(std::move(w));
        }
      }
    }
  }

  if (!rem.empty()) {
    auto& dst = expr_waiters_by_obj_field_[key];
    for (auto& rw : rem) {
      if (rw && is_live(*rw) && std::ranges::find(dst, rw) == dst.end()) {
        dst.push_back(std::move(rw));
      }
    }
    if (dst.empty()) {
      expr_waiters_by_obj_field_.erase(key);
    }
  }
}

void Kernel::Impl::NotifyObjFieldChanged(uint32_t obj_handle, uint32_t field_idx) {
  if (obj_handle == 0u || expr_waiters_by_obj_field_.empty()) {
    return;
  }
  NotifyObjFieldKeyChanged(MakeObjFieldWaitKey(obj_handle, field_idx), obj_handle, field_idx);
}

void Kernel::Impl::NotifyLocalCellChanged(uint32_t cell_id) {
  if (cell_id == 0u || expr_waiters_by_obj_field_.empty()) {
    return;
  }
  NotifyObjFieldKeyChanged(MakeLocalCellWaitKey(cell_id), 0u, 0u);
}

void Kernel::Impl::NotifyObjFieldsChangedAll(ObjectId oid) {
  if (!oid.IsValid() || expr_waiters_by_obj_field_.empty()) {
    return;
  }
  const auto* obj = hvl_heap.GetObject(oid);
  if (obj == nullptr) {
    return;
  }
  const uint32_t nfields = static_cast<uint32_t>(obj->fields.size());
  for (uint32_t fi = 0u; fi < nfields; ++fi) {
    if (expr_waiters_by_obj_field_.contains(MakeObjFieldWaitKey(oid.raw, fi))) {
      NotifyObjFieldChanged(oid.raw, fi);
    }
  }
}

void Kernel::Impl::SetObjFieldAndNotify(uint32_t obj_handle, uint32_t field_idx, HvlValue val) {
  if (auto* obj = hvl_heap.GetObject(ObjectId(obj_handle));
      obj != nullptr && field_idx < obj->fields.size()) {
    obj->fields[field_idx] = std::move(val);
    if (!expr_waiters_by_obj_field_.empty()) {
      NotifyObjFieldChanged(obj_handle, field_idx);
    }
  }
}

bool Kernel::Impl::CheckExprEventWaiterVec(const ir::SimDesign& design, const StateBuffer& state,
                                           uint64_t now,
                                           std::vector<std::shared_ptr<ExprEventWaiter>>& vec) {
  if (vec.empty()) {
    return false;
  }
  auto snap = std::move(vec);
  vec.clear();
  std::vector<std::shared_ptr<ExprEventWaiter>> rem;
  rem.reserve(snap.size());
  bool any_woke = false;
  auto is_live = [&](const ExprEventWaiter& ew) noexcept -> bool {
    return ew.proc.IsValid() && ew.proc.Index() < procs.size() &&
           procs[ew.proc.Index()].wait_gen == ew.wait_gen &&
           procs[ew.proc.Index()].IsBlockedOn(ProcWaitKind::kEvent);
  };
  for (auto& w : snap) {
    if (!w || !is_live(*w)) {
      continue;
    }
    if (EvalOneExprEventWaiter(design, state, *w, now)) {
      any_woke = true;
    } else if (is_live(*w)) {
      if (w->needs_reindex_on_base_change) {
        ReindexObjFieldDepsForWaiter(design, state, w, now);
      }
      if (is_live(*w)) {
        rem.push_back(std::move(w));
      }
    }
  }
  for (auto& added : vec) {
    if (added && std::ranges::find(rem, added) == rem.end()) {
      rem.push_back(std::move(added));
    }
  }
  vec = std::move(rem);
  return any_woke;
}

void Kernel::Impl::CheckExprEventWaitersForSignal(SignalId sig) {
  if (owner_kernel_ && sig.IsValid() && sig.Index() < expr_waiters_by_sig_.size()) {
    (void)CheckExprEventWaiterVec(owner_kernel_->design_, owner_kernel_->state_,
                                  owner_kernel_->now_, expr_waiters_by_sig_[sig.Index()]);
  }
}

void Kernel::Impl::CheckExprEventWaitersForArray(ArrayId arr) {
  if (owner_kernel_ && arr.IsValid() && arr.Index() < expr_waiters_by_arr_.size()) {
    (void)CheckExprEventWaiterVec(owner_kernel_->design_, owner_kernel_->state_,
                                  owner_kernel_->now_, expr_waiters_by_arr_[arr.Index()]);
  }
}

void Kernel::Impl::CheckExprEventWaitersForClocking(uint32_t cb_idx) {
  if (owner_kernel_ && cb_idx < expr_waiters_by_clocking_.size() &&
      !expr_waiters_by_clocking_[cb_idx].empty()) {
    (void)CheckExprEventWaiterVec(owner_kernel_->design_, owner_kernel_->state_,
                                  owner_kernel_->now_, expr_waiters_by_clocking_[cb_idx]);
  }
}

bool Kernel::Impl::PollAlwaysExprEventWaiters(const ir::SimDesign& design, const StateBuffer& state,
                                              uint64_t now) {
  return CheckExprEventWaiterVec(design, state, now, expr_event_waiters_always_poll_);
}

bool Kernel::Impl::EvalOneExprEventWaiter(const ir::SimDesign& design, const StateBuffer& state,
                                          ExprEventWaiter& w, uint64_t now) {
  auto& impl = *this;
  const ProcessId pid = w.proc;
  if (!pid.IsValid() || pid.Index() >= impl.procs.size() ||
      impl.procs[pid.Index()].wait_gen != w.wait_gen ||
      !impl.procs[pid.Index()].IsBlockedOn(ProcWaitKind::kEvent) || w.expr == nullptr) {
    return false;
  }
  const ObjectId saved_this = impl.current_this_;
  const ProcessId saved_proc = impl.current_proc_;
  const auto* saved_locals_base = impl.current_locals_base_;
  auto* saved_caller_locals = impl.caller_locals_for_calls_;
  auto* saved_shared_cells = impl.current_shared_cells_;
  const auto* saved_local_metas = impl.current_local_metas_;
  const auto* saved_ref_bindings = impl.active_ref_bindings_;

  const bool sp_valid = saved_proc.IsValid() && saved_proc.Index() < impl.procs.size();
  const bool sl_from_p = sp_valid && saved_locals_base == &impl.procs[saved_proc.Index()].locals;
  const bool sc_from_p = sp_valid && saved_caller_locals == &impl.procs[saved_proc.Index()].locals;
  const bool ss_from_p =
      sp_valid && saved_shared_cells == &impl.procs[saved_proc.Index()].shared_local_cells;
  const bool sr_from_p =
      sp_valid && saved_ref_bindings == impl.ActiveRefBindingsForProc(saved_proc);

  std::vector<Logic4> w_locals = impl.procs[pid.Index()].locals;
  std::vector<uint32_t> w_shared = impl.procs[pid.Index()].shared_local_cells;
  std::vector<std::optional<RefBinding>> w_refs;
  if (const auto* rb = impl.ActiveRefBindingsForProc(pid); rb != nullptr) {
    w_refs = *rb;
  }

  impl.current_proc_ = pid;
  impl.current_this_ = impl.procs[pid.Index()].current_this;
  impl.current_locals_base_ = &w_locals;
  impl.caller_locals_for_calls_ = &w_locals;
  impl.current_shared_cells_ = &w_shared;
  impl.current_local_metas_ = impl.ActiveLocalMetasForProc(design, pid);
  impl.active_ref_bindings_ = w_refs.empty() ? nullptr : &w_refs;

  const ScopedTemplateContext tmpl_guard(
      impl,
      (pid.Index() < design.processes.size()) ? design.ProcessSigTable(design.processes[pid.Index()])
                                              : std::span<const SignalId>{},
      (pid.Index() < design.processes.size()) ? design.ProcessArrTable(design.processes[pid.Index()])
                                              : std::span<const ArrayId>{});
  const EvalVal cur = impl.EvalExpr(design, state, *w.expr, w_locals, now, 0u);

  if (pid.Index() < impl.procs.size()) {
    impl.procs[pid.Index()].locals = std::move(w_locals);
    impl.procs[pid.Index()].shared_local_cells = std::move(w_shared);
  }
  impl.current_proc_ = saved_proc;
  impl.current_this_ = saved_this;
  impl.current_locals_base_ = sl_from_p ? &impl.procs[saved_proc.Index()].locals : saved_locals_base;
  impl.caller_locals_for_calls_ =
      sc_from_p ? &impl.procs[saved_proc.Index()].locals : saved_caller_locals;
  impl.current_shared_cells_ =
      ss_from_p ? &impl.procs[saved_proc.Index()].shared_local_cells : saved_shared_cells;
  impl.current_local_metas_ = saved_local_metas;
  impl.active_ref_bindings_ =
      sr_from_p ? impl.ActiveRefBindingsForProc(saved_proc) : saved_ref_bindings;

  const bool changed = (cur.is_string || w.prev_is_string)
                           ? (cur.is_string != w.prev_is_string || cur.str != w.prev_str)
                           : (w.prev_val != cur.logic);
  if (!changed) {
    return false;
  }

  const Bit4 old_lsb = w.prev_val.Bit(0);
  const Bit4 new_lsb = cur.logic.Bit(0);
  w.prev_val = cur.logic;
  w.prev_str = cur.str;
  w.prev_is_string = cur.is_string;

  if (w.edge != ir::IrEdge::kLevel && !MatchesEdge(w.edge, old_lsb, new_lsb)) {
    return false;
  }
  if (w.iff_expr != nullptr && !impl.EvalEventIffGuard(design, state, w.iff_expr, now, pid)) {
    return false;
  }
  if (pid.Index() >= impl.procs.size() || impl.procs[pid.Index()].wait_gen != w.wait_gen ||
      !impl.procs[pid.Index()].IsBlockedOn(ProcWaitKind::kEvent)) {
    return false;
  }
  if (w.edge != ir::IrEdge::kLevel && IsAmbiguousEdge(w.edge, old_lsb, new_lsb)) {
    impl.procs[pid.Index()].pending_ambiguous_edge = true;
  } else {
    impl.procs[pid.Index()].pending_definite_edge = true;
  }
  if (impl.procs[pid.Index()].last_deferred_assert_time == now &&
      pid.Index() < design.processes.size()) {
    const auto pk = design.processes[pid.Index()].kind;
    if (pk == ir::SimProcessKind::kAlways || pk == ir::SimProcessKind::kAlwaysComb ||
        pk == ir::SimProcessKind::kAlwaysFf || pk == ir::SimProcessKind::kAlwaysLatch) {
      impl.FlushDeferredAssertionsForProcess(pid);
    }
  }
  return impl.WakeBlockedProcess(pid);
}

}  // namespace svpp::sim
