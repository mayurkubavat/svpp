// =============================================================================
// kernel_sva.cpp — IEEE 1800-2023 §16.9 Sequence Engine & Sampled-Value Functions
// =============================================================================
//
// Implements:
//   - Assertion event recording & action-block execution
//   - Sampled-value functions (`$past` 1..4 args, `$rose`, `$fell`, `$stable`, `$changed`)
//   - Full §16.9 sequence runtime engine:
//       * `##N`, `##[m:n]`, `##[m:$]` (unbounded O(1)-state delays)
//       * `[*m:n]`/`[*m:$]`, `[->m:n]`, `[=m:n]`
//       * `throughout`, `intersect`, `within`, `and`, `or`
//       * Sequence local variable match items `(expr, v = rhs)`
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

uint64_t MakeSampleClockKey(SignalId sig, ir::IrEdge edge) noexcept {
  return (static_cast<uint64_t>(sig.raw) << 2u) | static_cast<uint64_t>(edge);
}

uint32_t DecBound(uint32_t v) noexcept {
  if (v == ir::kIrSvaUnbounded) {
    return ir::kIrSvaUnbounded;
  }
  return (v > 0u) ? (v - 1u) : 0u;
}

bool LocalsEqual(const std::vector<Logic4>& a, const std::vector<Logic4>& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (!EvalCaseEq(a[i], b[i], false).IsTrue()) {
      return false;
    }
  }
  return true;
}

void PushUniqueLocals(std::vector<std::vector<Logic4>>& out, std::vector<Logic4> cand) {
  for (const auto& existing : out) {
    if (LocalsEqual(existing, cand)) {
      return;
    }
  }
  out.push_back(std::move(cand));
}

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

bool IsZeroOnlyRepeat(const ir::SvaSeqNode* n) noexcept {
  return n != nullptr && n->kind == ir::SvaSeqNode::Kind::kRepeat &&
         n->repeat_kind == ir::IrSvaRepeatKind::kConsecutive && n->min_val == 0u &&
         n->max_val == 0u;
}

}  // namespace

namespace detail {

struct SvaSeqRuntimeState {
  const ir::SvaSeqNode* node = nullptr;
  std::vector<Logic4> locals;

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

  bool lhs_ever_matched = false;
  bool rhs_ever_matched = false;
  std::vector<Logic4> lhs_last_locals;
  std::vector<Logic4> rhs_last_locals;
  std::vector<SvaSeqRuntimePtr> within_lhs_insts;
};

void SvaSeqStateDeleter::operator()(SvaSeqRuntimeState* p) const noexcept {
  delete p;
}

}  // namespace detail

