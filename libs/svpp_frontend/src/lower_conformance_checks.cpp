/**
 * @file lower_conformance_checks.cpp
 * @brief `always_ff` single-driver validation and `foreach` dimension validation.
 */
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <numeric>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

ir::HvlKind RangeDimKindToHvlKind(lang::RangeDim::Kind k) noexcept;
bool CollectEnclosingLocalVarsForExpr(const lang::Stmt* stmt, const lang::IndexExpr* target,
                                      std::vector<const lang::VarDecl*>& out);
void PatchNestedHvlReadKinds(ir::IrExpr* expr, const std::vector<ir::HvlKind>& peeled_kinds,
                             ir::HvlKind target_elem_kind) noexcept;

ir::IrStmtPtr WrapAssocForeachStmt(ir::IrExprPtr first_call, ir::IrExprPtr next_call,
                                   ir::IrStmtPtr body, SourceLoc loc) {
  auto loop = std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::WhileIrStmt{
          .is_do_while = true, .cond = std::move(next_call), .body = std::move(body)},
      .loc = loc});
  return std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::IfIrStmt{.cond = std::move(first_call), .then_branch = std::move(loop)},
      .loc = loc});
}

ir::IrStmtPtr BuildForeachCacheBlock(uint32_t cache_slot, ir::HvlKind cache_hk,
                                     ir::IrExprPtr arr_e, ir::IrStmtPtr loop_body, SourceLoc loc) {
  ir::BlockIrStmt blk;
  blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
      .node = ir::AssignIrStmt{
          .lhs = ir::IrLvalue{.target = ir::LocalLval{.slot = cache_slot, .width = 64u},
                              .width = 64u,
                              .hvl_kind = cache_hk},
          .rhs = std::move(arr_e)},
      .loc = loc}));
  blk.stmts.push_back(std::move(loop_body));
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(blk), .loc = loc});
}

