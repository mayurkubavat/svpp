#include <fmt/format.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <unordered_set>

#include "svpp/sim/code_coverage.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] double ComputePctLocal(uint64_t covered, uint64_t total) noexcept {
  if (total == 0u) {
    return 0.0;
  }
  return (100.0 * static_cast<double>(covered)) / static_cast<double>(total);
}

[[nodiscard]] bool IsExprSideEffectFree(const ir::IrExpr& expr) noexcept {
  return std::visit(
      [](const auto& node) -> bool {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr> || std::is_same_v<T, ir::StringConstExpr> ||
                      std::is_same_v<T, ir::SignalReadExpr> ||
                      std::is_same_v<T, ir::LocalReadExpr>) {
          return true;
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          if (node.op == ir::IrUnaryOp::kPostInc || node.op == ir::IrUnaryOp::kPreInc ||
              node.op == ir::IrUnaryOp::kPostDec || node.op == ir::IrUnaryOp::kPreDec) {
            return false;
          }
          return node.operand != nullptr && IsExprSideEffectFree(*node.operand);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          return node.lhs != nullptr && node.rhs != nullptr && IsExprSideEffectFree(*node.lhs) &&
                 IsExprSideEffectFree(*node.rhs);
        } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
          return node.cond != nullptr && node.then_expr != nullptr && node.else_expr != nullptr &&
                 IsExprSideEffectFree(*node.cond) && IsExprSideEffectFree(*node.then_expr) &&
                 IsExprSideEffectFree(*node.else_expr);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          return node.base != nullptr && IsExprSideEffectFree(*node.base) &&
                 (node.lsb_expr == nullptr || IsExprSideEffectFree(*node.lsb_expr));
        } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
          return node.operand != nullptr && IsExprSideEffectFree(*node.operand);
        } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                             std::is_same_v<T, ir::ReplicateIrExpr>) {
          for (const ir::IrExprPtr& p : node.parts) {
            if (p != nullptr && !IsExprSideEffectFree(*p)) {
              return false;
            }
          }
          return true;
        } else {
          return false;
        }
      },
      expr.node);
}

[[nodiscard]] std::string ShortSignalName(const ir::SimDesign& design, SignalId sig) {
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return "?";
  }
  const std::string& fp = design.signals[sig.Index()].full_path;
  const size_t dot = fp.rfind('.');
  return (dot == std::string::npos) ? fp : fp.substr(dot + 1u);
}

[[nodiscard]] std::string FormatIrExprShort(const ir::SimDesign& design, const ir::IrExpr& expr,
                                            uint32_t depth = 0u) {
  if (depth > 6u) {
    return "...";
  }
  return std::visit(
      [&](const auto& node) -> std::string {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstExpr>) {
          return node.value.FormatCompactSv();
        } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
          return ShortSignalName(design, node.signal);
        } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
          return fmt::format("local#{}", node.slot);
        } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
          const char* op = "?";
          switch (node.op) {
            case ir::IrUnaryOp::kLogNot:
              op = "!";
              break;
            case ir::IrUnaryOp::kBitNot:
              op = "~";
              break;
            case ir::IrUnaryOp::kRedAnd:
              op = "&";
              break;
            case ir::IrUnaryOp::kRedOr:
              op = "|";
              break;
            case ir::IrUnaryOp::kRedXor:
              op = "^";
              break;
            case ir::IrUnaryOp::kMinus:
              op = "-";
              break;
            default:
              op = "";
              break;
          }
          const std::string sub =
              node.operand != nullptr ? FormatIrExprShort(design, *node.operand, depth + 1u) : "?";
          return fmt::format("{}{}", op, sub);
        } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
          const char* op = "?";
          switch (node.op) {
            case ir::IrBinaryOp::kLogAnd:
              op = "&&";
              break;
            case ir::IrBinaryOp::kLogOr:
              op = "||";
              break;
            case ir::IrBinaryOp::kImplies:
              op = "->";
              break;
            case ir::IrBinaryOp::kIff:
              op = "<->";
              break;
            case ir::IrBinaryOp::kEq:
              op = "==";
              break;
            case ir::IrBinaryOp::kNeq:
              op = "!=";
              break;
            case ir::IrBinaryOp::kCaseEq:
              op = "===";
              break;
            case ir::IrBinaryOp::kCaseNeq:
              op = "!==";
              break;
            case ir::IrBinaryOp::kLt:
              op = "<";
              break;
            case ir::IrBinaryOp::kLe:
              op = "<=";
              break;
            case ir::IrBinaryOp::kGt:
              op = ">";
              break;
            case ir::IrBinaryOp::kGe:
              op = ">=";
              break;
            case ir::IrBinaryOp::kBitAnd:
              op = "&";
              break;
            case ir::IrBinaryOp::kBitOr:
              op = "|";
              break;
            case ir::IrBinaryOp::kBitXor:
              op = "^";
              break;
            case ir::IrBinaryOp::kAdd:
              op = "+";
              break;
            case ir::IrBinaryOp::kSub:
              op = "-";
              break;
            default:
              op = "op";
              break;
          }
          const std::string l =
              node.lhs != nullptr ? FormatIrExprShort(design, *node.lhs, depth + 1u) : "?";
          const std::string r =
              node.rhs != nullptr ? FormatIrExprShort(design, *node.rhs, depth + 1u) : "?";
          return fmt::format("({} {} {})", l, op, r);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          const std::string b =
              node.base != nullptr ? FormatIrExprShort(design, *node.base, depth + 1u) : "?";
          if (node.width == 1u && node.lsb_expr != nullptr) {
            return fmt::format("{}[{}]", b, FormatIrExprShort(design, *node.lsb_expr, depth + 1u));
          }
          return fmt::format("{}[...]", b);
        } else {
          return "expr";
        }
      },
      expr.node);
}

