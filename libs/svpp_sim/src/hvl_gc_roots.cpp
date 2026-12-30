// =============================================================================
// svpp_sim/src/hvl_gc_roots.cpp — Precomputed HVL GC Root & Process Registration
// =============================================================================

/// @file hvl_gc_roots.cpp
/// @brief Precomputes static GC root tables (`design.signals`, `design.arrays`,
///        embedded struct handle bit offsets, SVA monitors with locals, and
///        live HVL-bearing processes) for `CollectGarbageNow`.

#include <algorithm>
#include <cstdint>
#include <unordered_set>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace detail {

void InitFixedEventDynArray(HvlHeap& heap, uint32_t handle) {
  auto* da = heap.GetDynArray(handle);
  if (da == nullptr) {
    return;
  }
  const size_t n = da->elems.size();
  for (size_t i = 0u; i < n; ++i) {
    const uint32_t eh = heap.AllocEvent();
    if (auto* da2 = heap.GetDynArray(handle); da2 != nullptr && i < da2->elems.size()) {
      da2->elems[i] = HvlValue::FromHandle(eh);
    }
  }
}

}  // namespace detail

namespace {

[[nodiscard]] bool LocalMetasMayHoldHvl(const std::vector<ir::LocalSlotMeta>& metas) noexcept {
  for (const ir::LocalSlotMeta& lm : metas) {
    if (detail::IsGcTracedHvlKind(lm.hvl_kind) || !lm.embedded_handle_offsets.empty() ||
        (lm.hvl_kind == ir::HvlKind::kNone && lm.width == 64u && !lm.is_signed)) {
      return true;
    }
  }
  return false;
}

}  // namespace

void Kernel::Impl::InitGcRoots(const ir::SimDesign& design, const RunOptions& opts) {
  gc_known_embedded_offsets_.clear();
  std::unordered_set<uint32_t> off_set;
  auto add_offs = [&](const std::vector<uint32_t>& offs) {
    for (uint32_t off : offs) {
      if (off_set.insert(off).second) {
        gc_known_embedded_offsets_.push_back(off);
      }
    }
  };

  gc_root_hvl_signals_.clear();
  for (size_t i = 0; i < design.signals.size(); ++i) {
    const ir::SimSignal& s = design.signals[i];
    add_offs(s.embedded_handle_offsets);
    if (detail::IsGcTracedHvlKind(s.hvl_kind)) {
      gc_root_hvl_signals_.push_back(
          GcRootSignal{.sig_idx = static_cast<uint32_t>(i), .is_struct_str = false});
    } else if (!s.embedded_handle_offsets.empty()) {
      gc_root_hvl_signals_.push_back(
          GcRootSignal{.sig_idx = static_cast<uint32_t>(i), .is_struct_str = true});
    }
  }

  gc_root_hvl_arrays_.clear();
  for (size_t i = 0; i < design.arrays.size(); ++i) {
    const ir::SimArray& arr = design.arrays[i];
    add_offs(arr.embedded_handle_offsets);
    if (detail::IsGcTracedHvlKind(arr.hvl_elem_kind)) {
      gc_root_hvl_arrays_.push_back(
          GcRootArray{.arr_idx = static_cast<uint32_t>(i), .is_struct_embedded = false});
    } else if (!arr.embedded_handle_offsets.empty()) {
      gc_root_hvl_arrays_.push_back(
          GcRootArray{.arr_idx = static_cast<uint32_t>(i), .is_struct_embedded = true});
    }
  }

  for (const ir::SimProcess& p : design.processes) {
    for (const ir::LocalSlotMeta& lm : design.ProcessLocals(p)) {
      add_offs(lm.embedded_handle_offsets);
    }
  }
  for (const ir::SimSubprogram& sp : design.subprograms) {
    for (const ir::LocalSlotMeta& lm : sp.locals) {
      add_offs(lm.embedded_handle_offsets);
    }
  }
  for (const ir::SimClassDef& cd : design.classes) {
    for (const ir::ClassFieldMeta& fm : cd.fields) {
      add_offs(fm.embedded_handle_offsets);
    }
  }

  gc_sva_monitors_with_locals_.clear();
  for (size_t aid = 0; aid < design.assertions.size(); ++aid) {
    if (!design.assertions[aid].local_vars.empty()) {
      gc_sva_monitors_with_locals_.push_back(static_cast<uint32_t>(aid));
    }
  }

  gc_next_threshold_ = opts.hvl_gc_threshold;
  RebuildGcHvlProcs(design);
}

