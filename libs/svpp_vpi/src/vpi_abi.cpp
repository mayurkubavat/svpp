// =============================================================================
// libs/svpp_vpi/src/vpi_abi.cpp — IEEE 1800-2023 Annex K Values & Callbacks ABI
// =============================================================================
//
// @file vpi_abi.cpp
// @brief Implements `vpi_get_value`, `vpi_put_value`, `vpi_get_time`,
//        `vpi_register_cb`, `vpi_remove_cb`, `vpi_control`, handle release,
//        `vpi_get_vlog_info`, `vpi_chk_error`, and `vpi_printf`.
//
// Invariants:
//   - IP-protected `vpi_get_value` zero-initializes `value_p->value` before
//     populating protected sentinels.
//   - `vpi_put_value` honors `vpiForceFlag`/`vpiReleaseFlag` on `kBitSelect`
//     and `kStructMember` handles.
//   - `vpi_register_cb` rejects null `cb_rtn` and defaults `value_format` to
//     `vpiSuppressVal` when `cb_data_p->value == nullptr` (retaining legacy
//     `vpiBinStrVal` for `cbValueChange` plugins that omit `cb_data_p->value`
//     yet inspect `cb->value->value.str`).
// =============================================================================

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include "vpi_internal.hpp"

extern "C" {

void vpi_get_value(vpiHandle expr, p_vpi_value value_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || expr == nullptr || value_p == nullptr) {
    return;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(expr);
  if (!obj->in_use) {
    return;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_get_value denied by IEEE 1735 IP protection rights");
    std::memset(&value_p->value, 0, sizeof(value_p->value));
    if (value_p->format == vpiStringVal || value_p->format == vpiBinStrVal ||
        value_p->format == vpiOctStrVal || value_p->format == vpiDecStrVal ||
        value_p->format == vpiHexStrVal) {
      value_p->value.str = ctx->InternStr("<protected>");
    } else if (value_p->format == vpiIntVal) {
      value_p->value.integer = 0;
    }
    return;
  }

  switch (obj->kind) {
    case svpp::vpi::HandleKind::kConstInt: {
      const svpp::Logic4 lv = svpp::Logic4::FromI64(32, obj->const_int, true);
      svpp::vpi::FillVpiValue(lv, value_p, false, *ctx);
      return;
    }
    case svpp::vpi::HandleKind::kParameter: {
      if (obj->index < ctx->design.scopes.size()) {
        const svpp::ir::SimScope& sc = ctx->design.scopes[obj->index];
        if (obj->sub_index < sc.localparams.size()) {
          svpp::vpi::FillVpiValue(sc.localparams[obj->sub_index].second, value_p, false, *ctx);
        }
      }
      return;
    }
    case svpp::vpi::HandleKind::kArrayWord: {
      if (obj->index < ctx->design.arrays.size()) {
        const svpp::ArrayId aid(obj->index);
        const svpp::Logic4 lv =
            ctx->kernel.State().ReadArrayElem(aid, obj->sub_index).value_or(svpp::Logic4::AllX(1));
        svpp::vpi::FillVpiValue(lv, value_p, false, *ctx);
      }
      return;
    }
    case svpp::vpi::HandleKind::kBitSelect: {
      if (obj->index < ctx->design.signals.size()) {
        const svpp::SignalId sid(obj->index);
        const svpp::Logic4 full =
            ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(1));
        svpp::Logic4 bit_lv = svpp::Logic4::Zero(1u, false);
        bit_lv.SetBit(0u, full.Bit(obj->sub_index));
        svpp::vpi::FillVpiValue(bit_lv, value_p, false, *ctx);
      }
      return;
    }
    case svpp::vpi::HandleKind::kStructMember: {
      if (obj->index < ctx->design.signals.size()) {
        const svpp::ir::SimSignal& sig = ctx->design.signals[obj->index];
        if (obj->sub_index < sig.struct_fields.size()) {
          const svpp::ir::StructFieldInfo& fld = sig.struct_fields[obj->sub_index];
          const svpp::Logic4 full = ctx->kernel.State()
                                        .ReadEffective(svpp::SignalId(obj->index))
                                        .value_or(svpp::Logic4::AllX(sig.width));
          const svpp::Logic4 sliced =
              svpp::vpi::ExtractBitSlice(full, fld.lsb_offset, fld.width, fld.is_signed);
          svpp::vpi::FillVpiValue(sliced, value_p, false, *ctx);
        }
      }
      return;
    }
    case svpp::vpi::HandleKind::kSignal: {
      if (obj->index >= ctx->design.signals.size()) {
        return;
      }
      const svpp::ir::SimSignal& meta = ctx->design.signals[obj->index];
      const svpp::SignalId sid(obj->index);
      if (value_p->format == vpiStrengthVal &&
          svpp::vpi::TryFillSignalStrengthVal(*ctx, sid, 0u, value_p)) {
        return;
      }
      if (meta.hvl_kind == svpp::ir::HvlKind::kString) {
        const std::string s = ctx->kernel.ReadStringSignal(sid);
        if (value_p->format == vpiObjTypeVal || value_p->format == vpiStringVal) {
          value_p->format = vpiStringVal;
          value_p->value.str = ctx->InternStr(s);
          return;
        }
      }
      const svpp::Logic4 lv =
          ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(meta.width));
      svpp::vpi::FillVpiValue(lv, value_p, meta.is_real, *ctx);
      return;
    }
    default:
      return;
  }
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
  if (!obj->in_use) {
    return nullptr;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_put_value denied by IEEE 1735 IP protection rights");
    return nullptr;
  }
  const auto base_flag = static_cast<PLI_INT32>(static_cast<uint32_t>(flags) & 0x0FFFu);
  const uint64_t delay = (base_flag == vpiInertialDelay || base_flag == vpiTransportDelay ||
                          base_flag == vpiPureTransportDelay)
                             ? svpp::vpi::ReadVpiTime(time_p)
                             : 0u;

  if (obj->kind == svpp::vpi::HandleKind::kArrayWord && obj->index < ctx->design.arrays.size()) {
    if (value_p == nullptr) {
      return nullptr;
    }
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    const svpp::ArrayId aid(obj->index);
    const uint32_t lin_idx = obj->sub_index;
    const svpp::Logic4 lv =
        svpp::vpi::DecodeVpiValue(value_p, arr.elem_width, arr.elem_signed, false);
    if (delay > 0u) {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, aid, lin_idx, lv]() {
        const auto wr = ctx->kernel.ExternalWriteArrayElem(aid, lin_idx, lv);
        (void)wr;
      });
      return object;
    }
    if (const auto wr = ctx->kernel.ExternalWriteArrayElem(aid, lin_idx, lv); !wr.has_value()) {
      return nullptr;
    }
    return object;
  }

  if (obj->kind == svpp::vpi::HandleKind::kBitSelect && obj->index < ctx->design.signals.size()) {
    const svpp::SignalId sid(obj->index);
    const svpp::ir::SimSignal& meta = ctx->design.signals[obj->index];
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
    const uint32_t bit_off = obj->sub_index;
    const svpp::Logic4 bit_lv = svpp::vpi::DecodeVpiValue(value_p, 1u, false, false);
    const bool is_force = (base_flag == vpiForceFlag);
    auto apply_bit = [ctx, sid, bit_off, b = bit_lv.Bit(0u), is_force, object]() -> bool {
      const svpp::ir::SimSignal& sm = ctx->design.signals[sid.Index()];
      svpp::Logic4 cur =
          ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(sm.width));
      cur.SetBit(bit_off, b);
      if (is_force) {
        ctx->inertial_gen[sid.raw] += 1u;
        if (!ctx->kernel.ExternalForce(sid, cur).has_value()) {
          return false;
        }
        ctx->FireSignalReason(cbForce, object, &cur);
        return true;
      }
      return ctx->kernel.ExternalDeposit(sid, cur).has_value();
    };
    if (delay > 0u && !is_force) {
      ctx->kernel.ScheduleAfterDelay(delay, [apply_bit]() { (void)apply_bit(); });
      return object;
    }
    return apply_bit() ? object : nullptr;
  }

  if (obj->kind == svpp::vpi::HandleKind::kStructMember &&
      obj->index < ctx->design.signals.size()) {
    const svpp::ir::SimSignal& meta = ctx->design.signals[obj->index];
    if (obj->sub_index >= meta.struct_fields.size()) {
      return nullptr;
    }
    const svpp::SignalId sid(obj->index);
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
    const svpp::ir::StructFieldInfo& fld = meta.struct_fields[obj->sub_index];
    const svpp::Logic4 fld_lv = svpp::vpi::DecodeVpiValue(value_p, fld.width, fld.is_signed, false);
    const bool is_force = (base_flag == vpiForceFlag);
    auto apply_field = [ctx, sid, lsb = fld.lsb_offset, w = fld.width, fld_lv, is_force,
                        object]() -> bool {
      const svpp::ir::SimSignal& sm = ctx->design.signals[sid.Index()];
      svpp::Logic4 cur =
          ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(sm.width));
      for (uint32_t b = 0; b < w && (lsb + b) < sm.width; ++b) {
        cur.SetBit(lsb + b, fld_lv.Bit(b));
      }
      if (is_force) {
        ctx->inertial_gen[sid.raw] += 1u;
        if (!ctx->kernel.ExternalForce(sid, cur).has_value()) {
          return false;
        }
        ctx->FireSignalReason(cbForce, object, &cur);
        return true;
      }
      return ctx->kernel.ExternalDeposit(sid, cur).has_value();
    };
    if (delay > 0u && !is_force) {
      ctx->kernel.ScheduleAfterDelay(delay, [apply_field]() { (void)apply_field(); });
      return object;
    }
    return apply_field() ? object : nullptr;
  }

  if (obj->kind != svpp::vpi::HandleKind::kSignal || obj->index >= ctx->design.signals.size()) {
    return nullptr;
  }
  const svpp::SignalId sid(obj->index);
  const svpp::ir::SimSignal& meta = ctx->design.signals[obj->index];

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

  if (meta.hvl_kind == svpp::ir::HvlKind::kString && value_p->format == vpiStringVal) {
    const std::string s = (value_p->value.str != nullptr) ? std::string(value_p->value.str) : "";
    if (delay > 0u) {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, sid, s]() {
        const auto wr = ctx->kernel.ExternalWriteStringSignal(sid, s);
        (void)wr;
      });
      return object;
    }
    if (const auto wr = ctx->kernel.ExternalWriteStringSignal(sid, s); !wr.has_value()) {
      return nullptr;
    }
    return object;
  }

  const svpp::Logic4 lv =
      svpp::vpi::DecodeVpiValue(value_p, meta.width, meta.is_signed, meta.is_real);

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
  if (ctx == nullptr || cb_data_p == nullptr || cb_data_p->cb_rtn == nullptr) {
    return nullptr;
  }
  if (cb_data_p->obj != nullptr) {
    const auto* wobj = static_cast<const svpp::vpi::HandleObj*>(cb_data_p->obj);
    if (wobj->in_use && !svpp::vpi::IsHandleVpiAllowed(*ctx, *wobj)) {
      ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                       "vpi_register_cb denied by IEEE 1735 IP protection rights");
      return nullptr;
    }
  }
  const uint32_t cb_idx = ctx->AllocCallbackSlot();
  const uint32_t cb_gen = ctx->callbacks[cb_idx].generation;

  svpp::vpi::HandleObj* h = ctx->AllocTransient(svpp::vpi::HandleKind::kCallback);
  h->index = cb_idx;
  h->sub_index = cb_gen;  // Stores callback generation for ABA-safe `vpi_remove_cb`.

  const PLI_INT32 val_fmt =
      (cb_data_p->value != nullptr)
          ? cb_data_p->value->format
          : ((cb_data_p->reason == cbValueChange) ? vpiBinStrVal : vpiSuppressVal);
  svpp::vpi::RegisteredCb& entry = ctx->callbacks[cb_idx];
  entry.handle = h;
  entry.reason = cb_data_p->reason;
  entry.rtn = cb_data_p->cb_rtn;
  entry.obj = cb_data_p->obj;
  entry.user_data = cb_data_p->user_data;
  entry.value_format = val_fmt;

  if (cb_data_p->reason == cbValueChange && cb_data_p->obj != nullptr) {
    const auto* target = static_cast<const svpp::vpi::HandleObj*>(cb_data_p->obj);
    if (target->in_use) {
      entry.watch_kind = target->kind;
      entry.watch_primary = target->index;
      entry.watch_secondary = target->sub_index;
      if ((target->kind == svpp::vpi::HandleKind::kSignal ||
           target->kind == svpp::vpi::HandleKind::kBitSelect ||
           target->kind == svpp::vpi::HandleKind::kStructMember) &&
          target->index < ctx->sig_vc_watchers.size()) {
        ctx->sig_vc_watchers[target->index].push_back(cb_idx);
        if (target->kind == svpp::vpi::HandleKind::kBitSelect ||
            target->kind == svpp::vpi::HandleKind::kStructMember) {
          if (ctx->last_watched_sig_val.find(target->index) == ctx->last_watched_sig_val.end()) {
            const svpp::ir::SimSignal& meta = ctx->design.signals[target->index];
            ctx->last_watched_sig_val.emplace(target->index,
                                              ctx->kernel.State()
                                                  .ReadEffective(svpp::SignalId(target->index))
                                                  .value_or(svpp::Logic4::AllX(meta.width)));
          }
        }
      } else if (target->kind == svpp::vpi::HandleKind::kArrayWord &&
                 target->index < ctx->design.arrays.size()) {
        const uint64_t key = svpp::vpi::MakeArrayWatchKey(target->index, target->sub_index);
        ctx->arr_vc_watchers[key].push_back(cb_idx);
      }
    }
  } else if (cb_data_p->reason == cbStartOfSimulation || cb_data_p->reason == cbEndOfSimulation) {
    ctx->lifecycle_cbs.push_back(cb_idx);
  } else if (cb_data_p->reason == cbForce || cb_data_p->reason == cbRelease) {
    ctx->force_release_cbs.push_back(cb_idx);
  } else if (cb_data_p->reason == cbAtStartOfSimTime) {
    std::optional<uint64_t> abs_t;
    if (cb_data_p->time != nullptr && cb_data_p->time->type != vpiSuppressTime) {
      abs_t = svpp::vpi::ReadVpiTime(cb_data_p->time);
    }
    ctx->kernel.ScheduleAtStartOfSimTime(
        abs_t, [ctx, cb_idx, cb_gen]() { ctx->FireOneCallback(cb_idx, cb_gen); });
  } else if (cb_data_p->reason == cbNBASynch) {
    const uint64_t delay = svpp::vpi::ReadVpiTime(cb_data_p->time);
    ctx->kernel.ScheduleNbaSynch(delay,
                                 [ctx, cb_idx, cb_gen]() { ctx->FireOneCallback(cb_idx, cb_gen); });
  } else if (cb_data_p->reason == cbAfterDelay) {
    const uint64_t delay = svpp::vpi::ReadVpiTime(cb_data_p->time);
    ctx->kernel.ScheduleAfterDelay(
        delay, [ctx, cb_idx, cb_gen]() { ctx->FireOneCallback(cb_idx, cb_gen); });
  } else if (cb_data_p->reason == cbReadWriteSynch) {
    const uint64_t delay = svpp::vpi::ReadVpiTime(cb_data_p->time);
    if (delay == 0u && ctx->in_read_only_synch) {
      ctx->DeactivateCallback(cb_idx, /*recycle_handle=*/true);
      ctx->RecordError(vpiError, "VPI_RO_SYNCH",
                       "cbReadWriteSynch with delay 0 is illegal during cbReadOnlySynch");
      return nullptr;
    }
    ctx->kernel.ScheduleReadWriteSynchAfterDelay(
        delay, [ctx, cb_idx, cb_gen]() { ctx->FireOneCallback(cb_idx, cb_gen); });
  } else if (cb_data_p->reason == cbReadOnlySynch) {
    const uint64_t delay = svpp::vpi::ReadVpiTime(cb_data_p->time);
    ctx->kernel.ScheduleReadOnlySynchAfterDelay(
        delay, [ctx, cb_idx, cb_gen]() { ctx->FireOneCallback(cb_idx, cb_gen); });
  } else if (cb_data_p->reason == cbAtEndOfSimTime) {
    std::optional<uint64_t> abs_t;
    if (cb_data_p->time != nullptr && cb_data_p->time->type != vpiSuppressTime) {
      abs_t = svpp::vpi::ReadVpiTime(cb_data_p->time);
    }
    ctx->kernel.ScheduleAtEndOfSimTime(
        abs_t, [ctx, cb_idx, cb_gen]() { ctx->FireOneCallback(cb_idx, cb_gen); });
  } else if (cb_data_p->reason == cbNextSimTime) {
    ctx->kernel.ScheduleNextSimTime(
        [ctx, cb_idx, cb_gen]() { ctx->FireOneCallback(cb_idx, cb_gen); });
  }

  return h;
}

