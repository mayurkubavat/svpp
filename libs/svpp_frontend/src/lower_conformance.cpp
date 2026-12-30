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

std::vector<lang::ScopeSegment> BuildDataTypeScopeChain(const lang::DataType& dt);
std::optional<size_t> WalkDownScopePath(const std::vector<ScopeContext>& scopes, size_t start_sidx,
                                        const std::vector<std::string>& segs, size_t start_idx);
std::optional<size_t> TryWalkScopeFromGenPrefix(const std::vector<ScopeContext>& scopes,
                                                size_t start_sidx, std::string_view active_prefix,
                                                const std::vector<std::string>& segs);
const lang::DataType* FindVarAstInItems(const std::vector<lang::ModuleItem>& items,
                                        std::string_view name);
std::string_view GenPrefixOfInst(std::string_view inst_name) noexcept;

namespace {
struct StructAstOrigin {
  const lang::DataType* sdt = nullptr;
  ClassId cls = ClassId::Invalid();
  std::string pkg;
  std::optional<size_t> sidx;
  bool escaped = false;
};
thread_local StructAstOrigin g_last_struct_origin;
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
            td->type.scope_segments.empty() && td->type.type_name == td->name &&
            td->type.class_param_args.empty()) {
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
          td->type.scope_segments.empty() && td->type.type_name == td->name &&
          td->type.class_param_args.empty()) {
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
  const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, ps.gen_ctx.get(), ps.scope_idx);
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

