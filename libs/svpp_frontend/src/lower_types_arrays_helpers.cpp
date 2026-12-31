/**
 * @file lower_types_arrays_helpers.cpp
 * @brief Helpers for call-return struct inference, uninstantiated virtual interface member
 * resolution (`$bits(vif.sig)`, `foreach (vif.arr[i])`), single-eval constant array indexing,
 * and multi-dim mixed fixed+HVL array startup initialization.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

ir::IrStmtPtr BuildFixedForeachFor(uint32_t slot, int64_t left, int64_t right,
                                   ir::IrStmtPtr inner_body, SourceLoc loc);

namespace {

std::optional<int64_t> EvalSimpleIfaceConst(
    const lang::Expr& expr, const std::unordered_map<std::string, int64_t>& params,
    uint32_t depth = 0u) {
  if (depth > 32u) {
    return std::nullopt;
  }
  if (const auto* il = std::get_if<lang::IntLiteralExpr>(&expr.node); il != nullptr) {
    if (auto parsed = Logic4::ParseSvLiteral(il->raw); parsed.has_value() && parsed->IsKnown()) {
      if (const auto u = parsed->Resize(64u, parsed->IsSigned()).ToU64(); u.has_value()) {
        return static_cast<int64_t>(*u);
      }
    }
    return std::nullopt;
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    if (const auto it = params.find(id->name); it != params.end()) {
      return it->second;
    }
    return std::nullopt;
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node); u != nullptr && u->operand) {
    const auto v = EvalSimpleIfaceConst(*u->operand, params, depth + 1u);
    if (!v.has_value()) {
      return std::nullopt;
    }
    if (u->op == lang::UnaryOp::kPlus) return *v;
    if (u->op == lang::UnaryOp::kMinus) return -*v;
    if (u->op == lang::UnaryOp::kBitNot) return ~*v;
    return std::nullopt;
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&expr.node);
      b != nullptr && b->lhs && b->rhs) {
    const auto lv = EvalSimpleIfaceConst(*b->lhs, params, depth + 1u);
    const auto rv = EvalSimpleIfaceConst(*b->rhs, params, depth + 1u);
    if (!lv.has_value() || !rv.has_value()) {
      return std::nullopt;
    }
    switch (b->op) {
      case lang::BinaryOp::kAdd:
        return *lv + *rv;
      case lang::BinaryOp::kSub:
        return *lv - *rv;
      case lang::BinaryOp::kMul:
        return *lv * *rv;
      case lang::BinaryOp::kDiv:
        return (*rv != 0) ? std::optional<int64_t>(*lv / *rv) : std::nullopt;
      case lang::BinaryOp::kMod:
        return (*rv != 0) ? std::optional<int64_t>(*lv % *rv) : std::nullopt;
      case lang::BinaryOp::kShl:
        return (*rv >= 0 && *rv < 63) ? std::optional<int64_t>(*lv << *rv) : std::nullopt;
      case lang::BinaryOp::kShr:
        return (*rv >= 0 && *rv < 63)
                   ? std::optional<int64_t>(static_cast<int64_t>(static_cast<uint64_t>(*lv) >> *rv))
                   : std::nullopt;
      default:
        return std::nullopt;
    }
  }
  return std::nullopt;
}

ir::HvlKind RangeDimKindToHvl(lang::RangeDim::Kind k) noexcept {
  if (k == lang::RangeDim::Kind::kQueue) return ir::HvlKind::kQueue;
  if (k == lang::RangeDim::Kind::kAssociative) return ir::HvlKind::kAssocArray;
  return ir::HvlKind::kDynArray;
}

}  // namespace

const lang::ResolvedType* Lowerer::InferCallReturnStructType(const lang::CallExpr& call,
                                                             std::optional<size_t> sidx,
                                                             const LocalFrameBuilder* fb) const {
  if (call.callee == nullptr) {
    return nullptr;
  }
  std::optional<uint32_t> sub_id;
  if (const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node); cid != nullptr) {
    if (!cid->scope_chain.empty() || !cid->package_scope.empty()) {
      sub_id = TryResolveScopedClassMethod(*cid, sidx, call.callee->loc);
    }
    if (!sub_id.has_value() && cid->scope_chain.empty() && cid->package_scope.empty()) {
      sub_id = TryResolveLocalImportSubprogram(cid->name, fb);
      if (!sub_id.has_value() && current_class_.IsValid() &&
          current_class_.Index() < design_.classes.size()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (const auto vit = cdef.vtable.find(cid->name); vit != cdef.vtable.end()) {
          sub_id = vit->second;
        } else if (const auto smit = cdef.static_methods.find(cid->name);
                   smit != cdef.static_methods.end()) {
          sub_id = smit->second;
        }
      }
    }
    if (!sub_id.has_value()) {
      sub_id = ResolveSubprogram(cid->package_scope, cid->name, sidx, current_pkg_ctx_);
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
             mem != nullptr && mem->base != nullptr) {
    if (std::holds_alternative<lang::SuperExpr>(mem->base->node)) {
      if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
        const ClassId bcid = design_.classes[current_class_.Index()].base_class;
        if (bcid.IsValid() && bcid.Index() < design_.classes.size()) {
          const auto& bdef = design_.classes[bcid.Index()];
          if (const auto vit = bdef.vtable.find(mem->member); vit != bdef.vtable.end()) {
            sub_id = vit->second;
          }
        }
      }
    }
    if (!sub_id.has_value()) {
      sub_id = TryResolveHierarchicalSubprogram(*mem, sidx, fb);
    }
    if (!sub_id.has_value()) {
      const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
      if (cdef == nullptr) {
        cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
      }
      if (cdef != nullptr) {
        if (const auto vit = cdef->vtable.find(mem->member); vit != cdef->vtable.end()) {
          sub_id = vit->second;
        } else if (const auto smit = cdef->static_methods.find(mem->member);
                   smit != cdef->static_methods.end()) {
          sub_id = smit->second;
        }
      }
    }
    if (!sub_id.has_value()) {
      if (const auto if_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
          if_sidx.has_value() && *if_sidx < scopes_.size()) {
        if (const auto sit = scopes_[*if_sidx].subprograms.find(mem->member);
            sit != scopes_[*if_sidx].subprograms.end()) {
          sub_id = sit->second;
        }
      }
    }
    // Queue/array element-returning methods on packed struct containers (`q.pop_front().field`).
    if (!sub_id.has_value() && (mem->member == "pop_front" || mem->member == "pop_back")) {
      if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
          bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
        if (fb != nullptr) {
          if (const auto tit = fb->type_by_name.find(bid->name);
              tit != fb->type_by_name.end() && !tit->second.struct_fields.empty()) {
            return &tit->second;
          }
          if (const auto stit = fb->static_types.find(bid->name);
              stit != fb->static_types.end() && !stit->second.struct_fields.empty()) {
            return &stit->second;
          }
        }
        if (sidx.has_value()) {
          if (const auto* st = LookupScopeSignalType(*sidx, bid->name);
              st != nullptr && !st->struct_fields.empty()) {
            return st;
          }
        }
      }
    }
  }
  if (!sub_id.has_value()) {
    return nullptr;
  }
  if (const auto cit = sub_return_type_cache_.find(*sub_id); cit != sub_return_type_cache_.end()) {
    return !cit->second.struct_fields.empty() ? &cit->second : nullptr;
  }
  const PendingSubprogram* ps = FindSubprogramMeta(*sub_id);
  if (ps == nullptr || ps->decl == nullptr ||
      ps->decl->return_type.kind == lang::BaseTypeKind::kVoid) {
    return nullptr;
  }
  const std::string eff_pkg =
      !ps->pkg_name.empty()
          ? ps->pkg_name
          : ((ps->owner_class.IsValid() && ps->owner_class.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[ps->owner_class.Index()]
                 : std::string{});
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, eff_pkg);
  const ScopedClassCtx cls_guard(current_class_, ps->owner_class);
  const ScopedGenCtx gen_guard(active_gen_ctx_, active_gen_scope_, ps->gen_ctx.get(),
                               ps->scope_idx);
  const ScopedScopeState scope_guard(active_local_imports_, ps->decl->local_imports,
                                     block_typedefs_, /*reset_outer=*/true);
  lang::ResolvedType ret_rt = ResolveDataTypeFull(ps->decl->return_type, ps->scope_idx);
  NormalizeUnpackedStructLayout(ret_rt);
  auto [it, _] = sub_return_type_cache_.emplace(*sub_id, std::move(ret_rt));
  return !it->second.struct_fields.empty() ? &it->second : nullptr;
}

