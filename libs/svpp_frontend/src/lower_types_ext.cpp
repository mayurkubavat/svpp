/**
 * @file lower_types_ext.cpp
 * @brief Extended type resolution, tagged-union constructors, `const ref` checks, and ordered
 * call-argument binding.
 */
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
  return (n <= 1u) ? 0u : static_cast<uint32_t>(std::bit_width(n - 1u));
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
  rt.packed_elem_signed_mask = f.packed_elem_signed_mask;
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
      NormalizeUnpackedStructLayout(resolved);
      return resolved;
    };
    const auto lookup_pkg_typedef =
        [&](const std::string& pkg_name) -> std::optional<lang::ResolvedType> {
      if (const auto ptit = elab_.package_typedefs.find(pkg_name);
          ptit != elab_.package_typedefs.end())
        if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end())
          return tit->second;
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(pkg_name);
          pit != pkg_typedef_asts_by_pkg_.end())
        if (const auto tdit = pit->second.find(dt.type_name);
            tdit != pit->second.end() && tdit->second != nullptr &&
            (tdit->second->type.kind != lang::BaseTypeKind::kNamed ||
             tdit->second->type.type_name != dt.type_name))
          return ResolveDataTypeFull(tdit->second->type, sidx);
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
        if (auto enc_rt = LookupEnclosingClassType(current_class_, dt.type_name);
            enc_rt.has_value()) {
          return finalize(std::move(*enc_rt));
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
      } else if (!sidx.has_value()) {
        if (current_class_.IsValid() && current_class_.Index() < class_owner_inst_by_id_.size()) {
          if (const lang::ElaboratedInstance* owner =
                  class_owner_inst_by_id_[current_class_.Index()];
              owner != nullptr) {
            if (const auto* td = owner->FindTypedef(dt.type_name); td != nullptr) {
              return finalize(*td);
            }
          }
        }
        if (elab_.unit_scope != nullptr) {
          if (const auto tit = elab_.unit_scope->typedefs.find(dt.type_name);
              tit != elab_.unit_scope->typedefs.end()) {
            return finalize(tit->second);
          }
        }
      }
      if (const auto ait = all_package_typedefs_.find(dt.type_name);
          ait != all_package_typedefs_.end()) {
        return finalize(*ait->second);
      }
      if (const auto tdit = pkg_typedef_ast_by_name_.find(dt.type_name);
          tdit != pkg_typedef_ast_by_name_.end() && tdit->second != nullptr &&
          (tdit->second->type.kind != lang::BaseTypeKind::kNamed ||
           tdit->second->type.type_name != dt.type_name)) {
        return finalize(ResolveDataTypeFull(tdit->second->type, sidx));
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
    auto make_sf = [&](size_t i, uint32_t lsb_off, bool is_v, uint32_t tag_i) {
      return lang::ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = lsb_off,
          .width = is_v ? 0u : ftypes[i].width,
          .is_signed = ftypes[i].is_signed,
          .is_packed = ftypes[i].is_packed,
          .four_state = ftypes[i].four_state,
          .is_real = (ftypes[i].kind == lang::BaseTypeKind::kReal),
          .is_shortreal = ftypes[i].is_shortreal,
          .is_string = (ftypes[i].kind == lang::BaseTypeKind::kString),
          .is_void = is_v,
          .is_union = ftypes[i].is_union,
          .tag_index = tag_i,
          .packed_elem_width = ftypes[i].packed_elem_width,
          .packed_elem_signed_mask = ftypes[i].packed_elem_signed_mask,
          .packed_dims = ftypes[i].packed_dims,
          .sub_fields = ftypes[i].struct_fields,
          .unpacked_dims = std::move(field_udims[i]),
      };
    };
    if (dt.kind == lang::BaseTypeKind::kStructPacked) {
      uint32_t cursor = sum_w;
      for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
        cursor -= ftypes[i].width;
        rt.struct_fields.push_back(make_sf(i, cursor, false, 0u));
      }
      rt.width = std::max<uint32_t>(1u, sum_w);
    } else {
      rt.is_union = true;
      rt.is_tagged_union = (dt.kind == lang::BaseTypeKind::kUnionTagged);
      if (rt.is_tagged_union) {
        rt.tag_width = std::max<uint32_t>(1u, Clog2Local(dt.struct_fields.size()));
        rt.tag_lsb = max_w;
      }
      for (size_t i = 0; i < dt.struct_fields.size(); ++i)
        rt.struct_fields.push_back(
            make_sf(i, 0u, ftypes[i].kind == lang::BaseTypeKind::kVoid, static_cast<uint32_t>(i)));
      rt.width = std::max<uint32_t>(1u, rt.is_tagged_union ? (rt.tag_width + max_w) : max_w);
    }
    rt.msb = static_cast<int32_t>(rt.width - 1u);
    rt.lsb = 0;
    rt.four_state = any_4s;
    ApplyPackedDims(rt, dt, sidx);
    NormalizeUnpackedStructLayout(rt);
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