Status Lowerer::LowerOrderedCallArgs(uint32_t sub_id, const std::vector<lang::ExprPtr>& ast_args,
                                     const std::vector<std::string>& arg_names,
                                     std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                     const std::string& pkg_ctx, SourceLoc loc,
                                     std::vector<ir::IrExprPtr>& out_args,
                                     std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                                     uint64_t* out_default_mask) {
  const ir::SimSubprogram& callee_sub = design_.subprograms[sub_id];
  const PendingSubprogram* callee_ps = FindSubprogramMeta(sub_id);

  const size_t n_formal = callee_sub.args.size();
  const size_t total = std::max(n_formal, ast_args.size());
  std::vector<const lang::Expr*> ordered(total, nullptr);
  std::vector<bool> bound(total, false);

  bool seen_named = false;
  size_t pos_idx = 0;
  for (size_t i = 0; i < ast_args.size(); ++i) {
    const std::string_view aname =
        (i < arg_names.size()) ? std::string_view(arg_names[i]) : std::string_view{};
    if (!aname.empty()) {
      seen_named = true;
      bool matched = false;
      for (size_t fi = 0; fi < n_formal; ++fi)
        if (callee_sub.args[fi].name == aname) {
          if (bound[fi])
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            fmt::format("duplicate argument binding for '.{}' in call to '{}'",
                                        aname, callee_sub.full_path),
                            loc));
          bound[fi] = true, ordered[fi] = ast_args[i].get(), matched = true;
          break;
        }
      if (!matched)
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("unknown named argument '.{}' in call to '{}'", aname,
                                    callee_sub.full_path),
                        loc));
    } else {
      if (seen_named)
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("positional argument after named argument in call to '{}'",
                                    callee_sub.full_path),
                        loc));
      if (pos_idx < ordered.size())
        bound[pos_idx] = true, ordered[pos_idx++] = ast_args[i].get();
    }
  }

  size_t emit_count = ast_args.size();
  for (size_t i = 0; i < ordered.size(); ++i)
    if (ordered[i] != nullptr)
      emit_count = std::max(emit_count, i + 1u);
  for (size_t i = emit_count; i < n_formal; ++i) {
    if (callee_sub.args[i].dir == ir::ArgDir::kInput &&
        FindFormalDefaultArg(sub_id, callee_ps, i).expr != nullptr) {
      emit_count = i + 1u;
    }
  }
  emit_count = std::min(emit_count, ordered.size());

  for (size_t i = 0; i < emit_count; ++i) {
    const lang::Expr* aexpr = ordered[i];
    const PendingSubprogram* default_ps = callee_ps;
    bool is_default = false;
    if (aexpr == nullptr) {
      if (const FormalDefaultArg fdef = FindFormalDefaultArg(sub_id, callee_ps, i);
          fdef.expr != nullptr) {
        aexpr = fdef.expr;
        default_ps = fdef.owner_ps;
        is_default = true;
      }
    }
    if (aexpr == nullptr) {
      if (out_default_mask != nullptr && i < 64u)
        *out_default_mask |= (uint64_t{1} << i);
      if (i < n_formal && callee_sub.args[i].local_slot < callee_sub.locals.size()) {
        const ir::LocalSlotMeta& lm = callee_sub.locals[callee_sub.args[i].local_slot];
        out_args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node =
                lm.hvl_kind == ir::HvlKind::kString
                    ? ir::IrExprVariant(ir::StringConstExpr{.value = lm.init_str})
                    : ir::IrExprVariant(ir::ConstExpr{.value = lm.init_val, .is_real = lm.is_real}),
            .loc = loc,
        }));
      } else {
        out_args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::Zero(
                                      i < n_formal ? callee_sub.args[i].width : 32u,
                                      i < n_formal ? callee_sub.args[i].is_signed : true)},
            .loc = loc,
        }));
      }
      out_lvals.emplace_back(std::nullopt);
      continue;
    }

    const bool is_ref = (i < n_formal && callee_sub.args[i].dir == ir::ArgDir::kRef);
    const bool is_const_ref = (is_ref && callee_sub.args[i].is_const);
    if (!is_default && is_ref && sidx.has_value()) {
      if (const auto* aid_expr = std::get_if<lang::IdentExpr>(&aexpr->node);
          aid_expr != nullptr && aid_expr->package_scope.empty() && aid_expr->scope_chain.empty() &&
          (fb == nullptr || !fb->slot_by_name.contains(aid_expr->name))) {
        if (const auto aid = LookupScopeArray(*sidx, aid_expr->name); aid.has_value()) {
          out_args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ConstExpr{.value = Logic4::FromU64(64u, aid->raw, false)},
              .loc = aexpr->loc,
          }));
          out_lvals.emplace_back(ir::IrLvalue{
              .target = ir::ArrayRefLval{.array = *aid},
              .width = design_.arrays[aid->Index()].elem_width,
              .is_signed = design_.arrays[aid->Index()].elem_signed,
              .four_state = design_.arrays[aid->Index()].elem_four_state,
              .hvl_kind = ir::HvlKind::kFixedArrayRef,
          });
          continue;
        }
      }
    }

    if (!is_default && !callee_sub.is_dpi_import && i < n_formal &&
        callee_sub.args[i].dir == ir::ArgDir::kOutput) {
      SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*aexpr, sidx, fb, false));
      out_args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(callee_sub.args[i].width,
                                                      callee_sub.args[i].is_signed)},
          .loc = aexpr->loc,
      }));
      out_lvals.emplace_back(std::move(lv));
      continue;
    }

    if (is_default && out_default_mask != nullptr && i < 64u) {
      *out_default_mask |= (uint64_t{1} << i);
    }
    const PendingSubprogram* hint_ps =
        (is_default && default_ps != nullptr) ? default_ps : callee_ps;
    const std::optional<lang::ResolvedType> formal_hint =
        ResolveFormalCollectionArgHint(sub_id, hint_ps, i);
    const lang::ResolvedType* arg_hint = formal_hint.has_value() ? &(*formal_hint) : nullptr;
    Result<ir::IrExprPtr> ae_res = (is_default && default_ps != nullptr)
                                       ? LowerCalleeDefaultArg(*default_ps, *aexpr, arg_hint)
                                       : LowerExpr(*aexpr, sidx, fb, arg_hint, pkg_ctx);
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, std::move(ae_res));
    if (!is_default && !is_ref && i < n_formal) {
      SVPP_ASSIGN_OR_RETURN(
          ae, MaybeMarshalFixedArrayCallArg(sub_id, callee_ps, i, std::move(ae), aexpr->loc));
    }
    out_args.push_back(std::move(ae));
    if (!is_default && i < n_formal && callee_sub.args[i].dir != ir::ArgDir::kInput) {
      if (is_const_ref) {
        auto lv = LowerLvalue(*aexpr, sidx, fb, /*allow_const_ref=*/true);
        out_lvals.emplace_back(lv.has_value() ? std::optional(std::move(*lv)) : std::nullopt);
      } else {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*aexpr, sidx, fb, false));
        out_lvals.emplace_back(std::move(lv));
      }
    } else {
      out_lvals.emplace_back(std::nullopt);
    }
  }
  return OkStatus();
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

  // 1. Direct downward lookup from current scope (honoring active generate block prefix),
  //    unless shadowed by a local frame binding or enclosing class field.
  const std::string base_head = head.substr(0u, head.find('['));
  const bool local_or_class_shadowed =
      (fb != nullptr &&
       (fb->slot_by_name.contains(base_head) || fb->static_signals.contains(base_head) ||
        fb->static_arrays.contains(base_head) || fb->local_val_params.contains(base_head) ||
        fb->local_real_params.contains(base_head) || fb->local_str_params.contains(base_head) ||
        fb->local_array_params.contains(base_head))) ||
      (current_class_.IsValid() && current_class_.Index() < design_.classes.size() &&
       (design_.classes[current_class_.Index()].field_index.contains(base_head) ||
        design_.classes[current_class_.Index()].static_fields.contains(base_head)));
  if (local_or_class_shadowed) {
    return std::nullopt;
  }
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

  // Check if `base_head` is shadowed by a local/signal/class-field/package/$unit variable before
  // doing upward/root hierarchical scope search (IEEE 1800-2023 §23.7 / §23.8).
  if (IsHierHeadShadowedFull(base_head, sidx, fb)) {
    return std::nullopt;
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
  std::string cur_pkg = current_pkg_ctx_;
  std::optional<size_t> eff_sidx = sidx;
  const lang::DataType* cur = ast_dt;
  if (cur == nullptr && !var_name.empty() && sidx.has_value() && *sidx < scopes_.size() &&
      scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->decl != nullptr) {
    cur = FindVarAstInItems(scopes_[*sidx].elab->decl->items, var_name);
  }
  lang::DataType probe;
  if (cur == nullptr && !rt.type_name.empty()) {
    std::string_view tn = rt.type_name;
    probe.kind = lang::BaseTypeKind::kNamed;
    if (const size_t sep = tn.find("::"); sep != std::string_view::npos) {
      probe.package_name = std::string(tn.substr(0u, sep));
      probe.type_name = std::string(tn.substr(sep + 2u));
    } else {
      probe.type_name = std::string(tn);
    }
    cur = &probe;
  }
  if (cur == nullptr) {
    return nullptr;
  }
  const lang::DataType* res = ChaseTypedefAst(cur, cur_pkg, eff_sidx, nullptr);
  using BlockTdMap = std::unordered_map<std::string, lang::ResolvedType>;
  auto sync_cls_sidx = [&](ClassId cid) {
    if (cid.IsValid() && cid.Index() < class_owner_inst_by_id_.size() &&
        class_owner_inst_by_id_[cid.Index()] != nullptr) {
      if (const auto sit = scope_by_elab_.find(class_owner_inst_by_id_[cid.Index()]);
          sit != scope_by_elab_.end()) {
        eff_sidx = sit->second;
        return;
      }
    }
    eff_sidx = std::nullopt;
  };
  ClassId owner_cls = (res == cur) ? current_class_ : ClassId::Invalid();
  if (res != cur && current_class_.IsValid()) {
    uint32_t sg = 0u;
    for (ClassId w = current_class_;
         !owner_cls.IsValid() && sg < 32u && w.IsValid() && w.Index() < design_.classes.size();
         w = design_.classes[w.Index()].base_class, ++sg)
      if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()] != nullptr)
        for (const lang::TypedefDecl& td : class_ast_by_id_[w.Index()]->typedefs)
          if (&td.type == res) {
            owner_cls = w;
            sync_cls_sidx(w);
            break;
          }
  }
  bool escaped = (res != cur);
  for (uint32_t hop = 0u;
       hop < 8u && res != nullptr && res->struct_fields.empty() &&
       res->kind == lang::BaseTypeKind::kNamed;
       ++hop) {
    ClassId target_cls = ClassId::Invalid();
    if (!res->scope_segments.empty() ||
        (!res->package_name.empty() && !elab_.packages.contains(res->package_name))) {
      const ScopedActiveLocalFrame fb_guard(escaped ? nullptr : GetActiveLocalFrame());
      const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_,
                                   escaped ? nullptr : active_gen_ctx_,
                                   escaped ? std::nullopt : active_gen_scope_);
      const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(
          active_local_imports_, escaped ? nullptr : active_local_imports_);
      std::optional<ScopedValue<BlockTdMap>> btd_guard;
      if (escaped)
        btd_guard.emplace(block_typedefs_, BlockTdMap{});
      const ScopedClassCtx cls_guard(current_class_, owner_cls);
      const ScopedPkgCtx pkg_guard(current_pkg_ctx_, cur_pkg);
      if (const auto cid = ResolveScopedClassChain(BuildDataTypeScopeChain(*res), {}, eff_sidx);
          cid.has_value())
        target_cls = *cid;
    } else if (owner_cls.IsValid() && res->package_name.empty()) {
      target_cls = owner_cls;
    }
    const lang::DataType* next = nullptr;
    ClassId next_owner = ClassId::Invalid();
    uint32_t cg = 0u;
    for (ClassId w = target_cls;
         cg < 32u && w.IsValid() && w.Index() < design_.classes.size() && next == nullptr;
         w = design_.classes[w.Index()].base_class, ++cg) {
      if (w.Index() >= class_ast_by_id_.size() || class_ast_by_id_[w.Index()] == nullptr)
        continue;
      for (const lang::TypedefDecl& td : class_ast_by_id_[w.Index()]->typedefs) {
        if (td.name == res->type_name &&
            !(td.type.kind == lang::BaseTypeKind::kNamed && td.type.package_name.empty() &&
              td.type.scope_segments.empty() && td.type.class_param_args.empty() &&
              td.type.type_name == td.name)) {
          cur_pkg = (w.Index() < class_pkg_by_id_.size()) ? class_pkg_by_id_[w.Index()] : "";
          sync_cls_sidx(w);
          next = &td.type, next_owner = w;
          break;
        }
      }
    }
    if (next != nullptr) {
      res = next, owner_cls = next_owner, escaped = true;
      continue;
    }
    if (owner_cls.IsValid() && res->scope_segments.empty()) {
      const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(active_local_imports_,
                                                                        nullptr);
      const ScopedValue<BlockTdMap> btd_guard(block_typedefs_, {});
      const ScopedClassCtx cls_guard(current_class_, owner_cls);
      const ScopedPkgCtx pkg_guard(current_pkg_ctx_, cur_pkg);
      const lang::DataType* chased = ChaseTypedefAst(res, cur_pkg, eff_sidx, nullptr);
      if (chased != nullptr && chased != res) {
        res = chased, owner_cls = ClassId::Invalid(), escaped = true;
        continue;
      }
    }
    break;
  }
  if (res != nullptr && res != &probe && !res->struct_fields.empty()) {
    g_last_struct_origin = {res, owner_cls, cur_pkg, eff_sidx, escaped};
    return res;
  }
  return nullptr;
}

