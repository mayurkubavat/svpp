// =============================================================================
// kernel_dpi_call.cpp — IEEE 1800-2023 §35 DPI-C Import Call Marshaling
// =============================================================================

/// @file kernel_dpi_call.cpp
/// @brief Implements `Kernel::Impl::EvalDpiCall`: marshals input/inout/open-array
///        arguments, routes built-in UVM and IEEE 1801 UPF DPI bridges, invokes
///        external `-sv_lib` DPI-C imports with resolved context scope, and
///        writes back output/inout arguments.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::EvalVal Kernel::Impl::EvalDpiCall(
    const ir::SimDesign& design, const StateBuffer& state, const ir::SimSubprogram& sub,
    const std::vector<ir::IrExprPtr>& args,
    const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
    const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth,
    bool warn_two_state_inputs) {
  std::vector<DpiArgVal> dpi_args = BuildDpiCallArgs(design, state, sub, args, caller_locals, now,
                                                     rec_depth, warn_two_state_inputs);

  // Built-in Accellera UVM 1.2 & 1800.2-2020 cmdline, POSIX regex & HDL backdoor DPI bridge.
  StateBuffer* target_state = (mut_state_for_calls_ != nullptr)
                                  ? mut_state_for_calls_
                                  : (owner_kernel_ != nullptr ? &owner_kernel_->state_ : nullptr);
  if (auto uvm_res = TryCallUvmDpiBridge(design, state, sub, dpi_args, now); uvm_res.has_value()) {
    if (target_state != nullptr) {
      for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
        const std::optional<ir::IrLvalue>& lv = arg_lvals[i];
        if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
          std::vector<Logic4> fallback_locs = caller_locals;
          std::vector<Logic4>& clocs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
          CommitBlockingLvalue(design, *target_state, *lv,
                               dpi_args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed),
                               clocs, now, current_proc_,
                               dpi_args[i].is_string
                                   ? std::optional<std::string_view>(dpi_args[i].str)
                                   : std::nullopt);
        }
      }
    }
    return *uvm_res;
  }

  // Built-in IEEE 1801 `package UPF;` DPI-C bridge (`systemc_lp_upf_pkg.sv` / builtin `UPF`):
  // routes directly into the attached `sim::PowerIntentEngine` so standard SV
  // `import UPF::*;` testbenches work out-of-the-box without external `-sv_lib`.
  if (auto upf_res = TryCallUpfDpiBridge(design, sub, dpi_args, now); upf_res.has_value()) {
    return *upf_res;
  }

  if (owner_kernel_ == nullptr || owner_kernel_->dpi_ == nullptr) {
    runtime_error = Error::Make(
        ErrorCode::kRuntime,
        fmt::format("DPI-C import '{}' invoked without loaded library (-sv_lib)", sub.dpi_c_name),
        sub.loc);
    return EvalVal{.is_string = false, .logic = Logic4::AllX(sub.return_width, sub.return_signed)};
  }

  // Resolve DPI context scope (IEEE 1800-2023 §35.5.3): declaration scope > exec scope > process.
  std::string_view scope_path;
  if (sub.dpi_scope.IsValid() && sub.dpi_scope.Index() < design.scopes.size()) {
    scope_path = design.scopes[sub.dpi_scope.Index()].full_path;
  } else if (current_exec_scope_.IsValid() && current_exec_scope_.Index() < design.scopes.size()) {
    scope_path = design.scopes[current_exec_scope_.Index()].full_path;
  } else if (current_proc_.IsValid() && current_proc_.Index() < design.processes.size()) {
    const ScopeId psc = design.processes[current_proc_.Index()].scope;
    if (psc.IsValid() && psc.Index() < design.scopes.size()) {
      scope_path = design.scopes[psc.Index()].full_path;
    }
  }

  FlushStdout();
  auto res = owner_kernel_->dpi_->CallImport(sub, scope_path, dpi_args);
  if (!res.has_value()) {
    runtime_error = res.error();
    return EvalVal{.is_string = false, .logic = Logic4::AllX(sub.return_width, sub.return_signed)};
  }

  // Write back `output` / `inout` arguments (open/fixed arrays, structs, reals, strings, vectors).
  if (mut_state_for_calls_ != nullptr) {
    std::vector<Logic4> fallback_locs = caller_locals;
    std::vector<Logic4>& clocs =
        (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
    WritebackDpiCallOutputs(design, *mut_state_for_calls_, sub, arg_lvals, clocs, dpi_args, now);
  }

  if (sub.returns_void) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(1)};
  }
  return EvalVal{
      .is_string = res->is_string,
      .is_real = res->is_real,
      .real_val = res->real_val,
      .logic = res->is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(res->real_val), false)
                            : res->bits.Resize(sub.return_width, sub.return_signed),
      .str = std::move(res->str),
  };
}

