// =============================================================================
// kernel_sva.cpp — IEEE 1800-2023 §16.9 Single-Clock SVA Sequence Engine
// =============================================================================

/// @file kernel_sva.cpp
/// @brief Single-clock IEEE 1800-2023 §16.9 / §16.10 SVA sequence runtime engine.
///
/// Implements compositional sequence evaluation over immutable `ir::SvaSeqNode`
/// trees using bounded-memory NFA thread state (`SvaSeqRuntimeState`):
///   - Boolean leaves, `##N`, `##[m:n]`, `##[m:$]` (O(1) deduplicated delay states)
///   - Repetition operators `[*m:n]`/`[*m:$]`, `[->m:n]`, `[=m:n]`
///   - Sequence composition: `throughout`, `intersect`, `within`, `and`, `or`
///   - Sequence match items `(expr, v = rhs, task_call(...))` with §16.10
///     sibling-branch local-variable merging on `and` / `intersect`
///   - Mark-and-sweep GC root collection (`CollectSvaSeqLocalsForGc`) over all
///     live sequence threads, pending delays, repetition rounds, and snapshots
///
/// Sampled-value functions and action-block execution live in
/// `kernel_sva_sampled.cpp`; property trees live in `kernel_sva_prop.cpp` and
/// tick orchestration in `kernel_sva_ext.cpp`.

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "kernel_sva_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

/// Returns true if sequence `n` can admit a zero-length (empty) match (e.g. `[*0]`).
bool CanSeqMatchEmpty(const ir::SvaSeqNode* n) noexcept {
  if (n == nullptr) {
    return false;
  }
  if (n->kind == ir::SvaSeqNode::Kind::kRepeat &&
      n->repeat_kind == ir::IrSvaRepeatKind::kConsecutive && n->min_val == 0u) {
    return true;
  }
  if (n->kind == ir::SvaSeqNode::Kind::kMatchItem) {
    return CanSeqMatchEmpty(n->lhs.get());
  }
  if (n->kind == ir::SvaSeqNode::Kind::kOr) {
    return CanSeqMatchEmpty(n->lhs.get()) || CanSeqMatchEmpty(n->rhs.get());
  }
  return false;
}

/// Returns true iff `n` is an exact zero-repetition node `[*0:0]`.
bool IsZeroOnlyRepeat(const ir::SvaSeqNode* n) noexcept {
  return n != nullptr && n->kind == ir::SvaSeqNode::Kind::kRepeat &&
         n->repeat_kind == ir::IrSvaRepeatKind::kConsecutive && n->min_val == 0u &&
         n->max_val == 0u;
}

}  // namespace

namespace detail {

/// Per-attempt runtime NFA state for a single-clock `ir::SvaSeqNode` subtree.
struct SvaSeqRuntimeState {
  const ir::SvaSeqNode* node = nullptr;
  std::vector<Logic4>
      locals;  ///< Entry local-variable snapshot (also merge base for `and`/`intersect`).

  struct PendingDelay {
    uint32_t rem_min = 0;
    uint32_t rem_max = 0;
    std::vector<Logic4> locals;
  };
  SvaSeqRuntimePtr lhs;
  SvaSeqRuntimePtr rhs;
  std::vector<PendingDelay> delays;
  std::vector<SvaSeqRuntimePtr> rhs_insts;

  struct ConsecRound {
    uint32_t count = 0;
    SvaSeqRuntimePtr inst;
  };
  struct PendingRound {
    uint32_t count = 0;
    std::vector<Logic4> locals;
  };
  std::vector<ConsecRound> consec_active;
  std::vector<PendingRound> consec_next;
  uint32_t rep_count = 0;
  bool rep_done = false;

  // `kAnd` retains deduplicated local snapshots from every completed LHS/RHS
  // match so sibling local-variable mutations can be merged across cycles
  // (IEEE 1800-2023 §16.10).
  std::vector<std::vector<Logic4>> lhs_matched_locals;
  std::vector<std::vector<Logic4>> rhs_matched_locals;