namespace {

void PushUniqueDelay(std::vector<SvaSeqRuntimeState::PendingDelay>& out,
                     SvaSeqRuntimeState::PendingDelay cand) {
  for (const auto& d : out) {
    if (d.rem_min == cand.rem_min && d.rem_max == cand.rem_max &&
        LocalsEqual(d.locals, cand.locals)) {
      return;
    }
  }
  out.push_back(std::move(cand));
}

template <typename ImplT>
void ApplyMatchItems(ImplT& impl, const ir::SimDesign& design, const StateBuffer& st,
                     const ir::SimConcurrentAssert& a,
                     const std::vector<ir::SvaLocalAssignIr>& items, std::vector<Logic4>& locs,
                     uint64_t now) {
  for (const ir::SvaLocalAssignIr& ma : items) {
    if (ma.call_stmt != nullptr) {
      impl.pending_sva_match_calls.push_back(typename ImplT::QueuedSvaMatchCall{
          .stmt = ma.call_stmt.get(),
          .locals = locs,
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
    const auto rv = impl.EvalExpr(design, st, *ma.rhs, locs, now, 0, w);
    Logic4 val = rv.logic;
    if (ma.compound_op.has_value()) {
      val = EvalBinary(*ma.compound_op, locs[ma.local_slot], val);
    }
    locs[ma.local_slot] = val.Resize(w, sg);
  }
}

}  // namespace

void Kernel::Impl::RecordAssertionEvent(AssertionEvent ev) {
  if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
    owner_kernel_->hook_->OnAssertionEvent(ev);
  }
  assertion_events.push_back(std::move(ev));
}

void Kernel::Impl::ExecSvaActionStmt(const ir::SimDesign& design, StateBuffer& state,
                                     const ir::IrStmt* stmt, uint64_t now,
                                     const std::vector<Logic4>* locals_override,
                                     const std::string* sampled_display) {
  // A normal $finish can still finalize pending assertions. Only a fatal
  // severity task aborts the remaining action statements (including queued ones).
  if (stmt == nullptr || fatal_count != 0) {
    return;
  }
  const std::vector<Logic4> empty_locs;
  const std::vector<Logic4>& locs_ref =
      (locals_override != nullptr) ? *locals_override : empty_locs;
  if (const auto* disp = std::get_if<ir::DisplayIrStmt>(&stmt->node); disp != nullptr) {
    if (sampled_display != nullptr) {
      stdout_buf += *sampled_display;
    } else {
      stdout_buf += FormatDisplay(design, state, *disp, locs_ref, now);
    }
    if (disp->kind == ir::DisplayKind::kError) {
      ++error_count;
    } else if (disp->kind == ir::DisplayKind::kFatal) {
      ++fatal_count;
      stop_requested = true;
    }
  } else if (const auto* blk = std::get_if<ir::BlockIrStmt>(&stmt->node); blk != nullptr) {
    for (const ir::IrStmtPtr& s : blk->stmts) {
      ExecSvaActionStmt(design, state, s.get(), now, locals_override);
    }
  } else if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&stmt->node); asgn != nullptr) {
    std::vector<Logic4> locs = locs_ref;
    const EvalVal rv = EvalExpr(design, state, *asgn->rhs, locs, now, 0, asgn->lhs.width);
    CommitBlockingLvalue(design, state, asgn->lhs, rv.logic, locs, now, ProcessId::Invalid());
  } else if (const auto* ifst = std::get_if<ir::IfIrStmt>(&stmt->node); ifst != nullptr) {
    if (ifst->cond != nullptr &&
        EvalExpr(design, state, *ifst->cond, locs_ref, now, 0).logic.IsTrue()) {
      ExecSvaActionStmt(design, state, ifst->then_branch.get(), now, locals_override);
    } else if (ifst->else_branch != nullptr) {
      ExecSvaActionStmt(design, state, ifst->else_branch.get(), now, locals_override);
    }
  } else if (const auto* ac = std::get_if<ir::AssertControlIrStmt>(&stmt->node); ac != nullptr) {
    ExecAssertControlStmt(design, state, *ac, locs_ref, now);
  } else if (const auto* fin = std::get_if<ir::FinishIrStmt>(&stmt->node); fin != nullptr) {
    if (!fin->is_exit) {
      finished = true;
      stop_requested = true;
    }
  } else if (const auto* trig = std::get_if<ir::TriggerEventIrStmt>(&stmt->node); trig != nullptr) {
    uint32_t h = 0u;
    if (trig->event_sig.IsValid()) {
      h = static_cast<uint32_t>(
          state.ReadEffective(trig->event_sig).value_or(Logic4::Zero(64)).ToU64().value_or(0));
    } else if (trig->event_expr != nullptr) {
      const EvalVal ev_v = EvalExpr(design, state, *trig->event_expr, locs_ref, now, 0);
      h = static_cast<uint32_t>(ev_v.logic.ToU64().value_or(0));
    }
    if (trig->non_blocking) {
      re_nba_event_triggers.push_back(h);
    } else {
      TriggerEventHandle(h, now);
    }
  } else if (std::holds_alternative<ir::TaskCallIrStmt>(stmt->node) ||
             std::holds_alternative<ir::HvlMethodCallIrStmt>(stmt->node)) {
    ExecSvaMatchCallStmt(design, state, stmt, locs_ref, now);
  }
}

