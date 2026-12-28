/**
 * @file lower_assignment_expr.cpp
 * @brief IEEE 1800-2023 §11.3.6 expression-context assignment (`(a = b)`) lowering and legality
 * checks.
 */
#include <algorithm>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {
namespace {

// Compound operators read the target as well as writing it. A dynamic index
// would need to be captured once before the read and reused for the write.
bool IsPackedTarget(const ir::SimDesign& design, const ir::IrLvalue& lhs) {
  if (lhs.is_real || lhs.hvl_kind != ir::HvlKind::kNone) {
    return false;
  }
  auto is_static_slice = [](const ir::OptionalBox<ir::BitSliceTarget>& sl) {
    for (const ir::BitSliceTarget* cur = sl ? &*sl : nullptr; cur != nullptr;
         cur = cur->parent.get()) {
      if (cur->lsb_expr != nullptr && !std::holds_alternative<ir::ConstExpr>(cur->lsb_expr->node)) {
        return false;
      }
    }
    return true;
  };
  if (const auto* signal = std::get_if<ir::SignalLval>(&lhs.target)) {
    return design.signals[signal->signal.Index()].net_kind == NetKind::kVar &&
           is_static_slice(signal->slice);
  }
  if (const auto* local = std::get_if<ir::LocalLval>(&lhs.target)) {
    return is_static_slice(local->slice);
  }
  if (const auto* concat = std::get_if<ir::ConcatLval>(&lhs.target)) {
    return std::ranges::all_of(concat->parts,
                               [&](const auto& part) { return IsPackedTarget(design, part); });
  }
  return false;
}

}  // namespace

Result<ir::IrExprPtr> Lowerer::LowerAssignmentExpr(const lang::AssignExpr& node,
                                                   std::optional<size_t> sidx,
                                                   LocalFrameBuilder* fb,
                                                   const std::string& pkg_ctx, SourceLoc loc) {
  if (!fb || fb->assignment_forbidden) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        "assignment expression outside an allowed procedural context (IEEE 1800-2023 §11.3.6)",
        loc));
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*node.lhs, sidx, fb));
  SVPP_RETURN_IF_ERROR(CheckEnumAssignment(lhs, *node.rhs, node.compound_op.has_value(), sidx, fb));
  if (!IsPackedTarget(design_, lhs)) {
    return std::unexpected(Error::Make(
        ErrorCode::kUnsupportedConstruct,
        "assignment expression requires a packed variable or concatenation with static selects",
        loc));
  }
  const auto* hint = InferLhsStructType(*node.lhs, sidx, fb);
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr rhs, LowerExpr(*node.rhs, sidx, fb, hint, pkg_ctx));
  if (node.compound_op) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr read, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
    rhs = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::BinaryIrExpr{.op = ConvertBinaryOp(*node.compound_op),
                                            .lhs = std::move(read),
                                            .rhs = std::move(rhs)},
                   .loc = loc});
  }
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::AssignmentIrExpr{.lhs = std::make_unique<ir::IrLvalue>(std::move(lhs)),
                                              .rhs = std::move(rhs)},
                 .loc = loc});
}

}  // namespace svpp::frontend::detail
