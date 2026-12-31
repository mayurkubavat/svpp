// =============================================================================
// libs/svpp_vpi/src/vpi_props.cpp — IEEE 1800-2023 §37 VPI Property Queries
// =============================================================================
//
// @file vpi_props.cpp
// @brief Implements `vpi_get` and `vpi_get_str` across all VPI handle kinds,
//        including multi-dimensional unpacked array path formatting and
//        IEEE 1735 IP-protection filtering.
//
// Invariants:
//   - `vpi_get()` and `vpi_get_str()` enforce `IsHandleVpiAllowed(*ctx, *obj)`
//     across signals, bit-selects, struct members, arrays, parameters, generate
//     scopes, modpaths, timing checks, and primitives, plus `vpiFile` masking.
//   - Multi-dimensional `kArraySlice` / `kArrayWord` handles reconstruct all
//     dimension indices `[i0][i1]...` from `(sub_index, dim_depth)` instead of
//     printing only the innermost `user_index`.
// =============================================================================

#include <algorithm>
#include <cstdint>
#include <string>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

PLI_INT32 SignalVpiType(const ir::SimSignal& sig, NetKind net_kind) noexcept {
  if (sig.is_real) {
    return vpiRealVar;
  }
  if (sig.hvl_kind == ir::HvlKind::kString) {
    return vpiStringVar;
  }
  if (!sig.StructFields().empty()) {
    return (net_kind == NetKind::kVar) ? vpiStructVar : vpiStructNet;
  }
  return (net_kind == NetKind::kVar) ? vpiReg : vpiNet;
}

const char* SignalVpiTypeStr(const ir::SimSignal& sig, NetKind net_kind) noexcept {
  if (sig.is_real) {
    return "vpiRealVar";
  }
  if (sig.hvl_kind == ir::HvlKind::kString) {
    return "vpiStringVar";
  }
  if (!sig.StructFields().empty()) {
    return (net_kind == NetKind::kVar) ? "vpiStructVar" : "vpiStructNet";
  }
  return (net_kind == NetKind::kVar) ? "vpiReg" : "vpiNet";
}

/// Reconstructs `[idx0][idx1]...` for the first `depth` dimensions of `arr` from `linear_off`.
std::string FormatArrayIndices(const ir::SimArray& arr, uint32_t linear_off, uint32_t depth,
                               int32_t fallback_user_idx) {
  const size_t n = std::min<size_t>(depth, arr.dims.size());
  if (n == 0u) {
    return "[" + std::to_string(fallback_user_idx) + "]";
  }
  std::string suffix;
  uint32_t rem = linear_off;
  for (size_t d = 0u; d < n; ++d) {
    const uint32_t stride = ArrayDimStride(arr, d);
    const uint32_t norm = (stride > 0u) ? (rem / stride) : 0u;
    rem = (stride > 0u) ? (rem % stride) : 0u;
    const ir::ArrayDimInfo& dim = arr.dims[d];
    const int64_t user_idx = (dim.left <= dim.right)
                                 ? (static_cast<int64_t>(dim.left) + static_cast<int64_t>(norm))
                                 : (static_cast<int64_t>(dim.left) - static_cast<int64_t>(norm));
    suffix += "[" + std::to_string(user_idx) + "]";
  }
  return suffix;
}

}  // namespace

}  // namespace svpp::vpi