namespace {

bool IsKnownNonArrayType(const lang::ResolvedType& rt) {
  switch (rt.kind) {
    case lang::BaseTypeKind::kByte:
    case lang::BaseTypeKind::kShortint:
    case lang::BaseTypeKind::kInt:
    case lang::BaseTypeKind::kLongint:
    case lang::BaseTypeKind::kInteger:
    case lang::BaseTypeKind::kTime:
    case lang::BaseTypeKind::kReal:
    case lang::BaseTypeKind::kChandle:
    case lang::BaseTypeKind::kEvent:
    case lang::BaseTypeKind::kVirtualInterface:
    case lang::BaseTypeKind::kVoid:
      return rt.packed_dims.empty();
    case lang::BaseTypeKind::kNamed:
      return !rt.is_packed && rt.packed_dims.empty() && rt.struct_fields.empty();
    case lang::BaseTypeKind::kBit:
    case lang::BaseTypeKind::kLogic:
      return rt.packed_dims.empty() && rt.width <= 1u && rt.msb == 0 && rt.lsb == 0;
    default:
      return false;
  }
}

uint32_t CountExplicitPackedDims(const lang::ResolvedType& rt) {
  if (!rt.packed_dims.empty())
    return static_cast<uint32_t>(rt.packed_dims.size());
  // Predefined integer atom types (`int`, `byte`, `shortint`, `longint`, `integer`, `time`)
  // have no explicit packed range dimension for `foreach` (§12.7.3).
  if (rt.kind == lang::BaseTypeKind::kByte || rt.kind == lang::BaseTypeKind::kShortint ||
      rt.kind == lang::BaseTypeKind::kInt || rt.kind == lang::BaseTypeKind::kLongint ||
      rt.kind == lang::BaseTypeKind::kInteger || rt.kind == lang::BaseTypeKind::kTime ||
      rt.kind == lang::BaseTypeKind::kReal || rt.kind == lang::BaseTypeKind::kString ||
      rt.kind == lang::BaseTypeKind::kChandle || rt.kind == lang::BaseTypeKind::kEvent ||
      rt.kind == lang::BaseTypeKind::kVirtualInterface || rt.kind == lang::BaseTypeKind::kVoid ||
      (rt.kind == lang::BaseTypeKind::kNamed && !rt.is_packed && rt.struct_fields.empty()))
    return 0u;
  return (rt.width > 1u || rt.msb != 0 || rt.lsb != 0) ? 1u : 0u;
}

using SliceRange = FfSliceRange;
using BitRangeWrite = FfBitRangeWrite;
using ArrayElemWrite = FfArrayElemWrite;

bool IsNarrowI64Operand(const ir::SimDesign& design, const ir::IrExpr& e,
                        const ir::ProcessTemplate* tmpl = nullptr, uint32_t depth = 0u) noexcept {
  if (depth > 8u)
    return false;
  if (const auto* ce = std::get_if<ir::ConstExpr>(&e.node)) {
    if (!ce->value.IsKnown() || ce->is_real || ce->is_unsized_fill || ce->value.Width() > 64u)
      return false;
    const int64_t v =
        static_cast<int64_t>(ce->value.Resize(64u, ce->value.IsSigned()).ToU64().value_or(0));
    return v >= -(1LL << 30) && v <= (1LL << 30);
  }
  if (const auto* c = std::get_if<ir::CastIrExpr>(&e.node)) {
    if (c->operand == nullptr || c->to_real || c->to_string || c->to_string_id ||
        c->from_real_to_int || c->target_width != 64u || !c->target_signed.value_or(false))
      return false;
    if (const auto* sr = std::get_if<ir::SignalReadExpr>(&c->operand->node)) {
      if (tmpl != nullptr && ir::IsTemplateSignalSlot(sr->signal)) {
        const uint32_t slot = ir::TemplateSignalSlotIndex(sr->signal);
        for (const ir::TemplateSigSlotMeta& sm : tmpl->sig_slots) {
          if (sm.slot == slot) {
            return sm.width <= 32u;
          }
        }
        return false;
      }
      return sr->signal.IsValid() && sr->signal.Index() < design.signals.size() &&
             design.signals[sr->signal.Index()].width <= 32u;
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&c->operand->node))
      return lr->width <= 32u;
    return IsNarrowI64Operand(design, *c->operand, tmpl, depth + 1u);
  }
  if (depth == 0u) {
    if (const auto* b = std::get_if<ir::BinaryIrExpr>(&e.node))
      return b->lhs != nullptr && b->rhs != nullptr &&
             (b->op == ir::IrBinaryOp::kAdd || b->op == ir::IrBinaryOp::kSub) &&
             IsNarrowI64Operand(design, *b->lhs, tmpl, 1u) &&
             IsNarrowI64Operand(design, *b->rhs, tmpl, 1u);
  }
  return false;
}
bool IsMultipleOfStride(const ir::SimDesign& design, const ir::IrExpr& e, uint32_t stride,
                        const ir::ProcessTemplate* tmpl = nullptr, uint32_t depth = 0u) noexcept {
  if (stride == 0u || depth > 32u)
    return false;
  if (stride == 1u)
    return true;
  if (const auto* ce = std::get_if<ir::ConstExpr>(&e.node)) {
    if (!ce->value.IsKnown() || ce->is_real || ce->is_unsized_fill || ce->value.Width() > 64u) {
      return false;
    }
    if (ce->value.IsSigned()) {
      const auto sv = static_cast<int64_t>(ce->value.Resize(64u, true).ToU64().value_or(0));
      return (sv % static_cast<int64_t>(stride)) == 0;
    }
    const auto uv = ce->value.ToU64();
    return uv.has_value() && (*uv % stride) == 0u;
  }
  // Power-of-2 strides are closed under finite-width bit-vector +, -, *, unary -, and casts.
  if (std::has_single_bit(stride)) {
    if (const auto* b = std::get_if<ir::BinaryIrExpr>(&e.node)) {
      if (b->lhs == nullptr || b->rhs == nullptr) {
        return false;
      }
      if (b->op == ir::IrBinaryOp::kMul) {
        return IsMultipleOfStride(design, *b->lhs, stride, tmpl, depth + 1u) ||
               IsMultipleOfStride(design, *b->rhs, stride, tmpl, depth + 1u);
      }
      if (b->op == ir::IrBinaryOp::kAdd || b->op == ir::IrBinaryOp::kSub) {
        return IsMultipleOfStride(design, *b->lhs, stride, tmpl, depth + 1u) &&
               IsMultipleOfStride(design, *b->rhs, stride, tmpl, depth + 1u);
      }
      return false;
    }
    if (const auto* u = std::get_if<ir::UnaryIrExpr>(&e.node)) {
      return u->operand != nullptr &&
             (u->op == ir::IrUnaryOp::kPlus || u->op == ir::IrUnaryOp::kMinus) &&
             IsMultipleOfStride(design, *u->operand, stride, tmpl, depth + 1u);
    }
    if (const auto* c = std::get_if<ir::CastIrExpr>(&e.node)) {
      return c->operand != nullptr && !c->to_real && !c->to_string && !c->to_string_id &&
             !c->from_real_to_int && (c->target_width == 0u || c->target_width >= 64u) &&
             IsMultipleOfStride(design, *c->operand, stride, tmpl, depth + 1u);
    }
    return false;
  }
  // Non-power-of-2 strides: only accept overflow-free 64-bit signed multiply emitted by
  // BuildPackedBitLsbExpr (`narrow_i64 * ConstI64(m)` with `m % stride == 0`, `m <= 2^30`).
  if (const auto* b = std::get_if<ir::BinaryIrExpr>(&e.node);
      b != nullptr && b->op == ir::IrBinaryOp::kMul && b->lhs != nullptr && b->rhs != nullptr) {
    auto is_i64_stride_const = [&](const ir::IrExpr& ce_expr) -> bool {
      const auto* ce = std::get_if<ir::ConstExpr>(&ce_expr.node);
      if (ce == nullptr || !ce->value.IsKnown() || ce->is_real || ce->is_unsized_fill ||
          ce->value.Width() != 64u) {
        return false;
      }
      const auto sv = static_cast<int64_t>(ce->value.ToU64().value_or(0));
      return sv > 0 && sv <= (1LL << 30) && (sv % static_cast<int64_t>(stride)) == 0;
    };
    return (is_i64_stride_const(*b->rhs) && IsNarrowI64Operand(design, *b->lhs, tmpl)) ||
           (is_i64_stride_const(*b->lhs) && IsNarrowI64Operand(design, *b->rhs, tmpl));
  }
  return false;
}

}  // namespace

