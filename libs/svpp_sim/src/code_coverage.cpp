#include "svpp/sim/code_coverage.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <map>
#include <set>
#include <unordered_set>

namespace svpp::sim {

namespace {

[[nodiscard]] uint64_t PackLineKey(uint32_t file_id, uint32_t line) noexcept {
  return (static_cast<uint64_t>(file_id) << 32u) | static_cast<uint64_t>(line);
}

[[nodiscard]] uint64_t PackTransKey(uint64_t from_val, uint64_t to_val) noexcept {
  return ((from_val & 0xFFFF'FFFFULL) << 32u) | (to_val & 0xFFFF'FFFFULL);
}

void CollectNextStateMapFromStmt(const ir::IrStmt& stmt,
                                 std::unordered_map<size_t, SignalId>& next_to_state,
                                 std::unordered_set<size_t>& seq_written_sigs) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              CollectNextStateMapFromStmt(*s, next_to_state, seq_written_sigs);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&node.lhs.target);
              sl != nullptr && sl->signal.IsValid()) {
            seq_written_sigs.insert(sl->signal.Index());
            if (node.rhs != nullptr) {
              if (const auto* sr = std::get_if<ir::SignalReadExpr>(&node.rhs->node);
                  sr != nullptr && sr->signal.IsValid() && sr->signal != sl->signal) {
                next_to_state.emplace(sr->signal.Index(), sl->signal);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (node.then_branch != nullptr) {
            CollectNextStateMapFromStmt(*node.then_branch, next_to_state, seq_written_sigs);
          }
          if (node.else_branch != nullptr) {
            CollectNextStateMapFromStmt(*node.else_branch, next_to_state, seq_written_sigs);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& item : node.items) {
            if (item.body != nullptr) {
              CollectNextStateMapFromStmt(*item.body, next_to_state, seq_written_sigs);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::ForIrStmt> ||
                             std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt>) {
          if (node.body != nullptr) {
            CollectNextStateMapFromStmt(*node.body, next_to_state, seq_written_sigs);
          }
        }
      },
      stmt.node);
}

void CollectConstExprTargets(const ir::IrExpr& expr, std::vector<uint64_t>& out) {
  if (const auto* c = std::get_if<ir::ConstExpr>(&expr.node); c != nullptr) {
    if (c->value.IsKnown()) {
      if (const auto u = c->value.ToU64(); u.has_value()) {
        out.push_back(*u);
      }
    }
    return;
  }
  if (const auto* t = std::get_if<ir::TernaryIrExpr>(&expr.node); t != nullptr) {
    if (t->then_expr != nullptr) {
      CollectConstExprTargets(*t->then_expr, out);
    }
    if (t->else_expr != nullptr) {
      CollectConstExprTargets(*t->else_expr, out);
    }
  }
}

void CollectTargetStateAssignments(const ir::IrStmt& stmt, SignalId state_sig,
                                   const std::unordered_set<size_t>& next_state_sigs,
                                   std::vector<uint64_t>& dst_vals) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              CollectTargetStateAssignments(*s, state_sig, next_state_sigs, dst_vals);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&node.lhs.target);
              sl != nullptr && sl->signal.IsValid() && node.rhs != nullptr) {
            if (sl->signal == state_sig || next_state_sigs.contains(sl->signal.Index())) {
              CollectConstExprTargets(*node.rhs, dst_vals);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (node.then_branch != nullptr) {
            CollectTargetStateAssignments(*node.then_branch, state_sig, next_state_sigs, dst_vals);
          }
          if (node.else_branch != nullptr) {
            CollectTargetStateAssignments(*node.else_branch, state_sig, next_state_sigs, dst_vals);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& item : node.items) {
            if (item.body != nullptr) {
              CollectTargetStateAssignments(*item.body, state_sig, next_state_sigs, dst_vals);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::ForIrStmt> ||
                             std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt>) {
          if (node.body != nullptr) {
            CollectTargetStateAssignments(*node.body, state_sig, next_state_sigs, dst_vals);
          }
        }
      },
      stmt.node);
}

