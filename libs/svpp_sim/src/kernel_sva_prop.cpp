// =============================================================================
// kernel_sva_prop.cpp — IEEE 1800-2023 §16.12 Property & Liveness Engine
// =============================================================================

/// @file kernel_sva_prop.cpp
/// @brief Single-clock IEEE 1800-2023 §16.12 SVA property tree evaluation,
///        end-of-simulation strong liveness checking, and mark-and-sweep GC
///        root collection.
///
/// Evaluates:
///   - Sequence properties (`weak`/`strong`), `|->`, `|=>`, `not`, `and`, `or`,
///     `implies`, `if/else`
///   - Sync/async `accept_on`/`reject_on` on clocked ticks (asynchronous
///     between-tick abort traversal lives in `kernel_sva_ext.cpp`)
///   - LTL temporal operators: `always`, `s_always`, `eventually [m:n]`,
///     `s_eventually`, `until`, `s_until`, `until_with`, `s_until_with`
///
/// Key invariants:
///   - `until` / `s_until` / `until_with` / `s_until_with` tag each spawned LHS
///     and RHS sub-attempt with its logical tick index (`UntilSub::tick`) and
///     latch the earliest RHS match tick in `until_matched_tick`. Every required
///     LHS sub-attempt (`tick < match` for `until`/`s_until`, `tick <= match`
///     for overlapping `until_with`/`s_until_with`) must pass before returning
///     `kPass`.
///   - `CollectSvaPropLocalsForGc` walks every live `SvaPropRuntimeState` and
///     embedded `SvaSeqRuntimeState` so HVL handles inside SVA local variables
///     remain rooted across GC cycles.

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "kernel_sva_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace detail {

void SvaPropStateDeleter::operator()(SvaPropRuntimeState* p) const noexcept {
  delete p;
}

void CollectSvaPropLocalsForGc(const SvaPropRuntimeState* prop,
                               std::vector<const std::vector<Logic4>*>& out) {
  if (prop == nullptr) {
    return;
  }
  if (!prop->locals.empty()) {
    out.push_back(&prop->locals);
  }
  CollectSvaSeqLocalsForGc(prop->seq_inst.get(), out);
  for (const std::vector<Logic4>& ml : prop->pending_next_conseq) {
    if (!ml.empty()) {
      out.push_back(&ml);
    }
  }
  for (const std::unique_ptr<SvaPropRuntimeState>& sub : prop->subs) {
    CollectSvaPropLocalsForGc(sub.get(), out);
  }
  CollectSvaPropLocalsForGc(prop->sub_l.get(), out);
  CollectSvaPropLocalsForGc(prop->sub_r.get(), out);
  for (const SvaPropRuntimeState::UntilSub& ls : prop->until_lhs_subs) {
    CollectSvaPropLocalsForGc(ls.prop.get(), out);
  }
  for (const SvaPropRuntimeState::UntilSub& rs : prop->until_rhs_subs) {
    CollectSvaPropLocalsForGc(rs.prop.get(), out);
  }
}

}  // namespace detail

namespace {

bool IsPropNodeStrongUnresolved(const ir::SvaPropNode* n) noexcept {
  if (n == nullptr) {
    return false;
  }
  return n->kind == ir::SvaPropNode::Kind::kSEventually ||
         n->kind == ir::SvaPropNode::Kind::kSUntil ||
         n->kind == ir::SvaPropNode::Kind::kSUntilWith ||
         (n->kind == ir::SvaPropNode::Kind::kAlways && n->is_strong) ||
         (n->kind == ir::SvaPropNode::Kind::kSequence && n->is_strong);
}

}  // namespace

