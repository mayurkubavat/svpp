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

namespace {

[[nodiscard]] bool LocalMetasMayHoldHvl(const std::vector<ir::LocalSlotMeta>& metas) noexcept {
  for (const ir::LocalSlotMeta& lm : metas) {
    if (detail::IsGcTracedHvlKind(lm.hvl_kind) || !lm.embedded_handle_offsets.empty() ||
        (lm.width == 64u && !lm.is_signed)) {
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
    } else if (const auto sfields = s.StructFields(); !sfields.empty()) {
      bool has_str_field = false;
      for (const ir::StructFieldInfo& sf : sfields) {
        if (sf.width == 64u && !sf.is_real) {
          has_str_field = true;
          if (off_set.insert(sf.lsb_offset).second) {
            gc_known_embedded_offsets_.push_back(sf.lsb_offset);
          }
        }
      }
      if (has_str_field) {
        gc_root_hvl_signals_.push_back(
            GcRootSignal{.sig_idx = static_cast<uint32_t>(i), .is_struct_str = true});
      }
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

}  // namespace svpp::sim
