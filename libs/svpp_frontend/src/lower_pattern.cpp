/**
 * @file lower_pattern.cpp
 * @brief IEEE 1800-2023 §12.6 pattern-matching lowering (`matches`, `if ... matches`, `case ...
 * matches`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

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
  rt.packed_elem_signed_mask = f.packed_elem_signed_mask;
  rt.struct_fields = f.sub_fields;
  return rt;
}

}  // namespace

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
  ir::BlockIrStmt then_blk;
  ir::IrStmtPtr tb;
  ir::IrExprPtr guard_e;
  {
    const ScopedValue slots_guard(fb->slot_by_name);
    const ScopedValue types_guard(fb->type_by_name);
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
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_e,
                              LowerExpr(*me->expr, sidx, fb, nullptr, pkg_ctx));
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
                                     .rhs = std::move(sf_slice)},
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
                               .rhs = std::move(pay_slice)},
          .loc = loc,
      }));
    }

    SVPP_ASSIGN_OR_RETURN(tb, LowerStmt(*node.then_branch, sidx, fb, pkg_ctx));
    if (extra_guard != nullptr) {
      SVPP_ASSIGN_OR_RETURN(guard_e, LowerExpr(*extra_guard, sidx, fb, nullptr, pkg_ctx));
    }
  }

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
                                 })},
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
    std::optional<ScopedValue<decltype(fb->slot_by_name)>> slots_guard;
    std::optional<ScopedValue<decltype(fb->type_by_name)>> types_guard;
    if (fb != nullptr) {
      slots_guard.emplace(fb->slot_by_name);
      types_guard.emplace(fb->type_by_name);
    }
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
    types_guard.reset();
    slots_guard.reset();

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

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerArrayQueryCall(const lang::CallExpr& call,
                                                                     std::optional<size_t> sidx,
                                                                     LocalFrameBuilder* fb,
                                                                     const std::string& pkg_ctx,
                                                                     SourceLoc loc) {
  const ArrayQueryEvalResult aq = EvalArrayQuery(call, sidx, fb, pkg_ctx);
  if (!aq.is_query_fn) {
    return std::nullopt;
  }
  if (!aq.error_msg.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, aq.error_msg, loc));
  }

  auto mk_e = [&](auto node) -> ir::IrExprPtr {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(node), .loc = loc});
  };
  auto make_const = [&](Logic4 v) { return mk_e(ir::ConstExpr{.value = std::move(v)}); };
  auto make_i32 = [&](int64_t v) { return make_const(Logic4::FromI64(32u, v, true)); };
  auto make_x32 = [&]() { return make_const(Logic4::AllX(32u, true)); };
  if (aq.const_value) {
    return make_const(*aq.const_value);
  }

  const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node);
  const std::string_view fn = cid ? std::string_view(cid->name) : std::string_view{};
  auto eval_dim_logic = [&](const ArrayQueryEvalResult::DimEntry& d) -> Logic4 {
    if (d.is_assoc) {
      return (fn == "$size") ? Logic4::FromI64(32u, d.assoc_size, true) : Logic4::AllX(32u, true);
    }
    if (d.is_empty) {
      return Logic4::FromI64(32u, (fn == "$size" || fn == "$left" || fn == "$low") ? 0 : -1, true);
    }
    const int64_t ans =
        (fn == "$left")    ? d.left
        : (fn == "$right") ? d.right
        : (fn == "$low")   ? std::min(d.left, d.right)
        : (fn == "$high")  ? std::max(d.left, d.right)
        : (fn == "$size")  ? ((d.left >= d.right) ? (d.left - d.right + 1) : (d.right - d.left + 1))
        : (fn == "$increment") ? ((d.left >= d.right) ? 1 : -1)
                               : 0;
    return Logic4::FromI64(32u, ans, true);
  };
  auto lower_dyn_dim = [&](ir::HvlKind hk) -> Result<ir::IrExprPtr> {
    if (hk == ir::HvlKind::kAssocArray && fn != "$size") {
      return make_x32();
    }
    if (fn == "$left" || fn == "$low") {
      return make_i32(0);
    }
    if (fn == "$increment") {
      return make_i32(-1);
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv, LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx));
    const char* method =
        (hk == ir::HvlKind::kAssocArray) ? "num" : (hk == ir::HvlKind::kString ? "len" : "size");
    auto sz = mk_e(std::make_unique<ir::HvlMethodCallIrExpr>(
        ir::HvlMethodCallIrExpr{.receiver = std::move(recv), .method = method}));
    if (fn == "$size") {
      return sz;
    }
    return mk_e(
        ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub, .lhs = std::move(sz), .rhs = make_i32(1)});
  };

  if (aq.needs_runtime_dim) {
    ir::IrExprPtr acc = make_x32();
    for (size_t i = aq.static_dims.size(); i-- > 0;) {
      const ArrayQueryEvalResult::DimEntry& d = aq.static_dims[i];
      ir::IrExprPtr val_e;
      if (d.is_dyn && i == 0u) {
        SVPP_ASSIGN_OR_RETURN(val_e, lower_dyn_dim(d.dyn_kind));
      } else {
        val_e = make_const(eval_dim_logic(d));
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr dim_e,
                            LowerExpr(*call.args[1], sidx, fb, nullptr, pkg_ctx));
      auto cmp = mk_e(ir::BinaryIrExpr{.op = ir::IrBinaryOp::kCaseEq,
                                       .lhs = std::move(dim_e),
                                       .rhs = make_i32(static_cast<int64_t>(i + 1u))});
      acc = mk_e(ir::TernaryIrExpr{
          .cond = std::move(cmp), .then_expr = std::move(val_e), .else_expr = std::move(acc)});
    }
    return acc;
  }
  return aq.dyn_dim1 ? lower_dyn_dim(*aq.dyn_dim1) : Result<ir::IrExprPtr>(make_x32());
}

}  // namespace svpp::frontend::detail
