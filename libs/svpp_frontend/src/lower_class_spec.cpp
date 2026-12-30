/**
 * @file lower_class_spec.cpp
 * @brief Parameterized class specialization discovery and nested specialization instantiation (IEEE
 * 1800 §8.25).
 */
#include <fmt/format.h>

#include <algorithm>
#include <unordered_set>

#include "lower_internal.hpp"
#include "sv/sema/type_format.hpp"

namespace svpp::frontend::detail {

std::vector<lang::ScopeSegment> BuildDataTypeScopeChain(const lang::DataType& dt);
std::string BuildDataTypeQualifiedBase(const lang::DataType& dt);

void Lowerer::InstantiateBareDefaultClassSpec(const lang::CompactVector<lang::ScopeSegment>& chain,
                                              size_t ci, std::optional<size_t> sidx) {
  if (ci >= chain.size() || design_.classes.size() >= 32768u) {
    return;
  }
  const bool lead_pkg = chain.size() > 1u && chain[0].param_args.empty() &&
                        (chain[0].name == "$unit" || elab_.packages.contains(chain[0].name));
  const std::string_view pkg = lead_pkg ? std::string_view(chain[0].name) : std::string_view{};
  std::string qname;
  for (size_t k = lead_pkg ? 1u : 0u; k <= ci; ++k) {
    qname = qname.empty() ? chain[k].name : (qname + "::" + chain[k].name);
  }
  if (qname.empty()) {
    return;
  }
  const auto bit = LookupClassByName(qname, sidx, pkg);
  if (!bit.has_value() || bit->Index() >= class_ast_by_id_.size() ||
      bit->Index() >= class_param_envs_.size()) {
    return;
  }
  if (!lead_pkg && chain.size() == 1u && elab_.packages.contains(qname) &&
      class_owner_inst_by_id_[bit->Index()] == nullptr &&
      class_pkg_by_id_[bit->Index()] == qname) {
    return;
  }
  const lang::ClassDecl* cls = class_ast_by_id_[bit->Index()];
  if (cls == nullptr || cls->params.empty() || !IsUnspecializedTemplate(*bit) ||
      !AllClassParamsHaveDefaults(*cls)) {
    return;
  }
  const std::string base_name = design_.classes[bit->Index()].name;
  const std::string canon =
      FormatCanonicalClassSpecName(base_name, *cls, class_param_envs_[bit->Index()]);
  lang::ClassSpecialization spec;
  spec.base_class_name = base_name;
  InstantiateClassSpecialization(canon, spec);
}

void Lowerer::DiscoverInstanceClassSpecs() {
  // Walk elaborated module/interface instances at Pass 0 for parameterized class references
  // that depend on per-instance module parameters (e.g., `C#(W)::cnt` or `C#(W) h` inside
  // `sub #(16) u2()`).
  struct InstScanner {
    Lowerer& self;
    std::optional<size_t> sidx;

    void RegSpec(std::string_view raw_base, const std::vector<lang::ClassParamArg>& ast_args) {
      if (ast_args.empty() || self.design_.classes.size() >= 32768u)
        return;
      const auto bit = self.LookupClassByName(raw_base, sidx);
      if (!bit.has_value() || bit->Index() >= self.class_ast_by_id_.size())
        return;
      const std::string base_name = self.design_.classes[bit->Index()].name;
      const lang::ClassDecl* cls = self.class_ast_by_id_[bit->Index()];
      if (!cls || cls->params.empty())
        return;
      const std::string owner_pkg = (bit->Index() < self.class_pkg_by_id_.size())
                                        ? self.class_pkg_by_id_[bit->Index()]
                                        : std::string{};
      lang::ClassSpecialization spec;
      spec.base_class_name = base_name;
      for (size_t ai = 0u; ai < ast_args.size(); ++ai) {
        const auto& arg = ast_args[ai];
        const lang::ParamDecl* pdecl = nullptr;
        if (!arg.param_name.empty()) {
          for (const auto& p : cls->params)
            if (p.name == arg.param_name) {
              pdecl = &p;
              break;
            }
        } else if (ai < cls->params.size()) {
          pdecl = &cls->params[ai];
        }
        if (arg.is_type && arg.type_val &&
            (!arg.type_val->class_param_args.empty() || !arg.type_val->scope_segments.empty())) {
          Type(*arg.type_val);
        }
        lang::ClassSpecArg sa;
        if (!self.ResolveSingleClassSpecArg(arg, pdecl, sidx, nullptr, sa, nullptr, owner_pkg)) {
          return;
        }
        if (sa.is_type && sa.type_val.kind == lang::BaseTypeKind::kNamed &&
            !self.LookupClassByName(sa.type_val.type_name, sidx).has_value() &&
            !self.design_.class_by_name.contains(sa.type_val.type_name)) {
          return;
        }
        spec.args.push_back(std::move(sa));
      }
      self.InstantiateClassSpecialization(
          self.ResolveClassSpecMangledName(base_name, ast_args, sidx), spec);
    }
    void Args(const lang::CompactVector<lang::ClassParamArg>& pa) {
      for (const auto& a : pa)
        if (a.is_type && a.type_val)
          Type(*a.type_val);
        else
          Expr(a.expr_val.get());
    }
    void Chain(const lang::CompactVector<lang::ScopeSegment>& chain) {
      const bool lead_pkg =
          chain.size() > 1u && chain[0].param_args.empty() &&
          (chain[0].name == "$unit" || self.elab_.packages.contains(chain[0].name));
      std::string qual;
      for (size_t ci = lead_pkg ? 1u : 0u; ci < chain.size(); ++ci) {
        const auto& seg = chain[ci];
        qual = qual.empty() ? seg.name : (qual + "::" + seg.name);
        if (!seg.param_args.empty()) {
          Args(seg.param_args);
          const std::string bname = lead_pkg ? (chain[0].name + "::" + qual) : qual;
          RegSpec(bname, seg.param_args);
        } else {
          self.InstantiateBareDefaultClassSpec(chain, ci, sidx);
        }
      }
    }
    void Type(const lang::DataType& dt) {
      if (!dt.scope_segments.empty()) {
        Chain(BuildDataTypeScopeChain(dt));
      }
      if (!dt.class_param_args.empty()) {
        Args(dt.class_param_args), RegSpec(BuildDataTypeQualifiedBase(dt), dt.class_param_args);
      }
      for (const auto& rd : dt.packed_dims)
        Expr(rd.msb.get()), Expr(rd.lsb.get());
      for (const auto& sf : dt.struct_fields) {
        if (sf.type)
          Type(*sf.type);
        Expr(sf.default_init.get());
      }
      if (dt.enum_base)
        Type(*dt.enum_base);
      Expr(dt.type_op_expr.get());
    }
    void Expr(const lang::Expr* e) {
      if (!e)
        return;
      std::visit(
          [&](const auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, lang::IdentExpr>)
              Chain(n.scope_chain);
            else if constexpr (std::is_same_v<T, lang::NewExpr>) {
              Chain(n.scope_chain), Expr(n.array_size.get());
              for (const auto& a : n.args)
                Expr(a.get());
            } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
              Chain(n.scope_chain);
              if (n.target_data_type)
                Type(*n.target_data_type);
              Expr(n.width_expr.get()), Expr(n.operand.get());
            } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
              Chain(n.scope_chain);
              if (n.target_data_type)
                Type(*n.target_data_type);
              Expr(n.size_expr.get());
              for (const auto& it : n.items)
                Expr(it.key_expr.get()), Expr(it.value.get());
            } else if constexpr (std::is_same_v<T, lang::TypeArgExpr>) {
              if (n.type)
                Type(*n.type);
            } else if constexpr (std::is_same_v<T, lang::TypeOpExpr>) {
              if (n.data_type)
                Type(*n.data_type);
              Expr(n.expr.get());
            } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
              Expr(n.value.get());
              for (const auto& r : n.ranges)
                Expr(r.low.get()), Expr(r.high.get());
            } else if constexpr (std::is_same_v<T, lang::MemberExpr>)
              Expr(n.base.get());
            else if constexpr (std::is_same_v<T, lang::IndexExpr>)
              Expr(n.base.get()), Expr(n.index.get());
            else if constexpr (std::is_same_v<T, lang::SliceExpr>)
              Expr(n.base.get()), Expr(n.lhs.get()), Expr(n.rhs.get());
            else if constexpr (std::is_same_v<T, lang::UnaryExpr>)
              Expr(n.operand.get());
            else if constexpr (std::is_same_v<T, lang::BinaryExpr> ||
                               std::is_same_v<T, lang::AssignExpr>)
              Expr(n.lhs.get()), Expr(n.rhs.get());
            else if constexpr (std::is_same_v<T, lang::TernaryExpr>)
              Expr(n.cond.get()), Expr(n.then_expr.get()), Expr(n.else_expr.get());
            else if constexpr (std::is_same_v<T, lang::CallExpr>) {
              Expr(n.callee.get()), Expr(n.array_with_expr.get());
              for (const auto& a : n.args)
                Expr(a.get());
            } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
              for (const auto& el : n.elements)
                Expr(el.get());
            } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
              Expr(n.count.get());
              for (const auto& el : n.elements)
                Expr(el.get());
            } else if constexpr (std::is_same_v<T, lang::StreamExpr>) {
              if (n.slice_type)
                Type(*n.slice_type);
              Expr(n.slice_expr.get());
              for (const auto& el : n.elements)
                Expr(el.get());
            }
          },
          e->node);
    }
    void Vars(std::span<const lang::VarDecl> v) {
      for (const auto& lv : v)
        Type(lv.type), Expr(lv.init.get());
    }
    void Stmt(const lang::Stmt* st) {
      if (!st)
        return;
      std::visit(
          [&](const auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, lang::BlockStmt>) {
              const ScopedScopeState scope_guard(self.active_local_imports_, n.local_imports,
                                                 self.block_typedefs_);
              for (const auto& td : n.local_typedefs)
                if (td) {
                  Type(td->type);
                  if (!td->name.empty())
                    self.block_typedefs_.insert_or_assign(td->name,
                                                          self.ResolveDataTypeFull(td->type, sidx));
                }
              Vars(n.local_vars);
              for (const auto& s : n.stmts)
                Stmt(s.get());
            } else if constexpr (std::is_same_v<T, lang::AssignStmt>)
              Expr(n.lhs.get()), Expr(n.rhs.get());
            else if constexpr (std::is_same_v<T, lang::ExprStmt>)
              Expr(n.expr.get());
            else if constexpr (std::is_same_v<T, lang::ReturnStmt>)
              Expr(n.value.get());
            else if constexpr (std::is_same_v<T, lang::IfStmt>)
              Expr(n.cond.get()), Stmt(n.then_branch.get()), Stmt(n.else_branch.get());
            else if constexpr (std::is_same_v<T, lang::ForStmt>) {
              Vars(n.init_vars);
              for (const auto& s : n.init_stmts)
                Stmt(s.get());
              Expr(n.cond.get());
              for (const auto& s : n.step_stmts)
                Stmt(s.get());
              Stmt(n.body.get());
            } else if constexpr (std::is_same_v<T, lang::ForeachStmt>)
              Expr(n.array_expr.get()), Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
              Vars(n.locals);
              for (const auto& br : n.branches)
                Stmt(br.get());
            } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
              Expr(n.selector.get());
              for (const auto& ci : n.items) {
                for (const auto& p : ci.patterns)
                  Expr(p.get());
                Stmt(ci.body.get());
              }
            } else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                                 std::is_same_v<T, lang::WaitStmt>)
              Expr(n.cond.get()), Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::RepeatStmt>)
              Expr(n.count.get()), Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::ForeverStmt> ||
                               std::is_same_v<T, lang::DelayStmt> ||
                               std::is_same_v<T, lang::EventCtrlStmt>)
              Stmt(n.body.get());
          },
          st->node);
    }
    void Sub(const lang::SubprogramDecl& sub) {
      const ScopedScopeState scope_guard(self.active_local_imports_, sub.local_imports,
                                         self.block_typedefs_);
      for (const auto& td : sub.local_typedefs) {
        Type(td.type);
        if (!td.name.empty())
          self.block_typedefs_.insert_or_assign(td.name, self.ResolveDataTypeFull(td.type, sidx));
      }
      Type(sub.return_type);
      for (const auto& arg : sub.args)
        Type(arg.type), Expr(arg.default_value.get());
      Vars(sub.local_vars);
      for (const auto& st : sub.body)
        Stmt(st.get());
    }
    void Items(std::span<const lang::ModuleItem> items) {
      for (const auto& item : items) {
        if (const auto* vd = std::get_if<lang::VarDecl>(&item.node))
          Type(vd->type), Expr(vd->init.get());
        else if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node))
          Type(td->type);
        else if (!sidx.has_value() && std::holds_alternative<lang::SubprogramDecl>(item.node))
          Sub(std::get<lang::SubprogramDecl>(item.node));
        else if (const auto* gif = std::get_if<lang::GenerateIfDecl>(&item.node))
          Items(gif->then_items), Items(gif->else_items);
        else if (const auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node))
          Items(gfor->body_items);
      }
    }
  };

  auto walk_inst = [&](auto&& self, const lang::ElaboratedInstance& inst) -> void {
    const ScopedTempInstScope inst_guard(scopes_, scope_by_elab_, inst_local_classes_, &inst);
    InstScanner sc{*this, inst_guard.sidx};
    if (inst.decl)
      sc.Items(inst.decl->items);
    for (const lang::ClassDecl* cls : inst.Classes()) {
      if (!cls || !cls->params.empty())
        continue;
      if (!cls->base_name.empty() && !cls->base_param_args.empty())
        sc.RegSpec(cls->base_name, cls->base_param_args);
      for (const auto& td : cls->typedefs)
        sc.Type(td.type);
      sc.Vars(cls->fields);
      for (const auto& m : cls->methods)
        sc.Sub(m);
    }
    const auto& procs = inst.Processes();
    const auto& proc_gen_ctxs = inst.ProcessGenCtxs();
    for (size_t pi = 0u; pi < procs.size(); ++pi) {
      if (!procs[pi])
        continue;
      const lang::GenerateContext* gctx =
          pi < proc_gen_ctxs.size() ? proc_gen_ctxs[pi].get() : nullptr;
      const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, gctx, inst_guard.sidx);
      sc.Stmt(procs[pi]->body.get());
    }
    for (const lang::SubprogramDecl* sub : inst.Subprograms())
      if (sub)
        sc.Sub(*sub);
    for (const lang::ElaboratedInstance& child : inst.children)
      self(self, child);
  };

  for (const lang::ElaboratedInstance& root : elab_.roots)
    walk_inst(walk_inst, root);
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (!pdecl)
      continue;
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, pname);
    InstScanner sc{*this, std::nullopt};
    sc.Items(pdecl->items);
  }
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, std::string{});
  InstScanner unit_sc{*this, std::nullopt};
  unit_sc.Items(unit_items_);
}