Lowerer::TypedefUnpackedDimsResult Lowerer::LookupTypedefUnpackedDimsWithPkg(
    const lang::DataType& dt, std::optional<size_t> sidx) const {
  using BlockTdMap = std::unordered_map<std::string, lang::ResolvedType>;
  const lang::DataType* cur = &dt;
  std::string active_pkg = current_pkg_ctx_;
  ClassId active_cls = current_class_;
  std::optional<size_t> active_sidx = sidx;
  std::unordered_set<const lang::TypedefDecl*> visited_tds;
  for (uint32_t hop = 0; hop < 32u; ++hop) {
    if (cur == nullptr || cur->kind != lang::BaseTypeKind::kNamed || cur->type_name.empty()) {
      return {};
    }
    if (hop == 0u && cur->package_name.empty() && cur->scope_segments.empty() &&
        block_typedefs_.contains(cur->type_name)) {
      return {};
    }
    const lang::TypedefDecl* found_td = nullptr;
    std::string td_pkg;
    bool td_pkg_set = false;
    ClassId next_cls = ClassId::Invalid();
    std::optional<size_t> next_sidx = active_sidx;
    bool from_class = false;
    auto search_pkg_ast = [&](const std::string& pname, bool allow_unexp) {
      std::unordered_set<std::string> visited_pkgs;
      return VisitPackageGraph(elab_, pname, cur->type_name, visited_pkgs, 0u, allow_unexp,
                               [&](const std::string& p) {
                                 if (const auto pit = pkg_typedef_asts_by_pkg_.find(p);
                                     pit != pkg_typedef_asts_by_pkg_.end()) {
                                   if (const auto tdit = pit->second.find(cur->type_name);
                                       tdit != pit->second.end() && tdit->second != nullptr) {
                                     found_td = tdit->second;
                                     td_pkg = (p == "$unit") ? std::string{} : p;
                                     td_pkg_set = true;
                                     next_sidx = std::nullopt;
                                     return true;
                                   }
                                 }
                                 return false;
                               });
    };
    auto check_items = [&](std::span<const lang::ModuleItem> items) -> const lang::TypedefDecl* {
      for (const lang::ModuleItem& it : items) {
        if (const auto* td = std::get_if<lang::TypedefDecl>(&it.node);
            td != nullptr && td->name == cur->type_name) {
          return td;
        }
      }
      return nullptr;
    };
    auto search_class_td = [&](ClassId start_cid) -> const lang::CompactVector<lang::RangeDim>* {
      ClassId walk = start_cid;
      for (uint32_t g = 0u; g < 32u && walk.IsValid() && found_td == nullptr; ++g) {
        if (walk.Index() < class_param_envs_.size()) {
          const auto& tpud = class_param_envs_[walk.Index()].type_param_unpacked_dims;
          if (const auto tpit = tpud.find(cur->type_name);
              tpit != tpud.end() && tpit->second != nullptr) {
            return tpit->second;
          }
        }
        if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
          for (const lang::TypedefDecl& td : class_ast_by_id_[walk.Index()]->typedefs) {
            if (td.name == cur->type_name &&
                !(td.type.kind == lang::BaseTypeKind::kNamed && td.type.package_name.empty() &&
                  td.type.scope_segments.empty() && td.type.class_param_args.empty() &&
                  td.type.type_name == td.name)) {
              found_td = &td;
              from_class = true;
              next_cls = walk;
              next_sidx = std::nullopt;
              if (walk.Index() < class_owner_inst_by_id_.size() &&
                  class_owner_inst_by_id_[walk.Index()] != nullptr) {
                if (const auto sit = scope_by_elab_.find(class_owner_inst_by_id_[walk.Index()]);
                    sit != scope_by_elab_.end())
                  next_sidx = sit->second;
              }
              td_pkg = (walk.Index() < class_pkg_by_id_.size()) ? class_pkg_by_id_[walk.Index()]
                                                                : std::string{};
              td_pkg_set = true;
              break;
            }
          }
        }
        walk = (walk.Index() < design_.classes.size()) ? design_.classes[walk.Index()].base_class
                                                       : ClassId::Invalid();
      }
      return nullptr;
    };
    if (cur->package_name.empty() && cur->scope_segments.empty() && active_cls.IsValid()) {
      if (const auto* tp_dims = search_class_td(active_cls); tp_dims != nullptr) {
        return {.dims = tp_dims, .defining_pkg = {}};
      }
    }
    if (found_td == nullptr && (!cur->scope_segments.empty() || !cur->package_name.empty())) {
      if (!(cur->scope_segments.empty() && search_pkg_ast(cur->package_name, false))) {
        const ScopedActiveLocalFrame fb_guard(hop > 0u ? nullptr : GetActiveLocalFrame());
        const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_,
                                     hop > 0u ? nullptr : active_gen_ctx_,
                                     hop > 0u ? std::nullopt : active_gen_scope_);
        const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(
            active_local_imports_, hop > 0u ? nullptr : active_local_imports_);
        std::optional<ScopedValue<BlockTdMap>> btd_guard;
        if (hop > 0u)
          btd_guard.emplace(block_typedefs_, BlockTdMap{});
        const ScopedClassCtx cls_guard(current_class_, active_cls);
        const ScopedPkgCtx pkg_guard(current_pkg_ctx_, active_pkg);
        if (const auto cit =
                ResolveScopedClassChain(BuildDataTypeScopeChain(*cur), {}, active_sidx);
            cit.has_value()) {
          if (const auto* tp_dims = search_class_td(*cit); tp_dims != nullptr)
            return {.dims = tp_dims, .defining_pkg = {}};
        }
      }
    }
    if (found_td == nullptr && cur->package_name.empty() && cur->scope_segments.empty()) {
      if (hop == 0u) {
        (void)ForEachLocalImportPkg(
            cur->type_name, [&](const std::string& p) { return search_pkg_ast(p, false); });
      }
      if (found_td == nullptr && active_pkg.empty() && active_sidx.has_value() &&
          *active_sidx < scopes_.size() && scopes_[*active_sidx].elab != nullptr &&
          scopes_[*active_sidx].elab->decl != nullptr) {
        found_td = check_items(scopes_[*active_sidx].elab->decl->items);
        if (found_td == nullptr) {
          for (const lang::ModuleItem& it : scopes_[*active_sidx].elab->decl->items) {
            const auto* imp = std::get_if<lang::ImportDecl>(&it.node);
            if (imp != nullptr &&
                (imp->symbol_name == "*" || imp->symbol_name == cur->type_name) &&
                search_pkg_ast(imp->package_name, false)) {
              break;
            }
          }
        }
      }
      if (found_td == nullptr && !active_pkg.empty())
        (void)search_pkg_ast(active_pkg, true);
      if (found_td == nullptr && !unit_items_.empty())
        (void)search_pkg_ast("$unit", true);
      if (found_td == nullptr && active_pkg.empty()) {
        for (const lang::ImportDecl& imp : elab_.unit_imports)
          if ((imp.symbol_name == "*" || imp.symbol_name == cur->type_name) &&
              search_pkg_ast(imp.package_name, false))
            break;
      }
      if (found_td == nullptr) {
        if (const auto uit = pkg_typedef_udims_by_name_.find(cur->type_name);
            uit != pkg_typedef_udims_by_name_.end() && uit->second != nullptr)
          found_td = uit->second;
        else if (const auto git = pkg_typedef_ast_by_name_.find(cur->type_name);
                 git != pkg_typedef_ast_by_name_.end() && git->second != nullptr)
          found_td = git->second;
        if (found_td != nullptr)
          for (const auto& [pname, td_map] : pkg_typedef_asts_by_pkg_)
            if (const auto tdit = td_map.find(cur->type_name);
                tdit != td_map.end() && tdit->second == found_td) {
              td_pkg = (pname == "$unit") ? std::string{} : pname, td_pkg_set = true;
              next_sidx = std::nullopt;
              break;
            }
      }
    }
    if (found_td == nullptr || !visited_tds.insert(found_td).second)
      return {};
    if (!found_td->unpacked_dims.empty())
      return {.dims = &found_td->unpacked_dims, .defining_pkg = std::move(td_pkg)};
    cur = &found_td->type;
    active_cls = from_class ? next_cls : ClassId::Invalid();
    active_sidx = next_sidx;
    if (td_pkg_set)
      active_pkg = std::move(td_pkg);
  }
  return {};
}

