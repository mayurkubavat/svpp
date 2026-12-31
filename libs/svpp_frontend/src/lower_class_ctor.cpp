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

void AlignStructHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                            std::vector<uint32_t>& offs, std::vector<ir::HvlKind>& kinds);
std::vector<lang::ScopeSegment> BuildDataTypeScopeChain(const lang::DataType& dt);

namespace {

bool IsSuperNewCallStmt(const lang::Stmt& stmt) noexcept {
  const auto* es = std::get_if<lang::ExprStmt>(&stmt.node);
  const auto* call = (es != nullptr && es->expr != nullptr)
                         ? std::get_if<lang::CallExpr>(&es->expr->node)
                         : nullptr;
  const auto* mem = (call != nullptr && call->callee != nullptr)
                        ? std::get_if<lang::MemberExpr>(&call->callee->node)
                        : nullptr;
  return mem != nullptr && mem->base != nullptr &&
         std::holds_alternative<lang::SuperExpr>(mem->base->node) && mem->member == "new";
}

bool FieldNeedsCtorInit(const lang::VarDecl& f) noexcept {
  return !f.is_static && f.init != nullptr;
}

void CopyForwardCtorArgs(ir::SimSubprogram& dst, const ir::SimSubprogram& src) {
  dst.args = src.args;
  for (const ir::SubprogramArgMeta& a : src.args)
    if (a.local_slot < src.locals.size()) {
      if (dst.locals.size() <= a.local_slot)
        dst.locals.resize(a.local_slot + 1u);
      dst.locals[a.local_slot] = src.locals[a.local_slot];
    }
}

}  // namespace

Status Lowerer::CheckFieldWriteAccess(const ir::SimClassDef& cdef, std::string_view field_name,
                                      bool via_this, const LocalFrameBuilder* fb,
                                      SourceLoc loc) const {
  SVPP_RETURN_IF_ERROR(CheckFieldAccess(cdef, field_name, loc));
  const std::string key(field_name);
  auto const_err = [&](std::string_view pfx, std::string_view sfx = {}) -> Status {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("cannot modify {} '{}::{}'{} (IEEE 1800-2023 §8.19)", pfx,
                                cdef.name, field_name, sfx),
                    loc));
  };
  if (const auto fit = cdef.field_index.find(key); fit != cdef.field_index.end()) {
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    if (fm.is_const) {
      if (fm.has_const_init)
        return const_err("global constant class property");
      const bool in_ctor =
          via_this && fb != nullptr && fb->subprogram != nullptr &&
          (fb->subprogram->name == "new" || fb->subprogram->name.ends_with("::new"));
      if (!in_ctor)
        return const_err("instance const class property", " outside constructor 'new'");
    }
    return OkStatus();
  }
  if (const auto sit = cdef.static_field_access.find(key);
      sit != cdef.static_field_access.end() && sit->second.is_const)
    return const_err("static constant class property");
  return OkStatus();
}

