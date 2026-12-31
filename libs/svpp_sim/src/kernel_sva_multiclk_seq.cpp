// =============================================================================
// kernel_sva_multiclk_seq.cpp — Multi-Clock SVA Sequence Engine (IEEE §16.13)
// =============================================================================

/// @file kernel_sva_multiclk_seq.cpp
/// @brief IEEE 1800-2023 §16.10–§16.13 multi-clock SVA sequence runtime engine,
///        cross-clock concatenation synchronization, sibling local-variable
///        merging, and mark-and-sweep GC root collection for `McSeqState`.
///
/// Key invariants:
///   - Each `McSeqState` carries its effective clock event `clk` (inherited
///     from its parent unless overridden by a `kClocked` node).
///   - Cross-clock concatenation `s1 ##1 s2` tags pending delays with
///     `wait_after_time = ctx.now` so a simultaneous edge of the destination
///     clock in the same simulation time slot does not consume the mandatory
///     inter-clock step (IEEE 1800-2023 §16.13.1).
///   - `kAnd` and `kIntersect` merge local-variable mutations from both sibling
///     branches against `s.locals` via `MergeSiblingSvaLocals`.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "kernel_sva_internal.hpp"

namespace svpp::sim::detail {

/// Runtime NFA node for a multi-clock `ir::SvaSeqNode` subtree.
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
    McSeqPtr inst;
  };
  struct PendingRound {
    uint32_t count = 0;
    std::vector<Logic4> locals;
  };

  McSeqPtr lhs;
  McSeqPtr rhs;
  std::vector<PendingDelay> delays;
  std::vector<McSeqPtr> rhs_insts;
  std::vector<ConsecRound> consec_active;
  std::vector<PendingRound> consec_next;
  uint32_t rep_count = 0;
  bool rep_done = false;
  std::vector<std::vector<Logic4>> lhs_matched_locals;
  std::vector<std::vector<Logic4>> rhs_matched_locals;
};

void McSeqDeleter::operator()(McSeqState* p) const noexcept {
  delete p;
}

void CollectMcSeqLocalsForGc(const McSeqState* seq, std::vector<const std::vector<Logic4>*>& out) {
  if (seq == nullptr) {
    return;
  }
  if (!seq->locals.empty()) {
    out.push_back(&seq->locals);
  }
  CollectMcSeqLocalsForGc(seq->lhs.get(), out);
  CollectMcSeqLocalsForGc(seq->rhs.get(), out);
  for (const McSeqState::PendingDelay& d : seq->delays) {
    if (!d.locals.empty()) {
      out.push_back(&d.locals);
    }
  }
  for (const McSeqPtr& ri : seq->rhs_insts) {
    CollectMcSeqLocalsForGc(ri.get(), out);
  }
  for (const McSeqState::ConsecRound& r : seq->consec_active) {
    CollectMcSeqLocalsForGc(r.inst.get(), out);
  }
  for (const McSeqState::PendingRound& pr : seq->consec_next) {
    if (!pr.locals.empty()) {
      out.push_back(&pr.locals);
    }
  }
  for (const std::vector<Logic4>& ml : seq->lhs_matched_locals) {
    if (!ml.empty()) {
      out.push_back(&ml);
    }
  }
  for (const std::vector<Logic4>& rl : seq->rhs_matched_locals) {
    if (!rl.empty()) {
      out.push_back(&rl);
    }
  }
}

namespace {

void MergeUniqueMatches(std::vector<std::vector<Logic4>>& dst,
                        std::vector<std::vector<Logic4>>& src) {
  for (auto& ml : src) {
    PushUniqueSvaLocals(dst, std::move(ml));
  }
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

void PushUniqueMcDelay(std::vector<McSeqState::PendingDelay>& out, McSeqState::PendingDelay cand) {
  for (const auto& d : out) {
    if (d.rem_min == cand.rem_min && d.rem_max == cand.rem_max &&
        d.wait_after_time == cand.wait_after_time && SvaLocalsEqual(d.locals, cand.locals)) {
      return;
    }
  }
  out.push_back(std::move(cand));
}

}  // namespace

}  // namespace svpp::sim::detail