std::optional<Lowerer::UninstantiatedIfaceMemberInfo> Lowerer::TryResolveUninstantiatedIfaceMember(
    const lang::Expr& base_expr, std::string_view member_name, std::optional<size_t> sidx,
    const LocalFrameBuilder* fb) const {
  const std::string iface_type = ResolveVifInterfaceType(base_expr, sidx, fb);
  if (iface_type.empty()) {
    return std::nullopt;
  }
  const auto mit = elab_.module_decls.find(iface_type);
  if (mit == elab_.module_decls.end() || mit->second == nullptr || !mit->second->is_interface) {
    return std::nullopt;
  }
  const lang::ModuleDecl& idecl = *mit->second;

  // Collect default parameter values declared on the interface header & body.
  std::unordered_map<std::string, int64_t> if_params;
  auto record_param = [&](const lang::ParamDecl& pd) {
    if (pd.is_type_param || pd.default_value == nullptr) {
      return;
    }
    if (auto v = EvalSimpleIfaceConst(*pd.default_value, if_params); v.has_value()) {
      if_params.insert_or_assign(pd.name, *v);
    } else if (auto sv = EvalStaticI64(*pd.default_value, scopes_.size()); sv.has_value()) {
      if_params.insert_or_assign(pd.name, *sv);
    }
  };
  for (const lang::ParamDecl& pd : idecl.params) {
    record_param(pd);
  }
  for (const lang::ModuleItem& item : idecl.items) {
    if (const auto* pd = std::get_if<lang::ParamDecl>(&item.node); pd != nullptr) {
      record_param(*pd);
    }
  }

  auto eval_dim_i64 = [&](const lang::Expr& e) -> std::optional<int64_t> {
    if (auto v = EvalSimpleIfaceConst(e, if_params); v.has_value()) {
      return v;
    }
    if (auto sv = EvalStaticI64(e, sidx.value_or(scopes_.size()), fb); sv.has_value()) {
      return *sv;
    }
    return std::nullopt;
  };

  auto resolve_udim = [&](const lang::RangeDim& rd) -> lang::ResolvedUnpackedDim {
    lang::ResolvedUnpackedDim out{.kind = rd.kind, .assoc_key_type = rd.assoc_key_type};
    if (rd.kind == lang::RangeDim::Kind::kSize && rd.msb != nullptr) {
      if (const auto sz = eval_dim_i64(*rd.msb); sz.has_value() && *sz > 0) {
        out.left = 0;
        out.right = static_cast<int32_t>(*sz - 1);
        out.count = static_cast<uint32_t>(*sz);
      }
    } else if (rd.kind == lang::RangeDim::Kind::kRange && rd.msb != nullptr && rd.lsb != nullptr) {
      const auto hi = eval_dim_i64(*rd.msb);
      const auto lo = eval_dim_i64(*rd.lsb);
      if (hi.has_value() && lo.has_value()) {
        const uint64_t diff = (*hi >= *lo)
                                  ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                  : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
        out.left = static_cast<int32_t>(*hi);
        out.right = static_cast<int32_t>(*lo);
        out.count = static_cast<uint32_t>(diff + 1u);
      }
    }
    return out;
  };

  auto build_info = [&](const lang::DataType& dt,
                        const lang::CompactVector<lang::RangeDim>& udims) {
    UninstantiatedIfaceMemberInfo info;
    // Resolve interface-local typedefs if referenced directly.
    const lang::DataType* eff_dt = &dt;
    const lang::CompactVector<lang::RangeDim>* td_udims = nullptr;
    if (dt.kind == lang::BaseTypeKind::kNamed && dt.package_name.empty()) {
      for (const lang::ModuleItem& item : idecl.items) {
        if (const auto* td = std::get_if<lang::TypedefDecl>(&item.node);
            td != nullptr && td->name == dt.type_name) {
          eff_dt = &td->type;
          if (!td->unpacked_dims.empty()) {
            td_udims = &td->unpacked_dims;
          }
          break;
        }
      }
    }
    info.leaf_rt = ResolveDataTypeFull(*eff_dt, std::nullopt);
    // Re-evaluate packed dims with interface default params when `ResolveDataTypeFull` lacked them.
    if (!eff_dt->packed_dims.empty()) {
      std::vector<std::pair<int32_t, int32_t>> pdims;
      uint64_t total_w = 1u;
      bool all_ok = true;
      for (const lang::RangeDim& pd : eff_dt->packed_dims) {
        if (pd.msb != nullptr && pd.lsb != nullptr) {
          const auto hi = eval_dim_i64(*pd.msb);
          const auto lo = eval_dim_i64(*pd.lsb);
          if (hi.has_value() && lo.has_value()) {
            const uint64_t span =
                ((*hi >= *lo) ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                              : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi))) +
                1u;
            pdims.emplace_back(static_cast<int32_t>(*hi), static_cast<int32_t>(*lo));
            total_w *= span;
            continue;
          }
        }
        all_ok = false;
        break;
      }
      if (all_ok && !pdims.empty() &&
          (eff_dt->kind == lang::BaseTypeKind::kLogic ||
           eff_dt->kind == lang::BaseTypeKind::kBit)) {
        info.leaf_rt.width = static_cast<uint32_t>(std::max<uint64_t>(1u, total_w));
        info.leaf_rt.msb = pdims.front().first;
        info.leaf_rt.lsb = pdims.front().second;
        info.leaf_rt.packed_dims = std::move(pdims);
      }
    }
    NormalizeUnpackedStructLayout(info.leaf_rt);
    info.is_string = (info.leaf_rt.kind == lang::BaseTypeKind::kString);
    for (const lang::RangeDim& rd : udims) {
      info.udims.push_back(resolve_udim(rd));
    }
    if (td_udims != nullptr) {
      for (const lang::RangeDim& rd : *td_udims) {
        info.udims.push_back(resolve_udim(rd));
      }
    } else if (!info.leaf_rt.unpacked_dims.empty()) {
      for (const lang::ResolvedUnpackedDim& rud : info.leaf_rt.unpacked_dims) {
        info.udims.push_back(rud);
      }
    }
    return info;
  };

  for (const lang::PortDecl& pd : idecl.ports) {
    if (pd.name == member_name) {
      return build_info(pd.type, pd.unpacked_dims);
    }
  }
  for (const lang::ModuleItem& item : idecl.items) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&item.node);
        vd != nullptr && vd->name == member_name) {
      return build_info(vd->type, vd->unpacked_dims);
    }
  }
  return std::nullopt;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerMemberBitsCall(const lang::Expr& arg,
                                                                     const lang::MemberExpr& mem,
                                                                     std::optional<size_t> sidx,
                                                                     const LocalFrameBuilder* fb,
                                                                     SourceLoc loc) const {
  if (mem.base == nullptr) {
    return std::nullopt;
  }
  auto make_bits = [&](uint64_t bits) -> Result<ir::IrExprPtr> {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(32u, bits, true)},
        .loc = loc,
    });
  };

  // 1. Packed/unpacked struct member (`s.field`, `iface_inst.pkt.field`, `foo().field`).
  if (const auto chain = TryResolveStructMemberChain(arg, sidx, fb);
      chain.has_value() && chain->width > 0u &&
      (chain->leaf_field == nullptr ||
       (!chain->leaf_field->is_string && chain->leaf_field->unpacked_dims.empty()))) {
    return make_bits(chain->width);
  }
  if (const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*mem.base, mem.member, sidx, fb);
      b.array.has_value()) {
    const ir::SimArray& arr = design_.arrays[b.array->Index()];
    if (arr.hvl_elem_kind == ir::HvlKind::kNone) {
      return make_bits(static_cast<uint64_t>(arr.total_elems) * arr.elem_width);
    }
  } else if (b.signal.has_value()) {
    const ir::SimSignal& sig = design_.signals[b.signal->Index()];
    if (sig.hvl_kind == ir::HvlKind::kNone) {
      return make_bits(sig.width);
    }
    if (sig.hvl_kind == ir::HvlKind::kDynArray && sig.fixed_array_size > 0u &&
        sig.hvl_elem_kind == ir::HvlKind::kNone && !sig.hvl_elem_is_string) {
      return make_bits(static_cast<uint64_t>(sig.fixed_array_size) * sig.hvl_elem_width);
    }
    return std::nullopt;
  }

  // 2. Uninstantiated virtual interface member (`vif.sig`, `vif.arr`).
  if (const auto info = TryResolveUninstantiatedIfaceMember(*mem.base, mem.member, sidx, fb);
      info.has_value() && !info->is_string) {
    uint64_t total = info->leaf_rt.width;
    bool all_fixed = true;
    for (const lang::ResolvedUnpackedDim& d : info->udims) {
      if ((d.kind == lang::RangeDim::Kind::kRange || d.kind == lang::RangeDim::Kind::kSize) &&
          d.count > 0u) {
        total *= d.count;
      } else {
        all_fixed = false;
        break;
      }
    }
    if (all_fixed && total > 0u) {
      return make_bits(total);
    }
  }
  return std::nullopt;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerSingleEvalConstArrayIndex(
    const lang::IndexExpr& node, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    const std::string& pkg_ctx, SourceLoc loc) {
  if (node.base == nullptr || node.index == nullptr) {
    return std::nullopt;
  }
  const auto ca = LookupConstArrayParamForExpr(*node.base, sidx, fb, pkg_ctx);
  if (!ca.has_value() || ca->elems.empty()) {
    return std::nullopt;
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  const bool desc = (ca->left > ca->right);
  const auto sv_idx_for = [&](size_t slot) noexcept -> int64_t {
    return desc ? (ca->left - static_cast<int64_t>(slot)) : (ca->left + static_cast<int64_t>(slot));
  };
  auto elem_ir = [&](size_t slot) -> ir::IrExprPtr {
    const lang::ConstValue& cv = ca->elems[slot];
    if (const auto* lv = std::get_if<Logic4>(&cv)) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
    }
    if (const auto* sv = std::get_if<std::string>(&cv)) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
    }
    if (const auto* rv = std::get_if<double>(&cv)) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc});
    }
    return nullptr;
  };
  const bool is_str = std::holds_alternative<std::string>(ca->elems[0]);
  const bool is_real = std::holds_alternative<double>(ca->elems[0]);
  const auto* first_lv = std::get_if<Logic4>(&ca->elems[0]);
  const uint32_t elem_w = first_lv != nullptr ? first_lv->Width() : std::max(1u, ca->elem_type.width);
  const bool elem_sgn = first_lv != nullptr ? first_lv->IsSigned() : ca->elem_type.is_signed;
  auto default_elem = [&]() -> ir::IrExprPtr {
    if (is_str) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::StringConstExpr{}, .loc = loc});
    }
    if (is_real) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(64u, false), .is_real = true}, .loc = loc});
    }
    const Logic4 dv = ca->is_four_state ? Logic4::AllX(elem_w, elem_sgn)
                                        : Logic4::Zero(elem_w, elem_sgn);
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ConstExpr{.value = dv}, .loc = loc});
  };

  // Static index fast path.
  if (auto cidx = EvalStaticI64(*node.index, eval_sidx, fb); cidx.has_value()) {
    const int64_t off = desc ? (ca->left - *cidx) : (*cidx - ca->left);
    if (off >= 0 && static_cast<size_t>(off) < ca->elems.size()) {
      if (auto e = elem_ir(static_cast<size_t>(off)); e != nullptr) {
        return Result<ir::IrExprPtr>(std::move(e));
      }
    }
    return Result<ir::IrExprPtr>(default_elem());
  }

  // Dynamic index: hoist into a temp local slot when in a procedural frame so side-effecting
  // index expressions (`i++`, `next_idx()`) evaluate strictly once.
  const bool can_hoist =
      (fb != nullptr && fb->slots != nullptr && !fb->assignment_forbidden && ca->elems.size() > 1u);
  std::optional<uint32_t> idx_slot;
  ir::IrExprPtr hoisted_assign;
  if (can_hoist) {
    auto raw_idx = LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx);
    if (!raw_idx.has_value()) {
      return Result<ir::IrExprPtr>(std::unexpected(std::move(raw_idx).error()));
    }
    ir::IrExprPtr ie64 = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::CastIrExpr{.target_width = 64u,
                               .target_signed = true,
                               .self_determined_operand = true,
                               .operand = std::move(*raw_idx)},
        .loc = loc});
    const auto slot = static_cast<uint32_t>(fb->slots->size());
    fb->slots->push_back(ir::LocalSlotMeta{.name = fmt::format("$const_arr_idx_{}", slot),
                                           .width = 64u,
                                           .is_signed = true,
                                           .four_state = true,
                                           .init_val = Logic4::AllX(64u, true)});
    auto dst = std::make_unique<ir::IrLvalue>(ir::IrLvalue{
        .target = ir::LocalLval{.slot = slot, .width = 64u, .is_signed = true, .four_state = true},
        .width = 64u,
        .is_signed = true,
        .four_state = true});
    hoisted_assign = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::AssignmentIrExpr{.lhs = std::move(dst), .rhs = std::move(ie64)},
        .loc = loc});
    idx_slot = slot;
  }

  // Find the first valid element index so `hoisted_assign` is placed on the outermost ternary cond.
  size_t first_valid = ca->elems.size();
  for (size_t i = 0u; i < ca->elems.size(); ++i) {
    if (elem_ir(i) != nullptr) {
      first_valid = i;
      break;
    }
  }
  ir::IrExprPtr acc = default_elem();
  for (size_t i = ca->elems.size(); i-- > 0u;) {
    ir::IrExprPtr val = elem_ir(i);
    if (val == nullptr) {
      continue;
    }
    ir::IrExprPtr lhs_idx;
    if (idx_slot.has_value()) {
      if (i == first_valid) {
        lhs_idx = std::move(hoisted_assign);
      } else {
        lhs_idx = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::LocalReadExpr{
                .slot = *idx_slot, .width = 64u, .is_signed = true, .four_state = true},
            .loc = loc});
      }
    } else {
      auto idx_copy = LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx);
      if (!idx_copy.has_value()) {
        return Result<ir::IrExprPtr>(std::unexpected(std::move(idx_copy).error()));
      }
      lhs_idx = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::CastIrExpr{.target_width = 64u,
                                 .target_signed = true,
                                 .self_determined_operand = true,
                                 .operand = std::move(*idx_copy)},
          .loc = loc});
    }
    ir::IrExprPtr cmp = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kCaseEq,
                                 .lhs = std::move(lhs_idx),
                                 .rhs = MakeConstI64(sv_idx_for(i), loc)},
        .loc = loc});
    acc = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::TernaryIrExpr{
            .cond = std::move(cmp), .then_expr = std::move(val), .else_expr = std::move(acc)},
        .loc = loc});
  }
  return Result<ir::IrExprPtr>(std::move(acc));
}

