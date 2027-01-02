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
  const size_t n = da->Size();
  for (size_t i = 0u; i < n; ++i) {
    const uint32_t eh = heap.AllocEvent();
    if (auto* da2 = heap.GetDynArray(handle); da2 != nullptr && i < da2->Size()) {
      da2->Set(i, HvlValue::FromHandle(eh));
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
  const uint64_t cap = hvl_heap.MemoryCapBytes();
  gc_next_byte_threshold_ =
      (cap > 0u) ? std::min<uint64_t>(kDefaultHvlGcByteThreshold, std::max<uint64_t>(cap / 2u, 4096u))
                 : kDefaultHvlGcByteThreshold;
  RebuildGcHvlProcs(design);
}

void Kernel::Impl::RebuildGcHvlProcs(const ir::SimDesign& design) {
  if (owner_kernel_ != nullptr) {
    UpdateGcThresholdsAfterCollect(hvl_heap.GcStats());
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

const std::vector<ir::LocalSlotMeta>* Kernel::Impl::RootLocalMetasForProc(
    const ir::SimDesign& design, uint32_t proc_idx) const {
  if (proc_idx >= procs.size()) {
    return nullptr;
  }
  const ProcRuntime& pr = procs[proc_idx];
  if (proc_idx < design.processes.size()) {
    return &design.ProcessLocals(design.processes[proc_idx]);
  }
  if (pr.origin_subprogram_id.has_value() && *pr.origin_subprogram_id < design.subprograms.size()) {
    return &design.subprograms[*pr.origin_subprogram_id].locals;
  }
  ProcessId anc = pr.parent_proc;
  for (size_t hops = 0u; anc.IsValid() && anc.Index() < procs.size() && hops < procs.size();
       ++hops, anc = procs[anc.Index()].parent_proc) {
    if (anc.Index() < design.processes.size()) {
      return &design.ProcessLocals(design.processes[anc.Index()]);
    }
    if (procs[anc.Index()].origin_subprogram_id.has_value() &&
        *procs[anc.Index()].origin_subprogram_id < design.subprograms.size()) {
      return &design.subprograms[*procs[anc.Index()].origin_subprogram_id].locals;
    }
  }
  return nullptr;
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
    if (inner == nullptr) break;
    root = inner;
    ++depth;
  }
  auto apply_dims = [&](LazyInnerMeta& out, std::span<const ir::ClassFieldDim> dims) {
    if (depth >= dims.size()) return;
    const ir::ClassFieldDim& cur = dims[depth];
    out.has_dim_meta = true;
    out.dim_fixed_size = cur.fixed_size;
    out.dim_fixed_lo = cur.fixed_lo;
    out.dim_fixed_descending = cur.fixed_descending;
    out.dim_queue_capacity = cur.queue_capacity;
    out.dim_key_is_string = cur.key_is_string;
    out.dim_key_width = cur.key_width;
    out.dim_key_signed = cur.key_signed;
    out.dim_key_is_handle = cur.key_class_id.IsValid();
    if ((depth + 1u) < dims.size()) {
      const ir::ClassFieldDim& next_d = dims[depth + 1u];
      out.dim_elem_kind = next_d.kind;
      if (next_d.kind == ir::HvlKind::kQueue) out.dim_elem_queue_capacity = next_d.queue_capacity;
      if (cur.kind == ir::HvlKind::kAssocArray && next_d.kind == ir::HvlKind::kDynArray &&
          next_d.fixed_size > 0u) {
        out.elem_fixed_size = next_d.fixed_size;
        out.elem_fixed_lo = next_d.fixed_lo;
        out.elem_fixed_descending = next_d.fixed_descending;
        out.is_intermediate = (dims.size() > depth + 2u);
        if (out.is_intermediate) {
          out.elem_width = 64u;
          out.elem_signed = false;
          out.elem_four_state = false;
          out.elem_is_string = false;
          out.elem_is_real = false;
          out.elem_is_handle = true;
          out.elem_handle_offsets = nullptr;
        }
        return;
      }
      out.is_intermediate = true;
    } else {
      out.is_intermediate = false;
      out.elem_max_bound = cur.queue_capacity;
    }
  };
  auto fill_signal = [&](SignalId raw_sid) -> LazyInnerMeta {
    LazyInnerMeta out;
    const SignalId sid = ResolveActiveSignal(raw_sid);
    if (!sid.IsValid() || sid.Index() >= design.signals.size()) return out;
    const ir::SimSignal& s = design.signals[sid.Index()];
    out.elem_width = s.hvl_elem_width;
    out.elem_signed = s.hvl_elem_signed;
    out.elem_four_state = s.hvl_elem_four_state;
    out.elem_is_string = s.hvl_elem_is_string;
    out.elem_is_real = s.hvl_elem_is_real;
    out.elem_is_handle = s.class_id.IsValid() || s.covergroup_id.has_value();
    out.elem_handle_offsets =
        s.embedded_handle_offsets.empty() ? nullptr : &s.embedded_handle_offsets;
    out.elem_max_bound = s.elem_queue_capacity;
    if (const auto dims = SignalUnpackedDims(design, sid); !dims.empty()) {
      apply_dims(out, dims);
    } else if (s.hvl_kind == ir::HvlKind::kAssocArray && s.fixed_array_size > 0u) {
      out.elem_fixed_size = s.fixed_array_size;
      out.elem_fixed_lo = s.fixed_array_lo;
      out.elem_fixed_descending = s.fixed_array_descending;
    }
    out.valid = true;
    return out;
  };
  auto fill_local = [&](uint32_t slot) -> LazyInnerMeta {
    LazyInnerMeta out;
    if (current_local_metas_ == nullptr || slot >= current_local_metas_->size()) return out;
    const ir::LocalSlotMeta& lm = (*current_local_metas_)[slot];
    out.elem_width = lm.hvl_elem_width;
    out.elem_signed = lm.hvl_elem_signed;
    out.elem_four_state = lm.hvl_elem_four_state;
    out.elem_is_string = lm.hvl_elem_is_string;
    out.elem_is_real = lm.hvl_elem_is_real;
    out.elem_is_handle = lm.class_id.IsValid() || lm.covergroup_id.has_value();
    out.elem_handle_offsets =
        lm.embedded_handle_offsets.empty() ? nullptr : &lm.embedded_handle_offsets;
    out.elem_max_bound = lm.elem_queue_capacity;
    if (!lm.unpacked_dims.empty()) {
      apply_dims(out, lm.unpacked_dims);
    } else if (lm.hvl_kind == ir::HvlKind::kAssocArray && lm.fixed_array_size > 0u) {
      out.elem_fixed_size = lm.fixed_array_size;
      out.elem_fixed_lo = lm.fixed_array_lo;
      out.elem_fixed_descending = lm.fixed_array_descending;
    }
    out.valid = true;
    return out;
  };
  if (root->handle_sig.IsValid()) {
    if (auto out = fill_signal(root->handle_sig); out.valid) return out;
  }
  if (root->local_slot.has_value()) {
    if (auto out = fill_local(*root->local_slot); out.valid) return out;
  }
  LazyInnerMeta out;
  if (root->handle_expr != nullptr) {
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&root->handle_expr->node); sr != nullptr) {
      if (auto s_out = fill_signal(sr->signal); s_out.valid) return s_out;
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&root->handle_expr->node);
               lr != nullptr) {
      if (auto l_out = fill_local(lr->slot); l_out.valid) return l_out;
    } else if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&root->handle_expr->node);
               of != nullptr && of->obj_expr != nullptr) {
      const ClassId cid = InferReceiverClassId(design, *of->obj_expr);
      if (cid.IsValid() && cid.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[cid.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
          out.elem_width = fm.elem_width;
          out.elem_signed = fm.elem_signed;
          out.elem_is_string = fm.hvl_elem_is_string;
          out.elem_is_real = fm.hvl_elem_is_real;
          out.elem_is_handle = fm.class_id.IsValid() || fm.hvl_elem_is_handle;
          out.elem_four_state = !out.elem_is_handle && fm.four_state;
          out.elem_handle_offsets =
              fm.embedded_handle_offsets.empty() ? nullptr : &fm.embedded_handle_offsets;
          out.elem_max_bound = fm.elem_queue_capacity;
          apply_dims(out, fm.unpacked_dims);
          out.valid = true;
          return out;
        }
        if (const auto sfit = cdef.static_fields.find(of->field_name);
            sfit != cdef.static_fields.end()) {
          if (auto s_out = fill_signal(sfit->second); s_out.valid) return s_out;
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

Logic4 Kernel::Impl::AllocInitialLocalValue(const ir::LocalSlotMeta& m) {
  if (m.hvl_kind == ir::HvlKind::kString && !m.init_str.empty()) {
    return Logic4::FromU64(64, InternLocalString(m.init_str), false);
  }
  if (m.hvl_kind == ir::HvlKind::kEvent) {
    return Logic4::FromU64(64, hvl_heap.AllocEvent(), false);
  }
  if (!m.unpacked_dims.empty()) {
    const bool leaf_h = m.class_id.IsValid() || m.covergroup_id.has_value();
    return Logic4::FromU64(
        64,
        AllocUnpackedDimsContainer(m.unpacked_dims, m.hvl_elem_width, m.hvl_elem_signed,
                                   m.hvl_elem_four_state, m.hvl_elem_is_string, leaf_h,
                                   m.hvl_elem_kind, m.elem_queue_capacity,
                                   m.embedded_handle_offsets, m.embedded_handle_kinds),
        false);
  }
  if (m.hvl_kind == ir::HvlKind::kQueue) {
    return Logic4::FromU64(
        64,
        hvl_heap.AllocQueue(m.hvl_elem_width, m.hvl_elem_signed, m.hvl_elem_is_string,
                            m.queue_capacity,
                            m.class_id.IsValid() || detail::IsGcTracedHvlKind(m.hvl_elem_kind),
                            m.embedded_handle_offsets, m.elem_queue_capacity, m.hvl_elem_kind,
                            m.embedded_handle_kinds, m.hvl_elem_four_state),
        false);
  }
  if (m.hvl_kind == ir::HvlKind::kDynArray) {
    const bool outer_4s = (m.hvl_elem_kind != ir::HvlKind::kNone) ? false : m.hvl_elem_four_state;
    const uint32_t dh = hvl_heap.AllocDynArray(
        m.hvl_elem_width, m.hvl_elem_signed, m.hvl_elem_is_string, m.fixed_array_size, outer_4s,
        m.fixed_array_lo, m.fixed_array_descending,
        m.class_id.IsValid() || detail::IsGcTracedHvlKind(m.hvl_elem_kind),
        m.embedded_handle_offsets, m.elem_queue_capacity, m.hvl_elem_kind, m.embedded_handle_kinds);
    if (m.fixed_array_size > 0u && m.hvl_elem_kind == ir::HvlKind::kEvent) {
      detail::InitFixedEventDynArray(hvl_heap, dh);
    }
    return Logic4::FromU64(64, dh, false);
  }
  if (m.hvl_kind == ir::HvlKind::kAssocArray) {
    const bool leaf_h = m.class_id.IsValid() || m.covergroup_id.has_value();
    return Logic4::FromU64(
        64,
        hvl_heap.AllocAssocArray(m.hvl_elem_width, m.hvl_elem_signed, m.hvl_key_is_string,
                                 m.class_id.IsValid() || detail::IsGcTracedHvlKind(m.hvl_elem_kind),
                                 m.hvl_key_class_id.IsValid(), m.embedded_handle_offsets,
                                 m.hvl_elem_is_string, m.elem_queue_capacity, m.hvl_elem_kind,
                                 m.embedded_handle_kinds, m.hvl_key_width, m.hvl_key_signed,
                                 m.hvl_elem_four_state, std::nullopt, m.fixed_array_size,
                                 m.fixed_array_lo, m.fixed_array_descending, leaf_h),
        false);
  }
  return m.init_val;
}

void Kernel::Impl::InitCalleeLocalsMask(const ir::SimSubprogram& sub,
                                        std::vector<Logic4>& callee_locals, uint64_t skip_mask,
                                        std::span<const uint8_t> skip_wide) {
  const size_t n_locals = sub.locals.size();
  callee_locals.clear();
  callee_locals.reserve(n_locals);
  for (size_t s = 0u; s < n_locals; ++s) {
    const bool skip = (s < 64u) ? ((skip_mask & (uint64_t{1} << s)) != 0u)
                                : (s < skip_wide.size() && skip_wide[s] != 0u);
    if (skip) {
      callee_locals.emplace_back();
    } else {
      callee_locals.push_back(AllocInitialLocalValue(sub.locals[s]));
    }
  }
}

void Kernel::Impl::InitCalleeLocals(const ir::SimSubprogram& sub,
                                    std::vector<Logic4>& callee_locals,
                                    std::span<const ir::IrExprPtr> supplied_args) {
  const size_t n_locals = sub.locals.size();
  const size_t n_args = std::min(sub.args.size(), supplied_args.size());
  uint64_t skip_mask = 0u;
  std::vector<uint8_t> skip_wide;
  if (n_locals > 64u) skip_wide.assign(n_locals, 0u);
  for (size_t i = 0u; i < n_args; ++i) {
    if (supplied_args[i] != nullptr && NeedsArgumentValue(sub.args[i].dir, *supplied_args[i])) {
      const uint32_t slot = sub.args[i].local_slot;
      if (slot < 64u && slot < n_locals) {
        skip_mask |= (uint64_t{1} << slot);
      } else if (slot < skip_wide.size()) {
        skip_wide[slot] = 1u;
      }
    }
  }
  InitCalleeLocalsMask(sub, callee_locals, skip_mask, skip_wide);
}

}  // namespace svpp::sim
