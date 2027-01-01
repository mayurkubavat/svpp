/**
 * @file lower_expr_cast.cpp
 * @brief SystemVerilog explicit cast expression lowering (`const'`, `void'`, signing, builtin,
 *        typedef, `type(...)`, and parameterized size casts; IEEE 1800-2023 §6.24.1).
 */
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

template <typename NodeT>
ir::IrExprPtr MakeCastIrExpr(NodeT&& node, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::forward<NodeT>(node), .loc = loc});
}

const ir::ConstExpr* AsPlainIntConst(const ir::IrExprPtr& e) noexcept {
  const auto* c = (e != nullptr) ? std::get_if<ir::ConstExpr>(&e->node) : nullptr;
  return (c != nullptr && !c->is_unsized_fill && !c->is_real) ? c : nullptr;
}

std::optional<Logic4> TryFoldCastConst(const ir::CastIrExpr& cast) {
  if (cast.to_real || cast.to_string || cast.to_string_id || cast.from_real_to_int ||
      cast.self_determined_operand || cast.target_width == 0u || !cast.operand)
    return std::nullopt;
  std::optional<Logic4> val;
  if (const auto* c = AsPlainIntConst(cast.operand)) {
    val = c->value;
  } else if (const auto* b = std::get_if<ir::BinaryIrExpr>(&cast.operand->node);
             b && (b->op == ir::IrBinaryOp::kAdd || b->op == ir::IrBinaryOp::kSub ||
                   b->op == ir::IrBinaryOp::kMul)) {
    if (const auto *lc = AsPlainIntConst(b->lhs), *rc = AsPlainIntConst(b->rhs); lc && rc) {
      const uint32_t w = std::max({cast.target_width, lc->value.Width(), rc->value.Width()});
      const bool s = lc->value.IsSigned() && rc->value.IsSigned();
      const Logic4 lv = lc->value.Resize(w, s), rv = rc->value.Resize(w, s);
      val = b->op == ir::IrBinaryOp::kAdd
                ? lv.Add(rv)
                : (b->op == ir::IrBinaryOp::kSub ? lv.Sub(rv) : lv.Mul(rv));
    }
  }
  if (!val)
    return std::nullopt;
  Logic4 folded = val->Resize(cast.target_width, val->IsSigned())
                      .Resize(cast.target_width, cast.target_signed.value_or(val->IsSigned()));
  if (cast.to_two_state) {
    if (!folded.IsKnown())
      return std::nullopt;
    folded = folded.ToTwoState();
  }
  return folded;
}

bool TryApplyBuiltinCast(std::string_view target, ir::CastIrExpr& cast) {
  struct Spec {
    std::string_view name;
    uint32_t w;
    bool sgn, two, from_real;
  };
  static constexpr Spec kSpecs[] = {
      {"int", 32, true, true, true},       {"integer", 32, true, false, false},
      {"shortint", 16, true, true, false}, {"longint", 64, true, true, false},
      {"byte", 8, true, true, false},      {"time", 64, false, false, false},
      {"bit", 1, false, true, false},      {"logic", 1, false, false, false},
      {"reg", 1, false, false, false}};
  for (const Spec& s : kSpecs)
    if (target == s.name) {
      cast.target_width = s.w, cast.target_signed = s.sgn, cast.to_two_state = s.two,
      cast.from_real_to_int = s.from_real;
      return true;
    }
  return false;
}

bool IsResolvedCastType(const lang::ResolvedType& r) noexcept {
  return r.kind != lang::BaseTypeKind::kNamed || !r.struct_fields.empty() ||
         !r.enum_members.empty();
}

bool IsSelfForwardTypedef(const lang::TypedefDecl& td) noexcept {
  return td.type.kind == lang::BaseTypeKind::kNamed && td.type.package_name.empty() &&
         td.type.scope_segments.empty() && td.type.class_param_args.empty() &&
         td.type.type_name == td.name;
}

std::optional<int64_t> Logic4ToSignedI64(const Logic4& lv) noexcept {
  if (!lv.IsKnown()) return std::nullopt;
  const auto uv = lv.Resize(64u, lv.IsSigned()).ToU64();
  return uv.has_value() ? std::optional<int64_t>(static_cast<int64_t>(*uv)) : std::nullopt;
}

std::vector<std::string_view> SplitQualifiedCastName(std::string_view name) {
  std::vector<std::string_view> parts;
  for (size_t pos = 0u; pos <= name.size();) {
    const size_t sep = name.find("::", pos);
    if (sep == std::string_view::npos) {
      parts.push_back(name.substr(pos));
      break;
    }
    parts.push_back(name.substr(pos, sep - pos));
    pos = sep + 2u;
  }
  return parts;
}

}  // namespace

