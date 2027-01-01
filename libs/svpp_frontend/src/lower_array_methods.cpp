/**
 * @file lower_array_methods.cpp
 * @brief IEEE 1800-2023 §7.12 array locator, ordering, reduction, and `with (...)` method lowering.
 */
#include <fmt/format.h>

#include <optional>
#include <string>
#include <string_view>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::optional<ir::ArrayMethodKind> ClassifyArrayMethod(std::string_view name) noexcept {
  static constexpr std::pair<std::string_view, ir::ArrayMethodKind> kMap[] = {
      {"find", ir::ArrayMethodKind::kFind},
      {"find_index", ir::ArrayMethodKind::kFindIndex},
      {"find_first", ir::ArrayMethodKind::kFindFirst},
      {"find_first_index", ir::ArrayMethodKind::kFindFirstIndex},
      {"find_last", ir::ArrayMethodKind::kFindLast},
      {"find_last_index", ir::ArrayMethodKind::kFindLastIndex},
      {"unique", ir::ArrayMethodKind::kUnique},
      {"unique_index", ir::ArrayMethodKind::kUniqueIndex},
      {"min", ir::ArrayMethodKind::kMin},
      {"max", ir::ArrayMethodKind::kMax},
      {"sum", ir::ArrayMethodKind::kSum},
      {"product", ir::ArrayMethodKind::kProduct},
      {"and", ir::ArrayMethodKind::kAnd},
      {"or", ir::ArrayMethodKind::kOr},
      {"xor", ir::ArrayMethodKind::kXor},
      {"sort", ir::ArrayMethodKind::kSort},
      {"rsort", ir::ArrayMethodKind::kRsort},
      {"reverse", ir::ArrayMethodKind::kReverse},
      {"shuffle", ir::ArrayMethodKind::kShuffle},
  };
  for (const auto& [k, v] : kMap)
    if (name == k) return v;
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
  bool elem_is_real = false;
  bool index_is_string = false;
  ClassId elem_class_id = ClassId::Invalid();
  lang::ResolvedType elem_rt;
  bool is_assoc = false;
};

bool FillReceiverFromHvl(ir::HvlKind hk, uint32_t ew, bool es, bool e4, bool estr, bool ereal,
                         bool kstr, ClassId cid, const lang::ResolvedType* rt, bool allow_assoc,
                         ResolvedArrayReceiver& out) {
  if (hk == ir::HvlKind::kAssocArray && !allow_assoc) {
    out.is_assoc = true;
    return false;
  }
  if (hk != ir::HvlKind::kQueue && hk != ir::HvlKind::kDynArray &&
      hk != ir::HvlKind::kAssocArray && hk != ir::HvlKind::kFixedArrayRef)
    return false;
  out.collection_kind = hk, out.elem_width = ew, out.elem_signed = es, out.elem_four_state = e4;
  out.elem_is_string = estr, out.elem_is_real = ereal;
  out.index_is_string = (hk == ir::HvlKind::kAssocArray) && kstr;
  out.elem_class_id = cid;
  if (rt != nullptr)
    out.elem_rt = *rt, out.elem_four_state = rt->four_state;
  return true;
}

bool FillReceiverFromSimArray(ArrayId aid, const ir::SimArray& arr, const lang::ResolvedType* rt,
                              ResolvedArrayReceiver& out) {
  out.fixed_array = aid, out.elem_width = arr.elem_width, out.elem_signed = arr.elem_signed;
  out.elem_four_state = arr.elem_four_state;
  if (rt != nullptr)
    out.elem_rt = *rt;
  return true;
}

const lang::ResolvedType* ResolveClassFieldRt(
    const ir::SimDesign& design,
    const std::vector<std::unordered_map<std::string, lang::ResolvedType>>& class_field_types,
    const ir::SimClassDef& cdef, const std::string& fname) {
  for (ClassId w = cdef.id; w.IsValid() && w.Index() < class_field_types.size();
       w = (w.Index() < design.classes.size()) ? design.classes[w.Index()].base_class
                                               : ClassId::Invalid()) {
    if (const auto cfit = class_field_types[w.Index()].find(fname);
        cfit != class_field_types[w.Index()].end())
      return &cfit->second;
  }
  return nullptr;
}

