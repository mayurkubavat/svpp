/// @file expr_types.cpp
/// @brief Bottom-up O(N) expression type precomputation populating immutable
///        `IrExpr::{cached_width, cached_signed}` hints across processes and subprograms.

#include <algorithm>
#include <limits>
#include <type_traits>
#include <variant>

#include "svpp/ir/partition.hpp"

namespace svpp::ir {

namespace {

/// Precomputed self-determined expression type summary (`width == 0` = dynamic/uncacheable).
struct StaticTypeRes {
  uint32_t width = 0;  ///< `0` means dynamic/uncacheable.
  bool is_signed = false;
};

struct TypePrecompCtx {
  const SimDesign& design;
  const std::vector<LocalSlotMeta>* local_metas = nullptr;
  const ProcessTemplate* tmpl = nullptr;
};

void CacheLvalExprs(const TypePrecompCtx& ctx, IrLvalue& lv);

StaticTypeRes CacheExprType(const TypePrecompCtx& ctx, IrExpr& expr) {
  const SimDesign& design = ctx.design;
  const std::vector<LocalSlotMeta>* local_metas = ctx.local_metas;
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
          const uint64_t bits = static_cast<uint64_t>(std::max<size_t>(1u, node.value.size())) * 8u;
          if (bits > std::numeric_limits<uint32_t>::max()) {
            return {};
          }
          return {.width = static_cast<uint32_t>(bits), .is_signed = false};
        } else if constexpr (std::is_same_v<T, SignalReadExpr>) {
          if (IsTemplateSignalSlot(node.signal)) {
            if (ctx.tmpl == nullptr) {
              return {};
            }
            const uint32_t slot = TemplateSignalSlotIndex(node.signal);
            for (const TemplateSigSlotMeta& sm : ctx.tmpl->sig_slots) {
              if (sm.slot == slot) {
                return {.width = sm.width, .is_signed = sm.is_signed};
              }
            }
            return {};
          }
          if (!node.signal.IsValid() || node.signal.Index() >= design.signals.size()) {
            return {};
          }
          const SimSignal& s = design.signals[node.signal.Index()];
          if (s.hvl_kind != HvlKind::kNone || s.is_real) {
            return {};
          }
          return {.width = s.width, .is_signed = s.is_signed};
        } else if constexpr (std::is_same_v<T, LocalReadExpr>) {
          if (local_metas != nullptr && node.slot < local_metas->size()) {
            const LocalSlotMeta& lm = (*local_metas)[node.slot];
            if (lm.hvl_kind != HvlKind::kNone || lm.is_real || lm.width == 0u) {
              return {};
            }
            return {.width = lm.width, .is_signed = lm.is_signed};
          }
          if (node.width == 0u) {
            return {};
          }
          return {.width = node.width, .is_signed = node.is_signed};
        } else if constexpr (std::is_same_v<T, ArrayReadExpr>) {
          for (IrExprPtr& idx : node.indices) {
            if (idx != nullptr) {
              (void)CacheExprType(ctx, *idx);
            }
          }
          if (IsTemplateArraySlot(node.array)) {
            if (ctx.tmpl == nullptr) {
              return {};
            }
            const uint32_t slot = TemplateArraySlotIndex(node.array);
            for (const TemplateArrSlotMeta& am : ctx.tmpl->arr_slots) {
              if (am.slot == slot) {
                return {.width = am.elem_width, .is_signed = am.elem_signed};
              }
            }
            return {};
          }
          if (!node.array.IsValid() || node.array.Index() >= design.arrays.size()) {
            return {};
          }
          const SimArray& a = design.arrays[node.array.Index()];
          if (a.hvl_elem_kind != HvlKind::kNone || a.elem_is_real) {
            return {};
          }
          return {.width = a.elem_width, .is_signed = a.elem_signed};
        } else if constexpr (std::is_same_v<T, SliceIrExpr>) {
          if (node.base != nullptr) {
            (void)CacheExprType(ctx, *node.base);
          }
          if (node.lsb_expr != nullptr) {
            (void)CacheExprType(ctx, *node.lsb_expr);
          }
          if (node.is_real || node.is_string) {
            return {};
          }
          return {.width = node.width, .is_signed = node.result_signed};
        } else if constexpr (std::is_same_v<T, ConcatIrExpr>) {
          uint64_t sum = 0;
          bool ok = true;
          for (IrExprPtr& p : node.parts) {
            if (p == nullptr) {
              continue;
            }
            if (const auto* rep = std::get_if<ReplicateIrExpr>(&p->node);
                rep != nullptr && rep->count == 0u && rep->dyn_count == nullptr) {
              continue;
            }
            const StaticTypeRes pt = CacheExprType(ctx, *p);
            if (pt.width == 0u) {
              ok = false;
            } else {
              sum += pt.width;
              if (sum > std::numeric_limits<uint32_t>::max()) {
                ok = false;
              }
            }
          }
          return ok ? StaticTypeRes{.width = std::max<uint32_t>(1u, static_cast<uint32_t>(sum)),
                                    .is_signed = false}
                    : StaticTypeRes{};
        } else if constexpr (std::is_same_v<T, ReplicateIrExpr>) {
          if (node.dyn_count != nullptr) {
            (void)CacheExprType(ctx, *node.dyn_count);
            for (IrExprPtr& p : node.parts) {
              if (p != nullptr) {
                (void)CacheExprType(ctx, *p);
              }
            }
            return {};
          }
          uint64_t sum = 0;
          bool ok = true;
          for (IrExprPtr& p : node.parts) {
            if (p == nullptr) {
              continue;
            }
            const StaticTypeRes pt = CacheExprType(ctx, *p);
            if (pt.width == 0u) {
              ok = false;
            } else {
              sum += pt.width;
              if (sum > std::numeric_limits<uint32_t>::max()) {
                ok = false;
              }
            }
          }
          if (!ok || node.count == 0u) {
            return {};
          }
          const uint64_t total = sum * static_cast<uint64_t>(node.count);
          if (total > std::numeric_limits<uint32_t>::max()) {
            return {};
          }
          return {.width = std::max<uint32_t>(1u, static_cast<uint32_t>(total)),
                  .is_signed = false};
        } else if constexpr (std::is_same_v<T, InsideIrExpr>) {
          if (node.value != nullptr) {
            (void)CacheExprType(ctx, *node.value);
          }
          for (InsideIrRange& r : node.ranges) {
            if (r.low != nullptr) {
              (void)CacheExprType(ctx, *r.low);
            }
            if (r.high != nullptr) {
              (void)CacheExprType(ctx, *r.high);
            }
          }
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, AssignmentIrExpr>) {
          if (node.lhs != nullptr) {
            CacheLvalExprs(ctx, *node.lhs);
          }
          if (node.rhs != nullptr) {
            (void)CacheExprType(ctx, *node.rhs);
          }
          if (node.lhs == nullptr || node.lhs->is_real || node.lhs->hvl_kind != HvlKind::kNone) {
            return {};
          }
          return {.width = node.lhs->width, .is_signed = node.lhs->is_signed};
        } else if constexpr (std::is_same_v<T, UnaryIrExpr>) {
          if (node.incdec_lval != nullptr) {
            CacheLvalExprs(ctx, *node.incdec_lval);
          }
          const StaticTypeRes ot =
              node.operand != nullptr ? CacheExprType(ctx, *node.operand) : StaticTypeRes{};
          if (node.op == IrUnaryOp::kPlus || node.op == IrUnaryOp::kMinus ||
              node.op == IrUnaryOp::kBitNot || node.op == IrUnaryOp::kPostInc ||
              node.op == IrUnaryOp::kPreInc || node.op == IrUnaryOp::kPostDec ||
              node.op == IrUnaryOp::kPreDec) {
            return ot;
          }
          return {.width = 1u, .is_signed = false};
        } else if constexpr (std::is_same_v<T, BinaryIrExpr>) {
          const StaticTypeRes lt =
              node.lhs != nullptr ? CacheExprType(ctx, *node.lhs) : StaticTypeRes{};
          const StaticTypeRes rt =
              node.rhs != nullptr ? CacheExprType(ctx, *node.rhs) : StaticTypeRes{};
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
            (void)CacheExprType(ctx, *node.cond);
          }
          const StaticTypeRes tt =
              node.then_expr != nullptr ? CacheExprType(ctx, *node.then_expr) : StaticTypeRes{};
          const StaticTypeRes et =
              node.else_expr != nullptr ? CacheExprType(ctx, *node.else_expr) : StaticTypeRes{};
          if (tt.width == 0u || et.width == 0u) {
            return {};
          }
          return {.width = std::max(tt.width, et.width), .is_signed = tt.is_signed && et.is_signed};
        } else if constexpr (std::is_same_v<T, CastIrExpr>) {
          const StaticTypeRes inner =
              node.operand != nullptr ? CacheExprType(ctx, *node.operand) : StaticTypeRes{};
          if (node.to_real || node.from_real_to_int || node.to_string || node.to_string_id) {
            return {};
          }
          const uint32_t w = node.target_width > 0u ? node.target_width : inner.width;
          if (w == 0u) {
            return {};
          }
          return {.width = w, .is_signed = node.target_signed.value_or(inner.is_signed)};
        } else if constexpr (std::is_same_v<T, SysFuncIrExpr> ||
                             std::is_same_v<T, FuncCallIrExpr>) {
          for (IrExprPtr& a : node.args) {
            if (a != nullptr) {
              (void)CacheExprType(ctx, *a);
            }
          }
          for (std::optional<IrLvalue>& lv : node.arg_lvals) {
            if (lv.has_value()) {
              CacheLvalExprs(ctx, *lv);
            }
          }
          return {};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<HvlMethodCallIrExpr>>) {
          if (node == nullptr) {
            return {};
          }
          if (node->receiver != nullptr) {
            (void)CacheExprType(ctx, *node->receiver);
          }
          for (IrExprPtr& a : node->args) {
            if (a != nullptr) {
              (void)CacheExprType(ctx, *a);
            }
          }
          for (std::optional<IrLvalue>& lv : node->arg_lvals) {
            if (lv.has_value()) {
              CacheLvalExprs(ctx, *lv);
            }
          }
          return {};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<HvlNewIrExpr>>) {
          if (node == nullptr) {
            return {};
          }
          if (node->size_or_bound != nullptr) {
            (void)CacheExprType(ctx, *node->size_or_bound);
          }
          for (IrExprPtr& a : node->args) {
            if (a != nullptr) {
              (void)CacheExprType(ctx, *a);
            }
          }
          return {};
        } else if constexpr (std::is_same_v<T, HvlIndexReadIrExpr>) {
          if (node.handle_expr != nullptr) {
            (void)CacheExprType(ctx, *node.handle_expr);
          }
          if (node.key_expr != nullptr) {
            (void)CacheExprType(ctx, *node.key_expr);
          }
          return {};
        } else if constexpr (std::is_same_v<T, ObjFieldReadIrExpr>) {
          if (node.obj_expr != nullptr) {
            (void)CacheExprType(ctx, *node.obj_expr);
          }
          return {};
        } else if constexpr (std::is_same_v<T, ScopeArrayIndexIrExpr>) {
          if (node.index_expr != nullptr) {
            (void)CacheExprType(ctx, *node.index_expr);
          }
          return {};
        } else if constexpr (std::is_same_v<T, StreamIrExpr>) {
          if (node.slice_size_expr != nullptr) {
            (void)CacheExprType(ctx, *node.slice_size_expr);
          }
          for (StreamIrItem& it : node.items) {
            if (it.expr != nullptr) {
              (void)CacheExprType(ctx, *it.expr);
            }
          }
          return {};
        } else if constexpr (std::is_same_v<T, ArrayMethodIrExpr>) {
          if (node.collection_expr != nullptr) {
            (void)CacheExprType(ctx, *node.collection_expr);
          }
          if (node.with_expr != nullptr) {
            (void)CacheExprType(ctx, *node.with_expr);
          }
          return {};
        } else if constexpr (std::is_same_v<T, std::unique_ptr<CollectionLitIrExpr>>) {
          if (node != nullptr) {
            for (IrExprPtr& el : node->elems) {
              if (el != nullptr) {
                (void)CacheExprType(ctx, *el);
              }
            }
          }
          return {};
        } else {
          return {};
        }
      },
      expr.node);
  expr.cached_width = res.width;
  expr.cached_signed = res.is_signed;
  return res;
}

