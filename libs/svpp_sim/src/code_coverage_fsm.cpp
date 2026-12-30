// =============================================================================
// code_coverage_fsm.cpp — Auto-Detected RTL FSM State & Transition Extraction
// =============================================================================

/// @file code_coverage_fsm.cpp
/// @brief Static RTL FSM auto-detection for `CodeCoverageCollector::DetectFsms`.
///
/// Architecture & Invariants:
///   1. Sequential scan: inspects `always_ff` / `always` processes to collect
///      sequentially written signals and `state <= next_state` register links.
///   2. Case-selector scan: finds `case` / `casez` / `casex` statements across
///      RTL processes whose selector reads a non-HVL signal of width `1..32`.
///   3. State qualification: enum-typed selectors pull state encodings directly
///      from `SimDesign::enums`; non-enum selectors must be sequentially driven
///      and expose at least 2 constant case-item patterns (labeled via scope
///      `localparams` when available).
///   4. Transition extraction: walks each constant case arm body to collect
///      static `src -> dst` arcs (`dst != src`) written to `state` or any
///      linked `next_state` signal, including ternary constant targets.

#include <fmt/format.h>

#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "code_coverage_internal.hpp"
#include "svpp/sim/code_coverage.hpp"

namespace svpp::sim {

namespace {

// Recursively scans sequential process bodies to record all written signals and
// detect simple `state <= next_state` register transfer pairs.
void CollectNextStateMapFromStmt(const ir::IrStmt& stmt, std::span<const SignalId> sig_map,
                                 std::unordered_map<size_t, SignalId>& next_to_state,
                                 std::unordered_set<size_t>& seq_written_sigs) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              CollectNextStateMapFromStmt(*s, sig_map, next_to_state, seq_written_sigs);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&node.lhs.target); sl != nullptr) {
            const SignalId dst = ir::ResolveTemplateSignal(sl->signal, sig_map);
            if (dst.IsValid()) {
              seq_written_sigs.insert(dst.Index());
              if (node.rhs != nullptr) {
                if (const auto* sr = std::get_if<ir::SignalReadExpr>(&node.rhs->node);
                    sr != nullptr) {
                  const SignalId src = ir::ResolveTemplateSignal(sr->signal, sig_map);
                  if (src.IsValid() && src != dst) {
                    next_to_state.emplace(src.Index(), dst);
                  }
                }
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (node.then_branch != nullptr) {
            CollectNextStateMapFromStmt(*node.then_branch, sig_map, next_to_state,
                                        seq_written_sigs);
          }
          if (node.else_branch != nullptr) {
            CollectNextStateMapFromStmt(*node.else_branch, sig_map, next_to_state,
                                        seq_written_sigs);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& item : node.items) {
            if (item.body != nullptr) {
              CollectNextStateMapFromStmt(*item.body, sig_map, next_to_state, seq_written_sigs);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::ForIrStmt> ||
                             std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt>) {
          if (node.body != nullptr) {
            CollectNextStateMapFromStmt(*node.body, sig_map, next_to_state, seq_written_sigs);
          }
        }
      },
      stmt.node);
}

// Extracts known constant target state encodings from a literal or nested ternary expression.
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

// Collects all constant target state values assigned to `state_sig` or any of its
// combinational `next_state_sigs` inside a single `case (state)` arm body.
void CollectTargetStateAssignments(const ir::IrStmt& stmt, std::span<const SignalId> sig_map,
                                   SignalId state_sig,
                                   const std::unordered_set<size_t>& next_state_sigs,
                                   std::vector<uint64_t>& dst_vals) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            if (s != nullptr) {
              CollectTargetStateAssignments(*s, sig_map, state_sig, next_state_sigs, dst_vals);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&node.lhs.target);
              sl != nullptr && node.rhs != nullptr) {
            const SignalId dst = ir::ResolveTemplateSignal(sl->signal, sig_map);
            if (dst.IsValid() && (dst == state_sig || next_state_sigs.contains(dst.Index()))) {
              CollectConstExprTargets(*node.rhs, dst_vals);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (node.then_branch != nullptr) {
            CollectTargetStateAssignments(*node.then_branch, sig_map, state_sig, next_state_sigs,
                                          dst_vals);
          }
          if (node.else_branch != nullptr) {
            CollectTargetStateAssignments(*node.else_branch, sig_map, state_sig, next_state_sigs,
                                          dst_vals);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& item : node.items) {
            if (item.body != nullptr) {
              CollectTargetStateAssignments(*item.body, sig_map, state_sig, next_state_sigs,
                                            dst_vals);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::ForIrStmt> ||
                             std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt>) {
          if (node.body != nullptr) {
            CollectTargetStateAssignments(*node.body, sig_map, state_sig, next_state_sigs,
                                          dst_vals);
          }
        }
      },
      stmt.node);
}