void Lowerer::InstantiateNestedClassSpec(std::string_view base_name,
                                         const std::vector<lang::ClassParamArg>& ast_args) {
  if (ast_args.empty() || design_.classes.size() >= 32768u) {
    return;
  }
  const auto bit = LookupClassByName(base_name, std::nullopt);
  if (!bit.has_value() || bit->Index() >= class_ast_by_id_.size()) {
    return;
  }
  const std::string canon_base = design_.classes[bit->Index()].name;
  const lang::ClassDecl* base_cls = class_ast_by_id_[bit->Index()];
  if (base_cls == nullptr || base_cls->params.empty()) {
    return;
  }
  const std::string owner_pkg =
      (bit->Index() < class_pkg_by_id_.size()) ? class_pkg_by_id_[bit->Index()] : std::string{};
  lang::ClassSpecialization spec;
  spec.base_class_name = canon_base;
  std::vector<std::pair<std::string, const lang::CompactVector<lang::RangeDim>*>> arg_udims;
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ClassParamArg& arg = ast_args[ai];
    const lang::ParamDecl* pdecl = nullptr;
    if (!arg.param_name.empty()) {
      for (const lang::ParamDecl& p : base_cls->params) {
        if (p.name == arg.param_name) {
          pdecl = &p;
          break;
        }
      }
    } else if (ai < base_cls->params.size()) {
      pdecl = &base_cls->params[ai];
    }
    if (arg.is_type && arg.type_val != nullptr) {
      if (!arg.type_val->scope_segments.empty()) {
        const auto chain = BuildDataTypeScopeChain(*arg.type_val);
        const bool lead_pkg =
            chain.size() > 1u && chain[0].param_args.empty() &&
            (chain[0].name == "$unit" || elab_.packages.contains(chain[0].name));
        std::string qual;
        for (size_t ci = lead_pkg ? 1u : 0u; ci < chain.size(); ++ci) {
          qual = qual.empty() ? chain[ci].name : (qual + "::" + chain[ci].name);
          if (!chain[ci].param_args.empty()) {
            InstantiateNestedClassSpec(lead_pkg ? (chain[0].name + "::" + qual) : qual,
                                       chain[ci].param_args);
          }
        }
      }
      if (!arg.type_val->class_param_args.empty()) {
        InstantiateNestedClassSpec(BuildDataTypeQualifiedBase(*arg.type_val),
                                   arg.type_val->class_param_args);
      }
    }
    lang::ClassSpecArg sa;
    const lang::CompactVector<lang::RangeDim>* udims = nullptr;
    if (!ResolveSingleClassSpecArg(arg, pdecl, std::nullopt, nullptr, sa, &udims, owner_pkg)) {
      return;
    }
    if (udims != nullptr && pdecl != nullptr) {
      arg_udims.emplace_back(pdecl->name, udims);
    }
    spec.args.push_back(std::move(sa));
  }
  const std::string mangled = ResolveClassSpecMangledName(canon_base, ast_args, std::nullopt);
  // Measure true parenthesis nesting depth (not total `#(` occurrences, which double-counts
  // sibling args such as `uvm_tlm_if_base#(T, T)` and `uvm_registry_common#(reg#(T), ..., T)`).
  size_t cur_depth = 0u;
  size_t max_depth = 0u;
  bool in_str = false;
  for (size_t i = 0u; i < mangled.size(); ++i) {
    const char c = mangled[i];
    if (c == '"' && (i == 0u || mangled[i - 1u] != '\\')) {
      in_str = !in_str;
      continue;
    }
    if (in_str) {
      continue;
    }
    if (c == '(') {
      ++cur_depth;
      if (cur_depth > max_depth) {
        max_depth = cur_depth;
      }
    } else if (c == ')' && cur_depth > 0u) {
      --cur_depth;
    }
  }
  if (max_depth > 8u) {
    return;
  }
  if (!design_.class_by_name.contains(mangled)) {
    InstantiateClassSpecialization(mangled, spec);
  }
  if (!arg_udims.empty()) {
    if (const auto cit = design_.class_by_name.find(mangled);
        cit != design_.class_by_name.end() && cit->second.Index() < class_param_envs_.size()) {
      for (const auto& [pname, u] : arg_udims) {
        class_param_envs_[cit->second.Index()].type_param_unpacked_dims.insert_or_assign(pname, u);
      }
    }
  }
}