ir::IrExprPtr ForeachIndexLiteral(int64_t index, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromI64(32, index, true)}, .loc = loc});
}

ir::IrStmtPtr BuildForeachForLoop(uint32_t slot, int64_t init_val, ir::IrBinaryOp cmp_op,
                                  ir::IrExprPtr bound_e, bool asc, ir::IrStmtPtr inner_body,
                                  SourceLoc loc) {
  auto mk_lv = [&]() {
    return ir::IrLvalue{.target = ir::LocalLval{.slot = slot, .width = 32, .is_signed = true},
                        .width = 32,
                        .is_signed = true};
  };
  auto mk_rd = [&]() {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::LocalReadExpr{.slot = slot, .width = 32, .is_signed = true}, .loc = loc});
  };
  ir::ForIrStmt fs;
  fs.init.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::AssignIrStmt{.lhs = mk_lv(), .rhs = ForeachIndexLiteral(init_val, loc)},
      .loc = loc}));
  fs.cond = std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::BinaryIrExpr{.op = cmp_op, .lhs = mk_rd(), .rhs = std::move(bound_e)},
                 .loc = loc});
  fs.step.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::AssignIrStmt{.lhs = mk_lv(),
                               .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                   .node = ir::BinaryIrExpr{.op = asc ? ir::IrBinaryOp::kAdd
                                                                      : ir::IrBinaryOp::kSub,
                                                            .lhs = mk_rd(),
                                                            .rhs = ForeachIndexLiteral(1, loc)},
                                   .loc = loc})},
      .loc = loc}));
  fs.body = std::move(inner_body);
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = loc});
}

}  // namespace

ir::IrStmtPtr BuildFixedForeachFor(uint32_t slot, int64_t left, int64_t right,
                                   ir::IrStmtPtr inner_body, SourceLoc loc) {
  const bool asc = (left <= right);
  return BuildForeachForLoop(slot, left, asc ? ir::IrBinaryOp::kLe : ir::IrBinaryOp::kGe,
                             ForeachIndexLiteral(right, loc), asc, std::move(inner_body), loc);
}

ir::IrStmtPtr BuildIndexForeachFor(uint32_t slot, ir::IrExprPtr coll_e, ir::IrStmtPtr inner_body,
                                   SourceLoc loc) {
  auto sz = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = std::make_unique<ir::HvlMethodCallIrExpr>(
          ir::HvlMethodCallIrExpr{.receiver = std::move(coll_e), .method = "__foreach_size"}),
      .loc = loc});
  return BuildForeachForLoop(slot, 0, ir::IrBinaryOp::kLt, std::move(sz), true,
                             std::move(inner_body), loc);
}

ir::IrExprPtr BuildAssocForeachIterCall(ir::IrExprPtr coll, std::string method, uint32_t slot,
                                        uint32_t w, bool sgn, ir::HvlKind hk, ClassId cid,
                                        SourceLoc loc) {
  ir::HvlMethodCallIrExpr mc;
  mc.receiver = std::move(coll);
  mc.method = std::move(method);
  mc.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::LocalReadExpr{.slot = slot, .width = w, .is_signed = sgn, .four_state = false},
      .loc = loc}));
  mc.arg_lvals.emplace_back(ir::IrLvalue{
      .target = ir::LocalLval{.slot = slot, .width = w, .is_signed = sgn, .four_state = false},
      .width = w,
      .is_signed = sgn,
      .hvl_kind = hk,
      .class_id = cid});
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc)), .loc = loc});
}

