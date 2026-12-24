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
  auto eval_inst_i64 = [](const lang::Expr& expr,
                          const lang::ElaboratedInstance& inst) -> std::optional<int64_t> {
    if (const auto cv = lang::EvalAggregateConstExpr(expr, inst); cv.has_value()) {
      if (const auto scalar = lang::ToConstValue(*cv); scalar.has_value()) {
        if (const auto* lv = std::get_if<Logic4>(&*scalar); lv != nullptr) {
          if (const auto u = lv->Resize(64, lv->IsSigned()).ToU64(); u.has_value()) {
            return static_cast<int64_t>(*u);
          }
        }
      }
    }
    return std::nullopt;
  };

  auto register_spec_for_inst = [&](const std::string& base_name,
                                    const std::vector<lang::ClassParamArg>& ast_args,
                                    const lang::ElaboratedInstance& inst) {
    if (ast_args.empty()) {
      return;
    }
    const auto bit = design_.class_by_name.find(base_name);
    if (bit == design_.class_by_name.end() || bit->second.Index() >= class_ast_by_id_.size()) {
      return;
    }
    const lang::ClassDecl* cls = class_ast_by_id_[bit->second.Index()];
    if (cls == nullptr || cls->params.empty()) {
      return;
    }
    lang::ClassSpecialization spec;
    spec.base_class_name = base_name;
    for (size_t ai = 0; ai < ast_args.size(); ++ai) {
      const lang::ClassParamArg& arg = ast_args[ai];
      lang::ClassSpecArg sa;
      sa.param_name = arg.param_name;
      const lang::ParamDecl* pdecl = nullptr;
      if (!arg.param_name.empty()) {
        for (const lang::ParamDecl& p : cls->params) {
          if (p.name == arg.param_name) {
            pdecl = &p;
            break;
          }
        }
      } else if (ai < cls->params.size()) {
        pdecl = &cls->params[ai];
      }
      if (arg.is_type && arg.type_val != nullptr) {
        sa.is_type = true;
        sa.type_val = ResolveAstTypeQuick(*arg.type_val, std::nullopt);
      } else if (arg.expr_val != nullptr) {
        if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&arg.expr_val->node);
            sl != nullptr) {
          sa.is_string = true;
          sa.string_val = sl->value;
        } else if (pdecl != nullptr && pdecl->is_type_param) {
          if (const auto* id = std::get_if<lang::IdentExpr>(&arg.expr_val->node); id != nullptr) {
            if (const auto* td = inst.FindTypedef(id->name); td != nullptr) {
              sa.is_type = true;
              sa.type_val = *td;
            } else {
              lang::DataType ndt;
              ndt.kind = lang::BaseTypeKind::kNamed;
              ndt.type_name = id->name;
              ndt.package_name = id->package_scope;
              sa.is_type = true;
              sa.type_val = ResolveAstTypeQuick(ndt, std::nullopt);
              if (sa.type_val.kind == lang::BaseTypeKind::kNamed &&
                  !design_.class_by_name.contains(sa.type_val.type_name)) {
                return;
              }
            }
          }
        } else if (auto iv = eval_inst_i64(*arg.expr_val, inst); iv.has_value()) {
          sa.value_val = Logic4::FromI64(32, *iv, true);
        } else {
          return;
        }
      }
      spec.args.push_back(std::move(sa));
    }
    const std::string mangled = lang::FormatClassSpecMangledName(base_name, spec.args);
    InstantiateClassSpecialization(mangled, spec);
  };

  auto scan_expr = [&](auto&& self, const lang::Expr* e,
                       const lang::ElaboratedInstance& inst) -> void {
    if (e == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            for (const lang::ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                register_spec_for_inst(seg.name, seg.param_args, inst);
              }
            }
          } else if constexpr (std::is_same_v<T, lang::NewExpr>) {
            for (const lang::ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                register_spec_for_inst(seg.name, seg.param_args, inst);
              }
            }
            self(self, node.array_size.get(), inst);
            for (const auto& a : node.args) {
              self(self, a.get(), inst);
            }
          } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
            self(self, node.base.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            self(self, node.base.get(), inst);
            self(self, node.index.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
            self(self, node.base.get(), inst);
            self(self, node.lhs.get(), inst);
            self(self, node.rhs.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            self(self, node.operand.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            self(self, node.lhs.get(), inst);
            self(self, node.rhs.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
            self(self, node.cond.get(), inst);
            self(self, node.then_expr.get(), inst);
            self(self, node.else_expr.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
            self(self, node.callee.get(), inst);
            for (const auto& a : node.args) {
              self(self, a.get(), inst);
            }
            self(self, node.array_with_expr.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::AssignExpr>) {
            self(self, node.lhs.get(), inst);
            self(self, node.rhs.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
            self(self, node.operand.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                               std::is_same_v<T, lang::ReplicateExpr> ||
                               std::is_same_v<T, lang::StreamExpr>) {
            for (const auto& el : node.elements) {
              self(self, el.get(), inst);
            }
          }
        },
        e->node);
  };

  auto scan_stmt = [&](auto&& self, const lang::Stmt* st,
                       const lang::ElaboratedInstance& inst) -> void {
    if (st == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::BlockStmt>) {
            for (const lang::VarDecl& lv : node.local_vars) {
              if (!lv.type.class_param_args.empty()) {
                register_spec_for_inst(lv.type.type_name, lv.type.class_param_args, inst);
              }
              scan_expr(scan_expr, lv.init.get(), inst);
            }
            for (const auto& s : node.stmts) {
              self(self, s.get(), inst);
            }
          } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
            scan_expr(scan_expr, node.lhs.get(), inst);
            scan_expr(scan_expr, node.rhs.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
            scan_expr(scan_expr, node.expr.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
            scan_expr(scan_expr, node.cond.get(), inst);
            self(self, node.then_branch.get(), inst);
            self(self, node.else_branch.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
            for (const auto& iv : node.init_vars) {
              scan_expr(scan_expr, iv.init.get(), inst);
            }
            for (const auto& is : node.init_stmts) {
              self(self, is.get(), inst);
            }
            scan_expr(scan_expr, node.cond.get(), inst);
            for (const auto& ss : node.step_stmts) {
              self(self, ss.get(), inst);
            }
            self(self, node.body.get(), inst);
          } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
            for (const auto& br : node.branches) {
              self(self, br.get(), inst);
            }
          } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
            scan_expr(scan_expr, node.selector.get(), inst);
            for (const auto& ci : node.items) {
              self(self, ci.body.get(), inst);
            }
          } else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                               std::is_same_v<T, lang::RepeatStmt> ||
                               std::is_same_v<T, lang::ForeverStmt> ||
                               std::is_same_v<T, lang::DelayStmt> ||
                               std::is_same_v<T, lang::EventCtrlStmt>) {
            self(self, node.body.get(), inst);
          }
        },
        st->node);
  };

  auto scan_sub = [&](const lang::SubprogramDecl& sub, const lang::ElaboratedInstance& inst) {
    if (!sub.return_type.class_param_args.empty()) {
      register_spec_for_inst(sub.return_type.type_name, sub.return_type.class_param_args, inst);
    }
    for (const lang::SubprogramArg& arg : sub.args) {
      if (!arg.type.class_param_args.empty()) {
        register_spec_for_inst(arg.type.type_name, arg.type.class_param_args, inst);
      }
      scan_expr(scan_expr, arg.default_value.get(), inst);
    }
    for (const lang::TypedefDecl& td : sub.local_typedefs) {
      if (!td.type.class_param_args.empty()) {
        register_spec_for_inst(td.type.type_name, td.type.class_param_args, inst);
      }
    }
    for (const lang::VarDecl& lv : sub.local_vars) {
      if (!lv.type.class_param_args.empty()) {
        register_spec_for_inst(lv.type.type_name, lv.type.class_param_args, inst);
      }
      scan_expr(scan_expr, lv.init.get(), inst);
    }
    for (const auto& st : sub.body) {
      scan_stmt(scan_stmt, st.get(), inst);
    }
  };

  auto walk_inst = [&](auto&& self, const lang::ElaboratedInstance& inst) -> void {
    if (inst.decl != nullptr) {
      for (const lang::ModuleItem& item : inst.decl->items) {
        if (const auto* vd = std::get_if<lang::VarDecl>(&item.node);
            vd != nullptr && !vd->type.class_param_args.empty()) {
          register_spec_for_inst(vd->type.type_name, vd->type.class_param_args, inst);
        } else if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
                   td != nullptr && !td->type.class_param_args.empty()) {
          register_spec_for_inst(td->type.type_name, td->type.class_param_args, inst);
        }
      }
    }
    for (const lang::ClassDecl* cls : inst.Classes()) {
      if (cls == nullptr || !cls->params.empty()) {
        continue;
      }
      if (!cls->base_name.empty() && !cls->base_param_args.empty()) {
        register_spec_for_inst(cls->base_name, cls->base_param_args, inst);
      }
      for (const lang::TypedefDecl& td : cls->typedefs) {
        if (!td.type.class_param_args.empty()) {
          register_spec_for_inst(td.type.type_name, td.type.class_param_args, inst);
        }
      }
      for (const lang::VarDecl& f : cls->fields) {
        if (!f.type.class_param_args.empty()) {
          register_spec_for_inst(f.type.type_name, f.type.class_param_args, inst);
        }
        scan_expr(scan_expr, f.init.get(), inst);
      }
      for (const lang::SubprogramDecl& m : cls->methods) {
        scan_sub(m, inst);
      }
    }
    for (const lang::ProcessDecl* p : inst.Processes()) {
      if (p != nullptr) {
        scan_stmt(scan_stmt, p->body.get(), inst);
      }
    }
    for (const lang::SubprogramDecl* sub : inst.Subprograms()) {
      if (sub != nullptr) {
        scan_sub(*sub, inst);
      }
    }
    for (const lang::ElaboratedInstance& child : inst.children) {
      self(self, child);
    }
  };

  for (const lang::ElaboratedInstance& root : elab_.roots) {
    walk_inst(walk_inst, root);
  }
  // Discover parameterized class specializations introduced by package and `$unit` typedefs
  // (e.g. `typedef base_seq#(cfg_t, reg_t) base_cfg_seq_t;`).
  auto strip_pkg_pfx = [&](std::string_view raw) -> std::string_view {
    if (const size_t sep = raw.rfind("::"); sep != std::string_view::npos) {
      const std::string_view pfx = raw.substr(0u, sep);
      if (pfx == "$unit" || elab_.packages.contains(std::string(pfx))) {
        return raw.substr(sep + 2u);
      }
    }
    return raw;
  };
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl == nullptr) {
      continue;
    }
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, pname);
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
          td != nullptr && td->type.kind == lang::BaseTypeKind::kNamed &&
          !td->type.class_param_args.empty()) {
        InstantiateNestedClassSpec(strip_pkg_pfx(td->type.type_name), td->type.class_param_args);
      }
    }
  }
  {
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, std::string{});
    for (const lang::ModuleItem& item : unit_items_) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
          td != nullptr && td->type.kind == lang::BaseTypeKind::kNamed &&
          !td->type.class_param_args.empty()) {
        InstantiateNestedClassSpec(strip_pkg_pfx(td->type.type_name), td->type.class_param_args);
      }
    }
  }
}

