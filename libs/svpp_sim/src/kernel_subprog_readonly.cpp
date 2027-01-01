// =============================================================================
// kernel_subprog_readonly.cpp — Static Read-Only Input Analysis & Clone Elision
// =============================================================================

/// @file kernel_subprog_readonly.cpp
/// @brief Conservative interprocedural read-only analysis for non-`ref` `input`
///        HVL container parameters (`kDynArray`, `kQueue`, `kAssocArray`) and
///        metadata-checked call-entry clone elision (`CloneInputArgIfNeeded`).

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

constexpr uint8_t kKindBitDyn = 1u << 0;
constexpr uint8_t kKindBitQueue = 1u << 1;
constexpr uint8_t kKindBitAssoc = 1u << 2;
constexpr uint8_t kKindBitAll = kKindBitDyn | kKindBitQueue | kKindBitAssoc;

[[nodiscard]] constexpr bool IsTargetContainerKind(ir::HvlKind k) noexcept {
  return k == ir::HvlKind::kDynArray || k == ir::HvlKind::kQueue || k == ir::HvlKind::kAssocArray;
}

[[nodiscard]] constexpr uint8_t KindBit(ir::HvlKind k) noexcept {
  if (k == ir::HvlKind::kDynArray) return kKindBitDyn;
  if (k == ir::HvlKind::kQueue) return kKindBitQueue;
  if (k == ir::HvlKind::kAssocArray) return kKindBitAssoc;
  return 0u;
}

[[nodiscard]] constexpr uint8_t KindBitOrAll(ir::HvlKind k) noexcept {
  const uint8_t b = KindBit(k);
  return b != 0u ? b : kKindBitAll;
}

[[nodiscard]] bool IsNestedOrEmbedded(const ir::LocalSlotMeta& m) noexcept {
  return IsTargetContainerKind(m.hvl_elem_kind) || m.unpacked_dims.size() > 1u ||
         !m.embedded_handle_kinds.empty();
}

[[nodiscard]] bool IsReadOnlyContainerMethod(ir::HvlKind k, std::string_view m) noexcept {
  if (k == ir::HvlKind::kDynArray || k == ir::HvlKind::kQueue) {
    return m == "size" || m == "__foreach_size" || m == "__slice";
  }
  if (k == ir::HvlKind::kAssocArray) {
    return m == "size" || m == "__foreach_size" || m == "num" || m == "exists" || m == "first" ||
           m == "last" || m == "next" || m == "prev";
  }
  return false;
}

[[nodiscard]] bool IsMutatingContainerMethod(ir::HvlKind k, std::string_view m) noexcept {
  if (k == ir::HvlKind::kDynArray || k == ir::HvlKind::kAssocArray) return m == "delete";
  if (k == ir::HvlKind::kQueue) {
    return m == "push_back" || m == "push_front" || m == "pop_back" || m == "pop_front" ||
           m == "insert" || m == "delete";
  }
  return false;
}

[[nodiscard]] bool IsReadOnlyStringMethod(std::string_view m) noexcept {
  return m == "len" || m == "__foreach_size" || m == "toupper" || m == "tolower" ||
         m == "substr" || m == "atoi" || m == "atohex" || m == "atobin" || m == "atooct" ||
         m == "atoreal" || m == "compare" || m == "icompare" || m == "getc";
}

[[nodiscard]] bool IsMutatingStringMethod(std::string_view m) noexcept {
  return m == "itoa" || m == "hextoa" || m == "octtoa" || m == "bintoa" || m == "realtoa" ||
         m == "putc";
}

[[nodiscard]] bool IsReadOnlyEnumMethod(std::string_view m) noexcept {
  return m == "first" || m == "last" || m == "num" || m == "name" || m == "next" || m == "prev";
}

[[nodiscard]] bool IsMutatingArrayMethodKind(ir::ArrayMethodKind k) noexcept {
  return k == ir::ArrayMethodKind::kSort || k == ir::ArrayMethodKind::kRsort ||
         k == ir::ArrayMethodKind::kReverse || k == ir::ArrayMethodKind::kShuffle;
}

[[nodiscard]] bool ContainsArrayLval(const ir::IrLvalue& lv) noexcept {
  return std::visit(
      [](const auto& nd) -> bool {
        using T = std::decay_t<decltype(nd)>;
        if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) return nd != nullptr;
        else if constexpr (std::is_same_v<T, ir::ConcatLval>)
          return std::ranges::any_of(nd.parts, [](const auto& p) { return ContainsArrayLval(p); });
        else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>)
          return nd != nullptr && std::ranges::any_of(nd->items, [](const auto& it) {
                   return it.lval != nullptr && ContainsArrayLval(*it.lval);
                 });
        else
          return false;
      },
      lv.target);
}

