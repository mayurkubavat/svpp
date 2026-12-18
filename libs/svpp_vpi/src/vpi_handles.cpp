// =============================================================================
// IEEE 1800-2023 §37 VPI Object Model, Hierarchy & Property Access
// =============================================================================

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

struct ParsedGenPrefix {
  std::string_view array_name;
  int32_t gen_index = 0;
  std::string_view rest;
};

std::optional<ParsedGenPrefix> SplitGenPrefix(std::string_view name) {
  const size_t lb = name.find('[');
  if (lb == std::string_view::npos || lb == 0u) {
    return std::nullopt;
  }
  const size_t rb = name.find(']', lb + 1u);
  if (rb == std::string_view::npos || rb + 1u >= name.size() || name[rb + 1u] != '.') {
    return std::nullopt;
  }
  const std::string_view idx_sv = name.substr(lb + 1u, rb - lb - 1u);
  int32_t idx = 0;
  const auto [ptr, ec] = std::from_chars(idx_sv.data(), idx_sv.data() + idx_sv.size(), idx);
  if (ec != std::errc{} || ptr != idx_sv.data() + idx_sv.size()) {
    return std::nullopt;
  }
  return ParsedGenPrefix{
      .array_name = name.substr(0u, lb),
      .gen_index = idx,
      .rest = name.substr(rb + 2u),
  };
}

/// Computes the 0-based bit offset inside a packed signal `[msb:lsb]` for user index `indx`.
std::optional<uint32_t> NormalizeBitIndex(const ir::SimSignal& sig, int32_t indx) noexcept {
  if (sig.width == 0u) {
    return std::nullopt;
  }
  if (sig.msb >= sig.lsb) {
    if (indx < sig.lsb || indx > sig.msb) {
      return std::nullopt;
    }
    const auto off = static_cast<uint32_t>(indx - sig.lsb);
    return (off < sig.width) ? std::optional<uint32_t>(off) : std::nullopt;
  }
  if (indx > sig.lsb || indx < sig.msb) {
    return std::nullopt;
  }
  const auto off = static_cast<uint32_t>(sig.lsb - indx);
  return (off < sig.width) ? std::optional<uint32_t>(off) : std::nullopt;
}

/// Computes the stride (number of leaf elements) per step along dimension `dim_idx`.
uint32_t ArrayDimStride(const ir::SimArray& arr, size_t dim_idx) noexcept {
  uint32_t stride = 1u;
  for (size_t d = dim_idx + 1u; d < arr.dims.size(); ++d) {
    stride *= std::max<uint32_t>(1u, arr.dims[d].count);
  }
  return stride;
}

PLI_INT32 SignalVpiType(const ir::SimSignal& sig) noexcept {
  if (sig.is_real) {
    return vpiRealVar;
  }
  if (sig.hvl_kind == ir::HvlKind::kString) {
    return vpiStringVar;
  }
  if (!sig.struct_fields.empty()) {
    return (sig.net_kind == NetKind::kVar) ? vpiStructVar : vpiStructNet;
  }
  return (sig.net_kind == NetKind::kVar) ? vpiReg : vpiNet;
}

const char* SignalVpiTypeStr(const ir::SimSignal& sig) noexcept {
  if (sig.is_real) {
    return "vpiRealVar";
  }
  if (sig.hvl_kind == ir::HvlKind::kString) {
    return "vpiStringVar";
  }
  if (!sig.struct_fields.empty()) {
    return (sig.net_kind == NetKind::kVar) ? "vpiStructVar" : "vpiStructNet";
  }
  return (sig.net_kind == NetKind::kVar) ? "vpiReg" : "vpiNet";
}

}  // namespace