Status Lowerer::LowerOrderedCallArgs(uint32_t sub_id, const std::vector<lang::ExprPtr>& ast_args,
                                     const std::vector<std::string>& arg_names,
                                     std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                     const std::string& pkg_ctx, SourceLoc loc,
                                     std::vector<ir::IrExprPtr>& out_args,
                                     std::vector<std::optional<ir::IrLvalue>>& out_lvals) {
  const ir::SimSubprogram& callee_sub = design_.subprograms[sub_id];
  const PendingSubprogram* callee_ps = nullptr;
  for (const PendingSubprogram& ps : pending_subprograms_) {
    if (ps.id == sub_id) {
      callee_ps = &ps;
      break;
    }
  }
  const lang::SubprogramDecl* sub_decl = (callee_ps != nullptr) ? callee_ps->decl : nullptr;

  const size_t n_formal = callee_sub.args.size();
  const size_t total = std::max(n_formal, ast_args.size());
  std::vector<const lang::Expr*> ordered(total, nullptr);
  std::vector<bool> bound(total, false);

  bool seen_named = false;
  size_t pos_idx = 0;
  for (size_t i = 0; i < ast_args.size(); ++i) {
    const std::string& aname = (i < arg_names.size()) ? arg_names[i] : std::string{};
    if (!aname.empty()) {
      seen_named = true;
      bool matched = false;
      for (size_t fi = 0; fi < n_formal; ++fi) {
        if (callee_sub.args[fi].name == aname) {
          if (bound[fi]) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            fmt::format("duplicate argument binding for '.{}' in call to '{}'",
                                        aname, callee_sub.full_path),
                            loc));
          }
          bound[fi] = true;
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
      if (seen_named) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("positional argument after named argument in call to '{}'",
                                    callee_sub.full_path),
                        loc));
      }
      if (pos_idx < ordered.size()) {
        bound[pos_idx] = true;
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
  if (sub_decl != nullptr) {
    for (size_t i = emit_count; i < std::min(n_formal, sub_decl->args.size()); ++i) {
      if (sub_decl->args[i].default_value != nullptr &&
          callee_sub.args[i].dir == ir::ArgDir::kInput) {
        emit_count = i + 1u;
      } else {
        break;
      }
    }
  }
  emit_count = std::min(emit_count, ordered.size());

  for (size_t i = 0; i < emit_count; ++i) {
    const lang::Expr* aexpr = ordered[i];
    bool is_default = false;
    if (aexpr == nullptr && sub_decl != nullptr && i < sub_decl->args.size() &&
        sub_decl->args[i].default_value != nullptr) {
      aexpr = sub_decl->args[i].default_value.get();
      is_default = true;
    }
    if (aexpr == nullptr) {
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
    // Whole fixed-size unpacked array passed to a `ref` / `const ref` parameter!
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

    const lang::ResolvedType* arg_hint = LookupSubprogramArgType(sub_id, i);
    Result<ir::IrExprPtr> ae_res = (is_default && callee_ps != nullptr)
                                       ? LowerCalleeDefaultArg(*callee_ps, *aexpr, arg_hint)
                                       : LowerExpr(*aexpr, sidx, fb, arg_hint, pkg_ctx);
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, std::move(ae_res));
    out_args.push_back(std::move(ae));
    if (!is_default && i < n_formal && callee_sub.args[i].dir != ir::ArgDir::kInput) {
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

ir::ConstraintExprPtr CrvPureFoldSlice(ir::ConstraintExprPtr base, uint32_t msb, uint32_t lsb,
                                       SourceLoc loc);
ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn);

uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept {
  return std::visit(
      [](const auto& n) -> uint32_t {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>)
          return std::max<uint32_t>(1u, n.value.Width());
        else if constexpr (std::is_same_v<T, ir::CVarRefExpr>)
          return std::max<uint32_t>(1u, n.width);
        else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>)
          return std::max<uint32_t>(1u, n.elem_width);
        else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>)
          return 32u;
        else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          if (n.op == ir::CArrayReduceOp::kSum && n.with_expr &&
              std::visit(
                  [](const auto& w) -> bool {
                    using WT = std::decay_t<decltype(w)>;
                    if constexpr (std::is_same_v<WT, ir::CBinaryExpr>)
                      return w.op >= ir::CBinaryOp::kLogAnd && w.op <= ir::CBinaryOp::kGe;
                    else if constexpr (std::is_same_v<WT, ir::CUnaryExpr>)
                      return w.op >= ir::CUnaryOp::kLogNot;
                    else if constexpr (std::is_same_v<WT, ir::CInsideExpr>)
                      return true;
                    else if constexpr (std::is_same_v<WT, ir::CSysFuncExpr>)
                      return w.kind == ir::CSysFunc::kOneHot || w.kind == ir::CSysFunc::kOneHot0;
                    else
                      return false;
                  },
                  n.with_expr->node))
            return 32u;
          return n.with_expr ? InferConstraintExprWidth(*n.with_expr)
                             : std::max<uint32_t>(1u, n.elem_width);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>)
          return (n.msb >= n.lsb) ? (n.msb - n.lsb + 1u) : 1u;
        else if constexpr (std::is_same_v<T, ir::CCastExpr>)
          return n.target_width > 0u ? n.target_width
                                     : (n.operand ? InferConstraintExprWidth(*n.operand) : 32u);
        else if constexpr (std::is_same_v<T, ir::CUnaryExpr>)
          return (n.op <= ir::CUnaryOp::kBitNot)
                     ? (n.operand ? InferConstraintExprWidth(*n.operand) : 32u)
                     : 1u;
        else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          if (n.op >= ir::CBinaryOp::kLogAnd && n.op <= ir::CBinaryOp::kGe)
            return 1u;
          if (n.op >= ir::CBinaryOp::kShl)
            return n.lhs ? InferConstraintExprWidth(*n.lhs) : 32u;
          return std::max(n.lhs ? InferConstraintExprWidth(*n.lhs) : 1u,
                          n.rhs ? InferConstraintExprWidth(*n.rhs) : 1u);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>)
          return std::max(n.then_expr ? InferConstraintExprWidth(*n.then_expr) : 1u,
                          n.else_expr ? InferConstraintExprWidth(*n.else_expr) : 1u);
        else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          if (n.kind == ir::CSysFunc::kOneHot || n.kind == ir::CSysFunc::kOneHot0)
            return 1u;
          if (n.kind == ir::CSysFunc::kSigned || n.kind == ir::CSysFunc::kUnsigned)
            return n.arg ? InferConstraintExprWidth(*n.arg) : 32u;
          return 32u;
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>)
          return std::max<uint32_t>(1u, n.result_width);
        else
          return 1u;
      },
      ce.node);
}

