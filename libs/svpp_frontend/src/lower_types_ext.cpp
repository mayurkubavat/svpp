/**
 * @file lower_types_ext.cpp
 * @brief Extended type resolution, tagged-union constructors, `const ref` checks, and ordered
 * call-argument binding.
 */
// =============================================================================
// libs/svpp_frontend/src/lower_types_ext.cpp — IEEE 1800 §7.3/§11.4.14/§11.9/
//                                              §13.5.2 & UVM 1.2 Lowering
// =============================================================================
// Modular frontend lowering extensions:
//   - Tagged union construction (`tagged Valid 42`, `tagged Invalid`) &
//     pattern matching (`u matches tagged Valid .v`, `case (u) matches`)
//   - Streaming operators pack (`StreamIrExpr`) & unpack (`StreamLval`)
//   - Type-argument `$bits(type)` & enhanced type/size casts
//   - Named call/constructor argument reordering & default filling
//   - `const ref` compile-time write-rejection checking
//   - Queue / dynamic-array `'{...}` assignment pattern literals
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

uint32_t Clog2Local(size_t n) noexcept {
  if (n <= 1u) {
    return 0u;
  }
  size_t x = n - 1u;
  uint32_t bits = 0;
  while (x > 0u) {
    x >>= 1u;
    ++bits;
  }
  return bits;
}

std::optional<std::string_view> RootIdentName(const lang::Expr& expr) noexcept {
  const lang::Expr* cur = &expr;
  while (cur != nullptr) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node); id != nullptr) {
      if (id->package_scope.empty() && id->scope_chain.empty()) {
        return id->name;
      }
      return std::nullopt;
    }
    if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      cur = ix->base.get();
      continue;
    }
    if (const auto* sl = std::get_if<lang::SliceExpr>(&cur->node); sl != nullptr) {
      cur = sl->base.get();
      continue;
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      cur = mem->base.get();
      continue;
    }
    return std::nullopt;
  }
  return std::nullopt;
}

lang::ResolvedType FieldToResolvedType(const lang::ResolvedStructField& f) {
  lang::ResolvedType rt;
  rt.kind = f.is_void ? lang::BaseTypeKind::kVoid
                      : (f.sub_fields.empty() ? lang::BaseTypeKind::kLogic
                                              : lang::BaseTypeKind::kStructPacked);
  rt.width = std::max<uint32_t>(1u, f.width);
  rt.msb =
      !f.packed_dims.empty() ? f.packed_dims.front().first : static_cast<int32_t>(rt.width - 1u);
  rt.lsb = !f.packed_dims.empty() ? f.packed_dims.front().second : 0;
  rt.is_signed = f.is_signed;
  rt.is_packed = f.is_packed;
  rt.four_state = f.four_state;
  rt.is_union = f.is_union;
  rt.packed_elem_width = f.packed_elem_width;
  rt.packed_dims = f.packed_dims;
  rt.struct_fields = f.sub_fields;
  rt.unpacked_dims = f.unpacked_dims;
  return rt;
}

}  // namespace

