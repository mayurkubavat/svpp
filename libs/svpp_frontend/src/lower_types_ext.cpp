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
#include <cmath>
#include <cstdlib>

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
  rt.msb = static_cast<int32_t>(rt.width - 1u);
  rt.lsb = 0;
  rt.is_signed = f.is_signed;
  rt.four_state = f.four_state;
  rt.packed_elem_width = f.packed_elem_width;
  rt.struct_fields = f.sub_fields;
  return rt;
}

}  // namespace

lang::ResolvedType Lowerer::ResolveDataTypeFull(const lang::DataType& dt,
                                                std::optional<size_t> sidx) const {
  if (dt.kind == lang::BaseTypeKind::kNamed) {
    if (const auto bit = block_typedefs_.find(dt.type_name); bit != block_typedefs_.end()) {
      return bit->second;
    }
    if (dt.package_name.empty() && current_class_.IsValid()) {
      ClassId walk = current_class_;
      for (uint32_t guard = 0; guard < 32u && walk.IsValid(); ++guard) {
        if (walk.Index() < class_param_envs_.size()) {
          const ClassParamEnv& penv = class_param_envs_[walk.Index()];
          if (const auto tpit = penv.type_params.find(dt.type_name);
              tpit != penv.type_params.end()) {
            return tpit->second;
          }
          if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
            return tdit->second;
          }
        }
        walk = design_.classes[walk.Index()].base_class;
      }
    }
    const auto lookup_pkg_typedef =
        [&](const std::string& pkg_name) -> std::optional<lang::ResolvedType> {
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
    if (!dt.package_name.empty()) {
      if (auto found = lookup_pkg_typedef(dt.package_name); found.has_value()) {
        return std::move(*found);
      }
    } else {
      if (!current_pkg_ctx_.empty()) {
        if (auto found = lookup_pkg_typedef(current_pkg_ctx_); found.has_value()) {
          return std::move(*found);
        }
      }
      for (const auto& [pname, _] : elab_.packages) {
        if (pname == current_pkg_ctx_) {
          continue;
        }
        if (auto found = lookup_pkg_typedef(pname); found.has_value()) {
          return std::move(*found);
        }
      }
    }
  }

  if (dt.kind == lang::BaseTypeKind::kStructPacked || dt.kind == lang::BaseTypeKind::kUnionPacked ||
      dt.kind == lang::BaseTypeKind::kUnionTagged) {
    lang::ResolvedType rt;
    rt.kind = dt.kind;
    rt.is_signed = dt.is_signed;
    std::vector<lang::ResolvedType> ftypes;
    ftypes.reserve(dt.struct_fields.size());
    bool any_4s = false;
    uint32_t max_w = 0;
    uint32_t sum_w = 0;
    for (const lang::StructFieldDecl& f : dt.struct_fields) {
      if (f.type->kind == lang::BaseTypeKind::kVoid) {
        lang::ResolvedType vt;
        vt.kind = lang::BaseTypeKind::kVoid;
        vt.width = 0;
        vt.four_state = false;
        ftypes.push_back(std::move(vt));
        continue;
      }
      lang::ResolvedType ft = ResolveDataTypeFull(*f.type, sidx);
      any_4s = any_4s || ft.four_state;
      max_w = std::max(max_w, ft.width);
      sum_w += ft.width;
      ftypes.push_back(std::move(ft));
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
            .four_state = ftypes[i].four_state,
            .is_real = (ftypes[i].kind == lang::BaseTypeKind::kReal),
            .is_shortreal = ftypes[i].is_shortreal,
            .is_string = (ftypes[i].kind == lang::BaseTypeKind::kString),
            .packed_elem_width = ftypes[i].packed_elem_width,
            .sub_fields = ftypes[i].struct_fields,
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
            .four_state = ftypes[i].four_state,
            .is_real = (ftypes[i].kind == lang::BaseTypeKind::kReal),
            .is_shortreal = ftypes[i].is_shortreal,
            .is_string = (ftypes[i].kind == lang::BaseTypeKind::kString),
            .is_void = is_v,
            .tag_index = static_cast<uint32_t>(i),
            .packed_elem_width = ftypes[i].packed_elem_width,
            .sub_fields = ftypes[i].struct_fields,
        });
      }
      rt.width = std::max<uint32_t>(1u, rt.is_tagged_union ? (rt.tag_width + max_w) : max_w);
    }
    rt.msb = static_cast<int32_t>(rt.width - 1u);
    rt.lsb = 0;
    rt.four_state = any_4s;
    return rt;
  }

  lang::ResolvedType rt = ResolveAstTypeQuick(dt, sidx);
  // Handle multi-dimensional packed dimensions (`logic [3:0][7:0]`).
  if (dt.packed_dims.size() >= 2u) {
    uint32_t mult = (dt.kind == lang::BaseTypeKind::kLogic || dt.kind == lang::BaseTypeKind::kBit)
                        ? 1u
                        : rt.width;
    uint32_t first_span = 1u;
    for (size_t i = 0; i < dt.packed_dims.size(); ++i) {
      const lang::RangeDim& d = dt.packed_dims[i];
      uint32_t span = 1u;
      if (d.kind == lang::RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        const auto hi = EvalStaticI64(*d.msb, sidx.value_or(0));
        const auto lo = EvalStaticI64(*d.lsb, sidx.value_or(0));
        if (hi.has_value() && lo.has_value()) {
          span = static_cast<uint32_t>(std::abs(*hi - *lo) + 1);
        }
      } else if (d.kind == lang::RangeDim::Kind::kSize && d.msb != nullptr) {
        if (const auto sz = EvalStaticI64(*d.msb, sidx.value_or(0)); sz.has_value()) {
          span = static_cast<uint32_t>(std::max<int64_t>(1, *sz));
        }
      }
      if (i == 0) {
        first_span = span;
      }
      mult *= span;
    }
    rt.width = std::max<uint32_t>(1u, mult);
    rt.msb = static_cast<int32_t>(rt.width - 1u);
    rt.lsb = 0;
    if (first_span > 0u) {
      rt.packed_elem_width = rt.width / first_span;
    }
  }
  return rt;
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
    if (tu == nullptr && sidx.has_value()) {
      tu = search_map(scopes_[*sidx].elab->typedefs);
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

Result<ir::IrExprPtr> Lowerer::LowerMatchesExpr(const lang::MatchesExpr& me,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  if (me.expr == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "'matches' expression missing target operand", loc));
  }
  const lang::ResolvedType* tu = InferBaseStructType(*me.expr, sidx, fb);
  if (tu == nullptr || !tu->is_tagged_union) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "'matches' operand must be a tagged union variable", loc));
  }
  const lang::ResolvedStructField* member = nullptr;
  for (const lang::ResolvedStructField& f : tu->struct_fields) {
    if (f.name == me.member) {
      member = &f;
      break;
    }
  }
  if (member == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("tagged union has no member named '{}'", std::string_view(me.member)), loc));
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_e, LowerExpr(*me.expr, sidx, fb, nullptr, pkg_ctx));
  ir::IrExprPtr tag_slice = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::SliceIrExpr{.base = std::move(base_e),
                              .lsb_expr = MakeConstU32(tu->tag_lsb, loc),
                              .width = tu->tag_width,
                              .result_signed = false,
                              .base_lsb = 0,
                              .base_descending = true,
                              .raw_zero_based = true},
      .loc = loc,
  });
  ir::IrExprPtr tag_cmp = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node =
          ir::BinaryIrExpr{
              .op = ir::IrBinaryOp::kEq,
              .lhs = std::move(tag_slice),
              .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ConstExpr{.value = Logic4::FromU64(tu->tag_width, member->tag_index,
                                                                 false)},
                  .loc = loc,
              }),
          },
      .loc = loc,
  });

  if (me.literal_pat != nullptr && !member->is_void && member->width > 0u) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base2, LowerExpr(*me.expr, sidx, fb, nullptr, pkg_ctx));
    ir::IrExprPtr pay_slice = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(base2),
                                .lsb_expr = MakeConstU32(0u, loc),
                                .width = member->width,
                                .result_signed = member->is_signed,
                                .base_lsb = 0,
                                .base_descending = true,
                                .raw_zero_based = true},
        .loc = loc,
    });
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lit_e,
                          LowerExpr(*me.literal_pat, sidx, fb, nullptr, pkg_ctx));
    ir::IrExprPtr pay_cmp = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node =
            ir::BinaryIrExpr{
                .op = ir::IrBinaryOp::kEq, .lhs = std::move(pay_slice), .rhs = std::move(lit_e)},
        .loc = loc,
    });
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kLogAnd,
                                 .lhs = std::move(tag_cmp),
                                 .rhs = std::move(pay_cmp)},
        .loc = loc,
    });
  }
  return tag_cmp;
}

