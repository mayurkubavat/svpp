/**
 * @file lower_modport_ifarray.cpp
 * @brief Interface port binding, `modport` access direction validation, instance arrays, and
 * virtual interface checks.
 */
#include <fmt/format.h>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::string StripIfaceParams(std::string_view type_name) {
  const size_t pos = type_name.find("#(");
  if (pos == std::string_view::npos) {
    return std::string(type_name);
  }
  return std::string(type_name.substr(0, pos));
}

std::string FormatConstValueKey(const lang::ConstValue& cv) {
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return fmt::format("S\"{}\"", *sv);
  }
  if (const auto* rv = std::get_if<double>(&cv); rv != nullptr) {
    return fmt::format("R{:.17g}", *rv);
  }
  if (std::holds_alternative<lang::UnboundedConst>(cv)) {
    return "$";
  }
  const auto& lv = std::get<Logic4>(cv);
  const auto v = static_cast<int64_t>(lv.Resize(64, true).ToU64().value_or(0));
  return std::to_string(v);
}

std::optional<size_t> NormalizeIfArrayOffset(int32_t left, int32_t right, int64_t idx,
                                             size_t count) noexcept {
  if (left <= right) {
    if (idx < left || idx > right) {
      return std::nullopt;
    }
    const auto off = static_cast<size_t>(idx - left);
    return (off < count) ? std::optional<size_t>(off) : std::nullopt;
  }
  if (idx > left || idx < right) {
    return std::nullopt;
  }
  const auto off = static_cast<size_t>(left - idx);
  return (off < count) ? std::optional<size_t>(off) : std::nullopt;
}

bool IsDeclaredModportOnInstance(const lang::ElaboratedInstance* iface_elab,
                                 std::string_view name) noexcept {
  if (iface_elab == nullptr || !iface_elab->is_interface || name.empty()) {
    return false;
  }
  for (const lang::ModportDecl* mp : iface_elab->Modports()) {
    if (mp != nullptr && mp->name == name) {
      return true;
    }
  }
  return false;
}

}  // namespace

void Lowerer::PopulateInstanceArrays(size_t ctx_idx, const lang::ElaboratedInstance& inst) {
  for (const lang::InstanceArrayInfo& arr : inst.InstanceArrays()) {
    InstanceArrayCtx actx;
    actx.left = arr.left;
    actx.right = arr.right;
    actx.is_interface = arr.is_interface;
    actx.elem_scope_indices.reserve(arr.elem_inst_names.size());
    for (const std::string& ename : arr.elem_inst_names) {
      if (const auto cit = scopes_[ctx_idx].child_scopes.find(ename);
          cit != scopes_[ctx_idx].child_scopes.end()) {
        actx.elem_scope_indices.push_back(cit->second);
      }
    }
    if (!actx.elem_scope_indices.empty()) {
      scopes_[ctx_idx].instance_arrays.insert_or_assign(arr.base_name, std::move(actx));
    }
  }
}

