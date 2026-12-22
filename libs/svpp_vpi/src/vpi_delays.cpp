// =============================================================================
// libs/svpp_vpi/src/vpi_delays.cpp — IEEE 1800-2023 §38.17 / §38.28 VPI Delay
// Reflection (`vpi_get_delays` / `vpi_put_delays`) & Timing Objects
// =============================================================================
//
// @file vpi_delays.cpp
// @brief Implements VPI delay and strength reflection across `vpiModPath`,
//        `vpiTchk`, `vpiNet`/`vpiPort`, and `vpiPrimitive` handles.
//
// Invariants:
//   - `WriteDelayTimeEntry()` clamps negative or non-finite tick values to `0`
//     (and saturates huge values at `UINT64_MAX`) to prevent unsigned underflow.
//   - IP protection is enforced via `IsHandleVpiAllowed(*ctx, *obj)`.
// =============================================================================

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

[[nodiscard]] double ReadDelayTimeEntry(const s_vpi_time& t, PLI_INT32 time_type) noexcept {
  if (time_type == vpiScaledRealTime) {
    return t.real;
  }
  const uint64_t u = (static_cast<uint64_t>(t.high) << 32u) | static_cast<uint64_t>(t.low);
  return static_cast<double>(u);
}

void WriteDelayTimeEntry(double ticks_val, PLI_INT32 time_type, s_vpi_time& out) noexcept {
  out.type = time_type;
  if (time_type == vpiScaledRealTime) {
    out.real = ticks_val;
    out.high = 0u;
    out.low = 0u;
    return;
  }
  uint64_t bits = 0u;
  if (std::isfinite(ticks_val) && ticks_val > 0.0) {
    const double rounded = std::round(ticks_val);
    constexpr double kMaxRepresentableU64 = 18446744073709549568.0;
    if (rounded >= kMaxRepresentableU64) {
      bits = std::numeric_limits<uint64_t>::max();
    } else {
      bits = static_cast<uint64_t>(rounded);
    }
  }
  out.high = static_cast<PLI_UINT32>(bits >> 32u);
  out.low = static_cast<PLI_UINT32>(bits & 0xFFFF'FFFFu);
  out.real = (std::isfinite(ticks_val) && ticks_val > 0.0) ? ticks_val : 0.0;
}

[[nodiscard]] PLI_INT32 TimingCheckKindToVpi(ir::TimingCheckKind k) noexcept {
  switch (k) {
    case ir::TimingCheckKind::kSetup:
      return vpiSetup;
    case ir::TimingCheckKind::kHold:
      return vpiHold;
    case ir::TimingCheckKind::kPeriod:
      return vpiPeriod;
    case ir::TimingCheckKind::kWidth:
      return vpiWidth;
    case ir::TimingCheckKind::kSkew:
      return vpiSkew;
    case ir::TimingCheckKind::kRecovery:
      return vpiRecovery;
    case ir::TimingCheckKind::kNoChange:
      return vpiNoChange;
    case ir::TimingCheckKind::kSetupHold:
      return vpiSetupHold;
    case ir::TimingCheckKind::kFullSkew:
      return vpiFullskew;
    case ir::TimingCheckKind::kRecRem:
      return vpiRecrem;
    case ir::TimingCheckKind::kRemoval:
      return vpiRemoval;
    case ir::TimingCheckKind::kTimeSkew:
      return vpiTimeskew;
  }
  return vpiUndefined;
}

void FillDelayArrayFromTuple(const ir::DelayTuple& tup, double scale, ir::MtmCorner corner,
                             p_vpi_delay delay_p) noexcept {
  const PLI_INT32 n = delay_p->no_of_delays;
  if (n <= 0 || delay_p->da == nullptr) {
    return;
  }
  auto triplet_at = [&](PLI_INT32 i) -> ir::DelayTriplet {
    if (tup.Empty()) {
      return ir::DelayTriplet::Single(0.0);
    }
    const size_t idx = std::min(static_cast<size_t>(i), tup.values.size() - 1u);
    return tup.values[idx];
  };
  for (PLI_INT32 i = 0; i < n; ++i) {
    const ir::DelayTriplet tri = triplet_at(i);
    if (delay_p->mtm_flag != 0) {
      WriteDelayTimeEntry(tri.Select(ir::MtmCorner::kMin) * scale, delay_p->time_type,
                          delay_p->da[static_cast<size_t>(i) * 3u + 0u]);
      WriteDelayTimeEntry(tri.Select(ir::MtmCorner::kTyp) * scale, delay_p->time_type,
                          delay_p->da[static_cast<size_t>(i) * 3u + 1u]);
      WriteDelayTimeEntry(tri.Select(ir::MtmCorner::kMax) * scale, delay_p->time_type,
                          delay_p->da[static_cast<size_t>(i) * 3u + 2u]);
    } else {
      WriteDelayTimeEntry(tri.Select(corner) * scale, delay_p->time_type,
                          delay_p->da[static_cast<size_t>(i)]);
    }
  }
}

[[nodiscard]] ir::DelayTuple ReadTupleFromDelayArray(p_vpi_delay delay_p) {
  ir::DelayTuple tup;
  const PLI_INT32 n = delay_p->no_of_delays;
  if (n <= 0 || delay_p->da == nullptr) {
    return tup;
  }
  tup.values.reserve(static_cast<size_t>(n));
  for (PLI_INT32 i = 0; i < n; ++i) {
    if (delay_p->mtm_flag != 0) {
      const double vmin =
          ReadDelayTimeEntry(delay_p->da[static_cast<size_t>(i) * 3u + 0u], delay_p->time_type);
      const double vtyp =
          ReadDelayTimeEntry(delay_p->da[static_cast<size_t>(i) * 3u + 1u], delay_p->time_type);
      const double vmax =
          ReadDelayTimeEntry(delay_p->da[static_cast<size_t>(i) * 3u + 2u], delay_p->time_type);
      tup.values.push_back(ir::DelayTriplet{.min_val = vmin, .typ_val = vtyp, .max_val = vmax});
    } else {
      const double v = ReadDelayTimeEntry(delay_p->da[static_cast<size_t>(i)], delay_p->time_type);
      tup.values.push_back(ir::DelayTriplet::Single(v));
    }
  }
  return tup;
}

[[nodiscard]] PLI_INT32 StrengthLevelToVpiMask(uint8_t level) noexcept {
  switch (level) {
    case 7u:
      return vpiSupplyDrive;
    case 6u:
      return vpiStrongDrive;
    case 5u:
      return vpiPullDrive;
    case 4u:
      return vpiLargeCharge;
    case 3u:
      return vpiWeakDrive;
    case 2u:
      return vpiMediumCharge;
    case 1u:
      return vpiSmallCharge;
    default:
      return vpiHiZ;
  }
}

}  // namespace