ResolvedBaseTypedef Lowerer::ResolveTypedefChainForBase(ClassId cid, std::string_view raw_name,
                                                        std::optional<size_t> sidx) const {
  auto strip_pkg_prefix = [&](std::string_view name, std::string& out_pkg, std::string& out_bare) {
    if (const size_t sep = name.rfind("::"); sep != std::string_view::npos) {
      const std::string_view pfx = name.substr(0u, sep);
      if (pfx == "$unit" || elab_.packages.contains(std::string(pfx))) {
        out_pkg = std::string(pfx);
        out_bare = std::string(name.substr(sep + 2u));
        return;
      }
    }
    out_pkg.clear();
    out_bare = std::string(name);
  };

  std::string cur_name(raw_name);
  std::string cur_pkg;
  if (cid.IsValid() && cid.Index() < class_ast_by_id_.size() &&
      class_ast_by_id_[cid.Index()] != nullptr && cur_name.find("::") == std::string::npos &&
      raw_name == class_ast_by_id_[cid.Index()]->base_name) {
    const SourceLoc cloc = class_ast_by_id_[cid.Index()]->loc;
    if (const auto bpit = class_base_pkg_by_loc_.find({cloc.file, cloc.line, cloc.column});
        bpit != class_base_pkg_by_loc_.end()) {
      cur_pkg = bpit->second;
    }
  }
  std::string search_pkg = !current_pkg_ctx_.empty()
                               ? current_pkg_ctx_
                               : ((cid.IsValid() && cid.Index() < class_pkg_by_id_.size())
                                      ? class_pkg_by_id_[cid.Index()]
                                      : std::string{});

  if (cid.IsValid() && cid.Index() < class_param_envs_.size() && cur_pkg.empty() &&
      cur_name.find("::") == std::string::npos) {
    const ClassParamEnv& penv = class_param_envs_[cid.Index()];
    if (const auto tit = penv.type_params.find(cur_name);
        tit != penv.type_params.end() && !tit->second.type_name.empty()) {
      cur_name = tit->second.type_name;
    } else if (const auto tdit = penv.typedefs.find(cur_name);
               tdit != penv.typedefs.end() && !tdit->second.type_name.empty()) {
      cur_name = tdit->second.type_name;
    }
  }

  std::unordered_set<std::string> visited_typedefs;
  for (uint32_t hop = 0u; hop < 16u; ++hop) {
    std::string explicit_pkg;
    std::string bare;
    strip_pkg_prefix(cur_name, explicit_pkg, bare);
    if (explicit_pkg.empty() && !cur_pkg.empty()) {
      explicit_pkg = cur_pkg;
    }
    const std::string& scope_key = !explicit_pkg.empty() ? explicit_pkg : search_pkg;
    if (!visited_typedefs.insert(scope_key + "::" + bare).second) {
      return {.base_name = bare, .def_pkg = search_pkg, .param_args = nullptr};
    }
    if (bare.find("#(") != std::string::npos) {
      return {.base_name = bare, .def_pkg = search_pkg, .param_args = nullptr};
    }

    const lang::TypedefDecl* found_td = nullptr;
    std::string td_pkg;
    auto search_pkg_ast = [&](const std::string& pname, bool allow_unexp) {
      std::unordered_set<std::string> visited;
      return VisitPackageGraph(elab_, pname, bare, visited, 0u, allow_unexp,
                               [&](const std::string& p) {
                                 if (const auto pit = pkg_typedef_asts_by_pkg_.find(p);
                                     pit != pkg_typedef_asts_by_pkg_.end()) {
                                   if (const auto tdit = pit->second.find(bare);
                                       tdit != pit->second.end() && tdit->second != nullptr) {
                                     found_td = tdit->second;
                                     td_pkg = (p == "$unit") ? std::string{} : p;
                                     return true;
                                   }
                                 }
                                 return false;
                               });
    };

    if (!explicit_pkg.empty()) {
      (void)search_pkg_ast(explicit_pkg, false);
    } else {
      if (!search_pkg.empty()) {
        (void)search_pkg_ast(search_pkg, true);
      }
      if (found_td == nullptr && cid.IsValid() && cid.Index() < class_ast_by_id_.size() &&
          class_ast_by_id_[cid.Index()] != nullptr) {
        for (const lang::ImportDecl& imp : class_ast_by_id_[cid.Index()]->imports) {
          if ((imp.symbol_name == "*" || imp.symbol_name == bare) &&
              search_pkg_ast(imp.package_name, false)) {
            break;
          }
        }
      }
      auto search_inst_items = [&](const lang::ElaboratedInstance* inst) {
        if (inst == nullptr || inst->decl == nullptr) {
          return;
        }
        for (const lang::ModuleItem& item : inst->decl->items) {
          if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
              td != nullptr && td->name == bare) {
            found_td = td;
            td_pkg.clear();
            return;
          }
        }
        for (const lang::ModuleItem& item : inst->decl->items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
              imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == bare) &&
              search_pkg_ast(imp->package_name, false)) {
            return;
          }
        }
      };
      if (found_td == nullptr && cid.IsValid() && cid.Index() < class_owner_inst_by_id_.size()) {
        search_inst_items(class_owner_inst_by_id_[cid.Index()]);
      }
      if (found_td == nullptr && sidx.has_value() && *sidx < scopes_.size()) {
        search_inst_items(scopes_[*sidx].elab);
      }
      if (found_td == nullptr) {
        (void)search_pkg_ast("$unit", false);
      }
      if (found_td == nullptr) {
        for (const lang::ImportDecl& imp : elab_.unit_imports) {
          if ((imp.symbol_name == "*" || imp.symbol_name == bare) &&
              search_pkg_ast(imp.package_name, false)) {
            break;
          }
        }
      }
    }

    if (found_td != nullptr && found_td->type.kind == lang::BaseTypeKind::kNamed &&
        !found_td->type.type_name.empty()) {
      if (found_td->type.type_name == bare && found_td->type.package_name.empty() &&
          found_td->type.scope_segments.empty() && found_td->type.class_param_args.empty()) {
        return {.base_name = bare, .def_pkg = search_pkg, .param_args = nullptr};
      }
      if (!found_td->type.class_param_args.empty()) {
        std::string target_pkg;
        std::string target_bare;
        strip_pkg_prefix(found_td->type.type_name, target_pkg, target_bare);
        return {.base_name = target_bare,
                .def_pkg = td_pkg,
                .param_args = &found_td->type.class_param_args};
      }
      cur_name = found_td->type.type_name;
      cur_pkg = found_td->type.package_name;
      search_pkg = td_pkg;
      continue;
    }

    const lang::ResolvedType* found_rt = nullptr;
    if (!explicit_pkg.empty()) {
      if (explicit_pkg == "$unit" && elab_.unit_scope != nullptr) {
        if (const auto it = elab_.unit_scope->typedefs.find(bare);
            it != elab_.unit_scope->typedefs.end()) {
          found_rt = &it->second;
        }
      } else if (const auto pit = elab_.package_typedefs.find(explicit_pkg);
                 pit != elab_.package_typedefs.end()) {
        if (const auto it = pit->second.find(bare); it != pit->second.end()) {
          found_rt = &it->second;
        }
      }
    } else {
      if (!search_pkg.empty()) {
        if (const auto pit = elab_.package_typedefs.find(search_pkg);
            pit != elab_.package_typedefs.end()) {
          if (const auto it = pit->second.find(bare); it != pit->second.end()) {
            found_rt = &it->second;
          }
        }
      }
      if (found_rt == nullptr && cid.IsValid() && cid.Index() < class_owner_inst_by_id_.size() &&
          class_owner_inst_by_id_[cid.Index()] != nullptr) {
        found_rt = class_owner_inst_by_id_[cid.Index()]->FindTypedef(bare);
      }
      if (found_rt == nullptr && sidx.has_value() && *sidx < scopes_.size() &&
          scopes_[*sidx].elab != nullptr) {
        found_rt = scopes_[*sidx].elab->FindTypedef(bare);
      }
      if (found_rt == nullptr && elab_.unit_scope != nullptr) {
        if (const auto it = elab_.unit_scope->typedefs.find(bare);
            it != elab_.unit_scope->typedefs.end()) {
          found_rt = &it->second;
        }
      }
    }
    if (found_rt != nullptr && found_rt->kind == lang::BaseTypeKind::kNamed &&
        !found_rt->type_name.empty() && found_rt->type_name != bare) {
      cur_name = found_rt->type_name;
      cur_pkg.clear();
      continue;
    }

    return {.base_name = explicit_pkg.empty() ? bare : (explicit_pkg + "::" + bare),
            .def_pkg = search_pkg,
            .param_args = nullptr};
  }
  std::string out_pkg;
  std::string out_bare;
  strip_pkg_prefix(cur_name, out_pkg, out_bare);
  return {.base_name = out_pkg.empty() ? out_bare : (out_pkg + "::" + out_bare),
          .def_pkg = search_pkg,
          .param_args = nullptr};
}