void Kernel::Impl::EvaluatePendingSvaTicks(const ir::SimDesign& design, StateBuffer& state,
                                           uint64_t now) {
  EvaluatePendingSvaTicksFull(design, state, now);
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
        ApplyMatchItems(*this, design, st, a, n->match_items, ml, now);
        PushUniqueLocals(res.matches, std::move(ml));
      }
      res.alive = sub.alive;
      if (!res.alive) {
        s.lhs.reset();
      }
      return res;
    }

    case ir::SvaSeqNode::Kind::kConcat: {
      std::vector<SvaSeqRuntimePtr> next_rhs;
      for (auto& ri : s.rhs_insts) {
        SvaSeqStepResult rr = StepSvaSeq(design, st, a, *ri, now);
        for (auto& ml : rr.matches) {
          PushUniqueLocals(res.matches, std::move(ml));
        }
        if (rr.alive) {
          next_rhs.push_back(std::move(ri));
        }
      }

      std::vector<SvaSeqRuntimeState::PendingDelay> next_delays;
      for (auto& d : s.delays) {
        if (d.rem_min == 0u && n->rhs != nullptr) {
          if (CanSeqMatchEmpty(n->rhs.get())) {
            std::vector<Logic4> em = d.locals;
            if (n->rhs->kind == ir::SvaSeqNode::Kind::kMatchItem) {
              ApplyMatchItems(*this, design, st, a, n->rhs->match_items, em, now);
            }
            PushUniqueLocals(res.matches, std::move(em));
          }
          if (!IsZeroOnlyRepeat(n->rhs.get())) {
            auto ri = MakeSvaSeqState(n->rhs.get(), d.locals);
            SvaSeqStepResult rr = StepSvaSeq(design, st, a, *ri, now);
            for (auto& ml : rr.matches) {
              PushUniqueLocals(res.matches, std::move(ml));
            }
            if (rr.alive) {
              next_rhs.push_back(std::move(ri));
            }
          }
        }
        if (d.rem_max > 0u) {
          PushUniqueDelay(next_delays, SvaSeqRuntimeState::PendingDelay{
                                           .rem_min = (d.rem_min > 0u) ? (d.rem_min - 1u) : 0u,
                                           .rem_max = DecBound(d.rem_max),
                                           .locals = std::move(d.locals),
                                       });
        }
      }

      if (s.lhs != nullptr) {
        SvaSeqStepResult lr = StepSvaSeq(design, st, a, *s.lhs, now);
        for (auto& ml : lr.matches) {
          if (CanSeqMatchEmpty(n->rhs.get())) {
            std::vector<Logic4> em = ml;
            if (n->rhs->kind == ir::SvaSeqNode::Kind::kMatchItem) {
              ApplyMatchItems(*this, design, st, a, n->rhs->match_items, em, now);
            }
            PushUniqueLocals(res.matches, std::move(em));
          }
          if (!IsZeroOnlyRepeat(n->rhs.get()) && n->rhs != nullptr) {
            if (n->min_val == 0u) {
              auto ri = MakeSvaSeqState(n->rhs.get(), ml);
              SvaSeqStepResult rr = StepSvaSeq(design, st, a, *ri, now);
              for (auto& rml : rr.matches) {
                PushUniqueLocals(res.matches, std::move(rml));
              }
              if (rr.alive) {
                next_rhs.push_back(std::move(ri));
              }
              if (n->max_val > 0u) {
                PushUniqueDelay(next_delays, SvaSeqRuntimeState::PendingDelay{
                                                 .rem_min = 0u,
                                                 .rem_max = DecBound(n->max_val),
                                                 .locals = std::move(ml),
                                             });
              }
            } else {
              PushUniqueDelay(next_delays, SvaSeqRuntimeState::PendingDelay{
                                               .rem_min = n->min_val - 1u,
                                               .rem_max = DecBound(n->max_val),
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
            PushUniqueLocals(res.matches, ml);
          }
          if (n->max_val == ir::kIrSvaUnbounded || next_cnt < n->max_val) {
            const uint32_t clamped =
                (n->max_val == ir::kIrSvaUnbounded && next_cnt >= eff_min) ? eff_min : next_cnt;
            bool dup = false;
            for (const auto& existing : s.consec_next) {
              if (existing.count == clamped && LocalsEqual(existing.locals, ml)) {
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
      if (!lr.matches.empty() && !rr.matches.empty()) {
        for (auto& ml : lr.matches) {
          PushUniqueLocals(res.matches, std::move(ml));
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
      const bool lm_now = !lr.matches.empty();
      const bool rm_now = !rr.matches.empty();
      if (lm_now) {
        s.lhs_ever_matched = true;
        s.lhs_last_locals = lr.matches.front();
      }
      if (rm_now) {
        s.rhs_ever_matched = true;
        s.rhs_last_locals = rr.matches.front();
      }
      if (lm_now && s.rhs_ever_matched) {
        for (auto& ml : lr.matches) {
          PushUniqueLocals(res.matches, std::move(ml));
        }
      } else if (rm_now && s.lhs_ever_matched) {
        for (auto& ml : rr.matches) {
          PushUniqueLocals(res.matches, std::move(ml));
        }
      }
      const bool l_can_finish = (s.lhs != nullptr) && (s.rhs != nullptr || s.rhs_ever_matched);
      const bool r_can_finish = (s.rhs != nullptr) && (s.lhs != nullptr || s.lhs_ever_matched);
      res.alive = l_can_finish || r_can_finish;
      return res;
    }

    case ir::SvaSeqNode::Kind::kOr: {
      if (s.lhs != nullptr) {
        SvaSeqStepResult lr = StepSvaSeq(design, st, a, *s.lhs, now);
        for (auto& ml : lr.matches) {
          PushUniqueLocals(res.matches, std::move(ml));
        }
        if (!lr.alive) {
          s.lhs.reset();
        }
      }
      if (s.rhs != nullptr) {
        SvaSeqStepResult rr = StepSvaSeq(design, st, a, *s.rhs, now);
        for (auto& ml : rr.matches) {
          PushUniqueLocals(res.matches, std::move(ml));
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
      if (!s.lhs_ever_matched && n->lhs != nullptr) {
        s.within_lhs_insts.push_back(MakeSvaSeqState(n->lhs.get(), s.locals));
      }
      std::vector<SvaSeqRuntimePtr> next_lhs;
      for (auto& li : s.within_lhs_insts) {
        SvaSeqStepResult lr = StepSvaSeq(design, st, a, *li, now);
        if (!lr.matches.empty()) {
          s.lhs_ever_matched = true;
        }
        if (lr.alive && !s.lhs_ever_matched) {
          next_lhs.push_back(std::move(li));
        }
      }
      s.within_lhs_insts = std::move(next_lhs);

      SvaSeqStepResult rr = StepSvaSeq(design, st, a, *s.rhs, now);
      if (s.lhs_ever_matched) {
        for (auto& ml : rr.matches) {
          PushUniqueLocals(res.matches, std::move(ml));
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

void Kernel::Impl::RecordSampledClockEdge(SignalId sig, const Logic4& old_val,
                                          const Logic4& new_val) {
  if (!sig.IsValid() || sig.Index() >= tracked_sample_clocks.size()) {
    return;
  }
  const auto& edges = tracked_sample_clocks[sig.Index()];
  if (edges.empty()) {
    return;
  }
  const Bit4 old_lsb = old_val.Bit(0);
  const Bit4 new_lsb = new_val.Bit(0);
  for (ir::IrEdge edge : edges) {
    if (MatchesEdge(edge, old_lsb, new_lsb)) {
      const uint64_t key = MakeSampleClockKey(sig, edge);
      if (std::ranges::find(pending_sample_clock_ticks, key) == pending_sample_clock_ticks.end()) {
        pending_sample_clock_ticks.push_back(key);
      }
    }
  }
}

void Kernel::Impl::CommitPendingSampledClockHistory(const ir::SimDesign& design, uint64_t now) {
  if (pending_sample_clock_ticks.empty()) {
    return;
  }
  static const std::vector<Logic4> kEmptyLocals;
  for (uint64_t key : pending_sample_clock_ticks) {
    auto& hist = clock_sva_history[key];
    hist.push_back(preponed_state);
    if (hist.size() > sva_history_limit_) {
      hist.pop_front();
    }
    if (const auto git = gated_past_by_clock.find(key); git != gated_past_by_clock.end()) {
      for (const size_t sidx : git->second) {
        GatedPastSite& site = gated_past_sites[sidx];
        if (site.node == nullptr || site.node->args.size() < 3u || site.node->args[0] == nullptr ||
            site.node->args[2] == nullptr) {
          continue;
        }
        const EvalVal en_v =
            EvalExpr(design, preponed_state, *site.node->args[2], kEmptyLocals, now, 0u);
        if (en_v.logic.IsTrue()) {
          const EvalVal val_v =
              EvalExpr(design, preponed_state, *site.node->args[0], kEmptyLocals, now, 0u);
          site.values.push_back(val_v.logic);
          if (site.values.size() > site.max_depth) {
            site.values.pop_front();
          }
        }
      }
    }
  }
  pending_sample_clock_ticks.clear();
}

Kernel::Impl::EvalVal Kernel::Impl::EvalSampledValueFunc(const ir::SimDesign& design,
                                                         const StateBuffer& state,
                                                         const ir::SysFuncIrExpr& node,
                                                         const std::vector<Logic4>& locals,
                                                         uint64_t now, uint32_t rec_depth) {
  if (node.args.empty() || node.args[0] == nullptr) {
    return EvalVal{.is_string = false, .logic = Bool1(false)};
  }

  if (node.kind == ir::SysFuncKind::kSampled) {
    const StateBuffer* sample_st =
        (preponed_state.SignalCount() == state.SignalCount()) ? &preponed_state : &state;
    return EvalExpr(design, *sample_st, *node.args[0], locals, now, rec_depth + 1);
  }

  const std::deque<StateBuffer>* hist = nullptr;
  const StateBuffer* cur_st = &state;
  if (active_sva_history_ != nullptr && !node.clock_sig.IsValid()) {
    hist = active_sva_history_;
  } else {
    SignalId csig = node.clock_sig;
    ir::IrEdge cedge = node.clock_edge;
    if (!csig.IsValid() && current_proc_.IsValid() && current_proc_.Index() < procs.size() &&
        procs[current_proc_.Index()].last_clock_sig.IsValid()) {
      csig = procs[current_proc_.Index()].last_clock_sig;
      cedge = procs[current_proc_.Index()].last_clock_edge;
    }
    if (csig.IsValid()) {
      const uint64_t key = MakeSampleClockKey(csig, cedge);
      if (const auto it = clock_sva_history.find(key); it != clock_sva_history.end()) {
        hist = &it->second;
      }
    }
    if (preponed_state.SignalCount() == state.SignalCount()) {
      cur_st = &preponed_state;
    }
  }

  const StateBuffer* fallback_st =
      (initial_state.SignalCount() == state.SignalCount()) ? &initial_state : cur_st;

  if (node.kind == ir::SysFuncKind::kPast) {
    uint32_t n = 1u;
    if (node.args.size() >= 2u && node.args[1] != nullptr) {
      const EvalVal nv = EvalExpr(design, *cur_st, *node.args[1], locals, now, rec_depth + 1);
      n = std::max<uint32_t>(1u, static_cast<uint32_t>(nv.logic.ToU64().value_or(1)));
    }
    const ir::IrExpr* en_expr = (node.args.size() >= 3u) ? node.args[2].get() : nullptr;
    if (en_expr != nullptr) {
      if (const auto git = gated_past_by_node.find(&node); git != gated_past_by_node.end()) {
        const GatedPastSite& site = gated_past_sites[git->second];
        if (site.values.size() >= n) {
          return EvalVal{.is_string = false, .logic = site.values[site.values.size() - n]};
        }
        return EvalExpr(design, *fallback_st, *node.args[0], locals, now, rec_depth + 1);
      }
    }
    if (hist != nullptr && !hist->empty()) {
      if (en_expr == nullptr) {
        if (hist->size() >= n) {
          return EvalExpr(design, (*hist)[hist->size() - n], *node.args[0], locals, now,
                          rec_depth + 1);
        }
        return EvalExpr(design, *fallback_st, *node.args[0], locals, now, rec_depth + 1);
      }
      uint32_t matched = 0u;
      for (size_t i = hist->size(); i-- > 0;) {
        if (EvalExpr(design, (*hist)[i], *en_expr, locals, now, rec_depth + 1).logic.IsTrue()) {
          ++matched;
          if (matched == n) {
            return EvalExpr(design, (*hist)[i], *node.args[0], locals, now, rec_depth + 1);
          }
        }
      }
    }
    return EvalExpr(design, *fallback_st, *node.args[0], locals, now, rec_depth + 1);
  }

  const EvalVal cur_v = EvalExpr(design, *cur_st, *node.args[0], locals, now, rec_depth + 1);
  const StateBuffer* prev_st = (hist != nullptr && !hist->empty()) ? &hist->back() : fallback_st;
  const EvalVal prev_v = EvalExpr(design, *prev_st, *node.args[0], locals, now, rec_depth + 1);

  if (node.kind == ir::SysFuncKind::kStable) {
    return EvalVal{.is_string = false, .logic = EvalCaseEq(prev_v.logic, cur_v.logic, false)};
  }
  if (node.kind == ir::SysFuncKind::kChanged) {
    return EvalVal{.is_string = false,
                   .logic = Bool1(!EvalCaseEq(prev_v.logic, cur_v.logic, false).IsTrue())};
  }
  const Bit4 pb = prev_v.logic.Bit(0);
  const Bit4 cb = cur_v.logic.Bit(0);
  if (node.kind == ir::SysFuncKind::kRose) {
    return EvalVal{.is_string = false, .logic = Bool1(pb != Bit4::kOne && cb == Bit4::kOne)};
  }
  return EvalVal{.is_string = false, .logic = Bool1(pb != Bit4::kZero && cb == Bit4::kZero)};
}

void Kernel::Impl::ExecSvaMatchCallStmt(const ir::SimDesign& design, StateBuffer& state,
                                        const ir::IrStmt* stmt, const std::vector<Logic4>& locals,
                                        uint64_t now) {
  if (stmt == nullptr || fatal_count != 0) {
    return;
  }
  if (const auto* tc = std::get_if<ir::TaskCallIrStmt>(&stmt->node); tc != nullptr) {
    if (tc->subprogram_id >= design.subprograms.size()) {
      return;
    }
    ir::FuncCallIrExpr call;
    call.subprogram_id = tc->subprogram_id;
    for (const ir::IrExprPtr& a : tc->args) {
      if (a == nullptr) {
        continue;
      }
      const EvalVal av = EvalExpr(design, state, *a, locals, now, 0);
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = av.is_string
                      ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                      : ir::IrExprVariant(ir::ConstExpr{.value = av.logic, .is_real = av.is_real}),
          .loc = a->loc,
      }));
    }
    StateBuffer* prev_mut = mut_state_for_calls_;
    std::vector<Logic4> mut_locs = locals;
    std::vector<Logic4>* prev_caller_locs = caller_locals_for_calls_;
    mut_state_for_calls_ = &state;
    caller_locals_for_calls_ = &mut_locs;
    (void)EvalPureOrMutatingFunc(design, state, call, mut_locs, now, 0, &tc->arg_lvals);
    caller_locals_for_calls_ = prev_caller_locs;
    mut_state_for_calls_ = prev_mut;
    return;
  }
  if (const auto* hm = std::get_if<ir::HvlMethodCallIrStmt>(&stmt->node); hm != nullptr) {
    StateBuffer* prev_mut = mut_state_for_calls_;
    std::vector<Logic4> mut_locs = locals;
    std::vector<Logic4>* prev_caller_locs = caller_locals_for_calls_;
    mut_state_for_calls_ = &state;
    caller_locals_for_calls_ = &mut_locs;
    ExecSyncHvlMethodStmt(design, state, *hm, mut_locs, now, 0);
    caller_locals_for_calls_ = prev_caller_locs;
    mut_state_for_calls_ = prev_mut;
    return;
  }
  ExecSvaActionStmt(design, state, stmt, now, &locals);
}

void Kernel::Impl::FlushPendingSvaMatchCalls(const ir::SimDesign& design, StateBuffer& state,
                                             uint64_t now) {
  if (pending_sva_match_calls.empty()) {
    return;
  }
  std::vector<QueuedSvaMatchCall> calls = std::move(pending_sva_match_calls);
  pending_sva_match_calls.clear();
  for (const QueuedSvaMatchCall& c : calls) {
    ExecSvaMatchCallStmt(design, state, c.stmt, c.locals, now);
  }
}

}  // namespace svpp::sim
