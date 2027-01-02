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

/// @file kernel_parallel_internal.hpp
/// @brief Private `PureEvalCtx` seam shared between `kernel_pure_eval.cpp`, `kernel_pure_stmt.cpp`,
/// and `kernel_parallel.cpp`.

#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"
#include "kernel_template_bc.hpp"

namespace svpp::sim::detail {

struct PureEvalCtx {
  const ir::SimDesign& design;
  const StateBuffer& state;
  std::vector<Logic4>* locals = nullptr;
  const std::vector<ir::LocalSlotMeta>* local_metas = nullptr;
  std::span<const SignalId> sig_map;
  std::span<const ArrayId> arr_map;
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
  ScopeId scope = ScopeId::Invalid();
  uint64_t loop_iters = 0;
  uint64_t max_loop_iters = 0;
  uint32_t rec_depth = 0;
  uint32_t max_rec_depth = 256;
  uint32_t return_slot = 0;
  uint32_t return_width = 1;
  bool return_signed = false;
  bool return_4s = true;
  bool func_returned = false;
  bool loop_broke = false;
  bool loop_continued = false;
  bool in_pure_func = false;
  bool record_branches = false;
  bool record_cov = false;
  bool ff_nba_mode = false;
  bool warn_two_state = false;
  const CodeCoverageCollector* code_cov = nullptr;
  XPropMode xprop_mode = XPropMode::kOff;
  SimWriteLog& log;
  NarrowWriteLog* narrow_log = nullptr;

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

struct PureTypeInfo {
  uint32_t width = 1u;
  bool is_signed = false;
};

[[nodiscard]] Logic4 ResizeForPureAssign(const Logic4& rhs, uint32_t target_w, bool target_signed);
[[nodiscard]] Logic4 ResizeForPureAssign(Logic4&& rhs, uint32_t target_w, bool target_signed);
[[nodiscard]] PureTypeInfo InferPureTypeInfo(const PureEvalCtx& ctx,
                                             const ir::IrExpr& expr) noexcept;
[[nodiscard]] std::optional<int64_t> EvalPureKnownI64(PureEvalCtx& ctx, const ir::IrExpr& expr);
[[nodiscard]] Logic4 EvalPureSliceExpr(PureEvalCtx& ctx, const ir::SliceIrExpr& node);
[[nodiscard]] std::optional<uint32_t> EvalPureArrayIndex(
    PureEvalCtx& ctx, const ir::SimArray& arr, const std::vector<ir::IrExprPtr>& idx_exprs);
void StagePureConditionDecision(PureEvalCtx& ctx, const ir::IrExpr* cond_expr, bool decision_true);
[[nodiscard]] Logic4 EvalPureExpr(PureEvalCtx& ctx, const ir::IrExpr& expr,
                                  std::optional<uint32_t> ctx_width = std::nullopt,
                                  std::optional<bool> ctx_signed = std::nullopt);
[[nodiscard]] Logic4 EvalPureGate(PureEvalCtx& ctx, const ir::GateEvalSpec& spec);
void EvalPureStmt(PureEvalCtx& ctx, const ir::IrStmt& stmt);
void EvalPureProcessIntoLog(PureEvalCtx& ctx, const ir::SimProcess& proc);
[[nodiscard]] bool TryEvalTwoStateFastPathProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                                                  const DesignLayoutCertificate& cert,
                                                  bool is_eligible);
[[nodiscard]] bool TryEvalFourStateFastPathProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                                                   const DesignLayoutCertificate& cert,
                                                   bool is_eligible);
[[nodiscard]] bool TryEvalTemplateBytecodeProcess(PureEvalCtx& pctx, const ir::SimProcess& proc,
                                                  const DesignLayoutCertificate& cert,
                                                  const TemplateBytecodeRuntime& bc_rt);
void FlushNarrowBlockingToDirect(NarrowWriteLog& nlog, SimWriteLog& log);
void FlushNarrowNbaToBoxed(NarrowWriteLog& nlog, SimWriteLog& log);
void FilterUnchangedNarrowWrites(const StateBuffer& state, std::span<const uint8_t> unique_flags,
                                 std::vector<NarrowWrite64>& writes, size_t start_idx,
                                 uint8_t req_flag) noexcept;

}  // namespace svpp::sim::detail
