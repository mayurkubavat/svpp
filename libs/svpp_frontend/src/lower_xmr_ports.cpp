// =============================================================================
// lower_xmr_ports.cpp — Hierarchical XMR (§23.6–§23.8), Bidirectional `inout`
//                       & `ref` Port Collapsing (§23.3.3), and Instance-Array
//                       Port Slicing (§23.3.3.5 / §27.5)
// =============================================================================

/// @file lower_xmr_ports.cpp
/// @brief Hierarchical cross-module reference (XMR) resolution, `inout`/`ref`
///        port binding, and instance-array port connection lowering.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config_libmap.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::vector<InoutSlice> ClipInoutSlices(const std::vector<InoutSlice>& parent_slices,
                                        uint32_t rel_lo, uint32_t width, uint32_t child_lsb) {
  std::vector<InoutSlice> out;
  const uint32_t rel_hi = rel_lo + width;
  for (const InoutSlice& psl : parent_slices) {
    const uint32_t p_lo = psl.child_lsb;
    const uint32_t p_hi = psl.child_lsb + psl.width;
    const uint32_t ov_lo = std::max(rel_lo, p_lo);
    const uint32_t ov_hi = std::min(rel_hi, p_hi);
    if (ov_lo < ov_hi) {
      out.push_back(InoutSlice{
          .phys_sig = psl.phys_sig,
          .phys_lsb = psl.phys_lsb + (ov_lo - p_lo),
          .child_lsb = child_lsb + (ov_lo - rel_lo),
          .width = ov_hi - ov_lo,
      });
    }
  }
  return out;
}

uint32_t InferLoweredExprWidth(const ir::IrExpr& e, const ir::SimDesign& design) {
  return std::visit(
      [&](const auto& node) -> uint32_t {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          return design.signals[node.signal.Index()].width;
        } else if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return node.value.Width();
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return node.width;
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          uint32_t total = 0u;
          for (const ir::IrExprPtr& p : node.parts) {
            total += InferLoweredExprWidth(*p, design);
          }
          return total;
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          return design.arrays[node.array.Index()].elem_width;
        } else {
          return 0u;
        }
      },
      e.node);
}

int64_t InoutPackedOffset(const lang::ResolvedType* rt, int64_t lo, int64_t hi) noexcept {
  const bool desc = (rt == nullptr) || (rt->msb >= rt->lsb);
  const int64_t lsb = (rt != nullptr) ? static_cast<int64_t>(rt->lsb) : 0;
  return desc ? (lo - lsb) : (lsb - hi);
}

}  // namespace

std::string_view Lowerer::LogicalModuleName(std::string_view raw) noexcept {
  return StripLibMangle(raw);
}

