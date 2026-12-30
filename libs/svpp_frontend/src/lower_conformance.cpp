/**
 * @file lower_conformance.cpp
 * @brief Hierarchical scope resolution, struct AST type lookup, typedef unpacked dimensions, and
 * struct defaults.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

const lang::DataType* FindTypedefAstInItems(const std::vector<lang::ModuleItem>& items,
                                            std::string_view name) {
  for (const lang::ModuleItem& it : items) {
    if (const auto* td = std::get_if<lang::TypedefDecl>(&it.node); td != nullptr) {
      if (td->name == name) {
        return &td->type;
      }
    }
  }
  return nullptr;
}

const lang::DataType* FindVarAstInItems(const std::vector<lang::ModuleItem>& items,
                                        std::string_view name) {
  for (const lang::ModuleItem& it : items) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd != nullptr) {
      if (vd->name == name) {
        return &vd->type;
      }
    }
  }
  return nullptr;
}

std::optional<size_t> WalkDownScopePath(const std::vector<ScopeContext>& scopes, size_t start_sidx,
                                        const std::vector<std::string>& segs, size_t start_idx) {
  size_t cur = start_sidx;
  for (size_t i = start_idx; i < segs.size(); ++i) {
    bool matched = false;
    std::string acc;
    for (size_t j = i; j < segs.size(); ++j) {
      if (!acc.empty()) {
        acc.push_back('.');
      }
      acc += segs[j];
      if (const auto cit = scopes[cur].child_scopes.find(acc);
          cit != scopes[cur].child_scopes.end()) {
        cur = cit->second;
        i = j;
        matched = true;
        break;
      }
    }
    if (!matched) {
      return std::nullopt;
    }
  }
  return cur;
}

std::optional<size_t> TryWalkScopeFromGenPrefix(const std::vector<ScopeContext>& scopes,
                                                size_t start_sidx, std::string_view active_prefix,
                                                const std::vector<std::string>& segs) {
  if (!active_prefix.empty()) {
    std::string_view pfx = active_prefix;
    while (!pfx.empty()) {
      std::vector<std::string> prefixed;
      prefixed.reserve(segs.size() + 1u);
      prefixed.emplace_back(pfx);
      prefixed.insert(prefixed.end(), segs.begin(), segs.end());
      if (const auto res = WalkDownScopePath(scopes, start_sidx, prefixed, 0u); res.has_value()) {
        return res;
      }
      const size_t dot = pfx.rfind('.');
      if (dot == std::string_view::npos) {
        break;
      }
      pfx = pfx.substr(0u, dot);
    }
  }
  return WalkDownScopePath(scopes, start_sidx, segs, 0u);
}

std::string_view GenPrefixOfInst(std::string_view inst_name) noexcept {
  const size_t dot = inst_name.rfind('.');
  return (dot == std::string_view::npos) ? std::string_view{} : inst_name.substr(0u, dot);
}

}  // namespace

void Lowerer::BuildPackageTypedefIndices() {
  for (const auto& [pname, ptds] : elab_.package_typedefs) {
    (void)pname;
    for (const auto& [tname, trt] : ptds) {
      all_package_typedefs_.try_emplace(tname, &trt);
    }
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl == nullptr) {
      continue;
    }
    auto& by_pkg = pkg_typedef_asts_by_pkg_[pname];
    auto& imp_idx = pkg_imports_by_pkg_[pname];
    auto& oob_by_cls = pkg_oob_methods_by_class_[pname];
    for (const lang::ModuleItem& pitem : pdecl->items) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node); td != nullptr) {
        if (td->type.kind == lang::BaseTypeKind::kNamed && td->type.package_name.empty() &&
            td->type.type_name == td->name && td->type.class_param_args.empty()) {
          continue;
        }
        by_pkg.try_emplace(td->name, td);
        pkg_typedef_ast_by_name_.try_emplace(td->name, td);
        if (!td->unpacked_dims.empty()) {
          pkg_typedef_udims_by_name_.try_emplace(td->name, td);
        }
      } else if (const auto* imp = std::get_if<lang::ImportDecl>(&pitem.node); imp != nullptr) {
        imp_idx.imports.push_back(imp);
      } else if (const auto* exp = std::get_if<lang::PackageExportDecl>(&pitem.node);
                 exp != nullptr) {
        imp_idx.exports.push_back(exp);
      } else if (const auto* sub = std::get_if<lang::SubprogramDecl>(&pitem.node); sub != nullptr) {
        if (const size_t sep = sub->name.find("::"); sep != std::string::npos) {
          oob_by_cls[sub->name.substr(0u, sep)].push_back(sub);
        }
      }
    }
  }
  auto& unit_tds = pkg_typedef_asts_by_pkg_["$unit"];
  for (const lang::ModuleItem& uitem : unit_items_) {
    if (const auto* td = std::get_if<lang::TypedefDecl>(&uitem.node); td != nullptr) {
      if (td->type.kind == lang::BaseTypeKind::kNamed && td->type.package_name.empty() &&
          td->type.type_name == td->name && td->type.class_param_args.empty()) {
        continue;
      }
      unit_tds.try_emplace(td->name, td);
      pkg_typedef_ast_by_name_.try_emplace(td->name, td);
      if (!td->unpacked_dims.empty()) {
        pkg_typedef_udims_by_name_.try_emplace(td->name, td);
      }
    }
  }
}

Result<ir::IrExprPtr> Lowerer::LowerCalleeDefaultArg(const PendingSubprogram& ps,
                                                     const lang::Expr& expr,
                                                     const lang::ResolvedType* arg_hint) {
  const std::string callee_pkg =
      !ps.pkg_name.empty()
          ? ps.pkg_name
          : ((ps.owner_class.IsValid() && ps.owner_class.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[ps.owner_class.Index()]
                 : std::string{});
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, callee_pkg);
  const ScopedClassCtx cls_guard(current_class_, ps.owner_class);
  const ScopedActiveLocalFrame fb_guard(nullptr);
  const ScopedValue td_guard(block_typedefs_,
                             std::unordered_map<std::string, lang::ResolvedType>{});
  std::vector<lang::ImportDecl> callee_imps;
  if (ps.decl != nullptr && !ps.decl->local_imports.empty()) {
    callee_imps.assign(ps.decl->local_imports.begin(), ps.decl->local_imports.end());
  }
  const ScopedValue imp_guard(active_local_imports_,
                              callee_imps.empty()
                                  ? static_cast<const std::vector<lang::ImportDecl>*>(nullptr)
                                  : &callee_imps);
  return LowerExpr(expr, ps.scope_idx, nullptr, arg_hint, callee_pkg);
}

std::optional<size_t> Lowerer::ResolveHierarchicalScopeTarget(const lang::Expr& expr,
                                                              std::optional<size_t> sidx,
                                                              const LocalFrameBuilder* fb) const {
  std::vector<std::string> segs;
  bool is_rooted = false;
  if (!CollectHierarchicalPath(expr, sidx, segs, is_rooted) || segs.empty()) {
    return std::nullopt;
  }
  const std::string& head = segs[0];
  auto matches_scope = [](const lang::ElaboratedInstance& e, std::string_view n) noexcept {
    return e.inst_name == n || e.module_name == n || LogicalModuleName(e.module_name) == n;
  };

  if (is_rooted) {
    for (const size_t r : root_scope_indices_) {
      if (scopes_[r].elab != nullptr && matches_scope(*scopes_[r].elab, head)) {
        if (const auto res = WalkDownScopePath(scopes_, r, segs, 1u); res.has_value()) {
          MarkNonLocalRef();
          return res;
        }
      }
    }
    return std::nullopt;
  }

  // 1. Direct downward lookup from current scope (honoring active generate block prefix).
  if (sidx.has_value() && *sidx < scopes_.size()) {
    const std::string_view active_pfx = (active_gen_ctx_ != nullptr)
                                            ? std::string_view(active_gen_ctx_->prefix)
                                            : std::string_view{};
    if (const auto res = TryWalkScopeFromGenPrefix(scopes_, *sidx, active_pfx, segs);
        res.has_value()) {
      MarkNonLocalRef();
      return res;
    }
  }

  // Check if `head` is shadowed by a local/signal/class-field variable before doing
  // upward/root hierarchical scope search (IEEE 1800-2023 §23.7 / §23.8).
  if (fb != nullptr && (fb->slot_by_name.contains(head) || fb->static_signals.contains(head))) {
    return std::nullopt;
  }
  if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
    const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
    if (cdef.field_index.contains(head) || cdef.static_fields.contains(head)) {
      return std::nullopt;
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size()) {
    const ScopeContext& sc = scopes_[*sidx];
    if (sc.inout_aliases.contains(head) || LookupScopeSignal(*sidx, head).has_value() ||
        LookupScopeArray(*sidx, head).has_value()) {
      return std::nullopt;
    }
  }

  // 2. Upward search through enclosing instance chain (IEEE 1800-2023 §23.8).
  if (sidx.has_value()) {
    std::optional<size_t> walk = sidx;
    std::string_view prev_gen_pfx;
    for (uint32_t guard = 0; guard < 128u && walk.has_value(); ++guard) {
      const ScopeContext& sc = scopes_[*walk];
      if (sc.elab != nullptr && matches_scope(*sc.elab, head)) {
        if (const auto res = WalkDownScopePath(scopes_, *walk, segs, 1u); res.has_value()) {
          MarkNonLocalRef();
          return res;
        }
      }
      if (*walk != *sidx) {
        if (const auto res = TryWalkScopeFromGenPrefix(scopes_, *walk, prev_gen_pfx, segs);
            res.has_value()) {
          MarkNonLocalRef();
          return res;
        }
      }
      prev_gen_pfx =
          (sc.elab != nullptr) ? GenPrefixOfInst(sc.elab->inst_name) : std::string_view{};
      walk = sc.parent_ctx_idx;
    }
  }

  // 3. Top-level root module/instance name (IEEE 1800-2023 §23.6).
  for (const size_t r : root_scope_indices_) {
    if (scopes_[r].elab != nullptr && matches_scope(*scopes_[r].elab, head)) {
      if (const auto res = WalkDownScopePath(scopes_, r, segs, 1u); res.has_value()) {
        MarkNonLocalRef();
        return res;
      }
    }
  }
  return std::nullopt;
}

const lang::DataType* Lowerer::FindStructAstDataType(const lang::DataType* ast_dt,
                                                     const lang::ResolvedType& rt,
                                                     std::optional<size_t> sidx,
                                                     std::string_view var_name) const {
  auto resolve_named = [&](std::string_view tname,
                           std::string_view pkg_name) -> const lang::DataType* {
    if (tname.empty()) {
      return nullptr;
    }
    const std::string tkey(tname);
    if (!pkg_name.empty()) {
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(std::string(pkg_name));
          pit != pkg_typedef_asts_by_pkg_.end()) {
        if (const auto tdit = pit->second.find(tkey);
            tdit != pit->second.end() && tdit->second != nullptr) {
          return &tdit->second->type;
        }
      }
    }
    if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
        scopes_[*sidx].elab->decl != nullptr) {
      if (const auto* d = FindTypedefAstInItems(scopes_[*sidx].elab->decl->items, tname);
          d != nullptr) {
        return d;
      }
    }
    if (current_class_.IsValid()) {
      const size_t ci = current_class_.Index();
      if (ci < class_ast_by_id_.size() && class_ast_by_id_[ci] != nullptr) {
        for (const lang::TypedefDecl& td : class_ast_by_id_[ci]->typedefs) {
          if (td.name == tname) {
            return &td.type;
          }
        }
      }
      if (ci < class_owner_inst_by_id_.size() && class_owner_inst_by_id_[ci] != nullptr &&
          class_owner_inst_by_id_[ci]->decl != nullptr) {
        if (const auto* d = FindTypedefAstInItems(class_owner_inst_by_id_[ci]->decl->items, tname);
            d != nullptr) {
          return d;
        }
      }
    }
    if (!current_pkg_ctx_.empty()) {
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(current_pkg_ctx_);
          pit != pkg_typedef_asts_by_pkg_.end()) {
        if (const auto tdit = pit->second.find(tkey);
            tdit != pit->second.end() && tdit->second != nullptr) {
          return &tdit->second->type;
        }
      }
    }
    if (const auto tdit = pkg_typedef_ast_by_name_.find(tkey);
        tdit != pkg_typedef_ast_by_name_.end() && tdit->second != nullptr) {
      return &tdit->second->type;
    }
    return nullptr;
  };

  const lang::DataType* cur = ast_dt;
  if (cur == nullptr && !var_name.empty() && sidx.has_value() && *sidx < scopes_.size() &&
      scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->decl != nullptr) {
    cur = FindVarAstInItems(scopes_[*sidx].elab->decl->items, var_name);
  }
  if (cur == nullptr && !rt.type_name.empty()) {
    cur = resolve_named(rt.type_name, "");
  }
  for (uint32_t guard = 0; guard < 16u && cur != nullptr; ++guard) {
    if (!cur->struct_fields.empty()) {
      return cur;
    }
    if (cur->kind == lang::BaseTypeKind::kNamed) {
      cur = resolve_named(cur->type_name, cur->package_name);
      continue;
    }
    break;
  }
  return nullptr;
}

const lang::CompactVector<lang::RangeDim>* Lowerer::LookupTypedefUnpackedDims(
    const lang::DataType& dt, std::optional<size_t> sidx) const {
  if (dt.kind != lang::BaseTypeKind::kNamed || dt.type_name.empty()) {
    return nullptr;
  }
  auto check_items =
      [&](std::span<const lang::ModuleItem> items) -> const lang::CompactVector<lang::RangeDim>* {
    for (const lang::ModuleItem& it : items) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&it.node);
          td != nullptr && td->name == dt.type_name && !td->unpacked_dims.empty()) {
        return &td->unpacked_dims;
      }
    }
    return nullptr;
  };
  if (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size()) {
    ClassId walk = current_class_;
    for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
      if (dt.package_name.empty() && walk.Index() < class_param_envs_.size()) {
        const auto& tpud = class_param_envs_[walk.Index()].type_param_unpacked_dims;
        if (const auto tpit = tpud.find(dt.type_name);
            tpit != tpud.end() && tpit->second != nullptr) {
          return tpit->second;
        }
      }
      if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
        for (const lang::TypedefDecl& td : class_ast_by_id_[walk.Index()]->typedefs) {
          if (td.name == dt.type_name && !td.unpacked_dims.empty()) {
            return &td.unpacked_dims;
          }
        }
      }
      walk = (walk.Index() < design_.classes.size()) ? design_.classes[walk.Index()].base_class
                                                     : ClassId::Invalid();
    }
  }
  auto lookup_indexed_pkg_udims =
      [&](const std::string& pname) -> const lang::CompactVector<lang::RangeDim>* {
    if (const auto pit = pkg_typedef_asts_by_pkg_.find(pname);
        pit != pkg_typedef_asts_by_pkg_.end()) {
      if (const auto tdit = pit->second.find(dt.type_name); tdit != pit->second.end() &&
                                                            tdit->second != nullptr &&
                                                            !tdit->second->unpacked_dims.empty()) {
        return &tdit->second->unpacked_dims;
      }
    }
    return nullptr;
  };
  if (!dt.package_name.empty()) {
    if (const auto* u = lookup_indexed_pkg_udims(dt.package_name); u != nullptr) {
      return u;
    }
    if (const auto cit = LookupClassByName(dt.package_name, sidx); cit.has_value()) {
      ClassId walk = *cit;
      for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
        if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
          for (const lang::TypedefDecl& td : class_ast_by_id_[walk.Index()]->typedefs) {
            if (td.name == dt.type_name && !td.unpacked_dims.empty()) {
              return &td.unpacked_dims;
            }
          }
        }
        walk = (walk.Index() < design_.classes.size()) ? design_.classes[walk.Index()].base_class
                                                       : ClassId::Invalid();
      }
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
      scopes_[*sidx].elab->decl != nullptr) {
    if (const auto* u = check_items(scopes_[*sidx].elab->decl->items); u != nullptr) {
      return u;
    }
  }
  if (!current_pkg_ctx_.empty()) {
    if (const auto* u = lookup_indexed_pkg_udims(current_pkg_ctx_); u != nullptr) {
      return u;
    }
  }
  if (!unit_items_.empty()) {
    if (const auto* u = lookup_indexed_pkg_udims("$unit"); u != nullptr) {
      return u;
    }
  }
  if (dt.package_name.empty()) {
    if (const auto uit = pkg_typedef_udims_by_name_.find(dt.type_name);
        uit != pkg_typedef_udims_by_name_.end() && uit->second != nullptr &&
        !uit->second->unpacked_dims.empty()) {
      return &uit->second->unpacked_dims;
    }
  }
  return nullptr;
}

const lang::CompactVector<lang::RangeDim>* Lowerer::EffectiveUnpackedDims(
    const lang::DataType& dt, const lang::CompactVector<lang::RangeDim>* var_udims,
    std::optional<size_t> sidx) const {
  if (var_udims != nullptr && !var_udims->empty()) {
    return var_udims;
  }
  if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
      td_udims != nullptr && !td_udims->empty()) {
    return td_udims;
  }
  return var_udims;
}

ir::HvlKind Lowerer::LookupInnerElemHvlKind(const lang::DataType& dt,
                                            const lang::CompactVector<lang::RangeDim>& var_udims,
                                            std::optional<size_t> sidx) const {
  auto classify = [](lang::RangeDim::Kind k) {
    if (k == lang::RangeDim::Kind::kQueue)
      return ir::HvlKind::kQueue;
    if (k == lang::RangeDim::Kind::kDynamic)
      return ir::HvlKind::kDynArray;
    if (k == lang::RangeDim::Kind::kAssociative)
      return ir::HvlKind::kAssocArray;
    return ir::HvlKind::kNone;
  };
  if (!var_udims.empty()) {
    if (var_udims.size() >= 2u) {
      return classify(var_udims[1].kind);
    }
    if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
        td_udims != nullptr && !td_udims->empty()) {
      return classify((*td_udims)[0].kind);
    }
  } else if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
             td_udims != nullptr && td_udims->size() >= 2u) {
    return classify((*td_udims)[1].kind);
  }
  return ir::HvlKind::kNone;
}

Logic4 Lowerer::ComputeStructDefaultInit(const lang::DataType* ast_dt, const lang::ResolvedType& rt,
                                         std::optional<size_t> sidx,
                                         std::string_view var_name) const {
  if (rt.struct_fields.empty() || rt.is_union ||
      (rt.net_kind != lang::NetKind::kNone && rt.net_kind != lang::NetKind::kUserDefined &&
       !rt.is_user_nettype)) {
    return DefaultInitForType(rt);
  }
  const lang::DataType* sdt = FindStructAstDataType(ast_dt, rt, sidx, var_name);
  Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, rt.width), rt.is_signed);
  for (size_t i = 0; i < rt.struct_fields.size(); ++i) {
    const lang::ResolvedStructField& f = rt.struct_fields[i];
    if (f.width == 0u || f.is_void) {
      continue;
    }
    Logic4 fv = f.is_real ? Logic4::Zero(64, false)
                          : (f.four_state ? Logic4::AllX(f.width, f.is_signed)
                                          : Logic4::Zero(f.width, f.is_signed));
    const lang::StructFieldDecl* ast_f =
        (sdt != nullptr && i < sdt->struct_fields.size()) ? &sdt->struct_fields[i] : nullptr;
    if (ast_f != nullptr && ast_f->default_init != nullptr) {
      if (f.is_real) {
        if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&ast_f->default_init->node);
            rl != nullptr) {
          fv = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
        } else if (auto cv = EvalStaticLogic(*ast_f->default_init, sidx.value_or(0));
                   cv.has_value()) {
          const auto iv = static_cast<int64_t>(cv->Resize(64, cv->IsSigned()).ToU64().value_or(0));
          const auto dv = static_cast<double>(iv);
          fv = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
        }
      } else if (auto cv = EvalStaticLogic(*ast_f->default_init, sidx.value_or(0));
                 cv.has_value()) {
        fv = cv->Resize(f.width, f.is_signed);
        if (!f.four_state) {
          fv = fv.ToTwoState();
        }
      }
    } else if (!f.sub_fields.empty()) {
      uint32_t unit_w = f.width;
      if (!f.packed_dims.empty()) {
        uint32_t sub_end = 0u;
        for (const lang::ResolvedStructField& sf : f.sub_fields) {
          sub_end = std::max(sub_end, sf.lsb_offset + sf.width);
        }
        if (sub_end > 0u && sub_end <= f.width) {
          unit_w = sub_end;
        }
      } else if (!f.unpacked_dims.empty() && f.packed_elem_width > 0u &&
                 f.packed_elem_width <= f.width) {
        unit_w = f.packed_elem_width;
      }
      lang::ResolvedType sub_rt;
      sub_rt.width = unit_w;
      sub_rt.is_signed = f.is_signed;
      sub_rt.four_state = f.four_state;
      sub_rt.struct_fields = f.sub_fields;
      Logic4 elem_fv = ComputeStructDefaultInit((ast_f != nullptr) ? ast_f->type.get() : nullptr,
                                                sub_rt, sidx, "");
      if (unit_w < f.width && unit_w > 0u) {
        fv = Logic4::Zero(f.width, f.is_signed);
        for (uint32_t off = 0u; off + unit_w <= f.width; off += unit_w) {
          for (uint32_t b = 0u; b < unit_w; ++b) {
            fv.SetBit(off + b, elem_fv.Bit(b));
          }
        }
      } else {
        fv = std::move(elem_fv);
      }
    }
    for (uint32_t b = 0; b < f.width && (f.lsb_offset + b) < out.Width(); ++b) {
      out.SetBit(f.lsb_offset + b, fv.Bit(b));
    }
  }
  return out;
}

namespace {

std::optional<std::string_view> RootIdentName(const lang::Expr& expr) noexcept {
  for (const lang::Expr* cur = &expr; cur != nullptr;) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node))
      return (id->package_scope.empty() && id->scope_chain.empty())
                 ? std::optional<std::string_view>(id->name)
                 : std::nullopt;
    if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node))
      cur = ix->base.get();
    else if (const auto* sl = std::get_if<lang::SliceExpr>(&cur->node))
      cur = sl->base.get();
    else if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node))
      cur = mem->base.get();
    else
      return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

Status Lowerer::CheckNotConstRefWrite(const lang::Expr& expr, const LocalFrameBuilder* fb,
                                      SourceLoc loc) const {
  if (fb == nullptr || fb->const_ref_names.empty()) {
    return OkStatus();
  }
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
    for (const lang::ExprPtr& el : cat->elements) {
      SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*el, fb, loc));
    }
    return OkStatus();
  }
  if (const auto* se = std::get_if<lang::StreamExpr>(&expr.node); se != nullptr) {
    for (const lang::ExprPtr& el : se->elements) {
      SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*el, fb, loc));
    }
    return OkStatus();
  }
  if (const auto root = RootIdentName(expr); root.has_value()) {
    if (fb->const_ref_names.contains(std::string(*root))) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("cannot modify 'const ref' argument '{}'", *root), loc));
    }
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