ClassId Lowerer::ResolveOrInstantiateClassSpec(std::string_view base_name,
                                               const std::vector<lang::ClassParamArg>& args,
                                               std::optional<size_t> sidx, bool allow_instantiate) {
  std::string mangled = ResolveClassSpecMangledName(base_name, args, sidx);
  if (const auto bit = design_.class_by_name.find(mangled); bit != design_.class_by_name.end())
    return bit->second;
  if (!allow_instantiate)
    return ClassId::Invalid();
  const size_t prev_n = design_.classes.size();
  InstantiateNestedClassSpec(base_name, args);
  for (size_t ni = prev_n; ni < design_.classes.size(); ++ni)
    PopulateClassLocalParamsAndTypedefs(design_.classes[ni].id, *class_ast_by_id_[ni]);
  mangled = ResolveClassSpecMangledName(base_name, args, sidx);
  const auto bit = design_.class_by_name.find(mangled);
  return (bit != design_.class_by_name.end()) ? bit->second : ClassId::Invalid();
}

ClassId Lowerer::ResolveBaseClassId(ClassId cid, const lang::ClassDecl& cls) {
  if (cls.base_name.empty())
    return ClassId::Invalid();
  const bool is_concrete = !IsUnspecializedTemplate(cid);
  const ResolvedBaseTypedef resolved = ResolveTypedefChainForBase(cid, cls.base_name, std::nullopt);
  if (!cls.base_param_args.empty()) {
    if (const ClassId spec_id = ResolveOrInstantiateClassSpec(
            resolved.base_name, cls.base_param_args, std::nullopt, is_concrete);
        spec_id.IsValid())
      return spec_id;
  } else if (resolved.param_args != nullptr && !resolved.param_args->empty()) {
    const ScopedPkgCtx td_pkg_guard(current_pkg_ctx_, resolved.def_pkg);
    if (const ClassId spec_id = ResolveOrInstantiateClassSpec(
            resolved.base_name, *resolved.param_args, std::nullopt, is_concrete);
        spec_id.IsValid())
      return spec_id;
  }
  if (const auto bit = LookupClassByName(resolved.base_name, std::nullopt); bit.has_value()) {
    if (bit->Index() < class_ast_by_id_.size() && bit->Index() < class_param_envs_.size()) {
      const lang::ClassDecl* bcls = class_ast_by_id_[bit->Index()];
      if (bcls != nullptr && !bcls->params.empty() && IsUnspecializedTemplate(*bit) &&
          AllClassParamsHaveDefaults(*bcls)) {
        const std::string& bname = design_.classes[bit->Index()].name;
        const std::string canon =
            FormatCanonicalClassSpecName(bname, *bcls, class_param_envs_[bit->Index()]);
        if (const auto sit = design_.class_by_name.find(canon); sit != design_.class_by_name.end())
          return sit->second;
        if (is_concrete) {
          const size_t prev_n = design_.classes.size();
          lang::ClassSpecialization spec;
          spec.base_class_name = bname;
          InstantiateClassSpecialization(canon, spec);
          for (size_t ni = prev_n; ni < design_.classes.size(); ++ni)
            PopulateClassLocalParamsAndTypedefs(design_.classes[ni].id, *class_ast_by_id_[ni]);
          if (const auto sit = design_.class_by_name.find(canon);
              sit != design_.class_by_name.end())
            return sit->second;
        }
      }
    }
    return *bit;
  }
  if (const size_t hash_pos = resolved.base_name.find("#("); hash_pos != std::string::npos) {
    const std::string tmpl = resolved.base_name.substr(0, hash_pos);
    if (const auto bit = design_.class_by_name.find(tmpl); bit != design_.class_by_name.end())
      return bit->second;
  }
  return ClassId::Invalid();
}

