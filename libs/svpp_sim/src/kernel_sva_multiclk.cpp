// =============================================================================
// kernel_sva_multiclk.cpp — Multi-Clock SVA Property Engine & Tick Driver
// =============================================================================

/// @file kernel_sva_multiclk.cpp
/// @brief IEEE 1800-2023 §16.10–§16.13 multi-clock SVA property evaluation,
///        attempt lifecycle management (`EvaluateMultiClkSvaTick`), and
///        mark-and-sweep GC root collection (`CollectSvaMultiClkLocalsForGc`).
///
/// Key invariants:
///   - Each `McPropState` carries its effective clock event `clk` (inherited
///     from its parent unless overridden by a `kClocked` node).
///   - Non-overlapping implication `s1 |=> p2` latches `after_time = ctx.now`
///     so a simultaneous edge of the consequent clock in the same time slot
///     does not launch `p2` prematurely (IEEE 1800-2023 §16.13.2).
///   - `CollectSvaMultiClkLocalsForGc` recursively registers every live local
///     vector across `McPropState` and embedded `McSeqState` subtrees.
///
/// Multi-clock sequence stepping lives in `kernel_sva_multiclk_seq.cpp`.

#include <fmt/format.h>

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "kernel_sva_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace detail {

/// Runtime tree node for a multi-clock `ir::SvaPropNode` hierarchy.
struct McPropState {
  const ir::SvaPropNode* node = nullptr;
  ir::SvaClockEvent clk;
  std::vector<Logic4> locals;
  McSeqPtr seq_inst;
  bool ante_ever_matched = false;
  bool any_conseq_passed = false;
  struct PendingConseq {
    uint64_t after_time = 0;
    std::vector<Logic4> locals;
  };
  std::vector<PendingConseq> pending_next_conseq;
  std::vector<std::unique_ptr<McPropState>> subs;
  std::unique_ptr<McPropState> sub_l;
  std::unique_ptr<McPropState> sub_r;
  bool l_done = false;
  bool r_done = false;
  bool l_vac = false;
  bool r_vac = false;
  bool initialized_ifelse = false;
};

void CollectMcPropLocals(const McPropState* prop, std::vector<const std::vector<Logic4>*>& out) {
  if (prop == nullptr) {
    return;
  }
  if (!prop->locals.empty()) {
    out.push_back(&prop->locals);
  }
  CollectMcSeqLocalsForGc(prop->seq_inst.get(), out);
  for (const McPropState::PendingConseq& pc : prop->pending_next_conseq) {
    if (!pc.locals.empty()) {
      out.push_back(&pc.locals);
    }
  }
  for (const std::unique_ptr<McPropState>& sub : prop->subs) {
    CollectMcPropLocals(sub.get(), out);
  }
  CollectMcPropLocals(prop->sub_l.get(), out);
  CollectMcPropLocals(prop->sub_r.get(), out);
}

std::unique_ptr<McPropState> MakeMcPropState(const ir::SvaPropNode* node, ir::SvaClockEvent clk,
                                             std::vector<Logic4> locals) {
  auto p = std::make_unique<McPropState>();
  p->node = node;
  p->clk = clk;
  p->locals = std::move(locals);
  if (node == nullptr) {
    return p;
  }
  const auto k = node->kind;
  if (k == ir::SvaPropNode::Kind::kClocked) {
    p->clk = node->clock.IsValid() ? node->clock : clk;
    p->sub_l = MakeMcPropState(node->lhs.get(), p->clk, p->locals);
  } else if (k == ir::SvaPropNode::Kind::kSequence || k == ir::SvaPropNode::Kind::kOverlapImpl ||
             k == ir::SvaPropNode::Kind::kNonOverlapImpl) {
    p->seq_inst = MakeMcSeqState(node->seq.get(), clk, p->locals);
  } else if (k == ir::SvaPropNode::Kind::kNot || k == ir::SvaPropNode::Kind::kAcceptOn ||
             k == ir::SvaPropNode::Kind::kRejectOn || k == ir::SvaPropNode::Kind::kSyncAcceptOn ||
             k == ir::SvaPropNode::Kind::kSyncRejectOn) {
    p->sub_l = MakeMcPropState(node->lhs.get(), clk, p->locals);
  } else if (k == ir::SvaPropNode::Kind::kAnd || k == ir::SvaPropNode::Kind::kOr ||
             k == ir::SvaPropNode::Kind::kImplies) {
    p->sub_l = MakeMcPropState(node->lhs.get(), clk, p->locals);
    p->sub_r = MakeMcPropState(node->rhs.get(), clk, p->locals);
  }
  return p;
}

}  // namespace detail

