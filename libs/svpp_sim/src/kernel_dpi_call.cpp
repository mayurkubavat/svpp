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

#include "kernel_dpi_fixed_array.hpp"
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

[[nodiscard]] bool HasValidDpiFixedDims(const ir::SubprogramArgMeta& meta) noexcept {
  return !meta.is_open_array && !meta.dpi_fixed_dims.empty() &&
         CheckedDimsProductFrom(meta.dpi_fixed_dims, 0u) > 0u;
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
    const auto n = static_cast<uint32_t>(slot->Size());
    const int32_t lo = static_cast<int32_t>(slot->index_lo);
    const int32_t hi = (n > 0u) ? (lo + static_cast<int32_t>(n) - 1) : (lo - 1);
    out_dims.push_back(ir::ArrayDimInfo{
        .left = slot->index_descending ? hi : lo,
        .right = slot->index_descending ? lo : hi,
        .count = n,
    });
    const bool nested =
        (slot->elem_kind == ir::HvlKind::kDynArray) ||
        (slot->elem_is_handle && !slot->Empty() &&
         heap.GetDynArray(slot->GetHandle(0)) != nullptr);
    if (!nested || slot->Empty()) break;
    cur = slot->GetHandle(0);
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
    if (slot == nullptr || i >= slot->Size() || ch == 0u) break;
    slot->Set(i, HvlValue::FromHandle(ch));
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
        if (read_values && slot != nullptr && i < slot->Size()) {
          if (const HvlValue elem = slot->Get(i); elem.is_string) {
            sv = elem.str;
          }
        }
        oa.str_elements.push_back(std::move(sv));
        oa.elements.push_back(Logic4::Zero(1, false));
      } else if (!read_values || slot == nullptr || i >= slot->Size()) {
        oa.elements.push_back(oa.elem_four_state ? Logic4::AllX(oa.elem_width, oa.elem_signed)
                                                 : Logic4::Zero(oa.elem_width, oa.elem_signed));
      } else {
        oa.elements.push_back(slot->Get(i).bits.Resize(oa.elem_width, oa.elem_signed));
      }
    }
    return;
  }
  for (uint32_t i = 0u; i < cnt; ++i) {
    const uint32_t child_h =
        (slot != nullptr && i < slot->Size()) ? slot->GetHandle(i) : 0u;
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
  const bool has_fixed = HasValidDpiFixedDims(meta);
  const uint32_t elem_w = std::max<uint32_t>(1u, oa.elem_width);
  if (is_leaf) {
    const uint64_t old_bytes = slot->ElemBytes();
    if (slot->Size() == 0u && has_fixed) {
      slot->index_lo = std::min(dims[dim_idx].left, dims[dim_idx].right);
      slot->index_descending = (dims[dim_idx].left > dims[dim_idx].right);
    }
    if (slot->Size() < cnt && has_fixed) {
      slot->Resize(cnt, is_str ? HvlValue::FromString({})
                               : HvlValue::FromLogic(oa.elem_four_state
                                                         ? Logic4::AllX(elem_w, oa.elem_signed)
                                                         : Logic4::Zero(elem_w, oa.elem_signed)));
    }
    const size_t n = std::min<size_t>(slot->Size(), cnt);
    for (size_t i = 0u; i < n; ++i) {
      const size_t elem_idx = cursor++;
      if (is_str) {
        if (elem_idx < oa.str_elements.size()) {
          slot->Set(i, HvlValue::FromString(oa.str_elements[elem_idx]));
        }
      } else if (elem_idx < oa.elements.size()) {
        Logic4 v = oa.elements[elem_idx].Resize(elem_w, oa.elem_signed);
        if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct && !oa.struct_strings.empty()) {
          PatchStructElementStrings(v, static_cast<uint64_t>(elem_idx) * elem_w, elem_w,
                                    oa.struct_strings, intern);
        }
        slot->Set(i, HvlValue::FromLogic(std::move(v)));
      }
    }
    (void)heap.AdjustSlotBytes(old_bytes, slot->ElemBytes());
    if (cnt > n) cursor += (cnt - n);
    return;
  }

  if (slot->Size() == 0u && has_fixed) {
    slot->index_lo = std::min(dims[dim_idx].left, dims[dim_idx].right);
    slot->index_descending = (dims[dim_idx].left > dims[dim_idx].right);
    slot->elem_is_handle = true;
    slot->elem_kind = ir::HvlKind::kDynArray;
  }
  if (slot->Size() < cnt && has_fixed) {
    const uint64_t old_bytes = slot->ElemBytes();
    slot->Resize(cnt, HvlValue::FromHandle(0u));
    (void)heap.AdjustSlotBytes(old_bytes, slot->ElemBytes());
  }
  const size_t n = std::min<size_t>(slot->Size(), cnt);
  for (size_t i = 0u; i < n; ++i) {
    uint32_t child_h = slot->GetHandle(i);
    if (child_h == 0u) {
      const ir::ArrayDimInfo& nd = dims[dim_idx + 1u];
      const bool next_leaf = (dim_idx + 2u == dims.size());
      const int64_t nlo = std::min(nd.left, nd.right);
      const bool ndesc = (nd.left > nd.right);
      child_h = heap.AllocDynArray(
          next_leaf ? elem_w : 64u, next_leaf ? oa.elem_signed : false,
          next_leaf && (oa.elem_dpi_type == ir::DpiTypeKind::kString), nd.count,
          next_leaf && oa.elem_four_state, nlo, ndesc, !next_leaf, {}, 0u,
          next_leaf ? ir::HvlKind::kNone : ir::HvlKind::kDynArray, {});
      slot = heap.GetDynArray(handle);
      if (slot == nullptr || child_h == 0u) return;
      slot->Set(i, HvlValue::FromHandle(child_h));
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
  const bool has_fixed = HasValidDpiFixedDims(meta);
  if (!meta.is_open_array && !has_fixed) {
    out_val.is_open_array = false;
    return false;
  }
  DpiOpenArrayData& oa = out_val.open_array;
  oa.elem_width = std::max<uint32_t>(1u, meta.width);
  oa.elem_signed = meta.is_signed;
  oa.elem_four_state = meta.four_state;
  oa.elem_dpi_type = meta.dpi_type;
  oa.elements.clear();
  oa.str_elements.clear();
  oa.struct_strings.clear();
  oa.dims.clear();
  ResetDpiFlatFixedArrayBuf(oa);

  const auto flat_plan = has_fixed ? PlanFlatDpiFixedArray(meta) : std::nullopt;
  const bool warn_2s_active = owner_kernel_ != nullptr &&
                              owner_kernel_->options_.xprop.warn_two_state &&
                              xprop_overlay_ == nullptr && meta.dir != ir::ArgDir::kOutput &&
                              IsTwoStateFlatDpiType(meta.dpi_type);

  auto lookup_fn = [&](uint64_t sid) { return LookupLocalString(sid); };
  auto marshal_sim_array = [&](ArrayId aid) -> bool {
    const ir::SimArray& arr = design.arrays[aid.Index()];
    out_val.is_open_array = true;
    oa.dims = arr.dims;
    oa.elem_width = arr.elem_width;
    oa.elem_signed = arr.elem_signed;
    oa.elem_four_state = arr.elem_four_state;
    if (flat_plan.has_value() && !(warn_2s_active && arr.elem_four_state)) {
      uint8_t* dst = InitDpiFlatFixedArrayBuf(oa, *flat_plan);
      PopulateSimArrayToFlatBuf(
          meta, *flat_plan, arr.total_elems, arr.elem_four_state, dst,
          [&](uint32_t idx) { return ReadArrayElemWithOverlay(state, aid, idx); });
      return true;
    }
    oa.elements.reserve(arr.total_elems);
    for (uint32_t idx = 0; idx < arr.total_elems; ++idx) {
      Logic4 v = (meta.dir == ir::ArgDir::kOutput)
                     ? (arr.elem_four_state ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                            : Logic4::Zero(arr.elem_width, arr.elem_signed))
                     : ReadArrayElemWithOverlay(state, aid, idx)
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
  };

  // Case 1: Fixed unpacked `SimArray` passed by bare identifier (`ArrayReadExpr` with no indices).
  if (const auto* aread = std::get_if<ir::ArrayReadExpr>(&arg_expr.node);
      aread != nullptr && aread->indices.empty() && aread->array.IsValid() &&
      aread->array.Index() < design.arrays.size()) {
    return marshal_sim_array(aread->array);
  }

  // Case 2: Dynamic, fixed-in-HVL, or `kFixedArrayRef` handle (signal, local, or class field).
  bool is_dyn = false;
  std::optional<uint32_t> resolved_handle;
  if (const auto* sread = std::get_if<ir::SignalReadExpr>(&arg_expr.node); sread != nullptr) {
    const SignalId rs = ResolveActiveSignal(sread->signal);
    if (rs.IsValid() && rs.Index() < design.signals.size()) {
      const ir::SimSignal& sig = design.signals[rs.Index()];
      if (sig.hvl_kind == ir::HvlKind::kDynArray || sig.hvl_kind == ir::HvlKind::kFixedArrayRef) {
        is_dyn = true;
        if (sig.hvl_elem_width > 0u) {
          oa.elem_width = sig.hvl_elem_width;
          oa.elem_signed = sig.hvl_elem_signed;
          oa.elem_four_state = sig.hvl_elem_four_state;
        }
      }
    }
  } else if (const auto* lread = std::get_if<ir::LocalReadExpr>(&arg_expr.node);
             lread != nullptr && current_local_metas_ != nullptr &&
             lread->slot < current_local_metas_->size()) {
    const ir::LocalSlotMeta& lm = (*current_local_metas_)[lread->slot];
    if (lm.hvl_kind == ir::HvlKind::kFixedArrayRef && active_ref_bindings_ != nullptr &&
        lread->slot < active_ref_bindings_->size() && (*active_ref_bindings_)[lread->slot].has_value()) {
      const RefBinding& rb = *(*active_ref_bindings_)[lread->slot];
      if (rb.fixed_array.IsValid() && rb.fixed_array.Index() < design.arrays.size()) {
        return marshal_sim_array(rb.fixed_array);
      }
      if (rb.lval != nullptr) {
        const EvalVal rv = ReadRefBinding(design, state, rb, now, rec_depth + 1u);
        resolved_handle = static_cast<uint32_t>(rv.logic.ToU64().value_or(0));
        is_dyn = true;
      }
    }
    if (!is_dyn &&
        (lm.hvl_kind == ir::HvlKind::kDynArray || lm.hvl_kind == ir::HvlKind::kFixedArrayRef)) {
      is_dyn = true;
    }
    if (is_dyn && lm.hvl_elem_width > 0u) {
      oa.elem_width = lm.hvl_elem_width;
      oa.elem_signed = lm.hvl_elem_signed;
      oa.elem_four_state = lm.hvl_elem_four_state;
    }
  } else if (const auto* ofread = std::get_if<ir::ObjFieldReadIrExpr>(&arg_expr.node);
             ofread != nullptr && ofread->obj_expr != nullptr) {
    const EvalVal ov = EvalExpr(design, state, *ofread->obj_expr, caller_locals, now, rec_depth + 1, 64);
    const ObjectId oid(static_cast<uint32_t>(ov.logic.ToU64().value_or(0)));
    if (const auto* obj = hvl_heap.GetObject(oid);
        obj != nullptr && obj->class_id.IsValid() &&
        obj->class_id.Index() < design.classes.size()) {
      const auto& cdef = design.classes[obj->class_id.Index()];
      if (const auto fit = cdef.field_index.find(ofread->field_name);
          fit != cdef.field_index.end() && fit->second < cdef.fields.size() &&
          fit->second < obj->fields.size()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        if (fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
            fm.hvl_kind == ir::HvlKind::kFixedArrayRef) {
          is_dyn = true;
          resolved_handle = obj->fields[fit->second].AsHandle();
          if (fm.elem_width > 0u) {
            oa.elem_width = fm.elem_width;
            oa.elem_signed = fm.elem_signed;
            oa.elem_four_state = fm.four_state;
          }
        }
      }
    }
  }

  if (is_dyn) {
    out_val.is_open_array = true;
    const uint32_t handle =
        resolved_handle.has_value()
            ? *resolved_handle
            : static_cast<uint32_t>(
                  EvalExpr(design, state, arg_expr, caller_locals, now, rec_depth + 1, 64)
                      .logic.ToU64()
                      .value_or(0));
    if (has_fixed) {
      oa.dims = meta.dpi_fixed_dims;
    } else if (handle != 0u) {
      DiscoverDpiNestedDynDims(hvl_heap, handle, oa.dims);
    }
    if (oa.dims.empty()) {
      oa.dims.push_back(ir::ArrayDimInfo{.left = 0, .right = -1, .count = 0});
      return true;
    }
    if (flat_plan.has_value() && !(warn_2s_active && oa.elem_four_state)) {
      uint8_t* dst = InitDpiFlatFixedArrayBuf(oa, *flat_plan);
      if (meta.dir != ir::ArgDir::kOutput) {
        size_t cursor = 0u;
        FlattenDynArrayToFlatBuf(hvl_heap, handle, 0u, oa.dims, meta, oa.elem_four_state, dst,
                                 flat_plan->elem_stride, flat_plan->elem_count, cursor);
      }
      return true;
    }
    if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct) {
      oa.elem_width = std::max<uint32_t>(1u, meta.width);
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
  out_val.is_open_array = false;
  return false;
}

void Kernel::Impl::MarshalDpiOpenArrayOut(const ir::SimDesign& design, StateBuffer& mut_state,
                                          const ir::SubprogramArgMeta& meta, const ir::IrLvalue& lv,
                                          const std::vector<Logic4>& caller_locals,
                                          const DpiArgVal& in_val) {
  const bool has_fixed = HasValidDpiFixedDims(meta);
  if (meta.dir == ir::ArgDir::kInput || !in_val.is_open_array || (!meta.is_open_array && !has_fixed)) {
    return;
  }
  const DpiOpenArrayData& oa = in_val.open_array;
  const bool use_flat = oa.has_flat_buf && oa.flat_elem_stride > 0u && !oa.flat_buf.empty();
  const uint8_t* flat_ptr =
      use_flat ? reinterpret_cast<const uint8_t*>(oa.flat_buf.data()) : nullptr;
  auto intern_fn = [&](std::string_view sv) { return InternLocalString(sv); };
  auto write_sim_array = [&](ArrayId aid) {
    const ir::SimArray& arr = design.arrays[aid.Index()];
    if (use_flat) {
      const uint32_t n =
          std::min<uint32_t>(arr.total_elems, static_cast<uint32_t>(oa.flat_elem_count));
      for (uint32_t idx = 0u; idx < n; ++idx) {
        CommitArrayWrite(mut_state, aid, idx,
                         ReadFlatElemToLogic4(flat_ptr + static_cast<size_t>(idx) * oa.flat_elem_stride,
                                              meta.dpi_type, meta.width, meta.is_signed,
                                              arr.elem_width, arr.elem_signed));
      }
      return;
    }
    const uint32_t n =
        std::min<uint32_t>(arr.total_elems, static_cast<uint32_t>(oa.elements.size()));
    for (uint32_t idx = 0; idx < n; ++idx) {
      Logic4 v = oa.elements[idx].Resize(arr.elem_width, arr.elem_signed);
      if (meta.dpi_type == ir::DpiTypeKind::kUnpackedStruct && !oa.struct_strings.empty()) {
        PatchStructElementStrings(v, static_cast<uint64_t>(idx) * oa.elem_width, oa.elem_width,
                                  oa.struct_strings, intern_fn);
      }
      CommitArrayWrite(mut_state, aid, idx, std::move(v));
    }
  };

  // Case 1: Fixed unpacked `SimArray` target (`ArrayLval` or `ArrayRefLval`).
  if (const auto* alv = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
      alv != nullptr && alv->indices.empty() && alv->array.IsValid() &&
      alv->array.Index() < design.arrays.size()) {
    write_sim_array(alv->array);
    return;
  }
  if (const auto* arlv = std::get_if<ir::ArrayRefLval>(&lv.target);
      arlv != nullptr && arlv->array.IsValid() && arlv->array.Index() < design.arrays.size()) {
    write_sim_array(arlv->array);
    return;
  }

  const std::vector<ir::ArrayDimInfo>& dims =
      has_fixed ? meta.dpi_fixed_dims : oa.dims;
  if (dims.empty()) {
    return;
  }
  const bool is_str =
      (oa.elem_dpi_type == ir::DpiTypeKind::kString) || (meta.dpi_type == ir::DpiTypeKind::kString);

  auto write_or_lazy_alloc = [&](uint32_t cur_handle,
                                 const std::function<void(uint32_t)>& store_new_handle) {
    uint32_t h = cur_handle;
    const bool needs_alloc = (h == 0u || hvl_heap.GetDynArray(h) == nullptr);
    if (needs_alloc) {
      if (!has_fixed && CheckedDimsProductFrom(dims, 0u) == 0u) {
        return;
      }
      h = AllocDpiNestedDynArray(hvl_heap, 0u, dims, oa, is_str);
      if (h == 0u) {
        ReportHeapLimitIfExceeded();
        return;
      }
    }
    size_t cursor = 0u;
    if (use_flat) {
      WritebackFlatBufToNestedDynArray(hvl_heap, h, 0u, dims, meta, oa, flat_ptr, cursor);
    } else {
      WritebackDpiNestedDynArray(hvl_heap, h, 0u, dims, meta, oa, cursor, intern_fn);
    }
    if (needs_alloc) {
      store_new_handle(h);
    }
  };

  // Case 2: `SignalLval` (`kDynArray` or `kFixedArrayRef`, e.g., static local fixed arrays).
  if (const auto* slv = std::get_if<ir::SignalLval>(&lv.target); slv != nullptr) {
    const SignalId rs = ResolveActiveSignal(slv->signal);
    if (rs.IsValid() && rs.Index() < design.signals.size()) {
      const ir::SimSignal& sig = design.signals[rs.Index()];
      if (sig.hvl_kind == ir::HvlKind::kDynArray || sig.hvl_kind == ir::HvlKind::kFixedArrayRef) {
        uint32_t handle = 0u;
        if (const auto cur = ReadEffectiveSignal(mut_state, rs); cur.has_value()) {
          handle = static_cast<uint32_t>(cur->ToU64().value_or(0));
        }
        write_or_lazy_alloc(handle, [&](uint32_t nh) {
          CommitSignalWrite(design, mut_state, rs, Logic4::FromU64(64u, nh, false), current_proc_);
        });
      }
    }
    return;
  }

  // Case 3: `LocalLval` (`kDynArray` or `kFixedArrayRef`, including `ref` formal bindings).
  if (const auto* llv = std::get_if<ir::LocalLval>(&lv.target); llv != nullptr) {
    const ir::LocalSlotMeta* lm =
        (current_local_metas_ != nullptr && llv->slot < current_local_metas_->size())
            ? &(*current_local_metas_)[llv->slot]
            : nullptr;
    const ir::HvlKind lhk =
        (lv.hvl_kind != ir::HvlKind::kNone || lm == nullptr) ? lv.hvl_kind : lm->hvl_kind;
    if (lhk != ir::HvlKind::kDynArray && lhk != ir::HvlKind::kFixedArrayRef) {
      return;
    }
    if (active_ref_bindings_ != nullptr && llv->slot < active_ref_bindings_->size() &&
        (*active_ref_bindings_)[llv->slot].has_value()) {
      const RefBinding& rb = *(*active_ref_bindings_)[llv->slot];
      if (rb.is_const) {
        return;
      }
      if (rb.fixed_array.IsValid() && rb.fixed_array.Index() < design.arrays.size()) {
        write_sim_array(rb.fixed_array);
        return;
      }
      if (rb.lval != nullptr) {
        const EvalVal cur_v = ReadRefBinding(design, mut_state, rb, 0, 0);
        const auto handle = static_cast<uint32_t>(cur_v.logic.ToU64().value_or(0));
        write_or_lazy_alloc(handle, [&](uint32_t nh) {
          WriteRefBinding(design, mut_state, rb, std::nullopt, Logic4::FromU64(64u, nh, false),
                          std::nullopt, caller_locals, 0, current_proc_, ir::HvlKind::kDynArray);
        });
        return;
      }
    }
    if (llv->slot >= caller_locals.size()) {
      return;
    }
    const auto handle =
        static_cast<uint32_t>(ReadLocalSlot(llv->slot, caller_locals).ToU64().value_or(0));
    bool stored_new = false;
    write_or_lazy_alloc(handle, [&](uint32_t nh) {
      stored_new = true;
      const Logic4 hval = Logic4::FromU64(64u, nh, false);
      if (caller_locals_for_calls_ != nullptr && &caller_locals == caller_locals_for_calls_ &&
          llv->slot < caller_locals_for_calls_->size()) {
        SetLocalSlotAndNotify(llv->slot, *caller_locals_for_calls_, hval);
      } else if (current_proc_.IsValid() && current_proc_.Index() < procs.size() &&
                 &caller_locals == &procs[current_proc_.Index()].locals &&
                 llv->slot < procs[current_proc_.Index()].locals.size()) {
        SetLocalSlotAndNotify(llv->slot, procs[current_proc_.Index()].locals, hval);
      }
    });
    if (!stored_new && current_shared_cells_ != nullptr &&
        llv->slot < current_shared_cells_->size() && (*current_shared_cells_)[llv->slot] != 0u) {
      NotifyLocalCellChanged((*current_shared_cells_)[llv->slot]);
    }
    return;
  }

  // Case 4: `ObjFieldLval` (class-field dynamic or fixed-size unpacked array).
  if (const auto* oflv = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target);
      oflv != nullptr && oflv->obj_expr != nullptr) {
    const EvalVal ov = EvalExpr(design, mut_state, *oflv->obj_expr, caller_locals, 0, 0, 64);
    const ObjectId oid(static_cast<uint32_t>(ov.logic.ToU64().value_or(0)));
    if (const auto* obj = hvl_heap.GetObject(oid);
        obj != nullptr && obj->class_id.IsValid() &&
        obj->class_id.Index() < design.classes.size()) {
      const auto& cdef = design.classes[obj->class_id.Index()];
      if (const auto fit = cdef.field_index.find(oflv->field_name);
          fit != cdef.field_index.end() && fit->second < cdef.fields.size() &&
          fit->second < obj->fields.size()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        if (!fm.is_array && fm.hvl_kind != ir::HvlKind::kDynArray &&
            fm.hvl_kind != ir::HvlKind::kFixedArrayRef) {
          return;
        }
        const uint32_t fidx = fit->second;
        const uint32_t handle = obj->fields[fidx].AsHandle();
        bool stored_new = false;
        write_or_lazy_alloc(handle, [&](uint32_t nh) {
          stored_new = true;
          SetObjFieldAndNotify(oid.raw, fidx, HvlValue::FromHandle(nh));
        });
        if (!stored_new) {
          NotifyObjFieldChanged(oid.raw, fidx);
        }
      }
    }
  }
}

}  // namespace svpp::sim