bool Lowerer::TryBindRefPort(size_t ctx_idx, size_t parent_ctx_idx,
                             const lang::ElaboratedSignal& port, const lang::Expr* conn_expr,
                             SourceLoc loc) {
  const bool inout_array = (port.port_dir == lang::PortDir::kInout && !port.unpacked_dims.empty());
  if (port.port_dir != lang::PortDir::kRef && !inout_array) {
    return false;
  }
  const ScopeContext& pctx = scopes_[parent_ctx_idx];
  auto bind_array = [&](ArrayId aid) -> bool {
    if (inout_array) {
      const ir::SimArray& pa = design_.arrays[aid.Index()];
      if (pa.dims.size() != port.unpacked_dims.size() || pa.elem_width != port.type.width) {
        return false;
      }
      uint64_t exp = 1u;
      for (size_t d = 0u; d < port.unpacked_dims.size(); ++d) {
        const auto& pd = port.unpacked_dims[d];
        const uint64_t cnt = std::max<uint32_t>(1u, pd.count);
        if (pa.dims[d].left != pd.left || pa.dims[d].right != pd.right ||
            pa.dims[d].count != pd.count || exp > std::numeric_limits<uint32_t>::max() / cnt) {
          return false;
        }
        exp *= cnt;
      }
      if (pa.total_elems != exp) {
        return false;
      }
    }
    scopes_[ctx_idx].arrays.emplace(port.name, aid);
    scopes_[ctx_idx].array_elem_types.emplace(port.name,
                                              InternScopeType(port.type, /*is_borrowed=*/true));
    scopes_[ctx_idx].ref_ports.insert(port.name);
    return true;
  };

  // Case 1: Implicit `.name` / `.*` or plain identifier.
  std::string plain_name;
  if (conn_expr == nullptr) {
    plain_name = port.name;
  } else if (const auto* id = std::get_if<lang::IdentExpr>(&conn_expr->node);
             id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    plain_name = id->name;
  }

  if (!plain_name.empty()) {
    if (!inout_array) {
      if (const auto psig = LookupScopeSignal(parent_ctx_idx, plain_name); psig.has_value()) {
        scopes_[ctx_idx].signals.emplace(port.name, *psig);
        scopes_[ctx_idx].signal_types.emplace(port.name,
                                              InternScopeType(port.type, /*is_borrowed=*/true));
        scopes_[ctx_idx].ref_ports.insert(port.name);
        EmitSignalAlias(ctx_idx, port.name, *psig, ConvertNetKind(port.type.net_kind), true, false,
                        false);
        return true;
      }
    }
    if (const auto parr = LookupScopeArray(parent_ctx_idx, plain_name); parr.has_value()) {
      return bind_array(*parr);
    }
    if (!inout_array) {
      if (const auto ait = pctx.inout_aliases.find(plain_name); ait != pctx.inout_aliases.end()) {
        scopes_[ctx_idx].inout_aliases.emplace(port.name, ait->second);
        scopes_[ctx_idx].signal_types.emplace(port.name,
                                              InternScopeType(port.type, /*is_borrowed=*/true));
        scopes_[ctx_idx].ref_ports.insert(port.name);
        if (ait->second.size() == 1u && ait->second[0].phys_lsb == 0u &&
            ait->second[0].child_lsb == 0u && ait->second[0].phys_sig.IsValid() &&
            ait->second[0].width == design_.signals[ait->second[0].phys_sig.Index()].width) {
          EmitSignalAlias(ctx_idx, port.name, ait->second[0].phys_sig,
                          ConvertNetKind(port.type.net_kind), true, false, false);
        }
        return true;
      }
    }
    return false;
  }

  // Case 2: Hierarchical / interface member (`u_if.shared_var`, `gen[0].u_sub.v`).
  if (const auto* mem = std::get_if<lang::MemberExpr>(&conn_expr->node); mem != nullptr) {
    if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*mem, parent_ctx_idx, nullptr, loc);
        xmr_lv.has_value() && xmr_lv->has_value()) {
      if (!inout_array) {
        if (const auto* sl = std::get_if<ir::SignalLval>(&(*xmr_lv)->target);
            sl != nullptr && !sl->slice.has_value()) {
          scopes_[ctx_idx].signals.emplace(port.name, sl->signal);
          scopes_[ctx_idx].signal_types.emplace(port.name,
                                                InternScopeType(port.type, /*is_borrowed=*/true));
          scopes_[ctx_idx].ref_ports.insert(port.name);
          EmitSignalAlias(ctx_idx, port.name, sl->signal, ConvertNetKind(port.type.net_kind), true,
                          false, false);
          return true;
        }
      }
      if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>((*xmr_lv)->target);
          al != nullptr && al->indices.empty()) {
        return bind_array(al->array);
      }
    }
  }
  return false;
}

std::optional<std::pair<uint32_t, uint32_t>> Lowerer::ResolveInstanceArrayElemSlice(
    size_t parent_ctx_idx, const lang::ElaboratedInstance& celab) const {
  if (!celab.array_elem_index.has_value() || celab.array_total_elems <= 1u) {
    return std::nullopt;
  }
  const ScopeContext& pctx = scopes_[parent_ctx_idx];
  if (pctx.elab == nullptr) {
    return std::nullopt;
  }
  const auto* arr_info = pctx.FindInstanceArrayInfo(celab.inst_name);
  const int32_t right = (arr_info != nullptr) ? arr_info->right : 0;
  const auto pos_from_right = static_cast<uint32_t>(std::abs(*celab.array_elem_index - right));
  return std::pair<uint32_t, uint32_t>{pos_from_right, celab.array_total_elems};
}

Status Lowerer::SliceInoutForInstanceArray(size_t parent_ctx_idx,
                                           const lang::ElaboratedInstance& inst,
                                           uint32_t port_width,
                                           std::vector<InoutSlice>& slices) const {
  const auto arr_slice = ResolveInstanceArrayElemSlice(parent_ctx_idx, inst);
  if (!arr_slice.has_value()) {
    return OkStatus();
  }
  const auto [pos_from_right, total_elems] = *arr_slice;
  uint32_t total_w = 0u;
  for (const InoutSlice& sl : slices) {
    total_w += sl.width;
  }
  if (total_w == port_width * total_elems && port_width > 0u) {
    slices = ClipInoutSlices(slices, pos_from_right * port_width, port_width, 0u);
  }
  return OkStatus();
}

