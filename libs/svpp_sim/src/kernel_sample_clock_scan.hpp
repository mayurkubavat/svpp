// =============================================================================
// kernel_sample_clock_scan.hpp — Internal Sample-Clock & History Scan State
// =============================================================================

/// @file kernel_sample_clock_scan.hpp
/// @brief Private scanner context shared between `kernel_sample_clock_scan.cpp`
///        (expression & lvalue visitors) and `kernel_sample_clock_init.cpp`
///        (statement / SVA visitors, subprogram array-read precomputation, and
///        `Kernel::Impl::InitProgramAndSvaRuntime`).

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

inline constexpr size_t kMinSvaHistoryDepth = 64u;
inline constexpr size_t kDynamicSvaHistoryDepth = 4096u;
inline constexpr size_t kMaxStaticSvaHistoryDepth = 1'048'576u;

[[nodiscard]] inline uint64_t MakeSampleClockKeyScan(SignalId sig, ir::IrEdge edge) noexcept {
  return (static_cast<uint64_t>(sig.raw) << 2u) | static_cast<uint64_t>(edge);
}

struct SampleClockScanState {
  SignalId clk = SignalId::Invalid();
  ir::IrEdge edge = ir::IrEdge::kPosedge;
  bool sampled = false;
  bool hist = false;
  size_t hist_off = 0u;
};

struct SampleClockScanCtx {
  const ir::SimDesign& design;
  std::vector<std::vector<ir::IrEdge>>& table;
  std::unordered_map<uint64_t, size_t>& clock_history_depth;
  std::vector<GatedPastSite>& gated_sites;
  std::unordered_map<uint64_t, std::vector<size_t>>& gated_by_clock;
  std::unordered_map<const ir::SysFuncIrExpr*, size_t>& gated_by_node;
  std::unordered_set<uint32_t> history_sig_set;
  std::unordered_set<uint32_t> history_arr_set;
  std::unordered_set<uint32_t> preponed_sig_set;
  std::unordered_set<uint32_t> preponed_arr_set;
  std::unordered_set<uint32_t> visited_preponed_subs;
  std::unordered_set<uint32_t> in_progress_hist_subs;
  std::map<std::pair<uint32_t, uint64_t>, size_t> hist_sub_max_off;
  std::unordered_set<std::string_view> vtable_method_names;
  std::unordered_set<std::string_view> array_reading_vtable_methods;
  std::vector<bool> sub_reads_array;
  bool any_scope_sub_reads_array = false;
  std::vector<std::pair<SignalId, ir::IrEdge>> candidate_clocks;
  size_t unclocked_history_depth = 0;
  const ir::SimSubprogram* cur_sub = nullptr;
  bool has_arrays = false;
  bool needs_preponed_signals = false;
  bool needs_preponed_arrays = false;
  bool needs_preponed_hvl_containers = false;
  bool preponed_all_signals = false;
  bool preponed_all_arrays = false;
  bool needs_full_history_signals = false;
  bool needs_full_history_arrays = false;
  bool probe_array_mode = false;
  bool probe_saw_array = false;
  bool probe_saw_dynamic_call = false;
  std::vector<uint32_t>* probe_callees = nullptr;
  std::span<const SignalId> active_sig_map{};
  std::span<const ArrayId> active_arr_map{};
};

inline void RegisterSampleClock(std::vector<std::vector<ir::IrEdge>>& table, SignalId sig,
                                ir::IrEdge edge) {
  if (!sig.IsValid() || sig.Index() >= table.size()) {
    return;
  }
  auto& edges = table[sig.Index()];
  if (std::ranges::find(edges, edge) == edges.end()) {
    edges.push_back(edge);
  }
}

inline void RecordCandidateClock(SampleClockScanCtx& ctx, SignalId sig, ir::IrEdge edge) {
  if (!ctx.probe_array_mode && sig.IsValid()) {
    ctx.candidate_clocks.emplace_back(sig, edge);
  }
}

inline void RecordClockHistoryDemand(SampleClockScanCtx& ctx, SignalId sig, ir::IrEdge edge,
                                     size_t depth) {
  if (ctx.probe_array_mode || depth == 0u) {
    return;
  }
  if (sig.IsValid()) {
    RegisterSampleClock(ctx.table, sig, edge);
    size_t& cur = ctx.clock_history_depth[MakeSampleClockKeyScan(sig, edge)];
    cur = std::max(cur, depth);
  } else {
    ctx.unclocked_history_depth = std::max(ctx.unclocked_history_depth, depth);
  }
}

inline void RecordPreponedSignal(SampleClockScanCtx& ctx, SignalId sid) {
  if (!sid.IsValid()) {
    return;
  }
  ctx.preponed_sig_set.insert(sid.raw);
  if (sid.Index() < ctx.design.signals.size()) {
    const NetId bn = ctx.design.signals[sid.Index()].backing_net;
    if (bn.IsValid() && bn.Index() < ctx.design.nets.size()) {
      const SignalId nsig = ctx.design.nets[bn.Index()].signal;
      if (nsig.IsValid()) {
        ctx.preponed_sig_set.insert(nsig.raw);
      }
    }
  }
}

void ScanExprSampleClocks(const ir::IrExpr* expr, SampleClockScanCtx& ctx, SampleClockScanState st);
void ScanBitSliceSampleClocks(const ir::BitSliceTarget* slice, SampleClockScanCtx& ctx,
                              SampleClockScanState st);
void ScanLvalSampleClocks(const ir::IrLvalue* lval, SampleClockScanCtx& ctx,
                          SampleClockScanState st);
void ScanOptLvalsSampleClocks(const std::vector<std::optional<ir::IrLvalue>>& lvals,
                              SampleClockScanCtx& ctx, SampleClockScanState st);
void ScanRandomizePayloadSampleClocks(const ir::RandomizeIrExpr& node, SampleClockScanCtx& ctx,
                                      SampleClockScanState st);
void ScanSubprogramHistoryBody(uint32_t sub_id, SampleClockScanCtx& ctx, SampleClockScanState st);
void ScanSubprogramPreponedBody(uint32_t sub_id, SampleClockScanCtx& ctx, SampleClockScanState st);

}  // namespace svpp::sim::detail
