// =============================================================================
// libs/svpp_sim/src/dpi_export_runtime.cpp — DPI-C Open-Array & Export Runtime
// =============================================================================
//
// Implements the `svpp_sim` half of IEEE 1800-2023 §35 DPI-C:
//   - Open-array marshaling (`MarshalDpiOpenArrayIn` / `MarshalDpiOpenArrayOut`)
//     for both fixed unpacked `SimArray`s (preserving arbitrary `[left:right]`
//     bounds) and dynamic arrays (`HvlKind::kDynArray`).
//   - Full C->SV `export "DPI-C"` function & task invocation
//     (`Kernel::InvokeSubprogramFull`) with multi-arg `output`/`inout` writeback
//     and live signal/array state mutations.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

bool Kernel::Impl::MarshalDpiOpenArrayIn(const ir::SimDesign& design, const StateBuffer& state,
                                         const ir::SubprogramArgMeta& meta,
                                         const ir::IrExpr& arg_expr,
                                         const std::vector<Logic4>& caller_locals, uint64_t now,
                                         uint32_t rec_depth, DpiArgVal& out_val) {
  out_val.is_open_array = true;
  DpiOpenArrayData& oa = out_val.open_array;
  oa.elem_width = meta.width;
  oa.elem_signed = meta.is_signed;
  oa.elem_four_state = meta.four_state;
  oa.elem_dpi_type = meta.dpi_type;
  oa.elements.clear();
  oa.dims.clear();

  // Case 1: Fixed unpacked array (`SimArray`) passed by bare identifier (`ArrayReadExpr` with no
  // indices).
  if (const auto* aread = std::get_if<ir::ArrayReadExpr>(&arg_expr.node);
      aread != nullptr && aread->indices.empty() && aread->array.IsValid() &&
      aread->array.Index() < design.arrays.size()) {
    const ir::SimArray& arr = design.arrays[aread->array.Index()];
    oa.dims = arr.dims;
    oa.elem_width = arr.elem_width;
    oa.elem_signed = arr.elem_signed;
    oa.elem_four_state = arr.elem_four_state;
    oa.elements.reserve(arr.total_elems);
    for (uint32_t idx = 0; idx < arr.total_elems; ++idx) {
      if (meta.dir == ir::ArgDir::kOutput) {
        oa.elements.push_back(arr.elem_four_state ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                                  : Logic4::Zero(arr.elem_width, arr.elem_signed));
      } else {
        oa.elements.push_back(state.ReadArrayElem(aread->array, idx)
                                  .value_or(arr.elem_four_state
                                                ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                                : Logic4::Zero(arr.elem_width, arr.elem_signed)));
      }
    }
    return true;
  }

  // Case 2: Dynamic array (`HvlKind::kDynArray`) stored in `HvlHeap` via signal or local slot.
  bool is_dyn = false;
  if (const auto* sread = std::get_if<ir::SignalReadExpr>(&arg_expr.node);
      sread != nullptr && sread->signal.IsValid() &&
      sread->signal.Index() < design.signals.size()) {
    const ir::SimSignal& sig = design.signals[sread->signal.Index()];
    if (sig.hvl_kind == ir::HvlKind::kDynArray) {
      is_dyn = true;
      oa.elem_width = sig.hvl_elem_width;
      oa.elem_signed = sig.hvl_elem_signed;
    }
  } else if (const auto* lread = std::get_if<ir::LocalReadExpr>(&arg_expr.node);
             lread != nullptr && current_local_metas_ != nullptr &&
             lread->slot < current_local_metas_->size()) {
    const ir::LocalSlotMeta& lm = (*current_local_metas_)[lread->slot];
    if (lm.hvl_kind == ir::HvlKind::kDynArray) {
      is_dyn = true;
      oa.elem_width = lm.hvl_elem_width;
      oa.elem_signed = lm.hvl_elem_signed;
    }
  }

  if (is_dyn) {
    const EvalVal hv = EvalExpr(design, state, arg_expr, caller_locals, now, rec_depth + 1, 64);
    const auto handle = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
    if (const DynArraySlot* slot = hvl_heap.GetDynArray(handle); slot != nullptr) {
      const auto n = static_cast<uint32_t>(slot->elems.size());
      oa.dims.push_back(ir::ArrayDimInfo{
          .left = 0,
          .right = (n > 0u) ? static_cast<int32_t>(n - 1u) : -1,
          .count = n,
      });
      oa.elements.reserve(n);
      for (uint32_t idx = 0; idx < n; ++idx) {
        oa.elements.push_back(slot->elems[idx].bits.Resize(oa.elem_width, oa.elem_signed));
      }
      return true;
    }
    oa.dims.push_back(ir::ArrayDimInfo{.left = 0, .right = -1, .count = 0});
    return true;
  }

  return false;
}