PLI_INT32 vpi_remove_cb(vpiHandle cb_obj) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || cb_obj == nullptr) {
    return 0;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(cb_obj);
  if (!obj->in_use || obj->kind != svpp::vpi::HandleKind::kCallback ||
      obj->index >= ctx->callbacks.size()) {
    return 0;
  }
  if (!ctx->callbacks[obj->index].active ||
      ctx->callbacks[obj->index].generation != obj->sub_index) {
    return 0;
  }
  ctx->DeactivateCallback(obj->index, /*recycle_handle=*/true);
  return 1;
}

PLI_INT32 vpi_control(PLI_INT32 operation, ...) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx != nullptr && (operation == vpiFinish || operation == vpiStop || operation == 2)) {
    ctx->kernel.RequestFinish();
  }
  return 1;
}

PLI_INT32 vpi_free_object(vpiHandle object) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr) {
    return 0;
  }
  const auto* obj = static_cast<const svpp::vpi::HandleObj*>(object);
  if (obj->kind == svpp::vpi::HandleKind::kCallback) {
    // IEEE 1800: freeing a callback handle does not cancel an active callback (use vpi_remove_cb);
    // if already inactive, recycle safely.
    if (obj->in_use && obj->index < ctx->callbacks.size() && ctx->callbacks[obj->index].active &&
        ctx->callbacks[obj->index].generation == obj->sub_index) {
      return 1;
    }
  }
  ctx->FreeTransient(object);
  return 1;
}

PLI_INT32 vpi_release_handle(vpiHandle object) {
  return vpi_free_object(object);
}

PLI_INT32 vpi_get_vlog_info(p_vpi_vlog_info vlog_info_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || vlog_info_p == nullptr) {
    return 0;
  }
  vlog_info_p->argc = static_cast<PLI_INT32>(ctx->vlog_argv_ptrs.size());
  vlog_info_p->argv = ctx->vlog_argv_ptrs.empty() ? nullptr : ctx->vlog_argv_ptrs.data();
  vlog_info_p->product = ctx->product_name.data();
  vlog_info_p->version = ctx->product_version.data();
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
    error_info_p->product = ctx->product_name.data();
    error_info_p->code = ctx->InternStr(ctx->error_code);
  }
  ctx->has_error = false;
  ctx->error_level = 0;
  ctx->error_code.clear();
  ctx->error_msg.clear();
  return lvl;
}

PLI_INT32 vpi_printf(const PLI_BYTE8* format, ...) {
  if (format == nullptr) {
    return 0;
  }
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
