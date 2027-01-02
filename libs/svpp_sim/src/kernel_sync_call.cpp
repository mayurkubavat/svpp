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

namespace {

struct ScopedDepth {
  uint32_t& depth;
  explicit ScopedDepth(uint32_t& d) noexcept : depth(d) { ++depth; }
  ~ScopedDepth() noexcept { --depth; }
};

[[nodiscard]] ir::HvlKind InnerSeqKind(const ir::LocalSlotMeta& slot_meta,
                                       bool is_first_inner) noexcept {
  if (is_first_inner && (slot_meta.hvl_elem_kind == ir::HvlKind::kQueue ||
                         slot_meta.hvl_elem_kind == ir::HvlKind::kDynArray)) {
    return slot_meta.hvl_elem_kind;
  }
  return ir::HvlKind::kDynArray;
}

template <typename Impl>
bool RunSyncSubprogram(Impl& self, const ir::SimDesign& design, const StateBuffer& state,
                       uint32_t sub_id, const std::vector<ir::IrExprPtr>& args,
                       const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                       const std::vector<Logic4>& caller_locals,
                       std::vector<Logic4>* explicit_caller, std::vector<Logic4>& flocs,
                       uint64_t now, uint32_t rec_depth, bool switch_scope,
                       std::optional<ObjectId> callee_this,
                       std::span<const ir::HvlKind> override_arg_hvl_kinds = {},
                       bool args_pre_marshaled = false, SourceLoc call_loc = SourceLoc::Unknown(),
                       bool* out_return_slot_escaped = nullptr,
                       std::span<detail::PreEvaluatedArg> pre_eval_args = {}) {
  const ir::SimSubprogram& sub = design.subprograms[sub_id];
  ScopedDepth depth_guard{self.sync_call_depth};
  if (!pre_eval_args.empty()) {
    detail::BindPreEvaluatedCallArgs(self, sub, sub_id, pre_eval_args, flocs, args_pre_marshaled);
  } else if (!detail::BindIrCallArgs(self, design, state, sub, sub_id, args, arg_lvals,
                                     caller_locals, flocs, now, rec_depth, override_arg_hvl_kinds,
                                     args_pre_marshaled)) {
    return false;
  }
  const auto captured_out =
      self.CaptureOutTargets(sub, arg_lvals, design, state, caller_locals, now, rec_depth + 1u);
  std::vector<Logic4>* ref_caller =
      (explicit_caller != nullptr) ? explicit_caller : self.caller_locals_for_calls_;
  const auto ref_bindings =
      self.BuildRefBindings(sub, arg_lvals, ref_caller, std::nullopt, design, state, now);
  bool returned = false, broke = false, continued = false;
  std::vector<uint32_t> shared_cells;
  const auto* saved_metas = self.current_local_metas_;
  std::vector<Logic4>* saved_caller = self.caller_locals_for_calls_;
  const std::vector<Logic4>* saved_base = self.current_locals_base_;
  std::vector<uint32_t>* saved_shared = self.current_shared_cells_;
  const bool proc_before =
      self.current_proc_.IsValid() && self.current_proc_.Index() < self.procs.size();
  const bool saved_caller_is_proc =
      proc_before && saved_caller == &self.procs[self.current_proc_.Index()].locals;
  const bool saved_base_is_proc =
      proc_before && saved_base == &self.procs[self.current_proc_.Index()].locals;
  const bool saved_shared_is_proc =
      proc_before && saved_shared == &self.procs[self.current_proc_.Index()].shared_local_cells;
  const std::string_view saved_path = self.current_subprogram_full_path_;
  const std::optional<uint32_t> saved_sub_id = self.current_subprogram_id_;
  const ScopeId saved_scope = self.current_exec_scope_;
  const auto* saved_refs = self.active_ref_bindings_;
  const ObjectId saved_this = self.current_this_;
  self.current_local_metas_ = &sub.locals;
  self.caller_locals_for_calls_ = &flocs;
  self.current_locals_base_ = &flocs;
  self.current_shared_cells_ = &shared_cells;
  self.current_subprogram_full_path_ = sub.full_path;
  self.current_subprogram_id_ = sub_id;
  if (switch_scope && sub.owner_scope.IsValid()) {
    self.current_exec_scope_ = sub.owner_scope;
  }
  if (callee_this.has_value()) {
    self.current_this_ = *callee_this;
  }
  self.active_ref_bindings_ = ref_bindings.empty() ? nullptr : &ref_bindings;
  {
    const typename Impl::ScopedSvCallFrame frame_guard(self.sv_call_stack_, sub.full_path,
                                                       call_loc.IsKnown() ? call_loc : sub.loc);
    const typename Impl::ScopedTemplateContext tmpl_guard(self, std::span<const SignalId>{},
                                                          std::span<const ArrayId>{});
    for (const ir::IrStmtPtr& st : sub.body) {
      self.ExecSyncStmt(design, state, *st, sub, flocs, now, rec_depth + 1u, returned, broke,
                        continued);
      if (returned || self.ShouldHaltExecution()) {
        break;
      }
    }
    if (self.runtime_error.has_value()) {
      self.AttachSvCallStackIfNeeded(design, *self.runtime_error);
    }
  }
  if (!shared_cells.empty()) {
    flocs = self.SnapshotEffectiveLocals(flocs, shared_cells);
  }
  if (out_return_slot_escaped != nullptr) {
    *out_return_slot_escaped =
        (!sub.returns_void && sub.return_slot < shared_cells.size() &&
         shared_cells[sub.return_slot] != 0u);
  }
  const bool proc_after =
      self.current_proc_.IsValid() && self.current_proc_.Index() < self.procs.size();
  self.active_ref_bindings_ = saved_refs;
  self.current_this_ = saved_this;
  self.current_exec_scope_ = saved_scope;
  self.current_subprogram_id_ = saved_sub_id;
  self.current_subprogram_full_path_ = saved_path;
  self.current_shared_cells_ = (saved_shared_is_proc && proc_after)
                                   ? &self.procs[self.current_proc_.Index()].shared_local_cells
                                   : saved_shared;
  self.current_locals_base_ = (saved_base_is_proc && proc_after)
                                  ? &self.procs[self.current_proc_.Index()].locals
                                  : saved_base;
  self.caller_locals_for_calls_ = (saved_caller_is_proc && proc_after)
                                      ? &self.procs[self.current_proc_.Index()].locals
                                      : saved_caller;
  self.current_local_metas_ = saved_metas;
  if (self.ShouldHaltExecution()) {
    return false;
  }
  std::vector<Logic4>* out_clocs =
      (explicit_caller != nullptr) ? explicit_caller : self.caller_locals_for_calls_;
  if (!captured_out.empty() && (self.mut_state_for_calls_ != nullptr || out_clocs != nullptr)) {
    std::vector<Logic4> dummy_locs;
    std::vector<Logic4>& clocs = (out_clocs != nullptr) ? *out_clocs : dummy_locs;
    self.CommitCapturedOutArgs(design, self.mut_state_for_calls_, state, sub, captured_out, flocs,
                               clocs, now, self.current_proc_);
    if (self.mut_state_for_calls_ != nullptr) {
      for (size_t i = 0u; i < sub.args.size() && i < arg_lvals.size(); ++i) {
        const uint32_t slot = sub.args[i].local_slot;
        const bool already_sliced =
            (i < captured_out.size() && captured_out[i].has_value() &&
             (captured_out[i]->kind == Impl::CapturedOutTarget::Kind::kArraySlice ||
              captured_out[i]->kind == Impl::CapturedOutTarget::Kind::kArraySliceOob));
        if (!already_sliced &&
            (sub.args[i].dir == ir::ArgDir::kOutput || sub.args[i].dir == ir::ArgDir::kInout) &&
            arg_lvals[i].has_value() && slot < sub.locals.size() && slot < flocs.size()) {
          (void)self.WritebackContainerToFixedArray(design, *self.mut_state_for_calls_,
                                                    *arg_lvals[i], sub.locals[slot], flocs[slot],
                                                    clocs, now, rec_depth);
        }
      }
    }
  }
  return true;
}

}  // namespace