void CollectDecisionAtoms(const ir::IrExpr& expr, std::vector<const ir::IrExpr*>& atoms) {
  if (atoms.size() >= CodeCoverageCollector::kMaxMcdcAtoms) {
    return;
  }
  if (const auto* bin = std::get_if<ir::BinaryIrExpr>(&expr.node); bin != nullptr) {
    if (bin->op == ir::IrBinaryOp::kLogAnd || bin->op == ir::IrBinaryOp::kLogOr ||
        bin->op == ir::IrBinaryOp::kImplies || bin->op == ir::IrBinaryOp::kIff) {
      if (bin->lhs != nullptr) {
        CollectDecisionAtoms(*bin->lhs, atoms);
      }
      if (bin->rhs != nullptr) {
        CollectDecisionAtoms(*bin->rhs, atoms);
      }
      return;
    }
  }
  if (const auto* un = std::get_if<ir::UnaryIrExpr>(&expr.node);
      un != nullptr && un->op == ir::IrUnaryOp::kLogNot && un->operand != nullptr) {
    CollectDecisionAtoms(*un->operand, atoms);
    return;
  }
  atoms.push_back(&expr);
}

[[nodiscard]] uint64_t PackCondRowKey(uint32_t bits, uint32_t mask, bool decision) noexcept {
  return (uint64_t{1} << 63u) | (static_cast<uint64_t>(decision ? 1u : 0u) << 24u) |
         ((static_cast<uint64_t>(mask) & 0xFFFULL) << 12u) |
         (static_cast<uint64_t>(bits) & 0xFFFULL);
}

[[nodiscard]] std::string StripScopePrefix(std::string_view full_path, std::string_view scope) {
  if (!scope.empty() && full_path.size() > scope.size() && full_path.starts_with(scope) &&
      full_path[scope.size()] == '.') {
    return std::string(full_path.substr(scope.size() + 1u));
  }
  return std::string(full_path);
}

}  // namespace

