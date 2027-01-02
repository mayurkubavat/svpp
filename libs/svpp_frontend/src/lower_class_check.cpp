/**
 * @file lower_class_check.cpp
 * @brief Class inheritance queries, member visibility checks, class-scope checks, and
 * specialization helpers.
 */

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void AlignStructHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                            std::vector<uint32_t>& offs, std::vector<ir::HvlKind>& kinds);

std::string_view StripTrailingSpecParams(std::string_view name) noexcept;
void RedirectBareDefaultClassMaps(
    ir::SimDesign& design,
    std::unordered_map<const lang::ElaboratedInstance*, std::unordered_map<std::string, ClassId>>&
        inst_local_classes,
    std::unordered_map<std::string, std::unordered_map<std::string, ClassId>>& pkg_classes,
    std::unordered_map<std::string, ClassId>& unit_classes_by_name, ClassId tmpl_cid,
    ClassId spec_cid, const lang::ElaboratedInstance* base_owner, const std::string& owner_pkg,
    const std::string& canon_base, const std::string& decl_name);

bool Lowerer::IsSubclassOrSame(ClassId derived, ClassId base) const noexcept {
  if (!derived.IsValid() || !base.IsValid())
    return false;
  auto norm = [&](ClassId cid) noexcept -> ClassId {
    if (IsUnspecializedTemplate(cid)) {
      if (const auto it = design_.class_by_name.find(design_.classes[cid.Index()].name);
          it != design_.class_by_name.end() && it->second.IsValid())
        return it->second;
    }
    return cid;
  };
  derived = norm(derived), base = norm(base);
  std::vector<size_t> stack{derived.Index()};
  std::unordered_set<size_t> visited;
  while (!stack.empty() && visited.size() < 256u) {
    const size_t idx = stack.back();
    stack.pop_back();
    if (idx >= design_.classes.size() || !visited.insert(idx).second)
      continue;
    const ir::SimClassDef& cdef = design_.classes[idx];
    if (cdef.id == base || norm(cdef.id) == base)
      return true;
    if (cdef.base_class.IsValid())
      stack.push_back(cdef.base_class.Index());
    for (const ClassId iid : cdef.implemented_interfaces)
      if (iid.IsValid())
        stack.push_back(iid.Index());
  }
  return false;
}

ClassId Lowerer::ResolveClassBaseRef(const lang::ClassBaseRef& ref, std::optional<size_t> sidx) {
  if (ref.name.empty())
    return ClassId::Invalid();
  const bool is_concrete = !IsUnspecializedTemplate(current_class_);
  auto materialize_default = [&](ClassId cid) -> ClassId {
    if (!is_concrete || !cid.IsValid() || !IsUnspecializedTemplate(cid) ||
        cid.Index() >= class_ast_by_id_.size() || cid.Index() >= class_param_envs_.size())
      return cid;
    const lang::ClassDecl* bcls = class_ast_by_id_[cid.Index()];
    if (bcls == nullptr || !AllClassParamsHaveDefaults(*bcls))
      return cid;
    const std::string bname = design_.classes[cid.Index()].name;
    const std::string canon =
        FormatCanonicalClassSpecName(bname, *bcls, class_param_envs_[cid.Index()]);
    const size_t prev_n = design_.classes.size();
    lang::ClassSpecialization spec;
    spec.base_class_name = bname;
    InstantiateClassSpecialization(canon, spec);
    for (size_t ni = prev_n; ni < design_.classes.size(); ++ni)
      PopulateClassLocalParamsAndTypedefs(design_.classes[ni].id, *class_ast_by_id_[ni]);
    const auto sit = design_.class_by_name.find(canon);
    return (sit != design_.class_by_name.end()) ? sit->second : cid;
  };
  const lang::ClassDecl* cur_ast =
      (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size())
          ? class_ast_by_id_[current_class_.Index()]
          : nullptr;
  const bool has_explicit_base_pkg =
      cur_ast != nullptr && ref.name == cur_ast->base_name &&
      class_base_pkg_by_loc_.contains({cur_ast->loc.file, cur_ast->loc.line, cur_ast->loc.column});
  if (!has_explicit_base_pkg && ref.param_args.empty() && current_class_.IsValid() &&
      current_class_.Index() < class_param_envs_.size() &&
      ref.name.find("::") == std::string::npos) {
    const ClassParamEnv& penv = class_param_envs_[current_class_.Index()];
    std::string bound_tp_name;
    if (const auto it = penv.type_params.find(ref.name);
        it != penv.type_params.end() && it->second.kind == lang::BaseTypeKind::kNamed &&
        !it->second.type_name.empty()) {
      if (const auto bit = LookupClassByName(it->second.type_name, sidx))
        return materialize_default(*bit);
      bound_tp_name = it->second.type_name;
    }
    if (is_concrete && cur_ast != nullptr) {
      for (const lang::ParamDecl& p : cur_ast->params) {
        if (p.is_type_param && p.name == ref.name && !p.type.class_param_args.empty() &&
            (bound_tp_name.empty() ||
             bound_tp_name == ResolveAstTypeQuick(p.type, sidx).type_name)) {
          const std::string pbase = p.type.package_name.empty()
                                        ? std::string(p.type.type_name)
                                        : (p.type.package_name + "::" + p.type.type_name);
          if (const ClassId spec_id =
                  ResolveOrInstantiateClassSpec(pbase, p.type.class_param_args, sidx, true);
              spec_id.IsValid())
            return spec_id;
        }
      }
    }
  }
  const ResolvedBaseTypedef resolved = ResolveTypedefChainForBase(current_class_, ref.name, sidx);
  if (!ref.param_args.empty()) {
    if (const ClassId spec_id =
            ResolveOrInstantiateClassSpec(resolved.base_name, ref.param_args, sidx, is_concrete);
        spec_id.IsValid())
      return spec_id;
    if (is_concrete)
      return ClassId::Invalid();
  } else if (resolved.param_args != nullptr && !resolved.param_args->empty()) {
    const ScopedPkgCtx td_pkg_guard(current_pkg_ctx_, resolved.def_pkg);
    if (const ClassId spec_id = ResolveOrInstantiateClassSpec(
            resolved.base_name, *resolved.param_args, sidx, is_concrete);
        spec_id.IsValid())
      return spec_id;
    if (is_concrete)
      return ClassId::Invalid();
  }
  if (const auto bit = LookupClassByName(resolved.base_name, sidx))
    return materialize_default(*bit);
  if (const size_t hash_pos = resolved.base_name.find("#("); hash_pos != std::string::npos) {
    if (const auto bit = design_.class_by_name.find(resolved.base_name.substr(0, hash_pos));
        bit != design_.class_by_name.end())
      return bit->second;
  }
  return ClassId::Invalid();
}