struct CandidateArgSummary {
  uint32_t arg_idx = 0u;
  uint32_t local_slot = 0u;
  uint8_t reach_mask = 0u;
  bool nested_or_embedded = false;
  bool locally_mutated = false;
  std::vector<std::pair<uint32_t, uint32_t>> forwarded_calls;
};

struct SubprogSummary {
  bool has_local_suspend_or_fork = false;
  uint8_t local_mut_ext_kinds = 0u;
  std::vector<uint32_t> direct_callees;
  std::vector<CandidateArgSummary> candidates;
};

using UniqueFieldKindMap = std::unordered_map<std::string_view, int8_t>;

struct SubprogBodyAnalyzer {
  const ir::SimDesign& design;
  const ir::SimSubprogram& sub;
  const UniqueFieldKindMap& unique_field_kinds;
  SubprogSummary& summary;
  std::vector<int32_t> slot_to_cand;
  std::vector<uint8_t> slot_param_role;  // 0 = pure local, 1 = output, 2 = input/inout/ref.

  SubprogBodyAnalyzer(const ir::SimDesign& d, const ir::SimSubprogram& s,
                      const UniqueFieldKindMap& fkm, SubprogSummary& out)
      : design(d),
        sub(s),
        unique_field_kinds(fkm),
        summary(out),
        slot_to_cand(s.locals.size(), -1),
        slot_param_role(s.locals.size(), 0u) {
    for (size_t i = 0u; i < s.args.size(); ++i) {
      const ir::SubprogramArgMeta& am = s.args[i];
      if (am.local_slot >= s.locals.size()) continue;
      if (am.dir == ir::ArgDir::kOutput) {
        if (slot_param_role[am.local_slot] == 0u) slot_param_role[am.local_slot] = 1u;
        continue;
      }
      slot_param_role[am.local_slot] = 2u;
      const ir::LocalSlotMeta& lm = s.locals[am.local_slot];
      if (!s.is_dpi_import && am.dir == ir::ArgDir::kInput && IsTargetContainerKind(lm.hvl_kind)) {
        if (slot_to_cand[am.local_slot] >= 0) {
          summary.candidates[static_cast<size_t>(slot_to_cand[am.local_slot])].locally_mutated =
              true;
          continue;
        }
        const bool nested = IsNestedOrEmbedded(lm);
        slot_to_cand[am.local_slot] = static_cast<int32_t>(summary.candidates.size());
        summary.candidates.push_back(CandidateArgSummary{
            .arg_idx = static_cast<uint32_t>(i),
            .local_slot = am.local_slot,
            .reach_mask = nested ? kKindBitAll : KindBit(lm.hvl_kind),
            .nested_or_embedded = nested,
        });
      }
    }
  }

  [[nodiscard]] bool IsOwnedLocalSlot(uint32_t slot) const noexcept {
    return slot < slot_param_role.size() && slot_param_role[slot] <= 1u;
  }
  [[nodiscard]] bool IsOwnedContainerLocalSlot(uint32_t slot) const noexcept {
    return IsOwnedLocalSlot(slot) && slot < sub.locals.size() &&
           IsTargetContainerKind(sub.locals[slot].hvl_kind);
  }
  void MarkSlotMutated(uint32_t slot) noexcept {
    if (slot < slot_to_cand.size() && slot_to_cand[slot] >= 0) {
      summary.candidates[static_cast<size_t>(slot_to_cand[slot])].locally_mutated = true;
    }
  }
  void AddDirectCallee(uint32_t callee_id) {
    if (std::ranges::find(summary.direct_callees, callee_id) == summary.direct_callees.end()) {
      summary.direct_callees.push_back(callee_id);
    }
  }

