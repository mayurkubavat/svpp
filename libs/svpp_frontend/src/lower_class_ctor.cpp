// =============================================================================
// libs/svpp_frontend/src/lower_class_ctor.cpp — IEEE 1800-2023 §8.15/§8.17/
//                                               §8.19/§8.25 Constructor Order,
//                                               Const Fields & Instance Specs
// =============================================================================
// Modular OOP lowering helpers:
//   - Instance `const` & global/static `const` property write validation (§8.19)
//   - Per-instance parameterized class specialization discovery (`C#(W)::cnt`)
//   - Constructor chaining order: `super.new(args)` -> own field initializers
//     -> derived constructor body (§8.15 / §8.17), plus implicit `super.new()`
// =============================================================================

#include <fmt/format.h>

#include <algorithm>

#include "lower_internal.hpp"
#include "sv/sema/type_format.hpp"

namespace svpp::frontend::detail {

namespace {

bool IsSuperNewCallStmt(const lang::Stmt& stmt) noexcept {
  const auto* es = std::get_if<lang::ExprStmt>(&stmt.node);
  if (es == nullptr || es->expr == nullptr) {
    return false;
  }
  const auto* call = std::get_if<lang::CallExpr>(&es->expr->node);
  if (call == nullptr || call->callee == nullptr) {
    return false;
  }
  const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
  return mem != nullptr && mem->base != nullptr &&
         std::holds_alternative<lang::SuperExpr>(mem->base->node) && mem->member == "new";
}

bool FieldNeedsCtorInit(const lang::VarDecl& f) noexcept {
  if (f.is_static || f.init == nullptr) {
    return false;
  }
  // Inline `= new(...)` field initializers are already allocated in `InitObjectFields`.
  if (std::holds_alternative<lang::NewExpr>(f.init->node)) {
    return false;
  }
  return true;
}

}  // namespace

Status Lowerer::CheckFieldWriteAccess(const ir::SimClassDef& cdef, std::string_view field_name,
                                      bool via_this, const LocalFrameBuilder* fb,
                                      SourceLoc loc) const {
  SVPP_RETURN_IF_ERROR(CheckFieldAccess(cdef, field_name, loc));
  const std::string key(field_name);
  if (const auto fit = cdef.field_index.find(key); fit != cdef.field_index.end()) {
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    if (fm.is_const) {
      if (fm.has_const_init) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("cannot modify global constant class property '{}::{}' "
                                    "(IEEE 1800-2023 §8.19)",
                                    cdef.name, field_name),
                        loc));
      }
      const bool in_ctor =
          via_this && fb != nullptr && fb->subprogram != nullptr &&
          (fb->subprogram->name == "new" || fb->subprogram->name.ends_with("::new"));
      if (!in_ctor) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("cannot modify instance const class property '{}::{}' outside "
                                    "constructor 'new' (IEEE 1800-2023 §8.19)",
                                    cdef.name, field_name),
                        loc));
      }
    }
    return OkStatus();
  }
  if (const auto sit = cdef.static_field_access.find(key); sit != cdef.static_field_access.end()) {
    if (sit->second.is_const) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("cannot modify static constant class property '{}::{}' "
                                  "(IEEE 1800-2023 §8.19)",
                                  cdef.name, field_name),
                      loc));
    }
  }
  return OkStatus();
}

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

