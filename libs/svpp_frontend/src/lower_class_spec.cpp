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

void Lowerer::DiscoverInstanceClassSpecs() {
  // Walk elaborated module/interface instances at Pass 0 for parameterized class references
  // that depend on per-instance module parameters (e.g., `C#(W)::cnt` or `C#(W) h` inside
  // `sub #(16) u2()`).
  auto strip_pkg_pfx = [&](std::string_view raw) -> std::string_view {
    if (const size_t sep = raw.rfind("::"); sep != std::string_view::npos) {
      const std::string_view pfx = raw.substr(0u, sep);
      if (pfx == "$unit" || elab_.packages.contains(std::string(pfx)))
        return raw.substr(sep + 2u);
    }
    return raw;
  };
  struct InstScanner {
    Lowerer& self;
    const lang::ElaboratedInstance& inst;
    std::optional<size_t> sidx;

    std::string_view StripPkg(std::string_view raw) const {
      if (const size_t sep = raw.rfind("::"); sep != std::string_view::npos) {
        const std::string_view pfx = raw.substr(0u, sep);
        if (pfx == "$unit" || self.elab_.packages.contains(std::string(pfx)))
          return raw.substr(sep + 2u);
      }
      return raw;
    }
    std::optional<int64_t> EvalI64(const lang::Expr& expr) const {
      if (sidx)
        if (auto iv = self.EvalStaticI64(expr, *sidx))
          return *iv;
      if (const auto cv = lang::EvalAggregateConstExpr(expr, inst))
        if (const auto scalar = lang::ToConstValue(*cv))
          if (const auto* lv = std::get_if<Logic4>(&*scalar))
            if (const auto u = lv->Resize(64, lv->IsSigned()).ToU64())
              return static_cast<int64_t>(*u);
      return std::nullopt;
    }
    void RegSpec(std::string_view raw_base, const std::vector<lang::ClassParamArg>& ast_args) {
      if (ast_args.empty() || self.design_.classes.size() >= 32768u)
        return;
      const std::string base_name(StripPkg(raw_base));
      const auto bit = self.design_.class_by_name.find(base_name);
      if (bit == self.design_.class_by_name.end() ||
          bit->second.Index() >= self.class_ast_by_id_.size())
        return;
      const lang::ClassDecl* cls = self.class_ast_by_id_[bit->second.Index()];
      if (!cls || cls->params.empty())
        return;
      lang::ClassSpecialization spec;
      spec.base_class_name = base_name;
      for (size_t ai = 0u; ai < ast_args.size(); ++ai) {
        const auto& arg = ast_args[ai];
        lang::ClassSpecArg sa;
        sa.param_name = arg.param_name;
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
        if (arg.is_type && arg.type_val) {
          if (!arg.type_val->class_param_args.empty())
            RegSpec(arg.type_val->type_name, arg.type_val->class_param_args);
          sa.is_type = true;
          sa.type_val = self.ResolveAstTypeQuick(*arg.type_val, sidx);
        } else if (arg.expr_val) {
          if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&arg.expr_val->node)) {
            sa.is_string = true, sa.string_val = sl->value;
          } else if (pdecl && pdecl->is_type_param) {
            if (const auto* id = std::get_if<lang::IdentExpr>(&arg.expr_val->node)) {
              sa.is_type = true;
              if (const auto btit = self.block_typedefs_.find(id->name);
                  id->package_scope.empty() && btit != self.block_typedefs_.end())
                sa.type_val = btit->second;
              else if (const auto* td = inst.FindTypedef(id->name); id->package_scope.empty() && td)
                sa.type_val = *td;
              else {
                lang::DataType ndt;
                ndt.kind = lang::BaseTypeKind::kNamed;
                ndt.type_name = id->name;
                ndt.package_name = id->package_scope;
                sa.type_val = self.ResolveAstTypeQuick(ndt, sidx);
                if (sa.type_val.kind == lang::BaseTypeKind::kNamed &&
                    !self.design_.class_by_name.contains(sa.type_val.type_name))
                  return;
              }
            }
          } else if (auto sv =
                         self.EvalStaticString(*arg.expr_val, sidx.value_or(self.scopes_.size()))) {
            sa.is_string = true, sa.string_val = std::move(*sv);
          } else if (auto iv = EvalI64(*arg.expr_val)) {
            sa.value_val = Logic4::FromI64(32, *iv, true);
          } else {
            return;
          }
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
      for (const auto& seg : chain)
        if (!seg.param_args.empty())
          Args(seg.param_args), RegSpec(seg.name, seg.param_args);
    }
    void Type(const lang::DataType& dt) {
      if (!dt.class_param_args.empty())
        Args(dt.class_param_args), RegSpec(dt.type_name, dt.class_param_args);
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
              auto sv_tds = self.block_typedefs_;
              const auto* sv_imps = self.active_local_imports_;
              std::vector<lang::ImportDecl> merged;
              if (!n.local_imports.empty()) {
                if (sv_imps)
                  merged = *sv_imps;
                merged.insert(merged.end(), n.local_imports.begin(), n.local_imports.end());
                self.active_local_imports_ = &merged;
              }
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
              self.active_local_imports_ = sv_imps;
              self.block_typedefs_ = std::move(sv_tds);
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
      auto sv_tds = self.block_typedefs_;
      const auto* sv_imps = self.active_local_imports_;
      std::vector<lang::ImportDecl> merged;
      if (!sub.local_imports.empty()) {
        if (sv_imps)
          merged = *sv_imps;
        merged.insert(merged.end(), sub.local_imports.begin(), sub.local_imports.end());
        self.active_local_imports_ = &merged;
      }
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
      self.active_local_imports_ = sv_imps;
      self.block_typedefs_ = std::move(sv_tds);
    }
    void Items(std::span<const lang::ModuleItem> items) {
      for (const auto& item : items) {
        if (const auto* vd = std::get_if<lang::VarDecl>(&item.node))
          Type(vd->type), Expr(vd->init.get());
        else if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node))
          Type(td->type);
        else if (const auto* gif = std::get_if<lang::GenerateIfDecl>(&item.node))
          Items(gif->then_items), Items(gif->else_items);
        else if (const auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node))
          Items(gfor->body_items);
      }
    }
  };

  auto walk_inst = [&](auto&& self, const lang::ElaboratedInstance& inst) -> void {
    const ScopedTempInstScope inst_guard(scopes_, scope_by_elab_, inst_local_classes_, &inst);
    InstScanner sc{*this, inst, inst_guard.sidx};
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
      const ScopedGenCtx gen_guard(active_gen_ctx_, gctx);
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
    for (const auto& item : pdecl->items)
      if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
          td && td->type.kind == lang::BaseTypeKind::kNamed && !td->type.class_param_args.empty())
        InstantiateNestedClassSpec(strip_pkg_pfx(td->type.type_name), td->type.class_param_args);
  }
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, std::string{});
  for (const auto& item : unit_items_)
    if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
        td && td->type.kind == lang::BaseTypeKind::kNamed && !td->type.class_param_args.empty())
      InstantiateNestedClassSpec(strip_pkg_pfx(td->type.type_name), td->type.class_param_args);
}