void Lowerer::TryEmitMixedArrayInnerFixedInit(
    size_t ctx_idx, SignalId sid, const std::vector<lang::ResolvedUnpackedDim>& eff_udims,
    const lang::ResolvedType& sig_type, SourceLoc loc) {
  // For module-level mixed arrays with 2+ leading fixed dims before an HVL dim
  // (e.g. `logic [7:0] a[2][3][]` or `int b[2][3][$]`), emit a startup `is_var_init` loop
  // allocating each inner fixed dim (`for (i0 = ...) a[i0] = new[N1];`).
  if (eff_udims.size() < 3u || !sid.IsValid() || ctx_idx >= scopes_.size()) {
    return;
  }
  auto is_fixed = [](const lang::ResolvedUnpackedDim& d) noexcept {
    return (d.kind == lang::RangeDim::Kind::kRange || d.kind == lang::RangeDim::Kind::kSize) &&
           d.count > 0u;
  };
  size_t leading_fixed = 0u;
  while (leading_fixed < eff_udims.size() && is_fixed(eff_udims[leading_fixed])) {
    ++leading_fixed;
  }
  if (leading_fixed < 2u || leading_fixed >= eff_udims.size()) {
    return;
  }

  ir::SimProcess init_proc;
  init_proc.scope = scopes_[ctx_idx].scope_id;
  init_proc.kind = ir::SimProcessKind::kInitial;
  init_proc.loc = loc;

  auto mk_expr = [&](auto&& n) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::forward<decltype(n)>(n), .loc = loc});
  };
  auto mk_stmt = [&](auto&& n) {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::forward<decltype(n)>(n), .loc = loc});
  };

  ir::BlockIrStmt top_blk;
  // Allocate loop index slots for dims `0 .. leading_fixed - 2`.
  std::vector<uint32_t> loop_slots;
  for (size_t d = 0u; d + 1u < leading_fixed; ++d) {
    const auto slot = static_cast<uint32_t>(init_proc.locals.size());
    init_proc.locals.push_back(ir::LocalSlotMeta{.name = fmt::format("__mix_i{}", d),
                                                 .width = 32u,
                                                 .is_signed = true,
                                                 .four_state = false,
                                                 .init_val = Logic4::Zero(32u, true)});
    loop_slots.push_back(slot);
  }

  // Emit one nested loop nest per inner fixed dim `target_d` in `1 .. leading_fixed - 1`.
  for (size_t target_d = 1u; target_d < leading_fixed; ++target_d) {
    // Build LHS `sid[i0][i1]...[i_{target_d-1}]`.
    ir::IrExprPtr base_e;
    for (size_t d = 0u; d + 1u < target_d; ++d) {
      auto key_e = mk_expr(ir::LocalReadExpr{
          .slot = loop_slots[d], .width = 32u, .is_signed = true, .four_state = false});
      if (d == 0u) {
        base_e = mk_expr(ir::HvlIndexReadIrExpr{.handle_sig = sid,
                                                .kind = ir::HvlKind::kDynArray,
                                                .elem_kind = ir::HvlKind::kDynArray,
                                                .key_expr = std::move(key_e)});
      } else {
        base_e = mk_expr(ir::HvlIndexReadIrExpr{.handle_expr = std::move(base_e),
                                                .kind = ir::HvlKind::kDynArray,
                                                .elem_kind = ir::HvlKind::kDynArray,
                                                .key_expr = std::move(key_e)});
      }
    }
    auto last_key = mk_expr(ir::LocalReadExpr{
        .slot = loop_slots[target_d - 1u], .width = 32u, .is_signed = true, .four_state = false});
    ir::HvlIndexLval hil;
    if (target_d == 1u) {
      hil.handle_sig = sid;
    } else {
      hil.handle_expr = std::move(base_e);
    }
    hil.kind = ir::HvlKind::kDynArray;
    hil.key_expr = std::move(last_key);

    ir::IrLvalue lhs{.target = std::make_unique<ir::HvlIndexLval>(std::move(hil)),
                     .width = 64u,
                     .is_signed = false,
                     .four_state = false,
                     .hvl_kind = ir::HvlKind::kDynArray};

    ir::HvlNewIrExpr hn;
    hn.kind = ir::HvlKind::kDynArray;
    hn.size_or_bound = MakeConstU32(eff_udims[target_d].count, loc);
    hn.elem_width = 64u;
    hn.elem_signed = false;
    hn.elem_is_handle = true;
    hn.elem_kind = RangeDimKindToHvl(eff_udims[target_d + 1u].kind);
    hn.fixed_index_lo = std::min(eff_udims[target_d].left, eff_udims[target_d].right);
    hn.fixed_index_descending = (eff_udims[target_d].left > eff_udims[target_d].right);
    (void)sig_type;

    ir::IrStmtPtr body = mk_stmt(ir::AssignIrStmt{
        .non_blocking = false,
        .lhs = std::move(lhs),
        .rhs = mk_expr(std::make_unique<ir::HvlNewIrExpr>(std::move(hn)))});

    for (size_t d = target_d; d-- > 0u;) {
      const auto& dim = eff_udims[d];
      body = BuildFixedForeachFor(loop_slots[d], dim.left, dim.right, std::move(body), loc);
    }
    top_blk.stmts.push_back(std::move(body));
  }

  init_proc.body = mk_stmt(std::move(top_blk));
  static_stream_inits_.push_back(std::move(init_proc));
}

