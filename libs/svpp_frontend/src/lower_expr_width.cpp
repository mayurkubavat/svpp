/// @file lower_expr_width.cpp
/// @brief Packed bit/part-select lowering, real-operand classification, `inside`
///        expression lowering, and canonical type-name string literals.

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

bool IsDynHvlKind(ir::HvlKind hk) noexcept {
  return hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kQueue ||
         hk == ir::HvlKind::kAssocArray;
}

size_t AggregateUnpackedRank(const lang::AggregateConstValue* agg) noexcept {
  size_t rank = 0u;
  const lang::AggregateConstValue* cur = agg;
  while (cur != nullptr && (cur->IsArray() || cur->IsAssoc())) {
    ++rank;
    if (const auto* arr = cur->AsArray()) {
      cur = arr->elements.empty() ? nullptr : &arr->elements.front();
    } else if (const auto* assoc = cur->AsAssoc()) {
      cur = assoc->entries.empty() ? nullptr : &assoc->entries.begin()->second;
    }
  }
  return rank;
}

OuterPackedDim OuterPackedDimFromDims(uint32_t width, uint32_t packed_elem_width, int32_t msb,
                                      int32_t lsb,
                                      const std::vector<std::pair<int32_t, int32_t>>& packed_dims,
                                      uint64_t packed_elem_signed_mask = 0u,
                                      size_t packed_peeled = 0u, bool four_state = true) {
  const bool elem_signed =
      (packed_peeled < 64u) && (((packed_elem_signed_mask >> packed_peeled) & 1ULL) != 0u);
  if (!packed_dims.empty()) {
    if (packed_peeled >= packed_dims.size()) {
      return OuterPackedDim{.four_state = four_state};
    }
    uint64_t rem_w = std::max<uint32_t>(1u, width);
    for (size_t i = 0u; i <= packed_peeled; ++i) {
      const auto [hi, lo] = packed_dims[i];
      const uint64_t diff =
          (hi >= lo) ? static_cast<uint64_t>(static_cast<int64_t>(hi) - static_cast<int64_t>(lo))
                     : static_cast<uint64_t>(static_cast<int64_t>(lo) - static_cast<int64_t>(hi));
      const uint64_t span = diff + 1u;
      if (i == packed_peeled) {
        const uint32_t ew = static_cast<uint32_t>(std::max<uint64_t>(1u, rem_w / span));
        return OuterPackedDim{.elem_width = ew,
                              .dim_lsb = lo,
                              .dim_descending = (hi >= lo),
                              .elem_signed = elem_signed,
                              .four_state = four_state};
      }
      rem_w = std::max<uint64_t>(1u, rem_w / span);
    }
  }
  if (packed_peeled == 0u) {
    if (packed_elem_width > 0u) {
      return OuterPackedDim{.elem_width = packed_elem_width,
                            .dim_lsb = 0,
                            .dim_descending = true,
                            .elem_signed = elem_signed,
                            .four_state = four_state};
    }
    return OuterPackedDim{.elem_width = 1u,
                          .dim_lsb = lsb,
                          .dim_descending = (msb >= lsb),
                          .elem_signed = elem_signed,
                          .four_state = four_state};
  }
  return OuterPackedDim{.four_state = four_state};
}

OuterPackedDim OuterPackedDimFromType(const lang::ResolvedType& rt, size_t packed_peeled = 0u) {
  return OuterPackedDimFromDims(rt.width, rt.packed_elem_width, rt.msb, rt.lsb, rt.packed_dims,
                                rt.packed_elem_signed_mask, packed_peeled, rt.four_state);
}

OuterPackedDim OuterPackedDimFromField(const lang::ResolvedStructField& sf,
                                       size_t packed_peeled = 0u) {
  if (!sf.unpacked_dims.empty()) {
    if (packed_peeled < sf.unpacked_dims.size() || sf.packed_elem_width == 0u) {
      return OuterPackedDim{.four_state = sf.four_state};
    }
    const int32_t msb = static_cast<int32_t>(std::max<uint32_t>(1u, sf.packed_elem_width) - 1u);
    return OuterPackedDimFromDims(sf.packed_elem_width, 0u, msb, 0, sf.packed_dims,
                                  sf.packed_elem_signed_mask,
                                  packed_peeled - sf.unpacked_dims.size(), sf.four_state);
  }
  const int32_t msb = static_cast<int32_t>(std::max<uint32_t>(1u, sf.width) - 1u);
  return OuterPackedDimFromDims(sf.width, sf.packed_elem_width, msb, 0, sf.packed_dims,
                                sf.packed_elem_signed_mask, packed_peeled, sf.four_state);
}

