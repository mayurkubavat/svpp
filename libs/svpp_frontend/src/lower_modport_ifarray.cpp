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
  return std::string(pos == std::string_view::npos ? type_name : type_name.substr(0, pos));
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

std::string LookupScopeModport(const std::vector<ScopeContext>& scopes, std::optional<size_t> owner,
                               const std::string& key) {
  if (owner.has_value() && *owner < scopes.size()) {
    if (const auto it = scopes[*owner].interface_port_modports.find(key);
        it != scopes[*owner].interface_port_modports.end()) {
      return it->second;
    }
  }
  return {};
}

const lang::VarDecl* FindClassVifField(const std::vector<const lang::ClassDecl*>& class_asts,
                                       const std::vector<ir::SimClassDef>& classes, ClassId start,
                                       std::string_view fname, bool walk_bases) noexcept {
  ClassId walk = start;
  for (uint32_t g = 0u, lim = walk_bases ? 32u : 1u;
       g < lim && walk.IsValid() && walk.Index() < classes.size(); ++g) {
    if (walk.Index() < class_asts.size() && class_asts[walk.Index()] != nullptr) {
      for (const lang::VarDecl& f : class_asts[walk.Index()]->fields) {
        if (f.name == fname) {
          return (f.type.kind == lang::BaseTypeKind::kVirtualInterface) ? &f : nullptr;
        }
      }
    }
    walk = classes[walk.Index()].base_class;
  }
  return nullptr;
}

template <typename ProbeFn>
auto TryProbeWithGenPrefix(std::string_view active_prefix, const std::string& tail,
                           ProbeFn&& probe) -> decltype(probe(tail)) {
  for (std::string_view pfx = active_prefix; !pfx.empty();) {
    if (auto found = probe(std::string(pfx) + "." + tail); found.has_value()) {
      return found;
    }
    const size_t dot = pfx.rfind('.');
    pfx = (dot == std::string_view::npos) ? std::string_view{} : pfx.substr(0u, dot);
  }
  return probe(tail);
}

template <typename T>
std::optional<size_t> SampleTargetScope(const T& res) noexcept {
  if (res.scope_idx.has_value()) {
    return *res.scope_idx;
  }
  if (res.dyn_array.has_value() && !res.dyn_array->elem_scope_indices.empty()) {
    return res.dyn_array->elem_scope_indices[0];
  }
  return std::nullopt;
}

}  // namespace

