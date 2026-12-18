// =============================================================================
// lower_xmr_ports.cpp — Hierarchical XMR (§23.6–§23.8), Bidirectional `inout`
//                       & `ref` Port Collapsing (§23.3.3), and Instance-Array
//                       Port Slicing (§23.3.3.5 / §27.5)
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cstdlib>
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

}  // namespace

std::string_view Lowerer::LogicalModuleName(std::string_view raw) noexcept {
  return StripLibMangle(raw);
}

bool Lowerer::TryBindRefPort(size_t ctx_idx, size_t parent_ctx_idx,
                             const lang::ElaboratedSignal& port, const lang::Expr* conn_expr,
                             SourceLoc loc) {
  if (port.port_dir != lang::PortDir::kRef) {
    return false;
  }
  const ScopeContext& pctx = scopes_[parent_ctx_idx];

  // Case 1: Implicit `.name` / `.*` or plain identifier.
  std::string plain_name;
  if (conn_expr == nullptr) {
    plain_name = port.name;
  } else if (const auto* id = std::get_if<lang::IdentExpr>(&conn_expr->node);
             id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    plain_name = id->name;
  }

  if (!plain_name.empty()) {
    if (const auto psig = LookupScopeSignal(parent_ctx_idx, plain_name); psig.has_value()) {
      scopes_[ctx_idx].signals.emplace(port.name, *psig);
      scopes_[ctx_idx].signal_types.emplace(port.name, port.type);
      scopes_[ctx_idx].ref_ports.insert(port.name);
      return true;
    }
    if (const auto parr = LookupScopeArray(parent_ctx_idx, plain_name); parr.has_value()) {
      scopes_[ctx_idx].arrays.emplace(port.name, *parr);
      scopes_[ctx_idx].array_elem_types.emplace(port.name, port.type);
      scopes_[ctx_idx].ref_ports.insert(port.name);
      return true;
    }
    if (const auto ait = pctx.inout_aliases.find(plain_name); ait != pctx.inout_aliases.end()) {
      scopes_[ctx_idx].inout_aliases.emplace(port.name, ait->second);
      scopes_[ctx_idx].signal_types.emplace(port.name, port.type);
      scopes_[ctx_idx].ref_ports.insert(port.name);
      return true;
    }
    return false;
  }

  // Case 2: Hierarchical / interface member (`u_if.shared_var`, `gen[0].u_sub.v`).
  if (const auto* mem = std::get_if<lang::MemberExpr>(&conn_expr->node); mem != nullptr) {
    if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*mem, parent_ctx_idx, nullptr, loc);
        xmr_lv.has_value() && xmr_lv->has_value()) {
      if (const auto* sl = std::get_if<ir::SignalLval>(&(*xmr_lv)->target);
          sl != nullptr && !sl->slice.has_value()) {
        scopes_[ctx_idx].signals.emplace(port.name, sl->signal);
        scopes_[ctx_idx].signal_types.emplace(port.name, port.type);
        scopes_[ctx_idx].ref_ports.insert(port.name);
        return true;
      }
      if (const auto* al = std::get_if<ir::ArrayLval>(&(*xmr_lv)->target);
          al != nullptr && al->indices.empty()) {
        scopes_[ctx_idx].arrays.emplace(port.name, al->array);
        scopes_[ctx_idx].array_elem_types.emplace(port.name, port.type);
        scopes_[ctx_idx].ref_ports.insert(port.name);
        return true;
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
  int32_t right = 0;
  bool found = false;
  for (const lang::InstanceArrayInfo& arr : pctx.elab->instance_arrays) {
    if (std::ranges::find(arr.elem_inst_names, celab.inst_name) != arr.elem_inst_names.end()) {
      right = arr.right;
      found = true;
      break;
    }
  }
  if (!found) {
    const size_t br = celab.inst_name.rfind('[');
    if (br != std::string::npos) {
      const std::string_view base = std::string_view(celab.inst_name).substr(0, br);
      for (const lang::InstanceArrayInfo& arr : pctx.elab->instance_arrays) {
        if (arr.base_name == base) {
          right = arr.right;
          found = true;
          break;
        }
      }
    }
  }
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
  if (const auto ait = pctx.inout_aliases.find(name); ait != pctx.inout_aliases.end()) {
    int32_t base_min = 0;
    if (const auto tit = pctx.signal_types.find(name); tit != pctx.signal_types.end()) {
      base_min = std::min(tit->second.msb, tit->second.lsb);
    }
    const auto rel_lo = static_cast<uint32_t>(std::abs(static_cast<int64_t>(bit_lo) - base_min));
    auto clipped = ClipInoutSlices(ait->second, rel_lo, width, child_lsb);
    for (InoutSlice& sl : clipped) {
      out.push_back(sl);
    }
    return OkStatus();
  }
  if (const auto sig = LookupScopeSignal(parent_idx, name); sig.has_value()) {
    const ir::SimSignal& psig = design_.signals[sig->Index()];
    const auto rel_lsb = static_cast<uint32_t>(
        std::abs(static_cast<int64_t>(bit_lo) - std::min(psig.msb, psig.lsb)));
    out.push_back(InoutSlice{
        .phys_sig = *sig,
        .phys_lsb = rel_lsb,
        .child_lsb = child_lsb,
        .width = width,
    });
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
  const SignalId child_sig = scopes_[child_sidx].signals.at(port.name);
  const auto arr_slice = ResolveInstanceArrayElemSlice(sidx, celab);

  // Unpacked array port expression matching instance array length (`logic [7:0] d_arr [0:3]`).
  if (arr_slice.has_value() && celab.array_elem_index.has_value()) {
    if (const auto* pid = std::get_if<lang::IdentExpr>(&parent_expr.node);
        pid != nullptr && pid->package_scope.empty() && pid->scope_chain.empty()) {
      if (const auto aid = LookupScopeArray(sidx, pid->name); aid.has_value()) {
        const ir::SimArray& sim_arr = design_.arrays[aid->Index()];
        if (sim_arr.dims.size() == 1u && sim_arr.dims[0].count == celab.array_total_elems) {
          int32_t inst_left = 0;
          for (const lang::InstanceArrayInfo& a : ctx.elab->instance_arrays) {
            if (std::ranges::find(a.elem_inst_names, celab.inst_name) != a.elem_inst_names.end()) {
              inst_left = a.left;
              break;
            }
          }
          const int64_t offset = std::abs(*celab.array_elem_index - inst_left);
          const auto& d0 = sim_arr.dims[0];
          const int64_t step = (d0.left <= d0.right) ? 1 : -1;
          const int64_t arr_idx = static_cast<int64_t>(d0.left) + (offset * step);
          std::vector<ir::IrExprPtr> indices;
          indices.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ConstExpr{.value = Logic4::FromI64(32u, arr_idx, true)}, .loc = loc}));
          if (port.port_dir == lang::PortDir::kInput) {
            auto rhs = std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::ArrayReadExpr{.array = *aid, .indices = std::move(indices)},
                           .loc = loc});
            AddDirectContAssign(ctx.scope_id, child_sig, std::move(rhs), loc);
            return OkStatus();
          }
          if (port.port_dir == lang::PortDir::kOutput) {
            ir::IrLvalue lhs{
                .target =
                    ir::ArrayLval{
                        .array = *aid, .indices = std::move(indices), .slice = std::nullopt},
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

  if (port.port_dir == lang::PortDir::kInput) {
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
    auto hi = EvalStaticI64(*sl->lhs, sidx);
    auto lo = EvalStaticI64(*sl->rhs, sidx);
    if (!hi.has_value() || !lo.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, "non-constant slice on inout port continuous assign", ca.loc));
    }
    const auto w = static_cast<uint32_t>(std::abs(*hi - *lo) + 1);
    const int64_t bit_lo = std::min(*hi, *lo);
    int32_t base_min = 0;
    if (const auto tit = ctx.signal_types.find(bid->name); tit != ctx.signal_types.end()) {
      base_min = std::min(tit->second.msb, tit->second.lsb);
    }
    const auto rel_lo = static_cast<uint32_t>(std::abs(bit_lo - base_min));
    target_slices = ClipInoutSlices(ait->second, rel_lo, w, 0u);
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
    int32_t base_min = 0;
    if (const auto tit = ctx.signal_types.find(bid->name); tit != ctx.signal_types.end()) {
      base_min = std::min(tit->second.msb, tit->second.lsb);
    }
    const auto rel_lo = static_cast<uint32_t>(std::abs(*bit - base_min));
    target_slices = ClipInoutSlices(ait->second, rel_lo, 1u, 0u);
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
    int32_t base_min = 0;
    if (const auto tit = ctx.signal_types.find(bid->name); tit != ctx.signal_types.end()) {
      base_min = std::min(tit->second.msb, tit->second.lsb);
    }
    const auto rel_lo = static_cast<uint32_t>(std::abs(*bit - base_min));
    target_slices = ClipInoutSlices(ait->second, rel_lo, 1u, 0u);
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

bool Lowerer::CollectHierarchicalPath(const lang::Expr& expr, std::optional<size_t> sidx,
                                      std::vector<std::string>& segs, bool& is_rooted) const {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (!id->package_scope.empty() || !id->scope_chain.empty()) {
      return false;
    }
    if (id->name == "$root") {
      is_rooted = true;
      return true;
    }
    segs.push_back(id->name);
    return true;
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
      mem != nullptr && mem->base != nullptr) {
    if (!CollectHierarchicalPath(*mem->base, sidx, segs, is_rooted)) {
      return false;
    }
    segs.push_back(mem->member);
    return true;
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node);
      ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
    if (!CollectHierarchicalPath(*ix->base, sidx, segs, is_rooted) || segs.empty()) {
      return false;
    }
    const auto idx_val = EvalStaticI64(*ix->index, sidx.value_or(0));
    if (!idx_val.has_value()) {
      return false;
    }
    segs.back() += fmt::format("[{}]", *idx_val);
    return true;
  }
  return false;
}

namespace {

/// Result of resolving a hierarchical base path `segs[0..N-1]`:
/// `scope_idx` is the enclosing module/interface scope, and `gen_tail` is any
/// trailing generate-block prefix inside `scope_idx` (e.g., `"lane[0].sub"`).
struct ResolvedHierBase {
  size_t scope_idx = 0u;
  std::string gen_tail;
};

std::optional<ResolvedHierBase> WalkDownHierarchical(const std::vector<ScopeContext>& scopes,
                                                     size_t start_sidx,
                                                     const std::vector<std::string>& hsegs,
                                                     size_t seg_idx, std::string_view member_name) {
  size_t cur_s = start_sidx;
  while (seg_idx < hsegs.size()) {
    bool matched = false;
    std::string acc;
    for (size_t k = seg_idx; k < hsegs.size(); ++k) {
      if (!acc.empty()) {
        acc.push_back('.');
      }
      acc += hsegs[k];
      if (const auto cit = scopes[cur_s].child_scopes.find(acc);
          cit != scopes[cur_s].child_scopes.end()) {
        cur_s = cit->second;
        seg_idx = k + 1u;
        matched = true;
        break;
      }
    }
    if (!matched) {
      // Remaining segments may form a generate-block prefix for a generate-local signal/array.
      std::string tail;
      for (size_t k = seg_idx; k < hsegs.size(); ++k) {
        if (!tail.empty()) {
          tail.push_back('.');
        }
        tail += hsegs[k];
      }
      const std::string qname = tail + "." + std::string(member_name);
      if (scopes[cur_s].signals.contains(qname) || scopes[cur_s].arrays.contains(qname)) {
        return ResolvedHierBase{.scope_idx = cur_s, .gen_tail = std::move(tail)};
      }
      return std::nullopt;
    }
  }
  return ResolvedHierBase{.scope_idx = cur_s, .gen_tail = {}};
}

bool MatchesScopeName(const lang::ElaboratedInstance& elab, std::string_view seg) noexcept {
  return elab.inst_name == seg || elab.module_name == seg ||
         StripLibMangle(elab.module_name) == seg;
}

}  // namespace

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerHierarchicalXmrExpr(
    const lang::MemberExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    SourceLoc loc) const {
  if (!sidx.has_value() || node.base == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> hsegs;
  bool is_rooted = false;
  if (!CollectHierarchicalPath(*node.base, sidx, hsegs, is_rooted) || hsegs.empty()) {
    return std::nullopt;
  }

  auto resolve_in_base = [&](const ResolvedHierBase& rb) -> std::optional<ir::IrExprPtr> {
    const ScopeContext& tctx = scopes_[rb.scope_idx];
    const std::string key = rb.gen_tail.empty() ? node.member : (rb.gen_tail + "." + node.member);
    if (const auto ait = tctx.inout_aliases.find(key); ait != tctx.inout_aliases.end()) {
      return BuildInoutReadExpr(ait->second, loc);
    }
    if (const auto sit = tctx.signals.find(key); sit != tctx.signals.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::SignalReadExpr{.signal = sit->second}, .loc = loc});
    }
    if (const auto arit = tctx.arrays.find(key); arit != tctx.arrays.end()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ArrayReadExpr{.array = arit->second, .indices = {}}, .loc = loc});
    }
    if (rb.gen_tail.empty() && tctx.elab != nullptr) {
      if (const auto pit = tctx.elab->params.find(node.member); pit != tctx.elab->params.end()) {
        if (const auto* lv = std::get_if<Logic4>(&pit->second)) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
        }
        if (const auto* sv = std::get_if<std::string>(&pit->second)) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
        }
        if (const auto* rv = std::get_if<double>(&pit->second)) {
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node =
                  ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
              .loc = loc});
        }
      }
    }
    return std::nullopt;
  };

  if (is_rooted) {
    for (size_t r = 0u; r < scopes_.size(); ++r) {
      if (!scopes_[r].parent_ctx_idx.has_value() && scopes_[r].elab != nullptr &&
          MatchesScopeName(*scopes_[r].elab, hsegs[0])) {
        if (const auto rb = WalkDownHierarchical(scopes_, r, hsegs, 1u, node.member);
            rb.has_value()) {
          if (auto found = resolve_in_base(*rb); found.has_value()) {
            return std::move(*found);
          }
        }
      }
    }
    return std::nullopt;
  }

  // 1. Direct downward lookup from current scope.
  if (const auto rb = WalkDownHierarchical(scopes_, *sidx, hsegs, 0u, node.member);
      rb.has_value()) {
    if (auto found = resolve_in_base(*rb); found.has_value()) {
      return std::move(*found);
    }
  }

  // Avoid hijacking local/signal/class-field object member reads (`obj.field`, `vif.sig`).
  const std::string& head = hsegs[0];
  if (fb != nullptr && (fb->slot_by_name.contains(head) || fb->static_signals.contains(head))) {
    return std::nullopt;
  }
  if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
    const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
    if (cdef.field_index.contains(head) || cdef.static_fields.contains(head)) {
      return std::nullopt;
    }
  }
  if (scopes_[*sidx].signals.contains(head) || scopes_[*sidx].arrays.contains(head) ||
      scopes_[*sidx].inout_aliases.contains(head)) {
    return std::nullopt;
  }

  // 2. IEEE 1800-2023 §23.8 upward hierarchical search through enclosing scopes.
  std::optional<size_t> walk = sidx;
  for (uint32_t guard = 0u; guard < 128u && walk.has_value(); ++guard) {
    const ScopeContext& sc = scopes_[*walk];
    if (sc.elab != nullptr && MatchesScopeName(*sc.elab, head)) {
      if (const auto rb = WalkDownHierarchical(scopes_, *walk, hsegs, 1u, node.member);
          rb.has_value()) {
        if (auto found = resolve_in_base(*rb); found.has_value()) {
          return std::move(*found);
        }
      }
    }
    if (*walk != *sidx) {
      if (const auto rb = WalkDownHierarchical(scopes_, *walk, hsegs, 0u, node.member);
          rb.has_value()) {
        if (auto found = resolve_in_base(*rb); found.has_value()) {
          return std::move(*found);
        }
      }
    }
    walk = sc.parent_ctx_idx;
  }

  // 3. IEEE 1800-2023 §23.6 rooted top-level module/instance lookup.
  for (size_t r = 0u; r < scopes_.size(); ++r) {
    if (!scopes_[r].parent_ctx_idx.has_value() && scopes_[r].elab != nullptr &&
        MatchesScopeName(*scopes_[r].elab, head)) {
      if (const auto rb = WalkDownHierarchical(scopes_, r, hsegs, 1u, node.member);
          rb.has_value()) {
        if (auto found = resolve_in_base(*rb); found.has_value()) {
          return std::move(*found);
        }
      }
    }
  }
  return std::nullopt;
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerHierarchicalXmrLvalue(
    const lang::MemberExpr& node, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    SourceLoc loc) const {
  (void)loc;
  if (!sidx.has_value() || node.base == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> hsegs;
  bool is_rooted = false;
  if (!CollectHierarchicalPath(*node.base, sidx, hsegs, is_rooted) || hsegs.empty()) {
    return std::nullopt;
  }

  auto resolve_lval = [&](const ResolvedHierBase& rb) -> std::optional<ir::IrLvalue> {
    const ScopeContext& tctx = scopes_[rb.scope_idx];
    const std::string key = rb.gen_tail.empty() ? node.member : (rb.gen_tail + "." + node.member);
    if (const auto sit = tctx.signals.find(key); sit != tctx.signals.end()) {
      const ir::SimSignal& s = design_.signals[sit->second.Index()];
      return ir::IrLvalue{
          .target = ir::SignalLval{.signal = sit->second, .slice = std::nullopt},
          .width = s.width,
          .is_signed = s.is_signed,
          .four_state = s.four_state,
          .is_real = s.is_real,
          .hvl_kind = s.hvl_kind,
          .class_id = s.class_id,
          .enum_id = s.enum_id,
      };
    }
    if (const auto arit = tctx.arrays.find(key); arit != tctx.arrays.end()) {
      const ir::SimArray& arr = design_.arrays[arit->second.Index()];
      return ir::IrLvalue{
          .target = ir::ArrayLval{.array = arit->second, .indices = {}, .slice = std::nullopt},
          .width = arr.elem_width,
          .is_signed = arr.elem_signed,
          .four_state = arr.elem_four_state,
      };
    }
    return std::nullopt;
  };

  if (is_rooted) {
    for (size_t r = 0u; r < scopes_.size(); ++r) {
      if (!scopes_[r].parent_ctx_idx.has_value() && scopes_[r].elab != nullptr &&
          MatchesScopeName(*scopes_[r].elab, hsegs[0])) {
        if (const auto rb = WalkDownHierarchical(scopes_, r, hsegs, 1u, node.member);
            rb.has_value()) {
          if (auto found = resolve_lval(*rb); found.has_value()) {
            return std::move(*found);
          }
        }
      }
    }
    return std::nullopt;
  }

  if (const auto rb = WalkDownHierarchical(scopes_, *sidx, hsegs, 0u, node.member);
      rb.has_value()) {
    if (auto found = resolve_lval(*rb); found.has_value()) {
      return std::move(*found);
    }
  }

  const std::string& head = hsegs[0];
  if (fb != nullptr && (fb->slot_by_name.contains(head) || fb->static_signals.contains(head))) {
    return std::nullopt;
  }
  if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
    const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
    if (cdef.field_index.contains(head) || cdef.static_fields.contains(head)) {
      return std::nullopt;
    }
  }
  if (scopes_[*sidx].signals.contains(head) || scopes_[*sidx].arrays.contains(head) ||
      scopes_[*sidx].inout_aliases.contains(head)) {
    return std::nullopt;
  }

  std::optional<size_t> walk = sidx;
  for (uint32_t guard = 0u; guard < 128u && walk.has_value(); ++guard) {
    const ScopeContext& sc = scopes_[*walk];
    if (sc.elab != nullptr && MatchesScopeName(*sc.elab, head)) {
      if (const auto rb = WalkDownHierarchical(scopes_, *walk, hsegs, 1u, node.member);
          rb.has_value()) {
        if (auto found = resolve_lval(*rb); found.has_value()) {
          return std::move(*found);
        }
      }
    }
    if (*walk != *sidx) {
      if (const auto rb = WalkDownHierarchical(scopes_, *walk, hsegs, 0u, node.member);
          rb.has_value()) {
        if (auto found = resolve_lval(*rb); found.has_value()) {
          return std::move(*found);
        }
      }
    }
    walk = sc.parent_ctx_idx;
  }

  for (size_t r = 0u; r < scopes_.size(); ++r) {
    if (!scopes_[r].parent_ctx_idx.has_value() && scopes_[r].elab != nullptr &&
        MatchesScopeName(*scopes_[r].elab, head)) {
      if (const auto rb = WalkDownHierarchical(scopes_, r, hsegs, 1u, node.member);
          rb.has_value()) {
        if (auto found = resolve_lval(*rb); found.has_value()) {
          return std::move(*found);
        }
      }
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