uint32_t PackedLeafWidth(const lang::ResolvedType& rt) noexcept {
  uint64_t rem = std::max<uint32_t>(1u, rt.width);
  for (const auto& [hi, lo] : rt.packed_dims) {
    const uint64_t diff =
        (hi >= lo) ? static_cast<uint64_t>(static_cast<int64_t>(hi) - static_cast<int64_t>(lo))
                   : static_cast<uint64_t>(static_cast<int64_t>(lo) - static_cast<int64_t>(hi));
    const uint64_t span = diff + 1u;
    if (span == 0u || span > rem) return 1u;
    rem /= span;
  }
  return static_cast<uint32_t>(std::max<uint64_t>(1u, rem));
}

bool Lowerer::HasDirectScopeTypedef(std::string_view name, std::optional<size_t> sidx,
                                    const LocalFrameBuilder* fb) const {
  if (name.empty()) return false;
  const std::string key(name);
  auto pkg_has_typedef = [&](const std::string& p, bool direct_only) -> bool {
    bool hit = false;
    auto check = [&](const std::string& cur_p) -> bool {
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(cur_p);
          pit != pkg_typedef_asts_by_pkg_.end() && pit->second.contains(key))
        return hit = true;
      if (cur_p == "$unit")
        return elab_.unit_scope != nullptr && elab_.unit_scope->typedefs.contains(key) &&
               (hit = true);
      if (!direct_only || !elab_.packages.contains(cur_p))
        if (const auto ptit = elab_.package_typedefs.find(cur_p);
            ptit != elab_.package_typedefs.end() && ptit->second.contains(key))
          return hit = true;
      return false;
    };
    if (direct_only) {
      (void)check(p);
    } else {
      std::unordered_set<std::string> visited;
      (void)VisitPackageGraph(elab_, p, key, visited, 0u, false, check);
    }
    return hit;
  };
  auto pkg_has_val = [&](const std::string& p, bool direct_only = false) -> bool {
    bool hit = false;
    auto check = [&](const std::string& cur_p) -> bool {
      if (const auto ppit = elab_.package_params.find(cur_p);
          ppit != elab_.package_params.end() && ppit->second.contains(key))
        return hit = true;
      if (const auto peit = elab_.package_enums.find(cur_p);
          peit != elab_.package_enums.end() && peit->second.contains(key))
        return hit = true;
      return false;
    };
    if (direct_only) {
      (void)check(p);
    } else {
      std::unordered_set<std::string> visited;
      (void)VisitPackageGraph(elab_, p, key, visited, 0u, false, check);
    }
    return hit;
  };

  // 1. Block / subprogram scope: local typedefs vs local value parameters, then local imports.
  if (block_typedefs_.contains(key)) return true;
  const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
  if (eff_fb != nullptr && eff_fb->local_val_params.contains(key)) return false;
  bool imp_td = false;
  bool imp_val = false;
  (void)ForEachLocalImportPkg(
      key,
      [&](const std::string& p) {
        if (pkg_has_typedef(p, false)) return imp_td = true;
        if (pkg_has_val(p)) return imp_val = true;
        return false;
      },
      eff_fb);
  if (imp_td) return true;
  if (imp_val) return false;

  // 2. Class scope (current class, bases, enclosing classes, class-local imports).
  auto check_cls = [&](ClassId cid) -> std::optional<bool> {
    if (!cid.IsValid()) return std::nullopt;
    if (cid.Index() < class_param_envs_.size()) {
      const auto& pe = class_param_envs_[cid.Index()];
      if (pe.typedefs.contains(key) || pe.type_params.contains(key)) return true;
      if (pe.val_params.contains(key)) return false;
    }
    if (cid.Index() < class_ast_by_id_.size() && class_ast_by_id_[cid.Index()] != nullptr) {
      for (const lang::TypedefDecl& td : class_ast_by_id_[cid.Index()]->typedefs)
        if (td.name == key && !IsSelfForwardTypedef(td)) return true;
    }
    return std::nullopt;
  };
  if (current_class_.IsValid()) {
    ClassId w = current_class_;
    for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size();
         w = design_.classes[w.Index()].base_class, ++g) {
      if (const auto r = check_cls(w); r.has_value()) return *r;
    }
    std::optional<bool> enc_res;
    (void)ForEachEnclosingClass(current_class_, [&](ClassId enc) {
      enc_res = check_cls(enc);
      return enc_res.has_value();
    });
    if (enc_res.has_value()) return *enc_res;
    if (current_class_.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[current_class_.Index()] != nullptr) {
      bool c_td = false;
      bool c_val = false;
      (void)ForEachImportPkg(&class_ast_by_id_[current_class_.Index()]->imports, key,
                             [&](const std::string& p) {
                               if (pkg_has_typedef(p, false)) return c_td = true;
                               if (pkg_has_val(p)) return c_val = true;
                               return false;
                             });
      if (c_td) return true;
      if (c_val) return false;
    }
  }

  // 3. Module / generate scope.
  const lang::ElaboratedInstance* mod_elab = nullptr;
  if (current_pkg_ctx_.empty()) {
    if (sidx.has_value() && *sidx < scopes_.size()) {
      mod_elab = scopes_[*sidx].elab;
    } else if (current_class_.IsValid() &&
               current_class_.Index() < class_owner_inst_by_id_.size()) {
      mod_elab = class_owner_inst_by_id_[current_class_.Index()];
    }
  }
  if (mod_elab != nullptr) {
    if (active_gen_ctx_ != nullptr && active_gen_ctx_->params.contains(key)) return false;
    if (mod_elab->decl != nullptr) {
      for (const lang::ModuleItem& it : mod_elab->decl->items) {
        if (const auto* td = std::get_if<lang::TypedefDecl>(&it.node);
            td != nullptr && td->name == key && !IsSelfForwardTypedef(*td)) {
          return true;
        }
      }
    }
    const auto& body = mod_elab->Body();
    if (body.params.contains(key) || body.enum_constants.contains(key)) return false;
    if (body.typedefs.contains(key)) return true;
    if (mod_elab->decl != nullptr) {
      for (const bool wild : {false, true}) {
        for (size_t i = mod_elab->decl->items.size(); i-- > 0u;) {
          const auto* imp = std::get_if<lang::ImportDecl>(&mod_elab->decl->items[i].node);
          if (imp == nullptr || (wild ? (imp->symbol_name != "*") : (imp->symbol_name != key)))
            continue;
          if (pkg_has_typedef(imp->package_name, false)) return true;
          if (pkg_has_val(imp->package_name)) return false;
        }
      }
    }
  }

  // 4. Package scope (`eff_pkg`).
  const std::string eff_pkg =
      !current_pkg_ctx_.empty()
          ? current_pkg_ctx_
          : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[current_class_.Index()]
                 : std::string{});
  if (!eff_pkg.empty()) {
    if (pkg_has_typedef(eff_pkg, true)) return true;
    if (pkg_has_val(eff_pkg, true)) return false;
    if (const auto iit = pkg_imports_by_pkg_.find(eff_pkg); iit != pkg_imports_by_pkg_.end()) {
      const auto& imps = iit->second.imports;
      for (const bool wild : {false, true}) {
        for (size_t i = imps.size(); i-- > 0u;) {
          const lang::ImportDecl* imp = imps[i];
          if (wild ? (imp->symbol_name != "*") : (imp->symbol_name != key)) continue;
          if (pkg_has_typedef(imp->package_name, false)) return true;
          if (pkg_has_val(imp->package_name)) return false;
        }
      }
    }
  }

  // 5. `$unit` scope.
  if (pkg_has_typedef("$unit", true)) return true;
  if (elab_.unit_scope != nullptr &&
      (elab_.unit_scope->params.contains(key) || elab_.unit_scope->enum_constants.contains(key)))
    return false;
  bool u_td = false;
  (void)ForEachImportPkg(&elab_.unit_imports, key, [&](const std::string& p) {
    if (pkg_has_typedef(p, false)) return u_td = true;
    return pkg_has_val(p);
  });
  return u_td;
}