extern "C" {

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
  const svpp::vpi::HandleObj* obj = ctx->ResolveHandle(object);
  if (obj == nullptr) {
    return 0;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_get denied by IEEE 1735 IP protection rights");
    return vpiUndefined;
  }

  switch (obj->kind) {
    case svpp::vpi::HandleKind::kConstInt:
      if (property == vpiType) {
        return vpiConstant;
      }
      if (property == vpiConstType) {
        return vpiDecConst;
      }
      if (property == vpiSize) {
        return 32;
      }
      return 0;

    case svpp::vpi::HandleKind::kScope:
      if (obj->index < ctx->design.scopes.size()) {
        if (property == vpiType) {
          return vpiModule;
        }
        if (property == vpiTopModule) {
          return ctx->design.scopes[obj->index].parent.IsValid() ? 0 : 1;
        }
      }
      return 0;

    case svpp::vpi::HandleKind::kGenScopeArray:
      if (obj->index < ctx->gen_arrays.size()) {
        if (property == vpiType) {
          return vpiGenScopeArray;
        }
        if (property == vpiSize) {
          return static_cast<PLI_INT32>(ctx->gen_arrays[obj->index].scope_ids.size());
        }
        if (property == vpiArray) {
          return 1;
        }
      }
      return 0;

    case svpp::vpi::HandleKind::kGenScope:
      if (property == vpiType) {
        return vpiGenScope;
      }
      return 0;

    case svpp::vpi::HandleKind::kSignal: {
      if (obj->index >= ctx->design.signals.size()) {
        return 0;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
      switch (property) {
        case vpiType:
          return svpp::vpi::SignalVpiType(sig, sig.net_kind);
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
          return (!sig.StructFields().empty() || sig.width > 1u) ? 1 : 0;
        case vpiDirection:
          if (!sig.is_port) {
            return vpiNoDirection;
          }
          if (sig.is_inout) {
            return vpiInout;
          }
          return sig.is_input_port ? vpiInput : vpiOutput;
        case vpiLineNo:
          if (sig.scope.IsValid() && !ctx->design.IsScopeVpiAllowed(sig.scope)) {
            return 0;
          }
          return static_cast<PLI_INT32>(sig.loc.line);
        case vpiArray:
          return 0;
        default:
          return 0;
      }
    }

    case svpp::vpi::HandleKind::kSignalAlias: {
      if (obj->index >= ctx->design.signal_aliases.size()) {
        return 0;
      }
      const svpp::ir::SimSignalAlias& alias = ctx->design.signal_aliases[obj->index];
      if (!alias.target.IsValid() || alias.target.Index() >= ctx->design.signals.size()) {
        return 0;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[alias.target.Index()];
      switch (property) {
        case vpiType:
          return svpp::vpi::SignalVpiType(sig, alias.net_kind);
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
          return (!sig.StructFields().empty() || sig.width > 1u) ? 1 : 0;
        case vpiDirection:
          if (!alias.is_port) {
            return vpiNoDirection;
          }
          if (alias.is_inout) {
            return vpiInout;
          }
          return alias.is_input_port ? vpiInput : vpiOutput;
        case vpiLineNo:
          if (alias.scope.IsValid() && !ctx->design.IsScopeVpiAllowed(alias.scope)) {
            return 0;
          }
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
      const auto fields = sig.StructFields();
      if (obj->sub_index >= fields.size()) {
        return 0;
      }
      const svpp::ir::StructFieldInfo& fld = fields[obj->sub_index];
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
      if (property == vpiType) {
        return vpiRegArray;
      }
      if (property == vpiSize) {
        return static_cast<PLI_INT32>(!arr.dims.empty() ? arr.dims[0].count : arr.total_elems);
      }
      if (property == vpiArray) {
        return 1;
      }
      return 0;
    }

    case svpp::vpi::HandleKind::kArraySlice: {
      if (obj->index >= ctx->design.arrays.size()) {
        return 0;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (property == vpiType) {
        return vpiRegArray;
      }
      if (property == vpiSize && obj->dim_depth < arr.dims.size()) {
        return static_cast<PLI_INT32>(arr.dims[obj->dim_depth].count);
      }
      if (property == vpiArray) {
        return 1;
      }
      return 0;
    }

    case svpp::vpi::HandleKind::kArrayWord: {
      if (obj->index >= ctx->design.arrays.size()) {
        return 0;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      if (property == vpiType) {
        return vpiMemoryWord;
      }
      if (property == vpiSize) {
        return static_cast<PLI_INT32>(arr.elem_width);
      }
      if (property == vpiSigned) {
        return arr.elem_signed ? 1 : 0;
      }
      if (property == vpiScalar) {
        return arr.elem_width == 1u ? 1 : 0;
      }
      if (property == vpiVector) {
        return arr.elem_width > 1u ? 1 : 0;
      }
      return 0;
    }

    case svpp::vpi::HandleKind::kModPath:
    case svpp::vpi::HandleKind::kTchk:
    case svpp::vpi::HandleKind::kPrimitive:
      return svpp::vpi::GetDelayObjIntProp(*ctx, *obj, property).value_or(0);

    case svpp::vpi::HandleKind::kAssertion:
      return svpp::vpi::GetAssertionIntProp(*ctx, *obj, property);

    default:
      return 0;
  }
}

PLI_BYTE8* vpi_get_str(PLI_INT32 property, vpiHandle object) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const svpp::vpi::HandleObj* obj = ctx->ResolveHandle(object);
  if (obj == nullptr) {
    return ctx->InternStr("");
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    return ctx->InternStr("<protected>");
  }

  switch (obj->kind) {
    case svpp::vpi::HandleKind::kScope: {
      if (obj->index >= ctx->design.scopes.size()) {
        break;
      }
      const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
      if (property == vpiFile) {
        if (!ctx->design.IsScopeVpiAllowed(sc.id)) {
          return ctx->InternStr("<protected>");
        }
        return ctx->InternStr("");
      }
      if (property == vpiName) {
        return ctx->InternStr(sc.name);
      }
      if (property == vpiFullName) {
        return ctx->InternStr(sc.full_path);
      }
      if (property == vpiDefName) {
        return ctx->InternStr(sc.module_name);
      }
      if (property == vpiType) {
        return ctx->InternStr("vpiModule");
      }
      break;
    }
    case svpp::vpi::HandleKind::kGenScopeArray: {
      if (obj->index >= ctx->gen_arrays.size()) {
        break;
      }
      const auto& ga = ctx->gen_arrays[obj->index];
      if (property == vpiName) {
        return ctx->InternStr(ga.name);
      }
      if (property == vpiFullName) {
        return ctx->InternStr(ga.full_path);
      }
      if (property == vpiType) {
        return ctx->InternStr("vpiGenScopeArray");
      }
      break;
    }
    case svpp::vpi::HandleKind::kGenScope: {
      if (obj->index >= ctx->gen_scopes.size()) {
        break;
      }
      const auto& gs = ctx->gen_scopes[obj->index];
      if (property == vpiName) {
        return ctx->InternStr(gs.name);
      }
      if (property == vpiFullName) {
        return ctx->InternStr(gs.full_path);
      }
      if (property == vpiType) {
        return ctx->InternStr("vpiGenScope");
      }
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
      if (property == vpiFullName) {
        return ctx->InternStr(sig.full_path);
      }
      if (property == vpiType) {
        return ctx->InternStr(svpp::vpi::SignalVpiTypeStr(sig, sig.net_kind));
      }
      if (property == vpiFile) {
        if (sig.scope.IsValid() && !ctx->design.IsScopeVpiAllowed(sig.scope)) {
          return ctx->InternStr("<protected>");
        }
        for (const auto& f : ctx->design.files) {
          if (f.id == sig.loc.file) {
            return ctx->InternStr(f.path);
          }
        }
        return ctx->InternStr("");
      }
      break;
    }
    case svpp::vpi::HandleKind::kSignalAlias: {
      if (obj->index >= ctx->design.signal_aliases.size()) {
        break;
      }
      const svpp::ir::SimSignalAlias& alias = ctx->design.signal_aliases[obj->index];
      if (!alias.target.IsValid() || alias.target.Index() >= ctx->design.signals.size()) {
        break;
      }
      const svpp::ir::SimSignal& sig = ctx->design.signals[alias.target.Index()];
      if (property == vpiName) {
        return ctx->InternStr(alias.name);
      }
      if (property == vpiFullName) {
        return ctx->InternStr(alias.full_path);
      }
      if (property == vpiType) {
        return ctx->InternStr(svpp::vpi::SignalVpiTypeStr(sig, alias.net_kind));
      }
      if (property == vpiFile) {
        if (alias.scope.IsValid() && !ctx->design.IsScopeVpiAllowed(alias.scope)) {
          return ctx->InternStr("<protected>");
        }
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
      if (property == vpiName) {
        return ctx->InternStr(sig.name + suffix);
      }
      if (property == vpiFullName) {
        return ctx->InternStr(sig.full_path + suffix);
      }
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
      const auto fields = sig.StructFields();
      if (obj->sub_index >= fields.size()) {
        break;
      }
      const auto& fld = fields[obj->sub_index];
      if (property == vpiName) {
        return ctx->InternStr(fld.name);
      }
      if (property == vpiFullName) {
        return ctx->InternStr(sig.full_path + "." + fld.name);
      }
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
          if (property == vpiName) {
            return ctx->InternStr(pname);
          }
          if (property == vpiFullName) {
            return ctx->InternStr(sc.full_path + "." + pname);
          }
          if (property == vpiType) {
            return ctx->InternStr("vpiParameter");
          }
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
      if (property == vpiFullName) {
        return ctx->InternStr(arr.full_path);
      }
      if (property == vpiType) {
        return ctx->InternStr("vpiRegArray");
      }
      break;
    }
    case svpp::vpi::HandleKind::kArraySlice: {
      if (obj->index >= ctx->design.arrays.size()) {
        break;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      const std::string suffix =
          svpp::vpi::FormatArrayIndices(arr, obj->sub_index, obj->dim_depth, obj->user_index);
      if (property == vpiName) {
        return ctx->InternStr(arr.name + suffix);
      }
      if (property == vpiFullName) {
        return ctx->InternStr(arr.full_path + suffix);
      }
      if (property == vpiType) {
        return ctx->InternStr("vpiRegArray");
      }
      break;
    }
    case svpp::vpi::HandleKind::kArrayWord: {
      if (obj->index >= ctx->design.arrays.size()) {
        break;
      }
      const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
      const uint32_t depth =
          (obj->dim_depth > 0u) ? obj->dim_depth : static_cast<uint32_t>(arr.dims.size());
      const std::string suffix =
          svpp::vpi::FormatArrayIndices(arr, obj->sub_index, depth, obj->user_index);
      if (property == vpiName) {
        return ctx->InternStr(arr.name + suffix);
      }
      if (property == vpiFullName) {
        return ctx->InternStr(arr.full_path + suffix);
      }
      if (property == vpiType) {
        return ctx->InternStr("vpiMemoryWord");
      }
      break;
    }
    case svpp::vpi::HandleKind::kModPath:
    case svpp::vpi::HandleKind::kTchk:
    case svpp::vpi::HandleKind::kPrimitive:
      return svpp::vpi::GetDelayObjStrProp(*ctx, *obj, property).value_or(ctx->InternStr(""));

    case svpp::vpi::HandleKind::kAssertion:
      return svpp::vpi::GetAssertionStrProp(*ctx, *obj, property);

    default:
      break;
  }
  return ctx->InternStr("");
}

}  // extern "C"
