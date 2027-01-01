/**
 * @file lower_process_template_walk.cpp
 * @brief Pure-local RTL eligibility predicate, subprogram purity check, and in-place
 *        concrete-ID-to-template-slot rewriter for `ProcessTemplate`.
 */
#include <cstdint>
#include <functional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

bool IsAllowedTemplateSysFunc(ir::SysFuncKind k) noexcept {
  switch (k) {
    case ir::SysFuncKind::kIsUnknown:
    case ir::SysFuncKind::kOneHot:
    case ir::SysFuncKind::kOneHot0:
    case ir::SysFuncKind::kCountOnes:
    case ir::SysFuncKind::kClog2:
    case ir::SysFuncKind::kSigned:
    case ir::SysFuncKind::kUnsigned:
    case ir::SysFuncKind::kBits:
      return true;
    default:
      return false;
  }
}

bool SubExprHasExternalRef(const ir::IrExpr& e);
bool SubStmtHasExternalRef(const ir::IrStmt& s);

bool SubSliceHasExternalRef(const ir::BitSliceTarget& sl) {
  for (const ir::BitSliceTarget* cur = &sl; cur != nullptr; cur = cur->parent.get()) {
    if (cur->lsb_expr != nullptr && SubExprHasExternalRef(*cur->lsb_expr))
      return true;
  }
  return false;
}

bool SubLvalHasExternalRef(const ir::IrLvalue& lv) {
  return std::visit(
      [](const auto& t) -> bool {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, ir::LocalLval>) {
          return t.slice.has_value() && SubSliceHasExternalRef(*t.slice);
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& p : t.parts) {
            if (SubLvalHasExternalRef(p))
              return true;
          }
          return false;
        } else {
          return true;
        }
      },
      lv.target);
}

