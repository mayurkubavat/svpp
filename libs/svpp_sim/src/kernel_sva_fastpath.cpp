// =============================================================================
// kernel_sva_fastpath.cpp — <=64b 4-State & Parallel Observed SVA Fastpath
// =============================================================================

/// @file kernel_sva_fastpath.cpp
/// @brief Precomputed static certification (`BuildSvaFastMeta`), zero-allocation
///        narrow (`<= 64`-bit) 4-state evaluation for single-cycle boolean,
///        overlapping (`|->`), and 1-cycle non-overlapping (`|=>`) concurrent
///        SVA properties, and deterministic parallel Observed-region dispatch
///        across `ParallelWavePool`.
///
/// Soundness & determinism invariants:
///   - `disable iff` always evaluates against LIVE `state`.
///   - Antecedent and consequent always evaluate against frozen `preponed_state`.
///   - Parallel workers are strictly read-only on `design`, `state`,
///     `preponed_state`, `layout_cert`, `sva_fast_meta_`, and `sva_monitors`,
///     staging 16-byte `StagedSvaOutcome` records into 128B-aligned disjoint
///     index ranges (zero mutexes, zero false sharing).
///   - The coordinator commits all outcomes in exact `ticks` order, preserving
///     100% bit-identical stdout, assertion counts, vacuity counts,
///     `assertion_events`, and `PhaseHook::OnAssertionEvent` ordering between
///     `BackendKind::kCpuScalar` and `BackendKind::kCpuParallel`.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_fastpath_4s.hpp"
#include "kernel_sva_fastpath_expr.hpp"
#include "kernel_sva_internal.hpp"
#include "svpp/sim/parallel_wave_pool.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr size_t kMinParallelSvaTicks = 32u;

enum class DisablePrefilterRes : uint8_t { kUnknown = 0, kDisabled, kNotDisabled };

/// Stack-resident 64-entry direct-mapped cache evaluating each unique reset signal at most once
/// per Observed tick (O(1) init/clear via `valid_mask`).
struct ResetBatchCache {
  struct Entry {
    uint32_t sig_raw = 0u;
    uint8_t flags = 0u;
  };
  uint64_t valid_mask = 0u;
  std::array<Entry, 64> entries{};

  void Clear() noexcept { valid_mask = 0u; }

  [[nodiscard]] bool EvalPred(SignalId sig, DisablePredKind kind, const StateBuffer& state,
                              bool has_force) noexcept {
    const uint32_t slot = sig.Index() & 63u;
    const uint64_t bit = uint64_t{1} << slot;
    if ((valid_mask & bit) == 0u || entries[slot].sig_raw != sig.raw) {
      const SignalLayout& lay = state.LayoutUnchecked(sig);
      const StateBuffer::WordPair64 wp = has_force ? state.ReadEffectiveU64Unchecked(sig)
                                                   : state.ReadUnforcedU64Unchecked(sig);
      const uint64_t m = Fast4Mask64(lay.width);
      const uint64_t v = wp.val & m;
      const uint64_t x = wp.xz & m;
      const auto f = static_cast<uint8_t>((((v & ~x) != 0u) ? 1u : 0u) |
                                          ((v == 0u && x == 0u) ? 2u : 0u) |
                                          ((((~v & ~x) & m) != 0u) ? 4u : 0u));
      entries[slot] = Entry{.sig_raw = sig.raw, .flags = f};
      valid_mask |= bit;
    }
    const uint8_t f = entries[slot].flags;
    return (kind == DisablePredKind::kActiveHigh) ? ((f & 1u) != 0u)
           : (kind == DisablePredKind::kLogNot)   ? ((f & 2u) != 0u)
           : (kind == DisablePredKind::kBitNot)   ? ((f & 4u) != 0u)
                                                  : false;
  }
};

[[nodiscard]] DisablePrefilterRes EvalDisablePrefilter(const StateBuffer& state,
                                                       const SvaFastMeta& meta,
                                                       ResetBatchCache& cache,
                                                       bool has_force) noexcept {
  if (!meta.disable_fast || meta.disable_pred_kind == 0u || !meta.disable_sig.IsValid()) {
    return DisablePrefilterRes::kUnknown;
  }
  return cache.EvalPred(meta.disable_sig, static_cast<DisablePredKind>(meta.disable_pred_kind),
                        state, has_force)
             ? DisablePrefilterRes::kDisabled
             : DisablePrefilterRes::kNotDisabled;
}