Logic4 Kernel::Impl::MarshalFixedArrayToContainer(const ir::SimDesign& design,
                                                  const StateBuffer& state,
                                                  const ir::ArrayReadExpr& ar,
                                                  const ir::LocalSlotMeta& slot_meta,
                                                  const std::vector<Logic4>& caller_locals,
                                                  uint64_t now, uint32_t rec_depth) {
  const ArrayId ra = ResolveActiveArray(ar.array);
  const ir::SimArray& arr = design.arrays[ra.Index()];
  const auto prefix =
      EvalArrayPrefixLinear(design, state, arr, ar.indices, caller_locals, now, rec_depth);
  if (!prefix.has_value()) {
    return AllocInitialLocalValue(slot_meta);
  }
  const size_t start_dim = ar.indices.size();
  const bool use_formal =
      (slot_meta.hvl_elem_width > 0u && arr.hvl_elem_kind == ir::HvlKind::kNone);
  const uint32_t elem_w = use_formal ? slot_meta.hvl_elem_width : arr.elem_width;
  const bool elem_sg = use_formal ? slot_meta.hvl_elem_signed : arr.elem_signed;
  const bool elem_4s = use_formal ? slot_meta.hvl_elem_four_state : arr.elem_four_state;

  const auto build_dim = [&](auto&& rec, size_t d, uint32_t lin_prefix) -> uint32_t {
    const bool is_outer = (d == start_dim);
    const bool is_leaf = (d + 1u == arr.dims.size());
    const ir::HvlKind ck =
        is_outer ? slot_meta.hvl_kind : InnerSeqKind(slot_meta, d == start_dim + 1u);
    uint32_t count = arr.dims[d].count;
    if (is_outer && ck == ir::HvlKind::kQueue && slot_meta.queue_capacity > 0u &&
        count > slot_meta.queue_capacity) {
      count = slot_meta.queue_capacity;
      EmitStdout(
          "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
    }
    std::vector<HvlValue> vals;
    vals.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
      const uint32_t lin = lin_prefix * arr.dims[d].count + i;
      if (is_leaf) {
        const std::optional<Logic4> ov =
            (xprop_overlay_ != nullptr) ? ReadXPropOverlayArr(ra, lin) : std::nullopt;
        Logic4 v =
            ov.has_value() ? *ov : ReadArrayElemWithOverlay(state, ra, lin).value_or(arr.elem_init);
        Logic4 resized = std::move(v).ResizeForAssign(elem_w, elem_sg);
        if (!elem_4s && !resized.IsKnown()) {
          resized = resized.ToTwoState();
        }
        vals.push_back(HvlValue::FromLogic(std::move(resized)));
      } else {
        vals.push_back(HvlValue::FromHandle(rec(rec, d + 1u, lin)));
      }
    }
    const bool is_h = !is_leaf || detail::IsGcTracedHvlKind(arr.hvl_elem_kind);
    const ir::HvlKind ek = is_leaf ? arr.hvl_elem_kind : InnerSeqKind(slot_meta, is_outer);
    const std::vector<uint32_t> offs =
        is_leaf ? arr.embedded_handle_offsets : std::vector<uint32_t>{};
    const std::vector<ir::HvlKind> ekinds =
        is_leaf ? slot_meta.embedded_handle_kinds : std::vector<ir::HvlKind>{};
    const uint32_t elem_cap = is_outer ? slot_meta.elem_queue_capacity : 0u;
    const PackedElemKind pk = ComputePackedElemKind(is_leaf ? elem_w : 64u, is_leaf && elem_4s,
                                                    false, is_h, ek, !offs.empty());
    if (!CheckHeapBudget(static_cast<uint64_t>(vals.size()) * PackedElemStrideBytes(pk))) {
      return 0u;
    }
    if (ck == ir::HvlKind::kQueue) {
      const uint32_t h = hvl_heap.AllocQueue(is_leaf ? elem_w : 64u, is_leaf ? elem_sg : false,
                                             false, is_outer ? slot_meta.queue_capacity : 0u, is_h,
                                             offs, elem_cap, ek, ekinds, is_leaf && elem_4s);
      if (auto* q = hvl_heap.GetQueue(h); q != nullptr) {
        q->AssignFromBoxed(std::move(vals));
        return h;
      }
    } else {
      const auto bounds = is_outer ? detail::FixedArrayBoundsOf(slot_meta) : std::nullopt;
      const uint32_t h =
          hvl_heap.AllocDynArray(is_leaf ? elem_w : 64u, is_leaf ? elem_sg : false, false, 0u,
                                 is_leaf && elem_4s, bounds ? bounds->first : 0,
                                 bounds ? bounds->second : false, is_h, offs, elem_cap, ek, ekinds);
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        da->AssignFromBoxed(std::move(vals));
        return h;
      }
    }
    ReportHeapLimitIfExceeded();
    return 0u;
  };
  return Logic4::FromU64(64u, build_dim(build_dim, start_dim, *prefix), false);
}

