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

/// @file dpi_export_runtime.cpp
/// @brief IEEE 1800-2023 §35 DPI-C open-array marshaling, export dispatch, and context-task fiber
/// runtime.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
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
  oa.str_elements.clear();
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
        oa.elements.push_back(ReadArrayElemWithOverlay(state, aread->array, idx)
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
      const bool is_str_arr = slot->elem_string || oa.elem_dpi_type == ir::DpiTypeKind::kString;
      if (is_str_arr) {
        oa.elem_dpi_type = ir::DpiTypeKind::kString;
        oa.str_elements.reserve(n);
        oa.elements.reserve(n);
        for (uint32_t idx = 0; idx < n; ++idx) {
          oa.str_elements.push_back(
              (meta.dir == ir::ArgDir::kOutput)
                  ? std::string{}
                  : (slot->elems[idx].is_string ? slot->elems[idx].str : std::string{}));
          oa.elements.push_back(Logic4::Zero(1, false));
        }
      } else {
        oa.elements.reserve(n);
        for (uint32_t idx = 0; idx < n; ++idx) {
          oa.elements.push_back(slot->elems[idx].bits.Resize(oa.elem_width, oa.elem_signed));
        }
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
  if (const auto* alv = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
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
    if (const auto cur = ReadEffectiveSignal(mut_state, slv->signal); cur.has_value()) {
      handle = static_cast<uint32_t>(cur->ToU64().value_or(0));
    }
  } else if (const auto* llv = std::get_if<ir::LocalLval>(&lv.target);
             llv != nullptr && lv.hvl_kind == ir::HvlKind::kDynArray &&
             llv->slot < caller_locals.size()) {
    handle = static_cast<uint32_t>(caller_locals[llv->slot].ToU64().value_or(0));
  }

  if (handle != 0u) {
    if (DynArraySlot* slot = hvl_heap.GetDynArray(handle); slot != nullptr) {
      if (slot->elem_string || oa.elem_dpi_type == ir::DpiTypeKind::kString) {
        const size_t n = std::min(slot->elems.size(), oa.str_elements.size());
        for (size_t idx = 0; idx < n; ++idx) {
          slot->elems[idx] = HvlValue::FromString(oa.str_elements[idx]);
        }
      } else {
        const size_t n = std::min(slot->elems.size(), oa.elements.size());
        for (size_t idx = 0; idx < n; ++idx) {
          slot->elems[idx] =
              HvlValue::FromLogic(oa.elements[idx].Resize(slot->elem_width, slot->elem_signed));
        }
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
    if (returned || impl_->ShouldHaltExecution()) {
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

Result<DpiArgVal> Kernel::InvokeSubprogramDpi(uint32_t subprogram_id,
                                              std::vector<DpiArgVal>& args) {
  if (subprogram_id >= design_.subprograms.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("invalid subprogram ID {} in InvokeSubprogramDpi", subprogram_id)));
  }
  const ir::SimSubprogram& sub = design_.subprograms[subprogram_id];
  if (sub.is_dpi_import) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        fmt::format("cannot invoke DPI import '{}' via InvokeSubprogramDpi", sub.full_path)));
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

  if (args.size() < sub.args.size()) {
    args.resize(sub.args.size());
  }
  for (size_t i = 0; i < sub.args.size(); ++i) {
    const uint32_t slot = sub.args[i].local_slot;
    if (slot >= flocs.size()) {
      continue;
    }
    if (sub.args[i].is_open_array && args[i].is_open_array && slot < sub.locals.size() &&
        sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray) {
      const DpiOpenArrayData& oa = args[i].open_array;
      const bool is_str =
          (oa.elem_dpi_type == ir::DpiTypeKind::kString) || sub.locals[slot].hvl_elem_is_string;
      const size_t cnt =
          is_str && !oa.str_elements.empty() ? oa.str_elements.size() : oa.elements.size();
      const uint32_t dh =
          impl_->hvl_heap.AllocDynArray(std::max<uint32_t>(1u, oa.elem_width), oa.elem_signed,
                                        is_str, static_cast<uint32_t>(cnt), oa.elem_four_state);
      if (DynArraySlot* ds = impl_->hvl_heap.GetDynArray(dh);
          ds != nullptr && sub.args[i].dir != ir::ArgDir::kOutput) {
        for (size_t idx = 0; idx < cnt && idx < ds->elems.size(); ++idx) {
          if (is_str) {
            ds->elems[idx] = HvlValue::FromString(
                idx < oa.str_elements.size() ? oa.str_elements[idx] : std::string{});
          } else {
            ds->elems[idx] =
                HvlValue::FromLogic(oa.elements[idx].Resize(ds->elem_width, ds->elem_signed));
          }
        }
      }
      flocs[slot] = Logic4::FromU64(64u, dh, false);
      continue;
    }
    if (sub.args[i].dir == ir::ArgDir::kOutput) {
      continue;
    }
    if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
      flocs[slot] = Logic4::FromU64(64u, impl_->InternLocalString(args[i].str), false);
    } else if (sub.args[i].is_real || sub.args[i].dpi_type == ir::DpiTypeKind::kReal ||
               sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal) {
      const double rv =
          args[i].is_real
              ? args[i].real_val
              : std::bit_cast<double>(args[i].bits.Resize(64, false).ToU64().value_or(0));
      flocs[slot] = Logic4::FromU64(64u, std::bit_cast<uint64_t>(rv), false);
    } else {
      flocs[slot] = args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed);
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
    if (returned || impl_->ShouldHaltExecution()) {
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

  for (size_t i = 0; i < sub.args.size(); ++i) {
    if (sub.args[i].dir == ir::ArgDir::kInput) {
      continue;
    }
    const uint32_t slot = sub.args[i].local_slot;
    if (slot >= flocs.size()) {
      continue;
    }
    if (sub.args[i].is_open_array && args[i].is_open_array && slot < sub.locals.size() &&
        sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray) {
      const auto dh = static_cast<uint32_t>(flocs[slot].ToU64().value_or(0));
      if (const DynArraySlot* ds = impl_->hvl_heap.GetDynArray(dh); ds != nullptr) {
        DpiOpenArrayData& oa = args[i].open_array;
        if (ds->elem_string || oa.elem_dpi_type == ir::DpiTypeKind::kString) {
          oa.str_elements.resize(ds->elems.size());
          for (size_t idx = 0; idx < ds->elems.size(); ++idx) {
            oa.str_elements[idx] = ds->elems[idx].is_string ? ds->elems[idx].str : std::string{};
          }
        } else {
          oa.elements.resize(ds->elems.size());
          for (size_t idx = 0; idx < ds->elems.size(); ++idx) {
            oa.elements[idx] = ds->elems[idx].bits.Resize(oa.elem_width, oa.elem_signed);
          }
        }
      }
      continue;
    }
    if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
      args[i].is_string = true;
      args[i].str = impl_->LookupLocalString(flocs[slot].ToU64().value_or(0));
    } else if (sub.args[i].is_real || sub.args[i].dpi_type == ir::DpiTypeKind::kReal ||
               sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal) {
      args[i].is_real = true;
      args[i].real_val = std::bit_cast<double>(flocs[slot].Resize(64, false).ToU64().value_or(0));
      args[i].bits = flocs[slot].Resize(64, false);
    } else {
      args[i].bits = flocs[slot].Resize(sub.args[i].width, sub.args[i].is_signed);
    }
  }

  DpiArgVal ret;
  if (sub.returns_void || sub.is_task || sub.return_slot >= flocs.size()) {
    ret.bits = Logic4::Zero(1);
    return ret;
  }
  if (sub.return_slot < sub.locals.size() &&
      sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kString) {
    ret.is_string = true;
    ret.str = impl_->LookupLocalString(flocs[sub.return_slot].ToU64().value_or(0));
    ret.bits = Logic4::Zero(1);
    return ret;
  }
  if (sub.return_is_real || sub.return_dpi_type == ir::DpiTypeKind::kReal ||
      sub.return_dpi_type == ir::DpiTypeKind::kShortReal) {
    ret.is_real = true;
    ret.real_val =
        std::bit_cast<double>(flocs[sub.return_slot].Resize(64, false).ToU64().value_or(0));
    ret.bits = flocs[sub.return_slot].Resize(64, false);
    return ret;
  }
  ret.bits = flocs[sub.return_slot].Resize(sub.return_width, sub.return_signed);
  return ret;
}

namespace {

[[nodiscard]] constexpr bool IsTwoStateDpiIntegralType(ir::DpiTypeKind kind) noexcept {
  switch (kind) {
    case ir::DpiTypeKind::kInt32:
    case ir::DpiTypeKind::kUint32:
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kBitVec:
    case ir::DpiTypeKind::kBitScalar:
      return true;
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kReal:
    case ir::DpiTypeKind::kShortReal:
    case ir::DpiTypeKind::kString:
    case ir::DpiTypeKind::kLogicVec:
    case ir::DpiTypeKind::kChandle:
    case ir::DpiTypeKind::kLogicScalar:
      return false;
  }
  return false;
}

[[nodiscard]] std::string FormatDpiArgTarget(const ir::SimSubprogram& sub, size_t arg_idx) {
  if (arg_idx < sub.args.size() && !sub.args[arg_idx].name.empty()) {
    return fmt::format("DPI import '{}' arg '{}'", sub.dpi_c_name, sub.args[arg_idx].name);
  }
  return fmt::format("DPI import '{}' arg #{}", sub.dpi_c_name, arg_idx);
}

}  // namespace

std::vector<DpiArgVal> Kernel::Impl::BuildDpiCallArgs(
    const ir::SimDesign& design, const StateBuffer& state, const ir::SimSubprogram& sub,
    const std::vector<ir::IrExprPtr>& args, const std::vector<Logic4>& caller_locals, uint64_t now,
    uint32_t rec_depth, bool warn_two_state_inputs) {
  std::vector<DpiArgVal> dpi_args;
  dpi_args.reserve(sub.args.size());
  for (size_t i = 0; i < sub.args.size(); ++i) {
    DpiArgVal dv;
    dv.bits = Logic4::Zero(sub.args[i].width, sub.args[i].is_signed);
    const bool arg_is_real = sub.args[i].is_real ||
                             sub.args[i].dpi_type == ir::DpiTypeKind::kReal ||
                             sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal;
    if (sub.args[i].is_open_array && i < args.size()) {
      (void)MarshalDpiOpenArrayIn(design, state, sub.args[i], *args[i], caller_locals, now,
                                  rec_depth, dv);
      if (warn_two_state_inputs && sub.args[i].dir != ir::ArgDir::kOutput &&
          IsTwoStateDpiIntegralType(sub.args[i].dpi_type)) {
        for (const Logic4& elem : dv.open_array.elements) {
          if (!elem.IsKnown()) {
            WarnTwoStateXLoss(design, FormatDpiArgTarget(sub, i), std::nullopt, std::nullopt, elem,
                              now);
            break;
          }
        }
      }
    } else if (sub.args[i].dir != ir::ArgDir::kOutput && i < args.size()) {
      const EvalVal av =
          EvalExpr(design, state, *args[i], caller_locals, now, rec_depth + 1, sub.args[i].width);
      dv.is_string = av.is_string || (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
      dv.is_real = av.is_real || arg_is_real;
      dv.real_val = dv.is_real ? EvalValAsDouble(av) : 0.0;
      dv.str = av.str;
      if (warn_two_state_inputs && !dv.is_string && !dv.is_real &&
          IsTwoStateDpiIntegralType(sub.args[i].dpi_type) && !av.logic.IsKnown()) {
        WarnTwoStateXLoss(design, FormatDpiArgTarget(sub, i), std::nullopt, std::nullopt, av.logic,
                          now);
      }
      dv.bits = dv.is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(dv.real_val), false)
                           : av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
    } else {
      dv.is_string = (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
      dv.is_real = arg_is_real;
    }
    dpi_args.push_back(std::move(dv));
  }
  return dpi_args;
}

std::string_view Kernel::Impl::ResolveDpiCallScope(const ir::SimDesign& design,
                                                   const ir::SimSubprogram& sub) const noexcept {
  if (sub.dpi_scope.IsValid() && sub.dpi_scope.Index() < design.scopes.size()) {
    return design.scopes[sub.dpi_scope.Index()].full_path;
  }
  if (current_exec_scope_.IsValid() && current_exec_scope_.Index() < design.scopes.size()) {
    return design.scopes[current_exec_scope_.Index()].full_path;
  }
  if (current_proc_.IsValid() && current_proc_.Index() < design.processes.size()) {
    const ScopeId psc = design.processes[current_proc_.Index()].scope;
    if (psc.IsValid() && psc.Index() < design.scopes.size()) {
      return design.scopes[psc.Index()].full_path;
    }
  }
  return {};
}

void Kernel::Impl::WritebackDpiCallOutputs(
    const ir::SimDesign& design, StateBuffer& state, const ir::SimSubprogram& sub,
    const std::vector<std::optional<ir::IrLvalue>>& arg_lvals, std::vector<Logic4>& caller_locals,
    const std::vector<DpiArgVal>& dpi_args, uint64_t now) {
  for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size() && i < dpi_args.size(); ++i) {
    const std::optional<ir::IrLvalue>& lv = arg_lvals[i];
    if (sub.args[i].dir == ir::ArgDir::kInput || !lv.has_value()) {
      continue;
    }
    if (sub.args[i].is_open_array && dpi_args[i].is_open_array) {
      MarshalDpiOpenArrayOut(design, state, sub.args[i], *lv, caller_locals, dpi_args[i]);
    } else if (sub.args[i].is_real || sub.args[i].dpi_type == ir::DpiTypeKind::kReal ||
               sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal) {
      const double rv =
          dpi_args[i].is_real
              ? dpi_args[i].real_val
              : std::bit_cast<double>(dpi_args[i].bits.Resize(64, false).ToU64().value_or(0));
      CommitBlockingLvalue(design, state, *lv,
                           Logic4::FromU64(64u, std::bit_cast<uint64_t>(rv), false), caller_locals,
                           now, current_proc_);
    } else {
      CommitBlockingLvalue(
          design, state, *lv, dpi_args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed),
          caller_locals, now, current_proc_,
          dpi_args[i].is_string ? std::optional<std::string_view>(dpi_args[i].str) : std::nullopt);
    }
  }
}

namespace {

template <typename ImplT>
void PushExportTaskFrame(ImplT& impl, const ir::SimDesign& design, ProcessId pid,
                         uint32_t export_sub_id, const std::vector<DpiArgVal>& export_args) {
  const ir::SimSubprogram& esub = design.subprograms[export_sub_id];
  std::vector<Logic4> callee_locals;
  callee_locals.reserve(esub.locals.size());
  for (const ir::LocalSlotMeta& m : esub.locals) {
    callee_locals.push_back(impl.AllocInitialLocalValue(m));
  }
  for (size_t i = 0; i < esub.args.size() && i < export_args.size(); ++i) {
    if (esub.args[i].dir == ir::ArgDir::kOutput) {
      continue;
    }
    const uint32_t slot = esub.args[i].local_slot;
    if (slot >= callee_locals.size()) {
      continue;
    }
    if (slot < esub.locals.size() && esub.locals[slot].hvl_kind == ir::HvlKind::kString) {
      callee_locals[slot] = Logic4::FromU64(64u, impl.InternLocalString(export_args[i].str), false);
    } else if (esub.args[i].is_real || esub.args[i].dpi_type == ir::DpiTypeKind::kReal ||
               esub.args[i].dpi_type == ir::DpiTypeKind::kShortReal) {
      const double rv =
          export_args[i].is_real
              ? export_args[i].real_val
              : std::bit_cast<double>(export_args[i].bits.Resize(64, false).ToU64().value_or(0));
      callee_locals[slot] = Logic4::FromU64(64u, std::bit_cast<uint64_t>(rv), false);
    } else {
      callee_locals[slot] = export_args[i].bits.Resize(esub.args[i].width, esub.args[i].is_signed);
    }
  }

  typename ImplT::ExecFrame tf;
  tf.kind = ImplT::ExecFrame::Kind::kTaskCall;
  tf.subprogram_id = export_sub_id;
  tf.index = 0;
  auto& tp = tf.EnsurePayload();
  tp.out_lvals = nullptr;
  tp.saved_locals = std::move(impl.procs[pid.Index()].locals);
  tp.saved_shared_local_cells = std::move(impl.procs[pid.Index()].shared_local_cells);
  tp.saved_this = impl.procs[pid.Index()].current_this;
  impl.procs[pid.Index()].locals = std::move(callee_locals);
  impl.procs[pid.Index()].shared_local_cells.clear();
  impl.procs[pid.Index()].PushTaskCallFrame(std::move(tf));
  impl.RegisterGcHvlProc(pid);
}

}  // namespace

Status Kernel::Impl::StartOrResumeDpiTaskFiber(
    const ir::SimDesign& design, StateBuffer& state, ProcessId pid, const ir::SimSubprogram& sub,
    const std::vector<ir::IrExprPtr>& args,
    const std::vector<std::optional<ir::IrLvalue>>& arg_lvals, uint64_t now) {
  if (owner_kernel_ == nullptr || owner_kernel_->dpi_ == nullptr) {
    (void)EvalDpiCall(design, state, sub, args, arg_lvals, procs[pid.Index()].locals, now, 0);
    return runtime_error.has_value() ? std::unexpected(*runtime_error) : OkStatus();
  }
  std::vector<DpiArgVal> dpi_args =
      BuildDpiCallArgs(design, state, sub, args, procs[pid.Index()].locals, now, 0);
  const std::string_view scope_path = ResolveDpiCallScope(design, sub);

  FlushStdout();
  DpiFiberYield first_yield;
  auto session = owner_kernel_->dpi_->StartImportTaskFiber(sub, scope_path, dpi_args, first_yield);
  if (session == nullptr) {
    // Dispatcher does not require fiber execution; fall back to synchronous DPI call.
    // Input 2-state X-loss warnings were already emitted during `BuildDpiCallArgs()` above.
    (void)EvalDpiCall(design, state, sub, args, arg_lvals, procs[pid.Index()].locals, now, 0,
                      /*warn_two_state_inputs=*/false);
    return runtime_error.has_value() ? std::unexpected(*runtime_error) : OkStatus();
  }

  if (first_yield.kind == DpiFiberYield::Kind::kCompleted) {
    WritebackDpiCallOutputs(design, state, sub, arg_lvals, procs[pid.Index()].locals,
                            session->ImportArgs(), now);
    return OkStatus();
  }
  if (first_yield.kind == DpiFiberYield::Kind::kError) {
    runtime_error = first_yield.error.value_or(Error::Make(ErrorCode::kRuntime, "DPI task error"));
    return std::unexpected(*runtime_error);
  }

  if (first_yield.export_sub_id >= design.subprograms.size()) {
    session->Abort();
    runtime_error = Error::Make(ErrorCode::kRuntime, "invalid DPI export task subprogram ID");
    return std::unexpected(*runtime_error);
  }

  ExecFrame rf;
  rf.kind = ExecFrame::Kind::kDpiTaskResume;
  rf.subprogram_id = sub.id;
  TaskCallPayload& rp = rf.EnsurePayload();
  rp.out_lvals = &arg_lvals;
  rp.dpi_fiber = std::shared_ptr<DpiTaskFiberSession>(std::move(session));
  rp.dpi_export_sub_id = first_yield.export_sub_id;
  procs[pid.Index()].frames.push_back(std::move(rf));
  PushExportTaskFrame(*this, design, pid, first_yield.export_sub_id, first_yield.export_args);
  return OkStatus();
}

Status Kernel::Impl::StepDpiTaskResumeFrame(const ir::SimDesign& design, StateBuffer& state,
                                            ProcessId pid, uint64_t now) {
  ExecFrame& rf = procs[pid.Index()].frames.back();
  if (rf.payload == nullptr || rf.payload->dpi_fiber == nullptr) {
    procs[pid.Index()].PopFrame();
    return OkStatus();
  }
  TaskCallPayload& rp = *rf.payload;
  FlushStdout();
  const DpiFiberYield next_yield =
      rp.dpi_fiber->ResumeFromExport(rp.dpi_export_result_args, rp.dpi_export_result_ret, false);
  rp.dpi_export_result_args.clear();
  rp.dpi_export_result_ret = DpiArgVal{};

  if (next_yield.kind == DpiFiberYield::Kind::kCompleted) {
    const ir::SimSubprogram& imp_sub = design.subprograms[rf.subprogram_id];
    const auto* out_lvals = rp.out_lvals;
    std::shared_ptr<DpiTaskFiberSession> fib = std::move(rp.dpi_fiber);
    procs[pid.Index()].PopFrame();
    if (out_lvals != nullptr) {
      WritebackDpiCallOutputs(design, state, imp_sub, *out_lvals, procs[pid.Index()].locals,
                              fib->ImportArgs(), now);
    }
    return OkStatus();
  }
  if (next_yield.kind == DpiFiberYield::Kind::kError) {
    rp.dpi_fiber->Abort();
    procs[pid.Index()].PopFrame();
    runtime_error = next_yield.error.value_or(Error::Make(ErrorCode::kRuntime, "DPI task error"));
    return std::unexpected(*runtime_error);
  }
  if (next_yield.export_sub_id >= design.subprograms.size()) {
    rp.dpi_fiber->Abort();
    procs[pid.Index()].PopFrame();
    runtime_error = Error::Make(ErrorCode::kRuntime, "invalid DPI export task subprogram ID");
    return std::unexpected(*runtime_error);
  }
  rp.dpi_export_sub_id = next_yield.export_sub_id;
  PushExportTaskFrame(*this, design, pid, next_yield.export_sub_id, next_yield.export_args);
  return OkStatus();
}

void Kernel::Impl::AbortAllDpiFibers() noexcept {
  for (ProcRuntime& pr : procs) {
    for (ExecFrame& f : pr.frames) {
      if (f.payload != nullptr && f.payload->dpi_fiber != nullptr) {
        f.payload->dpi_fiber->Abort();
        f.payload->dpi_fiber.reset();
      }
    }
  }
}

void Kernel::AbortAllDpiFibers() noexcept {
  if (impl_ != nullptr) {
    impl_->AbortAllDpiFibers();
  }
}

}  // namespace svpp::sim