[[nodiscard]] const ir::SvaPropNode* UnwrapSingleClockProp(const ir::SvaPropNode* prop,
                                                           const ir::SimConcurrentAssert& a) noexcept {
  while (prop != nullptr && prop->kind == ir::SvaPropNode::Kind::kClocked) {
    if (prop->clock.IsValid() &&
        (prop->clock.sig != a.clock_sig || prop->clock.edge != a.clock_edge)) {
      return nullptr;
    }
    prop = prop->lhs.get();
  }
  return prop;
}

struct CertifiedSeqExpr {
  const ir::IrExpr* expr = nullptr;
  bool uses_ext = false;
  bool uses_history = false;
};

[[nodiscard]] CertifiedSeqExpr ExtractCertifiedBoolSeqExpr(const ir::SvaSeqNode* seq,
                                                           const SvaFastCertEnv& env,
                                                           const ir::SimConcurrentAssert& a) noexcept {
  while (seq != nullptr && seq->kind == ir::SvaSeqNode::Kind::kClocked) {
    if (seq->clock.IsValid() &&
        (seq->clock.sig != a.clock_sig || seq->clock.edge != a.clock_edge)) {
      return {};
    }
    seq = seq->lhs.get();
  }
  if (seq == nullptr || seq->kind != ir::SvaSeqNode::Kind::kBool || seq->expr == nullptr ||
      !seq->match_items.empty()) {
    return {};
  }
  const SvaFastCertResult cert =
      CertifySvaFastExpr(seq->expr.get(), env, /*reading_preponed=*/true);
  if (cert.width == 0u) {
    return {};
  }
  return {.expr = seq->expr.get(), .uses_ext = cert.uses_ext, .uses_history = cert.uses_history};
}

/// Conservatively determines whether an SVA action statement could mutate live
/// simulation state or assertion control state visible to subsequent assertions
/// in the same Observed tick.
[[nodiscard]] bool ActionStmtMayMutateStateOrCtl(const ir::IrStmt* stmt,
                                                 const ir::SimDesign& design) noexcept {
  if (stmt == nullptr) {
    return false;
  }
  return std::visit(
      [&](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return false;
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
          for (const ir::IrExprPtr& arg : node.args) {
            if (arg == nullptr) {
              continue;
            }
            if (std::holds_alternative<ir::StringConstExpr>(arg->node)) {
              continue;
            }
            if (!IsFast4PureExpr(arg.get(), design)) {
              return true;
            }
          }
          return false;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (ActionStmtMayMutateStateOrCtl(s.get(), design)) {
              return true;
            }
          }
          return false;
        } else {
          return true;
        }
      },
      stmt->node);
}

[[nodiscard]] bool CanEvalFastSvaMonitor(const SvaFastMeta& meta,
                                         const SvaRuntimeState::SvaMonitorState& mon) noexcept {
  if (meta.kind == SvaFastKind::kNone || !mon.multiclk_attempts.empty() ||
      !mon.event_attempts.empty()) {
    return false;
  }
  if (mon.prop_attempts.empty()) {
    return true;
  }
  return meta.kind == SvaFastKind::kNonOverlapBoolImpl && mon.prop_attempts.size() == 1u &&
         mon.prop_attempts[0].is_fast_nonoverlap && mon.prop_attempts[0].root == nullptr &&
         !mon.prop_attempts[0].skip_tick_time.has_value() &&
         !mon.prop_attempts[0].expect_waiter.IsValid();
}

struct SvaEvalShared {
  const ir::SimDesign* design = nullptr;
  const StateBuffer* live_state = nullptr;
  const StateBuffer* prep_state = nullptr;
  const std::unordered_map<uint64_t, SvaHistoryRing>* clock_history = nullptr;
  const SvaSampledSnapshot* initial_snapshot = nullptr;
  const std::unordered_map<uint32_t, uint32_t>* tracked_sig_to_slot = nullptr;
  bool live_has_force = false;
  bool prep_has_force = false;
};