bool SubExprHasExternalRef(const ir::IrExpr& e) {
  return std::visit(
      [](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return n.is_real;
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          return false;
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          return (n.incdec_lval != nullptr && SubLvalHasExternalRef(*n.incdec_lval)) ||
                 (n.operand != nullptr && SubExprHasExternalRef(*n.operand));
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          return (n.lhs != nullptr && SubExprHasExternalRef(*n.lhs)) ||
                 (n.rhs != nullptr && SubExprHasExternalRef(*n.rhs));
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          return (n.cond != nullptr && SubExprHasExternalRef(*n.cond)) ||
                 (n.then_expr != nullptr && SubExprHasExternalRef(*n.then_expr)) ||
                 (n.else_expr != nullptr && SubExprHasExternalRef(*n.else_expr));
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          for (const ir::IrExprPtr& p : n.parts) {
            if (p != nullptr && SubExprHasExternalRef(*p))
              return true;
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          if (n.dyn_count != nullptr && SubExprHasExternalRef(*n.dyn_count))
            return true;
          for (const ir::IrExprPtr& p : n.parts) {
            if (p != nullptr && SubExprHasExternalRef(*p))
              return true;
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return n.is_real || n.is_string || n.tag_check != nullptr ||
                 (n.base != nullptr && SubExprHasExternalRef(*n.base)) ||
                 (n.lsb_expr != nullptr && SubExprHasExternalRef(*n.lsb_expr));
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          return n.to_real || n.from_real_to_int || n.to_string || n.to_string_id ||
                 (n.operand != nullptr && SubExprHasExternalRef(*n.operand));
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          if (n.value != nullptr && SubExprHasExternalRef(*n.value))
            return true;
          for (const ir::InsideIrRange& r : n.ranges) {
            if ((r.low != nullptr && SubExprHasExternalRef(*r.low)) ||
                (r.high != nullptr && SubExprHasExternalRef(*r.high)))
              return true;
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          if (!IsAllowedTemplateSysFunc(n.kind))
            return true;
          for (const ir::IrExprPtr& a : n.args) {
            if (a != nullptr && SubExprHasExternalRef(*a))
              return true;
          }
          for (const auto& lv : n.arg_lvals) {
            if (lv.has_value())
              return true;
          }
          return false;
        } else {
          return true;
        }
      },
      e.node);
}

bool SubStmtHasExternalRef(const ir::IrStmt& s) {
  return std::visit(
      [](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::NopStmt> || std::is_same_v<T, ir::BreakIrStmt> ||
                      std::is_same_v<T, ir::ContinueIrStmt>) {
          return false;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : n.stmts) {
            if (st != nullptr && SubStmtHasExternalRef(*st))
              return true;
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          return n.non_blocking || n.HasIntraTiming() || n.rhs == nullptr ||
                 SubLvalHasExternalRef(n.lhs) || SubExprHasExternalRef(*n.rhs);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          return (n.cond == nullptr || SubExprHasExternalRef(*n.cond)) ||
                 (n.then_branch != nullptr && SubStmtHasExternalRef(*n.then_branch)) ||
                 (n.else_branch != nullptr && SubStmtHasExternalRef(*n.else_branch));
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          if (n.selector == nullptr || SubExprHasExternalRef(*n.selector))
            return true;
          for (const ir::CaseIrItem& it : n.items) {
            for (const ir::IrExprPtr& pat : it.patterns) {
              if (pat != nullptr && SubExprHasExternalRef(*pat))
                return true;
            }
            if (it.body != nullptr && SubStmtHasExternalRef(*it.body))
              return true;
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : n.init) {
            if (st != nullptr && SubStmtHasExternalRef(*st))
              return true;
          }
          if (n.cond != nullptr && SubExprHasExternalRef(*n.cond))
            return true;
          for (const ir::IrStmtPtr& st : n.step) {
            if (st != nullptr && SubStmtHasExternalRef(*st))
              return true;
          }
          return n.body != nullptr && SubStmtHasExternalRef(*n.body);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          return (n.cond != nullptr && SubExprHasExternalRef(*n.cond)) ||
                 (n.body != nullptr && SubStmtHasExternalRef(*n.body));
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          return (n.count != nullptr && SubExprHasExternalRef(*n.count)) ||
                 (n.body != nullptr && SubStmtHasExternalRef(*n.body));
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          return n.value != nullptr && SubExprHasExternalRef(*n.value);
        } else {
          return true;
        }
      },
      s.node);
}

struct TemplateCheckCtx {
  const ir::SimDesign& design;
  const std::unordered_map<uint32_t, uint32_t>& sig_to_slot;
  const std::unordered_map<uint32_t, uint32_t>& arr_to_slot;
  size_t num_locals = 0;
  const std::function<bool(uint32_t)>& is_pure_sub;
  std::unordered_set<uint32_t>& used_sig_slots;
  std::unordered_set<uint32_t>& used_arr_slots;

  bool CheckSig(SignalId sid) {
    if (!sid.IsValid() || sid.Index() >= design.signals.size())
      return false;
    const auto it = sig_to_slot.find(sid.raw);
    if (it == sig_to_slot.end())
      return false;
    const ir::SimSignal& s = design.signals[sid.Index()];
    if (s.hvl_kind != ir::HvlKind::kNone || s.is_real || s.is_user_nettype)
      return false;
    used_sig_slots.insert(it->second);
    return true;
  }

  bool CheckArr(ArrayId aid) {
    if (!aid.IsValid() || aid.Index() >= design.arrays.size())
      return false;
    const auto it = arr_to_slot.find(aid.raw);
    if (it == arr_to_slot.end())
      return false;
    if (design.arrays[aid.Index()].hvl_elem_kind != ir::HvlKind::kNone)
      return false;
    used_arr_slots.insert(it->second);
    return true;
  }

  bool CheckSlice(const ir::BitSliceTarget& sl) {
    for (const ir::BitSliceTarget* cur = &sl; cur != nullptr; cur = cur->parent.get()) {
      if (cur->lsb_expr != nullptr && !CheckExpr(*cur->lsb_expr))
        return false;
    }
    return true;
  }

  bool CheckLval(const ir::IrLvalue& lv) {
    if (lv.hvl_kind != ir::HvlKind::kNone || lv.is_real)
      return false;
    return std::visit(
        [&](const auto& t) -> bool {
          using T = std::decay_t<decltype(t)>;
          if constexpr (std::is_same_v<T, ir::SignalLval>) {
            return t.clocking == nullptr && CheckSig(t.signal) &&
                   (!t.slice.has_value() || CheckSlice(*t.slice));
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
            if (t == nullptr || !CheckArr(t->array))
              return false;
            for (const ir::IrExprPtr& idx : t->indices) {
              if (idx != nullptr && !CheckExpr(*idx))
                return false;
            }
            return !t->slice.has_value() || CheckSlice(*t->slice);
          } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
            return t.slot < num_locals && (!t.slice.has_value() || CheckSlice(*t.slice));
          } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
            for (const ir::IrLvalue& p : t.parts) {
              if (!CheckLval(p))
                return false;
            }
            return true;
          } else {
            return false;
          }
        },
        lv.target);
  }

  bool CheckExpr(const ir::IrExpr& e) {
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::ConstExpr>) {
            return !n.is_real;
          } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            return CheckSig(n.signal);
          } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
            return n.slot < num_locals;
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            if (!CheckArr(n.array))
              return false;
            for (const ir::IrExprPtr& idx : n.indices) {
              if (idx != nullptr && !CheckExpr(*idx))
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
            return n.lhs != nullptr && n.rhs != nullptr && CheckLval(*n.lhs) && CheckExpr(*n.rhs);
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            return (n.incdec_lval == nullptr || CheckLval(*n.incdec_lval)) &&
                   (n.operand == nullptr || CheckExpr(*n.operand));
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            return (n.lhs == nullptr || CheckExpr(*n.lhs)) &&
                   (n.rhs == nullptr || CheckExpr(*n.rhs));
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            return (n.cond == nullptr || CheckExpr(*n.cond)) &&
                   (n.then_expr == nullptr || CheckExpr(*n.then_expr)) &&
                   (n.else_expr == nullptr || CheckExpr(*n.else_expr));
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            for (const ir::IrExprPtr& p : n.parts) {
              if (p != nullptr && !CheckExpr(*p))
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            if (n.dyn_count != nullptr && !CheckExpr(*n.dyn_count))
              return false;
            for (const ir::IrExprPtr& p : n.parts) {
              if (p != nullptr && !CheckExpr(*p))
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            return !n.is_real && !n.is_string && n.tag_check == nullptr &&
                   (n.base == nullptr || CheckExpr(*n.base)) &&
                   (n.lsb_expr == nullptr || CheckExpr(*n.lsb_expr));
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            return !n.to_real && !n.from_real_to_int && !n.to_string && !n.to_string_id &&
                   (n.operand == nullptr || CheckExpr(*n.operand));
          } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
            if (n.value != nullptr && !CheckExpr(*n.value))
              return false;
            for (const ir::InsideIrRange& r : n.ranges) {
              if ((r.low != nullptr && !CheckExpr(*r.low)) ||
                  (r.high != nullptr && !CheckExpr(*r.high)))
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
            if (!IsAllowedTemplateSysFunc(n.kind))
              return false;
            for (const ir::IrExprPtr& a : n.args) {
              if (a != nullptr && !CheckExpr(*a))
                return false;
            }
            for (const auto& lv : n.arg_lvals) {
              if (lv.has_value())
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
            if (n.preserve_this || !is_pure_sub(n.subprogram_id))
              return false;
            for (const ir::IrExprPtr& a : n.args) {
              if (a != nullptr && !CheckExpr(*a))
                return false;
            }
            for (const auto& lv : n.arg_lvals) {
              if (lv.has_value())
                return false;
            }
            return true;
          } else {
            return false;
          }
        },
        e.node);
  }

  bool CheckStmt(const ir::IrStmt& s) {
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::NopStmt> || std::is_same_v<T, ir::BreakIrStmt> ||
                        std::is_same_v<T, ir::ContinueIrStmt>) {
            return true;
          } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const ir::IrStmtPtr& st : n.stmts) {
              if (st != nullptr && !CheckStmt(*st))
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            return !n.HasIntraTiming() && n.rhs != nullptr && CheckLval(n.lhs) && CheckExpr(*n.rhs);
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            return n.cond != nullptr && CheckExpr(*n.cond) &&
                   (n.then_branch == nullptr || CheckStmt(*n.then_branch)) &&
                   (n.else_branch == nullptr || CheckStmt(*n.else_branch));
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            if (n.selector == nullptr || !CheckExpr(*n.selector))
              return false;
            for (const ir::CaseIrItem& it : n.items) {
              for (const ir::IrExprPtr& pat : it.patterns) {
                if (pat != nullptr && !CheckExpr(*pat))
                  return false;
              }
              if (it.body != nullptr && !CheckStmt(*it.body))
                return false;
            }
            return true;
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            for (const ir::IrStmtPtr& st : n.init) {
              if (st != nullptr && !CheckStmt(*st))
                return false;
            }
            if (n.cond != nullptr && !CheckExpr(*n.cond))
              return false;
            for (const ir::IrStmtPtr& st : n.step) {
              if (st != nullptr && !CheckStmt(*st))
                return false;
            }
            return n.body == nullptr || CheckStmt(*n.body);
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
            return n.cond != nullptr && CheckExpr(*n.cond) &&
                   (n.body == nullptr || CheckStmt(*n.body));
          } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
            return n.count != nullptr && CheckExpr(*n.count) &&
                   (n.body == nullptr || CheckStmt(*n.body));
          } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
            if (!n.dynamic_events.empty() || n.sequence_monitor.has_value())
              return false;
            for (const ir::Sensitivity& ev : n.events) {
              if (!CheckSig(ev.signal) || ev.clocking_block_id.has_value())
                return false;
              if (ev.iff_expr != nullptr &&
                  (ev.iff_expr.use_count() != 1 || !CheckExpr(*ev.iff_expr)))
                return false;
            }
            for (const ArrayId aid : n.array_events) {
              if (!CheckArr(aid))
                return false;
            }
            return n.body == nullptr || CheckStmt(*n.body);
          } else {
            return false;
          }
        },
        s.node);
  }
};

