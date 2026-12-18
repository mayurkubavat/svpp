// =============================================================================
// libs/svpp_frontend/src/lower_array_methods.cpp — IEEE 1800-2023 §7.12 Array
//                                                  Locator/Ordering/Reduction
// =============================================================================
// Lowers §7.12 array manipulation methods on fixed unpacked arrays, dynamic
// arrays, and queues:
//   - Locators:   find, find_index, find_first, find_first_index, find_last,
//                 find_last_index, unique, unique_index, min, max
//   - Ordering:   sort, rsort, reverse, shuffle (in-place statements)
//   - Reductions: sum, product, and, or, xor
// Supports `with (expr)` clauses with default `item` or explicit iterator `(x)`,
// `item.index`, packed struct fields (`item.field`), and class fields.
// =============================================================================

#include <fmt/format.h>

#include <optional>
#include <string>
#include <string_view>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::optional<ir::ArrayMethodKind> ClassifyArrayMethod(std::string_view name) noexcept {
  if (name == "find")
    return ir::ArrayMethodKind::kFind;
  if (name == "find_index")
    return ir::ArrayMethodKind::kFindIndex;
  if (name == "find_first")
    return ir::ArrayMethodKind::kFindFirst;
  if (name == "find_first_index")
    return ir::ArrayMethodKind::kFindFirstIndex;
  if (name == "find_last")
    return ir::ArrayMethodKind::kFindLast;
  if (name == "find_last_index")
    return ir::ArrayMethodKind::kFindLastIndex;
  if (name == "unique")
    return ir::ArrayMethodKind::kUnique;
  if (name == "unique_index")
    return ir::ArrayMethodKind::kUniqueIndex;
  if (name == "min")
    return ir::ArrayMethodKind::kMin;
  if (name == "max")
    return ir::ArrayMethodKind::kMax;
  if (name == "sum")
    return ir::ArrayMethodKind::kSum;
  if (name == "product")
    return ir::ArrayMethodKind::kProduct;
  if (name == "and")
    return ir::ArrayMethodKind::kAnd;
  if (name == "or")
    return ir::ArrayMethodKind::kOr;
  if (name == "xor")
    return ir::ArrayMethodKind::kXor;
  if (name == "sort")
    return ir::ArrayMethodKind::kSort;
  if (name == "rsort")
    return ir::ArrayMethodKind::kRsort;
  if (name == "reverse")
    return ir::ArrayMethodKind::kReverse;
  if (name == "shuffle")
    return ir::ArrayMethodKind::kShuffle;
  return std::nullopt;
}

bool IsOrderingMethod(ir::ArrayMethodKind k) noexcept {
  return k == ir::ArrayMethodKind::kSort || k == ir::ArrayMethodKind::kRsort ||
         k == ir::ArrayMethodKind::kReverse || k == ir::ArrayMethodKind::kShuffle;
}

// A field named pop_front or pop_back is a valid read even through a const ref.
// LowerLvalue checks writability before returning metadata, so consult the argument
// slot to distinguish that case from an attempted mutation of a const collection.
bool IsCollectionMutation(const lang::MemberExpr& mem, const Result<ir::IrLvalue>& lv,
                          const LocalFrameBuilder* fb) {
  ir::HvlKind kind;
  if (lv.has_value()) {
    kind = lv->hvl_kind;
  } else {
    const auto* id = std::get_if<lang::IdentExpr>(&mem.base->node);
    if (id == nullptr || fb == nullptr || !fb->const_ref_names.contains(id->name)) {
      return false;
    }
    const auto slot = fb->slot_by_name.find(id->name);
    if (slot == fb->slot_by_name.end()) {
      return false;
    }
    kind = (*fb->slots)[slot->second].hvl_kind;
  }
  return kind == ir::HvlKind::kQueue ||
         (mem.member == "delete" &&
          (kind == ir::HvlKind::kDynArray || kind == ir::HvlKind::kAssocArray));
}