void Lowerer::SynthesizeDefaultConstructors() {
  // Synthesize implicit constructors in base-before-derived order for classes that have no
  // explicit `new(...)` (and no `function new(default);`) whenever they inherit a base
  // constructor or declare own field initializers, so IEEE 1800-2023 §8.15/§8.17 order
  // (`super.new()` -> own field inits) holds.
  bool added = true;
  while (added) {
    added = false;
    for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
      ir::SimClassDef& cdef = design_.classes[ci];
      const lang::ClassDecl* cast = class_ast_by_id_[ci];
      if (cast == nullptr || cdef.is_interface_class || cdef.constructor_id.has_value()) {
        continue;
      }
      const bool has_base_ctor =
          cdef.base_class.IsValid() &&
          design_.classes[cdef.base_class.Index()].constructor_id.has_value();
      const bool has_own_inits = std::ranges::any_of(cast->fields, FieldNeedsCtorInit);
      if (!has_base_ctor && !has_own_inits) {
        continue;
      }
      std::optional<size_t> impl_scope;
      if (ci < class_owner_inst_by_id_.size() && class_owner_inst_by_id_[ci] != nullptr) {
        if (const auto sit = scope_by_elab_.find(class_owner_inst_by_id_[ci]);
            sit != scope_by_elab_.end()) {
          impl_scope = sit->second;
        }
      }
      const auto sub_id = static_cast<uint32_t>(design_.subprograms.size());
      ir::SimSubprogram ir_sub;
      ir_sub.id = sub_id;
      ir_sub.full_path = cdef.name + "::new";
      ir_sub.is_task = false;
      ir_sub.is_automatic = true;
      ir_sub.returns_void = true;
      ir_sub.loc = cast->loc;
      design_.subprograms.push_back(std::move(ir_sub));
      cdef.constructor_id = sub_id;
      synthesized_ctors_.push_back(SynthesizedCtor{
          .sub_id = sub_id,
          .class_id = cdef.id,
          .scope_idx = impl_scope,
          .pkg_name = (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{},
      });
      added = true;
    }
  }

  // Reset pre-ctor `init_val` / `init_str` on fields whose owning class runs field initializers
  // inside its constructor after `super.new(...)` (IEEE 1800-2023 §8.17), so base constructors
  // never observe derived class field initializers prematurely.
  for (ir::SimClassDef& cdef : design_.classes) {
    for (ir::ClassFieldMeta& fm : cdef.fields) {
      if (fm.init_new || !fm.owner_class.IsValid() ||
          fm.owner_class.Index() >= design_.classes.size() ||
          fm.owner_class.Index() >= class_ast_by_id_.size()) {
        continue;
      }
      if (!design_.classes[fm.owner_class.Index()].constructor_id.has_value()) {
        continue;
      }
      const lang::ClassDecl* owner_ast = class_ast_by_id_[fm.owner_class.Index()];
      if (owner_ast == nullptr) {
        continue;
      }
      const bool has_decl_init = std::ranges::any_of(
          owner_ast->fields,
          [&](const lang::VarDecl& f) { return f.name == fm.name && FieldNeedsCtorInit(f); });
      if (!has_decl_init) {
        continue;
      }
      if (fm.hvl_kind == ir::HvlKind::kString) {
        fm.init_str.clear();
      } else if (fm.hvl_kind == ir::HvlKind::kNone && !fm.is_array) {
        fm.init_val = fm.four_state ? Logic4::AllX(fm.width, fm.is_signed)
                                    : Logic4::Zero(fm.width, fm.is_signed);
      }
    }
  }
}

Status Lowerer::EmitOwnClassFieldInits(ClassId cid, std::optional<size_t> sidx,
                                       LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                       std::vector<ir::IrStmtPtr>& out_stmts) {
  if (!cid.IsValid() || cid.Index() >= design_.classes.size() ||
      cid.Index() >= class_ast_by_id_.size()) {
    return OkStatus();
  }
  const ir::SimClassDef& cdef = design_.classes[cid.Index()];
  const lang::ClassDecl* cast = class_ast_by_id_[cid.Index()];
  if (cast == nullptr) {
    return OkStatus();
  }
  for (const lang::VarDecl& f : cast->fields) {
    if (!FieldNeedsCtorInit(f)) {
      continue;
    }
    const auto fit = cdef.field_index.find(f.name);
    if (fit == cdef.field_index.end()) {
      continue;
    }
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    const lang::ResolvedType* struct_hint = nullptr;
    if (cid.Index() < class_field_types_.size()) {
      if (const auto cfit = class_field_types_[cid.Index()].find(f.name);
          cfit != class_field_types_[cid.Index()].end()) {
        struct_hint = &cfit->second;
      }
    }
    ir::IrLvalue lhs{
        .target =
            ir::ObjFieldLval{
                .obj_expr = std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = f.loc}),
                .field_name = f.name,
                .clocking_skew = 0,
            },
        .width = fm.width,
        .is_signed = fm.is_signed,
        .four_state = fm.four_state,
        .is_real = fm.is_real,
        .hvl_kind = fm.hvl_kind,
        .class_id = fm.class_id,
        .covergroup_id = fm.covergroup_id,
        .enum_id = fm.enum_id,
    };
    Result<ir::IrExprPtr> rhs_res =
        IsCollectionLiteral(*f.init, lhs.hvl_kind)
            ? LowerCollectionLiteral(*f.init, lhs, sidx, fb, pkg_ctx, f.loc)
            : LowerExpr(*f.init, sidx, fb, struct_hint, pkg_ctx);
    if (!rhs_res.has_value()) {
      return std::unexpected(std::move(rhs_res).error());
    }
    out_stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.non_blocking = false,
                                 .lhs = std::move(lhs),
                                 .rhs = std::move(*rhs_res),
                                 .intra_delay = nullptr},
        .loc = f.loc,
    }));
  }
  return OkStatus();
}