std::optional<ir::IrLvalue> Lowerer::TryLowerScopedStaticLval(const lang::IdentExpr& id,
                                                              std::optional<size_t> sidx,
                                                              SourceLoc loc) const {
  const auto cid = ResolveScopedClassTarget(id, sidx, loc);
  if (!cid.has_value()) {
    return std::nullopt;
  }
  ClassId cur = *cid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    const ir::SimClassDef& cdef = design_.classes[cur.Index()];
    if (const auto fit = cdef.static_fields.find(id.name); fit != cdef.static_fields.end()) {
      MarkNonLocalRef();
      const ir::SimSignal& s = design_.signals[fit->second.Index()];
      return ir::IrLvalue{
          .target = ir::SignalLval{.signal = fit->second, .slice = std::nullopt},
          .width = s.width,
          .is_signed = s.is_signed,
          .four_state = s.four_state,
          .hvl_kind = s.hvl_kind,
          .class_id = s.class_id,
          .enum_id = s.enum_id,
      };
    }
    cur = cdef.base_class;
  }
  return std::nullopt;
}

std::optional<uint32_t> Lowerer::TryResolveScopedClassMethod(const lang::IdentExpr& id,
                                                             std::optional<size_t> sidx,
                                                             SourceLoc loc) const {
  const auto cid = ResolveScopedClassTarget(id, sidx, loc);
  if (!cid.has_value()) {
    return std::nullopt;
  }
  ClassId cur = *cid;
  for (uint32_t guard = 0; guard < 32u && cur.IsValid(); ++guard) {
    const ir::SimClassDef& cdef = design_.classes[cur.Index()];
    if (const auto sit = cdef.static_methods.find(id.name); sit != cdef.static_methods.end()) {
      return sit->second;
    }
    if (const auto vit = cdef.vtable.find(id.name); vit != cdef.vtable.end()) {
      return vit->second;
    }
    cur = cdef.base_class;
  }
  return std::nullopt;
}