SvaPropEvalStatus Kernel::Impl::McEvalCtx::StepProp(McPropState& p) const {
  const McEvalCtx& ctx = *this;
  const ir::SvaPropNode* n = p.node;
  if (n == nullptr) {
    return SvaPropEvalStatus::kVacuousPass;
  }
  auto step_conseq = [&](std::unique_ptr<McPropState> c,
                         std::vector<std::unique_ptr<McPropState>>& out) -> bool {
    const SvaPropEvalStatus cs = ctx.StepProp(*c);
    if (IsSvaPropFail(cs)) {
      return true;
    }
    if (cs == SvaPropEvalStatus::kPass) {
      p.any_conseq_passed = true;
    } else if (cs == SvaPropEvalStatus::kPending) {
      out.push_back(std::move(c));
    }
    return false;
  };
  switch (n->kind) {
    case ir::SvaPropNode::Kind::kClocked: {
      if (p.sub_l == nullptr) {
        return SvaPropEvalStatus::kFail;
      }
      const auto* saved = ctx.SwapHistory(p.clk);
      const SvaPropEvalStatus r = ctx.StepProp(*p.sub_l);
      ctx.impl.active_sva_history_ = saved;
      return r;
    }
    case ir::SvaPropNode::Kind::kSequence: {
      if (p.seq_inst == nullptr) {
        return SvaPropEvalStatus::kFail;
      }
      SvaSeqStepResult sr = ctx.StepSeq(*p.seq_inst);
      if (!sr.matches.empty() || !sr.alive) {
        p.seq_inst.reset();
        return !sr.matches.empty() ? SvaPropEvalStatus::kPass : SvaPropEvalStatus::kFail;
      }
      return SvaPropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl: {
      const bool overlap = (n->kind == ir::SvaPropNode::Kind::kOverlapImpl);
      std::vector<McPropState::PendingConseq> still_pending;
      for (auto& pc : p.pending_next_conseq) {
        if (ctx.now > pc.after_time) {
          p.subs.push_back(MakeMcPropState(n->rhs.get(), p.clk, std::move(pc.locals)));
        } else {
          still_pending.push_back(std::move(pc));
        }
      }
      p.pending_next_conseq = std::move(still_pending);

      std::vector<std::unique_ptr<McPropState>> next_subs;
      for (auto& sub : p.subs) {
        if (step_conseq(std::move(sub), next_subs)) {
          return SvaPropEvalStatus::kFail;
        }
      }
      if (p.seq_inst != nullptr) {
        SvaSeqStepResult ar = ctx.StepSeq(*p.seq_inst);
        for (auto& ml : ar.matches) {
          p.ante_ever_matched = true;
          if (overlap) {
            if (step_conseq(MakeMcPropState(n->rhs.get(), p.clk, std::move(ml)), next_subs)) {
              return SvaPropEvalStatus::kFail;
            }
          } else {
            p.pending_next_conseq.push_back({.after_time = ctx.now, .locals = std::move(ml)});
          }
        }
        if (!ar.alive) {
          p.seq_inst.reset();
        }
      }
      p.subs = std::move(next_subs);
      if (p.seq_inst == nullptr && p.pending_next_conseq.empty() && p.subs.empty()) {
        return (!p.ante_ever_matched || !p.any_conseq_passed) ? SvaPropEvalStatus::kVacuousPass
                                                              : SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kNot: {
      if (p.sub_l == nullptr) {
        return SvaPropEvalStatus::kFail;
      }
      constexpr std::array<SvaPropEvalStatus, 5> kInv = {
          SvaPropEvalStatus::kPending, SvaPropEvalStatus::kFail, SvaPropEvalStatus::kVacuousFail,
          SvaPropEvalStatus::kPass, SvaPropEvalStatus::kVacuousPass};
      return kInv[static_cast<size_t>(ctx.StepProp(*p.sub_l))];
    }
    case ir::SvaPropNode::Kind::kAnd: {
      auto step_side = [&](std::unique_ptr<McPropState>& sub, bool& done, bool& vac) {
        if (done || sub == nullptr) {
          return false;
        }
        const SvaPropEvalStatus rs = ctx.StepProp(*sub);
        if (IsSvaPropFail(rs)) {
          return true;
        }
        if (rs != SvaPropEvalStatus::kPending) {
          done = true;
          vac = (rs == SvaPropEvalStatus::kVacuousPass);
          sub.reset();
        }
        return false;
      };
      if (step_side(p.sub_l, p.l_done, p.l_vac) || step_side(p.sub_r, p.r_done, p.r_vac)) {
        return SvaPropEvalStatus::kFail;
      }
      if (p.l_done && p.r_done) {
        return (p.l_vac && p.r_vac) ? SvaPropEvalStatus::kVacuousPass : SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kOr: {
      SvaPropEvalStatus best = SvaPropEvalStatus::kPending;
      for (auto* sub : {&p.sub_l, &p.sub_r}) {
        if (*sub == nullptr) {
          continue;
        }
        const SvaPropEvalStatus rs = ctx.StepProp(**sub);
        if (rs == SvaPropEvalStatus::kPass) {
          return SvaPropEvalStatus::kPass;
        }
        if (rs == SvaPropEvalStatus::kVacuousPass) {
          best = SvaPropEvalStatus::kVacuousPass;
        } else if (IsSvaPropFail(rs)) {
          sub->reset();
        }
      }
      if (best != SvaPropEvalStatus::kPending) {
        return best;
      }
      return (p.sub_l == nullptr && p.sub_r == nullptr) ? SvaPropEvalStatus::kFail
                                                        : SvaPropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kIfElse: {
      if (!p.initialized_ifelse) {
        if (!SvaClockFired(ctx.fired, p.clk)) {
          return SvaPropEvalStatus::kPending;
        }
        p.initialized_ifelse = true;
        const bool ok = n->cond != nullptr && ctx.EvalBool(*n->cond, p.locals);
        if (ok) {
          p.sub_l = MakeMcPropState(n->lhs.get(), p.clk, p.locals);
        } else if (n->rhs != nullptr) {
          p.sub_l = MakeMcPropState(n->rhs.get(), p.clk, p.locals);
        } else {
          return SvaPropEvalStatus::kVacuousPass;
        }
      }
      return p.sub_l != nullptr ? ctx.StepProp(*p.sub_l) : SvaPropEvalStatus::kVacuousPass;
    }
    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn:
    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn: {
      const bool is_accept = (n->kind == ir::SvaPropNode::Kind::kAcceptOn ||
                              n->kind == ir::SvaPropNode::Kind::kSyncAcceptOn);
      const bool is_async = (n->kind == ir::SvaPropNode::Kind::kAcceptOn ||
                             n->kind == ir::SvaPropNode::Kind::kRejectOn);
      if (n->cond != nullptr && (is_async || SvaClockFired(ctx.fired, p.clk)) &&
          (ctx.EvalBool(*n->cond, p.locals) ||
           (is_async && ctx.EvalBool(*n->cond, p.locals, true)))) {
        return is_accept ? SvaPropEvalStatus::kPass : SvaPropEvalStatus::kFail;
      }
      return p.sub_l != nullptr ? ctx.StepProp(*p.sub_l) : SvaPropEvalStatus::kPass;
    }
    default:
      return SvaPropEvalStatus::kPending;
  }
}

namespace detail {

struct SvaMultiClkAttempt {
  uint32_t start_cycle = 0;
  uint64_t start_time = 0;
  std::unique_ptr<McPropState> root;
};

void SvaMultiClkAttemptDeleter::operator()(SvaMultiClkAttempt* p) const noexcept {
  delete p;
}

void CollectSvaMultiClkLocalsForGc(const SvaMultiClkAttempt* att,
                                   std::vector<const std::vector<Logic4>*>& out) {
  if (att == nullptr) {
    return;
  }
  CollectMcPropLocals(att->root.get(), out);
}

}  // namespace detail

void Kernel::Impl::EvaluateMultiClkSvaTick(const ir::SimDesign& design, StateBuffer& state,
                                           uint32_t aid, uint64_t now) {
  if (aid >= design.assertions.size() || aid >= sva_monitors.size()) {
    return;
  }
  const ir::SimConcurrentAssert& a = design.assertions[aid];
  SvaMonitorState& mon = sva_monitors[aid];
  const ir::SvaClockEvent lead_clk{.sig = a.clock_sig, .edge = a.clock_edge};
  const bool lead_fired = SvaClockFired(fired_sva_clocks, lead_clk);
  if (lead_fired) {
    ++mon.cycle;
  }

  const std::deque<StateBuffer>* prev_hist = active_sva_history_;
  active_sva_history_ = &mon.history;
  const char* kstr = SvaAssertKindStr(a.kind);
  const std::vector<Logic4> empty_locs;
  const McEvalCtx ctx{.impl = *this,
                      .design = design,
                      .st = preponed_state,
                      .live_st = state,
                      .a = a,
                      .fired = fired_sva_clocks,
                      .now = now};

  auto record_event = [&](AssertionOutcome outcome, std::string msg) {
    RecordAssertionEvent(AssertionEvent{
        .time = now,
        .cycle = mon.cycle,
        .label = a.label,
        .kind = kstr,
        .outcome = outcome,
        .is_concurrent = true,
        .loc = a.loc,
        .message = std::move(msg),
    });
  };
  auto push_history = [&]() {
    if (lead_fired) {
      mon.history.push_back(preponed_state);
      if (mon.history.size() > sva_history_limit_) {
        mon.history.pop_front();
      }
    }
  };

  if (a.disable_iff != nullptr && (ctx.EvalBool(*a.disable_iff, empty_locs) ||
                                   ctx.EvalBool(*a.disable_iff, empty_locs, true))) {
    if (!mon.multiclk_attempts.empty()) {
      mon.multiclk_attempts.clear();
      ++assertions_disabled;
      ++EnsureAssertionStats(a.label, kstr, true).disabled_count;
      record_event(AssertionOutcome::kDisabled, "disabled via disable iff");
    }
    push_history();
    active_sva_history_ = prev_hist;
    return;
  }

  if (lead_fired && a.root_prop != nullptr && !a.is_expect && mon.ctl.enabled) {
    std::vector<Logic4> init_locs;
    init_locs.reserve(a.local_vars.size());
    for (const ir::LocalSlotMeta& lm : a.local_vars) {
      init_locs.push_back(lm.init_val);
    }
    mon.multiclk_attempts.push_back(SvaMultiClkAttemptPtr(new SvaMultiClkAttempt{
        .start_cycle = mon.cycle,
        .start_time = now,
        .root = MakeMcPropState(a.root_prop.get(), lead_clk, std::move(init_locs)),
    }));
    ++EnsureAssertionStats(a.label, kstr, true).attempts;
  }

  struct QueuedAction {
    const ir::IrStmt* stmt = nullptr;
    std::vector<Logic4> locals;
  };
  std::vector<SvaMultiClkAttemptPtr> attempts = std::move(mon.multiclk_attempts);
  mon.multiclk_attempts.clear();
  std::vector<SvaMultiClkAttemptPtr> surviving;
  std::vector<QueuedAction> queued_actions;

  for (auto& att : attempts) {
    if (att == nullptr || att->root == nullptr) {
      continue;
    }
    const SvaPropEvalStatus st_res = ctx.StepProp(*att->root);
    AssertionStats& stats = EnsureAssertionStats(a.label, kstr, true);
    if (st_res == SvaPropEvalStatus::kPass) {
      const bool is_cov = (a.kind == ir::AssertKind::kCover);
      ++(is_cov ? assertions_covered : assertions_passed);
      ++(is_cov ? stats.cover_count : stats.nonvacuous_pass_count);
      record_event(is_cov ? AssertionOutcome::kCover : AssertionOutcome::kPass,
                   fmt::format("multi-clock {} (started cycle {})", is_cov ? "covered" : "passed",
                               att->start_cycle));
      if (mon.ctl.pass_nonvacuous_enabled && a.pass_stmt != nullptr) {
        ++stats.pass_action_count;
        queued_actions.push_back({.stmt = a.pass_stmt.get(), .locals = att->root->locals});
      }
    } else if (st_res == SvaPropEvalStatus::kVacuousPass || IsSvaPropFail(st_res)) {
      if (a.kind != ir::AssertKind::kCover) {
        const bool is_fail = IsSvaPropFail(st_res);
        ++(is_fail ? assertions_failed : assertions_vacuous);
        ++(is_fail ? stats.fail_count : stats.vacuous_pass_count);
        record_event(is_fail ? AssertionOutcome::kFail : AssertionOutcome::kVacuous,
                     is_fail ? fmt::format("multi-clock assertion '{}' failed at t={} "
                                           "(started cycle {})",
                                           a.label, now, att->start_cycle)
                             : "multi-clock vacuous pass");
        const bool act_en = is_fail ? mon.ctl.fail_enabled : mon.ctl.pass_vacuous_enabled;
        const ir::IrStmt* act_st = is_fail ? a.fail_stmt.get() : a.pass_stmt.get();
        if (act_en && act_st != nullptr) {
          ++(is_fail ? stats.fail_action_count : stats.pass_action_count);
          queued_actions.push_back({.stmt = act_st, .locals = att->root->locals});
        }
      }
    } else {
      surviving.push_back(std::move(att));
    }
  }
  mon.multiclk_attempts = std::move(surviving);
  push_history();
  active_sva_history_ = prev_hist;

  FlushPendingSvaMatchCalls(design, state, now);
  for (const QueuedAction& act : queued_actions) {
    ExecSvaActionStmt(design, state, act.stmt, now, &act.locals);
  }
}

}  // namespace svpp::sim