lang::ResolvedType Lowerer::ResolveDataTypeFull(const lang::DataType& dt,
                                                std::optional<size_t> sidx) const {
  if (dt.kind == lang::BaseTypeKind::kNamed) {
    auto finalize = [&](lang::ResolvedType resolved) -> lang::ResolvedType {
      ApplyPackedDims(resolved, dt, sidx);
      return resolved;
    };
    const auto lookup_pkg_typedef =
        [&](const std::string& pkg_name) -> std::optional<lang::ResolvedType> {
      if (const auto ptit = elab_.package_typedefs.find(pkg_name);
          ptit != elab_.package_typedefs.end()) {
        if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end()) {
          return tit->second;
        }
      }
      const auto pit = elab_.packages.find(pkg_name);
      if (pit == elab_.packages.end() || pit->second == nullptr) {
        return std::nullopt;
      }
      for (const lang::ModuleItem& pitem : pit->second->items) {
        if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
            td != nullptr && td->name == dt.type_name &&
            (td->type.kind != lang::BaseTypeKind::kNamed || td->type.type_name != dt.type_name)) {
          return ResolveDataTypeFull(td->type, sidx);
        }
      }
      return std::nullopt;
    };
    if (dt.package_name.empty()) {
      if (const auto bit = block_typedefs_.find(dt.type_name); bit != block_typedefs_.end()) {
        return finalize(bit->second);
      }
      std::optional<lang::ResolvedType> local_found;
      if (ForEachLocalImportPkg(dt.type_name, [&](const std::string& pname) {
            local_found = lookup_pkg_typedef(pname);
            return local_found.has_value();
          })) {
        return finalize(std::move(*local_found));
      }
      if (current_class_.IsValid()) {
        ClassId walk = current_class_;
        for (uint32_t guard = 0; guard < 32u && walk.IsValid(); ++guard) {
          if (walk.Index() < class_param_envs_.size()) {
            const ClassParamEnv& penv = class_param_envs_[walk.Index()];
            if (const auto tpit = penv.type_params.find(dt.type_name);
                tpit != penv.type_params.end()) {
              return finalize(tpit->second);
            }
            if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
              return finalize(tdit->second);
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
    }
    if (!dt.package_name.empty()) {
      if (auto found = lookup_pkg_typedef(dt.package_name); found.has_value()) {
        return finalize(std::move(*found));
      }
    } else {
      if (!current_pkg_ctx_.empty()) {
        if (auto found = lookup_pkg_typedef(current_pkg_ctx_); found.has_value()) {
          return finalize(std::move(*found));
        }
      }
      if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr) {
        if (const auto* td = scopes_[*sidx].elab->FindTypedef(dt.type_name); td != nullptr) {
          return finalize(*td);
        }
      }
      for (const auto& [pname, _] : elab_.packages) {
        if (pname == current_pkg_ctx_) {
          continue;
        }
        if (auto found = lookup_pkg_typedef(pname); found.has_value()) {
          return finalize(std::move(*found));
        }
      }
    }
  }

  if (dt.kind == lang::BaseTypeKind::kStructPacked || dt.kind == lang::BaseTypeKind::kUnionPacked ||
      dt.kind == lang::BaseTypeKind::kUnionTagged) {
    lang::ResolvedType rt;
    rt.kind = dt.kind;
    rt.is_signed = dt.is_signed;
    rt.is_packed = dt.is_packed;
    std::vector<lang::ResolvedType> ftypes;
    std::vector<std::vector<lang::ResolvedUnpackedDim>> field_udims;
    ftypes.reserve(dt.struct_fields.size());
    field_udims.reserve(dt.struct_fields.size());
    const size_t eval_sidx = sidx.value_or(scopes_.size());
    bool any_4s = false;
    uint32_t max_w = 0;
    uint32_t sum_w = 0;
    for (const lang::StructFieldDecl& f : dt.struct_fields) {
      std::vector<lang::ResolvedUnpackedDim> udims;
      for (const lang::RangeDim& d : f.unpacked_dims) {
        lang::ResolvedUnpackedDim rd;
        rd.kind = d.kind;
        rd.assoc_key_type = d.assoc_key_type;
        if (d.kind == lang::RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
          const auto hi = EvalStaticI64(*d.msb, eval_sidx);
          const auto lo = EvalStaticI64(*d.lsb, eval_sidx);
          if (hi.has_value() && lo.has_value()) {
            rd.left = static_cast<int32_t>(*hi);
            rd.right = static_cast<int32_t>(*lo);
            const uint64_t diff = (*hi >= *lo)
                                      ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                      : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
            rd.count = (diff >= std::numeric_limits<uint32_t>::max())
                           ? std::numeric_limits<uint32_t>::max()
                           : static_cast<uint32_t>(diff + 1u);
          }
        } else if (d.kind == lang::RangeDim::Kind::kSize && d.msb != nullptr) {
          if (const auto sz = EvalStaticI64(*d.msb, eval_sidx); sz.has_value()) {
            rd.left = 0;
            rd.right = static_cast<int32_t>(std::max<int64_t>(0, *sz - 1));
            rd.count = static_cast<uint32_t>(std::max<int64_t>(0, *sz));
          }
        }
        udims.push_back(std::move(rd));
      }
      if (f.type->kind == lang::BaseTypeKind::kVoid) {
        lang::ResolvedType vt;
        vt.kind = lang::BaseTypeKind::kVoid;
        vt.width = 0;
        vt.is_packed = false;
        vt.four_state = false;
        ftypes.push_back(std::move(vt));
        field_udims.push_back(std::move(udims));
        continue;
      }
      lang::ResolvedType ft = ResolveDataTypeFull(*f.type, sidx);
      for (const lang::ResolvedUnpackedDim& td_ud : ft.unpacked_dims) {
        udims.push_back(td_ud);
      }
      any_4s = any_4s || ft.four_state;
      max_w = std::max(max_w, ft.width);
      sum_w += ft.width;
      ftypes.push_back(std::move(ft));
      field_udims.push_back(std::move(udims));
    }
    if (dt.kind == lang::BaseTypeKind::kStructPacked) {
      uint32_t cursor = sum_w;
      for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
        cursor -= ftypes[i].width;
        rt.struct_fields.push_back(lang::ResolvedStructField{
            .name = dt.struct_fields[i].name,
            .lsb_offset = cursor,
            .width = ftypes[i].width,
            .is_signed = ftypes[i].is_signed,
            .is_packed = ftypes[i].is_packed,
            .four_state = ftypes[i].four_state,
            .is_real = (ftypes[i].kind == lang::BaseTypeKind::kReal),
            .is_shortreal = ftypes[i].is_shortreal,
            .is_string = (ftypes[i].kind == lang::BaseTypeKind::kString),
            .is_union = ftypes[i].is_union,
            .packed_elem_width = ftypes[i].packed_elem_width,
            .packed_dims = ftypes[i].packed_dims,
            .sub_fields = ftypes[i].struct_fields,
            .unpacked_dims = std::move(field_udims[i]),
        });
      }
      rt.width = std::max<uint32_t>(1u, sum_w);
    } else {
      rt.is_union = true;
      rt.is_tagged_union = (dt.kind == lang::BaseTypeKind::kUnionTagged);
      if (rt.is_tagged_union) {
        rt.tag_width = std::max<uint32_t>(1u, Clog2Local(dt.struct_fields.size()));
        rt.tag_lsb = max_w;
      }
      for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
        const bool is_v = (ftypes[i].kind == lang::BaseTypeKind::kVoid);
        rt.struct_fields.push_back(lang::ResolvedStructField{
            .name = dt.struct_fields[i].name,
            .lsb_offset = 0,
            .width = is_v ? 0u : ftypes[i].width,
            .is_signed = ftypes[i].is_signed,
            .is_packed = ftypes[i].is_packed,
            .four_state = ftypes[i].four_state,
            .is_real = (ftypes[i].kind == lang::BaseTypeKind::kReal),
            .is_shortreal = ftypes[i].is_shortreal,
            .is_string = (ftypes[i].kind == lang::BaseTypeKind::kString),
            .is_void = is_v,
            .is_union = ftypes[i].is_union,
            .tag_index = static_cast<uint32_t>(i),
            .packed_elem_width = ftypes[i].packed_elem_width,
            .packed_dims = ftypes[i].packed_dims,
            .sub_fields = ftypes[i].struct_fields,
            .unpacked_dims = std::move(field_udims[i]),
        });
      }
      rt.width = std::max<uint32_t>(1u, rt.is_tagged_union ? (rt.tag_width + max_w) : max_w);
    }
    rt.msb = static_cast<int32_t>(rt.width - 1u);
    rt.lsb = 0;
    rt.four_state = any_4s;
    ApplyPackedDims(rt, dt, sidx);
    return rt;
  }

  return ResolveAstTypeQuick(dt, sidx);
}