bool Lowerer::TryBindInterfacePort(size_t ctx_idx, size_t parent_ctx_idx,
                                   const lang::ElaboratedSignal& port,
                                   const lang::Expr* conn_expr) {
  // Regular directional signal ports (`input`/`output`/`inout`/`ref`) are NEVER interface ports.
  if (port.port_dir != lang::PortDir::kNone) {
    return false;
  }
  if (port.type.kind == lang::BaseTypeKind::kNamed) {
    const std::string base_t = StripIfaceParams(port.type.type_name);
    if (base_t != "interface") {
      const auto mit = elab_.module_decls.find(base_t);
      if (mit == elab_.module_decls.end() || !mit->second->is_interface) {
        return false;
      }
    }
  } else if (port.type.kind != lang::BaseTypeKind::kLogic || port.type.width != 1u ||
             port.type.net_kind != lang::NetKind::kNone) {
    // Only untyped non-ANSI ports (`module m(bus);`) may have default `kLogic` without direction.
    return false;
  }

  const ScopeContext& pctx = scopes_[parent_ctx_idx];
  std::string modport = port.type.modport_name;

  // Case 1: Implicit `.name` / `.*` or plain identifier (`bus` or full interface array `ifs`).
  std::string plain_name;
  if (conn_expr == nullptr) {
    plain_name = port.name;
  } else if (const auto* pid = std::get_if<lang::IdentExpr>(&conn_expr->node); pid != nullptr) {
    plain_name = pid->name;
  }
  if (!plain_name.empty()) {
    if (const auto if_it = pctx.child_scopes.find(plain_name);
        if_it != pctx.child_scopes.end() && scopes_[if_it->second].elab != nullptr &&
        scopes_[if_it->second].elab->is_interface) {
      scopes_[ctx_idx].child_scopes.emplace(port.name, if_it->second);
      if (!modport.empty()) {
        scopes_[ctx_idx].interface_port_modports.insert_or_assign(port.name, modport);
      } else if (const auto pmp = pctx.interface_port_modports.find(plain_name);
                 pmp != pctx.interface_port_modports.end()) {
        scopes_[ctx_idx].interface_port_modports.insert_or_assign(port.name, pmp->second);
      }
      return true;
    }
    if (const auto ait = pctx.instance_arrays.find(plain_name);
        ait != pctx.instance_arrays.end() && ait->second.is_interface) {
      scopes_[ctx_idx].instance_arrays.insert_or_assign(port.name, ait->second);
      if (!modport.empty()) {
        scopes_[ctx_idx].interface_port_modports.insert_or_assign(port.name, modport);
      }
      return true;
    }
    return false;
  }

  // Unwrap optional `.modport` at connection site (`bus.slave` or `ifs[k].slave`).
  const lang::Expr* target_expr = conn_expr;
  std::string conn_member;
  if (const auto* mem = std::get_if<lang::MemberExpr>(&conn_expr->node); mem != nullptr) {
    conn_member = mem->member;
    if (modport.empty()) {
      modport = mem->member;
    }
    target_expr = mem->base.get();
  }

  // Case 2: `bus.modport` where `bus` is a child interface scope and `conn_member` is a modport.
  if (const auto* bid = std::get_if<lang::IdentExpr>(&target_expr->node); bid != nullptr) {
    if (const auto if_it = pctx.child_scopes.find(bid->name);
        if_it != pctx.child_scopes.end() && scopes_[if_it->second].elab != nullptr &&
        scopes_[if_it->second].elab->is_interface) {
      if (!conn_member.empty() &&
          !IsDeclaredModportOnInstance(scopes_[if_it->second].elab, conn_member)) {
        return false;
      }
      scopes_[ctx_idx].child_scopes.emplace(port.name, if_it->second);
      if (!modport.empty()) {
        scopes_[ctx_idx].interface_port_modports.insert_or_assign(port.name, modport);
      }
      return true;
    }
  }

  // Case 3: `ifs[k]` or `ifs[k].modport` where `ifs` is an interface array in parent scope.
  if (const auto* ix = std::get_if<lang::IndexExpr>(&target_expr->node); ix != nullptr) {
    if (const auto* aid = std::get_if<lang::IdentExpr>(&ix->base->node); aid != nullptr) {
      if (const auto ait = pctx.instance_arrays.find(aid->name);
          ait != pctx.instance_arrays.end() && ait->second.is_interface) {
        if (auto idx_val = EvalStaticI64(*ix->index, parent_ctx_idx); idx_val.has_value()) {
          if (auto off = NormalizeIfArrayOffset(ait->second.left, ait->second.right, *idx_val,
                                                ait->second.elem_scope_indices.size());
              off.has_value()) {
            const size_t elem_sidx = ait->second.elem_scope_indices[*off];
            if (!conn_member.empty() &&
                !IsDeclaredModportOnInstance(scopes_[elem_sidx].elab, conn_member)) {
              return false;
            }
            scopes_[ctx_idx].child_scopes.emplace(port.name, elem_sidx);
            if (!modport.empty()) {
              scopes_[ctx_idx].interface_port_modports.insert_or_assign(port.name, modport);
            }
            return true;
          }
        }
      }
    }
  }

  return false;
}

Status Lowerer::ValidateModportAccess(std::string_view iface_name, std::string_view modport_name,
                                      std::string_view member_name, bool is_write,
                                      SourceLoc loc) const {
  if (modport_name.empty()) {
    return OkStatus();
  }
  const std::string base_iface = StripIfaceParams(iface_name);
  const auto mit = elab_.module_decls.find(base_iface);
  if (mit == elab_.module_decls.end() || !mit->second->is_interface) {
    return OkStatus();
  }
  const lang::ModportDecl* mp_decl = nullptr;
  for (const lang::ModuleItem& item : mit->second->items) {
    if (const auto* mp = std::get_if<lang::ModportDecl>(&item.node); mp != nullptr) {
      if (mp->name == modport_name) {
        mp_decl = mp;
        break;
      }
    }
  }
  if (mp_decl == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("unknown modport '{}' on interface '{}'", modport_name, base_iface), loc));
  }
  for (const lang::ModportPort& p : mp_decl->ports) {
    if (p.name != member_name) {
      continue;
    }
    if (p.is_clocking) {
      return OkStatus();
    }
    if (is_write && p.dir == lang::PortDir::kInput) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("illegal drive of modport input signal '{}' via modport '{}' of interface "
                      "'{}'",
                      member_name, modport_name, base_iface),
          loc));
    }
    return OkStatus();
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  fmt::format("signal or clocking '{}' is not listed in modport '{}' of interface "
                              "'{}'",
                              member_name, modport_name, base_iface),
                  loc));
}