const ir::SimClassDef* Lowerer::ResolveExprClassDefUncached(
    const lang::Expr& e, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  auto cls_by_id = [&](ClassId cid) -> const ir::SimClassDef* {
    return (cid.IsValid() && cid.Index() < design_.classes.size()) ? &design_.classes[cid.Index()]
                                                                   : nullptr;
  };
  auto cls_if_obj = [&](ir::HvlKind hk, ClassId cid) -> const ir::SimClassDef* {
    return (hk == ir::HvlKind::kClassObject) ? cls_by_id(cid) : nullptr;
  };
  auto cls_of_sig = [&](SignalId sid) -> const ir::SimClassDef* {
    if (!sid.IsValid() || sid.Index() >= design_.signals.size())
      return nullptr;
    const ir::SimSignal& s = design_.signals[sid.Index()];
    return cls_if_obj(s.hvl_kind, s.class_id);
  };
  auto find_static_sig = [&](ClassId start, const std::string& mem) -> const ir::SimSignal* {
    for (uint32_t g = 0u; g < 32u && start.IsValid() && start.Index() < design_.classes.size();
         ++g) {
      const ir::SimClassDef& wc = design_.classes[start.Index()];
      if (const auto sfit = wc.static_fields.find(mem);
          sfit != wc.static_fields.end() && sfit->second.IsValid() &&
          sfit->second.Index() < design_.signals.size())
        return &design_.signals[sfit->second.Index()];
      start = wc.base_class;
    }
    return nullptr;
  };
  if (std::holds_alternative<lang::ThisExpr>(e.node) && current_class_.IsValid())
    return &design_.classes[current_class_.Index()];
  if (std::holds_alternative<lang::SuperExpr>(e.node) && current_class_.IsValid())
    return cls_by_id(design_.classes[current_class_.Index()].base_class);
  if (const auto* idx = std::get_if<lang::IndexExpr>(&e.node); idx && idx->base) {
    if (const auto* c = ResolveIndexExprClassDef(*idx, sidx, fb))
      return c;
    const lang::Expr* root = idx->base.get();
    while (const auto* sub = std::get_if<lang::IndexExpr>(&root->node)) {
      if (sub->base == nullptr)
        break;
      root = sub->base.get();
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&idx->base->node); id && fb) {
      if (const auto it = fb->slot_by_name.find(id->name);
          it != fb->slot_by_name.end() &&
          (*fb->slots)[it->second].hvl_kind == ir::HvlKind::kFixedArrayRef)
        return cls_by_id((*fb->slots)[it->second].class_id);
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&root->node); mem && mem->base) {
      if (const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb)) {
        if (const ir::SimSignal* s = find_static_sig(base_cls->id, mem->member))
          if (s->hvl_kind == ir::HvlKind::kQueue || s->hvl_kind == ir::HvlKind::kDynArray ||
              s->hvl_kind == ir::HvlKind::kAssocArray)
            return cls_by_id(s->class_id);
      } else if (ResolveHierarchicalScopeTarget(*mem->base, sidx, fb).has_value()) {
        return ResolveExprClassDefComplex(e, sidx, fb);
      }
    }
    return nullptr;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node)) {
    if (const ir::SimClassDef* base_cls = ResolveExprClassDef(*mem->base, sidx, fb)) {
      if (const auto fit = base_cls->field_index.find(mem->member);
          fit != base_cls->field_index.end())
        return cls_if_obj(base_cls->fields[fit->second].hvl_kind,
                          base_cls->fields[fit->second].class_id);
      if (const ir::SimSignal* s = find_static_sig(base_cls->id, mem->member))
        return cls_if_obj(s->hvl_kind, s->class_id);
    }
    if (const auto chain = TryResolveStructMemberChain(e, sidx, fb); chain.has_value())
      if (const auto lh = ResolveStructChainLeafHandle(e, *chain, sidx, fb);
          lh.hvl_kind == ir::HvlKind::kClassObject)
        return cls_by_id(lh.class_id);
    return nullptr;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node)) {
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      if (const auto cid = ResolveScopedClassTarget(*id, sidx)) {
        ClassId cur = *cid;
        for (uint32_t g = 0u; g < 32u && cur.IsValid();
             ++g, cur = design_.classes[cur.Index()].base_class) {
          const auto& sf = design_.classes[cur.Index()].static_fields;
          if (const auto sfit = sf.find(id->name); sfit != sf.end())
            return cls_of_sig(sfit->second);
        }
      }
    }
    const bool unqual = id->scope_chain.empty() && id->package_scope.empty();
    if (unqual && fb) {
      if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end())
        if (const auto* c =
                cls_if_obj((*fb->slots)[it->second].hvl_kind, (*fb->slots)[it->second].class_id))
          return c;
      if (const auto sit = fb->static_signals.find(id->name); sit != fb->static_signals.end())
        if (const auto* c = cls_of_sig(sit->second))
          return c;
    }
    if (unqual && current_class_.IsValid()) {
      const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
      if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end())
        if (const auto* c =
                cls_if_obj(cur.fields[fit->second].hvl_kind, cur.fields[fit->second].class_id))
          return c;
      ClassId w = current_class_;
      for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size();
           ++g, w = design_.classes[w.Index()].base_class) {
        const auto& sf = design_.classes[w.Index()].static_fields;
        if (const auto sfit = sf.find(id->name); sfit != sf.end()) {
          if (const auto* c = cls_of_sig(sfit->second))
            return c;
          break;
        }
      }
    }
    if (unqual && sidx)
      if (const auto sid = LookupScopeSignal(*sidx, id->name))
        if (const auto* c = cls_of_sig(*sid))
          return c;
    if (unqual) {
      const ir::SimClassDef* imp_cls = nullptr;
      if (ForEachLocalImportPkg(
              id->name,
              [&](const std::string& p) {
                if (const auto pit = pkg_signals_.find(p); pit != pkg_signals_.end())
                  if (const auto sit = pit->second.find(id->name); sit != pit->second.end())
                    return (imp_cls = cls_of_sig(sit->second)) != nullptr;
                return false;
              },
              fb))
        return imp_cls;
    }
    if (const auto plv = TryLowerPackageVarLval(*id, sidx, e.loc))
      if (const auto* sl = std::get_if<ir::SignalLval>(&plv->target))
        if (const auto* c = cls_of_sig(sl->signal))
          return c;
  }
  return ResolveExprClassDefComplex(e, sidx, fb);
}