Result<ir::IrExprPtr> Lowerer::LowerTaggedExpr(const lang::TaggedExpr& te,
                                               const lang::ResolvedType* type_hint,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc) {
  const lang::ResolvedType* tu =
      (type_hint != nullptr && type_hint->is_tagged_union) ? type_hint : nullptr;
  if (tu == nullptr) {
    // Fallback: locate a tagged union typedef in scope containing `te.member`.
    auto search_map = [&](const std::unordered_map<std::string, lang::ResolvedType>& m) {
      for (const auto& [tname, rt] : m) {
        (void)tname;
        if (!rt.is_tagged_union) {
          continue;
        }
        for (const lang::ResolvedStructField& f : rt.struct_fields) {
          if (f.name == te.member) {
            return &rt;
          }
        }
      }
      return static_cast<const lang::ResolvedType*>(nullptr);
    };
    tu = search_map(block_typedefs_);
    if (tu == nullptr && sidx.has_value() && scopes_[*sidx].elab != nullptr) {
      tu = search_map(scopes_[*sidx].elab->Typedefs());
      if (tu == nullptr) {
        if (const lang::UnitScopeTables* us = scopes_[*sidx].elab->UnitScope(); us != nullptr) {
          tu = search_map(us->typedefs);
        }
      }
    }
  }
  if (tu == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("cannot resolve tagged union type for 'tagged {}'", te.member), loc));
  }

  const lang::ResolvedStructField* member = nullptr;
  for (const lang::ResolvedStructField& f : tu->struct_fields) {
    if (f.name == te.member) {
      member = &f;
      break;
    }
  }
  if (member == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("tagged union has no member named '{}'", te.member), loc));
  }

  ir::IrExprPtr tag_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::FromU64(tu->tag_width, member->tag_index, false)},
      .loc = loc,
  });
  if (tu->tag_lsb == 0u) {
    return tag_e;
  }

  ir::IrExprPtr payload_e;
  if (member->is_void || te.value == nullptr) {
    payload_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::Zero(tu->tag_lsb, false)},
        .loc = loc,
    });
  } else {
    lang::ResolvedType m_hint = FieldToResolvedType(*member);
    SVPP_ASSIGN_OR_RETURN(
        ir::IrExprPtr raw_val,
        LowerExpr(*te.value, sidx, fb, member->sub_fields.empty() ? nullptr : &m_hint, pkg_ctx));
    payload_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node =
            ir::CastIrExpr{
                .target_width = tu->tag_lsb, .target_signed = false, .operand = std::move(raw_val)},
        .loc = loc,
    });
  }

  ir::ConcatIrExpr cat;
  cat.parts.push_back(std::move(tag_e));
  cat.parts.push_back(std::move(payload_e));
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
}