std::optional<int64_t> Lowerer::TryEvalCastWidthIdent(const lang::CastExpr& node,
                                                      std::optional<size_t> sidx,
                                                      const LocalFrameBuilder* fb,
                                                      SourceLoc loc) const {
  if (node.target_type.empty()) return std::nullopt;
  auto lookup_cls_val = [&](ClassId cid, std::string_view sym) -> std::optional<int64_t> {
    ClassId cur = cid;
    for (uint32_t g = 0u; g < 32u && cur.IsValid() && cur.Index() < design_.classes.size();
         ++g, cur = design_.classes[cur.Index()].base_class) {
      if (cur.Index() >= class_param_envs_.size()) continue;
      const auto& pe = class_param_envs_[cur.Index()];
      const std::string sk(sym);
      if (pe.typedefs.contains(sk) || pe.type_params.contains(sk)) return std::nullopt;
      if (const auto vit = pe.val_params.find(sk); vit != pe.val_params.end())
        return Logic4ToSignedI64(vit->second);
    }
    return std::nullopt;
  };
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  if (!node.scope_chain.empty()) {
    if (const auto scid = ResolveScopedClassChain(node.scope_chain, node.package_scope, sidx, loc);
        scid.has_value()) {
      return lookup_cls_val(*scid, node.target_type);
    }
    if (node.scope_chain.size() == 1u) {
      const std::string eff_pkg = !node.package_scope.empty() ? std::string(node.package_scope)
                                                              : node.scope_chain[0].name;
      lang::Expr w_id{.node = lang::IdentExpr{.package_scope = lang::CompactString(eff_pkg),
                                              .name = node.target_type},
                      .loc = loc};
      if (auto ev = EvalStaticI64(w_id, eval_sidx, fb); ev.has_value()) return *ev;
    }
    return std::nullopt;
  }
  const auto parts = SplitQualifiedCastName(node.target_type);
  if (parts.size() >= 2u) {
    lang::IdentExpr wid;
    wid.name = lang::CompactString(parts.back());
    if (parts.size() == 2u) wid.package_scope = lang::CompactString(parts[0]);
    for (size_t i = 0u; i + 1u < parts.size(); ++i)
      wid.scope_chain.push_back(lang::ScopeSegment{.name = std::string(parts[i])});
    if (const auto scid = ResolveScopedClassChain(wid.scope_chain, {}, sidx, loc); scid.has_value())
      if (auto v = lookup_cls_val(*scid, wid.name); v.has_value()) return *v;
    lang::Expr w_id{.node = std::move(wid), .loc = loc};
    if (auto ev = EvalStaticI64(w_id, eval_sidx, fb); ev.has_value()) return *ev;
    return std::nullopt;
  }
  if (!node.package_scope.empty()) {
    if (const auto scid = ResolveScopedClassChain(node.scope_chain, node.package_scope, sidx, loc);
        scid.has_value()) {
      if (auto v = lookup_cls_val(*scid, node.target_type); v.has_value()) return *v;
    }
  }
  lang::Expr w_id{
      .node = lang::IdentExpr{.package_scope = node.package_scope, .name = node.target_type},
      .loc = loc};
  if (auto ev = EvalStaticI64(w_id, eval_sidx, fb); ev.has_value()) return *ev;
  return std::nullopt;
}

