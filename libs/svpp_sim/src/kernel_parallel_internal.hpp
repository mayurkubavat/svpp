// =============================================================================
// svpp_sim/src/kernel_parallel_internal.hpp — Private Pure Parallel Eval Seam
// =============================================================================
//
// Shared private context between `kernel_pure_eval.cpp` (thread-local pure RTL
// expression/statement evaluator) and `kernel_parallel.cpp` (persistent
// spin-barrier pool & deterministic Phase-2 K-way merge).
//
// Thread-safety invariant:
//   Workers only read immutable `SimDesign` + frozen `StateBuffer` and mutate
//   their own stack-local `PureEvalCtx` + 128B-aligned `SimWriteLog`.
// =============================================================================

#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim::detail {

struct PureEvalCtx {
  const ir::SimDesign& design;
  const StateBuffer& state;
  std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  // Local overlays for intra-block blocking writes inside pure `always_comb`.
  std::vector<std::pair<SignalId, Logic4>> sig_overlay;
  struct ArrOverlayEntry {
    ArrayId arr = ArrayId::Invalid();
    uint32_t linear_idx = 0;
    Logic4 val;
  };
  std::vector<ArrOverlayEntry> arr_overlay;
  uint64_t now = 0;
  uint32_t current_delta = 0;
  ProcessId pid = ProcessId::Invalid();
  uint64_t loop_iters = 0;
  uint64_t max_loop_iters = 0;
  bool record_branches = false;
  bool record_cov = false;
  bool ff_nba_mode = false;
  const CodeCoverageCollector* code_cov = nullptr;
  XPropMode xprop_mode = XPropMode::kOff;
  SimWriteLog& log;

  [[nodiscard]] const Logic4* FindOverlay(SignalId sig) const noexcept {
    for (size_t i = sig_overlay.size(); i-- > 0;) {
      if (sig_overlay[i].first == sig) {
        return &sig_overlay[i].second;
      }
    }
    return nullptr;
  }

  void PutOverlay(SignalId sig, const Logic4& val) {
    for (auto& kv : sig_overlay) {
      if (kv.first == sig) {
        kv.second = val;
        return;
      }
    }
    sig_overlay.emplace_back(sig, val);
  }

  [[nodiscard]] const Logic4* FindArrayOverlay(ArrayId arr, uint32_t linear_idx) const noexcept {
    for (size_t i = arr_overlay.size(); i-- > 0;) {
      if (arr_overlay[i].arr == arr && arr_overlay[i].linear_idx == linear_idx) {
        return &arr_overlay[i].val;
      }
    }
    return nullptr;
  }

  void PutArrayOverlay(ArrayId arr, uint32_t linear_idx, const Logic4& val) {
    for (auto& e : arr_overlay) {
      if (e.arr == arr && e.linear_idx == linear_idx) {
        e.val = val;
        return;
      }
    }
    arr_overlay.push_back(ArrOverlayEntry{.arr = arr, .linear_idx = linear_idx, .val = val});
  }
};

void EvalPureStmt(PureEvalCtx& ctx, const ir::IrStmt& stmt);
void EvalPureProcessIntoLog(PureEvalCtx& ctx, const ir::SimProcess& proc);
[[nodiscard]] bool TryEvalTwoStateFastPathProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                                                  const DesignLayoutCertificate& cert,
                                                  bool is_eligible);

}  // namespace svpp::sim::detail