void Lowerer::PopulateInstanceArrays(size_t ctx_idx, const lang::ElaboratedInstance& inst) {
  for (const lang::InstanceArrayInfo& arr : inst.InstanceArrays()) {
    InstanceArrayCtx actx{.left = arr.left, .right = arr.right, .is_interface = arr.is_interface};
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
  const std::string& modport = port.type.modport_name;
  auto bind_mp = [&](std::string_view inherited) {
    const std::string_view eff = !modport.empty() ? std::string_view(modport) : inherited;
    if (!eff.empty()) {
      scopes_[ctx_idx].interface_port_modports.insert_or_assign(port.name, std::string(eff));
    }
  };

  // Case 1: Implicit `.name` / `.*` (strictly local to instantiating scope, honoring active gen).
  if (conn_expr == nullptr) {
    const std::string_view pfx = (active_gen_ctx_ != nullptr)
                                     ? std::string_view(active_gen_ctx_->prefix)
                                     : std::string_view{};
    return TryProbeWithGenPrefix(pfx, port.name, [&](const std::string& k) -> std::optional<bool> {
             if (const auto cit = pctx.child_scopes.find(k);
                 cit != pctx.child_scopes.end() && scopes_[cit->second].elab != nullptr &&
                 scopes_[cit->second].elab->is_interface) {
               scopes_[ctx_idx].child_scopes.emplace(port.name, cit->second);
               bind_mp(LookupScopeModport(scopes_, parent_ctx_idx, k));
               return true;
             }
             if (const auto ait = pctx.instance_arrays.find(k);
                 ait != pctx.instance_arrays.end() && ait->second.is_interface) {
               scopes_[ctx_idx].instance_arrays.insert_or_assign(port.name, ait->second);
               bind_mp(LookupScopeModport(scopes_, parent_ctx_idx, k));
               return true;
             }
             return std::nullopt;
           })
        .value_or(false);
  }

  // Case 2: Full interface array binding (`ifs`, `u_wrap.if_arr`, `gen[k].if_arr`).
  if (const auto arr_base = ResolveInstanceArrayBase(*conn_expr, parent_ctx_idx, nullptr);
      arr_base.has_value() && arr_base->array->is_interface) {
    scopes_[ctx_idx].instance_arrays.insert_or_assign(port.name, *arr_base->array);
    bind_mp(arr_base->modport);
    return true;
  }

  // Case 3: Direct/hierarchical interface, array element, or XMR interface port + optional modport.
  if (const auto target = ResolveHierarchicalIfaceExpr(*conn_expr, parent_ctx_idx, nullptr, true,
                                                       true);
      target.has_value() && target->scope_idx.has_value()) {
    scopes_[ctx_idx].child_scopes.emplace(port.name, *target->scope_idx);
    bind_mp(target->modport);
    return true;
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
    if (const auto* mp = std::get_if<lang::ModportDecl>(&item.node);
        mp != nullptr && mp->name == modport_name) {
      mp_decl = mp;
      break;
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
    if (!p.is_clocking && is_write && p.dir == lang::PortDir::kInput) {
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
      if (const auto* st = LookupScopeSignalType(*sidx, id->name);
          st != nullptr && !st->modport_name.empty()) {
        return ValidateModportAccess(st->type_name, st->modport_name, member_name, is_write, loc);
      }
    }
    if (const auto* f = FindClassVifField(class_ast_by_id_, design_.classes, current_class_,
                                          id->name, /*walk_bases=*/false);
        f != nullptr && !f->type.modport_name.empty()) {
      return ValidateModportAccess(f->type.type_name, f->type.modport_name, member_name, is_write,
                                   loc);
    }
    return OkStatus();
  }

  // Case 2: Class field `this.vif.sig` or `obj.vif.sig`.
  if (const auto* mem = std::get_if<lang::MemberExpr>(&base_expr.node); mem != nullptr) {
    if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb); cdef != nullptr) {
      if (const auto* f = FindClassVifField(class_ast_by_id_, design_.classes, cdef->id,
                                            mem->member, /*walk_bases=*/false);
          f != nullptr && !f->type.modport_name.empty()) {
        return ValidateModportAccess(f->type.type_name, f->type.modport_name, member_name, is_write,
                                     loc);
      }
    }
  }
  return OkStatus();
}

