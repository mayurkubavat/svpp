/**
 * @file lower_struct_array.cpp
 * @brief Multi-dimensional unpacked struct-array index flattening and member-chain read/write
 * lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"

namespace svpp::frontend::detail {
namespace {

constexpr uint64_t kMaxStructOffsetBits = uint64_t{1} << 40;

bool HasFixedUnpackedDims(const lang::ResolvedStructField& field) noexcept {
  if (field.unpacked_dims.empty() || field.packed_elem_width == 0u) {
    return false;
  }
  for (const lang::ResolvedUnpackedDim& d : field.unpacked_dims) {
    if ((d.kind != lang::RangeDim::Kind::kRange && d.kind != lang::RangeDim::Kind::kSize) ||
        d.count == 0u) {
      return false;
    }
  }
  return true;
}

bool ComputeUnpackedStrides(const lang::ResolvedStructField& field,
                            std::vector<uint64_t>& strides) {
  const size_t nd = field.unpacked_dims.size();
  strides.assign(nd, 0u);
  uint64_t stride = field.packed_elem_width;
  for (size_t d = nd; d-- > 0u;) {
    strides[d] = stride;
    const uint64_t cnt = field.unpacked_dims[d].count;
    if (cnt == 0u || stride > kMaxStructOffsetBits / cnt) {
      return false;
    }
    stride *= cnt;
  }
  return true;
}

ir::IrExprPtr MakeStructFieldOobDefault(uint32_t width, bool is_signed, bool four_state,
                                        bool is_real, bool is_string, SourceLoc loc) {
  if (is_real) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::Zero(64, false), .is_real = true}, .loc = loc});
  }
  if (is_string) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::StringConstExpr{.value = ""}, .loc = loc});
  }
  Logic4 val = four_state ? Logic4::AllX(std::max<uint32_t>(1u, width), is_signed)
                          : Logic4::Zero(std::max<uint32_t>(1u, width), is_signed);
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::ConstExpr{.value = std::move(val)}, .loc = loc});
}

OuterPackedDim ElementPackedDimAt(const lang::ResolvedStructField& field, size_t packed_level) {
  const bool elem_signed =
      (packed_level < 64u) && (((field.packed_elem_signed_mask >> packed_level) & 1ULL) != 0u);
  if (!field.packed_dims.empty()) {
    if (packed_level >= field.packed_dims.size()) {
      return OuterPackedDim{.four_state = field.four_state};
    }
    uint64_t rem_w = std::max<uint32_t>(1u, field.packed_elem_width);
    for (size_t i = 0u; i <= packed_level; ++i) {
      const auto [hi, lo] = field.packed_dims[i];
      const uint64_t diff =
          (hi >= lo) ? static_cast<uint64_t>(static_cast<int64_t>(hi) - static_cast<int64_t>(lo))
                     : static_cast<uint64_t>(static_cast<int64_t>(lo) - static_cast<int64_t>(hi));
      const uint64_t span = diff + 1u;
      if (i == packed_level) {
        const uint32_t ew = static_cast<uint32_t>(std::max<uint64_t>(1u, rem_w / span));
        return OuterPackedDim{.elem_width = ew,
                              .dim_lsb = lo,
                              .dim_descending = (hi >= lo),
                              .elem_signed = elem_signed,
                              .four_state = field.four_state};
      }
      rem_w = std::max<uint64_t>(1u, rem_w / span);
    }
  }
  return OuterPackedDim{1u, 0, true, elem_signed, field.four_state};
}

}  // namespace

Result<FlattenedStructOffset> Lowerer::FlattenStructIndexHops(
    uint32_t base_lsb, std::span<const StructArrayIndexHop> hops, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  uint64_t const_off = base_lsb;
  ir::IrExprPtr dyn_acc;
  ir::IrExprPtr bounds_acc;

  for (const StructArrayIndexHop& hop : hops) {
    if (hop.field == nullptr || !HasFixedUnpackedDims(*hop.field)) {
      return FlattenedStructOffset{.static_oob = true};
    }
    std::vector<uint64_t> strides;
    if (!ComputeUnpackedStrides(*hop.field, strides)) {
      return FlattenedStructOffset{.static_oob = true};
    }
    const size_t k = std::min(hop.indices.size(), hop.field->unpacked_dims.size());
    for (size_t d = 0u; d < k; ++d) {
      const lang::ResolvedUnpackedDim& dim = hop.field->unpacked_dims[d];
      const bool desc = (dim.left > dim.right);
      const int64_t left = dim.left;
      const int64_t lo = std::min(dim.left, dim.right);
      const int64_t hi = std::max(dim.left, dim.right);
      const uint64_t st = strides[d];

      if (auto cidx = EvalStaticI64(*hop.indices[d], eval_sidx, fb); cidx.has_value()) {
        if (*cidx < lo || *cidx > hi) {
          return FlattenedStructOffset{.static_oob = true};
        }
        int64_t norm = 0;
        const bool ok = desc ? CheckedSubI64(left, *cidx, norm) : CheckedSubI64(*cidx, left, norm);
        if (!ok || norm < 0 || static_cast<uint64_t>(norm) >= dim.count) {
          return FlattenedStructOffset{.static_oob = true};
        }
        const uint64_t add = static_cast<uint64_t>(norm) * st;
        if (add > kMaxStructOffsetBits || const_off > kMaxStructOffsetBits - add) {
          return FlattenedStructOffset{.static_oob = true};
        }
        const_off += add;
        continue;
      }

      auto lower_i64 = [&]() -> Result<ir::IrExprPtr> {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr raw,
                              LowerExpr(*hop.indices[d], sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::CastIrExpr{.target_width = 64u,
                                   .target_signed = true,
                                   .self_determined_operand = true,
                                   .operand = std::move(raw)},
            .loc = loc,
        });
      };

      // Hoist each dynamic index into a temporary local slot so side-effecting indices
      // (`i++`, `next_idx()`) execute strictly once and nested dynamic indices (`s.a[s.a[i]]`)
      // stay O(d) instead of 3^d. Combine bounds with non-short-circuiting 1-bit `&` so every
      // dimension evaluates left-to-right even if an earlier dimension is out of bounds.
      ir::IrExprPtr idx_lo;
      ir::IrExprPtr idx_hi;
      ir::IrExprPtr norm_e;
      if (fb != nullptr && fb->slots != nullptr && !fb->assignment_forbidden) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie64, lower_i64());
        const auto slot = static_cast<uint32_t>(fb->slots->size());
        fb->slots->push_back(ir::LocalSlotMeta{.name = fmt::format("$struct_idx_{}", slot),
                                               .width = 64u,
                                               .is_signed = true,
                                               .four_state = true,
                                               .init_val = Logic4::AllX(64u, true)});
        auto dst = std::make_unique<ir::IrLvalue>(ir::IrLvalue{
            .target =
                ir::LocalLval{.slot = slot, .width = 64u, .is_signed = true, .four_state = true},
            .width = 64u,
            .is_signed = true,
            .four_state = true});
        idx_lo = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::AssignmentIrExpr{.lhs = std::move(dst), .rhs = std::move(ie64)},
            .loc = loc,
        });
        auto read_slot = [&]() {
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node =
                  ir::LocalReadExpr{
                      .slot = slot, .width = 64u, .is_signed = true, .four_state = true},
              .loc = loc,
          });
        };
        idx_hi = read_slot();
        norm_e = read_slot();
      } else {
        SVPP_ASSIGN_OR_RETURN(idx_lo, lower_i64());
        SVPP_ASSIGN_OR_RETURN(idx_hi, lower_i64());
        SVPP_ASSIGN_OR_RETURN(norm_e, lower_i64());
      }

      auto ge_lo = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kGe,
                                   .lhs = std::move(idx_lo),
                                   .rhs = MakeConstI64(lo, loc)},
          .loc = loc,
      });
      auto le_hi = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kLe,
                                   .lhs = std::move(idx_hi),
                                   .rhs = MakeConstI64(hi, loc)},
          .loc = loc,
      });
      auto in_d = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node =
              ir::BinaryIrExpr{
                  .op = ir::IrBinaryOp::kBitAnd, .lhs = std::move(ge_lo), .rhs = std::move(le_hi)},
          .loc = loc,
      });
      if (bounds_acc == nullptr) {
        bounds_acc = std::move(in_d);
      } else {
        bounds_acc = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kBitAnd,
                                     .lhs = std::move(bounds_acc),
                                     .rhs = std::move(in_d)},
            .loc = loc,
        });
      }

      if (desc) {
        norm_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub,
                                     .lhs = MakeConstI64(left, loc),
                                     .rhs = std::move(norm_e)},
            .loc = loc,
        });
      } else if (left != 0) {
        norm_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub,
                                     .lhs = std::move(norm_e),
                                     .rhs = MakeConstI64(left, loc)},
            .loc = loc,
        });
      }
      if (st > 1u) {
        norm_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kMul,
                                     .lhs = std::move(norm_e),
                                     .rhs = MakeConstI64(static_cast<int64_t>(st), loc)},
            .loc = loc,
        });
      }
      if (dyn_acc == nullptr) {
        dyn_acc = std::move(norm_e);
      } else {
        dyn_acc = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                     .lhs = std::move(dyn_acc),
                                     .rhs = std::move(norm_e)},
            .loc = loc,
        });
      }
    }
  }

  if (dyn_acc == nullptr) {
    if (const_off > std::numeric_limits<uint32_t>::max()) {
      return FlattenedStructOffset{.static_oob = true};
    }
    return FlattenedStructOffset{.static_oob = false,
                                 .static_lsb = static_cast<uint32_t>(const_off)};
  }

  if (const_off > 0u) {
    dyn_acc = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                 .lhs = std::move(dyn_acc),
                                 .rhs = MakeConstI64(static_cast<int64_t>(const_off), loc)},
        .loc = loc,
    });
  }
  ir::IrExprPtr known_in_bounds = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kCaseEq,
                               .lhs = std::move(bounds_acc),
                               .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                   .node = ir::ConstExpr{.value = Logic4::FromU64(1u, 1u, false)},
                                   .loc = loc})},
      .loc = loc,
  });
  return FlattenedStructOffset{.static_oob = false,
                               .static_lsb = 0u,
                               .dyn_lsb = std::move(dyn_acc),
                               .in_bounds_cond = std::move(known_in_bounds)};
}

Result<ir::IrExprPtr> Lowerer::LowerStructMemberChainRead(StructFieldChain chain,
                                                          std::optional<size_t> sidx,
                                                          LocalFrameBuilder* fb,
                                                          const std::string& pkg_ctx, SourceLoc loc,
                                                          const lang::Expr* leaf_expr) {
  const bool is_scalar = (chain.leaf_field != nullptr && chain.leaf_field->unpacked_dims.empty());
  const bool is_real = is_scalar && chain.leaf_field->is_real;
  const bool is_string = is_scalar && chain.leaf_field->is_string;
  const ir::HvlKind sf_hk = (chain.leaf_field != nullptr)
                                ? StructFieldContainerHvlKind(*chain.leaf_field)
                                : ir::HvlKind::kNone;
  const bool is_container = (sf_hk == ir::HvlKind::kQueue || sf_hk == ir::HvlKind::kDynArray ||
                             sf_hk == ir::HvlKind::kAssocArray);
  ir::HvlKind leaf_hk =
      is_container ? sf_hk : (is_string ? ir::HvlKind::kString : ir::HvlKind::kNone);
  if (leaf_hk == ir::HvlKind::kNone && leaf_expr != nullptr) {
    leaf_hk = ResolveStructChainLeafHandle(*leaf_expr, chain, sidx, fb).hvl_kind;
  }
  FlattenedStructOffset flat{.static_oob = chain.static_oob, .static_lsb = chain.lsb_offset};
  if (!chain.index_hops.empty() && !flat.static_oob) {
    SVPP_ASSIGN_OR_RETURN(
        flat, FlattenStructIndexHops(chain.lsb_offset, chain.index_hops, sidx, fb, pkg_ctx, loc));
  }
  if (flat.static_oob) {
    return MakeStructFieldOobDefault(chain.width, chain.is_signed, chain.four_state, is_real,
                                     is_string, loc);
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_e,
                        LowerExpr(*chain.root_expr, sidx, fb, nullptr, pkg_ctx));
  ir::IrExprPtr lsb_e = flat.dyn_lsb ? std::move(flat.dyn_lsb) : MakeConstU32(flat.static_lsb, loc);
  ir::IrExprPtr slice_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::SliceIrExpr{.base = std::move(base_e),
                              .lsb_expr = std::move(lsb_e),
                              .width = chain.width,
                              .result_signed = !is_container && chain.is_signed,
                              .base_lsb = 0,
                              .base_descending = true,
                              .raw_zero_based = true,
                              .is_real = is_real,
                              .is_string = is_string,
                              .hvl_kind = leaf_hk,
                              .four_state = chain.four_state,
                              .tag_check = std::move(chain.tag_check)},
      .loc = loc,
  });
  if (flat.in_bounds_cond != nullptr) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::TernaryIrExpr{.cond = std::move(flat.in_bounds_cond),
                                  .then_expr = std::move(slice_e),
                                  .else_expr = MakeStructFieldOobDefault(
                                      chain.width, chain.is_signed, chain.four_state, is_real,
                                      is_string, loc)},
        .loc = loc,
    });
  }
  return slice_e;
}

Result<ir::IrLvalue> Lowerer::LowerStructMemberChainLval(const StructFieldChain& chain,
                                                         std::optional<size_t> sidx,
                                                         LocalFrameBuilder* fb, SourceLoc loc,
                                                         bool allow_const_ref,
                                                         const lang::Expr* leaf_expr) {
  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue root_lv,
                        LowerLvalue(*chain.root_expr, sidx, fb, allow_const_ref));
  FlattenedStructOffset flat{.static_oob = chain.static_oob, .static_lsb = chain.lsb_offset};
  if (!chain.index_hops.empty() && !flat.static_oob) {
    SVPP_ASSIGN_OR_RETURN(flat, FlattenStructIndexHops(chain.lsb_offset, chain.index_hops, sidx, fb,
                                                       current_pkg_ctx_, loc));
  }
  if (flat.static_oob) {
    ComposeSliceOntoLval(root_lv, 0, chain.width, MakeConstI64(kSafeOobBitLsb, loc));
  } else if (flat.dyn_lsb != nullptr) {
    ir::IrExprPtr guarded = std::move(flat.dyn_lsb);
    if (flat.in_bounds_cond != nullptr) {
      guarded = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::TernaryIrExpr{.cond = std::move(flat.in_bounds_cond),
                                    .then_expr = std::move(guarded),
                                    .else_expr = MakeConstI64(kSafeOobBitLsb, loc)},
          .loc = loc,
      });
    }
    ComposeSliceOntoLval(root_lv, 0, chain.width, std::move(guarded));
  } else {
    ComposeSliceOntoLval(root_lv, flat.static_lsb, chain.width, nullptr);
  }
  root_lv.is_signed = chain.is_signed;
  root_lv.four_state = chain.four_state;
  const bool is_scalar = (chain.leaf_field != nullptr && chain.leaf_field->unpacked_dims.empty());
  const bool fully_indexed =
      chain.leaf_field != nullptr && !chain.leaf_field->unpacked_dims.empty() &&
      !chain.index_hops.empty() && chain.index_hops.back().field == chain.leaf_field &&
      chain.index_hops.back().indices.size() >= chain.leaf_field->unpacked_dims.size();
  const bool is_leaf_elem = is_scalar || fully_indexed;
  root_lv.is_real = is_leaf_elem && chain.leaf_field->is_real;
  root_lv.hvl_kind = ir::HvlKind::kNone;
  root_lv.class_id = ClassId::Invalid();
  root_lv.covergroup_id = std::nullopt;
  if (chain.leaf_field != nullptr) {
    const ir::HvlKind sf_hk = StructFieldContainerHvlKind(*chain.leaf_field);
    if (sf_hk == ir::HvlKind::kQueue || sf_hk == ir::HvlKind::kDynArray ||
        sf_hk == ir::HvlKind::kAssocArray) {
      root_lv.hvl_kind = sf_hk;
      root_lv.is_signed = false;
      root_lv.four_state = false;
      root_lv.is_real = false;
    } else if (is_leaf_elem && chain.leaf_field->is_string) {
      root_lv.hvl_kind = ir::HvlKind::kString;
    } else if (leaf_expr != nullptr) {
      if (const StructLeafHandleInfo lh = ResolveStructChainLeafHandle(*leaf_expr, chain, sidx, fb);
          lh.hvl_kind != ir::HvlKind::kNone) {
        root_lv.hvl_kind = lh.hvl_kind;
        root_lv.class_id = lh.class_id;
        root_lv.covergroup_id = lh.covergroup_id;
      }
    }
  }
  return root_lv;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerStructFieldIndexRead(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx) {
  std::vector<const lang::Expr*> idxs;
  const lang::Expr* base = &expr;
  while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
    idxs.push_back(inner->index.get());
    base = inner->base.get();
  }
  if (idxs.empty()) {
    return std::nullopt;
  }
  std::ranges::reverse(idxs);
  auto chain = TryResolveStructMemberChain(*base, sidx, fb);
  if (!chain.has_value() || chain->leaf_field == nullptr) {
    return std::nullopt;
  }
  const lang::ResolvedStructField& lf = *chain->leaf_field;
  // Existing 2D packed array field (`u.bytes[i]` where `unpacked_dims` is empty).
  if (lf.unpacked_dims.empty()) {
    if (lf.packed_elem_width == 0u || idxs.size() != 1u) {
      return std::nullopt;
    }
    const OuterPackedDim dim = ResolveOuterPackedDim(*base, sidx, fb, pkg_ctx);
    const uint32_t ew = dim.elem_width;
    auto field_res = LowerStructMemberChainRead(std::move(*chain), sidx, fb, pkg_ctx, expr.loc);
    if (!field_res.has_value()) {
      return Result<ir::IrExprPtr>(std::unexpected(std::move(field_res).error()));
    }
    const size_t eval_sidx = sidx.value_or(scopes_.size());
    ir::IrExprPtr lsb_e;
    if (auto cidx = EvalStaticI64(*idxs[0], eval_sidx, fb); cidx.has_value()) {
      lsb_e =
          MakeConstI64(SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, ew), expr.loc);
    } else {
      auto idx_res = LowerExpr(*idxs[0], sidx, fb, nullptr, pkg_ctx);
      if (!idx_res.has_value()) {
        return Result<ir::IrExprPtr>(std::unexpected(std::move(idx_res).error()));
      }
      if (IsRealOperand(**idx_res, fb)) {
        return Result<ir::IrExprPtr>(std::unexpected(Error::Make(
            ErrorCode::kElaboration, "real index is illegal in a packed select", idxs[0]->loc)));
      }
      lsb_e = BuildPackedBitLsbExpr(std::move(*idx_res), dim, 0, expr.loc);
    }
    return Result<ir::IrExprPtr>(std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(*field_res),
                                .lsb_expr = std::move(lsb_e),
                                .width = ew,
                                .result_signed = dim.elem_signed,
                                .base_lsb = dim.dim_lsb,
                                .base_descending = dim.dim_descending,
                                .raw_zero_based = true,
                                .four_state = dim.four_state},
        .loc = expr.loc,
    }));
  }
  if (!HasFixedUnpackedDims(lf)) {
    const ir::HvlKind ck = StructFieldContainerHvlKind(lf);
    if (ck == ir::HvlKind::kQueue || ck == ir::HvlKind::kDynArray || ck == ir::HvlKind::kAssocArray)
      return LowerStructContainerIndexRead(std::move(*chain), idxs, sidx, fb, pkg_ctx, expr.loc);
    return std::nullopt;
  }
  std::vector<uint64_t> strides;
  if (!ComputeUnpackedStrides(lf, strides)) {
    return std::nullopt;
  }
  const size_t nd = lf.unpacked_dims.size();
  const size_t k = std::min(idxs.size(), nd);
  StructArrayIndexHop leaf_hop{.field = &lf};
  leaf_hop.indices.assign(idxs.begin(), idxs.begin() + static_cast<std::ptrdiff_t>(k));
  chain->index_hops.push_back(std::move(leaf_hop));

  const bool is_leaf = (k == nd);
  const uint32_t res_w = is_leaf ? lf.packed_elem_width : static_cast<uint32_t>(strides[k - 1u]);
  chain->width = res_w;
  chain->is_signed = is_leaf && lf.is_signed;
  chain->four_state = lf.four_state;
  const bool leaf_real = is_leaf && lf.is_real;
  const bool leaf_str = is_leaf && lf.is_string;
  ir::HvlKind leaf_hk = leaf_str ? ir::HvlKind::kString : ir::HvlKind::kNone;
  if (is_leaf && !leaf_str) {
    leaf_hk = ResolveStructChainLeafHandle(*base, *chain, sidx, fb).hvl_kind;
  }

  FlattenedStructOffset flat{.static_oob = chain->static_oob, .static_lsb = chain->lsb_offset};
  if (!flat.static_oob) {
    auto flat_res =
        FlattenStructIndexHops(chain->lsb_offset, chain->index_hops, sidx, fb, pkg_ctx, expr.loc);
    if (!flat_res.has_value()) {
      return Result<ir::IrExprPtr>(std::unexpected(std::move(flat_res).error()));
    }
    flat = std::move(*flat_res);
  }

  ir::IrExprPtr cur;
  if (flat.static_oob) {
    cur = MakeStructFieldOobDefault(res_w, chain->is_signed, chain->four_state, leaf_real, leaf_str,
                                    expr.loc);
  } else {
    auto root_res = LowerExpr(*chain->root_expr, sidx, fb, nullptr, pkg_ctx);
    if (!root_res.has_value()) {
      return Result<ir::IrExprPtr>(std::unexpected(std::move(root_res).error()));
    }
    ir::IrExprPtr lsb_e =
        flat.dyn_lsb ? std::move(flat.dyn_lsb) : MakeConstU32(flat.static_lsb, expr.loc);
    cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(*root_res),
                                .lsb_expr = std::move(lsb_e),
                                .width = res_w,
                                .result_signed = chain->is_signed,
                                .base_lsb = 0,
                                .base_descending = true,
                                .raw_zero_based = true,
                                .is_real = leaf_real,
                                .is_string = leaf_str,
                                .hvl_kind = leaf_hk,
                                .four_state = chain->four_state,
                                .tag_check = std::move(chain->tag_check)},
        .loc = expr.loc,
    });
    if (flat.in_bounds_cond != nullptr) {
      cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::TernaryIrExpr{.cond = std::move(flat.in_bounds_cond),
                                    .then_expr = std::move(cur),
                                    .else_expr = MakeStructFieldOobDefault(
                                        res_w, chain->is_signed, chain->four_state, leaf_real,
                                        leaf_str, expr.loc)},
          .loc = expr.loc,
      });
    }
  }

  // Optional trailing string-character or packed bit/element selects on the unpacked element.
  if (idxs.size() > nd) {
    if (leaf_str) {
      if (idxs.size() == nd + 1u) {
        auto ke_res = LowerExpr(*idxs[nd], sidx, fb, nullptr, pkg_ctx);
        if (!ke_res.has_value()) {
          return Result<ir::IrExprPtr>(std::unexpected(std::move(ke_res).error()));
        }
        return Result<ir::IrExprPtr>(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                           .local_slot = std::nullopt,
                                           .handle_expr = std::move(cur),
                                           .kind = ir::HvlKind::kString,
                                           .elem_kind = ir::HvlKind::kNone,
                                           .key_expr = std::move(*ke_res)},
            .loc = expr.loc,
        }));
      }
      return Result<ir::IrExprPtr>(std::unexpected(Error::Make(
          ErrorCode::kElaboration, "too many indices on string struct array element", expr.loc)));
    }
    if (leaf_real) {
      return Result<ir::IrExprPtr>(std::unexpected(
          Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", expr.loc)));
    }
    const size_t eval_sidx = sidx.value_or(scopes_.size());
    for (size_t d = nd; d < idxs.size(); ++d) {
      const OuterPackedDim pdim = ElementPackedDimAt(lf, d - nd);
      ir::IrExprPtr bit_lsb;
      if (auto cidx = EvalStaticI64(*idxs[d], eval_sidx, fb); cidx.has_value()) {
        bit_lsb = MakeConstI64(
            SafePackedConstBitLsb(*cidx, pdim.dim_lsb, pdim.dim_descending, pdim.elem_width),
            expr.loc);
      } else {
        auto bit_res = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
        if (!bit_res.has_value()) {
          return Result<ir::IrExprPtr>(std::unexpected(std::move(bit_res).error()));
        }
        if (IsRealOperand(**bit_res, fb)) {
          return Result<ir::IrExprPtr>(std::unexpected(Error::Make(
              ErrorCode::kElaboration, "real index is illegal in a packed select", idxs[d]->loc)));
        }
        bit_lsb = BuildPackedBitLsbExpr(std::move(*bit_res), pdim, 0, expr.loc);
      }
      cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(cur),
                                  .lsb_expr = std::move(bit_lsb),
                                  .width = pdim.elem_width,
                                  .result_signed = pdim.elem_signed,
                                  .base_lsb = pdim.dim_lsb,
                                  .base_descending = pdim.dim_descending,
                                  .raw_zero_based = true,
                                  .four_state = pdim.four_state},
          .loc = expr.loc,
      });
    }
  }
  return Result<ir::IrExprPtr>(std::move(cur));
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerStructFieldIndexLval(
    const lang::Expr& expr, std::optional<size_t> sidx, LocalFrameBuilder* fb, SourceLoc loc,
    bool allow_const_ref) {
  std::vector<const lang::Expr*> idxs;
  const lang::Expr* base = &expr;
  while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
    idxs.push_back(inner->index.get());
    base = inner->base.get();
  }
  if (idxs.empty()) {
    return std::nullopt;
  }
  std::ranges::reverse(idxs);
  auto chain = TryResolveStructMemberChain(*base, sidx, fb);
  if (!chain.has_value() || chain->leaf_field == nullptr) {
    return std::nullopt;
  }
  const lang::ResolvedStructField& lf = *chain->leaf_field;
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  auto apply_phys_bit_lsb = [&](ir::IrLvalue& lv, int64_t phys_bit, uint32_t w) {
    if (phys_bit < 0 || phys_bit >= static_cast<int64_t>(lv.width)) {
      ComposeSliceOntoLval(lv, 0, w, MakeConstI64(phys_bit, loc));
    } else {
      ComposeSliceOntoLval(lv, static_cast<uint32_t>(phys_bit), w, nullptr);
    }
  };

  if (lf.unpacked_dims.empty()) {
    if (lf.packed_elem_width == 0u || idxs.size() != 1u) {
      return std::nullopt;
    }
    const OuterPackedDim dim = ResolveOuterPackedDim(*base, sidx, fb, current_pkg_ctx_);
    auto field_lv_res = LowerStructMemberChainLval(*chain, sidx, fb, loc, allow_const_ref);
    if (!field_lv_res.has_value()) {
      return Result<ir::IrLvalue>(std::unexpected(std::move(field_lv_res).error()));
    }
    ir::IrLvalue field_lv = std::move(*field_lv_res);
    if (auto cidx = EvalStaticI64(*idxs[0], eval_sidx, fb); cidx.has_value()) {
      apply_phys_bit_lsb(
          field_lv, SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, dim.elem_width),
          dim.elem_width);
    } else {
      auto idx_res = LowerExpr(*idxs[0], sidx, fb, nullptr, current_pkg_ctx_);
      if (!idx_res.has_value()) {
        return Result<ir::IrLvalue>(std::unexpected(std::move(idx_res).error()));
      }
      if (IsRealOperand(**idx_res, fb)) {
        return Result<ir::IrLvalue>(std::unexpected(Error::Make(
            ErrorCode::kElaboration, "real index is illegal in a packed select", idxs[0]->loc)));
      }
      ComposeSliceOntoLval(field_lv, 0, dim.elem_width,
                           BuildPackedBitLsbExpr(std::move(*idx_res), dim, 0, loc));
    }
    field_lv.is_signed = dim.elem_signed;
    return Result<ir::IrLvalue>(std::move(field_lv));
  }

  if (!HasFixedUnpackedDims(lf)) {
    const ir::HvlKind ck = StructFieldContainerHvlKind(lf);
    if (ck == ir::HvlKind::kQueue || ck == ir::HvlKind::kDynArray || ck == ir::HvlKind::kAssocArray)
      return LowerStructContainerIndexLval(*chain, idxs, sidx, fb, loc);
    return std::nullopt;
  }
  std::vector<uint64_t> strides;
  if (!ComputeUnpackedStrides(lf, strides)) {
    return std::nullopt;
  }
  const size_t nd = lf.unpacked_dims.size();
  const size_t k = std::min(idxs.size(), nd);
  StructArrayIndexHop leaf_hop{.field = &lf};
  leaf_hop.indices.assign(idxs.begin(), idxs.begin() + static_cast<std::ptrdiff_t>(k));
  chain->index_hops.push_back(std::move(leaf_hop));

  const bool is_leaf = (k == nd);
  const uint32_t res_w = is_leaf ? lf.packed_elem_width : static_cast<uint32_t>(strides[k - 1u]);
  chain->width = res_w;
  chain->is_signed = is_leaf && lf.is_signed;
  chain->four_state = lf.four_state;

  auto lv_res = LowerStructMemberChainLval(*chain, sidx, fb, loc, allow_const_ref,
                                           is_leaf ? base : nullptr);
  if (!lv_res.has_value()) {
    return Result<ir::IrLvalue>(std::unexpected(std::move(lv_res).error()));
  }
  ir::IrLvalue lv = std::move(*lv_res);
  if (!is_leaf) {
    lv.is_real = false;
    lv.hvl_kind = ir::HvlKind::kNone;
    lv.class_id = ClassId::Invalid();
    lv.covergroup_id = std::nullopt;
  }
  if (idxs.size() > nd) {
    if (lv.hvl_kind == ir::HvlKind::kString) {
      return Result<ir::IrLvalue>(std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      "indexed character write on unpacked struct string array element is "
                      "unsupported",
                      loc)));
    }
    if (lv.is_real) {
      return Result<ir::IrLvalue>(std::unexpected(
          Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", loc)));
    }
    for (size_t d = nd; d < idxs.size(); ++d) {
      const OuterPackedDim pdim = ElementPackedDimAt(lf, d - nd);
      if (auto cidx = EvalStaticI64(*idxs[d], eval_sidx, fb); cidx.has_value()) {
        apply_phys_bit_lsb(
            lv, SafePackedConstBitLsb(*cidx, pdim.dim_lsb, pdim.dim_descending, pdim.elem_width),
            pdim.elem_width);
      } else {
        auto bit_res = LowerExpr(*idxs[d], sidx, fb, nullptr, current_pkg_ctx_);
        if (!bit_res.has_value()) {
          return Result<ir::IrLvalue>(std::unexpected(std::move(bit_res).error()));
        }
        if (IsRealOperand(**bit_res, fb)) {
          return Result<ir::IrLvalue>(std::unexpected(Error::Make(
              ErrorCode::kElaboration, "real index is illegal in a packed select", idxs[d]->loc)));
        }
        ComposeSliceOntoLval(lv, 0, pdim.elem_width,
                             BuildPackedBitLsbExpr(std::move(*bit_res), pdim, 0, loc));
      }
      lv.is_signed = pdim.elem_signed;
    }
  }
  return Result<ir::IrLvalue>(std::move(lv));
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
        chain.has_value() && chain->leaf_field != nullptr &&
        chain->leaf_field->unpacked_dims.size() == depth &&
        chain->leaf_field->packed_elem_width > 0u &&
        (!chain->leaf_field->sub_fields.empty() ||
         (chain->leaf_field->is_packed && !chain->leaf_field->packed_dims.empty()))) {
      return make_field_rt(*chain->leaf_field, chain->leaf_field->packed_elem_width);
    }
    if (const lang::ResolvedType* base_rt = InferBaseStructType(lhs, sidx, fb);
        base_rt != nullptr && !base_rt->packed_dims.empty() && !base_rt->struct_fields.empty()) {
      const size_t urank = ComputeExprUnpackedRank(*base, sidx, fb);
      if (depth < urank || depth > urank + base_rt->packed_dims.size()) {
        return std::nullopt;
      }
      if (depth == urank) {
        return *base_rt;
      }
      lang::ResolvedType elem_rt = *base_rt;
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

bool StructFieldsMatch(const std::vector<lang::ResolvedStructField>& a,
                       const std::vector<lang::ResolvedStructField>& b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0u; i < a.size(); ++i) {
    if (a[i].name != b[i].name || a[i].width != b[i].width || a[i].is_signed != b[i].is_signed ||
        a[i].is_packed != b[i].is_packed || a[i].four_state != b[i].four_state ||
        a[i].is_real != b[i].is_real || a[i].is_shortreal != b[i].is_shortreal ||
        a[i].is_string != b[i].is_string || a[i].is_void != b[i].is_void ||
        a[i].is_union != b[i].is_union || a[i].unpacked_dims.size() != b[i].unpacked_dims.size()) {
      return false;
    }
    for (size_t d = 0u; d < a[i].unpacked_dims.size(); ++d) {
      if (a[i].unpacked_dims[d].kind != b[i].unpacked_dims[d].kind ||
          a[i].unpacked_dims[d].count != b[i].unpacked_dims[d].count) {
        return false;
      }
    }
    if (!StructFieldsMatch(a[i].sub_fields, b[i].sub_fields)) {
      return false;
    }
  }
  return true;
}

}  // namespace svpp::frontend::detail