Status Lowerer::CheckMemberVisibility(std::string_view member_name,
                                      const ir::ClassMemberAccess& access, SourceLoc loc) const {
  if ((!access.is_local && !access.is_protected) || !access.owner_class.IsValid() ||
      access.owner_class.Index() >= design_.classes.size())
    return OkStatus();
  const std::string& owner_name = design_.classes[access.owner_class.Index()].name;
  const std::string caller_desc =
      current_class_.IsValid()
          ? fmt::format("class '{}'", design_.classes[current_class_.Index()].name)
          : "outside class";
  if (access.is_local) {
    const bool same_or_enc =
        current_class_.IsValid() && (current_class_ == access.owner_class ||
                                     IsEnclosedByClass(current_class_, access.owner_class));
    const bool same_tmpl =
        !same_or_enc && current_class_.IsValid() && IsUnspecializedTemplate(current_class_) &&
        current_class_.Index() < class_ast_by_id_.size() &&
        access.owner_class.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[current_class_.Index()] == class_ast_by_id_[access.owner_class.Index()];
    if (same_or_enc || same_tmpl)
      return OkStatus();
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       fmt::format("cannot access local member '{}::{}' from {}",
                                                   owner_name, member_name, caller_desc),
                                       loc));
  }
  if (access.is_protected) {
    if (current_class_.IsValid() && (IsSubclassOrSame(current_class_, access.owner_class) ||
                                     IsEnclosedByClass(current_class_, access.owner_class) ||
                                     ForEachEnclosingClass(current_class_, [&](ClassId enc) {
                                       return IsSubclassOrSame(enc, access.owner_class);
                                     })))
      return OkStatus();
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("cannot access protected member '{}::{}' from {}", owner_name,
                                member_name, caller_desc),
                    loc));
  }
  return OkStatus();
}