Lowerer::ResolvedCastTarget Lowerer::ResolveNamedCastTarget(const lang::CastExpr& node,
                                                            std::optional<size_t> sidx,
                                                            const LocalFrameBuilder* fb,
                                                            SourceLoc loc) const {
  ResolvedCastTarget out;
  auto lookup_scoped_cls = [&](ClassId cid, std::string_view sym) -> bool {
    ClassId cur = cid;
    const std::string sk(sym);
    for (uint32_t g = 0u; g < 32u && cur.IsValid() && cur.Index() < design_.classes.size();
         ++g, cur = design_.classes[cur.Index()].base_class) {
      if (cur.Index() >= class_param_envs_.size()) continue;
      const auto& pe = class_param_envs_[cur.Index()];
      if (const auto it = pe.typedefs.find(sk); it != pe.typedefs.end()) {
        out.kind = ResolvedCastTarget::Kind::kType, out.type = it->second;
        return true;
      }
      if (const auto tit = pe.type_params.find(sk); tit != pe.type_params.end()) {
        out.kind = ResolvedCastTarget::Kind::kType, out.type = tit->second;
        return true;
      }
      if (const auto vit = pe.val_params.find(sk); vit != pe.val_params.end()) {
        if (auto sv = Logic4ToSignedI64(vit->second); sv.has_value()) {
          out.kind = ResolvedCastTarget::Kind::kWidth, out.width = *sv;
        }
        return true;
      }
    }
    if (cid.Index() < design_.classes.size() &&
        design_.class_by_name.contains(design_.classes[cid.Index()].name + "::" + sk)) {
      out.kind = ResolvedCastTarget::Kind::kClassHandle;
      return true;
    }
    return false;
  };

  if (!node.scope_chain.empty()) {
    if (const auto scid = ResolveScopedClassChain(node.scope_chain, node.package_scope, sidx, loc);
        scid.has_value()) {
      (void)lookup_scoped_cls(*scid, node.target_type);
      return out;
    }
    if (node.scope_chain.size() == 1u) {
      const std::string eff_pkg = !node.package_scope.empty() ? std::string(node.package_scope)
                                                              : node.scope_chain[0].name;
      lang::DataType pkg_dt{.kind = lang::BaseTypeKind::kNamed,
                            .type_name = lang::CompactString(node.target_type),
                            .package_name = lang::CompactString(eff_pkg)};
      lang::ResolvedType rt = ResolveDataTypeFull(pkg_dt, sidx);
      if (IsResolvedCastType(rt)) {
        out.kind = ResolvedCastTarget::Kind::kType, out.type = std::move(rt);
        return out;
      }
      if (LookupClassByName(rt.type_name, sidx) ||
          LookupClassByName(node.target_type, sidx, eff_pkg)) {
        out.kind = ResolvedCastTarget::Kind::kClassHandle;
        return out;
      }
      if (auto w = TryEvalCastWidthIdent(node, sidx, fb, loc); w.has_value()) {
        out.kind = ResolvedCastTarget::Kind::kWidth, out.width = *w;
        return out;
      }
    }
    return out;
  }

  const auto parts = SplitQualifiedCastName(node.target_type);
  if (parts.size() >= 2u || !node.package_scope.empty()) {
    const std::string eff_pkg =
        (parts.size() == 2u) ? std::string(parts[0]) : std::string(node.package_scope);
    const std::string eff_sym(parts.back());
    if (parts.size() <= 2u) {
      lang::DataType pkg_dt{.kind = lang::BaseTypeKind::kNamed,
                            .type_name = lang::CompactString(eff_sym),
                            .package_name = lang::CompactString(eff_pkg)};
      lang::ResolvedType rt = ResolveDataTypeFull(pkg_dt, sidx);
      if (IsResolvedCastType(rt)) {
        out.kind = ResolvedCastTarget::Kind::kType, out.type = std::move(rt);
        return out;
      }
      if (LookupClassByName(rt.type_name, sidx) || LookupClassByName(eff_sym, sidx, eff_pkg)) {
        out.kind = ResolvedCastTarget::Kind::kClassHandle;
        return out;
      }
    }
    std::vector<lang::ScopeSegment> segs;
    if (parts.size() >= 2u) {
      for (size_t i = 0u; i + 1u < parts.size(); ++i)
        segs.push_back(lang::ScopeSegment{.name = std::string(parts[i])});
    }
    if (const auto scid = ResolveScopedClassChain(
            segs, parts.size() >= 2u ? std::string_view{} : std::string_view(node.package_scope),
            sidx, loc);
        scid.has_value()) {
      if (lookup_scoped_cls(*scid, eff_sym)) return out;
    }
    if (auto w = TryEvalCastWidthIdent(node, sidx, fb, loc); w.has_value()) {
      out.kind = ResolvedCastTarget::Kind::kWidth, out.width = *w;
      return out;
    }
    return out;
  }

  // Unqualified identifier cast: check direct-scope typedefs BEFORE parameter width evaluation
  // so a local/scope typedef isn't misread as a width ident and a param isn't shadowed by an
  // unrelated package's typedef.
  lang::DataType named_dt{.kind = lang::BaseTypeKind::kNamed,
                          .type_name = lang::CompactString(node.target_type)};
  if (HasDirectScopeTypedef(node.target_type, sidx, fb)) {
    lang::ResolvedType rt = ResolveDataTypeFull(named_dt, sidx);
    if (IsResolvedCastType(rt)) {
      out.kind = ResolvedCastTarget::Kind::kType, out.type = std::move(rt);
      return out;
    }
  }
  if (auto w = TryEvalCastWidthIdent(node, sidx, fb, loc); w.has_value()) {
    out.kind = ResolvedCastTarget::Kind::kWidth, out.width = *w;
    return out;
  }
  lang::ResolvedType rt = ResolveDataTypeFull(named_dt, sidx);
  if (IsResolvedCastType(rt)) {
    out.kind = ResolvedCastTarget::Kind::kType, out.type = std::move(rt);
    return out;
  }
  if (LookupClassByName(rt.type_name, sidx) || LookupClassByName(node.target_type, sidx)) {
    out.kind = ResolvedCastTarget::Kind::kClassHandle;
    return out;
  }
  out.type = std::move(rt);
  return out;
}