void Kernel::Impl::RebuildGcHvlProcs(const ir::SimDesign& design) {
  if (owner_kernel_ != nullptr) {
    gc_next_threshold_ = owner_kernel_->options_.hvl_gc_threshold;
  }
  gc_hvl_procs_.clear();
  for (size_t pi = 0; pi < procs.size(); ++pi) {
    ProcRuntime& pr = procs[pi];
    pr.gc_registered = false;
    if (pr.IsTerminal()) {
      continue;
    }
    bool has_hvl = (pi >= design.processes.size()) || pr.current_this.IsValid() ||
                   !pr.shared_local_cells.empty() || pr.active_task_frame_idx >= 0;
    if (!has_hvl && pi < design.processes.size()) {
      has_hvl = LocalMetasMayHoldHvl(design.ProcessLocals(design.processes[pi]));
    }
    if (!has_hvl) {
      for (const ExecFrame& fr : pr.frames) {
        if (fr.kind == ExecFrame::Kind::kTaskCall || fr.payload != nullptr) {
          has_hvl = true;
          break;
        }
      }
    }
    if (has_hvl) {
      pr.gc_registered = true;
      gc_hvl_procs_.push_back(static_cast<uint32_t>(pi));
    }
  }
}

HvlGcStats Kernel::CollectGarbage() {
  return (impl_->sync_call_depth > 0u) ? impl_->hvl_heap.GcStats() : impl_->CollectGarbageNow();
}

HvlGcStats Kernel::GcStats() const noexcept {
  return impl_->hvl_heap.GcStats();
}

void Kernel::PinObject(ObjectId id) {
  if (id.IsValid() && std::ranges::find(impl_->pinned_objects, id) == impl_->pinned_objects.end()) {
    impl_->pinned_objects.push_back(id);
  }
}

void Kernel::UnpinObject(ObjectId id) {
  std::erase(impl_->pinned_objects, id);
}

