/**
 * @file lower_agg_param_eval.cpp
 * @brief Constant and dynamic aggregate-parameter member evaluation, indexed `new[]` element
 *        metadata, chained struct leaf root unwinding, and partial unpacked struct type inference.
 */
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

struct AggPathStep {
  std::string_view field;
  const lang::Expr* index = nullptr;
};

bool CollectAggPath(const lang::Expr& expr, const lang::IdentExpr*& root_id,
                    std::vector<AggPathStep>& steps) {
  steps.clear();
  const lang::Expr* cur = &expr;
  bool has_member = false;
  while (cur != nullptr) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      if (mem->base == nullptr) {
        return false;
      }
      steps.push_back(AggPathStep{.field = mem->member, .index = nullptr});
      has_member = true;
      cur = mem->base.get();
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      if (ix->base == nullptr || ix->index == nullptr) {
        return false;
      }
      steps.push_back(AggPathStep{.field = {}, .index = ix->index.get()});
      cur = ix->base.get();
    } else {
      break;
    }
  }
  if (!has_member || cur == nullptr) {
    return false;
  }
  root_id = std::get_if<lang::IdentExpr>(&cur->node);
  if (root_id == nullptr) {
    return false;
  }
  std::ranges::reverse(steps);
  return true;
}

const lang::AggregateConstValue* ProbeAggLeafTemplate(const lang::AggregateConstValue& cur,
                                                      std::span<const AggPathStep> steps,
                                                      size_t idx) {
  if (idx >= steps.size()) {
    return &cur;
  }
  const AggPathStep& st = steps[idx];
  if (st.index == nullptr) {
    if (const auto* sv = cur.AsStruct(); sv != nullptr) {
      for (const auto& [fn, fv] : sv->fields) {
        if (fn == st.field) {
          return ProbeAggLeafTemplate(fv, steps, idx + 1u);
        }
      }
    } else if (const auto* uv = cur.AsUnion(); uv != nullptr && uv->active_field == st.field) {
      return ProbeAggLeafTemplate(uv->value, steps, idx + 1u);
    }
    return nullptr;
  }
  if (const auto* av = cur.AsArray(); av != nullptr && !av->elements.empty()) {
    return ProbeAggLeafTemplate(av->elements[0], steps, idx + 1u);
  }
  return nullptr;
}

ir::IrExprPtr MakeAggLeafIr(const lang::AggregateConstValue& leaf, SourceLoc loc) {
  if (const auto* lv = leaf.AsLogic(); lv != nullptr) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
  }
  if (const auto* dv = leaf.AsDouble(); dv != nullptr) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*dv), false),
                              .is_real = true},
        .loc = loc});
  }
  if (const auto* sv = leaf.AsString(); sv != nullptr) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
  }
  return nullptr;
}

ir::IrExprPtr MakeAggDefaultLeafIr(const lang::AggregateConstValue* tmpl, SourceLoc loc) {
  if (tmpl == nullptr) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32u, true)}, .loc = loc});
  }
  if (tmpl->AsString() != nullptr) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::StringConstExpr{}, .loc = loc});
  }
  if (tmpl->AsDouble() != nullptr) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::Zero(64u, false), .is_real = true}, .loc = loc});
  }
  if (const auto* lv = tmpl->AsLogic(); lv != nullptr) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::Zero(std::max<uint32_t>(1u, lv->Width()),
                                                    lv->IsSigned())},
        .loc = loc});
  }
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32u, true)}, .loc = loc});
}

}  // namespace

