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
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(refHandle);
  if (!obj->in_use) {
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
      if (obj->sub_index >= sig.struct_fields.size()) {
        return nullptr;
      }
      const svpp::ir::StructFieldInfo& fld = sig.struct_fields[obj->sub_index];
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
          return ctx->scope_handles[static_cast<uint32_t>(sc.parent.Index())];
        }
      }
      break;
    }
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
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(object);
  if (!obj->in_use) {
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

  if (obj->kind == svpp::vpi::HandleKind::kSignal && obj->index < ctx->design.signals.size()) {
    const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
    if (sig.is_real || sig.hvl_kind == svpp::ir::HvlKind::kString) {
      return nullptr;
    }
    const auto bit_off = svpp::vpi::NormalizeSignalBitIndex(sig, indx);
    if (!bit_off.has_value()) {
      return nullptr;
    }
    svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kBitSelect);
    h->index = obj->index;
    h->sub_index = *bit_off;
    h->user_index = indx;
    return h;
  }

  if (obj->kind == svpp::vpi::HandleKind::kStructMember &&
      obj->index < ctx->design.signals.size()) {
    const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
    if (obj->sub_index >= sig.struct_fields.size()) {
      return nullptr;
    }
    const svpp::ir::StructFieldInfo& fld = sig.struct_fields[obj->sub_index];
    if (indx < 0 || std::cmp_greater_equal(indx, fld.width)) {
      return nullptr;
    }
    svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kBitSelect);
    h->index = obj->index;
    h->sub_index = fld.lsb_offset + static_cast<uint32_t>(indx);
    h->user_index = indx;
    return h;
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
      return h;
    }
    svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kArrayWord);
    h->index = obj->index;
    h->sub_index = next_off;
    h->dim_depth = static_cast<uint32_t>(arr.dims.size());
    h->user_index = indx;
    return h;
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
    const auto* sc_obj = static_cast<const svpp::vpi::HandleObj*>(scope);
    if (!sc_obj->in_use) {
      return nullptr;
    }
    if (sc_obj->kind == svpp::vpi::HandleKind::kSignal &&
        sc_obj->index < ctx->design.signals.size()) {
      if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *sc_obj)) {
        ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                         "VPI struct field access denied by IEEE 1735 IP protection rights");
        return nullptr;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[sc_obj->index];
      for (uint32_t fi = 0; fi < static_cast<uint32_t>(sig.struct_fields.size()); ++fi) {
        if (sig.struct_fields[fi].name == name_sv) {
          svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kStructMember);
          h->index = sc_obj->index;
          h->sub_index = fi;
          return h;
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
          const auto* eo = static_cast<const svpp::vpi::HandleObj*>(entry.handle);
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
          const auto* eo = static_cast<const svpp::vpi::HandleObj*>(entry.handle);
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
          const auto* co = static_cast<const svpp::vpi::HandleObj*>(ch);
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
    const auto* sc_obj = static_cast<const svpp::vpi::HandleObj*>(scope);
    if (sc_obj->kind == svpp::vpi::HandleKind::kScope &&
        sc_obj->index < ctx->design.scopes.size()) {
      full_name = ctx->design.scopes[sc_obj->index].full_path + "." + full_name;
    } else if (sc_obj->kind == svpp::vpi::HandleKind::kGenScope &&
               sc_obj->index < ctx->gen_scopes.size()) {
      full_name = ctx->gen_scopes[sc_obj->index].full_path + "." + full_name;
    }
  }

  if (const auto git = ctx->gen_by_path.find(full_name); git != ctx->gen_by_path.end()) {
    const auto* gobj = static_cast<const svpp::vpi::HandleObj*>(git->second);
    if (gobj != nullptr && !svpp::vpi::IsHandleVpiAllowed(*ctx, *gobj)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI generate-scope access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return git->second;
  }
  if (const auto sid = ctx->design.FindSignal(full_name); sid.has_value()) {
    if (!ctx->design.IsSignalVpiAllowed(*sid)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return ctx->signal_handles[static_cast<uint32_t>(sid->Index())];
  }
  if (const auto ait = ctx->design.array_by_path.find(full_name);
      ait != ctx->design.array_by_path.end()) {
    if (!ctx->design.IsArrayVpiAllowed(ait->second)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return ctx->array_handles[static_cast<uint32_t>(ait->second.Index())];
  }
  if (const auto scit = ctx->design.scope_by_path.find(full_name);
      scit != ctx->design.scope_by_path.end()) {
    const svpp::ir::SimScope& target_sc = ctx->design.scopes[scit->second.Index()];
    if (target_sc.parent.IsValid() && !ctx->design.IsScopeVpiAllowed(target_sc.parent)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI internal sub-scope access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return ctx->scope_handles[static_cast<uint32_t>(scit->second.Index())];
  }
  if (const auto pit = ctx->param_by_path.find(full_name); pit != ctx->param_by_path.end()) {
    const auto* pobj = static_cast<const svpp::vpi::HandleObj*>(pit->second);
    if (pobj != nullptr && !svpp::vpi::IsHandleVpiAllowed(*ctx, *pobj)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "VPI parameter access denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    return pit->second;
  }
  // Support direct `path.struct_sig.field` lookup when queried from root/module scope.
  const size_t dot = full_name.rfind('.');
  if (dot != std::string::npos && dot + 1u < full_name.size()) {
    const std::string parent_path = full_name.substr(0u, dot);
    const std::string_view fld_name(full_name.data() + dot + 1u, full_name.size() - dot - 1u);
    if (const auto sid = ctx->design.FindSignal(parent_path); sid.has_value()) {
      if (!ctx->design.IsSignalVpiAllowed(*sid)) {
        ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                         "VPI struct field access denied by IEEE 1735 IP protection rights");
        return nullptr;
      }
      const auto sidx = static_cast<uint32_t>(sid->Index());
      const auto& fields = ctx->design.signals[sidx].struct_fields;
      for (uint32_t fi = 0; fi < static_cast<uint32_t>(fields.size()); ++fi) {
        if (fields[fi].name == fld_name) {
          svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kStructMember);
          h->index = sidx;
          h->sub_index = fi;
          return h;
        }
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
  } else if (refHandle != nullptr) {
    const auto* ref = static_cast<const svpp::vpi::HandleObj*>(refHandle);
    if (!ref->in_use) {
      return nullptr;
    }
    if (ref->kind != svpp::vpi::HandleKind::kScope && !svpp::vpi::IsHandleVpiAllowed(*ctx, *ref)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "vpi_iterate denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
    if (ref->kind == svpp::vpi::HandleKind::kScope && ref->index < ctx->design.scopes.size()) {
      const svpp::ir::SimScope& sc = ctx->design.scopes[ref->index];
      if (type == vpiModule || type == vpiInternalScope || type == vpiInstance) {
        if (ctx->design.IsScopeVpiAllowed(sc.id)) {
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
        if (ctx->design.IsScopeVpiAllowed(sc.id)) {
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
      } else if (type == vpiReg || type == vpiVariables) {
        for (svpp::SignalId sid : sc.signals) {
          if (!ctx->signal_in_gen_scope[sid.Index()] &&
              ctx->design.signals[sid.Index()].net_kind == svpp::NetKind::kVar &&
              ctx->design.IsSignalVpiAllowed(sid)) {
            items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
      } else if (type == vpiPort) {
        for (svpp::SignalId sid : sc.signals) {
          if (!ctx->signal_in_gen_scope[sid.Index()] && ctx->design.signals[sid.Index()].is_port &&
              ctx->design.IsSignalVpiAllowed(sid)) {
            items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
      } else if (type == vpiParameter) {
        if (ctx->design.IsScopeVpiAllowed(sc.id) && ref->index < ctx->scope_param_handles.size()) {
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
          const auto* so = static_cast<const svpp::vpi::HandleObj*>(entry.handle);
          if (so != nullptr && ctx->design.signals[so->index].net_kind == svpp::NetKind::kVar &&
              ctx->design.IsSignalVpiAllowed(svpp::SignalId(so->index))) {
            items.push_back(entry.handle);
          }
        }
      } else if (type == vpiNet) {
        for (const auto& entry : gs.signals) {
          const auto* so = static_cast<const svpp::vpi::HandleObj*>(entry.handle);
          if (so != nullptr && ctx->design.signals[so->index].net_kind != svpp::NetKind::kVar &&
              ctx->design.IsSignalVpiAllowed(svpp::SignalId(so->index))) {
            items.push_back(entry.handle);
          }
        }
      } else if (type == vpiRegArray || type == vpiNetArray || type == vpiMemory) {
        for (const auto& entry : gs.arrays) {
          const auto* ao = static_cast<const svpp::vpi::HandleObj*>(entry.handle);
          if (ao != nullptr && ctx->design.IsArrayVpiAllowed(svpp::ArrayId(ao->index))) {
            items.push_back(entry.handle);
          }
        }
      }
    } else if (ref->kind == svpp::vpi::HandleKind::kSignal &&
               ref->index < ctx->design.signals.size()) {
      const svpp::ir::SimSignal& sig = ctx->design.signals[ref->index];
      if (type == vpiMember || type == vpiVariables || type == vpiReg || type == vpiNet) {
        for (uint32_t fi = 0; fi < static_cast<uint32_t>(sig.struct_fields.size()); ++fi) {
          svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kStructMember);
          h->index = ref->index;
          h->sub_index = fi;
          items.push_back(h);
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
  return iter;
}

vpiHandle vpi_scan(vpiHandle iterator) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || iterator == nullptr) {
    return nullptr;
  }
  auto* obj = static_cast<svpp::vpi::HandleObj*>(iterator);
  if (!obj->in_use || obj->kind != svpp::vpi::HandleKind::kIterator) {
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