SvaPropRuntimePtr Kernel::Impl::MakeSvaPropState(const ir::SvaPropNode* node,
                                                 std::vector<Logic4> locals) {
  auto p = std::make_unique<SvaPropRuntimeState>();
  p->node = node;
  p->locals = std::move(locals);
  if (node != nullptr) {
    switch (node->kind) {
      case ir::SvaPropNode::Kind::kSequence:
      case ir::SvaPropNode::Kind::kOverlapImpl:
      case ir::SvaPropNode::Kind::kNonOverlapImpl:
        p->seq_inst = MakeSvaSeqState(node->seq.get(), p->locals);
        break;
      case ir::SvaPropNode::Kind::kNot:
      case ir::SvaPropNode::Kind::kClocked:
      case ir::SvaPropNode::Kind::kAcceptOn:
      case ir::SvaPropNode::Kind::kRejectOn:
      case ir::SvaPropNode::Kind::kSyncAcceptOn:
      case ir::SvaPropNode::Kind::kSyncRejectOn:
        p->sub_l.reset(MakeSvaPropState(node->lhs.get(), p->locals).release());
        break;
      case ir::SvaPropNode::Kind::kAnd:
      case ir::SvaPropNode::Kind::kOr:
      case ir::SvaPropNode::Kind::kImplies:
        p->sub_l.reset(MakeSvaPropState(node->lhs.get(), p->locals).release());
        p->sub_r.reset(MakeSvaPropState(node->rhs.get(), p->locals).release());
        break;
      default:
        break;
    }
  }
  return SvaPropRuntimePtr(p.release());
}

