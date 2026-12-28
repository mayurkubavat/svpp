/**
 * @file lower_class_ctor.cpp
 * @brief IEEE 1800-2023 §8.15/§8.17/§8.19 constructor chaining order, default constructors, and
 * `const` field checks.
 */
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
        .target = std::make_unique<ir::ObjFieldLval>(ir::ObjFieldLval{
            .obj_expr =
                std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = f.loc}),
            .field_name = f.name,
            .clocking_skew = 0,
        }),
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
    if (lhs.hvl_kind == ir::HvlKind::kQueue && *rhs_res != nullptr) {
      if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>((*rhs_res)->node); clit != nullptr) {
        clit->kind = ir::HvlKind::kQueue;
      }
    }
    out_stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node =
            ir::AssignIrStmt{
                .non_blocking = false, .lhs = std::move(lhs), .rhs = std::move(*rhs_res)},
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
    const ScopedClassCtx cls_guard(current_class_, ps.owner_class);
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
    bool soft_mixin = false;
    if (sc.class_id.IsValid() && IsUnspecializedTemplate(sc.class_id)) {
      const lang::ClassDecl* owner_cls = class_ast_by_id_[sc.class_id.Index()];
      const bool base_ok = design_.classes[sc.class_id.Index()].base_class.IsValid();
      if (owner_cls != nullptr && !owner_cls->base_name.empty() && !base_ok) {
        continue;
      }
      soft_mixin = (owner_cls != nullptr && IsMixinTypeParamTemplate(*owner_cls));
    }
    ir::SimSubprogram& ir_sub = design_.subprograms[sc.sub_id];
    const ir::SimClassDef& cdef = design_.classes[sc.class_id.Index()];
    LocalFrameBuilder fb;
    fb.slots = &ir_sub.locals;
    const ScopedClassCtx cls_guard(current_class_, sc.class_id);
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, sc.pkg_name);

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
    auto finit = EmitOwnClassFieldInits(sc.class_id, sc.scope_idx, &fb, sc.pkg_name, ir_sub.body);
    if (!finit.has_value()) {
      if (soft_mixin) {
        ir_sub.body.clear();
        continue;
      }
      return std::unexpected(std::move(finit).error());
    }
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
  } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lhs.target); ofl != nullptr) {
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
    } else if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
      if (const auto* rt = FindSignalType(sl->signal); rt != nullptr) {
        lhs_type_name = rt->type_name;
      }
    } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lhs.target); ofl != nullptr) {
      const ir::SimClassDef* owner_def = nullptr;
      if (const auto* mem = std::get_if<lang::MemberExpr>(&lhs_ast.node); mem != nullptr) {
        owner_def = ResolveExprClassDef(*mem->base, sidx, fb);
      }
      if (owner_def == nullptr && current_class_.IsValid() &&
          current_class_.Index() < design_.classes.size()) {
        owner_def = &design_.classes[current_class_.Index()];
      }
      if (owner_def != nullptr && owner_def->id.Index() < class_field_types_.size()) {
        if (const auto cfit = class_field_types_[owner_def->id.Index()].find(ofl->field_name);
            cfit != class_field_types_[owner_def->id.Index()].end()) {
          lhs_type_name = cfit->second.type_name;
        }
      }
      if (lhs_type_name.empty() && owner_def != nullptr) {
        if (const auto fit = owner_def->field_index.find(ofl->field_name);
            fit != owner_def->field_index.end()) {
          const ClassId fowner = owner_def->fields[fit->second].owner_class;
          if (fowner.IsValid() && fowner.Index() < class_ast_by_id_.size() &&
              class_ast_by_id_[fowner.Index()] != nullptr) {
            for (const lang::VarDecl& fld : class_ast_by_id_[fowner.Index()]->fields) {
              if (fld.name == ofl->field_name) {
                const ScopedClassCtx fcls_guard(current_class_, fowner);
                lhs_type_name = ResolveAstTypeQuick(fld.type, sidx).type_name;
                break;
              }
            }
          }
        }
      }
    }
    const bool is_unresolved_spec =
        (hn.kind == ir::HvlKind::kClassObject) || (lhs_type_name.find("#(") != std::string::npos);
    const bool is_unspecialized_template = IsUnspecializedTemplate(current_class_);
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
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = std::make_unique<ir::HvlNewIrExpr>(std::move(hn)), .loc = loc});
  }

  if (hn.kind == ir::HvlKind::kClassObject && hn.class_id.IsValid() &&
      hn.class_id.Index() < design_.classes.size()) {
    const ir::SimClassDef& cdef = design_.classes[hn.class_id.Index()];
    bool is_template_type_param_default = false;
    if (cdef.is_virtual && IsUnspecializedTemplate(current_class_) &&
        current_class_.Index() < class_param_envs_.size()) {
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
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = std::make_unique<ir::HvlNewIrExpr>(std::move(hn)), .loc = loc});
}

}  // namespace svpp::frontend::detail