ir::ConstraintExprPtr CrvPureResolveStructMember(const lang::ResolvedType& rt,
                                                 const std::vector<std::string>& tail,
                                                 ir::ConstraintExprPtr base_val, SourceLoc loc) {
  const auto* sfs = &rt.struct_fields;
  const lang::ResolvedStructField* leaf = nullptr;
  uint32_t acc_lsb = 0u;
  for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
    leaf = nullptr;
    for (const auto& sf : *sfs) {
      if (sf.name == *it) {
        leaf = &sf;
        acc_lsb += sf.lsb_offset;
        sfs = &sf.sub_fields;
        break;
      }
    }
    if (!leaf)
      return nullptr;
  }
  if (!leaf || leaf->width == 0u)
    return nullptr;
  auto sl = CrvPureFoldSlice(std::move(base_val), acc_lsb + leaf->width - 1u, acc_lsb, loc);
  return leaf->is_signed ? CrvPureCastFor(std::move(sl), leaf->width, true) : sl;
}

Result<ir::ConstraintExprPtr> BuildConstraintConcat(const std::vector<ir::ConstraintExprPtr>& elems,
                                                    SourceLoc loc) {
  auto mk = [&](ir::ConstraintExprVariant v) {
    return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{std::move(v), loc});
  };
  if (elems.empty())
    return mk(ir::CConstExpr{Logic4::Zero(1u, false)});
  std::vector<uint32_t> widths;
  widths.reserve(elems.size());
  uint64_t total_w64 = 0u;
  bool all_const = true;
  for (const auto& e : elems) {
    const uint32_t w = std::max<uint32_t>(1u, InferConstraintExprWidth(*e));
    widths.push_back(w);
    total_w64 += w;
    all_const = all_const && std::holds_alternative<ir::CConstExpr>(e->node);
  }
  if (total_w64 == 0u || total_w64 > 4096u)
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "concatenation width out of range in constraint", loc));
  const auto total_w = static_cast<uint32_t>(total_w64);
  if (all_const) {
    Logic4 acc = Logic4::Zero(total_w, false);
    uint32_t shift = 0u;
    for (size_t k = elems.size(); k-- > 0u; shift += widths[k]) {
      const Logic4& cv = std::get<ir::CConstExpr>(elems[k]->node).value;
      for (uint32_t b = 0u; b < widths[k]; ++b)
        acc.SetBit(shift + b, cv.Bit(b));
    }
    return mk(ir::CConstExpr{std::move(acc)});
  }
  if (elems.size() == 1u)
    return mk(ir::CCastExpr{widths[0], false, elems[0]});
  ir::ConstraintExprPtr acc;
  uint32_t shift = 0u;
  for (size_t k = elems.size(); k-- > 0u; shift += widths[k]) {
    auto part = mk(ir::CCastExpr{widths[k], false, elems[k]});
    if (total_w > widths[k])
      part = mk(ir::CCastExpr{total_w, false, std::move(part)});
    if (shift > 0u)
      part = mk(ir::CBinaryExpr{ir::CBinaryOp::kShl, std::move(part),
                                mk(ir::CConstExpr{Logic4::FromU64(32u, shift, false)})});
    acc = acc ? mk(ir::CBinaryExpr{ir::CBinaryOp::kBitOr, std::move(acc), std::move(part)})
              : std::move(part);
  }
  return acc;
}

}  // namespace svpp::frontend::detail