void Kernel::Impl::MarshalDpiOpenArrayOut(const ir::SimDesign& design, StateBuffer& mut_state,
                                          const ir::SubprogramArgMeta& meta, const ir::IrLvalue& lv,
                                          const std::vector<Logic4>& caller_locals,
                                          const DpiArgVal& in_val) {
  if (meta.dir == ir::ArgDir::kInput || !in_val.is_open_array) {
    return;
  }
  const DpiOpenArrayData& oa = in_val.open_array;

  // Case 1: Fixed unpacked `SimArray` target.
  if (const auto* alv = std::get_if<ir::ArrayLval>(&lv.target);
      alv != nullptr && alv->indices.empty() && alv->array.IsValid() &&
      alv->array.Index() < design.arrays.size()) {
    const ir::SimArray& arr = design.arrays[alv->array.Index()];
    const uint32_t n =
        std::min<uint32_t>(arr.total_elems, static_cast<uint32_t>(oa.elements.size()));
    for (uint32_t idx = 0; idx < n; ++idx) {
      CommitArrayWrite(mut_state, alv->array, idx,
                       oa.elements[idx].Resize(arr.elem_width, arr.elem_signed));
    }
    return;
  }

  // Case 2: Dynamic array handle target (signal or local).
  uint32_t handle = 0;
  if (const auto* slv = std::get_if<ir::SignalLval>(&lv.target);
      slv != nullptr && slv->signal.IsValid() && slv->signal.Index() < design.signals.size() &&
      design.signals[slv->signal.Index()].hvl_kind == ir::HvlKind::kDynArray) {
    if (const auto cur = mut_state.ReadEffective(slv->signal); cur.has_value()) {
      handle = static_cast<uint32_t>(cur->ToU64().value_or(0));
    }
  } else if (const auto* llv = std::get_if<ir::LocalLval>(&lv.target);
             llv != nullptr && lv.hvl_kind == ir::HvlKind::kDynArray &&
             llv->slot < caller_locals.size()) {
    handle = static_cast<uint32_t>(caller_locals[llv->slot].ToU64().value_or(0));
  }

  if (handle != 0u) {
    if (DynArraySlot* slot = hvl_heap.GetDynArray(handle); slot != nullptr) {
      const size_t n = std::min(slot->elems.size(), oa.elements.size());
      for (size_t idx = 0; idx < n; ++idx) {
        slot->elems[idx] =
            HvlValue::FromLogic(oa.elements[idx].Resize(slot->elem_width, slot->elem_signed));
      }
    }
  }
}