Result<std::optional<uint32_t>> Lowerer::TryResolveStaticMethodOnHandle(const lang::MemberExpr& mem,
                                                                        std::optional<size_t> sidx,
                                                                        const LocalFrameBuilder* fb,
                                                                        SourceLoc loc) const {
  const ir::SimClassDef* cdef = ResolveExprClassDef(*mem.base, sidx, fb);
  if (cdef == nullptr)
    return std::optional<uint32_t>{std::nullopt};
  SVPP_RETURN_IF_ERROR(CheckMethodAccess(*cdef, mem.member, loc));
  // IEEE 1800-2023 §8.9: Static methods invoked via a class handle dispatch statically.
  if (const auto smit = cdef->static_methods.find(mem.member); smit != cdef->static_methods.end())
    if (const auto vit = cdef->vtable.find(mem.member);
        vit == cdef->vtable.end() || vit->second == smit->second)
      return std::optional<uint32_t>{smit->second};
  return std::optional<uint32_t>{std::nullopt};
}

Result<std::optional<ir::IrStmtPtr>> Lowerer::TryLowerStaticHandleMethodStmt(
    const lang::CallExpr& call, const lang::MemberExpr& mem, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  SVPP_ASSIGN_OR_RETURN(const std::optional<uint32_t> static_id,
                        TryResolveStaticMethodOnHandle(mem, sidx, fb, loc));
  if (!static_id.has_value())
    return std::optional<ir::IrStmtPtr>{std::nullopt};
  ir::TaskCallIrStmt tc{.subprogram_id = *static_id};
  SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*static_id, call.args, call.arg_names, sidx, fb,
                                            pkg_ctx, loc, tc.args, tc.arg_lvals));
  return std::optional<ir::IrStmtPtr>{
      std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = loc})};
}

}  // namespace svpp::frontend::detail