Status Lowerer::LowerConstructorBody(const PendingSubprogram& ps, LocalFrameBuilder& fb,
                                     ir::SimSubprogram& ir_sub) {
  const lang::SubprogramDecl& sub = *ps.decl;
  const ir::SimClassDef& cdef = design_.classes[ps.owner_class.Index()];
  size_t body_start = 0u;

  // IEEE 1800-2023 §8.17:
  //   1. Execute explicit `super.new(args)` (or implicit `super.new()` if base has a constructor)
  //      BEFORE evaluating derived class property initializers.
  if (!sub.body.empty() && sub.body[0] != nullptr && IsSuperNewCallStmt(*sub.body[0])) {
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr sup_stmt,
                          LowerStmt(*sub.body[0], ps.scope_idx, &fb, ps.pkg_name));
    ir_sub.body.push_back(std::move(sup_stmt));
    body_start = 1u;
  } else if (cdef.base_class.IsValid()) {
    const ir::SimClassDef& base_def = design_.classes[cdef.base_class.Index()];
    if (base_def.constructor_id.has_value()) {
      ir::TaskCallIrStmt implicit_sup;
      implicit_sup.subprogram_id = *base_def.constructor_id;
      implicit_sup.preserve_this = true;
      ir_sub.body.push_back(std::make_unique<ir::IrStmt>(
          ir::IrStmt{.node = std::move(implicit_sup), .loc = sub.loc}));
    }
  }

  //   2. Execute THIS class's own property declaration initializers.
  SVPP_RETURN_IF_ERROR(
      EmitOwnClassFieldInits(ps.owner_class, ps.scope_idx, &fb, ps.pkg_name, ir_sub.body));

  //   3. Execute the remaining statements of the constructor body.
  for (size_t i = body_start; i < sub.body.size(); ++i) {
    current_class_ = ps.owner_class;
    auto st_res = LowerStmt(*sub.body[i], ps.scope_idx, &fb, ps.pkg_name);
    if (!st_res.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st_res).error());
      }
      RecordLowerError(st_res.error());
      continue;
    }
    ir_sub.body.push_back(std::move(*st_res));
  }
  return OkStatus();
}

Status Lowerer::LowerSynthesizedConstructors() {
  for (const SynthesizedCtor& sc : synthesized_ctors_) {
    ir::SimSubprogram& ir_sub = design_.subprograms[sc.sub_id];
    const ir::SimClassDef& cdef = design_.classes[sc.class_id.Index()];
    LocalFrameBuilder fb;
    fb.slots = &ir_sub.locals;
    current_class_ = sc.class_id;
    const std::string saved_pkg = current_pkg_ctx_;
    current_pkg_ctx_ = sc.pkg_name;

    if (cdef.base_class.IsValid()) {
      const ir::SimClassDef& base_def = design_.classes[cdef.base_class.Index()];
      if (base_def.constructor_id.has_value()) {
        ir::TaskCallIrStmt implicit_sup;
        implicit_sup.subprogram_id = *base_def.constructor_id;
        implicit_sup.preserve_this = true;
        ir_sub.body.push_back(std::make_unique<ir::IrStmt>(
            ir::IrStmt{.node = std::move(implicit_sup), .loc = ir_sub.loc}));
      }
    }
    const Status st =
        EmitOwnClassFieldInits(sc.class_id, sc.scope_idx, &fb, sc.pkg_name, ir_sub.body);
    current_class_ = ClassId::Invalid();
    current_pkg_ctx_ = saved_pkg;
    SVPP_RETURN_IF_ERROR(st);
  }
  return OkStatus();
}