std::optional<lang::AggregateConstValue> Lowerer::TryEvalAggregateMember(
    const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  const lang::IdentExpr* rid = nullptr;
  std::vector<AggPathStep> steps;
  if (!CollectAggPath(expr, rid, steps)) {
    return std::nullopt;
  }
  const auto agg = LookupAggregateParam(*rid, sidx, fb);
  if (agg == nullptr) {
    return std::nullopt;
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  const lang::AggregateConstValue* cur = agg.get();
  for (const AggPathStep& st : steps) {
    const lang::AggregateConstValue* next = nullptr;
    if (st.index == nullptr) {
      if (const auto* sv = cur->AsStruct(); sv != nullptr) {
        for (const auto& [fname, fval] : sv->fields) {
          if (fname == st.field) {
            next = &fval;
            break;
          }
        }
      } else if (const auto* uv = cur->AsUnion(); uv != nullptr && uv->active_field == st.field) {
        next = &uv->value;
      }
    } else {
      const auto* av = cur->AsArray();
      if (av == nullptr) {
        return std::nullopt;
      }
      const auto idx_v = EvalStaticI64(*st.index, eval_sidx, fb);
      if (!idx_v.has_value()) {
        return std::nullopt;
      }
      const auto slot = av->ResolveIndex(*idx_v);
      if (!slot.has_value() || *slot >= av->elements.size()) {
        return std::nullopt;
      }
      next = &av->elements[*slot];
    }
    if (next == nullptr) {
      return std::nullopt;
    }
    cur = next;
  }
  return *cur;
}

ir::IrExprPtr Lowerer::TryLowerAggregateParamMember(const lang::Expr& expr,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  if (const auto leaf = TryEvalAggregateMember(expr, sidx, fb); leaf.has_value()) {
    if (auto e = MakeAggLeafIr(*leaf, loc); e != nullptr) {
      return e;
    }
  }
  if (auto dyn_e = TryLowerDynamicAggregateParamMember(expr, sidx, fb, pkg_ctx, loc);
      dyn_e != nullptr) {
    return dyn_e;
  }
  if (auto lv = EvalStaticLogicExt(expr, sidx.value_or(scopes_.size()), fb);
      lv.has_value() && lv->has_value()) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = **lv}, .loc = loc});
  }
  return nullptr;
}

