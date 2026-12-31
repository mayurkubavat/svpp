/// @file kernel_rnm.cpp
/// @brief IEEE 1800-2023 §6.6.7 / §20.5 / §20.8 / §20.15 real-number modeling (RNM), user nettypes,
/// and math/distribution functions.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <numbers>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

constexpr double kPi = std::numbers::pi;

/// IEEE 1800-2023 §20.15 deterministic LCG uniform helper advancing `seed` in-place.
/// Returns a uniform double in `(0, 1)`.
double NextDistUniform01(int32_t& seed) noexcept {
  // Park-Miller / IEEE 1364 Annex D compatible 32-bit LCG stepped into (0, 1).
  auto s = static_cast<uint32_t>(seed);
  if (s == 0u) {
    s = 1u;
  }
  s = s * 1103515245u + 12345u;
  seed = static_cast<int32_t>(s);
  const uint32_t u = (s >> 1u) & 0x7FFF'FFFFu;
  return (static_cast<double>(u) + 0.5) / 2147483648.0;
}

double NextStandardNormal(int32_t& seed) noexcept {
  const double u1 = std::max(1e-15, NextDistUniform01(seed));
  const double u2 = NextDistUniform01(seed);
  return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * u2);
}

double NextGamma(int32_t& seed, double shape) noexcept {
  if (shape <= 0.0) {
    return 0.0;
  }
  if (shape < 1.0) {
    const double u = std::max(1e-15, NextDistUniform01(seed));
    return NextGamma(seed, shape + 1.0) * std::pow(u, 1.0 / shape);
  }
  const double d = shape - (1.0 / 3.0);
  const double c = 1.0 / std::sqrt(9.0 * d);
  for (int iter = 0; iter < 128; ++iter) {
    const double x = NextStandardNormal(seed);
    const double v = 1.0 + c * x;
    if (v <= 0.0) {
      continue;
    }
    const double v3 = v * v * v;
    const double u = NextDistUniform01(seed);
    if (u < 1.0 - 0.0331 * x * x * x * x) {
      return d * v3;
    }
    if (std::log(u) < 0.5 * x * x + d * (1.0 - v3 + std::log(v3))) {
      return d * v3;
    }
  }
  return shape;
}

}  // namespace

void Kernel::Impl::CoerceAssignRhs(const ir::SimDesign& design, const ir::IrLvalue& lv,
                                   EvalVal& rhs) const {
  if (rhs.is_string) {
    return;
  }
  bool dst_is_real = lv.is_real;
  bool dst_is_shortreal = false;
  if (!dst_is_real) {
    if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target);
        sl != nullptr && !sl->slice.has_value() && sl->signal.IsValid() &&
        sl->signal.Index() < design.signals.size()) {
      const ir::SimSignal& meta = design.signals[sl->signal.Index()];
      dst_is_real = meta.is_real;
      dst_is_shortreal = meta.is_shortreal;
    } else if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target);
               ll != nullptr && !ll->slice.has_value() && current_local_metas_ != nullptr &&
               ll->slot < current_local_metas_->size()) {
      dst_is_real = (*current_local_metas_)[ll->slot].is_real;
    } else if (const auto* of = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target);
               of != nullptr && of->obj_expr != nullptr) {
      ObjectId oid = ObjectId::Invalid();
      if (std::holds_alternative<ir::ThisIrExpr>(of->obj_expr->node)) {
        oid = current_this_;
      } else if (const auto* olr = std::get_if<ir::LocalReadExpr>(&of->obj_expr->node);
                 olr != nullptr && caller_locals_for_calls_ != nullptr &&
                 olr->slot < caller_locals_for_calls_->size()) {
        oid = ObjectId(
            static_cast<uint32_t>((*caller_locals_for_calls_)[olr->slot].ToU64().value_or(0)));
      }
      if (oid.IsValid()) {
        if (const auto* obj = hvl_heap.GetObject(oid);
            obj != nullptr && obj->class_id.Index() < design.classes.size()) {
          const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
          if (const auto fit = cdef.field_index.find(of->field_name);
              fit != cdef.field_index.end()) {
            dst_is_real = cdef.fields[fit->second].is_real;
          } else if (const auto sfit = cdef.static_fields.find(of->field_name);
                     sfit != cdef.static_fields.end()) {
            dst_is_real = design.signals[sfit->second.Index()].is_real;
          }
        }
      }
    }
  }
  if (dst_is_real) {
    double d = EvalValAsDouble(rhs);
    if (dst_is_shortreal) {
      d = static_cast<double>(static_cast<float>(d));
    }
    rhs.is_real = true;
    rhs.real_val = d;
    rhs.logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(d), false);
    return;
  }
  if (rhs.is_real && lv.hvl_kind == ir::HvlKind::kNone && lv.width <= 64u) {
    const int64_t iv = detail::SafeDoubleToI64(rhs.real_val);
    rhs.is_real = false;
    rhs.logic = Logic4::FromI64(std::max<uint32_t>(1u, lv.width), iv, lv.is_signed);
  }
}