void CollectCaseStmts(const ir::IrStmt& stmt, std::vector<const ir::CaseIrStmt*>& out) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          out.push_back(&node);
          for (const ir::CaseIrItem& item : node.items) {
            if (item.body != nullptr) {
              CollectCaseStmts(*item.body, out);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              CollectCaseStmts(*s, out);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (node.then_branch != nullptr) {
            CollectCaseStmts(*node.then_branch, out);
          }
          if (node.else_branch != nullptr) {
            CollectCaseStmts(*node.else_branch, out);
          }
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::ForIrStmt> ||
                             std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt>) {
          if (node.body != nullptr) {
            CollectCaseStmts(*node.body, out);
          }
        }
      },
      stmt.node);
}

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
  line_by_key_.try_emplace(PackLineKey(loc.file, loc.line), idx);
}

void CodeCoverageCollector::RegisterExprBranches(const ir::SimDesign& design,
                                                 const ir::IrExpr& expr,
                                                 std::string_view scope_path,
                                                 std::string_view module_name) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          if (!branch_by_ptr_.contains(&expr)) {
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
            branch_by_ptr_.emplace(&expr, bidx);
          }
          if (node.cond != nullptr) {
            RegisterConditionSite(design, *node.cond, scope_path, module_name, "ternary", "");
            RegisterExprBranches(design, *node.cond, scope_path, module_name);
          }
          if (node.then_expr != nullptr) {
            RegisterExprBranches(design, *node.then_expr, scope_path, module_name);
          }
          if (node.else_expr != nullptr) {
            RegisterExprBranches(design, *node.else_expr, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::AssignmentIrExpr>) {
          RegisterExprBranches(design, *node.rhs, scope_path, module_name);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.operand != nullptr) {
            RegisterExprBranches(design, *node.operand, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          if (node.lhs != nullptr) {
            RegisterExprBranches(design, *node.lhs, scope_path, module_name);
          }
          if (node.rhs != nullptr) {
            RegisterExprBranches(design, *node.rhs, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                             std::is_same_v<T, ir::ReplicateIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) {
            if (p != nullptr) {
              RegisterExprBranches(design, *p, scope_path, module_name);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          if (node.base != nullptr) {
            RegisterExprBranches(design, *node.base, scope_path, module_name);
          }
          if (node.lsb_expr != nullptr) {
            RegisterExprBranches(design, *node.lsb_expr, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          if (node.operand != nullptr) {
            RegisterExprBranches(design, *node.operand, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr> ||
                             std::is_same_v<T, ir::SysFuncIrExpr>) {
          for (const ir::IrExprPtr& a : node.args) {
            if (a != nullptr) {
              RegisterExprBranches(design, *a, scope_path, module_name);
            }
          }
        }
      },
      expr.node);
}

void CodeCoverageCollector::RegisterStmtRecursive(const ir::SimDesign& design,
                                                  const ir::IrStmt& stmt, ScopeId scope_id,
                                                  std::string_view scope_path,
                                                  std::string_view module_name) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::NopStmt>) {
          return;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              RegisterStmtRecursive(design, *s, scope_id, scope_path, module_name);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::CycleDelayIrStmt> ||
                             std::is_same_v<T, ir::WaitEventHandleIrStmt>) {
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::WaitCondIrStmt>) {
          if (node.cond != nullptr) {
            RegisterExprBranches(design, *node.cond, scope_path, module_name);
          }
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.cond != nullptr) {
            RegisterConditionSite(design, *node.cond, scope_path, module_name, "if",
                                  node.cond_text);
            RegisterExprBranches(design, *node.cond, scope_path, module_name);
          }
          if (!branch_by_ptr_.contains(&stmt)) {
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
            branch_by_ptr_.emplace(&stmt, bidx);
          }
          if (node.then_branch != nullptr) {
            RegisterStmtRecursive(design, *node.then_branch, scope_id, scope_path, module_name);
          }
          if (node.else_branch != nullptr) {
            RegisterStmtRecursive(design, *node.else_branch, scope_id, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.selector != nullptr) {
            RegisterExprBranches(design, *node.selector, scope_path, module_name);
          }
          if (!branch_by_ptr_.contains(&stmt) && !node.items.empty()) {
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
            branch_by_ptr_.emplace(&stmt, bidx);
          }
          for (const ir::CaseIrItem& item : node.items) {
            if (item.body != nullptr) {
              RegisterStmtRecursive(design, *item.body, scope_id, scope_path, module_name);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.rhs != nullptr) {
            RegisterExprBranches(design, *node.rhs, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (!branch_by_ptr_.contains(&stmt)) {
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
            branch_by_ptr_.emplace(&stmt, bidx);
          }
          for (const ir::IrStmtPtr& s : node.init) {
            if (s != nullptr) {
              RegisterStmtRecursive(design, *s, scope_id, scope_path, module_name);
            }
          }
          if (node.cond != nullptr) {
            RegisterConditionSite(design, *node.cond, scope_path, module_name, "for", "");
            RegisterExprBranches(design, *node.cond, scope_path, module_name);
          }
          for (const ir::IrStmtPtr& s : node.step) {
            if (s != nullptr) {
              RegisterStmtRecursive(design, *s, scope_id, scope_path, module_name);
            }
          }
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (!branch_by_ptr_.contains(&stmt)) {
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
            branch_by_ptr_.emplace(&stmt, bidx);
          }
          if (node.cond != nullptr) {
            RegisterConditionSite(design, *node.cond, scope_path, module_name,
                                  node.is_do_while ? "do_while" : "while", "");
            RegisterExprBranches(design, *node.cond, scope_path, module_name);
          }
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (!branch_by_ptr_.contains(&stmt)) {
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
            branch_by_ptr_.emplace(&stmt, bidx);
          }
          if (node.count != nullptr) {
            RegisterExprBranches(design, *node.count, scope_path, module_name);
          }
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
          if (node.body != nullptr) {
            RegisterStmtRecursive(design, *node.body, scope_id, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const ir::IrStmtPtr& br : node.branches) {
            if (br != nullptr) {
              RegisterStmtRecursive(design, *br, scope_id, scope_path, module_name);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssertIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.cond != nullptr) {
            RegisterExprBranches(design, *node.cond, scope_path, module_name);
          }
          if (node.pass_stmt != nullptr) {
            RegisterStmtRecursive(design, *node.pass_stmt, scope_id, scope_path, module_name);
          }
          if (node.fail_stmt != nullptr) {
            RegisterStmtRecursive(design, *node.fail_stmt, scope_id, scope_path, module_name);
          }
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
          if (node.value != nullptr) {
            RegisterExprBranches(design, *node.value, scope_path, module_name);
          }
        } else {
          RegisterLineSite(scope_id, stmt.loc, scope_path, module_name);
        }
      },
      stmt.node);
}

void CodeCoverageCollector::DetectFsms(const ir::SimDesign& design) {
  // 1. Identify sequential state registers & `state <= next_state` pairs.
  std::unordered_map<size_t, SignalId> next_to_state;
  std::unordered_set<size_t> seq_written_sigs;
  for (const ir::SimProcess& proc : design.processes) {
    if ((proc.kind == ir::SimProcessKind::kAlwaysFf || proc.kind == ir::SimProcessKind::kAlways) &&
        proc.body != nullptr) {
      CollectNextStateMapFromStmt(*proc.body, next_to_state, seq_written_sigs);
    }
  }

  // Group all `next_state` signals belonging to each state register.
  std::unordered_map<size_t, std::unordered_set<size_t>> state_to_nexts;
  for (const auto& [ns_idx, st_sig] : next_to_state) {
    state_to_nexts[st_sig.Index()].insert(ns_idx);
  }

  // 2. Collect all `case (state_sig)` blocks across RTL processes.
  std::map<size_t, std::vector<const ir::CaseIrStmt*>> cases_by_sig;
  for (const ir::SimProcess& proc : design.processes) {
    if (proc.body == nullptr) {
      continue;
    }
    if (proc.kind == ir::SimProcessKind::kAlwaysComb ||
        proc.kind == ir::SimProcessKind::kAlwaysFf || proc.kind == ir::SimProcessKind::kAlways ||
        proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      std::vector<const ir::CaseIrStmt*> found;
      CollectCaseStmts(*proc.body, found);
      for (const ir::CaseIrStmt* cs : found) {
        if (cs->selector == nullptr) {
          continue;
        }
        if (const auto* sr = std::get_if<ir::SignalReadExpr>(&cs->selector->node);
            sr != nullptr && sr->signal.IsValid()) {
          cases_by_sig[sr->signal.Index()].push_back(cs);
        }
      }
    }
  }

  // 3. Qualify each candidate state register and extract states + legal transitions.
  for (const auto& [sig_idx, cs_list] : cases_by_sig) {
    if (sig_idx >= design.signals.size()) {
      continue;
    }
    const ir::SimSignal& meta = design.signals[sig_idx];
    if (meta.hvl_kind != ir::HvlKind::kNone || meta.width == 0u || meta.width > 32u) {
      continue;
    }

    std::map<uint64_t, std::string> state_names;
    const bool is_enum_fsm = meta.enum_id.has_value() && *meta.enum_id < design.enums.size();
    if (is_enum_fsm) {
      const ir::SimEnumDef& edef = design.enums[*meta.enum_id];
      for (const auto& [mname, mval] : edef.members) {
        if (mval.IsKnown()) {
          if (const auto u = mval.ToU64(); u.has_value()) {
            state_names.emplace(*u, mname);
          }
        }
      }
    } else {
      // Localparam / constant-driven FSM must be sequentially written and have >= 2 constant arms.
      if (!seq_written_sigs.contains(sig_idx)) {
        continue;
      }
      std::set<uint64_t> pattern_vals;
      for (const ir::CaseIrStmt* cs : cs_list) {
        for (const ir::CaseIrItem& item : cs->items) {
          if (item.is_default) {
            continue;
          }
          for (const ir::IrExprPtr& pat : item.patterns) {
            if (pat == nullptr) {
              continue;
            }
            if (const auto* c = std::get_if<ir::ConstExpr>(&pat->node);
                c != nullptr && c->value.IsKnown()) {
              if (const auto u = c->value.ToU64(); u.has_value()) {
                pattern_vals.insert(*u);
              }
            }
          }
        }
      }
      if (pattern_vals.size() < 2u) {
        continue;
      }
      // Label states from scope localparams when available.
      std::unordered_map<uint64_t, std::string> lp_names;
      if (meta.scope.IsValid() && meta.scope.Index() < design.scopes.size()) {
        for (const auto& [pname, pval] : design.scopes[meta.scope.Index()].localparams) {
          if (pval.IsKnown()) {
            if (const auto u = pval.ToU64(); u.has_value()) {
              if (!lp_names.contains(*u) || pval.Width() == meta.width) {
                lp_names[*u] = pname;
              }
            }
          }
        }
      }
      for (uint64_t v : pattern_vals) {
        const auto it = lp_names.find(v);
        state_names.emplace(v, (it != lp_names.end()) ? it->second : fmt::format("S{}", v));
      }
    }

    if (state_names.size() < 2u) {
      continue;
    }

    // Extract static state-to-state arcs from every `case (state)` arm.
    const std::unordered_set<size_t> empty_set;
    const auto ns_it = state_to_nexts.find(sig_idx);
    const std::unordered_set<size_t>& next_sigs =
        (ns_it != state_to_nexts.end()) ? ns_it->second : empty_set;

    std::set<std::pair<uint64_t, uint64_t>> static_arcs;
    for (const ir::CaseIrStmt* cs : cs_list) {
      for (const ir::CaseIrItem& item : cs->items) {
        if (item.is_default || item.body == nullptr) {
          continue;
        }
        std::vector<uint64_t> src_vals;
        for (const ir::IrExprPtr& pat : item.patterns) {
          if (pat == nullptr) {
            continue;
          }
          if (const auto* c = std::get_if<ir::ConstExpr>(&pat->node);
              c != nullptr && c->value.IsKnown()) {
            if (const auto u = c->value.ToU64(); u.has_value() && state_names.contains(*u)) {
              src_vals.push_back(*u);
            }
          }
        }
        if (src_vals.empty()) {
          continue;
        }
        std::vector<uint64_t> dst_vals;
        CollectTargetStateAssignments(*item.body, meta.id, next_sigs, dst_vals);
        for (uint64_t sv : src_vals) {
          for (uint64_t dv : dst_vals) {
            if (dv != sv && state_names.contains(dv)) {
              static_arcs.emplace(sv, dv);
            }
          }
        }
      }
    }

    FsmMeta fm;
    fm.signal = meta.id;
    fm.full_path = meta.full_path;
    fm.scope = (meta.scope.IsValid() && meta.scope.Index() < design.scopes.size())
                   ? design.scopes[meta.scope.Index()].full_path
                   : std::string{};
    fm.module_name = (meta.scope.IsValid() && meta.scope.Index() < design.scopes.size())
                         ? design.scopes[meta.scope.Index()].module_name
                         : std::string{};
    for (const auto& [val, sname] : state_names) {
      const size_t sidx = fm.states.size();
      fm.states.push_back(FsmStateMeta{
          .value = val,
          .name = sname,
          .counter_idx = AllocCounter(),
      });
      fm.state_idx_by_val.emplace(val, sidx);
    }
    for (const auto& [from_v, to_v] : static_arcs) {
      const size_t tidx = fm.transitions.size();
      fm.transitions.push_back(FsmTransMeta{
          .from_val = from_v,
          .to_val = to_v,
          .from_name = state_names[from_v],
          .to_name = state_names[to_v],
          .counter_idx = AllocCounter(),
      });
      fm.trans_idx_by_key.emplace(PackTransKey(from_v, to_v), tidx);
    }

    const auto fidx = static_cast<int32_t>(fsms_.size());
    fsms_.push_back(std::move(fm));
    fsm_idx_by_sig_[sig_idx] = fidx;
  }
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
  conditions_.clear();
  cond_by_ptr_.clear();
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
    if (proc.kind == ir::SimProcessKind::kContinuousAssign) {
      RegisterLineSite(proc.scope, proc.loc, sc, mod);
      if (proc.cont_rhs != nullptr) {
        RegisterExprBranches(design, *proc.cont_rhs, sc, mod);
      }
    }
    if (proc.body != nullptr) {
      RegisterStmtRecursive(design, *proc.body, proc.scope, sc, mod);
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
    std::lock_guard<std::mutex> lk(cm.overflow_mu);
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
  const auto it = line_by_key_.find(PackLineKey(loc.file, loc.line));
  if (it != line_by_key_.end()) {
    counters_[lines_[it->second].counter_idx].fetch_add(1u, std::memory_order_relaxed);
  }
}

void CodeCoverageCollector::RecordBranchHit(const void* ir_node, uint32_t arm_index) noexcept {
  if (ir_node == nullptr) {
    return;
  }
  const auto it = branch_by_ptr_.find(ir_node);
  if (it == branch_by_ptr_.end()) {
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
            const uint64_t tkey = PackTransKey(*src_opt, *dst_opt);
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

CodeCoverageReport CodeCoverageCollector::BuildReport() const {
  CodeCoverageReport rep;
  rep.strict_2state_toggle = options_.strict_2state_toggle;

  // 1. Line coverage
  rep.lines.reserve(lines_.size());
  for (const LineMeta& lm : lines_) {
    const uint64_t h = counters_[lm.counter_idx].load(std::memory_order_relaxed);
    rep.lines.push_back(LineCovItem{
        .file_id = lm.file_id,
        .file = ResolveFileName(lm.file_id),
        .line = lm.line,
        .scope = lm.scope,
        .module_name = lm.module_name,
        .hits = h,
    });
  }
  std::ranges::sort(rep.lines, [](const LineCovItem& a, const LineCovItem& b) {
    if (a.file != b.file) {
      return a.file < b.file;
    }
    if (a.line != b.line) {
      return a.line < b.line;
    }
    return a.scope < b.scope;
  });

  // 2. Branch coverage
  rep.branches.reserve(branches_.size());
  for (const BranchMeta& bm : branches_) {
    BranchCovItem bi;
    bi.file_id = bm.file_id;
    bi.file = ResolveFileName(bm.file_id);
    bi.line = bm.line;
    bi.scope = bm.scope;
    bi.module_name = bm.module_name;
    bi.kind = bm.kind;
    bi.condition = bm.condition;
    bi.arms.reserve(bm.arms.size());
    for (const BranchArmMeta& am : bm.arms) {
      const uint64_t h = counters_[am.counter_idx].load(std::memory_order_relaxed);
      bi.arms.push_back(BranchArmCov{.index = am.index, .label = am.label, .hits = h});
    }
    rep.branches.push_back(std::move(bi));
  }

  // 3. Condition & MC/DC coverage
  rep.conditions.reserve(conditions_.size());
  for (const ConditionSiteMeta& cm : conditions_) {
    ConditionCovItem ci;
    ci.file_id = cm.file_id;
    ci.file = ResolveFileName(cm.file_id);
    ci.line = cm.line;
    ci.scope = cm.scope;
    ci.module_name = cm.module_name;
    ci.kind = cm.kind;
    ci.expr = cm.expr;
    ci.atoms.reserve(cm.atoms.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(cm.atoms.size()); ++i) {
      ci.atoms.push_back(ConditionAtomCov{
          .index = i,
          .expr = cm.atoms[i].expr,
          .true_hits = counters_[cm.atoms[i].true_counter_idx].load(std::memory_order_relaxed),
          .false_hits = counters_[cm.atoms[i].false_counter_idx].load(std::memory_order_relaxed),
      });
    }
    for (const CondRowSlot& slot : cm.row_table) {
      const uint64_t k = slot.key.load(std::memory_order_acquire);
      if (k == 0u) {
        continue;
      }
      const uint64_t cnt = slot.count.load(std::memory_order_relaxed);
      if (cnt == 0u) {
        continue;
      }
      ci.eval_rows.push_back(ConditionEvalRow{
          .bits = static_cast<uint32_t>(k & 0xFFFULL),
          .mask = static_cast<uint32_t>((k >> 12u) & 0xFFFULL),
          .decision = ((k >> 24u) & 1ULL) != 0u,
          .hits = cnt,
      });
    }
    {
      std::lock_guard<std::mutex> lk(cm.overflow_mu);
      for (const auto& [k, cnt] : cm.overflow_rows) {
        if (k == 0u || cnt == 0u) {
          continue;
        }
        ci.eval_rows.push_back(ConditionEvalRow{
            .bits = static_cast<uint32_t>(k & 0xFFFULL),
            .mask = static_cast<uint32_t>((k >> 12u) & 0xFFFULL),
            .decision = ((k >> 24u) & 1ULL) != 0u,
            .hits = cnt,
        });
      }
    }
    std::ranges::sort(ci.eval_rows, [](const ConditionEvalRow& a, const ConditionEvalRow& b) {
      if (a.mask != b.mask) {
        return a.mask < b.mask;
      }
      if (a.bits != b.bits) {
        return a.bits < b.bits;
      }
      return a.decision < b.decision;
    });
    rep.conditions.push_back(std::move(ci));
  }

  // 4. Toggle coverage
  rep.toggles.reserve(toggles_.size());
  for (const ToggleMeta& tm : toggles_) {
    ToggleSignalCov ts;
    ts.signal = tm.signal;
    ts.full_path = tm.full_path;
    ts.scope = tm.scope;
    ts.module_name = tm.module_name;
    ts.width = tm.width;
    ts.bits.reserve(tm.width);
    for (uint32_t b = 0; b < tm.width; ++b) {
      ts.bits.push_back(ToggleBitCov{
          .bit = b,
          .rise_01 = counters_[tm.rise_base_idx + b].load(std::memory_order_relaxed),
          .fall_10 = counters_[tm.fall_base_idx + b].load(std::memory_order_relaxed),
          .to_x = counters_[tm.to_x_base_idx + b].load(std::memory_order_relaxed),
          .from_x = counters_[tm.from_x_base_idx + b].load(std::memory_order_relaxed),
          .to_z = counters_[tm.to_z_base_idx + b].load(std::memory_order_relaxed),
          .from_z = counters_[tm.from_z_base_idx + b].load(std::memory_order_relaxed),
      });
    }
    rep.toggles.push_back(std::move(ts));
  }

  // 5. FSM coverage
  rep.fsms.reserve(fsms_.size());
  for (const FsmMeta& fm : fsms_) {
    FsmCovItem fi;
    fi.signal = fm.signal;
    fi.full_path = fm.full_path;
    fi.scope = fm.scope;
    fi.module_name = fm.module_name;
    for (const FsmStateMeta& sm : fm.states) {
      fi.states.push_back(FsmStateCov{
          .value = sm.value,
          .name = sm.name,
          .hits = counters_[sm.counter_idx].load(std::memory_order_relaxed),
      });
    }
    for (const FsmTransMeta& tm : fm.transitions) {
      fi.transitions.push_back(FsmTransitionCov{
          .from_val = tm.from_val,
          .to_val = tm.to_val,
          .from_name = tm.from_name,
          .to_name = tm.to_name,
          .hits = counters_[tm.counter_idx].load(std::memory_order_relaxed),
      });
    }
    rep.fsms.push_back(std::move(fi));
  }

  RecomputeCodeCoverageSummaries(rep);
  return rep;
}

}  // namespace svpp::sim