const lang::CompactVector<lang::RangeDim>* Lowerer::LookupTypedefUnpackedDims(
    const lang::DataType& dt, std::optional<size_t> sidx) const {
  return LookupTypedefUnpackedDimsWithPkg(dt, sidx).dims;
}

const lang::CompactVector<lang::RangeDim>* Lowerer::EffectiveUnpackedDims(
    const lang::DataType& dt, const lang::CompactVector<lang::RangeDim>* var_udims,
    std::optional<size_t> sidx) const {
  if (var_udims != nullptr && !var_udims->empty())
    return var_udims;
  if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
      td_udims != nullptr && !td_udims->empty())
    return td_udims;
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
    if (var_udims.size() >= 2u)
      return classify(var_udims[1].kind);
    if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
        td_udims != nullptr && !td_udims->empty())
      return classify((*td_udims)[0].kind);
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
  StructAstOrigin origin;
  if (sdt != nullptr && g_last_struct_origin.sdt == sdt)
    origin = std::move(g_last_struct_origin);
  g_last_struct_origin.sdt = nullptr;
  const bool use_origin = origin.escaped;
  const ScopedActiveLocalFrame fb_guard(use_origin ? nullptr : GetActiveLocalFrame());
  const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_,
                               use_origin ? nullptr : active_gen_ctx_,
                               use_origin ? std::nullopt : active_gen_scope_);
  const ScopedValue<const std::vector<lang::ImportDecl>*> imp_guard(
      active_local_imports_, use_origin ? nullptr : active_local_imports_);
  using BlockTdMap = std::unordered_map<std::string, lang::ResolvedType>;
  std::optional<ScopedValue<BlockTdMap>> btd_guard;
  if (use_origin)
    btd_guard.emplace(block_typedefs_, BlockTdMap{});
  const ScopedClassCtx cls_guard(current_class_, use_origin ? origin.cls : current_class_);
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, use_origin ? origin.pkg : current_pkg_ctx_);
  const std::optional<size_t> eval_sidx_opt = use_origin ? origin.sidx : sidx;
  const size_t eval_sidx = eval_sidx_opt.value_or(scopes_.size());
  Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, rt.width), rt.is_signed);
  for (size_t i = 0; i < rt.struct_fields.size(); ++i) {
    const lang::ResolvedStructField& f = rt.struct_fields[i];
    if (f.width == 0u || f.is_void)
      continue;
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
        } else if (auto cv = EvalStaticLogic(*ast_f->default_init, eval_sidx); cv.has_value()) {
          const auto iv = static_cast<int64_t>(cv->Resize(64, cv->IsSigned()).ToU64().value_or(0));
          fv = Logic4::FromU64(64, std::bit_cast<uint64_t>(static_cast<double>(iv)), false);
        }
      } else if (auto cv = EvalStaticLogic(*ast_f->default_init, eval_sidx); cv.has_value()) {
        fv = cv->Resize(f.width, f.is_signed);
        if (!f.four_state)
          fv = fv.ToTwoState();
      }
    } else if (!f.sub_fields.empty()) {
      uint32_t unit_w = f.width;
      if (!f.packed_dims.empty()) {
        uint32_t sub_end = 0u;
        for (const lang::ResolvedStructField& sf : f.sub_fields)
          sub_end = std::max(sub_end, sf.lsb_offset + sf.width);
        if (sub_end > 0u && sub_end <= f.width)
          unit_w = sub_end;
      } else if (!f.unpacked_dims.empty() && f.packed_elem_width > 0u &&
                 f.packed_elem_width <= f.width) {
        unit_w = f.packed_elem_width;
      }
      lang::ResolvedType sub_rt;
      sub_rt.width = unit_w, sub_rt.is_signed = f.is_signed;
      sub_rt.four_state = f.four_state, sub_rt.struct_fields = f.sub_fields;
      Logic4 elem_fv = ComputeStructDefaultInit((ast_f != nullptr) ? ast_f->type.get() : nullptr,
                                                sub_rt, eval_sidx_opt, "");
      if (unit_w < f.width && unit_w > 0u) {
        fv = Logic4::Zero(f.width, f.is_signed);
        for (uint32_t off = 0u; off + unit_w <= f.width; off += unit_w)
          for (uint32_t b = 0u; b < unit_w; ++b)
            fv.SetBit(off + b, elem_fv.Bit(b));
      } else {
        fv = std::move(elem_fv);
      }
    }
    for (uint32_t b = 0; b < f.width && (f.lsb_offset + b) < out.Width(); ++b)
      out.SetBit(f.lsb_offset + b, fv.Bit(b));
  }
  return out;
}