void Lowerer::IndexClassSyntax(std::span<const lang::Token> tokens,
                               std::span<const lang::ModuleItem> unit_items) {
  class_syntax_indexed_ = true;
  for (const auto& item : unit_items)
    if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node))
      unit_type_names_.insert(td->name);
  // The SDK stores empty parameter lists and omitted parameter lists identically.
  using K = lang::TokenKind;
  for (size_t i = 0; i < tokens.size(); ++i) {
    const auto& token = tokens[i];
    if (token.Is(K::kKwClass) || token.Is(K::kKwInterface) || token.Is(K::kKwVirtual)) {
      class_decl_order_.push_back(token.loc);
      const bool is_cls_hdr =
          (token.Is(K::kKwClass) && (i == 0u || (!tokens[i - 1u].Is(K::kKwVirtual) &&
                                                 !tokens[i - 1u].Is(K::kKwInterface)))) ||
          ((token.Is(K::kKwVirtual) || token.Is(K::kKwInterface)) && i + 1u < tokens.size() &&
           tokens[i + 1u].Is(K::kKwClass));
      if (is_cls_hdr) {
        uint32_t paren_depth = 0u;
        for (size_t j = token.Is(K::kKwClass) ? (i + 1u) : (i + 2u); j < tokens.size(); ++j) {
          if (tokens[j].Is(K::kLParen))
            ++paren_depth;
          else if (tokens[j].Is(K::kRParen) && paren_depth > 0u)
            --paren_depth;
          else if (paren_depth == 0u) {
            if (tokens[j].Is(K::kSemicolon) || tokens[j].Is(K::kKwEndclass))
              break;
            if (tokens[j].Is(K::kKwExtends) && (j == 0u || !tokens[j - 1u].Is(K::kColon))) {
              if (j + 2u < tokens.size() && tokens[j + 2u].Is(K::kDoubleColon) &&
                  (tokens[j + 1u].text == "$unit" || elab_.packages.contains(tokens[j + 1u].text)))
                class_base_pkg_by_loc_.emplace(
                    std::array<uint32_t, 3>{token.loc.file, token.loc.line, token.loc.column},
                    tokens[j + 1u].text);
              break;
            }
          }
        }
      }
    }
    if (token.Is(K::kIdent) && i + 1u < tokens.size() && tokens[i + 1u].Is(K::kDoubleColon)) {
      if (elab_.packages.contains(token.text) &&
          (i + 3u >= tokens.size() || !tokens[i + 3u].Is(K::kDoubleColon)))
        continue;
      bare_class_scopes_.insert({token.loc.file, token.loc.line, token.loc.column});
    }
  }
}

Status Lowerer::CheckClassScope(const lang::IdentExpr& id, std::optional<size_t> sidx,
                                SourceLoc loc) const {
  if (!bare_class_scopes_.contains({loc.file, loc.line, loc.column}) || id.scope_chain.empty())
    return OkStatus();
  const size_t index = elab_.packages.contains(id.scope_chain[0].name) ? 1u : 0u;
  if (index >= id.scope_chain.size() || !id.scope_chain[index].param_args.empty())
    return OkStatus();
  const auto& name = id.scope_chain[index].name;
  const std::string_view explicit_pkg =
      (index == 1u) ? std::string_view(id.scope_chain[0].name) : std::string_view{};
  const auto target = LookupClassByName(name, sidx, explicit_pkg);
  if (!target || class_ast_by_id_[target->Index()]->params.empty() ||
      AllClassParamsHaveDefaults(*class_ast_by_id_[target->Index()]) ||
      (current_class_.IsValid() &&
       class_ast_by_id_[current_class_.Index()] == class_ast_by_id_[target->Index()]))
    return OkStatus();
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  fmt::format("parameterized class '{}' requires explicit specialization before "
                              "'::' outside its scope (IEEE 1800 §8.25.1)",
                              name),
                  loc));
}

std::string Lowerer::FormatCanonicalClassSpecName(std::string_view base_name,
                                                  const lang::ClassDecl& cls,
                                                  const ClassParamEnv& penv) const {
  const std::string_view clean_base = StripTrailingSpecParams(base_name);
  if (cls.params.empty())
    return std::string(clean_base);
  static thread_local std::vector<const lang::ClassDecl*> active_fmt;
  struct FmtGuard {
    std::vector<const lang::ClassDecl*>& stk;
    ~FmtGuard() { stk.pop_back(); }
  };
  active_fmt.push_back(&cls);
  const FmtGuard fg{active_fmt};
  std::vector<lang::ClassSpecArg> canonical;
  canonical.reserve(cls.params.size());
  for (const lang::ParamDecl& p : cls.params) {
    lang::ClassSpecArg sa;
    if (p.is_type_param) {
      sa.is_type = true;
      if (const auto tit = penv.type_params.find(p.name); tit != penv.type_params.end()) {
        sa.type_val = tit->second;
        if (sa.type_val.kind == lang::BaseTypeKind::kVirtualInterface) {
          lang::DataType vdt;
          vdt.kind = lang::BaseTypeKind::kVirtualInterface, vdt.is_type_op = true;
          vdt.type_name = lang::CompactString(sa.type_val.type_name);
          sa.type_val.type_name = FormatVirtualInterfaceTypeQuick(vdt, std::nullopt);
        } else if (!sa.type_val.type_name.empty()) {
          if (const auto cit = design_.class_by_name.find(sa.type_val.type_name);
              cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
            const ClassId tcid = cit->second;
            const lang::ClassDecl* tcls =
                (tcid.Index() < class_ast_by_id_.size()) ? class_ast_by_id_[tcid.Index()] : nullptr;
            const bool active = std::ranges::find(active_fmt, tcls) != active_fmt.end();
            if (IsUnspecializedTemplate(tcid) && tcls != nullptr &&
                AllClassParamsHaveDefaults(*tcls) && tcid.Index() < class_param_envs_.size() &&
                active_fmt.size() < 8u && !active) {
              sa.type_val.type_name = FormatCanonicalClassSpecName(
                  design_.classes[tcid.Index()].name, *tcls, class_param_envs_[tcid.Index()]);
            } else if (active && !IsUnspecializedTemplate(tcid)) {
              const std::string tbase(StripTrailingSpecParams(design_.classes[tcid.Index()].name));
              const auto dit = design_.class_by_name.find(tbase);
              sa.type_val.type_name = (dit != design_.class_by_name.end() && dit->second == tcid)
                                          ? tbase
                                          : design_.classes[tcid.Index()].name;
            } else
              sa.type_val.type_name = design_.classes[tcid.Index()].name;
          }
        }
      }
    } else if (const auto ait = penv.aggregate_params.find(p.name);
               ait != penv.aggregate_params.end() && ait->second != nullptr)
      sa.is_aggregate = true, sa.aggregate_val = ait->second;
    else if (const auto sit = penv.str_params.find(p.name); sit != penv.str_params.end())
      sa.is_string = true, sa.string_val = sit->second;
    else if (const auto vit = penv.val_params.find(p.name); vit != penv.val_params.end())
      sa.value_val = vit->second;
    canonical.push_back(std::move(sa));
  }
  return lang::FormatClassSpecMangledName(clean_base, canonical);
}