FfSliceRange ExtractWriteSliceRange(const ir::SimDesign& design,
                                    const ir::OptionalBox<ir::BitSliceTarget>& slice,
                                    uint32_t full_width, const ir::ProcessTemplate* tmpl) noexcept {
  const uint32_t max_hi = (full_width > 0u) ? (full_width - 1u) : 0u;
  SliceRange full{.lo = 0u, .hi = max_hi};
  if (!slice.has_value() || full_width == 0u) {
    return full;
  }
  std::array<const ir::BitSliceTarget*, 65u> chain{};
  size_t chain_len = 0u;
  for (const ir::BitSliceTarget* cur = &*slice; cur != nullptr; cur = cur->parent.get()) {
    if (chain_len >= chain.size()) {
      return full;
    }
    chain[chain_len++] = cur;
  }
  if (chain_len == 0u) {
    return full;
  }
  std::reverse(chain.begin(), chain.begin() + static_cast<std::ptrdiff_t>(chain_len));

  uint64_t clip_lo = 0u;
  uint64_t clip_hi = full_width;
  uint64_t base = 0u;
  size_t last_dyn = chain_len;
  bool seen_dyn = false;
  for (size_t i = 0u; i < chain_len; ++i) {
    const ir::BitSliceTarget* st = chain[i];
    if (st->width == 0u) {
      return full;
    }
    if (st->lsb_expr != nullptr) {
      seen_dyn = true;
      last_dyn = i;
    } else if (!seen_dyn) {
      const uint64_t stage_lo = base + static_cast<uint64_t>(st->lsb);
      const uint64_t stage_hi = stage_lo + static_cast<uint64_t>(st->width);
      clip_lo = std::max<uint64_t>(clip_lo, stage_lo);
      clip_hi = std::min<uint64_t>(clip_hi, stage_hi);
      base = stage_lo;
    }
  }
  if (!seen_dyn) {
    if (clip_lo >= clip_hi) {
      return full;
    }
    return SliceRange{.lo = static_cast<uint32_t>(clip_lo),
                      .hi = static_cast<uint32_t>(clip_hi - 1u)};
  }
  SliceRange res = full;
  if (clip_lo < clip_hi) {
    res.lo = static_cast<uint32_t>(clip_lo);
    res.hi = static_cast<uint32_t>(clip_hi - 1u);
  }
  if (last_dyn + 1u < chain_len) {
    const uint32_t stride = chain[last_dyn]->width;
    bool aligned = (stride > 0u);
    for (size_t k = 0u; aligned && k <= last_dyn; ++k) {
      const ir::BitSliceTarget* st = chain[k];
      aligned = (st->lsb_expr != nullptr) ? IsMultipleOfStride(design, *st->lsb_expr, stride, tmpl)
                                          : ((st->lsb % stride) == 0u);
    }
    if (aligned) {
      uint64_t in_clip_lo = 0u;
      uint64_t in_clip_hi = stride;
      uint64_t in_base = 0u;
      for (size_t k = last_dyn + 1u; k < chain_len; ++k) {
        const ir::BitSliceTarget* st = chain[k];
        const uint64_t s_lo = in_base + static_cast<uint64_t>(st->lsb);
        const uint64_t s_hi = s_lo + static_cast<uint64_t>(st->width);
        in_clip_lo = std::max<uint64_t>(in_clip_lo, s_lo);
        in_clip_hi = std::min<uint64_t>(in_clip_hi, s_hi);
        in_base = s_lo;
      }
      if (in_clip_lo < in_clip_hi && in_clip_hi <= stride) {
        res.stride = stride;
        res.in_lo = static_cast<uint32_t>(in_clip_lo);
        res.in_hi = static_cast<uint32_t>(in_clip_hi - 1u);
      }
    }
  }
  return res;
}