Status Lowerer::ValidateModportExprAccess(const lang::Expr& base_expr, std::string_view member_name,
                                          bool is_write, std::optional<size_t> sidx,
                                          const LocalFrameBuilder* fb, SourceLoc loc) const {
  // Case 1: Plain identifier (`bus` interface port or `vif` virtual interface variable/field).
  if (const auto* id = std::get_if<lang::IdentExpr>(&base_expr.node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto tit = fb->type_by_name.find(id->name);
          tit != fb->type_by_name.end() && !tit->second.modport_name.empty()) {
        return ValidateModportAccess(tit->second.type_name, tit->second.modport_name, member_name,
                                     is_write, loc);
      }
    }
    if (sidx.has_value()) {
      const ScopeContext& ctx = scopes_[*sidx];
      if (const auto mpit = ctx.interface_port_modports.find(id->name);
          mpit != ctx.interface_port_modports.end()) {
        if (const auto cit = ctx.child_scopes.find(id->name); cit != ctx.child_scopes.end()) {
          return ValidateModportAccess(scopes_[cit->second].elab->module_name, mpit->second,
                                       member_name, is_write, loc);
        }
      }
      if (const auto stit = ctx.signal_types.find(id->name);
          stit != ctx.signal_types.end() && !stit->second.modport_name.empty()) {
        return ValidateModportAccess(stit->second.type_name, stit->second.modport_name, member_name,
                                     is_write, loc);
      }
    }
    if (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[current_class_.Index()] != nullptr) {
      const lang::ClassDecl& cls = *class_ast_by_id_[current_class_.Index()];
      for (const lang::VarDecl& f : cls.fields) {
        if (f.name == id->name && f.type.kind == lang::BaseTypeKind::kVirtualInterface &&
            !f.type.modport_name.empty()) {
          return ValidateModportAccess(f.type.type_name, f.type.modport_name, member_name, is_write,
                                       loc);
        }
      }
    }
    return OkStatus();
  }

  // Case 2: Class field `this.vif.sig` or `obj.vif.sig`.
  if (const auto* mem = std::get_if<lang::MemberExpr>(&base_expr.node); mem != nullptr) {
    if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
        cdef != nullptr && cdef->id.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[cdef->id.Index()] != nullptr) {
      const lang::ClassDecl& cls = *class_ast_by_id_[cdef->id.Index()];
      for (const lang::VarDecl& f : cls.fields) {
        if (f.name == mem->member && f.type.kind == lang::BaseTypeKind::kVirtualInterface &&
            !f.type.modport_name.empty()) {
          return ValidateModportAccess(f.type.type_name, f.type.modport_name, member_name, is_write,
                                       loc);
        }
      }
    }
  }
  return OkStatus();
}