namespace svpp::sim {

void Kernel::Impl::McEvalCtx::ApplyMatchItems(const std::vector<ir::SvaLocalAssignIr>& items,
                                              std::vector<Logic4>& locs) const {
  for (const ir::SvaLocalAssignIr& ma : items) {
    if (ma.call_stmt != nullptr) {
      impl.pending_sva_match_calls.push_back(QueuedSvaMatchCall{
          .stmt = ma.call_stmt.get(),
          .locals = locs,
          .scope = a.scope,
          .scope_path = a.hier_scope_path,
      });
      continue;
    }
    if (ma.local_slot >= locs.size() || ma.rhs == nullptr) {
      continue;
    }
    const bool has_meta = ma.local_slot < a.local_vars.size();
    const uint32_t w = has_meta ? a.local_vars[ma.local_slot].width : 32u;
    const bool sg = has_meta ? a.local_vars[ma.local_slot].is_signed : true;
    Logic4 val = impl.EvalExpr(design, st, *ma.rhs, locs, now, 0, w).logic;
    if (ma.compound_op.has_value()) {
      val = detail::EvalBinary(*ma.compound_op, locs[ma.local_slot], val);
    }
    locs[ma.local_slot] = val.Resize(w, sg);
  }
}

}  // namespace svpp::sim