void Lowerer::InstantiateClassSpecialization(const std::string& mangled,
                                             const lang::ClassSpecialization& spec) {
  if (design_.class_by_name.contains(mangled))
    return;
  const std::optional<ClassId> base_cid = LookupClassByName(spec.base_class_name, std::nullopt);
  if (!base_cid.has_value())
    return;
  static thread_local uint32_t inst_depth = 0u;
  auto materialize_arg_default = [&](const std::string& tname) {
    if (inst_depth >= 8u || tname.empty())
      return;
    const auto acid = LookupClassByName(tname, std::nullopt);
    if (!acid.has_value() || *acid == *base_cid || !IsUnspecializedTemplate(*acid) ||
        acid->Index() >= class_ast_by_id_.size() || acid->Index() >= class_param_envs_.size())
      return;
    const lang::ClassDecl* acls = class_ast_by_id_[acid->Index()];
    if (acls == nullptr || !AllClassParamsHaveDefaults(*acls))
      return;
    const std::string abase = design_.classes[acid->Index()].name;
    ++inst_depth;
    lang::ClassSpecialization aspec;
    aspec.base_class_name = abase;
    InstantiateClassSpecialization(
        FormatCanonicalClassSpecName(abase, *acls, class_param_envs_[acid->Index()]), aspec);
    --inst_depth;
  };
  for (const lang::ClassSpecArg& a : spec.args)
    if (a.is_type && a.type_val.kind == lang::BaseTypeKind::kNamed)
      materialize_arg_default(a.type_val.type_name);
  if (design_.class_by_name.contains(mangled))
    return;
  const lang::ClassDecl* cls = class_ast_by_id_[base_cid->Index()];
  const std::string canon_base(StripTrailingSpecParams(design_.classes[base_cid->Index()].name));
  const bool is_default_capable =
      IsUnspecializedTemplate(*base_cid) && AllClassParamsHaveDefaults(*cls);
  const std::string default_canon =
      is_default_capable
          ? FormatCanonicalClassSpecName(canon_base, *cls, class_param_envs_[base_cid->Index()])
          : std::string{};
  const ClassId cid(static_cast<uint32_t>(design_.classes.size()));
  design_.classes.push_back(ir::SimClassDef{.id = cid,
                                            .name = mangled,
                                            .is_virtual = cls->is_virtual,
                                            .is_interface_class = cls->is_interface_class,
                                            .base_class = ClassId::Invalid()});
  class_ast_by_id_.push_back(cls);
  const auto pkg_it = class_decl_pkg_.find(cls);
  const std::string owner_pkg = (pkg_it != class_decl_pkg_.end()) ? pkg_it->second : std::string{};
  class_pkg_by_id_.push_back(owner_pkg);
  const lang::ElaboratedInstance* base_owner =
      (base_cid->Index() < class_owner_inst_by_id_.size()) ? class_owner_inst_by_id_[base_cid->Index()] : nullptr;
  class_owner_inst_by_id_.push_back(base_owner);
  enclosing_class_by_id_.push_back(
      (base_cid->Index() < enclosing_class_by_id_.size()) ? enclosing_class_by_id_[base_cid->Index()] : ClassId::Invalid());
  class_param_envs_.emplace_back();
  BindDefaultClassParams(cid, *cls);
  ApplyClassSpecOverrides(cid, *cls, spec);

  const std::string canonical = FormatCanonicalClassSpecName(canon_base, *cls, class_param_envs_[cid.Index()]);
  const bool pkg_colliding_base = (base_owner == nullptr) && (StripPkgPrefix(canon_base) != canon_base);
  const std::string base_key(StripPkgPrefix(StripTrailingSpecParams(spec.base_class_name)));
  const std::string alt_alias =
      (!pkg_colliding_base && base_key != canon_base)
          ? FormatCanonicalClassSpecName(base_key, *cls, class_param_envs_[cid.Index()])
          : std::string{};
  const bool alias_mangled = !pkg_colliding_base || (StripPkgPrefix(mangled) != mangled);
  ClassId target_cid = cid;
  if (const auto existing = design_.class_by_name.find(canonical);
      existing != design_.class_by_name.end()) {
    design_.classes.pop_back(), class_ast_by_id_.pop_back(), class_pkg_by_id_.pop_back();
    class_owner_inst_by_id_.pop_back(), enclosing_class_by_id_.pop_back();
    class_param_envs_.pop_back();
    target_cid = existing->second;
  } else {
    design_.classes[cid.Index()].name = canonical;
    design_.class_by_name.emplace(canonical, cid);
  }
  if (alias_mangled) design_.class_by_name.emplace(mangled, target_cid);
  if (!alt_alias.empty() && alt_alias != mangled && alt_alias != canonical) design_.class_by_name.emplace(alt_alias, target_cid);
  if (base_owner == nullptr) {
    if (!owner_pkg.empty() && !canonical.starts_with(owner_pkg + "::")) design_.class_by_name.try_emplace(owner_pkg + "::" + canonical, target_cid);
    else if (owner_pkg.empty() && !canonical.starts_with("$unit::")) design_.class_by_name.try_emplace("$unit::" + canonical, target_cid);
  }
  if (is_default_capable && canonical == default_canon) {
    RedirectBareDefaultClassMaps(design_, inst_local_classes_, pkg_classes_, unit_classes_by_name_,
                                 *base_cid, target_cid, base_owner, owner_pkg, canon_base,
                                 cls->name);
    if (base_cid->Index() < enclosing_class_by_id_.size() &&
        enclosing_class_by_id_[base_cid->Index()].IsValid())
      for (auto& kv : design_.class_by_name)
        if (kv.second == *base_cid)
          kv.second = target_cid;
  }
  if (!cls->nested_classes.empty())
    for (size_t k = 0; k < enclosing_class_by_id_.size(); ++k)
      if (enclosing_class_by_id_[k].IsValid() &&
          class_ast_by_id_[enclosing_class_by_id_[k].Index()] == cls &&
          class_owner_inst_by_id_[k] == base_owner && class_pkg_by_id_[k] == owner_pkg &&
          class_ast_by_id_[k] != nullptr &&
          StripTrailingSpecParams(design_.classes[k].name) == design_.classes[k].name) {
        const auto nit = design_.class_by_name.find(design_.classes[k].name);
        design_.class_by_name.try_emplace(
            canonical + "::" + class_ast_by_id_[k]->name,
            (nit != design_.class_by_name.end() && nit->second.IsValid()) ? nit->second
                                                                          : design_.classes[k].id);
      }
  if (target_cid == cid) {
    std::vector<std::pair<std::string, std::string>> pending_targs;
    for (const auto& [pname, rt] : class_param_envs_[cid.Index()].type_params)
      if (rt.kind == lang::BaseTypeKind::kNamed && !rt.type_name.empty())
        pending_targs.emplace_back(pname, rt.type_name);
    for (const auto& [pname, tn] : pending_targs) {
      materialize_arg_default(tn);
      if (const auto ncid = LookupClassByName(tn, std::nullopt);
          ncid.has_value() && ncid->Index() < design_.classes.size())
        class_param_envs_[cid.Index()].type_params[pname].type_name =
            design_.classes[ncid->Index()].name;
    }
  }
}

