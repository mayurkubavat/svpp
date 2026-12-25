// =============================================================================
// kernel_sample_clock_scan.cpp — Exhaustive Sample-Clock & Preponed AST Scanner
// =============================================================================

/// @file kernel_sample_clock_scan.cpp
/// @brief Implements `Kernel::Impl::InitProgramAndSvaRuntime` and compile-time
///        exhaustive AST scanning across all IR expressions, lvalues, statements,
///        assertions, clockings, processes, subprograms, and covergroups to
///        register sampled-value clocks, gated `$past` sites, and determine
///        whether preponed signal/array snapshots are needed.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr size_t kMinSvaHistoryDepth = 64u;
constexpr size_t kDynamicSvaHistoryDepth = 4096u;

template <typename>
inline constexpr bool kAlwaysFalse = false;

uint64_t MakeSampleClockKeyLocal(SignalId sig, ir::IrEdge edge) noexcept {
  return (static_cast<uint64_t>(sig.raw) << 2u) | static_cast<uint64_t>(edge);
}

struct SampleClockScanCtx {
  std::vector<std::vector<ir::IrEdge>>& table;
  size_t& max_history_depth;
  std::vector<detail::GatedPastSite>& gated_sites;
  std::unordered_map<uint64_t, std::vector<size_t>>& gated_by_clock;
  std::unordered_map<const ir::SysFuncIrExpr*, size_t>& gated_by_node;
  const ir::SimSubprogram* cur_sub = nullptr;
  bool has_arrays = false;
  bool needs_preponed_signals = false;
  bool needs_preponed_arrays = false;
};

bool IsRefParamSlot(const SampleClockScanCtx& ctx, uint32_t slot) noexcept {
  if (ctx.cur_sub == nullptr) {
    return false;
  }
  for (const ir::SubprogramArgMeta& arg : ctx.cur_sub->args) {
    if (arg.dir == ir::ArgDir::kRef && arg.local_slot == slot) {
      return true;
    }
  }
  return false;
}

void RegisterSampleClock(std::vector<std::vector<ir::IrEdge>>& table, SignalId sig,
                         ir::IrEdge edge) {
  if (!sig.IsValid() || sig.Index() >= table.size()) {
    return;
  }
  auto& edges = table[sig.Index()];
  if (std::ranges::find(edges, edge) == edges.end()) {
    edges.push_back(edge);
  }
}

bool IsSampledValueSysFunc(ir::SysFuncKind kind) noexcept {
  return kind == ir::SysFuncKind::kSampled || kind == ir::SysFuncKind::kPast ||
         kind == ir::SysFuncKind::kRose || kind == ir::SysFuncKind::kFell ||
         kind == ir::SysFuncKind::kStable || kind == ir::SysFuncKind::kChanged;
}

void ScanExprSampleClocks(const ir::IrExpr* expr, SampleClockScanCtx& ctx, SignalId cur_clk,
                          ir::IrEdge cur_edge, bool in_sampled_ctx = false);