Result<ir::IrStmtPtr> Lowerer::LowerMatchesIfStmt(const lang::IfStmt& node,
                                                  std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                  const std::string& pkg_ctx, SourceLoc loc) {
  // Handle `if (u matches tagged Valid .v)` and `if (u matches tagged Valid .v && guard)`!
  const lang::MatchesExpr* me = std::get_if<lang::MatchesExpr>(&node.cond->node);
  const lang::Expr* extra_guard = nullptr;
  if (me == nullptr) {
    if (const auto* bin = std::get_if<lang::BinaryExpr>(&node.cond->node);
        bin != nullptr && bin->op == lang::BinaryOp::kLogAnd) {
      me = std::get_if<lang::MatchesExpr>(&bin->lhs->node);
      extra_guard = bin->rhs.get();
    }
  }
  if (me == nullptr || me->bind_var.empty() || fb == nullptr || me->expr == nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cond, LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr tb, LowerStmt(*node.then_branch, sidx, fb, pkg_ctx));
    ir::IrStmtPtr eb;
    if (node.else_branch != nullptr) {
      SVPP_ASSIGN_OR_RETURN(eb, LowerStmt(*node.else_branch, sidx, fb, pkg_ctx));
    }
    ir::IrBranchQualifier ir_qual = ir::IrBranchQualifier::kNone;
    if (node.qualifier == lang::CaseQualifier::kUnique) {
      ir_qual = ir::IrBranchQualifier::kUnique;
    } else if (node.qualifier == lang::CaseQualifier::kUnique0) {
      ir_qual = ir::IrBranchQualifier::kUnique0;
    } else if (node.qualifier == lang::CaseQualifier::kPriority) {
      ir_qual = ir::IrBranchQualifier::kPriority;
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::IfIrStmt{.qualifier = ir_qual,
                             .cond = std::move(cond),
                             .cond_text = FormatAstExpr(*node.cond),
                             .then_branch = std::move(tb),
                             .else_branch = std::move(eb)},
        .loc = loc,
    });
  }

  const lang::ResolvedType* tu_ptr = InferBaseStructType(*me->expr, sidx, fb);
  if (tu_ptr == nullptr || !tu_ptr->is_tagged_union) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "'matches' target must be a tagged union", loc));
  }
  const lang::ResolvedType tu_copy = *tu_ptr;
  const lang::ResolvedStructField* member = nullptr;
  for (const lang::ResolvedStructField& f : tu_copy.struct_fields) {
    if (f.name == me->member) {
      member = &f;
      break;
    }
  }
  if (member == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("tagged union has no member named '{}'", std::string_view(me->member)), loc));
  }
  const lang::ResolvedStructField member_copy = *member;

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr tag_cond, LowerMatchesExpr(*me, sidx, fb, pkg_ctx, loc));

  // Bind `.v` or struct pattern `'{.x, .y}` into scoped local slot(s) for `then_branch`
  // (and `extra_guard` if present).
  auto saved_slots = fb->slot_by_name;
  auto saved_types = fb->type_by_name;
  ir::BlockIrStmt then_blk;
  const bool destructure_struct =
      !member_copy.sub_fields.empty() && (me->is_wildcard || !me->extra_bind_vars.empty());
  if (destructure_struct) {
    std::vector<std::string> bvars;
    bvars.push_back(me->bind_var);
    for (const std::string& ev : me->extra_bind_vars) {
      bvars.push_back(ev);
    }
    const size_t nbind = std::min(bvars.size(), member_copy.sub_fields.size());
    for (size_t bi = 0; bi < nbind; ++bi) {
      const lang::ResolvedStructField& sf = member_copy.sub_fields[bi];
      const lang::ResolvedType sf_rt = FieldToResolvedType(sf);
      const uint32_t sf_slot = AddLocalSlot(*fb, bvars[bi], sf_rt, DefaultInitForType(sf_rt));
      const ir::LocalSlotMeta& sf_meta = (*fb->slots)[sf_slot];
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_e, LowerExpr(*me->expr, sidx, fb, nullptr, pkg_ctx));
      ir::IrExprPtr sf_slice = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(base_e),
                                  .lsb_expr = MakeConstU32(sf.lsb_offset, loc),
                                  .width = std::max<uint32_t>(1u, sf.width),
                                  .result_signed = sf.is_signed,
                                  .base_lsb = 0,
                                  .base_descending = true,
                                  .raw_zero_based = true},
          .loc = loc,
      });
      then_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::AssignIrStmt{.non_blocking = false,
                                   .lhs = ir::IrLvalue{.target =
                                                           ir::LocalLval{
                                                               .slot = sf_slot,
                                                               .width = sf_meta.width,
                                                               .is_signed = sf_meta.is_signed,
                                                               .four_state = sf_meta.four_state,
                                                               .slice = std::nullopt},
                                                       .width = sf_meta.width,
                                                       .is_signed = sf_meta.is_signed,
                                                       .four_state = sf_meta.four_state},
                                   .rhs = std::move(sf_slice),
                                   .intra_delay = nullptr},
          .loc = loc,
      }));
    }
  } else {
    const lang::ResolvedType bind_rt = FieldToResolvedType(member_copy);
    const uint32_t bind_slot =
        AddLocalSlot(*fb, me->bind_var, bind_rt, DefaultInitForType(bind_rt));
    const ir::LocalSlotMeta& lmeta = (*fb->slots)[bind_slot];

    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_e, LowerExpr(*me->expr, sidx, fb, nullptr, pkg_ctx));
    ir::IrExprPtr pay_slice = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(base_e),
                                .lsb_expr = MakeConstU32(0u, loc),
                                .width = std::max<uint32_t>(1u, member_copy.width),
                                .result_signed = member_copy.is_signed,
                                .base_lsb = 0,
                                .base_descending = true,
                                .raw_zero_based = true},
        .loc = loc,
    });
    then_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node =
            ir::AssignIrStmt{.non_blocking = false,
                             .lhs = ir::IrLvalue{.target =
                                                     ir::LocalLval{.slot = bind_slot,
                                                                   .width = lmeta.width,
                                                                   .is_signed = lmeta.is_signed,
                                                                   .four_state = lmeta.four_state,
                                                                   .slice = std::nullopt},
                                                 .width = lmeta.width,
                                                 .is_signed = lmeta.is_signed,
                                                 .four_state = lmeta.four_state},
                             .rhs = std::move(pay_slice),
                             .intra_delay = nullptr},
        .loc = loc,
    }));
  }

  SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr tb, LowerStmt(*node.then_branch, sidx, fb, pkg_ctx));
  ir::IrExprPtr guard_e;
  if (extra_guard != nullptr) {
    SVPP_ASSIGN_OR_RETURN(guard_e, LowerExpr(*extra_guard, sidx, fb, nullptr, pkg_ctx));
  }
  fb->slot_by_name = std::move(saved_slots);
  fb->type_by_name = std::move(saved_types);

  ir::IrStmtPtr eb;
  if (node.else_branch != nullptr) {
    SVPP_ASSIGN_OR_RETURN(eb, LowerStmt(*node.else_branch, sidx, fb, pkg_ctx));
  }

  if (guard_e != nullptr) {
    ir::IrStmtPtr else_copy;
    if (node.else_branch != nullptr) {
      SVPP_ASSIGN_OR_RETURN(else_copy, LowerStmt(*node.else_branch, sidx, fb, pkg_ctx));
    }
    then_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::IfIrStmt{.cond = std::move(guard_e),
                             .cond_text = FormatAstExpr(*extra_guard),
                             .then_branch = std::move(tb),
                             .else_branch = std::move(else_copy)},
        .loc = loc,
    }));
  } else {
    then_blk.stmts.push_back(std::move(tb));
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node =
          ir::IfIrStmt{
              .cond = std::move(tag_cond),
              .cond_text = FormatAstExpr(*node.cond),
              .then_branch =
                  std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(then_blk), .loc = loc}),
              .else_branch = std::move(eb),
          },
      .loc = loc,
  });
}