Status Lowerer::ValidateVifAssignment(const lang::Expr& lhs_expr, const lang::Expr& rhs_expr,
                                      std::optional<size_t> sidx, const LocalFrameBuilder* fb,
                                      SourceLoc loc) const {
  std::string lhs_vif_type;
  if (const auto* lid = std::get_if<lang::IdentExpr>(&lhs_expr.node); lid != nullptr) {
    if (fb != nullptr) {
      if (const auto tit = fb->type_by_name.find(lid->name);
          tit != fb->type_by_name.end() &&
          tit->second.kind == lang::BaseTypeKind::kVirtualInterface) {
        lhs_vif_type = tit->second.type_name;
      }
    }
    if (lhs_vif_type.empty() && sidx.has_value()) {
      if (const auto sit = scopes_[*sidx].signal_types.find(lid->name);
          sit != scopes_[*sidx].signal_types.end() &&
          sit->second.kind == lang::BaseTypeKind::kVirtualInterface) {
        lhs_vif_type = sit->second.type_name;
      }
    }
  } else if (const auto* lmem = std::get_if<lang::MemberExpr>(&lhs_expr.node); lmem != nullptr) {
    if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*lmem->base, sidx, fb);
        cdef != nullptr && cdef->id.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[cdef->id.Index()] != nullptr) {
      const lang::ClassDecl& cls = *class_ast_by_id_[cdef->id.Index()];
      for (const lang::VarDecl& f : cls.fields) {
        if (f.name == lmem->member && f.type.kind == lang::BaseTypeKind::kVirtualInterface &&
            !f.type.class_param_args.empty()) {
          lhs_vif_type = FormatVirtualInterfaceTypeQuick(f.type, sidx);
          break;
        }
      }
    }
  }

  if (lhs_vif_type.empty() || lhs_vif_type.find("#(") == std::string::npos) {
    return OkStatus();
  }
  if (std::holds_alternative<lang::NullExpr>(rhs_expr.node)) {
    return OkStatus();
  }

  const lang::ElaboratedInstance* rhs_inst = nullptr;
  if (sidx.has_value()) {
    const ScopeContext& ctx = scopes_[*sidx];
    if (const auto* rid = std::get_if<lang::IdentExpr>(&rhs_expr.node); rid != nullptr) {
      if (const auto cit = ctx.child_scopes.find(rid->name);
          cit != ctx.child_scopes.end() && scopes_[cit->second].elab != nullptr &&
          scopes_[cit->second].elab->is_interface) {
        rhs_inst = scopes_[cit->second].elab;
      }
    } else if (const auto* rix = std::get_if<lang::IndexExpr>(&rhs_expr.node); rix != nullptr) {
      if (const auto* aid = std::get_if<lang::IdentExpr>(&rix->base->node); aid != nullptr) {
        if (const auto ait = ctx.instance_arrays.find(aid->name);
            ait != ctx.instance_arrays.end() && ait->second.is_interface &&
            !ait->second.elem_scope_indices.empty()) {
          rhs_inst = scopes_[ait->second.elem_scope_indices[0]].elab;
        }
      }
    }
  }
  if (rhs_inst == nullptr) {
    return OkStatus();
  }

  const std::string lhs_base = StripIfaceParams(lhs_vif_type);
  if (rhs_inst->module_name != lhs_base) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("incompatible virtual interface assignment: expected '{}', got interface '{}'",
                    lhs_vif_type, rhs_inst->module_name),
        loc));
  }
  std::string rhs_canon = rhs_inst->module_name;
  if (rhs_inst->decl != nullptr && !rhs_inst->decl->params.empty()) {
    rhs_canon += "#(";
    bool first = true;
    for (const lang::ParamDecl& p : rhs_inst->decl->params) {
      if (p.is_type_param || p.is_localparam) {
        continue;
      }
      if (!first) {
        rhs_canon += ',';
      }
      first = false;
      const auto* pv = rhs_inst->FindParam(p.name);
      const std::string vstr = (pv != nullptr) ? FormatConstValueKey(*pv) : std::string("0");
      rhs_canon += fmt::format(".{}={}", p.name, vstr);
    }
    rhs_canon += ')';
  }
  if (rhs_canon != lhs_vif_type) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("incompatible parameterized virtual interface assignment: expected "
                                "'{}', got '{}'",
                                lhs_vif_type, rhs_canon),
                    loc));
  }
  return OkStatus();
}