Status Lowerer::ResolveParentInoutSlice(size_t parent_idx, const std::string& name, uint32_t bit_lo,
                                        uint32_t width, uint32_t child_lsb, SourceLoc loc,
                                        std::vector<InoutSlice>& out) {
  const ScopeContext& pctx = scopes_[parent_idx];
  auto norm_lo = [&](int32_t msb, int32_t lsb) -> uint32_t {
    const int64_t hi =
        static_cast<int64_t>(bit_lo) + static_cast<int64_t>(width > 0u ? width - 1u : 0u);
    return static_cast<uint32_t>(
        std::max<int64_t>(0, (msb >= lsb) ? (static_cast<int64_t>(bit_lo) - lsb) : (lsb - hi)));
  };
  if (const auto ait = pctx.inout_aliases.find(name); ait != pctx.inout_aliases.end()) {
    const auto* rt = pctx.FindDirectSignalType(name);
    for (InoutSlice& sl : ClipInoutSlices(
             ait->second, rt != nullptr ? norm_lo(rt->msb, rt->lsb) : bit_lo, width, child_lsb)) {
      out.push_back(sl);
    }
    return OkStatus();
  }
  if (const auto sig = LookupScopeSignal(parent_idx, name); sig.has_value()) {
    const ir::SimSignal& psig = design_.signals[sig->Index()];
    out.push_back(InoutSlice{.phys_sig = *sig,
                             .phys_lsb = norm_lo(psig.msb, psig.lsb),
                             .child_lsb = child_lsb,
                             .width = width});
    return OkStatus();
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  fmt::format("inout port connection '{}' not found in parent scope", name), loc)
          .WithSuggestions(SuggestParentSignal(name, parent_idx)));
}

Status Lowerer::LowerInstanceArrayPortConn(size_t sidx, size_t child_sidx,
                                           const lang::ElaboratedSignal& port,
                                           const lang::Expr& parent_expr, SourceLoc loc) {
  const ScopeContext& ctx = scopes_[sidx];
  const lang::ElaboratedInstance& celab = *scopes_[child_sidx].elab;
  const auto child_sig_opt = scopes_[child_sidx].FindDirectSignal(port.name);
  if (!child_sig_opt.has_value()) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("port '{}' not found in child scope '{}'", port.name, celab.full_path), loc));
  }
  const SignalId child_sig = *child_sig_opt;
  const auto arr_slice = ResolveInstanceArrayElemSlice(sidx, celab);

  // Unpacked array port expression matching instance array length (`logic [7:0] d_arr [0:3]`).
  if (arr_slice.has_value() && celab.array_elem_index.has_value()) {
    if (const auto* pid = std::get_if<lang::IdentExpr>(&parent_expr.node);
        pid != nullptr && pid->package_scope.empty() && pid->scope_chain.empty()) {
      if (const auto aid = LookupScopeArray(sidx, pid->name); aid.has_value()) {
        const ir::SimArray& sim_arr = design_.arrays[aid->Index()];
        if (sim_arr.dims.size() == 1u && sim_arr.dims[0].count == celab.array_total_elems) {
          const auto* arr_info = ctx.FindInstanceArrayInfo(celab.inst_name);
          const int32_t inst_left = (arr_info != nullptr) ? arr_info->left : 0;
          const int64_t offset = std::abs(*celab.array_elem_index - inst_left);
          const auto& d0 = sim_arr.dims[0];
          const int64_t step = (d0.left <= d0.right) ? 1 : -1;
          const int64_t arr_idx = static_cast<int64_t>(d0.left) + (offset * step);
          std::vector<ir::IrExprPtr> indices;
          indices.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ConstExpr{.value = Logic4::FromI64(32u, arr_idx, true)}, .loc = loc}));
          if (port.port_dir == lang::PortDir::kInput || port.port_dir == lang::PortDir::kInout) {
            auto rhs = std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::ArrayReadExpr{.array = *aid, .indices = std::move(indices)},
                           .loc = loc});
            AddDirectContAssign(ctx.scope_id, child_sig, std::move(rhs), loc);
            return OkStatus();
          }
          if (port.port_dir == lang::PortDir::kOutput) {
            ir::IrLvalue lhs{
                .target = std::make_unique<ir::ArrayLval>(ir::ArrayLval{
                    .array = *aid, .indices = std::move(indices), .slice = std::nullopt}),
                .width = sim_arr.elem_width,
                .is_signed = sim_arr.elem_signed,
                .four_state = sim_arr.elem_four_state,
            };
            auto rhs = std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::SignalReadExpr{.signal = child_sig}, .loc = loc});
            AddLvalContAssign(ctx.scope_id, std::move(lhs), std::move(rhs), loc);
            return OkStatus();
          }
        }
      }
    }
  }

  if (port.port_dir == lang::PortDir::kInput || port.port_dir == lang::PortDir::kInout) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr rhs, LowerExpr(parent_expr, sidx, nullptr, &port.type, ""));
    if (arr_slice.has_value()) {
      const auto [pos_from_right, total_elems] = *arr_slice;
      uint32_t parent_w = InferLoweredExprWidth(*rhs, design_);
      if (parent_w == 0u) {
        parent_w = InferAstExprWidth(parent_expr, sidx, nullptr);
      }
      if (parent_w == port.type.width * total_elems && port.type.width > 0u) {
        rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::SliceIrExpr{.base = std::move(rhs),
                                    .lsb_expr = MakeConstU32(pos_from_right * port.type.width, loc),
                                    .width = port.type.width,
                                    .result_signed = port.type.is_signed,
                                    .base_lsb = 0,
                                    .base_descending = true,
                                    .raw_zero_based = true},
            .loc = loc,
        });
      }
    }
    AddDirectContAssign(ctx.scope_id, child_sig, std::move(rhs), loc);
    return OkStatus();
  }

  if (port.port_dir == lang::PortDir::kOutput) {
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(parent_expr, sidx, nullptr));
    if (arr_slice.has_value()) {
      const auto [pos_from_right, total_elems] = *arr_slice;
      if (lhs.width == port.type.width * total_elems && port.type.width > 0u) {
        ComposeSliceOntoLval(lhs, pos_from_right * port.type.width, port.type.width, nullptr);
      }
    }
    auto rhs = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::SignalReadExpr{.signal = child_sig}, .loc = loc});
    AddLvalContAssign(ctx.scope_id, std::move(lhs), std::move(rhs), loc);
    return OkStatus();
  }

  return OkStatus();
}