ir::IrExprPtr Lowerer::TryLowerDynamicAggregateParamMember(const lang::Expr& expr,
                                                           std::optional<size_t> sidx,
                                                           LocalFrameBuilder* fb,
                                                           const std::string& pkg_ctx,
                                                           SourceLoc loc) {
  const lang::IdentExpr* rid = nullptr;
  std::vector<AggPathStep> steps;
  if (!CollectAggPath(expr, rid, steps)) {
    return nullptr;
  }
  const auto agg = LookupAggregateParam(*rid, sidx, fb);
  if (agg == nullptr) {
    return nullptr;
  }
  const lang::AggregateConstValue* leaf_tmpl = ProbeAggLeafTemplate(*agg, steps, 0u);
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  constexpr size_t kMaxMuxLeaves = 4096u;
  size_t leaf_budget = kMaxMuxLeaves;

  std::vector<std::optional<uint32_t>> hoisted_slots(steps.size());
  std::vector<ir::IrExprPtr> hoisted_inits;
  for (size_t si = 0u; si < steps.size(); ++si) {
    if (steps[si].index == nullptr || EvalStaticI64(*steps[si].index, eval_sidx, fb).has_value()) {
      continue;
    }
    uint32_t slot = 0u;
    if (auto init_e = HoistSingleEvalIndexSlot(*steps[si].index, sidx, fb, pkg_ctx, loc, slot);
        init_e.has_value()) {
      hoisted_slots[si] = slot;
      hoisted_inits.push_back(std::move(*init_e));
    }
  }

  auto lower_step = [&](auto&& self, const lang::AggregateConstValue& cur,
                        size_t si) -> ir::IrExprPtr {
    if (si == steps.size()) {
      if (leaf_budget == 0u) {
        return nullptr;
      }
      --leaf_budget;
      return MakeAggLeafIr(cur, loc);
    }
    const AggPathStep& st = steps[si];
    if (st.index == nullptr) {
      if (const auto* sv = cur.AsStruct(); sv != nullptr) {
        for (const auto& [fn, fv] : sv->fields) {
          if (fn == st.field) {
            return self(self, fv, si + 1u);
          }
        }
      } else if (const auto* uv = cur.AsUnion(); uv != nullptr && uv->active_field == st.field) {
        return self(self, uv->value, si + 1u);
      }
      return nullptr;
    }
    const auto* av = cur.AsArray();
    if (av == nullptr || av->elements.empty()) {
      return nullptr;
    }
    const int64_t left = av->left_bound;
    const int64_t right = av->EffectiveRightBound();
    const bool asc = (left <= right);
    if (const auto cidx = EvalStaticI64(*st.index, eval_sidx, fb); cidx.has_value()) {
      if (const auto sl = av->ResolveIndex(*cidx); sl.has_value() && *sl < av->elements.size()) {
        return self(self, av->elements[*sl], si + 1u);
      }
      return MakeAggDefaultLeafIr(leaf_tmpl, loc);
    }
    if (av->elements.size() > leaf_budget) {
      return nullptr;
    }
    std::vector<ir::IrExprPtr> branches(av->elements.size());
    size_t first_valid = av->elements.size();
    for (size_t i = 0u; i < av->elements.size(); ++i) {
      branches[i] = self(self, av->elements[i], si + 1u);
      if (branches[i] != nullptr && first_valid == av->elements.size()) {
        first_valid = i;
      }
    }
    if (first_valid == av->elements.size()) {
      return nullptr;
    }
    ir::IrExprPtr acc = MakeAggDefaultLeafIr(leaf_tmpl, loc);
    for (size_t i = av->elements.size(); i-- > 0u;) {
      if (branches[i] == nullptr) {
        continue;
      }
      ir::IrExprPtr idx_lhs;
      if (hoisted_slots[si].has_value()) {
        idx_lhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::LocalReadExpr{.slot = *hoisted_slots[si],
                                      .width = 64u,
                                      .is_signed = true,
                                      .four_state = true},
            .loc = loc});
      } else {
        auto ie = LowerExpr(*st.index, sidx, fb, nullptr, pkg_ctx);
        if (!ie.has_value()) {
          return nullptr;
        }
        idx_lhs = std::move(*ie);
      }
      const int64_t sv_idx =
          asc ? (left + static_cast<int64_t>(i)) : (left - static_cast<int64_t>(i));
      auto cmp = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{
              .op = hoisted_slots[si].has_value() ? ir::IrBinaryOp::kCaseEq : ir::IrBinaryOp::kEq,
              .lhs = std::move(idx_lhs),
              .rhs = MakeConstI64(sv_idx, loc)},
          .loc = loc});
      acc = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::TernaryIrExpr{
              .cond = std::move(cmp), .then_expr = std::move(branches[i]), .else_expr = std::move(acc)},
          .loc = loc});
    }
    return acc;
  };
  ir::IrExprPtr mux = lower_step(lower_step, *agg, 0u);
  if (mux == nullptr || hoisted_inits.empty()) {
    return mux;
  }
  // Evaluate all hoisted dynamic index initializers strictly once left-to-right before selecting
  // any branch so nested indices are always initialized regardless of outer index values.
  ir::IrExprPtr init_cond;
  for (ir::IrExprPtr& init_e : hoisted_inits) {
    auto masked = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kBitAnd,
                                 .lhs = std::move(init_e),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::ConstExpr{.value = Logic4::Zero(64u, false)},
                                     .loc = loc})},
        .loc = loc});
    auto always_true = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kCaseEq,
                                 .lhs = std::move(masked),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::ConstExpr{.value = Logic4::Zero(64u, false)},
                                     .loc = loc})},
        .loc = loc});
    init_cond = (init_cond == nullptr)
                    ? std::move(always_true)
                    : std::make_unique<ir::IrExpr>(ir::IrExpr{
                          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kLogAnd,
                                                   .lhs = std::move(init_cond),
                                                   .rhs = std::move(always_true)},
                          .loc = loc});
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::TernaryIrExpr{.cond = std::move(init_cond),
                                .then_expr = std::move(mux),
                                .else_expr = MakeAggDefaultLeafIr(leaf_tmpl, loc)},
      .loc = loc});
}