void Lowerer::InstantiateNestedClassSpec(std::string_view base_name,
                                         const std::vector<lang::ClassParamArg>& ast_args) {
  if (ast_args.empty() || design_.classes.size() >= 4096u) {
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
      sa.is_type = true;
      sa.type_val = ResolveAstTypeQuick(*arg.type_val, std::nullopt);
      if (pdecl != nullptr) {
        if (const auto* u = LookupTypedefUnpackedDims(*arg.type_val, std::nullopt);
            u != nullptr && !u->empty()) {
          arg_udims.emplace_back(pdecl->name, u);
        }
      }
    } else if (arg.expr_val != nullptr) {
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&arg.expr_val->node);
          sl != nullptr) {
        sa.is_string = true;
        sa.string_val = sl->value;
      } else if (const auto* id = std::get_if<lang::IdentExpr>(&arg.expr_val->node);
                 id != nullptr) {
        bool handled = false;
        if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
          const ClassParamEnv& cpenv = class_param_envs_[current_class_.Index()];
          if (const auto sit = cpenv.str_params.find(id->name); sit != cpenv.str_params.end()) {
            sa.is_string = true;
            sa.string_val = sit->second;
            handled = true;
          } else if (const auto vit = cpenv.val_params.find(id->name);
                     vit != cpenv.val_params.end()) {
            sa.value_val = vit->second;
            handled = true;
          } else if (const auto tit = cpenv.type_params.find(id->name);
                     tit != cpenv.type_params.end()) {
            sa.is_type = true;
            sa.type_val = tit->second;
            handled = true;
          } else if (const auto tdit = cpenv.typedefs.find(id->name);
                     tdit != cpenv.typedefs.end()) {
            sa.is_type = true;
            sa.type_val = tdit->second;
            handled = true;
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
            if (auto iv = EvalStaticI64(*arg.expr_val, scopes_.size()); iv.has_value()) {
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
    auto probe_pkg_ast = [&](auto& self, const std::string& pname, uint32_t depth, bool allow_unexp,
                             std::unordered_set<std::string>& visited) -> bool {
      if (pname.empty() || depth > 8u || !visited.insert(pname).second) {
        return false;
      }
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(pname);
          pit != pkg_typedef_asts_by_pkg_.end()) {
        if (const auto tdit = pit->second.find(bare);
            tdit != pit->second.end() && tdit->second != nullptr) {
          found_td = tdit->second;
          td_pkg = (pname == "$unit") ? std::string{} : pname;
          return true;
        }
      }
      const auto pdit = elab_.packages.find(pname);
      if (pdit == elab_.packages.end() || pdit->second == nullptr) {
        return false;
      }
      const auto& items = pdit->second->items;
      bool follow_imports = allow_unexp;
      for (const lang::ModuleItem& item : items) {
        if (const auto* exp = std::get_if<lang::PackageExportDecl>(&item.node);
            exp != nullptr && exp->package_name == "*" &&
            (exp->symbol_name == "*" || exp->symbol_name == bare)) {
          follow_imports = true;
        }
      }
      for (const lang::ModuleItem& item : items) {
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
            follow_imports && imp != nullptr &&
            (imp->symbol_name == "*" || imp->symbol_name == bare)) {
          if (self(self, imp->package_name, depth + 1u, false, visited)) {
            return true;
          }
        } else if (const auto* exp = std::get_if<lang::PackageExportDecl>(&item.node);
                   exp != nullptr && exp->package_name != "*" &&
                   (exp->symbol_name == "*" || exp->symbol_name == bare)) {
          if (self(self, exp->package_name, depth + 1u, false, visited)) {
            return true;
          }
        }
      }
      return false;
    };
    auto search_pkg_ast = [&](const std::string& pname, bool allow_unexp) {
      std::unordered_set<std::string> visited;
      return probe_pkg_ast(probe_pkg_ast, pname, 0u, allow_unexp, visited);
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

ClassId Lowerer::ResolveOrInstantiateClassSpec(std::string_view base_name,
                                               const std::vector<lang::ClassParamArg>& args,
                                               std::optional<size_t> sidx, bool allow_instantiate) {
  std::string mangled = ResolveClassSpecMangledName(base_name, args, sidx);
  if (const auto bit = design_.class_by_name.find(mangled); bit != design_.class_by_name.end()) {
    return bit->second;
  }
  if (!allow_instantiate) {
    return ClassId::Invalid();
  }
  const size_t prev_n = design_.classes.size();
  InstantiateNestedClassSpec(base_name, args);
  for (size_t ni = prev_n; ni < design_.classes.size(); ++ni) {
    PopulateClassLocalParamsAndTypedefs(design_.classes[ni].id, *class_ast_by_id_[ni]);
  }
  mangled = ResolveClassSpecMangledName(base_name, args, sidx);
  if (const auto bit = design_.class_by_name.find(mangled); bit != design_.class_by_name.end()) {
    return bit->second;
  }
  return ClassId::Invalid();
}

ClassId Lowerer::ResolveBaseClassId(ClassId cid, const lang::ClassDecl& cls) {
  if (cls.base_name.empty()) {
    return ClassId::Invalid();
  }
  const bool is_concrete = cls.params.empty() || design_.classes[cid.Index()].name != cls.name;
  // IEEE 1800-2023 §8.25: Base class may be a class type parameter, class-local typedef, or
  // package/`$unit`/scope typedef of a (possibly parameterized) class.
  const ResolvedBaseTypedef resolved = ResolveTypedefChainForBase(cid, cls.base_name, std::nullopt);
  if (!cls.base_param_args.empty()) {
    if (const ClassId spec_id = ResolveOrInstantiateClassSpec(
            resolved.base_name, cls.base_param_args, std::nullopt, is_concrete);
        spec_id.IsValid()) {
      return spec_id;
    }
  } else if (resolved.param_args != nullptr && !resolved.param_args->empty()) {
    const ScopedPkgCtx td_pkg_guard(current_pkg_ctx_, resolved.def_pkg);
    if (const ClassId spec_id = ResolveOrInstantiateClassSpec(
            resolved.base_name, *resolved.param_args, std::nullopt, is_concrete);
        spec_id.IsValid()) {
      return spec_id;
    }
  }
  if (const auto bit = LookupClassByName(resolved.base_name, std::nullopt); bit.has_value()) {
    return *bit;
  }
  if (const size_t hash_pos = resolved.base_name.find("#("); hash_pos != std::string::npos) {
    const std::string tmpl = resolved.base_name.substr(0, hash_pos);
    if (const auto bit = design_.class_by_name.find(tmpl); bit != design_.class_by_name.end()) {
      return bit->second;
    }
  }
  return ClassId::Invalid();
}

}  // namespace svpp::frontend::detail