bool Kernel::Impl::WritebackContainerToFixedArray(const ir::SimDesign& design, StateBuffer& state,
                                                  const ir::IrLvalue& lv,
                                                  const ir::LocalSlotMeta& slot_meta,
                                                  const Logic4& src_handle,
                                                  const std::vector<Logic4>& caller_locals,
                                                  uint64_t now, uint32_t rec_depth) {
  const auto* alv = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
  if (alv == nullptr || alv->slice.has_value() ||
      (slot_meta.hvl_kind != ir::HvlKind::kQueue && slot_meta.hvl_kind != ir::HvlKind::kDynArray)) {
    return false;
  }
  const ArrayId ra = ResolveActiveArray(alv->array);
  return WriteContainerToSimArray(design, state, ra, alv->indices, src_handle, slot_meta.hvl_kind,
                                  caller_locals, now, rec_depth);
}

Kernel::Impl::EvalVal Kernel::Impl::EvalPureOrMutatingFunc(
    const ir::SimDesign& design, const StateBuffer& state, const ir::FuncCallIrExpr& call,
    const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth,
    const std::vector<std::optional<ir::IrLvalue>>* override_arg_lvals,
    std::optional<ObjectId> callee_this, std::span<const ir::HvlKind> override_arg_hvl_kinds,
    bool args_pre_marshaled, std::span<detail::PreEvaluatedArg> pre_eval_args) {
  std::optional<detail::PendingMarshaledCall> popped_marshaled;
  if (pre_eval_args.empty() && args_pre_marshaled && call.args.empty() &&
      !pending_marshaled_calls_.empty() &&
      pending_marshaled_calls_.back().subprogram_id == call.subprogram_id) {
    popped_marshaled.emplace(std::move(pending_marshaled_calls_.back()));
    pending_marshaled_calls_.pop_back();
    pre_eval_args = popped_marshaled->args.Span();
  }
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
  const auto& effective_lvals =
      (override_arg_lvals != nullptr) ? *override_arg_lvals : call.arg_lvals;
  std::vector<Logic4> flocs;
  bool return_slot_escaped = false;
  if (!RunSyncSubprogram(*this, design, state, call.subprogram_id, call.args, effective_lvals,
                         caller_locals, nullptr, flocs, now, rec_depth, true, callee_this,
                         override_arg_hvl_kinds, args_pre_marshaled, SourceLoc::Unknown(),
                         &return_slot_escaped, pre_eval_args)) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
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
                   .logic = std::move(flocs[sub.return_slot]),
                   .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  Logic4& ret_slot = flocs[sub.return_slot];
  Logic4 ret_bits =
      (ret_slot.Width() == sub.return_width && ret_slot.IsSigned() == sub.return_signed)
          ? std::move(ret_slot)
          : ret_slot.Resize(sub.return_width, sub.return_signed);
  const bool is_fresh =
      (!return_slot_escaped && ret_hk == ir::HvlKind::kDynArray &&
       ret_bits.ToU64().value_or(0) != 0u);
  return EvalVal{.is_string = false,
                 .is_fresh_temp_container = is_fresh,
                 .logic = std::move(ret_bits),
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
          if (const auto* lv = std::get_if<ir::LocalLval>(&node.lhs.target);
              lv != nullptr && !lv->slice.has_value() && node.lhs.hvl_kind == ir::HvlKind::kNone &&
              !node.lhs.is_real && !std::holds_alternative<ir::StreamIrExpr>(node.rhs->node)) {
            const bool is_ref_slot = (active_ref_bindings_ != nullptr &&
                                      lv->slot < active_ref_bindings_->size() &&
                                      (*active_ref_bindings_)[lv->slot].has_value());
            const ir::LocalSlotMeta* lm =
                (lv->slot < sub.locals.size()) ? &sub.locals[lv->slot] : nullptr;
            if (!is_ref_slot &&
                (lm == nullptr || (lm->hvl_kind == ir::HvlKind::kNone && !lm->is_real &&
                                   lm->embedded_handle_kinds.empty()))) {
              EvalVal rhs =
                  EvalExpr(design, state, *node.rhs, locals, now, rec_depth, node.lhs.width);
              if (rhs.is_real) [[unlikely]] {
                CoerceAssignRhs(design, node.lhs, rhs);
              }
              WriteLocalLval(*lv, std::move(rhs.logic), locals, design, state, now, rec_depth);
              return;
            }
          }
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
              const ir::LocalSlotMeta* lm =
                  lv->slot < sub.locals.size() ? &sub.locals[lv->slot] : nullptr;
              WriteLocalLval(*lv,
                             CloneContainerIfNeeded(
                                 ir::HvlKind::kQueue, ir::HvlKind::kQueue, qh,
                                 lm ? lm->queue_capacity : 0u, std::nullopt, 0u,
                                 lm ? std::optional<bool>(lm->hvl_elem_four_state) : std::nullopt),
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
            const auto* lv = std::get_if<ir::LocalLval>(&node.lhs.target);
            const bool is_ref_slot = (lv != nullptr && active_ref_bindings_ != nullptr &&
                                      lv->slot < active_ref_bindings_->size() &&
                                      (*active_ref_bindings_)[lv->slot].has_value());
            if (lv != nullptr && !is_ref_slot) {
              const ir::LocalSlotMeta* lm =
                  (lv->slot < sub.locals.size()) ? &sub.locals[lv->slot] : nullptr;
              if (rhs.is_string && lhs_hk == ir::HvlKind::kString) {
                WriteLocalLval(*lv, Logic4::FromU64(64, InternLocalString(rhs.str), false), locals,
                               design, state, now, rec_depth);
              } else if (lhs_hk != ir::HvlKind::kAssocArray && lhs_hk != ir::HvlKind::kQueue &&
                         lhs_hk != ir::HvlKind::kDynArray) {
                WriteLocalLval(*lv, std::move(rhs.logic), locals, design, state, now, rec_depth);
              } else {
                const ir::HvlKind rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
                WriteLocalLval(
                    *lv,
                    CloneContainerIfNeeded(
                        lhs_hk, rhs_hk, rhs.logic, lm ? lm->queue_capacity : 0u,
                        lm ? detail::FixedArrayBoundsOf(*lm) : std::nullopt, 0u,
                        lm ? std::optional<bool>(lm->hvl_elem_four_state) : std::nullopt),
                    locals, design, state, now, rec_depth);
              }
            } else if (mut_state_for_calls_ != nullptr) {
              const ir::HvlKind rhs_hk = ResolveReceiverHvlKind(design, rhs, *node.rhs);
              CommitBlockingLvalue(
                  design, *mut_state_for_calls_, node.lhs, rhs.logic, locals, now, current_proc_,
                  rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt, rhs_hk,
                  rhs.is_fresh_temp_container);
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
              SetLocalSlotAndNotify(sub.return_slot, locals,
                                    Logic4::FromU64(64, InternLocalString(rv.str), false));
            } else if (sub.return_slot < sub.locals.size() &&
                       (sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kDynArray ||
                        sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kQueue ||
                        sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kAssocArray)) {
              const ir::LocalSlotMeta& rm = sub.locals[sub.return_slot];
              SetLocalSlotAndNotify(
                  sub.return_slot, locals,
                  CloneContainerIfNeeded(rm.hvl_kind, ResolveReceiverHvlKind(design, rv, *node.value),
                                         rv.logic, rm.queue_capacity, detail::FixedArrayBoundsOf(rm),
                                         0u, rm.hvl_elem_four_state, {},
                                         rv.is_fresh_temp_container));
            } else if (sub.return_is_real) {
              const double dv = EvalValAsDouble(rv);
              SetLocalSlotAndNotify(sub.return_slot, locals,
                                    Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false));
            } else {
              SetLocalSlotAndNotify(sub.return_slot, locals,
                                    rv.logic.Resize(sub.return_width, sub.return_signed));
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
            std::vector<Logic4> nlocs;
            (void)RunSyncSubprogram(*this, design, state, node.subprogram_id, node.args,
                                    node.arg_lvals, locals, &locals, nlocs, now, rec_depth, false,
                                    std::nullopt, {}, false, stmt.loc);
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
        } else if constexpr (std::is_same_v<T, ir::DisableForkIrStmt>) {
          DisableDescendants(current_proc_);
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
        } else if constexpr (std::is_same_v<T, ir::HdlXmrOpIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            ExecHdlXmrOpStmt(design, *mut_state_for_calls_, node, locals, now, current_proc_);
          }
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

Logic4 Kernel::Impl::CloneInputArgIfNeeded(uint32_t sub_id, size_t arg_idx,
                                           const ir::LocalSlotMeta& slot_meta, ir::HvlKind src_hk,
                                           const Logic4& rhs, bool src_is_fresh_temp,
                                           bool allow_elide) {
  const auto is_cont = [](ir::HvlKind k) noexcept {
    return k == ir::HvlKind::kDynArray || k == ir::HvlKind::kQueue ||
           k == ir::HvlKind::kAssocArray;
  };
  const ir::HvlKind dst_hk = slot_meta.hvl_kind;
  const bool meta_ok = allow_elide && IsReadOnlyInputArg(sub_id, arg_idx) && is_cont(dst_hk) &&
                       slot_meta.unpacked_dims.size() <= 1u &&
                       slot_meta.embedded_handle_kinds.empty() &&
                       slot_meta.embedded_handle_offsets.empty();
  if (meta_ok) {
    const auto src_h = static_cast<uint32_t>(rhs.ToU64().value_or(0u));
    if (src_h == 0u) return rhs;
    const ir::HvlKind eff_src = is_cont(src_hk) ? src_hk : dst_hk;
    const auto elem_compat = [&](const auto& c) noexcept {
      return !is_cont(c.elem_kind) && c.elem_handle_kinds.empty() &&
             c.elem_handle_offsets.empty() &&
             (c.elem_is_handle || c.elem_string ||
              c.elem_four_state == slot_meta.hvl_elem_four_state);
    };
    if (eff_src == dst_hk) {
      if (dst_hk == ir::HvlKind::kDynArray) {
        const auto* src = hvl_heap.GetDynArray(src_h);
        if (src == nullptr) return rhs;
        const auto bounds = detail::FixedArrayBoundsOf(slot_meta);
        if ((!bounds ||
             (src->index_lo == bounds->first && src->index_descending == bounds->second)) &&
            elem_compat(*src)) {
          return rhs;
        }
      } else if (dst_hk == ir::HvlKind::kQueue) {
        const auto* src = hvl_heap.GetQueue(src_h);
        if (src == nullptr) return rhs;
        uint32_t eff_cap = slot_meta.queue_capacity;
        if (eff_cap == 0u && !slot_meta.unpacked_dims.empty() &&
            slot_meta.unpacked_dims[0].kind == ir::HvlKind::kQueue) {
          eff_cap = slot_meta.unpacked_dims[0].queue_capacity;
        }
        if ((eff_cap == 0u || src->Size() <= eff_cap) && elem_compat(*src)) return rhs;
      } else if (dst_hk == ir::HvlKind::kAssocArray) {
        const auto* src = hvl_heap.GetAssocArray(src_h);
        if (src == nullptr || (src->elem_fixed_size == 0u && elem_compat(*src))) return rhs;
      }
    }
  }
  return CloneContainerIfNeeded(dst_hk, src_hk, rhs, slot_meta.queue_capacity,
                                detail::FixedArrayBoundsOf(slot_meta), 0u,
                                slot_meta.hvl_elem_four_state, slot_meta.unpacked_dims,
                                src_is_fresh_temp);
}

}  // namespace svpp::sim