Result<Logic4> Kernel::InvokeSubprogramFull(uint32_t subprogram_id, std::vector<Logic4>& args) {
  if (subprogram_id >= design_.subprograms.size()) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        fmt::format("invalid subprogram ID {} in InvokeSubprogramFull", subprogram_id)));
  }
  const ir::SimSubprogram& sub = design_.subprograms[subprogram_id];
  if (sub.is_dpi_import) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        fmt::format("cannot invoke DPI import '{}' via InvokeSubprogramFull", sub.full_path)));
  }

  if (!impl_->CheckRecursionDepth(sub.full_path, sub.loc)) {
    if (impl_->runtime_error.has_value()) {
      Error err = std::move(*impl_->runtime_error);
      impl_->runtime_error.reset();
      return std::unexpected(std::move(err));
    }
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "recursion depth exceeded"));
  }

  std::vector<Logic4> flocs;
  flocs.reserve(sub.locals.size());
  for (const ir::LocalSlotMeta& m : sub.locals) {
    flocs.push_back(impl_->AllocInitialLocalValue(m));
  }

  // Ensure `args` vector has at least `sub.args.size()` entries for output writeback.
  if (args.size() < sub.args.size()) {
    const size_t old_n = args.size();
    args.resize(sub.args.size());
    for (size_t i = old_n; i < sub.args.size(); ++i) {
      args[i] = sub.args[i].four_state ? Logic4::AllX(sub.args[i].width, sub.args[i].is_signed)
                                       : Logic4::Zero(sub.args[i].width, sub.args[i].is_signed);
    }
  }

  // Bind `input` / `inout` / `ref` arguments with full 4-state fidelity.
  for (size_t i = 0; i < sub.args.size(); ++i) {
    if (sub.args[i].dir != ir::ArgDir::kOutput) {
      const uint32_t slot = sub.args[i].local_slot;
      if (slot < flocs.size()) {
        flocs[slot] = args[i].Resize(sub.args[i].width, sub.args[i].is_signed);
      }
    }
  }

  StateBuffer* prev_mut = impl_->mut_state_for_calls_;
  const auto* prev_local_metas = impl_->current_local_metas_;
  std::vector<Logic4>* prev_caller_locs = impl_->caller_locals_for_calls_;
  const std::vector<Logic4>* prev_locals_base = impl_->current_locals_base_;
  std::vector<uint32_t>* prev_shared_cells = impl_->current_shared_cells_;
  const std::string_view prev_sub_path = impl_->current_subprogram_full_path_;
  const std::optional<uint32_t> prev_sub_id = impl_->current_subprogram_id_;
  const ScopeId prev_exec_scope = impl_->current_exec_scope_;
  const auto* prev_refs = impl_->active_ref_bindings_;

  struct ScopedDepthGuard {
    uint32_t& d;
    explicit ScopedDepthGuard(uint32_t& depth) noexcept : d(depth) { ++d; }
    ~ScopedDepthGuard() noexcept { --d; }
  } depth_guard{impl_->sync_call_depth};

  std::vector<uint32_t> flocs_shared_cells;
  impl_->mut_state_for_calls_ = &state_;
  impl_->current_local_metas_ = &sub.locals;
  impl_->caller_locals_for_calls_ = &flocs;
  impl_->current_locals_base_ = &flocs;
  impl_->current_shared_cells_ = &flocs_shared_cells;
  impl_->current_subprogram_full_path_ = sub.full_path;
  impl_->current_subprogram_id_ = subprogram_id;
  if (sub.owner_scope.IsValid()) {
    impl_->current_exec_scope_ = sub.owner_scope;
  }
  impl_->active_ref_bindings_ = nullptr;

  bool returned = false;
  bool broke = false;
  bool continued = false;
  for (const ir::IrStmtPtr& st : sub.body) {
    impl_->ExecSyncStmt(design_, state_, *st, sub, flocs, now_, impl_->sync_call_depth, returned,
                        broke, continued);
    if (returned || impl_->runtime_error.has_value() || impl_->stop_requested) {
      break;
    }
  }

  impl_->active_ref_bindings_ = prev_refs;
  impl_->current_exec_scope_ = prev_exec_scope;
  impl_->current_subprogram_id_ = prev_sub_id;
  impl_->current_subprogram_full_path_ = prev_sub_path;
  impl_->current_shared_cells_ = prev_shared_cells;
  impl_->current_locals_base_ = prev_locals_base;
  impl_->caller_locals_for_calls_ = prev_caller_locs;
  impl_->current_local_metas_ = prev_local_metas;
  impl_->mut_state_for_calls_ = prev_mut;

  if (impl_->runtime_error.has_value()) {
    Error err = std::move(*impl_->runtime_error);
    impl_->runtime_error.reset();
    return std::unexpected(std::move(err));
  }

  // Write back `output` / `inout` / `ref` argument values into `args` (preserving 4-state X/Z).
  for (size_t i = 0; i < sub.args.size(); ++i) {
    if (sub.args[i].dir != ir::ArgDir::kInput) {
      const uint32_t slot = sub.args[i].local_slot;
      if (slot < flocs.size()) {
        args[i] = flocs[slot].Resize(sub.args[i].width, sub.args[i].is_signed);
      }
    }
  }

  if (sub.returns_void || sub.is_task || sub.return_slot >= flocs.size()) {
    return Logic4::Zero(1);
  }
  return flocs[sub.return_slot].Resize(sub.return_width, sub.return_signed);
}

}  // namespace svpp::sim