struct TemplateRewriter {
  const std::unordered_map<uint32_t, uint32_t>& sig_to_slot;
  const std::unordered_map<uint32_t, uint32_t>& arr_to_slot;

  void RewriteSlice(ir::BitSliceTarget& sl) const {
    for (ir::BitSliceTarget* cur = &sl; cur != nullptr; cur = cur->parent.get()) {
      if (cur->lsb_expr != nullptr)
        RewriteExpr(*cur->lsb_expr);
    }
  }

  void RewriteLval(ir::IrLvalue& lv) const {
    std::visit(
        [&](auto& t) {
          using T = std::decay_t<decltype(t)>;
          if constexpr (std::is_same_v<T, ir::SignalLval>) {
            t.signal = ir::MakeTemplateSignalSlot(sig_to_slot.at(t.signal.raw));
            if (t.slice.has_value())
              RewriteSlice(*t.slice);
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
            if (t == nullptr)
              return;
            t->array = ir::MakeTemplateArraySlot(arr_to_slot.at(t->array.raw));
            for (ir::IrExprPtr& idx : t->indices) {
              if (idx != nullptr)
                RewriteExpr(*idx);
            }
            if (t->slice.has_value())
              RewriteSlice(*t->slice);
          } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
            if (t.slice.has_value())
              RewriteSlice(*t.slice);
          } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
            for (ir::IrLvalue& p : t.parts)
              RewriteLval(p);
          }
        },
        lv.target);
  }

  void RewriteExpr(ir::IrExpr& e) const {
    std::visit(
        [&](auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            n.signal = ir::MakeTemplateSignalSlot(sig_to_slot.at(n.signal.raw));
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            n.array = ir::MakeTemplateArraySlot(arr_to_slot.at(n.array.raw));
            for (ir::IrExprPtr& idx : n.indices) {
              if (idx != nullptr)
                RewriteExpr(*idx);
            }
          } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
            if (n.lhs != nullptr)
              RewriteLval(*n.lhs);
            if (n.rhs != nullptr)
              RewriteExpr(*n.rhs);
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            if (n.incdec_lval != nullptr)
              RewriteLval(*n.incdec_lval);
            if (n.operand != nullptr)
              RewriteExpr(*n.operand);
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            if (n.lhs != nullptr)
              RewriteExpr(*n.lhs);
            if (n.rhs != nullptr)
              RewriteExpr(*n.rhs);
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            if (n.cond != nullptr)
              RewriteExpr(*n.cond);
            if (n.then_expr != nullptr)
              RewriteExpr(*n.then_expr);
            if (n.else_expr != nullptr)
              RewriteExpr(*n.else_expr);
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            for (ir::IrExprPtr& p : n.parts) {
              if (p != nullptr)
                RewriteExpr(*p);
            }
          } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            if (n.dyn_count != nullptr)
              RewriteExpr(*n.dyn_count);
            for (ir::IrExprPtr& p : n.parts) {
              if (p != nullptr)
                RewriteExpr(*p);
            }
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            if (n.base != nullptr)
              RewriteExpr(*n.base);
            if (n.lsb_expr != nullptr)
              RewriteExpr(*n.lsb_expr);
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            if (n.operand != nullptr)
              RewriteExpr(*n.operand);
          } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
            if (n.value != nullptr)
              RewriteExpr(*n.value);
            for (ir::InsideIrRange& r : n.ranges) {
              if (r.low != nullptr)
                RewriteExpr(*r.low);
              if (r.high != nullptr)
                RewriteExpr(*r.high);
            }
          } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr> ||
                               std::is_same_v<T, ir::FuncCallIrExpr>) {
            for (ir::IrExprPtr& a : n.args) {
              if (a != nullptr)
                RewriteExpr(*a);
            }
          }
        },
        e.node);
  }

  void RewriteStmt(ir::IrStmt& s) const {
    std::visit(
        [&](auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (ir::IrStmtPtr& st : n.stmts) {
              if (st != nullptr)
                RewriteStmt(*st);
            }
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            RewriteLval(n.lhs);
            if (n.rhs != nullptr)
              RewriteExpr(*n.rhs);
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            if (n.cond != nullptr)
              RewriteExpr(*n.cond);
            if (n.then_branch != nullptr)
              RewriteStmt(*n.then_branch);
            if (n.else_branch != nullptr)
              RewriteStmt(*n.else_branch);
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            if (n.selector != nullptr)
              RewriteExpr(*n.selector);
            for (ir::CaseIrItem& it : n.items) {
              for (ir::IrExprPtr& pat : it.patterns) {
                if (pat != nullptr)
                  RewriteExpr(*pat);
              }
              if (it.body != nullptr)
                RewriteStmt(*it.body);
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            for (ir::IrStmtPtr& st : n.init) {
              if (st != nullptr)
                RewriteStmt(*st);
            }
            if (n.cond != nullptr)
              RewriteExpr(*n.cond);
            for (ir::IrStmtPtr& st : n.step) {
              if (st != nullptr)
                RewriteStmt(*st);
            }
            if (n.body != nullptr)
              RewriteStmt(*n.body);
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
            if (n.cond != nullptr)
              RewriteExpr(*n.cond);
            if (n.body != nullptr)
              RewriteStmt(*n.body);
          } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
            if (n.count != nullptr)
              RewriteExpr(*n.count);
            if (n.body != nullptr)
              RewriteStmt(*n.body);
          } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
            for (ir::Sensitivity& ev : n.events) {
              ev.signal = ir::MakeTemplateSignalSlot(sig_to_slot.at(ev.signal.raw));
              if (ev.iff_expr != nullptr)
                RewriteExpr(*ev.iff_expr);
            }
            for (ArrayId& aid : n.array_events) {
              aid = ir::MakeTemplateArraySlot(arr_to_slot.at(aid.raw));
            }
            if (n.body != nullptr)
              RewriteStmt(*n.body);
          }
        },
        s.node);
  }
};

}  // namespace