void ComputeMcdcCoverage(ConditionCovItem& item) {
  item.covered_cond_bins = 0u;
  item.total_cond_bins = 0u;
  item.covered_mcdc_atoms = 0u;
  item.total_mcdc_atoms = 0u;

  const size_t n_atoms = item.atoms.size();
  for (size_t i = 0; i < n_atoms; ++i) {
    ConditionAtomCov& atom = item.atoms[i];
    atom.mcdc_covered = false;
    atom.mcdc_pair_row_a = 0u;
    atom.mcdc_pair_row_b = 0u;
    if (atom.excluded) {
      continue;
    }
    item.total_cond_bins += 2u;
    if (atom.true_hits > 0u) {
      ++item.covered_cond_bins;
    }
    if (atom.false_hits > 0u) {
      ++item.covered_cond_bins;
    }
    ++item.total_mcdc_atoms;

    // Search observed rows for an MC/DC independence pair for atom `i`:
    //   - Row A and Row B have opposite decision outcomes (`a.decision != b.decision`)
    //   - Atom `i` is known in both rows and flips (`bit_i(a) != bit_i(b)`)
    //   - Every other atom `j != i` known in both rows has identical value (`bit_j(a) ==
    //   bit_j(b)`),
    //     and we prefer Unique-Cause pairs where every other atom is known in both rows.
    const uint32_t atom_bit = uint32_t{1} << i;
    const uint32_t all_other_mask =
        ((n_atoms >= 32u ? ~uint32_t{0} : ((uint32_t{1} << n_atoms) - 1u)) & ~atom_bit);

    bool found = false;
    uint32_t best_a = 0u;
    uint32_t best_b = 0u;
    for (size_t a = 0; a < item.eval_rows.size() && !found; ++a) {
      const ConditionEvalRow& ra = item.eval_rows[a];
      if (ra.hits == 0u || (ra.mask & atom_bit) == 0u) {
        continue;
      }
      for (size_t b = a + 1u; b < item.eval_rows.size(); ++b) {
        const ConditionEvalRow& rb = item.eval_rows[b];
        if (rb.hits == 0u || (rb.mask & atom_bit) == 0u || ra.decision == rb.decision) {
          continue;
        }
        if (((ra.bits ^ rb.bits) & atom_bit) == 0u) {
          continue;  // Atom `i` did not flip.
        }
        // Check that all other atoms held fixed (Unique-Cause for known atoms; masked atoms
        // tolerated only when an impure RHS could not be probed).
        const uint32_t both_other_known = ra.mask & rb.mask & all_other_mask;
        if (((ra.bits ^ rb.bits) & both_other_known) != 0u) {
          continue;
        }
        // If all other atoms are known in both rows, exact Unique-Cause independence pair!
        if (both_other_known == all_other_mask ||
            ((ra.mask & all_other_mask) == (rb.mask & all_other_mask))) {
          found = true;
          best_a = static_cast<uint32_t>(a);
          best_b = static_cast<uint32_t>(b);
          break;
        }
      }
    }
    if (found) {
      atom.mcdc_covered = true;
      atom.mcdc_pair_row_a = best_a;
      atom.mcdc_pair_row_b = best_b;
      ++item.covered_mcdc_atoms;
    }
  }

  item.cond_pct = ComputePctLocal(item.covered_cond_bins, item.total_cond_bins);
  item.mcdc_pct = ComputePctLocal(item.covered_mcdc_atoms, item.total_mcdc_atoms);
}

void CodeCoverageCollector::RegisterConditionSite(
    const ir::SimDesign& design, const ir::IrExpr& expr, std::string_view scope_path,
    std::string_view module_name, std::string_view kind, std::string_view expr_text) {
  if (cond_by_ptr_.contains(&expr)) {
    return;
  }
  std::vector<const ir::IrExpr*> raw_atoms;
  CollectDecisionAtoms(expr, raw_atoms);
  if (raw_atoms.empty()) {
    return;
  }

  const size_t cidx = conditions_.size();
  conditions_.emplace_back();
  ConditionSiteMeta& cm = conditions_.back();
  cm.file_id = expr.loc.file;
  cm.line = expr.loc.line;
  cm.scope = std::string(scope_path);
  cm.module_name = std::string(module_name);
  cm.kind = std::string(kind);
  cm.expr = expr_text.empty() ? FormatIrExprShort(design, expr) : std::string(expr_text);
  cm.atom_refs.reserve(raw_atoms.size());
  cm.atoms.reserve(raw_atoms.size());
  for (const ir::IrExpr* a : raw_atoms) {
    cm.atom_refs.push_back(ConditionAtomRef{.expr = a, .is_pure = IsExprSideEffectFree(*a)});
    cm.atoms.push_back(ConditionAtomMeta{
        .expr = FormatIrExprShort(design, *a),
        .true_counter_idx = AllocCounter(),
        .false_counter_idx = AllocCounter(),
    });
  }
  cond_by_ptr_.emplace(&expr, cidx);
}

std::span<const ConditionAtomRef> CodeCoverageCollector::GetConditionAtoms(
    const ir::IrExpr* cond_expr) const noexcept {
  if (cond_expr == nullptr) {
    return {};
  }
  const auto it = cond_by_ptr_.find(cond_expr);
  if (it == cond_by_ptr_.end()) {
    return {};
  }
  return conditions_[it->second].atom_refs;
}