/// Strictly read-only evaluation of one fast-certified SVA monitor slot.
[[nodiscard]] StagedSvaOutcome EvalFastSvaSlot(const SvaEvalShared& sh, const SvaFastMeta& meta,
                                               const SvaRuntimeState::SvaMonitorState& mon,
                                               bool disable_already_false = false) noexcept {
  StagedSvaOutcome out{};
  out.evaluated = true;
  const bool has_pending = !mon.prop_attempts.empty();

  const SvaSampledSnapshot* prev_snap = sh.initial_snapshot;
  if (meta.uses_history && sh.clock_history != nullptr) {
    if (const auto it = sh.clock_history->find(meta.clock_key);
        it != sh.clock_history->end() && !it->second.empty()) {
      prev_snap = it->second.back().get();
    }
  }
  const SvaFastEvalEnv ext_env{
      .design = *sh.design,
      .live_state = *sh.live_state,
      .prep_state = *sh.prep_state,
      .live_has_force = sh.live_has_force,
      .prep_has_force = sh.prep_has_force,
      .prev_snap = prev_snap,
      .tracked_sig_to_slot = sh.tracked_sig_to_slot,
  };
  const auto eval_live = [&](const ir::IrExpr& e, bool pure_narrow) noexcept -> bool {
    return Fast4IsTrue(pure_narrow ? EvalFast4ExprTrusted(e, *sh.live_state, sh.live_has_force)
                                   : EvalSvaFastExpr(e, ext_env, /*use_live_root=*/true));
  };
  const auto eval_prep = [&](const ir::IrExpr& e) noexcept -> bool {
    return Fast4IsTrue(!meta.uses_sva_ext_expr
                           ? EvalFast4ExprTrusted(e, *sh.prep_state, sh.prep_has_force)
                           : EvalSvaFastExpr(e, ext_env, /*use_live_root=*/false));
  };

  // `disable iff` always evaluates against LIVE `state` (IEEE 1800-2023 §16.12.1);
  // nested `$sampled(...)` inside `disable iff` switches to `prep_state` (§16.9.3).
  if (!disable_already_false && meta.disable_expr != nullptr) {
    if (eval_live(*meta.disable_expr, meta.disable_fast)) {
      out.disabled = true;
      out.disabled_aborted_pending = has_pending;
      return out;
    }
  }

  // Step 1: Resolve any pending `|=>` consequent from the previous tick first (FIFO order).
  // Runs even if `mon.ctl.enabled == false` (`$assertoff` only blocks new attempts).
  if (has_pending) {
    out.resolved_pending = true;
    out.pending_start_cycle = mon.prop_attempts[0].start_cycle;
    out.pending_passed = eval_prep(*meta.conseq_expr);
  }

  // Step 2: Evaluate fresh attempt for this tick against `preponed_state` if enabled.
  if (!mon.ctl.enabled) {
    return out;
  }

  switch (meta.kind) {
    case SvaFastKind::kBoolProp: {
      const bool ok = eval_prep(*meta.ante_expr);
      out.fresh =
          ok ? StagedSvaOutcome::FreshOutcome::kPass : StagedSvaOutcome::FreshOutcome::kFail;
      break;
    }
    case SvaFastKind::kOverlapBoolImpl: {
      if (!eval_prep(*meta.ante_expr)) {
        out.fresh = StagedSvaOutcome::FreshOutcome::kVacuousPass;
      } else {
        const bool ok = eval_prep(*meta.conseq_expr);
        out.fresh =
            ok ? StagedSvaOutcome::FreshOutcome::kPass : StagedSvaOutcome::FreshOutcome::kFail;
      }
      break;
    }
    case SvaFastKind::kNonOverlapBoolImpl: {
      if (!eval_prep(*meta.ante_expr)) {
        out.fresh = StagedSvaOutcome::FreshOutcome::kVacuousPass;
      } else {
        out.fresh = StagedSvaOutcome::FreshOutcome::kSpawnPendingNonOverlap;
      }
      break;
    }
    case SvaFastKind::kNone:
      out.evaluated = false;
      break;
  }
  return out;
}

