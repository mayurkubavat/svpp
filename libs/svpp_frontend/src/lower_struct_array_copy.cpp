/**
 * @file lower_struct_array_copy.cpp
 * @brief Clocking-driven input-wire bidirectional `inout_aliases` port collapse and whole-array
 *        struct-field copy lowering (`s.a = a`, `a = s.a`, `s1.a = s2.a`).
 */
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

constexpr size_t kMaxWholeArrayCopyElems = 65536u;

bool HasFixedStructUnpackedDims(const lang::ResolvedStructField& lf, size_t start_dim,
                                uint64_t& out_total) noexcept {
  if (lf.packed_elem_width == 0u || start_dim >= lf.unpacked_dims.size()) {
    return false;
  }
  uint64_t total = 1u;
  for (size_t d = start_dim; d < lf.unpacked_dims.size(); ++d) {
    const auto& ud = lf.unpacked_dims[d];
    if ((ud.kind != lang::RangeDim::Kind::kRange && ud.kind != lang::RangeDim::Kind::kSize) ||
        ud.count == 0u || total > kMaxWholeArrayCopyElems / ud.count) {
      return false;
    }
    total *= ud.count;
  }
  out_total = total;
  return true;
}

struct UnpackedSourceDim {
  ir::HvlKind kind = ir::HvlKind::kDynArray;
  int64_t left = 0;
  int64_t right = 0;
  uint32_t count = 0u;
};

}  // namespace

bool Lowerer::TryBindClockingDrivenInputWire(
    size_t ctx_idx, size_t parent_ctx_idx, const lang::ElaboratedInstance& inst,
    const lang::ElaboratedSignal& port, NetKind eff_net_kind,
    const std::unordered_map<std::string, PortConnEntry>& port_conn_map) {
  const bool allow_iface_input_var =
      vcs_compat_ops_ && inst.is_interface && eff_net_kind == NetKind::kVar;
  if (port.port_dir != lang::PortDir::kInput ||
      (eff_net_kind == NetKind::kVar && !allow_iface_input_var) || inst.is_checker ||
      port.is_untyped || (inst.decl != nullptr && inst.decl->is_primitive)) {
    return false;
  }
  if (!port.unpacked_dims.empty() || !port.type.unpacked_dims.empty() ||
      port.type.kind == lang::BaseTypeKind::kReal ||
      ClassifyHvlKind(port.type, port.unpacked_dims, ctx_idx) != ir::HvlKind::kNone) {
    return false;
  }
  if (!port.type.drive_strength.Empty() || HasPortDelayToken(port.loc)) {
    return false;
  }
  const auto dit = port_collapse_.clocking_driven_inst_signals.find(&inst);
  const bool driven = ClockingDrivesName(inst, port.name) ||
                      (dit != port_collapse_.clocking_driven_inst_signals.end() &&
                       dit->second.contains(port.name));
  if (!driven) {
    return false;
  }
  const auto cit = port_conn_map.find(port.name);
  if (cit == port_conn_map.end()) {
    return false;
  }
  if (cit->second.expr == nullptr && (inst.is_bind || vcs_compat_ops_) &&
      cit->second.from_wildcard && !ParentHasWildcardPortMatch(parent_ctx_idx, port.name)) {
    return false;
  }
  std::string parent_name;
  if (cit->second.expr == nullptr) {
    parent_name = port.name;
  } else if (const auto* pid = std::get_if<lang::IdentExpr>(&cit->second.expr->node);
             pid != nullptr && pid->package_scope.empty() && pid->scope_chain.empty()) {
    parent_name = pid->name;
  }
  std::vector<InoutSlice> slices;
  const uint32_t expected_w =
      (inst.array_elem_index.has_value() && inst.array_total_elems > 1u)
          ? (port.type.width * inst.array_total_elems)
          : port.type.width;
  bool non_lvalue = false;
  if (cit->second.expr == nullptr) {
    const ScopeContext& pctx = scopes_[parent_ctx_idx];
    if (!pctx.inout_aliases.contains(port.name) &&
        !LookupScopeSignal(parent_ctx_idx, port.name).has_value()) {
      return false;
    }
    if (!ResolveParentInoutByName(parent_ctx_idx, port.name, 0u, expected_w, port.loc, slices)
             .has_value()) {
      return false;
    }
  } else {
    if (!ResolveParentInoutExpr(parent_ctx_idx, *cit->second.expr, 0u, expected_w, slices,
                                &non_lvalue)
             .has_value() ||
        non_lvalue) {
      return false;
    }
  }
  if (slices.empty()) {
    return false;
  }
  if (!SliceInoutForInstanceArray(parent_ctx_idx, inst, port.type.width, slices).has_value()) {
    return false;
  }
  uint32_t total_w = 0u;
  for (const InoutSlice& sl : slices) {
    if (!sl.phys_sig.IsValid() || sl.phys_sig.Index() >= design_.signals.size()) {
      return false;
    }
    const ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
    if (psig.net_kind == NetKind::kVar) {
      const bool single_whole_sig = slices.size() == 1u && sl.phys_lsb == 0u &&
                                    sl.child_lsb == 0u && sl.width == psig.width &&
                                    sl.width == port.type.width;
      if (!vcs_compat_ops_ || !single_whole_sig ||
          !IsProvablyUndrivenParentVar(parent_ctx_idx, parent_name, sl.phys_sig)) {
        return false;
      }
    }
    total_w += sl.width;
  }
  if (total_w != port.type.width) {
    return false;
  }
  if (eff_net_kind != NetKind::kVar) {
    for (const InoutSlice& sl : slices) {
      ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
      const NetKind merged = MergeNetKind(psig.net_kind, eff_net_kind);
      psig.net_kind = merged;
      const NetId nid = EnsureBackingNet(sl.phys_sig);
      design_.nets[nid.Index()].kind = merged;
    }
  }
  if (slices.size() == 1u && slices[0].phys_lsb == 0u && slices[0].child_lsb == 0u &&
      slices[0].width == design_.signals[slices[0].phys_sig.Index()].width) {
    EmitSignalAlias(ctx_idx, port.name, slices[0].phys_sig, eff_net_kind, /*is_port=*/true,
                    /*is_input_port=*/true, /*is_inout=*/true);
  }
  scopes_[ctx_idx].inout_aliases.emplace(port.name, std::move(slices));
  scopes_[ctx_idx].signal_types.emplace(port.name,
                                        InternScopeType(port.type, /*is_borrowed=*/true));
  return true;
}