  // `kWithin` state: tracks whether any spawned LHS instance has matched inside RHS.
  bool within_lhs_matched = false;
  std::vector<SvaSeqRuntimePtr> within_lhs_insts;
};

void SvaSeqStateDeleter::operator()(SvaSeqRuntimeState* p) const noexcept {
  delete p;
}

void CollectSvaSeqLocalsForGc(const SvaSeqRuntimeState* seq,
                              std::vector<const std::vector<Logic4>*>& out) {
  if (seq == nullptr) {
    return;
  }
  if (!seq->locals.empty()) {
    out.push_back(&seq->locals);
  }
  CollectSvaSeqLocalsForGc(seq->lhs.get(), out);
  CollectSvaSeqLocalsForGc(seq->rhs.get(), out);
  for (const SvaSeqRuntimeState::PendingDelay& d : seq->delays) {
    if (!d.locals.empty()) {
      out.push_back(&d.locals);
    }
  }
  for (const SvaSeqRuntimePtr& ri : seq->rhs_insts) {
    CollectSvaSeqLocalsForGc(ri.get(), out);
  }
  for (const SvaSeqRuntimeState::ConsecRound& r : seq->consec_active) {
    CollectSvaSeqLocalsForGc(r.inst.get(), out);
  }
  for (const SvaSeqRuntimeState::PendingRound& pr : seq->consec_next) {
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
  for (const SvaSeqRuntimePtr& li : seq->within_lhs_insts) {
    CollectSvaSeqLocalsForGc(li.get(), out);
  }
}

}  // namespace detail

namespace {

void PushUniqueDelay(std::vector<SvaSeqRuntimeState::PendingDelay>& out,
                     SvaSeqRuntimeState::PendingDelay cand) {
  for (const auto& d : out) {
    if (d.rem_min == cand.rem_min && d.rem_max == cand.rem_max &&
        SvaLocalsEqual(d.locals, cand.locals)) {
      return;
    }
  }
  out.push_back(std::move(cand));
}

}  // namespace

/// Evaluates IEEE 1800-2023 §16.10 sequence match items left-to-right: local
/// assignments update `locs` immediately; subroutine calls are queued to execute
/// in the Reactive region after Observed evaluation completes.
void Kernel::Impl::ApplySvaMatchItems(const ir::SimDesign& design, const StateBuffer& st,
                                      const ir::SimConcurrentAssert& a,
                                      const std::vector<ir::SvaLocalAssignIr>& items,
                                      std::vector<Logic4>& locs, uint64_t now) {
  for (const ir::SvaLocalAssignIr& ma : items) {
    if (ma.call_stmt != nullptr) {
      pending_sva_match_calls.push_back(QueuedSvaMatchCall{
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
    const uint32_t w =
        (ma.local_slot < a.local_vars.size()) ? a.local_vars[ma.local_slot].width : 32u;
    const bool sg =
        (ma.local_slot < a.local_vars.size()) ? a.local_vars[ma.local_slot].is_signed : true;
    const auto rv = EvalExpr(design, st, *ma.rhs, locs, now, 0, w);
    Logic4 val = rv.logic;
    if (ma.compound_op.has_value()) {
      val = EvalBinary(*ma.compound_op, locs[ma.local_slot], val);
    }
    locs[ma.local_slot] = val.Resize(w, sg);
  }
}

SvaSeqRuntimePtr Kernel::Impl::MakeSvaSeqState(const ir::SvaSeqNode* node,
                                               std::vector<Logic4> locals) {
  SvaSeqRuntimePtr s(new SvaSeqRuntimeState());
  s->node = node;
  s->locals = std::move(locals);
  if (node == nullptr) {
    return s;
  }
  switch (node->kind) {
    case ir::SvaSeqNode::Kind::kBool:
      break;
    case ir::SvaSeqNode::Kind::kMatchItem:
    case ir::SvaSeqNode::Kind::kClocked:
      s->lhs = MakeSvaSeqState(node->lhs.get(), s->locals);
      break;
    case ir::SvaSeqNode::Kind::kConcat:
      if (node->lhs != nullptr) {
        s->lhs = MakeSvaSeqState(node->lhs.get(), s->locals);
      } else {
        s->delays.push_back(SvaSeqRuntimeState::PendingDelay{
            .rem_min = node->min_val,
            .rem_max = node->max_val,
            .locals = s->locals,
        });
      }
      break;
    case ir::SvaSeqNode::Kind::kRepeat:
      if (node->repeat_kind == ir::IrSvaRepeatKind::kConsecutive && node->max_val != 0u &&
          node->lhs != nullptr) {
        s->consec_active.push_back(SvaSeqRuntimeState::ConsecRound{
            .count = 0,
            .inst = MakeSvaSeqState(node->lhs.get(), s->locals),
        });
      }
      break;
    case ir::SvaSeqNode::Kind::kThroughout:
    case ir::SvaSeqNode::Kind::kWithin:
      s->rhs = MakeSvaSeqState(node->rhs.get(), s->locals);
      break;
    case ir::SvaSeqNode::Kind::kIntersect:
    case ir::SvaSeqNode::Kind::kAnd:
    case ir::SvaSeqNode::Kind::kOr:
      s->lhs = MakeSvaSeqState(node->lhs.get(), s->locals);
      s->rhs = MakeSvaSeqState(node->rhs.get(), s->locals);
      break;
  }
  return s;
}

SvaSeqStepResult Kernel::Impl::StepSvaSeq(const ir::SimDesign& design, const StateBuffer& st,
                                          const ir::SimConcurrentAssert& a, SvaSeqRuntimeState& s,
                                          uint64_t now) {
  SvaSeqStepResult res;
  const ir::SvaSeqNode* n = s.node;
  if (n == nullptr) {
    return res;
  }

  switch (n->kind) {
    case ir::SvaSeqNode::Kind::kBool: {
      if (n->expr != nullptr && EvalExpr(design, st, *n->expr, s.locals, now, 0).logic.IsTrue()) {
        res.matches.push_back(s.locals);
      }
      res.alive = false;
      return res;
    }

    case ir::SvaSeqNode::Kind::kClocked: {
      if (s.lhs == nullptr) {
        return res;
      }
      res = StepSvaSeq(design, st, a, *s.lhs, now);
      if (!res.alive) {
        s.lhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kMatchItem: {
      if (s.lhs == nullptr) {
        return res;
      }
      SvaSeqStepResult sub = StepSvaSeq(design, st, a, *s.lhs, now);
      for (auto& ml : sub.matches) {
        ApplySvaMatchItems(design, st, a, n->match_items, ml, now);
        PushUniqueSvaLocals(res.matches, std::move(ml));
      }
      res.alive = sub.alive;
      if (!res.alive) {
        s.lhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kConcat: {
      auto seq_eq = [](auto&& self, const SvaSeqRuntimeState* a_st,
                       const SvaSeqRuntimeState* b_st) -> bool {
        if (a_st == b_st) {
          return true;
        }
        if (a_st == nullptr || b_st == nullptr || a_st->node != b_st->node ||
            a_st->rep_count != b_st->rep_count || a_st->rep_done != b_st->rep_done ||
            a_st->within_lhs_matched != b_st->within_lhs_matched ||
            !SvaLocalsEqual(a_st->locals, b_st->locals) ||
            a_st->delays.size() != b_st->delays.size() ||
            a_st->rhs_insts.size() != b_st->rhs_insts.size() ||
            a_st->consec_active.size() != b_st->consec_active.size() ||
            a_st->consec_next.size() != b_st->consec_next.size() ||
            a_st->lhs_matched_locals.size() != b_st->lhs_matched_locals.size() ||
            a_st->rhs_matched_locals.size() != b_st->rhs_matched_locals.size() ||
            a_st->within_lhs_insts.size() != b_st->within_lhs_insts.size() ||
            !self(self, a_st->lhs.get(), b_st->lhs.get()) ||
            !self(self, a_st->rhs.get(), b_st->rhs.get())) {
          return false;
        }
        for (size_t i = 0; i < a_st->delays.size(); ++i) {
          if (a_st->delays[i].rem_min != b_st->delays[i].rem_min ||
              a_st->delays[i].rem_max != b_st->delays[i].rem_max ||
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
        for (size_t i = 0; i < a_st->within_lhs_insts.size(); ++i) {
          if (!self(self, a_st->within_lhs_insts[i].get(), b_st->within_lhs_insts[i].get())) {
            return false;
          }
        }
        return true;
      };
      // 1. Advance already-running RHS threads spawned on earlier ticks.
      std::vector<SvaSeqRuntimePtr> next_rhs;
      auto push_unique_rhs = [&](SvaSeqRuntimePtr cand) {
        for (const auto& ex : next_rhs) {
          if (seq_eq(seq_eq, ex.get(), cand.get())) {
            return;
          }
        }
        next_rhs.push_back(std::move(cand));
      };
      for (auto& ri : s.rhs_insts) {
        SvaSeqStepResult rr = StepSvaSeq(design, st, a, *ri, now);
        for (auto& ml : rr.matches) {
          PushUniqueSvaLocals(res.matches, std::move(ml));
        }
        if (rr.alive) {
          push_unique_rhs(std::move(ri));
        }
      }

      // 2. Service pending ##[rem_min:rem_max] delay counters.
      std::vector<SvaSeqRuntimeState::PendingDelay> next_delays;
      for (auto& d : s.delays) {
        if (d.rem_min == 0u && n->rhs != nullptr) {
          if (CanSeqMatchEmpty(n->rhs.get())) {
            std::vector<Logic4> em = d.locals;
            if (n->rhs->kind == ir::SvaSeqNode::Kind::kMatchItem) {
              ApplySvaMatchItems(design, st, a, n->rhs->match_items, em, now);
            }
            PushUniqueSvaLocals(res.matches, std::move(em));
          }
          if (!IsZeroOnlyRepeat(n->rhs.get())) {
            auto ri = MakeSvaSeqState(n->rhs.get(), d.locals);
            SvaSeqStepResult rr = StepSvaSeq(design, st, a, *ri, now);
            for (auto& ml : rr.matches) {
              PushUniqueSvaLocals(res.matches, std::move(ml));
            }
            if (rr.alive) {
              push_unique_rhs(std::move(ri));
            }
          }
        }
        if (d.rem_max > 0u) {
          PushUniqueDelay(next_delays, SvaSeqRuntimeState::PendingDelay{
                                           .rem_min = (d.rem_min > 0u) ? (d.rem_min - 1u) : 0u,
                                           .rem_max = DecSvaBound(d.rem_max),
                                           .locals = std::move(d.locals),
                                       });
        }
      }

      // 3. Advance LHS and enqueue new delay windows / zero-delay RHS launches.
      if (s.lhs != nullptr) {
        SvaSeqStepResult lr = StepSvaSeq(design, st, a, *s.lhs, now);
        for (auto& ml : lr.matches) {
          if (CanSeqMatchEmpty(n->rhs.get())) {
            std::vector<Logic4> em = ml;
            if (n->rhs->kind == ir::SvaSeqNode::Kind::kMatchItem) {
              ApplySvaMatchItems(design, st, a, n->rhs->match_items, em, now);
            }
            PushUniqueSvaLocals(res.matches, std::move(em));
          }
          if (!IsZeroOnlyRepeat(n->rhs.get()) && n->rhs != nullptr) {
            if (n->min_val == 0u) {
              auto ri = MakeSvaSeqState(n->rhs.get(), ml);
              SvaSeqStepResult rr = StepSvaSeq(design, st, a, *ri, now);
              for (auto& rml : rr.matches) {
                PushUniqueSvaLocals(res.matches, std::move(rml));
              }
              if (rr.alive) {
                push_unique_rhs(std::move(ri));
              }
              if (n->max_val > 0u) {
                PushUniqueDelay(next_delays, SvaSeqRuntimeState::PendingDelay{
                                                 .rem_min = 0u,
                                                 .rem_max = DecSvaBound(n->max_val),
                                                 .locals = std::move(ml),
                                             });
              }
            } else {
              PushUniqueDelay(next_delays, SvaSeqRuntimeState::PendingDelay{
                                               .rem_min = n->min_val - 1u,
                                               .rem_max = DecSvaBound(n->max_val),
                                               .locals = std::move(ml),
                                           });
            }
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
      if (n->repeat_kind == ir::IrSvaRepeatKind::kGoto) {
        if (s.rep_done || n->lhs == nullptr || n->lhs->expr == nullptr) {
          return res;
        }
        if (EvalExpr(design, st, *n->lhs->expr, s.locals, now, 0).logic.IsTrue()) {
          ++s.rep_count;
          if (s.rep_count >= n->min_val &&
              (n->max_val == ir::kIrSvaUnbounded || s.rep_count <= n->max_val)) {
            res.matches.push_back(s.locals);
          }
          if (n->max_val != ir::kIrSvaUnbounded && s.rep_count >= n->max_val) {
            s.rep_done = true;
          }
        }
        res.alive = !s.rep_done;
        return res;
      }

      if (n->repeat_kind == ir::IrSvaRepeatKind::kNonConsecutive) {
        if (s.rep_done || n->lhs == nullptr || n->lhs->expr == nullptr) {
          return res;
        }
        if (EvalExpr(design, st, *n->lhs->expr, s.locals, now, 0).logic.IsTrue()) {
          ++s.rep_count;
        }
        if (n->max_val != ir::kIrSvaUnbounded && s.rep_count > n->max_val) {
          s.rep_done = true;
        } else if (s.rep_count >= n->min_val) {
          res.matches.push_back(s.locals);
        }
        res.alive = !s.rep_done;
        return res;
      }

      // Consecutive repetition `seq[*m:n]` / `seq[*m:$]`: clamp unbounded counter
      // at `eff_min` so state cardinality stays bounded across arbitrary trace lengths.
      const uint32_t eff_min = std::max<uint32_t>(1u, n->min_val);
      for (auto& pr : s.consec_next) {
        s.consec_active.push_back(SvaSeqRuntimeState::ConsecRound{
            .count = pr.count,
            .inst = MakeSvaSeqState(n->lhs.get(), std::move(pr.locals)),
        });
      }
      s.consec_next.clear();

      std::vector<SvaSeqRuntimeState::ConsecRound> surviving;
      for (auto& r : s.consec_active) {
        SvaSeqStepResult sr = StepSvaSeq(design, st, a, *r.inst, now);
        for (auto& ml : sr.matches) {
          const uint32_t next_cnt = r.count + 1u;
          if (next_cnt >= eff_min &&
              (n->max_val == ir::kIrSvaUnbounded || next_cnt <= n->max_val)) {
            PushUniqueSvaLocals(res.matches, ml);
          }
          if (n->max_val == ir::kIrSvaUnbounded || next_cnt < n->max_val) {
            const uint32_t clamped =
                (n->max_val == ir::kIrSvaUnbounded && next_cnt >= eff_min) ? eff_min : next_cnt;
            bool dup = false;
            for (const auto& existing : s.consec_next) {
              if (existing.count == clamped && SvaLocalsEqual(existing.locals, ml)) {
                dup = true;
                break;
              }
            }
            if (!dup) {
              s.consec_next.push_back(
                  SvaSeqRuntimeState::PendingRound{.count = clamped, .locals = std::move(ml)});
            }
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

    case ir::SvaSeqNode::Kind::kThroughout: {
      if (s.rhs == nullptr || n->expr == nullptr) {
        return res;
      }
      if (!EvalExpr(design, st, *n->expr, s.locals, now, 0).logic.IsTrue()) {
        s.rhs.reset();
        res.alive = false;
        return res;
      }
      res = StepSvaSeq(design, st, a, *s.rhs, now);
      if (!res.alive) {
        s.rhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kIntersect: {
      if (s.lhs == nullptr || s.rhs == nullptr) {
        return res;
      }
      SvaSeqStepResult lr = StepSvaSeq(design, st, a, *s.lhs, now);
      SvaSeqStepResult rr = StepSvaSeq(design, st, a, *s.rhs, now);
      // IEEE 1800-2023 §16.9.6 / §16.10: both branches must end on the same tick;
      // merge local-variable mutations from both sibling branches against `s.locals`.
      if (!lr.matches.empty() && !rr.matches.empty()) {
        for (const auto& ml : lr.matches) {
          for (const auto& rl : rr.matches) {
            PushUniqueSvaLocals(res.matches, MergeSiblingSvaLocals(s.locals, ml, rl));
          }
        }
      }
      res.alive = lr.alive && rr.alive;
      if (!res.alive) {
        s.lhs.reset();
        s.rhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kAnd: {
      SvaSeqStepResult lr;
      SvaSeqStepResult rr;
      if (s.lhs != nullptr) {
        lr = StepSvaSeq(design, st, a, *s.lhs, now);
        if (!lr.alive) {
          s.lhs.reset();
        }
      }
      if (s.rhs != nullptr) {
        rr = StepSvaSeq(design, st, a, *s.rhs, now);
        if (!rr.alive) {
          s.rhs.reset();
        }
      }
      for (const auto& ml : lr.matches) {
        PushUniqueSvaLocals(s.lhs_matched_locals, ml);
      }
      for (const auto& rl : rr.matches) {
        PushUniqueSvaLocals(s.rhs_matched_locals, rl);
      }
      // IEEE 1800-2023 §16.9.5 / §16.10: emit merged sibling locals whenever a new
      // match on either side pairs with any completed match on the opposite side.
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
      const bool lhs_matched = !s.lhs_matched_locals.empty();
      const bool rhs_matched = !s.rhs_matched_locals.empty();
      const bool l_can_finish = (s.lhs != nullptr) && (s.rhs != nullptr || rhs_matched);
      const bool r_can_finish = (s.rhs != nullptr) && (s.lhs != nullptr || lhs_matched);
      res.alive = l_can_finish || r_can_finish;
      if (!res.alive) {
        s.lhs_matched_locals.clear();
        s.rhs_matched_locals.clear();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kOr: {
      if (s.lhs != nullptr) {
        SvaSeqStepResult lr = StepSvaSeq(design, st, a, *s.lhs, now);
        for (auto& ml : lr.matches) {
          PushUniqueSvaLocals(res.matches, std::move(ml));
        }
        if (!lr.alive) {
          s.lhs.reset();
        }
      }
      if (s.rhs != nullptr) {
        SvaSeqStepResult rr = StepSvaSeq(design, st, a, *s.rhs, now);
        for (auto& ml : rr.matches) {
          PushUniqueSvaLocals(res.matches, std::move(ml));
        }
        if (!rr.alive) {
          s.rhs.reset();
        }
      }
      res.alive = (s.lhs != nullptr) || (s.rhs != nullptr);
      return res;
    }

    case ir::SvaSeqNode::Kind::kWithin: {
      if (s.rhs == nullptr) {
        return res;
      }
      if (!s.within_lhs_matched && n->lhs != nullptr) {
        s.within_lhs_insts.push_back(MakeSvaSeqState(n->lhs.get(), s.locals));
      }
      std::vector<SvaSeqRuntimePtr> next_lhs;
      for (auto& li : s.within_lhs_insts) {
        SvaSeqStepResult lr = StepSvaSeq(design, st, a, *li, now);
        if (!lr.matches.empty()) {
          s.within_lhs_matched = true;
        }
        if (lr.alive && !s.within_lhs_matched) {
          next_lhs.push_back(std::move(li));
        }
      }
      s.within_lhs_insts = std::move(next_lhs);

      SvaSeqStepResult rr = StepSvaSeq(design, st, a, *s.rhs, now);
      if (s.within_lhs_matched) {
        for (auto& ml : rr.matches) {
          PushUniqueSvaLocals(res.matches, std::move(ml));
        }
      }
      res.alive = rr.alive;
      if (!res.alive) {
        s.rhs.reset();
        s.within_lhs_insts.clear();
      }
      return res;
    }
  }
  return res;
}

}  // namespace svpp::sim
