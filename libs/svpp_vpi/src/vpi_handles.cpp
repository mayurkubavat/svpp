// =============================================================================
// libs/svpp_vpi/src/vpi_handles.cpp — IEEE 1800-2023 §37 VPI Handle Traversal
// =============================================================================
//
// @file vpi_handles.cpp
// @brief Implements `vpi_handle`, `vpi_handle_by_index`, `vpi_handle_by_name`,
//        `vpi_iterate`, and `vpi_scan`.
//
// Invariants:
//   - IEEE 1735 IP-protection rights are enforced on all handle navigation,
//     indexing, name lookup (including `gen_by_path` and struct fields), and
//     iteration paths.
//   - `vpi_scan()` automatically frees exhausted iterators per IEEE 1800 §38.34.
// =============================================================================

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vpi_internal.hpp"

extern "C" {

vpiHandle vpi_handle(PLI_INT32 type, vpiHandle refHandle) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || refHandle == nullptr) {
    return nullptr;
  }
  const svpp::vpi::HandleObj* obj = ctx->ResolveHandle(refHandle);
  if (obj == nullptr) {
    return nullptr;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_handle denied by IEEE 1735 IP protection rights");
    return nullptr;
  }

  switch (obj->kind) {
    case svpp::vpi::HandleKind::kSignal: {
      if (obj->index >= ctx->design.signals.size()) {
        return nullptr;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      if (type == vpiLeftRange) {
        return ctx->MakeConstIntHandle(sig.msb);
      }
      if (type == vpiRightRange) {
        return ctx->MakeConstIntHandle(sig.lsb);
      }
      if ((type == vpiScope || type == vpiParent) && sig.scope.IsValid()) {
        return ctx->scope_handles[static_cast<uint32_t>(sig.scope.Index())];
      }
      break;
    }
    case svpp::vpi::HandleKind::kSignalAlias: {
      if (obj->index >= ctx->design.signal_aliases.size()) {
        return nullptr;
      }
      const svpp::ir::SimSignalAlias& alias = ctx->design.signal_aliases[obj->index];
      if (!alias.target.IsValid() || alias.target.Index() >= ctx->design.signals.size()) {
        return nullptr;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[alias.target.Index()];
      if (type == vpiLeftRange) {
        return ctx->MakeConstIntHandle(sig.msb);
      }
      if (type == vpiRightRange) {
        return ctx->MakeConstIntHandle(sig.lsb);
      }
      if ((type == vpiScope || type == vpiParent) && alias.scope.IsValid()) {
        return ctx->scope_handles[static_cast<uint32_t>(alias.scope.Index())];
      }
      break;
    }
    case svpp::vpi::HandleKind::kBitSelect: {
      if (obj->index >= ctx->design.signals.size()) {
        return nullptr;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      if (type == vpiParent) {
        return ctx->signal_handles[obj->index];
      }
      if (type == vpiScope && sig.scope.IsValid()) {
        return ctx->scope_handles[static_cast<uint32_t>(sig.scope.Index())];
      }
      if (type == vpiIndex) {
        return ctx->MakeConstIntHandle(obj->user_index);
      }
      break;
    }
    case svpp::vpi::HandleKind::kStructMember: {
      if (obj->index >= ctx->design.signals.size()) {
        return nullptr;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      const auto fields = sig.StructFields();
      if (obj->sub_index >= fields.size()) {
        return nullptr;
      }
      const svpp::ir::StructFieldInfo& fld = fields[obj->sub_index];
      if (type == vpiLeftRange) {
        return ctx->MakeConstIntHandle(fld.width > 0u ? static_cast<int32_t>(fld.width - 1u) : 0);
      }
      if (type == vpiRightRange) {
        return ctx->MakeConstIntHandle(0);
      }
      if (type == vpiParent) {
        return ctx->signal_handles[obj->index];
      }
      if (type == vpiScope && sig.scope.IsValid()) {
        return ctx->scope_handles[static_cast<uint32_t>(sig.scope.Index())];
      }
      break;
    }
    case svpp::vpi::HandleKind::kArray: {
      if (obj->index >= ctx->design.arrays.size()) {
        return nullptr;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (!arr.dims.empty()) {
        if (type == vpiLeftRange) {
          return ctx->MakeConstIntHandle(arr.dims[0].left);
        }
        if (type == vpiRightRange) {
          return ctx->MakeConstIntHandle(arr.dims[0].right);
        }
      }
      if ((type == vpiScope || type == vpiParent) && arr.scope.IsValid()) {
        return ctx->scope_handles[static_cast<uint32_t>(arr.scope.Index())];
      }
      break;
    }
    case svpp::vpi::HandleKind::kArraySlice: {
      if (obj->index >= ctx->design.arrays.size()) {
        return nullptr;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (obj->dim_depth < arr.dims.size()) {
        if (type == vpiLeftRange) {
          return ctx->MakeConstIntHandle(arr.dims[obj->dim_depth].left);
        }
        if (type == vpiRightRange) {
          return ctx->MakeConstIntHandle(arr.dims[obj->dim_depth].right);
        }
      }
      if (type == vpiParent) {
        return ctx->array_handles[obj->index];
      }
      if (type == vpiScope && arr.scope.IsValid()) {
        return ctx->scope_handles[static_cast<uint32_t>(arr.scope.Index())];
      }
      if (type == vpiIndex) {
        return ctx->MakeConstIntHandle(obj->user_index);
      }
      break;
    }
    case svpp::vpi::HandleKind::kArrayWord: {
      if (obj->index >= ctx->design.arrays.size()) {
        return nullptr;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (type == vpiLeftRange) {
        return ctx->MakeConstIntHandle(
            arr.elem_width > 0u ? static_cast<int32_t>(arr.elem_width - 1u) : 0);
      }
      if (type == vpiRightRange) {
        return ctx->MakeConstIntHandle(0);
      }
      if (type == vpiParent) {
        return ctx->array_handles[obj->index];
      }
      if (type == vpiScope && arr.scope.IsValid()) {
        return ctx->scope_handles[static_cast<uint32_t>(arr.scope.Index())];
      }
      if (type == vpiIndex) {
        return ctx->MakeConstIntHandle(obj->user_index);
      }
      break;
    }
    case svpp::vpi::HandleKind::kGenScopeArray: {
      if (obj->index >= ctx->gen_arrays.size()) {
        return nullptr;
      }
      const auto& ga = ctx->gen_arrays[obj->index];
      if (type == vpiLeftRange) {
        return ctx->MakeConstIntHandle(ga.left_idx);
      }
      if (type == vpiRightRange) {
        return ctx->MakeConstIntHandle(ga.right_idx);
      }
      if (type == vpiScope || type == vpiParent || type == vpiModule) {
        return ga.parent_scope;
      }
      break;
    }
    case svpp::vpi::HandleKind::kGenScope: {
      if (obj->index >= ctx->gen_scopes.size()) {
        return nullptr;
      }
      const auto& gs = ctx->gen_scopes[obj->index];
      if (type == vpiIndex) {
        return ctx->MakeConstIntHandle(gs.gen_index);
      }
      if (type == vpiScope || type == vpiParent || type == vpiModule) {
        return gs.parent_scope;
      }
      break;
    }
    case svpp::vpi::HandleKind::kParameter: {
      if (obj->index < ctx->design.scopes.size() &&
          (type == vpiScope || type == vpiParent || type == vpiModule)) {
        return ctx->scope_handles[obj->index];
      }
      break;
    }
    case svpp::vpi::HandleKind::kScope: {
      if (obj->index < ctx->design.scopes.size()) {
        const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
        if ((type == vpiScope || type == vpiParent || type == vpiModule) && sc.parent.IsValid()) {
          if (!svpp::vpi::IsScopeHierarchyVpiAllowed(ctx->design, sc.parent,
                                                     /*include_self=*/false)) {
            ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                             "vpi_handle parent denied by IEEE 1735 IP protection rights");
            return nullptr;
          }
          return ctx->scope_handles[static_cast<uint32_t>(sc.parent.Index())];
        }
      }
      break;
    }
    case svpp::vpi::HandleKind::kAssertion:
      return svpp::vpi::GetAssertionRelatedHandle(*ctx, *obj, type);
    default:
      break;
  }
  return nullptr;
}

vpiHandle vpi_handle_by_index(vpiHandle object, PLI_INT32 indx) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const svpp::vpi::HandleObj* obj = ctx->ResolveHandle(object);
  if (obj == nullptr) {
    return nullptr;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_handle_by_index denied by IEEE 1735 IP protection rights");
    return nullptr;
  }

  if (obj->kind == svpp::vpi::HandleKind::kGenScopeArray && obj->index < ctx->gen_arrays.size()) {
    for (uint32_t gid : ctx->gen_arrays[obj->index].scope_ids) {
      if (ctx->gen_scopes[gid].gen_index == indx) {
        return ctx->gen_scope_handles[gid];
      }
    }
    return nullptr;
  }

  if ((obj->kind == svpp::vpi::HandleKind::kSignal && obj->index < ctx->design.signals.size()) ||
      (obj->kind == svpp::vpi::HandleKind::kSignalAlias &&
       obj->index < ctx->design.signal_aliases.size())) {
    const uint32_t sig_idx =
        (obj->kind == svpp::vpi::HandleKind::kSignal)
            ? obj->index
            : static_cast<uint32_t>(ctx->design.signal_aliases[obj->index].target.Index());
    if (sig_idx >= ctx->design.signals.size()) {
      return nullptr;
    }
    const svpp::ir::SimSignal& sig = ctx->design.signals[sig_idx];
    if (sig.is_real || sig.hvl_kind == svpp::ir::HvlKind::kString) {
      return nullptr;
    }
    const auto bit_off = svpp::vpi::NormalizeSignalBitIndex(sig, indx);
    if (!bit_off.has_value()) {
      return nullptr;
    }
    const bool from_collapsed_in = (obj->kind == svpp::vpi::HandleKind::kSignalAlias) &&
                                   ctx->design.signal_aliases[obj->index].is_input_port;
    svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kBitSelect);
    h->index = sig_idx;
    h->sub_index = *bit_off;
    h->user_index = indx;
    h->from_collapsed_input_alias = from_collapsed_in;
    return h->self_handle;
  }

  if (obj->kind == svpp::vpi::HandleKind::kStructMember &&
      obj->index < ctx->design.signals.size()) {
    const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
    const auto fields = sig.StructFields();
    if (obj->sub_index >= fields.size()) {
      return nullptr;
    }
    const svpp::ir::StructFieldInfo& fld = fields[obj->sub_index];
    if (indx < 0 || std::cmp_greater_equal(indx, fld.width)) {
      return nullptr;
    }
    svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kBitSelect);
    h->index = obj->index;
    h->sub_index = fld.lsb_offset + static_cast<uint32_t>(indx);
    h->user_index = indx;
    h->from_collapsed_input_alias = obj->from_collapsed_input_alias;
    return h->self_handle;
  }

  if ((obj->kind == svpp::vpi::HandleKind::kArray ||
       obj->kind == svpp::vpi::HandleKind::kArraySlice) &&
      obj->index < ctx->design.arrays.size()) {
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    const uint32_t dim_idx = (obj->kind == svpp::vpi::HandleKind::kArray) ? 0u : obj->dim_depth;
    const uint32_t base_off = (obj->kind == svpp::vpi::HandleKind::kArray) ? 0u : obj->sub_index;
    const auto norm = arr.NormalizeIndex(dim_idx, indx);
    if (!norm.has_value()) {
      return nullptr;
    }
    const uint32_t stride = svpp::vpi::ArrayDimStride(arr, dim_idx);
    const uint32_t next_off = base_off + (*norm * stride);
    if (dim_idx + 1u < arr.dims.size()) {
      svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kArraySlice);
      h->index = obj->index;
      h->sub_index = next_off;
      h->dim_depth = dim_idx + 1u;
      h->user_index = indx;
      return h->self_handle;
    }
    svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kArrayWord);
    h->index = obj->index;
    h->sub_index = next_off;
    h->dim_depth = static_cast<uint32_t>(arr.dims.size());
    h->user_index = indx;
    return h->self_handle;
  }

  return nullptr;
}

