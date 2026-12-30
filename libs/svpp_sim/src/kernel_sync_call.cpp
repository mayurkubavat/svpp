// =============================================================================
// kernel_sync_call.cpp — Synchronous Subprogram Call & Statement Evaluator
// =============================================================================

/// @file kernel_sync_call.cpp
/// @brief Evaluates zero-time SystemVerilog functions (`EvalPureOrMutatingFunc`),
///        synchronous statement bodies (`ExecSyncStmt`), and local variable
///        lvalue writes (`WriteLocalLval`) with recursion/loop-budget watchdogs.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <optional>
#include <string>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::EvalVal Kernel::Impl::EvalPureOrMutatingFunc(
    const ir::SimDesign& design, const StateBuffer& state, const ir::FuncCallIrExpr& call,
    const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth,
    const std::vector<std::optional<ir::IrLvalue>>* override_arg_lvals,
    std::optional<ObjectId> callee_this) {
  if (ShouldHaltExecution() || call.subprogram_id >= design.subprograms.size()) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }
  const ir::SimSubprogram& sub = design.subprograms[call.subprogram_id];
  if (sub.is_dpi_import) {
    return EvalDpiCall(design, state, sub, call.args, call.arg_lvals, caller_locals, now,
                       rec_depth);
  }
  if (!CheckRecursionDepth(sub.full_path, sub.loc)) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }
  if (sync_call_depth == 0u) {
    sync_loop_iters = 0u;
  }
  struct ScopedSyncCall {
    uint32_t& depth;
    explicit ScopedSyncCall(uint32_t& d) noexcept : depth(d) { ++depth; }
    ~ScopedSyncCall() noexcept { --depth; }
  } call_guard{sync_call_depth};

  std::vector<Logic4> flocs;
  flocs.reserve(sub.locals.size());
  for (const ir::LocalSlotMeta& m : sub.locals) {
    flocs.push_back(AllocInitialLocalValue(m));
  }

  // Bind input & inout/ref argument values.
  for (size_t i = 0; i < sub.args.size() && i < call.args.size(); ++i) {
    if (NeedsArgumentValue(sub.args[i].dir, *call.args[i])) {
      const EvalVal av = EvalExpr(design, state, *call.args[i], caller_locals, now, rec_depth + 1,
                                  sub.args[i].width);
      if (ShouldHaltExecution()) {
        return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
      }
      const uint32_t slot = sub.args[i].local_slot;
      if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
        flocs[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
      } else if (sub.args[i].is_real) {
        const double rv = EvalValAsDouble(av);
        flocs[slot] = Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false);
      } else if (slot < sub.locals.size() && sub.args[i].dir != ir::ArgDir::kRef &&
                 (sub.locals[slot].hvl_kind == ir::HvlKind::kAssocArray ||
                  sub.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
                  sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
        flocs[slot] = CloneContainerIfNeeded(
            sub.locals[slot].hvl_kind, ResolveReceiverHvlKind(design, av, *call.args[i]), av.logic,
            sub.locals[slot].queue_capacity, detail::FixedArrayBoundsOf(sub.locals[slot]));
      } else {
        flocs[slot] = ResizeForAssign(av.logic, sub.args[i].width, sub.args[i].is_signed);
      }
    }
  }

  const auto& effective_lvals =
      (override_arg_lvals != nullptr) ? *override_arg_lvals : call.arg_lvals;
  const auto ref_bindings = BuildRefBindings(sub, effective_lvals, caller_locals_for_calls_,
                                             std::nullopt, design, state, now);

  bool returned = false;
  bool broke = false;
  bool continued = false;
  std::vector<uint32_t> flocs_shared_cells;
  const auto* saved_local_metas = current_local_metas_;
  std::vector<Logic4>* saved_caller_locs = caller_locals_for_calls_;
  const std::vector<Logic4>* saved_locals_base = current_locals_base_;
  std::vector<uint32_t>* saved_shared_cells = current_shared_cells_;
  const bool proc_before = current_proc_.IsValid() && current_proc_.Index() < procs.size();
  const bool saved_caller_is_proc =
      proc_before && saved_caller_locs == &procs[current_proc_.Index()].locals;
  const bool saved_base_is_proc =
      proc_before && saved_locals_base == &procs[current_proc_.Index()].locals;
  const bool saved_shared_is_proc =
      proc_before && saved_shared_cells == &procs[current_proc_.Index()].shared_local_cells;
  const std::string_view saved_sub_path = current_subprogram_full_path_;
  const std::optional<uint32_t> saved_sub_id = current_subprogram_id_;
  const ScopeId saved_exec_scope = current_exec_scope_;
  const auto* saved_refs = active_ref_bindings_;
  const ObjectId saved_this = current_this_;
  current_local_metas_ = &sub.locals;
  caller_locals_for_calls_ = &flocs;
  current_locals_base_ = &flocs;
  current_shared_cells_ = &flocs_shared_cells;
  current_subprogram_full_path_ = sub.full_path;
  current_subprogram_id_ = call.subprogram_id;
  if (sub.owner_scope.IsValid()) {
    current_exec_scope_ = sub.owner_scope;
  }
  if (callee_this.has_value()) {
    current_this_ = *callee_this;
  }
  active_ref_bindings_ = ref_bindings.empty() ? nullptr : &ref_bindings;
  {
    const ScopedTemplateContext tmpl_guard(*this, std::span<const SignalId>{},
                                           std::span<const ArrayId>{});
    for (const ir::IrStmtPtr& st : sub.body) {
      ExecSyncStmt(design, state, *st, sub, flocs, now, rec_depth + 1, returned, broke, continued);
      if (returned || ShouldHaltExecution()) {
        break;
      }
    }
  }
  if (!flocs_shared_cells.empty()) {
    flocs = SnapshotEffectiveLocals(flocs, flocs_shared_cells);
  }
  const bool proc_after = current_proc_.IsValid() && current_proc_.Index() < procs.size();
  active_ref_bindings_ = saved_refs;
  current_this_ = saved_this;
  current_exec_scope_ = saved_exec_scope;
  current_subprogram_id_ = saved_sub_id;
  current_subprogram_full_path_ = saved_sub_path;
  current_shared_cells_ = (saved_shared_is_proc && proc_after)
                              ? &procs[current_proc_.Index()].shared_local_cells
                              : saved_shared_cells;
  current_locals_base_ =
      (saved_base_is_proc && proc_after) ? &procs[current_proc_.Index()].locals : saved_locals_base;
  caller_locals_for_calls_ = (saved_caller_is_proc && proc_after)
                                 ? &procs[current_proc_.Index()].locals
                                 : saved_caller_locs;
  current_local_metas_ = saved_local_metas;
  if (ShouldHaltExecution()) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }

  // Writeback `output` / `inout` arguments to caller (`ref` mutated caller live!).
  if (mut_state_for_calls_ != nullptr) {
    for (size_t i = 0; i < sub.args.size() && i < effective_lvals.size(); ++i) {
      const std::optional<ir::IrLvalue>& lv = effective_lvals[i];
      if ((sub.args[i].dir == ir::ArgDir::kOutput || sub.args[i].dir == ir::ArgDir::kInout) &&
          lv.has_value()) {
        std::vector<Logic4>& clocs =
            (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : flocs;
        const uint32_t slot = sub.args[i].local_slot;
        std::optional<std::string> str_opt;
        if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
          str_opt = LookupLocalString(flocs[slot].ToU64().value_or(0));
        }
        CommitBlockingLvalue(
            design, *mut_state_for_calls_, *lv, flocs[slot], clocs, now, current_proc_,
            str_opt.has_value() ? std::optional<std::string_view>(*str_opt) : std::nullopt);
      }
    }
  }

  if (sub.returns_void || sub.return_slot >= flocs.size()) {
    return EvalVal{
        .is_string = false, .logic = Logic4::Zero(1), .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  const ir::HvlKind ret_hk = (sub.return_slot < sub.locals.size())
                                 ? sub.locals[sub.return_slot].hvl_kind
                                 : ir::HvlKind::kNone;
  if (ret_hk == ir::HvlKind::kString) {
    const uint64_t sid = flocs[sub.return_slot].ToU64().value_or(0);
    return EvalVal{.is_string = true,
                   .logic = Logic4::Zero(1),
                   .str = LookupLocalString(sid),
                   .runtime_hvl_kind = ir::HvlKind::kString};
  }
  if (sub.return_is_real) {
    const auto rv = std::bit_cast<double>(flocs[sub.return_slot].ToU64().value_or(0));
    return EvalVal{.is_string = false,
                   .is_real = true,
                   .real_val = rv,
                   .logic = flocs[sub.return_slot],
                   .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  return EvalVal{.is_string = false,
                 .logic = flocs[sub.return_slot].Resize(sub.return_width, sub.return_signed),
                 .runtime_hvl_kind = ret_hk};
}

void Kernel::Impl::ExecSyncStmt(const ir::SimDesign& design, const StateBuffer& state,
                                const ir::IrStmt& stmt, const ir::SimSubprogram& sub,
                                std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth,
                                bool& returned, bool& broke, bool& continued) {
  if (returned || broke || continued || ShouldHaltExecution()) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            ExecSyncStmt(design, state, *s, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (returned || broke || continued) {
              break;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (const auto* slv = ir::GetBoxedIf<ir::StreamLval>(node.lhs.target);
              slv != nullptr && mut_state_for_calls_ != nullptr) {
            const Logic4 sb =
                EvalStreamSourceBits(design, state, *node.rhs, locals, now, rec_depth);
            CommitStreamLval(design, *mut_state_for_calls_, *slv, sb, locals, now, current_proc_);
          } else if (ResolveLvalHvlKind(design, node.lhs) == ir::HvlKind::kQueue &&
                     std::holds_alternative<ir::ConcatIrExpr>(node.rhs->node)) {
            const auto& cat = std::get<ir::ConcatIrExpr>(node.rhs->node);
            const Logic4 qh = EvalQueueConcatToHandle(design, state, cat, locals, now, rec_depth);
            const auto* lv = std::get_if<ir::LocalLval>(&node.lhs.target);
            const bool is_ref_slot = (lv != nullptr && active_ref_bindings_ != nullptr &&
                                      lv->slot < active_ref_bindings_->size() &&
                                      (*active_ref_bindings_)[lv->slot].has_value());
            if (lv != nullptr && !is_ref_slot) {
              const auto capacity =
                  lv->slot < sub.locals.size() ? sub.locals[lv->slot].queue_capacity : 0u;
              WriteLocalLval(
                  *lv,
                  CloneContainerIfNeeded(ir::HvlKind::kQueue, ir::HvlKind::kQueue, qh, capacity),
                  locals, design, state, now, rec_depth);
            } else if (mut_state_for_calls_ != nullptr) {
              CommitBlockingLvalue(design, *mut_state_for_calls_, node.lhs, qh, locals, now,
                                   current_proc_, std::nullopt, ir::HvlKind::kQueue);
            }
          } else {
            EvalVal rhs =
                EvalExpr(design, state, *node.rhs, locals, now, rec_depth, node.lhs.width);
            CoerceAssignRhs(design, node.lhs, rhs);
            const bool is_stream = std::holds_alternative<ir::StreamIrExpr>(node.rhs->node);
            const ir::HvlKind lhs_hk = ResolveLvalHvlKind(design, node.lhs);
            if (is_stream && !rhs.is_string && lhs_hk == ir::HvlKind::kString) {
              rhs.str = detail::UnpackBitsToString(rhs.logic);
              rhs.is_string = true;
            }
            if (is_stream && lhs_hk != ir::HvlKind::kString && mut_state_for_calls_ != nullptr &&
                TryAssignStreamToCollection(design, *mut_state_for_calls_, node.lhs, rhs.logic,
                                            locals, now)) {
              return;
            }
            if (is_stream && lhs_hk != ir::HvlKind::kString && node.lhs.width > rhs.logic.Width()) {
              rhs.logic =
                  rhs.logic.Resize(node.lhs.width, false).Shl(node.lhs.width - rhs.logic.Width());
            }
            const ir::HvlKind rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
            const auto* lv = std::get_if<ir::LocalLval>(&node.lhs.target);
            const bool is_ref_slot = (lv != nullptr && active_ref_bindings_ != nullptr &&
                                      lv->slot < active_ref_bindings_->size() &&
                                      (*active_ref_bindings_)[lv->slot].has_value());
            if (lv != nullptr && !is_ref_slot) {
              if (rhs.is_string && lhs_hk == ir::HvlKind::kString) {
                WriteLocalLval(*lv, Logic4::FromU64(64, InternLocalString(rhs.str), false), locals,
                               design, state, now, rec_depth);
              } else {
                const ir::HvlKind lhk = ResolveLvalHvlKind(design, node.lhs);
                const bool has_slot = lv->slot < sub.locals.size();
                const auto capacity = has_slot ? sub.locals[lv->slot].queue_capacity : 0u;
                const auto l_bounds =
                    has_slot ? detail::FixedArrayBoundsOf(sub.locals[lv->slot]) : std::nullopt;
                WriteLocalLval(*lv,
                               CloneContainerIfNeeded(lhk, rhs_hk, rhs.logic, capacity, l_bounds),
                               locals, design, state, now, rec_depth);
              }
            } else if (mut_state_for_calls_ != nullptr) {
              CommitBlockingLvalue(
                  design, *mut_state_for_calls_, node.lhs, rhs.logic, locals, now, current_proc_,
                  rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt, rhs_hk);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
          if (c.logic.IsTrue()) {
            ExecSyncStmt(design, state, *node.then_branch, sub, locals, now, rec_depth, returned,
                         broke, continued);
          } else if (node.else_branch != nullptr) {
            ExecSyncStmt(design, state, *node.else_branch, sub, locals, now, rec_depth, returned,
                         broke, continued);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const CaseSelectResult cs = EvalCaseSelect(design, state, node, locals, now, rec_depth);
          if (cs.chosen_body != nullptr) {
            ExecSyncStmt(design, state, *cs.chosen_body, sub, locals, now, rec_depth, returned,
                         broke, continued);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& is : node.init) {
            ExecSyncStmt(design, state, *is, sub, locals, now, rec_depth, returned, broke,
                         continued);
          }
          while (!returned && !ShouldHaltExecution()) {
            if (node.cond != nullptr) {
              const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
              if (runtime_error.has_value() || !c.logic.IsTrue()) {
                break;
              }
            }
            if (!CheckLoopBudget(sync_loop_iters, stmt.loc)) {
              break;
            }
            ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (returned || broke || ShouldHaltExecution()) {
              broke = false;
              break;
            }
            continued = false;
            for (const ir::IrStmtPtr& ss : node.step) {
              ExecSyncStmt(design, state, *ss, sub, locals, now, rec_depth, returned, broke,
                           continued);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          while (!returned && !ShouldHaltExecution()) {
            if (!node.is_do_while) {
              const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
              if (runtime_error.has_value() || !c.logic.IsTrue()) {
                break;
              }
            }
            if (!CheckLoopBudget(sync_loop_iters, stmt.loc)) {
              break;
            }
            ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (returned || broke || ShouldHaltExecution()) {
              broke = false;
              break;
            }
            continued = false;
            if (node.is_do_while) {
              const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
              if (runtime_error.has_value() || !c.logic.IsTrue()) {
                break;
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          const EvalVal cnt = EvalExpr(design, state, *node.count, locals, now, rec_depth);
          const auto n =
              static_cast<int64_t>(cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
          for (int64_t i = 0; i < n && !returned && !ShouldHaltExecution(); ++i) {
            if (!CheckLoopBudget(sync_loop_iters, stmt.loc)) {
              break;
            }
            ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (broke || ShouldHaltExecution()) {
              broke = false;
              break;
            }
            continued = false;
          }
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
          while (!returned && !ShouldHaltExecution()) {
            if (!CheckLoopBudget(sync_loop_iters, stmt.loc)) {
              break;
            }
            ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (broke || ShouldHaltExecution()) {
              broke = false;
              break;
            }
            continued = false;
          }
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          if (node.value != nullptr && !sub.returns_void && sub.return_slot < locals.size()) {
            const EvalVal rv =
                EvalExpr(design, state, *node.value, locals, now, rec_depth, sub.return_width);
            if (sub.return_slot < sub.locals.size() &&
                sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kString) {
              MutLocalSlot(sub.return_slot, locals) =
                  Logic4::FromU64(64, InternLocalString(rv.str), false);
            } else if (sub.return_is_real) {
              const double dv = EvalValAsDouble(rv);
              MutLocalSlot(sub.return_slot, locals) =
                  Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
            } else {
              MutLocalSlot(sub.return_slot, locals) =
                  rv.logic.Resize(sub.return_width, sub.return_signed);
            }
          }
          returned = true;
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          broke = true;
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          continued = true;
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          if (node.subprogram_id < design.subprograms.size()) {
            const ir::SimSubprogram& nested = design.subprograms[node.subprogram_id];
            if (nested.is_dpi_import) {
              (void)EvalDpiCall(design, state, nested, node.args, node.arg_lvals, locals, now,
                                rec_depth + 1);
              return;
            }
            if (!CheckRecursionDepth(nested.full_path, stmt.loc)) {
              return;
            }
            struct ScopedNestedCall {
              uint32_t& depth;
              explicit ScopedNestedCall(uint32_t& d) noexcept : depth(d) { ++depth; }
              ~ScopedNestedCall() noexcept { --depth; }
            } nested_guard{sync_call_depth};
            std::vector<Logic4> nlocs;
            nlocs.reserve(nested.locals.size());
            for (const ir::LocalSlotMeta& m : nested.locals) {
              nlocs.push_back(AllocInitialLocalValue(m));
            }
            for (size_t i = 0; i < nested.args.size() && i < node.args.size(); ++i) {
              if (NeedsArgumentValue(nested.args[i].dir, *node.args[i])) {
                const EvalVal av = EvalExpr(design, state, *node.args[i], locals, now,
                                            rec_depth + 1, nested.args[i].width);
                if (ShouldHaltExecution()) {
                  return;
                }
                const uint32_t slot = nested.args[i].local_slot;
                if (slot >= nlocs.size()) {
                  continue;
                }
                if (nested.locals[slot].hvl_kind == ir::HvlKind::kString) {
                  nlocs[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
                } else if (nested.args[i].dir != ir::ArgDir::kRef &&
                           (nested.locals[slot].hvl_kind == ir::HvlKind::kAssocArray ||
                            nested.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
                            nested.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
                  nlocs[slot] =
                      CloneContainerIfNeeded(nested.locals[slot].hvl_kind,
                                             ResolveReceiverHvlKind(design, av, *node.args[i]),
                                             av.logic, nested.locals[slot].queue_capacity,
                                             detail::FixedArrayBoundsOf(nested.locals[slot]));
                } else if (nested.args[i].is_real) {
                  const double dv = EvalValAsDouble(av);
                  nlocs[slot] = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
                } else {
                  nlocs[slot] = av.logic.Resize(nested.args[i].width, nested.args[i].is_signed);
                }
              }
            }
            const auto nrefs =
                BuildRefBindings(nested, node.arg_lvals, &locals, std::nullopt, design, state, now);
            bool nr = false;
            bool nb = false;
            bool nc = false;
            std::vector<uint32_t> nlocs_shared;
            const auto* saved_nested_metas = current_local_metas_;
            std::vector<Logic4>* saved_nested_caller = caller_locals_for_calls_;
            const std::vector<Logic4>* saved_nested_base = current_locals_base_;
            std::vector<uint32_t>* saved_nested_shared = current_shared_cells_;
            const std::string_view saved_nested_path = current_subprogram_full_path_;
            const std::optional<uint32_t> saved_nested_sub_id = current_subprogram_id_;
            const auto* saved_nested_refs = active_ref_bindings_;
            current_local_metas_ = &nested.locals;
            caller_locals_for_calls_ = &nlocs;
            current_locals_base_ = &nlocs;
            current_shared_cells_ = &nlocs_shared;
            current_subprogram_full_path_ = nested.full_path;
            current_subprogram_id_ = node.subprogram_id;
            active_ref_bindings_ = nrefs.empty() ? nullptr : &nrefs;
            for (const ir::IrStmtPtr& st : nested.body) {
              ExecSyncStmt(design, state, *st, nested, nlocs, now, rec_depth + 1, nr, nb, nc);
              if (nr || ShouldHaltExecution()) {
                break;
              }
            }
            if (!nlocs_shared.empty()) {
              nlocs = SnapshotEffectiveLocals(nlocs, nlocs_shared);
            }
            active_ref_bindings_ = saved_nested_refs;
            current_subprogram_id_ = saved_nested_sub_id;
            current_subprogram_full_path_ = saved_nested_path;
            current_shared_cells_ = saved_nested_shared;
            current_locals_base_ = saved_nested_base;
            caller_locals_for_calls_ = saved_nested_caller;
            current_local_metas_ = saved_nested_metas;
            if (!runtime_error.has_value()) {
              for (size_t i = 0; i < nested.args.size() && i < node.arg_lvals.size(); ++i) {
                if ((nested.args[i].dir == ir::ArgDir::kOutput ||
                     nested.args[i].dir == ir::ArgDir::kInout) &&
                    node.arg_lvals[i].has_value()) {
                  const uint32_t slot = nested.args[i].local_slot;
                  if (mut_state_for_calls_ != nullptr) {
                    std::optional<std::string> str_opt;
                    if (slot < nested.locals.size() &&
                        nested.locals[slot].hvl_kind == ir::HvlKind::kString) {
                      str_opt = LookupLocalString(nlocs[slot].ToU64().value_or(0));
                    }
                    CommitBlockingLvalue(design, *mut_state_for_calls_, *node.arg_lvals[i],
                                         nlocs[slot], locals, now, current_proc_,
                                         str_opt.has_value()
                                             ? std::optional<std::string_view>(*str_opt)
                                             : std::nullopt);
                  } else if (const auto* ll =
                                 std::get_if<ir::LocalLval>(&node.arg_lvals[i]->target);
                             ll != nullptr) {
                    WriteLocalLval(*ll, nlocs[slot], locals, design, state, now, rec_depth + 1);
                  }
                }
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
          EmitStdout(FormatDisplay(design, state, node, locals, now));
          if (node.kind == ir::DisplayKind::kError) {
            ++error_count;
          } else if (node.kind == ir::DisplayKind::kFatal) {
            ++fatal_count;
            RequestSystemFinish();
          }
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          std::optional<uint32_t> origin_sub;
          if (!design.subprograms.empty() && &sub >= design.subprograms.data() &&
              &sub < design.subprograms.data() + design.subprograms.size()) {
            origin_sub = static_cast<uint32_t>(&sub - design.subprograms.data());
          }
          const bool parent_reactive =
              (current_proc_.IsValid() && current_proc_.Index() < procs.size())
                  ? procs[current_proc_.Index()].is_reactive
                  : false;
          const ScopeId parent_prog =
              (current_proc_.IsValid() && current_proc_.Index() < procs.size())
                  ? procs[current_proc_.Index()].program_scope
                  : ScopeId::Invalid();
          std::vector<uint32_t> fallback_cells;
          std::vector<uint32_t>& cells =
              (current_shared_cells_ != nullptr) ? *current_shared_cells_ : fallback_cells;
          bool dummy_susp = false;
          SpawnForkChildren(node, current_proc_, locals, cells, origin_sub, current_this_,
                            parent_reactive, parent_prog, dummy_susp);
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          uint32_t h = 0u;
          if (node.event_sig.IsValid()) {
            h = static_cast<uint32_t>(ReadEffectiveSignal(state, node.event_sig)
                                          .value_or(Logic4::Zero(64))
                                          .ToU64()
                                          .value_or(0));
          } else if (node.local_slot.has_value() && *node.local_slot < locals.size()) {
            h = static_cast<uint32_t>(ReadLocalSlot(*node.local_slot, locals).ToU64().value_or(0));
          } else if (node.event_expr != nullptr) {
            const EvalVal ev_v =
                EvalExpr(design, state, *node.event_expr, locals, now, rec_depth + 1);
            h = static_cast<uint32_t>(ev_v.logic.ToU64().value_or(0));
          }
          if (node.non_blocking) {
            nba_event_triggers.push_back(h);
          } else {
            TriggerEventHandle(h, now);
          }
        } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
          if (!node.is_exit) {
            ExecFinishOrStop(design, state, node, stmt.loc, locals, now);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>>) {
          if (node != nullptr && mut_state_for_calls_ != nullptr) {
            const EvalVal src_v = EvalExpr(design, state, *node->src, locals, now, rec_depth + 1);
            const bool ok = PerformCheckedCast(
                design, *mut_state_for_calls_, node->dest, src_v.logic,
                src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt, locals,
                now, current_proc_);
            if (!ok && !node->silent_on_fail) {
              runtime_error =
                  Error::Make(ErrorCode::kRuntime,
                              "$cast failed: incompatible runtime type or enum value", stmt.loc);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
          if (node.expr != nullptr) {
            (void)EvalRandomizeExpr(design, state, *node.expr, locals, now, rec_depth + 1);
          }
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
          ExecCrvModeStmt(design, state, node, locals, now, rec_depth + 1);
        } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
          ExecCovDbStmt(design, state, node, locals, now, rec_depth + 1);
        } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            ExecAssertControlStmt(design, *mut_state_for_calls_, node, locals, now);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
          if (node != nullptr) {
            ExecSyncHvlMethodStmt(design, state, *node, locals, now, rec_depth);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            ExecArrayMethodStmt(design, *mut_state_for_calls_, node, locals, now, rec_depth + 1);
          }
        } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            ExecFileIoStmt(design, *mut_state_for_calls_, node, locals, now, current_proc_);
          }
        } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            if (auto rm_st =
                    ExecReadMem(design, *mut_state_for_calls_, node, locals, now, active_work_dir);
                !rm_st.has_value()) {
              runtime_error = rm_st.error();
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
          ExecTimeSysTask(design, state, node, locals, now);
        } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
          ExecDumpControlStmt(design, state, node, locals, now);
        } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            if (node.kind == ir::ForceReleaseIrStmt::Kind::kForce && node.rhs != nullptr) {
              const Status f_st =
                  ApplySvForce(design, *mut_state_for_calls_, node, locals, now, current_proc_);
              (void)f_st;
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kRelease) {
              const Status r_st =
                  ApplySvRelease(design, *mut_state_for_calls_, node, locals, now, current_proc_);
              (void)r_st;
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kAssign && node.rhs != nullptr) {
              ApplyProcAssign(design, *mut_state_for_calls_, node.signal, node.rhs.get(),
                              node.rhs_reads, locals, now, current_proc_);
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kDeassign) {
              ApplyProcDeassign(node.signal);
            }
          }
        }
      },
      stmt.node);
}

void Kernel::Impl::WriteLocalLval(const ir::LocalLval& lv, const Logic4& rhs,
                                  std::vector<Logic4>& locals, const ir::SimDesign& design,
                                  const StateBuffer& state, uint64_t now, uint32_t rec_depth) {
  if (lv.slot >= locals.size()) {
    return;
  }
  if (!lv.slice.has_value()) {
    Logic4 v = ResizeForAssign(rhs, lv.width, lv.is_signed);
    if (!lv.four_state) {
      if (!v.IsKnown()) {
        WarnTwoStateXLoss(design, "local variable", std::nullopt, std::nullopt, v, now);
      }
      v = v.ToTwoState();
    }
    if (xprop_overlay_ != nullptr) {
      locals[lv.slot] = std::move(v);
      RecordXPropOverlayLocalWrite(lv.slot, lv.width, std::nullopt, 0u);
      return;
    }
    Logic4& dst = MutLocalSlot(lv.slot, locals);
    dst = v;
    if (&dst != &locals[lv.slot]) {
      locals[lv.slot] = std::move(v);
    }
  } else {
    const Logic4 cur = ReadLocalSlot(lv.slot, locals);
    const ResolvedBitSlice r =
        ResolveBitSliceChain(*lv.slice, cur.Width(), [&](const ir::IrExpr& e) {
          return EvalExpr(design, state, e, locals, now, rec_depth).logic;
        });
    if (r.unknown) {
      if (IsXPropEnabled(current_proc_)) {
        const auto tw = static_cast<int64_t>(cur.Width());
        ApplyXPropUnknownLocalSliceWrite(
            lv, r.unknown_idx, rhs, r.width, locals,
            static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw)),
            static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw)), r.lsb);
      }
      return;
    }
    const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo,
                                   std::min<int64_t>(r.clip_hi, static_cast<int64_t>(cur.Width())));
    if (!cl.has_value()) {
      return;
    }
    Logic4 updated = ApplySliceWrite(cur, rhs, r.lsb, r.width, r.clip_lo, r.clip_hi);
    if (!lv.four_state) {
      if (!updated.IsKnown()) {
        WarnTwoStateXLoss(design, "local variable", std::nullopt, std::nullopt, updated, now);
      }
      updated = updated.ToTwoState();
    }
    if (xprop_overlay_ != nullptr) {
      locals[lv.slot] = std::move(updated);
      RecordXPropOverlayLocalWrite(lv.slot, lv.width, static_cast<int64_t>(cl->dst_bit_offset),
                                   cl->write_width);
      return;
    }
    Logic4& dst = MutLocalSlot(lv.slot, locals);
    dst = updated;
    if (&dst != &locals[lv.slot]) {
      locals[lv.slot] = std::move(updated);
    }
  }
}

}  // namespace svpp::sim
