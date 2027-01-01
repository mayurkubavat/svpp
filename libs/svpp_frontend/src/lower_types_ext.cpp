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

std::string BuildDataTypeQualifiedBase(const lang::DataType& dt);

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
    lang::ResolvedType resolved = ResolveAstTypeQuick(dt, sidx);
    if (resolved.type_name.empty() && !resolved.struct_fields.empty()) {
      resolved.type_name = BuildDataTypeQualifiedBase(dt);
    }
    return resolved;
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

std::optional<std::string_view> RootIdentName(const lang::Expr& expr) noexcept;

std::optional<std::string_view> RootIdentName(const lang::Expr& expr) noexcept {
  for (const lang::Expr* cur = &expr; cur != nullptr;) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node))
      return (id->package_scope.empty() && id->scope_chain.empty())
                 ? std::optional<std::string_view>(id->name)
                 : std::nullopt;
    if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node))
      cur = ix->base.get();
    else if (const auto* sl = std::get_if<lang::SliceExpr>(&cur->node))
      cur = sl->base.get();
    else if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node))
      cur = mem->base.get();
    else
      return std::nullopt;
  }
  return std::nullopt;
}

const lang::DataType* FindVarAstInItems(const std::vector<lang::ModuleItem>& items,
                                        std::string_view name);
std::string_view GenPrefixOfInst(std::string_view inst_name) noexcept;

const lang::DataType* FindVarAstInItems(const std::vector<lang::ModuleItem>& items,
                                        std::string_view name) {
  for (const lang::ModuleItem& it : items) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd != nullptr) {
      if (vd->name == name) {
        return &vd->type;
      }
    }
  }
  return nullptr;
}

std::string_view GenPrefixOfInst(std::string_view inst_name) noexcept {
  const size_t dot = inst_name.rfind('.');
  return (dot == std::string_view::npos) ? std::string_view{} : inst_name.substr(0u, dot);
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

void Lowerer::BuildPackageTypedefIndices() {
  for (const auto& [pname, ptds] : elab_.package_typedefs) {
    (void)pname;
    for (const auto& [tname, trt] : ptds) {
      all_package_typedefs_.try_emplace(tname, &trt);
    }
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl == nullptr) {
      continue;
    }
    auto& by_pkg = pkg_typedef_asts_by_pkg_[pname];
    auto& imp_idx = pkg_imports_by_pkg_[pname];
    auto& oob_by_cls = pkg_oob_methods_by_class_[pname];
    for (const lang::ModuleItem& pitem : pdecl->items) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node); td != nullptr) {
        if (td->type.kind == lang::BaseTypeKind::kNamed && td->type.package_name.empty() &&
            td->type.scope_segments.empty() && td->type.type_name == td->name &&
            td->type.class_param_args.empty()) {
          continue;
        }
        by_pkg.try_emplace(td->name, td);
        pkg_typedef_ast_by_name_.try_emplace(td->name, td);
        if (!td->unpacked_dims.empty()) {
          pkg_typedef_udims_by_name_.try_emplace(td->name, td);
        }
      } else if (const auto* imp = std::get_if<lang::ImportDecl>(&pitem.node); imp != nullptr) {
        imp_idx.imports.push_back(imp);
      } else if (const auto* exp = std::get_if<lang::PackageExportDecl>(&pitem.node);
                 exp != nullptr) {
        imp_idx.exports.push_back(exp);
      } else if (const auto* sub = std::get_if<lang::SubprogramDecl>(&pitem.node); sub != nullptr) {
        if (const size_t sep = sub->name.find("::"); sep != std::string::npos) {
          oob_by_cls[sub->name.substr(0u, sep)].push_back(sub);
        }
      }
    }
  }
  auto& unit_tds = pkg_typedef_asts_by_pkg_["$unit"];
  for (const lang::ModuleItem& uitem : unit_items_) {
    if (const auto* td = std::get_if<lang::TypedefDecl>(&uitem.node); td != nullptr) {
      if (td->type.kind == lang::BaseTypeKind::kNamed && td->type.package_name.empty() &&
          td->type.scope_segments.empty() && td->type.type_name == td->name &&
          td->type.class_param_args.empty()) {
        continue;
      }
      unit_tds.try_emplace(td->name, td);
      pkg_typedef_ast_by_name_.try_emplace(td->name, td);
      if (!td->unpacked_dims.empty()) {
        pkg_typedef_udims_by_name_.try_emplace(td->name, td);
      }
    }
  }
}