SvaPropEvalStatus Kernel::Impl::StepSvaProp(const ir::SimDesign& design, const StateBuffer& st,
                                            const StateBuffer& live_st,
                                            const ir::SimConcurrentAssert& a,
                                            SvaPropRuntimeState& p, uint64_t now) {
  auto MakePropStateUnique = [](const ir::SvaPropNode* nd, std::vector<Logic4> locs) {
    return std::unique_ptr<SvaPropRuntimeState>(MakeSvaPropState(nd, std::move(locs)).release());
  };
  const ir::SvaPropNode* n = p.node;
  if (n == nullptr) {
    return SvaPropEvalStatus::kVacuousPass;
  }

  switch (n->kind) {
    case ir::SvaPropNode::Kind::kSequence: {
      if (p.seq_inst == nullptr) {
        return SvaPropEvalStatus::kFail;
      }
      SvaSeqStepResult sr = StepSvaSeq(design, st, a, *p.seq_inst, now);
      if (!sr.matches.empty()) {
        p.seq_inst.reset();
        return SvaPropEvalStatus::kPass;
      }
      if (!sr.alive) {
        p.seq_inst.reset();
        return SvaPropEvalStatus::kFail;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl: {
      const bool overlap = (n->kind == ir::SvaPropNode::Kind::kOverlapImpl);
      for (auto& ml : p.pending_next_conseq) {
        p.subs.push_back(MakePropStateUnique(n->rhs.get(), std::move(ml)));
      }
      p.pending_next_conseq.clear();

      std::vector<std::unique_ptr<SvaPropRuntimeState>> next_subs;
      for (auto& sub : p.subs) {
        const SvaPropEvalStatus cs = StepSvaProp(design, st, live_st, a, *sub, now);
        if (IsSvaPropFail(cs)) {
          return SvaPropEvalStatus::kFail;
        }
        if (cs == SvaPropEvalStatus::kPass) {
          p.any_conseq_passed = true;
        } else if (cs == SvaPropEvalStatus::kPending) {
          next_subs.push_back(std::move(sub));
        }
      }

      if (p.seq_inst != nullptr) {
        SvaSeqStepResult ar = StepSvaSeq(design, st, a, *p.seq_inst, now);
        for (auto& ml : ar.matches) {
          p.ante_ever_matched = true;
          if (overlap) {
            auto c = MakePropStateUnique(n->rhs.get(), std::move(ml));
            const SvaPropEvalStatus cs = StepSvaProp(design, st, live_st, a, *c, now);
            if (IsSvaPropFail(cs)) {
              return SvaPropEvalStatus::kFail;
            }
            if (cs == SvaPropEvalStatus::kPass) {
              p.any_conseq_passed = true;
            } else if (cs == SvaPropEvalStatus::kPending) {
              next_subs.push_back(std::move(c));
            }
          } else {
            p.pending_next_conseq.push_back(std::move(ml));
          }
        }
        if (!ar.alive) {
          p.seq_inst.reset();
        }
      }

      p.subs = std::move(next_subs);
      if (p.seq_inst == nullptr && p.pending_next_conseq.empty() && p.subs.empty()) {
        if (!p.ante_ever_matched) {
          return SvaPropEvalStatus::kVacuousPass;
        }
        return p.any_conseq_passed ? SvaPropEvalStatus::kPass : SvaPropEvalStatus::kVacuousPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kNot: {
      if (p.sub_l == nullptr) {
        return SvaPropEvalStatus::kFail;
      }
      const SvaPropEvalStatus s = StepSvaProp(design, st, live_st, a, *p.sub_l, now);
      if (s == SvaPropEvalStatus::kPass) {
        return SvaPropEvalStatus::kFail;
      }
      if (s == SvaPropEvalStatus::kVacuousPass) {
        return SvaPropEvalStatus::kVacuousFail;
      }
      if (s == SvaPropEvalStatus::kFail) {
        return SvaPropEvalStatus::kPass;
      }
      if (s == SvaPropEvalStatus::kVacuousFail) {
        return SvaPropEvalStatus::kVacuousPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kAnd: {
      if (!p.l_done && p.sub_l != nullptr) {
        const SvaPropEvalStatus ls = StepSvaProp(design, st, live_st, a, *p.sub_l, now);
        if (IsSvaPropFail(ls)) {
          return SvaPropEvalStatus::kFail;
        }
        if (ls != SvaPropEvalStatus::kPending) {
          p.l_done = true;
          p.l_vac = (ls == SvaPropEvalStatus::kVacuousPass);
          p.sub_l.reset();
        }
      }
      if (!p.r_done && p.sub_r != nullptr) {
        const SvaPropEvalStatus rs = StepSvaProp(design, st, live_st, a, *p.sub_r, now);
        if (IsSvaPropFail(rs)) {
          return SvaPropEvalStatus::kFail;
        }
        if (rs != SvaPropEvalStatus::kPending) {
          p.r_done = true;
          p.r_vac = (rs == SvaPropEvalStatus::kVacuousPass);
          p.sub_r.reset();
        }
      }
      if (p.l_done && p.r_done) {
        return (p.l_vac && p.r_vac) ? SvaPropEvalStatus::kVacuousPass : SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOr: {
      SvaPropEvalStatus best_pass = SvaPropEvalStatus::kPending;
      if (p.sub_l != nullptr) {
        const SvaPropEvalStatus ls = StepSvaProp(design, st, live_st, a, *p.sub_l, now);
        if (ls == SvaPropEvalStatus::kPass) {
          return SvaPropEvalStatus::kPass;
        }
        if (ls == SvaPropEvalStatus::kVacuousPass) {
          best_pass = SvaPropEvalStatus::kVacuousPass;
        } else if (IsSvaPropFail(ls)) {
          p.sub_l.reset();
        }
      }
      if (p.sub_r != nullptr) {
        const SvaPropEvalStatus rs = StepSvaProp(design, st, live_st, a, *p.sub_r, now);
        if (rs == SvaPropEvalStatus::kPass) {
          return SvaPropEvalStatus::kPass;
        }
        if (rs == SvaPropEvalStatus::kVacuousPass) {
          best_pass = SvaPropEvalStatus::kVacuousPass;
        } else if (IsSvaPropFail(rs)) {
          p.sub_r.reset();
        }
      }
      if (best_pass != SvaPropEvalStatus::kPending) {
        return best_pass;
      }
      return (p.sub_l == nullptr && p.sub_r == nullptr) ? SvaPropEvalStatus::kFail
                                                        : SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kImplies: {
      if (!p.l_done && p.sub_l != nullptr) {
        const SvaPropEvalStatus ls = StepSvaProp(design, st, live_st, a, *p.sub_l, now);
        if (IsSvaPropFail(ls)) {
          return SvaPropEvalStatus::kVacuousPass;
        }
        if (ls == SvaPropEvalStatus::kPass || ls == SvaPropEvalStatus::kVacuousPass) {
          p.l_done = true;
          p.sub_l.reset();
        }
      }
      if (p.sub_r != nullptr) {
        const SvaPropEvalStatus rs = StepSvaProp(design, st, live_st, a, *p.sub_r, now);
        if (rs != SvaPropEvalStatus::kPending) {
          if (p.l_done) {
            return rs;
          }
          if (rs == SvaPropEvalStatus::kPass || rs == SvaPropEvalStatus::kVacuousPass) {
            p.r_done = true;
            p.r_vac = (rs == SvaPropEvalStatus::kVacuousPass);
            p.sub_r.reset();
          }
        }
      }
      if (p.l_done && p.r_done) {
        return p.r_vac ? SvaPropEvalStatus::kVacuousPass : SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kIfElse: {
      if (!p.initialized_ifelse) {
        p.initialized_ifelse = true;
        const bool cond_ok =
            n->cond != nullptr && EvalExpr(design, st, *n->cond, p.locals, now, 0).logic.IsTrue();
        if (cond_ok) {
          p.sub_l = MakePropStateUnique(n->lhs.get(), p.locals);
        } else if (n->rhs != nullptr) {
          p.sub_l = MakePropStateUnique(n->rhs.get(), p.locals);
        } else {
          return SvaPropEvalStatus::kVacuousPass;
        }
      }
      return p.sub_l != nullptr ? StepSvaProp(design, st, live_st, a, *p.sub_l, now)
                                : SvaPropEvalStatus::kVacuousPass;
    }

    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn:
    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn: {
      const bool is_accept = (n->kind == ir::SvaPropNode::Kind::kAcceptOn ||
                              n->kind == ir::SvaPropNode::Kind::kSyncAcceptOn);
      const bool is_async = (n->kind == ir::SvaPropNode::Kind::kAcceptOn ||
                             n->kind == ir::SvaPropNode::Kind::kRejectOn);
      if (n->cond != nullptr) {
        const bool trig_pre = EvalExpr(design, st, *n->cond, p.locals, now, 0).logic.IsTrue();
        const bool trig_live =
            is_async && EvalExpr(design, live_st, *n->cond, p.locals, now, 0).logic.IsTrue();
        if (trig_pre || trig_live) {
          return is_accept ? SvaPropEvalStatus::kPass : SvaPropEvalStatus::kFail;
        }
      }
      return p.sub_l != nullptr ? StepSvaProp(design, st, live_st, a, *p.sub_l, now)
                                : SvaPropEvalStatus::kPass;
    }

    case ir::SvaPropNode::Kind::kAlways: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const SvaPropEvalStatus cs = StepSvaProp(design, st, live_st, a, *sub, now);
        if (IsSvaPropFail(cs)) {
          return SvaPropEvalStatus::kFail;
        }
        if (cs == SvaPropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      const uint32_t rmin = n->has_range ? n->range_min : 0u;
      const uint32_t rmax = n->has_range ? n->range_max : ir::kIrSvaUnbounded;
      if (p.offset >= rmin && (rmax == ir::kIrSvaUnbounded || p.offset <= rmax)) {
        auto sub = MakePropStateUnique(n->lhs.get(), p.locals);
        const SvaPropEvalStatus cs = StepSvaProp(design, st, live_st, a, *sub, now);
        if (IsSvaPropFail(cs)) {
          return SvaPropEvalStatus::kFail;
        }
        if (cs == SvaPropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      ++p.offset;
      if (rmax != ir::kIrSvaUnbounded && p.offset > rmax && p.subs.empty()) {
        return SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kSEventually:
    case ir::SvaPropNode::Kind::kEventually: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const SvaPropEvalStatus cs = StepSvaProp(design, st, live_st, a, *sub, now);
        if (cs == SvaPropEvalStatus::kPass || cs == SvaPropEvalStatus::kVacuousPass) {
          return SvaPropEvalStatus::kPass;
        }
        if (cs == SvaPropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      const uint32_t rmin = n->has_range ? n->range_min : 0u;
      const uint32_t rmax = n->has_range ? n->range_max : ir::kIrSvaUnbounded;
      if (p.offset >= rmin && (rmax == ir::kIrSvaUnbounded || p.offset <= rmax)) {
        auto sub = MakePropStateUnique(n->lhs.get(), p.locals);
        const SvaPropEvalStatus cs = StepSvaProp(design, st, live_st, a, *sub, now);
        if (cs == SvaPropEvalStatus::kPass || cs == SvaPropEvalStatus::kVacuousPass) {
          return SvaPropEvalStatus::kPass;
        }
        if (cs == SvaPropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      ++p.offset;
      if (rmax != ir::kIrSvaUnbounded && p.offset > rmax && p.subs.empty()) {
        return SvaPropEvalStatus::kFail;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kUntil:
    case ir::SvaPropNode::Kind::kSUntil:
    case ir::SvaPropNode::Kind::kUntilWith:
    case ir::SvaPropNode::Kind::kSUntilWith: {
      const bool is_with = (n->kind == ir::SvaPropNode::Kind::kUntilWith ||
                            n->kind == ir::SvaPropNode::Kind::kSUntilWith);
      const uint32_t cur_tick = p.offset;
      ++p.offset;

      if (!p.until_matched_tick.has_value()) {
        std::vector<SvaPropRuntimeState::UntilSub> next_rhs;
        for (auto& rs : p.until_rhs_subs) {
          const SvaPropEvalStatus r = StepSvaProp(design, st, live_st, a, *rs.prop, now);
          if (r == SvaPropEvalStatus::kPass || r == SvaPropEvalStatus::kVacuousPass) {
            if (!p.until_matched_tick.has_value() || rs.tick < *p.until_matched_tick) {
              p.until_matched_tick = rs.tick;
            }
          } else if (r == SvaPropEvalStatus::kPending) {
            next_rhs.push_back(std::move(rs));
          }
        }
        if (!p.until_matched_tick.has_value()) {
          auto rhs_now = MakePropStateUnique(n->rhs.get(), p.locals);
          const SvaPropEvalStatus rnow = StepSvaProp(design, st, live_st, a, *rhs_now, now);
          if (rnow == SvaPropEvalStatus::kPass || rnow == SvaPropEvalStatus::kVacuousPass) {
            p.until_matched_tick = cur_tick;
          } else if (rnow == SvaPropEvalStatus::kPending) {
            next_rhs.push_back(SvaPropRuntimeState::UntilSub{
                .tick = cur_tick,
                .prop = std::move(rhs_now),
            });
          }
        }
        if (p.until_matched_tick.has_value()) {
          p.until_rhs_subs.clear();
        } else {
          p.until_rhs_subs = std::move(next_rhs);
        }
      }

      std::vector<SvaPropRuntimeState::UntilSub> next_lhs;
      for (auto& ls : p.until_lhs_subs) {
        if (!IsUntilLhsRequired(p, is_with, ls.tick)) {
          continue;
        }
        const SvaPropEvalStatus r = StepSvaProp(design, st, live_st, a, *ls.prop, now);
        if (IsSvaPropFail(r)) {
          return SvaPropEvalStatus::kFail;
        }
        if (r == SvaPropEvalStatus::kPending) {
          next_lhs.push_back(std::move(ls));
        }
      }

      if (IsUntilLhsRequired(p, is_with, cur_tick)) {
        auto lhs_now = MakePropStateUnique(n->lhs.get(), p.locals);
        const SvaPropEvalStatus lnow = StepSvaProp(design, st, live_st, a, *lhs_now, now);
        if (IsSvaPropFail(lnow)) {
          return SvaPropEvalStatus::kFail;
        }
        if (lnow == SvaPropEvalStatus::kPending) {
          next_lhs.push_back(SvaPropRuntimeState::UntilSub{
              .tick = cur_tick,
              .prop = std::move(lhs_now),
          });
        }
      }
      p.until_lhs_subs = std::move(next_lhs);

      if (p.until_matched_tick.has_value() && p.until_lhs_subs.empty()) {
        return SvaPropEvalStatus::kPass;
      }
      return SvaPropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kClocked:
      return p.sub_l != nullptr ? StepSvaProp(design, st, live_st, a, *p.sub_l, now)
                                : SvaPropEvalStatus::kFail;
  }
  return SvaPropEvalStatus::kPending;
}

namespace detail {

SvaPropEvalStatus FinalizeSvaPropEndOfSim(const SvaPropRuntimeState& p) noexcept {
  const ir::SvaPropNode* n = p.node;
  if (n == nullptr) {
    return SvaPropEvalStatus::kPending;
  }
  switch (n->kind) {
    case ir::SvaPropNode::Kind::kSEventually:
      return SvaPropEvalStatus::kFail;
    case ir::SvaPropNode::Kind::kSUntil:
    case ir::SvaPropNode::Kind::kSUntilWith:
      if (!p.until_matched_tick.has_value()) {
        return SvaPropEvalStatus::kFail;
      }
      for (const auto& ls : p.until_lhs_subs) {
        if (FinalizeSvaPropEndOfSim(*ls.prop) == SvaPropEvalStatus::kFail) {
          return SvaPropEvalStatus::kFail;
        }
      }
      return SvaPropEvalStatus::kPending;
    case ir::SvaPropNode::Kind::kUntil:
    case ir::SvaPropNode::Kind::kUntilWith:
      if (p.until_matched_tick.has_value()) {
        for (const auto& ls : p.until_lhs_subs) {
          if (FinalizeSvaPropEndOfSim(*ls.prop) == SvaPropEvalStatus::kFail) {
            return SvaPropEvalStatus::kFail;
          }
        }
      }
      return SvaPropEvalStatus::kPending;
    case ir::SvaPropNode::Kind::kSequence:
      return n->is_strong ? SvaPropEvalStatus::kFail : SvaPropEvalStatus::kPending;
    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl: {
      for (const auto& sub : p.subs) {
        if (FinalizeSvaPropEndOfSim(*sub) == SvaPropEvalStatus::kFail) {
          return SvaPropEvalStatus::kFail;
        }
      }
      if (!p.pending_next_conseq.empty() && IsPropNodeStrongUnresolved(n->rhs.get())) {
        return SvaPropEvalStatus::kFail;
      }
      return SvaPropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn:
    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn:
    case ir::SvaPropNode::Kind::kIfElse:
    case ir::SvaPropNode::Kind::kClocked:
      return p.sub_l != nullptr ? FinalizeSvaPropEndOfSim(*p.sub_l) : SvaPropEvalStatus::kPending;
    case ir::SvaPropNode::Kind::kAlways: {
      if (n->is_strong) {
        return SvaPropEvalStatus::kFail;
      }
      for (const auto& sub : p.subs) {
        if (FinalizeSvaPropEndOfSim(*sub) == SvaPropEvalStatus::kFail) {
          return SvaPropEvalStatus::kFail;
        }
      }
      return SvaPropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kAnd: {
      if ((p.sub_l != nullptr && FinalizeSvaPropEndOfSim(*p.sub_l) == SvaPropEvalStatus::kFail) ||
          (p.sub_r != nullptr && FinalizeSvaPropEndOfSim(*p.sub_r) == SvaPropEvalStatus::kFail)) {
        return SvaPropEvalStatus::kFail;
      }
      return SvaPropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kOr: {
      const bool l_fail =
          (p.sub_l == nullptr) || (FinalizeSvaPropEndOfSim(*p.sub_l) == SvaPropEvalStatus::kFail);
      const bool r_fail =
          (p.sub_r == nullptr) || (FinalizeSvaPropEndOfSim(*p.sub_r) == SvaPropEvalStatus::kFail);
      return (l_fail && r_fail) ? SvaPropEvalStatus::kFail : SvaPropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kImplies: {
      if (p.l_done && p.sub_r != nullptr &&
          FinalizeSvaPropEndOfSim(*p.sub_r) == SvaPropEvalStatus::kFail) {
        return SvaPropEvalStatus::kFail;
      }
      return SvaPropEvalStatus::kPending;
    }
    default:
      return SvaPropEvalStatus::kPending;
  }
}

}  // namespace detail

}  // namespace svpp::sim