SignalId Lowerer::RegisterStaticLocalSignal(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                                            std::string name, std::string full_path,
                                            std::optional<size_t> sidx) {
  const SignalId ssid(static_cast<uint32_t>(design_.signals.size()));
  ir::HvlKind hk = ClassifyHvlKind(lrt, {}, sidx);
  bool key_is_str = false, key_sg = true;
  uint32_t key_w = 0u;
  const bool elem_is_str = (lrt.kind == lang::BaseTypeKind::kString);
  ClassId key_cid = ClassId::Invalid();
  std::optional<uint32_t> key_eid;
  const auto& eff_udims = *EffectiveUnpackedDims(lv.type, &lv.unpacked_dims, sidx);
  auto bind_assoc_key = [&](const AssocKeyInfo& aki) {
    hk = ir::HvlKind::kAssocArray;
    key_is_str = aki.is_string;
    key_w = aki.key_width;
    key_sg = aki.key_signed;
    key_cid = aki.key_class_id;
    key_eid = aki.key_enum_id;
  };
  if (!eff_udims.empty()) {
    const lang::RangeDim& ud = eff_udims[0];
    if (ud.kind == lang::RangeDim::Kind::kQueue)
      hk = ir::HvlKind::kQueue;
    else if (ud.kind == lang::RangeDim::Kind::kDynamic)
      hk = ir::HvlKind::kDynArray;
    else if (const auto aki = TryResolveAssocKeyDim(ud, sidx))
      bind_assoc_key(*aki);
  } else if (!lrt.unpacked_dims.empty()) {
    const auto& rud = lrt.unpacked_dims[0];
    if (rud.kind == lang::RangeDim::Kind::kQueue)
      hk = ir::HvlKind::kQueue;
    else if (rud.kind == lang::RangeDim::Kind::kDynamic)
      hk = ir::HvlKind::kDynArray;
    else if (rud.kind == lang::RangeDim::Kind::kAssociative) {
      hk = ir::HvlKind::kAssocArray;
      if (const auto aki = TryResolveAssocKeyDim(
              lang::RangeDim{.kind = rud.kind, .assoc_key_type = rud.assoc_key_type}, sidx))
        bind_assoc_key(*aki);
    }
  }
  ClassId scid = ClassId::Invalid();
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       lrt.kind == lang::BaseTypeKind::kNamed))
    if (const auto cit = LookupClassByName(lrt.type_name, sidx))
      scid = *cit;
  Logic4 init_val = (hk != ir::HvlKind::kNone)
                        ? Logic4::Zero(64, false)
                        : ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name);
  if (lv.init != nullptr && hk == ir::HvlKind::kNone) {
    if (lrt.kind == lang::BaseTypeKind::kReal) {
      if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&lv.init->node))
        init_val = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
    } else if (auto cv = EvalStaticLogic(*lv.init, sidx.value_or(0)))
      init_val = cv->Resize(lrt.width, lrt.is_signed);
  }
  std::vector<uint32_t> emb_offs;
  std::vector<ir::HvlKind> emb_kinds;
  CollectStructHandleOffsets(&lv.type, lrt, sidx, lv.name, emb_offs);
  AlignStructHandleKinds(lrt.struct_fields, emb_offs, emb_kinds);
  const ir::HvlKind leaf_hk = ClassifyHvlKind(lrt, {}, sidx);
  const bool sh_elem = (eff_udims.size() == 1u && IsScalarHandleHvlKind(leaf_hk));
  std::optional<uint32_t> scgid;
  if (leaf_hk == ir::HvlKind::kCovergroup)
    if (const auto git = design_.covergroup_by_name.find(lrt.type_name);
        git != design_.covergroup_by_name.end())
      scgid = git->second;
  ir::HvlKind s_elem_hk = LookupInnerElemHvlKind(lv.type, lv.unpacked_dims, sidx);
  if (s_elem_hk == ir::HvlKind::kNone && sh_elem)
    s_elem_hk = leaf_hk;
  design_.signals.push_back(ir::SimSignal{
      .id = ssid,
      .scope = sidx.has_value() ? scopes_[*sidx].scope_id : ScopeId(0),
      .name = std::move(name),
      .full_path = std::move(full_path),
      .width = (hk != ir::HvlKind::kNone) ? 64u : lrt.width,
      .msb = (hk != ir::HvlKind::kNone) ? 63 : lrt.msb,
      .lsb = (hk != ir::HvlKind::kNone) ? 0 : lrt.lsb,
      .is_signed = (hk == ir::HvlKind::kNone) && lrt.is_signed,
      .four_state = (hk == ir::HvlKind::kNone) && lrt.four_state,
      .net_kind = NetKind::kVar,
      .hvl_kind = hk,
      .class_id = scid,
      .covergroup_id = scgid,
      .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(lrt) : std::nullopt,
      .hvl_key_is_string = key_is_str,
      .hvl_key_width = key_w,
      .hvl_key_signed = key_sg,
      .hvl_key_class_id = key_cid,
      .hvl_key_enum_id = key_eid,
      .hvl_elem_is_string = elem_is_str,
      .hvl_elem_kind = s_elem_hk,
      .hvl_elem_width = sh_elem ? 64u : lrt.width,
      .hvl_elem_signed = !sh_elem && lrt.is_signed,
      .hvl_elem_four_state = !sh_elem && lrt.four_state,
      .queue_capacity = OuterQueueCapacity(lv.type, lv.unpacked_dims, sidx),
      .elem_queue_capacity = InnerQueueCapacity(lv.type, lv.unpacked_dims, sidx),
      .has_explicit_init = (lv.init != nullptr),
      .init_val = std::move(init_val),
      .backing_net = NetId::Invalid(),
      .embedded_handle_offsets = std::move(emb_offs),
      .embedded_handle_kinds = std::move(emb_kinds),
      .loc = lv.loc,
      .is_real = (lrt.kind == lang::BaseTypeKind::kReal) && hk == ir::HvlKind::kNone,
  });
  if (hk == ir::HvlKind::kNone && eff_udims.empty() && lrt.unpacked_dims.empty() &&
      lrt.packed_dims.size() >= 2u)
    design_.signal_packed_dims.emplace(ssid.raw, lrt.packed_dims);
  if (eff_udims.size() == 1u)
    BindFixedScalarHandleSignal(design_.signals.back(), eff_udims[0], sidx.value_or(0));
  if (const size_t total_ud = std::max(eff_udims.size(), lrt.unpacked_dims.size()); total_ud > 0u) {
    sig_unpacked_dim_count_[ssid.raw] = static_cast<uint32_t>(total_ud);
    if (total_ud >= 2u)
      if (auto lu = BuildUnpackedDimsMeta(&lv.type, std::span(lv.unpacked_dims.data(), lv.unpacked_dims.size()),
                                          lrt, sidx, sidx.value_or(scopes_.size()));
          lu.size() >= 2u)
        design_.signal_unpacked_dims.emplace(ssid.raw, std::move(lu));
  }
  return ssid;
}