void CollectDelayIterItems(VpiSession::Impl& ctx, PLI_INT32 type, ScopeId scope_id,
                           std::vector<vpiHandle>& items) {
  if (!IsScopeHierarchyVpiAllowed(ctx.design, scope_id, /*include_self=*/true)) {
    return;
  }
  if (type == vpiModPath) {
    const sim::GlsTimingEngine* gls = ctx.kernel.MutableGlsTiming();
    if (gls == nullptr) {
      return;
    }
    const size_t n = gls->SpecifyPathCount();
    for (size_t i = 0; i < n; ++i) {
      if (const auto view = gls->GetSpecifyPathDelay(i);
          view.has_value() && view->scope == scope_id) {
        HandleObj* h = ctx.AllocTransient(HandleKind::kModPath);
        h->index = static_cast<uint32_t>(i);
        items.push_back(h->self_handle);
      }
    }
  } else if (type == vpiTchk) {
    const sim::GlsTimingEngine* gls = ctx.kernel.MutableGlsTiming();
    if (gls == nullptr) {
      return;
    }
    const size_t n = gls->TimingCheckCount();
    for (size_t i = 0; i < n; ++i) {
      if (const auto view = gls->GetTimingCheckLimits(i);
          view.has_value() && view->scope == scope_id) {
        HandleObj* h = ctx.AllocTransient(HandleKind::kTchk);
        h->index = static_cast<uint32_t>(i);
        items.push_back(h->self_handle);
      }
    }
  } else if (type == vpiPrimitive) {
    const size_t n = ctx.kernel.GateSwitchPrimitiveCount();
    for (size_t i = 0; i < n; ++i) {
      ScopeId ps = ScopeId::Invalid();
      if (ctx.kernel.GetGateSwitchPrimitiveDelay(i, &ps, nullptr).has_value() && ps == scope_id) {
        HandleObj* h = ctx.AllocTransient(HandleKind::kPrimitive);
        h->index = static_cast<uint32_t>(i);
        items.push_back(h->self_handle);
      }
    }
  }
}