namespace {

bool SliceRangesOverlap(const SliceRange& a, const SliceRange& b) noexcept {
  if (a.lo > b.hi || b.lo > a.hi) {
    return false;
  }
  if (a.stride > 0u && b.stride > 0u) {
    const uint32_t g = std::gcd(a.stride, b.stride);
    if (g > 0u && (a.in_lo / g) == (a.in_hi / g) && (b.in_lo / g) == (b.in_hi / g)) {
      if ((a.in_lo % g) > (b.in_hi % g) || (b.in_lo % g) > (a.in_hi % g)) {
        return false;
      }
    }
    return true;
  }
  if (a.stride == 0u && b.stride > 0u) {
    return !((a.lo / b.stride) == (a.hi / b.stride) &&
             ((a.lo % b.stride) > b.in_hi || b.in_lo > (a.hi % b.stride)));
  }
  if (b.stride == 0u && a.stride > 0u) {
    return !((b.lo / a.stride) == (b.hi / a.stride) &&
             ((b.lo % a.stride) > a.in_hi || a.in_lo > (b.hi % a.stride)));
  }
  return true;
}

void CollectProcessLvalDrivers(
    const ir::SimDesign& design, const ir::IrLvalue& lv, uint32_t proc_idx, ir::SimProcessKind kind,
    SourceLoc loc, std::unordered_map<size_t, std::vector<BitRangeWrite>>& sig_writes,
    std::unordered_map<size_t, std::vector<ArrayElemWrite>>& arr_writes) {
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (!target.signal.IsValid() || target.signal.Index() >= design.signals.size()) {
            return;
          }
          const ir::SimSignal& s = design.signals[target.signal.Index()];
          sig_writes[target.signal.Index()].push_back(BitRangeWrite{
              .proc_idx = proc_idx,
              .kind = kind,
              .slice = ExtractWriteSliceRange(design, target.slice, s.width),
              .loc = loc,
          });
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ArrayLval>>) {
          if (!target || !target->array.IsValid() || target->array.Index() >= design.arrays.size())
            return;
          const auto& al = *target;
          const ir::SimArray& arr = design.arrays[al.array.Index()];
          std::vector<std::optional<int64_t>> const_idxs;
          const_idxs.reserve(al.indices.size());
          for (const ir::IrExprPtr& idx_e : al.indices) {
            std::optional<int64_t> ci;
            if (idx_e != nullptr) {
              if (const auto* ce = std::get_if<ir::ConstExpr>(&idx_e->node);
                  ce != nullptr && ce->value.IsKnown()) {
                ci = static_cast<int64_t>(
                    ce->value.Resize(64, ce->value.IsSigned()).ToU64().value_or(0));
              }
            }
            const_idxs.push_back(ci);
          }
          arr_writes[al.array.Index()].push_back(ArrayElemWrite{
              .proc_idx = proc_idx,
              .kind = kind,
              .const_indices = std::move(const_idxs),
              .elem_slice = ExtractWriteSliceRange(design, al.slice, arr.elem_width),
              .loc = loc,
          });
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& part : target.parts) {
            CollectProcessLvalDrivers(design, part, proc_idx, kind, loc, sig_writes, arr_writes);
          }
        }
      },
      lv.target);
}

void CollectProcessStmtDrivers(
    const ir::SimDesign& design, const ir::IrStmt& stmt, uint32_t proc_idx, ir::SimProcessKind kind,
    std::unordered_set<uint32_t>& visited_subs,
    std::unordered_map<size_t, std::vector<BitRangeWrite>>& sig_writes,
    std::unordered_map<size_t, std::vector<ArrayElemWrite>>& arr_writes) {
  auto visit = [&](const ir::IrStmtPtr& st) {
    if (st != nullptr) {
      CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes, arr_writes);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : node.stmts) {
            visit(st);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (!node.is_deposit) {
            CollectProcessLvalDrivers(design, node.lhs, proc_idx, kind, stmt.loc, sig_writes,
                                      arr_writes);
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          visit(node.then_branch);
          visit(node.else_branch);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& arm : node.items) {
            visit(arm.body);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : node.init) {
            visit(st);
          }
          visit(node.body);
          for (const ir::IrStmtPtr& st : node.step) {
            visit(st);
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::WaitCondIrStmt>) {
          visit(node.body);
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const ir::IrStmtPtr& br : node.branches) {
            visit(br);
          }
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          if (node.subprogram_id < design.subprograms.size() &&
              visited_subs.insert(node.subprogram_id).second) {
            for (const ir::IrStmtPtr& st : design.subprograms[node.subprogram_id].body) {
              visit(st);
            }
          }
          for (const auto& lv : node.arg_lvals) {
            if (lv.has_value()) {
              CollectProcessLvalDrivers(design, *lv, proc_idx, kind, stmt.loc, sig_writes,
                                        arr_writes);
            }
          }
        }
      },
      stmt.node);
}

}  // namespace