void PatchNestedHvlReadKinds(ir::IrExpr* expr, const std::vector<ir::HvlKind>& peeled_kinds,
                             ir::HvlKind target_elem_kind) noexcept {
  if (expr == nullptr || !IsContainerHvlKind(target_elem_kind))
    return;
  const ir::HvlKind leaf_ek =
      (target_elem_kind == ir::HvlKind::kString) ? ir::HvlKind::kNone : target_elem_kind;
  std::vector<ir::HvlIndexReadIrExpr*> chain;
  for (ir::IrExpr* cur = expr; cur != nullptr;) {
    auto* hr = std::get_if<ir::HvlIndexReadIrExpr>(&cur->node);
    if (hr == nullptr)
      break;
    chain.push_back(hr);
    cur = hr->handle_expr.get();
  }
  if (chain.empty())
    return;
  chain[0]->elem_kind = leaf_ek;
  if (peeled_kinds.size() == chain.size()) {
    std::ranges::reverse(chain);
    for (size_t i = 0u; i < chain.size(); ++i) {
      if (IsContainerHvlKind(peeled_kinds[i]))
        chain[i]->kind = peeled_kinds[i];
      const ir::HvlKind nk = (i + 1u < chain.size()) ? peeled_kinds[i + 1u] : leaf_ek;
      chain[i]->elem_kind = (nk == ir::HvlKind::kString) ? ir::HvlKind::kNone : nk;
    }
  }
}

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
  // IEEE 1800-2023 §8.14 / §23.9 lexical order: (1) local frame, (2) current class, (3) enclosing
  // scope.
  auto fill_cls = [&](const ir::SimClassDef& cdef, const ir::ClassFieldMeta& fm,
                      ResolvedArrayReceiver& out) {
    const ir::HvlKind hk =
        (fm.hvl_kind != ir::HvlKind::kNone) ? fm.hvl_kind
                                            : (fm.is_array ? ir::HvlKind::kDynArray : ir::HvlKind::kNone);
    return FillReceiverFromHvl(hk, fm.elem_width, fm.elem_signed, fm.four_state,
                               fm.hvl_elem_is_string, fm.hvl_elem_is_real, fm.hvl_key_is_string,
                               fm.class_id,
                               ResolveClassFieldRt(design_, class_field_types_, cdef, fm.name),
                               true, out);
  };
  auto fill_sig = [&](const ir::SimSignal& s, const lang::ResolvedType* rt,
                      ResolvedArrayReceiver& out) {
    return FillReceiverFromHvl(s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, false,
                               s.hvl_elem_is_string, s.hvl_elem_is_real, s.hvl_key_is_string,
                               s.class_id, rt, true, out);
  };
  ResolvedArrayReceiver rec;
  bool matched = false;
  if (const auto* id = std::get_if<lang::IdentExpr>(&mem->base->node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    bool shadowed = false;
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        shadowed = true;
        const auto& lm = (*fb->slots)[lit->second];
        const auto tit = fb->type_by_name.find(id->name);
        matched = FillReceiverFromHvl(lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_signed, false,
                                      lm.hvl_elem_is_string, lm.hvl_elem_is_real,
                                      lm.hvl_key_is_string, lm.class_id,
                                      tit != fb->type_by_name.end() ? &tit->second : nullptr, true,
                                      rec);
      } else if (const auto sait = fb->static_arrays.find(id->name);
                 sait != fb->static_arrays.end()) {
        shadowed = true;
        const auto tit = fb->static_types.find(id->name);
        matched = FillReceiverFromSimArray(sait->second, design_.arrays[sait->second.Index()],
                                           tit != fb->static_types.end() ? &tit->second : nullptr,
                                           rec);
      } else if (const auto ssit = fb->static_signals.find(id->name);
                 ssit != fb->static_signals.end()) {
        shadowed = true;
        const auto tit = fb->static_types.find(id->name);
        matched = fill_sig(design_.signals[ssit->second.Index()],
                           tit != fb->static_types.end() ? &tit->second : nullptr, rec);
      }
    }
    if (!shadowed && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end())
        shadowed = true, matched = fill_cls(cdef, cdef.fields[fit->second], rec);
      else if (const auto sfit = cdef.static_fields.find(id->name);
               sfit != cdef.static_fields.end())
        shadowed = true, matched = fill_sig(design_.signals[sfit->second.Index()], nullptr, rec);
    }
    if (!shadowed && sidx.has_value()) {
      const ScopeBinding b = LookupScopeBinding(*sidx, id->name);
      if (b.array.has_value())
        matched = FillReceiverFromSimArray(*b.array, design_.arrays[b.array->Index()], b.type, rec);
      else if (b.signal.has_value())
        matched = fill_sig(design_.signals[b.signal->Index()], b.type, rec);
    }
  }
  ir::IrExprPtr prebuilt_coll_expr;
  if (!matched) {
    if (const auto* bmem = std::get_if<lang::MemberExpr>(&mem->base->node); bmem != nullptr) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*bmem->base, sidx, fb))
        if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end())
          matched = fill_cls(*cdef, cdef->fields[fit->second], rec);
    } else if (const auto* bix = std::get_if<lang::IndexExpr>(&mem->base->node); bix != nullptr) {
      if (auto r = TryResolveIndexedArrayMethodReceiver(*bix, sidx, fb, pkg_ctx, loc)) {
        if (!r->has_value()) return std::unexpected(std::move(*r).error());
        auto& i = **r;
        rec.collection_kind = i.collection_kind, rec.elem_width = i.elem_width,
        rec.elem_signed = i.elem_signed, rec.elem_four_state = i.elem_four_state,
        rec.elem_is_string = i.elem_is_string, rec.elem_is_real = i.elem_is_real,
        rec.index_is_string = i.index_is_string, rec.elem_class_id = i.elem_class_id,
        rec.elem_rt = std::move(i.elem_rt), rec.is_assoc = i.is_assoc;
        prebuilt_coll_expr = std::move(i.prebuilt_collection_expr), matched = true;
      }
    }
  }
  if (!matched && !call.has_array_with) return std::nullopt;
  if (!matched) rec.collection_kind = ir::HvlKind::kQueue;
  if (RequiresWithClause(*kind_opt) && !call.has_array_with) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("array locator method '{}' requires a 'with (expr)' clause "
                                "(IEEE 1800-2023 §7.12.1)",
                                mem->member),
                    loc));
  }

  ir::ArrayMethodIrExpr am;
  am.kind = *kind_opt, am.fixed_array = rec.fixed_array, am.collection_kind = rec.collection_kind,
  am.elem_width = rec.elem_width, am.elem_signed = rec.elem_signed,
  am.elem_is_string = rec.elem_is_string, am.index_is_string = rec.index_is_string;

  if (!am.fixed_array.IsValid()) {
    if (prebuilt_coll_expr != nullptr) {
      am.collection_expr = std::move(prebuilt_coll_expr);
    } else {
      auto ce = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
      if (!ce.has_value()) return std::unexpected(std::move(ce).error());
      am.collection_expr = std::move(*ce);
    }
  }

  if (call.has_array_with && call.array_with_expr != nullptr && fb != nullptr) {
    const std::string iter =
        call.array_with_iter.empty() ? std::string("item") : std::string(call.array_with_iter);
    const ScopedValue slots_guard(fb->slot_by_name);
    const ScopedValue types_guard(fb->type_by_name);
    const ScopedValue idx_slots_guard(fb->array_with_index_slots);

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
    if (rec.elem_is_real || item_rt.kind == lang::BaseTypeKind::kReal) {
      (*fb->slots)[am.item_slot].is_real = true;
    }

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

    SVPP_ASSIGN_OR_RETURN(am.with_expr,
                          LowerExpr(*call.array_with_expr, sidx, fb, nullptr, pkg_ctx));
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
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc)), .loc = loc});
  }
  const auto kind_opt = ClassifyArrayMethod(mem.member);
  if (!kind_opt.has_value() || IsOrderingMethod(*kind_opt)) {
    return std::nullopt;
  }
  // Synthesize a zero-arg CallExpr view without cloning AST by only handling known array receivers.
  // IEEE 1800-2023 §8.14 / §23.9 lexical order: (1) local frame, (2) current class, (3) enclosing
  // scope.
  ir::ArrayMethodIrExpr am;
  am.kind = *kind_opt;
  bool is_array_recv = false;
  auto set_from_meta = [&](ir::HvlKind hk, uint32_t ew, bool es, bool estr, bool kstr) -> bool {
    if (hk != ir::HvlKind::kQueue && hk != ir::HvlKind::kDynArray &&
        hk != ir::HvlKind::kAssocArray && hk != ir::HvlKind::kFixedArrayRef)
      return false;
    am.collection_kind = hk, am.elem_width = ew, am.elem_signed = es, am.elem_is_string = estr;
    am.index_is_string = (hk == ir::HvlKind::kAssocArray) && kstr;
    return true;
  };
  auto set_from_sig = [&](const ir::SimSignal& s) {
    return set_from_meta(s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_is_string,
                         s.hvl_key_is_string);
  };
  auto set_from_arr = [&](ArrayId aid) {
    const ir::SimArray& arr = design_.arrays[aid.Index()];
    am.fixed_array = aid, am.elem_width = arr.elem_width, am.elem_signed = arr.elem_signed;
    return true;
  };
  if (const auto* id = std::get_if<lang::IdentExpr>(&mem.base->node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    bool shadowed = false;
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        shadowed = true;
        const auto& lm = (*fb->slots)[lit->second];
        is_array_recv = set_from_meta(lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_signed,
                                      lm.hvl_elem_is_string, lm.hvl_key_is_string);
      } else if (const auto sait = fb->static_arrays.find(id->name);
                 sait != fb->static_arrays.end()) {
        shadowed = true, is_array_recv = set_from_arr(sait->second);
      } else if (const auto ssit = fb->static_signals.find(id->name);
                 ssit != fb->static_signals.end()) {
        shadowed = true, is_array_recv = set_from_sig(design_.signals[ssit->second.Index()]);
      }
    }
    if (!shadowed && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        shadowed = true;
        const auto& fm = cdef.fields[fit->second];
        const ir::HvlKind hk =
            (fm.hvl_kind != ir::HvlKind::kNone) ? fm.hvl_kind
                                                : (fm.is_array ? ir::HvlKind::kDynArray : ir::HvlKind::kNone);
        is_array_recv =
            set_from_meta(hk, fm.elem_width, fm.elem_signed, fm.hvl_elem_is_string, fm.hvl_key_is_string);
      } else if (const auto sfit = cdef.static_fields.find(id->name);
                 sfit != cdef.static_fields.end()) {
        shadowed = true, is_array_recv = set_from_sig(design_.signals[sfit->second.Index()]);
      }
    }
    if (!shadowed && sidx.has_value()) {
      if (const auto aid = LookupScopeArray(*sidx, id->name))
        is_array_recv = set_from_arr(*aid);
      else if (const auto sig = LookupScopeSignal(*sidx, id->name))
        is_array_recv = set_from_sig(design_.signals[sig->Index()]);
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
  if (am.fixed_array.IsValid()) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(am), .loc = loc});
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
      return std::make_unique<ir::IrStmt>(
          ir::IrStmt{.node = std::make_unique<ir::HvlMethodCallIrStmt>(std::move(mc)), .loc = loc});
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
  auto resolve_cls_field = [&](const ir::SimClassDef& cdef, const ir::ClassFieldMeta& fm) {
    const ir::HvlKind hk =
        (fm.hvl_kind != ir::HvlKind::kNone) ? fm.hvl_kind
                                            : (fm.is_array ? ir::HvlKind::kDynArray : ir::HvlKind::kNone);
    matched = FillReceiverFromHvl(hk, fm.elem_width, fm.elem_signed, fm.four_state,
                                  fm.hvl_elem_is_string, fm.hvl_elem_is_real, false, fm.class_id,
                                  ResolveClassFieldRt(design_, class_field_types_, cdef, fm.name),
                                  false, rec);
  };
  auto resolve_sig = [&](const ir::SimSignal& s, const lang::ResolvedType* rt) {
    matched = FillReceiverFromHvl(s.hvl_kind, s.hvl_elem_width, s.hvl_elem_signed, false,
                                  s.hvl_elem_is_string, false, false, s.class_id, rt, false, rec);
  };
  if (const auto* id = std::get_if<lang::IdentExpr>(&mem->base->node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    bool shadowed = false;
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        shadowed = true;
        const auto& lm = (*fb->slots)[lit->second];
        const auto tit = fb->type_by_name.find(id->name);
        matched = FillReceiverFromHvl(lm.hvl_kind, lm.hvl_elem_width, lm.hvl_elem_signed, false,
                                      lm.hvl_elem_is_string, false, false, lm.class_id,
                                      tit != fb->type_by_name.end() ? &tit->second : nullptr, false,
                                      rec);
      } else if (const auto sait = fb->static_arrays.find(id->name);
                 sait != fb->static_arrays.end()) {
        shadowed = true;
        const auto tit = fb->static_types.find(id->name);
        matched = FillReceiverFromSimArray(sait->second, design_.arrays[sait->second.Index()],
                                           tit != fb->static_types.end() ? &tit->second : nullptr,
                                           rec);
      } else if (const auto ssit = fb->static_signals.find(id->name);
                 ssit != fb->static_signals.end()) {
        shadowed = true;
        const auto tit = fb->static_types.find(id->name);
        resolve_sig(design_.signals[ssit->second.Index()],
                    tit != fb->static_types.end() ? &tit->second : nullptr);
      }
    }
    if (!shadowed && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end())
        shadowed = true, resolve_cls_field(cdef, cdef.fields[fit->second]);
      else if (const auto sfit = cdef.static_fields.find(id->name);
               sfit != cdef.static_fields.end())
        shadowed = true, resolve_sig(design_.signals[sfit->second.Index()], nullptr);
    }
    if (!shadowed && sidx.has_value()) {
      const ScopeBinding b = LookupScopeBinding(*sidx, id->name);
      if (b.array.has_value())
        matched = FillReceiverFromSimArray(*b.array, design_.arrays[b.array->Index()], b.type, rec);
      else if (b.signal.has_value())
        resolve_sig(design_.signals[b.signal->Index()], b.type);
    }
  } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&mem->base->node); bmem != nullptr) {
    if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*bmem->base, sidx, fb))
      if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end())
        resolve_cls_field(*cdef, cdef->fields[fit->second]);
  }
  if (rec.is_assoc) {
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
  am.kind = *kind_opt, am.fixed_array = rec.fixed_array, am.collection_kind = rec.collection_kind,
  am.elem_width = rec.elem_width, am.elem_signed = rec.elem_signed,
  am.elem_is_string = rec.elem_is_string;

  if (!am.fixed_array.IsValid()) {
    auto ce = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
    if (!ce.has_value()) return std::unexpected(std::move(ce).error());
    am.collection_expr = std::move(*ce);
  }

  if (has_with && with_expr != nullptr && fb != nullptr) {
    const ScopedValue slots_guard(fb->slot_by_name);
    const ScopedValue types_guard(fb->type_by_name);
    const ScopedValue idx_slots_guard(fb->array_with_index_slots);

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

    SVPP_ASSIGN_OR_RETURN(am.with_expr, LowerExpr(*with_expr, sidx, fb, nullptr, pkg_ctx));
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(am), .loc = loc});
}