bool Lowerer::IsSubprogramTemplatePure(uint32_t sub_id) {
  if (const auto it = template_pure_subprograms_.find(sub_id);
      it != template_pure_subprograms_.end()) {
    return it->second;
  }
  if (sub_id >= design_.subprograms.size())
    return false;
  const ir::SimSubprogram& sub = design_.subprograms[sub_id];
  bool ok = !sub.owner_scope.IsValid() && !sub.is_task && !sub.is_dpi_import && !sub.returns_void &&
            !sub.return_is_real && !sub.return_is_shortreal;
  if (ok) {
    for (const ir::SubprogramArgMeta& arg : sub.args) {
      if (arg.dir != ir::ArgDir::kInput || arg.is_real || arg.is_shortreal || arg.is_open_array ||
          !arg.dpi_fixed_dims.empty()) {
        ok = false;
        break;
      }
    }
  }
  if (ok) {
    for (const ir::LocalSlotMeta& lm : sub.locals) {
      if (lm.hvl_kind != ir::HvlKind::kNone || lm.is_real || !lm.embedded_handle_offsets.empty()) {
        ok = false;
        break;
      }
    }
  }
  if (ok) {
    for (const ir::IrStmtPtr& st : sub.body) {
      if (st != nullptr && SubStmtHasExternalRef(*st)) {
        ok = false;
        break;
      }
    }
  }
  template_pure_subprograms_.emplace(sub_id, ok);
  return ok;
}

