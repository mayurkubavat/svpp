// =============================================================================
// libs/svpp_sim/src/kernel_sva_multiclk.cpp — IEEE 1800-2023 §16.10-§16.13
// Multi-Clock SVA Sequence & Property Engine
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr size_t kMaxMultiClkHistory = 64u;

uint64_t MakeClkKey(SignalId sig, ir::IrEdge edge) noexcept {
  return (static_cast<uint64_t>(sig.raw) << 2u) | static_cast<uint64_t>(edge);
}

uint32_t DecMultiBound(uint32_t v) noexcept {
  return (v == ir::kIrSvaUnbounded) ? ir::kIrSvaUnbounded : (v > 0u ? v - 1u : 0u);
}

bool MultiLocalsEqual(const std::vector<Logic4>& a, const std::vector<Logic4>& b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (!EvalCaseEq(a[i], b[i], false).IsTrue())
      return false;
  }
  return true;
}

void PushUniqueMultiLocals(std::vector<std::vector<Logic4>>& out, std::vector<Logic4> cand) {
  for (const auto& ex : out) {
    if (MultiLocalsEqual(ex, cand))
      return;
  }
  out.push_back(std::move(cand));
}

void MergeUniqueMatches(std::vector<std::vector<Logic4>>& dst,
                        std::vector<std::vector<Logic4>>& src) {
  for (auto& ml : src) {
    PushUniqueMultiLocals(dst, std::move(ml));
  }
}

bool ClockFired(const std::vector<ir::SvaClockEvent>& fired,
                const ir::SvaClockEvent& clk) noexcept {
  return clk.IsValid() && std::ranges::find(fired, clk) != fired.end();
}

ir::SvaClockEvent LeadingSeqClock(const ir::SvaSeqNode* n,
                                  const ir::SvaClockEvent& inherited) noexcept {
  if (n == nullptr) {
    return inherited;
  }
  switch (n->kind) {
    case ir::SvaSeqNode::Kind::kClocked:
      return n->clock.IsValid() ? n->clock : inherited;
    case ir::SvaSeqNode::Kind::kMatchItem:
    case ir::SvaSeqNode::Kind::kRepeat:
      return LeadingSeqClock(n->lhs.get(), inherited);
    case ir::SvaSeqNode::Kind::kConcat:
      return LeadingSeqClock(n->lhs != nullptr ? n->lhs.get() : n->rhs.get(), inherited);
    case ir::SvaSeqNode::Kind::kThroughout:
      return LeadingSeqClock(n->rhs.get(), inherited);
    default:
      return inherited;
  }
}

enum class McPropStatus : uint8_t { kPending, kPass, kVacuousPass, kFail, kVacuousFail };

bool IsMcFail(McPropStatus s) noexcept {
  return s == McPropStatus::kFail || s == McPropStatus::kVacuousFail;
}

const char* McAssertKindStr(ir::AssertKind k) noexcept {
  if (k == ir::AssertKind::kAssume)
    return "assume";
  if (k == ir::AssertKind::kCover)
    return "cover";
  return (k == ir::AssertKind::kExpect) ? "expect" : "assert";
}

struct McSeqState {
  const ir::SvaSeqNode* node = nullptr;
  ir::SvaClockEvent clk;
  std::vector<Logic4> locals;

  struct PendingDelay {
    uint32_t rem_min = 0;
    uint32_t rem_max = 0;
    std::optional<uint64_t> wait_after_time;
    std::vector<Logic4> locals;
  };
  struct ConsecRound {
    uint32_t count = 0;
    std::unique_ptr<McSeqState> inst;
  };
  struct PendingRound {
    uint32_t count = 0;
    std::vector<Logic4> locals;
  };

  std::unique_ptr<McSeqState> lhs;
  std::unique_ptr<McSeqState> rhs;
  std::vector<PendingDelay> delays;
  std::vector<std::unique_ptr<McSeqState>> rhs_insts;
  std::vector<ConsecRound> consec_active;
  std::vector<PendingRound> consec_next;
  uint32_t rep_count = 0;
  bool rep_done = false;
  bool lhs_ever_matched = false;
  bool rhs_ever_matched = false;
};