struct SvaParallelEvalCtx {
  SvaEvalShared shared{};
  const std::vector<SvaFastMeta>* meta = nullptr;
  const std::vector<SvaRuntimeState::SvaMonitorState>* monitors = nullptr;
  const std::vector<uint32_t>* ticks = nullptr;
  const std::vector<uint8_t>* eligible = nullptr;
  std::vector<StagedSvaOutcome>* outcomes = nullptr;
  uint32_t active_workers = 1u;
};

void ParallelSvaEvalWorker(void* raw, uint32_t worker_idx) noexcept {
  auto* ctx = static_cast<SvaParallelEvalCtx*>(raw);
  const size_t n = ctx->ticks->size();
  const uint32_t nw = ctx->active_workers;
  // Align internal split boundaries to 8 slots (8 * 16B = 128B cache line) so
  // adjacent workers write strictly disjoint cache lines with zero false sharing.
  const size_t begin = (worker_idx == 0u) ? 0u : (((n * worker_idx) / nw) & ~size_t{7});
  const size_t end =
      (worker_idx + 1u == nw) ? n : (((n * (worker_idx + 1u)) / nw) & ~size_t{7});
  for (size_t i = begin; i < end; ++i) {
    const uint8_t tag = (*ctx->eligible)[i];
    if (tag != 1u && tag != 3u) {
      continue;
    }
    const uint32_t aid = (*ctx->ticks)[i];
    (*ctx->outcomes)[i] = EvalFastSvaSlot(ctx->shared, (*ctx->meta)[aid], (*ctx->monitors)[aid],
                                          /*disable_already_false=*/tag == 3u);
  }
}

}  // namespace

bool Kernel::IsSvaFastEligible(uint32_t assertion_idx) const noexcept {
  return impl_ != nullptr && assertion_idx < impl_->sva_fast_meta_.size() &&
         impl_->sva_fast_meta_[assertion_idx].Eligible();
}

void Kernel::Impl::BuildSvaFastMeta(const ir::SimDesign& design) {
  sva_fast_meta_.assign(design.assertions.size(), SvaFastMeta{});
  const bool use_sel_sigs =
      UseSelectivePreponedSignals(design.signals.size(), design.arrays.size());
  for (size_t aid = 0u; aid < design.assertions.size(); ++aid) {
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    SvaFastMeta& meta = sva_fast_meta_[aid];
    meta.clock_key = MakeSampleClockKey(a.clock_sig, a.clock_edge);

    const SvaFastCertEnv cert_env{
        .design = design,
        .assert_clk = a.clock_sig,
        .assert_edge = a.clock_edge,
        .needs_preponed_arrays = needs_preponed_arrays,
        .preponed_all_arrays = preponed_all_arrays_,
        .preponed_needed_arrays = preponed_needed_arrays_,
        .needs_preponed_signals = needs_preponed_signals,
        .preponed_all_signals = preponed_all_signals_,
        .use_selective_preponed_signals = use_sel_sigs,
        .preponed_needed_signals = preponed_needed_signals_,
        .history_needs_full_signals = sva_history_needs_full_signals_,
        .history_needs_full_arrays = sva_history_needs_full_arrays_,
        .tracked_sig_to_slot = &sva_tracked_sig_to_slot_,
        .history_arrays = sva_history_arrays_,
    };

    if (a.disable_iff != nullptr) {
      if (IsFast4PureExpr(a.disable_iff.get(), design)) {
        meta.disable_fast = true;
        meta.disable_sva_fast = true;
        meta.disable_expr = a.disable_iff.get();
        const SimpleDisablePred pred = ClassifySimpleDisableExpr(meta.disable_expr, design);
        meta.disable_sig = pred.sig;
        meta.disable_pred_kind = static_cast<uint8_t>(pred.kind);
      } else if (const SvaFastCertResult dis_cert =
                     CertifySvaFastExpr(a.disable_iff.get(), cert_env, /*reading_preponed=*/false);
                 dis_cert.width > 0u) {
        meta.disable_sva_fast = true;
        meta.disable_expr = a.disable_iff.get();
        meta.uses_sva_ext_expr = true;
        meta.uses_history = meta.uses_history || dis_cert.uses_history;
      }
    }
    meta.pass_action_mutates = ActionStmtMayMutateStateOrCtl(a.pass_stmt.get(), design);
    meta.fail_action_mutates = ActionStmtMayMutateStateOrCtl(a.fail_stmt.get(), design);

    if (!a.local_vars.empty() || a.is_expect || a.kind == ir::AssertKind::kExpect ||
        !a.extra_clocks.empty() || a.event_sequence != nullptr || a.root_prop == nullptr ||
        (a.disable_iff != nullptr && !meta.disable_sva_fast)) {
      continue;
    }

    const ir::SvaPropNode* root = UnwrapSingleClockProp(a.root_prop.get(), a);
    if (root == nullptr) {
      continue;
    }

    if (root->kind == ir::SvaPropNode::Kind::kSequence) {
      const CertifiedSeqExpr ante = ExtractCertifiedBoolSeqExpr(root->seq.get(), cert_env, a);
      if (ante.expr != nullptr) {
        meta.kind = SvaFastKind::kBoolProp;
        meta.ante_expr = ante.expr;
        meta.uses_sva_ext_expr = meta.uses_sva_ext_expr || ante.uses_ext;
        meta.uses_history = meta.uses_history || ante.uses_history;
      }
      continue;
    }

    if (root->kind == ir::SvaPropNode::Kind::kOverlapImpl ||
        root->kind == ir::SvaPropNode::Kind::kNonOverlapImpl) {
      const CertifiedSeqExpr ante = ExtractCertifiedBoolSeqExpr(root->seq.get(), cert_env, a);
      const ir::SvaPropNode* rhs = UnwrapSingleClockProp(root->rhs.get(), a);
      if (ante.expr == nullptr || rhs == nullptr ||
          rhs->kind != ir::SvaPropNode::Kind::kSequence) {
        continue;
      }
      if (root->kind == ir::SvaPropNode::Kind::kNonOverlapImpl && rhs->is_strong) {
        // Strong non-overlapping consequents require end-of-sim strong failure reporting.
        continue;
      }
      const CertifiedSeqExpr conseq = ExtractCertifiedBoolSeqExpr(rhs->seq.get(), cert_env, a);
      if (conseq.expr != nullptr) {
        meta.kind = (root->kind == ir::SvaPropNode::Kind::kOverlapImpl)
                        ? SvaFastKind::kOverlapBoolImpl
                        : SvaFastKind::kNonOverlapBoolImpl;
        meta.ante_expr = ante.expr;
        meta.conseq_expr = conseq.expr;
        meta.uses_sva_ext_expr = meta.uses_sva_ext_expr || ante.uses_ext || conseq.uses_ext;
        meta.uses_history = meta.uses_history || ante.uses_history || conseq.uses_history;
      }
    }
  }
}

