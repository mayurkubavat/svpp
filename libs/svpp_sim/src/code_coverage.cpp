// =============================================================================
// code_coverage.cpp — Static IR Instrumentation & Lock-Free Runtime Counters
// =============================================================================

/// @file code_coverage.cpp
/// @brief Core `CodeCoverageCollector` attachment, static coverable-site
///        registration (Lines, Branches, 4-state Toggles), and lock-free
///        runtime hit recording hooks called by `sim::Kernel`.
///
/// Architecture & Concurrency Invariants:
///   - `Attach()` builds the complete immutable coverable universe once before
///     simulation starts, allocating atomic counters in a stable `std::deque`
///     (indices never invalidate after attachment).
///   - Runtime hooks (`RecordLineHit`, `RecordBranchHit`, `RecordSignalChange`,
///     `RecordInitialState`) perform only lock-free `memory_order_relaxed`
///     increments on pre-allocated counters, keeping parallel simulation
///     TSan-clean.
///   - FSM auto-detection lives in `code_coverage_fsm.cpp`, Condition/MC-DC
///     analysis in `code_coverage_mcdc.cpp`, report/rollup assembly in
///     `code_coverage_rollup.cpp`, and formatters in `code_coverage_report.cpp`.

#include "svpp/sim/code_coverage.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <string>

#include "code_coverage_internal.hpp"