void VpiSession::Impl::BuildGenScopeHierarchy() {
  auto get_or_create_array = [&](std::vector<uint32_t>& parent_list, vpiHandle parent_hdl,
                                 const std::string& parent_path,
                                 std::string_view arr_name) -> uint32_t {
    for (uint32_t aid : parent_list) {
      if (gen_arrays[aid].name == arr_name) {
        return aid;
      }
    }
    const auto aid = static_cast<uint32_t>(gen_arrays.size());
    GenScopeArrayNode node;
    node.id = aid;
    node.parent_scope = parent_hdl;
    node.name = std::string(arr_name);
    node.full_path = parent_path + "." + node.name;
    node.left_idx = std::numeric_limits<int32_t>::max();
    node.right_idx = std::numeric_limits<int32_t>::min();
    gen_arrays.push_back(std::move(node));
    vpiHandle h = AllocStatic(HandleKind::kGenScopeArray, aid);
    gen_array_handles.push_back(h);
    gen_by_path.emplace(gen_arrays[aid].full_path, h);
    parent_list.push_back(aid);
    return aid;
  };

  auto get_or_create_gen_scope = [&](uint32_t aid, int32_t gen_idx) -> uint32_t {
    for (uint32_t gid : gen_arrays[aid].scope_ids) {
      if (gen_scopes[gid].gen_index == gen_idx) {
        return gid;
      }
    }
    const auto gid = static_cast<uint32_t>(gen_scopes.size());
    GenScopeNode gs;
    gs.id = gid;
    gs.array_id = aid;
    gs.gen_index = gen_idx;
    gs.parent_scope = gen_array_handles[aid];
    gs.name = gen_arrays[aid].name + "[" + std::to_string(gen_idx) + "]";
    gs.full_path = gen_arrays[aid].full_path + "[" + std::to_string(gen_idx) + "]";
    gen_scopes.push_back(std::move(gs));
    vpiHandle h = AllocStatic(HandleKind::kGenScope, gid);
    gen_scope_handles.push_back(h);
    gen_by_path.emplace(gen_scopes[gid].full_path, h);
    gen_arrays[aid].scope_ids.push_back(gid);
    gen_arrays[aid].left_idx = std::min(gen_arrays[aid].left_idx, gen_idx);
    gen_arrays[aid].right_idx = std::max(gen_arrays[aid].right_idx, gen_idx);
    return gid;
  };

  auto insert_entry = [&](uint32_t sc_idx, std::string_view raw_name, vpiHandle leaf_hdl,
                          bool is_array) -> bool {
    auto split = SplitGenPrefix(raw_name);
    if (!split.has_value()) {
      return false;
    }
    std::vector<uint32_t>* cur_list = &scope_gen_arrays[sc_idx];
    vpiHandle cur_parent = scope_handles[sc_idx];
    std::string cur_path = design.scopes[sc_idx].full_path;
    uint32_t cur_gid = 0;

    while (split.has_value()) {
      const uint32_t aid = get_or_create_array(*cur_list, cur_parent, cur_path, split->array_name);
      cur_gid = get_or_create_gen_scope(aid, split->gen_index);
      cur_path = gen_scopes[cur_gid].full_path;
      cur_parent = gen_scope_handles[cur_gid];
      cur_list = &gen_scopes[cur_gid].child_gen_arrays;
      const std::string_view next_rest = split->rest;
      auto next_split = SplitGenPrefix(next_rest);
      if (!next_split.has_value()) {
        if (is_array) {
          gen_scopes[cur_gid].arrays.push_back(
              GenScopeEntry{.local_name = std::string(next_rest), .handle = leaf_hdl});
        } else {
          gen_scopes[cur_gid].signals.push_back(
              GenScopeEntry{.local_name = std::string(next_rest), .handle = leaf_hdl});
        }
        break;
      }
      split = next_split;
    }
    return true;
  };

  for (const ir::SimScope& sc : design.scopes) {
    const auto sc_idx = static_cast<uint32_t>(sc.id.Index());
    for (SignalId sid : sc.signals) {
      const auto sidx = static_cast<uint32_t>(sid.Index());
      if (insert_entry(sc_idx, design.signals[sidx].name, signal_handles[sidx], false)) {
        signal_in_gen_scope[sidx] = true;
      }
    }
    for (ArrayId aid : sc.arrays) {
      const auto aidx = static_cast<uint32_t>(aid.Index());
      if (insert_entry(sc_idx, design.arrays[aidx].name, array_handles[aidx], true)) {
        array_in_gen_scope[aidx] = true;
      }
    }
  }

  for (GenScopeArrayNode& arr : gen_arrays) {
    std::ranges::sort(arr.scope_ids, [&](uint32_t a, uint32_t b) {
      return gen_scopes[a].gen_index < gen_scopes[b].gen_index;
    });
  }
}

}  // namespace svpp::vpi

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
    const auto bit_off = svpp::vpi::NormalizeBitIndex(sig, indx);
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
      const auto& gs = ctx->gen_scopes[sc_obj->index];
      for (const auto& entry : gs.signals) {
        if (entry.local_name == name_sv) {
          return entry.handle;
        }
      }
      for (const auto& entry : gs.arrays) {
        if (entry.local_name == name_sv) {
          return entry.handle;
        }
      }
      for (uint32_t aid : gs.child_gen_arrays) {
        if (ctx->gen_arrays[aid].name == name_sv) {
          return ctx->gen_array_handles[aid];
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
    if (pobj != nullptr && !svpp::vpi::IsHandleVpiAllowed(ctx->design, *pobj)) {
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
          if (ctx->design.signals[so->index].net_kind == svpp::NetKind::kVar) {
            items.push_back(entry.handle);
          }
        }
      } else if (type == vpiNet) {
        for (const auto& entry : gs.signals) {
          const auto* so = static_cast<const svpp::vpi::HandleObj*>(entry.handle);
          if (ctx->design.signals[so->index].net_kind != svpp::NetKind::kVar) {
            items.push_back(entry.handle);
          }
        }
      } else if (type == vpiRegArray || type == vpiNetArray || type == vpiMemory) {
        for (const auto& entry : gs.arrays) {
          items.push_back(entry.handle);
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

PLI_INT32 vpi_get(PLI_INT32 property, vpiHandle object) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr) {
    return 0;
  }
  if (property == vpiTimePrecision) {
    return ctx->design.timescale.precision_exp;
  }
  if (property == vpiTimeUnit) {
    return ctx->design.timescale.unit_exp;
  }
  if (object == nullptr) {
    return 0;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(object);
  if (!obj->in_use) {
    return 0;
  }

  switch (obj->kind) {
    case svpp::vpi::HandleKind::kConstInt:
      if (property == vpiType)
        return vpiConstant;
      if (property == vpiConstType)
        return vpiDecConst;
      if (property == vpiSize)
        return 32;
      return 0;

    case svpp::vpi::HandleKind::kScope:
      if (obj->index < ctx->design.scopes.size()) {
        if (property == vpiType)
          return vpiModule;
        if (property == vpiTopModule) {
          return ctx->design.scopes[obj->index].parent.IsValid() ? 0 : 1;
        }
      }
      return 0;

    case svpp::vpi::HandleKind::kGenScopeArray:
      if (obj->index < ctx->gen_arrays.size()) {
        if (property == vpiType)
          return vpiGenScopeArray;
        if (property == vpiSize) {
          return static_cast<PLI_INT32>(ctx->gen_arrays[obj->index].scope_ids.size());
        }
        if (property == vpiArray)
          return 1;
      }
      return 0;

    case svpp::vpi::HandleKind::kGenScope:
      if (property == vpiType)
        return vpiGenScope;
      return 0;

    case svpp::vpi::HandleKind::kSignal: {
      if (obj->index >= ctx->design.signals.size()) {
        return 0;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      switch (property) {
        case vpiType:
          return svpp::vpi::SignalVpiType(sig);
        case vpiSize:
          return static_cast<PLI_INT32>(sig.width);
        case vpiSigned:
          return sig.is_signed ? 1 : 0;
        case vpiScalar:
          return (!sig.is_real && sig.hvl_kind != svpp::ir::HvlKind::kString && sig.width == 1u)
                     ? 1
                     : 0;
        case vpiVector:
          return (!sig.is_real && sig.hvl_kind != svpp::ir::HvlKind::kString && sig.width > 1u) ? 1
                                                                                                : 0;
        case vpiPacked:
          return (!sig.struct_fields.empty() || sig.width > 1u) ? 1 : 0;
        case vpiDirection:
          if (!sig.is_port)
            return vpiNoDirection;
          if (sig.is_inout)
            return vpiInout;
          return sig.is_input_port ? vpiInput : vpiOutput;
        case vpiLineNo:
          return static_cast<PLI_INT32>(sig.loc.line);
        case vpiArray:
          return 0;
        default:
          return 0;
      }
    }

    case svpp::vpi::HandleKind::kBitSelect: {
      if (obj->index >= ctx->design.signals.size()) {
        return 0;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      switch (property) {
        case vpiType:
          return (sig.net_kind == svpp::NetKind::kVar) ? vpiRegBit : vpiNetBit;
        case vpiSize:
          return 1;
        case vpiScalar:
          return 1;
        case vpiVector:
        case vpiSigned:
        case vpiArray:
          return 0;
        default:
          return 0;
      }
    }

    case svpp::vpi::HandleKind::kStructMember: {
      if (obj->index >= ctx->design.signals.size()) {
        return 0;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      if (obj->sub_index >= sig.struct_fields.size()) {
        return 0;
      }
      const svpp::ir::StructFieldInfo& fld = sig.struct_fields[obj->sub_index];
      switch (property) {
        case vpiType:
          return (sig.net_kind == svpp::NetKind::kVar) ? vpiReg : vpiNet;
        case vpiSize:
          return static_cast<PLI_INT32>(fld.width);
        case vpiSigned:
          return fld.is_signed ? 1 : 0;
        case vpiScalar:
          return fld.width == 1u ? 1 : 0;
        case vpiVector:
          return fld.width > 1u ? 1 : 0;
        case vpiArray:
          return 0;
        default:
          return 0;
      }
    }

    case svpp::vpi::HandleKind::kParameter: {
      if (obj->index >= ctx->design.scopes.size()) {
        return 0;
      }
      const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
      if (obj->sub_index >= sc.localparams.size()) {
        return 0;
      }
      const svpp::Logic4& pv = sc.localparams[obj->sub_index].second;
      switch (property) {
        case vpiType:
          return vpiParameter;
        case vpiSize:
          return static_cast<PLI_INT32>(pv.Width());
        case vpiSigned:
          return pv.IsSigned() ? 1 : 0;
        case vpiScalar:
          return pv.Width() == 1u ? 1 : 0;
        case vpiVector:
          return pv.Width() > 1u ? 1 : 0;
        case vpiLocalParam:
          return 1;
        case vpiConstType:
          return vpiDecConst;
        default:
          return 0;
      }
    }

    case svpp::vpi::HandleKind::kArray: {
      if (obj->index >= ctx->design.arrays.size()) {
        return 0;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (property == vpiType)
        return vpiRegArray;
      if (property == vpiSize) {
        return static_cast<PLI_INT32>(!arr.dims.empty() ? arr.dims[0].count : arr.total_elems);
      }
      if (property == vpiArray)
        return 1;
      return 0;
    }

    case svpp::vpi::HandleKind::kArraySlice: {
      if (obj->index >= ctx->design.arrays.size()) {
        return 0;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (property == vpiType)
        return vpiRegArray;
      if (property == vpiSize && obj->dim_depth < arr.dims.size()) {
        return static_cast<PLI_INT32>(arr.dims[obj->dim_depth].count);
      }
      if (property == vpiArray)
        return 1;
      return 0;
    }

    case svpp::vpi::HandleKind::kArrayWord: {
      if (obj->index >= ctx->design.arrays.size()) {
        return 0;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (property == vpiType)
        return vpiMemoryWord;
      if (property == vpiSize)
        return static_cast<PLI_INT32>(arr.elem_width);
      if (property == vpiSigned)
        return arr.elem_signed ? 1 : 0;
      if (property == vpiScalar)
        return arr.elem_width == 1u ? 1 : 0;
      if (property == vpiVector)
        return arr.elem_width > 1u ? 1 : 0;
      return 0;
    }

    case svpp::vpi::HandleKind::kModPath:
    case svpp::vpi::HandleKind::kTchk:
    case svpp::vpi::HandleKind::kPrimitive:
      return svpp::vpi::GetDelayObjIntProp(*ctx, *obj, property).value_or(0);

    default:
      return 0;
  }
}

PLI_BYTE8* vpi_get_str(PLI_INT32 property, vpiHandle object) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(object);
  if (!obj->in_use) {
    return ctx->InternStr("");
  }
  if (!svpp::vpi::IsHandleVpiAllowed(ctx->design, *obj)) {
    return ctx->InternStr("<protected>");
  }

  switch (obj->kind) {
    case svpp::vpi::HandleKind::kScope: {
      if (obj->index >= ctx->design.scopes.size()) {
        break;
      }
      const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
      if (property == vpiName)
        return ctx->InternStr(sc.name);
      if (property == vpiFullName)
        return ctx->InternStr(sc.full_path);
      if (property == vpiDefName)
        return ctx->InternStr(sc.module_name);
      if (property == vpiType)
        return ctx->InternStr("vpiModule");
      break;
    }
    case svpp::vpi::HandleKind::kGenScopeArray: {
      if (obj->index >= ctx->gen_arrays.size()) {
        break;
      }
      const auto& ga = ctx->gen_arrays[obj->index];
      if (property == vpiName)
        return ctx->InternStr(ga.name);
      if (property == vpiFullName)
        return ctx->InternStr(ga.full_path);
      if (property == vpiType)
        return ctx->InternStr("vpiGenScopeArray");
      break;
    }
    case svpp::vpi::HandleKind::kGenScope: {
      if (obj->index >= ctx->gen_scopes.size()) {
        break;
      }
      const auto& gs = ctx->gen_scopes[obj->index];
      if (property == vpiName)
        return ctx->InternStr(gs.name);
      if (property == vpiFullName)
        return ctx->InternStr(gs.full_path);
      if (property == vpiType)
        return ctx->InternStr("vpiGenScope");
      break;
    }
    case svpp::vpi::HandleKind::kSignal: {
      if (obj->index >= ctx->design.signals.size()) {
        break;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      if (property == vpiName) {
        if (ctx->signal_in_gen_scope[obj->index]) {
          const size_t dot = sig.name.rfind('.');
          if (dot != std::string::npos && dot + 1u < sig.name.size()) {
            return ctx->InternStr(sig.name.substr(dot + 1u));
          }
        }
        return ctx->InternStr(sig.name);
      }
      if (property == vpiFullName)
        return ctx->InternStr(sig.full_path);
      if (property == vpiType)
        return ctx->InternStr(svpp::vpi::SignalVpiTypeStr(sig));
      if (property == vpiFile) {
        for (const auto& f : ctx->design.files) {
          if (f.id == sig.loc.file) {
            return ctx->InternStr(f.path);
          }
        }
        return ctx->InternStr("");
      }
      break;
    }
    case svpp::vpi::HandleKind::kBitSelect: {
      if (obj->index >= ctx->design.signals.size()) {
        break;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      const std::string suffix = "[" + std::to_string(obj->user_index) + "]";
      if (property == vpiName)
        return ctx->InternStr(sig.name + suffix);
      if (property == vpiFullName)
        return ctx->InternStr(sig.full_path + suffix);
      if (property == vpiType) {
        return ctx->InternStr((sig.net_kind == svpp::NetKind::kVar) ? "vpiRegBit" : "vpiNetBit");
      }
      break;
    }
    case svpp::vpi::HandleKind::kStructMember: {
      if (obj->index >= ctx->design.signals.size()) {
        break;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      if (obj->sub_index >= sig.struct_fields.size()) {
        break;
      }
      const auto& fld = sig.struct_fields[obj->sub_index];
      if (property == vpiName)
        return ctx->InternStr(fld.name);
      if (property == vpiFullName)
        return ctx->InternStr(sig.full_path + "." + fld.name);
      if (property == vpiType) {
        return ctx->InternStr((sig.net_kind == svpp::NetKind::kVar) ? "vpiReg" : "vpiNet");
      }
      break;
    }
    case svpp::vpi::HandleKind::kParameter: {
      if (obj->index < ctx->design.scopes.size()) {
        const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
        if (obj->sub_index < sc.localparams.size()) {
          const std::string& pname = sc.localparams[obj->sub_index].first;
          if (property == vpiName)
            return ctx->InternStr(pname);
          if (property == vpiFullName)
            return ctx->InternStr(sc.full_path + "." + pname);
          if (property == vpiType)
            return ctx->InternStr("vpiParameter");
        }
      }
      break;
    }
    case svpp::vpi::HandleKind::kArray: {
      if (obj->index >= ctx->design.arrays.size()) {
        break;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (property == vpiName) {
        if (ctx->array_in_gen_scope[obj->index]) {
          const size_t dot = arr.name.rfind('.');
          if (dot != std::string::npos && dot + 1u < arr.name.size()) {
            return ctx->InternStr(arr.name.substr(dot + 1u));
          }
        }
        return ctx->InternStr(arr.name);
      }
      if (property == vpiFullName)
        return ctx->InternStr(arr.full_path);
      if (property == vpiType)
        return ctx->InternStr("vpiRegArray");
      break;
    }
    case svpp::vpi::HandleKind::kArraySlice: {
      if (obj->index >= ctx->design.arrays.size()) {
        break;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      const std::string suffix = "[" + std::to_string(obj->user_index) + "]";
      if (property == vpiName)
        return ctx->InternStr(arr.name + suffix);
      if (property == vpiFullName)
        return ctx->InternStr(arr.full_path + suffix);
      if (property == vpiType)
        return ctx->InternStr("vpiRegArray");
      break;
    }
    case svpp::vpi::HandleKind::kArrayWord: {
      if (obj->index >= ctx->design.arrays.size()) {
        break;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      const std::string suffix = "[" + std::to_string(obj->user_index) + "]";
      if (property == vpiName)
        return ctx->InternStr(arr.name + suffix);
      if (property == vpiFullName)
        return ctx->InternStr(arr.full_path + suffix);
      if (property == vpiType)
        return ctx->InternStr("vpiMemoryWord");
      break;
    }
    case svpp::vpi::HandleKind::kModPath:
    case svpp::vpi::HandleKind::kTchk:
    case svpp::vpi::HandleKind::kPrimitive:
      return svpp::vpi::GetDelayObjStrProp(*ctx, *obj, property).value_or(ctx->InternStr(""));

    default:
      break;
  }
  return ctx->InternStr("");
}

}  // extern "C"
