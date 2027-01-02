// =============================================================================
// kernel_fast_loop.hpp — Synchronous Fast Path for Non-Suspending `for` Loops
// =============================================================================

/// @file kernel_fast_loop.hpp
/// @brief Conservative static eligibility check and tight synchronous loop
///        executor for non-suspending procedural `for` loops, avoiding
///        per-iteration `ExecFrame` push/pop churn while preserving exact
///        IEEE 1800-2023 semantics, loop budgets, coverage, X-prop, and hooks.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::sim::detail {

/// Conservative recursive predicate checking whether @p stmt can execute
/// completely synchronously without suspending, pushing task frames,
/// registering named blocks, or hitting `$stop`/`$exit`.
[[nodiscard]] inline bool IsSyncNonSuspendingStmt(const ir::IrStmt* stmt,
                                                  uint32_t depth = 0u) noexcept {
  if (stmt == nullptr) {
    return true;
  }
  if (depth >= 32u) {
    return false;
  }
  return std::visit(
      [depth](const auto& node) noexcept -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt> || std::is_same_v<T, ir::BreakIrStmt> ||
                      std::is_same_v<T, ir::ContinueIrStmt> ||
                      std::is_same_v<T, ir::ReturnIrStmt> ||
                      std::is_same_v<T, ir::DisplayIrStmt> ||
                      std::is_same_v<T, ir::ForceReleaseIrStmt> ||
                      std::is_same_v<T, ir::AssertControlIrStmt> ||
                      std::is_same_v<T, std::unique_ptr<ir::CastIrStmt>> ||
                      std::is_same_v<T, ir::FileIoIrStmt> ||
                      std::is_same_v<T, ir::TriggerEventIrStmt> ||
                      std::is_same_v<T, ir::RandomizeIrStmt> ||
                      std::is_same_v<T, ir::CrvModeIrStmt> ||
                      std::is_same_v<T, ir::CovDbIrStmt> ||
                      std::is_same_v<T, ir::ArrayMethodIrStmt> ||
                      std::is_same_v<T, ir::TimeSysTaskIrStmt> ||
                      std::is_same_v<T, ir::DumpControlIrStmt> ||
                      std::is_same_v<T, ir::HdlXmrOpIrStmt> ||
                      std::is_same_v<T, ir::ReadMemIrStmt>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
          return !node.is_exit && !node.is_stop;
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          return !node.HasIntraTiming();
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          if (!node.label.empty()) {
            return false;
          }
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (!IsSyncNonSuspendingStmt(s.get(), depth + 1u)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          return IsSyncNonSuspendingStmt(node.then_branch.get(), depth + 1u) &&
                 IsSyncNonSuspendingStmt(node.else_branch.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& item : node.items) {
            if (!IsSyncNonSuspendingStmt(item.body.get(), depth + 1u)) {
              return false;
            }
          }
          return true;
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& is : node.init) {
            if (!IsSyncNonSuspendingStmt(is.get(), depth + 1u)) {
              return false;
            }
          }
          for (const ir::IrStmtPtr& ss : node.step) {
            if (!IsSyncNonSuspendingStmt(ss.get(), depth + 1u)) {
              return false;
            }
          }
          return IsSyncNonSuspendingStmt(node.body.get(), depth + 1u);
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt>) {
          return IsSyncNonSuspendingStmt(node.body.get(), depth + 1u);
        } else {
          // Conservatively keep timing controls, waits, task/method calls,
          // forks, disables, assertions, and forever loops on the frame machine.
          return false;
        }
      },
      stmt->node);
}

enum class FastLoopFlow : uint8_t {
  kNormal = 0,
  kBreak = 1,
  kContinue = 2,
  kReturn = 3,
  kStop = 4,
};

struct FastLoopCtx {
  const ir::SimDesign& design;
  StateBuffer& state;
  ProcessId pid;
  uint64_t now;
  const std::filesystem::path& work_dir;
  uint64_t& activation_loop_iters;
  bool cov_enabled = false;
  ScopeId line_cov_scope = ScopeId::Invalid();
  const ir::IrStmt* pending_return_stmt = nullptr;
  Status status = OkStatus();
};