void Kernel::Impl::CommitFastSvaOutcome(const ir::SimDesign& design, StateBuffer& state,
                                        uint32_t aid, const StagedSvaOutcome& out, uint64_t now,
                                        bool& mutated_state_or_ctl) {
  const ir::SimConcurrentAssert& a = design.assertions[aid];
  SvaMonitorState& mon = sva_monitors[aid];
  const SvaFastMeta& meta = sva_fast_meta_[aid];
  ++mon.cycle;
  const char* kstr = SvaAssertKindStr(a.kind);
  const bool has_hook = HookWantsAssertionEvents();
  auto record_event = [&](AssertionEvent ev) {
    if (has_hook) {
      mutated_state_or_ctl = true;
    }
    RecordAssertionEvent(std::move(ev));
  };

  if (out.disabled) {
    if (out.disabled_aborted_pending) {
      mon.prop_attempts.clear();
      ++assertions_disabled;
      ++MonitorAssertionStats(aid, a).disabled_count;
      if (NeedsNonFailAssertionEvent()) {
        record_event(AssertionEvent{
            .time = now,
            .cycle = mon.cycle,
            .scope = a.scope,
            .label = a.label,
            .kind = kstr,
            .outcome = AssertionOutcome::kDisabled,
            .is_concurrent = true,
            .loc = a.loc,
            .message = "disabled via disable iff",
        });
      } else {
        ++dropped_nonfail_assertion_events_;
      }
    }
    return;
  }

  std::array<const ir::IrStmt*, 2> queued_stmts{};
  std::array<bool, 2> queued_muts{};
  uint32_t num_actions = 0u;

  auto dispatch_outcome = [&](SvaPropEvalStatus status, uint32_t start_cycle,
                              AssertionStats& stats) {
    if (status == SvaPropEvalStatus::kPass) {
      if (a.kind == ir::AssertKind::kCover) {
        ++assertions_covered;
        ++stats.cover_count;
        if (NeedsNonFailAssertionEvent()) {
          record_event(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .scope = a.scope,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kCover,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("covered (started cycle {})", start_cycle),
          });
        } else {
          ++dropped_nonfail_assertion_events_;
        }
      } else {
        ++assertions_passed;
        ++stats.nonvacuous_pass_count;
        if (NeedsNonFailAssertionEvent()) {
          record_event(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .scope = a.scope,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kPass,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("passed (started cycle {})", start_cycle),
          });
        } else {
          ++dropped_nonfail_assertion_events_;
        }
      }
      if (mon.ctl.pass_nonvacuous_enabled && a.pass_stmt != nullptr) {
        ++stats.pass_action_count;
        queued_stmts[num_actions] = a.pass_stmt.get();
        queued_muts[num_actions] = meta.pass_action_mutates;
        ++num_actions;
      }
      return;
    }

    if (status == SvaPropEvalStatus::kVacuousPass) {
      if (a.kind != ir::AssertKind::kCover) {
        ++assertions_vacuous;
        ++stats.vacuous_pass_count;
        const bool wants_vac_hook = has_hook && owner_kernel_->hook_->WantsVacuousAssertionEvents();
        const bool retain_vac =
            trace_vacuous_asserts_ &&
            CanRetainNonFailAssertionEvent();
        if (retain_vac || wants_vac_hook) {
          AssertionEvent ev{
              .time = now,
              .cycle = mon.cycle,
              .scope = a.scope,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kVacuous,
              .is_concurrent = true,
              .loc = a.loc,
              .message = "vacuous pass (antecedent false)",
          };
          if (trace_vacuous_asserts_) {
            record_event(std::move(ev));
          } else {
            mutated_state_or_ctl = true;
            owner_kernel_->hook_->OnAssertionEvent(ev);
          }
        } else if (trace_vacuous_asserts_) {
          ++dropped_nonfail_assertion_events_;
        }
        if (mon.ctl.pass_vacuous_enabled && a.pass_stmt != nullptr) {
          ++stats.pass_action_count;
          queued_stmts[num_actions] = a.pass_stmt.get();
          queued_muts[num_actions] = meta.pass_action_mutates;
          ++num_actions;
        }
      }
      return;
    }

    if (IsSvaPropFail(status) && a.kind != ir::AssertKind::kCover) {
      const bool has_fail_action = (a.fail_stmt != nullptr);
      ++assertions_failed;
      if (!has_fail_action) {
        ++assertions_failed_unhandled;
      }
      ++stats.fail_count;
      record_event(AssertionEvent{
          .time = now,
          .cycle = mon.cycle,
          .scope = a.scope,
          .label = a.label,
          .kind = kstr,
          .outcome = AssertionOutcome::kFail,
          .is_concurrent = true,
          .has_fail_action = has_fail_action,
          .loc = a.loc,
          .message = fmt::format("assertion '{}' failed at t={} cycle={} (started cycle {})",
                                 a.label, now, mon.cycle, start_cycle),
      });
      if (mon.ctl.fail_enabled && has_fail_action) {
        ++stats.fail_action_count;
        queued_stmts[num_actions] = a.fail_stmt.get();
        queued_muts[num_actions] = meta.fail_action_mutates;
        ++num_actions;
      }
    }
  };

  if (out.resolved_pending || out.fresh != StagedSvaOutcome::FreshOutcome::kNone) {
    AssertionStats& stats = MonitorAssertionStats(aid, a);
    if (out.resolved_pending) {
      // Clear pending slot before dispatching so re-entrant vpi_control hooks
      // cannot double-kill an attempt that has already resolved on this tick.
      mon.prop_attempts.clear();
      dispatch_outcome(out.pending_passed ? SvaPropEvalStatus::kPass : SvaPropEvalStatus::kFail,
                       out.pending_start_cycle, stats);
    }
    if (out.fresh != StagedSvaOutcome::FreshOutcome::kNone && mon.ctl.enabled) {
      ++stats.attempts;
      switch (out.fresh) {
        case StagedSvaOutcome::FreshOutcome::kPass:
          dispatch_outcome(SvaPropEvalStatus::kPass, mon.cycle, stats);
          break;
        case StagedSvaOutcome::FreshOutcome::kFail:
          dispatch_outcome(SvaPropEvalStatus::kFail, mon.cycle, stats);
          break;
        case StagedSvaOutcome::FreshOutcome::kVacuousPass:
          dispatch_outcome(SvaPropEvalStatus::kVacuousPass, mon.cycle, stats);
          break;
        case StagedSvaOutcome::FreshOutcome::kSpawnPendingNonOverlap:
          // Retain vector capacity from prior clear() (zero steady-state alloc).
          mon.prop_attempts.push_back(SvaPropAttempt{
              .start_cycle = mon.cycle,
              .start_time = now,
              .is_fast_nonoverlap = true,
          });
          break;
        case StagedSvaOutcome::FreshOutcome::kNone:
          break;
      }
    }
  }

  for (uint32_t k = 0u; k < num_actions; ++k) {
    if (queued_muts[k]) {
      mutated_state_or_ctl = true;
    }
    ExecSvaActionStmt(design, state, queued_stmts[k], now, nullptr, nullptr, a.scope,
                      a.hier_scope_path);
  }
}