void Lowerer::InstantiateNestedClassSpec(std::string_view base_name,
                                         const std::vector<lang::ClassParamArg>& ast_args) {
  if (ast_args.empty() || design_.classes.size() >= 32768u) {
    return;
  }
  if (const size_t sep = base_name.rfind("::"); sep != std::string_view::npos) {
    const std::string_view pfx = base_name.substr(0u, sep);
    if (pfx == "$unit" || elab_.packages.contains(std::string(pfx))) {
      base_name = base_name.substr(sep + 2u);
    }
  }
  const auto bit = design_.class_by_name.find(std::string(base_name));
  if (bit == design_.class_by_name.end() || bit->second.Index() >= class_ast_by_id_.size()) {
    return;
  }
  const lang::ClassDecl* base_cls = class_ast_by_id_[bit->second.Index()];
  if (base_cls == nullptr || base_cls->params.empty()) {
    return;
  }
  lang::ClassSpecialization spec;
  spec.base_class_name = std::string(base_name);
  std::vector<std::pair<std::string, const lang::CompactVector<lang::RangeDim>*>> arg_udims;
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ClassParamArg& arg = ast_args[ai];
    lang::ClassSpecArg sa;
    sa.param_name = arg.param_name;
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
      if (!arg.type_val->class_param_args.empty()) {
        InstantiateNestedClassSpec(arg.type_val->type_name, arg.type_val->class_param_args);
      }
      sa.is_type = true;
      sa.type_val = ResolveAstTypeQuick(*arg.type_val, std::nullopt);
      if (pdecl != nullptr) {
        if (const auto* u = LookupTypedefUnpackedDims(*arg.type_val, std::nullopt);
            u != nullptr && !u->empty()) {
          arg_udims.emplace_back(pdecl->name, u);
        }
      }
    } else if (arg.expr_val != nullptr) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&arg.expr_val->node); id != nullptr) {
        bool handled = false;
        if (id->package_scope.empty() && id->scope_chain.empty()) {
          ClassId walk = current_class_;
          for (uint32_t d = 0u;
               d < 32u && walk.IsValid() && walk.Index() < class_param_envs_.size(); ++d) {
            const ClassParamEnv& cpenv = class_param_envs_[walk.Index()];
            if (const auto sit = cpenv.str_params.find(id->name); sit != cpenv.str_params.end()) {
              sa.is_string = true;
              sa.string_val = sit->second;
              handled = true;
              break;
            }
            if (const auto vit = cpenv.val_params.find(id->name); vit != cpenv.val_params.end()) {
              sa.value_val = vit->second;
              handled = true;
              break;
            }
            if (const auto tit = cpenv.type_params.find(id->name); tit != cpenv.type_params.end()) {
              sa.is_type = true;
              sa.type_val = tit->second;
              handled = true;
              break;
            }
            if (const auto tdit = cpenv.typedefs.find(id->name); tdit != cpenv.typedefs.end()) {
              sa.is_type = true;
              sa.type_val = tdit->second;
              handled = true;
              break;
            }
            walk = (walk.Index() < design_.classes.size())
                       ? design_.classes[walk.Index()].base_class
                       : ClassId::Invalid();
          }
          if (pdecl != nullptr) {
            lang::DataType ndt;
            ndt.kind = lang::BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            ndt.package_name = id->package_scope;
            if (const auto* u = LookupTypedefUnpackedDims(ndt, std::nullopt);
                u != nullptr && !u->empty()) {
              arg_udims.emplace_back(pdecl->name, u);
            }
          }
        }
        if (!handled) {
          const bool looks_type = (pdecl != nullptr && pdecl->is_type_param) ||
                                  design_.class_by_name.contains(id->name);
          if (!looks_type) {
            if (auto sv = EvalStaticString(*arg.expr_val, scopes_.size()); sv.has_value()) {
              sa.is_string = true;
              sa.string_val = std::move(*sv);
              handled = true;
            } else if (auto iv = EvalStaticI64(*arg.expr_val, scopes_.size()); iv.has_value()) {
              sa.value_val = Logic4::FromI64(32, *iv, true);
              handled = true;
            } else if (pdecl != nullptr && !pdecl->is_type_param &&
                       (pdecl->type.kind != lang::BaseTypeKind::kLogic ||
                        !pdecl->type.packed_dims.empty() || !id->scope_chain.empty())) {
              return;
            }
          }
          if (!handled) {
            lang::DataType ndt;
            ndt.kind = lang::BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            ndt.package_name = id->package_scope;
            sa.is_type = true;
            sa.type_val = ResolveAstTypeQuick(ndt, std::nullopt);
            if (pdecl != nullptr) {
              if (const auto* u = LookupTypedefUnpackedDims(ndt, std::nullopt);
                  u != nullptr && !u->empty()) {
                arg_udims.emplace_back(pdecl->name, u);
              }
            }
          }
        }
      } else if (auto sv = EvalStaticString(*arg.expr_val, scopes_.size()); sv.has_value()) {
        sa.is_string = true;
        sa.string_val = std::move(*sv);
      } else if (auto iv = EvalStaticI64(*arg.expr_val, scopes_.size()); iv.has_value()) {
        sa.value_val = Logic4::FromI64(32, *iv, true);
      } else if (pdecl != nullptr && !pdecl->is_type_param) {
        return;
      }
    }
    spec.args.push_back(std::move(sa));
  }
  const std::string mangled = ResolveClassSpecMangledName(base_name, ast_args, std::nullopt);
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
          found_td->type.class_param_args.empty()) {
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

    return {.base_name = bare, .def_pkg = search_pkg, .param_args = nullptr};
  }
  std::string out_pkg;
  std::string out_bare;
  strip_pkg_prefix(cur_name, out_pkg, out_bare);
  return {.base_name = out_bare, .def_pkg = search_pkg, .param_args = nullptr};
}

}  // namespace svpp::frontend::detail