const lang::ResolvedStructField* WalkStructMemberFields(
    const lang::ResolvedType& root_rt, const std::vector<std::string_view>& rev_fields) {
  const std::vector<lang::ResolvedStructField>* cur = &root_rt.struct_fields;
  const lang::ResolvedStructField* leaf = nullptr;
  for (auto it = rev_fields.rbegin(); it != rev_fields.rend(); ++it) {
    leaf = nullptr;
    for (const lang::ResolvedStructField& sf : *cur) {
      if (sf.name == *it) {
        leaf = &sf;
        cur = &sf.sub_fields;
        break;
      }
    }
    if (leaf == nullptr) {
      return nullptr;
    }
  }
  return leaf;
}

}  // namespace

OuterPackedDim Lowerer::ResolveOuterPackedDimUncached(const lang::Expr& base,
                                                      std::optional<size_t> sidx,
                                                      const LocalFrameBuilder* fb,
                                                      const std::string& pkg_ctx) const {
  auto lookup_pkg_dim = [&](const std::string& pname,
                            const std::string& name) -> std::optional<OuterPackedDim> {
    if (pname == "$unit") {
      if (elab_.unit_scope != nullptr) {
        if (const auto pit = elab_.unit_scope->param_types.find(name);
            pit != elab_.unit_scope->param_types.end()) {
          return OuterPackedDimFromType(pit->second);
        }
      }
      if (const auto sit = pkg_signals_.find("$unit"); sit != pkg_signals_.end()) {
        if (const auto it = sit->second.find(name);
            it != sit->second.end() && it->second.IsValid()) {
          if (const auto* prt = FindPkgSignalType(it->second); prt != nullptr) {
            return OuterPackedDimFromType(*prt);
          }
          const ir::SimSignal& meta = design_.signals[it->second.Index()];
          return OuterPackedDim{
              .elem_width = 1u, .dim_lsb = meta.lsb, .dim_descending = (meta.msb >= meta.lsb)};
        }
      }
      return std::nullopt;
    }
    if (const auto ptit = elab_.package_param_types.find(pname);
        ptit != elab_.package_param_types.end()) {
      if (const auto it = ptit->second.find(name); it != ptit->second.end()) {
        return OuterPackedDimFromType(it->second);
      }
    }
    if (const auto sit = pkg_signals_.find(pname); sit != pkg_signals_.end()) {
      if (const auto it = sit->second.find(name); it != sit->second.end() && it->second.IsValid()) {
        if (const auto* prt = FindPkgSignalType(it->second); prt != nullptr) {
          return OuterPackedDimFromType(*prt);
        }
        const ir::SimSignal& meta = design_.signals[it->second.Index()];
        return OuterPackedDim{
            .elem_width = 1u, .dim_lsb = meta.lsb, .dim_descending = (meta.msb >= meta.lsb)};
      }
    }
    return std::nullopt;
  };

  if (const auto* bid = std::get_if<lang::IdentExpr>(&base.node); bid != nullptr) {
    if (!bid->package_scope.empty()) {
      return lookup_pkg_dim(bid->package_scope, bid->name).value_or(OuterPackedDim{});
    }
    if (bid->scope_chain.empty()) {
      if (fb != nullptr && fb->slot_by_name.contains(bid->name)) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[fb->slot_by_name.at(bid->name)];
        if (lm.fixed_array_size > 0u || IsDynHvlKind(lm.hvl_kind)) {
          return OuterPackedDim{};
        }
        if (const auto tit = fb->type_by_name.find(bid->name); tit != fb->type_by_name.end()) {
          return OuterPackedDimFromType(tit->second);
        }
        return OuterPackedDim{};
      }
      if (fb != nullptr && fb->static_signals.contains(bid->name)) {
        const ir::SimSignal& meta = design_.signals[fb->static_signals.at(bid->name).Index()];
        if (meta.fixed_array_size > 0u || IsDynHvlKind(meta.hvl_kind)) {
          return OuterPackedDim{};
        }
        if (const auto stit = fb->static_types.find(bid->name); stit != fb->static_types.end()) {
          return OuterPackedDimFromType(stit->second);
        }
        return OuterPackedDim{
            .elem_width = 1u, .dim_lsb = meta.lsb, .dim_descending = (meta.msb >= meta.lsb)};
      }
      if (!pkg_ctx.empty()) {
        if (const auto pd = lookup_pkg_dim(pkg_ctx, bid->name); pd.has_value()) {
          return *pd;
        }
        if (const auto iit = pkg_imports_by_pkg_.find(pkg_ctx); iit != pkg_imports_by_pkg_.end()) {
          for (const lang::ImportDecl* imp : iit->second.imports) {
            if (imp->symbol_name == "*" || imp->symbol_name == bid->name) {
              if (const auto pd = lookup_pkg_dim(imp->package_name, bid->name); pd.has_value()) {
                return *pd;
              }
            }
          }
        }
      }
      if (bid->package_scope.empty() && bid->scope_chain.empty() && current_class_.IsValid()) {
        for (ClassId w = current_class_; w.IsValid() && w.Index() < design_.classes.size();
             w = design_.classes[w.Index()].base_class) {
          if (w.Index() < class_field_types_.size()) {
            if (const auto cit = class_field_types_[w.Index()].find(bid->name);
                cit != class_field_types_[w.Index()].end()) {
              return OuterPackedDimFromType(cit->second);
            }
          }
          if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()] != nullptr) {
            for (const lang::ImportDecl& imp : class_ast_by_id_[w.Index()]->imports) {
              if (imp.symbol_name == "*" || imp.symbol_name == bid->name) {
                if (const auto pd = lookup_pkg_dim(imp.package_name, bid->name); pd.has_value()) {
                  return *pd;
                }
              }
            }
          }
          if (w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty()) {
            if (const auto pd = lookup_pkg_dim(class_pkg_by_id_[w.Index()], bid->name);
                pd.has_value()) {
              return *pd;
            }
          }
        }
      }
      if (sidx.has_value() && *sidx < scopes_.size()) {
        if (const lang::GenerateContext* gctx = ActiveGenCtxForScope(*sidx); gctx != nullptr) {
          const bool has_exact_sig =
              !gctx->prefix.empty() &&
              scopes_[*sidx].signals.contains(JoinHierPath(gctx->prefix, bid->name));
          if (!has_exact_sig && gctx->params.contains(bid->name)) {
            if (const auto gpit = gctx->param_types.find(bid->name);
                gpit != gctx->param_types.end()) {
              return OuterPackedDimFromType(gpit->second);
            }
            return OuterPackedDim{.elem_width = 1u, .dim_lsb = 0, .dim_descending = true};
          }
        }
        if (const auto sig = LookupScopeSignal(*sidx, bid->name); sig.has_value()) {
          const ir::SimSignal& meta = design_.signals[sig->Index()];
          if (meta.fixed_array_size > 0u || IsDynHvlKind(meta.hvl_kind)) {
            return OuterPackedDim{};
          }
          if (const auto* st = LookupScopeSignalType(*sidx, bid->name); st != nullptr) {
            return OuterPackedDimFromType(*st);
          }
          return OuterPackedDim{
              .elem_width = 1u, .dim_lsb = meta.lsb, .dim_descending = (meta.msb >= meta.lsb)};
        }
        if (scopes_[*sidx].inout_aliases.contains(bid->name)) {
          if (const auto* st = scopes_[*sidx].FindDirectSignalType(bid->name); st != nullptr) {
            return OuterPackedDimFromType(*st);
          }
        }
        if (const lang::GenerateContext* gctx = ActiveGenCtxForScope(*sidx); gctx != nullptr) {
          if (const auto gpit = gctx->param_types.find(bid->name);
              gpit != gctx->param_types.end()) {
            return OuterPackedDimFromType(gpit->second);
          }
        }
        if (scopes_[*sidx].elab != nullptr) {
          if (const auto* pt = scopes_[*sidx].elab->FindParamType(bid->name); pt != nullptr) {
            return OuterPackedDimFromType(*pt);
          }
          if (scopes_[*sidx].elab->decl != nullptr) {
            for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
              if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                  imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == bid->name)) {
                if (const auto pd = lookup_pkg_dim(imp->package_name, bid->name); pd.has_value()) {
                  return *pd;
                }
              }
            }
          }
        }
      }
      if (const auto pd = lookup_pkg_dim("$unit", bid->name); pd.has_value()) {
        return *pd;
      }
      for (const lang::ImportDecl& imp : elab_.unit_imports) {
        if (imp.symbol_name == "*" || imp.symbol_name == bid->name) {
          if (const auto pd = lookup_pkg_dim(imp.package_name, bid->name); pd.has_value()) {
            return *pd;
          }
        }
      }
    }
    return OuterPackedDim{};
  }

  if (const auto* mem = std::get_if<lang::MemberExpr>(&base.node); mem != nullptr) {
    if (const auto chain = TryResolveStructMemberChain(base, sidx, fb);
        chain.has_value() && chain->leaf_field != nullptr) {
      return OuterPackedDimFromField(*chain->leaf_field);
    }
    if (mem->base != nullptr) {
      if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
          cdef != nullptr) {
        for (ClassId w = cdef->id; w.IsValid() && w.Index() < class_field_types_.size();
             w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                      : ClassId::Invalid()) {
          if (const auto cit = class_field_types_[w.Index()].find(mem->member);
              cit != class_field_types_[w.Index()].end()) {
            return OuterPackedDimFromType(cit->second);
          }
        }
      }
    }
    std::vector<std::string_view> fields;
    const lang::Expr* cur = &base;
    while (cur != nullptr) {
      const auto* cm = std::get_if<lang::MemberExpr>(&cur->node);
      if (cm == nullptr) {
        break;
      }
      fields.push_back(cm->member);
      cur = cm->base.get();
    }
    if (cur != nullptr) {
      if (const auto* rid = std::get_if<lang::IdentExpr>(&cur->node); rid != nullptr) {
        const lang::ResolvedType* root_rt = nullptr;
        if (!rid->package_scope.empty()) {
          if (rid->package_scope == "$unit" && elab_.unit_scope != nullptr) {
            if (const auto it = elab_.unit_scope->param_types.find(rid->name);
                it != elab_.unit_scope->param_types.end()) {
              root_rt = &it->second;
            }
          } else if (const auto ptit = elab_.package_param_types.find(rid->package_scope);
                     ptit != elab_.package_param_types.end()) {
            if (const auto it = ptit->second.find(rid->name); it != ptit->second.end()) {
              root_rt = &it->second;
            }
          }
        } else if (active_gen_ctx_ != nullptr && active_gen_ctx_->param_types.contains(rid->name)) {
          root_rt = &active_gen_ctx_->param_types.at(rid->name);
        } else if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr) {
          root_rt = scopes_[*sidx].elab->FindParamType(rid->name);
        }
        if (root_rt != nullptr && !root_rt->struct_fields.empty()) {
          if (const auto* leaf = WalkStructMemberFields(*root_rt, fields); leaf != nullptr) {
            return OuterPackedDimFromField(*leaf);
          }
        }
      }
    }
    if (mem->base != nullptr) {
      if (const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*mem->base, mem->member, sidx, fb);
          b.signal.has_value()) {
        const ir::SimSignal& meta = design_.signals[b.signal->Index()];
        if (meta.fixed_array_size > 0u || IsDynHvlKind(meta.hvl_kind)) {
          return OuterPackedDim{};
        }
        if (b.type != nullptr) {
          return OuterPackedDimFromType(*b.type);
        }
        return OuterPackedDim{
            .elem_width = 1u, .dim_lsb = meta.lsb, .dim_descending = (meta.msb >= meta.lsb)};
      } else if (!b.array.has_value() && b.type != nullptr) {
        return OuterPackedDimFromType(*b.type);
      }
    }
    return OuterPackedDim{};
  }

  if (const auto* call = std::get_if<lang::CallExpr>(&base.node); call != nullptr) {
    if (const auto* rt = InferCallReturnStructType(*call, sidx, fb); rt != nullptr) {
      return OuterPackedDimFromType(*rt);
    }
    return OuterPackedDim{};
  }

  if (std::holds_alternative<lang::IndexExpr>(base.node)) {
    size_t index_depth = 0u;
    const lang::Expr* cur = &base;
    while (cur != nullptr) {
      const auto* cix = std::get_if<lang::IndexExpr>(&cur->node);
      if (cix == nullptr) {
        break;
      }
      ++index_depth;
      cur = cix->base.get();
    }
    if (cur == nullptr) {
      return OuterPackedDim{};
    }
    auto apply_indexed = [&](const lang::ResolvedType& rt, size_t unpacked_rank) -> OuterPackedDim {
      if (index_depth < unpacked_rank) {
        return OuterPackedDim{};
      }
      return OuterPackedDimFromType(rt, index_depth - unpacked_rank);
    };
    auto apply_binding = [&](const ScopeBinding& b) -> std::optional<OuterPackedDim> {
      if (b.array.has_value()) {
        const size_t urank = design_.arrays[b.array->Index()].dims.size();
        return (b.type != nullptr) ? apply_indexed(*b.type, urank) : OuterPackedDim{};
      }
      if (b.signal.has_value()) {
        const ir::SimSignal& s = design_.signals[b.signal->Index()];
        size_t urank = (s.fixed_array_size > 0u || IsDynHvlKind(s.hvl_kind)) ? 1u : 0u;
        urank += IsDynHvlKind(s.hvl_elem_kind) ? 1u : 0u;
        return (b.type != nullptr) ? apply_indexed(*b.type, urank) : OuterPackedDim{};
      }
      if (b.type != nullptr) {
        return apply_indexed(*b.type, 0u);
      }
      return std::nullopt;
    };
    auto resolve_class_member = [&](const ir::SimClassDef* cdef,
                                    const std::string& mname) -> std::optional<OuterPackedDim> {
      if (cdef == nullptr) {
        return std::nullopt;
      }
      auto find_rt = [&]() -> const lang::ResolvedType* {
        for (ClassId w = cdef->id; w.IsValid() && w.Index() < class_field_types_.size();
             w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                      : ClassId::Invalid()) {
          if (const auto cit = class_field_types_[w.Index()].find(mname);
              cit != class_field_types_[w.Index()].end()) {
            return &cit->second;
          }
        }
        return nullptr;
      };
      if (const auto fit = cdef->field_index.find(mname);
          fit != cdef->field_index.end() && fit->second < cdef->fields.size()) {
        const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
        size_t urank = !fm.unpacked_dims.empty()
                           ? fm.unpacked_dims.size()
                           : ((fm.is_array || fm.fixed_array_size > 0u || IsDynHvlKind(fm.hvl_kind))
                                  ? (1u + (IsDynHvlKind(fm.hvl_elem_kind) ? 1u : 0u))
                                  : 0u);
        if (index_depth < urank) {
          return OuterPackedDim{};
        }
        if (const lang::ResolvedType* rt = find_rt(); rt != nullptr) {
          return OuterPackedDimFromType(*rt, index_depth - urank);
        }
        if (index_depth == urank && (fm.elem_width > 0u || fm.elem_msb != 0 || fm.elem_lsb != 0)) {
          return OuterPackedDim{.elem_width = 1u,
                                .dim_lsb = fm.elem_lsb,
                                .dim_descending = (fm.elem_msb >= fm.elem_lsb)};
        }
        return OuterPackedDim{};
      }
      if (const auto sit = cdef->static_fields.find(mname);
          sit != cdef->static_fields.end() && sit->second.IsValid() &&
          sit->second.Index() < design_.signals.size()) {
        const ir::SimSignal& s = design_.signals[sit->second.Index()];
        size_t urank = (s.fixed_array_size > 0u || IsDynHvlKind(s.hvl_kind)) ? 1u : 0u;
        urank += IsDynHvlKind(s.hvl_elem_kind) ? 1u : 0u;
        if (index_depth < urank) {
          return OuterPackedDim{};
        }
        if (const lang::ResolvedType* rt = find_rt(); rt != nullptr) {
          return OuterPackedDimFromType(*rt, index_depth - urank);
        }
        if (index_depth == urank) {
          return OuterPackedDim{
              .elem_width = 1u, .dim_lsb = s.lsb, .dim_descending = (s.msb >= s.lsb)};
        }
        return OuterPackedDim{};
      }
      return std::nullopt;
    };
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      if (const auto chain = TryResolveStructMemberChain(*cur, sidx, fb);
          chain.has_value() && chain->leaf_field != nullptr) {
        return OuterPackedDimFromField(*chain->leaf_field, index_depth);
      }
      if (mem->base != nullptr) {
        const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
        if (cdef == nullptr) {
          cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
        }
        if (auto dim = resolve_class_member(cdef, mem->member); dim.has_value()) {
          return *dim;
        }
        if (const auto dim =
                apply_binding(ResolveHierOrIfaceMemberBinding(*mem->base, mem->member, sidx, fb));
            dim.has_value()) {
          return *dim;
        }
      }
      return OuterPackedDim{};
    }
    if (const auto* rcall = std::get_if<lang::CallExpr>(&cur->node); rcall != nullptr) {
      if (const auto* rt = InferCallReturnStructType(*rcall, sidx, fb); rt != nullptr) {
        return apply_indexed(*rt, 0u);
      }
      return OuterPackedDim{};
    }
    const auto* rid = std::get_if<lang::IdentExpr>(&cur->node);
    if (rid == nullptr) {
      return OuterPackedDim{};
    }
    if (rid->package_scope.empty() && rid->scope_chain.empty()) {
      if (fb != nullptr && fb->slot_by_name.contains(rid->name)) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[fb->slot_by_name.at(rid->name)];
        size_t urank = (lm.fixed_array_size > 0u || IsDynHvlKind(lm.hvl_kind)) ? 1u : 0u;
        if (IsDynHvlKind(lm.hvl_elem_kind)) {
          ++urank;
        }
        if (const auto tit = fb->type_by_name.find(rid->name); tit != fb->type_by_name.end()) {
          return apply_indexed(tit->second, urank);
        }
        return OuterPackedDim{};
      }
      if (fb != nullptr && fb->static_signals.contains(rid->name)) {
        const ir::SimSignal& s = design_.signals[fb->static_signals.at(rid->name).Index()];
        size_t urank = (s.fixed_array_size > 0u || IsDynHvlKind(s.hvl_kind)) ? 1u : 0u;
        urank += IsDynHvlKind(s.hvl_elem_kind) ? 1u : 0u;
        const auto stit = fb->static_types.find(rid->name);
        return (stit != fb->static_types.end()) ? apply_indexed(stit->second, urank)
                                                : OuterPackedDim{};
      }
      if (fb != nullptr && fb->static_arrays.contains(rid->name)) {
        const size_t urank = design_.arrays[fb->static_arrays.at(rid->name).Index()].dims.size();
        if (const auto stit = fb->static_types.find(rid->name); stit != fb->static_types.end()) {
          return apply_indexed(stit->second, urank);
        }
        return OuterPackedDim{};
      }
      if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
        if (auto dim = resolve_class_member(&design_.classes[current_class_.Index()], rid->name);
            dim.has_value()) {
          return *dim;
        }
      }
      if (sidx.has_value() && *sidx < scopes_.size()) {
        if (const auto dim = apply_binding(LookupScopeBinding(*sidx, rid->name)); dim.has_value()) {
          return *dim;
        }
        if (const lang::GenerateContext* gctx = ActiveGenCtxForScope(*sidx); gctx != nullptr) {
          if (const auto gpit = gctx->param_types.find(rid->name);
              gpit != gctx->param_types.end()) {
            size_t urank = 0u;
            if (const auto ag = gctx->aggregate_params.find(rid->name);
                ag != gctx->aggregate_params.end() && ag->second != nullptr) {
              urank = AggregateUnpackedRank(ag->second.get());
            } else if (gctx->array_params.contains(rid->name)) {
              urank = 1u;
            }
            return apply_indexed(gpit->second, urank);
          }
        }
        if (scopes_[*sidx].elab != nullptr) {
          if (const auto* pt = scopes_[*sidx].elab->FindParamType(rid->name); pt != nullptr) {
            size_t urank = 0u;
            if (const auto* ag = scopes_[*sidx].elab->FindAggregateParam(rid->name);
                ag != nullptr && *ag != nullptr) {
              urank = AggregateUnpackedRank(ag->get());
            } else if (scopes_[*sidx].elab->FindArrayParam(rid->name) != nullptr) {
              urank = 1u;
            }
            return apply_indexed(*pt, urank);
          }
        }
      }
    } else if (!rid->package_scope.empty()) {
      if (const auto ptit = elab_.package_param_types.find(rid->package_scope);
          ptit != elab_.package_param_types.end()) {
        if (const auto it = ptit->second.find(rid->name); it != ptit->second.end()) {
          size_t urank = 0u;
          if (const auto agit = elab_.package_aggregate_params.find(rid->package_scope);
              agit != elab_.package_aggregate_params.end()) {
            if (const auto ait = agit->second.find(rid->name);
                ait != agit->second.end() && ait->second != nullptr) {
              urank = AggregateUnpackedRank(ait->second.get());
            }
          }
          return apply_indexed(it->second, urank);
        }
      }
    }
  }

  return OuterPackedDim{};
}