void CacheSliceExprs(const TypePrecompCtx& ctx, BitSliceTarget& slice) {
  for (BitSliceTarget* cur = &slice; cur != nullptr; cur = cur->parent.get()) {
    if (cur->lsb_expr != nullptr) {
      (void)CacheExprType(ctx, *cur->lsb_expr);
    }
  }
}

void CacheLvalExprs(const TypePrecompCtx& ctx, IrLvalue& lv) {
  std::visit(
      [&](auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, SignalLval> || std::is_same_v<T, LocalLval>) {
          if (target.slice.has_value()) {
            CacheSliceExprs(ctx, *target.slice);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayLval>>) {
          if (target == nullptr) {
            return;
          }
          for (IrExprPtr& idx : target->indices) {
            if (idx != nullptr) {
              (void)CacheExprType(ctx, *idx);
            }
          }
          if (target->slice.has_value()) {
            CacheSliceExprs(ctx, *target->slice);
          }
        } else if constexpr (std::is_same_v<T, ConcatLval>) {
          for (IrLvalue& part : target.parts) {
            CacheLvalExprs(ctx, part);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<HvlIndexLval>>) {
          if (target == nullptr) {
            return;
          }
          if (target->handle_expr != nullptr) {
            (void)CacheExprType(ctx, *target->handle_expr);
          }
          if (target->key_expr != nullptr) {
            (void)CacheExprType(ctx, *target->key_expr);
          }
          if (target->slice.has_value()) {
            CacheSliceExprs(ctx, *target->slice);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ObjFieldLval>>) {
          if (target == nullptr) {
            return;
          }
          if (target->obj_expr != nullptr) {
            (void)CacheExprType(ctx, *target->obj_expr);
          }
          if (target->slice.has_value()) {
            CacheSliceExprs(ctx, *target->slice);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<StreamLval>>) {
          if (target == nullptr) {
            return;
          }
          if (target->slice_size_expr != nullptr) {
            (void)CacheExprType(ctx, *target->slice_size_expr);
          }
          for (StreamLvalItem& it : target->items) {
            if (it.lval != nullptr) {
              CacheLvalExprs(ctx, *it.lval);
            }
          }
        }
      },
      lv.target);
}

void CacheStmtExprs(const TypePrecompCtx& ctx, IrStmt& stmt) {
  std::visit(
      [&](auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockIrStmt>) {
          for (IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              CacheStmtExprs(ctx, *s);
            }
          }
        } else if constexpr (std::is_same_v<T, AssignIrStmt>) {
          CacheLvalExprs(ctx, node.lhs);
          if (node.rhs != nullptr) {
            (void)CacheExprType(ctx, *node.rhs);
          }
          if (node.intra != nullptr) {
            if (node.intra->delay != nullptr) {
              (void)CacheExprType(ctx, *node.intra->delay);
            }
            if (node.intra->cycle_delay != nullptr) {
              (void)CacheExprType(ctx, *node.intra->cycle_delay);
            }
          }
        } else if constexpr (std::is_same_v<T, ForceReleaseIrStmt>) {
          if (node.slice.has_value()) {
            CacheSliceExprs(ctx, *node.slice);
          }
          if (node.rhs != nullptr) {
            (void)CacheExprType(ctx, *node.rhs);
          }
        } else if constexpr (std::is_same_v<T, IfIrStmt>) {
          if (node.cond != nullptr) {
            (void)CacheExprType(ctx, *node.cond);
          }
          if (node.then_branch != nullptr) {
            CacheStmtExprs(ctx, *node.then_branch);
          }
          if (node.else_branch != nullptr) {
            CacheStmtExprs(ctx, *node.else_branch);
          }
        } else if constexpr (std::is_same_v<T, CaseIrStmt>) {
          if (node.selector != nullptr) {
            (void)CacheExprType(ctx, *node.selector);
          }
          for (CaseIrItem& item : node.items) {
            for (IrExprPtr& pat : item.patterns) {
              if (pat != nullptr) {
                (void)CacheExprType(ctx, *pat);
              }
            }
            if (item.body != nullptr) {
              CacheStmtExprs(ctx, *item.body);
            }
          }
        } else if constexpr (std::is_same_v<T, ForIrStmt>) {
          for (IrStmtPtr& s : node.init) {
            if (s != nullptr) {
              CacheStmtExprs(ctx, *s);
            }
          }
          if (node.cond != nullptr) {
            (void)CacheExprType(ctx, *node.cond);
          }
          for (IrStmtPtr& s : node.step) {
            if (s != nullptr) {
              CacheStmtExprs(ctx, *s);
            }
          }
          if (node.body != nullptr) {
            CacheStmtExprs(ctx, *node.body);
          }
        } else if constexpr (std::is_same_v<T, WhileIrStmt> || std::is_same_v<T, WaitCondIrStmt>) {
          if (node.cond != nullptr) {
            (void)CacheExprType(ctx, *node.cond);
          }
          if (node.body != nullptr) {
            CacheStmtExprs(ctx, *node.body);
          }
        } else if constexpr (std::is_same_v<T, RepeatIrStmt>) {
          if (node.count != nullptr) {
            (void)CacheExprType(ctx, *node.count);
          }
          if (node.body != nullptr) {
            CacheStmtExprs(ctx, *node.body);
          }
        } else if constexpr (std::is_same_v<T, DelayIrStmt>) {
          if (node.delay != nullptr) {
            (void)CacheExprType(ctx, *node.delay);
          }
          if (node.body != nullptr) {
            CacheStmtExprs(ctx, *node.body);
          }
        } else if constexpr (std::is_same_v<T, EventWaitIrStmt>) {
          for (Sensitivity& ev : node.events) {
            if (ev.iff_expr != nullptr) {
              (void)CacheExprType(ctx, *ev.iff_expr);
            }
          }
          for (DynamicSensitivity& dev : node.dynamic_events) {
            if (dev.target_expr != nullptr) {
              (void)CacheExprType(ctx, *dev.target_expr);
            }
            if (dev.iff_expr != nullptr) {
              (void)CacheExprType(ctx, *dev.iff_expr);
            }
          }
          if (node.body != nullptr) {
            CacheStmtExprs(ctx, *node.body);
          }
        } else if constexpr (std::is_same_v<T, ForeverIrStmt> ||
                             std::is_same_v<T, WaitEventHandleIrStmt>) {
          if (node.body != nullptr) {
            CacheStmtExprs(ctx, *node.body);
          }
        } else if constexpr (std::is_same_v<T, CycleDelayIrStmt>) {
          if (node.cycles != nullptr) {
            (void)CacheExprType(ctx, *node.cycles);
          }
          if (node.body != nullptr) {
            CacheStmtExprs(ctx, *node.body);
          }
        } else if constexpr (std::is_same_v<T, TaskCallIrStmt>) {
          for (IrExprPtr& a : node.args) {
            if (a != nullptr) {
              (void)CacheExprType(ctx, *a);
            }
          }
          for (std::optional<IrLvalue>& lv : node.arg_lvals) {
            if (lv.has_value()) {
              CacheLvalExprs(ctx, *lv);
            }
          }
        } else if constexpr (std::is_same_v<T, ReturnIrStmt>) {
          if (node.value != nullptr) {
            (void)CacheExprType(ctx, *node.value);
          }
        } else if constexpr (std::is_same_v<T, DisplayIrStmt> ||
                             std::is_same_v<T, TimeSysTaskIrStmt>) {
          for (IrExprPtr& a : node.args) {
            if (a != nullptr) {
              (void)CacheExprType(ctx, *a);
            }
          }
        } else if constexpr (std::is_same_v<T, ReadMemIrStmt>) {
          if (node.filename_expr != nullptr) {
            (void)CacheExprType(ctx, *node.filename_expr);
          }
          if (node.start_expr != nullptr) {
            (void)CacheExprType(ctx, *node.start_expr);
          }
          if (node.finish_expr != nullptr) {
            (void)CacheExprType(ctx, *node.finish_expr);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<AssertIrStmt>>) {
          if (node != nullptr) {
            if (node->cond != nullptr) {
              (void)CacheExprType(ctx, *node->cond);
            }
            if (node->pass_stmt != nullptr) {
              CacheStmtExprs(ctx, *node->pass_stmt);
            }
            if (node->fail_stmt != nullptr) {
              CacheStmtExprs(ctx, *node->fail_stmt);
            }
          }
        } else if constexpr (std::is_same_v<T, ExpectIrStmt>) {
          if (node.pass_stmt != nullptr) {
            CacheStmtExprs(ctx, *node.pass_stmt);
          }
          if (node.fail_stmt != nullptr) {
            CacheStmtExprs(ctx, *node.fail_stmt);
          }
        } else if constexpr (std::is_same_v<T, AssertControlIrStmt>) {
          if (node.control_type != nullptr) {
            (void)CacheExprType(ctx, *node.control_type);
          }
          if (node.assertion_type != nullptr) {
            (void)CacheExprType(ctx, *node.assertion_type);
          }
          if (node.directive_type != nullptr) {
            (void)CacheExprType(ctx, *node.directive_type);
          }
          if (node.levels != nullptr) {
            (void)CacheExprType(ctx, *node.levels);
          }
        } else if constexpr (std::is_same_v<T, ForkIrStmt>) {
          for (IrStmtPtr& b : node.branches) {
            if (b != nullptr) {
              CacheStmtExprs(ctx, *b);
            }
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<CastIrStmt>>) {
          if (node != nullptr) {
            CacheLvalExprs(ctx, node->dest);
            if (node->src != nullptr) {
              (void)CacheExprType(ctx, *node->src);
            }
          }
        } else if constexpr (std::is_same_v<T, FileIoIrStmt>) {
          if (node.fd_expr != nullptr) {
            (void)CacheExprType(ctx, *node.fd_expr);
          }
          for (IrExprPtr& a : node.args) {
            if (a != nullptr) {
              (void)CacheExprType(ctx, *a);
            }
          }
          for (std::optional<IrLvalue>& lv : node.arg_lvals) {
            if (lv.has_value()) {
              CacheLvalExprs(ctx, *lv);
            }
          }
        } else if constexpr (std::is_same_v<T, TriggerEventIrStmt>) {
          if (node.event_expr != nullptr) {
            (void)CacheExprType(ctx, *node.event_expr);
          }
          if (node.delay != nullptr) {
            (void)CacheExprType(ctx, *node.delay);
          }
        } else if constexpr (std::is_same_v<T, WaitOrderIrStmt>) {
          for (IrExprPtr& e : node.events) {
            if (e != nullptr) {
              (void)CacheExprType(ctx, *e);
            }
          }
          if (node.pass_stmt != nullptr) {
            CacheStmtExprs(ctx, *node.pass_stmt);
          }
          if (node.fail_stmt != nullptr) {
            CacheStmtExprs(ctx, *node.fail_stmt);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<HvlMethodCallIrStmt>>) {
          if (node != nullptr) {
            if (node->receiver != nullptr) {
              (void)CacheExprType(ctx, *node->receiver);
            }
            if (node->receiver_lval.has_value()) {
              CacheLvalExprs(ctx, *node->receiver_lval);
            }
            for (IrExprPtr& a : node->args) {
              if (a != nullptr) {
                (void)CacheExprType(ctx, *a);
              }
            }
            for (std::optional<IrLvalue>& lv : node->arg_lvals) {
              if (lv.has_value()) {
                CacheLvalExprs(ctx, *lv);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, RandomizeIrStmt>) {
          if (node.expr != nullptr) {
            if (node.expr->receiver != nullptr) {
              (void)CacheExprType(ctx, *node.expr->receiver);
            }
            for (IrLvalue& lv : node.expr->std_targets) {
              CacheLvalExprs(ctx, lv);
            }
            for (auto& [k, v] : node.expr->captured_state) {
              if (v != nullptr) {
                (void)CacheExprType(ctx, *v);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, CrvModeIrStmt>) {
          if (node.obj_expr != nullptr) {
            (void)CacheExprType(ctx, *node.obj_expr);
          }
          if (node.value_expr != nullptr) {
            (void)CacheExprType(ctx, *node.value_expr);
          }
        } else if constexpr (std::is_same_v<T, CovDbIrStmt>) {
          if (node.path_expr != nullptr) {
            (void)CacheExprType(ctx, *node.path_expr);
          }
        } else if constexpr (std::is_same_v<T, ArrayMethodIrStmt>) {
          if (node.collection_expr != nullptr) {
            (void)CacheExprType(ctx, *node.collection_expr);
          }
          if (node.with_expr != nullptr) {
            (void)CacheExprType(ctx, *node.with_expr);
          }
        } else if constexpr (std::is_same_v<T, DumpControlIrStmt>) {
          if (node.path_or_stream_expr != nullptr) {
            (void)CacheExprType(ctx, *node.path_or_stream_expr);
          }
          if (node.level_or_limit_or_id_expr != nullptr) {
            (void)CacheExprType(ctx, *node.level_or_limit_or_id_expr);
          }
          if (node.label_or_status_expr != nullptr) {
            (void)CacheExprType(ctx, *node.label_or_status_expr);
          }
        } else if constexpr (std::is_same_v<T, HdlXmrOpIrStmt>) {
          if (node.arg0 != nullptr) {
            (void)CacheExprType(ctx, *node.arg0);
          }
          if (node.arg1 != nullptr) {
            (void)CacheExprType(ctx, *node.arg1);
          }
        }
      },
      stmt.node);
}

}  // namespace

void PrecomputeExprTypes(SimDesign& design) {
  for (ProcessTemplate& tmpl : design.process_templates) {
    const TypePrecompCtx ctx{.design = design, .local_metas = &tmpl.locals, .tmpl = &tmpl};
    if (tmpl.cont_rhs != nullptr) {
      (void)CacheExprType(ctx, *tmpl.cont_rhs);
    }
    if (tmpl.body != nullptr) {
      CacheStmtExprs(ctx, *tmpl.body);
    }
  }
  for (SimProcess& proc : design.processes) {
    if (proc.template_id.IsValid()) {
      continue;
    }
    const TypePrecompCtx ctx{.design = design, .local_metas = &proc.locals, .tmpl = nullptr};
    if (proc.cont_rhs != nullptr) {
      (void)CacheExprType(ctx, *proc.cont_rhs);
    }
    if (proc.body != nullptr) {
      CacheStmtExprs(ctx, *proc.body);
    }
    if (proc.gate_spec.has_value()) {
      if (proc.gate_spec->data_expr != nullptr) {
        (void)CacheExprType(ctx, *proc.gate_spec->data_expr);
      }
      if (proc.gate_spec->ctrl_expr != nullptr) {
        (void)CacheExprType(ctx, *proc.gate_spec->ctrl_expr);
      }
      for (IrExprPtr& ex : proc.gate_spec->extra_inputs) {
        if (ex != nullptr) {
          (void)CacheExprType(ctx, *ex);
        }
      }
    }
  }
  for (SimSubprogram& sub : design.subprograms) {
    const TypePrecompCtx ctx{.design = design, .local_metas = &sub.locals, .tmpl = nullptr};
    for (IrStmtPtr& s : sub.body) {
      if (s != nullptr) {
        CacheStmtExprs(ctx, *s);
      }
    }
  }
}
}  // namespace svpp::ir
