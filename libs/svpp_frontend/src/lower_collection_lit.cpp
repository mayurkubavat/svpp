/**
 * @file lower_collection_lit.cpp
 * @brief Collection literal, nested assignment-pattern, and fixed-array call-argument lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void AlignStructHandleKinds(const std::vector<lang::ResolvedStructField>& fields,
                            std::vector<uint32_t>& offs, std::vector<ir::HvlKind>& kinds);

namespace {

constexpr uint32_t kMaxExpandedCollectionElems = 65536u;

[[nodiscard]] ir::HvlKind HvlKindForUnpackedDim(lang::RangeDim::Kind kind) noexcept {
  switch (kind) {
    case lang::RangeDim::Kind::kQueue:
      return ir::HvlKind::kQueue;
    case lang::RangeDim::Kind::kAssociative:
      return ir::HvlKind::kAssocArray;
    case lang::RangeDim::Kind::kDynamic:
    case lang::RangeDim::Kind::kSize:
    case lang::RangeDim::Kind::kRange:
      return ir::HvlKind::kDynArray;
  }
  return ir::HvlKind::kDynArray;
}

[[nodiscard]] bool IsFixedUnpackedDim(const lang::ResolvedUnpackedDim& d) noexcept {
  return (d.kind == lang::RangeDim::Kind::kSize || d.kind == lang::RangeDim::Kind::kRange) &&
         d.count > 0u;
}

[[nodiscard]] lang::ResolvedUnpackedDim HvlKindToResolvedDim(ir::HvlKind hk,
                                                             uint32_t fixed_size = 0u,
                                                             int64_t fixed_lo = 0,
                                                             bool fixed_desc = false,
                                                             bool key_is_string = false) {
  lang::ResolvedUnpackedDim rd;
  if (hk == ir::HvlKind::kQueue) {
    rd.kind = lang::RangeDim::Kind::kQueue;
  } else if (hk == ir::HvlKind::kAssocArray) {
    rd.kind = lang::RangeDim::Kind::kAssociative;
    if (key_is_string) {
      rd.assoc_key_type = "string";
    }
  } else if (fixed_size > 0u) {
    rd.kind = lang::RangeDim::Kind::kRange;
    const int64_t hi = fixed_lo + static_cast<int64_t>(fixed_size) - 1;
    rd.left = static_cast<int32_t>(fixed_desc ? hi : fixed_lo);
    rd.right = static_cast<int32_t>(fixed_desc ? fixed_lo : hi);
    rd.count = fixed_size;
  } else {
    rd.kind = lang::RangeDim::Kind::kDynamic;
  }
  return rd;
}

[[nodiscard]] lang::ResolvedUnpackedDim ClassDimToResolvedDim(const ir::ClassFieldDim& d) {
  return HvlKindToResolvedDim(d.kind, d.fixed_size, d.fixed_lo, d.fixed_descending,
                              d.key_is_string);
}

void ApplyAssocKeyInfo(ir::CollectionLitIrExpr& clit, const AssocKeyInfo& aki) noexcept {
  clit.key_is_string = aki.is_string, clit.key_width = aki.key_width,
  clit.key_signed = aki.key_signed;
}

}  // namespace

lang::ResolvedUnpackedDim Lowerer::ResolveUnpackedRangeDim(const lang::RangeDim& d,
                                                           size_t eval_sidx,
                                                           const LocalFrameBuilder* fb) const {
  lang::ResolvedUnpackedDim rd;
  rd.kind = d.kind, rd.assoc_key_type = d.assoc_key_type;
  if (d.kind == lang::RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
    const auto hi = EvalStaticI64(*d.msb, eval_sidx, fb);
    const auto lo = EvalStaticI64(*d.lsb, eval_sidx, fb);
    if (hi.has_value() && lo.has_value()) {
      rd.left = static_cast<int32_t>(*hi), rd.right = static_cast<int32_t>(*lo);
      const uint64_t diff = (*hi >= *lo)
                                ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
      rd.count = (diff >= std::numeric_limits<uint32_t>::max())
                     ? std::numeric_limits<uint32_t>::max()
                     : static_cast<uint32_t>(diff + 1u);
    }
  } else if (d.kind == lang::RangeDim::Kind::kSize && d.msb != nullptr) {
    if (const auto sz = EvalStaticI64(*d.msb, eval_sidx, fb); sz.has_value()) {
      rd.left = 0, rd.right = static_cast<int32_t>(std::max<int64_t>(0, *sz - 1));
      rd.count = static_cast<uint32_t>(std::max<int64_t>(0, *sz));
    }
  }
  return rd;
}

bool Lowerer::IsCollectionLiteral(const lang::Expr& expr, ir::HvlKind kind) {
  if (kind == ir::HvlKind::kAssocArray)
    return std::holds_alternative<lang::AssignPatternExpr>(expr.node);
  return (kind == ir::HvlKind::kQueue || kind == ir::HvlKind::kDynArray) &&
         (std::holds_alternative<lang::AssignPatternExpr>(expr.node) ||
          std::holds_alternative<lang::ConcatExpr>(expr.node));
}

Status Lowerer::PopulateCollectionLitPattern(ir::CollectionLitIrExpr& clit,
                                             const lang::AssignPatternExpr& pat,
                                             const lang::ResolvedUnpackedDim* this_dim,
                                             const lang::ResolvedType* elem_hint,
                                             std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                             const std::string& pkg_ctx, SourceLoc loc,
                                             const lang::DataType* leaf_ast_dt) {
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  const bool elem_has_udims = (elem_hint != nullptr && !elem_hint->unpacked_dims.empty());

  auto lower_item_expr = [&](const lang::Expr& element) -> Result<ir::IrExprPtr> {
    const auto* ep = std::get_if<lang::AssignPatternExpr>(&element.node);
    const bool skip_empty_struct_hint = (ep != nullptr && ep->items.empty() && !elem_has_udims);
    const lang::ResolvedType* eh = skip_empty_struct_hint ? nullptr : elem_hint;
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, LowerExpr(element, sidx, fb, eh, pkg_ctx));
    if (!elem_has_udims &&
        (clit.elem_kind == ir::HvlKind::kQueue || clit.elem_kind == ir::HvlKind::kDynArray)) {
      if (auto* inner = ir::GetBoxedIf<ir::CollectionLitIrExpr>(ev->node); inner != nullptr) {
        inner->kind = clit.elem_kind;
      }
    }
    return ev;
  };

  auto build_broadcast_default = [&](auto&& self, const lang::Expr* leaf_val,
                                     const lang::ResolvedType& hint) -> Result<ir::IrExprPtr> {
    if (hint.unpacked_dims.empty()) {
      if (leaf_val != nullptr) {
        return LowerExpr(*leaf_val, sidx, fb, hint.struct_fields.empty() ? nullptr : &hint,
                         pkg_ctx);
      }
      if (hint.kind == lang::BaseTypeKind::kString) {
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::StringConstExpr{.value = {}}, .loc = loc});
      }
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(std::max<uint32_t>(1u, hint.width),
                                                                 hint.is_signed)},
                     .loc = loc});
    }
    const lang::ResolvedUnpackedDim& d0 = hint.unpacked_dims.front();
    ir::CollectionLitIrExpr sub;
    sub.kind = HvlKindForUnpackedDim(d0.kind);
    if (sub.kind == ir::HvlKind::kAssocArray) {
      if (const auto aki =
              TryResolveAssocKeyDim(lang::RangeDim{.kind = lang::RangeDim::Kind::kAssociative,
                                                   .assoc_key_type = d0.assoc_key_type},
                                    sidx)) {
        ApplyAssocKeyInfo(sub, *aki);
      }
    }
    const bool has_more = hint.unpacked_dims.size() >= 2u;
    if (has_more) {
      sub.elem_width = 64u, sub.elem_signed = false, sub.elem_is_string = false,
      sub.elem_is_handle = true, sub.elem_kind = HvlKindForUnpackedDim(hint.unpacked_dims[1].kind);
    } else {
      sub.elem_width = (hint.width > 0u) ? hint.width : 64u;
      sub.elem_signed = hint.is_signed;
      sub.elem_four_state = hint.four_state;
      sub.elem_is_string = (hint.kind == lang::BaseTypeKind::kString);
      const ir::HvlKind leaf_hk = ClassifyHvlKind(hint, {}, sidx);
      sub.elem_is_handle = IsGcTracedHvlKind(leaf_hk) && leaf_hk != ir::HvlKind::kString;
      if (!hint.struct_fields.empty()) {
        CollectStructHandleOffsets(leaf_ast_dt, hint, sidx, {}, sub.elem_handle_offsets);
        AlignStructHandleKinds(hint.struct_fields, sub.elem_handle_offsets, sub.elem_handle_kinds);
      }
    }
    lang::ResolvedType next_hint = hint;
    next_hint.unpacked_dims.erase(next_hint.unpacked_dims.begin());
    const uint32_t cnt =
        IsFixedUnpackedDim(d0) ? std::min<uint32_t>(d0.count, kMaxExpandedCollectionElems) : 0u;
    sub.elems.reserve(cnt);
    for (uint32_t i = 0u; i < cnt; ++i) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, self(self, leaf_val, next_hint));
      sub.elems.push_back(std::move(ev));
    }
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = std::make_unique<ir::CollectionLitIrExpr>(std::move(sub)), .loc = loc});
  };

  // Fixed-size unpacked array keyed/default assignment pattern (`'{0: v0, default: d}`).
  if (clit.kind != ir::HvlKind::kAssocArray && this_dim != nullptr &&
      IsFixedUnpackedDim(*this_dim) && this_dim->count <= kMaxExpandedCollectionElems &&
      !pat.items.empty() && pat.items[0].key.has_value()) {
    const uint32_t count = this_dim->count;
    std::vector<const lang::Expr*> slots(count, nullptr);
    const lang::Expr* default_expr = nullptr;
    for (const lang::PatternItem& it : pat.items) {
      if (it.value == nullptr) {
        continue;
      }
      if (!it.key.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "assignment pattern mixes positional and keyed items", loc));
      }
      if (*it.key == "default") {
        default_expr = it.value.get();
        continue;
      }
      std::optional<int64_t> key_idx;
      int64_t parsed = 0;
      const char* kb = it.key->data();
      const char* ke = kb + it.key->size();
      if (const auto res = std::from_chars(kb, ke, parsed);
          res.ec == std::errc{} && res.ptr == ke) {
        key_idx = parsed;
      } else if (it.key_expr != nullptr) {
        if (auto ev = EvalStaticI64(*it.key_expr, eval_sidx, fb); ev.has_value()) {
          key_idx = *ev;
        }
      }
      if (key_idx.has_value()) {
        const int64_t norm = (this_dim->left > this_dim->right) ? (this_dim->left - *key_idx)
                                                                : (*key_idx - this_dim->left);
        if (norm >= 0 && static_cast<uint64_t>(norm) < count) {
          slots[static_cast<size_t>(norm)] = it.value.get();
        }
      }
    }
    clit.elems.reserve(count);
    for (uint32_t i = 0u; i < count; ++i) {
      const lang::Expr* vexpr = (slots[i] != nullptr) ? slots[i] : default_expr;
      if (vexpr != nullptr) {
        if (elem_has_udims && !std::holds_alternative<lang::AssignPatternExpr>(vexpr->node) &&
            slots[i] == nullptr) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, build_broadcast_default(build_broadcast_default,
                                                                          vexpr, *elem_hint));
          clit.elems.push_back(std::move(ev));
        } else {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, lower_item_expr(*vexpr));
          clit.elems.push_back(std::move(ev));
        }
      } else if (elem_has_udims) {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, build_broadcast_default(build_broadcast_default,
                                                                        nullptr, *elem_hint));
        clit.elems.push_back(std::move(ev));
      } else if (clit.elem_is_string) {
        clit.elems.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::StringConstExpr{.value = {}}, .loc = loc}));
      } else {
        clit.elems.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::Zero(clit.elem_width, clit.elem_signed)},
            .loc = loc}));
      }
    }
    return OkStatus();
  }

  for (const lang::PatternItem& it : pat.items) {
    if (it.value == nullptr) {
      continue;
    }
    if (clit.kind == ir::HvlKind::kAssocArray) {
      if (!it.key && it.key_expr == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "expected associative array key", loc));
      }
      if (it.key && *it.key == "default") {
        if (clit.key_is_string) {
          clit.assoc_str_keys.emplace_back();
        } else {
          clit.assoc_keys.emplace_back();
        }
      } else if (clit.key_is_string) {
        std::optional<std::string> parsed_str;
        if (it.key_expr != nullptr) {
          if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&it.key_expr->node);
              sl != nullptr) {
            parsed_str = sl->value;
          } else if (auto sk = EvalStaticString(*it.key_expr, eval_sidx, fb); sk.has_value()) {
            parsed_str = std::move(*sk);
          }
        }
        if (!parsed_str.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "unsupported associative array key", loc));
        }
        clit.assoc_str_keys.emplace_back(std::move(*parsed_str));
      } else {
        std::optional<int64_t> parsed_key;
        if (it.key && !it.key->empty()) {
          int64_t k = 0;
          const char* end = it.key->data() + it.key->size();
          const auto res = std::from_chars(it.key->data(), end, k);
          if (res.ec == std::errc{} && res.ptr == end) {
            parsed_key = k;
          }
        }
        if (!parsed_key && it.key_expr != nullptr) {
          if (auto ev = EvalStaticI64(*it.key_expr, eval_sidx, fb); ev.has_value()) {
            parsed_key = *ev;
          }
        }
        if (!parsed_key && it.key && !it.key->empty()) {
          if (auto lv = Logic4::ParseSvLiteral(*it.key); lv.has_value() && lv->IsKnown()) {
            if (auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
              parsed_key = static_cast<int64_t>(*u);
            }
          } else {
            lang::IdentExpr tmp_id;
            const size_t sep = it.key->rfind("::");
            if (sep != std::string::npos) {
              tmp_id.package_scope = it.key->substr(0, sep);
              tmp_id.name = it.key->substr(sep + 2u);
            } else {
              tmp_id.name = *it.key;
            }
            lang::Expr tmp_e{.node = std::move(tmp_id), .loc = loc};
            if (auto ev = EvalStaticI64(tmp_e, eval_sidx, fb); ev.has_value()) {
              parsed_key = *ev;
            } else if (sep == std::string::npos) {
              auto find_enum = [&](const auto& td_map) {
                for (const auto& [_, trt] : td_map) {
                  for (const auto& [ename, eval] : trt.enum_members) {
                    if (ename == *it.key && eval.IsKnown()) {
                      if (auto u = eval.Resize(64u, eval.IsSigned()).ToU64(); u.has_value()) {
                        parsed_key = static_cast<int64_t>(*u);
                        return true;
                      }
                    }
                  }
                }
                return false;
              };
              if (!find_enum(block_typedefs_) && current_class_.IsValid()) {
                ClassId walk = current_class_;
                for (uint32_t g = 0u;
                     g < 32u && walk.IsValid() && walk.Index() < design_.classes.size();
                     ++g, walk = design_.classes[walk.Index()].base_class) {
                  if (walk.Index() < class_param_envs_.size() &&
                      find_enum(class_param_envs_[walk.Index()].typedefs)) {
                    break;
                  }
                }
              }
            }
          }
        }
        if (!parsed_key) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "unsupported associative array key", loc));
        }
        clit.assoc_keys.emplace_back(*parsed_key);
      }
    } else if (it.is_replication) {
      if (const auto* rep = std::get_if<lang::ReplicateExpr>(&it.value->node);
          rep != nullptr && rep->count != nullptr) {
        if (const auto cnt = EvalStaticI64(*rep->count, eval_sidx, fb);
            cnt.has_value() && *cnt >= 0 && clit.elems.size() <= kMaxExpandedCollectionElems &&
            (rep->elements.empty() ||
             static_cast<uint64_t>(*cnt) <=
                 (kMaxExpandedCollectionElems - clit.elems.size()) / rep->elements.size())) {
          for (int64_t ri = 0; ri < *cnt; ++ri) {
            for (const lang::ExprPtr& rel : rep->elements) {
              if (rel != nullptr) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, lower_item_expr(*rel));
                clit.elems.push_back(std::move(ev));
              }
            }
          }
          continue;
        }
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, lower_item_expr(*it.value));
    clit.elems.push_back(std::move(ev));
  }
  return OkStatus();
}

Result<ir::IrExprPtr> Lowerer::LowerAssignPatternExpr(const lang::AssignPatternExpr& node,
                                                      const lang::ResolvedType* struct_hint,
                                                      std::optional<size_t> sidx,
                                                      LocalFrameBuilder* fb,
                                                      const std::string& pkg_ctx, SourceLoc loc) {
  const lang::ResolvedType* target_rt = struct_hint;
  lang::ResolvedType resolved_pat_rt;
  const auto has_packed_agg = [](const lang::ResolvedType& rt) noexcept {
    return !rt.struct_fields.empty() || (rt.is_packed && !rt.packed_dims.empty());
  };
  lang::DataType pdt;
  bool has_pdt = false;
  if ((target_rt == nullptr || (!has_packed_agg(*target_rt) && target_rt->unpacked_dims.empty())) &&
      !node.target_type.empty()) {
    pdt.kind = lang::BaseTypeKind::kNamed;
    pdt.type_name = node.target_type, pdt.package_name = node.package_scope, has_pdt = true;
    resolved_pat_rt = ResolveDataTypeFull(pdt, sidx);
    if (resolved_pat_rt.unpacked_dims.empty()) {
      if (const auto* td_udims = LookupTypedefUnpackedDims(pdt, sidx); td_udims != nullptr) {
        const size_t eval_sidx = sidx.value_or(scopes_.size());
        for (const lang::RangeDim& ud : *td_udims)
          resolved_pat_rt.unpacked_dims.push_back(ResolveUnpackedRangeDim(ud, eval_sidx, fb));
      }
    }
    if (has_packed_agg(resolved_pat_rt) || !resolved_pat_rt.unpacked_dims.empty())
      target_rt = &resolved_pat_rt;
  }
  if (target_rt != nullptr && target_rt->unpacked_dims.empty() && has_packed_agg(*target_rt)) {
    return LowerStructAssignPattern(node, *target_rt, sidx, fb, pkg_ctx, loc);
  }

  const bool has_udims = (target_rt != nullptr && !target_rt->unpacked_dims.empty());
  const bool has_inner_udims = (target_rt != nullptr && target_rt->unpacked_dims.size() >= 2u);
  const lang::ResolvedUnpackedDim* this_dim =
      has_udims ? &target_rt->unpacked_dims.front() : nullptr;

  ir::CollectionLitIrExpr clit;
  clit.kind = has_udims ? HvlKindForUnpackedDim(this_dim->kind) : ir::HvlKind::kQueue;
  if (clit.kind == ir::HvlKind::kAssocArray && this_dim != nullptr) {
    if (const auto aki =
            TryResolveAssocKeyDim(lang::RangeDim{.kind = lang::RangeDim::Kind::kAssociative,
                                                 .assoc_key_type = this_dim->assoc_key_type},
                                  sidx)) {
      ApplyAssocKeyInfo(clit, *aki);
    }
  }
  if (has_inner_udims) {
    clit.elem_width = 64u, clit.elem_signed = false, clit.elem_is_string = false,
    clit.elem_is_handle = true,
    clit.elem_kind = HvlKindForUnpackedDim(target_rt->unpacked_dims[1].kind);
  } else {
    clit.elem_width = (target_rt != nullptr && target_rt->width > 0u) ? target_rt->width : 64u;
    clit.elem_signed = (target_rt != nullptr) && target_rt->is_signed;
    clit.elem_four_state = (target_rt != nullptr) && target_rt->four_state;
    clit.elem_is_string = (target_rt != nullptr && target_rt->kind == lang::BaseTypeKind::kString);
    if (target_rt != nullptr) {
      const ir::HvlKind leaf_hk = ClassifyHvlKind(*target_rt, {}, sidx);
      clit.elem_is_handle = IsGcTracedHvlKind(leaf_hk) && leaf_hk != ir::HvlKind::kString;
      if (!target_rt->struct_fields.empty()) {
        CollectStructHandleOffsets(has_pdt ? &pdt : nullptr, *target_rt, sidx, {},
                                   clit.elem_handle_offsets);
        AlignStructHandleKinds(target_rt->struct_fields, clit.elem_handle_offsets,
                               clit.elem_handle_kinds);
      }
    }
  }

  lang::ResolvedType elem_hint_storage;
  const lang::ResolvedType* item_hint = nullptr;
  if (target_rt != nullptr && (has_packed_agg(*target_rt) || has_inner_udims)) {
    elem_hint_storage = *target_rt;
    if (!elem_hint_storage.unpacked_dims.empty())
      elem_hint_storage.unpacked_dims.erase(elem_hint_storage.unpacked_dims.begin());
    item_hint = &elem_hint_storage;
  }

  SVPP_RETURN_IF_ERROR(PopulateCollectionLitPattern(
      clit, node, this_dim, item_hint, sidx, fb, pkg_ctx, loc, has_pdt ? &pdt : nullptr));
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)), .loc = loc});
}

Result<ir::IrExprPtr> Lowerer::LowerCollectionLiteral(
    const lang::Expr& expr, const ir::IrLvalue& lhs, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc, const lang::Expr* lhs_ast) {
  ir::CollectionLitIrExpr clit;
  clit.kind = lhs.hvl_kind;
  clit.elem_width = 32;
  clit.elem_signed = true;
  const lang::ResolvedType* raw_elem_type = nullptr;
  lang::ResolvedType struct_field_elem_rt;
  const bool resolved_struct_field =
      lhs_ast != nullptr &&
      PopulateStructFieldCollectionLit(*lhs_ast, sidx, fb, clit, struct_field_elem_rt);
  if (resolved_struct_field && !struct_field_elem_rt.struct_fields.empty()) {
    raw_elem_type = &struct_field_elem_rt;
  }
  std::vector<lang::ResolvedUnpackedDim> full_dims;
  size_t peel_count = 0u;
  const size_t eval_sidx = sidx.value_or(scopes_.size());

  auto resolve_owner = [&](const ir::IrExpr& obj_e) -> ClassId {
    if (std::holds_alternative<ir::ThisIrExpr>(obj_e.node))
      return current_class_;
    if (const auto* sig = std::get_if<ir::SignalReadExpr>(&obj_e.node))
      return design_.signals[sig->signal.Index()].class_id;
    if (const auto* local = std::get_if<ir::LocalReadExpr>(&obj_e.node);
        local != nullptr && fb != nullptr && local->slot < fb->slots->size())
      return (*fb->slots)[local->slot].class_id;
    return ClassId::Invalid();
  };
  auto lookup_sig_type = [&](const ir::SimSignal& s) -> const lang::ResolvedType* {
    if (const auto* rt = FindSignalType(s.id))
      return rt;
    if (fb)
      if (const auto it = fb->static_types.find(s.name); it != fb->static_types.end())
        return &it->second;
    return nullptr;
  };
  auto copy_coll = [&](uint32_t ew, bool es, bool e4s, bool estr, bool eh, bool kstr, uint32_t kw,
                       bool ks, ir::HvlKind ek, const std::vector<uint32_t>& offs,
                       const std::vector<ir::HvlKind>& kinds) {
    clit.elem_width = ew, clit.elem_signed = es, clit.elem_four_state = e4s;
    clit.elem_is_string = estr, clit.elem_is_handle = eh, clit.key_is_string = kstr;
    clit.key_width = kw, clit.key_signed = ks, clit.elem_kind = ek;
    clit.elem_handle_offsets = offs, clit.elem_handle_kinds = kinds;
  };
  auto append_range_dims = [&](const lang::DataType& dt,
                               const lang::CompactVector<lang::RangeDim>& vdims,
                               std::optional<size_t> dim_sidx) {
    const size_t ds = dim_sidx.value_or(eval_sidx);
    for (const lang::RangeDim& d : vdims)
      full_dims.push_back(ResolveUnpackedRangeDim(d, ds, fb));
    if (const auto* td_u = LookupTypedefUnpackedDims(dt, dim_sidx); td_u != nullptr)
      for (const lang::RangeDim& d : *td_u)
        full_dims.push_back(ResolveUnpackedRangeDim(d, ds, fb));
  };
  auto fill_fallback_dims = [&](const lang::ResolvedUnpackedDim& outer_dim, ir::HvlKind inner_hk,
                                size_t total_ud) {
    if (raw_elem_type != nullptr && !raw_elem_type->unpacked_dims.empty() &&
        (total_ud == 0u || raw_elem_type->unpacked_dims.size() == total_ud)) {
      full_dims = raw_elem_type->unpacked_dims;
      return;
    }
    full_dims.push_back(outer_dim);
    if (raw_elem_type != nullptr && !raw_elem_type->unpacked_dims.empty() &&
        1u + raw_elem_type->unpacked_dims.size() == total_ud) {
      full_dims.insert(full_dims.end(), raw_elem_type->unpacked_dims.begin(),
                       raw_elem_type->unpacked_dims.end());
      return;
    }
    const size_t target_n = std::max<size_t>(total_ud, IsContainerHvlKind(inner_hk) ? 2u : 1u);
    for (size_t d = 1u; d < target_n; ++d) {
      const ir::HvlKind dk =
          (d == 1u && IsContainerHvlKind(inner_hk)) ? inner_hk : ir::HvlKind::kDynArray;
      full_dims.push_back(HvlKindToResolvedDim(dk));
    }
  };
  bool has_lhs_handle_offsets = resolved_struct_field;
  const lang::DataType* leaf_ast_dt = nullptr;
  auto populate_from_signal = [&](const ir::SimSignal& s, bool from_index) {
    copy_coll(s.hvl_elem_width, s.hvl_elem_signed, s.hvl_elem_four_state, s.hvl_elem_is_string,
              s.class_id.IsValid() || (!from_index && IsGcTracedHvlKind(s.hvl_elem_kind)),
              !from_index && s.hvl_key_is_string, from_index ? 0u : s.hvl_key_width,
              from_index || s.hvl_key_signed, from_index ? ir::HvlKind::kNone : s.hvl_elem_kind,
              s.embedded_handle_offsets, s.embedded_handle_kinds);
    has_lhs_handle_offsets = true, leaf_ast_dt = ResolveSignalAstType(s.id);
    raw_elem_type = lookup_sig_type(s);
    const std::optional<size_t> sig_sidx = (s.scope.IsValid() && s.scope.Index() < scopes_.size())
                                               ? std::optional<size_t>{s.scope.Index()}
                                               : sidx;
    if (sig_sidx.has_value() && scopes_[*sig_sidx].elab != nullptr) {
      for (const lang::ElaboratedSignal& es : scopes_[*sig_sidx].elab->Signals()) {
        if (es.name == s.name) {
          full_dims = es.unpacked_dims;
          if (scopes_[*sig_sidx].elab->decl != nullptr) {
            if (const lang::VarDecl* decl =
                    LookupModuleVarDecl(scopes_[*sig_sidx].elab->decl, s.name);
                decl != nullptr && full_dims.size() == decl->unpacked_dims.size()) {
              if (const auto* td_u = LookupTypedefUnpackedDims(decl->type, sig_sidx);
                  td_u != nullptr) {
                for (const lang::RangeDim& d : *td_u)
                  full_dims.push_back(ResolveUnpackedRangeDim(d, *sig_sidx, fb));
              }
            }
          }
          break;
        }
      }
    }
    if (full_dims.empty()) {
      size_t total_ud = 0u;
      if (fb != nullptr)
        if (const auto dit = fb->static_sig_unpacked_dims.find(s.id.raw);
            dit != fb->static_sig_unpacked_dims.end())
          total_ud = dit->second;
      fill_fallback_dims(HvlKindToResolvedDim(s.hvl_kind, s.fixed_array_size, s.fixed_array_lo,
                                              s.fixed_array_descending, s.hvl_key_is_string),
                         s.hvl_elem_kind, total_ud);
    }
  };
  auto populate_from_local = [&](uint32_t slot, bool from_index) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[slot];
    copy_coll(lm.hvl_elem_width, lm.hvl_elem_signed, lm.hvl_elem_four_state, lm.hvl_elem_is_string,
              lm.class_id.IsValid() || (!from_index && IsGcTracedHvlKind(lm.hvl_elem_kind)),
              !from_index && lm.hvl_key_is_string, from_index ? 0u : lm.hvl_key_width,
              from_index || lm.hvl_key_signed, from_index ? ir::HvlKind::kNone : lm.hvl_elem_kind,
              lm.embedded_handle_offsets, lm.embedded_handle_kinds);
    has_lhs_handle_offsets = true;
    if (const auto ait = fb->slot_ast_types.find(slot); ait != fb->slot_ast_types.end())
      leaf_ast_dt = ait->second;
    if (const auto it = fb->type_by_name.find(lm.name); it != fb->type_by_name.end())
      raw_elem_type = &it->second;
    if (fb->subprogram != nullptr) {
      for (const lang::VarDecl& lv : fb->subprogram->local_vars)
        if (lv.name == lm.name) {
          append_range_dims(lv.type, lv.unpacked_dims, sidx);
          break;
        }
      if (full_dims.empty())
        for (const lang::SubprogramArg& arg : fb->subprogram->args)
          if (arg.name == lm.name) {
            append_range_dims(arg.type, arg.unpacked_dims, sidx);
            break;
          }
    }
    if (full_dims.empty()) {
      size_t total_ud = 0u;
      if (const auto dit = fb->slot_unpacked_dims.find(slot); dit != fb->slot_unpacked_dims.end())
        total_ud = dit->second;
      fill_fallback_dims(HvlKindToResolvedDim(lm.hvl_kind, lm.fixed_array_size, lm.fixed_array_lo,
                                              lm.fixed_array_descending, lm.hvl_key_is_string),
                         lm.hvl_elem_kind, total_ud);
    }
  };
  auto populate_from_class_field = [&](ClassId owner, const std::string& fname, bool from_index) {
    if (!owner.IsValid() || owner.Index() >= design_.classes.size())
      return false;
    const auto& cls = design_.classes[owner.Index()];
    const auto it = cls.field_index.find(fname);
    if (it == cls.field_index.end())
      return false;
    const ir::ClassFieldMeta& meta = cls.fields[it->second];
    copy_coll(meta.elem_width, meta.elem_signed, meta.four_state, meta.hvl_elem_is_string,
              meta.class_id.IsValid() || meta.hvl_elem_is_handle ||
                  (!from_index && IsGcTracedHvlKind(meta.hvl_elem_kind)),
              !from_index && meta.hvl_key_is_string, from_index ? 0u : meta.hvl_key_width,
              from_index || meta.hvl_key_signed,
              from_index ? ir::HvlKind::kNone : meta.hvl_elem_kind, meta.embedded_handle_offsets,
              meta.embedded_handle_kinds);
    if (from_index && peel_count < meta.unpacked_dims.size() &&
        meta.unpacked_dims[peel_count].kind == ir::HvlKind::kAssocArray) {
      clit.key_is_string = meta.unpacked_dims[peel_count].key_is_string;
      clit.key_width = meta.unpacked_dims[peel_count].key_width;
      clit.key_signed = meta.unpacked_dims[peel_count].key_signed;
    }
    has_lhs_handle_offsets = true, leaf_ast_dt = ResolveClassFieldAstType(owner, fname);
    if (owner.Index() < class_field_types_.size())
      if (const auto ft = class_field_types_[owner.Index()].find(fname);
          ft != class_field_types_[owner.Index()].end())
        raw_elem_type = &ft->second;
    if (!meta.unpacked_dims.empty()) {
      full_dims.reserve(meta.unpacked_dims.size());
      for (const ir::ClassFieldDim& cd : meta.unpacked_dims)
        full_dims.push_back(ClassDimToResolvedDim(cd));
    } else {
      full_dims.push_back(HvlKindToResolvedDim(meta.hvl_kind, meta.fixed_array_size,
                                               meta.fixed_array_lo, meta.fixed_array_descending,
                                               meta.hvl_key_is_string));
      if (IsContainerHvlKind(meta.hvl_elem_kind))
        full_dims.push_back(HvlKindToResolvedDim(meta.hvl_elem_kind));
    }
    return true;
  };

  if (resolved_struct_field) {
    if (clit.elem_kind != ir::HvlKind::kNone) {
      full_dims.push_back(HvlKindToResolvedDim(clit.kind, 0u, 0, false, clit.key_is_string));
      full_dims.push_back(HvlKindToResolvedDim(clit.elem_kind));
    }
  } else if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
    populate_from_signal(design_.signals[sl->signal.Index()], false);
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
    populate_from_local(ll->slot, false);
  } else if (const auto* field = ir::GetBoxedIf<ir::ObjFieldLval>(lhs.target)) {
    const ClassId owner = resolve_owner(*field->obj_expr);
    if (!populate_from_class_field(owner, field->field_name, false) &&
        lhs.hvl_kind == ir::HvlKind::kQueue &&
        std::holds_alternative<lang::ConcatExpr>(expr.node)) {
      return LowerExpr(expr, sidx, fb, nullptr, pkg_ctx);
    }
  } else if (const auto* hidx = ir::GetBoxedIf<ir::HvlIndexLval>(lhs.target); hidx != nullptr) {
    peel_count = 1u;
    SignalId root_sig = hidx->handle_sig;
    std::optional<uint32_t> root_slot = hidx->local_slot;
    const ir::IrExpr* root_expr = hidx->handle_expr.get();
    while (root_expr != nullptr) {
      if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&root_expr->node); rd != nullptr) {
        ++peel_count;
        if (rd->handle_expr != nullptr) {
          root_expr = rd->handle_expr.get();
          continue;
        }
        root_sig = rd->handle_sig;
        root_slot = rd->local_slot;
        root_expr = nullptr;
        break;
      }
      break;
    }
    if (root_sig.IsValid()) {
      populate_from_signal(design_.signals[root_sig.Index()], true);
    } else if (root_slot.has_value() && fb != nullptr && *root_slot < fb->slots->size()) {
      populate_from_local(*root_slot, true);
    } else if (root_expr != nullptr) {
      if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&root_expr->node)) {
        (void)populate_from_class_field(resolve_owner(*of->obj_expr), of->field_name, true);
      } else if (const auto* sr = std::get_if<ir::SignalReadExpr>(&root_expr->node)) {
        populate_from_signal(design_.signals[sr->signal.Index()], true);
      } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&root_expr->node);
                 lr != nullptr && fb != nullptr && lr->slot < fb->slots->size()) {
        populate_from_local(lr->slot, true);
      }
    }
  }

  const lang::ResolvedUnpackedDim* this_dim =
      (peel_count < full_dims.size()) ? &full_dims[peel_count] : nullptr;
  if (clit.kind == ir::HvlKind::kAssocArray && !clit.key_is_string && clit.key_width == 0u &&
      this_dim != nullptr && this_dim->kind == lang::RangeDim::Kind::kAssociative) {
    if (const auto aki =
            TryResolveAssocKeyDim(lang::RangeDim{.kind = lang::RangeDim::Kind::kAssociative,
                                                 .assoc_key_type = this_dim->assoc_key_type},
                                  sidx)) {
      ApplyAssocKeyInfo(clit, *aki);
    }
  }

  std::vector<lang::ResolvedUnpackedDim> remaining_dims;
  if (peel_count + 1u < full_dims.size()) {
    remaining_dims.assign(full_dims.begin() + static_cast<std::ptrdiff_t>(peel_count + 1u),
                          full_dims.end());
  }

  const uint32_t leaf_elem_width = clit.elem_width;
  const bool leaf_elem_signed = clit.elem_signed, leaf_elem_four_state = clit.elem_four_state,
             leaf_elem_is_string = clit.elem_is_string;
  lang::ResolvedType elem_hint_storage;
  const lang::ResolvedType* elem_hint = nullptr;
  if (!remaining_dims.empty()) {
    clit.elem_kind = HvlKindForUnpackedDim(remaining_dims.front().kind);
    clit.elem_width = 64u, clit.elem_signed = false, clit.elem_four_state = false,
    clit.elem_is_string = false, clit.elem_is_handle = true;
    clit.elem_handle_offsets.clear(), clit.elem_handle_kinds.clear();
    if (raw_elem_type != nullptr) {
      elem_hint_storage = *raw_elem_type;
    } else {
      elem_hint_storage.kind =
          leaf_elem_is_string ? lang::BaseTypeKind::kString : lang::BaseTypeKind::kLogic;
      elem_hint_storage.width = leaf_elem_width, elem_hint_storage.is_signed = leaf_elem_signed,
      elem_hint_storage.four_state = leaf_elem_four_state;
    }
    elem_hint_storage.unpacked_dims = std::move(remaining_dims), elem_hint = &elem_hint_storage;
  } else {
    if (clit.elem_kind == ir::HvlKind::kQueue || clit.elem_kind == ir::HvlKind::kDynArray ||
        clit.elem_kind == ir::HvlKind::kAssocArray) {
      clit.elem_width = 64u, clit.elem_signed = false, clit.elem_four_state = false,
      clit.elem_is_string = false;
    }
    if (raw_elem_type != nullptr && !clit.elem_is_handle) {
      const ir::HvlKind leaf_hk = ClassifyHvlKind(*raw_elem_type, {}, sidx);
      clit.elem_is_handle = IsGcTracedHvlKind(leaf_hk) && leaf_hk != ir::HvlKind::kString;
    }
    if (raw_elem_type != nullptr && !raw_elem_type->struct_fields.empty()) {
      elem_hint_storage = *raw_elem_type, elem_hint_storage.unpacked_dims.clear(),
      elem_hint = &elem_hint_storage;
      if (!has_lhs_handle_offsets ||
          clit.elem_handle_kinds.size() != clit.elem_handle_offsets.size()) {
        clit.elem_handle_offsets.clear(), clit.elem_handle_kinds.clear();
        CollectStructHandleOffsets(leaf_ast_dt, elem_hint_storage, sidx, {},
                                   clit.elem_handle_offsets);
        AlignStructHandleKinds(elem_hint_storage.struct_fields, clit.elem_handle_offsets,
                               clit.elem_handle_kinds);
      }
    }
  }

  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&expr.node)) {
    SVPP_RETURN_IF_ERROR(PopulateCollectionLitPattern(clit, *pat, this_dim, elem_hint, sidx, fb,
                                                      pkg_ctx, loc, leaf_ast_dt));
  } else {
    clit.is_concat = true;
    const bool elem_has_udims = (elem_hint != nullptr && !elem_hint->unpacked_dims.empty());
    for (const auto& element : std::get<lang::ConcatExpr>(expr.node).elements) {
      const auto* ep = std::get_if<lang::AssignPatternExpr>(&element->node);
      const lang::ResolvedType* eh =
          (ep != nullptr && ep->items.empty() && !elem_has_udims) ? nullptr : elem_hint;
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev, LowerExpr(*element, sidx, fb, eh, pkg_ctx));
      if (!elem_has_udims &&
          (clit.elem_kind == ir::HvlKind::kQueue || clit.elem_kind == ir::HvlKind::kDynArray))
        if (auto* inner = ir::GetBoxedIf<ir::CollectionLitIrExpr>(ev->node); inner != nullptr)
          inner->kind = clit.elem_kind;
      clit.elems.push_back(std::move(ev));
    }
  }
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)), .loc = loc});
}

}  // namespace svpp::frontend::detail