std::optional<lang::ResolvedType> Lowerer::InferLhsStructTypeOwned(
    const lang::Expr& lhs, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  auto make_field_rt = [](const lang::ResolvedStructField& lf, uint32_t w) {
    lang::ResolvedType rt;
    rt.kind = lf.is_union ? lang::BaseTypeKind::kUnionPacked
                          : (!lf.sub_fields.empty() ? lang::BaseTypeKind::kStructPacked
                                                    : lang::BaseTypeKind::kLogic);
    rt.width = w;
    rt.is_signed = lf.is_signed;
    rt.is_packed = lf.is_packed;
    rt.four_state = lf.four_state;
    rt.is_union = lf.is_union;
    rt.packed_elem_width = lf.packed_elem_width;
    rt.packed_dims = lf.packed_dims;
    rt.struct_fields = lf.sub_fields;
    return rt;
  };
  if (const auto chain = TryResolveStructMemberChain(lhs, sidx, fb);
      chain.has_value() && chain->leaf_field != nullptr &&
      chain->leaf_field->unpacked_dims.empty() &&
      (!chain->leaf_field->sub_fields.empty() ||
       (chain->leaf_field->is_packed && !chain->leaf_field->packed_dims.empty()))) {
    return make_field_rt(*chain->leaf_field, chain->leaf_field->width);
  }
  if (std::holds_alternative<lang::IndexExpr>(lhs.node)) {
    size_t depth = 0u;
    const lang::Expr* base = &lhs;
    while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
      ++depth;
      base = inner->base.get();
    }
    if (const auto chain = TryResolveStructMemberChain(*base, sidx, fb);
        chain.has_value() && chain->leaf_field != nullptr) {
      const lang::ResolvedStructField& lf = *chain->leaf_field;
      const size_t urank = lf.unpacked_dims.size();
      const size_t prank = lf.packed_dims.size();
      if (depth > urank + prank || (urank > 0u && lf.packed_elem_width == 0u)) {
        return std::nullopt;
      }
      const uint32_t packed_root_w = (urank > 0u) ? lf.packed_elem_width : lf.width;
      lang::ResolvedType rt = make_field_rt(lf, packed_root_w);
      if (depth < urank) {
        rt.unpacked_dims.assign(lf.unpacked_dims.begin() + static_cast<std::ptrdiff_t>(depth),
                                lf.unpacked_dims.end());
      } else if (depth > urank) {
        rt.unpacked_dims.clear();
        const size_t peel = depth - urank;
        for (size_t i = 0u; i < peel; ++i) {
          const auto [hi, lo] = rt.packed_dims.front();
          const auto span = static_cast<uint32_t>(
              std::llabs(static_cast<int64_t>(hi) - static_cast<int64_t>(lo)) + 1);
          rt.packed_dims.erase(rt.packed_dims.begin());
          if (span > 0u) {
            rt.width /= span;
          }
        }
      }
      rt.packed_elem_width = 0u;
      if (!rt.packed_dims.empty()) {
        const auto [nhi, nlo] = rt.packed_dims.front();
        const auto nspan = static_cast<uint32_t>(
            std::llabs(static_cast<int64_t>(nhi) - static_cast<int64_t>(nlo)) + 1);
        rt.packed_elem_width = (nspan > 0u) ? (rt.width / nspan) : 0u;
      }
      if (!rt.struct_fields.empty() || (rt.is_packed && !rt.packed_dims.empty())) {
        return rt;
      }
      return std::nullopt;
    }
    if (const lang::ResolvedType* base_rt = InferBaseStructType(lhs, sidx, fb);
        base_rt != nullptr && !base_rt->struct_fields.empty()) {
      const size_t urank = ComputeExprUnpackedRank(*base, sidx, fb);
      if (depth > urank + base_rt->packed_dims.size()) {
        return std::nullopt;
      }
      if (depth < urank) {
        return BuildPartialUnpackedStructType(*base, *base_rt, depth, urank, sidx, fb);
      }
      if (depth == urank) {
        lang::ResolvedType elem_rt = *base_rt;
        elem_rt.unpacked_dims.clear();
        return elem_rt;
      }
      if (base_rt->packed_dims.empty()) {
        return std::nullopt;
      }
      lang::ResolvedType elem_rt = *base_rt;
      elem_rt.unpacked_dims.clear();
      const size_t peel = depth - urank;
      for (size_t i = 0u; i < peel; ++i) {
        const auto [hi, lo] = elem_rt.packed_dims.front();
        const auto span = static_cast<uint32_t>(
            std::llabs(static_cast<int64_t>(hi) - static_cast<int64_t>(lo)) + 1);
        elem_rt.packed_dims.erase(elem_rt.packed_dims.begin());
        if (span > 0u) {
          elem_rt.width /= span;
        }
      }
      elem_rt.packed_elem_width = 0u;
      if (!elem_rt.packed_dims.empty()) {
        const auto [nhi, nlo] = elem_rt.packed_dims.front();
        const auto nspan = static_cast<uint32_t>(
            std::llabs(static_cast<int64_t>(nhi) - static_cast<int64_t>(nlo)) + 1);
        elem_rt.packed_elem_width = (nspan > 0u) ? (elem_rt.width / nspan) : 0u;
      }
      return elem_rt;
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