std::optional<PLI_INT32> GetDelayObjIntProp(VpiSession::Impl& ctx, const HandleObj& obj,
                                            PLI_INT32 property) {
  if (obj.kind == HandleKind::kModPath) {
    if (property == vpiType) {
      return vpiModPath;
    }
    return 0;
  }
  if (obj.kind == HandleKind::kTchk) {
    if (property == vpiType) {
      return vpiTchk;
    }
    if (property == vpiTchkType) {
      const sim::GlsTimingEngine* gls = ctx.kernel.MutableGlsTiming();
      if (gls != nullptr) {
        if (const auto view = gls->GetTimingCheckLimits(obj.index); view.has_value()) {
          return TimingCheckKindToVpi(view->kind);
        }
      }
      return vpiUndefined;
    }
    return 0;
  }
  if (obj.kind == HandleKind::kPrimitive) {
    if (property == vpiType) {
      return vpiPrimitive;
    }
    return 0;
  }
  return std::nullopt;
}

std::optional<PLI_BYTE8*> GetDelayObjStrProp(VpiSession::Impl& ctx, const HandleObj& obj,
                                             PLI_INT32 property) {
  if (obj.kind == HandleKind::kModPath) {
    if (property == vpiType) {
      return ctx.InternStr("vpiModPath");
    }
    const sim::GlsTimingEngine* gls = ctx.kernel.MutableGlsTiming();
    if (gls != nullptr) {
      if (const auto view = gls->GetSpecifyPathDelay(obj.index); view.has_value()) {
        const std::string label = view->src_port + "=>" + view->dst_port;
        if (property == vpiName) {
          return ctx.InternStr(label);
        }
        if (property == vpiFullName && view->scope.IsValid() &&
            view->scope.Index() < ctx.design.scopes.size()) {
          return ctx.InternStr(ctx.design.scopes[view->scope.Index()].full_path + "." + label);
        }
      }
    }
    return ctx.InternStr("");
  }
  if (obj.kind == HandleKind::kTchk) {
    if (property == vpiType) {
      return ctx.InternStr("vpiTchk");
    }
    const sim::GlsTimingEngine* gls = ctx.kernel.MutableGlsTiming();
    if (gls != nullptr) {
      if (const auto view = gls->GetTimingCheckLimits(obj.index); view.has_value()) {
        const std::string label(ir::TimingCheckKindName(view->kind));
        if (property == vpiName) {
          return ctx.InternStr(label);
        }
        if (property == vpiFullName && view->scope.IsValid() &&
            view->scope.Index() < ctx.design.scopes.size()) {
          return ctx.InternStr(ctx.design.scopes[view->scope.Index()].full_path + "." + label);
        }
      }
    }
    return ctx.InternStr("");
  }
  if (obj.kind == HandleKind::kPrimitive) {
    if (property == vpiType) {
      return ctx.InternStr("vpiPrimitive");
    }
    ScopeId ps = ScopeId::Invalid();
    std::string pname;
    if (ctx.kernel.GetGateSwitchPrimitiveDelay(obj.index, &ps, &pname).has_value()) {
      if (property == vpiName) {
        return ctx.InternStr(pname);
      }
      if (property == vpiFullName && ps.IsValid() && ps.Index() < ctx.design.scopes.size()) {
        return ctx.InternStr(ctx.design.scopes[ps.Index()].full_path + "." + pname);
      }
    }
    return ctx.InternStr("");
  }
  return std::nullopt;
}