template <typename ImplT>
[[nodiscard]] bool FastLoopShouldStop(const ImplT& self, ProcessId pid) noexcept {
  if (self.ShouldHaltExecution() || self.pending_stop.has_value()) {
    return true;
  }
  const auto& pr = self.procs[pid.Index()];
  return pr.IsTerminal() || pr.IsBlocked() || pr.suspended;
}

template <typename ImplT>
FastLoopFlow ExecFastProcStmt(ImplT& self, FastLoopCtx& ctx, const ir::IrStmt* cur_stmt) {
  if (cur_stmt == nullptr) {
    return FastLoopFlow::kNormal;
  }
  if (FastLoopShouldStop(self, ctx.pid)) {
    return FastLoopFlow::kStop;
  }
  return std::visit(
      [&](const auto& node) -> FastLoopFlow {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return FastLoopFlow::kNormal;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          if (!node.auto_local_slots.empty()) {
            self.DetachAutoLocalSlots(ctx.design, ctx.pid, node.auto_local_slots);
          }
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s == nullptr) {
              continue;
            }
            const FastLoopFlow sf = ExecFastProcStmt(self, ctx, s.get());
            if (sf != FastLoopFlow::kNormal) {
              return sf;
            }
          }
          return FastLoopFlow::kNormal;
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordLineHit(ctx.line_cov_scope, cur_stmt->loc);
          }
          if (!node.non_blocking && !node.is_deposit &&
              !std::holds_alternative<ir::StreamIrExpr>(node.rhs->node)) {
            if (const auto* lv = std::get_if<ir::LocalLval>(&node.lhs.target);
                lv != nullptr && !lv->slice.has_value() &&
                node.lhs.hvl_kind == ir::HvlKind::kNone && !node.lhs.is_real) {
              const bool is_ref_slot =
                  (self.active_ref_bindings_ != nullptr &&
                   lv->slot < self.active_ref_bindings_->size() &&
                   (*self.active_ref_bindings_)[lv->slot].has_value());
              const ir::LocalSlotMeta* lm =
                  (self.current_local_metas_ != nullptr &&
                   lv->slot < self.current_local_metas_->size())
                      ? &(*self.current_local_metas_)[lv->slot]
                      : nullptr;
              if (!is_ref_slot &&
                  (lm == nullptr || (lm->hvl_kind == ir::HvlKind::kNone && !lm->is_real &&
                                     lm->embedded_handle_kinds.empty()))) {
                auto rhs = self.EvalExpr(ctx.design, ctx.state, *node.rhs,
                                         self.procs[ctx.pid.Index()].locals, ctx.now, 0,
                                         node.lhs.width);
                if (rhs.is_real) [[unlikely]] {
                  self.CoerceAssignRhs(ctx.design, node.lhs, rhs);
                }
                self.WriteLocalLval(*lv, std::move(rhs.logic), self.procs[ctx.pid.Index()].locals,
                                    ctx.design, ctx.state, ctx.now, 0);
                return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop
                                                         : FastLoopFlow::kNormal;
              }
            }
          }
          bool dummy_susp = false;
          self.ExecAssignStmt(ctx.design, ctx.state, ctx.pid, cur_stmt, node, ctx.now, dummy_susp);
          return (dummy_susp || FastLoopShouldStop(self, ctx.pid)) ? FastLoopFlow::kStop
                                                                   : FastLoopFlow::kNormal;
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordLineHit(ctx.line_cov_scope, cur_stmt->loc);
          }
          self.CheckIfQualifierViolations(ctx.design, ctx.state, cur_stmt, node,
                                          self.procs[ctx.pid.Index()].locals, ctx.now);
          const auto c = self.EvalExpr(ctx.design, ctx.state, *node.cond,
                                       self.procs[ctx.pid.Index()].locals, ctx.now, 0);
          if (self.runtime_error.has_value()) {
            return FastLoopFlow::kStop;
          }
          if (!c.logic.IsTrue() && !c.logic.IsKnown() &&
              self.TryExecXPropIf(ctx.design, ctx.state, ctx.pid, cur_stmt, node, c.logic,
                                  self.procs[ctx.pid.Index()].locals, ctx.now)) {
            return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop : FastLoopFlow::kNormal;
          }
          const bool taken = c.logic.IsTrue();
          if (self.WantsBranchDecisions()) {
            self.Hook()->OnBranchDecision(BranchDecision{
                .time = ctx.now,
                .delta = self.current_delta,
                .process = ctx.pid,
                .loc = cur_stmt->loc,
                .kind = "if",
                .condition = node.cond_text,
                .evaluated = c.logic.FormatCompactSv(),
                .taken = taken,
                .arm_index = taken ? 0 : (node.else_branch != nullptr ? 1 : -1),
            });
          }
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordBranchHit(self.ActiveCovScope(ctx.design),
                                            cur_stmt, taken ? 0u : 1u);
            if (c.logic.IsKnown() || taken) {
              self.RecordConditionDecision(ctx.design, ctx.state, node.cond.get(), taken,
                                           self.procs[ctx.pid.Index()].locals, ctx.now, 0);
            }
          }
          if (taken) {
            return ExecFastProcStmt(self, ctx, node.then_branch.get());
          }
          if (node.else_branch != nullptr) {
            return ExecFastProcStmt(self, ctx, node.else_branch.get());
          }
          return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop : FastLoopFlow::kNormal;
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordLineHit(ctx.line_cov_scope, cur_stmt->loc);
          }
          self.CheckCaseQualifierViolations(ctx.design, ctx.state, cur_stmt, node,
                                            self.procs[ctx.pid.Index()].locals, ctx.now);
          if (self.TryExecXPropCase(ctx.design, ctx.state, ctx.pid, cur_stmt, node,
                                    self.procs[ctx.pid.Index()].locals, ctx.now)) {
            return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop : FastLoopFlow::kNormal;
          }
          const auto cs = self.EvalCaseSelect(ctx.design, ctx.state, node,
                                              self.procs[ctx.pid.Index()].locals, ctx.now, 0);
          if (self.runtime_error.has_value()) {
            return FastLoopFlow::kStop;
          }
          if (ctx.cov_enabled && cs.matched_item_idx >= 0) {
            self.CodeCov()->RecordBranchHit(
                self.ActiveCovScope(ctx.design), cur_stmt,
                static_cast<uint32_t>(cs.matched_item_idx));
          }
          if (self.WantsBranchDecisions()) {
            const char* ckind = "case";
            if (node.kind == ir::IrCaseKind::kCasex) {
              ckind = "casex";
            } else if (node.kind == ir::IrCaseKind::kCasez) {
              ckind = "casez";
            } else if (node.kind == ir::IrCaseKind::kCaseInside) {
              ckind = "case_inside";
            }
            self.Hook()->OnBranchDecision(BranchDecision{
                .time = ctx.now,
                .delta = self.current_delta,
                .process = ctx.pid,
                .loc = cur_stmt->loc,
                .kind = ckind,
                .condition = node.selector_text,
                .evaluated = cs.selector_val.logic.FormatCompactSv(),
                .taken = cs.chosen_body != nullptr,
                .arm_index = cs.matched_arm,
            });
          }
          if (cs.chosen_body != nullptr) {
            return ExecFastProcStmt(self, ctx, cs.chosen_body);
          }
          return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop : FastLoopFlow::kNormal;
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordLineHit(ctx.line_cov_scope, cur_stmt->loc);
          }
          for (const ir::IrStmtPtr& is : node.init) {
            if (is == nullptr) {
              continue;
            }
            const FastLoopFlow inf = ExecFastProcStmt(self, ctx, is.get());
            if (inf != FastLoopFlow::kNormal) {
              return inf;
            }
          }
          while (!FastLoopShouldStop(self, ctx.pid)) {
            self.MaybeRunAutoGc();
            if (node.cond != nullptr) {
              const auto c = self.EvalExpr(ctx.design, ctx.state, *node.cond,
                                           self.procs[ctx.pid.Index()].locals, ctx.now, 0);
              if (self.runtime_error.has_value()) {
                return FastLoopFlow::kStop;
              }
              const bool ftrue = c.logic.IsTrue();
              if (ctx.cov_enabled) {
                self.CodeCov()->RecordBranchHit(self.ActiveCovScope(ctx.design),
                                                cur_stmt, ftrue ? 0u : 1u);
                if (c.logic.IsKnown() || ftrue) {
                  self.RecordConditionDecision(ctx.design, ctx.state, node.cond.get(), ftrue,
                                               self.procs[ctx.pid.Index()].locals, ctx.now, 0);
                }
              }
              if (!ftrue) {
                if (!c.logic.IsKnown()) {
                  (void)self.TryExecXPropLoop(ctx.design, ctx.state, ctx.pid, node.body.get(),
                                              &node.step, cur_stmt->loc, "for", "", c.logic,
                                              self.procs[ctx.pid.Index()].locals, ctx.now);
                }
                break;
              }
            } else if (ctx.cov_enabled) {
              self.CodeCov()->RecordBranchHit(self.ActiveCovScope(ctx.design),
                                              cur_stmt, 0u);
            }
            if (!self.CheckLoopBudget(ctx.activation_loop_iters, cur_stmt->loc)) {
              return FastLoopFlow::kStop;
            }
            if (node.body != nullptr) {
              const FastLoopFlow bf = ExecFastProcStmt(self, ctx, node.body.get());
              if (bf == FastLoopFlow::kBreak) {
                break;
              }
              if (bf == FastLoopFlow::kReturn || bf == FastLoopFlow::kStop) {
                return bf;
              }
            }
            for (const ir::IrStmtPtr& ss : node.step) {
              if (ss == nullptr) {
                continue;
              }
              const FastLoopFlow sf = ExecFastProcStmt(self, ctx, ss.get());
              if (sf == FastLoopFlow::kBreak) {
                return FastLoopFlow::kNormal;
              }
              if (sf == FastLoopFlow::kReturn || sf == FastLoopFlow::kStop) {
                return sf;
              }
            }
          }
          return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop : FastLoopFlow::kNormal;
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordLineHit(ctx.line_cov_scope, cur_stmt->loc);
          }
          bool first_iter = true;
          while (!FastLoopShouldStop(self, ctx.pid)) {
            self.MaybeRunAutoGc();
            if (first_iter && node.is_do_while) {
              first_iter = false;
              if (!self.CheckLoopBudget(ctx.activation_loop_iters, cur_stmt->loc)) {
                return FastLoopFlow::kStop;
              }
              if (ctx.cov_enabled) {
                self.CodeCov()->RecordBranchHit(self.ActiveCovScope(ctx.design),
                                                cur_stmt, 0u);
              }
            } else {
              first_iter = false;
              const auto c = self.EvalExpr(ctx.design, ctx.state, *node.cond,
                                           self.procs[ctx.pid.Index()].locals, ctx.now, 0);
              if (self.runtime_error.has_value()) {
                return FastLoopFlow::kStop;
              }
              const bool wtrue = c.logic.IsTrue();
              if (ctx.cov_enabled) {
                self.CodeCov()->RecordBranchHit(self.ActiveCovScope(ctx.design),
                                                cur_stmt, wtrue ? 0u : 1u);
                if (c.logic.IsKnown() || wtrue) {
                  self.RecordConditionDecision(ctx.design, ctx.state, node.cond.get(), wtrue,
                                               self.procs[ctx.pid.Index()].locals, ctx.now, 0);
                }
              }
              if (!wtrue) {
                if (!c.logic.IsKnown()) {
                  (void)self.TryExecXPropLoop(ctx.design, ctx.state, ctx.pid, node.body.get(),
                                              nullptr, cur_stmt->loc, "while", "", c.logic,
                                              self.procs[ctx.pid.Index()].locals, ctx.now);
                }
                break;
              }
              if (!self.CheckLoopBudget(ctx.activation_loop_iters, cur_stmt->loc)) {
                return FastLoopFlow::kStop;
              }
            }
            if (node.body != nullptr) {
              const FastLoopFlow bf = ExecFastProcStmt(self, ctx, node.body.get());
              if (bf == FastLoopFlow::kBreak) {
                break;
              }
              if (bf == FastLoopFlow::kReturn || bf == FastLoopFlow::kStop) {
                return bf;
              }
            }
          }
          return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop : FastLoopFlow::kNormal;
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordLineHit(ctx.line_cov_scope, cur_stmt->loc);
          }
          const auto cnt = self.EvalExpr(ctx.design, ctx.state, *node.count,
                                         self.procs[ctx.pid.Index()].locals, ctx.now, 0);
          if (self.runtime_error.has_value()) {
            return FastLoopFlow::kStop;
          }
          if (!cnt.logic.IsKnown() &&
              self.TryExecXPropLoop(ctx.design, ctx.state, ctx.pid, node.body.get(), nullptr,
                                    cur_stmt->loc, "repeat", "", cnt.logic,
                                    self.procs[ctx.pid.Index()].locals, ctx.now)) {
            return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop : FastLoopFlow::kNormal;
          }
          const auto n =
              static_cast<int64_t>(cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
          if (n > 0) {
            if (ctx.cov_enabled) {
              self.CodeCov()->RecordBranchHit(self.ActiveCovScope(ctx.design),
                                              cur_stmt, 0u);
            }
            bool broke = false;
            for (int64_t i = 0; i < n && !FastLoopShouldStop(self, ctx.pid); ++i) {
              self.MaybeRunAutoGc();
              if (!self.CheckLoopBudget(ctx.activation_loop_iters, cur_stmt->loc)) {
                return FastLoopFlow::kStop;
              }
              if (node.body != nullptr) {
                const FastLoopFlow bf = ExecFastProcStmt(self, ctx, node.body.get());
                if (bf == FastLoopFlow::kBreak) {
                  broke = true;
                  break;
                }
                if (bf == FastLoopFlow::kReturn || bf == FastLoopFlow::kStop) {
                  return bf;
                }
              }
            }
            if (!broke && !FastLoopShouldStop(self, ctx.pid) && ctx.cov_enabled) {
              self.CodeCov()->RecordBranchHit(self.ActiveCovScope(ctx.design),
                                              cur_stmt, 1u);
            }
          } else if (ctx.cov_enabled) {
            self.CodeCov()->RecordBranchHit(self.ActiveCovScope(ctx.design),
                                            cur_stmt, 1u);
          }
          return FastLoopShouldStop(self, ctx.pid) ? FastLoopFlow::kStop : FastLoopFlow::kNormal;
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordLineHit(ctx.line_cov_scope, cur_stmt->loc);
          }
          return FastLoopFlow::kBreak;
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          if (ctx.cov_enabled) {
            self.CodeCov()->RecordLineHit(ctx.line_cov_scope, cur_stmt->loc);
          }
          return FastLoopFlow::kContinue;
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          ctx.pending_return_stmt = cur_stmt;
          return FastLoopFlow::kReturn;
        } else {
          bool dummy_susp = false;
          ctx.status = self.StepProceduralStmt(ctx.design, ctx.state, ctx.pid, cur_stmt, ctx.now,
                                               ctx.work_dir, dummy_susp);
          if (!ctx.status.has_value() || dummy_susp || FastLoopShouldStop(self, ctx.pid)) {
            return FastLoopFlow::kStop;
          }
          return FastLoopFlow::kNormal;
        }
      },
      cur_stmt->node);
}

