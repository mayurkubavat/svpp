// =============================================================================
// svpp_ir/src/expr_types.cpp — Bottom-Up O(N) Expression Type Precomputation
// =============================================================================
//
// Populates immutable `IrExpr::{cached_width, cached_signed}` hints once after
// lowering so runtime IEEE 1800 §11.6/§11.8 context-width inference runs in
// O(1) instead of O(N^2) on deep left-associative combinational expression trees.
// =============================================================================

#include <algorithm>
#include <type_traits>
#include <variant>

#include "svpp/ir/partition.hpp"

namespace svpp::ir {

namespace {

struct StaticTypeRes {
  uint32_t width = 0;  ///< `0` means dynamic/uncacheable.
  bool is_signed = false;
};

StaticTypeRes CacheExprType(const SimDesign& design, IrExpr& expr) {
  StaticTypeRes res = std::visit(
      [&](auto& node) -> StaticTypeRes {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ConstExpr>) {
          if (node.is_real) {
            return {};
          }
          return {.width = node.is_unsized_fill ? 1u : node.value.Width(),
                  .is_signed = node.is_unsized_fill ? false : node.value.IsSigned()};
        } else if constexpr (std::is_same_v<T, StringConstExpr>) {
          return {.width = static_cast<uint32_t>(std::max<size_t>(1u, node.value.size()) * 8u),
                  .is_signed = false};
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          if (!node.signal.IsValid() || node.signal.Index() >= design.signals.size()) {
            return {};
          }
          const SimSignal& s = design.signals[node.signal.Index()];
          if (s.hvl_kind != HvlKind::kNone || s.is_real) {
            return {};
          }
          return {.width = s.width, .is_signed = s.is_signed};
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          for (IrExprPtr& idx : node.indices) {
            if (idx != nullptr) {
              (void)CacheExprType(design, *idx);
            }
          }
          if (!node.array.IsValid() || node.array.Index() >= design.arrays.size()) {
            return {};
          }
          const SimArray& a = design.arrays[node.array.Index()];
          return {.width = a.elem_width, .is_signed = a.elem_signed};
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          if (node.base != nullptr) {
            (void)CacheExprType(design, *node.base);
          }
          if (node.lsb_expr != nullptr) {
            (void)CacheExprType(design, *node.lsb_expr);
          }
          return {.width = node.width, .is_signed = node.result_signed};
        } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
          uint32_t sum = 0;
          bool ok = true;
          for (IrExprPtr& p : node.parts) {
            if (p == nullptr) {
              continue;
            }
            if (const auto* rep = std::get_if<ReplicateIrExpr>(&p->node);
                rep != nullptr && rep->count == 0u && rep->dyn_count == nullptr) {
              continue;
            }
            const StaticTypeRes pt = CacheExprType(design, *p);
            if (pt.width == 0u) {
              ok = false;
            } else {
              sum += pt.width;
            }
          }
          return ok ? StaticTypeRes{.width = std::max<uint32_t>(1u, sum), .is_signed = false}
                    : StaticTypeRes{};
        } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
          if (node.dyn_count != nullptr) {
            (void)CacheExprType(design, *node.dyn_count);
            for (IrExprPtr& p : node.parts) {
              if (p != nullptr) {
                (void)CacheExprType(design, *p);
              }
            }
            return {};
          }
          uint32_t sum = 0;
          bool ok = true;
          for (IrExprPtr& p : node.parts) {
            if (p == nullptr) {
              continue;
            }
            const StaticTypeRes pt = CacheExprType(design, *p);
            if (pt.width == 0u) {
              ok = false;
            } else {
              sum += pt.width;
            }
          }
          if (!ok || node.count == 0u) {
            return {};
          }
          return {.width = std::max<uint32_t>(1u, sum * node.count), .is_signed = false};
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          if (node.value != nullptr) {
            (void)CacheExprType(design, *node.value);
          }
          for (InsideIrRange& r : node.ranges) {
            if (r.low != nullptr) {
              (void)CacheExprType(design, *r.low);
            }
            if (r.high != nullptr) {
              (void)CacheExprType(design, *r.high);
            }
          }
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, AssignmentIrExpr>) {
          (void)CacheExprType(design, *node.rhs);
          return {.width = node.lhs->width, .is_signed = node.lhs->is_signed};
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          const StaticTypeRes ot =
              node.operand != nullptr ? CacheExprType(design, *node.operand) : StaticTypeRes{};
          if (node.op == IrUnaryOp::kPlus || node.op == IrUnaryOp::kMinus ||
              node.op == IrUnaryOp::kBitNot || node.op == IrUnaryOp::kPostInc ||
              node.op == IrUnaryOp::kPreInc || node.op == IrUnaryOp::kPostDec ||
              node.op == IrUnaryOp::kPreDec) {
            return ot;
          }
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          const StaticTypeRes lt =
              node.lhs != nullptr ? CacheExprType(design, *node.lhs) : StaticTypeRes{};
          const StaticTypeRes rt =
              node.rhs != nullptr ? CacheExprType(design, *node.rhs) : StaticTypeRes{};
          switch (node.op) {
            case IrBinaryOp::kLogAnd:
            case IrBinaryOp::kLogOr:
            case IrBinaryOp::kImplies:
            case IrBinaryOp::kIff:
            case IrBinaryOp::kEq:
            case IrBinaryOp::kNeq:
            case IrBinaryOp::kCaseEq:
            case IrBinaryOp::kCaseNeq:
            case IrBinaryOp::kWildEq:
            case IrBinaryOp::kWildNeq:
            case IrBinaryOp::kLt:
            case IrBinaryOp::kLe:
            case IrBinaryOp::kGt:
            case IrBinaryOp::kGe:
              return {.width = 1u, .is_signed = false};
            case IrBinaryOp::kShl:
            case IrBinaryOp::kShr:
            case IrBinaryOp::kAShl:
            case IrBinaryOp::kAShr:
            case IrBinaryOp::kPow:
              return lt;
            default:
              if (lt.width == 0u || rt.width == 0u) {
                return {};
              }
              return {.width = std::max(lt.width, rt.width),
                      .is_signed = lt.is_signed && rt.is_signed};
          }
        } else if constexpr (std::is_same_v<T, TernaryIrExpr>) {
          if (node.cond != nullptr) {
            (void)CacheExprType(design, *node.cond);
          }
          const StaticTypeRes tt =
              node.then_expr != nullptr ? CacheExprType(design, *node.then_expr) : StaticTypeRes{};
          const StaticTypeRes et =
              node.else_expr != nullptr ? CacheExprType(design, *node.else_expr) : StaticTypeRes{};
          if (tt.width == 0u || et.width == 0u) {
            return {};
          }
          return {.width = std::max(tt.width, et.width), .is_signed = tt.is_signed && et.is_signed};
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          const StaticTypeRes inner =
              node.operand != nullptr ? CacheExprType(design, *node.operand) : StaticTypeRes{};
          if (node.to_real || node.from_real_to_int) {
            return {};
          }
          const uint32_t w = node.target_width > 0u ? node.target_width : inner.width;
          if (w == 0u) {
            return {};
          }
          return {.width = w, .is_signed = node.target_signed.value_or(inner.is_signed)};
        } else {
          return {};
        }
      },
      expr.node);
  expr.cached_width = res.width;
  expr.cached_signed = res.is_signed;
  return res;
}