void Lowerer::PopulateIndexedNewContainerMeta(const ir::IrLvalue& lhs, const lang::Expr& lhs_ast,
                                              std::optional<size_t> sidx,
                                              const LocalFrameBuilder* fb,
                                              ir::HvlNewIrExpr& hn) const {
  const auto* hil = ir::GetBoxedIf<ir::HvlIndexLval>(lhs.target);
  if (hil == nullptr) {
    return;
  }
  size_t idx_depth = 0u;
  const lang::Expr* base_e = &lhs_ast;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&base_e->node)) {
    if (!ix->base) break;
    ++idx_depth;
    base_e = ix->base.get();
  }
  uint32_t leaf_w = hn.elem_width;
  bool leaf_sg = hn.elem_signed, leaf_4s = false, leaf_str = hn.elem_is_string, leaf_gc = false;
  ir::HvlKind leaf_hk = ir::HvlKind::kNone;
  ir::HvlKind deeper_hk = ir::HvlKind::kNone;
  const lang::ResolvedType* leaf_rt = nullptr;
  std::string leaf_name;
  size_t total_udims = 0u;

  auto resolve_leaf_handle_kind = [&](ClassId cid, const std::optional<uint32_t>& cgid,
                                      ir::HvlKind stored_ek, const lang::ResolvedType* rt) {
    if (cid.IsValid()) {
      leaf_hk = ir::HvlKind::kClassObject, leaf_gc = true;
    } else if (cgid.has_value()) {
      leaf_hk = ir::HvlKind::kCovergroup, leaf_gc = true;
    } else if (rt != nullptr) {
      const ir::HvlKind lhk = ClassifyHvlKind(*rt, {}, sidx);
      if (IsScalarHandleHvlKind(lhk)) leaf_hk = lhk;
      leaf_gc = IsGcTracedHvlKind(lhk) && lhk != ir::HvlKind::kString;
    } else if (IsScalarHandleHvlKind(stored_ek)) {
      leaf_hk = stored_ek, leaf_gc = IsGcTracedHvlKind(stored_ek);
    }
  };
  auto check_deeper_dim = [&](std::span<const ir::ClassFieldDim> udims) {
    if (idx_depth + 1u < udims.size()) deeper_hk = udims[idx_depth + 1u].kind;
    total_udims = std::max(total_udims, udims.size());
  };
  auto apply_sig = [&](SignalId sid) {
    if (!sid.IsValid() || sid.Index() >= design_.signals.size()) return;
    const ir::SimSignal& s = design_.signals[sid.Index()];
    leaf_w = s.hvl_elem_width, leaf_sg = s.hvl_elem_signed, leaf_4s = s.hvl_elem_four_state;
    leaf_str = s.hvl_elem_is_string, leaf_name = s.name;
    hn.elem_max_bound = s.elem_queue_capacity;
    hn.elem_handle_offsets = s.embedded_handle_offsets;
    hn.elem_handle_kinds = s.embedded_handle_kinds;
    if (const auto dit = sig_unpacked_dim_count_.find(sid.raw);
        dit != sig_unpacked_dim_count_.end() && dit->second > 0u)
      total_udims = dit->second;
    if (const auto uit = design_.signal_unpacked_dims.find(sid.raw);
        uit != design_.signal_unpacked_dims.end())
      check_deeper_dim(uit->second);
    if (total_udims == 0u && fb != nullptr)
      if (const auto dit = fb->static_sig_unpacked_dims.find(sid.raw);
          dit != fb->static_sig_unpacked_dims.end())
        total_udims = dit->second;
    const lang::ResolvedType* rt = FindSignalType(sid);
    if (rt == nullptr && fb != nullptr)
      if (const auto sit = fb->static_types.find(s.name); sit != fb->static_types.end())
        rt = &sit->second;
    leaf_rt = rt;
    if (rt != nullptr && total_udims == 0u) total_udims = rt->unpacked_dims.size();
    resolve_leaf_handle_kind(s.class_id, s.covergroup_id, s.hvl_elem_kind, rt);
    if (total_udims == 0u && s.scope.IsValid() && s.scope.Index() < scopes_.size() &&
        scopes_[s.scope.Index()].elab != nullptr) {
      for (const lang::ElaboratedSignal& es : scopes_[s.scope.Index()].elab->Signals()) {
        if (es.name == s.name) {
          total_udims = es.unpacked_dims.size() + es.type.unpacked_dims.size();
          break;
        }
      }
    }
  };
  auto apply_local = [&](uint32_t slot) {
    if (fb == nullptr || slot >= fb->slots->size()) return;
    const ir::LocalSlotMeta& lm = (*fb->slots)[slot];
    leaf_w = lm.hvl_elem_width, leaf_sg = lm.hvl_elem_signed, leaf_4s = lm.hvl_elem_four_state;
    leaf_str = lm.hvl_elem_is_string, leaf_name = lm.name;
    hn.elem_max_bound = lm.elem_queue_capacity;
    hn.elem_handle_offsets = lm.embedded_handle_offsets;
    hn.elem_handle_kinds = lm.embedded_handle_kinds;
    if (const auto dit = fb->slot_unpacked_dims.find(slot); dit != fb->slot_unpacked_dims.end())
      total_udims = dit->second;
    check_deeper_dim(lm.unpacked_dims);
    if (const auto tit = fb->type_by_name.find(lm.name); tit != fb->type_by_name.end())
      leaf_rt = &tit->second;
    resolve_leaf_handle_kind(lm.class_id, lm.covergroup_id, lm.hvl_elem_kind, leaf_rt);
  };
  auto apply_class_field = [&](const ir::ClassFieldMeta& fm) {
    leaf_w = fm.elem_width, leaf_sg = fm.elem_signed, leaf_4s = fm.four_state;
    leaf_str = fm.hvl_elem_is_string, leaf_name = fm.name;
    hn.elem_max_bound = fm.elem_queue_capacity;
    hn.elem_handle_offsets = fm.embedded_handle_offsets;
    hn.elem_handle_kinds = fm.embedded_handle_kinds;
    check_deeper_dim(fm.unpacked_dims);
    if (fm.owner_class.IsValid() && fm.owner_class.Index() < class_field_types_.size())
      if (const auto cfit = class_field_types_[fm.owner_class.Index()].find(fm.name);
          cfit != class_field_types_[fm.owner_class.Index()].end())
        leaf_rt = &cfit->second, leaf_4s = leaf_4s || leaf_rt->four_state;
    resolve_leaf_handle_kind(fm.class_id, fm.covergroup_id, fm.hvl_elem_kind, leaf_rt);
    leaf_gc = leaf_gc || fm.hvl_elem_is_handle;
  };

  if (hil->handle_sig.IsValid()) {
    apply_sig(hil->handle_sig);
  } else if (hil->local_slot.has_value()) {
    apply_local(*hil->local_slot);
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&base_e->node);
             mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end())
        apply_class_field(cdef->fields[fit->second]);
      else if (const auto sfit = cdef->static_fields.find(mem->member);
               sfit != cdef->static_fields.end())
        apply_sig(sfit->second);
    } else if (const auto s_chain = TryResolveStructMemberChain(*base_e, sidx, fb);
               s_chain.has_value() && s_chain->leaf_field != nullptr) {
      const lang::ResolvedStructField& lf = *s_chain->leaf_field;
      total_udims = lf.unpacked_dims.size();
      if (idx_depth + 1u < lf.unpacked_dims.size()) {
        const auto dk = lf.unpacked_dims[idx_depth + 1u].kind;
        deeper_hk = (dk == lang::RangeDim::Kind::kQueue)
                        ? ir::HvlKind::kQueue
                        : (dk == lang::RangeDim::Kind::kAssociative ? ir::HvlKind::kAssocArray
                                                                    : ir::HvlKind::kDynArray);
      }
      leaf_w = (lf.packed_elem_width > 0u) ? lf.packed_elem_width : 32u;
      leaf_sg = lf.is_signed, leaf_4s = lf.four_state, leaf_str = lf.is_string;
      if (!lf.sub_fields.empty()) {
        CollectEmbeddedStructHandles(lf.sub_fields, 0u, hn.elem_handle_offsets,
                                     hn.elem_handle_kinds);
        CollectStructFieldSubHandleOffsets(*base_e, *s_chain, sidx, fb, hn.elem_handle_offsets,
                                           hn.elem_handle_kinds);
      } else if (!lf.is_string) {
        const StructLeafHandleInfo lhi = ResolveStructChainLeafHandle(*base_e, *s_chain, sidx, fb);
        if (IsScalarHandleHvlKind(lhi.hvl_kind)) {
          leaf_hk = lhi.hvl_kind;
          leaf_gc = IsGcTracedHvlKind(lhi.hvl_kind);
        }
      }
    }
  } else if (const auto* id = std::get_if<lang::IdentExpr>(&base_e->node); id != nullptr) {
    const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
    bool resolved = false;
    if (unqual && fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end())
        apply_local(lit->second), resolved = true;
      else if (const auto stit = fb->static_signals.find(id->name);
               stit != fb->static_signals.end())
        apply_sig(stit->second), resolved = true;
    }
    if (!resolved && unqual && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end())
        apply_class_field(cdef.fields[fit->second]), resolved = true;
      else if (const auto sfit = cdef.static_fields.find(id->name);
               sfit != cdef.static_fields.end())
        apply_sig(sfit->second), resolved = true;
    }
    if (!resolved && unqual && sidx.has_value())
      if (const auto sid = LookupScopeSignal(*sidx, id->name); sid.has_value())
        apply_sig(*sid), resolved = true;
    if (!resolved && !HasInnerNonPackageBinding(*id, sidx, fb))
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base_e->loc); psid.has_value())
        apply_sig(*psid);
  }

  const bool has_deeper = (total_udims > idx_depth + 1u);
  const bool leaf_is_scalar_handle = !has_deeper && IsScalarHandleHvlKind(leaf_hk);
  hn.elem_width = (has_deeper || leaf_is_scalar_handle) ? 64u : leaf_w;
  hn.elem_signed = !has_deeper && !leaf_is_scalar_handle && leaf_sg;
  hn.elem_is_string = !has_deeper && !leaf_is_scalar_handle && leaf_str;
  hn.elem_is_handle =
      has_deeper || (leaf_is_scalar_handle ? IsGcTracedHvlKind(leaf_hk) : leaf_gc);
  hn.elem_kind =
      has_deeper ? deeper_hk
                 : (leaf_is_scalar_handle
                        ? leaf_hk
                        : (leaf_str ? ir::HvlKind::kString : ir::HvlKind::kNone));
  if (has_deeper || leaf_is_scalar_handle) {
    hn.elem_handle_offsets.clear();
    hn.elem_handle_kinds.clear();
  } else if (!hn.elem_is_handle && !hn.elem_is_string) {
    hn.elem_four_state =
        leaf_4s && (leaf_rt == nullptr || leaf_rt->kind != lang::BaseTypeKind::kReal);
    if (leaf_rt != nullptr && !leaf_rt->struct_fields.empty()) {
      hn.elem_default_val = ComputeStructDefaultInit(nullptr, *leaf_rt, sidx, leaf_name);
    } else if (leaf_4s) {
      hn.elem_default_val = Logic4::AllX(hn.elem_width, hn.elem_signed);
    }
  }
}