Status Lowerer::LowerUnpackedArrayPortConn(size_t sidx, size_t child_sidx,
                                           const lang::ElaboratedSignal& port, ArrayId child_arr_id,
                                           const lang::Expr* conn_expr, bool from_wildcard,
                                           SourceLoc loc) {
  const ScopeContext& ctx = scopes_[sidx];
  const lang::ElaboratedInstance& celab = *scopes_[child_sidx].elab;
  if (conn_expr == nullptr && (celab.is_bind || vcs_compat_ops_) && from_wildcard &&
      !ParentHasWildcardPortMatch(sidx, port.name)) {
    SVPP_RETURN_IF_ERROR(HandleBindUnmatchedWildcard(celab, port.name, loc));
    return OkStatus();
  }
  lang::IdentExpr implicit_parent_id{.package_scope = {}, .name = port.name};
  lang::Expr implicit_parent_expr{.node = std::move(implicit_parent_id), .loc = loc};
  const lang::Expr& parent_expr = (conn_expr != nullptr) ? *conn_expr : implicit_parent_expr;

  const ir::SimArray& child_arr = design_.arrays[child_arr_id.Index()];

  // Case 1: Assignment pattern (`'{...}`) connected to an `input` unpacked-array port.
  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&parent_expr.node); pat != nullptr) {
    if (port.port_dir != lang::PortDir::kInput) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("assignment pattern cannot connect to non-input unpacked array "
                                  "port '{}' on '{}'",
                                  port.name, celab.full_path),
                      loc));
    }
    SVPP_ASSIGN_OR_RETURN(ir::BlockIrStmt blk, LowerFixedArrayPattern(child_arr_id, *pat, sidx,
                                                                      nullptr, "", false, loc));
    for (auto& stmt : blk.stmts) {
      if (auto* as = std::get_if<ir::AssignIrStmt>(&stmt->node); as != nullptr) {
        AddLvalContAssign(ctx.scope_id, std::move(as->lhs), std::move(as->rhs), stmt->loc);
      }
    }
    return OkStatus();
  }

  // Case 2: Unpacked array identifier, subarray index, slice, or hierarchical XMR array.
  const auto* slice = std::get_if<lang::SliceExpr>(&parent_expr.node);
  const lang::Expr* base = (slice != nullptr) ? slice->base.get() : &parent_expr;
  std::vector<const lang::Expr*> prefix_ast;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&base->node)) {
    prefix_ast.push_back(ix->index.get());
    base = ix->base.get();
  }
  std::ranges::reverse(prefix_ast);

  std::optional<ArrayId> parent_arr_id;
  if (const auto* id = std::get_if<lang::IdentExpr>(&base->node);
      id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    parent_arr_id = LookupScopeArray(sidx, id->name);
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&base->node); mem != nullptr) {
    if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*mem, sidx, nullptr, loc);
        xmr_lv.has_value() && xmr_lv->has_value()) {
      if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>((*xmr_lv)->target);
          al != nullptr && al->indices.empty()) {
        parent_arr_id = al->array;
      }
    }
  }
  if (!parent_arr_id.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("unsupported connection for unpacked array port '{}' on '{}'",
                                port.name, celab.full_path),
                    loc));
  }

  const ir::SimArray& parent_arr = design_.arrays[parent_arr_id->Index()];
  if (prefix_ast.size() >= parent_arr.dims.size()) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("unpacked array port '{}' connection has too many indices", port.name), loc));
  }

  std::vector<uint32_t> parent_shape;
  for (size_t d = prefix_ast.size(); d < parent_arr.dims.size(); ++d) {
    parent_shape.push_back(parent_arr.dims[d].count);
  }
  int64_t slice_first = parent_arr.dims[prefix_ast.size()].left;
  const lang::Expr* slice_base_expr = nullptr;
  if (slice != nullptr) {
    const ir::ArrayDimInfo& sdim = parent_arr.dims[prefix_ast.size()];
    SVPP_ASSIGN_OR_RETURN(const int64_t span, EvalStaticI64(*slice->rhs, sidx));
    const bool descending = sdim.left > sdim.right;
    if (slice->kind == lang::SliceKind::kConstRange) {
      SVPP_ASSIGN_OR_RETURN(slice_first, EvalStaticI64(*slice->lhs, sidx));
      if (!parent_arr.NormalizeIndex(prefix_ast.size(), slice_first) ||
          !parent_arr.NormalizeIndex(prefix_ast.size(), span) ||
          (descending ? slice_first < span : slice_first > span)) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        fmt::format("invalid unpacked array slice on port '{}'", port.name), loc));
      }
      parent_shape.front() = static_cast<uint32_t>(std::abs(slice_first - span) + 1);
    } else {
      if (span <= 0 || std::cmp_greater(span, sdim.count)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("invalid indexed unpacked array slice on port '{}'", port.name), loc));
      }
      parent_shape.front() = static_cast<uint32_t>(span);
      slice_base_expr = slice->lhs.get();
      const bool plus = (slice->kind == lang::SliceKind::kIndexedPlus);
      slice_first = (descending ? span - 1 : 0) - (plus ? 0 : span - 1);
    }
  }

  std::vector<uint32_t> child_shape;
  child_shape.reserve(child_arr.dims.size());
  for (const ir::ArrayDimInfo& dim : child_arr.dims) {
    child_shape.push_back(dim.count);
  }

  // Optional outer dimension slicing when instantiating a module instance array (`u[0:N-1]`).
  std::optional<int64_t> inst_arr_prefix_idx;
  if (celab.array_elem_index.has_value() && slice == nullptr &&
      parent_shape.size() == child_shape.size() + 1u &&
      parent_shape.front() == celab.array_total_elems &&
      std::equal(child_shape.begin(), child_shape.end(), parent_shape.begin() + 1)) {
    const auto* arr_info = ctx.FindInstanceArrayInfo(celab.inst_name);
    const int32_t inst_left = (arr_info != nullptr) ? arr_info->left : 0;
    const int64_t offset = std::abs(*celab.array_elem_index - inst_left);
    const ir::ArrayDimInfo& d0 = parent_arr.dims[prefix_ast.size()];
    const int64_t step = (d0.left <= d0.right) ? 1 : -1;
    inst_arr_prefix_idx = static_cast<int64_t>(d0.left) + (offset * step);
    parent_shape.erase(parent_shape.begin());
    slice_first = parent_arr.dims[prefix_ast.size() + 1u].left;
  }

  if (parent_shape != child_shape || parent_arr.elem_width != child_arr.elem_width) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("unpacked array port '{}' mismatch on '{}': port rank {} "
                    "({} x {}-bit), actual rank {} ({}-bit)",
                    port.name, celab.full_path, child_shape.size(), child_arr.total_elems,
                    child_arr.elem_width, parent_shape.size(), parent_arr.elem_width),
        loc));
  }
  if (port.port_dir == lang::PortDir::kInout) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("inout unpacked array port '{}' on '{}' requires a directly aliasable array",
                    port.name, celab.full_path),
        loc));
  }

  auto make_const_idx = [&](int64_t v) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromI64(32u, v, true)}, .loc = loc});
  };
  const size_t parent_dim_base = prefix_ast.size() + (inst_arr_prefix_idx.has_value() ? 1u : 0u);

  for (uint32_t flat = 0u; flat < child_arr.total_elems; ++flat) {
    std::vector<ir::IrExprPtr> child_indices(child_arr.dims.size());
    uint32_t rem = flat;
    for (size_t d = child_arr.dims.size(); d-- > 0;) {
      const ir::ArrayDimInfo& dim = child_arr.dims[d];
      const uint32_t cnt = std::max<uint32_t>(1u, dim.count);
      const uint32_t off = rem % cnt;
      rem /= cnt;
      const int64_t step = (dim.left <= dim.right) ? 1 : -1;
      child_indices[d] =
          make_const_idx(static_cast<int64_t>(dim.left) + static_cast<int64_t>(off) * step);
    }

    std::vector<ir::IrExprPtr> parent_indices;
    parent_indices.reserve(parent_arr.dims.size());
    for (const lang::Expr* pe : prefix_ast) {
      SVPP_ASSIGN_OR_RETURN(auto lowered, LowerExpr(*pe, sidx, nullptr, nullptr, ""));
      parent_indices.push_back(std::move(lowered));
    }
    if (inst_arr_prefix_idx.has_value()) {
      parent_indices.push_back(make_const_idx(*inst_arr_prefix_idx));
    }
    std::vector<ir::IrExprPtr> tail_indices(parent_shape.size());
    uint32_t prem = flat;
    for (size_t k = parent_shape.size(); k-- > 0;) {
      const ir::ArrayDimInfo& dim = parent_arr.dims[parent_dim_base + k];
      const uint32_t cnt = std::max<uint32_t>(1u, parent_shape[k]);
      const uint32_t off = prem % cnt;
      prem /= cnt;
      const int64_t step = (dim.left <= dim.right) ? 1 : -1;
      const int64_t start = (k == 0u) ? slice_first : static_cast<int64_t>(dim.left);
      ir::IrExprPtr idx_e = make_const_idx(start + static_cast<int64_t>(off) * step);
      if (k == 0u && slice_base_expr != nullptr) {
        SVPP_ASSIGN_OR_RETURN(auto base_e, LowerExpr(*slice_base_expr, sidx, nullptr, nullptr, ""));
        idx_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node =
                ir::BinaryIrExpr{
                    .op = ir::IrBinaryOp::kAdd, .lhs = std::move(base_e), .rhs = std::move(idx_e)},
            .loc = loc});
      }
      tail_indices[k] = std::move(idx_e);
    }
    for (auto& te : tail_indices) {
      parent_indices.push_back(std::move(te));
    }

    if (port.port_dir == lang::PortDir::kInput) {
      ir::IrLvalue lhs{
          .target = std::make_unique<ir::ArrayLval>(ir::ArrayLval{
              .array = child_arr_id, .indices = std::move(child_indices), .slice = std::nullopt}),
          .width = child_arr.elem_width,
          .is_signed = child_arr.elem_signed,
          .four_state = child_arr.elem_four_state,
      };
      auto rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ArrayReadExpr{.array = *parent_arr_id, .indices = std::move(parent_indices)},
          .loc = loc});
      AddLvalContAssign(ctx.scope_id, std::move(lhs), std::move(rhs), loc);
    } else if (port.port_dir == lang::PortDir::kOutput) {
      ir::IrLvalue lhs{
          .target =
              std::make_unique<ir::ArrayLval>(ir::ArrayLval{.array = *parent_arr_id,
                                                            .indices = std::move(parent_indices),
                                                            .slice = std::nullopt}),
          .width = parent_arr.elem_width,
          .is_signed = parent_arr.elem_signed,
          .four_state = parent_arr.elem_four_state,
      };
      auto rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ArrayReadExpr{.array = child_arr_id, .indices = std::move(child_indices)},
          .loc = loc});
      AddLvalContAssign(ctx.scope_id, std::move(lhs), std::move(rhs), loc);
    }
  }
  return OkStatus();
}