std::string Lowerer::FormatVirtualInterfaceTypeQuick(const lang::DataType& dt,
                                                     std::optional<size_t> sidx) const {
  if (dt.class_param_args.empty()) {
    return {dt.type_name.data(), dt.type_name.size()};
  }
  const lang::ModuleDecl* iface_decl = nullptr;
  if (const auto mit = elab_.module_decls.find(dt.type_name); mit != elab_.module_decls.end()) {
    iface_decl = mit->second;
  }
  std::unordered_map<std::string, lang::ConstValue> overrides;
  std::vector<std::pair<std::string, lang::ConstValue>> fallback;
  fallback.reserve(dt.class_param_args.size());
  for (size_t i = 0; i < dt.class_param_args.size(); ++i) {
    const lang::ClassParamArg& arg = dt.class_param_args[i];
    std::string pname = arg.param_name;
    if (pname.empty() && iface_decl != nullptr && i < iface_decl->params.size()) {
      pname = iface_decl->params[i].name;
    }
    lang::ConstValue val = Logic4::Zero(32, true);
    if (arg.expr_val != nullptr) {
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&arg.expr_val->node);
          sl != nullptr) {
        val = sl->value;
      } else if (auto lv = EvalStaticLogic(*arg.expr_val, sidx.value_or(0)); lv.has_value()) {
        val = *lv;
      }
    }
    if (!pname.empty()) {
      overrides.insert_or_assign(pname, val);
    }
    fallback.emplace_back(pname.empty() ? fmt::format("p{}", i) : pname, std::move(val));
  }

  std::string out = dt.type_name + "#(";
  if (iface_decl != nullptr && !iface_decl->params.empty()) {
    bool first = true;
    for (const lang::ParamDecl& p : iface_decl->params) {
      if (p.is_type_param || p.is_localparam) {
        continue;
      }
      lang::ConstValue val = Logic4::Zero(32, true);
      if (const auto oit = overrides.find(p.name); oit != overrides.end()) {
        val = oit->second;
      } else if (p.default_value != nullptr) {
        if (auto lv = EvalStaticLogic(*p.default_value, sidx.value_or(0)); lv.has_value()) {
          val = *lv;
        }
      }
      if (!first) {
        out += ',';
      }
      first = false;
      out += fmt::format(".{}={}", p.name, FormatConstValueKey(val));
    }
  } else {
    for (size_t i = 0; i < fallback.size(); ++i) {
      if (i > 0u) {
        out += ',';
      }
      out += fmt::format(".{}={}", fallback[i].first, FormatConstValueKey(fallback[i].second));
    }
  }
  out += ')';
  return out;
}

std::optional<size_t> Lowerer::FindInterfaceScopeForExpr(const lang::Expr& base_expr,
                                                         std::optional<size_t> sidx,
                                                         const LocalFrameBuilder* fb) const {
  auto find_scope_by_iface_name = [&](std::string_view raw_name) -> std::optional<size_t> {
    if (raw_name.empty()) {
      return std::nullopt;
    }
    const std::string base_name = StripIfaceParams(raw_name);
    if (const auto it = iface_scope_by_module_.find(base_name);
        it != iface_scope_by_module_.end()) {
      return it->second;
    }
    return std::nullopt;
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&base_expr.node); id != nullptr) {
    if (sidx.has_value()) {
      const ScopeContext& ctx = scopes_[*sidx];
      if (const auto cit = ctx.child_scopes.find(id->name);
          cit != ctx.child_scopes.end() && scopes_[cit->second].elab != nullptr &&
          scopes_[cit->second].elab->is_interface) {
        return cit->second;
      }
    }
    if (fb != nullptr) {
      if (const auto tit = fb->type_by_name.find(id->name);
          tit != fb->type_by_name.end() &&
          tit->second.kind == lang::BaseTypeKind::kVirtualInterface) {
        return find_scope_by_iface_name(tit->second.type_name);
      }
    }
    if (current_class_.IsValid()) {
      ClassId walk = current_class_;
      for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
        if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
          for (const lang::VarDecl& f : class_ast_by_id_[walk.Index()]->fields) {
            if (f.name == id->name && f.type.kind == lang::BaseTypeKind::kVirtualInterface) {
              return find_scope_by_iface_name(f.type.type_name);
            }
          }
        }
        walk = design_.classes[walk.Index()].base_class;
      }
    }
    if (sidx.has_value()) {
      const ScopeContext& ctx = scopes_[*sidx];
      if (const auto stit = ctx.signal_types.find(id->name);
          stit != ctx.signal_types.end() &&
          stit->second.kind == lang::BaseTypeKind::kVirtualInterface) {
        return find_scope_by_iface_name(stit->second.type_name);
      }
    }
    return std::nullopt;
  }

  if (const auto* mem = std::get_if<lang::MemberExpr>(&base_expr.node); mem != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      ClassId walk = cdef->id;
      for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
        if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
          for (const lang::VarDecl& f : class_ast_by_id_[walk.Index()]->fields) {
            if (f.name == mem->member && f.type.kind == lang::BaseTypeKind::kVirtualInterface) {
              return find_scope_by_iface_name(f.type.type_name);
            }
          }
        }
        walk = design_.classes[walk.Index()].base_class;
      }
    }
    if (const auto parent_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
        parent_sidx.has_value() && *parent_sidx < scopes_.size()) {
      const ScopeContext& pctx = scopes_[*parent_sidx];
      if (const auto cit = pctx.child_scopes.find(mem->member);
          cit != pctx.child_scopes.end() && cit->second < scopes_.size() &&
          scopes_[cit->second].elab != nullptr && scopes_[cit->second].elab->is_interface) {
        return cit->second;
      }
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