void ScanBitSliceSampleClocks(const ir::BitSliceTarget* slice, SampleClockScanCtx& ctx,
                              SignalId cur_clk, ir::IrEdge cur_edge, bool in_sampled_ctx) {
  if (slice == nullptr) {
    return;
  }
  ScanBitSliceSampleClocks(slice->parent.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
  ScanExprSampleClocks(slice->lsb_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
}

void ScanLvalSampleClocks(const ir::IrLvalue* lval, SampleClockScanCtx& ctx, SignalId cur_clk,
                          ir::IrEdge cur_edge, bool in_sampled_ctx = false) {
  if (lval == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::SignalLval> || std::is_same_v<T, ir::LocalLval>) {
          if (node.slice.has_value()) {
            ScanBitSliceSampleClocks(&*node.slice, ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          for (const ir::IrExprPtr& idx : node.indices) {
            ScanExprSampleClocks(idx.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
          if (node.slice.has_value()) {
            ScanBitSliceSampleClocks(&*node.slice, ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& part : node.parts) {
            ScanLvalSampleClocks(&part, ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::HvlIndexLval>) {
          ScanExprSampleClocks(node.handle_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanExprSampleClocks(node.key_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          if (node.slice.has_value()) {
            ScanBitSliceSampleClocks(&*node.slice, ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
          ScanExprSampleClocks(node.obj_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          if (node.slice.has_value()) {
            ScanBitSliceSampleClocks(&*node.slice, ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::StreamLval>) {
          ScanExprSampleClocks(node.slice_size_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          for (const ir::StreamLvalItem& item : node.items) {
            ScanLvalSampleClocks(item.lval.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
          // Leaf lvalue.
        } else {
          static_assert(kAlwaysFalse<T>, "Unhandled IrLvalue target in ScanLvalSampleClocks");
        }
      },
      lval->target);
}

void ScanOptionalLvals(const std::vector<std::optional<ir::IrLvalue>>& lvals,
                       SampleClockScanCtx& ctx, SignalId cur_clk, ir::IrEdge cur_edge,
                       bool in_sampled_ctx = false) {
  for (const std::optional<ir::IrLvalue>& lv : lvals) {
    if (lv.has_value()) {
      ScanLvalSampleClocks(&*lv, ctx, cur_clk, cur_edge, in_sampled_ctx);
    }
  }
}

void ScanRandomizePayload(const ir::RandomizeIrExpr& node, SampleClockScanCtx& ctx,
                          SignalId cur_clk, ir::IrEdge cur_edge, bool in_sampled_ctx = false) {
  ScanExprSampleClocks(node.receiver.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
  for (const ir::IrLvalue& lv : node.std_targets) {
    ScanLvalSampleClocks(&lv, ctx, cur_clk, cur_edge, in_sampled_ctx);
  }
  for (const auto& [name, expr] : node.captured_state) {
    (void)name;
    ScanExprSampleClocks(expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
  }
}

void ScanExprSampleClocks(const ir::IrExpr* expr, SampleClockScanCtx& ctx, SignalId cur_clk,
                          ir::IrEdge cur_edge, bool in_sampled_ctx) {
  if (expr == nullptr) {
    return;
  }
  if (in_sampled_ctx && ctx.has_arrays && expr->format_print != nullptr &&
      expr->format_print->kind == ir::FormatPrintInfo::Kind::kFixedArray) {
    ctx.needs_preponed_arrays = true;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
          const SignalId eff_clk = node.clock_sig.IsValid() ? node.clock_sig : cur_clk;
          const ir::IrEdge eff_edge = node.clock_sig.IsValid() ? node.clock_edge : cur_edge;
          if (node.clock_sig.IsValid()) {
            RegisterSampleClock(ctx.table, node.clock_sig, node.clock_edge);
          }
          const bool sampled_fn = IsSampledValueSysFunc(node.kind);
          if (sampled_fn) {
            ctx.needs_preponed_signals = true;
          }
          if (node.kind == ir::SysFuncKind::kPast) {
            size_t site_depth = kMinSvaHistoryDepth;
            if (node.args.size() >= 2u && node.args[1] != nullptr) {
              if (const auto* ce = std::get_if<ir::ConstExpr>(&node.args[1]->node); ce != nullptr) {
                const uint64_t n = std::max<uint64_t>(1u, ce->value.ToU64().value_or(1u));
                const size_t needed = static_cast<size_t>(std::min<uint64_t>(n + 2u, 1'048'576u));
                site_depth = std::max(site_depth, needed);
                ctx.max_history_depth = std::max(ctx.max_history_depth, needed);
              } else {
                site_depth = std::max(site_depth, kDynamicSvaHistoryDepth);
                ctx.max_history_depth = std::max(ctx.max_history_depth, kDynamicSvaHistoryDepth);
              }
            }
            if (node.args.size() >= 3u && node.args[2] != nullptr && eff_clk.IsValid() &&
                !ctx.gated_by_node.contains(&node)) {
              RegisterSampleClock(ctx.table, eff_clk, eff_edge);
              const uint64_t key = MakeSampleClockKeyLocal(eff_clk, eff_edge);
              const size_t idx = ctx.gated_sites.size();
              ctx.gated_sites.push_back(detail::GatedPastSite{
                  .node = &node,
                  .clock_key = key,
                  .max_depth = site_depth,
                  .values = {},
              });
              ctx.gated_by_clock[key].push_back(idx);
              ctx.gated_by_node.emplace(&node, idx);
            }
          }
          const bool sub_sampled = in_sampled_ctx || sampled_fn;
          if (sub_sampled && ctx.has_arrays && node.array_target.IsValid()) {
            ctx.needs_preponed_arrays = true;
          }
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge, sub_sampled);
          }
          ScanOptionalLvals(node.arg_lvals, ctx, cur_clk, cur_edge, sub_sampled);
        } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
          if (in_sampled_ctx && ctx.has_arrays) {
            ctx.needs_preponed_arrays = true;
          }
          for (const ir::IrExprPtr& idx : node.indices) {
            ScanExprSampleClocks(idx.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          if (node.preponed_sample) {
            ctx.needs_preponed_signals = true;
          }
          const bool sub_sampled = in_sampled_ctx || node.preponed_sample;
          if (sub_sampled && ctx.has_arrays) {
            ctx.needs_preponed_arrays = true;
          }
          ScanExprSampleClocks(node.obj_expr.get(), ctx, cur_clk, cur_edge, sub_sampled);
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          ScanLvalSampleClocks(node.lhs.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanExprSampleClocks(node.rhs.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          ScanExprSampleClocks(node.operand.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanLvalSampleClocks(node.incdec_lval.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          ScanExprSampleClocks(node.lhs.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanExprSampleClocks(node.rhs.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanExprSampleClocks(node.then_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanExprSampleClocks(node.else_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) {
            ScanExprSampleClocks(p.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ReplicateIrExpr>) {
          ScanExprSampleClocks(node.dyn_count.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          for (const ir::IrExprPtr& p : node.parts) {
            ScanExprSampleClocks(p.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          ScanExprSampleClocks(node.base.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanExprSampleClocks(node.lsb_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          ScanExprSampleClocks(node.operand.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
          if (in_sampled_ctx && ctx.has_arrays) {
            ctx.needs_preponed_arrays = true;
          }
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
          ScanOptionalLvals(node.arg_lvals, ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::InsideIrExpr>) {
          ScanExprSampleClocks(node.value.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          for (const ir::InsideIrRange& item : node.ranges) {
            ScanExprSampleClocks(item.low.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
            ScanExprSampleClocks(item.high.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrExpr>) {
          if (in_sampled_ctx && ctx.has_arrays) {
            ctx.needs_preponed_arrays = true;
          }
          ScanExprSampleClocks(node.receiver.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
          ScanOptionalLvals(node.arg_lvals, ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          if (in_sampled_ctx && ctx.has_arrays &&
              (node.kind == ir::HvlKind::kFixedArrayRef ||
               (node.local_slot.has_value() && IsRefParamSlot(ctx, *node.local_slot)))) {
            ctx.needs_preponed_arrays = true;
          }
          ScanExprSampleClocks(node.handle_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanExprSampleClocks(node.key_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::HvlNewIrExpr>) {
          ScanExprSampleClocks(node.size_or_bound.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          ScanExprSampleClocks(node.slice_size_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          for (const ir::StreamIrItem& p : node.items) {
            if (p.fixed_array.IsValid() && in_sampled_ctx && ctx.has_arrays) {
              ctx.needs_preponed_arrays = true;
            }
            ScanExprSampleClocks(p.expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          if ((node.fixed_array.IsValid() || node.collection_kind == ir::HvlKind::kFixedArrayRef) &&
              in_sampled_ctx && ctx.has_arrays) {
            ctx.needs_preponed_arrays = true;
          }
          ScanExprSampleClocks(node.collection_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          ScanExprSampleClocks(node.with_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::CollectionLitIrExpr>) {
          for (const ir::IrExprPtr& e : node.elems) {
            ScanExprSampleClocks(e.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
          }
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          ScanExprSampleClocks(node.index_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrExpr>) {
          ScanRandomizePayload(node, ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrExpr>) {
          ScanExprSampleClocks(node.obj_expr.get(), ctx, cur_clk, cur_edge, in_sampled_ctx);
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          if (in_sampled_ctx && ctx.has_arrays && IsRefParamSlot(ctx, node.slot)) {
            ctx.needs_preponed_arrays = true;
          }
        } else if constexpr (std::is_same_v<T, ir::ConstExpr> ||
                             std::is_same_v<T, ir::StringConstExpr> ||
                             std::is_same_v<T, ir::SignalReadExpr> ||
                             std::is_same_v<T, ir::ThisIrExpr> ||
                             std::is_same_v<T, ir::NullIrExpr> ||
                             std::is_same_v<T, ir::DollarIrExpr> ||
                             std::is_same_v<T, ir::ScopeHandleIrExpr> ||
                             std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
          // Leaf expression.
        } else {
          static_assert(kAlwaysFalse<T>, "Unhandled IrExpr node in ScanExprSampleClocks");
        }
      },
      expr->node);
}

void ScanStmtSampleClocks(const ir::IrStmt* stmt, SampleClockScanCtx& ctx, SignalId cur_clk,
                          ir::IrEdge cur_edge) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            ScanStmtSampleClocks(s.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          ScanLvalSampleClocks(&node.lhs, ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.rhs.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.intra_delay.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.intra_cycle_delay.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
          if (node.slice.has_value()) {
            ScanBitSliceSampleClocks(&*node.slice, ctx, cur_clk, cur_edge, false);
          }
          ScanExprSampleClocks(node.rhs.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.then_branch.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.else_branch.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          ScanExprSampleClocks(node.selector.get(), ctx, cur_clk, cur_edge);
          for (const ir::CaseIrItem& it : node.items) {
            for (const ir::IrExprPtr& e : it.patterns) {
              ScanExprSampleClocks(e.get(), ctx, cur_clk, cur_edge);
            }
            ScanStmtSampleClocks(it.body.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& s : node.init) {
            ScanStmtSampleClocks(s.get(), ctx, cur_clk, cur_edge);
          }
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          for (const ir::IrStmtPtr& s : node.step) {
            ScanStmtSampleClocks(s.get(), ctx, cur_clk, cur_edge);
          }
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::WaitCondIrStmt>) {
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          ScanExprSampleClocks(node.count.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
          ScanExprSampleClocks(node.delay.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::CycleDelayIrStmt>) {
          ScanExprSampleClocks(node.cycles.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
          ScanStmtSampleClocks(node.body.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
          SignalId next_clk = cur_clk;
          ir::IrEdge next_edge = cur_edge;
          for (const ir::Sensitivity& ev : node.events) {
            if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
                ev.edge == ir::IrEdge::kEdge) {
              RegisterSampleClock(ctx.table, ev.signal, ev.edge);
              next_clk = ev.signal;
              next_edge = ev.edge;
            }
            ScanExprSampleClocks(ev.iff_expr.get(), ctx, cur_clk, cur_edge);
          }
          for (const ir::DynamicSensitivity& dev : node.dynamic_events) {
            ScanExprSampleClocks(dev.target_expr.get(), ctx, cur_clk, cur_edge);
            ScanExprSampleClocks(dev.iff_expr.get(), ctx, cur_clk, cur_edge);
          }
          ScanStmtSampleClocks(node.body.get(), ctx, next_clk, next_edge);
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt> ||
                             std::is_same_v<T, ir::TimeSysTaskIrStmt>) {
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::ReadMemIrStmt>) {
          ScanExprSampleClocks(node.filename_expr.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.start_expr.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.finish_expr.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
          ScanExprSampleClocks(node.diag_level.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::AssertIrStmt>) {
          if (node.defer_kind != ir::AssertDeferKind::kImmediate) {
            ctx.needs_preponed_signals = true;
          }
          ScanExprSampleClocks(node.cond.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.pass_stmt.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.fail_stmt.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
          ScanExprSampleClocks(node.control_type.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.assertion_type.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.directive_type.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.levels.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::ExpectIrStmt>) {
          ctx.needs_preponed_signals = true;
          ScanStmtSampleClocks(node.pass_stmt.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.fail_stmt.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge);
          }
          ScanOptionalLvals(node.arg_lvals, ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrStmt>) {
          ScanExprSampleClocks(node.receiver.get(), ctx, cur_clk, cur_edge);
          if (node.receiver_lval.has_value()) {
            ScanLvalSampleClocks(&*node.receiver_lval, ctx, cur_clk, cur_edge);
          }
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge);
          }
          ScanOptionalLvals(node.arg_lvals, ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          ScanExprSampleClocks(node.value.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const ir::IrStmtPtr& b : node.branches) {
            ScanStmtSampleClocks(b.get(), ctx, cur_clk, cur_edge);
          }
        } else if constexpr (std::is_same_v<T, ir::CastIrStmt>) {
          ScanLvalSampleClocks(&node.dest, ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.src.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::FileIoIrStmt>) {
          ScanExprSampleClocks(node.fd_expr.get(), ctx, cur_clk, cur_edge);
          for (const ir::IrExprPtr& a : node.args) {
            ScanExprSampleClocks(a.get(), ctx, cur_clk, cur_edge);
          }
          ScanOptionalLvals(node.arg_lvals, ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          ScanExprSampleClocks(node.event_expr.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.delay.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::WaitOrderIrStmt>) {
          for (const ir::IrExprPtr& ev : node.events) {
            ScanExprSampleClocks(ev.get(), ctx, cur_clk, cur_edge);
          }
          ScanStmtSampleClocks(node.pass_stmt.get(), ctx, cur_clk, cur_edge);
          ScanStmtSampleClocks(node.fail_stmt.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
          ScanRandomizePayload(node.expr, ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
          ScanExprSampleClocks(node.obj_expr.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.value_expr.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
          ScanExprSampleClocks(node.path_expr.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
          ScanExprSampleClocks(node.collection_expr.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.with_expr.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::DumpControlIrStmt>) {
          ScanExprSampleClocks(node.path_or_stream_expr.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.level_or_limit_or_id_expr.get(), ctx, cur_clk, cur_edge);
          ScanExprSampleClocks(node.label_or_status_expr.get(), ctx, cur_clk, cur_edge);
        } else if constexpr (std::is_same_v<T, ir::NopStmt> || std::is_same_v<T, ir::BreakIrStmt> ||
                             std::is_same_v<T, ir::ContinueIrStmt> ||
                             std::is_same_v<T, ir::WaitForkIrStmt> ||
                             std::is_same_v<T, ir::DisableForkIrStmt> ||
                             std::is_same_v<T, ir::DisableBlockIrStmt>) {
          // Leaf statement.
        } else {
          static_assert(kAlwaysFalse<T>, "Unhandled IrStmt node in ScanStmtSampleClocks");
        }
      },
      stmt->node);
}

void ScanSvaSeqSampleClocks(const ir::SvaSeqNode* seq, SampleClockScanCtx& ctx, SignalId cur_clk,
                            ir::IrEdge cur_edge) {
  if (seq == nullptr) {
    return;
  }
  if (seq->kind == ir::SvaSeqNode::Kind::kClocked && seq->clock.sig.IsValid()) {
    cur_clk = seq->clock.sig;
    cur_edge = seq->clock.edge;
  }
  ScanExprSampleClocks(seq->expr.get(), ctx, cur_clk, cur_edge, /*in_sampled_ctx=*/true);
  for (const ir::SvaLocalAssignIr& mi : seq->match_items) {
    ScanExprSampleClocks(mi.rhs.get(), ctx, cur_clk, cur_edge, /*in_sampled_ctx=*/true);
    ScanStmtSampleClocks(mi.call_stmt.get(), ctx, cur_clk, cur_edge);
  }
  ScanSvaSeqSampleClocks(seq->lhs.get(), ctx, cur_clk, cur_edge);
  ScanSvaSeqSampleClocks(seq->rhs.get(), ctx, cur_clk, cur_edge);
}

void ScanSvaPropSampleClocks(const ir::SvaPropNode* prop, SampleClockScanCtx& ctx, SignalId cur_clk,
                             ir::IrEdge cur_edge) {
  if (prop == nullptr) {
    return;
  }
  if (prop->kind == ir::SvaPropNode::Kind::kClocked && prop->clock.sig.IsValid()) {
    cur_clk = prop->clock.sig;
    cur_edge = prop->clock.edge;
  }
  ScanSvaSeqSampleClocks(prop->seq.get(), ctx, cur_clk, cur_edge);
  ScanExprSampleClocks(prop->cond.get(), ctx, cur_clk, cur_edge, /*in_sampled_ctx=*/true);
  ScanSvaPropSampleClocks(prop->lhs.get(), ctx, cur_clk, cur_edge);
  ScanSvaPropSampleClocks(prop->rhs.get(), ctx, cur_clk, cur_edge);
}

void ScanSensitivityList(const std::vector<ir::Sensitivity>& events, SampleClockScanCtx& ctx,
                         SignalId& cur_clk, ir::IrEdge& cur_edge) {
  for (const ir::Sensitivity& ev : events) {
    if (ev.edge == ir::IrEdge::kPosedge || ev.edge == ir::IrEdge::kNegedge ||
        ev.edge == ir::IrEdge::kEdge) {
      RegisterSampleClock(ctx.table, ev.signal, ev.edge);
      cur_clk = ev.signal;
      cur_edge = ev.edge;
    }
    ScanExprSampleClocks(ev.iff_expr.get(), ctx, cur_clk, cur_edge);
  }
}

}  // namespace

void Kernel::Impl::InitProgramAndSvaRuntime(const ir::SimDesign& design) {
  program_scope_exited.assign(design.scopes.size(), false);
  all_program_scopes.clear();
  for (const ir::SimScope& sc : design.scopes) {
    if (sc.is_program) {
      all_program_scopes.push_back(sc.id);
    }
  }

  for (size_t i = 0; i < design.processes.size() && i < procs.size(); ++i) {
    const ir::SimProcess& proc = design.processes[i];
    procs[i].is_reactive = proc.is_reactive;
    if (proc.scope.IsValid() && proc.scope.Index() < design.scopes.size() &&
        design.scopes[proc.scope.Index()].is_program) {
      procs[i].program_scope = proc.scope;
    }
  }

  sva_by_async_abort.assign(design.signals.size(), {});
  tracked_sample_clocks.assign(design.signals.size(), {});
  sva_history_limit_ = kMinSvaHistoryDepth;
  gated_past_sites.clear();
  gated_past_by_clock.clear();
  gated_past_by_node.clear();
  SampleClockScanCtx scan_ctx{
      .table = tracked_sample_clocks,
      .max_history_depth = sva_history_limit_,
      .gated_sites = gated_past_sites,
      .gated_by_clock = gated_past_by_clock,
      .gated_by_node = gated_past_by_node,
      .has_arrays = !design.arrays.empty(),
      .needs_preponed_signals = !design.assertions.empty() || !design.clockings.empty(),
      .needs_preponed_arrays = false,
  };

  for (uint32_t i = 0; i < design.assertions.size(); ++i) {
    const ir::SimConcurrentAssert& a = design.assertions[i];
    if (a.clock_sig.IsValid()) {
      RegisterSampleClock(tracked_sample_clocks, a.clock_sig, a.clock_edge);
    }
    for (const ir::SvaClockEvent& ec : a.extra_clocks) {
      RegisterSampleClock(tracked_sample_clocks, ec.sig, ec.edge);
    }
    ScanExprSampleClocks(a.disable_iff.get(), scan_ctx, a.clock_sig, a.clock_edge,
                         /*in_sampled_ctx=*/true);
    for (const ir::SimSvaSeqStep& stp : a.antecedent) {
      ScanExprSampleClocks(stp.expr.get(), scan_ctx, a.clock_sig, a.clock_edge,
                           /*in_sampled_ctx=*/true);
    }
    for (const ir::SimSvaSeqStep& stp : a.consequent) {
      ScanExprSampleClocks(stp.expr.get(), scan_ctx, a.clock_sig, a.clock_edge,
                           /*in_sampled_ctx=*/true);
    }
    ScanSvaPropSampleClocks(a.root_prop.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanSvaSeqSampleClocks(a.event_sequence.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanStmtSampleClocks(a.pass_stmt.get(), scan_ctx, a.clock_sig, a.clock_edge);
    ScanStmtSampleClocks(a.fail_stmt.get(), scan_ctx, a.clock_sig, a.clock_edge);
    auto reg_abort = [&](SignalId s) {
      if (s.IsValid() && s.Index() < sva_by_async_abort.size()) {
        auto& vec = sva_by_async_abort[s.Index()];
        if (std::ranges::find(vec, i) == vec.end()) {
          vec.push_back(i);
        }
      }
    };
    for (SignalId s : a.disable_signals) {
      reg_abort(s);
    }
    for (SignalId s : a.async_abort_signals) {
      reg_abort(s);
    }
  }

  for (const ir::SimClockingBlock& cb : design.clockings) {
    if (cb.clock_sig.IsValid()) {
      RegisterSampleClock(tracked_sample_clocks, cb.clock_sig, cb.clock_edge);
    }
    ScanExprSampleClocks(cb.iff_expr.get(), scan_ctx, cb.clock_sig, cb.clock_edge);
  }
  for (const ir::SimProcess& proc : design.processes) {
    SignalId proc_clk = SignalId::Invalid();
    ir::IrEdge proc_edge = ir::IrEdge::kPosedge;
    ScanSensitivityList(proc.sensitivity, scan_ctx, proc_clk, proc_edge);
    ScanStmtSampleClocks(proc.body.get(), scan_ctx, proc_clk, proc_edge);
    ScanExprSampleClocks(proc.cont_rhs.get(), scan_ctx, proc_clk, proc_edge);
    if (proc.gate_spec.has_value()) {
      const ir::GateEvalSpec& gs = *proc.gate_spec;
      ScanExprSampleClocks(gs.data_expr.get(), scan_ctx, proc_clk, proc_edge);
      ScanExprSampleClocks(gs.ctrl_expr.get(), scan_ctx, proc_clk, proc_edge);
      for (const ir::IrExprPtr& ex : gs.extra_inputs) {
        ScanExprSampleClocks(ex.get(), scan_ctx, proc_clk, proc_edge);
      }
      if (gs.direct_target.has_value()) {
        ScanLvalSampleClocks(&*gs.direct_target, scan_ctx, proc_clk, proc_edge);
      }
    }
  }
  for (const ir::SimSubprogram& sub : design.subprograms) {
    scan_ctx.cur_sub = &sub;
    for (const ir::IrStmtPtr& st : sub.body) {
      ScanStmtSampleClocks(st.get(), scan_ctx, SignalId::Invalid(), ir::IrEdge::kPosedge);
    }
    scan_ctx.cur_sub = nullptr;
  }
  for (const ir::SimCovergroup& cg : design.covergroups) {
    SignalId cg_clk = SignalId::Invalid();
    ir::IrEdge cg_edge = ir::IrEdge::kPosedge;
    ScanSensitivityList(cg.event_sensitivity, scan_ctx, cg_clk, cg_edge);
    for (const ir::SimCoverpointRuntime& cp : cg.runtime_coverpoints) {
      ScanExprSampleClocks(cp.expr.get(), scan_ctx, cg_clk, cg_edge);
      ScanExprSampleClocks(cp.iff_expr.get(), scan_ctx, cg_clk, cg_edge);
      for (const ir::IrExprPtr& biff : cp.bin_iff_exprs) {
        ScanExprSampleClocks(biff.get(), scan_ctx, cg_clk, cg_edge);
      }
    }
    for (const ir::SimCrossRuntime& cr : cg.runtime_crosses) {
      ScanExprSampleClocks(cr.iff_expr.get(), scan_ctx, cg_clk, cg_edge);
      for (const ir::IrExprPtr& biff : cr.bin_iff_exprs) {
        ScanExprSampleClocks(biff.get(), scan_ctx, cg_clk, cg_edge);
      }
    }
  }
  needs_preponed_signals = scan_ctx.needs_preponed_signals;
  needs_preponed_arrays = scan_ctx.needs_preponed_arrays;
}

}  // namespace svpp::sim