std::optional<Status> Lowerer::TryLowerInoutAssign(size_t sidx,
                                                   const lang::ContinuousAssignDecl& ca) {
  const ScopeContext& ctx = scopes_[sidx];
  std::vector<InoutSlice> target_slices;

  if (const auto* id = std::get_if<lang::IdentExpr>(&ca.lhs->node); id != nullptr) {
    const auto ait = ctx.inout_aliases.find(id->name);
    if (ait == ctx.inout_aliases.end()) {
      return std::nullopt;
    }
    target_slices = ait->second;
  } else if (const auto* sl = std::get_if<lang::SliceExpr>(&ca.lhs->node); sl != nullptr) {
    const auto* bid = std::get_if<lang::IdentExpr>(&sl->base->node);
    if (bid == nullptr) {
      return std::nullopt;
    }
    const auto ait = ctx.inout_aliases.find(bid->name);
    if (ait == ctx.inout_aliases.end()) {
      return std::nullopt;
    }
    const auto* rt = ctx.FindDirectSignalType(bid->name);
    uint32_t w = 1u;
    int64_t rel_lo = 0;
    if (sl->kind == lang::SliceKind::kConstRange) {
      auto hi = EvalStaticI64(*sl->lhs, sidx);
      auto lo = EvalStaticI64(*sl->rhs, sidx);
      if (!hi.has_value() || !lo.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "non-constant slice on inout port continuous assign", ca.loc));
      }
      w = static_cast<uint32_t>(std::abs(*hi - *lo) + 1);
      rel_lo = InoutPackedOffset(rt, std::min(*hi, *lo), std::max(*hi, *lo));
    } else {
      auto base_i = EvalStaticI64(*sl->lhs, sidx);
      auto wi = IndexedPartWidth(*sl->rhs, sidx);
      if (!base_i.has_value() || !wi.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "non-constant slice on inout port continuous assign", ca.loc));
      }
      w = *wi;
      const int64_t sp = static_cast<int64_t>(w) - 1;
      const int64_t lo = (sl->kind == lang::SliceKind::kIndexedPlus) ? *base_i : (*base_i - sp);
      const int64_t hi = (sl->kind == lang::SliceKind::kIndexedPlus) ? (*base_i + sp) : *base_i;
      rel_lo = InoutPackedOffset(rt, lo, hi);
    }
    if (rel_lo < 0) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, "out-of-range slice on inout port continuous assign", ca.loc));
    }
    target_slices = ClipInoutSlices(ait->second, static_cast<uint32_t>(rel_lo), w, 0u);
  } else if (const auto* ix = std::get_if<lang::IndexExpr>(&ca.lhs->node); ix != nullptr) {
    const auto* bid = std::get_if<lang::IdentExpr>(&ix->base->node);
    if (bid == nullptr) {
      return std::nullopt;
    }
    const auto ait = ctx.inout_aliases.find(bid->name);
    if (ait == ctx.inout_aliases.end()) {
      return std::nullopt;
    }
    auto bit = EvalStaticI64(*ix->index, sidx);
    if (!bit.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "non-constant bit index on inout port continuous assign",
                                         ca.loc));
    }
    const int64_t rel_lo = InoutPackedOffset(ctx.FindDirectSignalType(bid->name), *bit, *bit);
    if (rel_lo < 0) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "out-of-range bit index on inout port continuous assign",
                                         ca.loc));
    }
    target_slices = ClipInoutSlices(ait->second, static_cast<uint32_t>(rel_lo), 1u, 0u);
  } else {
    return std::nullopt;
  }

  const lang::ResolvedType* lhs_struct = InferLhsStructType(*ca.lhs, sidx, nullptr);
  for (const InoutSlice& sl : target_slices) {
    auto rhs_full = LowerExpr(*ca.rhs, sidx, nullptr, lhs_struct, "");
    if (!rhs_full.has_value()) {
      return std::unexpected(std::move(rhs_full).error());
    }
    ir::IrExprPtr piece_rhs = std::move(*rhs_full);
    if (sl.child_lsb != 0u || target_slices.size() > 1u) {
      piece_rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(piece_rhs),
                                  .lsb_expr = MakeConstU32(sl.child_lsb, ca.loc),
                                  .width = sl.width,
                                  .result_signed = false,
                                  .base_lsb = 0,
                                  .base_descending = true,
                                  .raw_zero_based = true},
          .loc = ca.loc,
      });
    }
    ir::SimProcess proc;
    proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
    proc.scope = ctx.scope_id;
    proc.kind = ir::SimProcessKind::kContinuousAssign;
    proc.loc = ca.loc;
    proc.cont_net_target = AllocNetDriver(sl.phys_sig, sl.phys_lsb, sl.width, ca.loc);
    proc.cont_rhs = std::move(piece_rhs);
    design_.processes.push_back(std::move(proc));
  }
  return OkStatus();
}