Status Lowerer::CheckNotConstRefWrite(const lang::Expr& expr, const LocalFrameBuilder* fb,
                                      SourceLoc loc) const {
  if (fb == nullptr || fb->const_ref_names.empty()) {
    return OkStatus();
  }
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
    for (const lang::ExprPtr& el : cat->elements) {
      SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*el, fb, loc));
    }
    return OkStatus();
  }
  if (const auto* se = std::get_if<lang::StreamExpr>(&expr.node); se != nullptr) {
    for (const lang::ExprPtr& el : se->elements) {
      SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*el, fb, loc));
    }
    return OkStatus();
  }
  if (const auto root = RootIdentName(expr); root.has_value()) {
    if (fb->const_ref_names.contains(std::string(*root))) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("cannot modify 'const ref' argument '{}'", *root), loc));
    }
  }
  return OkStatus();
}

Status Lowerer::LowerOrderedCallArgs(uint32_t sub_id, const std::vector<lang::ExprPtr>& ast_args,
                                     const std::vector<std::string>& arg_names,
                                     std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                     const std::string& pkg_ctx, SourceLoc loc,
                                     std::vector<ir::IrExprPtr>& out_args,
                                     std::vector<std::optional<ir::IrLvalue>>& out_lvals) {
  const ir::SimSubprogram& callee_sub = design_.subprograms[sub_id];
  const lang::SubprogramDecl* sub_decl = nullptr;
  for (const PendingSubprogram& ps : pending_subprograms_) {
    if (ps.id == sub_id) {
      sub_decl = ps.decl;
      break;
    }
  }

  const size_t n_formal = callee_sub.args.size();
  const size_t total = std::max(n_formal, ast_args.size());
  std::vector<const lang::Expr*> ordered(total, nullptr);

  size_t pos_idx = 0;
  for (size_t i = 0; i < ast_args.size(); ++i) {
    const std::string& aname = (i < arg_names.size()) ? arg_names[i] : std::string{};
    if (!aname.empty()) {
      bool matched = false;
      for (size_t fi = 0; fi < n_formal; ++fi) {
        if (callee_sub.args[fi].name == aname) {
          ordered[fi] = ast_args[i].get();
          matched = true;
          break;
        }
      }
      if (!matched) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("unknown named argument '.{}' in call to '{}'", aname,
                                    callee_sub.full_path),
                        loc));
      }
    } else {
      if (pos_idx < ordered.size()) {
        ordered[pos_idx++] = ast_args[i].get();
      }
    }
  }

  // Trim trailing null slots beyond the last supplied argument (default values live in callee
  // locals unless an explicit default expr exists and an earlier slot was skipped).
  size_t emit_count = ast_args.size();
  for (size_t i = 0; i < ordered.size(); ++i) {
    if (ordered[i] != nullptr) {
      emit_count = std::max(emit_count, i + 1u);
    }
  }
  emit_count = std::min(emit_count, ordered.size());

  for (size_t i = 0; i < emit_count; ++i) {
    const lang::Expr* aexpr = ordered[i];
    if (aexpr == nullptr && sub_decl != nullptr && i < sub_decl->args.size() &&
        sub_decl->args[i].default_value != nullptr) {
      aexpr = sub_decl->args[i].default_value.get();
    }
    if (aexpr == nullptr) {
      out_args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(
                                    i < n_formal ? callee_sub.args[i].width : 32u,
                                    i < n_formal ? callee_sub.args[i].is_signed : true)},
          .loc = loc,
      }));
      out_lvals.emplace_back(std::nullopt);
      continue;
    }

    const bool is_ref = (i < n_formal && callee_sub.args[i].dir == ir::ArgDir::kRef);
    const bool is_const_ref = (is_ref && callee_sub.args[i].is_const);
    // Whole fixed-size unpacked array passed to a `ref` / `const ref` parameter!
    if (is_ref && sidx.has_value()) {
      if (const auto* aid_expr = std::get_if<lang::IdentExpr>(&aexpr->node);
          aid_expr != nullptr && aid_expr->package_scope.empty() && aid_expr->scope_chain.empty()) {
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

    const lang::ResolvedType* arg_hint = LookupSubprogramArgType(sub_id, i);
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*aexpr, sidx, fb, arg_hint, pkg_ctx));
    out_args.push_back(std::move(ae));
    if (i < n_formal && callee_sub.args[i].dir != ir::ArgDir::kInput) {
      if (is_const_ref) {
        if (auto lv = LowerLvalue(*aexpr, sidx, fb, /*allow_const_ref=*/true); lv.has_value()) {
          out_lvals.emplace_back(std::move(*lv));
        } else {
          out_lvals.emplace_back(std::nullopt);
        }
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

ir::IrExprPtr Lowerer::LowerClassConstArrayToCollection(const ClassConstArrayParam& arr,
                                                        SourceLoc loc) const {
  ir::CollectionLitIrExpr clit;
  clit.kind = ir::HvlKind::kDynArray;
  const bool is_str = (arr.elem_type.kind == lang::BaseTypeKind::kString) ||
                      (arr.elem_type.width == 0u && !arr.elems.empty() &&
                       std::holds_alternative<std::string>(arr.elems[0]));
  if (is_str) {
    clit.elem_width = 64u;
    clit.elem_is_string = true;
  } else if (arr.elem_type.kind == lang::BaseTypeKind::kReal) {
    clit.elem_width = 64u;
  } else if (arr.elem_type.width > 0u) {
    clit.elem_width = arr.elem_type.width;
    clit.elem_signed = arr.elem_type.is_signed;
  } else if (!arr.elems.empty()) {
    if (const auto* lv = std::get_if<Logic4>(&arr.elems[0])) {
      clit.elem_width = lv->Width();
      clit.elem_signed = lv->IsSigned();
    } else if (std::holds_alternative<double>(arr.elems[0])) {
      clit.elem_width = 64u;
    }
  }
  clit.elems.reserve(arr.elems.size());
  for (const lang::ConstValue& el : arr.elems) {
    if (const auto* lv = std::get_if<Logic4>(&el))
      clit.elems.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc}));
    else if (const auto* sv = std::get_if<std::string>(&el))
      clit.elems.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc}));
    else if (const auto* rv = std::get_if<double>(&el))
      clit.elems.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc}));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(clit), .loc = loc});
}

