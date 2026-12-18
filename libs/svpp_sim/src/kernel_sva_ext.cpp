// =============================================================================
// kernel_sva_ext.cpp — IEEE 1800-2023 §16.12 Property, Abort & Liveness Engine
// =============================================================================
//
// Evaluates:
//   - Full §16.12 property trees: `|->`, `|=>`, `not`, `and`, `or`, `if/else`,
//     async `disable iff`, async `accept_on`/`reject_on`, sync
//     `sync_accept_on`/`sync_reject_on`, `always`, `s_eventually`,
//     `eventually [m:n]`, `until`, `s_until`, `until_with`, `s_until_with`
//   - True asynchronous abort evaluation on signal changes between clock edges
//   - End-of-simulation strong liveness checking (`s_eventually`, `s_until`,
//     `s_until_with`)
// =============================================================================

#include <fmt/format.h>

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr size_t kMaxSvaHistory = 64u;

enum class PropEvalStatus : uint8_t {
  kPending,
  kPass,
  kVacuousPass,
  kFail,
};

const char* AssertKindStr(ir::AssertKind k) noexcept {
  if (k == ir::AssertKind::kAssume) {
    return "assume";
  }
  if (k == ir::AssertKind::kCover) {
    return "cover";
  }
  return "assert";
}

}  // namespace

namespace detail {

struct SvaPropRuntimeState {
  const ir::SvaPropNode* node = nullptr;
  std::vector<Logic4> locals;

  SvaSeqRuntimePtr seq_inst;
  bool ante_ever_matched = false;
  bool any_conseq_passed = false;
  std::vector<std::vector<Logic4>> pending_next_conseq;
  std::vector<std::unique_ptr<SvaPropRuntimeState>> subs;
  std::unique_ptr<SvaPropRuntimeState> sub_l;
  std::unique_ptr<SvaPropRuntimeState> sub_r;
  bool l_done = false;
  bool r_done = false;
  bool l_vac = false;
  bool r_vac = false;
  bool initialized_ifelse = false;
  uint32_t offset = 0;
  std::vector<std::unique_ptr<SvaPropRuntimeState>> until_lhs_subs;
  std::vector<std::unique_ptr<SvaPropRuntimeState>> until_rhs_subs;
};

void SvaPropStateDeleter::operator()(SvaPropRuntimeState* p) const noexcept {
  delete p;
}

}  // namespace detail

