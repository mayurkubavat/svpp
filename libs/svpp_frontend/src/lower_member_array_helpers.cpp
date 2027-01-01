/**
 * @file lower_member_array_helpers.cpp
 * @brief Member expression width inference, interface/virtual-interface fixed-array lowering,
 *        dynamic aggregate parameter member muxing, indexed `new[]` element metadata, and chained
 *        struct leaf root unwinding.
 */
#include <fmt/format.h>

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

std::string_view StripIfaceTypeParams(std::string_view raw) noexcept {
  const size_t p = raw.find("#(");
  return (p == std::string_view::npos) ? raw : raw.substr(0u, p);
}

}  // namespace

uint32_t Lowerer::InferMemberExprWidth(const lang::MemberExpr& mem, const lang::Expr& e,
                                       size_t sidx, const LocalFrameBuilder* fb) const {
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  if (const auto chain = TryResolveStructMemberChain(e, opt_sidx, fb); chain.has_value()) {
    return chain->width;
  }
  if (const auto agg = TryEvalAggregateMember(e, opt_sidx, fb); agg.has_value()) {
    if (const auto* lv = agg->AsLogic(); lv != nullptr) {
      return std::max<uint32_t>(1u, lv->Width());
    }
    if (agg->AsDouble() != nullptr || agg->AsString() != nullptr) {
      return 64u;
    }
  }
  if (mem.base == nullptr) {
    return 1u;
  }
  auto inout_width = [](const std::vector<InoutSlice>& slices) -> uint32_t {
    uint32_t w = 0u;
    for (const InoutSlice& sl : slices) {
      w += sl.width;
    }
    return std::max<uint32_t>(1u, w);
  };

  // 1. Class handle field, static property, or class parameter (`obj.x`, `this.x`).
  const ir::SimClassDef* cdef = ResolveExprClassDef(*mem.base, opt_sidx, fb);
  if (cdef == nullptr) {
    cdef = InferClassDefOfExpr(*mem.base, opt_sidx, fb);
  }
  if (cdef != nullptr) {
    if (const auto fit = cdef->field_index.find(mem.member); fit != cdef->field_index.end()) {
      return std::max<uint32_t>(1u, cdef->fields[fit->second].width);
    }
    if (const auto sfit = cdef->static_fields.find(mem.member);
        sfit != cdef->static_fields.end() && sfit->second.IsValid() &&
        sfit->second.Index() < design_.signals.size()) {
      return std::max<uint32_t>(1u, design_.signals[sfit->second.Index()].width);
    }
    ClassId w = cdef->id;
    for (uint32_t g = 0u; g < 32u && w.IsValid() && w.Index() < class_param_envs_.size(); ++g) {
      const auto& pe = class_param_envs_[w.Index()];
      if (const auto vit = pe.val_params.find(mem.member); vit != pe.val_params.end()) {
        return std::max<uint32_t>(1u, vit->second.Width());
      }
      if (pe.real_params.contains(mem.member) || pe.str_params.contains(mem.member)) {
        return 64u;
      }
      w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                               : ClassId::Invalid();
    }
  }

  // 2. Clocking block signal (`cb.sig`, `bus.cb.sig`, `vif.cb.sig`).
  auto check_cb_sig_width = [&](ScopeId owner, std::string_view cb_name) -> std::optional<uint32_t> {
    for (const ir::SimClockingBlock& cb : design_.clockings) {
      if (cb.owner_scope == owner && cb.name == cb_name) {
        if (const auto sit = cb.signals.find(mem.member);
            sit != cb.signals.end() && sit->second.IsValid() &&
            sit->second.Index() < design_.signals.size()) {
          return std::max<uint32_t>(1u, design_.signals[sit->second.Index()].width);
        }
        break;
      }
    }
    return std::nullopt;
  };
  if (const auto* bid = std::get_if<lang::IdentExpr>(&mem.base->node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty() &&
      opt_sidx.has_value()) {
    if (const auto w = check_cb_sig_width(scopes_[*opt_sidx].scope_id, bid->name); w.has_value()) {
      return *w;
    }
  }
  if (const auto* inner = std::get_if<lang::MemberExpr>(&mem.base->node);
      inner != nullptr && inner->base != nullptr) {
    const auto if_res = ResolveHierarchicalIfaceExpr(*inner->base, opt_sidx, fb, true, true);
    const std::optional<size_t> ts = (if_res.has_value() && if_res->scope_idx.has_value())
                                         ? if_res->scope_idx
                                         : ResolveHierarchicalScopeTarget(*inner->base, opt_sidx, fb);
    if (ts.has_value() && *ts < scopes_.size()) {
      if (const auto w = check_cb_sig_width(scopes_[*ts].scope_id, inner->member); w.has_value()) {
        return *w;
      }
    }
    if (const auto vcb = LookupVifClocking(*inner->base, inner->member, mem.member,
                                           ClockingLookupDir::kAny, opt_sidx, fb);
        vcb.has_value() && vcb->signal_width > 0u) {
      return vcb->signal_width;
    }
  }

  // 3. Hierarchical instance, interface port, or interface array element (`u_sub.sig`, `bus.data`).
  if (const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*mem.base, mem.member, opt_sidx, fb);
      b.signal.has_value() && b.signal->Index() < design_.signals.size()) {
    return std::max<uint32_t>(1u, design_.signals[b.signal->Index()].width);
  } else if (!b.array.has_value() && b.type != nullptr && b.type->width > 0u) {
    return b.type->width;
  }
  if (const auto ts = ResolveHierarchicalScopeTarget(*mem.base, opt_sidx, fb);
      ts.has_value() && *ts < scopes_.size()) {
    const ScopeContext& sc = scopes_[*ts];
    if (const auto sid = sc.FindDirectSignal(mem.member); sid.has_value()) {
      return std::max<uint32_t>(1u, design_.signals[sid->Index()].width);
    }
    if (const auto ait = sc.inout_aliases.find(mem.member); ait != sc.inout_aliases.end()) {
      return inout_width(ait->second);
    }
    if (sc.elab != nullptr) {
      if (const auto* pv = sc.elab->FindParam(mem.member); pv != nullptr) {
        if (const auto* lv = std::get_if<Logic4>(pv)) {
          return std::max<uint32_t>(1u, lv->Width());
        }
        return 64u;
      }
    }
  }

  // 4. Virtual interface member (instantiated or uninstantiated).
  if (const auto if_sidx = FindInterfaceScopeForExpr(*mem.base, opt_sidx, fb);
      if_sidx.has_value() && *if_sidx < scopes_.size()) {
    const ScopeContext& sc = scopes_[*if_sidx];
    if (const auto sid = sc.FindDirectSignal(mem.member); sid.has_value()) {
      return std::max<uint32_t>(1u, design_.signals[sid->Index()].width);
    }
    if (const auto ait = sc.inout_aliases.find(mem.member); ait != sc.inout_aliases.end()) {
      return inout_width(ait->second);
    }
  }
  if (const auto uinfo = TryResolveUninstantiatedIfaceMember(*mem.base, mem.member, opt_sidx, fb);
      uinfo.has_value() && uinfo->leaf_rt.width > 0u) {
    return uinfo->leaf_rt.width;
  }
  return 1u;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerIfaceMemberArrayIndexExpr(
    const lang::MemberExpr& bmem, std::span<const lang::Expr* const> idxs,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  if (bmem.base == nullptr || idxs.empty()) {
    return std::nullopt;
  }
  auto find_iface_arr_by_type = [&](std::string_view iface_type) -> std::optional<ArrayId> {
    if (iface_type.empty()) {
      return std::nullopt;
    }
    for (const ScopeContext& sc : scopes_) {
      if (sc.elab != nullptr && sc.elab->is_interface &&
          StripIfaceTypeParams(sc.elab->module_name) == iface_type) {
        if (const auto aid = sc.FindDirectArray(bmem.member); aid.has_value()) {
          return aid;
        }
      }
    }
    return std::nullopt;
  };

  std::optional<ArrayId> static_aid;
  std::optional<ArrayId> dyn_sample_aid;
  std::string modport_name;
  size_t modport_scope = scopes_.size();

  if (const auto base_if = ResolveHierarchicalIfaceExpr(*bmem.base, sidx, fb, true, false);
      base_if.has_value()) {
    if (!base_if->oob_error.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, base_if->oob_error, loc));
    }
    modport_name = base_if->modport;
    if (base_if->scope_idx.has_value() && *base_if->scope_idx < scopes_.size()) {
      modport_scope = *base_if->scope_idx;
      static_aid = scopes_[*base_if->scope_idx].FindDirectArray(bmem.member);
    } else if (base_if->dyn_array.has_value() && !base_if->dyn_array->elem_scope_indices.empty()) {
      modport_scope = base_if->dyn_array->elem_scope_indices[0];
      if (modport_scope < scopes_.size()) {
        dyn_sample_aid = scopes_[modport_scope].FindDirectArray(bmem.member);
      }
    }
  }
  if (!static_aid.has_value() && !dyn_sample_aid.has_value()) {
    if (const auto if_sidx = FindInterfaceScopeForExpr(*bmem.base, sidx, fb);
        if_sidx.has_value() && *if_sidx < scopes_.size()) {
      dyn_sample_aid = scopes_[*if_sidx].FindDirectArray(bmem.member);
    }
    if (!dyn_sample_aid.has_value()) {
      dyn_sample_aid = find_iface_arr_by_type(ResolveVifInterfaceType(*bmem.base, sidx, fb));
    }
  }
  if (!static_aid.has_value() && !dyn_sample_aid.has_value()) {
    return std::nullopt;
  }
  if (!modport_name.empty() && modport_scope < scopes_.size() &&
      scopes_[modport_scope].elab != nullptr) {
    if (auto mst = ValidateModportAccess(scopes_[modport_scope].elab->module_name, modport_name,
                                         bmem.member, false, loc);
        !mst.has_value()) {
      return std::unexpected(std::move(mst).error());
    }
  }
  if (auto mst = ValidateModportExprAccess(*bmem.base, bmem.member, false, sidx, fb, loc);
      !mst.has_value()) {
    return std::unexpected(std::move(mst).error());
  }

  const ArrayId aid = static_aid.value_or(*dyn_sample_aid);
  const ir::SimArray& arr = design_.arrays[aid.Index()];
  const size_t nd = arr.dims.size();
  const size_t nh = std::min(idxs.size(), nd);
  ir::IrExprPtr cur;

  if (static_aid.has_value()) {
    std::vector<ir::IrExprPtr> ir_idxs;
    ir_idxs.reserve(nh);
    for (size_t d = 0u; d < nh; ++d) {
      auto ke = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
      if (!ke.has_value()) {
        return std::unexpected(std::move(ke).error());
      }
      ir_idxs.push_back(std::move(*ke));
    }
    cur = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ArrayReadExpr{.array = *static_aid, .indices = std::move(ir_idxs)},
                   .loc = loc});
  } else {
    auto obj_e = LowerExpr(*bmem.base, sidx, fb, nullptr, pkg_ctx);
    if (!obj_e.has_value()) {
      return std::unexpected(std::move(obj_e).error());
    }
    cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*obj_e),
                                       .field_name = bmem.member,
                                       .preponed_sample = false,
                                       .input_skew = 0u,
                                       .clocking_name = "$vif_arr"},
        .loc = loc});
    for (size_t d = 0u; d < nh; ++d) {
      auto ke = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
      if (!ke.has_value()) {
        return std::unexpected(std::move(ke).error());
      }
      const bool is_leaf = (d + 1u == nd);
      cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                         .kind = ir::HvlKind::kFixedArrayRef,
                                         .elem_kind = is_leaf ? arr.hvl_elem_kind
                                                              : ir::HvlKind::kDynArray,
                                         .elem_is_real = is_leaf && arr.elem_is_real,
                                         .key_expr = std::move(*ke)},
          .loc = loc});
    }
  }

  if (idxs.size() > nd) {
    const lang::ResolvedType* elem_rt = FindArrayElemType(aid);
    if (arr.elem_is_real || (elem_rt != nullptr && elem_rt->kind == lang::BaseTypeKind::kReal)) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", loc));
    }
    for (size_t d = nd; d < idxs.size(); ++d) {
      auto be = LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx);
      if (!be.has_value()) {
        return std::unexpected(std::move(be).error());
      }
      if (IsRealOperand(**be, fb)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "real index is illegal in a packed select", idxs[d]->loc));
      }
      const OuterPackedDim pdim = (elem_rt != nullptr)
                                      ? OuterPackedDimFromType(*elem_rt, d - nd)
                                      : OuterPackedDim{.four_state = arr.elem_four_state};
      const bool multi = pdim.elem_width > 1u;
      cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(cur),
                                  .lsb_expr = multi ? BuildPackedBitLsbExpr(
                                                          std::move(*be), pdim, 0, loc)
                                                    : std::move(*be),
                                  .width = multi ? pdim.elem_width : 1u,
                                  .result_signed = pdim.elem_signed,
                                  .base_lsb = pdim.dim_lsb,
                                  .base_descending = pdim.dim_descending,
                                  .raw_zero_based = multi,
                                  .four_state = arr.elem_four_state},
          .loc = loc});
    }
  }
  return cur;
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerIfaceMemberArrayWholeLval(
    const lang::MemberExpr& mem, std::optional<size_t> sidx, LocalFrameBuilder* fb,
    SourceLoc loc) {
  if (mem.base == nullptr) {
    return std::nullopt;
  }
  auto find_iface_arr_by_type = [&](std::string_view iface_type) -> std::optional<ArrayId> {
    if (iface_type.empty()) {
      return std::nullopt;
    }
    for (const ScopeContext& sc : scopes_) {
      if (sc.elab != nullptr && sc.elab->is_interface &&
          StripIfaceTypeParams(sc.elab->module_name) == iface_type) {
        if (const auto aid = sc.FindDirectArray(mem.member); aid.has_value()) {
          return aid;
        }
      }
    }
    return std::nullopt;
  };
  if (const auto base_if = ResolveHierarchicalIfaceExpr(*mem.base, sidx, fb, true, false);
      base_if.has_value()) {
    if (!base_if->oob_error.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, base_if->oob_error, loc));
    }
    if (base_if->scope_idx.has_value() && *base_if->scope_idx < scopes_.size()) {
      if (const auto aid = scopes_[*base_if->scope_idx].FindDirectArray(mem.member);
          aid.has_value()) {
        if (!base_if->modport.empty() && scopes_[*base_if->scope_idx].elab != nullptr) {
          if (auto mst = ValidateModportAccess(scopes_[*base_if->scope_idx].elab->module_name,
                                               base_if->modport, mem.member, true, loc);
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
        }
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        return ir::IrLvalue{
            .target = std::make_unique<ir::ArrayLval>(ir::ArrayLval{.array = *aid, .indices = {}}),
            .width = arr.elem_width,
            .is_signed = arr.elem_signed,
            .four_state = arr.elem_four_state};
      }
    } else if (base_if->dyn_array.has_value() && !base_if->dyn_array->elem_scope_indices.empty()) {
      const size_t sample = base_if->dyn_array->elem_scope_indices[0];
      if (sample < scopes_.size() && scopes_[sample].FindDirectArray(mem.member).has_value()) {
        if (!base_if->modport.empty() && scopes_[sample].elab != nullptr) {
          if (auto mst = ValidateModportAccess(scopes_[sample].elab->module_name, base_if->modport,
                                               mem.member, true, loc);
              !mst.has_value()) {
            return std::unexpected(std::move(mst).error());
          }
        }
        auto obj_e = LowerExpr(*mem.base, sidx, fb, nullptr, current_pkg_ctx_);
        if (!obj_e.has_value()) {
          return std::unexpected(std::move(obj_e).error());
        }
        return ir::IrLvalue{
            .target = std::make_unique<ir::ObjFieldLval>(ir::ObjFieldLval{
                .obj_expr = std::move(*obj_e),
                .field_name = mem.member,
                .clocking_skew = 0u,
                .clocking_name = "$vif_arr"}),
            .width = 64u,
            .is_signed = false,
            .four_state = false,
            .hvl_kind = ir::HvlKind::kDynArray};
      }
    }
  }
  std::optional<ArrayId> vif_aid;
  if (const auto if_sidx = FindInterfaceScopeForExpr(*mem.base, sidx, fb);
      if_sidx.has_value() && *if_sidx < scopes_.size()) {
    vif_aid = scopes_[*if_sidx].FindDirectArray(mem.member);
  }
  if (!vif_aid.has_value()) {
    vif_aid = find_iface_arr_by_type(ResolveVifInterfaceType(*mem.base, sidx, fb));
  }
  if (vif_aid.has_value()) {
    if (auto mst = ValidateModportExprAccess(*mem.base, mem.member, true, sidx, fb, loc);
        !mst.has_value()) {
      return std::unexpected(std::move(mst).error());
    }
    auto obj_e = LowerExpr(*mem.base, sidx, fb, nullptr, current_pkg_ctx_);
    if (!obj_e.has_value()) {
      return std::unexpected(std::move(obj_e).error());
    }
    return ir::IrLvalue{
        .target = std::make_unique<ir::ObjFieldLval>(ir::ObjFieldLval{
            .obj_expr = std::move(*obj_e),
            .field_name = mem.member,
            .clocking_skew = 0u,
            .clocking_name = "$vif_arr"}),
        .width = 64u,
        .is_signed = false,
        .four_state = false,
        .hvl_kind = ir::HvlKind::kDynArray};
  }
  return std::nullopt;
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerIfaceMemberArrayIndexLval(
    const lang::MemberExpr& bmem, std::span<const lang::Expr* const> idxs,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, SourceLoc loc) {
  if (bmem.base == nullptr || idxs.empty()) {
    return std::nullopt;
  }
  auto find_iface_arr_by_type = [&](std::string_view iface_type) -> std::optional<ArrayId> {
    if (iface_type.empty()) {
      return std::nullopt;
    }
    for (const ScopeContext& sc : scopes_) {
      if (sc.elab != nullptr && sc.elab->is_interface &&
          StripIfaceTypeParams(sc.elab->module_name) == iface_type) {
        if (const auto aid = sc.FindDirectArray(bmem.member); aid.has_value()) {
          return aid;
        }
      }
    }
    return std::nullopt;
  };
  std::optional<ArrayId> static_aid;
  std::optional<ArrayId> dyn_sample_aid;
  std::string modport_name;
  size_t modport_scope = scopes_.size();
  if (const auto base_if = ResolveHierarchicalIfaceExpr(*bmem.base, sidx, fb, true, false);
      base_if.has_value()) {
    if (!base_if->oob_error.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, base_if->oob_error, loc));
    }
    modport_name = base_if->modport;
    if (base_if->scope_idx.has_value() && *base_if->scope_idx < scopes_.size()) {
      modport_scope = *base_if->scope_idx;
      static_aid = scopes_[*base_if->scope_idx].FindDirectArray(bmem.member);
    } else if (base_if->dyn_array.has_value() && !base_if->dyn_array->elem_scope_indices.empty()) {
      modport_scope = base_if->dyn_array->elem_scope_indices[0];
      if (modport_scope < scopes_.size()) {
        dyn_sample_aid = scopes_[modport_scope].FindDirectArray(bmem.member);
      }
    }
  }
  if (!static_aid.has_value() && !dyn_sample_aid.has_value()) {
    if (const auto if_sidx = FindInterfaceScopeForExpr(*bmem.base, sidx, fb);
        if_sidx.has_value() && *if_sidx < scopes_.size()) {
      dyn_sample_aid = scopes_[*if_sidx].FindDirectArray(bmem.member);
    }
    if (!dyn_sample_aid.has_value()) {
      dyn_sample_aid = find_iface_arr_by_type(ResolveVifInterfaceType(*bmem.base, sidx, fb));
    }
  }
  if (!static_aid.has_value() && !dyn_sample_aid.has_value()) {
    return std::nullopt;
  }
  if (!modport_name.empty() && modport_scope < scopes_.size() &&
      scopes_[modport_scope].elab != nullptr) {
    if (auto mst = ValidateModportAccess(scopes_[modport_scope].elab->module_name, modport_name,
                                         bmem.member, true, loc);
        !mst.has_value()) {
      return std::unexpected(std::move(mst).error());
    }
  }
  if (auto mst = ValidateModportExprAccess(*bmem.base, bmem.member, true, sidx, fb, loc);
      !mst.has_value()) {
    return std::unexpected(std::move(mst).error());
  }

  const ArrayId aid = static_aid.value_or(*dyn_sample_aid);
  const ir::SimArray& arr = design_.arrays[aid.Index()];
  const size_t nd = arr.dims.size();
  const size_t nh = std::min(idxs.size(), nd);
  const bool is_leaf = (nh == nd);
  const lang::ResolvedType* elem = FindArrayElemType(aid);
  ir::IrLvalue lv;

  if (static_aid.has_value()) {
    std::vector<ir::IrExprPtr> ir_idxs;
    ir_idxs.reserve(nh);
    for (size_t d = 0u; d < nh; ++d) {
      auto ke = LowerExpr(*idxs[d], sidx, fb, nullptr, current_pkg_ctx_);
      if (!ke.has_value()) {
        return std::unexpected(std::move(ke).error());
      }
      ir_idxs.push_back(std::move(*ke));
    }
    const ir::HvlKind elem_hk = is_leaf ? arr.hvl_elem_kind : ir::HvlKind::kNone;
    ClassId elem_cid = ClassId::Invalid();
    if (elem_hk == ir::HvlKind::kClassObject && elem != nullptr) {
      if (const auto cit = ResolveArrayElemClassId(aid, elem, sidx); cit.has_value()) {
        elem_cid = *cit;
      }
    }
    lv = ir::IrLvalue{
        .target = std::make_unique<ir::ArrayLval>(
            ir::ArrayLval{.array = *static_aid, .indices = std::move(ir_idxs)}),
        .width = arr.elem_width,
        .is_signed = arr.elem_signed,
        .four_state = arr.elem_four_state,
        .is_real = is_leaf && (arr.elem_is_real ||
                               (elem != nullptr && elem->kind == lang::BaseTypeKind::kReal)),
        .hvl_kind = elem_hk,
        .class_id = elem_cid};
  } else {
    auto obj_e = LowerExpr(*bmem.base, sidx, fb, nullptr, current_pkg_ctx_);
    if (!obj_e.has_value()) {
      return std::unexpected(std::move(obj_e).error());
    }
    ir::IrExprPtr cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(*obj_e),
                                       .field_name = bmem.member,
                                       .preponed_sample = false,
                                       .input_skew = 0u,
                                       .clocking_name = "$vif_arr"},
        .loc = loc});
    for (size_t d = 0u; d + 1u < nh; ++d) {
      auto ke = LowerExpr(*idxs[d], sidx, fb, nullptr, current_pkg_ctx_);
      if (!ke.has_value()) {
        return std::unexpected(std::move(ke).error());
      }
      cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                         .kind = ir::HvlKind::kFixedArrayRef,
                                         .key_expr = std::move(*ke)},
          .loc = loc});
    }
    auto last_ke = LowerExpr(*idxs[nh - 1u], sidx, fb, nullptr, current_pkg_ctx_);
    if (!last_ke.has_value()) {
      return std::unexpected(std::move(last_ke).error());
    }
    lv = ir::IrLvalue{
        .target = std::make_unique<ir::HvlIndexLval>(ir::HvlIndexLval{
            .handle_expr = std::move(cur),
            .kind = ir::HvlKind::kFixedArrayRef,
            .elem_is_real = is_leaf && arr.elem_is_real,
            .key_expr = std::move(*last_ke)}),
        .width = is_leaf ? arr.elem_width : 64u,
        .is_signed = is_leaf && arr.elem_signed,
        .four_state = is_leaf && arr.elem_four_state,
        .is_real = is_leaf && arr.elem_is_real,
        .hvl_kind = is_leaf ? arr.hvl_elem_kind : ir::HvlKind::kDynArray};
  }
  if (idxs.size() > nd) {
    if (auto st = ComposePackedIndexSelectsOntoLval(lv, elem, idxs.subspan(nd), sidx, fb,
                                                    current_pkg_ctx_, loc);
        !st.has_value()) {
      return std::unexpected(std::move(st).error());
    }
  }
  return lv;
}