Kernel::Impl::LazyInnerMeta Kernel::Impl::ResolveLazyInnerMeta(
    const ir::SimDesign& design, const ir::HvlIndexReadIrExpr& rd) const {
  size_t depth = 1u;
  const ir::HvlIndexReadIrExpr* root = &rd;
  while (root->handle_expr != nullptr) {
    const auto* inner = std::get_if<ir::HvlIndexReadIrExpr>(&root->handle_expr->node);
    if (inner == nullptr) {
      break;
    }
    root = inner;
    ++depth;
  }
  LazyInnerMeta out;
  if (root->handle_sig.IsValid() && root->handle_sig.Index() < design.signals.size()) {
    const ir::SimSignal& s = design.signals[root->handle_sig.Index()];
    out.elem_width = s.hvl_elem_width;
    out.elem_signed = s.hvl_elem_signed;
    out.elem_is_string = s.hvl_elem_is_string;
    out.elem_is_handle = s.class_id.IsValid() || s.covergroup_id.has_value();
    out.elem_handle_offsets =
        s.embedded_handle_offsets.empty() ? nullptr : &s.embedded_handle_offsets;
    out.elem_max_bound = s.elem_queue_capacity;
    out.valid = true;
    return out;
  }
  if (root->local_slot.has_value() && current_local_metas_ != nullptr &&
      *root->local_slot < current_local_metas_->size()) {
    const ir::LocalSlotMeta& lm = (*current_local_metas_)[*root->local_slot];
    out.elem_width = lm.hvl_elem_width;
    out.elem_signed = lm.hvl_elem_signed;
    out.elem_is_string = lm.hvl_elem_is_string;
    out.elem_is_handle = lm.class_id.IsValid() || lm.covergroup_id.has_value();
    out.elem_handle_offsets =
        lm.embedded_handle_offsets.empty() ? nullptr : &lm.embedded_handle_offsets;
    out.elem_max_bound = lm.elem_queue_capacity;
    out.valid = true;
    return out;
  }
  if (root->handle_expr != nullptr) {
    if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&root->handle_expr->node);
        of != nullptr && of->obj_expr != nullptr) {
      const ClassId cid = InferReceiverClassId(design, *of->obj_expr);
      if (cid.IsValid() && cid.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[cid.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
          out.elem_width = fm.elem_width;
          out.elem_signed = fm.elem_signed;
          out.elem_is_string = fm.hvl_elem_is_string;
          out.elem_is_handle = fm.class_id.IsValid() || fm.hvl_elem_is_handle;
          out.elem_handle_offsets =
              fm.embedded_handle_offsets.empty() ? nullptr : &fm.embedded_handle_offsets;
          out.elem_max_bound = fm.elem_queue_capacity;
          out.is_intermediate = (fm.unpacked_dims.size() > depth + 1u);
          out.valid = true;
          return out;
        }
      }
    }
    out.elem_is_handle = InferReceiverClassId(design, *root->handle_expr).IsValid();
  }
  return out;
}

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlStmtReceiver(const ir::SimDesign& design,
                                                        const StateBuffer& state,
                                                        const ir::HvlMethodCallIrStmt& node,
                                                        const std::vector<Logic4>& locals,
                                                        uint64_t now, uint32_t rec_depth) {
  // A first push needs a writable slot. Resolve it during the read so neither
  // the outer expression nor the index runs again when the handle is null.
  if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&node.receiver->node);
      rd != nullptr && rd->elem_kind == ir::HvlKind::kQueue &&
      (node.method == "push_back" || node.method == "push_front" || node.method == "insert")) {
    const ir::IrExpr* val_arg = (node.method == "insert" && node.args.size() >= 2u)
                                    ? node.args[1].get()
                                    : (!node.args.empty() ? node.args[0].get() : nullptr);
    bool force_handle = false;
    if (val_arg != nullptr) {
      const ir::HvlKind pushed_hk = InferReceiverHvlKind(design, *val_arg);
      force_handle = detail::IsContainerHvlKind(pushed_hk) && pushed_hk != ir::HvlKind::kString;
    }
    return EvalHvlIndexRead(design, state, *rd, locals, now, rec_depth, /*create_queue=*/true,
                            /*create_assoc_key_str=*/false, force_handle);
  }
  return EvalExpr(design, state, *node.receiver, locals, now, rec_depth);
}

std::optional<uint32_t> Kernel::Impl::InferReceiverEnumId(const ir::SimDesign& design,
                                                          const ir::IrExpr& recv) const {
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    return design.signals[sr->signal.Index()].enum_id;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
      return (*current_local_metas_)[lr->slot].enum_id;
    }
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node); of != nullptr) {
    if (std::holds_alternative<ir::ThisIrExpr>(of->obj_expr->node) && current_this_.IsValid()) {
      if (const auto* obj = hvl_heap.GetObject(current_this_);
          obj != nullptr && obj->class_id.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].enum_id;
        }
      }
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&of->obj_expr->node);
        lr != nullptr && current_local_metas_ != nullptr &&
        lr->slot < current_local_metas_->size()) {
      const ClassId cid = (*current_local_metas_)[lr->slot].class_id;
      if (cid.IsValid() && cid.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[cid.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].enum_id;
        }
      }
    }
  }
  return std::nullopt;
}

}  // namespace svpp::sim