Status Lowerer::ValidateVifAssignment(const lang::Expr& lhs_expr, const lang::Expr& rhs_expr,
                                      std::optional<size_t> sidx, const LocalFrameBuilder* fb,
                                      SourceLoc loc) const {
  // Unspecialized parameterized class templates are lowered with default parameter values
  // even when only concrete specializations are used; validate concrete specializations only.
  if (current_class_.IsValid() && IsUnspecializedTemplate(current_class_)) {
    return OkStatus();
  }

  auto format_class_vif_field = [&](ClassId cid, std::string_view fname) -> std::string {
    ClassId walk = cid;
    for (uint32_t g = 0u; g < 32u && walk.IsValid() && walk.Index() < design_.classes.size();
         ++g) {
      const lang::VarDecl* ast_field = nullptr;
      if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
        for (const lang::VarDecl& f : class_ast_by_id_[walk.Index()]->fields) {
          if (f.name == fname) {
            ast_field = &f;
            break;
          }
        }
      }
      if (ast_field != nullptr) {
        if (ast_field->type.kind == lang::BaseTypeKind::kVirtualInterface) {
          if (ast_field->type.class_param_args.empty()) {
            return {ast_field->type.type_name.data(), ast_field->type.type_name.size()};
          }
          const ScopedClassCtx cls_guard(current_class_, walk);
          const ScopedPkgCtx pkg_guard(
              current_pkg_ctx_,
              (walk.Index() < class_pkg_by_id_.size()) ? class_pkg_by_id_[walk.Index()]
                                                       : std::string{});
          const ScopedActiveLocalFrame fb_guard(nullptr);
          const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, nullptr, std::nullopt);
          const ScopedValue imp_guard(
              active_local_imports_,
              static_cast<const std::vector<lang::ImportDecl>*>(nullptr));
          const ScopedValue td_guard(block_typedefs_,
                                     std::unordered_map<std::string, lang::ResolvedType>{});
          std::optional<size_t> owner_sidx = sidx;
          if (walk.Index() < class_owner_inst_by_id_.size()) {
            if (const lang::ElaboratedInstance* owner_inst =
                    class_owner_inst_by_id_[walk.Index()];
                owner_inst != nullptr) {
              if (const auto sit = scope_by_elab_.find(owner_inst); sit != scope_by_elab_.end()) {
                owner_sidx = sit->second;
              }
            } else {
              owner_sidx = std::nullopt;
            }
          }
          return FormatVirtualInterfaceTypeQuick(ast_field->type, owner_sidx);
        }
        if (walk.Index() < class_field_types_.size()) {
          if (const auto fit = class_field_types_[walk.Index()].find(std::string(fname));
              fit != class_field_types_[walk.Index()].end() &&
              fit->second.kind == lang::BaseTypeKind::kVirtualInterface) {
            return fit->second.type_name;
          }
        }
        // Shadowed in `walk` by a non-virtual-interface field: stop walking base classes.
        return {};
      }
      walk = design_.classes[walk.Index()].base_class;
    }
    return {};
  };

  auto lookup_pkg_vif = [&](const std::string& pname, const std::string& vname) -> std::string {
    if (const auto pit = pkg_signals_.find(pname); pit != pkg_signals_.end()) {
      if (const auto sit = pit->second.find(vname); sit != pit->second.end()) {
        if (const auto* rt = FindSignalType(sit->second);
            rt != nullptr && rt->kind == lang::BaseTypeKind::kVirtualInterface) {
          return rt->type_name;
        }
      }
    }
    return {};
  };

  auto resolve_vif_type = [&](const lang::Expr& expr) -> std::string {
    const lang::Expr* base = &expr;
    bool had_index = false;
    while (const auto* ix = std::get_if<lang::IndexExpr>(&base->node)) {
      if (ix->base == nullptr) {
        break;
      }
      had_index = true;
      base = ix->base.get();
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&base->node); id != nullptr) {
      if (!id->package_scope.empty() || !id->scope_chain.empty()) {
        if (const auto cid = ResolveScopedClassTarget(*id, sidx); cid.has_value()) {
          return format_class_vif_field(*cid, id->name);
        }
        if (!id->package_scope.empty()) {
          return lookup_pkg_vif(id->package_scope, id->name);
        }
        return {};
      }
      if (fb != nullptr) {
        if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
          return (tit->second.kind == lang::BaseTypeKind::kVirtualInterface) ? tit->second.type_name
                                                                             : std::string{};
        }
        if (const auto stit = fb->static_types.find(id->name); stit != fb->static_types.end()) {
          return (stit->second.kind == lang::BaseTypeKind::kVirtualInterface)
                     ? stit->second.type_name
                     : std::string{};
        }
        if (fb->slot_by_name.contains(id->name) || fb->static_signals.contains(id->name)) {
          return {};
        }
      }
      if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
        if (std::string ctype = format_class_vif_field(current_class_, id->name); !ctype.empty()) {
          return ctype;
        }
        const ir::SimClassDef& cur_def = design_.classes[current_class_.Index()];
        if (cur_def.field_index.contains(id->name) || cur_def.static_fields.contains(id->name)) {
          return {};
        }
      }
      if (sidx.has_value()) {
        if (const auto* st = LookupScopeSignalType(*sidx, id->name);
            st != nullptr && st->kind == lang::BaseTypeKind::kVirtualInterface) {
          return st->type_name;
        }
        if (had_index) {
          if (const auto* aet = LookupScopeArrayElemType(*sidx, id->name);
              aet != nullptr && aet->kind == lang::BaseTypeKind::kVirtualInterface) {
            return aet->type_name;
          }
        }
      }
      if (!current_pkg_ctx_.empty()) {
        if (std::string pt = lookup_pkg_vif(current_pkg_ctx_, id->name); !pt.empty()) {
          return pt;
        }
      }
      return lookup_pkg_vif("$unit", id->name);
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&base->node);
        mem != nullptr && mem->base != nullptr) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
          cdef != nullptr) {
        return format_class_vif_field(cdef->id, mem->member);
      }
    }
    return {};
  };

  const std::string lhs_vif_type = resolve_vif_type(lhs_expr);
  if (lhs_vif_type.empty() || lhs_vif_type.find("#(") == std::string::npos) {
    return OkStatus();
  }
  if (std::holds_alternative<lang::NullExpr>(rhs_expr.node)) {
    return OkStatus();
  }

  const std::string lhs_base = StripIfaceParams(lhs_vif_type);
  const lang::ElaboratedInstance* rhs_inst = nullptr;
  if (const auto res = ResolveHierarchicalIfaceExpr(rhs_expr, sidx, fb, true, true);
      res.has_value()) {
    if (const auto sample = SampleTargetScope(*res); sample.has_value()) {
      rhs_inst = scopes_[*sample].elab;
    }
  }
  if (rhs_inst != nullptr) {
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
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("incompatible parameterized virtual interface assignment: expected '{}', got "
                      "'{}'",
                      lhs_vif_type, rhs_canon),
          loc));
    }
    return OkStatus();
  }

  const std::string rhs_vif_type = resolve_vif_type(rhs_expr);
  if (rhs_vif_type.empty() || rhs_vif_type.find("#(") == std::string::npos) {
    return OkStatus();
  }
  if (StripIfaceParams(rhs_vif_type) != lhs_base) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("incompatible virtual interface assignment: expected '{}', got '{}'",
                    lhs_vif_type, rhs_vif_type),
        loc));
  }
  if (rhs_vif_type != lhs_vif_type) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("incompatible parameterized virtual interface assignment: expected '{}', got "
                    "'{}'",
                    lhs_vif_type, rhs_vif_type),
        loc));
  }
  return OkStatus();
}