bool RequiresWithClause(ir::ArrayMethodKind k) noexcept {
  return k == ir::ArrayMethodKind::kFind || k == ir::ArrayMethodKind::kFindIndex ||
         k == ir::ArrayMethodKind::kFindFirst || k == ir::ArrayMethodKind::kFindFirstIndex ||
         k == ir::ArrayMethodKind::kFindLast || k == ir::ArrayMethodKind::kFindLastIndex;
}

struct ResolvedArrayReceiver {
  ArrayId fixed_array = ArrayId::Invalid();
  ir::HvlKind collection_kind = ir::HvlKind::kNone;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  bool elem_four_state = false;
  bool elem_is_string = false;
  bool index_is_string = false;
  ClassId elem_class_id = ClassId::Invalid();
  lang::ResolvedType elem_rt;
};

}  // namespace

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerArrayMethodExpr(const lang::CallExpr& call,
                                                                      std::optional<size_t> sidx,
                                                                      LocalFrameBuilder* fb,
                                                                      const std::string& pkg_ctx,
                                                                      SourceLoc loc) {
  const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
  if (mem == nullptr) {
    return std::nullopt;
  }
  const auto kind_opt = ClassifyArrayMethod(mem->member);
  if (!kind_opt.has_value() || IsOrderingMethod(*kind_opt)) {
    return std::nullopt;
  }

  // Resolve receiver as fixed array, dynamic array, associative array, or queue.
  ResolvedArrayReceiver rec;
  bool matched = false;
  if (const auto* id = std::get_if<lang::IdentExpr>(&mem->base->node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray ||
            lm.hvl_kind == ir::HvlKind::kAssocArray || lm.hvl_kind == ir::HvlKind::kFixedArrayRef) {
          matched = true;
          rec.collection_kind = lm.hvl_kind;
          rec.elem_width = lm.hvl_elem_width;
          rec.elem_signed = lm.hvl_elem_signed;
          rec.elem_is_string = lm.hvl_elem_is_string;
          rec.index_is_string = (lm.hvl_kind == ir::HvlKind::kAssocArray) && lm.hvl_key_is_string;
          rec.elem_class_id = lm.class_id;
          if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
            rec.elem_rt = tit->second;
            rec.elem_four_state = tit->second.four_state;
          }
        }
      }
    }
    if (!matched && sidx.has_value()) {
      if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        matched = true;
        rec.fixed_array = *aid;
        rec.elem_width = arr.elem_width;
        rec.elem_signed = arr.elem_signed;
        rec.elem_four_state = arr.elem_four_state;
        if (const auto atit = scopes_[*sidx].array_elem_types.find(id->name);
            atit != scopes_[*sidx].array_elem_types.end()) {
          rec.elem_rt = atit->second;
        }
      } else if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        const ir::SimSignal& s = design_.signals[sig->Index()];
        if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray ||
            s.hvl_kind == ir::HvlKind::kAssocArray) {
          matched = true;
          rec.collection_kind = s.hvl_kind;
          rec.elem_width = s.hvl_elem_width;
          rec.elem_signed = s.hvl_elem_signed;
          rec.elem_is_string = s.hvl_elem_is_string;
          rec.index_is_string = (s.hvl_kind == ir::HvlKind::kAssocArray) && s.hvl_key_is_string;
          rec.elem_class_id = s.class_id;
          if (const auto stit = scopes_[*sidx].signal_types.find(id->name);
              stit != scopes_[*sidx].signal_types.end()) {
            rec.elem_rt = stit->second;
            rec.elem_four_state = stit->second.four_state;
          }
        }
      }
    }
    if (!matched && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        if (fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray ||
            fm.hvl_kind == ir::HvlKind::kAssocArray || fm.is_array) {
          matched = true;
          rec.collection_kind =
              (fm.hvl_kind != ir::HvlKind::kNone) ? fm.hvl_kind : ir::HvlKind::kDynArray;
          rec.elem_width = fm.elem_width;
          rec.elem_signed = fm.elem_signed;
          rec.elem_four_state = fm.four_state;
          rec.elem_is_string = fm.hvl_elem_is_string;
          rec.index_is_string = (fm.hvl_kind == ir::HvlKind::kAssocArray) && fm.hvl_key_is_string;
          rec.elem_class_id = fm.class_id;
          if (cdef.id.Index() < class_field_types_.size()) {
            if (const auto cfit = class_field_types_[cdef.id.Index()].find(id->name);
                cfit != class_field_types_[cdef.id.Index()].end()) {
              rec.elem_rt = cfit->second;
            }
          }
        }
      } else if (const auto sfit = cdef.static_fields.find(id->name);
                 sfit != cdef.static_fields.end()) {
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray ||
            s.hvl_kind == ir::HvlKind::kAssocArray) {
          matched = true;
          rec.collection_kind = s.hvl_kind;
          rec.elem_width = s.hvl_elem_width;
          rec.elem_signed = s.hvl_elem_signed;
          rec.elem_is_string = s.hvl_elem_is_string;
          rec.index_is_string = (s.hvl_kind == ir::HvlKind::kAssocArray) && s.hvl_key_is_string;
          rec.elem_class_id = s.class_id;
        }
      }
    }
  }
  if (!matched) {
    // Also support class fields (`obj.q.find(...)` / `q_field.find(...)`) or chained locators!
    if (const auto* bmem = std::get_if<lang::MemberExpr>(&mem->base->node); bmem != nullptr) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*bmem->base, sidx, fb);
          cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end()) {
          const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
          if (fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray ||
              fm.hvl_kind == ir::HvlKind::kAssocArray || fm.is_array) {
            matched = true;
            rec.collection_kind =
                (fm.hvl_kind != ir::HvlKind::kNone) ? fm.hvl_kind : ir::HvlKind::kDynArray;
            rec.elem_width = fm.elem_width;
            rec.elem_signed = fm.elem_signed;
            rec.elem_four_state = fm.four_state;
            rec.elem_is_string = fm.hvl_elem_is_string;
            rec.index_is_string = (fm.hvl_kind == ir::HvlKind::kAssocArray) && fm.hvl_key_is_string;
            rec.elem_class_id = fm.class_id;
            if (cdef->id.Index() < class_field_types_.size()) {
              if (const auto cfit = class_field_types_[cdef->id.Index()].find(bmem->member);
                  cfit != class_field_types_[cdef->id.Index()].end()) {
                rec.elem_rt = cfit->second;
              }
            }
          }
        }
      }
    }
  }
  if (!matched && !call.has_array_with) {
    return std::nullopt;
  }
  if (!matched) {
    // Fallback when `with (expr)` is explicitly present on a queue/dynarray expression.
    rec.collection_kind = ir::HvlKind::kQueue;
  }
  if (RequiresWithClause(*kind_opt) && !call.has_array_with) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("array locator method '{}' requires a 'with (expr)' clause "
                                "(IEEE 1800-2023 §7.12.1)",
                                mem->member),
                    loc));
  }

  ir::ArrayMethodIrExpr am;
  am.kind = *kind_opt;
  am.fixed_array = rec.fixed_array;
  am.collection_kind = rec.collection_kind;
  am.elem_width = rec.elem_width;
  am.elem_signed = rec.elem_signed;
  am.elem_is_string = rec.elem_is_string;
  am.index_is_string = rec.index_is_string;

  if (!am.fixed_array.IsValid()) {
    auto ce = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
    if (!ce.has_value()) {
      return std::unexpected(std::move(ce).error());
    }
    am.collection_expr = std::move(*ce);
  }

  if (call.has_array_with && call.array_with_expr != nullptr && fb != nullptr) {
    const std::string iter =
        call.array_with_iter.empty() ? std::string("item") : std::string(call.array_with_iter);
    auto saved_slots = fb->slot_by_name;
    auto saved_types = fb->type_by_name;
    auto saved_idx_slots = fb->array_with_index_slots;

    lang::ResolvedType item_rt = rec.elem_rt;
    if (item_rt.struct_fields.empty() && !rec.elem_is_string && !rec.elem_class_id.IsValid()) {
      item_rt.width = rec.elem_width;
      item_rt.msb = static_cast<int32_t>(std::max<uint32_t>(1u, rec.elem_width) - 1u);
      item_rt.lsb = 0;
      item_rt.is_signed = rec.elem_signed;
      item_rt.four_state = rec.elem_four_state;
    }
    const ir::HvlKind item_hk =
        rec.elem_is_string
            ? ir::HvlKind::kString
            : (rec.elem_class_id.IsValid() ? ir::HvlKind::kClassObject : ir::HvlKind::kNone);
    am.item_slot = fb->AddSlot(iter, item_rt, Logic4::Zero(rec.elem_width, rec.elem_signed),
                               item_hk, rec.elem_class_id);

    lang::ResolvedType idx_rt;
    if (rec.index_is_string) {
      idx_rt.kind = lang::BaseTypeKind::kString;
      idx_rt.width = 64;
      idx_rt.msb = 63;
      idx_rt.is_signed = false;
      idx_rt.four_state = false;
      am.index_slot =
          fb->AddSlot(iter + ".__index", idx_rt, Logic4::Zero(64, false), ir::HvlKind::kString);
    } else {
      idx_rt.kind = lang::BaseTypeKind::kInt;
      idx_rt.width = 32;
      idx_rt.msb = 31;
      idx_rt.is_signed = true;
      idx_rt.four_state = false;
      am.index_slot = fb->AddSlot(iter + ".__index", idx_rt, Logic4::Zero(32, true));
    }
    fb->array_with_index_slots.insert_or_assign(iter, am.index_slot);

    auto we = LowerExpr(*call.array_with_expr, sidx, fb, nullptr, pkg_ctx);
    fb->slot_by_name = std::move(saved_slots);
    fb->type_by_name = std::move(saved_types);
    fb->array_with_index_slots = std::move(saved_idx_slots);
    if (!we.has_value()) {
      return std::unexpected(std::move(we).error());
    }
    am.with_expr = std::move(*we);
  }

  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(am), .loc = loc});
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerBareArrayMethodExpr(
    const lang::MemberExpr& mem, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, SourceLoc loc) {
  if (mem.member == "pop_front" || mem.member == "pop_back") {
    auto lv = LowerLvalue(*mem.base, sidx, fb);
    if (!IsCollectionMutation(mem, lv, fb)) {
      return std::nullopt;
    }
    if (!lv.has_value()) {
      return std::unexpected(std::move(lv).error());
    }
    ir::HvlMethodCallIrExpr mc;
    SVPP_ASSIGN_OR_RETURN(mc.receiver, LowerExpr(*mem.base, sidx, fb, nullptr, pkg_ctx));
    mc.method = mem.member;
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
  }
  const auto kind_opt = ClassifyArrayMethod(mem.member);
  if (!kind_opt.has_value() || IsOrderingMethod(*kind_opt)) {
    return std::nullopt;
  }
  // Synthesize a zero-arg CallExpr view without cloning AST by only handling known array receivers.
  bool is_array_recv = false;
  if (const auto* id = std::get_if<lang::IdentExpr>(&mem.base->node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    if (sidx.has_value() && LookupScopeArray(*sidx, id->name).has_value()) {
      is_array_recv = true;
    } else if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        const ir::HvlKind hk = (*fb->slots)[lit->second].hvl_kind;
        is_array_recv = (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
                         hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kFixedArrayRef);
      }
    }
    if (!is_array_recv && sidx.has_value()) {
      if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        const ir::HvlKind hk = design_.signals[sig->Index()].hvl_kind;
        is_array_recv = (hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
                         hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kFixedArrayRef);
      }
    }
  }
  if (!is_array_recv) {
    return std::nullopt;
  }
  if (RequiresWithClause(*kind_opt)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("array locator method '{}' requires a 'with (expr)' clause "
                                "(IEEE 1800-2023 §7.12.1)",
                                mem.member),
                    loc));
  }

  const auto* id = std::get_if<lang::IdentExpr>(&mem.base->node);
  ir::ArrayMethodIrExpr am;
  am.kind = *kind_opt;
  if (sidx.has_value()) {
    if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
      const ir::SimArray& arr = design_.arrays[aid->Index()];
      am.fixed_array = *aid;
      am.elem_width = arr.elem_width;
      am.elem_signed = arr.elem_signed;
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(am), .loc = loc});
    }
  }
  if (fb != nullptr) {
    if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
      const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
      am.collection_kind = lm.hvl_kind;
      am.elem_width = lm.hvl_elem_width;
      am.elem_signed = lm.hvl_elem_signed;
      am.elem_is_string = lm.hvl_elem_is_string;
      am.index_is_string = (lm.hvl_kind == ir::HvlKind::kAssocArray) && lm.hvl_key_is_string;
    }
  }
  if (am.collection_kind == ir::HvlKind::kNone && sidx.has_value()) {
    if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
      const ir::SimSignal& s = design_.signals[sig->Index()];
      am.collection_kind = s.hvl_kind;
      am.elem_width = s.hvl_elem_width;
      am.elem_signed = s.hvl_elem_signed;
      am.elem_is_string = s.hvl_elem_is_string;
      am.index_is_string = (s.hvl_kind == ir::HvlKind::kAssocArray) && s.hvl_key_is_string;
    }
  }
  auto ce = LowerExpr(*mem.base, sidx, fb, nullptr, pkg_ctx);
  if (!ce.has_value()) {
    return std::unexpected(std::move(ce).error());
  }
  am.collection_expr = std::move(*ce);
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(am), .loc = loc});
}

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerArrayMethodStmt(const lang::Expr& expr,
                                                                      std::optional<size_t> sidx,
                                                                      LocalFrameBuilder* fb,
                                                                      const std::string& pkg_ctx,
                                                                      SourceLoc loc) {
  const lang::MemberExpr* mem = nullptr;
  bool has_with = false;
  std::string iter_name = "item";
  const lang::Expr* with_expr = nullptr;

  if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call != nullptr) {
    mem = std::get_if<lang::MemberExpr>(&call->callee->node);
    has_with = call->has_array_with;
    if (!call->array_with_iter.empty()) {
      iter_name = call->array_with_iter;
    }
    with_expr = call->array_with_expr.get();
  } else if (const auto* m = std::get_if<lang::MemberExpr>(&expr.node); m != nullptr) {
    mem = m;
    if (m->member == "pop_front" || m->member == "pop_back" || m->member == "delete") {
      auto lv = LowerLvalue(*m->base, sidx, fb);
      if (!IsCollectionMutation(*m, lv, fb)) {
        return std::nullopt;
      }
      if (!lv.has_value()) {
        return std::unexpected(std::move(lv).error());
      }
      ir::HvlMethodCallIrStmt mc;
      SVPP_ASSIGN_OR_RETURN(mc.receiver, LowerExpr(*m->base, sidx, fb, nullptr, pkg_ctx));
      mc.receiver_lval = std::move(*lv);
      mc.method = m->member;
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = loc});
    }
  }
  if (mem == nullptr) {
    return std::nullopt;
  }
  const auto kind_opt = ClassifyArrayMethod(mem->member);
  if (!kind_opt.has_value() || !IsOrderingMethod(*kind_opt)) {
    return std::nullopt;
  }

  // In-place ordering methods mutate the array — reject on `const ref` arguments (§13.5.2)!
  if (auto cst = CheckNotConstRefWrite(*mem->base, fb, loc); !cst.has_value()) {
    return std::unexpected(std::move(cst).error());
  }
  if (has_with &&
      (*kind_opt == ir::ArrayMethodKind::kReverse || *kind_opt == ir::ArrayMethodKind::kShuffle)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("array ordering method '{}' does not permit a 'with' clause "
                                "(IEEE 1800-2023 §7.12.2)",
                                mem->member),
                    loc));
  }

  ResolvedArrayReceiver rec;
  bool matched = false;
  bool is_assoc = false;
  if (const auto* id = std::get_if<lang::IdentExpr>(&mem->base->node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        if (lm.hvl_kind == ir::HvlKind::kAssocArray) {
          is_assoc = true;
        } else if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray ||
                   lm.hvl_kind == ir::HvlKind::kFixedArrayRef) {
          matched = true;
          rec.collection_kind = lm.hvl_kind;
          rec.elem_width = lm.hvl_elem_width;
          rec.elem_signed = lm.hvl_elem_signed;
          rec.elem_is_string = lm.hvl_elem_is_string;
          rec.elem_class_id = lm.class_id;
          if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
            rec.elem_rt = tit->second;
            rec.elem_four_state = tit->second.four_state;
          }
        }
      }
    }
    if (!matched && !is_assoc && sidx.has_value()) {
      if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        matched = true;
        rec.fixed_array = *aid;
        rec.elem_width = arr.elem_width;
        rec.elem_signed = arr.elem_signed;
        rec.elem_four_state = arr.elem_four_state;
        if (const auto atit = scopes_[*sidx].array_elem_types.find(id->name);
            atit != scopes_[*sidx].array_elem_types.end()) {
          rec.elem_rt = atit->second;
        }
      } else if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        const ir::SimSignal& s = design_.signals[sig->Index()];
        if (s.hvl_kind == ir::HvlKind::kAssocArray) {
          is_assoc = true;
        } else if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray) {
          matched = true;
          rec.collection_kind = s.hvl_kind;
          rec.elem_width = s.hvl_elem_width;
          rec.elem_signed = s.hvl_elem_signed;
          rec.elem_is_string = s.hvl_elem_is_string;
          rec.elem_class_id = s.class_id;
          if (const auto stit = scopes_[*sidx].signal_types.find(id->name);
              stit != scopes_[*sidx].signal_types.end()) {
            rec.elem_rt = stit->second;
            rec.elem_four_state = stit->second.four_state;
          }
        }
      }
    }
    if (!matched && !is_assoc && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        if (fm.hvl_kind == ir::HvlKind::kAssocArray) {
          is_assoc = true;
        } else if (fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray ||
                   fm.is_array) {
          matched = true;
          rec.collection_kind =
              (fm.hvl_kind != ir::HvlKind::kNone) ? fm.hvl_kind : ir::HvlKind::kDynArray;
          rec.elem_width = fm.elem_width;
          rec.elem_signed = fm.elem_signed;
          rec.elem_four_state = fm.four_state;
          rec.elem_is_string = fm.hvl_elem_is_string;
          rec.elem_class_id = fm.class_id;
          if (cdef.id.Index() < class_field_types_.size()) {
            if (const auto cfit = class_field_types_[cdef.id.Index()].find(id->name);
                cfit != class_field_types_[cdef.id.Index()].end()) {
              rec.elem_rt = cfit->second;
            }
          }
        }
      } else if (const auto sfit = cdef.static_fields.find(id->name);
                 sfit != cdef.static_fields.end()) {
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        if (s.hvl_kind == ir::HvlKind::kAssocArray) {
          is_assoc = true;
        } else if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray) {
          matched = true;
          rec.collection_kind = s.hvl_kind;
          rec.elem_width = s.hvl_elem_width;
          rec.elem_signed = s.hvl_elem_signed;
          rec.elem_is_string = s.hvl_elem_is_string;
          rec.elem_class_id = s.class_id;
        }
      }
    }
  } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&mem->base->node); bmem != nullptr) {
    if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*bmem->base, sidx, fb); cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
        if (fm.hvl_kind == ir::HvlKind::kAssocArray) {
          is_assoc = true;
        } else if (fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kDynArray ||
                   fm.is_array) {
          matched = true;
          rec.collection_kind =
              (fm.hvl_kind != ir::HvlKind::kNone) ? fm.hvl_kind : ir::HvlKind::kDynArray;
          rec.elem_width = fm.elem_width;
          rec.elem_signed = fm.elem_signed;
          rec.elem_four_state = fm.four_state;
          rec.elem_is_string = fm.hvl_elem_is_string;
          rec.elem_class_id = fm.class_id;
          if (cdef->id.Index() < class_field_types_.size()) {
            if (const auto cfit = class_field_types_[cdef->id.Index()].find(bmem->member);
                cfit != class_field_types_[cdef->id.Index()].end()) {
              rec.elem_rt = cfit->second;
            }
          }
        }
      }
    }
  }
  if (is_assoc) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("array ordering method '{}' is not allowed on associative arrays "
                                "(IEEE 1800-2023 §7.12.2)",
                                mem->member),
                    loc));
  }
  if (!matched) {
    return std::nullopt;
  }

  ir::ArrayMethodIrStmt am;
  am.kind = *kind_opt;
  am.fixed_array = rec.fixed_array;
  am.collection_kind = rec.collection_kind;
  am.elem_width = rec.elem_width;
  am.elem_signed = rec.elem_signed;
  am.elem_is_string = rec.elem_is_string;

  if (!am.fixed_array.IsValid()) {
    auto ce = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
    if (!ce.has_value()) {
      return std::unexpected(std::move(ce).error());
    }
    am.collection_expr = std::move(*ce);
  }

  if (has_with && with_expr != nullptr && fb != nullptr) {
    auto saved_slots = fb->slot_by_name;
    auto saved_types = fb->type_by_name;
    auto saved_idx_slots = fb->array_with_index_slots;

    lang::ResolvedType item_rt = rec.elem_rt;
    if (item_rt.struct_fields.empty() && !rec.elem_is_string && !rec.elem_class_id.IsValid()) {
      item_rt.width = rec.elem_width;
      item_rt.msb = static_cast<int32_t>(std::max<uint32_t>(1u, rec.elem_width) - 1u);
      item_rt.lsb = 0;
      item_rt.is_signed = rec.elem_signed;
      item_rt.four_state = rec.elem_four_state;
    }
    const ir::HvlKind item_hk =
        rec.elem_is_string
            ? ir::HvlKind::kString
            : (rec.elem_class_id.IsValid() ? ir::HvlKind::kClassObject : ir::HvlKind::kNone);
    am.item_slot = fb->AddSlot(iter_name, item_rt, Logic4::Zero(rec.elem_width, rec.elem_signed),
                               item_hk, rec.elem_class_id);

    lang::ResolvedType idx_rt;
    idx_rt.kind = lang::BaseTypeKind::kInt;
    idx_rt.width = 32;
    idx_rt.msb = 31;
    idx_rt.is_signed = true;
    idx_rt.four_state = false;
    am.index_slot = fb->AddSlot(iter_name + ".__index", idx_rt, Logic4::Zero(32, true));
    fb->array_with_index_slots.insert_or_assign(iter_name, am.index_slot);

    auto we = LowerExpr(*with_expr, sidx, fb, nullptr, pkg_ctx);
    fb->slot_by_name = std::move(saved_slots);
    fb->type_by_name = std::move(saved_types);
    fb->array_with_index_slots = std::move(saved_idx_slots);
    if (!we.has_value()) {
      return std::unexpected(std::move(we).error());
    }
    am.with_expr = std::move(*we);
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(am), .loc = loc});
}

}  // namespace svpp::frontend::detail