std::optional<Status> Lowerer::TryLowerInoutGate(size_t sidx, const lang::GateInstDecl& gate,
                                                 ir::SimGateKind gk, bool is_tristate) {
  const ScopeContext& ctx = scopes_[sidx];
  std::vector<InoutSlice> target_slices;

  if (const auto* id = std::get_if<lang::IdentExpr>(&gate.terminals[0]->node); id != nullptr) {
    const auto ait = ctx.inout_aliases.find(id->name);
    if (ait == ctx.inout_aliases.end()) {
      return std::nullopt;
    }
    target_slices = ait->second;
  } else if (const auto* ix = std::get_if<lang::IndexExpr>(&gate.terminals[0]->node);
             ix != nullptr) {
    const auto* bid = std::get_if<lang::IdentExpr>(&ix->base->node);
    if (bid == nullptr) {
      return std::nullopt;
    }
    const auto ait = ctx.inout_aliases.find(bid->name);
    if (ait == ctx.inout_aliases.end()) {
      return std::nullopt;
    }
    auto bit = EvalStaticI64(*ix->index, sidx);
    if (!bit.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "non-constant bit index on inout gate", gate.loc));
    }
    const int64_t rel_lo = InoutPackedOffset(ctx.FindDirectSignalType(bid->name), *bit, *bit);
    if (rel_lo < 0) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "out-of-range bit index on inout gate", gate.loc));
    }
    target_slices = ClipInoutSlices(ait->second, static_cast<uint32_t>(rel_lo), 1u, 0u);
  } else {
    return std::nullopt;
  }

  for (const InoutSlice& sl : target_slices) {
    auto data_full = LowerExpr(*gate.terminals[1], sidx, nullptr, nullptr, "");
    if (!data_full.has_value()) {
      return std::unexpected(std::move(data_full).error());
    }
    ir::IrExprPtr data_piece = std::move(*data_full);
    if (sl.child_lsb != 0u || target_slices.size() > 1u) {
      data_piece = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(data_piece),
                                  .lsb_expr = MakeConstU32(sl.child_lsb, gate.loc),
                                  .width = sl.width,
                                  .result_signed = false,
                                  .base_lsb = 0,
                                  .base_descending = true,
                                  .raw_zero_based = true},
          .loc = gate.loc,
      });
    }
    ir::IrExprPtr ctrl_e;
    if (is_tristate && gate.terminals.size() >= 3u) {
      auto ce = LowerExpr(*gate.terminals[2], sidx, nullptr, nullptr, "");
      if (!ce.has_value()) {
        return std::unexpected(std::move(ce).error());
      }
      ctrl_e = std::move(*ce);
    }
    ir::SimProcess proc;
    proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
    proc.scope = ctx.scope_id;
    proc.kind = ir::SimProcessKind::kGatePrimitive;
    proc.loc = gate.loc;
    proc.gate_spec = ir::GateEvalSpec{
        .kind = gk,
        .width = sl.width,
        .data_expr = std::move(data_piece),
        .ctrl_expr = std::move(ctrl_e),
        .extra_inputs = {},
        .net_target = AllocNetDriver(sl.phys_sig, sl.phys_lsb, sl.width, gate.loc),
        .direct_target = std::nullopt,
    };
    design_.processes.push_back(std::move(proc));
  }
  return OkStatus();
}

