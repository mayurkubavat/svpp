// =============================================================================
// code_coverage_mcdc.cpp — Condition & Unique-Cause MC/DC Instrumentation/Eval
// =============================================================================

/// @file code_coverage_mcdc.cpp
/// @brief Decision atom extraction, side-effect purity analysis, lock-free
///        truth-table observation recording, and Unique-Cause MC/DC
///        independence pair evaluation (`ComputeMcdcCoverage`).
///
/// Safety & Concurrency Invariants:
///   - `CollectDecisionAtoms` flattens `&&`, `||`, `->`, `<->`, and `!` trees
///     up to `CodeCoverageCollector::kMaxMcdcAtoms` (12) atomic leaves.
///   - `RecordConditionEval` inserts packed 64-bit truth-table keys into a
///     64-slot lock-free linear-probed open-addressing table using CAS with
///     `acq_rel`/`acquire`, overflowing deterministically into a mutex-guarded
///     map if more than 64 distinct rows occur.
///   - Both `ComputeMcdcCoverage` and `RecordConditionEval` guard bit-shift
///     indices strictly `< 32` so programmatically populated or deserialized
///     items with `>= 32` atoms never trigger 32-bit shift UB.

#include <fmt/format.h>

#include <algorithm>
#include <string>
#include <vector>

#include "code_coverage_internal.hpp"
#include "svpp/sim/code_coverage.hpp"

namespace svpp::sim {

namespace {

// Returns true iff evaluating `expr` has no observable simulation side effects
// (safe to probe even when short-circuit evaluation skipped the RHS).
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

[[nodiscard]] std::string ShortSignalName(const ir::SimDesign& design, SignalId sig,
                                          std::span<const SignalId> sig_map = {}) {
  sig = ir::ResolveTemplateSignal(sig, sig_map);
  if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
    return "?";
  }
  const std::string& fp = design.signals[sig.Index()].full_path;
  const size_t dot = fp.rfind('.');
  return (dot == std::string::npos) ? fp : fp.substr(dot + 1u);
}

// Formats a concise human-readable expression label bounded to depth 6.
[[nodiscard]] std::string FormatIrExprShort(const ir::SimDesign& design, const ir::IrExpr& expr,
                                            std::span<const SignalId> sig_map = {},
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
          return ShortSignalName(design, node.signal, sig_map);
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
          const std::string sub = node.operand != nullptr ? FormatIrExprShort(design, *node.operand,
                                                                              sig_map, depth + 1u)
                                                          : "?";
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
              node.lhs != nullptr ? FormatIrExprShort(design, *node.lhs, sig_map, depth + 1u) : "?";
          const std::string r =
              node.rhs != nullptr ? FormatIrExprShort(design, *node.rhs, sig_map, depth + 1u) : "?";
          return fmt::format("({} {} {})", l, op, r);
        } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
          const std::string b = node.base != nullptr
                                    ? FormatIrExprShort(design, *node.base, sig_map, depth + 1u)
                                    : "?";
          if (node.width == 1u && node.lsb_expr != nullptr) {
            return fmt::format("{}[{}]", b,
                               FormatIrExprShort(design, *node.lsb_expr, sig_map, depth + 1u));
          }
          return fmt::format("{}[...]", b);
        } else {
          return "expr";
        }
      },
      expr.node);
}

// Flattens logical boolean connectives into leaf decision atoms (capped at `kMaxMcdcAtoms`).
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

}  // namespace

void ComputeMcdcCoverage(ConditionCovItem& item) {
  item.covered_cond_bins = 0u;
  item.total_cond_bins = 0u;
  item.covered_mcdc_atoms = 0u;
  item.total_mcdc_atoms = 0u;

  const size_t n_atoms = item.atoms.size();
  const uint32_t all_atoms_mask =
      (n_atoms >= 32u) ? ~uint32_t{0} : ((uint32_t{1} << static_cast<uint32_t>(n_atoms)) - 1u);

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

    // Truth-table bitmasks (`ConditionEvalRow::bits` / `mask`) are 32 bits wide;
    // guard `i < 32u` to avoid 32-bit shift UB on oversized atom vectors.
    if (i >= 32u) {
      continue;
    }

    // Search observed rows for an MC/DC independence pair for atom `i`:
    //   - Row A and Row B have opposite decision outcomes (`a.decision != b.decision`)
    //   - Atom `i` is known in both rows and flips (`bit_i(a) != bit_i(b)`)
    //   - Every other atom `j != i` known in both rows has identical value (`bit_j(a) ==
    //     bit_j(b)`), and we require matching known masks across all other atoms.
    const uint32_t atom_bit = uint32_t{1} << static_cast<uint32_t>(i);
    const uint32_t all_other_mask = all_atoms_mask & ~atom_bit;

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
        // If all other atoms are known in both rows (or identical masked subset), pair found.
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

  item.cond_pct = detail::ComputeCovPct(item.covered_cond_bins, item.total_cond_bins);
  item.mcdc_pct = detail::ComputeCovPct(item.covered_mcdc_atoms, item.total_mcdc_atoms);
}