namespace {

template <typename ImplT>
std::unique_ptr<SvaPropRuntimeState> MakePropState(const ir::SvaPropNode* node,
                                                   std::vector<Logic4> locals) {
  auto p = std::make_unique<SvaPropRuntimeState>();
  p->node = node;
  p->locals = std::move(locals);
  if (node == nullptr) {
    return p;
  }
  switch (node->kind) {
    case ir::SvaPropNode::Kind::kSequence:
    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl:
      p->seq_inst = ImplT::MakeSvaSeqState(node->seq.get(), p->locals);
      break;
    case ir::SvaPropNode::Kind::kNot:
    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn:
    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn:
      p->sub_l = MakePropState<ImplT>(node->lhs.get(), p->locals);
      break;
    case ir::SvaPropNode::Kind::kAnd:
    case ir::SvaPropNode::Kind::kOr:
      p->sub_l = MakePropState<ImplT>(node->lhs.get(), p->locals);
      p->sub_r = MakePropState<ImplT>(node->rhs.get(), p->locals);
      break;
    default:
      break;
  }
  return p;
}

template <typename ImplT>
PropEvalStatus CheckPropAsyncAbort(ImplT& impl, const ir::SimDesign& design,
                                   const StateBuffer& live_state, SvaPropRuntimeState& p,
                                   uint64_t now) {
  const ir::SvaPropNode* n = p.node;
  if (n == nullptr) {
    return PropEvalStatus::kPending;
  }
  switch (n->kind) {
    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn: {
      if (n->cond != nullptr &&
          impl.EvalExpr(design, live_state, *n->cond, p.locals, now, 0).logic.IsTrue()) {
        return (n->kind == ir::SvaPropNode::Kind::kAcceptOn) ? PropEvalStatus::kPass
                                                             : PropEvalStatus::kFail;
      }
      return p.sub_l != nullptr ? CheckPropAsyncAbort(impl, design, live_state, *p.sub_l, now)
                                : PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn:
    case ir::SvaPropNode::Kind::kIfElse:
      return p.sub_l != nullptr ? CheckPropAsyncAbort(impl, design, live_state, *p.sub_l, now)
                                : PropEvalStatus::kPending;

    case ir::SvaPropNode::Kind::kNot: {
      if (p.sub_l == nullptr) {
        return PropEvalStatus::kPending;
      }
      const PropEvalStatus s = CheckPropAsyncAbort(impl, design, live_state, *p.sub_l, now);
      if (s == PropEvalStatus::kPass || s == PropEvalStatus::kVacuousPass) {
        return PropEvalStatus::kFail;
      }
      return (s == PropEvalStatus::kFail) ? PropEvalStatus::kPass : PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const PropEvalStatus s = CheckPropAsyncAbort(impl, design, live_state, *sub, now);
        if (s == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (s == PropEvalStatus::kPass) {
          p.any_conseq_passed = true;
        } else if (s == PropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      if (p.seq_inst == nullptr && p.pending_next_conseq.empty() && p.subs.empty()) {
        if (!p.ante_ever_matched) {
          return PropEvalStatus::kVacuousPass;
        }
        return p.any_conseq_passed ? PropEvalStatus::kPass : PropEvalStatus::kVacuousPass;
      }
      return PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kAnd: {
      if (!p.l_done && p.sub_l != nullptr) {
        const PropEvalStatus ls = CheckPropAsyncAbort(impl, design, live_state, *p.sub_l, now);
        if (ls == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (ls != PropEvalStatus::kPending) {
          p.l_done = true;
          p.l_vac = (ls == PropEvalStatus::kVacuousPass);
          p.sub_l.reset();
        }
      }
      if (!p.r_done && p.sub_r != nullptr) {
        const PropEvalStatus rs = CheckPropAsyncAbort(impl, design, live_state, *p.sub_r, now);
        if (rs == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (rs != PropEvalStatus::kPending) {
          p.r_done = true;
          p.r_vac = (rs == PropEvalStatus::kVacuousPass);
          p.sub_r.reset();
        }
      }
      if (p.l_done && p.r_done) {
        return (p.l_vac && p.r_vac) ? PropEvalStatus::kVacuousPass : PropEvalStatus::kPass;
      }
      return PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOr: {
      if (p.sub_l != nullptr) {
        const PropEvalStatus ls = CheckPropAsyncAbort(impl, design, live_state, *p.sub_l, now);
        if (ls == PropEvalStatus::kPass || ls == PropEvalStatus::kVacuousPass) {
          return ls;
        }
        if (ls == PropEvalStatus::kFail) {
          p.sub_l.reset();
        }
      }
      if (p.sub_r != nullptr) {
        const PropEvalStatus rs = CheckPropAsyncAbort(impl, design, live_state, *p.sub_r, now);
        if (rs == PropEvalStatus::kPass || rs == PropEvalStatus::kVacuousPass) {
          return rs;
        }
        if (rs == PropEvalStatus::kFail) {
          p.sub_r.reset();
        }
      }
      return (p.sub_l == nullptr && p.sub_r == nullptr) ? PropEvalStatus::kFail
                                                        : PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kAlways: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const PropEvalStatus s = CheckPropAsyncAbort(impl, design, live_state, *sub, now);
        if (s == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (s == PropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      return PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kSEventually:
    case ir::SvaPropNode::Kind::kEventually: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const PropEvalStatus s = CheckPropAsyncAbort(impl, design, live_state, *sub, now);
        if (s == PropEvalStatus::kPass || s == PropEvalStatus::kVacuousPass) {
          return PropEvalStatus::kPass;
        }
        if (s == PropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      return PropEvalStatus::kPending;
    }

    default:
      return PropEvalStatus::kPending;
  }
}

template <typename ImplT>
PropEvalStatus StepProp(ImplT& impl, const ir::SimDesign& design, const StateBuffer& st,
                        const ir::SimConcurrentAssert& a, SvaPropRuntimeState& p, uint64_t now) {
  const ir::SvaPropNode* n = p.node;
  if (n == nullptr) {
    return PropEvalStatus::kVacuousPass;
  }

  switch (n->kind) {
    case ir::SvaPropNode::Kind::kSequence: {
      if (p.seq_inst == nullptr) {
        return PropEvalStatus::kFail;
      }
      SvaSeqStepResult sr = impl.StepSvaSeq(design, st, a, *p.seq_inst, now);
      if (!sr.matches.empty()) {
        p.seq_inst.reset();
        return PropEvalStatus::kPass;
      }
      if (!sr.alive) {
        p.seq_inst.reset();
        return PropEvalStatus::kFail;
      }
      return PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl: {
      const bool overlap = (n->kind == ir::SvaPropNode::Kind::kOverlapImpl);
      for (auto& ml : p.pending_next_conseq) {
        p.subs.push_back(MakePropState<ImplT>(n->rhs.get(), std::move(ml)));
      }
      p.pending_next_conseq.clear();

      std::vector<std::unique_ptr<SvaPropRuntimeState>> next_subs;
      for (auto& sub : p.subs) {
        const PropEvalStatus cs = StepProp(impl, design, st, a, *sub, now);
        if (cs == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (cs == PropEvalStatus::kPass) {
          p.any_conseq_passed = true;
        } else if (cs == PropEvalStatus::kPending) {
          next_subs.push_back(std::move(sub));
        }
      }

      if (p.seq_inst != nullptr) {
        SvaSeqStepResult ar = impl.StepSvaSeq(design, st, a, *p.seq_inst, now);
        for (auto& ml : ar.matches) {
          p.ante_ever_matched = true;
          if (overlap) {
            auto c = MakePropState<ImplT>(n->rhs.get(), std::move(ml));
            const PropEvalStatus cs = StepProp(impl, design, st, a, *c, now);
            if (cs == PropEvalStatus::kFail) {
              return PropEvalStatus::kFail;
            }
            if (cs == PropEvalStatus::kPass) {
              p.any_conseq_passed = true;
            } else if (cs == PropEvalStatus::kPending) {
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
          return PropEvalStatus::kVacuousPass;
        }
        return p.any_conseq_passed ? PropEvalStatus::kPass : PropEvalStatus::kVacuousPass;
      }
      return PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kNot: {
      if (p.sub_l == nullptr) {
        return PropEvalStatus::kFail;
      }
      const PropEvalStatus s = StepProp(impl, design, st, a, *p.sub_l, now);
      if (s == PropEvalStatus::kPass || s == PropEvalStatus::kVacuousPass) {
        return PropEvalStatus::kFail;
      }
      return (s == PropEvalStatus::kFail) ? PropEvalStatus::kPass : PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kAnd: {
      if (!p.l_done && p.sub_l != nullptr) {
        const PropEvalStatus ls = StepProp(impl, design, st, a, *p.sub_l, now);
        if (ls == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (ls != PropEvalStatus::kPending) {
          p.l_done = true;
          p.l_vac = (ls == PropEvalStatus::kVacuousPass);
          p.sub_l.reset();
        }
      }
      if (!p.r_done && p.sub_r != nullptr) {
        const PropEvalStatus rs = StepProp(impl, design, st, a, *p.sub_r, now);
        if (rs == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (rs != PropEvalStatus::kPending) {
          p.r_done = true;
          p.r_vac = (rs == PropEvalStatus::kVacuousPass);
          p.sub_r.reset();
        }
      }
      if (p.l_done && p.r_done) {
        return (p.l_vac && p.r_vac) ? PropEvalStatus::kVacuousPass : PropEvalStatus::kPass;
      }
      return PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kOr: {
      if (p.sub_l != nullptr) {
        const PropEvalStatus ls = StepProp(impl, design, st, a, *p.sub_l, now);
        if (ls == PropEvalStatus::kPass || ls == PropEvalStatus::kVacuousPass) {
          return ls;
        }
        if (ls == PropEvalStatus::kFail) {
          p.sub_l.reset();
        }
      }
      if (p.sub_r != nullptr) {
        const PropEvalStatus rs = StepProp(impl, design, st, a, *p.sub_r, now);
        if (rs == PropEvalStatus::kPass || rs == PropEvalStatus::kVacuousPass) {
          return rs;
        }
        if (rs == PropEvalStatus::kFail) {
          p.sub_r.reset();
        }
      }
      return (p.sub_l == nullptr && p.sub_r == nullptr) ? PropEvalStatus::kFail
                                                        : PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kIfElse: {
      if (!p.initialized_ifelse) {
        p.initialized_ifelse = true;
        const bool cond_ok = n->cond != nullptr &&
                             impl.EvalExpr(design, st, *n->cond, p.locals, now, 0).logic.IsTrue();
        if (cond_ok) {
          p.sub_l = MakePropState<ImplT>(n->lhs.get(), p.locals);
        } else if (n->rhs != nullptr) {
          p.sub_l = MakePropState<ImplT>(n->rhs.get(), p.locals);
        } else {
          return PropEvalStatus::kVacuousPass;
        }
      }
      return p.sub_l != nullptr ? StepProp(impl, design, st, a, *p.sub_l, now)
                                : PropEvalStatus::kVacuousPass;
    }

    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn:
    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn: {
      const bool is_accept = (n->kind == ir::SvaPropNode::Kind::kAcceptOn ||
                              n->kind == ir::SvaPropNode::Kind::kSyncAcceptOn);
      if (n->cond != nullptr &&
          impl.EvalExpr(design, st, *n->cond, p.locals, now, 0).logic.IsTrue()) {
        return is_accept ? PropEvalStatus::kPass : PropEvalStatus::kFail;
      }
      return p.sub_l != nullptr ? StepProp(impl, design, st, a, *p.sub_l, now)
                                : PropEvalStatus::kPass;
    }

    case ir::SvaPropNode::Kind::kAlways: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const PropEvalStatus cs = StepProp(impl, design, st, a, *sub, now);
        if (cs == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (cs == PropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      const uint32_t rmin = n->has_range ? n->range_min : 0u;
      const uint32_t rmax = n->has_range ? n->range_max : ir::kIrSvaUnbounded;
      if (p.offset >= rmin && (rmax == ir::kIrSvaUnbounded || p.offset <= rmax)) {
        auto sub = MakePropState<ImplT>(n->lhs.get(), p.locals);
        const PropEvalStatus cs = StepProp(impl, design, st, a, *sub, now);
        if (cs == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (cs == PropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      ++p.offset;
      if (rmax != ir::kIrSvaUnbounded && p.offset > rmax && p.subs.empty()) {
        return PropEvalStatus::kPass;
      }
      return PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kSEventually:
    case ir::SvaPropNode::Kind::kEventually: {
      std::vector<std::unique_ptr<SvaPropRuntimeState>> kept;
      for (auto& sub : p.subs) {
        const PropEvalStatus cs = StepProp(impl, design, st, a, *sub, now);
        if (cs == PropEvalStatus::kPass || cs == PropEvalStatus::kVacuousPass) {
          return PropEvalStatus::kPass;
        }
        if (cs == PropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      const uint32_t rmin = n->has_range ? n->range_min : 0u;
      const uint32_t rmax = n->has_range ? n->range_max : ir::kIrSvaUnbounded;
      if (p.offset >= rmin && (rmax == ir::kIrSvaUnbounded || p.offset <= rmax)) {
        auto sub = MakePropState<ImplT>(n->lhs.get(), p.locals);
        const PropEvalStatus cs = StepProp(impl, design, st, a, *sub, now);
        if (cs == PropEvalStatus::kPass || cs == PropEvalStatus::kVacuousPass) {
          return PropEvalStatus::kPass;
        }
        if (cs == PropEvalStatus::kPending) {
          kept.push_back(std::move(sub));
        }
      }
      p.subs = std::move(kept);
      ++p.offset;
      if (rmax != ir::kIrSvaUnbounded && p.offset > rmax && p.subs.empty()) {
        return PropEvalStatus::kFail;
      }
      return PropEvalStatus::kPending;
    }

    case ir::SvaPropNode::Kind::kUntil:
    case ir::SvaPropNode::Kind::kSUntil:
    case ir::SvaPropNode::Kind::kUntilWith:
    case ir::SvaPropNode::Kind::kSUntilWith: {
      const bool is_with = (n->kind == ir::SvaPropNode::Kind::kUntilWith ||
                            n->kind == ir::SvaPropNode::Kind::kSUntilWith);
      std::vector<std::unique_ptr<SvaPropRuntimeState>> next_lhs;
      for (auto& ls : p.until_lhs_subs) {
        const PropEvalStatus r = StepProp(impl, design, st, a, *ls, now);
        if (r == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
        if (r == PropEvalStatus::kPending) {
          next_lhs.push_back(std::move(ls));
        }
      }
      p.until_lhs_subs = std::move(next_lhs);

      bool rhs_passed = false;
      std::vector<std::unique_ptr<SvaPropRuntimeState>> next_rhs;
      for (auto& rs : p.until_rhs_subs) {
        const PropEvalStatus r = StepProp(impl, design, st, a, *rs, now);
        if (r == PropEvalStatus::kPass || r == PropEvalStatus::kVacuousPass) {
          rhs_passed = true;
        } else if (r == PropEvalStatus::kPending) {
          next_rhs.push_back(std::move(rs));
        }
      }

      auto rhs_now = MakePropState<ImplT>(n->rhs.get(), p.locals);
      const PropEvalStatus rnow = StepProp(impl, design, st, a, *rhs_now, now);
      if (rnow == PropEvalStatus::kPass || rnow == PropEvalStatus::kVacuousPass) {
        rhs_passed = true;
      } else if (rnow == PropEvalStatus::kPending) {
        next_rhs.push_back(std::move(rhs_now));
      }
      p.until_rhs_subs = std::move(next_rhs);

      if (!is_with && rhs_passed) {
        return PropEvalStatus::kPass;
      }

      auto lhs_now = MakePropState<ImplT>(n->lhs.get(), p.locals);
      const PropEvalStatus lnow = StepProp(impl, design, st, a, *lhs_now, now);
      if (lnow == PropEvalStatus::kFail) {
        return PropEvalStatus::kFail;
      }
      if (lnow == PropEvalStatus::kPending) {
        p.until_lhs_subs.push_back(std::move(lhs_now));
      }
      if (is_with && rhs_passed) {
        return PropEvalStatus::kPass;
      }
      return PropEvalStatus::kPending;
    }
  }
  return PropEvalStatus::kPending;
}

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

PropEvalStatus FinalizePropEndOfSim(const SvaPropRuntimeState& p) noexcept {
  const ir::SvaPropNode* n = p.node;
  if (n == nullptr) {
    return PropEvalStatus::kPending;
  }
  switch (n->kind) {
    case ir::SvaPropNode::Kind::kSEventually:
    case ir::SvaPropNode::Kind::kSUntil:
    case ir::SvaPropNode::Kind::kSUntilWith:
      return PropEvalStatus::kFail;
    case ir::SvaPropNode::Kind::kSequence:
      return n->is_strong ? PropEvalStatus::kFail : PropEvalStatus::kPending;
    case ir::SvaPropNode::Kind::kOverlapImpl:
    case ir::SvaPropNode::Kind::kNonOverlapImpl: {
      for (const auto& sub : p.subs) {
        if (FinalizePropEndOfSim(*sub) == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
      }
      if (!p.pending_next_conseq.empty() && IsPropNodeStrongUnresolved(n->rhs.get())) {
        return PropEvalStatus::kFail;
      }
      return PropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kAcceptOn:
    case ir::SvaPropNode::Kind::kRejectOn:
    case ir::SvaPropNode::Kind::kSyncAcceptOn:
    case ir::SvaPropNode::Kind::kSyncRejectOn:
    case ir::SvaPropNode::Kind::kIfElse:
      return p.sub_l != nullptr ? FinalizePropEndOfSim(*p.sub_l) : PropEvalStatus::kPending;
    case ir::SvaPropNode::Kind::kAlways: {
      if (n->is_strong) {
        return PropEvalStatus::kFail;
      }
      for (const auto& sub : p.subs) {
        if (FinalizePropEndOfSim(*sub) == PropEvalStatus::kFail) {
          return PropEvalStatus::kFail;
        }
      }
      return PropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kAnd: {
      if ((p.sub_l != nullptr && FinalizePropEndOfSim(*p.sub_l) == PropEvalStatus::kFail) ||
          (p.sub_r != nullptr && FinalizePropEndOfSim(*p.sub_r) == PropEvalStatus::kFail)) {
        return PropEvalStatus::kFail;
      }
      return PropEvalStatus::kPending;
    }
    case ir::SvaPropNode::Kind::kOr: {
      const bool l_fail =
          (p.sub_l == nullptr) || (FinalizePropEndOfSim(*p.sub_l) == PropEvalStatus::kFail);
      const bool r_fail =
          (p.sub_r == nullptr) || (FinalizePropEndOfSim(*p.sub_r) == PropEvalStatus::kFail);
      return (l_fail && r_fail) ? PropEvalStatus::kFail : PropEvalStatus::kPending;
    }
    default:
      return PropEvalStatus::kPending;
  }
}

struct QueuedSvaAction {
  const ir::IrStmt* stmt = nullptr;
  std::vector<Logic4> locals;
};

}  // namespace

void Kernel::Impl::CheckAsyncSvaAbortsForSignal(const ir::SimDesign& design, StateBuffer& state,
                                                SignalId sig, uint64_t now) {
  if (!sig.IsValid() || sig.Index() >= sva_by_async_abort.size()) {
    return;
  }
  const auto& aids = sva_by_async_abort[sig.Index()];
  if (aids.empty()) {
    return;
  }
  const std::vector<Logic4> empty_locs;

  for (uint32_t aid : aids) {
    if (aid >= design.assertions.size() || aid >= sva_monitors.size()) {
      continue;
    }
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    SvaMonitorState& mon = sva_monitors[aid];
    if (mon.prop_attempts.empty()) {
      continue;
    }
    const char* kstr = AssertKindStr(a.kind);
    const std::deque<StateBuffer>* prev_hist = active_sva_history_;
    active_sva_history_ = &mon.history;

    if (a.disable_iff != nullptr &&
        EvalExpr(design, state, *a.disable_iff, empty_locs, now, 0).logic.IsTrue()) {
      mon.prop_attempts.clear();
      RecordAssertionEvent(AssertionEvent{
          .time = now,
          .cycle = mon.cycle,
          .label = a.label,
          .kind = kstr,
          .outcome = AssertionOutcome::kDisabled,
          .is_concurrent = true,
          .loc = a.loc,
          .message = "asynchronously disabled via disable iff",
      });
      active_sva_history_ = prev_hist;
      continue;
    }

    std::vector<SvaPropAttempt> attempts = std::move(mon.prop_attempts);
    mon.prop_attempts.clear();
    std::vector<SvaPropAttempt> surviving;
    std::vector<QueuedSvaAction> queued_actions;
    for (SvaPropAttempt& att : attempts) {
      if (att.root == nullptr) {
        continue;
      }
      const PropEvalStatus st_res = CheckPropAsyncAbort(*this, design, state, *att.root, now);
      if (st_res == PropEvalStatus::kPass) {
        if (a.kind == ir::AssertKind::kCover) {
          ++assertions_covered;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kCover,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("covered via accept_on (started cycle {})", att.start_cycle),
          });
        } else {
          ++assertions_passed;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kPass,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("accepted via accept_on (started cycle {})", att.start_cycle),
          });
        }
        if (a.pass_stmt != nullptr) {
          queued_actions.push_back(
              QueuedSvaAction{.stmt = a.pass_stmt.get(), .locals = att.root->locals});
        }
      } else if (st_res == PropEvalStatus::kFail) {
        if (a.kind != ir::AssertKind::kCover) {
          ++assertions_failed;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kFail,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("assertion '{}' rejected via reject_on at t={} (started "
                                     "cycle {})",
                                     a.label, now, att.start_cycle),
          });
          if (a.fail_stmt != nullptr) {
            queued_actions.push_back(
                QueuedSvaAction{.stmt = a.fail_stmt.get(), .locals = att.root->locals});
          }
        }
      } else if (st_res == PropEvalStatus::kVacuousPass) {
        if (a.kind != ir::AssertKind::kCover) {
          ++assertions_vacuous;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kVacuous,
              .is_concurrent = true,
              .loc = a.loc,
              .message = "vacuous pass",
          });
        }
      } else {
        surviving.push_back(std::move(att));
      }
    }
    mon.prop_attempts = std::move(surviving);
    active_sva_history_ = prev_hist;
    for (const QueuedSvaAction& act : queued_actions) {
      ExecSvaActionStmt(design, state, act.stmt, now, &act.locals);
    }
  }
}

void Kernel::Impl::EvaluatePendingSvaTicksFull(const ir::SimDesign& design, StateBuffer& state,
                                               uint64_t now) {
  if (pending_sva_ticks.empty()) {
    return;
  }
  std::vector<uint32_t> ticks = std::move(pending_sva_ticks);
  pending_sva_ticks.clear();
  const std::vector<Logic4> empty_locs;

  for (uint32_t aid : ticks) {
    if (aid >= design.assertions.size() || aid >= sva_monitors.size()) {
      continue;
    }
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    SvaMonitorState& mon = sva_monitors[aid];
    ++mon.cycle;

    const std::deque<StateBuffer>* prev_hist = active_sva_history_;
    active_sva_history_ = &mon.history;
    const char* kstr = AssertKindStr(a.kind);

    bool disabled = false;
    if (a.disable_iff != nullptr) {
      disabled =
          EvalExpr(design, preponed_state, *a.disable_iff, empty_locs, now, 0).logic.IsTrue() ||
          EvalExpr(design, state, *a.disable_iff, empty_locs, now, 0).logic.IsTrue();
    }
    if (disabled) {
      if (!mon.prop_attempts.empty()) {
        mon.prop_attempts.clear();
        RecordAssertionEvent(AssertionEvent{
            .time = now,
            .cycle = mon.cycle,
            .label = a.label,
            .kind = kstr,
            .outcome = AssertionOutcome::kDisabled,
            .is_concurrent = true,
            .loc = a.loc,
            .message = "disabled via disable iff",
        });
      }
      mon.history.push_back(preponed_state);
      if (mon.history.size() > kMaxSvaHistory) {
        mon.history.pop_front();
      }
      active_sva_history_ = prev_hist;
      continue;
    }

    if (a.event_sequence != nullptr || a.root_prop != nullptr) {
      std::vector<Logic4> init_locs;
      init_locs.reserve(a.local_vars.size());
      for (const ir::LocalSlotMeta& lm : a.local_vars) {
        init_locs.push_back(lm.init_val);
      }
      if (a.event_sequence != nullptr) {
        // §9.4.2.4. Start on every sampled edge, including before a waiter
        // arrives. Range delays can produce more endpoints after a match.
        mon.event_attempts.push_back(MakeSvaSeqState(a.event_sequence.get(), std::move(init_locs)));
        bool matched = false;
        std::erase_if(mon.event_attempts, [&](const auto& attempt) {
          const auto step = StepSvaSeq(design, preponed_state, a, *attempt, now);
          matched |= !step.matches.empty();
          return !step.alive;
        });
        if (matched) {
          mon.last_event_match_time = now;
          for (ProcessId pid : mon.event_waiters) {
            if (pid.Index() < procs.size() && !procs[pid.Index()].finished &&
                !procs[pid.Index()].killed && procs[pid.Index()].waiting_event) {
              procs[pid.Index()].waiting_event = false;
              if (procs[pid.Index()].suspended) {
                procs[pid.Index()].resume_pending = true;
              } else {
                EnqueueActive(pid);
              }
            }
          }
          mon.event_waiters.clear();
        }
        mon.history.push_back(preponed_state);
        if (mon.history.size() > kMaxSvaHistory) {
          mon.history.pop_front();
        }
        active_sva_history_ = prev_hist;
        continue;
      }
      auto raw_state = MakePropState<Kernel::Impl>(a.root_prop.get(), std::move(init_locs));
      SvaPropAttempt fresh;
      fresh.start_cycle = mon.cycle;
      fresh.start_time = now;
      fresh.root = SvaPropRuntimePtr(raw_state.release());
      mon.prop_attempts.push_back(std::move(fresh));
    }

    std::vector<SvaPropAttempt> attempts = std::move(mon.prop_attempts);
    mon.prop_attempts.clear();
    std::vector<SvaPropAttempt> surviving;
    std::vector<QueuedSvaAction> queued_actions;
    for (SvaPropAttempt& att : attempts) {
      if (att.root == nullptr) {
        continue;
      }
      const PropEvalStatus status = StepProp(*this, design, preponed_state, a, *att.root, now);
      if (status == PropEvalStatus::kPass) {
        if (a.kind == ir::AssertKind::kCover) {
          ++assertions_covered;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kCover,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("covered (started cycle {})", att.start_cycle),
          });
        } else {
          ++assertions_passed;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kPass,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("passed (started cycle {})", att.start_cycle),
          });
        }
        if (a.pass_stmt != nullptr) {
          queued_actions.push_back(
              QueuedSvaAction{.stmt = a.pass_stmt.get(), .locals = att.root->locals});
        }
      } else if (status == PropEvalStatus::kVacuousPass) {
        if (a.kind != ir::AssertKind::kCover) {
          ++assertions_vacuous;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kVacuous,
              .is_concurrent = true,
              .loc = a.loc,
              .message = "vacuous pass (antecedent false)",
          });
        }
      } else if (status == PropEvalStatus::kFail) {
        if (a.kind != ir::AssertKind::kCover) {
          ++assertions_failed;
          RecordAssertionEvent(AssertionEvent{
              .time = now,
              .cycle = mon.cycle,
              .label = a.label,
              .kind = kstr,
              .outcome = AssertionOutcome::kFail,
              .is_concurrent = true,
              .loc = a.loc,
              .message = fmt::format("assertion '{}' failed at t={} cycle={} (started cycle {})",
                                     a.label, now, mon.cycle, att.start_cycle),
          });
          if (a.fail_stmt != nullptr) {
            queued_actions.push_back(
                QueuedSvaAction{.stmt = a.fail_stmt.get(), .locals = att.root->locals});
          }
        }
      } else {
        surviving.push_back(std::move(att));
      }
    }
    mon.prop_attempts = std::move(surviving);

    mon.history.push_back(preponed_state);
    if (mon.history.size() > kMaxSvaHistory) {
      mon.history.pop_front();
    }
    active_sva_history_ = prev_hist;
    for (const QueuedSvaAction& act : queued_actions) {
      ExecSvaActionStmt(design, state, act.stmt, now, &act.locals);
    }
  }
}

void Kernel::Impl::FinalizePendingSvaAtEndOfSim(const ir::SimDesign& design, StateBuffer& state,
                                                uint64_t now) {
  for (size_t aid = 0; aid < design.assertions.size() && aid < sva_monitors.size(); ++aid) {
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    if (a.kind == ir::AssertKind::kCover) {
      continue;
    }
    SvaMonitorState& mon = sva_monitors[aid];
    const char* kstr = AssertKindStr(a.kind);
    std::vector<SvaPropAttempt> attempts = std::move(mon.prop_attempts);
    mon.prop_attempts.clear();
    std::vector<QueuedSvaAction> queued_actions;
    for (const SvaPropAttempt& att : attempts) {
      if (att.root == nullptr) {
        continue;
      }
      if (FinalizePropEndOfSim(*att.root) == PropEvalStatus::kFail) {
        ++assertions_failed;
        RecordAssertionEvent(AssertionEvent{
            .time = now,
            .cycle = mon.cycle,
            .label = a.label,
            .kind = kstr,
            .outcome = AssertionOutcome::kFail,
            .is_concurrent = true,
            .loc = a.loc,
            .message = fmt::format("strong assertion '{}' unresolved at end of simulation "
                                   "(started cycle {})",
                                   a.label, att.start_cycle),
        });
        if (a.fail_stmt != nullptr) {
          queued_actions.push_back(
              QueuedSvaAction{.stmt = a.fail_stmt.get(), .locals = att.root->locals});
        }
      }
    }
    for (const QueuedSvaAction& act : queued_actions) {
      ExecSvaActionStmt(design, state, act.stmt, now, &act.locals);
    }
  }
}

}  // namespace svpp::sim