  [[nodiscard]] ir::HvlKind InferExprHvlKind(const ir::IrExpr* ex) const noexcept {
    if (ex == nullptr) return ir::HvlKind::kNone;
    return std::visit(
        [&](const auto& nd) -> ir::HvlKind {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
            return nd.slot < sub.locals.size() ? sub.locals[nd.slot].hvl_kind : ir::HvlKind::kNone;
          } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            return (nd.signal.IsValid() && nd.signal.Index() < design.signals.size())
                       ? design.signals[nd.signal.Index()].hvl_kind
                       : ir::HvlKind::kNone;
          } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
            return nd.elem_kind;
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            return nd.is_string ? ir::HvlKind::kString : nd.hvl_kind;
          } else if constexpr (std::is_same_v<T, ir::StringConstExpr>) {
            return ir::HvlKind::kString;
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>> ||
                               std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
            return nd != nullptr ? nd->kind : ir::HvlKind::kNone;
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            if (nd.array.IsValid() && nd.array.Index() < design.arrays.size()) {
              const ir::SimArray& arr = design.arrays[nd.array.Index()];
              if (nd.indices.size() == arr.dims.size()) return arr.hvl_elem_kind;
            }
            return ir::HvlKind::kNone;
          } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
            const auto it = unique_field_kinds.find(nd.field_name);
            return (it != unique_field_kinds.end() && it->second >= 0)
                       ? static_cast<ir::HvlKind>(it->second)
                       : ir::HvlKind::kNone;
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            return nd.to_string ? ir::HvlKind::kString : ir::HvlKind::kNone;
          } else {
            return ir::HvlKind::kNone;
          }
        },
        ex->node);
  }

  [[nodiscard]] bool IsEnumTypedExpr(const ir::IrExpr* ex) const noexcept {
    if (ex == nullptr) return false;
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ex->node); lr != nullptr) {
      return lr->slot < sub.locals.size() && sub.locals[lr->slot].enum_id.has_value();
    }
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ex->node); sr != nullptr) {
      return sr->signal.IsValid() && sr->signal.Index() < design.signals.size() &&
             design.signals[sr->signal.Index()].enum_id.has_value();
    }
    return false;
  }

  [[nodiscard]] bool IsOwnedContainerLocalExpr(const ir::IrExpr* ex) const noexcept {
    if (ex == nullptr) return false;
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ex->node); lr != nullptr) {
      return IsOwnedContainerLocalSlot(lr->slot);
    }
    if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&ex->node); rd != nullptr) {
      if (rd->handle_sig.IsValid()) return false;
      if (rd->local_slot.has_value()) return IsOwnedContainerLocalSlot(*rd->local_slot);
      return IsOwnedContainerLocalExpr(rd->handle_expr.get());
    }
    return false;
  }

  template <typename Fn>
  void VisitHandleChain(const ir::IrExpr* ex, bool include_scalar_index, Fn&& on_cand,
                        bool inside_index = false) const {
    if (ex == nullptr) return;
    auto emit_slot = [&](uint32_t slot, bool from_idx, ir::HvlKind idx_ek) {
      if (slot >= slot_to_cand.size() || slot_to_cand[slot] < 0) return;
      const auto cidx = static_cast<uint32_t>(slot_to_cand[slot]);
      if (include_scalar_index || !from_idx || summary.candidates[cidx].nested_or_embedded ||
          IsTargetContainerKind(idx_ek)) {
        on_cand(cidx);
      }
    };
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ex->node); lr != nullptr) {
      emit_slot(lr->slot, inside_index, ir::HvlKind::kNone);
    } else if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&ex->node); rd != nullptr) {
      if (rd->local_slot.has_value()) emit_slot(*rd->local_slot, true, rd->elem_kind);
      VisitHandleChain(rd->handle_expr.get(), include_scalar_index, on_cand, true);
    } else if (const auto* sl = std::get_if<ir::SliceIrExpr>(&ex->node); sl != nullptr) {
      VisitHandleChain(sl->base.get(), include_scalar_index, on_cand, inside_index);
    } else if (const auto* ca = std::get_if<ir::CastIrExpr>(&ex->node); ca != nullptr) {
      VisitHandleChain(ca->operand.get(), include_scalar_index, on_cand, inside_index);
    } else if (const auto* te = std::get_if<ir::TernaryIrExpr>(&ex->node); te != nullptr) {
      VisitHandleChain(te->then_expr.get(), include_scalar_index, on_cand, inside_index);
      VisitHandleChain(te->else_expr.get(), include_scalar_index, on_cand, inside_index);
    } else if (const auto* ae = std::get_if<ir::AssignmentIrExpr>(&ex->node); ae != nullptr) {
      VisitHandleChain(ae->rhs.get(), include_scalar_index, on_cand, inside_index);
    }
  }

  void MarkBaseChainSlotsMutated(const ir::IrExpr* ex) {
    VisitHandleChain(ex, true, [&](uint32_t cidx) { summary.candidates[cidx].locally_mutated = true; });
  }
  void MarkPassedHandleSlotsMutated(const ir::IrExpr* ex) {
    VisitHandleChain(ex, false,
                     [&](uint32_t cidx) { summary.candidates[cidx].locally_mutated = true; });
  }

  void WalkExprVec(const std::vector<ir::IrExprPtr>& es) {
    for (const auto& e : es) WalkExpr(e.get());
  }
  void WalkStmtVec(const std::vector<ir::IrStmtPtr>& ss) {
    for (const auto& s : ss) WalkStmt(s.get());
  }
  void WalkOptLvals(const std::vector<std::optional<ir::IrLvalue>>& lvs) {
    for (const auto& lv : lvs)
      if (lv.has_value()) WalkLval(*lv);
  }
  void WalkSliceChain(const ir::BitSliceTarget* leaf) {
    for (const auto* cur = leaf; cur != nullptr; cur = cur->parent.get())
      WalkExpr(cur->lsb_expr.get());
  }
  void WalkRandomize(const ir::RandomizeIrExpr* re) {
    if (re == nullptr) return;
    summary.local_mut_ext_kinds = kKindBitAll;
    WalkExpr(re->receiver.get());
    for (const ir::IrLvalue& lv : re->std_targets) WalkLval(lv);
    for (const auto& [nm, ce] : re->captured_state) {
      (void)nm;
      WalkExpr(ce.get());
    }
  }
  void HandleMutatingCollection(ArrayId fixed_arr, const ir::IrExpr* coll, ir::HvlKind ckind) {
    if (fixed_arr.IsValid()) return;
    MarkBaseChainSlotsMutated(coll);
    if (!IsOwnedContainerLocalExpr(coll)) summary.local_mut_ext_kinds |= KindBitOrAll(ckind);
  }
  void RecordMemberInitConstructors(ClassId cid, std::vector<uint8_t>& visited,
                                    uint32_t depth = 0u) {
    if (depth >= 64u || !cid.IsValid() || cid.Index() >= design.classes.size() ||
        visited[cid.Index()] != 0u)
      return;
    visited[cid.Index()] = 1u;
    const ir::SimClassDef& cd = design.classes[cid.Index()];
    if (cd.constructor_id.has_value()) {
      if (*cd.constructor_id >= design.subprograms.size() ||
          design.subprograms[*cd.constructor_id].is_dpi_import) {
        summary.has_local_suspend_or_fork = true; summary.local_mut_ext_kinds = kKindBitAll;
      } else {
        AddDirectCallee(*cd.constructor_id);
      }
    }
    for (const ir::ClassFieldMeta& fm : cd.fields) {
      if (fm.hvl_kind != ir::HvlKind::kClassObject || !fm.init_new) continue;
      if (fm.class_id.IsValid() && fm.class_id.Index() < design.classes.size())
        RecordMemberInitConstructors(fm.class_id, visited, depth + 1u);
      else
        summary.local_mut_ext_kinds = kKindBitAll;
    }
  }

  void WalkLval(const ir::IrLvalue& lv) {
    std::visit(
        [&](const auto& nd) {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::SignalLval>) {
            WalkSliceChain(nd.slice.get());
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
            if (nd != nullptr) {
              WalkExprVec(nd->indices);
              WalkSliceChain(nd->slice.get());
            }
          } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
            MarkSlotMutated(nd.slot);
            if (!IsOwnedLocalSlot(nd.slot) && nd.slot < sub.locals.size() &&
                IsTargetContainerKind(sub.locals[nd.slot].hvl_kind)) {
              for (const ir::SubprogramArgMeta& am : sub.args) {
                if (am.local_slot == nd.slot && am.dir == ir::ArgDir::kRef) {
                  summary.local_mut_ext_kinds |= IsNestedOrEmbedded(sub.locals[nd.slot])
                                                     ? kKindBitAll
                                                     : KindBit(sub.locals[nd.slot].hvl_kind);
                  break;
                }
              }
            }
            WalkSliceChain(nd.slice.get());
          } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
            for (const ir::IrLvalue& p : nd.parts) WalkLval(p);
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlIndexLval>>) {
            if (nd != nullptr) {
              WalkExpr(nd->key_expr.get());
              WalkSliceChain(nd->slice.get());
              if (nd->handle_sig.IsValid()) summary.local_mut_ext_kinds |= KindBitOrAll(nd->kind);
              if (nd->local_slot.has_value()) {
                MarkSlotMutated(*nd->local_slot);
                if (!IsOwnedContainerLocalSlot(*nd->local_slot)) {
                  summary.local_mut_ext_kinds |= KindBitOrAll(nd->kind);
                }
              }
              if (nd->handle_expr != nullptr) {
                WalkExpr(nd->handle_expr.get());
                MarkBaseChainSlotsMutated(nd->handle_expr.get());
                if (!IsOwnedContainerLocalExpr(nd->handle_expr.get())) {
                  summary.local_mut_ext_kinds |= KindBitOrAll(nd->kind);
                }
              }
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ObjFieldLval>>) {
            if (nd != nullptr) {
              WalkExpr(nd->obj_expr.get());
              WalkSliceChain(nd->slice.get());
            }
          } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
            if (nd != nullptr) {
              WalkExpr(nd->slice_size_expr.get());
              for (const ir::StreamLvalItem& item : nd->items) {
                if (item.lval != nullptr) WalkLval(*item.lval);
              }
            }
          } else {
            static_assert(!std::is_same_v<T, T>, "Unhandled IrLvalue in SubprogBodyAnalyzer");
          }
        },
        lv.target);
  }

  void HandleDirectCall(uint32_t callee_id, const std::vector<ir::IrExprPtr>& args,
                        const std::vector<std::optional<ir::IrLvalue>>& arg_lvals) {
    WalkExprVec(args);
    if (callee_id >= design.subprograms.size() || design.subprograms[callee_id].is_dpi_import) {
      WalkOptLvals(arg_lvals);
      summary.has_local_suspend_or_fork = true;
      summary.local_mut_ext_kinds = kKindBitAll;
      for (const ir::IrExprPtr& a : args) MarkPassedHandleSlotsMutated(a.get());
      return;
    }
    AddDirectCallee(callee_id);
    const ir::SimSubprogram& callee = design.subprograms[callee_id];
    for (size_t j = 0u; j < arg_lvals.size(); ++j)
      if (arg_lvals[j].has_value() &&
          !(j < callee.args.size() && callee.args[j].dir == ir::ArgDir::kInput))
        WalkLval(*arg_lvals[j]);
    for (size_t j = 0u; j < args.size(); ++j) {
      const bool ok_in = (j < callee.args.size() && callee.args[j].dir == ir::ArgDir::kInput);
      VisitHandleChain(args[j].get(), false, [&](uint32_t cidx) {
        if (!ok_in) summary.candidates[cidx].locally_mutated = true;
        else summary.candidates[cidx].forwarded_calls.emplace_back(callee_id, static_cast<uint32_t>(j));
      });
    }
  }

  void HandleHvlMethodCall(const ir::IrExpr* receiver, const ir::IrLvalue* receiver_lval,
                           std::string_view method, const std::vector<ir::IrExprPtr>& args,
                           const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                           std::optional<uint32_t> static_sub_id, bool is_stmt) {
    WalkExpr(receiver);
    if (static_sub_id.has_value()) { HandleDirectCall(*static_sub_id, args, arg_lvals); return; }
    WalkExprVec(args);
    ir::HvlKind rkind = InferExprHvlKind(receiver);
    if (rkind == ir::HvlKind::kNone && receiver_lval != nullptr) rkind = receiver_lval->hvl_kind;
    if (IsTargetContainerKind(rkind)) {
      if (IsReadOnlyContainerMethod(rkind, method)) {
        if (rkind == ir::HvlKind::kAssocArray &&
            (method == "first" || method == "last" || method == "next" || method == "prev"))
          WalkOptLvals(arg_lvals);
        return;
      }
      if (IsMutatingContainerMethod(rkind, method)) {
        MarkBaseChainSlotsMutated(receiver);
        if (receiver_lval != nullptr) WalkLval(*receiver_lval);
        if (!IsOwnedContainerLocalExpr(receiver)) summary.local_mut_ext_kinds |= KindBit(rkind);
        return;
      }
    }
    if (rkind == ir::HvlKind::kString) {
      if (IsReadOnlyStringMethod(method)) return;
      if (IsMutatingStringMethod(method)) {
        MarkBaseChainSlotsMutated(receiver);
        if (receiver_lval != nullptr) WalkLval(*receiver_lval);
        return;
      }
    }
    if (rkind == ir::HvlKind::kNone && IsEnumTypedExpr(receiver) && IsReadOnlyEnumMethod(method))
      return;
    WalkOptLvals(arg_lvals);
    if (is_stmt) summary.has_local_suspend_or_fork = true;
    summary.local_mut_ext_kinds = kKindBitAll;
    MarkBaseChainSlotsMutated(receiver);
    if (receiver_lval != nullptr) WalkLval(*receiver_lval);
    for (const ir::IrExprPtr& a : args) MarkPassedHandleSlotsMutated(a.get());
  }

  void WalkExpr(const ir::IrExpr* ex) {
    if (ex == nullptr) return;
    std::visit(
        [&](const auto& nd) {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::ConstExpr> ||
                        std::is_same_v<T, ir::StringConstExpr> ||
                        std::is_same_v<T, ir::SignalReadExpr> ||
                        std::is_same_v<T, ir::LocalReadExpr> || std::is_same_v<T, ir::ThisIrExpr> ||
                        std::is_same_v<T, ir::NullIrExpr> || std::is_same_v<T, ir::DollarIrExpr> ||
                        std::is_same_v<T, ir::ScopeHandleIrExpr> ||
                        std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            WalkExprVec(nd.indices);
          } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
            if (nd.lhs != nullptr) {
              WalkLval(*nd.lhs);
              if (ContainsArrayLval(*nd.lhs)) MarkPassedHandleSlotsMutated(nd.rhs.get());
            }
            WalkExpr(nd.rhs.get());
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            WalkExpr(nd.operand.get());
            if (nd.incdec_lval != nullptr) WalkLval(*nd.incdec_lval);
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            WalkExpr(nd.lhs.get()); WalkExpr(nd.rhs.get());
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            WalkExpr(nd.cond.get()); WalkExpr(nd.then_expr.get()); WalkExpr(nd.else_expr.get());
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            WalkExprVec(nd.parts);
          } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
            WalkExpr(nd.dyn_count.get()); WalkExprVec(nd.parts);
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            WalkExpr(nd.base.get()); WalkExpr(nd.lsb_expr.get());
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            WalkExpr(nd.operand.get());
          } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
            WalkExpr(nd.value.get());
            for (const ir::InsideIrRange& r : nd.ranges) {
              WalkExpr(r.low.get()); WalkExpr(r.high.get());
            }
          } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
            WalkExprVec(nd.args);
            WalkOptLvals(nd.arg_lvals);
            if (nd.kind == ir::SysFuncKind::kCast && nd.args.size() > 1u) {
              MarkPassedHandleSlotsMutated(nd.args[1].get());
            }
          } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
            HandleDirectCall(nd.subprogram_id, nd.args, nd.arg_lvals);
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
            if (nd != nullptr) {
              WalkExpr(nd->size_or_bound.get());
              if (nd->kind == ir::HvlKind::kClassObject) {
                if (nd->class_id.IsValid() && nd->class_id.Index() < design.classes.size()) {
                  std::vector<uint8_t> visited(design.classes.size(), 0u);
                  RecordMemberInitConstructors(nd->class_id, visited);
                  if (const auto& cid = design.classes[nd->class_id.Index()].constructor_id) {
                    static const std::vector<std::optional<ir::IrLvalue>> kNoLvals;
                    HandleDirectCall(*cid, nd->args, kNoLvals);
                    return;
                  }
                } else {
                  summary.local_mut_ext_kinds = kKindBitAll;
                }
              }
              WalkExprVec(nd->args);
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
            if (nd != nullptr) {
              HandleHvlMethodCall(nd->receiver.get(), nullptr, nd->method, nd->args, nd->arg_lvals,
                                  nd->static_subprogram_id, false);
            }
          } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
            WalkExpr(nd.handle_expr.get());
            WalkExpr(nd.key_expr.get());
          } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr> ||
                               std::is_same_v<T, ir::CrvModeIrExpr>) {
            WalkExpr(nd.obj_expr.get());
          } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
            WalkExpr(nd.index_expr.get());
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::RandomizeIrExpr>>) {
            WalkRandomize(nd.get());
          } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
            WalkExpr(nd.slice_size_expr.get());
            for (const ir::StreamIrItem& it : nd.items) WalkExpr(it.expr.get());
          } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
            WalkExpr(nd.collection_expr.get());
            WalkExpr(nd.with_expr.get());
            if (IsMutatingArrayMethodKind(nd.kind)) {
              HandleMutatingCollection(nd.fixed_array, nd.collection_expr.get(),
                                       nd.collection_kind);
            }
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>) {
            if (nd != nullptr) WalkExprVec(nd->elems);
          } else {
            static_assert(!std::is_same_v<T, T>, "Unhandled IrExpr in SubprogBodyAnalyzer");
          }
        },
        ex->node);
  }

  void WalkStmt(const ir::IrStmt* st) {
    if (st == nullptr) return;
    std::visit(
        [&](const auto& nd) {
          using T = std::decay_t<decltype(nd)>;
          if constexpr (std::is_same_v<T, ir::NopStmt> || std::is_same_v<T, ir::BreakIrStmt> ||
                        std::is_same_v<T, ir::ContinueIrStmt> ||
                        std::is_same_v<T, ir::DisableForkIrStmt> ||
                        std::is_same_v<T, ir::DisableBlockIrStmt>) {
          } else if constexpr (std::is_same_v<T, ir::DelayIrStmt> ||
                               std::is_same_v<T, ir::EventWaitIrStmt> ||
                               std::is_same_v<T, ir::WaitCondIrStmt> ||
                               std::is_same_v<T, ir::WaitEventHandleIrStmt> ||
                               std::is_same_v<T, ir::WaitOrderIrStmt> ||
                               std::is_same_v<T, ir::CycleDelayIrStmt> ||
                               std::is_same_v<T, ir::ForkIrStmt> ||
                               std::is_same_v<T, ir::WaitForkIrStmt> ||
                               std::is_same_v<T, ir::ExpectIrStmt>) {
            summary.has_local_suspend_or_fork = true;
          } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            WalkStmtVec(nd.stmts);
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            if (nd.HasIntraTiming()) summary.has_local_suspend_or_fork = true;
            WalkLval(nd.lhs);
            WalkExpr(nd.rhs.get());
            if (ContainsArrayLval(nd.lhs)) MarkPassedHandleSlotsMutated(nd.rhs.get());
          } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
            WalkSliceChain(nd.slice.get());
            WalkExpr(nd.rhs.get());
            if (nd.kind == ir::ForceReleaseIrStmt::Kind::kForce ||
                nd.kind == ir::ForceReleaseIrStmt::Kind::kAssign) {
              MarkPassedHandleSlotsMutated(nd.rhs.get());
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            WalkExpr(nd.cond.get()); WalkStmt(nd.then_branch.get()); WalkStmt(nd.else_branch.get());
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            WalkExpr(nd.selector.get());
            for (const ir::CaseIrItem& it : nd.items) {
              WalkExprVec(it.patterns); WalkStmt(it.body.get());
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            WalkStmtVec(nd.init); WalkExpr(nd.cond.get());
            WalkStmtVec(nd.step); WalkStmt(nd.body.get());
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
            WalkExpr(nd.cond.get()); WalkStmt(nd.body.get());
          } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
            WalkExpr(nd.count.get()); WalkStmt(nd.body.get());
          } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
            WalkStmt(nd.body.get());
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
            HandleDirectCall(nd.subprogram_id, nd.args, nd.arg_lvals);
          } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
            WalkExpr(nd.value.get());
          } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
            if (nd.kind == ir::DisplayKind::kStrobe || nd.kind == ir::DisplayKind::kMonitor) {
              summary.has_local_suspend_or_fork = true;
            }
            WalkExprVec(nd.args);
          } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
            WalkExpr(nd.filename_expr.get()); WalkExpr(nd.start_expr.get());
            WalkExpr(nd.finish_expr.get());
          } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
            WalkExpr(nd.diag_level.get());
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
            if (nd != nullptr) {
              if (nd->defer_kind != ir::AssertDeferKind::kImmediate) {
                summary.has_local_suspend_or_fork = true;
              }
              WalkExpr(nd->cond.get()); WalkStmt(nd->pass_stmt.get()); WalkStmt(nd->fail_stmt.get());
            }
          } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
            WalkExpr(nd.control_type.get()); WalkExpr(nd.assertion_type.get());
            WalkExpr(nd.directive_type.get()); WalkExpr(nd.levels.get());
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>>) {
            if (nd != nullptr) {
              WalkLval(nd->dest); WalkExpr(nd->src.get());
              MarkPassedHandleSlotsMutated(nd->src.get());
            }
          } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
            if (nd.kind == ir::FileIoIrStmt::Kind::kFstrobe) {
              summary.has_local_suspend_or_fork = true;
            }
            WalkExpr(nd.fd_expr.get()); WalkExprVec(nd.args); WalkOptLvals(nd.arg_lvals);
          } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
            WalkExpr(nd.event_expr.get()); WalkExpr(nd.delay.get());
          } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrStmt>>) {
            if (nd != nullptr) {
              HandleHvlMethodCall(nd->receiver.get(),
                                  nd->receiver_lval.has_value() ? &*nd->receiver_lval : nullptr,
                                  nd->method, nd->args, nd->arg_lvals, nd->static_subprogram_id,
                                  true);
            }
          } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
            WalkRandomize(nd.expr.get());
          } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
            WalkExpr(nd.obj_expr.get()); WalkExpr(nd.value_expr.get());
          } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
            WalkExpr(nd.path_expr.get());
          } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
            WalkExpr(nd.collection_expr.get()); WalkExpr(nd.with_expr.get());
            HandleMutatingCollection(nd.fixed_array, nd.collection_expr.get(), nd.collection_kind);
          } else if constexpr (std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
            WalkExprVec(nd.args);
          } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
            WalkExpr(nd.path_or_stream_expr.get()); WalkExpr(nd.level_or_limit_or_id_expr.get());
            WalkExpr(nd.label_or_status_expr.get());
          } else if constexpr (std::is_same_v<T, ir::HdlXmrOpIrStmt>) {
            summary.local_mut_ext_kinds = kKindBitAll;
            WalkExpr(nd.arg0.get()); WalkExpr(nd.arg1.get());
          } else {
            static_assert(!std::is_same_v<T, T>, "Unhandled IrStmt in SubprogBodyAnalyzer");
          }
        },
        st->node);
  }
};

}  // namespace