void Kernel::Impl::EvaluateSvaTicksWithFastpath(const ir::SimDesign& design, StateBuffer& state,
                                                const std::vector<uint32_t>& ticks, uint64_t now) {
  const auto fast_env_ok = [&]() noexcept {
    return sva_read_overlay_ == nullptr && xprop_overlay_ == nullptr &&
           (owner_kernel_ == nullptr || owner_kernel_->code_cov_ == nullptr);
  };
  const bool fast_global_ok = fast_env_ok() && CertCoversSignalPlanes(layout_cert, state) &&
                              CertCoversSignalPlanes(layout_cert, preponed_state);
  ResetBatchCache reset_cache;
  SvaEvalShared eval_shared{
      .design = &design,
      .live_state = &state,
      .prep_state = &preponed_state,
      .clock_history = &clock_sva_history,
      .initial_snapshot = sva_initial_snapshot.get(),
      .tracked_sig_to_slot = &sva_tracked_sig_to_slot_,
      .live_has_force = state.HasAnyActiveForce(),
      .prep_has_force = preponed_state.HasAnyActiveForce(),
  };

  bool ran_parallel = false;
  if (fast_global_ok && owner_kernel_ != nullptr &&
      owner_kernel_->options_.backend == BackendKind::kCpuParallel &&
      ticks.size() >= kMinParallelSvaTicks) {
    EnsureWavePoolInitialized();
    if (wave_pool != nullptr && wave_pool->ThreadCount() > 1u) {
      if (pending_sva_tick_queued_.size() < design.assertions.size()) {
        pending_sva_tick_queued_.resize(design.assertions.size(), 0u);
      }
      sva_fast_slot_eligible_.assign(ticks.size(), 0u);
      size_t fast_count = 0u;
      for (size_t i = 0u; i < ticks.size(); ++i) {
        const uint32_t aid = ticks[i];
        if (aid >= design.assertions.size() || aid >= sva_monitors.size() ||
            aid >= sva_fast_meta_.size()) {
          continue;
        }
        if (pending_sva_tick_queued_[aid] != 0u) {
          // Keep any duplicate `aid` on the serial path so workers never alias a monitor.
          continue;
        }
        pending_sva_tick_queued_[aid] = 1u;
        const DisablePrefilterRes pf =
            EvalDisablePrefilter(state, sva_fast_meta_[aid], reset_cache, eval_shared.live_has_force);
        if (pf == DisablePrefilterRes::kDisabled && design.assertions[aid].extra_clocks.empty() &&
            (sva_monitors[aid].prop_attempts.empty() ||
             CanEvalFastSvaMonitor(sva_fast_meta_[aid], sva_monitors[aid]))) {
          sva_fast_slot_eligible_[i] = 2u;
          continue;
        }
        if (CanEvalFastSvaMonitor(sva_fast_meta_[aid], sva_monitors[aid])) {
          sva_fast_slot_eligible_[i] = (pf == DisablePrefilterRes::kNotDisabled) ? 3u : 1u;
          ++fast_count;
        }
      }
      for (uint32_t aid : ticks) {
        if (aid < pending_sva_tick_queued_.size()) {
          pending_sva_tick_queued_[aid] = 0u;
        }
      }
      if (fast_count >= kMinParallelSvaTicks) {
        sva_staged_outcomes_.resize(ticks.size());
        const uint32_t max_w = wave_pool->ThreadCount();
        const uint32_t active_workers = std::min<uint32_t>(
            max_w, std::max<uint32_t>(1u, static_cast<uint32_t>(ticks.size() / 8u)));
        SvaParallelEvalCtx pctx{
            .shared = eval_shared,
            .meta = &sva_fast_meta_,
            .monitors = &sva_monitors,
            .ticks = &ticks,
            .eligible = &sva_fast_slot_eligible_,
            .outcomes = &sva_staged_outcomes_,
            .active_workers = active_workers,
        };
        wave_pool->Dispatch(ParallelSvaEvalWorker, &pctx, active_workers);
        ran_parallel = true;
      }
    }
  }

  auto commit_disabled_fast = [&](uint32_t aid, bool& slot_mutated) {
    if (sva_monitors[aid].prop_attempts.empty()) {
      ++sva_monitors[aid].cycle;
      return;
    }
    StagedSvaOutcome dis{};
    dis.evaluated = true;
    dis.disabled = true;
    dis.disabled_aborted_pending = true;
    CommitFastSvaOutcome(design, state, aid, dis, now, slot_mutated);
  };

  bool dirty_live_state_or_ctl = false;
  for (size_t i = 0u; i < ticks.size(); ++i) {
    const uint32_t aid = ticks[i];
    if (aid >= design.assertions.size() || aid >= sva_monitors.size()) {
      continue;
    }
    bool slot_mutated = false;
    if (ran_parallel && !dirty_live_state_or_ctl && sva_fast_slot_eligible_[i] != 0u) {
      if (sva_fast_slot_eligible_[i] == 2u) {
        commit_disabled_fast(aid, slot_mutated);
      } else {
        CommitFastSvaOutcome(design, state, aid, sva_staged_outcomes_[i], now, slot_mutated);
      }
      if (slot_mutated) {
        dirty_live_state_or_ctl = true;
        reset_cache.Clear();
        eval_shared.live_has_force = state.HasAnyActiveForce();
      }
      continue;
    }
    if (fast_global_ok && fast_env_ok() && CertCoversSignalPlanes(layout_cert, state) &&
        aid < sva_fast_meta_.size()) {
      const DisablePrefilterRes pf =
          EvalDisablePrefilter(state, sva_fast_meta_[aid], reset_cache, eval_shared.live_has_force);
      if (pf == DisablePrefilterRes::kDisabled && design.assertions[aid].extra_clocks.empty()) {
        if (sva_monitors[aid].prop_attempts.empty() ||
            CanEvalFastSvaMonitor(sva_fast_meta_[aid], sva_monitors[aid])) {
          commit_disabled_fast(aid, slot_mutated);
          if (slot_mutated) {
            dirty_live_state_or_ctl = true;
            reset_cache.Clear();
            eval_shared.live_has_force = state.HasAnyActiveForce();
          }
          continue;
        }
      }
      if (CanEvalFastSvaMonitor(sva_fast_meta_[aid], sva_monitors[aid])) {
        const StagedSvaOutcome out = EvalFastSvaSlot(
            eval_shared, sva_fast_meta_[aid], sva_monitors[aid],
            /*disable_already_false=*/pf == DisablePrefilterRes::kNotDisabled);
        CommitFastSvaOutcome(design, state, aid, out, now, slot_mutated);
        if (slot_mutated) {
          dirty_live_state_or_ctl = true;
          reset_cache.Clear();
          eval_shared.live_has_force = state.HasAnyActiveForce();
        }
        continue;
      }
    }
    EvaluateSingleSvaTickGeneral(design, state, aid, now, slot_mutated);
    if (slot_mutated) {
      dirty_live_state_or_ctl = true;
      reset_cache.Clear();
      eval_shared.live_has_force = state.HasAnyActiveForce();
    }
  }
}

}  // namespace svpp::sim