void Lowerer::SynthesizeDefaultConstructors() {
  // Synthesize implicit constructors in base-before-derived order for classes that have no
  // explicit `new(...)` (and no `function new(default);`) whenever they inherit a base
  // constructor or declare own field initializers (IEEE 1800-2023 §8.15/§8.17).
  bool added = true;
  while (added) {
    added = false;
    for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
      ir::SimClassDef& cdef = design_.classes[ci];
      const lang::ClassDecl* cast = class_ast_by_id_[ci];
      if (cast == nullptr || cdef.is_interface_class || cdef.constructor_id.has_value())
        continue;
      const bool has_base_ctor =
          cdef.base_class.IsValid() &&
          design_.classes[cdef.base_class.Index()].constructor_id.has_value();
      if (!has_base_ctor && !std::ranges::any_of(cast->fields, FieldNeedsCtorInit))
        continue;
      std::optional<size_t> impl_scope;
      if (ci < class_owner_inst_by_id_.size() && class_owner_inst_by_id_[ci] != nullptr)
        if (const auto sit = scope_by_elab_.find(class_owner_inst_by_id_[ci]);
            sit != scope_by_elab_.end())
          impl_scope = sit->second;
      std::optional<uint32_t> fwd_base;
      if (has_base_ctor && std::ranges::any_of(cast->methods, [](const lang::SubprogramDecl& m) {
            return m.name == "new" && m.has_default_ctor_arg && m.body.empty();
          }))
        fwd_base = design_.classes[cdef.base_class.Index()].constructor_id;
      const auto sub_id = static_cast<uint32_t>(design_.subprograms.size());
      ir::SimSubprogram ir_sub;
      ir_sub.id = sub_id, ir_sub.full_path = cdef.name + "::new", ir_sub.is_task = false;
      ir_sub.is_automatic = true, ir_sub.returns_void = true, ir_sub.loc = cast->loc;
      if (fwd_base.has_value())
        CopyForwardCtorArgs(ir_sub, design_.subprograms[*fwd_base]);
      design_.subprograms.push_back(std::move(ir_sub)), cdef.constructor_id = sub_id;
      const std::string pkg = (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{};
      synthesized_ctors_.push_back({sub_id, cdef.id, impl_scope, pkg, fwd_base});
      added = true;
    }
  }
  // Reset pre-ctor `init_val`/`init_str`/`init_new` when owner's ctor runs field inits (§8.17).
  for (ir::SimClassDef& cdef : design_.classes)
    for (ir::ClassFieldMeta& fm : cdef.fields) {
      if (!fm.owner_class.IsValid() || fm.owner_class.Index() >= design_.classes.size() ||
          fm.owner_class.Index() >= class_ast_by_id_.size() ||
          !design_.classes[fm.owner_class.Index()].constructor_id.has_value())
        continue;
      const lang::ClassDecl* owner_ast = class_ast_by_id_[fm.owner_class.Index()];
      if (owner_ast == nullptr ||
          !std::ranges::any_of(owner_ast->fields, [&](const lang::VarDecl& f) {
            return f.name == fm.name && FieldNeedsCtorInit(f);
          }))
        continue;
      fm.init_new = false;
      if (fm.hvl_kind == ir::HvlKind::kString)
        fm.init_str.clear();
      else if (fm.hvl_kind == ir::HvlKind::kNone && !fm.is_array)
        fm.init_val = fm.four_state ? Logic4::AllX(fm.width, fm.is_signed)
                                    : Logic4::Zero(fm.width, fm.is_signed);
    }
}

Status Lowerer::EmitOwnClassFieldInits(ClassId cid, std::optional<size_t> sidx,
                                       LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                       std::vector<ir::IrStmtPtr>& out_stmts) {
  if (!cid.IsValid() || cid.Index() >= design_.classes.size() ||
      cid.Index() >= class_ast_by_id_.size() || class_ast_by_id_[cid.Index()] == nullptr)
    return OkStatus();
  const ir::SimClassDef& cdef = design_.classes[cid.Index()];
  for (const lang::VarDecl& f : class_ast_by_id_[cid.Index()]->fields) {
    if (!FieldNeedsCtorInit(f))
      continue;
    const auto fit = cdef.field_index.find(f.name);
    if (fit == cdef.field_index.end())
      continue;
    const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
    const lang::ResolvedType* struct_hint = nullptr;
    if (cid.Index() < class_field_types_.size())
      if (const auto cfit = class_field_types_[cid.Index()].find(f.name);
          cfit != class_field_types_[cid.Index()].end())
        struct_hint = &cfit->second;
    ir::IrLvalue lhs;
    lhs.target = std::make_unique<ir::ObjFieldLval>(ir::ObjFieldLval{
        .obj_expr =
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = f.loc}),
        .field_name = f.name,
        .clocking_skew = 0});
    lhs.width = fm.width, lhs.is_signed = fm.is_signed, lhs.four_state = fm.four_state;
    lhs.is_real = fm.is_real, lhs.hvl_kind = fm.hvl_kind, lhs.class_id = fm.class_id;
    lhs.covergroup_id = fm.covergroup_id, lhs.enum_id = fm.enum_id;
    Result<ir::IrExprPtr> rhs_res;
    if (const auto* ne = std::get_if<lang::NewExpr>(&f.init->node))
      rhs_res = LowerNewExpr(*ne, lhs, *f.init, sidx, fb, pkg_ctx, f.loc);
    else if (IsCollectionLiteral(*f.init, lhs.hvl_kind))
      rhs_res = LowerCollectionLiteral(*f.init, lhs, sidx, fb, pkg_ctx, f.loc);
    else
      rhs_res = LowerExpr(*f.init, sidx, fb, struct_hint, pkg_ctx);
    if (!rhs_res.has_value())
      return std::unexpected(std::move(rhs_res).error());
    if (lhs.hvl_kind == ir::HvlKind::kQueue && *rhs_res != nullptr)
      if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>((*rhs_res)->node))
        clit->kind = ir::HvlKind::kQueue;
    out_stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node =
            ir::AssignIrStmt{
                .non_blocking = false, .lhs = std::move(lhs), .rhs = std::move(*rhs_res)},
        .loc = f.loc}));
  }
  return OkStatus();
}