bool ValidateProcessTemplateCandidate(const ir::SimDesign& design, const ir::SimProcess& proc,
                                      const std::unordered_map<uint32_t, uint32_t>& sig_to_slot,
                                      const std::unordered_map<uint32_t, uint32_t>& arr_to_slot,
                                      const std::function<bool(uint32_t)>& is_pure_sub,
                                      std::unordered_set<uint32_t>& used_sig_slots,
                                      std::unordered_set<uint32_t>& used_arr_slots,
                                      uint32_t& net_target_slot, uint32_t& net_slice_lsb,
                                      uint32_t& net_width) {
  TemplateCheckCtx check{
      .design = design,
      .sig_to_slot = sig_to_slot,
      .arr_to_slot = arr_to_slot,
      .num_locals = proc.locals.size(),
      .is_pure_sub = is_pure_sub,
      .used_sig_slots = used_sig_slots,
      .used_arr_slots = used_arr_slots,
  };
  net_target_slot = 0u;
  net_slice_lsb = 0u;
  net_width = 0u;
  if (proc.kind == ir::SimProcessKind::kContinuousAssign) {
    if (proc.cont_net_target.has_value()) {
      if (proc.cont_rhs == nullptr || proc.body != nullptr ||
          !proc.cont_net_target->net.IsValid() ||
          proc.cont_net_target->net.Index() >= design.nets.size())
        return false;
      const ir::SimNet& net = design.nets[proc.cont_net_target->net.Index()];
      if (net.is_real || net.resolution_fn.has_value() || !check.CheckSig(net.signal) ||
          !check.CheckExpr(*proc.cont_rhs))
        return false;
      net_target_slot = sig_to_slot.at(net.signal.raw);
      net_slice_lsb = proc.cont_net_target->slice_lsb;
      net_width = proc.cont_net_target->width;
      return true;
    }
    return proc.body != nullptr && proc.cont_rhs == nullptr && check.CheckStmt(*proc.body);
  }
  return proc.body != nullptr && proc.cont_rhs == nullptr && !proc.cont_net_target.has_value() &&
         check.CheckStmt(*proc.body);
}

void RewriteProcessTemplateSlots(ir::SimProcess& proc,
                                 const std::unordered_map<uint32_t, uint32_t>& sig_to_slot,
                                 const std::unordered_map<uint32_t, uint32_t>& arr_to_slot) {
  const TemplateRewriter rewriter{.sig_to_slot = sig_to_slot, .arr_to_slot = arr_to_slot};
  if (proc.body != nullptr)
    rewriter.RewriteStmt(*proc.body);
  if (proc.cont_rhs != nullptr)
    rewriter.RewriteExpr(*proc.cont_rhs);
}

}  // namespace svpp::frontend::detail
