// =============================================================================
// Standard IEEE 1800-2023 Annex K C ABI (`vpi_user.h`)
// =============================================================================

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "vpi_internal.hpp"

extern "C" {

vpiHandle vpi_handle(PLI_INT32 type, vpiHandle refHandle) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || refHandle == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(refHandle);
  if (obj->kind == svpp::vpi::HandleKind::kSignal && obj->index < ctx->design.signals.size()) {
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
  } else if (obj->kind == svpp::vpi::HandleKind::kArray && obj->index < ctx->design.arrays.size()) {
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
  } else if (obj->kind == svpp::vpi::HandleKind::kArrayWord &&
             obj->index < ctx->design.arrays.size()) {
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    if (type == vpiParent) {
      return ctx->array_handles[obj->index];
    }
    if (type == vpiScope && arr.scope.IsValid()) {
      return ctx->scope_handles[static_cast<uint32_t>(arr.scope.Index())];
    }
    if (type == vpiIndex && !arr.dims.empty()) {
      const int32_t u_idx = (arr.dims[0].left <= arr.dims[0].right)
                                ? (arr.dims[0].left + static_cast<int32_t>(obj->sub_index))
                                : (arr.dims[0].left - static_cast<int32_t>(obj->sub_index));
      return ctx->MakeConstIntHandle(u_idx);
    }
  } else if (obj->kind == svpp::vpi::HandleKind::kParameter &&
             obj->index < ctx->design.scopes.size()) {
    if (type == vpiScope || type == vpiParent || type == vpiModule) {
      return ctx->scope_handles[obj->index];
    }
  } else if (obj->kind == svpp::vpi::HandleKind::kScope && obj->index < ctx->design.scopes.size()) {
    const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
    if ((type == vpiScope || type == vpiParent || type == vpiModule) && sc.parent.IsValid()) {
      return ctx->scope_handles[static_cast<uint32_t>(sc.parent.Index())];
    }
  }
  return nullptr;
}

vpiHandle vpi_handle_by_index(vpiHandle object, PLI_INT32 indx) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(object);
  if (obj->kind == svpp::vpi::HandleKind::kArray && obj->index < ctx->design.arrays.size()) {
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    const auto norm = arr.NormalizeIndex(0, indx);
    if (!norm.has_value()) {
      return nullptr;
    }
    auto h = std::make_unique<svpp::vpi::HandleObj>();
    h->kind = svpp::vpi::HandleKind::kArrayWord;
    h->index = obj->index;
    h->sub_index = *norm;
    vpiHandle raw = h.get();
    ctx->handles.push_back(std::move(h));
    return raw;
  }
  return nullptr;
}

vpiHandle vpi_handle_by_name(const PLI_BYTE8* name, vpiHandle scope) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || name == nullptr) {
    return nullptr;
  }
  std::string full_name(name);
  if (scope != nullptr) {
    const auto* sc_obj = static_cast<const svpp::vpi::HandleObj*>(scope);
    if (sc_obj->kind == svpp::vpi::HandleKind::kScope &&
        sc_obj->index < ctx->design.scopes.size()) {
      full_name = ctx->design.scopes[sc_obj->index].full_path + "." + full_name;
    }
  }
  if (const auto sid = ctx->design.FindSignal(full_name); sid.has_value()) {
    return ctx->signal_handles[static_cast<uint32_t>(sid->Index())];
  }
  if (const auto ait = ctx->design.array_by_path.find(full_name);
      ait != ctx->design.array_by_path.end()) {
    return ctx->array_handles[static_cast<uint32_t>(ait->second.Index())];
  }
  if (const auto scit = ctx->design.scope_by_path.find(full_name);
      scit != ctx->design.scope_by_path.end()) {
    return ctx->scope_handles[static_cast<uint32_t>(scit->second.Index())];
  }
  if (const auto pit = ctx->param_by_path.find(full_name); pit != ctx->param_by_path.end()) {
    return pit->second;
  }
  return nullptr;
}