void CacheLvalExprs(const SimDesign& design, IrLvalue& lv) {
  std::visit(
      [&](auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval> || std::is_same_v<T, LocalLval>) {
          if (target.slice.has_value() && target.slice->lsb_expr != nullptr) {
            (void)CacheExprType(design, *target.slice->lsb_expr);
          }
        } else if constexpr (std::is_same_v<T, ArrayLval>) {
          for (IrExprPtr& idx : target.indices) {
            if (idx != nullptr) {
              (void)CacheExprType(design, *idx);
            }
          }
          if (target.slice.has_value() && target.slice->lsb_expr != nullptr) {
            (void)CacheExprType(design, *target.slice->lsb_expr);
          }
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (IrLvalue& part : target.parts) {
            CacheLvalExprs(design, part);
          }
        }
      },
      lv.target);
}

void CacheStmtExprs(const SimDesign& design, IrStmt& stmt) {
  std::visit(
      [&](auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              CacheStmtExprs(design, *s);
            }
          }
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          CacheLvalExprs(design, node.lhs);
          if (node.rhs != nullptr) {
            (void)CacheExprType(design, *node.rhs);
          }
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          if (node.cond != nullptr) {
            (void)CacheExprType(design, *node.cond);
          }
          if (node.then_branch != nullptr) {
            CacheStmtExprs(design, *node.then_branch);
          }
          if (node.else_branch != nullptr) {
            CacheStmtExprs(design, *node.else_branch);
          }
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          if (node.selector != nullptr) {
            (void)CacheExprType(design, *node.selector);
          }
          for (CaseIrItem& item : node.items) {
            for (IrExprPtr& pat : item.patterns) {
              if (pat != nullptr) {
                (void)CacheExprType(design, *pat);
              }
            }
            if (item.body != nullptr) {
              CacheStmtExprs(design, *item.body);
            }
          }
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (IrStmtPtr& s : node.init) {
            if (s != nullptr) {
              CacheStmtExprs(design, *s);
            }
          }
          if (node.cond != nullptr) {
            (void)CacheExprType(design, *node.cond);
          }
          for (IrStmtPtr& s : node.step) {
            if (s != nullptr) {
              CacheStmtExprs(design, *s);
            }
          }
          if (node.body != nullptr) {
            CacheStmtExprs(design, *node.body);
          }
        } else if constexpr (std::is_same_v<T, WhileIrStmt> || std::is_same_v<T, RepeatIrStmt> ||
                             std::is_same_v<T, ForeverIrStmt> || std::is_same_v<T, DelayIrStmt> ||
                             std::is_same_v<T, EventWaitIrStmt> ||
                             std::is_same_v<T, WaitCondIrStmt>) {
          if (node.body != nullptr) {
            CacheStmtExprs(design, *node.body);
          }
        }
      },
      stmt.node);
}

}  // namespace

void PrecomputeExprTypes(SimDesign& design) {
  for (SimProcess& proc : design.processes) {
    if (proc.cont_rhs != nullptr) {
      (void)CacheExprType(design, *proc.cont_rhs);
    }
    if (proc.body != nullptr) {
      CacheStmtExprs(design, *proc.body);
    }
    if (proc.gate_spec.has_value()) {
      if (proc.gate_spec->data_expr != nullptr) {
        (void)CacheExprType(design, *proc.gate_spec->data_expr);
      }
      if (proc.gate_spec->ctrl_expr != nullptr) {
        (void)CacheExprType(design, *proc.gate_spec->ctrl_expr);
      }
      for (IrExprPtr& ex : proc.gate_spec->extra_inputs) {
        if (ex != nullptr) {
          (void)CacheExprType(design, *ex);
        }
      }
    }
  }
  for (SimSubprogram& sub : design.subprograms) {
    for (IrStmtPtr& s : sub.body) {
      if (s != nullptr) {
        CacheStmtExprs(design, *s);
      }
    }
  }
}
}  // namespace svpp::ir