std::pair<int32_t, bool> Lowerer::ResolvePackedBounds(const lang::Expr& base,
                                                      std::optional<size_t> sidx,
                                                      const LocalFrameBuilder* fb,
                                                      const std::string& pkg_ctx) const {
  const OuterPackedDim dim = ResolveOuterPackedDim(base, sidx, fb, pkg_ctx);
  return {dim.dim_lsb, dim.dim_descending};
}

Result<ir::IrExprPtr> Lowerer::LowerPackedBitSelect(const lang::IndexExpr& node,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  const OuterPackedDim dim = ResolveOuterPackedDim(*node.base, sidx, fb, pkg_ctx);

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr b_e, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr i_e, LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
  if (IsRealOperand(*b_e, fb)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", loc));
  }
  if (IsRealOperand(*i_e, fb)) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration, "real index is illegal in a packed select", node.index->loc));
  }
  const bool fs = dim.four_state && IsLoweredExprFourState(*b_e, fb);
  const bool multi = dim.elem_width > 1u;
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::SliceIrExpr{.base = std::move(b_e),
                              .lsb_expr = multi ? BuildPackedBitLsbExpr(std::move(i_e), dim, 0, loc)
                                                : std::move(i_e),
                              .width = multi ? dim.elem_width : 1u,
                              .result_signed = dim.elem_signed,
                              .base_lsb = dim.dim_lsb,
                              .base_descending = dim.dim_descending,
                              .raw_zero_based = multi,
                              .index_offset = 0,
                              .four_state = fs},
      .loc = loc,
  });
}

