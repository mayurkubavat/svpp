/**
 * @file lower_class_spec.cpp
 * @brief Parameterized class specialization discovery and nested specialization instantiation (IEEE
 * 1800 §8.25).
 */
#include <fmt/format.h>

#include <algorithm>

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
            if (const auto tit = inst.typedefs.find(id->name); tit != inst.typedefs.end()) {
              sa.is_type = true;
              sa.type_val = tit->second;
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
    for (const lang::ClassDecl* cls : inst.classes) {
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
    for (const lang::ProcessDecl* p : inst.processes) {
      if (p != nullptr) {
        scan_stmt(scan_stmt, p->body.get(), inst);
      }
    }
    for (const lang::SubprogramDecl* sub : inst.subprograms) {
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
}

void Lowerer::InstantiateNestedClassSpec(std::string_view base_name,
                                         const std::vector<lang::ClassParamArg>& ast_args) {
  if (ast_args.empty() || design_.classes.size() >= 4096u) {
    return;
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
            if (auto iv = EvalStaticI64(*arg.expr_val, 0); iv.has_value()) {
              sa.value_val = Logic4::FromI64(32, *iv, true);
              handled = true;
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
      } else if (auto iv = EvalStaticI64(*arg.expr_val, 0); iv.has_value()) {
        sa.value_val = Logic4::FromI64(32, *iv, true);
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

}  // namespace svpp::frontend::detail
