/**
 * @file lower_rnm.cpp
 * @brief IEEE 1800-2023 §6.6.7 user-defined `nettype` resolution function binding and real-number
 * modeling (RNM) sysfuncs.
 */
#include <fmt/format.h>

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

Status Lowerer::BindNettypeResolutionFunctions() {
  auto validate_resolution_fn = [&](const lang::ResolvedType& rt, std::string_view nt_name,
                                    const std::string& resolve_pkg, const std::string& resolve_fn,
                                    std::optional<size_t> sidx, const std::string& fallback_pkg,
                                    SourceLoc loc) -> Result<uint32_t> {
    std::optional<uint32_t> sub_id = ResolveSubprogram(resolve_pkg, resolve_fn, sidx, fallback_pkg);
    if (!sub_id.has_value() && resolve_pkg.empty() && !fallback_pkg.empty()) {
      sub_id = ResolveSubprogram(fallback_pkg, resolve_fn, sidx, "");
    }
    if (!sub_id.has_value() || *sub_id >= design_.subprograms.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("nettype '{}' references unresolved resolution function '{}' "
                                  "(IEEE 1800-2023 §6.6.7)",
                                  nt_name, resolve_fn),
                      loc));
    }
    const ir::SimSubprogram& ir_sub = design_.subprograms[*sub_id];
    if (ir_sub.is_task) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("nettype '{}' resolution handler '{}' must be a function, not a task "
                      "(IEEE 1800-2023 §6.6.7)",
                      nt_name, resolve_fn),
          loc));
    }
    if (ir_sub.returns_void) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("nettype '{}' resolution function '{}' cannot return void "
                                  "(IEEE 1800-2023 §6.6.7)",
                                  nt_name, resolve_fn),
                      loc));
    }
    const PendingSubprogram* ps_found = nullptr;
    for (const PendingSubprogram& ps : pending_subprograms_) {
      if (ps.id == *sub_id && ps.decl != nullptr) {
        ps_found = &ps;
        break;
      }
    }
    if (ps_found != nullptr) {
      const lang::SubprogramDecl& decl = *ps_found->decl;
      if (decl.args.size() != 1u) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("nettype '{}' resolution function '{}' must take exactly one dynamic-array "
                        "input argument (got {}) (IEEE 1800-2023 §6.6.7)",
                        nt_name, resolve_fn, decl.args.size()),
            loc));
      }
      const lang::SubprogramArg& arg0 = decl.args[0];
      if (arg0.dir != lang::PortDir::kInput) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("nettype '{}' resolution function '{}' argument '{}' must have direction "
                        "'input' (IEEE 1800-2023 §6.6.7)",
                        nt_name, resolve_fn, arg0.name),
            loc));
      }
      const lang::CompactVector<lang::RangeDim>* td_udims =
          arg0.unpacked_dims.empty() ? LookupTypedefUnpackedDims(arg0.type, ps_found->scope_idx)
                                     : nullptr;
      const lang::CompactVector<lang::RangeDim>& eff_udims =
          (td_udims != nullptr) ? *td_udims : arg0.unpacked_dims;
      if (eff_udims.size() != 1u || eff_udims[0].kind != lang::RangeDim::Kind::kDynamic) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("nettype '{}' resolution function '{}' argument '{}' must be a 1D dynamic "
                        "array of the nettype data type (IEEE 1800-2023 §6.6.7)",
                        nt_name, resolve_fn, arg0.name),
            loc));
      }
      const std::string saved_pkg = current_pkg_ctx_;
      current_pkg_ctx_ = ps_found->pkg_name;
      const lang::ResolvedType ret_rt = ResolveDataTypeFull(decl.return_type, ps_found->scope_idx);
      const lang::ResolvedType arg_rt = ResolveDataTypeFull(arg0.type, ps_found->scope_idx);
      current_pkg_ctx_ = saved_pkg;

      const bool nt_is_real = (rt.kind == lang::BaseTypeKind::kReal);
      const bool ret_is_real = (ret_rt.kind == lang::BaseTypeKind::kReal);
      const bool arg_is_real = (arg_rt.kind == lang::BaseTypeKind::kReal);
      if (ret_is_real != nt_is_real || (!nt_is_real && ret_rt.width != rt.width)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("nettype '{}' resolution function '{}' return type does not match nettype "
                        "data type (IEEE 1800-2023 §6.6.7)",
                        nt_name, resolve_fn),
            loc));
      }
      if (arg_is_real != nt_is_real || (!nt_is_real && arg_rt.width != rt.width)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("nettype '{}' resolution function '{}' dynamic-array element type does not "
                        "match nettype data type (IEEE 1800-2023 §6.6.7)",
                        nt_name, resolve_fn),
            loc));
      }
    }
    return *sub_id;
  };

  // Validate all package-scoped `nettype ... with <fn>` declarations.
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl == nullptr) {
      continue;
    }
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
          td != nullptr && td->is_nettype && !td->nettype_resolve_fn.empty()) {
        const std::string saved_pkg = current_pkg_ctx_;
        current_pkg_ctx_ = pname;
        const lang::ResolvedType rt = ResolveDataTypeFull(td->type, std::nullopt);
        current_pkg_ctx_ = saved_pkg;
        const std::string rpkg = td->nettype_resolve_pkg.empty() ? pname : td->nettype_resolve_pkg;
        SVPP_ASSIGN_OR_RETURN(const uint32_t ignored_id,
                              validate_resolution_fn(rt, td->name, rpkg, td->nettype_resolve_fn,
                                                     std::nullopt, pname, td->loc));
        (void)ignored_id;
      }
    }
  }

  // Validate all `$unit`-scoped `nettype ... with <fn>` declarations once per distinct unit scope.
  std::unordered_set<const lang::UnitScopeTables*> validated_units;
  auto validate_unit_scope = [&](const lang::UnitScopeTables* us, std::optional<size_t> sidx,
                                 SourceLoc loc) -> Status {
    if (us == nullptr || !validated_units.insert(us).second) {
      return OkStatus();
    }
    for (const auto& [tname, trt] : us->typedefs) {
      if (!trt.is_user_nettype || trt.nettype_resolve_fn.empty()) {
        continue;
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t ignored_id,
                            validate_resolution_fn(trt, tname, trt.nettype_resolve_pkg,
                                                   trt.nettype_resolve_fn, sidx, "", loc));
      (void)ignored_id;
    }
    return OkStatus();
  };
  SVPP_RETURN_IF_ERROR(
      validate_unit_scope(elab_.unit_scope.get(), std::nullopt, SourceLoc::Unknown()));

  // Validate all module/scope-scoped `nettype ... with <fn>` declarations and bind nets.
  // Cache whether each CanonicalInstanceBody declares any nettype typedef with a resolution
  // function so non-nettype RTL arrays skip in O(1), while bodies that do declare one are still
  // validated per instance (resolution functions can resolve upward via `parent_ctx_idx`).
  std::unordered_map<const lang::CanonicalInstanceBody*, bool> body_has_nettype_td;
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    const ScopeContext& ctx = scopes_[sidx];
    if (ctx.elab != nullptr) {
      SVPP_RETURN_IF_ERROR(validate_unit_scope(ctx.elab->UnitScope(), sidx, ctx.elab->loc));
      const lang::CanonicalInstanceBody* body = &ctx.elab->Body();
      auto [bit, inserted] = body_has_nettype_td.emplace(body, false);
      if (inserted) {
        for (const auto& [tname, trt] : body->typedefs) {
          (void)tname;
          if (trt.is_user_nettype && !trt.nettype_resolve_fn.empty()) {
            bit->second = true;
            break;
          }
        }
      }
      if (bit->second) {
        for (const auto& [tname, trt] : body->typedefs) {
          if (!trt.is_user_nettype || trt.nettype_resolve_fn.empty()) {
            continue;
          }
          SVPP_ASSIGN_OR_RETURN(
              const uint32_t ignored_id,
              validate_resolution_fn(trt, tname, trt.nettype_resolve_pkg, trt.nettype_resolve_fn,
                                     sidx, "", ctx.elab->loc));
          (void)ignored_id;
        }
      }
    }
    for (const auto& [sname, rt] : ctx.signal_types) {
      if (!rt.is_user_nettype) {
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
      if (!rt.nettype_resolve_fn.empty()) {
        SVPP_ASSIGN_OR_RETURN(
            const uint32_t sub_id,
            validate_resolution_fn(rt, rt.user_nettype_name.empty() ? sname : rt.user_nettype_name,
                                   rt.nettype_resolve_pkg, rt.nettype_resolve_fn, sidx, "",
                                   design_.signals[sid.Index()].loc));
        net.resolution_fn = sub_id;
      }
    }
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