Status Lowerer::LowerConstructorBody(const PendingSubprogram& ps, LocalFrameBuilder& fb,
                                     ir::SimSubprogram& ir_sub) {
  const lang::SubprogramDecl& sub = *ps.decl;
  const ir::SimClassDef& cdef = design_.classes[ps.owner_class.Index()];
  size_t body_start = 0u;
  // IEEE 1800-2023 §8.17: 1. `super.new(...)` before own field initializers.
  if (!sub.body.empty() && sub.body[0] != nullptr && IsSuperNewCallStmt(*sub.body[0])) {
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr sup_stmt,
                          LowerStmt(*sub.body[0], ps.scope_idx, &fb, ps.pkg_name));
    ir_sub.body.push_back(std::move(sup_stmt)), body_start = 1u;
  } else if (cdef.base_class.IsValid())
    if (const auto& base_ctor = design_.classes[cdef.base_class.Index()].constructor_id;
        base_ctor.has_value())
      ir_sub.body.push_back(std::make_unique<ir::IrStmt>(
          ir::IrStmt{.node = ir::TaskCallIrStmt{.subprogram_id = *base_ctor, .preserve_this = true},
                     .loc = sub.loc}));
  // 2. THIS class's own property declaration initializers.
  SVPP_RETURN_IF_ERROR(
      EmitOwnClassFieldInits(ps.owner_class, ps.scope_idx, &fb, ps.pkg_name, ir_sub.body));
  // 3. Remaining statements of the constructor body.
  for (size_t i = body_start; i < sub.body.size(); ++i) {
    const ScopedClassCtx cls_guard(current_class_, ps.owner_class);
    auto st_res = LowerStmt(*sub.body[i], ps.scope_idx, &fb, ps.pkg_name);
    if (!st_res.has_value()) {
      if (!Recovering())
        return std::unexpected(std::move(st_res).error());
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
      if (owner_cls != nullptr && !owner_cls->base_name.empty() &&
          !design_.classes[sc.class_id.Index()].base_class.IsValid())
        continue;
      soft_mixin = (owner_cls != nullptr && IsMixinTypeParamTemplate(*owner_cls));
    }
    ir::SimSubprogram& ir_sub = design_.subprograms[sc.sub_id];
    const ir::SimClassDef& cdef = design_.classes[sc.class_id.Index()];
    if (sc.forward_base_ctor.has_value())
      CopyForwardCtorArgs(ir_sub, design_.subprograms[*sc.forward_base_ctor]);
    LocalFrameBuilder fb;
    fb.slots = &ir_sub.locals;
    const ScopedClassCtx cls_guard(current_class_, sc.class_id);
    const ScopedPkgCtx pkg_guard(current_pkg_ctx_, sc.pkg_name);
    if (cdef.base_class.IsValid())
      if (const auto& base_ctor = design_.classes[cdef.base_class.Index()].constructor_id;
          base_ctor.has_value()) {
        ir::TaskCallIrStmt implicit_sup{.subprogram_id = *base_ctor, .preserve_this = true};
        if (sc.forward_base_ctor.has_value())
          for (const ir::SubprogramArgMeta& a : ir_sub.args) {
            const ir::HvlKind ahk = (a.local_slot < ir_sub.locals.size())
                                        ? ir_sub.locals[a.local_slot].hvl_kind
                                        : ir::HvlKind::kNone;
            implicit_sup.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::LocalReadExpr{a.local_slot, a.width, a.is_signed, a.four_state},
                .loc = ir_sub.loc}));
            if (a.dir != ir::ArgDir::kInput) {
              ir::IrLvalue al;
              al.target = ir::LocalLval{a.local_slot, a.width, a.is_signed, a.four_state, {}};
              al.width = a.width, al.is_signed = a.is_signed, al.four_state = a.four_state;
              al.hvl_kind = ahk, implicit_sup.arg_lvals.emplace_back(std::move(al));
            } else
              implicit_sup.arg_lvals.emplace_back(std::nullopt);
          }
        ir_sub.body.push_back(std::make_unique<ir::IrStmt>(
            ir::IrStmt{.node = std::move(implicit_sup), .loc = ir_sub.loc}));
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
  bool resolved_struct_new = false;
  if (ne.array_size != nullptr) {
    hn.kind = ir::HvlKind::kDynArray;
    SVPP_ASSIGN_OR_RETURN(hn.size_or_bound, LowerExpr(*ne.array_size, sidx, fb, nullptr, pkg_ctx));
    if (const auto schain = TryResolveStructMemberChain(lhs_ast, sidx, fb);
        schain.has_value() && schain->leaf_field != nullptr &&
        !schain->leaf_field->unpacked_dims.empty()) {
      const lang::ResolvedStructField& lf = *schain->leaf_field;
      resolved_struct_new = true;
      hn.elem_width = (lf.packed_elem_width > 0u) ? lf.packed_elem_width : lf.width;
      hn.elem_signed = lf.is_signed, hn.elem_is_string = lf.is_string;
      if (lf.unpacked_dims.size() >= 2u) {
        const auto dk = lf.unpacked_dims[1].kind;
        hn.elem_kind = (dk == lang::RangeDim::Kind::kQueue)         ? ir::HvlKind::kQueue
                       : (dk == lang::RangeDim::Kind::kDynamic)     ? ir::HvlKind::kDynArray
                       : (dk == lang::RangeDim::Kind::kAssociative) ? ir::HvlKind::kAssocArray
                                                                    : ir::HvlKind::kNone;
        hn.elem_is_handle = (hn.elem_kind != ir::HvlKind::kNone);
        if (hn.elem_is_handle)
          hn.elem_width = 64u, hn.elem_signed = false;
      } else if (!lf.sub_fields.empty()) {
        CollectEmbeddedStructHandles(lf.sub_fields, 0u, hn.elem_handle_offsets,
                                     hn.elem_handle_kinds);
        lang::ResolvedType elem_rt;
        elem_rt.width = hn.elem_width, elem_rt.is_signed = hn.elem_signed;
        elem_rt.four_state = lf.four_state, elem_rt.struct_fields = lf.sub_fields;
        hn.elem_default_val = ComputeStructDefaultInit(nullptr, elem_rt, sidx, lf.name);
      } else if (!hn.elem_is_string && lf.four_state)
        hn.elem_default_val = Logic4::AllX(hn.elem_width, hn.elem_signed);
    }
  }
  auto set_elem_default = [&](const lang::ResolvedType* rt, std::string_view nm, bool four_state) {
    if (ne.array_size == nullptr || hn.elem_is_handle || hn.elem_is_string)
      return;
    if (rt != nullptr && !rt->struct_fields.empty())
      hn.elem_default_val = ComputeStructDefaultInit(nullptr, *rt, sidx, nm);
    else if (four_state)
      hn.elem_default_val = Logic4::AllX(hn.elem_width, hn.elem_signed);
  };
  auto set_elem_meta = [&](uint32_t ew, bool esg, bool estr, uint32_t emax, bool ehdl,
                           ir::HvlKind ek) {
    hn.elem_width = ew, hn.elem_signed = esg, hn.elem_is_string = estr;
    hn.elem_max_bound = emax, hn.elem_is_handle = ehdl, hn.elem_kind = ek;
  };
  auto lookup_cls_field_rt = [&](ClassId cid, const std::string& fn) -> const lang::ResolvedType* {
    if (cid.IsValid() && cid.Index() < class_field_types_.size())
      if (const auto it = class_field_types_[cid.Index()].find(fn);
          it != class_field_types_[cid.Index()].end())
        return &it->second;
    return nullptr;
  };
  const ir::SimClassDef* ofl_owner = nullptr;
  if (resolved_struct_new) {
    // Already populated from unpacked struct dynamic-array field.
  } else if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target);
             sl != nullptr && !sl->slice.has_value()) {
    const ir::SimSignal& s = design_.signals[sl->signal.Index()];
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : s.hvl_kind;
    hn.class_id = s.class_id, hn.covergroup_id = s.covergroup_id, hn.inst_name = s.full_path;
    set_elem_meta(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string, s.elem_queue_capacity,
                  s.class_id.IsValid() || IsGcTracedHvlKind(s.hvl_elem_kind), s.hvl_elem_kind);
    const lang::ResolvedType* srt = FindSignalType(sl->signal);
    if (srt == nullptr && fb != nullptr)
      if (const auto sit = fb->static_types.find(s.name); sit != fb->static_types.end())
        srt = &sit->second;
    if (srt != nullptr && !srt->struct_fields.empty())
      CollectStructHandleOffsets(nullptr, *srt, sidx, s.name, hn.elem_handle_offsets),
          AlignStructHandleKinds(srt->struct_fields, hn.elem_handle_offsets, hn.elem_handle_kinds);
    else
      hn.elem_handle_offsets = s.embedded_handle_offsets,
      hn.elem_handle_kinds = s.embedded_handle_kinds;
    set_elem_default(srt, s.name, s.hvl_elem_four_state);
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll != nullptr && !ll->slice.has_value() && fb != nullptr &&
             ll->slot < fb->slots->size()) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[ll->slot];
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : lm.hvl_kind;
    hn.class_id = lm.class_id, hn.covergroup_id = lm.covergroup_id, hn.inst_name = lm.name;
    set_elem_meta(lm.hvl_elem_width, lm.hvl_elem_signed, lm.hvl_elem_is_string,
                  lm.elem_queue_capacity,
                  lm.class_id.IsValid() || IsGcTracedHvlKind(lm.hvl_elem_kind), lm.hvl_elem_kind);
    hn.elem_handle_offsets = lm.embedded_handle_offsets,
    hn.elem_handle_kinds = lm.embedded_handle_kinds;
    const auto tit = fb->type_by_name.find(lm.name);
    set_elem_default((tit != fb->type_by_name.end()) ? &tit->second : nullptr, lm.name,
                     lm.hvl_elem_four_state);
  } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lhs.target);
             ofl != nullptr && !ofl->slice.has_value()) {
    const ir::ClassFieldMeta* fmeta = nullptr;
    if (const auto* mem = std::get_if<lang::MemberExpr>(&lhs_ast.node))
      if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb)) {
        ofl_owner = cdef;
        if (const auto fit = cdef->field_index.find(ofl->field_name);
            fit != cdef->field_index.end())
          fmeta = &cdef->fields[fit->second];
      }
    if (fmeta == nullptr && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (ofl_owner == nullptr)
        ofl_owner = &cdef;
      if (const auto fit = cdef.field_index.find(ofl->field_name); fit != cdef.field_index.end())
        fmeta = &cdef.fields[fit->second], ofl_owner = &cdef;
    }
    const bool use_lhs = lhs.class_id.IsValid() || lhs.hvl_kind != ir::HvlKind::kNone;
    if (use_lhs || fmeta != nullptr) {
      const ir::HvlKind fk = use_lhs ? lhs.hvl_kind : fmeta->hvl_kind;
      hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : fk;
      hn.class_id = use_lhs ? lhs.class_id : fmeta->class_id;
      hn.covergroup_id = use_lhs ? std::optional<uint32_t>(lhs.covergroup_id)
                                 : std::optional<uint32_t>(fmeta->covergroup_id);
      hn.inst_name = ofl->field_name;
    }
    if (fmeta != nullptr) {
      set_elem_meta(fmeta->elem_width, fmeta->elem_signed, fmeta->hvl_elem_is_string,
                    fmeta->elem_queue_capacity,
                    fmeta->class_id.IsValid() || fmeta->hvl_elem_is_handle ||
                        IsGcTracedHvlKind(fmeta->hvl_elem_kind),
                    fmeta->hvl_elem_kind);
      hn.elem_handle_offsets = fmeta->embedded_handle_offsets,
      hn.elem_handle_kinds = fmeta->embedded_handle_kinds;
      set_elem_default(ofl_owner ? lookup_cls_field_rt(ofl_owner->id, ofl->field_name) : nullptr,
                       ofl->field_name, fmeta->four_state);
    }
  } else if (lhs.class_id.IsValid() || lhs.hvl_kind != ir::HvlKind::kNone) {
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : lhs.hvl_kind;
    hn.class_id = lhs.class_id, hn.covergroup_id = lhs.covergroup_id;
    if (ne.array_size != nullptr)
      PopulateIndexedNewContainerMeta(lhs, lhs_ast, sidx, fb, hn);
  }
  // IEEE 1800-2023 §8.8: Typed constructor call `Base b = Derived::new(args);`.
  if (ne.array_size == nullptr && (!ne.class_scope.empty() || !ne.scope_chain.empty())) {
    const auto scoped_cid = ResolveScopedClassChain(ne.scope_chain, ne.class_scope, sidx);
    if (!scoped_cid.has_value()) {
      const std::string lbl =
          !ne.class_scope.empty() ? ne.class_scope : sv::sema::FormatScopeChain(ne.scope_chain);
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("unknown class '{}' in typed constructor call '{}::new(...)' "
                                  "(IEEE 1800-2023 §8.8)",
                                  lbl, lbl),
                      loc));
    }
    if (hn.class_id.IsValid() && hn.class_id.Index() < design_.classes.size() &&
        !IsSubclassOrSame(*scoped_cid, hn.class_id))
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          fmt::format("typed constructor '{}::new(...)' is not assignment-compatible with target "
                      "handle class '{}' (IEEE 1800-2023 §8.8)",
                      design_.classes[scoped_cid->Index()].name,
                      design_.classes[hn.class_id.Index()].name),
          loc));
    hn.kind = ir::HvlKind::kClassObject, hn.class_id = *scoped_cid;
  }
  if (ne.array_size == nullptr &&
      (hn.kind == ir::HvlKind::kNone ||
       (hn.kind == ir::HvlKind::kClassObject && !hn.class_id.IsValid()))) {
    std::string lhs_type_name;
    if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
        ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
      if (const auto tit = fb->type_by_name.find((*fb->slots)[ll->slot].name);
          tit != fb->type_by_name.end())
        lhs_type_name = tit->second.type_name;
    } else if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target)) {
      if (const auto* rt = FindSignalType(sl->signal))
        lhs_type_name = rt->type_name;
    } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lhs.target);
               ofl != nullptr && ofl_owner != nullptr) {
      if (const auto* frt = lookup_cls_field_rt(ofl_owner->id, ofl->field_name))
        lhs_type_name = frt->type_name;
      if (lhs_type_name.empty())
        if (const auto fit = ofl_owner->field_index.find(ofl->field_name);
            fit != ofl_owner->field_index.end()) {
          const ClassId fowner = ofl_owner->fields[fit->second].owner_class;
          if (fowner.IsValid() && fowner.Index() < class_ast_by_id_.size() &&
              class_ast_by_id_[fowner.Index()] != nullptr)
            for (const lang::VarDecl& fld : class_ast_by_id_[fowner.Index()]->fields)
              if (fld.name == ofl->field_name) {
                const ScopedClassCtx fcls_guard(current_class_, fowner);
                lhs_type_name = ResolveAstTypeQuick(fld.type, sidx).type_name;
                break;
              }
        }
    }
    if ((hn.kind == ir::HvlKind::kClassObject || lhs_type_name.find("#(") != std::string::npos) &&
        !IsUnspecializedTemplate(current_class_))
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("unresolved class specialization '{}' in 'new(...)'",
                                  lhs_type_name.empty() ? hn.inst_name : lhs_type_name),
                      loc));
  }
  // IEEE 1800-2023 §8.12: Shallow object copy `b = new a;` (`arg_names == {""}`).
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
    bool is_tp_def = false;
    if (cdef.is_virtual && IsUnspecializedTemplate(current_class_) &&
        current_class_.Index() < class_param_envs_.size()) {
      ClassId walk = current_class_;
      for (uint32_t g = 0u; g < 16u && walk.IsValid() && !is_tp_def;
           ++g, walk = design_.classes[walk.Index()].base_class)
        if (walk.Index() < class_param_envs_.size())
          for (const auto& [_, tp_rt] : class_param_envs_[walk.Index()].type_params)
            if (tp_rt.type_name == cdef.name) {
              is_tp_def = true;
              break;
            }
    }
    if ((cdef.is_virtual || cdef.is_interface_class) && !is_tp_def)
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("cannot directly instantiate abstract (virtual) class '{}'", cdef.name),
          loc));
  }
  if (hn.kind == ir::HvlKind::kClassObject && hn.class_id.IsValid() &&
      hn.class_id.Index() < design_.classes.size() &&
      design_.classes[hn.class_id.Index()].constructor_id.has_value()) {
    std::vector<std::optional<ir::IrLvalue>> unused_lvals;
    SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*design_.classes[hn.class_id.Index()].constructor_id,
                                              ne.args, ne.arg_names, sidx, fb, pkg_ctx, loc,
                                              hn.args, unused_lvals, &hn.default_arg_mask));
  } else
    for (const lang::ExprPtr& a : ne.args)
      if (a == nullptr)
        hn.args.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32, true)}, .loc = loc}));
      else {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
        hn.args.push_back(std::move(ae));
      }
  if ((hn.kind == ir::HvlKind::kSemaphore || hn.kind == ir::HvlKind::kMailbox) && !hn.args.empty())
    hn.size_or_bound = std::move(hn.args[0]), hn.args.clear();
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = std::make_unique<ir::HvlNewIrExpr>(std::move(hn)), .loc = loc});
}