Result<ir::IrExprPtr> Lowerer::LowerNewExpr(const lang::NewExpr& ne, const ir::IrLvalue& lhs,
                                            const lang::Expr& lhs_ast, std::optional<size_t> sidx,
                                            LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                            SourceLoc loc) {
  ir::HvlNewIrExpr hn;
  hn.kind = lhs.hvl_kind;
  if (ne.array_size != nullptr) {
    hn.kind = ir::HvlKind::kDynArray;
    SVPP_ASSIGN_OR_RETURN(hn.size_or_bound, LowerExpr(*ne.array_size, sidx, fb, nullptr, pkg_ctx));
  }
  if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
    const ir::SimSignal& s = design_.signals[sl->signal.Index()];
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : s.hvl_kind;
    hn.class_id = s.class_id;
    hn.covergroup_id = s.covergroup_id;
    hn.inst_name = s.full_path;
    hn.elem_width = s.hvl_elem_width;
    hn.elem_signed = s.hvl_elem_signed;
    hn.elem_is_string = s.hvl_elem_is_string;
    hn.elem_is_handle = s.class_id.IsValid() || s.hvl_elem_kind != ir::HvlKind::kNone;
    hn.elem_max_bound = s.elem_queue_capacity;
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[ll->slot];
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : lm.hvl_kind;
    hn.class_id = lm.class_id;
    hn.covergroup_id = lm.covergroup_id;
    hn.inst_name = lm.name;
    hn.elem_width = lm.hvl_elem_width;
    hn.elem_signed = lm.hvl_elem_signed;
    hn.elem_is_string = lm.hvl_elem_is_string;
    hn.elem_is_handle = lm.class_id.IsValid() || lm.hvl_elem_kind != ir::HvlKind::kNone;
    hn.elem_max_bound = lm.elem_queue_capacity;
  } else if (const auto* ofl = std::get_if<ir::ObjFieldLval>(&lhs.target); ofl != nullptr) {
    const ir::ClassFieldMeta* fmeta = nullptr;
    if (const auto* mem = std::get_if<lang::MemberExpr>(&lhs_ast.node); mem != nullptr) {
      if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
          cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(ofl->field_name);
            fit != cdef->field_index.end()) {
          fmeta = &cdef->fields[fit->second];
        }
      }
    }
    if (fmeta == nullptr && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(ofl->field_name); fit != cdef.field_index.end()) {
        fmeta = &cdef.fields[fit->second];
      }
    }
    if (lhs.class_id.IsValid() || lhs.hvl_kind != ir::HvlKind::kNone) {
      hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : lhs.hvl_kind;
      hn.class_id = lhs.class_id;
      hn.covergroup_id = lhs.covergroup_id;
      hn.inst_name = ofl->field_name;
    } else if (fmeta != nullptr) {
      hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : fmeta->hvl_kind;
      hn.class_id = fmeta->class_id;
      hn.covergroup_id = fmeta->covergroup_id;
      hn.inst_name = ofl->field_name;
    }
    if (fmeta != nullptr) {
      hn.elem_width = fmeta->elem_width;
      hn.elem_signed = fmeta->elem_signed;
      hn.elem_is_string = fmeta->hvl_elem_is_string;
      hn.elem_is_handle = fmeta->class_id.IsValid() || fmeta->hvl_elem_kind != ir::HvlKind::kNone;
      hn.elem_max_bound = fmeta->elem_queue_capacity;
    }
  } else if (lhs.class_id.IsValid()) {
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : lhs.hvl_kind;
    hn.class_id = lhs.class_id;
  }
  (void)lhs_ast;
  // IEEE 1800-2023 §8.8: Typed constructor call `Base b = Derived::new(args);` /
  // `Base b = pkg::Derived#(T)::new(args);`.
  if (ne.array_size == nullptr && (!ne.class_scope.empty() || !ne.scope_chain.empty())) {
    const auto scoped_cid = ResolveScopedClassChain(ne.scope_chain, ne.class_scope, sidx);
    if (!scoped_cid.has_value()) {
      const std::string target_label =
          !ne.class_scope.empty() ? ne.class_scope : sv::sema::FormatScopeChain(ne.scope_chain);
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("unknown class '{}' in typed constructor call '{}::new(...)' "
                                  "(IEEE 1800-2023 §8.8)",
                                  target_label, target_label),
                      loc));
    }
    if (hn.class_id.IsValid() && hn.class_id.Index() < design_.classes.size() &&
        !IsSubclassOrSame(*scoped_cid, hn.class_id)) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("typed constructor '{}::new(...)' is not assignment-compatible "
                                  "with target handle class '{}' (IEEE 1800-2023 §8.8)",
                                  design_.classes[scoped_cid->Index()].name,
                                  design_.classes[hn.class_id.Index()].name),
                      loc));
    }
    hn.kind = ir::HvlKind::kClassObject;
    hn.class_id = *scoped_cid;
  }

  // Defense-in-depth: fail loudly instead of silently allocating a null/empty
  // handle if an unresolved class specialization reaches `new(...)`.
  if (ne.array_size == nullptr &&
      (hn.kind == ir::HvlKind::kNone ||
       (hn.kind == ir::HvlKind::kClassObject && !hn.class_id.IsValid()))) {
    std::string lhs_type_name;
    if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
        ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
      const std::string& lname = (*fb->slots)[ll->slot].name;
      if (const auto tit = fb->type_by_name.find(lname); tit != fb->type_by_name.end()) {
        lhs_type_name = tit->second.type_name;
      }
    } else if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target);
               sl != nullptr && sidx.has_value() && *sidx < scopes_.size()) {
      const std::string& sname = design_.signals[sl->signal.Index()].name;
      if (const auto tit = scopes_[*sidx].signal_types.find(sname);
          tit != scopes_[*sidx].signal_types.end()) {
        lhs_type_name = tit->second.type_name;
      }
    }
    const bool is_unresolved_spec =
        (hn.kind == ir::HvlKind::kClassObject) || (lhs_type_name.find("#(") != std::string::npos);
    bool is_unspecialized_template = false;
    if (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size()) {
      const lang::ClassDecl* cur_cls = class_ast_by_id_[current_class_.Index()];
      if (cur_cls != nullptr && !cur_cls->params.empty() &&
          design_.classes[current_class_.Index()].name == cur_cls->name) {
        is_unspecialized_template = true;
      }
    }
    if (is_unresolved_spec && !is_unspecialized_template) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("unresolved class specialization '{}' in 'new(...)'",
                                  lhs_type_name.empty() ? hn.inst_name : lhs_type_name),
                      loc));
    }
  }

  // IEEE 1800-2023 §8.12: Shallow object copy `b = new a;` (parser encodes as 1 arg with empty
  // `arg_names[0]`, distinct from constructor call `new(a)` whose `arg_names` is empty).
  if (ne.array_size == nullptr && ne.class_scope.empty() && ne.scope_chain.empty() &&
      hn.kind == ir::HvlKind::kClassObject && ne.args.size() == 1u && ne.arg_names.size() == 1u &&
      ne.arg_names[0].empty() && ne.args[0] != nullptr) {
    hn.is_shallow_copy = true;
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr src_e, LowerExpr(*ne.args[0], sidx, fb, nullptr, pkg_ctx));
    hn.args.push_back(std::move(src_e));
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(hn), .loc = loc});
  }

  if (hn.kind == ir::HvlKind::kClassObject && hn.class_id.IsValid() &&
      hn.class_id.Index() < design_.classes.size()) {
    const ir::SimClassDef& cdef = design_.classes[hn.class_id.Index()];
    bool is_template_type_param_default = false;
    if (cdef.is_virtual && current_class_.IsValid() &&
        current_class_.Index() < class_ast_by_id_.size() &&
        current_class_.Index() < class_param_envs_.size()) {
      const lang::ClassDecl* cur_cls = class_ast_by_id_[current_class_.Index()];
      if (cur_cls != nullptr && !cur_cls->params.empty() &&
          design_.classes[current_class_.Index()].name == cur_cls->name) {
        ClassId walk = current_class_;
        for (uint32_t g = 0; g < 16u && walk.IsValid() && !is_template_type_param_default; ++g) {
          if (walk.Index() < class_param_envs_.size()) {
            for (const auto& [_, tp_rt] : class_param_envs_[walk.Index()].type_params) {
              if (tp_rt.type_name == cdef.name) {
                is_template_type_param_default = true;
                break;
              }
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
    }
    if ((cdef.is_virtual || cdef.is_interface_class) && !is_template_type_param_default) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("cannot directly instantiate abstract (virtual) class '{}'", cdef.name),
          loc));
    }
  }
  if (hn.kind == ir::HvlKind::kClassObject && hn.class_id.IsValid() &&
      hn.class_id.Index() < design_.classes.size() && !ne.arg_names.empty()) {
    if (const auto& ctor_id = design_.classes[hn.class_id.Index()].constructor_id;
        ctor_id.has_value()) {
      std::vector<std::optional<ir::IrLvalue>> unused_lvals;
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*ctor_id, ne.args, ne.arg_names, sidx, fb, pkg_ctx,
                                                loc, hn.args, unused_lvals));
    } else {
      for (const lang::ExprPtr& a : ne.args) {
        if (a == nullptr) {
          hn.args.push_back(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32, true)}, .loc = loc}));
        } else {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
          hn.args.push_back(std::move(ae));
        }
      }
    }
  } else {
    for (const lang::ExprPtr& a : ne.args) {
      if (a == nullptr) {
        hn.args.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32, true)}, .loc = loc}));
      } else {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
        hn.args.push_back(std::move(ae));
      }
    }
  }
  if ((hn.kind == ir::HvlKind::kSemaphore || hn.kind == ir::HvlKind::kMailbox) &&
      !hn.args.empty()) {
    hn.size_or_bound = std::move(hn.args[0]);
    hn.args.clear();
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(hn), .loc = loc});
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