bool TryFillSignalStrengthVal(VpiSession::Impl& ctx, SignalId sig, uint32_t bit,
                              p_vpi_value value_p) {
  if (value_p == nullptr || value_p->format != vpiStrengthVal) {
    return false;
  }
  const auto sb_opt = ctx.kernel.GetSignalBitStrength(sig, bit);
  ir::StrengthBit sb = ir::StrengthBit::HighZ();
  if (sb_opt.has_value()) {
    sb = *sb_opt;
  } else {
    const auto lv = ctx.kernel.State().ReadEffective(sig);
    const Bit4 b = (lv.has_value() && bit < lv->Width()) ? lv->Bit(bit) : Bit4::kX;
    sb = ir::StrengthBit::FromBit(b, ir::DriveStrengthPair{});
  }
  s_vpi_strengthval& slot = ctx.strength_ring[ctx.strength_ring_pos];
  ctx.strength_ring_pos = (ctx.strength_ring_pos + 1u) % VpiSession::Impl::kStrRingSize;
  switch (sb.val) {
    case Bit4::kZero:
      slot.logic = vpi0;
      break;
    case Bit4::kOne:
      slot.logic = vpi1;
      break;
    case Bit4::kZ:
      slot.logic = vpiZ;
      break;
    case Bit4::kX:
      slot.logic = vpiX;
      break;
  }
  slot.s0 = StrengthLevelToVpiMask(sb.s0);
  slot.s1 = StrengthLevelToVpiMask(sb.s1);
  value_p->value.strength = &slot;
  return true;
}

}  // namespace svpp::vpi

extern "C" {

void vpi_get_delays(vpiHandle object, p_vpi_delay delay_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr || delay_p == nullptr || delay_p->da == nullptr ||
      delay_p->no_of_delays <= 0) {
    return;
  }
  const svpp::vpi::HandleObj* obj = ctx->ResolveHandle(object);
  if (obj == nullptr) {
    return;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_get_delays denied by IEEE 1735 IP protection rights");
    return;
  }

  svpp::sim::GlsTimingEngine* gls = ctx->kernel.MutableGlsTiming();
  const svpp::ir::MtmCorner corner =
      (gls != nullptr) ? gls->EffectiveCorner() : svpp::ir::MtmCorner::kTyp;

  switch (obj->kind) {
    case svpp::vpi::HandleKind::kModPath: {
      if (gls == nullptr) {
        return;
      }
      const auto view = gls->GetSpecifyPathDelay(obj->index);
      if (!view.has_value()) {
        return;
      }
      if (delay_p->pulsere_flag != 0) {
        svpp::ir::DelayTuple pulse_tup;
        pulse_tup.values.push_back(view->has_pathpulse ? view->pulse_reject
                                                       : svpp::ir::DelayTriplet::Single(0.0));
        pulse_tup.values.push_back(view->has_pathpulse ? view->pulse_error
                                                       : svpp::ir::DelayTriplet::Single(0.0));
        svpp::vpi::FillDelayArrayFromTuple(pulse_tup, view->pulse_scale, corner, delay_p);
      } else {
        svpp::vpi::FillDelayArrayFromTuple(view->delays, view->delay_scale, corner, delay_p);
      }
      return;
    }
    case svpp::vpi::HandleKind::kTchk: {
      if (gls == nullptr) {
        return;
      }
      const auto view = gls->GetTimingCheckLimits(obj->index);
      if (!view.has_value()) {
        return;
      }
      svpp::ir::DelayTuple lims;
      lims.values.push_back(view->limit1);
      if (delay_p->no_of_delays >= 2) {
        lims.values.push_back(view->limit2);
      }
      svpp::vpi::FillDelayArrayFromTuple(lims, view->scale, corner, delay_p);
      return;
    }
    case svpp::vpi::HandleKind::kSignal: {
      if (obj->index >= ctx->design.signals.size()) {
        return;
      }
      const svpp::SignalId sid(obj->index);
      if (gls != nullptr) {
        if (const auto pd = gls->GetSignalPortDelay(sid); pd.has_value()) {
          svpp::vpi::FillDelayArrayFromTuple(pd->first, pd->second, corner, delay_p);
          return;
        }
      }
      if (const auto nd = ctx->kernel.GetGateSwitchNetDelay(sid); nd.has_value()) {
        svpp::vpi::FillDelayArrayFromTuple(nd->first, nd->second, corner, delay_p);
        return;
      }
      svpp::vpi::FillDelayArrayFromTuple(svpp::ir::DelayTuple{}, 1.0, corner, delay_p);
      return;
    }
    case svpp::vpi::HandleKind::kPrimitive: {
      if (const auto pd = ctx->kernel.GetGateSwitchPrimitiveDelay(obj->index); pd.has_value()) {
        svpp::vpi::FillDelayArrayFromTuple(pd->first, pd->second, corner, delay_p);
      } else {
        svpp::vpi::FillDelayArrayFromTuple(svpp::ir::DelayTuple{}, 1.0, corner, delay_p);
      }
      return;
    }
    default:
      return;
  }
}