void Kernel::Impl::ComputeSubprogramReadOnlyInputs(const ir::SimDesign& design) {
  const size_t n_subs = design.subprograms.size();
  subprog_readonly_inputs_.assign(n_subs, SubprogReadOnlyInfo{});
  if (n_subs == 0u) return;

  UniqueFieldKindMap unique_field_kinds;
  auto record_member_kind = [&](std::string_view name, ir::HvlKind hk) {
    const auto hk_val = static_cast<int8_t>(hk);
    const auto [it, inserted] = unique_field_kinds.emplace(name, hk_val);
    if (!inserted && it->second != hk_val) it->second = -1;
  };
  for (const ir::SimClassDef& cdef : design.classes) {
    for (const ir::ClassFieldMeta& fm : cdef.fields) record_member_kind(fm.name, fm.hvl_kind);
    for (const auto& [fname, sid] : cdef.static_fields) {
      const ir::HvlKind hk = (sid.IsValid() && sid.Index() < design.signals.size())
                                 ? design.signals[sid.Index()].hvl_kind
                                 : ir::HvlKind::kNone;
      record_member_kind(fname, hk);
    }
  }
  for (const ir::SimScope& sc : design.scopes) {
    for (SignalId sid : sc.signals)
      if (sid.IsValid() && sid.Index() < design.signals.size())
        record_member_kind(design.signals[sid.Index()].name, design.signals[sid.Index()].hvl_kind);
    for (ArrayId aid : sc.arrays)
      if (aid.IsValid() && aid.Index() < design.arrays.size())
        record_member_kind(design.arrays[aid.Index()].name, ir::HvlKind::kNone);
    for (ScopeId cid : sc.children)
      if (cid.IsValid() && cid.Index() < design.scopes.size())
        record_member_kind(design.scopes[cid.Index()].name, ir::HvlKind::kNone);
  }

  std::vector<SubprogSummary> summaries(n_subs);
  for (size_t s = 0u; s < n_subs; ++s) {
    const ir::SimSubprogram& sub = design.subprograms[s];
    if (sub.is_dpi_import) {
      summaries[s].has_local_suspend_or_fork = true; summaries[s].local_mut_ext_kinds = kKindBitAll;
      continue;
    }
    SubprogBodyAnalyzer analyzer(design, sub, unique_field_kinds, summaries[s]);
    analyzer.WalkStmtVec(sub.body);
  }

  std::vector<uint8_t> non_suspending(n_subs, 0u);
  std::vector<uint8_t> mut_ext(n_subs, 0u);
  std::vector<std::vector<uint8_t>> ro_args(n_subs);
  for (size_t s = 0u; s < n_subs; ++s) {
    non_suspending[s] = summaries[s].has_local_suspend_or_fork ? 0u : 1u;
    mut_ext[s] = summaries[s].local_mut_ext_kinds;
    ro_args[s].assign(design.subprograms[s].args.size(), 0u);
    if (non_suspending[s] == 0u) continue;
    for (const CandidateArgSummary& cand : summaries[s].candidates) {
      if (!cand.locally_mutated && (mut_ext[s] & cand.reach_mask) == 0u) ro_args[s][cand.arg_idx] = 1u;
    }
  }

  const size_t max_iters = std::max<size_t>(64u, n_subs + 4u);
  bool changed = true;
  for (size_t iter = 0u; iter < max_iters && changed; ++iter) {
    changed = false;
    for (size_t s = 0u; s < n_subs; ++s) {
      for (uint32_t callee : summaries[s].direct_callees) {
        if (callee >= n_subs) continue;
        if (non_suspending[callee] == 0u && non_suspending[s] != 0u) {
          non_suspending[s] = 0u; changed = true;
        }
        const uint8_t merged = static_cast<uint8_t>(mut_ext[s] | mut_ext[callee]);
        if (merged != mut_ext[s]) { mut_ext[s] = merged; changed = true; }
      }
    }
    for (size_t s = 0u; s < n_subs; ++s) {
      for (const CandidateArgSummary& cand : summaries[s].candidates) {
        uint8_t& flag = ro_args[s][cand.arg_idx];
        if (flag == 0u) continue;
        if (non_suspending[s] == 0u || (mut_ext[s] & cand.reach_mask) != 0u) {
          flag = 0u; changed = true; continue;
        }
        for (const auto& [callee_id, callee_arg] : cand.forwarded_calls) {
          if (callee_id >= n_subs || callee_arg >= ro_args[callee_id].size() ||
              ro_args[callee_id][callee_arg] == 0u) {
            flag = 0u; changed = true; break;
          }
        }
      }
    }
  }

  if (changed) return;
  for (size_t s = 0u; s < n_subs; ++s) {
    const auto& flags = ro_args[s];
    SubprogReadOnlyInfo& out = subprog_readonly_inputs_[s];
    for (size_t i = 0u; i < flags.size() && i < 64u; ++i) {
      if (flags[i] != 0u) out.readonly_input_mask |= (uint64_t{1} << i);
    }
    if (flags.size() > 64u) out.readonly_wide = flags;
  }
}

}  // namespace svpp::sim