Result<ir::IrStmtPtr> Lowerer::LowerForeachStmt(const lang::ForeachStmt& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  if (node.array_expr == nullptr || node.loop_vars.empty() || fb == nullptr) {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});
  }
  SVPP_RETURN_IF_ERROR(ValidateForeachTargetDims(node, sidx, fb, pkg_ctx, loc));
  const std::string& iter_name = node.loop_vars[0];
  auto saved_slots = fb->slot_by_name;
  auto saved_types = fb->type_by_name;

  auto build_index_for = [&](uint32_t slot, ir::IrExprPtr coll_e,
                             ir::IrStmtPtr inner_body) -> ir::IrStmtPtr {
    auto mk_lv = [&]() {
      return ir::IrLvalue{.target = ir::LocalLval{.slot = slot, .width = 32, .is_signed = true},
                          .width = 32,
                          .is_signed = true};
    };
    auto mk_rd = [&]() {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::LocalReadExpr{.slot = slot, .width = 32, .is_signed = true}, .loc = loc});
    };
    ir::ForIrStmt fs;
    fs.init.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::ConstExpr{.value = Logic4::Zero(32, true)},
                                     .loc = loc})},
        .loc = loc}));
    fs.cond = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kLt,
                                 .lhs = mk_rd(),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::HvlMethodCallIrExpr{.receiver = std::move(coll_e),
                                                                     .method = "__foreach_size"},
                                     .loc = loc})},
        .loc = loc});
    fs.step.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node =
            ir::AssignIrStmt{.lhs = mk_lv(),
                             .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                 .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                                          .lhs = mk_rd(),
                                                          .rhs = std::make_unique<ir::IrExpr>(
                                                              ir::IrExpr{
                                                                  .node = ir::ConstExpr{.value =
                                                                                            Logic4::FromI64(32, 1, true)},
                                                                  .loc = loc})},
                                 .loc = loc})},
        .loc = loc}));
    fs.body = std::move(inner_body);
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = loc});
  };

  // IEEE 1800-2023 §12.7.3: Associative array iteration via `first(k)` / `next(k)`.
  if (const auto assoc_info = TryResolveAssocArrayExpr(*node.array_expr, sidx, fb, pkg_ctx);
      assoc_info.has_value()) {
    lang::ResolvedType key_rt;
    ir::HvlKind key_hk = ir::HvlKind::kNone;
    ClassId key_cid = ClassId::Invalid();
    uint32_t key_w = 64u;
    bool key_signed = true;
    if (assoc_info->is_string) {
      key_rt.kind = lang::BaseTypeKind::kString;
      key_rt.width = 64u;
      key_rt.is_signed = false;
      key_hk = ir::HvlKind::kString;
      key_signed = false;
    } else if (assoc_info->key_class_id.IsValid() &&
               assoc_info->key_class_id.Index() < design_.classes.size()) {
      key_rt.kind = lang::BaseTypeKind::kNamed;
      key_rt.type_name = design_.classes[assoc_info->key_class_id.Index()].name;
      key_rt.width = 64u;
      key_rt.is_signed = false;
      key_hk = ir::HvlKind::kClassObject;
      key_cid = assoc_info->key_class_id;
      key_signed = false;
    } else {
      key_rt.kind = lang::BaseTypeKind::kInt;
      key_rt.width = 64u;
      key_rt.is_signed = true;
    }
    const uint32_t key_slot = fb->AddSlot(iter_name, key_rt, Logic4::Zero(key_w, key_signed),
                                          key_hk, key_cid, assoc_info->key_enum_id);

    auto make_iter_call = [&](std::string method) -> Result<ir::IrExprPtr> {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr arr_e,
                            LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
      ir::HvlMethodCallIrExpr mc;
      mc.receiver = std::move(arr_e);
      mc.method = std::move(method);
      mc.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node =
              ir::LocalReadExpr{
                  .slot = key_slot, .width = key_w, .is_signed = key_signed, .four_state = false},
          .loc = loc}));
      mc.arg_lvals.emplace_back(ir::IrLvalue{
          .target =
              ir::LocalLval{
                  .slot = key_slot, .width = key_w, .is_signed = key_signed, .four_state = false},
          .width = key_w,
          .is_signed = key_signed,
          .hvl_kind = key_hk,
          .class_id = key_cid});
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
    };

    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr first_call, make_iter_call("first"));
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr next_call, make_iter_call("next"));
    ir::IrStmtPtr body_ir;
    if (node.loop_vars.size() >= 2u && !node.loop_vars[1].empty()) {
      lang::ResolvedType int_rt;
      int_rt.kind = lang::BaseTypeKind::kInt;
      int_rt.width = 32;
      int_rt.is_signed = true;
      const uint32_t j_slot = fb->AddSlot(node.loop_vars[1], int_rt, Logic4::Zero(32, true));
      SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr inner_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr outer_arr,
                            LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
      const ir::HvlKind inner_hk = (assoc_info->elem_kind != ir::HvlKind::kNone)
                                       ? assoc_info->elem_kind
                                       : ir::HvlKind::kQueue;
      auto outer_elem = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(outer_arr),
                                         .kind = ir::HvlKind::kAssocArray,
                                         .elem_kind = inner_hk,
                                         .key_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                             .node = ir::LocalReadExpr{.slot = key_slot,
                                                                       .width = key_w,
                                                                       .is_signed = key_signed,
                                                                       .four_state = false},
                                             .loc = loc})},
          .loc = loc});
      body_ir = build_index_for(j_slot, std::move(outer_elem), std::move(inner_body));
    } else {
      SVPP_ASSIGN_OR_RETURN(body_ir, LowerStmt(*node.body, sidx, fb, pkg_ctx));
    }
    fb->slot_by_name = std::move(saved_slots);
    fb->type_by_name = std::move(saved_types);
    auto loop = std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node =
            ir::WhileIrStmt{
                .is_do_while = true, .cond = std::move(next_call), .body = std::move(body_ir)},
        .loc = loc});
    return std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::IfIrStmt{.cond = std::move(first_call), .then_branch = std::move(loop)},
        .loc = loc});
  }

  lang::ResolvedType int_rt;
  int_rt.kind = lang::BaseTypeKind::kInt;
  int_rt.width = 32;
  int_rt.is_signed = true;

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr arr_e,
                        LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
  // IEEE 1800-2023 §12.7.3: Fixed-size unpacked arrays (`SimArray`) iterate each dimension from
  // `left` to `right` inclusive (ascending `+1` or descending `-1`), supporting multi-dim
  // `foreach`.
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&arr_e->node);
      ar != nullptr && ar->indices.empty() && ar->array.IsValid() &&
      ar->array.Index() < design_.arrays.size()) {
    const ir::SimArray& sim_arr = design_.arrays[ar->array.Index()];
    const size_t ndims = std::min(node.loop_vars.size(), sim_arr.dims.size());
    std::vector<std::optional<uint32_t>> dim_slots(ndims, std::nullopt);
    for (size_t d = 0u; d < ndims; ++d) {
      if (!node.loop_vars[d].empty()) {
        dim_slots[d] = fb->AddSlot(node.loop_vars[d], int_rt, Logic4::Zero(32, true));
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr cur_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
    fb->slot_by_name = std::move(saved_slots);
    fb->type_by_name = std::move(saved_types);
    for (size_t rd = ndims; rd > 0u; --rd) {
      const size_t d = rd - 1u;
      if (!dim_slots[d].has_value()) {
        continue;
      }
      const uint32_t slot = *dim_slots[d];
      const ir::ArrayDimInfo& dim = sim_arr.dims[d];
      const bool asc = (dim.left <= dim.right);
      auto mk_lv = [&]() {
        return ir::IrLvalue{.target = ir::LocalLval{.slot = slot, .width = 32, .is_signed = true},
                            .width = 32,
                            .is_signed = true};
      };
      auto mk_rd = [&]() {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::LocalReadExpr{.slot = slot, .width = 32, .is_signed = true}, .loc = loc});
      };
      ir::ForIrStmt fs;
      fs.init.push_back(std::make_unique<ir::IrStmt>(
          ir::IrStmt{.node = ir::AssignIrStmt{.lhs = mk_lv(),
                                              .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                                  .node = ir::ConstExpr{.value = Logic4::FromI64(
                                                                            32, dim.left, true)},
                                                  .loc = loc})},
                     .loc = loc}));
      fs.cond = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node =
              ir::BinaryIrExpr{
                  .op = asc ? ir::IrBinaryOp::kLe : ir::IrBinaryOp::kGe,
                  .lhs = mk_rd(),
                  .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::ConstExpr{.value = Logic4::FromI64(32, dim.right, true)},
                      .loc = loc})},
          .loc = loc});
      fs.step.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::AssignIrStmt{.lhs = mk_lv(),
                               .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                   .node =
                                       ir::BinaryIrExpr{.op = asc ? ir::IrBinaryOp::kAdd
                                                                  : ir::IrBinaryOp::kSub,
                                                        .lhs = mk_rd(),
                                                        .rhs =
                                                            std::make_unique<ir::IrExpr>(ir::IrExpr{
                                                                .node =
                                                                    ir::ConstExpr{.value = Logic4::FromI64(32, 1, true)},
                                                                .loc = loc})},
                                   .loc = loc})},
          .loc = loc}));
      fs.body = std::move(cur_body);
      cur_body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = loc});
    }
    return cur_body;
  }

  const uint32_t idx_slot = fb->AddSlot(iter_name, int_rt, Logic4::Zero(32, true));
  ir::IrStmtPtr body_s;
  if (node.loop_vars.size() >= 2u && !node.loop_vars[1].empty()) {
    ir::HvlKind outer_hk = ir::HvlKind::kDynArray;
    ir::HvlKind inner_hk = ir::HvlKind::kQueue;
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&arr_e->node);
        sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design_.signals.size()) {
      const ir::SimSignal& s = design_.signals[sr->signal.Index()];
      outer_hk = s.hvl_kind;
      if (s.hvl_elem_kind != ir::HvlKind::kNone) {
        inner_hk = s.hvl_elem_kind;
      }
    } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&arr_e->node);
               lr != nullptr && lr->slot < fb->slots->size()) {
      const ir::LocalSlotMeta& lm = (*fb->slots)[lr->slot];
      outer_hk = lm.hvl_kind;
      if (lm.hvl_elem_kind != ir::HvlKind::kNone) {
        inner_hk = lm.hvl_elem_kind;
      }
    }
    const uint32_t j_slot = fb->AddSlot(node.loop_vars[1], int_rt, Logic4::Zero(32, true));
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr inner_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr outer_arr,
                          LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
    auto outer_elem = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(outer_arr),
                                       .kind = outer_hk,
                                       .elem_kind = inner_hk,
                                       .key_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                           .node = ir::LocalReadExpr{.slot = idx_slot,
                                                                     .width = 32,
                                                                     .is_signed = true,
                                                                     .four_state = false},
                                           .loc = loc})},
        .loc = loc});
    body_s = build_index_for(j_slot, std::move(outer_elem), std::move(inner_body));
  } else {
    SVPP_ASSIGN_OR_RETURN(body_s, LowerStmt(*node.body, sidx, fb, pkg_ctx));
  }
  fb->slot_by_name = std::move(saved_slots);
  fb->type_by_name = std::move(saved_types);
  return build_index_for(idx_slot, std::move(arr_e), std::move(body_s));
}

}  // namespace svpp::frontend::detail