bool Lowerer::ParentHasWildcardPortMatch(size_t parent_sidx, const std::string& name) const {
  if (parent_sidx >= scopes_.size()) {
    return false;
  }
  const ScopeContext& pctx = scopes_[parent_sidx];
  return LookupScopeSignal(parent_sidx, name).has_value() ||
         LookupScopeArray(parent_sidx, name).has_value() || pctx.inout_aliases.contains(name) ||
         pctx.child_scopes.contains(name) || LookupScopeParam(parent_sidx, name) != nullptr ||
         (pctx.elab != nullptr && pctx.elab->FindEnumConstant(name) != nullptr);
}

Status Lowerer::HandleBindUnmatchedWildcard(const lang::ElaboratedInstance& celab,
                                            std::string_view port_name, SourceLoc loc) const {
  if (diags_ == nullptr) {
    return OkStatus();
  }
  std::string msg = fmt::format(
      "unmatched '.*' port '{}' on {}instance '{}' (target '{}'); leaving unconnected",
      port_name, celab.is_bind ? "bind " : "", celab.inst_name, celab.module_name);
  const uint32_t span_len = static_cast<uint32_t>(std::max<size_t>(1u, port_name.size()));
  Diagnostic d = Diagnostic::MakeWarning(DiagnosticCode::kElabBindUnmatchedWildcard, std::move(msg),
                                         sources_.MakeSpan(loc, span_len));
  sources_.EnrichDiagnostic(d, loc, 0);
  diags_->Emit(std::move(d));
  return OkStatus();
}

}  // namespace svpp::frontend::detail
