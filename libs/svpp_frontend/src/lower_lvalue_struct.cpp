/**
 * @file lower_lvalue_struct.cpp
 * @brief Packed struct/union field-chain resolution, struct assignment patterns, and `inout` slice
 * read builders.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"
#include "sv/sema/type_format.hpp"

namespace svpp::frontend::detail {

std::optional<Lowerer::StructFieldChain> Lowerer::TryResolveStructMemberChain(
    const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  std::vector<const lang::Expr*> nodes;
  std::vector<std::string_view> chain;
  const lang::Expr* cur = &expr;
  while (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node)) {
    nodes.push_back(cur);
    chain.push_back(mem->member);
    cur = mem->base.get();
  }
  if (chain.empty())
    return std::nullopt;
  std::ranges::reverse(nodes);
  std::ranges::reverse(chain);

  const lang::Expr* root_expr = cur;
  size_t chain_start = 0u;
  uint32_t acc_lsb = 0u;
  bool init_static_oob = false;
  std::vector<StructArrayIndexHop> init_hops;
  std::unique_ptr<ir::TaggedMemberCheck> tag_check;
  const std::vector<lang::ResolvedStructField>* fields = nullptr;
  const lang::ResolvedType* root_rt = InferBaseStructType(*cur, sidx, fb);
  if (root_rt == nullptr || root_rt->struct_fields.empty()) {
    // Multi-hop class-handle -> scalar struct member chain (`obj.cfg.a`, `a.b.s.field`,
    // `a.static_b.s.field`, inherited base-class struct fields).
    auto find_struct_rt = [&](ClassId st, ClassId stop,
                              const std::string& nm) -> const lang::ResolvedType* {
      for (uint32_t g = 0u; g < 32u && st.IsValid() && st.Index() < design_.classes.size(); ++g) {
        if (st.Index() < class_field_types_.size()) {
          if (const auto it = class_field_types_[st.Index()].find(nm);
              it != class_field_types_[st.Index()].end()) {
            return (!it->second.struct_fields.empty() && it->second.packed_dims.empty())
                       ? &it->second
                       : nullptr;
          }
        }
        if (st == stop)
          break;
        st = design_.classes[st.Index()].base_class;
      }
      return nullptr;
    };
    const ir::SimClassDef* cdef = ResolveExprClassDef(*cur, sidx, fb);
    for (size_t hop = 0u; cdef != nullptr && hop + 1u < chain.size(); ++hop) {
      const std::string key(chain[hop]);
      ir::HvlKind hk = ir::HvlKind::kNone;
      ClassId next_cid = ClassId::Invalid();
      ClassId stop_owner = ClassId::Invalid();
      const ir::SimClassDef* owner_cls = cdef;
      if (const auto fit = cdef->field_index.find(key); fit != cdef->field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
        if (fm.is_array)
          break;
        hk = fm.hvl_kind;
        next_cid = fm.class_id;
        stop_owner = fm.owner_class;
      } else {
        const ir::SimSignal* ssig = nullptr;
        for (uint32_t g = 0u; g < 32u && owner_cls != nullptr; ++g) {
          if (const auto sfit = owner_cls->static_fields.find(key);
              sfit != owner_cls->static_fields.end() && sfit->second.IsValid() &&
              sfit->second.Index() < design_.signals.size()) {
            ssig = &design_.signals[sfit->second.Index()];
            break;
          }
          owner_cls = (owner_cls->base_class.IsValid() &&
                       owner_cls->base_class.Index() < design_.classes.size())
                          ? &design_.classes[owner_cls->base_class.Index()]
                          : nullptr;
        }
        if (ssig == nullptr ||
            (ssig->hvl_kind == ir::HvlKind::kNone && ssig->StructFields().empty()))
          break;
        hk = ssig->hvl_kind;
        next_cid = ssig->class_id;
        if (const auto sfait = owner_cls->static_field_access.find(key);
            sfait != owner_cls->static_field_access.end())
          stop_owner = sfait->second.owner_class;
      }
      if (hk == ir::HvlKind::kClassObject && next_cid.IsValid() &&
          next_cid.Index() < design_.classes.size()) {
        cdef = &design_.classes[next_cid.Index()];
        continue;
      }
      if (hk == ir::HvlKind::kNone) {
        if (const lang::ResolvedType* srt = find_struct_rt(owner_cls->id, stop_owner, key)) {
          root_expr = nodes[hop];
          root_rt = srt;
          chain_start = hop + 1u;
        }
      }
      break;
    }
  }
  if ((root_rt == nullptr || root_rt->struct_fields.empty()) && chain.size() >= 2u) {
    for (size_t split = 0u; split + 1u < chain.size(); ++split) {
      const lang::Expr* scope_e = (split == 0u) ? cur : nodes[split - 1u];
      const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*scope_e, chain[split], sidx, fb);
      if (!b.array.has_value() && b.type != nullptr && !b.type->struct_fields.empty() &&
          b.type->packed_dims.empty() &&
          (!b.signal.has_value() ||
           design_.signals[b.signal->Index()].hvl_kind == ir::HvlKind::kNone)) {
        root_expr = nodes[split], root_rt = b.type, chain_start = split + 1u;
        break;
      }
    }
    if (root_rt == nullptr || root_rt->struct_fields.empty()) {
      if (const auto cb_root = ResolveClockingStructRoot(cur, nodes, chain, sidx, fb))
        root_expr = cb_root->root_expr, root_rt = cb_root->root_rt,
        chain_start = cb_root->chain_start;
    }
  }
  if ((root_rt == nullptr || root_rt->struct_fields.empty()) &&
      std::holds_alternative<lang::IndexExpr>(cur->node)) {
    // Member select after multi-dim unpacked struct-array indexing (`s.attr[i][j].x`,
    // `obj.topo.attr[r][c].sub.y`).
    std::vector<const lang::Expr*> idxs;
    const lang::Expr* idx_base = cur;
    while (const auto* inner = std::get_if<lang::IndexExpr>(&idx_base->node)) {
      idxs.push_back(inner->index.get());
      idx_base = inner->base.get();
    }
    std::ranges::reverse(idxs);
    if (auto inner_chain = TryResolveStructMemberChain(*idx_base, sidx, fb);
        inner_chain.has_value() && inner_chain->leaf_field != nullptr &&
        !inner_chain->leaf_field->unpacked_dims.empty() &&
        inner_chain->leaf_field->packed_elem_width > 0u &&
        !inner_chain->leaf_field->sub_fields.empty() &&
        idxs.size() == inner_chain->leaf_field->unpacked_dims.size()) {
      bool all_fixed = true;
      for (const lang::ResolvedUnpackedDim& ud : inner_chain->leaf_field->unpacked_dims) {
        if ((ud.kind != lang::RangeDim::Kind::kRange && ud.kind != lang::RangeDim::Kind::kSize) ||
            ud.count == 0u) {
          all_fixed = false;
          break;
        }
      }
      if (all_fixed) {
        root_expr = inner_chain->root_expr;
        acc_lsb = inner_chain->lsb_offset;
        init_static_oob = inner_chain->static_oob;
        init_hops = std::move(inner_chain->index_hops);
        init_hops.push_back(
            StructArrayIndexHop{.field = inner_chain->leaf_field, .indices = std::move(idxs)});
        tag_check = std::move(inner_chain->tag_check);
        fields = &inner_chain->leaf_field->sub_fields;
        chain_start = 0u;
      }
    }
  }
  if (fields == nullptr) {
    if (root_rt == nullptr || root_rt->struct_fields.empty()) {
      return std::nullopt;
    }
    fields = &root_rt->struct_fields;
  }

  const lang::ResolvedStructField* found = nullptr;
  for (size_t ci = chain_start; ci < chain.size(); ++ci) {
    const std::string_view fname = chain[ci];
    found = nullptr;
    for (const lang::ResolvedStructField& f : *fields) {
      if (f.name == fname) {
        found = &f;
        break;
      }
    }
    if (found == nullptr) {
      return std::nullopt;
    }
    // Preserve the selected union member even when the final field is
    // deeper in its payload (e.g. instruction.Add.reg1).
    if (ci == chain_start && root_rt != nullptr && root_rt->is_tagged_union) {
      tag_check = std::make_unique<ir::TaggedMemberCheck>(ir::TaggedMemberCheck{
          .tag_lsb = root_rt->tag_lsb,
          .tag_width = root_rt->tag_width,
          .expected = found->tag_index,
          .member = found->name,
      });
    }
    acc_lsb += found->lsb_offset;
    fields = &found->sub_fields;
  }
  if (found == nullptr) {
    return std::nullopt;
  }
  return StructFieldChain{
      .root_expr = root_expr,
      .lsb_offset = acc_lsb,
      .width = found->width,
      .is_signed = found->is_signed,
      .four_state = found->four_state,
      .static_oob = init_static_oob,
      .index_hops = std::move(init_hops),
      .leaf_field = found,
      .tag_check = std::move(tag_check),
  };
}

const lang::ResolvedType* Lowerer::InferBaseStructType(const lang::Expr& expr,
                                                       std::optional<size_t> sidx,
                                                       const LocalFrameBuilder* fb) const {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
    if (!unqual) {
      if (const auto cid = ResolveScopedClassTarget(*id, sidx); cid.has_value()) {
        ClassId w = *cid;
        for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < design_.classes.size(); ++g) {
          const ir::SimClassDef& wc = design_.classes[w.Index()];
          if (const auto sfit = wc.static_fields.find(id->name);
              sfit != wc.static_fields.end() && sfit->second.IsValid() &&
              sfit->second.Index() < design_.signals.size()) {
            const ir::SimSignal& ssig = design_.signals[sfit->second.Index()];
            if (ssig.hvl_kind != ir::HvlKind::kNone || ssig.StructFields().empty())
              return nullptr;
            if (w.Index() < class_field_types_.size())
              if (const auto cfit = class_field_types_[w.Index()].find(id->name);
                  cfit != class_field_types_[w.Index()].end())
                return (!cfit->second.struct_fields.empty() && cfit->second.packed_dims.empty())
                           ? &cfit->second
                           : nullptr;
          }
          w = wc.base_class;
        }
        return nullptr;
      }
    }
    if (unqual && fb != nullptr) {
      const auto lit = fb->slot_by_name.find(id->name);
      const bool is_hvl_local =
          lit != fb->slot_by_name.end() && (*fb->slots)[lit->second].hvl_kind != ir::HvlKind::kNone;
      const auto st_sig_it = fb->static_signals.find(id->name);
      const bool is_hvl_static =
          st_sig_it != fb->static_signals.end() &&
          design_.signals[st_sig_it->second.Index()].hvl_kind != ir::HvlKind::kNone;
      if (!is_hvl_local) {
        if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
          return &tit->second;
        }
      }
      if (!is_hvl_static) {
        if (const auto stit = fb->static_types.find(id->name); stit != fb->static_types.end()) {
          return &stit->second;
        }
      }
      if (fb->slot_by_name.contains(id->name) || fb->static_signals.contains(id->name) ||
          fb->static_arrays.contains(id->name)) {
        return nullptr;
      }
    }
    if (unqual && current_class_.IsValid() && current_class_.Index() < class_field_types_.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      const auto fit = cdef.field_index.find(id->name);
      const bool is_scalar_struct = fit == cdef.field_index.end() ||
                                    (!cdef.fields[fit->second].is_array &&
                                     cdef.fields[fit->second].hvl_kind == ir::HvlKind::kNone);
      if (is_scalar_struct) {
        if (const auto cfit = class_field_types_[current_class_.Index()].find(id->name);
            cfit != class_field_types_[current_class_.Index()].end()) {
          return &cfit->second;
        }
      }
      if (fit != cdef.field_index.end() || cdef.static_fields.contains(id->name)) {
        return nullptr;
      }
    }
    if (unqual && sidx.has_value()) {
      const ScopeBinding b = LookupScopeBinding(*sidx, id->name);
      if (b.signal.has_value()) {
        if (design_.signals[b.signal->Index()].hvl_kind == ir::HvlKind::kNone &&
            b.type != nullptr) {
          return b.type;
        }
        return nullptr;
      }
      if (b.array.has_value()) {
        return nullptr;
      }
      if (const auto* st = LookupScopeSignalType(*sidx, id->name); st != nullptr) {
        return st;
      }
      if (scopes_[*sidx].elab != nullptr) {
        if (const auto* pt = scopes_[*sidx].elab->FindParamType(id->name); pt != nullptr) {
          return pt;
        }
      }
    }
    if (!HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, expr.loc); psid.has_value()) {
        if (design_.signals[psid->Index()].hvl_kind == ir::HvlKind::kNone) {
          if (const auto* prt = FindPkgSignalType(*psid);
              prt != nullptr && !prt->struct_fields.empty()) {
            return prt;
          }
        }
      }
    }
  }
  // Array element of packed/unpacked struct: `tbl[2]` or `obj.arr[2]` -> element type `elem_t`!
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    size_t index_depth = 1u;
    const lang::Expr* base = ix->base.get();
    while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
      ++index_depth;
      base = inner->base.get();
    }
    if (const auto* bmem = std::get_if<lang::MemberExpr>(&base->node);
        bmem != nullptr && bmem->base != nullptr) {
      const ir::SimClassDef* cdef = ResolveExprClassDef(*bmem->base, sidx, fb);
      if (cdef == nullptr) {
        cdef = InferClassDefOfExpr(*bmem->base, sidx, fb);
      }
      if (cdef != nullptr && cdef->id.Index() < class_field_types_.size()) {
        if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end()) {
          if (index_depth == 1u && IsContainerHvlKind(cdef->fields[fit->second].hvl_elem_kind)) {
            return nullptr;
          }
        }
        if (const auto cfit = class_field_types_[cdef->id.Index()].find(bmem->member);
            cfit != class_field_types_[cdef->id.Index()].end() &&
            !cfit->second.struct_fields.empty()) {
          return &cfit->second;
        }
      }
      if (const ScopeBinding b =
              ResolveHierOrIfaceMemberBinding(*bmem->base, bmem->member, sidx, fb);
          b.type != nullptr && !b.type->struct_fields.empty()) {
        if (b.signal.has_value() && index_depth == 1u &&
            IsContainerHvlKind(design_.signals[b.signal->Index()].hvl_elem_kind)) {
          return nullptr;
        }
        return b.type;
      }
    }
    if (const auto* aid = std::get_if<lang::IdentExpr>(&base->node); aid != nullptr) {
      const bool unqual = aid->package_scope.empty() && aid->scope_chain.empty();
      if (unqual && fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(aid->name);
            lit != fb->slot_by_name.end() && index_depth == 1u &&
            IsContainerHvlKind((*fb->slots)[lit->second].hvl_elem_kind)) {
          return nullptr;
        }
        if (const auto tit = fb->type_by_name.find(aid->name);
            tit != fb->type_by_name.end() && !tit->second.struct_fields.empty()) {
          return &tit->second;
        }
        if (const auto stit = fb->static_types.find(aid->name);
            stit != fb->static_types.end() && !stit->second.struct_fields.empty()) {
          return &stit->second;
        }
        if (fb->slot_by_name.contains(aid->name) || fb->static_signals.contains(aid->name) ||
            fb->static_arrays.contains(aid->name)) {
          return nullptr;
        }
      }
      if (unqual && current_class_.IsValid() &&
          current_class_.Index() < class_field_types_.size()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (const auto fit = cdef.field_index.find(aid->name);
            fit != cdef.field_index.end() && index_depth == 1u &&
            IsContainerHvlKind(cdef.fields[fit->second].hvl_elem_kind)) {
          return nullptr;
        }
        if (const auto cfit = class_field_types_[current_class_.Index()].find(aid->name);
            cfit != class_field_types_[current_class_.Index()].end() &&
            !cfit->second.struct_fields.empty()) {
          return &cfit->second;
        }
        if (cdef.field_index.contains(aid->name) || cdef.static_fields.contains(aid->name)) {
          return nullptr;
        }
      }
      if (unqual && sidx.has_value()) {
        if (const ScopeBinding b = LookupScopeBinding(*sidx, aid->name); b.signal.has_value()) {
          if (index_depth == 1u &&
              IsContainerHvlKind(design_.signals[b.signal->Index()].hvl_elem_kind)) {
            return nullptr;
          }
          return (b.type != nullptr && !b.type->struct_fields.empty()) ? b.type : nullptr;
        } else if (b.array.has_value()) {
          return b.type;
        }
        if (scopes_[*sidx].elab != nullptr) {
          if (const auto* pt = scopes_[*sidx].elab->FindParamType(aid->name); pt != nullptr) {
            return !pt->struct_fields.empty() ? pt : nullptr;
          }
        }
      }
      if (!HasInnerNonPackageBinding(*aid, sidx, fb)) {
        if (const auto paid = LookupPackageArray(*aid, sidx, fb); paid.has_value()) {
          if (const auto pit = pkg_array_elem_types_.find(paid->raw);
              pit != pkg_array_elem_types_.end() && pit->second != nullptr &&
              !pit->second->struct_fields.empty()) {
            return pit->second;
          }
        }
        if (const auto psid = LookupPackageGlobalSignal(*aid, sidx, fb, base->loc);
            psid.has_value()) {
          if (index_depth == 1u &&
              IsContainerHvlKind(design_.signals[psid->Index()].hvl_elem_kind)) {
            return nullptr;
          }
          if (const auto* prt = FindPkgSignalType(*psid);
              prt != nullptr && !prt->struct_fields.empty()) {
            return prt;
          }
        }
      }
    }
  }
  // Class struct field (`obj.topo`) or hierarchical packed struct signal (`u_dut.u_sub.pkt`).
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
      mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    if (cdef == nullptr) {
      cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    }
    if (cdef != nullptr && cdef->id.Index() < class_field_types_.size()) {
      if (const auto cfit = class_field_types_[cdef->id.Index()].find(mem->member);
          cfit != class_field_types_[cdef->id.Index()].end() &&
          !cfit->second.struct_fields.empty()) {
        return &cfit->second;
      }
    }
    if (const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*mem->base, mem->member, sidx, fb);
        !b.array.has_value() && b.type != nullptr &&
        (!b.signal.has_value() ||
         design_.signals[b.signal->Index()].hvl_kind == ir::HvlKind::kNone)) {
      return b.type;
    }
  }
  return nullptr;
}

const lang::ResolvedType* Lowerer::InferLhsStructType(const lang::Expr& lhs,
                                                      std::optional<size_t> sidx,
                                                      const LocalFrameBuilder* fb) const {
  return InferBaseStructType(lhs, sidx, fb);
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerStructFieldAssignPattern(
    const lang::Expr& lhs, const lang::AssignPatternExpr& pat, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  size_t depth = 0u;
  const lang::Expr* base = &lhs;
  while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
    ++depth;
    base = inner->base.get();
  }
  const auto chain = TryResolveStructMemberChain(*base, sidx, fb);
  if (!chain.has_value() || chain->leaf_field == nullptr) {
    return std::nullopt;
  }
  const lang::ResolvedStructField& lf = *chain->leaf_field;
  if (!lf.unpacked_dims.empty() && depth < lf.unpacked_dims.size() && lf.packed_elem_width > 0u) {
    for (const lang::ResolvedUnpackedDim& d : lf.unpacked_dims) {
      if ((d.kind != lang::RangeDim::Kind::kRange && d.kind != lang::RangeDim::Kind::kSize) ||
          d.count == 0u) {
        return std::nullopt;
      }
    }
    return LowerArrayFieldDim(pat, lf, depth, sidx, fb, pkg_ctx, loc);
  }
  return std::nullopt;
}

namespace {

Logic4 ExpandUnsizedFillBits(Bit4 fill_bit, uint32_t width, bool is_signed) {
  if (fill_bit == Bit4::kOne)
    return Logic4::Zero(width, is_signed).BitNot();
  if (fill_bit == Bit4::kX)
    return Logic4::AllX(width, is_signed);
  return (fill_bit == Bit4::kZ) ? Logic4::AllZ(width, is_signed) : Logic4::Zero(width, is_signed);
}

}  // namespace

Result<ir::IrExprPtr> Lowerer::LowerStructAssignPattern(const lang::AssignPatternExpr& pat,
                                                        const lang::ResolvedType& struct_type,
                                                        std::optional<size_t> sidx,
                                                        LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx, SourceLoc loc) {
  auto mk_expr = [&](auto node) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(node), .loc = loc});
  };
  if (!struct_type.packed_dims.empty() && struct_type.is_packed) {
    const auto [hi, lo] = struct_type.packed_dims.front();
    const auto count =
        static_cast<uint32_t>(std::llabs(static_cast<int64_t>(hi) - static_cast<int64_t>(lo)) + 1);
    lang::ResolvedType elem_rt = struct_type;
    elem_rt.packed_dims.erase(elem_rt.packed_dims.begin());
    elem_rt.width = (count > 0u) ? (struct_type.width / count) : struct_type.width;
    if (!elem_rt.packed_dims.empty()) {
      const auto [nhi, nlo] = elem_rt.packed_dims.front();
      const auto nspan = static_cast<uint32_t>(
          std::llabs(static_cast<int64_t>(nhi) - static_cast<int64_t>(nlo)) + 1);
      elem_rt.packed_elem_width = (nspan > 0u) ? (elem_rt.width / nspan) : 0u;
    } else {
      elem_rt.packed_elem_width = 0u;
    }
    const size_t eval_sidx = sidx.value_or(scopes_.size());
    std::vector<const lang::Expr*> assigned(count, nullptr);
    const lang::Expr* default_expr = nullptr;
    const bool keyed =
        !pat.items.empty() && (pat.items[0].key.has_value() || pat.items[0].key_expr != nullptr);
    if (!keyed) {
      SVPP_ASSIGN_OR_RETURN(
          assigned,
          BindPositionalPattern(pat, count, "packed array", loc, [&](const lang::Expr& e) {
            return EvalStaticI64(e, eval_sidx, fb);
          }));
    } else {
      for (const lang::PatternItem& item : pat.items) {
        if (!item.key && item.key_expr == nullptr) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "assignment pattern mixes positional and keyed items", loc));
        }
        if (item.key && *item.key == "default") {
          default_expr = item.value.get();
          continue;
        }
        std::optional<int64_t> idx;
        if (item.key_expr != nullptr) {
          if (auto ev = EvalStaticI64(*item.key_expr, eval_sidx, fb); ev.has_value()) {
            idx = *ev;
          }
        }
        if (!idx && item.key && !item.key->empty()) {
          int64_t k = 0;
          const char* end = item.key->data() + item.key->size();
          if (const auto r = std::from_chars(item.key->data(), end, k);
              r.ec == std::errc{} && r.ptr == end) {
            idx = k;
          }
        }
        if (idx.has_value()) {
          const int64_t norm =
              (hi >= lo) ? (static_cast<int64_t>(hi) - *idx) : (*idx - static_cast<int64_t>(hi));
          if (norm >= 0 && static_cast<uint64_t>(norm) < count) {
            assigned[static_cast<size_t>(norm)] = item.value.get();
          }
        }
      }
    }
    ir::ConcatIrExpr cat;
    cat.parts.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      const lang::Expr* slot_expr = assigned[i] != nullptr ? assigned[i] : default_expr;
      if (slot_expr == nullptr) {
        cat.parts.push_back(
            mk_expr(ir::ConstExpr{.value = Logic4::Zero(elem_rt.width, elem_rt.is_signed)}));
        continue;
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered,
                            LowerExpr(*slot_expr, sidx, fb, &elem_rt, pkg_ctx));
      if (const auto* ce = std::get_if<ir::ConstExpr>(&lowered->node);
          ce != nullptr && ce->is_unsized_fill && elem_rt.width > 0u) {
        lowered = mk_expr(ir::ConstExpr{
            .value = ExpandUnsizedFillBits(ce->fill_bit, elem_rt.width, elem_rt.is_signed)});
      } else if (!std::holds_alternative<lang::AssignPatternExpr>(slot_expr->node)) {
        lowered = mk_expr(ir::CastIrExpr{.target_width = elem_rt.width,
                                         .target_signed = elem_rt.is_signed,
                                         .operand = std::move(lowered)});
      }
      cat.parts.push_back(std::move(lowered));
    }
    return mk_expr(std::move(cat));
  }

  const auto& fields = struct_type.struct_fields;
  std::vector<const lang::Expr*> assigned(fields.size(), nullptr);
  const lang::Expr* default_expr = nullptr;

  if (pat.items.empty() || !pat.items[0].key.has_value()) {
    SVPP_ASSIGN_OR_RETURN(
        assigned,
        BindPositionalPattern(pat, fields.size(), "structure", loc, [&](const lang::Expr& e) {
          return EvalStaticI64(e, sidx.value_or(0));
        }));
  } else {
    for (const lang::PatternItem& item : pat.items) {
      if (!item.key) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "assignment pattern mixes positional and keyed items", loc));
      }
      const std::string& key = *item.key;
      if (key == "default") {
        default_expr = item.value.get();
      } else {
        for (size_t fi = 0; fi < fields.size(); ++fi) {
          if (fields[fi].name == key) {
            assigned[fi] = item.value.get();
            break;
          }
        }
      }
    }
  }

  ir::ConcatIrExpr cat;
  for (size_t fi = 0; fi < fields.size(); ++fi) {
    const lang::ResolvedStructField& f = fields[fi];
    const lang::Expr* fexpr = assigned[fi] != nullptr ? assigned[fi] : default_expr;
    ir::IrExprPtr lowered;
    if (fexpr == nullptr) {
      lowered = mk_expr(ir::ConstExpr{.value = Logic4::Zero(f.width, f.is_signed)});
    } else {
      if (!f.unpacked_dims.empty() && f.packed_elem_width != 0) {
        if (const auto* pattern = std::get_if<lang::AssignPatternExpr>(&fexpr->node)) {
          SVPP_ASSIGN_OR_RETURN(auto element, LowerArrayField(*pattern, f, sidx, fb, pkg_ctx, loc));
          cat.parts.push_back(std::move(element));
          continue;
        }
      }
      lang::ResolvedType sub_hint{.width = f.width,
                                  .is_signed = f.is_signed,
                                  .is_packed = f.is_packed,
                                  .four_state = f.four_state,
                                  .is_union = f.is_union,
                                  .packed_elem_width = f.packed_elem_width,
                                  .packed_dims = f.packed_dims,
                                  .struct_fields = f.sub_fields};
      const bool use_hint = !f.sub_fields.empty() || (f.is_packed && !f.packed_dims.empty());
      SVPP_ASSIGN_OR_RETURN(lowered,
                            LowerExpr(*fexpr, sidx, fb, use_hint ? &sub_hint : nullptr, pkg_ctx));
      // Explicitly convert real struct fields or resize integer fields to exact bit width!
      if (f.is_real) {
        lowered = mk_expr(ir::CastIrExpr{.to_real = true, .operand = std::move(lowered)});
      } else if (f.is_string) {
        lowered = mk_expr(ir::CastIrExpr{
            .target_width = 64u, .to_string_id = true, .operand = std::move(lowered)});
      } else if (const auto* ce = std::get_if<ir::ConstExpr>(&lowered->node);
                 ce != nullptr && ce->is_unsized_fill && f.width > 0u) {
        lowered = mk_expr(
            ir::ConstExpr{.value = ExpandUnsizedFillBits(ce->fill_bit, f.width, f.is_signed)});
      } else {
        lowered = mk_expr(ir::CastIrExpr{
            .target_width = f.width, .target_signed = f.is_signed, .operand = std::move(lowered)});
      }
    }
    cat.parts.push_back(std::move(lowered));
  }
  return mk_expr(std::move(cat));
}

ir::IrExprPtr Lowerer::BuildInoutReadExpr(const std::vector<InoutSlice>& slices,
                                          SourceLoc loc) const {
  auto make_slice_rd = [&](const InoutSlice& sl) -> ir::IrExprPtr {
    const ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
    auto rd = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::SignalReadExpr{.signal = sl.phys_sig}, .loc = loc});
    if (sl.phys_lsb == 0 && sl.width == psig.width) {
      return rd;
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(rd),
                                .lsb_expr = MakeConstU32(sl.phys_lsb, loc),
                                .width = sl.width,
                                .result_signed = false,
                                .base_lsb = 0,
                                .base_descending = true,
                                .raw_zero_based = true},
        .loc = loc,
    });
  };
  if (slices.size() == 1) {
    return make_slice_rd(slices[0]);
  }
  // Sort MSB-first by `child_lsb` descending for `ConcatIrExpr`.
  std::vector<InoutSlice> sorted = slices;
  std::ranges::sort(
      sorted, [](const InoutSlice& a, const InoutSlice& b) { return a.child_lsb > b.child_lsb; });
  ir::ConcatIrExpr cat;
  for (const InoutSlice& sl : sorted) {
    cat.parts.push_back(make_slice_rd(sl));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
}

void Lowerer::ComposeSliceOntoLval(ir::IrLvalue& lv, uint32_t add_lsb, uint32_t new_width,
                                   ir::IrExprPtr dyn_lsb) const {
  auto apply = [&](ir::OptionalBox<ir::BitSliceTarget>& sl) {
    if (!sl.has_value()) {
      sl = ir::BitSliceTarget{nullptr, add_lsb, new_width, std::move(dyn_lsb)};
      return;
    }
    const uint64_t child_end = static_cast<uint64_t>(add_lsb) + static_cast<uint64_t>(new_width);
    const uint64_t folded_lsb = static_cast<uint64_t>(sl->lsb) + static_cast<uint64_t>(add_lsb);
    if (sl->parent == nullptr && sl->lsb_expr == nullptr && dyn_lsb == nullptr &&
        child_end <= static_cast<uint64_t>(sl->width) &&
        folded_lsb <= std::numeric_limits<uint32_t>::max()) {
      sl = ir::BitSliceTarget{nullptr, static_cast<uint32_t>(folded_lsb), new_width, nullptr};
      return;
    }
    sl = ir::BitSliceTarget{std::make_unique<ir::BitSliceTarget>(std::move(*sl)), add_lsb,
                            new_width, std::move(dyn_lsb)};
  };
  if (auto* s = std::get_if<ir::SignalLval>(&lv.target))
    apply(s->slice);
  else if (auto* a = ir::GetBoxedIf<ir::ArrayLval>(lv.target))
    apply(a->slice);
  else if (auto* l = std::get_if<ir::LocalLval>(&lv.target))
    apply(l->slice);
  else if (auto* o = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target))
    apply(o->slice);
  else if (auto* h = ir::GetBoxedIf<ir::HvlIndexLval>(lv.target))
    apply(h->slice);
  lv.width = new_width;
  lv.is_signed = false;
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLower2dPackedIndexLval(const lang::IndexExpr& ix,
                                                                       std::optional<size_t> sidx,
                                                                       LocalFrameBuilder* fb,
                                                                       SourceLoc loc,
                                                                       bool allow_const_ref) {
  const OuterPackedDim dim = ResolveOuterPackedDim(*ix.base, sidx, fb, current_pkg_ctx_);
  if (dim.elem_width <= 1u) {
    return std::nullopt;
  }
  auto root_res = LowerLvalue(*ix.base, sidx, fb, allow_const_ref);
  if (!root_res.has_value()) {
    return Result<ir::IrLvalue>(std::unexpected(std::move(root_res).error()));
  }
  ir::IrLvalue root_lv = std::move(*root_res);
  if (auto cidx = EvalStaticI64(*ix.index, sidx.value_or(scopes_.size()), fb); cidx.has_value()) {
    const int64_t phys_bit =
        SafePackedConstBitLsb(*cidx, dim.dim_lsb, dim.dim_descending, dim.elem_width);
    if (phys_bit < 0 || phys_bit >= static_cast<int64_t>(root_lv.width)) {
      ComposeSliceOntoLval(root_lv, 0, dim.elem_width, MakeConstI64(phys_bit, loc));
    } else {
      ComposeSliceOntoLval(root_lv, static_cast<uint32_t>(phys_bit), dim.elem_width, nullptr);
    }
  } else {
    auto idx_res = LowerExpr(*ix.index, sidx, fb, nullptr, current_pkg_ctx_);
    if (!idx_res.has_value()) {
      return Result<ir::IrLvalue>(std::unexpected(std::move(idx_res).error()));
    }
    ComposeSliceOntoLval(root_lv, 0, dim.elem_width,
                         BuildPackedBitLsbExpr(std::move(*idx_res), dim, 0, loc));
  }
  root_lv.is_signed = dim.elem_signed;
  return Result<ir::IrLvalue>(std::move(root_lv));
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerArrayQueryCall(const lang::CallExpr& call,
                                                                     std::optional<size_t> sidx,
                                                                     LocalFrameBuilder* fb,
                                                                     const std::string& pkg_ctx,
                                                                     SourceLoc loc) {
  const ArrayQueryEvalResult aq = EvalArrayQuery(call, sidx, fb, pkg_ctx);
  if (!aq.is_query_fn) {
    return std::nullopt;
  }
  if (!aq.error_msg.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, aq.error_msg, loc));
  }

  auto mk_e = [&](auto node) -> ir::IrExprPtr {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(node), .loc = loc});
  };
  auto make_const = [&](Logic4 v) { return mk_e(ir::ConstExpr{.value = std::move(v)}); };
  auto make_i32 = [&](int64_t v) { return make_const(Logic4::FromI64(32u, v, true)); };
  auto make_x32 = [&]() { return make_const(Logic4::AllX(32u, true)); };
  if (aq.const_value)
    return make_const(*aq.const_value);

  const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node);
  const std::string_view fn = cid ? std::string_view(cid->name) : std::string_view{};
  auto eval_dim_logic = [&](const ArrayQueryEvalResult::DimEntry& d) -> Logic4 {
    if (d.is_assoc)
      return (fn == "$size") ? Logic4::FromI64(32u, d.assoc_size, true) : Logic4::AllX(32u, true);
    if (d.is_empty)
      return Logic4::FromI64(32u, (fn == "$size" || fn == "$left" || fn == "$low") ? 0 : -1, true);
    const int64_t ans =
        (fn == "$left")    ? d.left
        : (fn == "$right") ? d.right
        : (fn == "$low")   ? std::min(d.left, d.right)
        : (fn == "$high")  ? std::max(d.left, d.right)
        : (fn == "$size")  ? ((d.left >= d.right) ? (d.left - d.right + 1) : (d.right - d.left + 1))
        : (fn == "$increment") ? ((d.left >= d.right) ? 1 : -1)
                               : 0;
    return Logic4::FromI64(32u, ans, true);
  };
  auto lower_dyn_dim = [&](ir::HvlKind hk) -> Result<ir::IrExprPtr> {
    if (hk == ir::HvlKind::kAssocArray && fn != "$size")
      return make_x32();
    if (fn == "$left" || fn == "$low")
      return make_i32(0);
    if (fn == "$increment")
      return make_i32(-1);
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv, LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx));
    const char* method =
        (hk == ir::HvlKind::kAssocArray) ? "num" : (hk == ir::HvlKind::kString ? "len" : "size");
    auto sz = mk_e(std::make_unique<ir::HvlMethodCallIrExpr>(
        ir::HvlMethodCallIrExpr{.receiver = std::move(recv), .method = method}));
    if (fn == "$size")
      return sz;
    return mk_e(
        ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub, .lhs = std::move(sz), .rhs = make_i32(1)});
  };

  if (aq.needs_runtime_dim) {
    ir::IrExprPtr acc = make_x32();
    for (size_t i = aq.static_dims.size(); i-- > 0;) {
      const ArrayQueryEvalResult::DimEntry& d = aq.static_dims[i];
      ir::IrExprPtr val_e;
      if (d.is_dyn && i == 0u) {
        SVPP_ASSIGN_OR_RETURN(val_e, lower_dyn_dim(d.dyn_kind));
      } else {
        val_e = make_const(eval_dim_logic(d));
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr dim_e,
                            LowerExpr(*call.args[1], sidx, fb, nullptr, pkg_ctx));
      auto cmp = mk_e(ir::BinaryIrExpr{.op = ir::IrBinaryOp::kCaseEq,
                                       .lhs = std::move(dim_e),
                                       .rhs = make_i32(static_cast<int64_t>(i + 1u))});
      acc = mk_e(ir::TernaryIrExpr{
          .cond = std::move(cmp), .then_expr = std::move(val_e), .else_expr = std::move(acc)});
    }
    return acc;
  }
  return aq.dyn_dim1 ? lower_dyn_dim(*aq.dyn_dim1) : Result<ir::IrExprPtr>(make_x32());
}

}  // namespace svpp::frontend::detail