Status Lowerer::PrepareStructContainerLazyInit(const lang::Expr& lhs_expr,
                                               StructContainerLazyGuard& guard,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc) {
  struct Level {
    const lang::Expr* base = nullptr;
    const lang::ResolvedStructField* lf = nullptr;
    StructFieldChain chain;
  };
  std::vector<Level> levels;
  const lang::Expr* cur = &lhs_expr;
  while (cur != nullptr) {
    if (const auto* sl = std::get_if<lang::SliceExpr>(&cur->node); sl != nullptr) {
      cur = sl->base.get();
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      cur = mem->base.get();
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      if (ix->base != nullptr) {
        if (auto ch = TryResolveStructMemberChain(*ix->base, sidx, fb);
            ch.has_value() && ch->leaf_field != nullptr) {
          const ir::HvlKind ck = StructFieldContainerHvlKind(*ch->leaf_field);
          if (ck == ir::HvlKind::kAssocArray || ck == ir::HvlKind::kQueue) {
            levels.push_back(
                Level{.base = ix->base.get(), .lf = ch->leaf_field, .chain = std::move(*ch)});
          }
        }
      }
      cur = ix->base.get();
    } else {
      break;
    }
  }
  if (levels.empty()) {
    return OkStatus();
  }
  std::ranges::reverse(levels);  // Outer-to-inner initialization order.

  auto mk_expr = [&](auto node) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(node), .loc = loc});
  };
  auto mk_stmt = [&](auto node) {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(node), .loc = loc});
  };
  auto is_string_ir = [&](const ir::IrExpr& e) -> bool {
    if (std::holds_alternative<ir::StringConstExpr>(e.node)) return true;
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&e.node);
        lr != nullptr && fb != nullptr && lr->slot < fb->slots->size()) {
      return (*fb->slots)[lr->slot].hvl_kind == ir::HvlKind::kString;
    }
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&e.node);
        sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design_.signals.size()) {
      return design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kString;
    }
    if (const auto* sl = std::get_if<ir::SliceIrExpr>(&e.node); sl != nullptr) {
      return sl->is_string || sl->hvl_kind == ir::HvlKind::kString;
    }
    if (const auto* ce = std::get_if<ir::FuncCallIrExpr>(&e.node);
        ce != nullptr && ce->subprogram_id < design_.subprograms.size()) {
      const ir::SimSubprogram& sub = design_.subprograms[ce->subprogram_id];
      return sub.return_slot < sub.locals.size() &&
             sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kString;
    }
    return false;
  };

  // Hoist every dynamic index expression inside any container base once (outer-to-inner) so
  // side-effecting indices like `arr[i++].aa["k"] = 1` execute exactly once.
  if (fb != nullptr) {
    const size_t eval_sidx = sidx.value_or(scopes_.size());
    std::vector<const lang::Expr*> base_idxs;
    for (const lang::Expr* walk = levels.back().base; walk != nullptr;) {
      if (const auto* ix = std::get_if<lang::IndexExpr>(&walk->node); ix != nullptr) {
        if (ix->index != nullptr && !EvalStaticI64(*ix->index, eval_sidx, fb).has_value() &&
            !std::holds_alternative<lang::StringLiteralExpr>(ix->index->node)) {
          base_idxs.push_back(ix->index.get());
        }
        walk = ix->base.get();
      } else if (const auto* mem = std::get_if<lang::MemberExpr>(&walk->node); mem != nullptr) {
        walk = mem->base.get();
      } else if (const auto* sl = std::get_if<lang::SliceExpr>(&walk->node); sl != nullptr) {
        walk = sl->base.get();
      } else {
        break;
      }
    }
    std::ranges::reverse(base_idxs);
    for (const lang::Expr* idx_e : base_idxs) {
      if (hoisted_expr_slots_.contains(idx_e)) continue;
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr idx_val, LowerExpr(*idx_e, sidx, fb, nullptr, pkg_ctx));
      const bool is_str = is_string_ir(*idx_val);
      const auto slot = static_cast<uint32_t>(fb->slots->size());
      fb->slots->push_back(ir::LocalSlotMeta{
          .name = fmt::format("__sc_idx_{}", slot),
          .width = 64u,
          .is_signed = !is_str,
          .four_state = !is_str,
          .hvl_kind = is_str ? ir::HvlKind::kString : ir::HvlKind::kNone,
          .init_val = Logic4::Zero(64u, !is_str),
      });
      ir::IrLvalue tmp_lv{
          .target = ir::LocalLval{.slot = slot,
                                  .width = 64u,
                                  .is_signed = !is_str,
                                  .four_state = !is_str},
          .width = 64u,
          .is_signed = !is_str,
          .four_state = !is_str,
          .hvl_kind = is_str ? ir::HvlKind::kString : ir::HvlKind::kNone,
      };
      guard.pre_stmts.push_back(mk_stmt(ir::AssignIrStmt{
          .non_blocking = false, .lhs = std::move(tmp_lv), .rhs = std::move(idx_val)}));
      hoisted_expr_slots_.emplace(idx_e, slot);
      guard.hoisted_keys.push_back(idx_e);
    }
  }

  for (const Level& lvl : levels) {
    const lang::ResolvedStructField& lf = *lvl.lf;
    const ir::HvlKind ck = StructFieldContainerHvlKind(lf);
    auto cond_read = LowerExpr(*lvl.base, sidx, fb, nullptr, pkg_ctx);
    if (!cond_read.has_value()) continue;
    auto init_lv = LowerLvalue(*lvl.base, sidx, fb, false);
    if (!init_lv.has_value()) continue;

    ir::CollectionLitIrExpr clit;
    clit.kind = ck;
    if (lf.unpacked_dims.size() > 1u) {
      const auto dk1 = lf.unpacked_dims[1].kind;
      clit.elem_width = 64u;
      clit.elem_signed = false;
      clit.elem_four_state = false;
      clit.elem_is_handle = true;
      clit.elem_kind = (dk1 == lang::RangeDim::Kind::kQueue)
                           ? ir::HvlKind::kQueue
                           : (dk1 == lang::RangeDim::Kind::kAssociative ? ir::HvlKind::kAssocArray
                                                                        : ir::HvlKind::kDynArray);
    } else if (!lf.sub_fields.empty()) {
      clit.elem_width = (lf.packed_elem_width > 0u) ? lf.packed_elem_width : 32u;
      clit.elem_signed = lf.is_signed;
      clit.elem_four_state = lf.four_state;
      CollectEmbeddedStructHandles(lf.sub_fields, 0u, clit.elem_handle_offsets,
                                   clit.elem_handle_kinds);
      CollectStructFieldSubHandleOffsets(*lvl.base, lvl.chain, sidx, fb, clit.elem_handle_offsets,
                                         clit.elem_handle_kinds);
    } else if (lf.is_string) {
      clit.elem_is_string = true;
      clit.elem_width = 64u;
      clit.elem_signed = false;
      clit.elem_four_state = false;
    } else {
      clit.elem_width = (lf.packed_elem_width > 0u) ? lf.packed_elem_width : 32u;
      clit.elem_signed = lf.is_signed;
      clit.elem_four_state = lf.four_state;
      const StructLeafHandleInfo lhi = ResolveStructChainLeafHandle(*lvl.base, lvl.chain, sidx, fb);
      if (IsScalarHandleHvlKind(lhi.hvl_kind)) {
        clit.elem_kind = lhi.hvl_kind;
        clit.elem_is_handle = IsGcTracedHvlKind(lhi.hvl_kind);
        clit.elem_width = 64u;
        clit.elem_signed = false;
        clit.elem_four_state = false;
      }
    }
    if (ck == ir::HvlKind::kAssocArray && !lf.unpacked_dims.empty() &&
        !lf.unpacked_dims[0].assoc_key_type.empty()) {
      lang::RangeDim rdim{.kind = lang::RangeDim::Kind::kAssociative,
                          .assoc_key_type = lf.unpacked_dims[0].assoc_key_type};
      if (const auto aki = TryResolveAssocKeyDim(rdim, sidx); aki.has_value()) {
        clit.key_is_string = aki->is_string;
        clit.key_width = aki->key_width;
        clit.key_signed = aki->key_signed;
      }
    }

    ir::IrExprPtr cond;
    if (fb != nullptr) {
      const auto hslot = static_cast<uint32_t>(fb->slots->size());
      fb->slots->push_back(ir::LocalSlotMeta{.name = fmt::format("__sc_hdl_{}", hslot),
                                             .width = 64u, .is_signed = false, .four_state = true,
                                             .init_val = Logic4::Zero(64u, false)});
      ir::IrLvalue hlv{
          .target = ir::LocalLval{.slot = hslot, .width = 64u, .is_signed = false, .four_state = true},
          .width = 64u, .is_signed = false, .four_state = true};
      guard.pre_stmts.push_back(mk_stmt(ir::AssignIrStmt{
          .non_blocking = false, .lhs = std::move(hlv), .rhs = std::move(*cond_read)}));
      auto read_h = [&]() {
        return mk_expr(ir::LocalReadExpr{.slot = hslot, .width = 64u, .is_signed = false, .four_state = true});
      };
      auto is_zero = mk_expr(ir::BinaryIrExpr{
          .op = ir::IrBinaryOp::kCaseEq, .lhs = read_h(),
          .rhs = mk_expr(ir::ConstExpr{.value = Logic4::Zero(64u, false)})});
      auto red_x = mk_expr(ir::UnaryIrExpr{.op = ir::IrUnaryOp::kRedXor, .operand = read_h()});
      auto is_x = mk_expr(ir::BinaryIrExpr{
          .op = ir::IrBinaryOp::kCaseEq, .lhs = std::move(red_x),
          .rhs = mk_expr(ir::ConstExpr{.value = Logic4::AllX(1u, false)})});
      cond = mk_expr(ir::BinaryIrExpr{
          .op = ir::IrBinaryOp::kLogOr, .lhs = std::move(is_zero), .rhs = std::move(is_x)});
    } else {
      cond = mk_expr(ir::BinaryIrExpr{
          .op = ir::IrBinaryOp::kCaseEq, .lhs = std::move(*cond_read),
          .rhs = mk_expr(ir::ConstExpr{.value = Logic4::Zero(64u, false)})});
    }
    auto init_assign = mk_stmt(ir::AssignIrStmt{
        .non_blocking = false, .lhs = std::move(*init_lv),
        .rhs = mk_expr(std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)))});
    guard.pre_stmts.push_back(mk_stmt(ir::IfIrStmt{.cond = std::move(cond),
                                                   .then_branch = std::move(init_assign)}));
  }
  return OkStatus();
}

ir::IrStmtPtr Lowerer::WrapStructContainerLazyInit(std::vector<ir::IrStmtPtr> pre_stmts,
                                                   ir::AssignIrStmt asgn, SourceLoc loc) const {
  auto main_stmt = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(asgn), .loc = loc});
  if (pre_stmts.empty()) return main_stmt;
  ir::BlockIrStmt blk;
  blk.stmts = std::move(pre_stmts);
  blk.stmts.push_back(std::move(main_stmt));
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(blk), .loc = loc});
}

}  // namespace svpp::frontend::detail