std::optional<Result<ir::BlockIrStmt>> Lowerer::TryLowerArrayFromStructFieldAssign(
    const ir::ArrayLval& dst_arr, const lang::Expr& rhs_expr, bool non_blocking,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  if (!dst_arr.array.IsValid() || dst_arr.array.Index() >= design_.arrays.size() ||
      dst_arr.slice.has_value()) {
    return std::nullopt;
  }
  const ir::SimArray& arr = design_.arrays[dst_arr.array.Index()];
  if (dst_arr.indices.size() >= arr.dims.size()) {
    return std::nullopt;
  }
  const size_t dst_rem_dims = arr.dims.size() - dst_arr.indices.size();

  std::vector<const lang::Expr*> rhs_prefix;
  const lang::Expr* rhs_base = &rhs_expr;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&rhs_base->node)) {
    rhs_prefix.push_back(ix->index.get());
    rhs_base = ix->base.get();
  }
  std::ranges::reverse(rhs_prefix);

  auto chain = TryResolveStructMemberChain(*rhs_base, sidx, fb);
  if (!chain.has_value() || chain->leaf_field == nullptr) {
    return std::nullopt;
  }
  const lang::ResolvedStructField& lf = *chain->leaf_field;
  if (lf.unpacked_dims.size() <= rhs_prefix.size() ||
      (lf.unpacked_dims.size() - rhs_prefix.size()) != dst_rem_dims) {
    return std::nullopt;
  }
  uint64_t total_elems = 0u;
  if (!HasFixedStructUnpackedDims(lf, rhs_prefix.size(), total_elems)) {
    return std::nullopt;
  }
  for (size_t d = 0u; d < dst_rem_dims; ++d) {
    if (arr.dims[dst_arr.indices.size() + d].count != lf.unpacked_dims[rhs_prefix.size() + d].count) {
      return std::nullopt;
    }
  }
  // If any destination prefix index is dynamic (`mat[i] = s.a`), defer to `LowerAssignRhsExpr`
  // which emits a `CollectionLitIrExpr` handled at runtime by `WriteContainerToSimArray`.
  for (const ir::IrExprPtr& pi : dst_arr.indices) {
    if (pi == nullptr || !std::holds_alternative<ir::ConstExpr>(pi->node)) {
      return std::nullopt;
    }
  }

  // Lower the source slice of the struct field (`s.a` or `s.m[i]`) once per element, reusing any
  // prefix indices on `dst_arr` cleanly.
  const bool elem_is_real = lf.is_real;
  const bool elem_is_str = lf.is_string;
  const uint32_t elem_w = lf.packed_elem_width;
  ir::BlockIrStmt blk;
  blk.stmts.reserve(static_cast<size_t>(total_elems));

  std::vector<uint32_t> coords(dst_rem_dims, 0u);
  auto emit_rec = [&](auto&& self, size_t d, uint32_t lin) -> Status {
    if (d == dst_rem_dims) {
      StructFieldChain ccopy{
          .root_expr = chain->root_expr,
          .lsb_offset = chain->lsb_offset,
          .width = chain->width,
          .is_signed = chain->is_signed,
          .four_state = chain->four_state,
          .static_oob = chain->static_oob,
          .index_hops = chain->index_hops,
          .leaf_field = chain->leaf_field,
      };
      if (!rhs_prefix.empty()) {
        StructArrayIndexHop phop{.field = &lf, .indices = rhs_prefix};
        ccopy.index_hops.push_back(std::move(phop));
      }
      ccopy.lsb_offset += lin * elem_w;
      ccopy.width = elem_w;
      ccopy.is_signed = lf.is_signed;
      ccopy.four_state = lf.four_state;
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr elem_val,
                            LowerStructMemberChainRead(std::move(ccopy), sidx, fb, pkg_ctx, loc));
      if (elem_is_real) {
        if (auto* sl = std::get_if<ir::SliceIrExpr>(&elem_val->node)) {
          sl->is_real = true;
        }
      } else if (elem_is_str) {
        if (auto* sl = std::get_if<ir::SliceIrExpr>(&elem_val->node)) {
          sl->is_string = true;
          sl->hvl_kind = ir::HvlKind::kString;
        }
      }

      ir::ArrayLval alv;
      alv.array = dst_arr.array;
      alv.indices.reserve(arr.dims.size());
      for (const ir::IrExprPtr& pi : dst_arr.indices) {
        // Re-evaluate via const only when empty; for partial prefix indices lower from AST below.
        if (const auto* ce = std::get_if<ir::ConstExpr>(&pi->node); ce != nullptr) {
          alv.indices.push_back(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = ce->value}, .loc = loc}));
        } else {
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             "dynamic prefix index in whole-array struct copy", loc));
        }
      }
      for (size_t k = 0u; k < dst_rem_dims; ++k) {
        const ir::ArrayDimInfo& dim = arr.dims[dst_arr.indices.size() + k];
        const bool asc = (dim.left <= dim.right);
        const int64_t sv_idx =
            asc ? (dim.left + static_cast<int64_t>(coords[k]))
                : (dim.left - static_cast<int64_t>(coords[k]));
        alv.indices.push_back(MakeConstI64(sv_idx, loc));
      }
      ir::IrLvalue elem_lv{
          .target = std::make_unique<ir::ArrayLval>(std::move(alv)),
          .width = arr.elem_width,
          .is_signed = arr.elem_signed,
          .four_state = arr.elem_four_state,
          .is_real = arr.elem_is_real,
          .hvl_kind = arr.hvl_elem_kind};
      blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::AssignIrStmt{.non_blocking = non_blocking,
                                   .lhs = std::move(elem_lv),
                                   .rhs = std::move(elem_val)},
          .loc = loc}));
      return OkStatus();
    }
    const uint32_t cnt = arr.dims[dst_arr.indices.size() + d].count;
    for (uint32_t c = 0u; c < cnt; ++c) {
      coords[d] = c;
      SVPP_RETURN_IF_ERROR(self(self, d + 1u, lin * cnt + c));
    }
    return OkStatus();
  };
  if (auto st = emit_rec(emit_rec, 0u, 0u); !st.has_value()) {
    return std::unexpected(std::move(st).error());
  }
  return blk;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerStructFieldFromArrayAssign(
    const lang::Expr& lhs_expr, const lang::Expr& rhs_expr, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  std::vector<const lang::Expr*> lhs_prefix;
  const lang::Expr* lhs_base = &lhs_expr;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&lhs_base->node)) {
    lhs_prefix.push_back(ix->index.get());
    lhs_base = ix->base.get();
  }
  std::ranges::reverse(lhs_prefix);

  const auto lhs_chain = TryResolveStructMemberChain(*lhs_base, sidx, fb);
  if (!lhs_chain.has_value() || lhs_chain->leaf_field == nullptr) {
    return std::nullopt;
  }
  const lang::ResolvedStructField& lf = *lhs_chain->leaf_field;
  uint64_t dst_total = 0u;
  if (!HasFixedStructUnpackedDims(lf, lhs_prefix.size(), dst_total)) {
    return std::nullopt;
  }
  const size_t rem_dims = lf.unpacked_dims.size() - lhs_prefix.size();

  auto coerce_elem = [&](ir::IrExprPtr elem) -> ir::IrExprPtr {
    if (lf.is_real) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::CastIrExpr{.to_real = true, .operand = std::move(elem)}, .loc = loc});
    }
    if (lf.is_string) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::CastIrExpr{
              .target_width = 64u, .to_string_id = true, .operand = std::move(elem)},
          .loc = loc});
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::CastIrExpr{.target_width = lf.packed_elem_width,
                               .target_signed = lf.is_signed,
                               .operand = std::move(elem)},
        .loc = loc});
  };

  // Case 1: RHS is another struct's fixed unpacked-array field (`s1.a = s2.a` / `s1.m[i] = s2.m[j]`).
  std::vector<const lang::Expr*> rhs_prefix;
  const lang::Expr* rhs_base = &rhs_expr;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&rhs_base->node)) {
    rhs_prefix.push_back(ix->index.get());
    rhs_base = ix->base.get();
  }
  std::ranges::reverse(rhs_prefix);
  if (auto rhs_chain = TryResolveStructMemberChain(*rhs_base, sidx, fb);
      rhs_chain.has_value() && rhs_chain->leaf_field != nullptr) {
    const lang::ResolvedStructField& rlf = *rhs_chain->leaf_field;
    uint64_t src_total = 0u;
    bool dims_match = HasFixedStructUnpackedDims(rlf, rhs_prefix.size(), src_total) &&
                      (rlf.unpacked_dims.size() - rhs_prefix.size()) == rem_dims;
    for (size_t d = 0u; dims_match && d < rem_dims; ++d) {
      if (rlf.unpacked_dims[rhs_prefix.size() + d].count !=
          lf.unpacked_dims[lhs_prefix.size() + d].count) {
        dims_match = false;
      }
    }
    if (dims_match) {
      if (rlf.packed_elem_width == lf.packed_elem_width && rlf.is_real == lf.is_real &&
          rlf.is_string == lf.is_string) {
        return std::nullopt;  // Direct packed slice copy already preserves identical layout.
      }
      ir::ConcatIrExpr cat;
      cat.parts.reserve(static_cast<size_t>(dst_total));
      for (uint64_t lin = dst_total; lin-- > 0u;) {
        StructFieldChain rcopy{
            .root_expr = rhs_chain->root_expr,
            .lsb_offset = rhs_chain->lsb_offset + static_cast<uint32_t>(lin * rlf.packed_elem_width),
            .width = rlf.packed_elem_width,
            .is_signed = rlf.is_signed,
            .four_state = rlf.four_state,
            .static_oob = rhs_chain->static_oob,
            .index_hops = rhs_chain->index_hops,
            .leaf_field = rhs_chain->leaf_field,
        };
        if (!rhs_prefix.empty()) {
          rcopy.index_hops.push_back(StructArrayIndexHop{.field = &rlf, .indices = rhs_prefix});
        }
        auto ev = LowerStructMemberChainRead(std::move(rcopy), sidx, fb, pkg_ctx, loc);
        if (!ev.has_value()) {
          return std::unexpected(std::move(ev).error());
        }
        cat.parts.push_back(coerce_elem(std::move(*ev)));
      }
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
    }
  }

  // Case 2: RHS is a module/package/XMR `SimArray` (`s.a = arr`, `s.m = mat`, `s.a = mat[i]`).
  std::optional<ArrayId> src_aid;
  if (const auto* bid = std::get_if<lang::IdentExpr>(&rhs_base->node); bid != nullptr) {
    if (sidx.has_value() && bid->package_scope.empty() && bid->scope_chain.empty()) {
      src_aid = LookupFrameArray(*sidx, bid->name, fb);
    }
    if (!src_aid.has_value() && !HasInnerNonPackageBinding(*bid, sidx, fb)) {
      src_aid = LookupPackageArray(*bid, sidx, fb);
    }
  } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&rhs_base->node); bmem != nullptr) {
    if (auto xmr = TryLowerHierarchicalXmrExpr(*bmem, sidx, fb, rhs_base->loc); xmr.has_value()) {
      if (!xmr->has_value()) {
        return std::unexpected(std::move(*xmr).error());
      }
      if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&(**xmr)->node);
          ar != nullptr && ar->indices.empty() && ar->array.IsValid() &&
          ar->array.Index() < design_.arrays.size()) {
        src_aid = ar->array;
      }
    }
  }
  if (src_aid.has_value()) {
    const ir::SimArray& sarr = design_.arrays[src_aid->Index()];
    if (sarr.dims.size() > rhs_prefix.size() && (sarr.dims.size() - rhs_prefix.size()) == rem_dims) {
      bool match = true;
      for (size_t d = 0u; d < rem_dims; ++d) {
        if (sarr.dims[rhs_prefix.size() + d].count != lf.unpacked_dims[lhs_prefix.size() + d].count) {
          match = false;
          break;
        }
      }
      if (match) {
        // Place norm 0 at LSB (last concat part) and norm count-1 at MSB (first concat part).
        ir::ConcatIrExpr cat;
        cat.parts.reserve(static_cast<size_t>(dst_total));
        std::vector<uint32_t> coords(rem_dims, 0u);
        auto emit_arr = [&](auto&& self, size_t d) -> Status {
          if (d == rem_dims) {
            std::vector<ir::IrExprPtr> ir_idxs;
            ir_idxs.reserve(sarr.dims.size());
            for (const lang::Expr* pe : rhs_prefix) {
              SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr pie,
                                    LowerExpr(*pe, sidx, fb, nullptr, pkg_ctx));
              ir_idxs.push_back(std::move(pie));
            }
            for (size_t k = 0u; k < rem_dims; ++k) {
              const ir::ArrayDimInfo& dim = sarr.dims[rhs_prefix.size() + k];
              const bool asc = (dim.left <= dim.right);
              const int64_t sv_idx = asc ? (dim.left + static_cast<int64_t>(coords[k]))
                                         : (dim.left - static_cast<int64_t>(coords[k]));
              ir_idxs.push_back(MakeConstI64(sv_idx, loc));
            }
            auto elem_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ArrayReadExpr{.array = *src_aid, .indices = std::move(ir_idxs)},
                .loc = loc});
            cat.parts.push_back(coerce_elem(std::move(elem_e)));
            return OkStatus();
          }
          const uint32_t cnt = sarr.dims[rhs_prefix.size() + d].count;
          for (uint32_t c = cnt; c-- > 0u;) {
            coords[d] = c;
            SVPP_RETURN_IF_ERROR(self(self, d + 1u));
          }
          return OkStatus();
        };
        if (auto st = emit_arr(emit_arr, 0u); !st.has_value()) {
          return std::unexpected(std::move(st).error());
        }
        return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
      }
    }
  }

  // Case 3: RHS is an HVL fixed/dynamic/queue array (e.g., automatic local `int a[4]`,
  // `int m[2][3]`, class field `obj.a`, dynamic array `da`, queue `q`).
  std::vector<UnpackedSourceDim> src_dims;
  bool src_elem_real = false;
  auto fill_from_cfds = [&](std::span<const ir::ClassFieldDim> cfds, ir::HvlKind outer_hk,
                            uint32_t fsz, int64_t flo, bool fdesc, bool ereal) {
    src_elem_real = ereal;
    if (!cfds.empty()) {
      for (const ir::ClassFieldDim& cfd : cfds) {
        if (cfd.fixed_size > 0u) {
          const int64_t left = cfd.fixed_descending
                                   ? (cfd.fixed_lo + static_cast<int64_t>(cfd.fixed_size) - 1)
                                   : cfd.fixed_lo;
          const int64_t right = cfd.fixed_descending
                                    ? cfd.fixed_lo
                                    : (cfd.fixed_lo + static_cast<int64_t>(cfd.fixed_size) - 1);
          src_dims.push_back(UnpackedSourceDim{
              .kind = cfd.kind, .left = left, .right = right, .count = cfd.fixed_size});
        } else {
          src_dims.push_back(UnpackedSourceDim{.kind = cfd.kind, .left = 0, .right = 0, .count = 0});
        }
      }
      return;
    }
    if (outer_hk == ir::HvlKind::kDynArray || outer_hk == ir::HvlKind::kQueue ||
        outer_hk == ir::HvlKind::kFixedArrayRef) {
      if (fsz > 0u) {
        const int64_t left = fdesc ? (flo + static_cast<int64_t>(fsz) - 1) : flo;
        const int64_t right = fdesc ? flo : (flo + static_cast<int64_t>(fsz) - 1);
        src_dims.push_back(
            UnpackedSourceDim{.kind = outer_hk, .left = left, .right = right, .count = fsz});
      } else {
        src_dims.push_back(UnpackedSourceDim{.kind = outer_hk, .left = 0, .right = 0, .count = 0});
      }
    }
  };

  if (const auto* bid = std::get_if<lang::IdentExpr>(&rhs_base->node);
      bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(bid->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        fill_from_cfds(lm.unpacked_dims, lm.hvl_kind, lm.fixed_array_size, lm.fixed_array_lo,
                       lm.fixed_array_descending, lm.hvl_elem_is_real);
      } else if (const auto stit = fb->static_signals.find(bid->name);
                 stit != fb->static_signals.end()) {
        const ir::SimSignal& sg = design_.signals[stit->second.Index()];
        const auto uit = design_.signal_unpacked_dims.find(sg.id.raw);
        fill_from_cfds(uit != design_.signal_unpacked_dims.end()
                           ? std::span<const ir::ClassFieldDim>(uit->second)
                           : std::span<const ir::ClassFieldDim>{},
                       sg.hvl_kind, sg.fixed_array_size, sg.fixed_array_lo,
                       sg.fixed_array_descending, sg.hvl_elem_is_real);
      }
    }
    if (src_dims.empty() && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(bid->name); fit != cdef.field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        fill_from_cfds(fm.unpacked_dims, fm.is_array ? ir::HvlKind::kDynArray : fm.hvl_kind,
                       fm.fixed_array_size, fm.fixed_array_lo, fm.fixed_array_descending,
                       fm.hvl_elem_is_real);
      }
    }
    if (src_dims.empty() && sidx.has_value()) {
      if (const auto sid = LookupScopeSignal(*sidx, bid->name); sid.has_value()) {
        const ir::SimSignal& sg = design_.signals[sid->Index()];
        const auto uit = design_.signal_unpacked_dims.find(sg.id.raw);
        fill_from_cfds(uit != design_.signal_unpacked_dims.end()
                           ? std::span<const ir::ClassFieldDim>(uit->second)
                           : std::span<const ir::ClassFieldDim>{},
                       sg.hvl_kind, sg.fixed_array_size, sg.fixed_array_lo,
                       sg.fixed_array_descending, sg.hvl_elem_is_real);
      }
    }
  } else if (const auto* bmem = std::get_if<lang::MemberExpr>(&rhs_base->node);
             bmem != nullptr && bmem->base != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*bmem->base, sidx, fb); cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(bmem->member); fit != cdef->field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
        fill_from_cfds(fm.unpacked_dims, fm.is_array ? ir::HvlKind::kDynArray : fm.hvl_kind,
                       fm.fixed_array_size, fm.fixed_array_lo, fm.fixed_array_descending,
                       fm.hvl_elem_is_real);
      }
    }
  }

  if (src_dims.size() <= rhs_prefix.size() || (src_dims.size() - rhs_prefix.size()) != rem_dims) {
    return std::nullopt;
  }
  for (size_t d = 0u; d < rem_dims; ++d) {
    const auto& sd = src_dims[rhs_prefix.size() + d];
    if (sd.kind != ir::HvlKind::kDynArray && sd.kind != ir::HvlKind::kQueue &&
        sd.kind != ir::HvlKind::kFixedArrayRef) {
      return std::nullopt;
    }
    if (sd.count > 0u && sd.count != lf.unpacked_dims[lhs_prefix.size() + d].count) {
      return std::nullopt;
    }
  }

  ir::ConcatIrExpr cat;
  cat.parts.reserve(static_cast<size_t>(dst_total));
  std::vector<uint32_t> coords(rem_dims, 0u);
  auto emit_hvl = [&](auto&& self, size_t d) -> Status {
    if (d == rem_dims) {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur, LowerExpr(rhs_expr, sidx, fb, nullptr, pkg_ctx));
      for (size_t k = 0u; k < rem_dims; ++k) {
        const UnpackedSourceDim& sd = src_dims[rhs_prefix.size() + k];
        const bool asc = (sd.count == 0u) || (sd.left <= sd.right);
        const int64_t sv_idx =
            (sd.count == 0u)
                ? static_cast<int64_t>(coords[k])
                : (asc ? (sd.left + static_cast<int64_t>(coords[k]))
                       : (sd.left - static_cast<int64_t>(coords[k])));
        const bool is_leaf = (k + 1u == rem_dims);
        const ir::HvlKind next_hk =
            is_leaf ? (lf.is_string ? ir::HvlKind::kString : ir::HvlKind::kNone)
                    : src_dims[rhs_prefix.size() + k + 1u].kind;
        cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                           .kind = sd.kind,
                                           .elem_kind = next_hk,
                                           .elem_is_real = is_leaf && src_elem_real,
                                           .key_expr = MakeConstI64(sv_idx, loc)},
            .loc = loc});
      }
      cat.parts.push_back(coerce_elem(std::move(cur)));
      return OkStatus();
    }
    const uint32_t cnt = lf.unpacked_dims[lhs_prefix.size() + d].count;
    for (uint32_t c = cnt; c-- > 0u;) {
      coords[d] = c;
      SVPP_RETURN_IF_ERROR(self(self, d + 1u));
    }
    return OkStatus();
  };
  if (auto st = emit_hvl(emit_hvl, 0u); !st.has_value()) {
    return std::unexpected(std::move(st).error());
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerHvlFromStructFieldAssign(
    const lang::Expr& lhs_expr, const ir::IrLvalue& lhs, const lang::Expr& rhs_expr,
    std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  const auto* partial_arr = ir::GetBoxedIf<ir::ArrayLval>(lhs.target);
  const bool is_partial_arr =
      partial_arr != nullptr && !partial_arr->slice.has_value() && partial_arr->array.IsValid() &&
      partial_arr->array.Index() < design_.arrays.size() &&
      partial_arr->indices.size() < design_.arrays[partial_arr->array.Index()].dims.size();
  if (!is_partial_arr && lhs.hvl_kind != ir::HvlKind::kDynArray &&
      lhs.hvl_kind != ir::HvlKind::kQueue) {
    return std::nullopt;
  }
  std::vector<const lang::Expr*> rhs_prefix;
  const lang::Expr* rhs_base = &rhs_expr;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&rhs_base->node)) {
    rhs_prefix.push_back(ix->index.get());
    rhs_base = ix->base.get();
  }
  std::ranges::reverse(rhs_prefix);
  auto chain = TryResolveStructMemberChain(*rhs_base, sidx, fb);
  if (!chain.has_value() || chain->leaf_field == nullptr) {
    return std::nullopt;
  }
  const lang::ResolvedStructField& lf = *chain->leaf_field;
  uint64_t total_elems = 0u;
  if (!HasFixedStructUnpackedDims(lf, rhs_prefix.size(), total_elems)) {
    return std::nullopt;
  }
  const size_t nd = lf.unpacked_dims.size();
  const size_t rem_dims = nd - rhs_prefix.size();
  if (is_partial_arr) {
    const ir::SimArray& arr = design_.arrays[partial_arr->array.Index()];
    if ((arr.dims.size() - partial_arr->indices.size()) != rem_dims) {
      return std::nullopt;
    }
    for (size_t d = 0u; d < rem_dims; ++d) {
      if (arr.dims[partial_arr->indices.size() + d].count !=
          lf.unpacked_dims[rhs_prefix.size() + d].count) {
        return std::nullopt;
      }
    }
  }

  // Collect destination dim kinds (`kQueue` vs `kDynArray`) so inner queue dims are preserved.
  std::vector<ir::HvlKind> dst_dim_kinds;
  if (!is_partial_arr) {
    std::span<const ir::ClassFieldDim> lhs_udims;
    size_t lhs_idx_depth = 0u;
    const lang::Expr* lb = &lhs_expr;
    while (const auto* lix = std::get_if<lang::IndexExpr>(&lb->node)) {
      ++lhs_idx_depth;
      lb = lix->base.get();
    }
    if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
        ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
      lhs_udims = (*fb->slots)[ll->slot].unpacked_dims;
    } else if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
      if (const auto uit = design_.signal_unpacked_dims.find(sl->signal.raw);
          uit != design_.signal_unpacked_dims.end()) {
        lhs_udims = uit->second;
      }
    } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lhs.target);
               ofl != nullptr && ofl->obj_expr != nullptr) {
      if (const auto* mem = std::get_if<lang::MemberExpr>(&lb->node);
          mem != nullptr && mem->base != nullptr) {
        if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
            cdef != nullptr) {
          if (const auto fit = cdef->field_index.find(mem->member);
              fit != cdef->field_index.end()) {
            lhs_udims = cdef->fields[fit->second].unpacked_dims;
          }
        }
      }
    }
    for (size_t d = lhs_idx_depth; d < lhs_udims.size(); ++d) {
      dst_dim_kinds.push_back(lhs_udims[d].kind);
    }
  }
  auto dim_kind_at = [&](size_t rel_d) -> ir::HvlKind {
    if (is_partial_arr) return ir::HvlKind::kDynArray;
    if (rel_d < dst_dim_kinds.size() &&
        (dst_dim_kinds[rel_d] == ir::HvlKind::kQueue ||
         dst_dim_kinds[rel_d] == ir::HvlKind::kDynArray)) {
      return dst_dim_kinds[rel_d];
    }
    return (rel_d == 0u) ? lhs.hvl_kind : ir::HvlKind::kDynArray;
  };

  // Precompute leaf GC metadata (`elem_kind`, `elem_is_handle`, embedded struct handle offsets).
  ir::HvlKind leaf_hk = ir::HvlKind::kNone;
  bool leaf_is_handle = false;
  std::vector<uint32_t> leaf_emb_offs;
  std::vector<ir::HvlKind> leaf_emb_kinds;
  if (!lf.sub_fields.empty()) {
    CollectEmbeddedStructHandles(lf.sub_fields, 0u, leaf_emb_offs, leaf_emb_kinds);
    CollectStructFieldSubHandleOffsets(*rhs_base, *chain, sidx, fb, leaf_emb_offs, leaf_emb_kinds);
  } else if (!lf.is_string && !lf.is_real) {
    const StructLeafHandleInfo lhi = ResolveStructChainLeafHandle(*rhs_base, *chain, sidx, fb);
    if (IsScalarHandleHvlKind(lhi.hvl_kind)) {
      leaf_hk = lhi.hvl_kind;
      leaf_is_handle = IsGcTracedHvlKind(lhi.hvl_kind);
    }
  }
  const uint32_t elem_w = lf.packed_elem_width;

  auto build_dim = [&](auto&& self, size_t d, uint32_t lin_base) -> Result<ir::IrExprPtr> {
    const size_t rel_d = d - rhs_prefix.size();
    const uint32_t cnt = lf.unpacked_dims[d].count;
    const bool is_leaf = (d + 1u == nd);
    ir::CollectionLitIrExpr clit;
    clit.kind = dim_kind_at(rel_d);
    if (is_leaf) {
      const bool scalar_h = IsScalarHandleHvlKind(leaf_hk);
      clit.elem_width = (lf.is_string || scalar_h) ? 64u : elem_w;
      clit.elem_signed = !lf.is_string && !lf.is_real && !scalar_h && lf.is_signed;
      clit.elem_four_state = !lf.is_string && !lf.is_real && !scalar_h && lf.four_state;
      clit.elem_is_string = lf.is_string;
      clit.elem_is_handle = leaf_is_handle;
      clit.elem_kind = leaf_hk;
      clit.elem_handle_offsets = leaf_emb_offs;
      clit.elem_handle_kinds = leaf_emb_kinds;
    } else {
      clit.elem_width = 64u;
      clit.elem_signed = false;
      clit.elem_four_state = false;
      clit.elem_is_handle = true;
      clit.elem_kind = dim_kind_at(rel_d + 1u);
    }
    clit.elems.reserve(cnt);
    for (uint32_t c = 0u; c < cnt; ++c) {
      const uint32_t next_lin = lin_base * cnt + c;
      if (is_leaf) {
        StructFieldChain ccopy{
            .root_expr = chain->root_expr,
            .lsb_offset = chain->lsb_offset + next_lin * elem_w,
            .width = elem_w,
            .is_signed = lf.is_signed,
            .four_state = lf.four_state,
            .static_oob = chain->static_oob,
            .index_hops = chain->index_hops,
            .leaf_field = chain->leaf_field,
        };
        if (!rhs_prefix.empty()) {
          ccopy.index_hops.push_back(StructArrayIndexHop{.field = &lf, .indices = rhs_prefix});
        }
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev,
                              LowerStructMemberChainRead(std::move(ccopy), sidx, fb, pkg_ctx, loc));
        if (lf.is_real) {
          if (auto* sl = std::get_if<ir::SliceIrExpr>(&ev->node)) {
            sl->is_real = true;
          }
        } else if (lf.is_string) {
          if (auto* sl = std::get_if<ir::SliceIrExpr>(&ev->node)) {
            sl->is_string = true;
            sl->hvl_kind = ir::HvlKind::kString;
          }
        }
        clit.elems.push_back(std::move(ev));
      } else {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr sub_e, self(self, d + 1u, next_lin));
        clit.elems.push_back(std::move(sub_e));
      }
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)), .loc = loc});
  };
  return build_dim(build_dim, rhs_prefix.size(), 0u);
}

}  // namespace svpp::frontend::detail