std::optional<lang::ResolvedType> Lowerer::ResolveCastPackedType(const lang::CastExpr& node,
                                                                 std::optional<size_t> sidx,
                                                                 const LocalFrameBuilder* fb,
                                                                 const std::string& /*pkg_ctx*/,
                                                                 SourceLoc loc) const {
  auto make_flat = [](uint32_t w, bool sgn, bool four_state) {
    lang::ResolvedType rt;
    rt.kind = four_state ? lang::BaseTypeKind::kLogic : lang::BaseTypeKind::kBit;
    rt.width = std::max<uint32_t>(1u, w);
    rt.msb = static_cast<int32_t>(rt.width - 1u);
    rt.lsb = 0;
    rt.is_signed = sgn;
    rt.four_state = four_state;
    rt.is_packed = true;
    return rt;
  };
  auto resolve_type_op_ident = [&](const lang::Expr& te) -> std::optional<lang::ResolvedType> {
    const auto* id = std::get_if<lang::IdentExpr>(&te.node);
    if (!id || !id->scope_chain.empty()) return std::nullopt;
    if (id->package_scope.empty() && fb) {
      if (const auto it = fb->type_by_name.find(id->name); it != fb->type_by_name.end())
        return it->second;
      if (const auto sit = fb->static_types.find(id->name); sit != fb->static_types.end())
        return sit->second;
    }
    if (id->package_scope.empty() && current_class_.IsValid()) {
      for (ClassId w = current_class_; w.IsValid() && w.Index() < design_.classes.size();
           w = design_.classes[w.Index()].base_class) {
        if (w.Index() < class_field_types_.size()) {
          if (const auto cit = class_field_types_[w.Index()].find(id->name);
              cit != class_field_types_[w.Index()].end())
            return cit->second;
        }
      }
    }
    if (id->package_scope.empty() && sidx) {
      if (const auto* st = LookupScopeSignalType(*sidx, id->name); st != nullptr) return *st;
      if (scopes_[*sidx].elab != nullptr)
        if (const auto* pt = scopes_[*sidx].elab->FindParamType(id->name); pt != nullptr)
          return *pt;
    }
    lang::DataType ndt{.kind = lang::BaseTypeKind::kNamed,
                       .type_name = lang::CompactString(id->name),
                       .package_name = lang::CompactString(id->package_scope)};
    lang::ResolvedType trt = ResolveDataTypeFull(ndt, sidx);
    if (IsResolvedCastType(trt)) return trt;
    return std::nullopt;
  };
  if (node.target_type == "const" || node.target_type == "void" || node.target_type == "string" ||
      node.target_type == "real" || node.target_type == "shortreal" ||
      node.target_type == "realtime") {
    return std::nullopt;
  }
  if (node.target_type == "signed" || node.target_type == "unsigned") {
    return make_flat(1u, node.target_type == "signed", true);
  }
  if (node.target_data_type != nullptr) {
    if (node.target_data_type->is_type_op && node.target_data_type->type_op_expr != nullptr)
      return resolve_type_op_ident(*node.target_data_type->type_op_expr);
    return ResolveDataTypeFull(*node.target_data_type, sidx);
  }
  if (!node.target_type.empty()) {
    ir::CastIrExpr tmp;
    if (TryApplyBuiltinCast(node.target_type, tmp)) {
      return make_flat(tmp.target_width, tmp.target_signed.value_or(false), !tmp.to_two_state);
    }
    const ResolvedCastTarget tgt = ResolveNamedCastTarget(node, sidx, fb, loc);
    if (tgt.kind == ResolvedCastTarget::Kind::kType && tgt.type.is_packed) return tgt.type;
    if (tgt.kind == ResolvedCastTarget::Kind::kWidth && tgt.width > 0)
      return make_flat(static_cast<uint32_t>(std::min<int64_t>(tgt.width, (1LL << 24))), false,
                       true);
    return std::nullopt;
  }
  if (node.width_expr != nullptr) {
    if (const auto* top = std::get_if<lang::TypeOpExpr>(&node.width_expr->node); top != nullptr) {
      if (top->data_type != nullptr) return ResolveDataTypeFull(*top->data_type, sidx);
      if (top->expr != nullptr) return resolve_type_op_ident(*top->expr);
      return std::nullopt;
    }
    if (const auto w = EvalStaticI64(*node.width_expr, sidx.value_or(scopes_.size()), fb);
        w.has_value() && *w > 0) {
      return make_flat(static_cast<uint32_t>(std::min<int64_t>(*w, (1LL << 24))), false, true);
    }
  }
  return std::nullopt;
}

