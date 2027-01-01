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
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

std::optional<uint32_t> ResolveTargetSignalIdx(const VpiSession::Impl& ctx,
                                               const HandleObj& obj) noexcept {
  if (obj.kind == HandleKind::kSignal && obj.index < ctx.design.signals.size()) {
    return obj.index;
  }
  if (obj.kind == HandleKind::kSignalAlias && obj.index < ctx.design.signal_aliases.size()) {
    const SignalId tid = ctx.design.signal_aliases[obj.index].target;
    if (tid.IsValid() && tid.Index() < ctx.design.signals.size()) {
      return static_cast<uint32_t>(tid.Index());
    }
  }
  return std::nullopt;
}

uint32_t ProtectedHandleBitWidth(const VpiSession::Impl& ctx, const HandleObj& obj) noexcept {
  if (const auto sidx = ResolveTargetSignalIdx(ctx, obj); sidx.has_value()) {
    return std::max<uint32_t>(1u, ctx.design.signals[*sidx].width);
  }
  if (obj.kind == HandleKind::kArrayWord && obj.index < ctx.design.arrays.size()) {
    return std::max<uint32_t>(1u, ctx.design.arrays[obj.index].elem_width);
  }
  if (obj.kind == HandleKind::kStructMember && obj.index < ctx.design.signals.size()) {
    const auto fields = ctx.design.signals[obj.index].StructFields();
    if (obj.sub_index < fields.size()) {
      return std::max<uint32_t>(1u, fields[obj.sub_index].width);
    }
  }
  return 1u;
}

void FillProtectedSentinelValue(VpiSession::Impl& ctx, const HandleObj& obj, p_vpi_value value_p) {
  std::memset(&value_p->value, 0, sizeof(value_p->value));
  const uint32_t width = ProtectedHandleBitWidth(ctx, obj);
  if (value_p->format == vpiObjTypeVal) {
    value_p->format = (width == 1u) ? vpiScalarVal : vpiBinStrVal;
  }
  switch (value_p->format) {
    case vpiStringVal:
    case vpiBinStrVal:
    case vpiOctStrVal:
    case vpiDecStrVal:
    case vpiHexStrVal:
      value_p->value.str = ctx.InternStr("<protected>");
      break;
    case vpiIntVal:
      value_p->value.integer = 0;
      break;
    case vpiScalarVal:
      value_p->value.scalar = vpiX;
      break;
    case vpiRealVal:
      value_p->value.real = 0.0;
      break;
    case vpiVectorVal: {
      const size_t nwords = std::max<size_t>(1u, (static_cast<size_t>(width) + 31u) / 32u);
      std::vector<s_vpi_vecval_vpi> vec(
          nwords, s_vpi_vecval_vpi{.aval = 0xFFFF'FFFFu, .bval = 0xFFFF'FFFFu});
      value_p->value.vector = ctx.AllocVecBuf(std::move(vec));
      break;
    }
    case vpiStrengthVal: {
      s_vpi_strengthval& slot = ctx.strength_ring[ctx.strength_ring_pos];
      ctx.strength_ring_pos = (ctx.strength_ring_pos + 1u) % VpiSession::Impl::kStrRingSize;
      slot.logic = vpiX;
      slot.s0 = vpiHiZ;
      slot.s1 = vpiHiZ;
      value_p->value.strength = &slot;
      break;
    }
    default:
      break;
  }
}

ir::TimescaleInfo ResolveObjectTimescale(const VpiSession::Impl& ctx, vpiHandle object) noexcept {
  if (const HandleObj* obj = ctx.ResolveHandle(object); obj != nullptr) {
    ScopeId sc = ScopeId::Invalid();
    if (obj->kind == HandleKind::kScope && obj->index < ctx.design.scopes.size()) {
      sc = ScopeId(obj->index);
    } else if ((obj->kind == HandleKind::kSignal || obj->kind == HandleKind::kBitSelect ||
                obj->kind == HandleKind::kStructMember) &&
               obj->index < ctx.design.signals.size()) {
      sc = ctx.design.signals[obj->index].scope;
    } else if (obj->kind == HandleKind::kSignalAlias &&
               obj->index < ctx.design.signal_aliases.size()) {
      sc = ctx.design.signal_aliases[obj->index].scope;
    } else if ((obj->kind == HandleKind::kArray || obj->kind == HandleKind::kArraySlice ||
                obj->kind == HandleKind::kArrayWord) &&
               obj->index < ctx.design.arrays.size()) {
      sc = ctx.design.arrays[obj->index].scope;
    }
    if (sc.IsValid() && sc.Index() < ctx.design.scopes.size() &&
        ctx.design.scopes[sc.Index()].has_timescale) {
      return ctx.design.scopes[sc.Index()].timescale;
    }
  }
  return ctx.design.timescale;
}

}  // namespace

}  // namespace svpp::vpi