Kernel::Impl::EvalVal Kernel::Impl::EvalRnmSysFunc(const ir::SimDesign& design,
                                                   const StateBuffer& state,
                                                   const ir::SysFuncIrExpr& node,
                                                   const std::vector<Logic4>& locals, uint64_t now,
                                                   uint32_t rec_depth) {
  auto make_real = [](double v) -> EvalVal {
    return EvalVal{
        .is_string = false,
        .is_real = true,
        .real_val = v,
        .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(v), false),
    };
  };
  auto eval_arg = [&](size_t idx) -> EvalVal {
    if (idx >= node.args.size() || node.args[idx] == nullptr) {
      return EvalVal{};
    }
    return EvalExpr(design, state, *node.args[idx], locals, now, rec_depth + 1);
  };

  switch (node.kind) {
    case ir::SysFuncKind::kRealtime:
      return make_real(ScaleTimeToScopeReal(design, now));
    case ir::SysFuncKind::kItor:
      return make_real(EvalValAsDouble(eval_arg(0)));
    case ir::SysFuncKind::kRtoi: {
      const double dv = EvalValAsDouble(eval_arg(0));
      int64_t iv = 0;
      if (std::isfinite(dv) && dv >= -9.0e18 && dv <= 9.0e18) {
        iv = static_cast<int64_t>(dv);
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, iv, true)};
    }
    case ir::SysFuncKind::kRealToBits: {
      const double dv = EvalValAsDouble(eval_arg(0));
      return EvalVal{.is_string = false,
                     .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false)};
    }
    case ir::SysFuncKind::kBitsToReal: {
      const uint64_t bits = eval_arg(0).logic.Resize(64, false).ToU64().value_or(0);
      return make_real(std::bit_cast<double>(bits));
    }
    case ir::SysFuncKind::kShortRealToBits: {
      const auto fv = static_cast<float>(EvalValAsDouble(eval_arg(0)));
      return EvalVal{.is_string = false,
                     .logic = Logic4::FromU64(32, std::bit_cast<uint32_t>(fv), false)};
    }
    case ir::SysFuncKind::kBitsToShortReal: {
      const auto bits =
          static_cast<uint32_t>(eval_arg(0).logic.Resize(32, false).ToU64().value_or(0));
      return make_real(static_cast<double>(std::bit_cast<float>(bits)));
    }
    case ir::SysFuncKind::kSin:
      return make_real(std::sin(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kCos:
      return make_real(std::cos(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kTan:
      return make_real(std::tan(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kAsin:
      return make_real(std::asin(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kAcos:
      return make_real(std::acos(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kAtan:
      return make_real(std::atan(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kAtan2:
      return make_real(std::atan2(EvalValAsDouble(eval_arg(0)), EvalValAsDouble(eval_arg(1))));
    case ir::SysFuncKind::kSinh:
      return make_real(std::sinh(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kCosh:
      return make_real(std::cosh(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kTanh:
      return make_real(std::tanh(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kAsinh:
      return make_real(std::asinh(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kAcosh:
      return make_real(std::acosh(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kAtanh:
      return make_real(std::atanh(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kExp:
      return make_real(std::exp(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kLn:
      return make_real(std::log(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kLog10:
      return make_real(std::log10(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kSqrt:
      return make_real(std::sqrt(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kPow:
      return make_real(std::pow(EvalValAsDouble(eval_arg(0)), EvalValAsDouble(eval_arg(1))));
    case ir::SysFuncKind::kFloor:
      return make_real(std::floor(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kCeil:
      return make_real(std::ceil(EvalValAsDouble(eval_arg(0))));
    case ir::SysFuncKind::kHypot:
      return make_real(std::hypot(EvalValAsDouble(eval_arg(0)), EvalValAsDouble(eval_arg(1))));
    case ir::SysFuncKind::kDistUniform:
    case ir::SysFuncKind::kDistNormal:
    case ir::SysFuncKind::kDistExponential:
    case ir::SysFuncKind::kDistPoisson:
    case ir::SysFuncKind::kDistChiSquare:
    case ir::SysFuncKind::kDistT:
    case ir::SysFuncKind::kDistErlang: {
      // IEEE 1800-2023 §20.15: arg0 is inout int seed; returns int sample.
      auto seed = static_cast<int32_t>(eval_arg(0).logic.Resize(32, true).ToU64().value_or(1));
      int64_t sample = 0;
      if (node.kind == ir::SysFuncKind::kDistUniform) {
        const double start = EvalValAsDouble(eval_arg(1));
        const double end = EvalValAsDouble(eval_arg(2));
        const double lo = std::min(start, end);
        const double hi = std::max(start, end);
        sample = static_cast<int64_t>(std::floor(lo + NextDistUniform01(seed) * (hi - lo + 1.0)));
        sample = std::clamp<int64_t>(sample, static_cast<int64_t>(lo), static_cast<int64_t>(hi));
      } else if (node.kind == ir::SysFuncKind::kDistNormal) {
        const double mean = EvalValAsDouble(eval_arg(1));
        const double stddev = std::max(0.0, EvalValAsDouble(eval_arg(2)));
        sample = detail::SafeDoubleToI64(mean + stddev * NextStandardNormal(seed));
      } else if (node.kind == ir::SysFuncKind::kDistExponential) {
        const double mean = std::max(1e-12, EvalValAsDouble(eval_arg(1)));
        const double u = std::max(1e-15, NextDistUniform01(seed));
        sample = detail::SafeDoubleToI64(-mean * std::log(u));
      } else if (node.kind == ir::SysFuncKind::kDistPoisson) {
        const double mean = std::max(0.0, EvalValAsDouble(eval_arg(1)));
        if (mean <= 30.0) {
          const double lim = std::exp(-mean);
          double prod = 1.0;
          int64_t k = 0;
          do {
            ++k;
            prod *= NextDistUniform01(seed);
          } while (prod > lim && k < 10000);
          sample = k - 1;
        } else {
          sample = std::max<int64_t>(
              0, detail::SafeDoubleToI64(mean + std::sqrt(mean) * NextStandardNormal(seed)));
        }
      } else if (node.kind == ir::SysFuncKind::kDistChiSquare) {
        const double dof = std::max(1.0, EvalValAsDouble(eval_arg(1)));
        sample = detail::SafeDoubleToI64(2.0 * NextGamma(seed, dof * 0.5));
      } else if (node.kind == ir::SysFuncKind::kDistT) {
        const double dof = std::max(1.0, EvalValAsDouble(eval_arg(1)));
        const double z = NextStandardNormal(seed);
        const double v = std::max(1e-12, 2.0 * NextGamma(seed, dof * 0.5));
        sample = detail::SafeDoubleToI64(z / std::sqrt(v / dof));
      } else if (node.kind == ir::SysFuncKind::kDistErlang) {
        const double k_stage = std::max(1.0, EvalValAsDouble(eval_arg(1)));
        const double mean = std::max(0.0, EvalValAsDouble(eval_arg(2)));
        sample = detail::SafeDoubleToI64((mean / k_stage) * NextGamma(seed, k_stage));
      }
      // Write updated seed back to inout arg0.
      if (!node.arg_lvals.empty() && mut_state_for_calls_ != nullptr) {
        if (const std::optional<ir::IrLvalue>& seed_lv = node.arg_lvals[0]; seed_lv.has_value()) {
          std::vector<Logic4> fallback_locs = locals;
          std::vector<Logic4>& target_locs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
          CommitBlockingLvalue(design, *mut_state_for_calls_, *seed_lv,
                               Logic4::FromI64(32, seed, true), target_locs, now, current_proc_);
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, sample, true)};
    }
    default:
      return EvalVal{};
  }
}

Logic4 Kernel::Impl::ResolveUserNettype(const ir::SimDesign& design, StateBuffer& state,
                                        const ir::SimNet& net,
                                        const std::vector<Logic4>& driver_vals, uint64_t now) {
  const bool net_signed = (net.signal.IsValid() && net.signal.Index() < design.signals.size())
                              ? design.signals[net.signal.Index()].is_signed
                              : false;
  if (!net.resolution_fn.has_value() || *net.resolution_fn >= design.subprograms.size()) {
    return driver_vals.empty() ? Logic4::Zero(net.width, net_signed)
                               : driver_vals.back().Resize(net.width, net_signed);
  }
  // Allocate a temporary dynamic array `T drivers[]` populated with all driver values.
  const uint32_t dh = hvl_heap.AllocDynArray(net.width, net_signed, false, 0u, true);
  if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
    const uint64_t old_bytes = da->ElemBytes();
    da->Reserve(driver_vals.size());
    for (const Logic4& dv : driver_vals) {
      da->PushBack(HvlValue::FromLogic(dv.Resize(net.width, net_signed)));
    }
    if (!hvl_heap.AdjustSlotBytes(old_bytes, da->ElemBytes())) {
      ReportHeapLimitIfExceeded();
    }
  }
  ir::FuncCallIrExpr call;
  call.subprogram_id = *net.resolution_fn;
  call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::FromU64(64, dh, false)},
      .loc = SourceLoc::Unknown(),
  }));

  StateBuffer* saved_mut = mut_state_for_calls_;
  mut_state_for_calls_ = &state;
  const std::vector<Logic4> empty_locals;
  const EvalVal res = EvalPureOrMutatingFunc(design, state, call, empty_locals, now, 0);
  mut_state_for_calls_ = saved_mut;

  if (net.is_real) {
    const double rv = EvalValAsDouble(res);
    return Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false);
  }
  return res.logic.Resize(net.width, net_signed);
}

std::string Kernel::Impl::FormatRealDisplay(double val, char spec, bool has_width,
                                            uint32_t field_width, bool has_prec, uint32_t prec) {
  const uint32_t w = has_width ? std::min<uint32_t>(field_width, 256u) : 0u;
  const uint32_t p = has_prec ? std::min<uint32_t>(prec, 32u) : 6u;
  if (spec == 'f') {
    return (w > 0u) ? fmt::format("{:{}.{}f}", val, w, p) : fmt::format("{:.{}f}", val, p);
  }
  if (spec == 'e') {
    return (w > 0u) ? fmt::format("{:{}.{}e}", val, w, p) : fmt::format("{:.{}e}", val, p);
  }
  if (has_prec) {
    return (w > 0u) ? fmt::format("{:{}.{}g}", val, w, p) : fmt::format("{:.{}g}", val, p);
  }
  return (w > 0u) ? fmt::format("{:{}g}", val, w) : fmt::format("{:g}", val);
}

}  // namespace svpp::sim