ir::HvlKind RangeDimKindToHvlKind(lang::RangeDim::Kind k) noexcept {
  if (k == lang::RangeDim::Kind::kQueue)
    return ir::HvlKind::kQueue;
  if (k == lang::RangeDim::Kind::kAssociative)
    return ir::HvlKind::kAssocArray;
  return ir::HvlKind::kDynArray;
}

bool IsQueueReturningArrayMethod(std::string_view name) noexcept {
  const auto k = ClassifyArrayMethod(name);
  if (!k.has_value() || IsOrderingMethod(*k))
    return false;
  return *k != ir::ArrayMethodKind::kSum && *k != ir::ArrayMethodKind::kProduct &&
         *k != ir::ArrayMethodKind::kAnd && *k != ir::ArrayMethodKind::kOr &&
         *k != ir::ArrayMethodKind::kXor;
}

bool CollectEnclosingLocalVarsForExpr(const lang::Stmt* stmt, const lang::IndexExpr* target,
                                      std::vector<const lang::VarDecl*>& out) {
  if (stmt == nullptr || target == nullptr) return false;
  auto ehas = [&](auto&& self, const lang::Expr* e) -> bool {
    if (e == nullptr) return false;
    return std::visit(
        [&](const auto& n) -> bool {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::IndexExpr>)
            return (&n == target) || self(self, n.base.get()) || self(self, n.index.get());
          else if constexpr (std::is_same_v<T, lang::MemberExpr>) return self(self, n.base.get());
          else if constexpr (std::is_same_v<T, lang::SliceExpr>)
            return self(self, n.base.get()) || self(self, n.lhs.get()) || self(self, n.rhs.get());
          else if constexpr (std::is_same_v<T, lang::UnaryExpr>) return self(self, n.operand.get());
          else if constexpr (std::is_same_v<T, lang::BinaryExpr> || std::is_same_v<T, lang::AssignExpr>)
            return self(self, n.lhs.get()) || self(self, n.rhs.get());
          else if constexpr (std::is_same_v<T, lang::TernaryExpr>)
            return self(self, n.cond.get()) || self(self, n.then_expr.get()) || self(self, n.else_expr.get());
          else if constexpr (std::is_same_v<T, lang::CastExpr>)
            return self(self, n.operand.get()) || self(self, n.width_expr.get());
          else if constexpr (std::is_same_v<T, lang::ConcatExpr> || std::is_same_v<T, lang::StreamExpr>)
            return std::ranges::any_of(n.elements, [&](const auto& el) { return self(self, el.get()); });
          else if constexpr (std::is_same_v<T, lang::ReplicateExpr>)
            return self(self, n.count.get()) || std::ranges::any_of(n.elements, [&](const auto& el) { return self(self, el.get()); });
          else if constexpr (std::is_same_v<T, lang::CallExpr>)
            return self(self, n.callee.get()) || self(self, n.array_with_expr.get()) ||
                   std::ranges::any_of(n.args, [&](const auto& a) { return self(self, a.get()); });
          else return false;
        },
        e->node);
  };
  auto rec = [&](const lang::Stmt* s) { return CollectEnclosingLocalVarsForExpr(s, target, out); };
  auto visit_scoped = [&](const auto& vars, const auto& children) {
    const size_t saved = out.size();
    for (const lang::VarDecl& vd : vars) {
      if (ehas(ehas, vd.init.get())) return true;
      out.push_back(&vd);
    }
    if (std::ranges::any_of(children, [&](const auto& c) { return rec(c.get()); })) return true;
    out.resize(saved);
    return false;
  };
  return std::visit(
      [&](const auto& n) -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::BlockStmt>) return visit_scoped(n.local_vars, n.stmts);
        else if constexpr (std::is_same_v<T, lang::ForkStmt>) return visit_scoped(n.locals, n.branches);
        else if constexpr (std::is_same_v<T, lang::AssignStmt> || std::is_same_v<T, lang::ForceReleaseStmt>)
          return ehas(ehas, n.lhs.get()) || ehas(ehas, n.rhs.get());
        else if constexpr (std::is_same_v<T, lang::ExprStmt>) return ehas(ehas, n.expr.get());
        else if constexpr (std::is_same_v<T, lang::ReturnStmt>) return ehas(ehas, n.value.get());
        else if constexpr (std::is_same_v<T, lang::IfStmt>)
          return ehas(ehas, n.cond.get()) || rec(n.then_branch.get()) || rec(n.else_branch.get());
        else if constexpr (std::is_same_v<T, lang::CaseStmt>)
          return ehas(ehas, n.selector.get()) || std::ranges::any_of(n.items, [&](const auto& ci) {
                   return std::ranges::any_of(ci.patterns, [&](const auto& p) { return ehas(ehas, p.get()); }) || rec(ci.body.get());
                 });
        else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          const size_t saved = out.size();
          for (const lang::VarDecl& iv : n.init_vars) {
            if (ehas(ehas, iv.init.get())) return true;
            out.push_back(&iv);
          }
          if (ehas(ehas, n.cond.get()) ||
              std::ranges::any_of(n.init_stmts, [&](const auto& s) { return rec(s.get()); }) ||
              std::ranges::any_of(n.step_stmts, [&](const auto& s) { return rec(s.get()); }) ||
              rec(n.body.get())) return true;
          out.resize(saved);
          return false;
        } else if constexpr (std::is_same_v<T, lang::WhileStmt> || std::is_same_v<T, lang::WaitStmt>)
          return ehas(ehas, n.cond.get()) || rec(n.body.get());
        else if constexpr (std::is_same_v<T, lang::ForeachStmt>) return ehas(ehas, n.array_expr.get()) || rec(n.body.get());
        else if constexpr (std::is_same_v<T, lang::RepeatStmt>) return ehas(ehas, n.count.get()) || rec(n.body.get());
        else if constexpr (std::is_same_v<T, lang::ForeverStmt> || std::is_same_v<T, lang::DelayStmt> ||
                             std::is_same_v<T, lang::EventCtrlStmt> || std::is_same_v<T, lang::CycleDelayStmt>)
          return rec(n.body.get());
        else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>)
          return ehas(ehas, n.cond.get()) || rec(n.pass_stmt.get()) || rec(n.fail_stmt.get());
        else if constexpr (std::is_same_v<T, lang::ExpectStmt> || std::is_same_v<T, lang::WaitOrderStmt>)
          return rec(n.pass_stmt.get()) || rec(n.fail_stmt.get());
        else return false;
      },
      stmt->node);
}

}  // namespace svpp::frontend::detail