Status Lowerer::ValidateAlwaysFfMultiDrivers() const {
  std::unordered_map<size_t, std::vector<BitRangeWrite>> sig_writes;
  std::unordered_map<size_t, std::vector<ArrayElemWrite>> arr_writes;

  auto add_net_target = [&](const std::optional<ir::NetDriverTarget>& nt, uint32_t pidx,
                            ir::SimProcessKind kind, SourceLoc loc) {
    if (!nt || !nt->net.IsValid() || nt->net.Index() >= design_.nets.size())
      return;
    const SignalId sid = design_.nets[nt->net.Index()].signal;
    if (!sid.IsValid() || sid.Index() >= design_.signals.size())
      return;
    const uint32_t lo = nt->slice_lsb;
    sig_writes[sid.Index()].push_back(BitRangeWrite{
        .proc_idx = pidx,
        .kind = kind,
        .slice = SliceRange{.lo = lo, .hi = lo + std::max<uint32_t>(1u, nt->width) - 1u},
        .loc = loc,
    });
  };
  for (size_t pi = 0; pi < design_.processes.size(); ++pi) {
    if (var_init_proc_ids_.contains(static_cast<uint32_t>(pi)))
      continue;
    const ir::SimProcess& proc = design_.processes[pi];
    const auto pidx = static_cast<uint32_t>(pi);
    std::unordered_set<uint32_t> visited_subs;
    if (proc.body != nullptr)
      CollectProcessStmtDrivers(design_, *proc.body, pidx, proc.kind, visited_subs, sig_writes,
                                arr_writes);
    add_net_target(proc.cont_net_target, pidx, proc.kind, proc.loc);
    if (proc.gate_spec.has_value()) {
      add_net_target(proc.gate_spec->net_target, pidx, proc.kind, proc.loc);
      if (proc.gate_spec->direct_target.has_value())
        CollectProcessLvalDrivers(design_, *proc.gate_spec->direct_target, pidx, proc.kind,
                                  proc.loc, sig_writes, arr_writes);
    }
  }
  CollectTemplatedAlwaysFfDrivers(sig_writes, arr_writes);
  auto report_multi = [&](std::string_view kind_str, std::string_view name,
                          SourceLoc loc) -> Status {
    const Error err =
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("{} '{}' driven by always_ff cannot be driven by another process "
                                "(IEEE 1800-2023 §9.2.2.4)",
                                kind_str, name),
                    loc);
    if (!Recovering())
      return std::unexpected(err);
    RecordLowerError(err);
    return OkStatus();
  };
  for (const auto& [sig_idx, writes] : sig_writes) {
    if (sig_idx >= design_.signals.size() || writes.size() < 2u)
      continue;
    bool reported = false;
    for (size_t i = 0; i < writes.size() && !reported; ++i) {
      if (writes[i].kind != ir::SimProcessKind::kAlwaysFf)
        continue;
      for (size_t j = 0; j < writes.size(); ++j) {
        if (writes[i].proc_idx == writes[j].proc_idx ||
            !SliceRangesOverlap(writes[i].slice, writes[j].slice))
          continue;
        SVPP_RETURN_IF_ERROR(report_multi("variable", design_.signals[sig_idx].name,
                                          writes[j].loc.IsKnown() ? writes[j].loc : writes[i].loc));
        reported = true;
        break;
      }
    }
  }
  for (const auto& [arr_idx, writes] : arr_writes) {
    if (arr_idx >= design_.arrays.size() || writes.size() < 2u)
      continue;
    bool reported = false;
    for (size_t i = 0; i < writes.size() && !reported; ++i) {
      if (writes[i].kind != ir::SimProcessKind::kAlwaysFf)
        continue;
      for (size_t j = 0; j < writes.size(); ++j) {
        if (writes[i].proc_idx == writes[j].proc_idx ||
            !SliceRangesOverlap(writes[i].elem_slice, writes[j].elem_slice))
          continue;
        bool idx_disjoint = false;
        const size_t n_dims =
            std::min(writes[i].const_indices.size(), writes[j].const_indices.size());
        for (size_t d = 0u; d < n_dims; ++d) {
          if (writes[i].const_indices[d].has_value() && writes[j].const_indices[d].has_value() &&
              *writes[i].const_indices[d] != *writes[j].const_indices[d]) {
            idx_disjoint = true;
            break;
          }
        }
        if (idx_disjoint)
          continue;
        SVPP_RETURN_IF_ERROR(report_multi("array", design_.arrays[arr_idx].name,
                                          writes[j].loc.IsKnown() ? writes[j].loc : writes[i].loc));
        reported = true;
        break;
      }
    }
  }
  return OkStatus();
}