size_t Lowerer::ComputeExprUnpackedRank(const lang::Expr& base, std::optional<size_t> sidx,
                                        const LocalFrameBuilder* fb) const {
  auto is_dyn_hvl = [](ir::HvlKind hk) noexcept {
    return hk == ir::HvlKind::kDynArray || hk == ir::HvlKind::kQueue ||
           hk == ir::HvlKind::kAssocArray;
  };
  auto signal_urank = [&](const ir::SimSignal& s) noexcept -> size_t {
    size_t r = (s.fixed_array_size > 0u || is_dyn_hvl(s.hvl_kind)) ? 1u : 0u;
    r += is_dyn_hvl(s.hvl_elem_kind) ? 1u : 0u;
    if (const auto dit = sig_unpacked_dim_count_.find(s.id.raw);
        dit != sig_unpacked_dim_count_.end()) {
      r = std::max<size_t>(r, dit->second);
    }
    return r;
  };
  auto class_member_urank = [&](const ir::SimClassDef* cdef,
                                const std::string& mname) -> std::optional<size_t> {
    if (cdef == nullptr) return std::nullopt;
    if (const auto fit = cdef->field_index.find(mname);
        fit != cdef->field_index.end() && fit->second < cdef->fields.size()) {
      const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
      if (!fm.unpacked_dims.empty()) return fm.unpacked_dims.size();
      if (fm.is_array || fm.fixed_array_size > 0u || is_dyn_hvl(fm.hvl_kind))
        return 1u + (is_dyn_hvl(fm.hvl_elem_kind) ? 1u : 0u);
      return 0u;
    }
    if (const auto sit = cdef->static_fields.find(mname);
        sit != cdef->static_fields.end() && sit->second.IsValid() &&
        sit->second.Index() < design_.signals.size()) {
      return signal_urank(design_.signals[sit->second.Index()]);
    }
    return std::nullopt;
  };
  auto binding_urank = [&](const ScopeBinding& b) -> std::optional<size_t> {
    if (b.array.has_value()) return design_.arrays[b.array->Index()].dims.size();
    if (b.signal.has_value()) return signal_urank(design_.signals[b.signal->Index()]);
    if (b.type != nullptr) return 0u;
    return std::nullopt;
  };
  if (const auto* bmem = std::get_if<lang::MemberExpr>(&base.node);
      bmem != nullptr && bmem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*bmem->base, sidx, fb);
    if (cdef == nullptr) cdef = InferClassDefOfExpr(*bmem->base, sidx, fb);
    if (const auto r = class_member_urank(cdef, bmem->member); r.has_value()) return *r;
    if (const auto r =
            binding_urank(ResolveHierOrIfaceMemberBinding(*bmem->base, bmem->member, sidx, fb));
        r.has_value())
      return *r;
    return 0u;
  }
  if (const auto* bid = std::get_if<lang::IdentExpr>(&base.node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(bid->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        size_t r = (lm.fixed_array_size > 0u || is_dyn_hvl(lm.hvl_kind)) ? 1u : 0u;
        r += is_dyn_hvl(lm.hvl_elem_kind) ? 1u : 0u;
        if (const auto dit = fb->slot_unpacked_dims.find(lit->second);
            dit != fb->slot_unpacked_dims.end())
          r = std::max<size_t>(r, dit->second);
        return r;
      }
      if (const auto ait = fb->static_arrays.find(bid->name); ait != fb->static_arrays.end())
        return design_.arrays[ait->second.Index()].dims.size();
      if (const auto sit = fb->static_signals.find(bid->name); sit != fb->static_signals.end()) {
        size_t r = signal_urank(design_.signals[sit->second.Index()]);
        if (const auto dit = fb->static_sig_unpacked_dims.find(sit->second.raw);
            dit != fb->static_sig_unpacked_dims.end())
          r = std::max<size_t>(r, dit->second);
        return r;
      }
    }
    if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
      if (const auto r = class_member_urank(&design_.classes[current_class_.Index()], bid->name);
          r.has_value())
        return *r;
    }
    if (sidx.has_value()) {
      if (const auto aid = LookupFrameArray(*sidx, bid->name, fb); aid.has_value())
        return design_.arrays[aid->Index()].dims.size();
      if (const auto r = binding_urank(LookupScopeBinding(*sidx, bid->name)); r.has_value())
        return *r;
    }
  }
  return 0u;
}

}  // namespace svpp::frontend::detail