// Recursively collects all `CaseIrStmt` nodes reachable within an RTL process body.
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

}  // namespace

void CodeCoverageCollector::DetectFsms(const ir::SimDesign& design) {
  // 1. Identify sequential state registers & `state <= next_state` pairs.
  std::unordered_map<size_t, SignalId> next_to_state;
  std::unordered_set<size_t> seq_written_sigs;
  for (const ir::SimProcess& proc : design.processes) {
    const ir::IrStmt* body = design.ProcessBody(proc);
    if ((proc.kind == ir::SimProcessKind::kAlwaysFf || proc.kind == ir::SimProcessKind::kAlways) &&
        body != nullptr) {
      CollectNextStateMapFromStmt(*body, design.ProcessSigTable(proc), next_to_state,
                                  seq_written_sigs);
    }
  }

  // Group all `next_state` signals belonging to each state register.
  std::unordered_map<size_t, std::unordered_set<size_t>> state_to_nexts;
  for (const auto& [ns_idx, st_sig] : next_to_state) {
    state_to_nexts[st_sig.Index()].insert(ns_idx);
  }

  // 2. Collect all `case (state_sig)` blocks across RTL processes.
  struct CaseEntry {
    const ir::CaseIrStmt* cs = nullptr;
    std::span<const SignalId> sig_map;
  };
  std::map<size_t, std::vector<CaseEntry>> cases_by_sig;
  for (const ir::SimProcess& proc : design.processes) {
    const ir::IrStmt* body = design.ProcessBody(proc);
    if (body == nullptr) {
      continue;
    }
    if (proc.kind == ir::SimProcessKind::kAlwaysComb ||
        proc.kind == ir::SimProcessKind::kAlwaysFf || proc.kind == ir::SimProcessKind::kAlways ||
        proc.kind == ir::SimProcessKind::kAlwaysLatch) {
      const auto sig_map = design.ProcessSigTable(proc);
      std::vector<const ir::CaseIrStmt*> found;
      CollectCaseStmts(*body, found);
      for (const ir::CaseIrStmt* cs : found) {
        if (cs->selector == nullptr) {
          continue;
        }
        if (const auto* sr = std::get_if<ir::SignalReadExpr>(&cs->selector->node); sr != nullptr) {
          const SignalId sel = ir::ResolveTemplateSignal(sr->signal, sig_map);
          if (sel.IsValid()) {
            cases_by_sig[sel.Index()].push_back(CaseEntry{.cs = cs, .sig_map = sig_map});
          }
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
      for (const CaseEntry& ce : cs_list) {
        for (const ir::CaseIrItem& item : ce.cs->items) {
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
    for (const CaseEntry& ce : cs_list) {
      for (const ir::CaseIrItem& item : ce.cs->items) {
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
        CollectTargetStateAssignments(*item.body, ce.sig_map, meta.id, next_sigs, dst_vals);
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
      fm.trans_idx_by_key.emplace(detail::PackTransKey(from_v, to_v), tidx);
    }

    const auto fidx = static_cast<int32_t>(fsms_.size());
    fsms_.push_back(std::move(fm));
    fsm_idx_by_sig_[sig_idx] = fidx;
  }
}

}  // namespace svpp::sim