vpiHandle vpi_iterate(PLI_INT32 type, vpiHandle refHandle) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr) {
    return nullptr;
  }
  auto iter = std::make_unique<svpp::vpi::HandleObj>();
  iter->kind = svpp::vpi::HandleKind::kIterator;
  if ((type == vpiModule || type == vpiInstance) && refHandle == nullptr) {
    for (const svpp::ir::SimScope& sc : ctx->design.scopes) {
      if (!sc.parent.IsValid()) {
        iter->iter_items.push_back(ctx->scope_handles[static_cast<uint32_t>(sc.id.Index())]);
      }
    }
  } else if (refHandle != nullptr) {
    const auto* ref = static_cast<const svpp::vpi::HandleObj*>(refHandle);
    if (ref->kind == svpp::vpi::HandleKind::kScope && ref->index < ctx->design.scopes.size()) {
      const svpp::ir::SimScope& sc = ctx->design.scopes[ref->index];
      if (type == vpiModule || type == vpiInternalScope || type == vpiInstance) {
        for (svpp::ScopeId cid : sc.children) {
          iter->iter_items.push_back(ctx->scope_handles[static_cast<uint32_t>(cid.Index())]);
        }
      } else if (type == vpiNet) {
        for (svpp::SignalId sid : sc.signals) {
          if (ctx->design.signals[sid.Index()].net_kind != svpp::NetKind::kVar) {
            iter->iter_items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
      } else if (type == vpiReg || type == vpiVariables) {
        for (svpp::SignalId sid : sc.signals) {
          if (ctx->design.signals[sid.Index()].net_kind == svpp::NetKind::kVar) {
            iter->iter_items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
      } else if (type == vpiPort) {
        for (svpp::SignalId sid : sc.signals) {
          if (ctx->design.signals[sid.Index()].is_port) {
            iter->iter_items.push_back(ctx->signal_handles[static_cast<uint32_t>(sid.Index())]);
          }
        }
      } else if (type == vpiParameter) {
        if (ref->index < ctx->scope_param_handles.size()) {
          for (vpiHandle ph : ctx->scope_param_handles[ref->index]) {
            iter->iter_items.push_back(ph);
          }
        }
      } else if (type == vpiRegArray || type == vpiNetArray || type == vpiMemory) {
        for (svpp::ArrayId aid : sc.arrays) {
          iter->iter_items.push_back(ctx->array_handles[static_cast<uint32_t>(aid.Index())]);
        }
      }
    }
  }
  if (iter->iter_items.empty()) {
    return nullptr;
  }
  vpiHandle raw = iter.get();
  ctx->handles.push_back(std::move(iter));
  return raw;
}

vpiHandle vpi_scan(vpiHandle iterator) {
  if (iterator == nullptr) {
    return nullptr;
  }
  auto* obj = static_cast<svpp::vpi::HandleObj*>(iterator);
  if (obj->kind != svpp::vpi::HandleKind::kIterator || obj->iter_pos >= obj->iter_items.size()) {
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
  if (obj->kind == svpp::vpi::HandleKind::kConstInt) {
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
  }
  if (obj->kind == svpp::vpi::HandleKind::kScope && obj->index < ctx->design.scopes.size()) {
    if (property == vpiType) {
      return vpiModule;
    }
    if (property == vpiTopModule) {
      return ctx->design.scopes[obj->index].parent.IsValid() ? 0 : 1;
    }
    return 0;
  }
  if (obj->kind == svpp::vpi::HandleKind::kSignal && obj->index < ctx->design.signals.size()) {
    const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
    switch (property) {
      case vpiType:
        return (sig.net_kind == svpp::NetKind::kVar) ? vpiReg : vpiNet;
      case vpiSize:
        return static_cast<PLI_INT32>(sig.width);
      case vpiSigned:
        return sig.is_signed ? 1 : 0;
      case vpiScalar:
        return sig.width == 1u ? 1 : 0;
      case vpiVector:
        return sig.width > 1u ? 1 : 0;
      case vpiDirection:
        if (!sig.is_port) {
          return vpiNoDirection;
        }
        if (sig.is_inout) {
          return vpiInout;
        }
        return sig.is_input_port ? vpiInput : vpiOutput;
      case vpiLineNo:
        return static_cast<PLI_INT32>(sig.loc.line);
      case vpiArray:
        return 0;
      default:
        return 0;
    }
  }
  if (obj->kind == svpp::vpi::HandleKind::kParameter && obj->index < ctx->design.scopes.size()) {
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
  if (obj->kind == svpp::vpi::HandleKind::kArray && obj->index < ctx->design.arrays.size()) {
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    if (property == vpiType) {
      return vpiRegArray;
    }
    if (property == vpiSize) {
      return static_cast<PLI_INT32>(arr.total_elems);
    }
    if (property == vpiArray) {
      return 1;
    }
    return 0;
  }
  if (obj->kind == svpp::vpi::HandleKind::kArrayWord && obj->index < ctx->design.arrays.size()) {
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
    return 0;
  }
  return 0;
}

PLI_BYTE8* vpi_get_str(PLI_INT32 property, vpiHandle object) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(object);
  if (obj->kind == svpp::vpi::HandleKind::kScope && obj->index < ctx->design.scopes.size()) {
    const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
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
  } else if (obj->kind == svpp::vpi::HandleKind::kSignal &&
             obj->index < ctx->design.signals.size()) {
    const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
    if (property == vpiName) {
      return ctx->InternStr(sig.name);
    }
    if (property == vpiFullName) {
      return ctx->InternStr(sig.full_path);
    }
    if (property == vpiType) {
      return ctx->InternStr((sig.net_kind == svpp::NetKind::kVar) ? "vpiReg" : "vpiNet");
    }
    if (property == vpiFile) {
      for (const auto& f : ctx->design.files) {
        if (f.id == sig.loc.file) {
          return ctx->InternStr(f.path);
        }
      }
      return ctx->InternStr("");
    }
  } else if (obj->kind == svpp::vpi::HandleKind::kParameter &&
             obj->index < ctx->design.scopes.size()) {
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
  } else if (obj->kind == svpp::vpi::HandleKind::kArrayWord &&
             obj->index < ctx->design.arrays.size()) {
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    if (property == vpiName) {
      return ctx->InternStr(arr.name + "[" + std::to_string(obj->sub_index) + "]");
    }
    if (property == vpiFullName) {
      return ctx->InternStr(arr.full_path + "[" + std::to_string(obj->sub_index) + "]");
    }
    if (property == vpiType) {
      return ctx->InternStr("vpiMemoryWord");
    }
  } else if (obj->kind == svpp::vpi::HandleKind::kArray && obj->index < ctx->design.arrays.size()) {
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    if (property == vpiName) {
      return ctx->InternStr(arr.name);
    }
    if (property == vpiFullName) {
      return ctx->InternStr(arr.full_path);
    }
    if (property == vpiType) {
      return ctx->InternStr("vpiRegArray");
    }
  }
  return ctx->InternStr("");
}

void vpi_get_value(vpiHandle expr, p_vpi_value value_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || expr == nullptr || value_p == nullptr) {
    return;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(expr);
  if (obj->kind == svpp::vpi::HandleKind::kConstInt) {
    const svpp::Logic4 lv = svpp::Logic4::FromI64(32, obj->const_int, true);
    svpp::vpi::FillVpiValue(lv, value_p, ctx->str_pool, ctx->vec_pool);
    return;
  }
  if (obj->kind == svpp::vpi::HandleKind::kParameter && obj->index < ctx->design.scopes.size()) {
    const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
    if (obj->sub_index < sc.localparams.size()) {
      svpp::vpi::FillVpiValue(sc.localparams[obj->sub_index].second, value_p, ctx->str_pool,
                              ctx->vec_pool);
    }
    return;
  }
  if (obj->kind == svpp::vpi::HandleKind::kArrayWord && obj->index < ctx->design.arrays.size()) {
    const svpp::ArrayId aid(obj->index);
    const svpp::Logic4 lv =
        ctx->kernel.State().ReadArrayElem(aid, obj->sub_index).value_or(svpp::Logic4::AllX(1));
    svpp::vpi::FillVpiValue(lv, value_p, ctx->str_pool, ctx->vec_pool);
    return;
  }
  if (obj->kind != svpp::vpi::HandleKind::kSignal || obj->index >= ctx->design.signals.size()) {
    return;
  }
  const svpp::SignalId sid(obj->index);
  const svpp::Logic4 lv = ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(1));
  svpp::vpi::FillVpiValue(lv, value_p, ctx->str_pool, ctx->vec_pool);
}

vpiHandle vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr) {
    return nullptr;
  }
  if (ctx->in_read_only_synch) {
    ctx->RecordError(vpiError, "VPI_RO_SYNCH",
                     "vpi_put_value is illegal during cbReadOnlySynch (IEEE 1800 §38.4.2)");
    return nullptr;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(object);
  if (obj->kind == svpp::vpi::HandleKind::kArrayWord && obj->index < ctx->design.arrays.size()) {
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    const svpp::Logic4 lv = svpp::vpi::DecodeVpiValue(value_p, arr.elem_width, arr.elem_signed);
    if (const auto wr = ctx->kernel.MutableState().WriteArrayElem(svpp::ArrayId(obj->index),
                                                                  obj->sub_index, lv);
        !wr.has_value()) {
      return nullptr;
    }
    return object;
  }
  if (obj->kind != svpp::vpi::HandleKind::kSignal || obj->index >= ctx->design.signals.size()) {
    return nullptr;
  }
  const svpp::SignalId sid(obj->index);
  const svpp::ir::SimSignal& meta = ctx->design.signals[obj->index];
  const auto base_flag = static_cast<PLI_INT32>(static_cast<uint32_t>(flags) & 0x0FFFu);

  if (base_flag == vpiReleaseFlag) {
    ctx->inertial_gen[sid.raw] += 1u;
    if (const auto r = ctx->kernel.ExternalRelease(sid); !r.has_value()) {
      return nullptr;
    }
    const svpp::Logic4 cur =
        ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(meta.width));
    ctx->FireSignalReason(cbRelease, object, &cur);
    return object;
  }
  if (value_p == nullptr) {
    return nullptr;
  }

  const svpp::Logic4 lv = svpp::vpi::DecodeVpiValue(value_p, meta.width, meta.is_signed);
  const uint64_t delay = (base_flag == vpiInertialDelay || base_flag == vpiTransportDelay ||
                          base_flag == vpiPureTransportDelay)
                             ? svpp::vpi::ReadVpiTime(time_p)
                             : 0u;

  if (base_flag == vpiInertialDelay) {
    const uint64_t gen = ++ctx->inertial_gen[sid.raw];
    if (delay > 0u) {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, sid, lv, gen]() {
        if (ctx->inertial_gen[sid.raw] != gen) {
          return;  // Cancelled by a newer inertial/force/deposit write (IEEE 1800 §36.9).
        }
        const auto dep = ctx->kernel.ExternalDeposit(sid, lv);
        (void)dep;
      });
      return object;
    }
    if (const auto d = ctx->kernel.ExternalDeposit(sid, lv); !d.has_value()) {
      return nullptr;
    }
    return object;
  }

  if (delay > 0u) {
    ctx->kernel.ScheduleAfterDelay(delay, [ctx, sid, lv]() {
      const auto dep = ctx->kernel.ExternalDeposit(sid, lv);
      (void)dep;
    });
    return object;
  }

  // Immediate `vpiNoDelay` or `vpiForceFlag` cancels any pending inertial update on `sid`.
  ctx->inertial_gen[sid.raw] += 1u;
  if (base_flag == vpiForceFlag) {
    if (const auto f = ctx->kernel.ExternalForce(sid, lv); !f.has_value()) {
      return nullptr;
    }
    ctx->FireSignalReason(cbForce, object, &lv);
  } else {
    if (const auto d = ctx->kernel.ExternalDeposit(sid, lv); !d.has_value()) {
      return nullptr;
    }
  }
  return object;
}