Status Lowerer::ValidateForeachTargetDims(const lang::ForeachStmt& node, std::optional<size_t> sidx,
                                          const LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                          SourceLoc loc) const {
  if (node.array_expr == nullptr || node.loop_vars.empty())
    return OkStatus();
  // Full recursive receiver peeling and exact N-D dimension count validation (including
  // trailing omitted loop vars, chained member/index/call/slice receivers, 3D+ containers,
  // and string leaf elements) are performed directly in `LowerForeachStmt`.
  // Here we preserve fast early rejection for direct non-iterable scalar identifiers.
  (void)pkg_ctx;
  if (const auto* id = std::get_if<lang::IdentExpr>(&node.array_expr->node);
      id != nullptr && id->scope_chain.empty() && id->package_scope.empty()) {
    auto reject_scalar = [&]() -> Status {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          "foreach target is not an array or iterable type (IEEE 1800-2023 §12.7.3)", loc));
    };
    auto check_non_iter = [&](ir::HvlKind hk, const lang::ResolvedType* rt, uint32_t w,
                              bool is_real) -> std::optional<bool> {
      if (IsContainerHvlKind(hk) || hk == ir::HvlKind::kFixedArrayRef)
        return false;
      if (IsScalarHandleHvlKind(hk))
        return true;
      if (rt != nullptr && (CountExplicitPackedDims(*rt) > 0u || !rt->struct_fields.empty()))
        return false;
      if (rt != nullptr && IsKnownNonArrayType(*rt))
        return true;
      if (is_real || w <= 1u)
        return true;
      return std::nullopt;
    };
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name);
          lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
        const auto& lm = (*fb->slots)[lit->second];
        const auto tit = fb->type_by_name.find(id->name);
        if (check_non_iter(lm.hvl_kind, tit != fb->type_by_name.end() ? &tit->second : nullptr,
                           lm.width, lm.is_real) == true)
          return reject_scalar();
        return OkStatus();
      }
      if (fb->static_arrays.contains(id->name))
        return OkStatus();
      if (const auto stit = fb->static_signals.find(id->name);
          stit != fb->static_signals.end() && stit->second.Index() < design_.signals.size()) {
        const auto& s = design_.signals[stit->second.Index()];
        const auto tit = fb->static_types.find(id->name);
        if (check_non_iter(s.hvl_kind, tit != fb->static_types.end() ? &tit->second : nullptr,
                           s.width, s.is_real) == true)
          return reject_scalar();
        return OkStatus();
      }
    }
    if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
      const auto& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        const auto& fm = cdef.fields[fit->second];
        if (!fm.is_array && fm.unpacked_dims.empty() && fm.packed_dim_count == 0u &&
            !IsContainerHvlKind(fm.hvl_kind) &&
            (fm.hvl_kind != ir::HvlKind::kNone || fm.is_real || fm.width <= 1u))
          return reject_scalar();
        return OkStatus();
      }
    }
    if (sidx.has_value() && !LookupFrameArray(*sidx, id->name, fb).has_value()) {
      if (const auto sig = LookupScopeSignal(*sidx, id->name)) {
        const auto& s = design_.signals[sig->Index()];
        if (check_non_iter(s.hvl_kind, LookupScopeSignalType(*sidx, id->name), s.width,
                           s.is_real) == true)
          return reject_scalar();
      }
    }
  }
  return OkStatus();
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerNestedHvlIndexLval(const lang::IndexExpr& ix,
                                                                        std::optional<size_t> sidx,
                                                                        LocalFrameBuilder* fb,
                                                                        SourceLoc loc) {
  if (!ix.base || !std::holds_alternative<lang::IndexExpr>(ix.base->node))
    return std::nullopt;
  size_t depth = 1u;
  const lang::Expr* root_e = ix.base.get();
  while (const auto* nix = root_e ? std::get_if<lang::IndexExpr>(&root_e->node) : nullptr) {
    if (!nix->base)
      break;
    ++depth;
    root_e = nix->base.get();
  }
  const auto* oid = root_e ? std::get_if<lang::IdentExpr>(&root_e->node) : nullptr;
  if (!oid) return std::nullopt;
  const bool unqual = oid->scope_chain.empty() && oid->package_scope.empty();
  ir::HvlKind nested_hk = ir::HvlKind::kNone, next_hk = ir::HvlKind::kNone;
  std::vector<ir::HvlKind> peeled_kinds;
  size_t total_udims = 0u;
  uint32_t ew = 32u;
  bool esg = true, e4 = false, estr = false, ereal = false, found = false;
  ClassId cid = ClassId::Invalid();
  auto from_meta = [&](const auto& m) {
    nested_hk = next_hk = m.hvl_elem_kind, ew = m.hvl_elem_width, esg = m.hvl_elem_signed;
    e4 = m.hvl_elem_four_state, estr = m.hvl_elem_is_string, ereal = m.hvl_elem_is_real;
    cid = m.class_id, found = true;
  };
  auto apply_dim_seq = [&](const lang::CompactVector<lang::RangeDim>* vd,
                           const lang::CompactVector<lang::RangeDim>* td,
                           const lang::ResolvedType* rt) {
    const size_t nv = vd ? vd->size() : 0u;
    const size_t nt_ast = td ? td->size() : 0u;
    const bool use_rt = (rt && rt->unpacked_dims.size() > nt_ast);
    const size_t nt = use_rt ? rt->unpacked_dims.size() : nt_ast;
    const size_t tot = nv + nt;
    if (tot == 0u)
      return;
    total_udims = std::max(total_udims, tot);
    auto kind_at = [&](size_t idx) -> ir::HvlKind {
      if (idx < nv)
        return RangeDimKindToHvlKind((*vd)[idx].kind);
      return use_rt ? RangeDimKindToHvlKind(rt->unpacked_dims[idx - nv].kind)
                    : RangeDimKindToHvlKind((*td)[idx - nv].kind);
    };
    peeled_kinds.clear();
    for (size_t i = 0u; i + 1u < depth && i < tot; ++i)
      peeled_kinds.push_back(kind_at(i));
    if (depth <= tot)
      nested_hk = kind_at(depth - 1u);
    if (depth < tot)
      next_hk = kind_at(depth);
  };
  auto find_local_decl = [&](const lang::CompactVector<lang::RangeDim>*& vdims,
                             const lang::DataType*& vdt) {
    std::vector<const lang::VarDecl*> decls;
    auto scan = [&]() {
      for (auto it = decls.rbegin(); it != decls.rend(); ++it)
        if ((*it)->name == oid->name) { vdims = &(*it)->unpacked_dims, vdt = &(*it)->type; return true; }
      return false;
    };
    if (fb->subprogram != nullptr) {
      for (const auto& st : fb->subprogram->body)
        if (CollectEnclosingLocalVarsForExpr(st.get(), &ix, decls)) break;
      if (scan()) return;
      for (const auto& lv : fb->subprogram->local_vars)
        if (lv.name == oid->name) { vdims = &lv.unpacked_dims, vdt = &lv.type; return; }
      for (const auto& arg : fb->subprogram->args)
        if (arg.name == oid->name) { vdims = &arg.unpacked_dims, vdt = &arg.type; return; }
    } else if (sidx && scopes_[*sidx].elab) {
      for (const auto* proc : scopes_[*sidx].elab->Processes())
        if (proc && CollectEnclosingLocalVarsForExpr(proc->body.get(), &ix, decls)) break;
      scan();
    }
  };
  auto apply_local = [&](const std::unordered_map<std::string, lang::ResolvedType>& tmap) {
    if (total_udims < 2u) return;
    const lang::CompactVector<lang::RangeDim>* vdims = nullptr;
    const lang::DataType* vdt = nullptr;
    find_local_decl(vdims, vdt);
    const auto tit = tmap.find(oid->name);
    apply_dim_seq(vdims, vdt ? LookupTypedefUnpackedDims(*vdt, sidx) : nullptr,
                  tit != tmap.end() ? &tit->second : nullptr);
  };
  auto apply_cfd = [&](const std::vector<ir::ClassFieldDim>& ud) {
    if (ud.empty()) return;
    total_udims = std::max(total_udims, ud.size()), peeled_kinds.clear();
    for (size_t i = 0u; i + 1u < depth && i < ud.size(); ++i) peeled_kinds.push_back(ud[i].kind);
    if (depth <= ud.size()) nested_hk = ud[depth - 1u].kind;
    if (depth < ud.size()) next_hk = ud[depth].kind;
  };
  auto from_sig = [&](SignalId sid) {
    from_meta(design_.signals[sid.Index()]);
    if (const auto d = sig_unpacked_dim_count_.find(sid.raw); d != sig_unpacked_dim_count_.end())
      total_udims = d->second;
    if (const auto uit = design_.signal_unpacked_dims.find(sid.raw);
        uit != design_.signal_unpacked_dims.end())
      apply_cfd(uit->second);
  };
  if (unqual && fb) {
    if (const auto lit = fb->slot_by_name.find(oid->name); lit != fb->slot_by_name.end()) {
      const auto& lm = (*fb->slots)[lit->second];
      from_meta(lm);
      if (const auto d = fb->slot_unpacked_dims.find(lit->second); d != fb->slot_unpacked_dims.end())
        total_udims = d->second;
      if (!lm.unpacked_dims.empty()) apply_cfd(lm.unpacked_dims);
      else apply_local(fb->type_by_name);
    } else if (const auto stit = fb->static_signals.find(oid->name);
               stit != fb->static_signals.end()) {
      from_sig(stit->second);
      if (const auto d = fb->static_sig_unpacked_dims.find(stit->second.raw);
          d != fb->static_sig_unpacked_dims.end())
        total_udims = std::max<size_t>(total_udims, d->second);
      if (!design_.signal_unpacked_dims.contains(stit->second.raw)) apply_local(fb->static_types);
    }
  }
  if (unqual && !found && current_class_.IsValid() &&
      current_class_.Index() < design_.classes.size()) {
    const auto& cdef = design_.classes[current_class_.Index()];
    if (cdef.field_index.contains(oid->name)) return std::nullopt;
    if (const auto sf = cdef.static_fields.find(oid->name); sf != cdef.static_fields.end())
      from_sig(sf->second);
  }
  if (!unqual && !found)
    if (const auto ssid = LookupScopedStaticHvlSignal(*oid, sidx); ssid.has_value()) from_sig(*ssid);
  if (unqual && !found && sidx) {
    if (const auto sid = LookupScopeSignal(*sidx, oid->name); sid.has_value()) {
      const auto& sig = design_.signals[sid->Index()];
      from_sig(*sid);
      if (scopes_[*sidx].elab && !design_.signal_unpacked_dims.contains(sid->raw))
        for (const auto& es : scopes_[*sidx].elab->Signals())
          if (es.name == sig.name) {
            const size_t n1 = es.unpacked_dims.size(), n2 = es.type.unpacked_dims.size(), tot = n1 + n2;
            total_udims = std::max(total_udims, tot), peeled_kinds.clear();
            auto k_at = [&](size_t i) {
              return RangeDimKindToHvlKind(i < n1 ? es.unpacked_dims[i].kind
                                                  : es.type.unpacked_dims[i - n1].kind);
            };
            for (size_t i = 0u; i + 1u < depth && i < tot; ++i) peeled_kinds.push_back(k_at(i));
            if (depth <= tot) nested_hk = k_at(depth - 1u);
            if (depth < tot) next_hk = k_at(depth);
            break;
          }
    }
  }
  if (!found && !HasInnerNonPackageBinding(*oid, sidx, fb))
    if (const auto psid = LookupPackageGlobalSignal(*oid, sidx, fb, loc); psid.has_value()) {
      from_sig(*psid);
      if (!design_.signal_unpacked_dims.contains(psid->raw)) {
        const lang::CompactVector<lang::RangeDim>* pdims = nullptr;
        const lang::DataType* pdt = nullptr;
        std::string pkg_nm;
        if (const auto pvit = pkg_var_ast_types_.find(psid->raw); pvit != pkg_var_ast_types_.end()) {
          pdt = pvit->second.first, pkg_nm = pvit->second.second;
          if (const auto pdit = elab_.packages.find(pkg_nm); pdit != elab_.packages.end() && pdit->second)
            for (const auto& it : pdit->second->items)
              if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd && vd->name == oid->name) {
                pdims = &vd->unpacked_dims; break;
              }
        }
        const ScopedPkgCtx pg(current_pkg_ctx_, !pkg_nm.empty() ? pkg_nm : current_pkg_ctx_);
        apply_dim_seq(pdims, pdt ? LookupTypedefUnpackedDims(*pdt, std::nullopt) : nullptr,
                      FindPkgSignalType(*psid));
      }
    }
  if (!found || !IsContainerHvlKind(nested_hk) || !((total_udims > 0u) ? (depth <= total_udims) : (depth == 2u)))
    return std::nullopt;
  auto he = LowerExpr(*ix.base, sidx, fb, nullptr, current_pkg_ctx_);
  if (!he) return Result<ir::IrLvalue>(std::unexpected(std::move(he).error()));
  PatchNestedHvlReadKinds(he->get(), peeled_kinds, nested_hk);
  auto ke = LowerExpr(*ix.index, sidx, fb, nullptr, current_pkg_ctx_);
  if (!ke) return Result<ir::IrLvalue>(std::unexpected(std::move(ke).error()));
  const bool more = (total_udims > depth), is_str = (nested_hk == ir::HvlKind::kString);
  const bool is_cls = !more && !is_str && cid.IsValid(), is_estr = !more && !is_str && estr;
  const bool is_hdl = more || is_cls || is_estr;
  const ir::HvlKind out_hk = is_str ? ir::HvlKind::kNone
                                    : (more ? next_hk : (is_estr ? ir::HvlKind::kString
                                                                 : (is_cls ? ir::HvlKind::kClassObject
                                                                           : ir::HvlKind::kNone)));
  return Result<ir::IrLvalue>(ir::IrLvalue{
      .target = std::make_unique<ir::HvlIndexLval>(ir::HvlIndexLval{
          .handle_expr = std::move(*he), .kind = nested_hk,
          .elem_is_real = !is_str && !more && ereal, .key_expr = std::move(*ke)}),
      .width = is_str ? 8u : (is_hdl ? 64u : ew), .is_signed = !(is_str || is_hdl) && esg,
      .four_state = !(is_str || is_hdl) && e4, .is_real = !is_str && !more && ereal,
      .hvl_kind = out_hk, .class_id = is_cls ? cid : ClassId::Invalid()});
}

}  // namespace svpp::frontend::detail