void CodeCoverageCollector::RegisterConditionSite(const ir::SimDesign& design,
                                                  const ir::IrExpr& expr, ScopeId scope_id,
                                                  std::string_view scope_path,
                                                  std::string_view module_name,
                                                  std::string_view kind, std::string_view expr_text,
                                                  std::span<const SignalId> sig_map) {
  const CovSiteKey ckey{.scope_raw = scope_id.raw, .ptr = &expr};
  if (cond_by_ptr_.contains(ckey)) {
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
  cm.expr = expr_text.empty() ? FormatIrExprShort(design, expr, sig_map) : std::string(expr_text);
  cm.atom_refs.reserve(raw_atoms.size());
  cm.atoms.reserve(raw_atoms.size());
  for (const ir::IrExpr* a : raw_atoms) {
    cm.atom_refs.push_back(ConditionAtomRef{.expr = a, .is_pure = IsExprSideEffectFree(*a)});
    cm.atoms.push_back(ConditionAtomMeta{
        .expr = FormatIrExprShort(design, *a, sig_map),
        .true_counter_idx = AllocCounter(),
        .false_counter_idx = AllocCounter(),
    });
  }
  cond_by_ptr_.emplace(ckey, cidx);
  cond_by_raw_ptr_.try_emplace(&expr, cidx);
}

std::span<const ConditionAtomRef> CodeCoverageCollector::GetConditionAtoms(
    ScopeId scope, const ir::IrExpr* cond_expr) const noexcept {
  if (cond_expr == nullptr) {
    return {};
  }
  const CovSiteKey ckey{.scope_raw = scope.raw, .ptr = cond_expr};
  if (const auto it = cond_by_ptr_.find(ckey); it != cond_by_ptr_.end()) {
    return conditions_[it->second].atom_refs;
  }
  return GetConditionAtoms(cond_expr);
}

std::span<const ConditionAtomRef> CodeCoverageCollector::GetConditionAtoms(
    const ir::IrExpr* cond_expr) const noexcept {
  if (cond_expr == nullptr) {
    return {};
  }
  const auto it = cond_by_raw_ptr_.find(cond_expr);
  if (it == cond_by_raw_ptr_.end()) {
    return {};
  }
  return conditions_[it->second].atom_refs;
}

void CodeCoverageCollector::RecordConditionEval(ScopeId scope, const ir::IrExpr* cond_expr,
                                                uint32_t bits, uint32_t mask,
                                                bool decision) noexcept {
  if (cond_expr == nullptr) {
    return;
  }
  size_t cidx = 0u;
  const CovSiteKey ckey{.scope_raw = scope.raw, .ptr = cond_expr};
  if (const auto it = cond_by_ptr_.find(ckey); it != cond_by_ptr_.end()) {
    cidx = it->second;
  } else if (const auto rit = cond_by_raw_ptr_.find(cond_expr); rit != cond_by_raw_ptr_.end()) {
    cidx = rit->second;
  } else {
    return;
  }
  ConditionSiteMeta& cm = conditions_[cidx];
  const size_t n_atoms = std::min<size_t>(cm.atoms.size(), 32u);
  for (size_t i = 0; i < n_atoms; ++i) {
    const auto shift = static_cast<uint32_t>(i);
    if (((mask >> shift) & 1u) != 0u) {
      const bool t = ((bits >> shift) & 1u) != 0u;
      counters_[t ? cm.atoms[i].true_counter_idx : cm.atoms[i].false_counter_idx].fetch_add(
          1u, std::memory_order_relaxed);
    }
  }

  // Lock-free linear-probed truth-table row insertion (Fibonacci hash into 64 slots).
  const uint64_t packed = detail::PackCondRowKey(bits, mask, decision);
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
  std::scoped_lock lk(cm.overflow_mu);
  cm.overflow_rows[packed] += 1u;
}

void CodeCoverageCollector::RecordConditionEval(const ir::IrExpr* cond_expr, uint32_t bits,
                                                uint32_t mask, bool decision) noexcept {
  RecordConditionEval(ScopeId::Invalid(), cond_expr, bits, mask, decision);
}

}  // namespace svpp::sim