Result<ir::IrExprPtr> Lowerer::LowerCastExprExt(const lang::CastExpr& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  if (node.target_type == "const") {
    return node.operand ? LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx)
                        : MakeCastIrExpr(ir::ConstExpr{.value = Logic4::Zero(1, false)}, loc);
  }
  if (node.target_type == "void" ||
      (node.target_data_type != nullptr &&
       node.target_data_type->kind == lang::BaseTypeKind::kVoid)) {
    return node.operand ? LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx)
                        : MakeCastIrExpr(ir::ConstExpr{.value = Logic4::Zero(1, false)}, loc);
  }

  std::optional<lang::ResolvedType> type_hint;
  ir::CastIrExpr cast;
  auto apply_rt = [&](lang::ResolvedType rt, bool keep_hint, bool from_real = false) {
    if (rt.kind == lang::BaseTypeKind::kString)
      cast.to_string = true;
    else if (rt.kind == lang::BaseTypeKind::kReal)
      cast.target_width = 64, cast.to_real = true;
    else
      cast.target_width = rt.width, cast.target_signed = rt.is_signed,
      cast.to_two_state = !rt.four_state, cast.from_real_to_int = from_real;
    const bool packed_arr_pat =
        !rt.packed_dims.empty() && (rt.packed_dims.size() >= 2u || PackedLeafWidth(rt) > 1u) &&
        node.operand != nullptr && std::holds_alternative<lang::AssignPatternExpr>(node.operand->node);
    if (keep_hint || packed_arr_pat || !rt.struct_fields.empty() || !rt.enum_members.empty() ||
        rt.is_tagged_union)
      type_hint = std::move(rt);
  };
  auto apply_type_op_expr = [&](const lang::Expr& te) -> Status {
    if (const auto* id = std::get_if<lang::IdentExpr>(&te.node); id && id->scope_chain.empty()) {
      const lang::ResolvedType* rt = nullptr;
      bool shadowed_by_class_member = false;
      if (id->package_scope.empty() && fb) {
        if (const auto it = fb->type_by_name.find(id->name); it != fb->type_by_name.end())
          rt = &it->second;
        else if (const auto sit = fb->static_types.find(id->name); sit != fb->static_types.end())
          rt = &sit->second;
      }
      if (!rt && id->package_scope.empty() && current_class_.IsValid()) {
        for (ClassId w = current_class_; w.IsValid() && w.Index() < design_.classes.size();
             w = design_.classes[w.Index()].base_class) {
          if (w.Index() < class_field_types_.size()) {
            if (const auto cit = class_field_types_[w.Index()].find(id->name);
                cit != class_field_types_[w.Index()].end()) {
              rt = &cit->second;
              break;
            }
          }
          const auto& cls = design_.classes[w.Index()];
          if (cls.field_index.contains(id->name) || cls.static_fields.contains(id->name)) {
            shadowed_by_class_member = true;
            break;
          }
        }
      }
      if (!rt && !shadowed_by_class_member && id->package_scope.empty() && sidx)
        rt = LookupScopeSignalType(*sidx, id->name);
      if (!rt && !shadowed_by_class_member && id->package_scope.empty() && sidx &&
          scopes_[*sidx].elab)
        rt = scopes_[*sidx].elab->FindParamType(id->name);
      if (rt)
        return apply_rt(*rt, false), OkStatus();
      if (!shadowed_by_class_member) {
        lang::DataType ndt{.kind = lang::BaseTypeKind::kNamed,
                           .type_name = lang::CompactString(id->name),
                           .package_name = lang::CompactString(id->package_scope)};
        if (lang::ResolvedType trt = ResolveDataTypeFull(ndt, sidx);
            trt.kind != lang::BaseTypeKind::kNamed || !trt.struct_fields.empty() ||
            !trt.enum_members.empty())
          return apply_rt(std::move(trt), false), OkStatus();
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered, LowerExpr(te, sidx, fb, nullptr, pkg_ctx));
    const IrTypeSummary info = InferIrType(design_, *lowered, fb, current_class_);
    if (info.is_real || IsRealOperand(*lowered, fb))
      cast.target_width = 64, cast.to_real = true;
    else if (info.is_str)
      cast.to_string = true;
    else
      cast.target_width = info.w, cast.target_signed = info.sgn,
      cast.to_two_state = !info.four_state.value_or(IsLoweredExprFourState(*lowered, fb));
    return OkStatus();
  };

  if (node.target_type == "signed" || node.target_type == "unsigned")
    cast.target_signed = (node.target_type == "signed");
  else if (node.target_type == "real" || node.target_type == "shortreal" ||
           node.target_type == "realtime")
    cast.target_width = 64, cast.to_real = true;
  else if (node.target_type == "string")
    cast.to_string = true;
  else if (node.target_data_type != nullptr) {
    if (node.target_data_type->is_type_op && node.target_data_type->type_op_expr != nullptr) {
      SVPP_RETURN_IF_ERROR(apply_type_op_expr(*node.target_data_type->type_op_expr));
    } else {
      const bool from_real = node.target_data_type->kind == lang::BaseTypeKind::kInt &&
                             !node.target_data_type->explicit_unsigned &&
                             node.target_data_type->packed_dims.empty();
      apply_rt(ResolveDataTypeFull(*node.target_data_type, sidx), false, from_real);
    }
  } else if (!node.target_type.empty() && !TryApplyBuiltinCast(node.target_type, cast)) {
    constexpr int64_t kMaxCastWidth = (1LL << 24);
    ResolvedCastTarget tgt = ResolveNamedCastTarget(node, sidx, fb, loc);
    if (tgt.kind == ResolvedCastTarget::Kind::kClassHandle) {
      return LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx);
    }
    if (tgt.kind == ResolvedCastTarget::Kind::kType) {
      apply_rt(std::move(tgt.type), true);
    } else if (tgt.kind == ResolvedCastTarget::Kind::kWidth) {
      if (tgt.width <= 0 || tgt.width > kMaxCastWidth) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "size cast width out of valid range", loc));
      }
      cast.target_width = static_cast<uint32_t>(tgt.width);
    } else {
      apply_rt(std::move(tgt.type), true);
    }
  } else if (node.target_type.empty() && node.width_expr != nullptr) {
    if (const auto* top = std::get_if<lang::TypeOpExpr>(&node.width_expr->node); top != nullptr) {
      if (top->data_type != nullptr)
        apply_rt(ResolveDataTypeFull(*top->data_type, sidx), false);
      else if (top->expr != nullptr)
        SVPP_RETURN_IF_ERROR(apply_type_op_expr(*top->expr));
    } else {
      constexpr int64_t kMaxCastWidth = (1LL << 24);
      SVPP_ASSIGN_OR_RETURN(const int64_t w,
                            EvalStaticI64(*node.width_expr, sidx.value_or(scopes_.size()), fb));
      if (w <= 0 || w > kMaxCastWidth) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "size cast width out of valid range", loc));
      }
      cast.target_width = static_cast<uint32_t>(w);
    }
  }
  SVPP_ASSIGN_OR_RETURN(cast.operand, LowerExpr(*node.operand, sidx, fb,
                                                type_hint ? &(*type_hint) : nullptr, pkg_ctx));
  if (!type_hint)
    if (auto folded = TryFoldCastConst(cast))
      return MakeCastIrExpr(ir::ConstExpr{.value = std::move(*folded)}, loc);
  return MakeCastIrExpr(std::move(cast), loc);
}