void Lowerer::UnwindChainedStructLeafRoot(const lang::Expr*& base_e,
                                          std::vector<std::string_view>& field_names,
                                          std::optional<size_t> sidx,
                                          const LocalFrameBuilder* fb) const {
  for (uint32_t hop = 0u; hop < 16u && base_e != nullptr; ++hop) {
    if (!std::holds_alternative<lang::MemberExpr>(base_e->node)) break;
    const auto pchain = TryResolveStructMemberChain(*base_e, sidx, fb);
    if (!pchain.has_value() || pchain->root_expr == nullptr || pchain->root_expr == base_e) break;
    std::vector<std::string_view> prefix;
    for (const lang::Expr* cur = base_e; cur != nullptr && cur != pchain->root_expr;) {
      if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr)
        prefix.push_back(mem->member), cur = mem->base.get();
      else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr)
        cur = ix->base.get();
      else
        break;
    }
    if (prefix.empty()) break;
    std::ranges::reverse(prefix);
    field_names.insert(field_names.begin(), prefix.begin(), prefix.end());
    base_e = pchain->root_expr;
    while (const auto* ix = base_e ? std::get_if<lang::IndexExpr>(&base_e->node) : nullptr) {
      if (!ix->base) break;
      base_e = ix->base.get();
    }
  }
}

