#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::optional<ir::SysFuncKind> Lowerer::TryClassifyRnmSysFunc(std::string_view name) noexcept {
  if (name == "$realtime")
    return ir::SysFuncKind::kRealtime;
  if (name == "$itor")
    return ir::SysFuncKind::kItor;
  if (name == "$rtoi")
    return ir::SysFuncKind::kRtoi;
  if (name == "$realtobits")
    return ir::SysFuncKind::kRealToBits;
  if (name == "$bitstoreal")
    return ir::SysFuncKind::kBitsToReal;
  if (name == "$shortrealtobits")
    return ir::SysFuncKind::kShortRealToBits;
  if (name == "$bitstoshortreal")
    return ir::SysFuncKind::kBitsToShortReal;
  if (name == "$sin")
    return ir::SysFuncKind::kSin;
  if (name == "$cos")
    return ir::SysFuncKind::kCos;
  if (name == "$tan")
    return ir::SysFuncKind::kTan;
  if (name == "$asin")
    return ir::SysFuncKind::kAsin;
  if (name == "$acos")
    return ir::SysFuncKind::kAcos;
  if (name == "$atan")
    return ir::SysFuncKind::kAtan;
  if (name == "$atan2")
    return ir::SysFuncKind::kAtan2;
  if (name == "$sinh")
    return ir::SysFuncKind::kSinh;
  if (name == "$cosh")
    return ir::SysFuncKind::kCosh;
  if (name == "$tanh")
    return ir::SysFuncKind::kTanh;
  if (name == "$asinh")
    return ir::SysFuncKind::kAsinh;
  if (name == "$acosh")
    return ir::SysFuncKind::kAcosh;
  if (name == "$atanh")
    return ir::SysFuncKind::kAtanh;
  if (name == "$exp")
    return ir::SysFuncKind::kExp;
  if (name == "$ln")
    return ir::SysFuncKind::kLn;
  if (name == "$log10")
    return ir::SysFuncKind::kLog10;
  if (name == "$sqrt")
    return ir::SysFuncKind::kSqrt;
  if (name == "$pow")
    return ir::SysFuncKind::kPow;
  if (name == "$floor")
    return ir::SysFuncKind::kFloor;
  if (name == "$ceil")
    return ir::SysFuncKind::kCeil;
  if (name == "$hypot")
    return ir::SysFuncKind::kHypot;
  if (name == "$dist_uniform")
    return ir::SysFuncKind::kDistUniform;
  if (name == "$dist_normal")
    return ir::SysFuncKind::kDistNormal;
  if (name == "$dist_exponential")
    return ir::SysFuncKind::kDistExponential;
  if (name == "$dist_poisson")
    return ir::SysFuncKind::kDistPoisson;
  if (name == "$dist_chi_square")
    return ir::SysFuncKind::kDistChiSquare;
  if (name == "$dist_t")
    return ir::SysFuncKind::kDistT;
  if (name == "$dist_erlang")
    return ir::SysFuncKind::kDistErlang;
  return std::nullopt;
}

void Lowerer::BindNettypeResolutionFunctions() {
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    const ScopeContext& ctx = scopes_[sidx];
    for (const auto& [sname, rt] : ctx.signal_types) {
      if (!rt.is_user_nettype || rt.nettype_resolve_fn.empty()) {
        continue;
      }
      const auto sit = ctx.signals.find(sname);
      if (sit == ctx.signals.end()) {
        continue;
      }
      const SignalId sid = sit->second;
      const NetId nid = EnsureBackingNet(sid);
      ir::SimNet& net = design_.nets[nid.Index()];
      net.is_real = (rt.kind == lang::BaseTypeKind::kReal);
      if (const auto sub_id =
              ResolveSubprogram(rt.nettype_resolve_pkg, rt.nettype_resolve_fn, sidx, "");
          sub_id.has_value()) {
        net.resolution_fn = sub_id;
      }
    }
  }
}

}  // namespace svpp::frontend::detail