namespace svpp::sim::detail {

McSeqPtr MakeMcSeqState(const ir::SvaSeqNode* node, ir::SvaClockEvent clk,
                        std::vector<Logic4> locals) {
  McSeqPtr s(new McSeqState());
  s->node = node;
  s->clk = clk;
  s->locals = std::move(locals);
  if (node == nullptr) {
    return s;
  }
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

}  // namespace svpp::sim::detail

namespace svpp::sim {

detail::SvaSeqStepResult Kernel::Impl::McEvalCtx::StepSeq(detail::McSeqState& s) const {
  using namespace detail;
  const McEvalCtx& ctx = *this;
  SvaSeqStepResult res;
  const ir::SvaSeqNode* n = s.node;
  if (n == nullptr) {
    return res;
  }

  switch (n->kind) {
    case ir::SvaSeqNode::Kind::kClocked: {
      if (s.lhs == nullptr) {
        return res;
      }
      const auto* saved = ctx.SwapHistory(s.clk);
      res = ctx.StepSeq(*s.lhs);
      ctx.impl.active_sva_history_ = saved;
      if (!res.alive) {
        s.lhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kBool: {
      if (!ctx.impl.HasFiredSvaClock(s.clk)) {
        res.alive = true;
        return res;
      }
      if (n->expr != nullptr && ctx.EvalBool(*n->expr, s.locals)) {
        res.matches.push_back(s.locals);
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kMatchItem: {
      if (s.lhs == nullptr) {
        return res;
      }
      SvaSeqStepResult sub = ctx.StepSeq(*s.lhs);
      for (auto& ml : sub.matches) {
        ctx.ApplyMatchItems(n->match_items, ml);
        PushUniqueSvaLocals(res.matches, std::move(ml));
      }
      res.alive = sub.alive;
      if (!res.alive) {
        s.lhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kConcat: {
      const ir::SvaClockEvent rhs_clk = LeadingSeqClock(n->rhs.get(), s.clk);
      const bool rhs_fired = ctx.impl.HasFiredSvaClock(rhs_clk);
      const bool cross_clock = (rhs_clk != s.clk);
      auto mc_eq = [](auto&& self, const McSeqState* a_st, const McSeqState* b_st) -> bool {
        if (a_st == b_st) {
          return true;
        }
        if (a_st == nullptr || b_st == nullptr || a_st->node != b_st->node ||
            a_st->clk != b_st->clk || a_st->rep_count != b_st->rep_count ||
            a_st->rep_done != b_st->rep_done || !SvaLocalsEqual(a_st->locals, b_st->locals) ||
            a_st->delays.size() != b_st->delays.size() ||
            a_st->rhs_insts.size() != b_st->rhs_insts.size() ||
            a_st->consec_active.size() != b_st->consec_active.size() ||
            a_st->consec_next.size() != b_st->consec_next.size() ||
            a_st->lhs_matched_locals.size() != b_st->lhs_matched_locals.size() ||
            a_st->rhs_matched_locals.size() != b_st->rhs_matched_locals.size() ||
            !self(self, a_st->lhs.get(), b_st->lhs.get()) ||
            !self(self, a_st->rhs.get(), b_st->rhs.get())) {
          return false;
        }
        for (size_t i = 0; i < a_st->delays.size(); ++i) {
          if (a_st->delays[i].rem_min != b_st->delays[i].rem_min ||
              a_st->delays[i].rem_max != b_st->delays[i].rem_max ||
              a_st->delays[i].wait_after_time != b_st->delays[i].wait_after_time ||
              !SvaLocalsEqual(a_st->delays[i].locals, b_st->delays[i].locals)) {
            return false;
          }
        }
        for (size_t i = 0; i < a_st->rhs_insts.size(); ++i) {
          if (!self(self, a_st->rhs_insts[i].get(), b_st->rhs_insts[i].get())) {
            return false;
          }
        }
        for (size_t i = 0; i < a_st->consec_active.size(); ++i) {
          if (a_st->consec_active[i].count != b_st->consec_active[i].count ||
              !self(self, a_st->consec_active[i].inst.get(), b_st->consec_active[i].inst.get())) {
            return false;
          }
        }
        for (size_t i = 0; i < a_st->consec_next.size(); ++i) {
          if (a_st->consec_next[i].count != b_st->consec_next[i].count ||
              !SvaLocalsEqual(a_st->consec_next[i].locals, b_st->consec_next[i].locals)) {
            return false;
          }
        }
        for (size_t i = 0; i < a_st->lhs_matched_locals.size(); ++i) {
          if (!SvaLocalsEqual(a_st->lhs_matched_locals[i], b_st->lhs_matched_locals[i])) {
            return false;
          }
        }
        for (size_t i = 0; i < a_st->rhs_matched_locals.size(); ++i) {
          if (!SvaLocalsEqual(a_st->rhs_matched_locals[i], b_st->rhs_matched_locals[i])) {
            return false;
          }
        }
        return true;
      };
      std::vector<McSeqPtr> next_rhs;
      auto step_rhs = [&](McSeqPtr inst) {
        SvaSeqStepResult rr = ctx.StepSeq(*inst);
        MergeUniqueMatches(res.matches, rr.matches);
        if (rr.alive) {
          for (const auto& ex : next_rhs) {
            if (mc_eq(mc_eq, ex.get(), inst.get())) {
              return;
            }
          }
          next_rhs.push_back(std::move(inst));
        }
      };
      for (auto& ri : s.rhs_insts) {
        step_rhs(std::move(ri));
      }
      std::vector<McSeqState::PendingDelay> next_delays;
      for (auto& d : s.delays) {
        if (!rhs_fired || (d.wait_after_time.has_value() && ctx.now <= *d.wait_after_time)) {
          PushUniqueMcDelay(next_delays, std::move(d));
          continue;
        }
        if (d.rem_min == 0u && n->rhs != nullptr) {
          step_rhs(MakeMcSeqState(n->rhs.get(), s.clk, d.locals));
        }
        if (d.rem_max > 0u) {
          PushUniqueMcDelay(next_delays, {.rem_min = d.rem_min > 0u ? d.rem_min - 1u : 0u,
                                          .rem_max = DecSvaBound(d.rem_max),
                                          .locals = std::move(d.locals)});
        }
      }
      if (s.lhs != nullptr) {
        SvaSeqStepResult lr = ctx.StepSeq(*s.lhs);
        for (auto& ml : lr.matches) {
          if (n->rhs == nullptr) {
            continue;
          }
          if (n->min_val == 0u) {
            if (!cross_clock || rhs_fired) {
              step_rhs(MakeMcSeqState(n->rhs.get(), s.clk, ml));
            }
            if (n->max_val > 0u) {
              PushUniqueMcDelay(next_delays, {.rem_min = 0u,
                                              .rem_max = DecSvaBound(n->max_val),
                                              .wait_after_time = ctx.now,
                                              .locals = std::move(ml)});
            }
          } else {
            PushUniqueMcDelay(next_delays, {.rem_min = n->min_val - 1u,
                                            .rem_max = DecSvaBound(n->max_val),
                                            .wait_after_time = ctx.now,
                                            .locals = std::move(ml)});
          }
        }
        if (!lr.alive) {
          s.lhs.reset();
        }
      }
      s.delays = std::move(next_delays);
      s.rhs_insts = std::move(next_rhs);
      res.alive = (s.lhs != nullptr) || !s.delays.empty() || !s.rhs_insts.empty();
      return res;
    }

    case ir::SvaSeqNode::Kind::kRepeat: {
      if (!ctx.impl.HasFiredSvaClock(s.clk)) {
        res.alive = true;
        return res;
      }
      const bool unb = (n->max_val == ir::kIrSvaUnbounded);
      if (n->repeat_kind != ir::IrSvaRepeatKind::kConsecutive) {
        if (s.rep_done || n->lhs == nullptr || n->lhs->expr == nullptr) {
          return res;
        }
        const bool hit = ctx.EvalBool(*n->lhs->expr, s.locals);
        if (hit) {
          ++s.rep_count;
        }
        if (n->repeat_kind == ir::IrSvaRepeatKind::kGoto) {
          if (hit && s.rep_count >= n->min_val && (unb || s.rep_count <= n->max_val)) {
            res.matches.push_back(s.locals);
          }
          if (hit && !unb && s.rep_count >= n->max_val) {
            s.rep_done = true;
          }
        } else if (!unb && s.rep_count > n->max_val) {
          s.rep_done = true;
        } else if (s.rep_count >= n->min_val) {
          res.matches.push_back(s.locals);
        }
        res.alive = !s.rep_done;
        return res;
      }
      const uint32_t eff_min = std::max<uint32_t>(1u, n->min_val);
      for (auto& pr : s.consec_next) {
        s.consec_active.push_back(
            {.count = pr.count, .inst = MakeMcSeqState(n->lhs.get(), s.clk, std::move(pr.locals))});
      }
      s.consec_next.clear();
      std::vector<McSeqState::ConsecRound> surviving;
      for (auto& r : s.consec_active) {
        SvaSeqStepResult sr = ctx.StepSeq(*r.inst);
        for (auto& ml : sr.matches) {
          const uint32_t next_cnt = r.count + 1u;
          if (next_cnt >= eff_min && (unb || next_cnt <= n->max_val)) {
            PushUniqueSvaLocals(res.matches, ml);
          }
          if (unb || next_cnt < n->max_val) {
            s.consec_next.push_back({.count = (unb && next_cnt >= eff_min) ? eff_min : next_cnt,
                                     .locals = std::move(ml)});
          }
        }
        if (sr.alive) {
          surviving.push_back(std::move(r));
        }
      }
      s.consec_active = std::move(surviving);
      res.alive = !s.consec_active.empty() || !s.consec_next.empty();
      return res;
    }

    case ir::SvaSeqNode::Kind::kThroughout:
    case ir::SvaSeqNode::Kind::kWithin: {
      if (s.rhs == nullptr) {
        return res;
      }
      if (n->kind == ir::SvaSeqNode::Kind::kThroughout &&
          (n->expr == nullptr ||
           (ctx.impl.HasFiredSvaClock(s.clk) && !ctx.EvalBool(*n->expr, s.locals)))) {
        s.rhs.reset();
        return res;
      }
      res = ctx.StepSeq(*s.rhs);
      if (!res.alive) {
        s.rhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kAnd:
    case ir::SvaSeqNode::Kind::kIntersect:
    case ir::SvaSeqNode::Kind::kOr: {
      auto step_opt = [&](McSeqPtr& child) {
        SvaSeqStepResult r;
        if (child != nullptr) {
          r = ctx.StepSeq(*child);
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
          for (const auto& ml : lr.matches) {
            for (const auto& rl : rr.matches) {
              PushUniqueSvaLocals(res.matches, MergeSiblingSvaLocals(s.locals, ml, rl));
            }
          }
        }
        res.alive = (s.lhs != nullptr) && (s.rhs != nullptr);
        return res;
      }
      for (const auto& ml : lr.matches) {
        PushUniqueSvaLocals(s.lhs_matched_locals, ml);
      }
      for (const auto& rl : rr.matches) {
        PushUniqueSvaLocals(s.rhs_matched_locals, rl);
      }
      if (!lr.matches.empty() && !s.rhs_matched_locals.empty()) {
        for (const auto& ml : lr.matches) {
          for (const auto& rl : s.rhs_matched_locals) {
            PushUniqueSvaLocals(res.matches, MergeSiblingSvaLocals(s.locals, ml, rl));
          }
        }
      }
      if (!rr.matches.empty() && !s.lhs_matched_locals.empty()) {
        for (const auto& ml : s.lhs_matched_locals) {
          for (const auto& rl : rr.matches) {
            PushUniqueSvaLocals(res.matches, MergeSiblingSvaLocals(s.locals, ml, rl));
          }
        }
      }
      const bool l_done_any = !s.lhs_matched_locals.empty();
      const bool r_done_any = !s.rhs_matched_locals.empty();
      res.alive = ((s.lhs != nullptr) && (s.rhs != nullptr || r_done_any)) ||
                  ((s.rhs != nullptr) && (s.lhs != nullptr || l_done_any));
      if (!res.alive) {
        s.lhs_matched_locals.clear();
        s.rhs_matched_locals.clear();
      }
      return res;
    }
  }
  return res;
}

}  // namespace svpp::sim