lang::ResolvedType Lowerer::BuildPartialUnpackedStructType(const lang::Expr& base,
                                                           const lang::ResolvedType& base_rt,
                                                           size_t depth, size_t urank,
                                                           std::optional<size_t> sidx,
                                                           const LocalFrameBuilder* fb) const {
  lang::ResolvedType rem_rt = base_rt;
  rem_rt.unpacked_dims.clear();
  auto append_sim_arr = [&](ArrayId aid) {
    const ir::SimArray& arr = design_.arrays[aid.Index()];
    for (size_t d = depth; d < arr.dims.size(); ++d) {
      rem_rt.unpacked_dims.push_back(lang::ResolvedUnpackedDim{.kind = lang::RangeDim::Kind::kRange,
                                                               .left = arr.dims[d].left,
                                                               .right = arr.dims[d].right,
                                                               .count = arr.dims[d].count});
    }
  };
  auto append_cfds = [&](std::span<const ir::ClassFieldDim> cfds) {
    for (size_t d = depth; d < cfds.size(); ++d) {
      const ir::ClassFieldDim& cfd = cfds[d];
      const lang::RangeDim::Kind rk =
          (cfd.kind == ir::HvlKind::kQueue)
              ? lang::RangeDim::Kind::kQueue
              : (cfd.kind == ir::HvlKind::kAssocArray
                     ? lang::RangeDim::Kind::kAssociative
                     : (cfd.fixed_size > 0u ? lang::RangeDim::Kind::kRange
                                            : lang::RangeDim::Kind::kDynamic));
      const int32_t left = cfd.fixed_descending
                               ? static_cast<int32_t>(cfd.fixed_lo + cfd.fixed_size - 1)
                               : static_cast<int32_t>(cfd.fixed_lo);
      const int32_t right = cfd.fixed_descending
                                ? static_cast<int32_t>(cfd.fixed_lo)
                                : static_cast<int32_t>(cfd.fixed_lo + cfd.fixed_size - 1);
      rem_rt.unpacked_dims.push_back(lang::ResolvedUnpackedDim{
          .kind = rk, .left = left, .right = right, .count = cfd.fixed_size});
    }
  };
  if (const auto* bid = std::get_if<lang::IdentExpr>(&base.node); bid != nullptr) {
    const bool unqual = bid->package_scope.empty() && bid->scope_chain.empty();
    if (unqual && fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(bid->name); lit != fb->slot_by_name.end())
        append_cfds((*fb->slots)[lit->second].unpacked_dims);
      else if (const auto ait = fb->static_arrays.find(bid->name); ait != fb->static_arrays.end())
        append_sim_arr(ait->second);
      else if (const auto sit = fb->static_signals.find(bid->name); sit != fb->static_signals.end())
        if (const auto uit = design_.signal_unpacked_dims.find(sit->second.raw);
            uit != design_.signal_unpacked_dims.end())
          append_cfds(uit->second);
    }
    if (rem_rt.unpacked_dims.empty() && unqual && sidx.has_value()) {
      const ScopeBinding b = LookupScopeBinding(*sidx, bid->name);
      if (b.array.has_value())
        append_sim_arr(*b.array);
      else if (b.signal.has_value())
        if (const auto uit = design_.signal_unpacked_dims.find(b.signal->raw);
            uit != design_.signal_unpacked_dims.end())
          append_cfds(uit->second);
    }
    if (rem_rt.unpacked_dims.empty() && !HasInnerNonPackageBinding(*bid, sidx, fb))
      if (const auto paid = LookupPackageArray(*bid, sidx, fb); paid.has_value())
        append_sim_arr(*paid);
  }
  if (rem_rt.unpacked_dims.empty()) {
    if (base_rt.unpacked_dims.size() >= urank) {
      rem_rt.unpacked_dims.assign(
          base_rt.unpacked_dims.begin() + static_cast<std::ptrdiff_t>(depth),
          base_rt.unpacked_dims.end());
    } else {
      for (size_t d = depth; d < urank; ++d) {
        rem_rt.unpacked_dims.push_back(
            lang::ResolvedUnpackedDim{.kind = lang::RangeDim::Kind::kDynamic});
      }
    }
  }
  return rem_rt;
}

}  // namespace svpp::frontend::detail