// IEEE 1800-2023 §7.4.3. Read and write selects require a positive constant
// width. The IR uses a signed offset to account for part-select direction.
Result<uint32_t> Lowerer::IndexedPartWidth(const lang::Expr& width, size_t sidx,
                                           const LocalFrameBuilder* fb) const {
  SVPP_ASSIGN_OR_RETURN(const int64_t value, EvalStaticI64(width, sidx, fb));
  if (value <= 0 || !std::in_range<int32_t>(value)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    "indexed part-select width must be positive and fit in 31 bits", width.loc));
  }
  return static_cast<uint32_t>(value);
}

Result<ir::IrExprPtr> Lowerer::LowerPackedSliceExpr(const lang::SliceExpr& node,
                                                    std::optional<size_t> sidx,
                                                    LocalFrameBuilder* fb,
                                                    const std::string& pkg_ctx, SourceLoc loc) {
  const OuterPackedDim dim = ResolveOuterPackedDim(*node.base, sidx, fb, pkg_ctx);
  const size_t eval_sidx = sidx.value_or(scopes_.size());

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr b_e, LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
  if (IsRealOperand(*b_e, fb)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", loc));
  }
  const bool fs = dim.four_state && IsLoweredExprFourState(*b_e, fb);
  if (node.kind == lang::SliceKind::kConstRange) {
    const bool base_is_queue = IsSliceableHvlCollection(*node.base, *b_e, sidx, fb);
    std::optional<int64_t> hi_res;
    std::optional<int64_t> lo_res;
    if (!base_is_queue) {
      if (auto hr = EvalStaticI64(*node.lhs, eval_sidx, fb); hr.has_value()) {
        hi_res = *hr;
      }
      if (auto lr = EvalStaticI64(*node.rhs, eval_sidx, fb); lr.has_value()) {
        lo_res = *lr;
      }
    }
    if (base_is_queue || !hi_res.has_value() || !lo_res.has_value()) {
      // Reject non-constant `[i:j]` range slices on packed integral vectors (IEEE 1800 §11.5.1),
      // while preserving dynamic slicing on queues, dynamic arrays, strings, and class fields.
      auto is_packed_integral_base = [&](const ir::IrExpr& e) -> bool {
        if (const auto* sr = std::get_if<ir::SignalReadExpr>(&e.node); sr != nullptr) {
          return sr->signal.IsValid() && sr->signal.Index() < design_.signals.size() &&
                 design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kNone;
        }
        if (const auto* lr = std::get_if<ir::LocalReadExpr>(&e.node); lr != nullptr) {
          return fb != nullptr && fb->slots != nullptr && lr->slot < fb->slots->size() &&
                 (*fb->slots)[lr->slot].hvl_kind == ir::HvlKind::kNone;
        }
        if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&e.node); ar != nullptr) {
          return ar->array.IsValid() && ar->array.Index() < design_.arrays.size() &&
                 design_.arrays[ar->array.Index()].hvl_elem_kind == ir::HvlKind::kNone;
        }
        if (const auto* ce = std::get_if<ir::CastIrExpr>(&e.node); ce != nullptr) {
          return !ce->to_string;
        }
        return std::holds_alternative<ir::ConstExpr>(e.node) ||
               std::holds_alternative<ir::SliceIrExpr>(e.node) ||
               std::holds_alternative<ir::ConcatIrExpr>(e.node) ||
               std::holds_alternative<ir::ReplicateIrExpr>(e.node) ||
               std::holds_alternative<ir::UnaryIrExpr>(e.node) ||
               std::holds_alternative<ir::BinaryIrExpr>(e.node);
      };
      // IEEE 1800-2023 §7.10.1: Queue/dynarray slice `q[lo:hi]` (constant or dynamic bounds).
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lo_e, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr hi_e, LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
      if (!base_is_queue && (IsRealOperand(*lo_e, fb) || IsRealOperand(*hi_e, fb))) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "real index is illegal in a packed select", loc));
      }
      if (!base_is_queue && is_packed_integral_base(*b_e)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            "packed part-select range bounds must be constant expressions (use +: or -: for "
            "indexed part-selects)",
            loc));
      }
      std::vector<ir::IrExprPtr> slice_args;
      slice_args.push_back(std::move(lo_e));
      slice_args.push_back(std::move(hi_e));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = std::make_unique<ir::HvlMethodCallIrExpr>(
              ir::HvlMethodCallIrExpr{.receiver = std::move(b_e),
                                      .method = "__slice",
                                      .args = std::move(slice_args),
                                      .arg_lvals = {}}),
          .loc = loc,
      });
    }
    const int64_t hi = *hi_res;
    const int64_t lo = *lo_res;
    const uint64_t diff = (hi >= lo) ? (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo))
                                     : (static_cast<uint64_t>(lo) - static_cast<uint64_t>(hi));
    const uint64_t span = diff + 1u;
    if (diff == std::numeric_limits<uint64_t>::max() ||
        span > (std::numeric_limits<uint32_t>::max() / dim.elem_width)) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "packed part-select width exceeds 32 bits", loc));
    }
    const auto total_w = static_cast<uint32_t>(span * dim.elem_width);
    // Normalize constant slice to signed 0-based physical LSB for OOB padding & multi-dim slices.
    const int64_t phys_bit_lsb =
        SafePackedConstBitLsb(dim.dim_descending ? std::min(hi, lo) : std::max(hi, lo), dim.dim_lsb,
                              dim.dim_descending, dim.elem_width);
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(b_e),
                                .lsb_expr = MakeConstI64(phys_bit_lsb, loc),
                                .width = total_w,
                                .result_signed = false,
                                .base_lsb = dim.dim_lsb,
                                .base_descending = dim.dim_descending,
                                .raw_zero_based = true,
                                .index_offset = 0,
                                .four_state = fs},
        .loc = loc,
    });
  }

  SVPP_ASSIGN_OR_RETURN(const uint32_t span, IndexedPartWidth(*node.rhs, eval_sidx, fb));
  if (static_cast<uint64_t>(span) > (std::numeric_limits<uint32_t>::max() / dim.elem_width)) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "indexed part-select width exceeds 32 bits", node.rhs->loc));
  }
  const auto total_w = static_cast<uint32_t>(static_cast<uint64_t>(span) * dim.elem_width);
  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_idx, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
  if (IsRealOperand(*base_idx, fb)) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "real index is illegal in a packed select", node.lhs->loc));
  }
  // Signed element offset for descending `-:` and ascending `+:` indexed part-selects.
  int64_t elem_off = 0;
  if (dim.dim_descending && node.kind == lang::SliceKind::kIndexedMinus) {
    elem_off = -static_cast<int64_t>(span - 1u);
  } else if (!dim.dim_descending && node.kind == lang::SliceKind::kIndexedPlus) {
    elem_off = static_cast<int64_t>(span - 1u);
  }
  if (dim.elem_width > 1u) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(b_e),
                                .lsb_expr =
                                    BuildPackedBitLsbExpr(std::move(base_idx), dim, elem_off, loc),
                                .width = total_w,
                                .result_signed = false,
                                .base_lsb = dim.dim_lsb,
                                .base_descending = dim.dim_descending,
                                .raw_zero_based = true,
                                .index_offset = 0,
                                .four_state = fs},
        .loc = loc,
    });
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::SliceIrExpr{.base = std::move(b_e),
                              .lsb_expr = std::move(base_idx),
                              .width = span,
                              .result_signed = false,
                              .base_lsb = dim.dim_lsb,
                              .base_descending = dim.dim_descending,
                              .raw_zero_based = false,
                              .index_offset = static_cast<int32_t>(elem_off),
                              .four_state = fs},
      .loc = loc,
  });
}

}  // namespace svpp::frontend::detail