namespace detail {

namespace {

constexpr uint32_t kMaxDpiStructDepth = 32u;
constexpr size_t kMaxDpiCBytes = 64u * 1024u * 1024u;

[[nodiscard]] size_t CheckedFieldElemCount(const std::vector<ir::ArrayDimInfo>& dims) noexcept {
  size_t cnt = 1u;
  for (const auto& d : dims) {
    const size_t c = static_cast<size_t>(d.count);
    if (c == 0u) return 0u;
    if (cnt > kMaxDpiCBytes / c) return 0u;
    cnt *= c;
  }
  return cnt;
}

template <typename EmitFn>
void CollectStructStringsImpl(const std::vector<ir::DpiStructFieldLayout>& fields,
                              const Logic4& bits, uint32_t base_lsb, uint32_t depth,
                              const std::function<std::string(uint64_t)>& lookup,
                              const EmitFn& emit) {
  if (depth >= kMaxDpiStructDepth) return;
  for (const auto& f : fields) {
    const size_t cnt = f.unpacked_dims.empty() ? 1u : CheckedFieldElemCount(f.unpacked_dims);
    if (cnt == 0u) continue;
    for (size_t ei = 0u; ei < cnt; ++ei) {
      if (f.width == 0u && ei > 0u) break;
      const uint64_t elem_off = static_cast<uint64_t>(ei) * static_cast<uint64_t>(f.width);
      const uint64_t lsb64 = static_cast<uint64_t>(base_lsb) + f.sv_lsb_offset + elem_off;
      if (lsb64 >= bits.Width() || lsb64 > std::numeric_limits<uint32_t>::max()) break;
      const auto lsb = static_cast<uint32_t>(lsb64);
      if (f.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
        CollectStructStringsImpl(f.fields, bits, lsb, depth + 1u, lookup, emit);
      } else if (f.dpi_type == ir::DpiTypeKind::kString) {
        uint64_t sid = 0u;
        for (uint32_t b = 0u; b < 64u && (lsb + b) < bits.Width(); ++b) {
          if (bits.Bit(lsb + b) == Bit4::kOne) sid |= (uint64_t{1} << b);
        }
        emit(lsb, lookup(sid));
      }
    }
  }
}

void PatchStructElementStrings(Logic4& bits, uint64_t key_base, uint32_t elem_width,
                               const std::vector<std::pair<uint64_t, std::string>>& strs,
                               const std::function<uint64_t(std::string_view)>& intern) {
  for (const auto& [key, s] : strs) {
    if (key < key_base || key >= key_base + elem_width) continue;
    const auto lsb = static_cast<uint32_t>(key - key_base);
    const uint64_t sid = intern(s);
    for (uint32_t b = 0u; b < 64u && (lsb + b) < bits.Width(); ++b) {
      bits.SetBit(lsb + b, ((sid >> b) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
    }
  }
}

[[nodiscard]] size_t CheckedDimsProductFrom(const std::vector<ir::ArrayDimInfo>& dims,
                                            size_t start_dim) noexcept {
  size_t prod = 1u;
  for (size_t d = start_dim; d < dims.size(); ++d) {
    const size_t c = static_cast<size_t>(dims[d].count);
    if (c == 0u || prod > kMaxDpiCBytes / c) return 0u;
    prod *= c;
  }
  return prod;
}

}  // namespace

void CollectDpiStructStrings(const std::vector<ir::DpiStructFieldLayout>& fields,
                             const Logic4& bits, uint32_t base_lsb,
                             std::vector<std::pair<uint32_t, std::string>>& out,
                             const std::function<std::string(uint64_t)>& lookup) {
  CollectStructStringsImpl(
      fields, bits, base_lsb, 0u, lookup,
      [&](uint32_t lsb, std::string s) { out.emplace_back(lsb, std::move(s)); });
}

void CollectDpiStructElementStrings(const std::vector<ir::DpiStructFieldLayout>& fields,
                                    const Logic4& bits, uint32_t base_lsb, uint64_t key_base,
                                    std::vector<std::pair<uint64_t, std::string>>& out,
                                    const std::function<std::string(uint64_t)>& lookup) {
  CollectStructStringsImpl(
      fields, bits, base_lsb, 0u, lookup,
      [&](uint32_t lsb, std::string s) { out.emplace_back(key_base + lsb, std::move(s)); });
}

void PatchDpiStructStrings(Logic4& bits, const std::vector<std::pair<uint32_t, std::string>>& strs,
                           const std::function<uint64_t(std::string_view)>& intern) {
  for (const auto& [lsb, s] : strs) {
    const uint64_t sid = intern(s);
    for (uint32_t b = 0u; b < 64u && (lsb + b) < bits.Width(); ++b) {
      bits.SetBit(lsb + b, ((sid >> b) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
    }
  }
}

void DiscoverDpiNestedDynDims(const HvlHeap& heap, uint32_t handle,
                              std::vector<ir::ArrayDimInfo>& out_dims) {
  uint32_t cur = handle;
  for (size_t depth = 0u; depth < 16u && cur != 0u; ++depth) {
    const DynArraySlot* slot = heap.GetDynArray(cur);
    if (slot == nullptr) break;
    const auto n = static_cast<uint32_t>(slot->elems.size());
    const int32_t lo = static_cast<int32_t>(slot->index_lo);
    const int32_t hi = (n > 0u) ? (lo + static_cast<int32_t>(n) - 1) : (lo - 1);
    out_dims.push_back(ir::ArrayDimInfo{
        .left = slot->index_descending ? hi : lo,
        .right = slot->index_descending ? lo : hi,
        .count = n,
    });
    const bool nested =
        (slot->elem_kind == ir::HvlKind::kDynArray) ||
        (slot->elem_is_handle && !slot->elems.empty() &&
         heap.GetDynArray(slot->elems[0].AsHandle()) != nullptr);
    if (!nested || slot->elems.empty()) break;
    cur = slot->elems[0].AsHandle();
  }
}

uint32_t AllocDpiNestedDynArray(HvlHeap& heap, size_t dim_idx,
                                const std::vector<ir::ArrayDimInfo>& dims,
                                const DpiOpenArrayData& oa, bool is_str) {
  if (dim_idx >= dims.size() || dim_idx >= kMaxDpiStructDepth) return 0u;
  if (dim_idx == 0u) {
    bool has_zero = false;
    for (const auto& d : dims) {
      if (d.count == 0u) has_zero = true;
    }
    if (!has_zero && CheckedDimsProductFrom(dims, 0u) == 0u) return 0u;
  }
  const ir::ArrayDimInfo& d = dims[dim_idx];
  const bool is_leaf = (dim_idx + 1u == dims.size());
  const int64_t lo = std::min(d.left, d.right);
  const bool desc = (d.left > d.right);
  const uint32_t dh = heap.AllocDynArray(
      is_leaf ? std::max<uint32_t>(1u, oa.elem_width) : 64u, is_leaf ? oa.elem_signed : false,
      is_leaf && is_str, d.count, is_leaf && oa.elem_four_state, lo, desc, !is_leaf, {}, 0u,
      is_leaf ? ir::HvlKind::kNone : ir::HvlKind::kDynArray, {});
  if (dh == 0u || is_leaf) return dh;
  for (uint32_t i = 0u; i < d.count; ++i) {
    const uint32_t ch = AllocDpiNestedDynArray(heap, dim_idx + 1u, dims, oa, is_str);
    DynArraySlot* slot = heap.GetDynArray(dh);
    if (slot == nullptr || i >= slot->elems.size() || ch == 0u) break;
    slot->elems[i] = HvlValue::FromHandle(ch);
  }
  return dh;
}

void FlattenDpiNestedDynArray(const HvlHeap& heap, uint32_t handle, size_t dim_idx,
                              const std::vector<ir::ArrayDimInfo>& dims, bool read_values,
                              DpiOpenArrayData& oa) {
  if (dim_idx >= dims.size() || dim_idx >= kMaxDpiStructDepth) return;
  const uint32_t cnt = dims[dim_idx].count;
  const DynArraySlot* slot = (handle != 0u) ? heap.GetDynArray(handle) : nullptr;
  const bool is_leaf = (dim_idx + 1u == dims.size());
  const bool is_str = (oa.elem_dpi_type == ir::DpiTypeKind::kString) ||
                      (is_leaf && slot != nullptr && slot->elem_string);
  if (is_leaf) {
    if (is_str) oa.elem_dpi_type = ir::DpiTypeKind::kString;
    for (uint32_t i = 0u; i < cnt; ++i) {
      if (is_str) {
        std::string sv;
        if (read_values && slot != nullptr && i < slot->elems.size() && slot->elems[i].is_string) {
          sv = slot->elems[i].str;
        }
        oa.str_elements.push_back(std::move(sv));
        oa.elements.push_back(Logic4::Zero(1, false));
      } else if (!read_values || slot == nullptr || i >= slot->elems.size()) {
        oa.elements.push_back(oa.elem_four_state ? Logic4::AllX(oa.elem_width, oa.elem_signed)
                                                 : Logic4::Zero(oa.elem_width, oa.elem_signed));
      } else {
        oa.elements.push_back(slot->elems[i].bits.Resize(oa.elem_width, oa.elem_signed));
      }
    }
    return;
  }
  for (uint32_t i = 0u; i < cnt; ++i) {
    const uint32_t child_h =
        (slot != nullptr && i < slot->elems.size()) ? slot->elems[i].AsHandle() : 0u;
    FlattenDpiNestedDynArray(heap, child_h, dim_idx + 1u, dims, read_values, oa);
  }
}

void WritebackDpiNestedDynArray(HvlHeap& heap, uint32_t handle, size_t dim_idx,
                                const std::vector<ir::ArrayDimInfo>& dims,
                                const ir::SubprogramArgMeta& meta, const DpiOpenArrayData& oa,
                                size_t& cursor,
                                const std::function<uint64_t(std::string_view)>& intern) {
  if (handle == 0u || dim_idx >= dims.size() || dim_idx >= kMaxDpiStructDepth) return;
  const uint32_t cnt = dims[dim_idx].count;
  const bool is_leaf = (dim_idx + 1u == dims.size());
  DynArraySlot* slot = heap.GetDynArray(handle);
  if (slot == nullptr) return;
  const bool is_str = slot->elem_string || oa.elem_dpi_type == ir::DpiTypeKind::kString;
  if (is_leaf) {
    if (slot->elems.size() < cnt && !meta.dpi_fixed_dims.empty()) {
      slot->elems.resize(
          cnt, is_str ? HvlValue::FromString({})
                      : HvlValue::FromLogic(oa.elem_four_state
                                                ? Logic4::AllX(oa.elem_width, oa.elem_signed)
                                                : Logic4::Zero(oa.elem_width, oa.elem_signed)));
    }
    const size_t n = std::min<size_t>(slot->elems.size(), cnt);
    for (size_t i = 0u; i < n; ++i) {
      const size_t elem_idx = cursor++;
      if (is_str) {
        if (elem_idx < oa.str_elements.size()) {
          slot->elems[i] = HvlValue::FromString(oa.str_elements[elem_idx]);
        }
      } else if (elem_idx < oa.elements.size()) {
        Logic4 v = oa.elements[elem_idx].Resize(oa.elem_width, oa.elem_signed);
        if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct && !oa.struct_strings.empty()) {
          PatchStructElementStrings(v, static_cast<uint64_t>(elem_idx) * oa.elem_width,
                                    oa.elem_width, oa.struct_strings, intern);
        }
        slot->elems[i] = HvlValue::FromLogic(std::move(v));
      }
    }
    if (cnt > n) cursor += (cnt - n);
    return;
  }

  if (slot->elems.size() < cnt && !meta.dpi_fixed_dims.empty()) {
    slot->elems.resize(cnt, HvlValue::FromHandle(0u));
  }
  const size_t n = std::min<size_t>(slot->elems.size(), cnt);
  for (size_t i = 0u; i < n; ++i) {
    uint32_t child_h = slot->elems[i].AsHandle();
    if (child_h == 0u) {
      const ir::ArrayDimInfo& nd = dims[dim_idx + 1u];
      const bool next_leaf = (dim_idx + 2u == dims.size());
      const int64_t nlo = std::min(nd.left, nd.right);
      const bool ndesc = (nd.left > nd.right);
      child_h = heap.AllocDynArray(
          next_leaf ? oa.elem_width : 64u, next_leaf ? oa.elem_signed : false,
          next_leaf && (oa.elem_dpi_type == ir::DpiTypeKind::kString), nd.count,
          next_leaf && oa.elem_four_state, nlo, ndesc, !next_leaf, {}, 0u,
          next_leaf ? ir::HvlKind::kNone : ir::HvlKind::kDynArray, {});
      slot = heap.GetDynArray(handle);
      if (slot == nullptr || child_h == 0u) return;
      slot->elems[i] = HvlValue::FromHandle(child_h);
    }
    WritebackDpiNestedDynArray(heap, child_h, dim_idx + 1u, dims, meta, oa, cursor, intern);
    slot = heap.GetDynArray(handle);
    if (slot == nullptr) return;
  }
  if (cnt > n) {
    const size_t sub_stride = CheckedDimsProductFrom(dims, dim_idx + 1u);
    const size_t rem = static_cast<size_t>(cnt) - n;
    if (sub_stride > 0u && rem <= std::numeric_limits<size_t>::max() / sub_stride) {
      cursor += rem * sub_stride;
    }
  }
}

}  // namespace detail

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
  oa.struct_strings.clear();
  oa.dims.clear();

  auto lookup_fn = [&](uint64_t sid) { return LookupLocalString(sid); };

  // Case 1: Fixed unpacked `SimArray` passed by bare identifier (`ArrayReadExpr` with no indices).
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
      Logic4 v = (meta.dir == ir::ArgDir::kOutput)
                     ? (arr.elem_four_state ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                            : Logic4::Zero(arr.elem_width, arr.elem_signed))
                     : ReadArrayElemWithOverlay(state, aread->array, idx)
                           .value_or(arr.elem_four_state
                                         ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                         : Logic4::Zero(arr.elem_width, arr.elem_signed));
      if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct && meta.dir != ir::ArgDir::kOutput &&
          !meta.dpi_struct_fields.empty()) {
        CollectDpiStructElementStrings(meta.dpi_struct_fields, v, 0u,
                                       static_cast<uint64_t>(idx) * oa.elem_width,
                                       oa.struct_strings, lookup_fn);
      }
      oa.elements.push_back(std::move(v));
    }
    return true;
  }

  // Case 2: Dynamic or nested fixed `DynArraySlot` in `HvlHeap` (signal, local, or class field).
  bool is_dyn = false;
  if (const auto* sread = std::get_if<ir::SignalReadExpr>(&arg_expr.node);
      sread != nullptr && sread->signal.IsValid() &&
      sread->signal.Index() < design.signals.size()) {
    const ir::SimSignal& sig = design.signals[sread->signal.Index()];
    if (sig.hvl_kind == ir::HvlKind::kDynArray) {
      is_dyn = true;
      oa.elem_width = sig.hvl_elem_width;
      oa.elem_signed = sig.hvl_elem_signed;
      oa.elem_four_state = sig.hvl_elem_four_state;
    }
  } else if (const auto* lread = std::get_if<ir::LocalReadExpr>(&arg_expr.node);
             lread != nullptr && current_local_metas_ != nullptr &&
             lread->slot < current_local_metas_->size()) {
    const ir::LocalSlotMeta& lm = (*current_local_metas_)[lread->slot];
    if (lm.hvl_kind == ir::HvlKind::kDynArray) {
      is_dyn = true;
      oa.elem_width = lm.hvl_elem_width;
      oa.elem_signed = lm.hvl_elem_signed;
      oa.elem_four_state = lm.hvl_elem_four_state;
    }
  } else if (std::holds_alternative<ir::ObjFieldReadIrExpr>(arg_expr.node)) {
    is_dyn = true;
  }

  if (is_dyn) {
    const EvalVal hv = EvalExpr(design, state, arg_expr, caller_locals, now, rec_depth + 1, 64);
    const auto handle = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
    if (!meta.dpi_fixed_dims.empty()) {
      oa.dims = meta.dpi_fixed_dims;
    } else if (handle != 0u) {
      DiscoverDpiNestedDynDims(hvl_heap, handle, oa.dims);
    }
    if (oa.dims.empty()) {
      oa.dims.push_back(ir::ArrayDimInfo{.left = 0, .right = -1, .count = 0});
      return true;
    }
    if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
      oa.elem_width = meta.width;
    }
    FlattenDpiNestedDynArray(hvl_heap, handle, 0u, oa.dims, meta.dir != ir::ArgDir::kOutput, oa);
    if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct && meta.dir != ir::ArgDir::kOutput &&
        !meta.dpi_struct_fields.empty()) {
      for (size_t idx = 0u; idx < oa.elements.size(); ++idx) {
        CollectDpiStructElementStrings(meta.dpi_struct_fields, oa.elements[idx], 0u,
                                       static_cast<uint64_t>(idx) * oa.elem_width,
                                       oa.struct_strings, lookup_fn);
      }
    }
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
  auto intern_fn = [&](std::string_view sv) { return InternLocalString(sv); };

  // Case 1: Fixed unpacked `SimArray` target.
  if (const auto* alv = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
      alv != nullptr && alv->indices.empty() && alv->array.IsValid() &&
      alv->array.Index() < design.arrays.size()) {
    const ir::SimArray& arr = design.arrays[alv->array.Index()];
    const uint32_t n =
        std::min<uint32_t>(arr.total_elems, static_cast<uint32_t>(oa.elements.size()));
    for (uint32_t idx = 0; idx < n; ++idx) {
      Logic4 v = oa.elements[idx].Resize(arr.elem_width, arr.elem_signed);
      if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct && !oa.struct_strings.empty()) {
        PatchStructElementStrings(v, static_cast<uint64_t>(idx) * oa.elem_width, oa.elem_width,
                                  oa.struct_strings, intern_fn);
      }
      CommitArrayWrite(mut_state, alv->array, idx, std::move(v));
    }
    return;
  }

  // Case 2: Dynamic or nested fixed `DynArraySlot` handle target (signal, local, or class field).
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
  } else if (const auto* oflv = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target);
             oflv != nullptr && oflv->obj_expr != nullptr) {
    const EvalVal ov = EvalExpr(design, mut_state, *oflv->obj_expr, caller_locals, 0, 0, 64);
    const ObjectId oid(static_cast<uint32_t>(ov.logic.ToU64().value_or(0)));
    if (const auto* obj = hvl_heap.GetObject(oid);
        obj != nullptr && obj->class_id.IsValid() &&
        obj->class_id.Index() < design.classes.size()) {
      const auto& cdef = design.classes[obj->class_id.Index()];
      if (const auto fit = cdef.field_index.find(oflv->field_name);
          fit != cdef.field_index.end() && fit->second < obj->fields.size()) {
        handle = obj->fields[fit->second].AsHandle();
      }
    }
  }

  if (handle != 0u) {
    const std::vector<ir::ArrayDimInfo>& dims =
        !oa.dims.empty() ? oa.dims : meta.dpi_fixed_dims;
    size_t cursor = 0u;
    if (!dims.empty()) {
      WritebackDpiNestedDynArray(hvl_heap, handle, 0u, dims, meta, oa, cursor, intern_fn);
    }
  }
}

}  // namespace svpp::sim