void CodeCoverageCollector::RecordConditionEval(const ir::IrExpr* cond_expr, uint32_t bits,
                                                uint32_t mask, bool decision) noexcept {
  if (cond_expr == nullptr) {
    return;
  }
  const auto it = cond_by_ptr_.find(cond_expr);
  if (it == cond_by_ptr_.end()) {
    return;
  }
  ConditionSiteMeta& cm = conditions_[it->second];
  for (size_t i = 0; i < cm.atoms.size(); ++i) {
    if (((mask >> i) & 1u) != 0u) {
      const bool t = ((bits >> i) & 1u) != 0u;
      counters_[t ? cm.atoms[i].true_counter_idx : cm.atoms[i].false_counter_idx].fetch_add(
          1u, std::memory_order_relaxed);
    }
  }

  // Lock-free linear-probed truth-table row insertion.
  const uint64_t packed = PackCondRowKey(bits, mask, decision);
  const size_t start =
      static_cast<size_t>((packed * 11400714819323198485ULL) >> 58u) & (kCondRowTableSlots - 1u);
  for (size_t probe = 0; probe < kCondRowTableSlots; ++probe) {
    CondRowSlot& slot = cm.row_table[(start + probe) & (kCondRowTableSlots - 1u)];
    uint64_t cur = slot.key.load(std::memory_order_acquire);
    if (cur == packed) {
      slot.count.fetch_add(1u, std::memory_order_relaxed);
      return;
    }
    if (cur == 0u) {
      if (slot.key.compare_exchange_strong(cur, packed, std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
        slot.count.fetch_add(1u, std::memory_order_relaxed);
        return;
      }
      if (cur == packed) {
        slot.count.fetch_add(1u, std::memory_order_relaxed);
        return;
      }
    }
  }
  // Exact order-independent overflow storage when more than 64 distinct truth rows occur.
  std::lock_guard<std::mutex> lk(cm.overflow_mu);
  cm.overflow_rows[packed] += 1u;
}

void RecomputeCodeCoverageSummaries(CodeCoverageReport& rep) {
  rep.line_summary = {};
  rep.branch_summary = {};
  rep.condition_summary = {};
  rep.mcdc_summary = {};
  rep.toggle_summary = {};
  rep.fsm_state_summary = {};
  rep.fsm_transition_summary = {};

  // 1. Line summary
  for (const LineCovItem& l : rep.lines) {
    if (l.excluded) {
      ++rep.line_summary.excluded;
      continue;
    }
    ++rep.line_summary.total;
    if (l.hits > 0u) {
      ++rep.line_summary.covered;
    }
  }
  rep.line_summary.pct = ComputePctLocal(rep.line_summary.covered, rep.line_summary.total);

  // 2. Branch summary
  for (const BranchCovItem& b : rep.branches) {
    for (const BranchArmCov& a : b.arms) {
      if (a.excluded) {
        ++rep.branch_summary.excluded;
        continue;
      }
      ++rep.branch_summary.total;
      if (a.hits > 0u) {
        ++rep.branch_summary.covered;
      }
    }
  }
  rep.branch_summary.pct = ComputePctLocal(rep.branch_summary.covered, rep.branch_summary.total);

  // 3. Condition & MC/DC summary
  for (ConditionCovItem& c : rep.conditions) {
    ComputeMcdcCoverage(c);
    rep.condition_summary.covered += c.covered_cond_bins;
    rep.condition_summary.total += c.total_cond_bins;
    rep.mcdc_summary.covered += c.covered_mcdc_atoms;
    rep.mcdc_summary.total += c.total_mcdc_atoms;
    for (const ConditionAtomCov& a : c.atoms) {
      if (a.excluded) {
        rep.condition_summary.excluded += 2u;
        ++rep.mcdc_summary.excluded;
      }
    }
  }
  rep.condition_summary.pct =
      ComputePctLocal(rep.condition_summary.covered, rep.condition_summary.total);
  rep.mcdc_summary.pct = ComputePctLocal(rep.mcdc_summary.covered, rep.mcdc_summary.total);

  // 4. Toggle summary (2-state strict vs 4-state mode)
  for (ToggleSignalCov& ts : rep.toggles) {
    ts.covered_bins = 0u;
    ts.total_bins = 0u;
    ts.excluded_bins = 0u;
    for (const ToggleBitCov& tb : ts.bits) {
      if (tb.excluded_01) {
        ++ts.excluded_bins;
      } else {
        ++ts.total_bins;
        if (tb.rise_01 > 0u) {
          ++ts.covered_bins;
        }
      }
      if (tb.excluded_10) {
        ++ts.excluded_bins;
      } else {
        ++ts.total_bins;
        if (tb.fall_10 > 0u) {
          ++ts.covered_bins;
        }
      }
      if (!rep.strict_2state_toggle) {
        ts.total_bins += 4u;
        if (tb.to_x > 0u) {
          ++ts.covered_bins;
        }
        if (tb.from_x > 0u) {
          ++ts.covered_bins;
        }
        if (tb.to_z > 0u) {
          ++ts.covered_bins;
        }
        if (tb.from_z > 0u) {
          ++ts.covered_bins;
        }
      }
    }
    ts.pct = ComputePctLocal(ts.covered_bins, ts.total_bins);
    rep.toggle_summary.covered += ts.covered_bins;
    rep.toggle_summary.total += ts.total_bins;
    rep.toggle_summary.excluded += ts.excluded_bins;
  }
  rep.toggle_summary.pct = ComputePctLocal(rep.toggle_summary.covered, rep.toggle_summary.total);

  // 5. FSM summary
  for (FsmCovItem& fi : rep.fsms) {
    fi.covered_states = 0u;
    fi.total_states = 0u;
    fi.excluded_states = 0u;
    for (const FsmStateCov& s : fi.states) {
      if (s.excluded) {
        ++fi.excluded_states;
        continue;
      }
      ++fi.total_states;
      if (s.hits > 0u) {
        ++fi.covered_states;
      }
    }
    fi.covered_transitions = 0u;
    fi.total_transitions = 0u;
    fi.excluded_transitions = 0u;
    for (const FsmTransitionCov& tr : fi.transitions) {
      if (tr.excluded) {
        ++fi.excluded_transitions;
        continue;
      }
      ++fi.total_transitions;
      if (tr.hits > 0u) {
        ++fi.covered_transitions;
      }
    }
    fi.state_pct = ComputePctLocal(fi.covered_states, fi.total_states);
    fi.transition_pct = ComputePctLocal(fi.covered_transitions, fi.total_transitions);
    rep.fsm_state_summary.covered += fi.covered_states;
    rep.fsm_state_summary.total += fi.total_states;
    rep.fsm_state_summary.excluded += fi.excluded_states;
    rep.fsm_transition_summary.covered += fi.covered_transitions;
    rep.fsm_transition_summary.total += fi.total_transitions;
    rep.fsm_transition_summary.excluded += fi.excluded_transitions;
  }
  rep.fsm_state_summary.pct =
      ComputePctLocal(rep.fsm_state_summary.covered, rep.fsm_state_summary.total);
  rep.fsm_transition_summary.pct =
      ComputePctLocal(rep.fsm_transition_summary.covered, rep.fsm_transition_summary.total);

  // 6. Per-module union rollup across all instances of each `module_name`.
  struct ModAccum {
    std::set<std::string> instances;
    std::map<std::pair<std::string, uint32_t>, std::pair<uint64_t, bool>> lines;
    std::map<std::tuple<std::string, uint32_t, std::string, uint32_t>, std::pair<uint64_t, bool>>
        branches;
    std::map<std::tuple<std::string, uint32_t, std::string>, ConditionCovItem> conds;
    std::map<std::pair<std::string, uint32_t>, ToggleBitCov> toggles;
    std::map<std::pair<std::string, uint64_t>, std::pair<uint64_t, bool>> fsm_states;
    std::map<std::tuple<std::string, uint64_t, uint64_t>, std::pair<uint64_t, bool>> fsm_trans;
  };
  std::map<std::string, ModAccum> by_mod;

  for (const LineCovItem& l : rep.lines) {
    if (l.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[l.module_name];
    if (!l.scope.empty()) {
      m.instances.insert(l.scope);
    }
    auto& entry = m.lines[{l.file, l.line}];
    if (entry.first == 0u && !entry.second) {
      entry.second = l.excluded;
    } else {
      entry.second = entry.second && l.excluded;
    }
    entry.first += l.hits;
  }
  for (const BranchCovItem& b : rep.branches) {
    if (b.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[b.module_name];
    if (!b.scope.empty()) {
      m.instances.insert(b.scope);
    }
    for (const BranchArmCov& a : b.arms) {
      const auto key = std::make_tuple(b.file, b.line, b.kind, a.index);
      auto it = m.branches.find(key);
      if (it == m.branches.end()) {
        m.branches.emplace(key, std::make_pair(a.hits, a.excluded));
      } else {
        it->second.first += a.hits;
        it->second.second = it->second.second && a.excluded;
      }
    }
  }
  for (const ConditionCovItem& c : rep.conditions) {
    if (c.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[c.module_name];
    if (!c.scope.empty()) {
      m.instances.insert(c.scope);
    }
    const auto key = std::make_tuple(c.file, c.line, c.expr);
    auto it = m.conds.find(key);
    if (it == m.conds.end()) {
      m.conds.emplace(key, c);
    } else {
      ConditionCovItem& dst = it->second;
      for (size_t i = 0; i < std::min(dst.atoms.size(), c.atoms.size()); ++i) {
        dst.atoms[i].true_hits += c.atoms[i].true_hits;
        dst.atoms[i].false_hits += c.atoms[i].false_hits;
        dst.atoms[i].excluded = dst.atoms[i].excluded && c.atoms[i].excluded;
      }
      for (const ConditionEvalRow& r : c.eval_rows) {
        bool merged = false;
        for (ConditionEvalRow& dr : dst.eval_rows) {
          if (dr.bits == r.bits && dr.mask == r.mask && dr.decision == r.decision) {
            dr.hits += r.hits;
            merged = true;
            break;
          }
        }
        if (!merged) {
          dst.eval_rows.push_back(r);
        }
      }
    }
  }
  for (const ToggleSignalCov& ts : rep.toggles) {
    if (ts.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[ts.module_name];
    if (!ts.scope.empty()) {
      m.instances.insert(ts.scope);
    }
    const std::string rel = StripScopePrefix(ts.full_path, ts.scope);
    for (const ToggleBitCov& tb : ts.bits) {
      const auto key = std::make_pair(rel, tb.bit);
      auto it = m.toggles.find(key);
      if (it == m.toggles.end()) {
        m.toggles.emplace(key, tb);
      } else {
        it->second.rise_01 += tb.rise_01;
        it->second.fall_10 += tb.fall_10;
        it->second.to_x += tb.to_x;
        it->second.from_x += tb.from_x;
        it->second.to_z += tb.to_z;
        it->second.from_z += tb.from_z;
        it->second.excluded_01 = it->second.excluded_01 && tb.excluded_01;
        it->second.excluded_10 = it->second.excluded_10 && tb.excluded_10;
      }
    }
  }
  for (const FsmCovItem& fi : rep.fsms) {
    if (fi.module_name.empty()) {
      continue;
    }
    auto& m = by_mod[fi.module_name];
    if (!fi.scope.empty()) {
      m.instances.insert(fi.scope);
    }
    const std::string rel = StripScopePrefix(fi.full_path, fi.scope);
    for (const FsmStateCov& s : fi.states) {
      const auto key = std::make_pair(rel, s.value);
      auto it = m.fsm_states.find(key);
      if (it == m.fsm_states.end()) {
        m.fsm_states.emplace(key, std::make_pair(s.hits, s.excluded));
      } else {
        it->second.first += s.hits;
        it->second.second = it->second.second && s.excluded;
      }
    }
    for (const FsmTransitionCov& tr : fi.transitions) {
      const auto key = std::make_tuple(rel, tr.from_val, tr.to_val);
      auto it = m.fsm_trans.find(key);
      if (it == m.fsm_trans.end()) {
        m.fsm_trans.emplace(key, std::make_pair(tr.hits, tr.excluded));
      } else {
        it->second.first += tr.hits;
        it->second.second = it->second.second && tr.excluded;
      }
    }
  }

  rep.modules.clear();
  rep.modules.reserve(by_mod.size());
  for (auto& [mname, ma] : by_mod) {
    ModuleCodeCovSummary ms;
    ms.module_name = mname;
    ms.instance_count = static_cast<uint32_t>(std::max<size_t>(1u, ma.instances.size()));
    for (const auto& [k, v] : ma.lines) {
      (void)k;
      if (v.second) {
        ++ms.line_summary.excluded;
      } else {
        ++ms.line_summary.total;
        if (v.first > 0u) {
          ++ms.line_summary.covered;
        }
      }
    }
    ms.line_summary.pct = ComputePctLocal(ms.line_summary.covered, ms.line_summary.total);

    for (const auto& [k, v] : ma.branches) {
      (void)k;
      if (v.second) {
        ++ms.branch_summary.excluded;
      } else {
        ++ms.branch_summary.total;
        if (v.first > 0u) {
          ++ms.branch_summary.covered;
        }
      }
    }
    ms.branch_summary.pct = ComputePctLocal(ms.branch_summary.covered, ms.branch_summary.total);

    for (auto& [k, ci] : ma.conds) {
      (void)k;
      ComputeMcdcCoverage(ci);
      ms.condition_summary.covered += ci.covered_cond_bins;
      ms.condition_summary.total += ci.total_cond_bins;
      ms.mcdc_summary.covered += ci.covered_mcdc_atoms;
      ms.mcdc_summary.total += ci.total_mcdc_atoms;
    }
    ms.condition_summary.pct =
        ComputePctLocal(ms.condition_summary.covered, ms.condition_summary.total);
    ms.mcdc_summary.pct = ComputePctLocal(ms.mcdc_summary.covered, ms.mcdc_summary.total);

    for (const auto& [k, tb] : ma.toggles) {
      (void)k;
      if (tb.excluded_01) {
        ++ms.toggle_summary.excluded;
      } else {
        ++ms.toggle_summary.total;
        if (tb.rise_01 > 0u) {
          ++ms.toggle_summary.covered;
        }
      }
      if (tb.excluded_10) {
        ++ms.toggle_summary.excluded;
      } else {
        ++ms.toggle_summary.total;
        if (tb.fall_10 > 0u) {
          ++ms.toggle_summary.covered;
        }
      }
      if (!rep.strict_2state_toggle) {
        ms.toggle_summary.total += 4u;
        if (tb.to_x > 0u) {
          ++ms.toggle_summary.covered;
        }
        if (tb.from_x > 0u) {
          ++ms.toggle_summary.covered;
        }
        if (tb.to_z > 0u) {
          ++ms.toggle_summary.covered;
        }
        if (tb.from_z > 0u) {
          ++ms.toggle_summary.covered;
        }
      }
    }
    ms.toggle_summary.pct = ComputePctLocal(ms.toggle_summary.covered, ms.toggle_summary.total);

    for (const auto& [k, v] : ma.fsm_states) {
      (void)k;
      if (v.second) {
        ++ms.fsm_state_summary.excluded;
      } else {
        ++ms.fsm_state_summary.total;
        if (v.first > 0u) {
          ++ms.fsm_state_summary.covered;
        }
      }
    }
    ms.fsm_state_summary.pct =
        ComputePctLocal(ms.fsm_state_summary.covered, ms.fsm_state_summary.total);

    for (const auto& [k, v] : ma.fsm_trans) {
      (void)k;
      if (v.second) {
        ++ms.fsm_transition_summary.excluded;
      } else {
        ++ms.fsm_transition_summary.total;
        if (v.first > 0u) {
          ++ms.fsm_transition_summary.covered;
        }
      }
    }
    ms.fsm_transition_summary.pct =
        ComputePctLocal(ms.fsm_transition_summary.covered, ms.fsm_transition_summary.total);

    double msum = 0.0;
    uint32_t mactive = 0u;
    for (const CodeCovMetricSummary* m :
         {&ms.line_summary, &ms.branch_summary, &ms.condition_summary, &ms.mcdc_summary,
          &ms.toggle_summary, &ms.fsm_state_summary, &ms.fsm_transition_summary}) {
      if (m->total > 0u) {
        msum += m->pct;
        ++mactive;
      }
    }
    ms.overall_pct = mactive > 0u ? (msum / static_cast<double>(mactive)) : 0.0;
    rep.modules.push_back(std::move(ms));
  }

  // 7. Overall score = arithmetic mean of active metrics (categories with total > 0).
  double pct_sum = 0.0;
  uint32_t active_metrics = 0u;
  for (const CodeCovMetricSummary* ms :
       {&rep.line_summary, &rep.branch_summary, &rep.condition_summary, &rep.mcdc_summary,
        &rep.toggle_summary, &rep.fsm_state_summary, &rep.fsm_transition_summary}) {
    if (ms->total > 0u) {
      pct_sum += ms->pct;
      ++active_metrics;
    }
  }
  rep.overall_pct = (active_metrics > 0u) ? (pct_sum / static_cast<double>(active_metrics)) : 0.0;
}

}  // namespace svpp::sim