void vpi_get_time(vpiHandle object, p_vpi_time time_p) {
  (void)object;
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || time_p == nullptr) {
    return;
  }
  const uint64_t now = ctx->kernel.CurrentTime();
  time_p->high = static_cast<PLI_UINT32>(now >> 32u);
  time_p->low = static_cast<PLI_UINT32>(now & 0xFFFF'FFFFu);
  time_p->real = static_cast<double>(now);
}

vpiHandle vpi_register_cb(p_cb_data cb_data_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || cb_data_p == nullptr) {
    return nullptr;
  }
  const size_t cb_idx = ctx->callbacks.size();
  auto h = std::make_unique<svpp::vpi::HandleObj>();
  h->kind = svpp::vpi::HandleKind::kCallback;
  h->index = static_cast<uint32_t>(cb_idx);
  vpiHandle raw = h.get();
  ctx->handles.push_back(std::move(h));

  const PLI_INT32 val_fmt = (cb_data_p->value != nullptr) ? cb_data_p->value->format : vpiBinStrVal;
  ctx->callbacks.push_back(svpp::vpi::RegisteredCb{
      .handle = raw,
      .reason = cb_data_p->reason,
      .rtn = cb_data_p->cb_rtn,
      .obj = cb_data_p->obj,
      .user_data = cb_data_p->user_data,
      .value_format = val_fmt,
      .active = true,
  });

  if (cb_data_p->reason == cbAfterDelay) {
    const uint64_t delay = svpp::vpi::ReadVpiTime(cb_data_p->time);
    ctx->kernel.ScheduleAfterDelay(delay, [ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
  } else if (cb_data_p->reason == cbReadWriteSynch) {
    const uint64_t delay = svpp::vpi::ReadVpiTime(cb_data_p->time);
    if (delay == 0u) {
      ctx->kernel.ScheduleReadWriteSynch([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
    } else {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, cb_idx]() {
        ctx->kernel.ScheduleReadWriteSynch([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
      });
    }
  } else if (cb_data_p->reason == cbReadOnlySynch) {
    const uint64_t delay = svpp::vpi::ReadVpiTime(cb_data_p->time);
    if (delay == 0u) {
      ctx->kernel.ScheduleReadOnlySynch([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
    } else {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, cb_idx]() {
        ctx->kernel.ScheduleReadOnlySynch([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
      });
    }
  } else if (cb_data_p->reason == cbNextSimTime) {
    ctx->kernel.ScheduleNextSimTime([ctx, cb_idx]() { ctx->FireOneCallback(cb_idx); });
  }

  return raw;
}

PLI_INT32 vpi_remove_cb(vpiHandle cb_obj) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || cb_obj == nullptr) {
    return 0;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(cb_obj);
  if (obj->kind == svpp::vpi::HandleKind::kCallback && obj->index < ctx->callbacks.size()) {
    ctx->callbacks[obj->index].active = false;
    return 1;
  }
  return 0;
}

PLI_INT32 vpi_control(PLI_INT32 operation, ...) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx != nullptr && (operation == vpiFinish || operation == vpiStop || operation == 2)) {
    ctx->kernel.RequestFinish();
  }
  return 1;
}

PLI_INT32 vpi_free_object(vpiHandle object) {
  (void)object;
  return 1;
}

PLI_INT32 vpi_release_handle(vpiHandle object) {
  (void)object;
  return 1;
}

PLI_INT32 vpi_get_vlog_info(p_vpi_vlog_info vlog_info_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || vlog_info_p == nullptr) {
    return 0;
  }
  vlog_info_p->argc = 0;
  vlog_info_p->argv = nullptr;
  vlog_info_p->product = ctx->InternStr("svpp");
  vlog_info_p->version = ctx->InternStr("0.8.0");
  return 1;
}

PLI_INT32 vpi_chk_error(p_vpi_error_info error_info_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (error_info_p != nullptr) {
    std::memset(error_info_p, 0, sizeof(s_vpi_error_info));
  }
  if (ctx == nullptr || !ctx->has_error) {
    return 0;
  }
  const PLI_INT32 lvl = ctx->error_level;
  if (error_info_p != nullptr) {
    error_info_p->state = 1;
    error_info_p->level = lvl;
    error_info_p->message = ctx->InternStr(ctx->error_msg);
    error_info_p->product = ctx->InternStr("svpp");
    error_info_p->code = ctx->InternStr(ctx->error_code);
  }
  ctx->has_error = false;
  ctx->error_level = 0;
  ctx->error_code.clear();
  ctx->error_msg.clear();
  return lvl;
}

PLI_INT32 vpi_printf(const PLI_BYTE8* format, ...) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  std::array<char, 1024> buf{};
  va_list ap;
  va_start(ap, format);
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
  const int n = std::vsnprintf(buf.data(), buf.size(), format, ap);
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
  va_end(ap);
  if (ctx != nullptr && n > 0) {
    ctx->vpi_log.append(buf.data(),
                        static_cast<size_t>(std::min<int>(n, static_cast<int>(buf.size() - 1))));
  }
  return n;
}

}  // extern "C"