struct McPropState {
  const ir::SvaPropNode* node = nullptr;
  ir::SvaClockEvent clk;
  std::vector<Logic4> locals;
  std::unique_ptr<McSeqState> seq_inst;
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

std::unique_ptr<McSeqState> MakeMcSeqState(const ir::SvaSeqNode* node, ir::SvaClockEvent clk,
                                           std::vector<Logic4> locals) {
  auto s = std::make_unique<McSeqState>();
  s->node = node;
  s->clk = clk;
  s->locals = std::move(locals);
  if (node == nullptr)
    return s;
  const auto k = node->kind;
  if (k == ir::SvaSeqNode::Kind::kClocked) {
    s->clk = node->clock.IsValid() ? node->clock : clk;
    s->lhs = MakeMcSeqState(node->lhs.get(), s->clk, s->locals);
  } else if (k == ir::SvaSeqNode::Kind::kMatchItem ||
             (k == ir::SvaSeqNode::Kind::kConcat && node->lhs != nullptr)) {
    s->lhs = MakeMcSeqState(node->lhs.get(), clk, s->locals);
  } else if (k == ir::SvaSeqNode::Kind::kConcat) {
    s->delays.push_back({.rem_min = node->min_val, .rem_max = node->max_val, .locals = s->locals});
  } else if (k == ir::SvaSeqNode::Kind::kRepeat) {
    if (node->repeat_kind == ir::IrSvaRepeatKind::kConsecutive && node->max_val != 0u &&
        node->lhs != nullptr) {
      s->consec_active.push_back(
          {.count = 0, .inst = MakeMcSeqState(node->lhs.get(), clk, s->locals)});
    }
  } else if (k == ir::SvaSeqNode::Kind::kThroughout || k == ir::SvaSeqNode::Kind::kWithin) {
    s->rhs = MakeMcSeqState(node->rhs.get(), clk, s->locals);
  } else if (k == ir::SvaSeqNode::Kind::kIntersect || k == ir::SvaSeqNode::Kind::kAnd ||
             k == ir::SvaSeqNode::Kind::kOr) {
    s->lhs = MakeMcSeqState(node->lhs.get(), clk, s->locals);
    s->rhs = MakeMcSeqState(node->rhs.get(), clk, s->locals);
  }
  return s;
}

std::unique_ptr<McPropState> MakeMcPropState(const ir::SvaPropNode* node, ir::SvaClockEvent clk,
                                             std::vector<Logic4> locals) {
  auto p = std::make_unique<McPropState>();
  p->node = node;
  p->clk = clk;
  p->locals = std::move(locals);
  if (node == nullptr)
    return p;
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

template <typename ImplT>
struct McEvalCtx {
  ImplT& impl;
  const ir::SimDesign& design;
  const StateBuffer& st;
  const StateBuffer& live_st;
  const ir::SimConcurrentAssert& a;
  const std::vector<ir::SvaClockEvent>& fired;
  uint64_t now = 0;

  bool EvalBool(const ir::IrExpr& e, const std::vector<Logic4>& locs, bool use_live = false) const {
    return impl.EvalExpr(design, use_live ? live_st : st, e, locs, now, 0).logic.IsTrue();
  }

  const std::deque<StateBuffer>* SwapHistory(const ir::SvaClockEvent& clk) const {
    const std::deque<StateBuffer>* saved = impl.active_sva_history_;
    if (clk.IsValid()) {
      if (const auto hit = impl.clock_sva_history.find(MakeClkKey(clk.sig, clk.edge));
          hit != impl.clock_sva_history.end()) {
        impl.active_sva_history_ = &hit->second;
      }
    }
    return saved;
  }
};

void PushUniqueMcDelay(std::vector<McSeqState::PendingDelay>& out, McSeqState::PendingDelay cand) {
  for (const auto& d : out) {
    if (d.rem_min == cand.rem_min && d.rem_max == cand.rem_max &&
        d.wait_after_time == cand.wait_after_time && MultiLocalsEqual(d.locals, cand.locals)) {
      return;
    }
  }
  out.push_back(std::move(cand));
}

template <typename ImplT>
void ApplyMultiClkMatchItems(const McEvalCtx<ImplT>& ctx,
                             const std::vector<ir::SvaLocalAssignIr>& items,
                             std::vector<Logic4>& locs) {
  for (const ir::SvaLocalAssignIr& ma : items) {
    if (ma.call_stmt != nullptr) {
      ctx.impl.pending_sva_match_calls.push_back(
          typename ImplT::QueuedSvaMatchCall{.stmt = ma.call_stmt.get(), .locals = locs});
      continue;
    }
    if (ma.local_slot >= locs.size() || ma.rhs == nullptr) {
      continue;
    }
    const bool has_meta = ma.local_slot < ctx.a.local_vars.size();
    const uint32_t w = has_meta ? ctx.a.local_vars[ma.local_slot].width : 32u;
    const bool sg = has_meta ? ctx.a.local_vars[ma.local_slot].is_signed : true;
    Logic4 val = ctx.impl.EvalExpr(ctx.design, ctx.st, *ma.rhs, locs, ctx.now, 0, w).logic;
    if (ma.compound_op.has_value()) {
      val = EvalBinary(*ma.compound_op, locs[ma.local_slot], val);
    }
    locs[ma.local_slot] = val.Resize(w, sg);
  }
}

template <typename ImplT>
SvaSeqStepResult StepMcSeq(const McEvalCtx<ImplT>& ctx, McSeqState& s) {
  SvaSeqStepResult res;
  const ir::SvaSeqNode* n = s.node;
  if (n == nullptr)
    return res;

  switch (n->kind) {
    case ir::SvaSeqNode::Kind::kClocked: {
      if (s.lhs == nullptr)
        return res;
      const auto* saved = ctx.SwapHistory(s.clk);
      res = StepMcSeq(ctx, *s.lhs);
      ctx.impl.active_sva_history_ = saved;
      if (!res.alive)
        s.lhs.reset();
      return res;
    }

    case ir::SvaSeqNode::Kind::kBool: {
      if (!ClockFired(ctx.fired, s.clk)) {
        res.alive = true;
        return res;
      }
      if (n->expr != nullptr && ctx.EvalBool(*n->expr, s.locals))
        res.matches.push_back(s.locals);
      return res;
    }

    case ir::SvaSeqNode::Kind::kMatchItem: {
      if (s.lhs == nullptr)
        return res;
      SvaSeqStepResult sub = StepMcSeq(ctx, *s.lhs);
      for (auto& ml : sub.matches) {
        ApplyMultiClkMatchItems(ctx, n->match_items, ml);
        PushUniqueMultiLocals(res.matches, std::move(ml));
      }
      res.alive = sub.alive;
      if (!res.alive)
        s.lhs.reset();
      return res;
    }

    case ir::SvaSeqNode::Kind::kConcat: {
      const ir::SvaClockEvent rhs_clk = LeadingSeqClock(n->rhs.get(), s.clk);
      const bool rhs_fired = ClockFired(ctx.fired, rhs_clk);
      const bool cross_clock = (rhs_clk != s.clk);
      std::vector<std::unique_ptr<McSeqState>> next_rhs;
      auto step_rhs = [&](std::unique_ptr<McSeqState> ri) {
        SvaSeqStepResult rr = StepMcSeq(ctx, *ri);
        MergeUniqueMatches(res.matches, rr.matches);
        if (rr.alive)
          next_rhs.push_back(std::move(ri));
      };
      for (auto& ri : s.rhs_insts)
        step_rhs(std::move(ri));
      std::vector<McSeqState::PendingDelay> next_delays;
      for (auto& d : s.delays) {
        if (!rhs_fired || (d.wait_after_time.has_value() && ctx.now <= *d.wait_after_time)) {
          PushUniqueMcDelay(next_delays, std::move(d));
          continue;
        }
        if (d.rem_min == 0u && n->rhs != nullptr)
          step_rhs(MakeMcSeqState(n->rhs.get(), s.clk, d.locals));
        if (d.rem_max > 0u)
          PushUniqueMcDelay(next_delays, {.rem_min = d.rem_min > 0u ? d.rem_min - 1u : 0u,
                                          .rem_max = DecMultiBound(d.rem_max),
                                          .locals = std::move(d.locals)});
      }
      if (s.lhs != nullptr) {
        SvaSeqStepResult lr = StepMcSeq(ctx, *s.lhs);
        for (auto& ml : lr.matches) {
          if (n->rhs == nullptr)
            continue;
          if (n->min_val == 0u) {
            if (!cross_clock || rhs_fired)
              step_rhs(MakeMcSeqState(n->rhs.get(), s.clk, ml));
            if (n->max_val > 0u)
              PushUniqueMcDelay(next_delays, {.rem_min = 0u,
                                              .rem_max = DecMultiBound(n->max_val),
                                              .wait_after_time = ctx.now,
                                              .locals = std::move(ml)});
          } else {
            PushUniqueMcDelay(next_delays, {.rem_min = n->min_val - 1u,
                                            .rem_max = DecMultiBound(n->max_val),
                                            .wait_after_time = ctx.now,
                                            .locals = std::move(ml)});
          }
        }
        if (!lr.alive)
          s.lhs.reset();
      }
      s.delays = std::move(next_delays);
      s.rhs_insts = std::move(next_rhs);
      res.alive = (s.lhs != nullptr) || !s.delays.empty() || !s.rhs_insts.empty();
      return res;
    }

    case ir::SvaSeqNode::Kind::kRepeat: {
      if (!ClockFired(ctx.fired, s.clk)) {
        res.alive = true;
        return res;
      }
      const bool unb = (n->max_val == ir::kIrSvaUnbounded);
      if (n->repeat_kind != ir::IrSvaRepeatKind::kConsecutive) {
        if (s.rep_done || n->lhs == nullptr || n->lhs->expr == nullptr)
          return res;
        const bool hit = ctx.EvalBool(*n->lhs->expr, s.locals);
        if (hit)
          ++s.rep_count;
        if (n->repeat_kind == ir::IrSvaRepeatKind::kGoto) {
          if (hit && s.rep_count >= n->min_val && (unb || s.rep_count <= n->max_val))
            res.matches.push_back(s.locals);
          if (hit && !unb && s.rep_count >= n->max_val)
            s.rep_done = true;
        } else if (!unb && s.rep_count > n->max_val) {
          s.rep_done = true;
        } else if (s.rep_count >= n->min_val) {
          res.matches.push_back(s.locals);
        }
        res.alive = !s.rep_done;
        return res;
      }
      const uint32_t eff_min = std::max<uint32_t>(1u, n->min_val);
      for (auto& pr : s.consec_next)
        s.consec_active.push_back(
            {.count = pr.count, .inst = MakeMcSeqState(n->lhs.get(), s.clk, std::move(pr.locals))});
      s.consec_next.clear();
      std::vector<McSeqState::ConsecRound> surviving;
      for (auto& r : s.consec_active) {
        SvaSeqStepResult sr = StepMcSeq(ctx, *r.inst);
        for (auto& ml : sr.matches) {
          const uint32_t next_cnt = r.count + 1u;
          if (next_cnt >= eff_min && (unb || next_cnt <= n->max_val))
            PushUniqueMultiLocals(res.matches, ml);
          if (unb || next_cnt < n->max_val)
            s.consec_next.push_back({.count = (unb && next_cnt >= eff_min) ? eff_min : next_cnt,
                                     .locals = std::move(ml)});
        }
        if (sr.alive)
          surviving.push_back(std::move(r));
      }
      s.consec_active = std::move(surviving);
      res.alive = !s.consec_active.empty() || !s.consec_next.empty();
      return res;
    }

    case ir::SvaSeqNode::Kind::kThroughout:
    case ir::SvaSeqNode::Kind::kWithin: {
      if (s.rhs == nullptr)
        return res;
      if (n->kind == ir::SvaSeqNode::Kind::kThroughout &&
          (n->expr == nullptr ||
           (ClockFired(ctx.fired, s.clk) && !ctx.EvalBool(*n->expr, s.locals)))) {
        s.rhs.reset();
        return res;
      }
      res = StepMcSeq(ctx, *s.rhs);
      if (!res.alive) {
        s.rhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kAnd:
    case ir::SvaSeqNode::Kind::kIntersect:
    case ir::SvaSeqNode::Kind::kOr: {
      auto step_opt = [&](std::unique_ptr<McSeqState>& child) {
        SvaSeqStepResult r;
        if (child != nullptr) {
          r = StepMcSeq(ctx, *child);
          if (!r.alive) {
            child.reset();
          }
        }
        return r;
      };
      SvaSeqStepResult lr = step_opt(s.lhs);
      SvaSeqStepResult rr = step_opt(s.rhs);
      if (n->kind == ir::SvaSeqNode::Kind::kOr) {
        MergeUniqueMatches(res.matches, lr.matches);
        MergeUniqueMatches(res.matches, rr.matches);
        res.alive = (s.lhs != nullptr) || (s.rhs != nullptr);
        return res;
      }
      if (n->kind == ir::SvaSeqNode::Kind::kIntersect) {
        if (!lr.matches.empty() && !rr.matches.empty()) {
          MergeUniqueMatches(res.matches, lr.matches);
        }
        res.alive = (s.lhs != nullptr) && (s.rhs != nullptr);
        return res;
      }
      s.lhs_ever_matched |= !lr.matches.empty();
      s.rhs_ever_matched |= !rr.matches.empty();
      if (!lr.matches.empty() && s.rhs_ever_matched) {
        MergeUniqueMatches(res.matches, lr.matches);
      } else if (!rr.matches.empty() && s.lhs_ever_matched) {
        MergeUniqueMatches(res.matches, rr.matches);
      }
      res.alive = ((s.lhs != nullptr) && (s.rhs != nullptr || s.rhs_ever_matched)) ||
                  ((s.rhs != nullptr) && (s.lhs != nullptr || s.lhs_ever_matched));
      return res;
    }
  }
  return res;
}

template <typename ImplT>
McPropStatus StepMcProp(const McEvalCtx<ImplT>& ctx, McPropState& p) {
  const ir::SvaPropNode* n = p.node;
  if (n == nullptr) {
    return McPropStatus::kVacuousPass;
  }

  auto step_conseq = [&](std::unique_ptr<McPropState> c,
                         std::vector<std::unique_ptr<McPropState>>& out) -> bool {
    const McPropStatus cs = StepMcProp(ctx, *c);
    if (IsMcFail(cs))
      return true;
    if (cs == McPropStatus::kPass)
      p.any_conseq_passed = true;
    else if (cs == McPropStatus::kPending)
      out.push_back(std::move(c));
    return false;
  };
  switch (n->kind) {
    case ir::SvaPropNode::Kind::kClocked: {
      if (p.sub_l == nullptr)
        return McPropStatus::kFail;
      const auto* saved = ctx.SwapHistory(p.clk);
      const McPropStatus r = StepMcProp(ctx, *p.sub_l);
      ctx.impl.active_sva_history_ = saved;
      return r;
    }

    case ir::SvaPropNode::Kind::kSequence: {
      if (p.seq_inst == nullptr)
        return McPropStatus::kFail;
      SvaSeqStepResult sr = StepMcSeq(ctx, *p.seq_inst);
      if (!sr.matches.empty() || !sr.alive) {
        p.seq_inst.reset();
        return !sr.matches.empty() ? McPropStatus::kPass : McPropStatus::kFail;
      }
      return McPropStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl: {
      const bool overlap = (n->kind == ir::SvaPropNode::Kind::kOverlapImpl);
      std::vector<McPropState::PendingConseq> still_pending;
      for (auto& pc : p.pending_next_conseq) {
        if (ctx.now > pc.after_time)
          p.subs.push_back(MakeMcPropState(n->rhs.get(), p.clk, std::move(pc.locals)));
        else
          still_pending.push_back(std::move(pc));
      }
      p.pending_next_conseq = std::move(still_pending);

      std::vector<std::unique_ptr<McPropState>> next_subs;
      for (auto& sub : p.subs) {
        if (step_conseq(std::move(sub), next_subs))
          return McPropStatus::kFail;
      }
      if (p.seq_inst != nullptr) {
        SvaSeqStepResult ar = StepMcSeq(ctx, *p.seq_inst);
        for (auto& ml : ar.matches) {
          p.ante_ever_matched = true;
          if (overlap) {
            if (step_conseq(MakeMcPropState(n->rhs.get(), p.clk, std::move(ml)), next_subs))
              return McPropStatus::kFail;
          } else {
            p.pending_next_conseq.push_back({.after_time = ctx.now, .locals = std::move(ml)});
          }
        }
        if (!ar.alive)
          p.seq_inst.reset();
      }
      p.subs = std::move(next_subs);
      if (p.seq_inst == nullptr && p.pending_next_conseq.empty() && p.subs.empty())
        return (!p.ante_ever_matched || !p.any_conseq_passed) ? McPropStatus::kVacuousPass
                                                              : McPropStatus::kPass;
      return McPropStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kNot: {
      if (p.sub_l == nullptr)
        return McPropStatus::kFail;
      constexpr std::array<McPropStatus, 5> kInv = {McPropStatus::kPending, McPropStatus::kFail,
                                                    McPropStatus::kVacuousFail, McPropStatus::kPass,
                                                    McPropStatus::kVacuousPass};
      return kInv[static_cast<size_t>(StepMcProp(ctx, *p.sub_l))];
    }

    case ir::SvaPropNode::Kind::kAnd: {
      auto step_side = [&](std::unique_ptr<McPropState>& sub, bool& done, bool& vac) {
        if (done || sub == nullptr)
          return false;
        const McPropStatus rs = StepMcProp(ctx, *sub);
        if (IsMcFail(rs))
          return true;
        if (rs != McPropStatus::kPending) {
          done = true;
          vac = (rs == McPropStatus::kVacuousPass);
          sub.reset();
        }
        return false;
      };
      if (step_side(p.sub_l, p.l_done, p.l_vac) || step_side(p.sub_r, p.r_done, p.r_vac))
        return McPropStatus::kFail;
      if (p.l_done && p.r_done)
        return (p.l_vac && p.r_vac) ? McPropStatus::kVacuousPass : McPropStatus::kPass;
      return McPropStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOr: {
      McPropStatus best = McPropStatus::kPending;
      for (auto* sub : {&p.sub_l, &p.sub_r}) {
        if (*sub == nullptr)
          continue;
        const McPropStatus rs = StepMcProp(ctx, **sub);
        if (rs == McPropStatus::kPass)
          return McPropStatus::kPass;
        if (rs == McPropStatus::kVacuousPass)
          best = McPropStatus::kVacuousPass;
        else if (IsMcFail(rs))
          sub->reset();
      }
      if (best != McPropStatus::kPending)
        return best;
      return (p.sub_l == nullptr && p.sub_r == nullptr) ? McPropStatus::kFail
                                                        : McPropStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kIfElse: {
      if (!p.initialized_ifelse) {
        if (!ClockFired(ctx.fired, p.clk))
          return McPropStatus::kPending;
        p.initialized_ifelse = true;
        const bool ok = n->cond != nullptr && ctx.EvalBool(*n->cond, p.locals);
        if (ok)
          p.sub_l = MakeMcPropState(n->lhs.get(), p.clk, p.locals);
        else if (n->rhs != nullptr)
          p.sub_l = MakeMcPropState(n->rhs.get(), p.clk, p.locals);
        else
          return McPropStatus::kVacuousPass;
      }
      return p.sub_l != nullptr ? StepMcProp(ctx, *p.sub_l) : McPropStatus::kVacuousPass;
    }

    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn:
    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn: {
      const bool is_accept = (n->kind == ir::SvaPropNode::Kind::kAcceptOn ||
                              n->kind == ir::SvaPropNode::Kind::kSyncAcceptOn);
      const bool is_async = (n->kind == ir::SvaPropNode::Kind::kAcceptOn ||
                             n->kind == ir::SvaPropNode::Kind::kRejectOn);
      if (n->cond != nullptr && (is_async || ClockFired(ctx.fired, p.clk)) &&
          (ctx.EvalBool(*n->cond, p.locals) ||
           (is_async && ctx.EvalBool(*n->cond, p.locals, true)))) {
        return is_accept ? McPropStatus::kPass : McPropStatus::kFail;
      }
      return p.sub_l != nullptr ? StepMcProp(ctx, *p.sub_l) : McPropStatus::kPass;
    }

    default:
      return McPropStatus::kPending;
  }
}

}  // namespace

namespace detail {

struct SvaMultiClkAttempt {
  uint32_t start_cycle = 0;
  uint64_t start_time = 0;
  std::unique_ptr<McPropState> root;
};

void SvaMultiClkAttemptDeleter::operator()(SvaMultiClkAttempt* p) const noexcept {
  delete p;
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
  const bool lead_fired = ClockFired(fired_sva_clocks, lead_clk);
  if (lead_fired) {
    ++mon.cycle;
  }

  const std::deque<StateBuffer>* prev_hist = active_sva_history_;
  active_sva_history_ = &mon.history;
  const char* kstr = McAssertKindStr(a.kind);
  const std::vector<Logic4> empty_locs;
  const McEvalCtx<Kernel::Impl> ctx{.impl = *this,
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
      if (mon.history.size() > kMaxMultiClkHistory) {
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
    const McPropStatus st_res = StepMcProp(ctx, *att->root);
    AssertionStats& stats = EnsureAssertionStats(a.label, kstr, true);
    if (st_res == McPropStatus::kPass) {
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
    } else if (st_res == McPropStatus::kVacuousPass || IsMcFail(st_res)) {
      if (a.kind != ir::AssertKind::kCover) {
        const bool is_fail = IsMcFail(st_res);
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