template <typename ImplT>
Status RunFastProceduralForLoop(ImplT& self, const ir::SimDesign& design, StateBuffer& state,
                                ProcessId pid, const ir::IrStmt* for_stmt, uint64_t now,
                                const std::filesystem::path& work_dir,
                                uint64_t& activation_loop_iters,
                                const ir::IrStmt*& out_pending_return_stmt) {
  const bool cov_enabled = (self.CodeCov() != nullptr);
  ScopeId line_scope = ScopeId::Invalid();
  if (cov_enabled) {
    ProcessId owner_pid = pid;
    for (uint32_t hop = 0u; hop < 64u && owner_pid.Index() >= design.processes.size() &&
                            owner_pid.Index() < self.procs.size();
         ++hop) {
      const ProcessId par = self.procs[owner_pid.Index()].parent_proc;
      if (!par.IsValid() || par == owner_pid) {
        break;
      }
      owner_pid = par;
    }
    if (owner_pid.Index() < design.processes.size()) {
      line_scope = design.processes[owner_pid.Index()].scope;
    }
  }
  FastLoopCtx ctx{
      .design = design,
      .state = state,
      .pid = pid,
      .now = now,
      .work_dir = work_dir,
      .activation_loop_iters = activation_loop_iters,
      .cov_enabled = cov_enabled,
      .line_cov_scope = line_scope,
  };
  (void)ExecFastProcStmt(self, ctx, for_stmt);
  out_pending_return_stmt = ctx.pending_return_stmt;
  return std::move(ctx.status);
}

}  // namespace svpp::sim::detail