void Lowerer::PopulateIndexedNewContainerMeta(const ir::IrLvalue& lhs, const lang::Expr& lhs_ast,
                                              std::optional<size_t> sidx,
                                              const LocalFrameBuilder* fb,
                                              ir::HvlNewIrExpr& hn) const {
  const auto* hil = ir::GetBoxedIf<ir::HvlIndexLval>(lhs.target);
  if (hil == nullptr) {
    return;
  }
  size_t idx_depth = 0u;
  const lang::Expr* base_e = &lhs_ast;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&base_e->node)) {
    if (!ix->base) {
      break;
    }
    ++idx_depth;
    base_e = ix->base.get();
  }
  uint32_t leaf_w = hn.elem_width;
  bool leaf_sg = hn.elem_signed;
  bool leaf_str = hn.elem_is_string;
  bool leaf_gc = false;
  size_t total_udims = 0u;
  auto apply_sig = [&](SignalId sid) {
    if (!sid.IsValid() || sid.Index() >= design_.signals.size()) {
      return;
    }
    const ir::SimSignal& s = design_.signals[sid.Index()];
    leaf_w = s.hvl_elem_width;
    leaf_sg = s.hvl_elem_signed;
    leaf_str = s.hvl_elem_is_string;
    hn.elem_max_bound = s.elem_queue_capacity;
    hn.elem_handle_offsets = s.embedded_handle_offsets;
    if (const auto dit = sig_unpacked_dim_count_.find(sid.raw);
        dit != sig_unpacked_dim_count_.end() && dit->second > 0u) {
      total_udims = dit->second;
    }
    if (total_udims == 0u && fb != nullptr) {
      if (const auto dit = fb->static_sig_unpacked_dims.find(sid.raw);
          dit != fb->static_sig_unpacked_dims.end()) {
        total_udims = dit->second;
      }
    }
    const lang::ResolvedType* rt = FindPkgSignalType(sid);
    if (rt != nullptr && total_udims == 0u) {
      total_udims = rt->unpacked_dims.size();
    }
    if (s.class_id.IsValid() || s.covergroup_id.has_value()) {
      leaf_gc = true;
    } else if (rt != nullptr) {
      const ir::HvlKind lhk = ClassifyHvlKind(*rt, {}, sidx);
      leaf_gc = IsGcTracedHvlKind(lhk) && lhk != ir::HvlKind::kString;
    }
    if (total_udims == 0u && s.scope.IsValid() && s.scope.Index() < scopes_.size() &&
        scopes_[s.scope.Index()].elab != nullptr) {
      for (const lang::ElaboratedSignal& es : scopes_[s.scope.Index()].elab->Signals()) {
        if (es.name == s.name) {
          total_udims = es.unpacked_dims.size() + es.type.unpacked_dims.size();
          break;
        }
      }
    }
  };
  auto apply_local = [&](uint32_t slot) {
    if (fb == nullptr || slot >= fb->slots->size()) {
      return;
    }
    const ir::LocalSlotMeta& lm = (*fb->slots)[slot];
    leaf_w = lm.hvl_elem_width;
    leaf_sg = lm.hvl_elem_signed;
    leaf_str = lm.hvl_elem_is_string;
    hn.elem_max_bound = lm.elem_queue_capacity;
    hn.elem_handle_offsets = lm.embedded_handle_offsets;
    if (const auto dit = fb->slot_unpacked_dims.find(slot); dit != fb->slot_unpacked_dims.end()) {
      total_udims = dit->second;
    }
    if (lm.class_id.IsValid() || lm.covergroup_id.has_value()) {
      leaf_gc = true;
    } else if (const auto tit = fb->type_by_name.find(lm.name); tit != fb->type_by_name.end()) {
      const ir::HvlKind lhk = ClassifyHvlKind(tit->second, {}, sidx);
      leaf_gc = IsGcTracedHvlKind(lhk) && lhk != ir::HvlKind::kString;
    }
  };
  auto apply_class_field = [&](const ir::ClassFieldMeta& fm) {
    leaf_w = fm.elem_width;
    leaf_sg = fm.elem_signed;
    leaf_str = fm.hvl_elem_is_string;
    hn.elem_max_bound = fm.elem_queue_capacity;
    hn.elem_handle_offsets = fm.embedded_handle_offsets;
    total_udims = fm.unpacked_dims.size();
    leaf_gc = fm.class_id.IsValid() || fm.hvl_elem_is_handle;
  };
  if (hil->handle_sig.IsValid()) {
    apply_sig(hil->handle_sig);
  } else if (hil->local_slot.has_value()) {
    apply_local(*hil->local_slot);
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&base_e->node);
             mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
        apply_class_field(cdef->fields[fit->second]);
      } else if (const auto sfit = cdef->static_fields.find(mem->member);
                 sfit != cdef->static_fields.end()) {
        apply_sig(sfit->second);
      }
    }
  } else if (const auto* id = std::get_if<lang::IdentExpr>(&base_e->node); id != nullptr) {
    const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
    bool resolved = false;
    if (unqual && fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        apply_local(lit->second);
        resolved = true;
      } else if (const auto stit = fb->static_signals.find(id->name);
                 stit != fb->static_signals.end()) {
        apply_sig(stit->second);
        resolved = true;
      }
    }
    if (!resolved && unqual && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        apply_class_field(cdef.fields[fit->second]);
        resolved = true;
      } else if (const auto sfit = cdef.static_fields.find(id->name);
                 sfit != cdef.static_fields.end()) {
        apply_sig(sfit->second);
        resolved = true;
      }
    }
    if (!resolved && unqual && sidx.has_value()) {
      if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value()) {
        apply_sig(*sid);
        resolved = true;
      }
    }
    if (!resolved && !HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base_e->loc);
          psid.has_value()) {
        apply_sig(*psid);
      }
    }
  }
  const bool has_deeper = (total_udims > idx_depth + 1u);
  hn.elem_width = has_deeper ? 64u : leaf_w;
  hn.elem_signed = !has_deeper && leaf_sg;
  hn.elem_is_string = !has_deeper && leaf_str;
  hn.elem_is_handle = has_deeper || leaf_gc;
  if (has_deeper) {
    hn.elem_handle_offsets.clear();
  }
}

}  // namespace svpp::frontend::detail