std::string Lowerer::FormatVirtualInterfaceTypeQuick(const lang::DataType& dt,
                                                     std::optional<size_t> sidx) const {
  if (dt.class_param_args.empty()) {
    return {dt.type_name.data(), dt.type_name.size()};
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());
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
      } else if (auto lv = EvalStaticLogic(*arg.expr_val, eval_sidx); lv.has_value()) {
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
        if (auto lv = EvalStaticLogic(*p.default_value, eval_sidx); lv.has_value()) {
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
  auto by_name = [&](std::string_view raw) -> std::optional<size_t> {
    if (raw.empty()) {
      return std::nullopt;
    }
    const auto it = iface_scope_by_module_.find(StripIfaceParams(raw));
    return (it != iface_scope_by_module_.end()) ? std::optional<size_t>(it->second) : std::nullopt;
  };
  if (const auto res = ResolveHierarchicalIfaceExpr(base_expr, sidx, fb, true, true);
      res.has_value()) {
    if (const auto sample = SampleTargetScope(*res); sample.has_value()) {
      return *sample;
    }
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&base_expr.node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto tit = fb->type_by_name.find(id->name);
          tit != fb->type_by_name.end() &&
          tit->second.kind == lang::BaseTypeKind::kVirtualInterface) {
        return by_name(tit->second.type_name);
      }
    }
    if (const auto* f = FindClassVifField(class_ast_by_id_, design_.classes, current_class_,
                                          id->name, true);
        f != nullptr) {
      return by_name(f->type.type_name);
    }
    if (const auto* st = sidx.has_value() ? LookupScopeSignalType(*sidx, id->name) : nullptr;
        st != nullptr && st->kind == lang::BaseTypeKind::kVirtualInterface) {
      return by_name(st->type_name);
    }
    return std::nullopt;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&base_expr.node);
      mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      if (const auto* f = FindClassVifField(class_ast_by_id_, design_.classes, cdef->id,
                                            mem->member, true);
          f != nullptr) {
        return by_name(f->type.type_name);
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
    return std::nullopt;
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&base_expr.node); ix && ix->base) {
    if (const auto* aid = sidx.has_value() ? std::get_if<lang::IdentExpr>(&ix->base->node)
                                           : nullptr;
        aid != nullptr) {
      if (const auto* aet = LookupScopeArrayElemType(*sidx, aid->name);
          aet != nullptr && aet->kind == lang::BaseTypeKind::kVirtualInterface) {
        return by_name(aet->type_name);
      }
    }
    return FindInterfaceScopeForExpr(*ix->base, sidx, fb);
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