Result<Logic4> Lowerer::EvalStaticCastLogic(const lang::CastExpr& cast, size_t sidx,
                                            const LocalFrameBuilder* fb, SourceLoc loc) const {
  auto non_int_real = [&]() -> Result<Logic4> {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "non-integral real cast", loc));
  };
  if (cast.target_type == "real" || cast.target_type == "shortreal" ||
      cast.target_type == "realtime" ||
      (cast.target_data_type != nullptr &&
       cast.target_data_type->kind == lang::BaseTypeKind::kReal))
    return non_int_real();
  SVPP_ASSIGN_OR_RETURN(Logic4 inner, EvalStaticLogic(*cast.operand, sidx, fb));
  auto apply_type_cast = [&](uint32_t w, bool sgn, bool four_state) -> Logic4 {
    const uint32_t ew = std::max<uint32_t>(1u, w);
    Logic4 res = inner.Resize(ew, inner.IsSigned()).Resize(ew, sgn);
    return !four_state ? res.ToTwoState() : res;
  };
  constexpr int64_t kMaxCastWidth = (1LL << 24);
  auto apply_size_cast = [&](int64_t w) -> Result<Logic4> {
    if (w <= 0 || w > kMaxCastWidth)
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "size cast width out of valid range", loc));
    return inner.Resize(static_cast<uint32_t>(w), inner.IsSigned());
  };
  if (cast.target_type == "const" || cast.target_type == "void") return inner;
  if (cast.target_type == "signed") return inner.Resize(inner.Width(), true);
  if (cast.target_type == "unsigned") return inner.Resize(inner.Width(), false);
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  if (cast.target_data_type != nullptr) {
    if (cast.target_data_type->is_type_op && cast.target_data_type->type_op_expr != nullptr) {
      if (const auto trt = ResolveCastPackedType(cast, opt_sidx, fb, current_pkg_ctx_, loc))
        return (trt->kind == lang::BaseTypeKind::kReal)
                   ? non_int_real()
                   : Result<Logic4>(apply_type_cast(trt->width, trt->is_signed, trt->four_state));
      return inner;
    }
    const lang::ResolvedType rt = ResolveDataTypeFull(*cast.target_data_type, opt_sidx);
    return (rt.kind == lang::BaseTypeKind::kReal)
               ? non_int_real()
               : Result<Logic4>(apply_type_cast(rt.width, rt.is_signed, rt.four_state));
  }
  if (cast.width_expr != nullptr) {
    if (std::holds_alternative<lang::TypeOpExpr>(cast.width_expr->node)) {
      if (const auto trt = ResolveCastPackedType(cast, opt_sidx, fb, current_pkg_ctx_, loc))
        return (trt->kind == lang::BaseTypeKind::kReal)
                   ? non_int_real()
                   : Result<Logic4>(apply_type_cast(trt->width, trt->is_signed, trt->four_state));
      return inner;
    }
    SVPP_ASSIGN_OR_RETURN(const int64_t w, EvalStaticI64(*cast.width_expr, sidx, fb));
    return apply_size_cast(w);
  }
  if (!cast.target_type.empty()) {
    ir::CastIrExpr tmp;
    if (TryApplyBuiltinCast(cast.target_type, tmp))
      return apply_type_cast(tmp.target_width, tmp.target_signed.value_or(false),
                             !tmp.to_two_state);
    const ResolvedCastTarget tgt = ResolveNamedCastTarget(cast, opt_sidx, fb, loc);
    if (tgt.kind == ResolvedCastTarget::Kind::kType)
      return (tgt.type.kind == lang::BaseTypeKind::kReal)
                 ? non_int_real()
                 : Result<Logic4>(
                       apply_type_cast(tgt.type.width, tgt.type.is_signed, tgt.type.four_state));
    if (tgt.kind == ResolvedCastTarget::Kind::kWidth) return apply_size_cast(tgt.width);
  }
  return inner;
}

}  // namespace svpp::frontend::detail