Result<ir::IrStmtPtr> Lowerer::LowerMatchesCaseStmt(const lang::CaseStmt& node,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  const lang::ResolvedType* tu_ptr = InferBaseStructType(*node.selector, sidx, fb);
  if (tu_ptr == nullptr || !tu_ptr->is_tagged_union) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "'case (...) matches' requires a tagged union", loc));
  }
  // Copy by value before mutating `fb->type_by_name` when binding `.var` in arms.
  const lang::ResolvedType tu_val = *tu_ptr;
  const lang::ResolvedType* tu = &tu_val;

  // Use a 1-bit match-done flag so `&&&` guarded arms cleanly fall through to subsequent arms
  // without duplicating IR subtrees (IEEE 1800-2023 §12.6).
  lang::ResolvedType flag_rt;
  flag_rt.kind = lang::BaseTypeKind::kBit;
  flag_rt.width = 1;
  flag_rt.msb = 0;
  flag_rt.lsb = 0;
  flag_rt.is_signed = false;
  flag_rt.four_state = false;
  const uint32_t matched_slot =
      (fb != nullptr) ? fb->AddSlot(fmt::format("__case_match_{}_{}", loc.line, loc.column),
                                    flag_rt, Logic4::Zero(1, false))
                      : 0u;
  auto make_flag_read = [&]() -> ir::IrExprPtr {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node =
            ir::LocalReadExpr{
                .slot = matched_slot, .width = 1, .is_signed = false, .four_state = false},
        .loc = loc,
    });
  };
  auto make_flag_set = [&](uint64_t val) -> ir::IrStmtPtr {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.non_blocking = false,
                                 .lhs = ir::IrLvalue{.target = ir::LocalLval{.slot = matched_slot,
                                                                             .width = 1,
                                                                             .is_signed = false,
                                                                             .four_state = false,
                                                                             .slice = std::nullopt},
                                                     .width = 1,
                                                     .is_signed = false,
                                                     .four_state = false},
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::ConstExpr{.value = Logic4::FromU64(1, val, false)},
                                     .loc = loc,
                                 }),
                                 .intra_delay = nullptr},
        .loc = loc,
    });
  };

  ir::BlockIrStmt case_blk;
  if (fb != nullptr) {
    case_blk.stmts.push_back(make_flag_set(0));
  }

  const lang::CaseItem* default_item = nullptr;
  for (const lang::CaseItem& ci : node.items) {
    if (ci.is_default) {
      default_item = &ci;
      continue;
    }
    if (ci.patterns.empty()) {
      continue;
    }
    const auto* pat = std::get_if<lang::MatchesExpr>(&ci.patterns[0]->node);
    if (pat == nullptr) {
      continue;
    }
    const lang::Expr* arm_guard = nullptr;
    if (ci.patterns.size() >= 2u && ci.patterns[1] != nullptr &&
        !std::holds_alternative<lang::MatchesExpr>(ci.patterns[1]->node)) {
      arm_guard = ci.patterns[1].get();
    }
    const lang::ResolvedStructField* member = nullptr;
    for (const lang::ResolvedStructField& f : tu->struct_fields) {
      if (f.name == pat->member) {
        member = &f;
        break;
      }
    }
    if (member == nullptr) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("tagged union has no member named '{}'", std::string_view(pat->member)),
          loc));
    }

    // Build condition comparing tag (and optional literal pattern).
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr sel_e,
                          LowerExpr(*node.selector, sidx, fb, nullptr, pkg_ctx));
    ir::IrExprPtr cond =
        std::make_unique<ir::IrExpr>(
            ir::IrExpr{
                .node =
                    ir::BinaryIrExpr{
                        .op = ir::IrBinaryOp::kEq,
                        .lhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                            .node = ir::SliceIrExpr{.base = std::move(sel_e),
                                                    .lsb_expr = MakeConstU32(tu->tag_lsb, loc),
                                                    .width = tu->tag_width,
                                                    .result_signed = false,
                                                    .base_lsb = 0,
                                                    .base_descending = true,
                                                    .raw_zero_based = true},
                            .loc = loc,
                        }),
                        .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                            .node = ir::ConstExpr{.value = Logic4::FromU64(
                                                      tu->tag_width, member->tag_index, false)},
                            .loc = loc,
                        }),
                    },
                .loc = loc,
            });
    if (pat->literal_pat != nullptr && !member->is_void && member->width > 0u) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr sel2,
                            LowerExpr(*node.selector, sidx, fb, nullptr, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lit_e,
                            LowerExpr(*pat->literal_pat, sidx, fb, nullptr, pkg_ctx));
      cond =
          std::make_unique<ir::IrExpr>(
              ir::IrExpr{
                  .node =
                      ir::BinaryIrExpr{
                          .op = ir::IrBinaryOp::kLogAnd,
                          .lhs = std::move(cond),
                          .rhs =
                              std::make_unique<ir::IrExpr>(
                                  ir::IrExpr{
                                      .node =
                                          ir::BinaryIrExpr{
                                              .op = ir::IrBinaryOp::kEq,
                                              .lhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                                  .node = ir::SliceIrExpr{.base = std::move(sel2),
                                                                          .lsb_expr = MakeConstU32(
                                                                              0u, loc),
                                                                          .width = member->width,
                                                                          .result_signed =
                                                                              member->is_signed,
                                                                          .base_lsb = 0,
                                                                          .base_descending = true,
                                                                          .raw_zero_based = true},
                                                  .loc = loc,
                                              }),
                                              .rhs = std::move(lit_e),
                                          },
                                      .loc = loc,
                                  }),
                      },
                  .loc = loc,
              });
    }
    if (fb != nullptr) {
      ir::IrExprPtr not_matched = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::UnaryIrExpr{.op = ir::IrUnaryOp::kLogNot, .operand = make_flag_read()},
          .loc = loc,
      });
      cond = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kLogAnd,
                                   .lhs = std::move(not_matched),
                                   .rhs = std::move(cond)},
          .loc = loc,
      });
    }

    ir::BlockIrStmt arm_blk;
    auto saved_slots = (fb != nullptr) ? fb->slot_by_name : decltype(fb->slot_by_name){};
    auto saved_types = (fb != nullptr) ? fb->type_by_name : decltype(fb->type_by_name){};
    if (!pat->bind_var.empty() && fb != nullptr && !member->is_void) {
      const bool destructure =
          !member->sub_fields.empty() && (pat->is_wildcard || !pat->extra_bind_vars.empty());
      if (destructure) {
        std::vector<std::string> bvars;
        bvars.push_back(pat->bind_var);
        for (const std::string& extra_bv : pat->extra_bind_vars) {
          bvars.push_back(extra_bv);
        }
        const size_t nbind = std::min(bvars.size(), member->sub_fields.size());
        for (size_t bi = 0; bi < nbind; ++bi) {
          const lang::ResolvedStructField& sf = member->sub_fields[bi];
          const lang::ResolvedType sf_rt = FieldToResolvedType(sf);
          const uint32_t sf_slot = AddLocalSlot(*fb, bvars[bi], sf_rt, DefaultInitForType(sf_rt));
          const ir::LocalSlotMeta& sf_meta = (*fb->slots)[sf_slot];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr sel_p,
                                LowerExpr(*node.selector, sidx, fb, nullptr, pkg_ctx));
          arm_blk.stmts.push_back(
              std::make_unique<ir::IrStmt>(
                  ir::IrStmt{
                      .node =
                          ir::AssignIrStmt{
                              .non_blocking = false,
                              .lhs =
                                  ir::IrLvalue{.target =
                                                   ir::LocalLval{.slot = sf_slot,
                                                                 .width = sf_meta.width,
                                                                 .is_signed = sf_meta.is_signed,
                                                                 .four_state = sf_meta.four_state,
                                                                 .slice = std::nullopt},
                                               .width = sf_meta.width,
                                               .is_signed = sf_meta.is_signed,
                                               .four_state = sf_meta.four_state},
                              .rhs =
                                  std::make_unique<ir::IrExpr>(ir::IrExpr{
                                      .node = ir::SliceIrExpr{.base = std::move(sel_p),
                                                              .lsb_expr = MakeConstU32(
                                                                  sf.lsb_offset, loc),
                                                              .width =
                                                                  std::max<uint32_t>(1u, sf.width),
                                                              .result_signed = sf.is_signed,
                                                              .base_lsb = 0,
                                                              .base_descending = true,
                                                              .raw_zero_based = true},
                                      .loc = loc,
                                  }),
                              .intra_delay = nullptr,
                          },
                      .loc = loc,
                  }));
        }
      } else {
        const lang::ResolvedType bind_rt = FieldToResolvedType(*member);
        const uint32_t bslot =
            AddLocalSlot(*fb, pat->bind_var, bind_rt, DefaultInitForType(bind_rt));
        const ir::LocalSlotMeta& lmeta = (*fb->slots)[bslot];
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr sel_p,
                              LowerExpr(*node.selector, sidx, fb, nullptr, pkg_ctx));
        arm_blk.stmts.push_back(
            std::make_unique<ir::IrStmt>(
                ir::IrStmt{
                    .node =
                        ir::AssignIrStmt{
                            .non_blocking = false,
                            .lhs =
                                ir::IrLvalue{.target = ir::LocalLval{.slot = bslot,
                                                                     .width = lmeta.width,
                                                                     .is_signed = lmeta.is_signed,
                                                                     .four_state = lmeta.four_state,
                                                                     .slice = std::nullopt},
                                             .width = lmeta.width,
                                             .is_signed = lmeta.is_signed,
                                             .four_state = lmeta.four_state},
                            .rhs = std::make_unique<ir::IrExpr>(ir::
                                                                    IrExpr{
                                                                        .node = ir::SliceIrExpr{.base =
                                                                                                    std::
                                                                                                        move(
                                                                                                            sel_p),
                                                                                                .lsb_expr = MakeConstU32(0u,
                                                                                                                         loc),
                                                                                                .width =
                                                                                                    std::
                                                                                                        max<uint32_t>(1u, member
                                                                                                                              ->width),
                                                                                                .result_signed =
                                                                                                    member
                                                                                                        ->is_signed,
                                                                                                .base_lsb =
                                                                                                    0,
                                                                                                .base_descending = true,
                                                                                                .raw_zero_based =
                                                                                                    true},
                                                                        .loc = loc,
                                                                    }),
                            .intra_delay = nullptr,
                        },
                    .loc = loc,
                }));
      }
    }

    ir::IrExprPtr guard_ir;
    if (arm_guard != nullptr) {
      SVPP_ASSIGN_OR_RETURN(guard_ir, LowerExpr(*arm_guard, sidx, fb, nullptr, pkg_ctx));
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr inner, LowerStmt(*ci.body, sidx, fb, pkg_ctx));
    if (fb != nullptr) {
      fb->slot_by_name = std::move(saved_slots);
      fb->type_by_name = std::move(saved_types);
    }

    ir::BlockIrStmt exec_blk;
    if (fb != nullptr) {
      exec_blk.stmts.push_back(make_flag_set(1));
    }
    exec_blk.stmts.push_back(std::move(inner));
    ir::IrStmtPtr exec_stmt =
        std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(exec_blk), .loc = loc});
    if (guard_ir != nullptr) {
      arm_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::IfIrStmt{.cond = std::move(guard_ir),
                               .cond_text = FormatAstExpr(*arm_guard),
                               .then_branch = std::move(exec_stmt),
                               .else_branch = nullptr},
          .loc = loc,
      }));
    } else {
      arm_blk.stmts.push_back(std::move(exec_stmt));
    }
    case_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::IfIrStmt{.cond = std::move(cond),
                             .cond_text = "matches",
                             .then_branch = std::make_unique<ir::IrStmt>(
                                 ir::IrStmt{.node = std::move(arm_blk), .loc = loc}),
                             .else_branch = nullptr},
        .loc = loc,
    }));
  }

  if (default_item != nullptr && default_item->body != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr def_body,
                          LowerStmt(*default_item->body, sidx, fb, pkg_ctx));
    if (fb != nullptr) {
      case_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::IfIrStmt{.cond = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                   .node = ir::UnaryIrExpr{.op = ir::IrUnaryOp::kLogNot,
                                                           .operand = make_flag_read()},
                                   .loc = loc,
                               }),
                               .cond_text = "default",
                               .then_branch = std::move(def_body),
                               .else_branch = nullptr},
          .loc = loc,
      }));
    } else {
      case_blk.stmts.push_back(std::move(def_body));
    }
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(case_blk), .loc = loc});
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
        if (auto lv = LowerLvalue(*aexpr, sidx, fb); lv.has_value()) {
          out_lvals.emplace_back(std::move(*lv));
        } else {
          out_lvals.emplace_back(std::nullopt);
        }
      } else {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*aexpr, sidx, fb));
        out_lvals.emplace_back(std::move(lv));
      }
    } else {
      out_lvals.emplace_back(std::nullopt);
    }
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
