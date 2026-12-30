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
    case lang::BaseTypeKind::kVoid:
      return rt.packed_dims.empty();
    case lang::BaseTypeKind::kBit:
    case lang::BaseTypeKind::kLogic:
      return rt.packed_dims.empty() && rt.width <= 1u && rt.msb == 0 && rt.lsb == 0;
    default:
      return false;
  }
}

uint32_t CountExplicitPackedDims(const lang::ResolvedType& rt) {
  if (!rt.packed_dims.empty()) {
    return static_cast<uint32_t>(rt.packed_dims.size());
  }
  // Predefined integer atom types (`int`, `byte`, `shortint`, `longint`, `integer`, `time`)
  // have no explicit packed range dimension for `foreach` (§12.7.3).
  if (rt.kind == lang::BaseTypeKind::kByte || rt.kind == lang::BaseTypeKind::kShortint ||
      rt.kind == lang::BaseTypeKind::kInt || rt.kind == lang::BaseTypeKind::kLongint ||
      rt.kind == lang::BaseTypeKind::kInteger || rt.kind == lang::BaseTypeKind::kTime ||
      rt.kind == lang::BaseTypeKind::kReal || rt.kind == lang::BaseTypeKind::kString ||
      rt.kind == lang::BaseTypeKind::kChandle || rt.kind == lang::BaseTypeKind::kEvent ||
      rt.kind == lang::BaseTypeKind::kVoid) {
    return 0u;
  }
  if (rt.width > 1u || rt.msb != 0 || rt.lsb != 0) {
    return 1u;
  }
  return 0u;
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
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : node.stmts) {
            if (st != nullptr) {
              CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectProcessLvalDrivers(design, node.lhs, proc_idx, kind, stmt.loc, sig_writes,
                                    arr_writes);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (node.then_branch != nullptr) {
            CollectProcessStmtDrivers(design, *node.then_branch, proc_idx, kind, visited_subs,
                                      sig_writes, arr_writes);
          }
          if (node.else_branch != nullptr) {
            CollectProcessStmtDrivers(design, *node.else_branch, proc_idx, kind, visited_subs,
                                      sig_writes, arr_writes);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& arm : node.items) {
            if (arm.body != nullptr) {
              CollectProcessStmtDrivers(design, *arm.body, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : node.init) {
            if (st != nullptr) {
              CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
          if (node.body != nullptr) {
            CollectProcessStmtDrivers(design, *node.body, proc_idx, kind, visited_subs, sig_writes,
                                      arr_writes);
          }
          for (const ir::IrStmtPtr& st : node.step) {
            if (st != nullptr) {
              CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::WaitCondIrStmt>) {
          if (node.body != nullptr) {
            CollectProcessStmtDrivers(design, *node.body, proc_idx, kind, visited_subs, sig_writes,
                                      arr_writes);
          }
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const ir::IrStmtPtr& br : node.branches) {
            if (br != nullptr) {
              CollectProcessStmtDrivers(design, *br, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          if (node.subprogram_id < design.subprograms.size() &&
              visited_subs.insert(node.subprogram_id).second) {
            for (const ir::IrStmtPtr& st : design.subprograms[node.subprogram_id].body) {
              if (st != nullptr) {
                CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes,
                                          arr_writes);
              }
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
  const size_t nvars = node.loop_vars.size();
  std::optional<size_t> max_dims;
  size_t prefix_depth = 0u;
  const lang::Expr* target_e = node.array_expr.get();
  while (const auto* ix = std::get_if<lang::IndexExpr>(&target_e->node)) {
    if (ix->base == nullptr)
      break;
    ++prefix_depth;
    target_e = ix->base.get();
  }

  auto field_max_dims = [](const ir::ClassFieldMeta& fm) -> std::optional<size_t> {
    if (!fm.unpacked_dims.empty())
      return fm.unpacked_dims.size() + fm.packed_dim_count;
    if (fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
        fm.hvl_kind == ir::HvlKind::kDynArray || fm.hvl_kind == ir::HvlKind::kAssocArray ||
        fm.hvl_kind == ir::HvlKind::kString)
      return ((fm.hvl_elem_kind != ir::HvlKind::kNone) ? 2u : 1u) + fm.packed_dim_count;
    if (fm.packed_dim_count > 0u)
      return fm.packed_dim_count;
    if (fm.hvl_kind != ir::HvlKind::kNone || fm.is_real || fm.width <= 1u)
      return 0u;
    return std::nullopt;
  };

  auto is_iter_hvl = [](ir::HvlKind k) noexcept {
    return k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray ||
           k == ir::HvlKind::kAssocArray || k == ir::HvlKind::kString ||
           k == ir::HvlKind::kFixedArrayRef;
  };
  auto is_non_iter_hvl = [](ir::HvlKind k) noexcept {
    return k == ir::HvlKind::kClassObject || k == ir::HvlKind::kSemaphore ||
           k == ir::HvlKind::kMailbox || k == ir::HvlKind::kEvent;
  };
  auto eval_hvl_or_type_dims = [&](ir::HvlKind hk, ir::HvlKind ek, size_t explicit_udims,
                                   const lang::ResolvedType* rt) -> std::optional<size_t> {
    if (is_iter_hvl(hk)) {
      const size_t udims =
          explicit_udims > 0u ? explicit_udims : (ek != ir::HvlKind::kNone ? 2u : 1u);
      return udims + (rt ? CountExplicitPackedDims(*rt) : 0u);
    }
    if (is_non_iter_hvl(hk))
      return 0u;
    if (rt != nullptr) {
      const uint32_t pd = CountExplicitPackedDims(*rt);
      if (pd > 0u || IsKnownNonArrayType(*rt))
        return pd;
    }
    return std::nullopt;
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&target_e->node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name);
          lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        const auto dit = fb->slot_unpacked_dims.find(lit->second);
        const auto tit = fb->type_by_name.find(id->name);
        max_dims = eval_hvl_or_type_dims(lm.hvl_kind, lm.hvl_elem_kind,
                                         dit != fb->slot_unpacked_dims.end() ? dit->second : 0u,
                                         tit != fb->type_by_name.end() ? &tit->second : nullptr);
      } else if (const auto stit = fb->static_signals.find(id->name);
                 stit != fb->static_signals.end() &&
                 stit->second.Index() < design_.signals.size()) {
        const ir::SimSignal& s = design_.signals[stit->second.Index()];
        const auto dit = fb->static_sig_unpacked_dims.find(stit->second.raw);
        const auto tit = fb->static_types.find(id->name);
        max_dims =
            eval_hvl_or_type_dims(s.hvl_kind, s.hvl_elem_kind,
                                  dit != fb->static_sig_unpacked_dims.end() ? dit->second : 0u,
                                  tit != fb->static_types.end() ? &tit->second : nullptr);
      }
    }
    if (!max_dims.has_value() && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end())
        max_dims = field_max_dims(cdef.fields[fit->second]);
    }
    if (!max_dims.has_value() && sidx.has_value()) {
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        size_t total = design_.arrays[aid->Index()].dims.size();
        if (fb != nullptr && fb->static_arrays.contains(id->name)) {
          if (const auto tit = fb->static_types.find(id->name); tit != fb->static_types.end())
            total += CountExplicitPackedDims(tit->second);
        } else if (const auto* art = LookupScopeArrayElemType(*sidx, id->name)) {
          total += CountExplicitPackedDims(*art);
        }
        max_dims = total;
      } else if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        const ir::SimSignal& s = design_.signals[sig->Index()];
        size_t udims = 0u;
        if (is_iter_hvl(s.hvl_kind) && scopes_[*sidx].elab != nullptr) {
          for (const lang::ElaboratedSignal& es : scopes_[*sidx].elab->Signals())
            if (es.name == s.name && !es.unpacked_dims.empty()) {
              udims = es.unpacked_dims.size();
              break;
            }
        }
        max_dims = eval_hvl_or_type_dims(s.hvl_kind, s.hvl_elem_kind, udims,
                                         LookupScopeSignalType(*sidx, id->name));
        if (!max_dims.has_value())
          max_dims = (s.width <= 1u || s.is_real) ? 0u : 1u;
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&target_e->node);
             mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    if (cdef == nullptr)
      cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    if (cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end())
        max_dims = field_max_dims(cdef->fields[fit->second]);
    }
    if (!max_dims.has_value()) {
      if (const auto ch = TryResolveStructMemberChain(*target_e, sidx, fb);
          ch.has_value() && ch->leaf_field != nullptr) {
        const auto& lf = *ch->leaf_field;
        const uint32_t ew = (!lf.unpacked_dims.empty() && lf.packed_elem_width > 0u)
                                ? lf.packed_elem_width
                                : lf.width;
        size_t pdims = lf.packed_dims.size();
        if (!lf.packed_dims.empty() && lf.is_packed && !lf.sub_fields.empty()) {
          uint64_t prod = 1u;
          for (const auto& [hi, lo] : lf.packed_dims) {
            const uint64_t sp = static_cast<uint64_t>(hi >= lo ? int64_t{hi} - lo : int64_t{lo} - hi) + 1u;
            if (sp == 0u || prod > static_cast<uint64_t>(ew) / sp) { prod = 0u; break; }
            prod *= sp;
          }
          if (prod > 0u && ew > prod && (ew % prod) == 0u)
            ++pdims;
        } else if (lf.packed_dims.empty() && lf.is_packed && !lf.is_real && !lf.is_void &&
                   !lf.is_string && ew > 1u) {
          pdims = 1u;
        }
        max_dims = (lf.unpacked_dims.empty() && lf.is_string) ? 1u : (lf.unpacked_dims.size() + pdims);
      }
    }
  }
  if (!max_dims.has_value()) {
    if (const auto assoc = TryResolveAssocArrayExpr(*target_e, sidx, fb, pkg_ctx);
        assoc.has_value())
      max_dims = (assoc->elem_kind != ir::HvlKind::kNone) ? 2u : 1u;
  }
  if (!max_dims.has_value()) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&target_e->node); id != nullptr) {
      std::vector<std::pair<int64_t, int64_t>> bounds;
      if (TryResolveConstArrayForeachDims(*id, sidx, fb, pkg_ctx, bounds))
        max_dims = bounds.size();
    }
  }

  if (max_dims.has_value()) {
    const size_t avail = (*max_dims > prefix_depth) ? (*max_dims - prefix_depth) : 0u;
    if (avail == 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          "foreach target is not an array or iterable type (IEEE 1800-2023 §12.7.3)", loc));
    }
    if (nvars > avail) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("foreach specifies {} loop variables, exceeding array's {} dimension(s) "
                      "(IEEE 1800-2023 §12.7.3)",
                      nvars, avail),
          loc));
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
  auto dim_to_hvl = [](lang::RangeDim::Kind k) noexcept {
    return (k == lang::RangeDim::Kind::kQueue)         ? ir::HvlKind::kQueue
           : (k == lang::RangeDim::Kind::kAssociative) ? ir::HvlKind::kAssocArray
                                                       : ir::HvlKind::kDynArray;
  };
  size_t depth = 1u;
  const lang::Expr* root_e = ix.base.get();
  while (const auto* nix = root_e ? std::get_if<lang::IndexExpr>(&root_e->node) : nullptr) {
    if (!nix->base)
      break;
    ++depth;
    root_e = nix->base.get();
  }
  const auto* oid = root_e ? std::get_if<lang::IdentExpr>(&root_e->node) : nullptr;
  if (!oid || !oid->scope_chain.empty() || !oid->package_scope.empty())
    return std::nullopt;
  ir::HvlKind nested_hk = ir::HvlKind::kNone, next_hk = ir::HvlKind::kNone;
  size_t total_udims = 0u;
  uint32_t ew = 32u;
  bool esg = true, e4 = false, estr = false, ereal = false, found = false;
  ClassId cid = ClassId::Invalid();
  auto from_meta = [&](const auto& m) {
    nested_hk = next_hk = m.hvl_elem_kind;
    ew = m.hvl_elem_width;
    esg = m.hvl_elem_signed;
    e4 = m.hvl_elem_four_state;
    estr = m.hvl_elem_is_string;
    ereal = m.hvl_elem_is_real;
    cid = m.class_id;
    found = true;
  };
  if (fb) {
    if (const auto lit = fb->slot_by_name.find(oid->name); lit != fb->slot_by_name.end()) {
      from_meta((*fb->slots)[lit->second]);
      if (const auto d = fb->slot_unpacked_dims.find(lit->second);
          d != fb->slot_unpacked_dims.end())
        total_udims = d->second;
    } else if (const auto stit = fb->static_signals.find(oid->name);
               stit != fb->static_signals.end()) {
      from_meta(design_.signals[stit->second.Index()]);
      if (const auto d = fb->static_sig_unpacked_dims.find(stit->second.raw);
          d != fb->static_sig_unpacked_dims.end())
        total_udims = d->second;
    }
  }
  if (!found && current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
    const auto& cdef = design_.classes[current_class_.Index()];
    if (cdef.field_index.contains(oid->name))
      return std::nullopt;
    if (const auto sf = cdef.static_fields.find(oid->name); sf != cdef.static_fields.end())
      from_meta(design_.signals[sf->second.Index()]);
  }
  if (!found && sidx) {
    if (const auto sid = LookupScopeSignal(*sidx, oid->name); sid.has_value()) {
      const auto& sig = design_.signals[sid->Index()];
      from_meta(sig);
      if (scopes_[*sidx].elab)
        for (const auto& es : scopes_[*sidx].elab->Signals())
          if (es.name == sig.name) {
            total_udims = es.unpacked_dims.size();
            if (depth <= total_udims)
              nested_hk = dim_to_hvl(es.unpacked_dims[depth - 1u].kind);
            if (depth < total_udims)
              next_hk = dim_to_hvl(es.unpacked_dims[depth].kind);
            break;
          }
    }
  }
  if (!found || nested_hk == ir::HvlKind::kNone ||
      !((total_udims > 0u) ? (depth <= total_udims) : (depth == 2u)))
    return std::nullopt;
  auto he = LowerExpr(*ix.base, sidx, fb, nullptr, current_pkg_ctx_);
  if (!he)
    return Result<ir::IrLvalue>(std::unexpected(std::move(he).error()));
  auto ke = LowerExpr(*ix.index, sidx, fb, nullptr, current_pkg_ctx_);
  if (!ke)
    return Result<ir::IrLvalue>(std::unexpected(std::move(ke).error()));
  const bool more = (total_udims > depth), is_str = (nested_hk == ir::HvlKind::kString);
  const bool is_cls = !more && !is_str && cid.IsValid(), is_estr = !more && !is_str && estr;
  const bool is_hdl = more || is_cls || is_estr;
  (void)loc;
  return Result<ir::IrLvalue>(ir::IrLvalue{
      .target = std::make_unique<ir::HvlIndexLval>(
          ir::HvlIndexLval{.handle_expr = std::move(*he),
                           .kind = nested_hk,
                           .elem_is_real = !is_str && !more && ereal,
                           .key_expr = std::move(*ke)}),
      .width = is_str ? 8u : (is_hdl ? 64u : ew),
      .is_signed = (is_str || is_hdl) ? false : esg,
      .four_state = (is_str || is_hdl) ? false : e4,
      .is_real = !is_str && !more && ereal,
      .hvl_kind =
          is_str ? ir::HvlKind::kNone
                 : (more ? next_hk
                         : (is_estr ? ir::HvlKind::kString
                                    : (is_cls ? ir::HvlKind::kClassObject : ir::HvlKind::kNone))),
      .class_id = is_cls ? cid : ClassId::Invalid(),
  });
}

}  // namespace svpp::frontend::detail