std::vector<Logic4> Lowerer::LookupConstraintConstArray(const lang::IdentExpr& aid,
                                                        std::optional<size_t> sidx,
                                                        const LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx) const {
  std::vector<Logic4> out;
  auto push_cvs = [&](const std::vector<lang::ConstValue>& cvs) {
    for (const auto& cv : cvs) {
      if (const auto* lv = std::get_if<Logic4>(&cv))
        out.push_back(*lv);
    }
  };
  auto push_agg = [&](const lang::AggregateConstValue* agg) -> bool {
    if (agg == nullptr)
      return false;
    const auto* arr = agg->AsArray();
    if (arr == nullptr)
      return false;
    for (const auto& el : arr->elements) {
      if (const Logic4* lv = el.AsLogic())
        out.push_back(*lv);
    }
    return !out.empty();
  };
  bool non_array_shadow = false;
  auto probe_pkg_agg = [&](const std::string& p) -> bool {
    if (p == "$unit") {
      if (elab_.unit_scope != nullptr) {
        if (const auto it = elab_.unit_scope->aggregate_params.find(aid.name);
            it != elab_.unit_scope->aggregate_params.end())
          return push_agg(it->second.get());
        if (const auto it = elab_.unit_scope->array_params.find(aid.name);
            it != elab_.unit_scope->array_params.end())
          return push_cvs(it->second), !out.empty();
      }
      return false;
    }
    if (const auto pit = elab_.package_aggregate_params.find(p);
        pit != elab_.package_aggregate_params.end()) {
      if (const auto ait = pit->second.find(aid.name); ait != pit->second.end()) {
        if (push_agg(ait->second.get()))
          return true;
        non_array_shadow = true;
        return true;
      }
    }
    if (const auto pit = elab_.package_params.find(p);
        pit != elab_.package_params.end() && pit->second.contains(aid.name)) {
      non_array_shadow = true;
      return true;
    }
    if (const auto eit = elab_.package_enums.find(p);
        eit != elab_.package_enums.end() && eit->second.contains(aid.name)) {
      non_array_shadow = true;
      return true;
    }
    if (const auto sit = pkg_signals_.find(p);
        sit != pkg_signals_.end() && sit->second.contains(aid.name)) {
      non_array_shadow = true;
      return true;
    }
    return false;
  };
  const bool unqualified = aid.package_scope.empty() && aid.scope_chain.empty();
  if (unqualified) {
    if (fb != nullptr) {
      if (const auto it = fb->local_array_params.find(aid.name);
          it != fb->local_array_params.end()) {
        return push_cvs(it->second.elems), out;
      }
      if (fb->slot_by_name.contains(aid.name) || fb->static_signals.contains(aid.name) ||
          fb->static_arrays.contains(aid.name) || fb->local_val_params.contains(aid.name) ||
          fb->local_real_params.contains(aid.name) || fb->local_str_params.contains(aid.name)) {
        return out;
      }
    }
    std::unordered_set<std::string> visited;
    if (ForEachLocalImportPkg(
            aid.name,
            [&](const std::string& p) {
              return VisitPackageGraph(elab_, p, aid.name, visited, 0u, false, probe_pkg_agg);
            },
            fb)) {
      return non_array_shadow ? std::vector<Logic4>{} : out;
    }
  }
  if (const auto* ca = LookupClassConstArrayParam(aid, sidx, fb)) {
    return push_cvs(ca->elems), out;
  }
  if (unqualified && current_class_.IsValid()) {
    ClassId walk = current_class_;
    for (uint32_t d = 0u; d < 32u && walk.IsValid() && walk.Index() < design_.classes.size(); ++d) {
      if (walk.Index() < class_param_envs_.size()) {
        const ClassParamEnv& penv = class_param_envs_[walk.Index()];
        if (penv.val_params.contains(aid.name) || penv.real_params.contains(aid.name) ||
            penv.str_params.contains(aid.name))
          return out;
      }
      const ir::SimClassDef& cls = design_.classes[walk.Index()];
      if (cls.field_index.contains(aid.name) || cls.static_fields.contains(aid.name))
        return out;
      walk = cls.base_class;
    }
  }
  if (unqualified && sidx.has_value()) {
    if (active_gen_ctx_ != nullptr) {
      if (const auto it = active_gen_ctx_->aggregate_params.find(aid.name);
          it != active_gen_ctx_->aggregate_params.end())
        return push_agg(it->second.get()), out;
      if (const auto it = active_gen_ctx_->array_params.find(aid.name);
          it != active_gen_ctx_->array_params.end())
        return push_cvs(it->second), out;
      if (active_gen_ctx_->params.contains(aid.name))
        return out;
    }
    if (LookupScopeSignal(*sidx, aid.name).has_value() ||
        LookupScopeArray(*sidx, aid.name).has_value() ||
        scopes_[*sidx].inout_aliases.contains(aid.name)) {
      return out;
    }
    if (scopes_[*sidx].elab != nullptr) {
      const auto& sb = scopes_[*sidx].elab->Body();
      if (const auto it = sb.aggregate_params.find(aid.name); it != sb.aggregate_params.end())
        return push_agg(it->second.get()), out;
      if (const auto it = sb.array_params.find(aid.name); it != sb.array_params.end())
        return push_cvs(it->second), out;
      if (sb.params.contains(aid.name) || sb.enum_constants.contains(aid.name))
        return out;
    }
  }
  const std::string eff_pkg = !aid.package_scope.empty() ? aid.package_scope : pkg_ctx;
  if (!eff_pkg.empty()) {
    std::unordered_set<std::string> visited;
    if (VisitPackageGraph(elab_, eff_pkg, aid.name, visited, 0u, aid.package_scope.empty(),
                          probe_pkg_agg)) {
      return non_array_shadow ? std::vector<Logic4>{} : out;
    }
  }
  if (unqualified) {
    (void)probe_pkg_agg("$unit");
    if (out.empty()) {
      std::unordered_set<std::string> visited;
      (void)ForEachImportPkg(&elab_.unit_imports, aid.name, [&](const std::string& p) {
        return VisitPackageGraph(elab_, p, aid.name, visited, 0u, false, probe_pkg_agg);
      });
      if (non_array_shadow)
        return {};
    }
  }
  return out;
}

}  // namespace svpp::frontend::detail