vpiHandle vpi_handle_by_name(const PLI_BYTE8* name, vpiHandle scope) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || name == nullptr) {
    return nullptr;
  }
  const std::string_view name_sv(name);

  if (scope != nullptr) {
    const svpp::vpi::HandleObj* sc_obj = ctx->ResolveHandle(scope);
    if (sc_obj == nullptr) {
      return nullptr;
    }
    if ((sc_obj->kind == svpp::vpi::HandleKind::kSignal &&
         sc_obj->index < ctx->design.signals.size()) ||
        (sc_obj->kind == svpp::vpi::HandleKind::kSignalAlias &&
         sc_obj->index < ctx->design.signal_aliases.size())) {
      if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *sc_obj)) {
        ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                         "VPI struct field access denied by IEEE 1735 IP protection rights");
        return nullptr;
      }
      const uint32_t sig_idx =
          (sc_obj->kind == svpp::vpi::HandleKind::kSignal)
              ? sc_obj->index
              : static_cast<uint32_t>(ctx->design.signal_aliases[sc_obj->index].target.Index());
      if (sig_idx >= ctx->design.signals.size()) {
        return nullptr;
      }
      const bool from_collapsed_in = (sc_obj->kind == svpp::vpi::HandleKind::kSignalAlias) &&
                                     ctx->design.signal_aliases[sc_obj->index].is_input_port;
      const svpp::ir::SimSignal& sig = ctx->design.signals[sig_idx];
      const auto fields = sig.StructFields();
      for (uint32_t fi = 0; fi < static_cast<uint32_t>(fields.size()); ++fi) {
        if (fields[fi].name == name_sv) {
          svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kStructMember);
          h->index = sig_idx;
          h->sub_index = fi;
          h->from_collapsed_input_alias = from_collapsed_in;
          return h->self_handle;
        }
      }
      return nullptr;
    }
    if (sc_obj->kind == svpp::vpi::HandleKind::kGenScope &&
        sc_obj->index < ctx->gen_scopes.size()) {
      if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *sc_obj)) {
        ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                         "VPI generate-scope access denied by IEEE 1735 IP protection rights");
        return nullptr;
      }
      const auto& gs = ctx->gen_scopes[sc_obj->index];
      for (const auto& entry : gs.signals) {
        if (entry.local_name == name_sv) {
          const svpp::vpi::HandleObj* eo = ctx->ResolveHandle(entry.handle);
          if (eo == nullptr || !svpp::vpi::IsHandleVpiAllowed(*ctx, *eo)) {
            ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                             "VPI access denied by IEEE 1735 IP protection rights");
            return nullptr;
          }
          return entry.handle;
        }
      }
      for (const auto& entry : gs.arrays) {
        if (entry.local_name == name_sv) {
          const svpp::vpi::HandleObj* eo = ctx->ResolveHandle(entry.handle);
          if (eo == nullptr || !svpp::vpi::IsHandleVpiAllowed(*ctx, *eo)) {
            ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                             "VPI access denied by IEEE 1735 IP protection rights");
            return nullptr;
          }
          return entry.handle;
        }
      }
      for (uint32_t aid : gs.child_gen_arrays) {
        if (ctx->gen_arrays[aid].name == name_sv) {
          vpiHandle ch = ctx->gen_array_handles[aid];
          const svpp::vpi::HandleObj* co = ctx->ResolveHandle(ch);
          if (co == nullptr || !svpp::vpi::IsHandleVpiAllowed(*ctx, *co)) {
            ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                             "VPI access denied by IEEE 1735 IP protection rights");
            return nullptr;
          }
          return ch;
        }
      }
      // Fall through to full-path lookup below using `gs.full_path + "." + name`.
    }
  }

  std::string full_name(name_sv);
  if (scope != nullptr) {
    const svpp::vpi::HandleObj* sc_obj = ctx->ResolveHandle(scope);
    if (sc_obj != nullptr && sc_obj->kind == svpp::vpi::HandleKind::kScope &&
        sc_obj->index < ctx->design.scopes.size()) {
      full_name = ctx->design.scopes[sc_obj->index].full_path + "." + full_name;
    } else if (sc_obj != nullptr && sc_obj->kind == svpp::vpi::HandleKind::kGenScope &&
               sc_obj->index < ctx->gen_scopes.size()) {
      full_name = ctx->gen_scopes[sc_obj->index].full_path + "." + full_name;
    }
  }

  if (const auto git = ctx->gen_by_path.find(full_name); git != ctx->gen_by_path.end()) {
    const svpp::vpi::HandleObj* gobj = ctx->ResolveHandle(git->second);
    if (gobj != nullptr && !svpp::vpi::IsHandleVpiAllowed(*ctx, *gobj)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI generate-scope access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return git->second;
  }
  if (const auto aidx = ctx->design.FindSignalAlias(full_name);
      aidx.has_value() && *aidx < ctx->alias_handles.size()) {
    const vpiHandle ah = ctx->alias_handles[*aidx];
    const svpp::vpi::HandleObj* aobj = ctx->ResolveHandle(ah);
    if (aobj == nullptr || !svpp::vpi::IsHandleVpiAllowed(*ctx, *aobj)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return ah;
  }
  if (const auto sid = ctx->design.FindSignal(full_name); sid.has_value()) {
    const vpiHandle sh = ctx->signal_handles[static_cast<uint32_t>(sid->Index())];
    const svpp::vpi::HandleObj* sobj = ctx->ResolveHandle(sh);
    if (sobj == nullptr || !svpp::vpi::IsHandleVpiAllowed(*ctx, *sobj)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return sh;
  }
  if (const auto aid = ctx->design.FindArray(full_name); aid.has_value()) {
    const vpiHandle ah = ctx->array_handles[static_cast<uint32_t>(aid->Index())];
    const svpp::vpi::HandleObj* aobj = ctx->ResolveHandle(ah);
    if (aobj == nullptr || !svpp::vpi::IsHandleVpiAllowed(*ctx, *aobj)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return ah;
  }
  if (const auto sc = ctx->design.FindScope(full_name); sc.has_value()) {
    if (!svpp::vpi::IsScopeHierarchyVpiAllowed(ctx->design, *sc,
                                               /*include_self=*/false)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI internal sub-scope access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return ctx->scope_handles[static_cast<uint32_t>(sc->Index())];
  }
  if (const auto pit = ctx->param_by_path.find(full_name); pit != ctx->param_by_path.end()) {
    const svpp::vpi::HandleObj* pobj = ctx->ResolveHandle(pit->second);
    if (pobj != nullptr && !svpp::vpi::IsHandleVpiAllowed(*ctx, *pobj)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI parameter access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return pit->second;
  }
  if (vpiHandle ah = svpp::vpi::FindAssertionByPath(*ctx, full_name); ah != nullptr) {
    return ah;
  }
  // Support direct `path.struct_sig.field` lookup when queried from root/module scope.
  const size_t dot = full_name.rfind('.');
  if (dot != std::string::npos && dot + 1u < full_name.size()) {
    const std::string parent_path = full_name.substr(0u, dot);
    const std::string_view fld_name(full_name.data() + dot + 1u, full_name.size() - dot - 1u);
    if (const auto sid = ctx->design.FindSignal(parent_path); sid.has_value()) {
      const auto aidx = ctx->design.FindSignalAlias(parent_path);
      const bool from_collapsed_in = aidx.has_value() &&
                                     *aidx < ctx->design.signal_aliases.size() &&
                                     ctx->design.signal_aliases[*aidx].is_input_port;
      const vpiHandle sh = (aidx.has_value() && *aidx < ctx->alias_handles.size())
                               ? ctx->alias_handles[*aidx]
                               : ctx->signal_handles[static_cast<uint32_t>(sid->Index())];
      const svpp::vpi::HandleObj* sobj = ctx->ResolveHandle(sh);
      if (sobj == nullptr || !svpp::vpi::IsHandleVpiAllowed(*ctx, *sobj)) {
        ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                         "VPI struct field access denied by IEEE 1735 IP protection rights");
        return nullptr;
      }
      const auto sidx = static_cast<uint32_t>(sid->Index());
      const auto fields = ctx->design.signals[sidx].StructFields();
      for (uint32_t fi = 0; fi < static_cast<uint32_t>(fields.size()); ++fi) {
        if (fields[fi].name == fld_name) {
          svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kStructMember);
          h->index = sidx;
          h->sub_index = fi;
          h->from_collapsed_input_alias = from_collapsed_in;
          return h->self_handle;
        }
      }
    }
  }
  // Support trailing `[idx]` indexing on unpacked arrays and bit-selects (e.g. `tb.mem[3]`).
  if (!full_name.empty() && full_name.back() == ']') {
    std::string_view cur_sv = full_name;
    std::vector<int32_t> rev_idx;
    while (!cur_sv.empty() && cur_sv.back() == ']') {
      const size_t lb = cur_sv.rfind('[');
      if (lb == std::string_view::npos) {
        break;
      }
      const std::string_view inside = cur_sv.substr(lb + 1u, cur_sv.size() - lb - 2u);
      int32_t idx = 0;
      const auto [ptr, ec] = std::from_chars(inside.data(), inside.data() + inside.size(), idx);
      if (inside.empty() || ec != std::errc{} || ptr != inside.data() + inside.size()) {
        break;
      }
      rev_idx.push_back(idx);
      cur_sv = cur_sv.substr(0u, lb);
    }
    if (!rev_idx.empty() && !cur_sv.empty()) {
      const std::string base_path(cur_sv);
      vpiHandle cur_h = vpi_handle_by_name(base_path.c_str(), nullptr);
      if (cur_h != nullptr) {
        const svpp::vpi::HandleObj* cur_o = ctx->ResolveHandle(cur_h);
        bool cur_trans = (cur_o != nullptr && !cur_o->is_static);
        for (auto it = rev_idx.rbegin(); it != rev_idx.rend() && cur_h != nullptr; ++it) {
          vpiHandle next_h = vpi_handle_by_index(cur_h, *it);
          if (cur_trans) {
            (void)vpi_release_handle(cur_h);
          }
          cur_h = next_h;
          cur_o = (cur_h != nullptr) ? ctx->ResolveHandle(cur_h) : nullptr;
          cur_trans = (cur_o != nullptr && !cur_o->is_static);
        }
        return cur_h;
      }
    }
  }
  return nullptr;
}

vpiHandle vpi_iterate(PLI_INT32 type, vpiHandle refHandle) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr) {
    return nullptr;
  }
  std::vector<vpiHandle> items;
  if ((type == vpiModule || type == vpiInstance) && refHandle == nullptr) {
    for (const svpp::ir::SimScope& sc : ctx->design.scopes) {
      if (!sc.parent.IsValid()) {
        items.push_back(ctx->scope_handles[static_cast<uint32_t>(sc.id.Index())]);
      }
    }
  } else if (refHandle == nullptr && svpp::vpi::IsAssertionIterType(type)) {
    svpp::vpi::CollectAssertionIterItems(*ctx, type, std::nullopt, items);
  } else if (refHandle != nullptr) {
    const svpp::vpi::HandleObj* ref = ctx->ResolveHandle(refHandle);
    if (ref == nullptr) {
      return nullptr;
    }
    if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *ref)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "vpi_iterate denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    if (ref->kind == svpp::vpi::HandleKind::kScope && ref->index < ctx->design.scopes.size()) {
      const svpp::ir::SimScope& sc = ctx->design.scopes[ref->index];
      const bool scope_vpi_allowed =
          svpp::vpi::IsScopeHierarchyVpiAllowed(ctx->design, sc.id, /*include_self=*/true);
      if (type == vpiModule || type == vpiInternalScope || type == vpiInstance) {
        if (scope_vpi_allowed) {
          for (svpp::ScopeId cid : sc.children) {
            items.push_back(ctx->scope_handles[static_cast<uint32_t>(cid.Index())]);
          }
          if (type == vpiInternalScope || type == vpiInstance) {
            for (uint32_t aid : ctx->scope_gen_arrays[ref->index]) {
              items.push_back(ctx->gen_array_handles[aid]);
            }
          }
        }
      } else if (type == vpiGenScopeArray) {
        if (scope_vpi_allowed) {
          for (uint32_t aid : ctx->scope_gen_arrays[ref->index]) {
            items.push_back(ctx->gen_array_handles[aid]);
          }
        }
      } else if (type == vpiNet) {
        for (svpp::SignalId sid : sc.signals) {
          if (!ctx->signal_in_gen_scope[sid.Index()] &&
              ctx->design.signals[sid.Index()].net_kind != svpp::NetKind::kVar &&
              ctx->design.IsSignalVpiAllowed(sid)) {
            items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
        for (uint32_t aidx : sc.signal_aliases) {
          if (aidx < ctx->alias_handles.size() &&
              ctx->design.signal_aliases[aidx].net_kind != svpp::NetKind::kVar) {
            const vpiHandle ah = ctx->alias_handles[aidx];
            if (const auto* ao = ctx->ResolveHandle(ah);
                ao != nullptr && svpp::vpi::IsHandleVpiAllowed(*ctx, *ao)) {
              items.push_back(ah);
            }
          }
        }
      } else if (type == vpiReg || type == vpiVariables) {
        for (svpp::SignalId sid : sc.signals) {
          if (!ctx->signal_in_gen_scope[sid.Index()] &&
              ctx->design.signals[sid.Index()].net_kind == svpp::NetKind::kVar &&
              ctx->design.IsSignalVpiAllowed(sid)) {
            items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
        for (uint32_t aidx : sc.signal_aliases) {
          if (aidx < ctx->alias_handles.size() &&
              ctx->design.signal_aliases[aidx].net_kind == svpp::NetKind::kVar) {
            const vpiHandle ah = ctx->alias_handles[aidx];
            if (const auto* ao = ctx->ResolveHandle(ah);
                ao != nullptr && svpp::vpi::IsHandleVpiAllowed(*ctx, *ao)) {
              items.push_back(ah);
            }
          }
        }
      } else if (type == vpiPort) {
        for (svpp::SignalId sid : sc.signals) {
          if (!ctx->signal_in_gen_scope[sid.Index()] && ctx->design.signals[sid.Index()].is_port &&
              ctx->design.IsSignalVpiAllowed(sid)) {
            items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
        for (uint32_t aidx : sc.signal_aliases) {
          if (aidx < ctx->alias_handles.size() && ctx->design.signal_aliases[aidx].is_port) {
            const vpiHandle ah = ctx->alias_handles[aidx];
            if (const auto* ao = ctx->ResolveHandle(ah);
                ao != nullptr && svpp::vpi::IsHandleVpiAllowed(*ctx, *ao)) {
              items.push_back(ah);
            }
          }
        }
      } else if (type == vpiParameter) {
        if (scope_vpi_allowed && ref->index < ctx->scope_param_handles.size()) {
          for (vpiHandle ph : ctx->scope_param_handles[ref->index]) {
            items.push_back(ph);
          }
        }
      } else if (type == vpiRegArray || type == vpiNetArray || type == vpiMemory) {
        for (svpp::ArrayId aid : sc.arrays) {
          if (!ctx->array_in_gen_scope[aid.Index()] && ctx->design.IsArrayVpiAllowed(aid)) {
            items.push_back(ctx->array_handles[static_cast<uint32_t>(aid.Index())]);
          }
        }
      } else if (type == vpiModPath || type == vpiTchk || type == vpiPrimitive) {
        svpp::vpi::CollectDelayIterItems(*ctx, type, sc.id, items);
      } else if (svpp::vpi::IsAssertionIterType(type)) {
        svpp::vpi::CollectAssertionIterItems(*ctx, type, sc.id, items);
      }
    } else if (ref->kind == svpp::vpi::HandleKind::kGenScopeArray &&
               ref->index < ctx->gen_arrays.size()) {
      if (type == vpiGenScope || type == vpiInternalScope || type == vpiInstance) {
        for (uint32_t gid : ctx->gen_arrays[ref->index].scope_ids) {
          items.push_back(ctx->gen_scope_handles[gid]);
        }
      }
    } else if (ref->kind == svpp::vpi::HandleKind::kGenScope &&
               ref->index < ctx->gen_scopes.size()) {
      const auto& gs = ctx->gen_scopes[ref->index];
      if (type == vpiInternalScope || type == vpiInstance || type == vpiGenScopeArray) {
        for (uint32_t aid : gs.child_gen_arrays) {
          items.push_back(ctx->gen_array_handles[aid]);
        }
      } else if (type == vpiReg || type == vpiVariables) {
        for (const auto& entry : gs.signals) {
          const svpp::vpi::HandleObj* so = ctx->ResolveHandle(entry.handle);
          if (so != nullptr && ctx->design.signals[so->index].net_kind == svpp::NetKind::kVar &&
              svpp::vpi::IsHandleVpiAllowed(*ctx, *so)) {
            items.push_back(entry.handle);
          }
        }
      } else if (type == vpiNet) {
        for (const auto& entry : gs.signals) {
          const svpp::vpi::HandleObj* so = ctx->ResolveHandle(entry.handle);
          if (so != nullptr && ctx->design.signals[so->index].net_kind != svpp::NetKind::kVar &&
              svpp::vpi::IsHandleVpiAllowed(*ctx, *so)) {
            items.push_back(entry.handle);
          }
        }
      } else if (type == vpiRegArray || type == vpiNetArray || type == vpiMemory) {
        for (const auto& entry : gs.arrays) {
          const svpp::vpi::HandleObj* ao = ctx->ResolveHandle(entry.handle);
          if (ao != nullptr && svpp::vpi::IsHandleVpiAllowed(*ctx, *ao)) {
            items.push_back(entry.handle);
          }
        }
      }
    } else if ((ref->kind == svpp::vpi::HandleKind::kSignal &&
                ref->index < ctx->design.signals.size()) ||
               (ref->kind == svpp::vpi::HandleKind::kSignalAlias &&
                ref->index < ctx->design.signal_aliases.size())) {
      const uint32_t sig_idx =
          (ref->kind == svpp::vpi::HandleKind::kSignal)
              ? ref->index
              : static_cast<uint32_t>(ctx->design.signal_aliases[ref->index].target.Index());
      if (sig_idx < ctx->design.signals.size()) {
        const bool from_collapsed_in = (ref->kind == svpp::vpi::HandleKind::kSignalAlias) &&
                                       ctx->design.signal_aliases[ref->index].is_input_port;
        const svpp::ir::SimSignal& sig = ctx->design.signals[sig_idx];
        if (type == vpiMember || type == vpiVariables || type == vpiReg || type == vpiNet) {
          const auto fields = sig.StructFields();
          for (uint32_t fi = 0; fi < static_cast<uint32_t>(fields.size()); ++fi) {
            svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kStructMember);
            h->index = sig_idx;
            h->sub_index = fi;
            h->from_collapsed_input_alias = from_collapsed_in;
            items.push_back(h->self_handle);
          }
        }
      }
    }
  }
  if (items.empty()) {
    return nullptr;
  }
  svpp::vpi::HandleObj* iter = ctx->AllocTransient(svpp::vpi::HandleKind::kIterator);
  iter->iter_items = std::move(items);
  iter->iter_pos = 0;
  return iter->self_handle;
}

vpiHandle vpi_scan(vpiHandle iterator) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || iterator == nullptr) {
    return nullptr;
  }
  svpp::vpi::HandleObj* obj = ctx->ResolveHandle(iterator);
  if (obj == nullptr || obj->kind != svpp::vpi::HandleKind::kIterator) {
    return nullptr;
  }
  if (obj->iter_pos >= obj->iter_items.size()) {
    // IEEE 1800 §38.34: when `vpi_scan` reaches the end and returns NULL, the iterator handle
    // is automatically freed by the simulator.
    ctx->FreeTransient(iterator);
    return nullptr;
  }
  return obj->iter_items[obj->iter_pos++];
}

}  // extern "C"