using BareTypeCallback = void (*)(void* ctx, std::string_view type_name, std::string_view pkg_qual,
                                  const lang::ElaboratedInstance* inst, const std::string& pkg_name,
                                  SourceLoc primary_base_cls_loc);

namespace {
struct BareClassRefScanner {
  const lang::ElaboratedDesign* elab = nullptr;
  void* ctx = nullptr;
  BareTypeCallback on_type = nullptr;
  const lang::ElaboratedInstance* cur_inst = nullptr;
  std::string cur_pkg;
  void Emit(std::string_view tn, std::string_view pq = {},
            SourceLoc base_loc = SourceLoc::Unknown()) const {
    if (!tn.empty())
      on_type(ctx, tn, pq, cur_inst, cur_pkg, base_loc);
  }
  void Args(const lang::CompactVector<lang::ClassParamArg>& pa) const {
    for (const auto& a : pa)
      if (a.is_type && a.type_val)
        Type(*a.type_val);
      else
        Expr(a.expr_val.get());
  }
  bool IsShadowedPkg(std::string_view nm) const {
    if (cur_inst)
      for (const auto* c : cur_inst->Classes())
        if (c && c->name == nm)
          return true;
    if (!cur_pkg.empty() && cur_pkg != nm)
      if (const auto pit = elab->packages.find(cur_pkg); pit != elab->packages.end() && pit->second)
        for (const auto& it : pit->second->items)
          if (const auto* c = std::get_if<lang::ClassDecl>(&it.node); c && c->name == nm)
            return true;
    return elab->unit_classes.contains(std::string(nm));
  }
  void Chain(const lang::CompactVector<lang::ScopeSegment>& chain) const {
    const bool lead_pkg = chain.size() > 1u && chain[0].param_args.empty() &&
                          (chain[0].name == "$unit" || elab->packages.contains(chain[0].name));
    if (!lead_pkg && chain.size() == 1u && chain[0].param_args.empty() &&
        (chain[0].name == "$unit" ||
         (elab->packages.contains(chain[0].name) && !IsShadowedPkg(chain[0].name))))
      return;
    const std::string_view pq = lead_pkg ? std::string_view(chain[0].name) : std::string_view{};
    std::string qual;
    for (size_t ci = lead_pkg ? 1u : 0u; ci < chain.size(); ++ci) {
      qual = qual.empty() ? chain[ci].name : (qual + "::" + chain[ci].name);
      if (!chain[ci].param_args.empty())
        Args(chain[ci].param_args);
      else
        Emit(qual, pq);
    }
  }
  void Type(const lang::DataType& dt) const {
    if (dt.kind == lang::BaseTypeKind::kNamed) {
      if (!dt.scope_segments.empty())
        Chain(BuildDataTypeScopeChain(dt));
      else {
        const bool cls_q = !dt.package_name.empty() && dt.package_name != "$unit" &&
                           !elab->packages.contains(dt.package_name);
        if (cls_q)
          Emit(dt.package_name);
        if (dt.class_param_args.empty())
          cls_q ? Emit(std::string(dt.package_name) + "::" + std::string(dt.type_name))
                : Emit(dt.type_name, dt.package_name);
      }
    }
    Args(dt.class_param_args), Expr(dt.type_op_expr.get());
    for (const auto& sf : dt.struct_fields)
      if (sf.type)
        Type(*sf.type);
    if (dt.enum_base)
      Type(*dt.enum_base);
  }
  void Stmts(const auto& xs) const {
    for (const auto& s : xs)
      Stmt(s.get());
  }
  void Exprs(const auto& xs) const {
    for (const auto& x : xs)
      Expr(x.get());
  }
  void Expr(const lang::Expr* e) const {
    if (!e)
      return;
    std::visit(
        [&](const auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            Chain(n.scope_chain);
            if (n.scope_chain.empty() && !n.package_scope.empty() && n.package_scope != "$unit" &&
                (!elab->packages.contains(n.package_scope) || IsShadowedPkg(n.package_scope)))
              Emit(n.package_scope);
          } else if constexpr (std::is_same_v<T, lang::NewExpr>) {
            Chain(n.scope_chain), Expr(n.array_size.get()), Exprs(n.args);
            if (n.scope_chain.empty() && !n.class_scope.empty())
              Emit(n.class_scope);
          } else if constexpr (std::is_same_v<T, lang::CastExpr> ||
                               std::is_same_v<T, lang::AssignPatternExpr>) {
            Chain(n.scope_chain);
            if (n.target_data_type)
              Type(*n.target_data_type);
            if constexpr (std::is_same_v<T, lang::CastExpr>)
              Expr(n.width_expr.get()), Expr(n.operand.get());
            else {
              Expr(n.size_expr.get());
              for (const auto& it : n.items)
                Expr(it.key_expr.get()), Expr(it.value.get());
            }
          } else if constexpr (std::is_same_v<T, lang::TypeArgExpr>) {
            if (n.type)
              Type(*n.type);
          } else if constexpr (std::is_same_v<T, lang::TypeOpExpr>) {
            if (n.data_type)
              Type(*n.data_type);
            Expr(n.expr.get());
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
          else if constexpr (std::is_same_v<T, lang::CallExpr>)
            Expr(n.callee.get()), Expr(n.array_with_expr.get()), Exprs(n.args);
          else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::ReplicateExpr>)
            Exprs(n.elements);
          else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
            Expr(n.value.get());
            for (const auto& r : n.ranges)
              Expr(r.low.get()), Expr(r.high.get());
          }
        },
        e->node);
  }
  void Td(const lang::TypedefDecl& td) const {
    if (td.type.kind != lang::BaseTypeKind::kNamed || td.type.type_name != td.name ||
        !td.type.package_name.empty() || !td.type.scope_segments.empty() ||
        !td.type.class_param_args.empty())
      Type(td.type);
  }
  void Vars(std::span<const lang::VarDecl> v) const {
    for (const auto& vd : v)
      Type(vd.type), Expr(vd.init.get());
  }
  void Stmt(const lang::Stmt* st) const {
    if (!st)
      return;
    std::visit(
        [&](const auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::BlockStmt>) {
            for (const auto& td : n.local_typedefs)
              if (td)
                Td(*td);
            Vars(n.local_vars), Stmts(n.stmts);
          } else if constexpr (std::is_same_v<T, lang::AssignStmt>)
            Expr(n.lhs.get()), Expr(n.rhs.get());
          else if constexpr (std::is_same_v<T, lang::ExprStmt>)
            Expr(n.expr.get());
          else if constexpr (std::is_same_v<T, lang::ReturnStmt>)
            Expr(n.value.get());
          else if constexpr (std::is_same_v<T, lang::IfStmt>)
            Expr(n.cond.get()), Stmt(n.then_branch.get()), Stmt(n.else_branch.get());
          else if constexpr (std::is_same_v<T, lang::ForStmt>)
            Vars(n.init_vars), Stmts(n.init_stmts), Expr(n.cond.get()), Stmts(n.step_stmts),
                Stmt(n.body.get());
          else if constexpr (std::is_same_v<T, lang::ForkStmt>)
            Vars(n.locals), Stmts(n.branches);
          else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
            Expr(n.selector.get());
            for (const auto& ci : n.items)
              Exprs(ci.patterns), Stmt(ci.body.get());
          } else if constexpr (std::is_same_v<T, lang::ForeachStmt>)
            Expr(n.array_expr.get()), Stmt(n.body.get());
          else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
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
  void Sub(const lang::SubprogramDecl& sub) const {
    for (const auto& td : sub.local_typedefs)
      Td(td);
    Type(sub.return_type);
    for (const auto& arg : sub.args)
      Type(arg.type), Expr(arg.default_value.get());
    Vars(sub.local_vars), Stmts(sub.body);
  }
  void Cls(const lang::ClassDecl& cls) const {
    if (!cls.params.empty())
      return;
    if (!cls.base_name.empty() && cls.base_param_args.empty())
      Emit(cls.base_name, {}, cls.loc);
    for (const auto* bl : {&cls.extra_bases, &cls.implements_list})
      for (const auto& b : *bl)
        if (!b.name.empty() && b.param_args.empty())
          Emit(b.name);
    for (const auto& td : cls.typedefs)
      Td(td);
    Vars(cls.fields);
    for (const auto& m : cls.methods)
      Sub(m);
    for (const auto& nested : cls.nested_classes)
      Cls(nested);
  }
  void Items(std::span<const lang::ModuleItem> items) const {
    for (const auto& item : items)
      std::visit(
          [&](const auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, lang::VarDecl>)
              Type(n.type), Expr(n.init.get());
            else if constexpr (std::is_same_v<T, lang::TypedefDecl>)
              Td(n);
            else if constexpr (std::is_same_v<T, lang::SubprogramDecl>)
              Sub(n);
            else if constexpr (std::is_same_v<T, lang::ClassDecl>)
              Cls(n);
            else if constexpr (std::is_same_v<T, lang::GenerateIfDecl>)
              Items(n.then_items), Items(n.else_items);
            else if constexpr (std::is_same_v<T, lang::GenerateForDecl>)
              Items(n.body_items);
          },
          item.node);
  }
  void Inst(const lang::ElaboratedInstance& inst) {
    cur_inst = &inst, cur_pkg.clear();
    if (inst.decl)
      Items(inst.decl->items);
    for (const auto* cls : inst.Classes())
      if (cls)
        Cls(*cls);
    for (const auto* proc : inst.Processes())
      if (proc)
        Stmt(proc->body.get());
    for (const auto* sub : inst.Subprograms())
      if (sub)
        Sub(*sub);
    for (const auto& child : inst.children)
      Inst(child);
  }
};
}  // namespace

void CollectBareClassTypeRefs(const lang::ElaboratedDesign& elab,
                              std::span<const lang::ModuleItem> unit_items, void* ctx,
                              BareTypeCallback on_type) {
  BareClassRefScanner sc{.elab = &elab, .ctx = ctx, .on_type = on_type};
  for (const auto& root : elab.roots)
    sc.Inst(root);
  sc.cur_inst = nullptr;
  for (const auto& [pname, pdecl] : elab.packages)
    if (pdecl)
      sc.cur_pkg = pname, sc.Items(pdecl->items);
  sc.cur_pkg.clear(), sc.Items(unit_items);
}

}  // namespace svpp::frontend::detail