std::optional<Lowerer::AssocKeyInfo> Lowerer::TryResolveAssocKeyDim(const lang::RangeDim& ud,
                                                                    std::optional<size_t> sidx) {
  auto classify = [&](const lang::ResolvedType& rt) -> AssocKeyInfo {
    const auto cid = !rt.type_name.empty() ? LookupClassByName(rt.type_name, sidx) : std::nullopt;
    const bool is_str = (rt.kind == lang::BaseTypeKind::kString);
    return {.is_string = is_str,
            .key_width = cid.has_value() ? 64u : (is_str ? 0u : rt.width),
            .key_signed = cid.has_value() ? false : rt.is_signed,
            .key_class_id = cid.value_or(ClassId::Invalid()),
            .key_enum_id = RegisterEnumType(rt)};
  };
  auto walk_cls_td = [&](ClassId st, const std::string& kn) -> std::optional<AssocKeyInfo> {
    for (uint32_t g = 0u; g < 32u && st.IsValid() && st.Index() < design_.classes.size();
         ++g, st = design_.classes[st.Index()].base_class) {
      if (st.Index() >= class_param_envs_.size())
        continue;
      const auto& pe = class_param_envs_[st.Index()];
      for (const auto* m : {&pe.type_params, &pe.typedefs})
        if (const auto it = m->find(kn); it != m->end())
          return classify(it->second);
    }
    return std::nullopt;
  };
  auto lookup_pkg_td = [&](const std::string& p,
                           const std::string& kn) -> std::optional<AssocKeyInfo> {
    if (const auto pit = elab_.package_typedefs.find(p); pit != elab_.package_typedefs.end())
      if (const auto tit = pit->second.find(kn); tit != pit->second.end())
        return classify(tit->second);
    if (const auto pit = pkg_typedef_asts_by_pkg_.find(p); pit != pkg_typedef_asts_by_pkg_.end())
      if (const auto tit = pit->second.find(kn); tit != pit->second.end() && tit->second)
        return classify(ResolveDataTypeFull(tit->second->type, sidx));
    return std::nullopt;
  };
  if (ud.kind == lang::RangeDim::Kind::kAssociative) {
    const std::string& raw = ud.assoc_key_type;
    if (raw == "string")
      return AssocKeyInfo{.is_string = true};
    uint32_t kw = 0u;
    bool ks = true;
    if (ParseBuiltinAssocKeyType(raw, sidx, kw, ks))
      return AssocKeyInfo{.is_string = false, .key_width = kw, .key_signed = ks};
    if (IsBuiltinAssocKeyPrefix(raw, ks))
      return AssocKeyInfo{.is_string = false, .key_width = 0u, .key_signed = ks};
    if (const auto cid = LookupClassByName(raw, sidx))
      return AssocKeyInfo{.key_width = 64u, .key_signed = false, .key_class_id = *cid};
    lang::DataType dt{.kind = lang::BaseTypeKind::kNamed};
    if (const size_t sep = raw.rfind("::"); sep != std::string::npos) {
      dt.package_name = lang::CompactString(raw.substr(0u, sep));
      dt.type_name = lang::CompactString(raw.substr(sep + 2u));
      if (const auto cid = LookupClassByName(dt.type_name, sidx))
        return AssocKeyInfo{.key_width = 64u, .key_signed = false, .key_class_id = *cid};
    } else
      dt.type_name = lang::CompactString(raw);
    return classify(ResolveDataTypeFull(dt, sidx));
  }
  const auto* id = (ud.kind == lang::RangeDim::Kind::kSize && ud.msb)
                       ? std::get_if<lang::IdentExpr>(&ud.msb->node)
                       : nullptr;
  if (!id)
    return std::nullopt;
  const std::string& kn = id->name;
  if (!id->package_scope.empty() || !id->scope_chain.empty()) {
    if (!id->package_scope.empty())
      if (auto r = lookup_pkg_td(id->package_scope, kn))
        return r;
    const auto scid = ResolveScopedClassTarget(*id, sidx);
    return scid ? walk_cls_td(*scid, kn) : std::nullopt;
  }
  if (kn == "string" || kn == "process")
    return AssocKeyInfo{.is_string = (kn == "string"),
                        .key_width = (kn == "process") ? 64u : 0u,
                        .key_signed = false};
  if (const auto cid = LookupClassByName(kn, sidx))
    return AssocKeyInfo{.key_width = 64u, .key_signed = false, .key_class_id = *cid};
  if (const auto bit = block_typedefs_.find(kn); bit != block_typedefs_.end())
    return classify(bit->second);
  if (auto r = walk_cls_td(current_class_, kn))
    return r;
  if (sidx && *sidx < scopes_.size() && scopes_[*sidx].elab)
    if (const auto* st = scopes_[*sidx].elab->FindTypedef(kn))
      return classify(*st);
  std::optional<AssocKeyInfo> imp;
  if (ForEachLocalImportPkg(
          kn, [&](const std::string& p) { return (imp = lookup_pkg_td(p, kn)).has_value(); }))
    return imp;
  if (const auto it = all_package_typedefs_.find(kn); it != all_package_typedefs_.end())
    return classify(*it->second);
  if (const auto it = pkg_typedef_ast_by_name_.find(kn);
      it != pkg_typedef_ast_by_name_.end() && it->second)
    return classify(ResolveDataTypeFull(it->second->type, sidx));
  if (elab_.unit_scope)
    if (const auto it = elab_.unit_scope->typedefs.find(kn); it != elab_.unit_scope->typedefs.end())
      return classify(it->second);
  const auto ft = fallback_scope_typedefs_.find(kn);
  return (ft != fallback_scope_typedefs_.end()) ? std::optional<AssocKeyInfo>(classify(*ft->second))
                                                : std::nullopt;
}

}  // namespace svpp::frontend::detail