void vpi_put_delays(vpiHandle object, p_vpi_delay delay_p) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || object == nullptr || delay_p == nullptr || delay_p->da == nullptr ||
      delay_p->no_of_delays <= 0) {
    return;
  }
  const svpp::vpi::HandleObj* obj = ctx->ResolveHandle(object);
  if (obj == nullptr) {
    return;
  }
  if (!svpp::vpi::IsHandleVpiAllowed(*ctx, *obj)) {
    ctx->RecordError(vpiError, "VPI_IP_PROTECTED",
                     "vpi_put_delays denied by IEEE 1735 IP protection rights");
    return;
  }

  const svpp::ir::DelayTuple tup = svpp::vpi::ReadTupleFromDelayArray(delay_p);
  const bool append = (delay_p->append_flag != 0);
  svpp::sim::GlsTimingEngine* gls = ctx->kernel.MutableGlsTiming();

  switch (obj->kind) {
    case svpp::vpi::HandleKind::kModPath: {
      if (gls == nullptr) {
        return;
      }
      if (delay_p->pulsere_flag != 0 && !tup.Empty()) {
        const svpp::ir::DelayTriplet rej = tup.values[0];
        const svpp::ir::DelayTriplet err = (tup.values.size() >= 2u) ? tup.values[1] : rej;
        (void)gls->PutSpecifyPathDelay(obj->index, tup, 1.0, append, /*pulse_re=*/true, &rej, &err);
      } else {
        (void)gls->PutSpecifyPathDelay(obj->index, tup, 1.0, append, /*pulse_re=*/false);
      }
      return;
    }
    case svpp::vpi::HandleKind::kTchk: {
      if (gls == nullptr || tup.Empty()) {
        return;
      }
      std::optional<svpp::ir::DelayTriplet> lim2;
      if (tup.values.size() >= 2u) {
        lim2 = tup.values[1];
      }
      (void)gls->PutTimingCheckLimits(obj->index, tup.values[0], lim2, 1.0, append);
      return;
    }
    case svpp::vpi::HandleKind::kSignal: {
      if (obj->index >= ctx->design.signals.size()) {
        return;
      }
      const svpp::SignalId sid(obj->index);
      if (gls != nullptr && gls->GetSignalPortDelay(sid).has_value()) {
        gls->PutSignalPortDelay(sid, tup, 1.0, append);
      } else if (ctx->kernel.GetGateSwitchNetDelay(sid).has_value()) {
        (void)ctx->kernel.PutGateSwitchNetDelay(sid, tup, 1.0, append);
      } else if (gls != nullptr) {
        gls->PutSignalPortDelay(sid, tup, 1.0, append);
      }
      return;
    }
    case svpp::vpi::HandleKind::kPrimitive: {
      (void)ctx->kernel.PutGateSwitchPrimitiveDelay(obj->index, tup, 1.0, append);
      return;
    }
    default:
      return;
  }
}

}  // extern "C"