namespace svpp::sim {

namespace {

// Formats a compact display label for a `case` arm from its constant patterns.
[[nodiscard]] std::string FormatCaseItemLabel(const ir::CaseIrItem& item, uint32_t idx) {
  if (item.is_default) {
    return "default";
  }
  std::string out;
  for (size_t i = 0; i < item.patterns.size(); ++i) {
    if (i > 0u) {
      out += ", ";
    }
    if (item.patterns[i] != nullptr) {
      if (const auto* c = std::get_if<ir::ConstExpr>(&item.patterns[i]->node); c != nullptr) {
        out += c->value.FormatCompactSv();
        continue;
      }
    }
    out += fmt::format("arm_{}", idx);
  }
  return out.empty() ? fmt::format("arm_{}", idx) : out;
}

}  // namespace

CodeCoverageCollector::CodeCoverageCollector(const ir::SimDesign& design,
                                             CodeCoverageOptions options) {
  Attach(design, options);
}

size_t CodeCoverageCollector::AllocCounter() {
  const size_t idx = counters_.size();
  counters_.emplace_back(0u);
  return idx;
}

std::string CodeCoverageCollector::ResolveFileName(uint32_t file_id) const {
  if (const auto it = file_paths_.find(file_id); it != file_paths_.end()) {
    return it->second;
  }
  return fmt::format("<file:{}>", file_id);
}

void CodeCoverageCollector::RegisterLineSite(ScopeId scope_id, SourceLoc loc,
                                             std::string_view scope_path,
                                             std::string_view module_name) {
  if (!loc.IsKnown()) {
    return;
  }
  const LineSiteKey skey{.scope_raw = scope_id.raw, .file_id = loc.file, .line = loc.line};
  if (line_by_scope_key_.contains(skey)) {
    return;
  }
  const size_t idx = lines_.size();
  const size_t cidx = AllocCounter();
  lines_.push_back(LineMeta{
      .file_id = loc.file,
      .line = loc.line,
      .scope = std::string(scope_path),
      .module_name = std::string(module_name),
      .counter_idx = cidx,
  });
  line_by_scope_key_.emplace(skey, idx);
  line_by_key_.try_emplace(detail::PackLineKey(loc.file, loc.line), idx);
}

void CodeCoverageCollector::RegisterExprBranches(const ir::SimDesign& design,
                                                 const ir::IrExpr& expr, ScopeId scope_id,
                                                 std::string_view scope_path,
                                                 std::string_view module_name,
                                                 std::span<const SignalId> sig_map) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          const CovSiteKey bkey{.scope_raw = scope_id.raw, .ptr = &expr};
          if (!branch_by_ptr_.contains(bkey)) {
            const size_t bidx = branches_.size();
            BranchMeta bm;
            bm.file_id = expr.loc.file;
            bm.line = expr.loc.line;
            bm.scope = std::string(scope_path);
            bm.module_name = std::string(module_name);
            bm.kind = "ternary";
            bm.condition = "?:";
            bm.arms.push_back(
                BranchArmMeta{.index = 0u, .label = "true", .counter_idx = AllocCounter()});
            bm.arms.push_back(
                BranchArmMeta{.index = 1u, .label = "false", .counter_idx = AllocCounter()});
            branches_.push_back(std::move(bm));
            branch_by_ptr_.emplace(bkey, bidx);
            branch_by_raw_ptr_.try_emplace(&expr, bidx);
          }
          if (node.cond != nullptr) {
            RegisterConditionSite(design, *node.cond, scope_id, scope_path, module_name, "ternary",
                                  "", sig_map);
            RegisterExprBranches(design, *node.cond, scope_id, scope_path, module_name, sig_map);
          }
          if (node.then_expr != nullptr) {
            RegisterExprBranches(design, *node.then_expr, scope_id, scope_path, module_name,
                                 sig_map);
          }
          if (node.else_expr != nullptr) {
            RegisterExprBranches(design, *node.else_expr, scope_id, scope_path, module_name,
                                 sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          if (node.rhs != nullptr) {
            RegisterExprBranches(design, *node.rhs, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.operand != nullptr) {
            RegisterExprBranches(design, *node.operand, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.lhs != nullptr) {
            RegisterExprBranches(design, *node.lhs, scope_id, scope_path, module_name, sig_map);
          }
          if (node.rhs != nullptr) {
            RegisterExprBranches(design, *node.rhs, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                             std::is_same_v<T, ir::ReplicateIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) {
            if (p != nullptr) {
              RegisterExprBranches(design, *p, scope_id, scope_path, module_name, sig_map);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          if (node.base != nullptr) {
            RegisterExprBranches(design, *node.base, scope_id, scope_path, module_name, sig_map);
          }
          if (node.lsb_expr != nullptr) {
            RegisterExprBranches(design, *node.lsb_expr, scope_id, scope_path, module_name,
                                 sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          if (node.operand != nullptr) {
            RegisterExprBranches(design, *node.operand, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr> ||
                             std::is_same_v<T, ir::SysFuncIrExpr>) {
          for (const ir::IrExprPtr& a : node.args) {
            if (a != nullptr) {
              RegisterExprBranches(design, *a, scope_id, scope_path, module_name, sig_map);
            }
          }
        }
      },
      expr.node);
}

void CodeCoverageCollector::RegisterStmtRecursive(const ir::SimDesign& design,
                                                  const ir::IrStmt& stmt, ScopeId scope_id,
                                                  std::string_view scope_path,
                                                  std::string_view module_name,
                                                  std::span<const SignalId> sig_map) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              RegisterStmtRecursive(design, *s, scope_id, scope_path, module_name, sig_map);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::CycleDelayIrStmt> ||
                             std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
          if (node.cond != nullptr) {
            RegisterExprBranches(design, *node.cond, scope_id, scope_path, module_name, sig_map);
          }
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.cond != nullptr) {
            RegisterConditionSite(design, *node.cond, scope_id, scope_path, module_name, "if",
                                  node.cond_text, sig_map);
            RegisterExprBranches(design, *node.cond, scope_id, scope_path, module_name, sig_map);
          }
          const CovSiteKey bkey{.scope_raw = scope_id.raw, .ptr = &stmt};
          if (!branch_by_ptr_.contains(bkey)) {
            const size_t bidx = branches_.size();
            BranchMeta bm;
            bm.file_id = stmt.loc.file;
            bm.line = stmt.loc.line;
            bm.scope = std::string(scope_path);
            bm.module_name = std::string(module_name);
            bm.kind = "if";
            bm.condition = node.cond_text;
            bm.arms.push_back(
                BranchArmMeta{.index = 0u, .label = "true", .counter_idx = AllocCounter()});
            bm.arms.push_back(
                BranchArmMeta{.index = 1u, .label = "false", .counter_idx = AllocCounter()});
            branches_.push_back(std::move(bm));
            branch_by_ptr_.emplace(bkey, bidx);
            branch_by_raw_ptr_.try_emplace(&stmt, bidx);
          }
          if (node.then_branch != nullptr) {
            RegisterStmtRecursive(design, *node.then_branch, scope_id, scope_path, module_name,
                                  sig_map);
          }
          if (node.else_branch != nullptr) {
            RegisterStmtRecursive(design, *node.else_branch, scope_id, scope_path, module_name,
                                  sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.selector != nullptr) {
            RegisterExprBranches(design, *node.selector, scope_id, scope_path, module_name,
                                 sig_map);
          }
          const CovSiteKey bkey{.scope_raw = scope_id.raw, .ptr = &stmt};
          if (!branch_by_ptr_.contains(bkey) && !node.items.empty()) {
            const size_t bidx = branches_.size();
            BranchMeta bm;
            bm.file_id = stmt.loc.file;
            bm.line = stmt.loc.line;
            bm.scope = std::string(scope_path);
            bm.module_name = std::string(module_name);
            if (node.kind == ir::IrCaseKind::kCasex) {
              bm.kind = "casex";
            } else if (node.kind == ir::IrCaseKind::kCasez) {
              bm.kind = "casez";
            } else {
              bm.kind = "case";
            }
            bm.condition = node.selector_text;
            for (uint32_t i = 0; i < static_cast<uint32_t>(node.items.size()); ++i) {
              bm.arms.push_back(BranchArmMeta{
                  .index = i,
                  .label = FormatCaseItemLabel(node.items[i], i),
                  .counter_idx = AllocCounter(),
              });
            }
            branches_.push_back(std::move(bm));
            branch_by_ptr_.emplace(bkey, bidx);
            branch_by_raw_ptr_.try_emplace(&stmt, bidx);
          }
          for (const ir::CaseIrItem& item : node.items) {
            if (item.body != nullptr) {
              RegisterStmtRecursive(design, *item.body, scope_id, scope_path, module_name, sig_map);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.rhs != nullptr) {
            RegisterExprBranches(design, *node.rhs, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          const CovSiteKey bkey{.scope_raw = scope_id.raw, .ptr = &stmt};
          if (!branch_by_ptr_.contains(bkey)) {
            const size_t bidx = branches_.size();
            BranchMeta bm;
            bm.file_id = stmt.loc.file;
            bm.line = stmt.loc.line;
            bm.scope = std::string(scope_path);
            bm.module_name = std::string(module_name);
            bm.kind = "for";
            bm.condition = "loop";
            bm.arms.push_back(
                BranchArmMeta{.index = 0u, .label = "enter", .counter_idx = AllocCounter()});
            bm.arms.push_back(
                BranchArmMeta{.index = 1u, .label = "exit", .counter_idx = AllocCounter()});
            branches_.push_back(std::move(bm));
            branch_by_ptr_.emplace(bkey, bidx);
            branch_by_raw_ptr_.try_emplace(&stmt, bidx);
          }
          for (const ir::IrStmtPtr& s : node.init) {
            if (s != nullptr) {
              RegisterStmtRecursive(design, *s, scope_id, scope_path, module_name, sig_map);
            }
          }
          if (node.cond != nullptr) {
            RegisterConditionSite(design, *node.cond, scope_id, scope_path, module_name, "for", "",
                                  sig_map);
            RegisterExprBranches(design, *node.cond, scope_id, scope_path, module_name, sig_map);
          }
          for (const ir::IrStmtPtr& s : node.step) {
            if (s != nullptr) {
              RegisterStmtRecursive(design, *s, scope_id, scope_path, module_name, sig_map);
            }
          }
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          const CovSiteKey bkey{.scope_raw = scope_id.raw, .ptr = &stmt};
          if (!branch_by_ptr_.contains(bkey)) {
            const size_t bidx = branches_.size();
            BranchMeta bm;
            bm.file_id = stmt.loc.file;
            bm.line = stmt.loc.line;
            bm.scope = std::string(scope_path);
            bm.module_name = std::string(module_name);
            bm.kind = node.is_do_while ? "do_while" : "while";
            bm.condition = "loop";
            bm.arms.push_back(
                BranchArmMeta{.index = 0u, .label = "enter", .counter_idx = AllocCounter()});
            bm.arms.push_back(
                BranchArmMeta{.index = 1u, .label = "exit", .counter_idx = AllocCounter()});
            branches_.push_back(std::move(bm));
            branch_by_ptr_.emplace(bkey, bidx);
            branch_by_raw_ptr_.try_emplace(&stmt, bidx);
          }
          if (node.cond != nullptr) {
            RegisterConditionSite(design, *node.cond, scope_id, scope_path, module_name,
                                  node.is_do_while ? "do_while" : "while", "", sig_map);
            RegisterExprBranches(design, *node.cond, scope_id, scope_path, module_name, sig_map);
          }
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          const CovSiteKey bkey{.scope_raw = scope_id.raw, .ptr = &stmt};
          if (!branch_by_ptr_.contains(bkey)) {
            const size_t bidx = branches_.size();
            BranchMeta bm;
            bm.file_id = stmt.loc.file;
            bm.line = stmt.loc.line;
            bm.scope = std::string(scope_path);
            bm.module_name = std::string(module_name);
            bm.kind = "repeat";
            bm.condition = "loop";
            bm.arms.push_back(
                BranchArmMeta{.index = 0u, .label = "enter", .counter_idx = AllocCounter()});
            bm.arms.push_back(
                BranchArmMeta{.index = 1u, .label = "exit", .counter_idx = AllocCounter()});
            branches_.push_back(std::move(bm));
            branch_by_ptr_.emplace(bkey, bidx);
            branch_by_raw_ptr_.try_emplace(&stmt, bidx);
          }
          if (node.count != nullptr) {
            RegisterExprBranches(design, *node.count, scope_id, scope_path, module_name, sig_map);
          }
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name, sig_map);
          }
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const ir::IrStmtPtr& br : node.branches) {
            if (br != nullptr) {
              RegisterStmtRecursive(design, *br, scope_id, scope_path, module_name, sig_map);
            }
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node != nullptr) {
            if (node->cond != nullptr) {
              RegisterExprBranches(design, *node->cond, scope_id, scope_path, module_name, sig_map);
            }
            if (node->pass_stmt != nullptr) {
              RegisterStmtRecursive(design, *node->pass_stmt, scope_id, scope_path, module_name,
                                    sig_map);
            }
            if (node->fail_stmt != nullptr) {
              RegisterStmtRecursive(design, *node->fail_stmt, scope_id, scope_path, module_name,
                                    sig_map);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.value != nullptr) {
            RegisterExprBranches(design, *node.value, scope_id, scope_path, module_name, sig_map);
          }
        } else {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
        }
      },
      stmt.node);
}

void CodeCoverageCollector::Attach(const ir::SimDesign& design, CodeCoverageOptions options) {
  options_ = options;
  file_paths_.clear();
  counters_.clear();
  lines_.clear();
  line_by_scope_key_.clear();
  line_by_key_.clear();
  branches_.clear();
  branch_by_ptr_.clear();
  branch_by_raw_ptr_.clear();
  conditions_.clear();
  cond_by_ptr_.clear();
  cond_by_raw_ptr_.clear();
  toggles_.clear();
  toggle_idx_by_sig_.assign(design.signals.size(), -1);
  fsms_.clear();
  fsm_idx_by_sig_.assign(design.signals.size(), -1);

  for (const ir::SourceFileInfo& f : design.files) {
    file_paths_.emplace(f.id, f.path);
  }

  // 1. Register executable lines, branches, and Condition/MC-DC sites across all processes.
  for (const ir::SimProcess& proc : design.processes) {
    const bool valid_scope = proc.scope.IsValid() && proc.scope.Index() < design.scopes.size();
    const std::string_view sc = valid_scope
                                    ? std::string_view(design.scopes[proc.scope.Index()].full_path)
                                    : std::string_view{};
    const std::string_view mod =
        valid_scope ? std::string_view(design.scopes[proc.scope.Index()].module_name)
                    : std::string_view{};
    const auto sig_map = design.ProcessSigTable(proc);
    if (proc.kind == ir::SimProcessKind::kContinuousAssign) {
      RegisterLineSite(proc.scope, proc.loc, sc, mod);
      if (const ir::IrExpr* rhs = design.ProcessContRhs(proc); rhs != nullptr) {
        RegisterExprBranches(design, *rhs, proc.scope, sc, mod, sig_map);
      }
    }
    if (const ir::IrStmt* body = design.ProcessBody(proc); body != nullptr) {
      RegisterStmtRecursive(design, *body, proc.scope, sc, mod, sig_map);
    }
  }

  // 2. Register RTL 4-state toggle coverage sites for all non-HVL signals.
  for (size_t i = 0; i < design.signals.size(); ++i) {
    const ir::SimSignal& s = design.signals[i];
    if (s.hvl_kind != ir::HvlKind::kNone || s.width == 0u) {
      continue;
    }
    const bool valid_scope = s.scope.IsValid() && s.scope.Index() < design.scopes.size();
    const std::string sc = valid_scope ? design.scopes[s.scope.Index()].full_path : std::string{};
    const std::string mod =
        valid_scope ? design.scopes[s.scope.Index()].module_name : std::string{};
    auto alloc_vec = [&]() -> size_t {
      const size_t base = counters_.size();
      for (uint32_t b = 0; b < s.width; ++b) {
        (void)AllocCounter();
      }
      return base;
    };
    const size_t rise_base = alloc_vec();
    const size_t fall_base = alloc_vec();
    const size_t to_x_base = alloc_vec();
    const size_t from_x_base = alloc_vec();
    const size_t to_z_base = alloc_vec();
    const size_t from_z_base = alloc_vec();
    const auto tidx = static_cast<int32_t>(toggles_.size());
    toggles_.push_back(ToggleMeta{
        .signal = s.id,
        .full_path = s.full_path,
        .scope = sc,
        .module_name = mod,
        .width = s.width,
        .rise_base_idx = rise_base,
        .fall_base_idx = fall_base,
        .to_x_base_idx = to_x_base,
        .from_x_base_idx = from_x_base,
        .to_z_base_idx = to_z_base,
        .from_z_base_idx = from_z_base,
    });
    toggle_idx_by_sig_[i] = tidx;
  }
  // 2b. Mirror toggle entries for collapsed port aliases sharing target counters (zero runtime
  // cost).
  for (const ir::SimSignalAlias& alias : design.signal_aliases) {
    if (!alias.target.IsValid() || alias.target.Index() >= toggle_idx_by_sig_.size()) {
      continue;
    }
    const int32_t target_tidx = toggle_idx_by_sig_[alias.target.Index()];
    if (target_tidx < 0 || static_cast<size_t>(target_tidx) >= toggles_.size()) {
      continue;
    }
    const ToggleMeta& base = toggles_[static_cast<size_t>(target_tidx)];
    const bool valid_scope = alias.scope.IsValid() && alias.scope.Index() < design.scopes.size();
    toggles_.push_back(ToggleMeta{
        .signal = alias.target,
        .full_path = alias.full_path,
        .scope = valid_scope ? design.scopes[alias.scope.Index()].full_path : std::string{},
        .module_name = valid_scope ? design.scopes[alias.scope.Index()].module_name : std::string{},
        .width = base.width,
        .rise_base_idx = base.rise_base_idx,
        .fall_base_idx = base.fall_base_idx,
        .to_x_base_idx = base.to_x_base_idx,
        .from_x_base_idx = base.from_x_base_idx,
        .to_z_base_idx = base.to_z_base_idx,
        .from_z_base_idx = base.from_z_base_idx,
    });
  }

  // 3. Auto-detect FSMs and their static state/transition tables.
  DetectFsms(design);
}

void CodeCoverageCollector::Reset() noexcept {
  for (std::atomic<uint64_t>& c : counters_) {
    c.store(0u, std::memory_order_relaxed);
  }
  for (ConditionSiteMeta& cm : conditions_) {
    for (CondRowSlot& slot : cm.row_table) {
      slot.key.store(0u, std::memory_order_relaxed);
      slot.count.store(0u, std::memory_order_relaxed);
    }
    std::scoped_lock lk(cm.overflow_mu);
    cm.overflow_rows.clear();
  }
}

void CodeCoverageCollector::RecordInitialState(const StateBuffer& state) noexcept {
  for (const FsmMeta& fm : fsms_) {
    const auto cur = state.ReadEffective(fm.signal);
    if (!cur.has_value() || !cur->IsKnown()) {
      continue;
    }
    const auto val = cur->ToU64();
    if (!val.has_value()) {
      continue;
    }
    if (const auto it = fm.state_idx_by_val.find(*val); it != fm.state_idx_by_val.end()) {
      counters_[fm.states[it->second].counter_idx].fetch_add(1u, std::memory_order_relaxed);
    }
  }
}

void CodeCoverageCollector::RecordLineHit(ScopeId scope, SourceLoc loc) noexcept {
  if (!loc.IsKnown()) {
    return;
  }
  const LineSiteKey skey{.scope_raw = scope.raw, .file_id = loc.file, .line = loc.line};
  if (const auto it = line_by_scope_key_.find(skey); it != line_by_scope_key_.end()) {
    counters_[lines_[it->second].counter_idx].fetch_add(1u, std::memory_order_relaxed);
    return;
  }
  RecordLineHit(loc);
}

void CodeCoverageCollector::RecordLineHit(SourceLoc loc) noexcept {
  if (!loc.IsKnown()) {
    return;
  }
  const auto it = line_by_key_.find(detail::PackLineKey(loc.file, loc.line));
  if (it != line_by_key_.end()) {
    counters_[lines_[it->second].counter_idx].fetch_add(1u, std::memory_order_relaxed);
  }
}

void CodeCoverageCollector::RecordBranchHit(ScopeId scope, const void* ir_node,
                                            uint32_t arm_index) noexcept {
  if (ir_node == nullptr) {
    return;
  }
  const CovSiteKey bkey{.scope_raw = scope.raw, .ptr = ir_node};
  if (const auto it = branch_by_ptr_.find(bkey); it != branch_by_ptr_.end()) {
    const BranchMeta& bm = branches_[it->second];
    if (arm_index < bm.arms.size()) {
      counters_[bm.arms[arm_index].counter_idx].fetch_add(1u, std::memory_order_relaxed);
    }
    return;
  }
  RecordBranchHit(ir_node, arm_index);
}

void CodeCoverageCollector::RecordBranchHit(const void* ir_node, uint32_t arm_index) noexcept {
  if (ir_node == nullptr) {
    return;
  }
  const auto it = branch_by_raw_ptr_.find(ir_node);
  if (it == branch_by_raw_ptr_.end()) {
    return;
  }
  const BranchMeta& bm = branches_[it->second];
  if (arm_index < bm.arms.size()) {
    counters_[bm.arms[arm_index].counter_idx].fetch_add(1u, std::memory_order_relaxed);
  }
}

void CodeCoverageCollector::RecordSignalChange(SignalId sig, const Logic4& old_val,
                                               const Logic4& new_val) noexcept {
  if (!sig.IsValid()) {
    return;
  }
  const size_t sidx = sig.Index();

  // 4-state bit-level toggle coverage: strict 0->1 and 1->0 plus clean X/Z transition counters.
  if (sidx < toggle_idx_by_sig_.size() && toggle_idx_by_sig_[sidx] >= 0) {
    const ToggleMeta& tm = toggles_[static_cast<size_t>(toggle_idx_by_sig_[sidx])];
    const uint32_t w = std::min({tm.width, old_val.Width(), new_val.Width()});
    for (uint32_t b = 0; b < w; ++b) {
      const Bit4 ob = old_val.Bit(b);
      const Bit4 nb = new_val.Bit(b);
      if (ob == nb) {
        continue;
      }
      if (ob == Bit4::kZero && nb == Bit4::kOne) {
        counters_[tm.rise_base_idx + b].fetch_add(1u, std::memory_order_relaxed);
      } else if (ob == Bit4::kOne && nb == Bit4::kZero) {
        counters_[tm.fall_base_idx + b].fetch_add(1u, std::memory_order_relaxed);
      } else {
        if (nb == Bit4::kX) {
          counters_[tm.to_x_base_idx + b].fetch_add(1u, std::memory_order_relaxed);
        }
        if (ob == Bit4::kX) {
          counters_[tm.from_x_base_idx + b].fetch_add(1u, std::memory_order_relaxed);
        }
        if (nb == Bit4::kZ) {
          counters_[tm.to_z_base_idx + b].fetch_add(1u, std::memory_order_relaxed);
        }
        if (ob == Bit4::kZ) {
          counters_[tm.from_z_base_idx + b].fetch_add(1u, std::memory_order_relaxed);
        }
      }
    }
  }

  // FSM state & transition coverage.
  if (sidx < fsm_idx_by_sig_.size() && fsm_idx_by_sig_[sidx] >= 0) {
    const FsmMeta& fm = fsms_[static_cast<size_t>(fsm_idx_by_sig_[sidx])];
    if (new_val.IsKnown()) {
      const auto dst_opt = new_val.ToU64();
      if (dst_opt.has_value()) {
        if (const auto sit = fm.state_idx_by_val.find(*dst_opt); sit != fm.state_idx_by_val.end()) {
          counters_[fm.states[sit->second].counter_idx].fetch_add(1u, std::memory_order_relaxed);
        }
        if (old_val.IsKnown()) {
          const auto src_opt = old_val.ToU64();
          if (src_opt.has_value() && *src_opt != *dst_opt) {
            const uint64_t tkey = detail::PackTransKey(*src_opt, *dst_opt);
            if (const auto tit = fm.trans_idx_by_key.find(tkey); tit != fm.trans_idx_by_key.end()) {
              counters_[fm.transitions[tit->second].counter_idx].fetch_add(
                  1u, std::memory_order_relaxed);
            }
          }
        }
      }
    }
  }
}

}  // namespace svpp::sim