extern "C" {

void vpi_get_value(vpiHandle expr, p_vpi_value value_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || expr == nullptr || value_p == nullptr) {
    return;
  }
  const svpp::vpi::HandleObj* obj = ctx->ResolveHandle(expr);
  if (obj == nullptr) {
    return;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_get_value denied by IEEE 1735 IP protection rights");
    svpp::vpi::FillProtectedSentinelValue(*ctx, *obj, value_p);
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
        const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
        const svpp::ArrayId aid(obj->index);
        const svpp::Logic4 lv = ctx->kernel.State()
                                    .ReadArrayElem(aid, obj->sub_index)
                                    .value_or(svpp::Logic4::AllX(arr.elem_width, arr.elem_signed));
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
        const auto fields = sig.StructFields();
        if (obj->sub_index < fields.size()) {
          const svpp::ir::StructFieldInfo& fld = fields[obj->sub_index];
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
    case svpp::vpi::HandleKind::kSignal:
    case svpp::vpi::HandleKind::kSignalAlias: {
      const auto sidx = svpp::vpi::ResolveTargetSignalIdx(*ctx, *obj);
      if (!sidx.has_value()) {
        return;
      }
      const svpp::ir::SimSignal& meta = ctx->design.signals[*sidx];
      const svpp::SignalId sid(*sidx);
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
  const svpp::vpi::HandleObj* obj = ctx->ResolveHandle(object);
  if (obj == nullptr) {
    return nullptr;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_put_value denied by IEEE 1735 IP protection rights");
    return nullptr;
  }
  if (obj->from_collapsed_input_alias) {
    ctx->RecordError(vpiError, "VPI_COLLAPSED_PORT",
                     "vpi_put_value cannot modify a collapsed input port alias; recompile with "
                     "preserve_port_signals enabled");
    return nullptr;
  }
  const auto base_flag = static_cast<PLI_INT32>(static_cast<uint32_t>(flags) & 0x0FFFu);
  const svpp::ir::TimescaleInfo ts = svpp::vpi::ResolveObjectTimescale(*ctx, object);
  const int32_t global_prec_exp = ctx->design.timescale.precision_exp;
  const uint64_t delay = (base_flag == vpiInertialDelay || base_flag == vpiTransportDelay ||
                          base_flag == vpiPureTransportDelay)
                             ? svpp::vpi::ReadVpiTime(time_p, ts, global_prec_exp)
                             : 0u;
  const std::weak_ptr<bool> alive = ctx->alive_token;

  if (obj->kind == svpp::vpi::HandleKind::kArrayWord && obj->index < ctx->design.arrays.size()) {
    const svpp::ir::SimArray& arr = ctx->design.arrays[obj->index];
    const svpp::ArrayId aid(obj->index);
    const uint32_t lin_idx = obj->sub_index;
    if (base_flag == vpiReleaseFlag) {
      return ctx->kernel.ExternalReleaseArrayElem(aid, lin_idx).has_value() ? object : nullptr;
    }
    if (value_p == nullptr) {
      return nullptr;
    }
    const svpp::Logic4 lv =
        svpp::vpi::DecodeVpiValue(value_p, arr.elem_width, arr.elem_signed, false);
    if (base_flag == vpiForceFlag) {
      return ctx->kernel.ExternalForceArrayElem(aid, lin_idx, lv).has_value() ? object : nullptr;
    }
    if (delay > 0u) {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, alive, aid, lin_idx, lv]() {
        const auto guard = alive.lock();
        if (!guard || !*guard) {
          return;
        }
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
    const uint32_t bit_off = obj->sub_index;
    const svpp::ir::SimSignal& meta = ctx->design.signals[obj->index];
    const svpp::vpi::HandleObj obj_snap = *obj;
    if (base_flag == vpiReleaseFlag) {
      ctx->inertial_gen[sid.raw] += 1u;
      if (const auto r = ctx->kernel.ExternalReleaseSlice(sid, bit_off, 1u); !r.has_value()) {
        return nullptr;
      }
      const svpp::Logic4 cur =
          ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(meta.width));
      svpp::Logic4 bit_cur = svpp::Logic4::Zero(1u, false);
      bit_cur.SetBit(0u, cur.Bit(bit_off));
      ctx->FireSignalReason(cbRelease, obj_snap, &cur, &bit_cur);
      return object;
    }
    if (value_p == nullptr) {
      return nullptr;
    }
    const svpp::Logic4 bit_lv = svpp::vpi::DecodeVpiValue(value_p, 1u, false, false);
    const bool is_force = (base_flag == vpiForceFlag);
    auto apply_bit = [ctx, alive, sid, bit_off, bit_lv, is_force, obj_snap]() -> bool {
      const auto guard = alive.lock();
      if (!guard || !*guard) {
        return false;
      }
      const svpp::ir::SimSignal& sm = ctx->design.signals[sid.Index()];
      if (is_force) {
        ctx->inertial_gen[sid.raw] += 1u;
        if (!ctx->kernel.ExternalForceSlice(sid, bit_off, 1u, bit_lv).has_value()) {
          return false;
        }
        const svpp::Logic4 cur =
            ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(sm.width));
        ctx->FireSignalReason(cbForce, obj_snap, &cur, &bit_lv);
        return true;
      }
      svpp::Logic4 cur = ctx->kernel.State().ReadDriven(sid).value_or(svpp::Logic4::AllX(sm.width));
      cur.SetBit(bit_off, bit_lv.Bit(0u));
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
    const auto fields = meta.StructFields();
    if (obj->sub_index >= fields.size()) {
      return nullptr;
    }
    const svpp::SignalId sid(obj->index);
    const svpp::ir::StructFieldInfo& fld = fields[obj->sub_index];
    const svpp::vpi::HandleObj obj_snap = *obj;
    if (base_flag == vpiReleaseFlag) {
      ctx->inertial_gen[sid.raw] += 1u;
      if (const auto r = ctx->kernel.ExternalReleaseSlice(sid, fld.lsb_offset, fld.width);
          !r.has_value()) {
        return nullptr;
      }
      const svpp::Logic4 cur =
          ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(meta.width));
      const svpp::Logic4 fld_cur =
          svpp::vpi::ExtractBitSlice(cur, fld.lsb_offset, fld.width, fld.is_signed);
      ctx->FireSignalReason(cbRelease, obj_snap, &cur, &fld_cur);
      return object;
    }
    if (value_p == nullptr) {
      return nullptr;
    }
    const svpp::Logic4 fld_lv = svpp::vpi::DecodeVpiValue(value_p, fld.width, fld.is_signed, false);
    const bool is_force = (base_flag == vpiForceFlag);
    auto apply_field = [ctx, alive, sid, lsb = fld.lsb_offset, w = fld.width, fld_lv, is_force,
                        obj_snap]() -> bool {
      const auto guard = alive.lock();
      if (!guard || !*guard) {
        return false;
      }
      const svpp::ir::SimSignal& sm = ctx->design.signals[sid.Index()];
      if (is_force) {
        ctx->inertial_gen[sid.raw] += 1u;
        if (!ctx->kernel.ExternalForceSlice(sid, lsb, w, fld_lv).has_value()) {
          return false;
        }
        const svpp::Logic4 cur =
            ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(sm.width));
        ctx->FireSignalReason(cbForce, obj_snap, &cur, &fld_lv);
        return true;
      }
      svpp::Logic4 cur = ctx->kernel.State().ReadDriven(sid).value_or(svpp::Logic4::AllX(sm.width));
      for (uint32_t b = 0; b < w && (lsb + b) < sm.width; ++b) {
        cur.SetBit(lsb + b, fld_lv.Bit(b));
      }
      return ctx->kernel.ExternalDeposit(sid, cur).has_value();
    };
    if (delay > 0u && !is_force) {
      ctx->kernel.ScheduleAfterDelay(delay, [apply_field]() { (void)apply_field(); });
      return object;
    }
    return apply_field() ? object : nullptr;
  }

  if (obj->kind == svpp::vpi::HandleKind::kSignalAlias &&
      obj->index < ctx->design.signal_aliases.size() &&
      ctx->design.signal_aliases[obj->index].is_input_port) {
    ctx->RecordError(vpiError, "VPI_COLLAPSED_PORT",
                     "vpi_put_value on collapsed input port alias is unsafe; compile with "
                     "preserve_port_signals = true (or --vpi)");
    return nullptr;
  }

  const auto target_sidx = svpp::vpi::ResolveTargetSignalIdx(*ctx, *obj);
  if (!target_sidx.has_value()) {
    return nullptr;
  }
  const svpp::SignalId sid(*target_sidx);
  const svpp::ir::SimSignal& meta = ctx->design.signals[*target_sidx];
  svpp::vpi::HandleObj obj_snap = *obj;
  obj_snap.kind = svpp::vpi::HandleKind::kSignal;
  obj_snap.index = *target_sidx;

  if (base_flag == vpiReleaseFlag) {
    ctx->inertial_gen[sid.raw] += 1u;
    if (const auto r = ctx->kernel.ExternalRelease(sid); !r.has_value()) {
      return nullptr;
    }
    const svpp::Logic4 cur =
        ctx->kernel.State().ReadEffective(sid).value_or(svpp::Logic4::AllX(meta.width));
    ctx->FireSignalReason(cbRelease, obj_snap, &cur, &cur);
    return object;
  }
  if (value_p == nullptr) {
    return nullptr;
  }

  if (meta.hvl_kind == svpp::ir::HvlKind::kString && value_p->format == vpiStringVal) {
    const std::string s = (value_p->value.str != nullptr) ? std::string(value_p->value.str) : "";
    if (delay > 0u) {
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, alive, sid, s]() {
        const auto guard = alive.lock();
        if (!guard || !*guard) {
          return;
        }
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
      ctx->kernel.ScheduleAfterDelay(delay, [ctx, alive, sid, lv, gen]() {
        const auto guard = alive.lock();
        if (!guard || !*guard) {
          return;
        }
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
    ctx->kernel.ScheduleAfterDelay(delay, [ctx, alive, sid, lv]() {
      const auto guard = alive.lock();
      if (!guard || !*guard) {
        return;
      }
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
    ctx->FireSignalReason(cbForce, obj_snap, &lv, &lv);
  } else {
    if (const auto d = ctx->kernel.ExternalDeposit(sid, lv); !d.has_value()) {
      return nullptr;
    }
  }
  return object;
}

void vpi_get_time(vpiHandle object, p_vpi_time time_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || time_p == nullptr) {
    return;
  }
  if (time_p->type == vpiSuppressTime) {
    return;
  }
  const uint64_t now = ctx->kernel.CurrentTime();
  if (time_p->type == vpiScaledRealTime) {
    const svpp::ir::TimescaleInfo ts = svpp::vpi::ResolveObjectTimescale(*ctx, object);
    const int exp_diff = ctx->design.timescale.precision_exp - ts.unit_exp;
    time_p->real = static_cast<double>(now) * std::pow(10.0, static_cast<double>(exp_diff));
    time_p->high = 0u;
    time_p->low = 0u;
    return;
  }
  time_p->high = static_cast<PLI_UINT32>(now >> 32u);
  time_p->low = static_cast<PLI_UINT32>(now & 0xFFFF'FFFFu);
  time_p->real = static_cast<double>(now);
}

vpiHandle vpi_register_cb(p_cb_data cb_data_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || cb_data_p == nullptr || cb_data_p->cb_rtn == nullptr) {
    return nullptr;
  }
  const svpp::vpi::HandleObj* wobj = nullptr;
  if (cb_data_p->obj != nullptr) {
    wobj = ctx->ResolveHandle(cb_data_p->obj);
    if (wobj == nullptr) {
      return nullptr;
    }
    if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *wobj)) {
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
  const vpiHandle cb_handle = h->self_handle;

  const PLI_INT32 val_fmt =
      (cb_data_p->value != nullptr)
          ? cb_data_p->value->format
          : ((cb_data_p->reason == cbValueChange) ? vpiBinStrVal : vpiSuppressVal);
  svpp::vpi::RegisteredCb& entry = ctx->callbacks[cb_idx];
  entry.handle = cb_handle;
  entry.reason = cb_data_p->reason;
  entry.rtn = cb_data_p->cb_rtn;
  entry.obj = cb_data_p->obj;
  entry.user_data = cb_data_p->user_data;
  entry.value_format = val_fmt;
  if (wobj != nullptr) {
    entry.has_watch_obj = true;
    if (const auto tsidx = svpp::vpi::ResolveTargetSignalIdx(*ctx, *wobj); tsidx.has_value()) {
      entry.watch_kind = svpp::vpi::HandleKind::kSignal;
      entry.watch_primary = *tsidx;
      entry.watch_secondary = 0u;
    } else {
      entry.watch_kind = wobj->kind;
      entry.watch_primary = wobj->index;
      entry.watch_secondary = wobj->sub_index;
    }
  }

  const svpp::ir::TimescaleInfo ts = svpp::vpi::ResolveObjectTimescale(*ctx, cb_data_p->obj);
  const std::weak_ptr<bool> alive = ctx->alive_token;
  auto make_cb_thunk = [ctx, alive, cb_idx, cb_gen]() {
    return [ctx, alive, cb_idx, cb_gen]() {
      const auto guard = alive.lock();
      if (!guard || !*guard) {
        return;
      }
      ctx->FireOneCallback(cb_idx, cb_gen);
    };
  };

  if (cb_data_p->reason == cbValueChange && wobj != nullptr) {
    if ((entry.watch_kind == svpp::vpi::HandleKind::kSignal ||
         entry.watch_kind == svpp::vpi::HandleKind::kBitSelect ||
         entry.watch_kind == svpp::vpi::HandleKind::kStructMember) &&
        entry.watch_primary < ctx->sig_vc_watchers.size()) {
      ctx->sig_vc_watchers[entry.watch_primary].push_back(cb_idx);
      ++ctx->active_vc_watchers_;
      if (entry.watch_kind == svpp::vpi::HandleKind::kBitSelect ||
          entry.watch_kind == svpp::vpi::HandleKind::kStructMember) {
        if (ctx->last_watched_sig_val.find(entry.watch_primary) ==
            ctx->last_watched_sig_val.end()) {
          const svpp::ir::SimSignal& meta = ctx->design.signals[entry.watch_primary];
          ctx->last_watched_sig_val.emplace(entry.watch_primary,
                                            ctx->kernel.State()
                                                .ReadEffective(svpp::SignalId(entry.watch_primary))
                                                .value_or(svpp::Logic4::AllX(meta.width)));
        }
      }
    } else if (entry.watch_kind == svpp::vpi::HandleKind::kArrayWord &&
               entry.watch_primary < ctx->design.arrays.size()) {
      const uint64_t key = svpp::vpi::MakeArrayWatchKey(entry.watch_primary, entry.watch_secondary);
      ctx->arr_vc_watchers[key].push_back(cb_idx);
      ++ctx->active_vc_watchers_;
    }
  } else if (cb_data_p->reason == cbStartOfSimulation || cb_data_p->reason == cbEndOfSimulation) {
    ctx->lifecycle_cbs.push_back(cb_idx);
  } else if (cb_data_p->reason == cbForce || cb_data_p->reason == cbRelease) {
    ctx->force_release_cbs.push_back(cb_idx);
  } else if (cb_data_p->reason == cbAtStartOfSimTime) {
    std::optional<uint64_t> abs_t;
    if (cb_data_p->time != nullptr && cb_data_p->time->type != vpiSuppressTime) {
      abs_t = svpp::vpi::ReadVpiTime(cb_data_p->time, ts, ctx->design.timescale.precision_exp);
    }
    ctx->kernel.ScheduleAtStartOfSimTime(abs_t, make_cb_thunk());
  } else if (cb_data_p->reason == cbNBASynch) {
    const uint64_t delay =
        svpp::vpi::ReadVpiTime(cb_data_p->time, ts, ctx->design.timescale.precision_exp);
    ctx->kernel.ScheduleNbaSynch(delay, make_cb_thunk());
  } else if (cb_data_p->reason == cbAfterDelay) {
    const uint64_t delay =
        svpp::vpi::ReadVpiTime(cb_data_p->time, ts, ctx->design.timescale.precision_exp);
    ctx->kernel.ScheduleAfterDelay(delay, make_cb_thunk());
  } else if (cb_data_p->reason == cbReadWriteSynch) {
    const uint64_t delay =
        svpp::vpi::ReadVpiTime(cb_data_p->time, ts, ctx->design.timescale.precision_exp);
    if (delay == 0u && ctx->in_read_only_synch) {
      ctx->DeactivateCallback(cb_idx, /*recycle_handle=*/true);
      ctx->RecordError(vpiError, "VPI_RO_SYNCH",
                       "cbReadWriteSynch with delay 0 is illegal during cbReadOnlySynch");
      return nullptr;
    }
    ctx->kernel.ScheduleReadWriteSynchAfterDelay(delay, make_cb_thunk());
  } else if (cb_data_p->reason == cbReadOnlySynch) {
    const uint64_t delay =
        svpp::vpi::ReadVpiTime(cb_data_p->time, ts, ctx->design.timescale.precision_exp);
    ctx->kernel.ScheduleReadOnlySynchAfterDelay(delay, make_cb_thunk());
  } else if (cb_data_p->reason == cbAtEndOfSimTime) {
    std::optional<uint64_t> abs_t;
    if (cb_data_p->time != nullptr && cb_data_p->time->type != vpiSuppressTime) {
      abs_t = svpp::vpi::ReadVpiTime(cb_data_p->time, ts, ctx->design.timescale.precision_exp);
    }
    ctx->kernel.ScheduleAtEndOfSimTime(abs_t, make_cb_thunk());
  } else if (cb_data_p->reason == cbNextSimTime) {
    ctx->kernel.ScheduleNextSimTime(make_cb_thunk());
  }

  return cb_handle;
}

PLI_INT32 vpi_remove_cb(vpiHandle cb_obj) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  const svpp::vpi::HandleObj* obj = (ctx != nullptr) ? ctx->ResolveHandle(cb_obj) : nullptr;
  if (obj == nullptr) {
    return 0;
  }
  if (obj->kind == svpp::vpi::HandleKind::kAssertionCallback) {
    return svpp::vpi::RemoveAssertionCb(*ctx, *obj);
  }
  if (obj->kind != svpp::vpi::HandleKind::kCallback || obj->index >= ctx->callbacks.size() ||
      !ctx->callbacks[obj->index].active || ctx->callbacks[obj->index].generation != obj->sub_index) {
    return 0;
  }
  ctx->DeactivateCallback(obj->index, /*recycle_handle=*/true);
  return 1;
}

PLI_INT32 vpi_control(PLI_INT32 operation, ...) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr) {
    return 1;
  }
  if (svpp::vpi::IsAssertionControlOp(operation)) {
    vpiHandle target = nullptr;
    if (svpp::vpi::IsPerAssertionControlOp(operation)) {
      va_list ap;
      va_start(ap, operation);
      target = va_arg(ap, vpiHandle);
      va_end(ap);
    }
    return svpp::vpi::HandleAssertionControl(*ctx, operation, target);
  }
  if (operation == vpiFinish || operation == vpiStop || operation == 2) {
    ctx->kernel.RequestFinish();
  }
  return 1;
}

PLI_INT32 vpi_free_object(vpiHandle object) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  const svpp::vpi::HandleObj* obj = (ctx != nullptr) ? ctx->ResolveHandle(object) : nullptr;
  if (obj == nullptr) {
    return 0;
  }
  if (obj->kind == svpp::vpi::HandleKind::kAssertionCallback &&
      svpp::vpi::IsAssertionCbActive(*ctx, *obj)) {
    return 1;
  }
  if (obj->kind == svpp::vpi::HandleKind::kCallback && obj->index < ctx->callbacks.size() &&
      ctx->callbacks[obj->index].active && ctx->callbacks[obj->index].generation == obj->sub_index) {
    return 1;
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
