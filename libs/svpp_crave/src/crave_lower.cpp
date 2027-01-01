// =============================================================================
// crave_lower.cpp — Constraint Item & Distribution Lowering to CRAVE IR
// =============================================================================
//
// Architectural invariants:
//   * Lowers statement-level `ir::ConstraintItem` variants (expression, soft,
//     `disable soft`, `dist`, `solve before`, implication, `if/else`, `unique`,
//     and `foreach`) into `crave::ConstraintManager`, `crave::VariableContainer`,
//     and `crave::SolveOrder`.
//   * Tracks emitted soft constraint names per referenced variable in
//     `LowerContext::soft_constraints_by_var` so `disable soft <var>;` cancels
//     prior soft constraints in declaration order (IEEE 1800-2023 §18.5.14.2).
//   * Implements arbitrary-width (1..64 bit) weighted `dist` via
//     `DynamicDistRefExpr` bound to a globally unique helper variable ID
//     allocated from `LowerContext::AllocLocalVarId()`.
// =============================================================================

/// @file crave_lower.cpp
/// @brief Statement-level constraint item and weighted distribution lowering into CRAVE.

#include <fmt/format.h>

#include <algorithm>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter::detail {

namespace {

/// @brief Arbitrary-width (1..64 bit) runtime `dist` reference expression for CRAVE.
/// Unlike `crave::DistReferenceExpr<Integer>`, preserves exact SystemVerilog bit widths
/// (e.g., 3-bit, 5-bit, 12-bit) without C++ template dispatch.
class DynamicDistRefExpr final : public crave::ReferenceExpression {
 public:
  DynamicDistRefExpr(crave::distribution<int64_t> signed_dist,
                     crave::distribution<uint64_t> unsigned_dist, unsigned width, bool is_signed,
                     crave::NodePtr var_node)
      : signed_dist_(std::move(signed_dist)),
        unsigned_dist_(std::move(unsigned_dist)),
        width_(width),
        is_signed_(is_signed),
        var_node_(std::move(var_node)) {}

  crave::ReferenceExpression::result_type expr() const override {
    if (is_signed_) {
      if (signed_dist_.isAllZero()) {
        return new crave::Constant(true);
      }
      const int64_t val = signed_dist_.nextValue();
      return new crave::EqualOpr(var_node_,
                                 new crave::Constant(static_cast<uint64_t>(val), width_, true));
    }
    if (unsigned_dist_.isAllZero()) {
      return new crave::Constant(true);
    }
    const uint64_t val = unsigned_dist_.nextValue();
    return new crave::EqualOpr(var_node_, new crave::Constant(val, width_, false));
  }

  std::string distSignature() const override {
    std::ostringstream os;
    os << "dyn:" << width_ << ":" << is_signed_ << ":";
    if (is_signed_) {
      os << crave::dist_signature_impl<int64_t>(signed_dist_);
    } else {
      os << crave::dist_signature_impl<uint64_t>(unsigned_dist_);
    }
    return os.str();
  }

  std::shared_ptr<crave::ReferenceExpression> cloneWithVar(
      crave::ReferenceExpression::result_type const& new_var) const override {
    return std::make_shared<DynamicDistRefExpr>(signed_dist_, unsigned_dist_, width_, is_signed_,
                                                new_var);
  }

 private:
  crave::distribution<int64_t> signed_dist_;
  crave::distribution<uint64_t> unsigned_dist_;
  unsigned width_ = 32;
  bool is_signed_ = false;
  crave::NodePtr var_node_;
};

/// @brief Collects all variable/array names referenced in `expr` for `disable soft` tracking.
void CollectConstraintVarNames(const ir::ConstraintExpr& expr,
                               std::unordered_set<std::string>& out) {
  auto sub = [&](const ir::ConstraintExprPtr& p) {
    if (p) {
      CollectConstraintVarNames(*p, out);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          out.insert(node.name);
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          out.insert(node.array_name);
          sub(node.index);
          for (const ir::CIndexedPathHop& hop : node.outer_hops) {
            out.insert(hop.array_name);
            sub(hop.index);
          }
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          out.insert(node.array_name);
          for (const ir::CIndexedPathHop& hop : node.outer_hops) {
            out.insert(hop.array_name);
            sub(hop.index);
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          out.insert(node.array_name);
          sub(node.with_expr);
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr> ||
                             std::is_same_v<T, ir::CCastExpr>) {
          sub(node.operand);
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          sub(node.lhs);
          sub(node.rhs);
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          sub(node.cond);
          sub(node.then_expr);
          sub(node.else_expr);
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          sub(node.base);
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          sub(node.arg);
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          sub(node.value);
          for (const ir::CInsideRange& r : node.ranges) {
            sub(r.low);
            sub(r.high);
          }
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          sub(node.init_expr);
          sub(node.limit_expr);
          sub(node.step_expr);
          sub(node.init_acc);
          sub(node.body_expr);
        }
      },
      expr.node);
}

/// @brief Width-fixes `guard -> body`, emits it into `lc.cm`, and registers soft ownership.
void EmitConstraintNode(LowerContext& lc, const std::string& block_name, const crave::NodePtr& body,
                        const crave::NodePtr& guard, bool is_soft,
                        const std::unordered_set<std::string>* soft_vars = nullptr) {
  if (lc.state_refs != nullptr && lc.state_refs->unsupported) {
    return;
  }
  crave::NodePtr full =
      guard ? crave::NodePtr(new crave::LogicalOrOpr(new crave::NotOpr(guard), body)) : body;
  crave::FixWidthVisitor fwv;
  crave::NodePtr fixed(fwv.fixWidth(*full));
  const int cid = lc.AllocLocalConstraintId();
  const std::string raw_name =
      (lc.item_seq == 0u) ? block_name : fmt::format("{}#{}", block_name, lc.item_seq);
  ++lc.item_seq;
  const std::string cname = lc.AllocUniqueConstraintName(raw_name);
  lc.cm.makeConstraint(cname, cid, fixed, &lc.ctx, is_soft, false);
  if (is_soft && soft_vars != nullptr) {
    for (const std::string& vname : *soft_vars) {
      lc.soft_constraints_by_var[vname].push_back(cname);
    }
  }
}

/// @brief Lowers a `dist` constraint into CRAVE distribution machinery or range membership
/// fallback.
Status EmitDistConstraint(LowerContext& lc, const std::string& bname,
                          const ir::DistConstraintItem& node, const SourceLoc& loc,
                          const crave::NodePtr& guard, bool block_soft) {
  if (!node.target) {
    return OkStatus();
  }
  if (guard && lc.state_refs != nullptr) {
    lc.state_refs->unsupported = true;
    return OkStatus();
  }
  const VarInfo* target_vi = ResolveDistTargetVar(lc, *node.target);
  static const std::unordered_map<std::string, Logic4> kEmptyStateVals;
  const auto& dist_fold_state = (lc.state_refs != nullptr) ? kEmptyStateVals : lc.req.state_values;
  auto eval_weight_u64 = [&](const ir::ConstraintExpr& wexpr) -> Result<std::optional<uint64_t>> {
    if (InferConstraintExprSigned(wexpr, dist_fold_state)) {
      const auto w_i64 =
          TryEvalConstI64(wexpr, dist_fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
      if (!w_i64.has_value()) {
        return std::optional<uint64_t>{};
      }
      if (*w_i64 < 0) {
        return std::unexpected(
            Error::Make(ErrorCode::kRuntime, "negative weight in dist constraint", loc));
      }
      return std::optional<uint64_t>(static_cast<uint64_t>(*w_i64));
    }
    return TryEvalConstU64(wexpr, dist_fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
  };
  auto emit_membership_fallback = [&]() -> Status {
    SVPP_ASSIGN_OR_RETURN(crave::NodePtr tgt, LowerConstraintExpr(lc, *node.target));
    crave::NodePtr any_range;
    for (const ir::DistItemIR& di : node.items) {
      if (!di.low) {
        continue;
      }
      crave::NodePtr dyn_pos_w;
      if (di.weight != nullptr) {
        SVPP_ASSIGN_OR_RETURN(const auto w_opt, eval_weight_u64(*di.weight));
        if (!w_opt.has_value()) {
          if (lc.state_refs != nullptr) {
            lc.state_refs->unsupported = true;
            return OkStatus();
          }
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr wn, LowerConstraintExpr(lc, *di.weight));
          if (crave::is_boolean_ir_node(*wn)) {
            dyn_pos_w = wn;
          } else {
            const unsigned ww = std::max(1u, crave::expr_width_ir_node(*wn, true));
            const bool ws = crave::expr_signed_ir_node(*wn, true);
            dyn_pos_w = crave::NodePtr(new crave::GreaterOpr(wn, new crave::Constant(0u, ww, ws)));
          }
        } else if (*w_opt == 0u) {
          continue;
        }
      }
      SVPP_ASSIGN_OR_RETURN(crave::NodePtr lo, LowerConstraintExpr(lc, *di.low));
      crave::NodePtr rnode;
      if (di.high == nullptr) {
        rnode = crave::NodePtr(new crave::EqualOpr(tgt, lo));
      } else {
        SVPP_ASSIGN_OR_RETURN(crave::NodePtr hi, LowerConstraintExpr(lc, *di.high));
        rnode = crave::NodePtr(new crave::RangeExpr(tgt, lo, hi));
      }
      if (dyn_pos_w) {
        rnode = crave::NodePtr(new crave::LogicalAndOpr(dyn_pos_w, rnode));
      }
      any_range = any_range ? crave::NodePtr(new crave::LogicalOrOpr(any_range, rnode)) : rnode;
    }
    const bool soft = block_soft || node.is_soft;
    std::unordered_set<std::string> svars;
    if (soft) {
      CollectConstraintVarNames(*node.target, svars);
    }
    EmitConstraintNode(lc, bname,
                       any_range ? any_range : crave::NodePtr(new crave::Constant(false)), guard,
                       soft, soft ? &svars : nullptr);
    return OkStatus();
  };
  if (target_vi == nullptr) {
    return emit_membership_fallback();
  }

  const VarInfo& vi = *target_vi;
  crave::distribution<int64_t> sdist;
  crave::distribution<uint64_t> udist;
  bool has_nonzero = false;
  crave::NodePtr in_ranges;

  for (const ir::DistItemIR& di : node.items) {
    if (!di.low || !di.weight) {
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime, "malformed dist item missing bound or weight", loc));
    }
    SVPP_ASSIGN_OR_RETURN(const auto w_opt, eval_weight_u64(*di.weight));
    if (!w_opt.has_value()) {
      if (lc.state_refs != nullptr) {
        lc.state_refs->unsupported = true;
        return OkStatus();
      }
      if (guard) {
        return emit_membership_fallback();
      }
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime,
          "dist range bounds and weights must evaluate to compile/state constants", loc));
    }
    const uint64_t w_u64 = *w_opt;
    const crave::dist_weight_kind wk = (di.kind == ir::DistWeightKind::kPerRange)
                                           ? crave::dist_weight_kind::per_range
                                           : crave::dist_weight_kind::per_value;
    if (!vi.is_signed) {
      const auto lo_u_opt =
          TryEvalConstU64(*di.low, dist_fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
      const auto hi_u_opt =
          di.high != nullptr
              ? TryEvalConstU64(*di.high, dist_fold_state, lc.iter_env, lc.array_sizes, &lc.vars)
              : lo_u_opt;
      if (!lo_u_opt.has_value() || !hi_u_opt.has_value()) {
        if (lc.state_refs != nullptr) {
          lc.state_refs->unsupported = true;
          return OkStatus();
        }
        if (guard) {
          return emit_membership_fallback();
        }
        return std::unexpected(Error::Make(
            ErrorCode::kRuntime,
            "dist range bounds and weights must evaluate to compile/state constants", loc));
      }
      if (w_u64 > 0u) {
        const uint64_t mask = MaskForWidth(vi.width);
        const uint64_t lo_u = *lo_u_opt;
        const uint64_t hi_u = *hi_u_opt;
        if (lo_u <= hi_u && lo_u <= mask) {
          const uint64_t lo = lo_u;
          const uint64_t hi = std::min(hi_u, mask);
          has_nonzero = true;
          udist(crave::weighted_range<uint64_t>(lo, hi, w_u64, wk));
          crave::NodePtr rn = (lo == hi) ? crave::NodePtr(new crave::EqualOpr(
                                               vi.node, new crave::Constant(lo, vi.width, false)))
                                         : crave::NodePtr(new crave::RangeExpr(
                                               vi.node, new crave::Constant(lo, vi.width, false),
                                               new crave::Constant(hi, vi.width, false)));
          in_ranges = in_ranges ? crave::NodePtr(new crave::LogicalOrOpr(in_ranges, rn)) : rn;
        }
      }
      continue;
    }

    const auto lo_opt =
        TryEvalConstI64(*di.low, dist_fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
    const auto hi_opt = di.high != nullptr ? TryEvalConstI64(*di.high, dist_fold_state, lc.iter_env,
                                                             lc.array_sizes, &lc.vars)
                                           : lo_opt;
    if (!lo_opt.has_value() || !hi_opt.has_value()) {
      if (lc.state_refs != nullptr) {
        lc.state_refs->unsupported = true;
        return OkStatus();
      }
      if (guard) {
        return emit_membership_fallback();
      }
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime,
          "dist range bounds and weights must evaluate to compile/state constants", loc));
    }
    if (w_u64 > 0u) {
      const int64_t lo = *lo_opt;
      const int64_t hi = *hi_opt;
      if (lo <= hi) {
        if (vi.width == 1u) {
          const bool inc_neg1 = (lo <= -1 && -1 <= hi);
          const bool inc_zero = (lo <= 0 && 0 <= hi);
          if (inc_neg1 || inc_zero) {
            has_nonzero = true;
          }
          if (inc_neg1) {
            crave::NodePtr rn(new crave::EqualOpr(vi.node, new crave::Constant(true)));
            in_ranges = in_ranges ? crave::NodePtr(new crave::LogicalOrOpr(in_ranges, rn)) : rn;
          }
          if (inc_zero) {
            crave::NodePtr rn(new crave::EqualOpr(vi.node, new crave::Constant(false)));
            in_ranges = in_ranges ? crave::NodePtr(new crave::LogicalOrOpr(in_ranges, rn)) : rn;
          }
        } else {
          has_nonzero = true;
          sdist(crave::weighted_range<int64_t>(lo, hi, w_u64, wk));
          crave::NodePtr rn =
              (lo == hi)
                  ? crave::NodePtr(new crave::EqualOpr(
                        vi.node, new crave::Constant(static_cast<uint64_t>(lo), vi.width, true)))
                  : crave::NodePtr(new crave::RangeExpr(
                        vi.node, new crave::Constant(static_cast<uint64_t>(lo), vi.width, true),
                        new crave::Constant(static_cast<uint64_t>(hi), vi.width, true)));
          in_ranges = in_ranges ? crave::NodePtr(new crave::LogicalOrOpr(in_ranges, rn)) : rn;
        }
      }
    }
  }

  const bool soft = block_soft || node.is_soft;
  std::unordered_set<std::string> svars;
  if (soft) {
    CollectConstraintVarNames(*node.target, svars);
  }
  if (!has_nonzero) {
    EmitConstraintNode(lc, bname, crave::NodePtr(new crave::Constant(false)), guard, soft,
                       soft ? &svars : nullptr);
    return OkStatus();
  }

  const bool is_bool_1s = (vi.width == 1u && vi.is_signed);
  if (is_bool_1s) {
    EmitConstraintNode(lc, bname,
                       in_ranges ? in_ranges : crave::NodePtr(new crave::Constant(false)), guard,
                       soft, soft ? &svars : nullptr);
    return OkStatus();
  }
  const int tmp_id = lc.AllocLocalVarId();
  crave::NodePtr tmp_var = lc.ctx.new_var(static_cast<unsigned>(tmp_id), vi.width, vi.is_signed);
  auto ref_expr = std::make_shared<DynamicDistRefExpr>(std::move(sdist), std::move(udist), vi.width,
                                                       vi.is_signed, tmp_var);
  lc.vcon.dist_references.emplace_back(tmp_id, std::move(ref_expr));
  lc.vcon.user_dist_references.insert(tmp_id);
  lc.vcon.dist_ref_to_var_map[tmp_id] = vi.id;
  if (guard) {
    lc.guarded_dist_refs.emplace(tmp_id, VarInfo{.id = tmp_id,
                                                 .width = vi.width,
                                                 .is_signed = vi.is_signed,
                                                 .is_rand = false,
                                                 .is_randc = false,
                                                 .node = tmp_var});
  }

  crave::NodePtr bind_eq(new crave::EqualOpr(vi.node, tmp_var));
  crave::NodePtr dist_node =
      in_ranges ? crave::NodePtr(new crave::LogicalAndOpr(bind_eq, in_ranges)) : bind_eq;
  EmitConstraintNode(lc, bname, dist_node, guard, soft, soft ? &svars : nullptr);
  return OkStatus();
}

/// @brief Resolves a `solve ... before ...` target expression into active random CRAVE var IDs.
void ResolveSolveOrderExprVars(const ir::ConstraintExpr& expr, LowerContext& lc,
                               std::vector<int>& out) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          if (node.operand) {
            ResolveSolveOrderExprVars(*node.operand, lc, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          if (node.base) {
            ResolveSolveOrderExprVars(*node.base, lc, out);
          }
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto vit = lc.vars.find(node.name);
              vit != lc.vars.end() && vit->second.is_rand && !vit->second.is_randc) {
            out.push_back(vit->second.id);
          } else if (const auto ait = lc.array_elem_names.find(node.name);
                     ait != lc.array_elem_names.end()) {
            for (const std::string& ename : ait->second) {
              if (const auto eit = lc.vars.find(ename);
                  eit != lc.vars.end() && eit->second.is_rand && !eit->second.is_randc) {
                out.push_back(eit->second.id);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (lc.array_size_vars != nullptr) {
            std::string key = node.array_name;
            if (!node.outer_hops.empty()) {
              static const std::unordered_map<std::string, Logic4> kEmptyStateVals;
              const auto& fold_state =
                  (lc.state_refs != nullptr) ? kEmptyStateVals : lc.req.state_values;
              const auto p = ResolveConcreteIndexedPath(node.outer_hops, fold_state, lc.iter_env,
                                                        lc.array_sizes, &lc.vars,
                                                        &lc.req.array_values);
              if (!p.has_value() || p->empty()) {
                return;
              }
              key = *p;
            }
            if (const auto svit = lc.array_size_vars->find(key);
                svit != lc.array_size_vars->end() && svit->second.is_rand &&
                !svit->second.is_randc) {
              out.push_back(svit->second.id);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          if (!node.index) {
            return;
          }
          static const std::unordered_map<std::string, Logic4> kEmptyStateVals;
          const auto& fold_state =
              (lc.state_refs != nullptr) ? kEmptyStateVals : lc.req.state_values;
          std::string arr_key = node.array_name;
          if (!node.outer_hops.empty()) {
            const auto p = ResolveConcreteIndexedPath(
                node.outer_hops, fold_state, lc.iter_env, lc.array_sizes, &lc.vars,
                (lc.state_refs != nullptr) ? nullptr : &lc.req.array_values);
            if (!p.has_value()) {
              if (lc.state_refs != nullptr) {
                lc.state_refs->unsupported = true;
              }
              return;
            }
            if (p->empty()) {
              return;
            }
            arr_key = *p;
          }
          const auto cidx =
              TryEvalConstI64(*node.index, fold_state, lc.iter_env, lc.array_sizes, &lc.vars);
          if (!cidx.has_value()) {
            if (lc.state_refs != nullptr) {
              lc.state_refs->unsupported = true;
            }
            return;
          }
          if (*cidx < 0) {
            return;
          }
          if (const auto sz_it = lc.array_sizes.find(arr_key);
              sz_it != lc.array_sizes.end() && static_cast<size_t>(*cidx) >= sz_it->second) {
            return;
          }
          std::string ename = ArrayElemKey(arr_key, static_cast<size_t>(*cidx));
          if (!node.field_suffix.empty()) {
            ename.push_back('.');
            ename.append(node.field_suffix);
          }
          if (const auto vit = lc.vars.find(ename);
              vit != lc.vars.end() && vit->second.is_rand && !vit->second.is_randc) {
            out.push_back(vit->second.id);
          } else if (const auto ait = lc.array_elem_names.find(ename);
                     ait != lc.array_elem_names.end()) {
            for (const std::string& sub_ename : ait->second) {
              if (const auto eit = lc.vars.find(sub_ename);
                  eit != lc.vars.end() && eit->second.is_rand && !eit->second.is_randc) {
                out.push_back(eit->second.id);
              }
            }
          }
        }
      },
      expr.node);
}

}  // namespace

Status EmitConstraintItem(LowerContext& lc, const std::string& bname,
                          const ir::ConstraintItem& item, const crave::NodePtr& guard,
                          bool block_soft) {
  if (lc.absorbed_items != nullptr && lc.absorbed_items->contains(&item)) {
    return OkStatus();
  }
  auto const_cond_truth = [](const crave::NodePtr& n) noexcept -> std::optional<bool> {
    if (!n) {
      return std::nullopt;
    }
    const auto* c = dynamic_cast<const crave::Constant*>(n.get());
    if (c == nullptr || c->bitsize() > 64u) {
      return std::nullopt;
    }
    return c->isBool() ? (c->value() != 0u) : ((c->value() & MaskForWidth(c->bitsize())) != 0u);
  };
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          if (node.is_disable_soft) {
            if (guard && lc.state_refs != nullptr) {
              lc.state_refs->unsupported = true;
              return OkStatus();
            }
            std::unordered_set<std::string> targets;
            if (node.expr) {
              CollectConstraintVarNames(*node.expr, targets);
            }
            for (const std::string& vname : targets) {
              if (const auto it = lc.soft_constraints_by_var.find(vname);
                  it != lc.soft_constraints_by_var.end()) {
                for (const std::string& cname : it->second) {
                  lc.cm.disableConstraint(cname);
                }
                it->second.clear();
              }
            }
            return OkStatus();
          }
          if (!node.expr) {
            return OkStatus();
          }
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr e, LowerConstraintExpr(lc, *node.expr));
          const bool soft = block_soft || node.is_soft;
          std::unordered_set<std::string> svars;
          if (soft) {
            CollectConstraintVarNames(*node.expr, svars);
          }
          EmitConstraintNode(lc, bname, e, guard, soft, soft ? &svars : nullptr);
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          return EmitDistConstraint(lc, bname, node, item.loc, guard, block_soft);
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          auto collect_side = [&](const std::vector<ir::ConstraintExprPtr>& exprs,
                                  const std::vector<std::string>& legacy_names,
                                  std::vector<int>& out) {
            if (!exprs.empty()) {
              for (const ir::ConstraintExprPtr& e : exprs) {
                if (e) {
                  ResolveSolveOrderExprVars(*e, lc, out);
                }
              }
              return;
            }
            for (const std::string& vname : legacy_names) {
              if (const auto it = lc.vars.find(vname);
                  it != lc.vars.end() && it->second.is_rand && !it->second.is_randc) {
                out.push_back(it->second.id);
              } else if (const auto ait = lc.array_elem_names.find(vname);
                         ait != lc.array_elem_names.end()) {
                for (const std::string& ename : ait->second) {
                  if (const auto eit = lc.vars.find(ename);
                      eit != lc.vars.end() && eit->second.is_rand && !eit->second.is_randc) {
                    out.push_back(eit->second.id);
                  }
                }
              }
            }
          };
          std::vector<int> before_ids;
          std::vector<int> after_ids;
          collect_side(node.before_exprs, node.before, before_ids);
          collect_side(node.after_exprs, node.after, after_ids);
          // CRAVE's `SolveOrder` only supports `<= 64`-bit `before` variables and rejects cycles.
          auto before_width_ok = [&](int bid) -> bool {
            for (const auto& [vname, vi] : lc.vars) {
              (void)vname;
              if (vi.id == bid) {
                return vi.width <= 64u;
              }
            }
            return true;
          };
          auto would_create_cycle = [&](int src, int dst) -> bool {
            if (src == dst) {
              return true;
            }
            std::unordered_set<int> visited;
            std::vector<int> worklist{dst};
            visited.insert(dst);
            while (!worklist.empty()) {
              const int cur = worklist.back();
              worklist.pop_back();
              for (const auto& [u, v] : lc.solve_order.pairs()) {
                if (u == cur) {
                  if (v == src) {
                    return true;
                  }
                  if (visited.insert(v).second) {
                    worklist.push_back(v);
                  }
                }
              }
            }
            return false;
          };
          for (int bid : before_ids) {
            if (!before_width_ok(bid)) {
              continue;
            }
            for (int aid : after_ids) {
              if (bid != aid && !would_create_cycle(bid, aid)) {
                lc.solve_order.add(bid, aid);
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          if (!node.cond) {
            return OkStatus();
          }
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr cond, LowerConstraintExpr(lc, *node.cond));
          if (const auto ct = const_cond_truth(cond); ct.has_value()) {
            if (!*ct) {
              return OkStatus();
            }
            for (const ir::ConstraintItem& sub : node.body) {
              SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, guard, block_soft));
            }
            return OkStatus();
          }
          crave::NodePtr combined =
              guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, cond)) : cond;
          for (const ir::ConstraintItem& sub : node.body) {
            SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, combined, block_soft));
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          if (!node.cond) {
            return OkStatus();
          }
          SVPP_ASSIGN_OR_RETURN(crave::NodePtr cond, LowerConstraintExpr(lc, *node.cond));
          if (const auto ct = const_cond_truth(cond); ct.has_value()) {
            const auto& active_body = *ct ? node.then_body : node.else_body;
            for (const ir::ConstraintItem& sub : active_body) {
              SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, guard, block_soft));
            }
            return OkStatus();
          }
          crave::NodePtr then_g =
              guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, cond)) : cond;
          for (const ir::ConstraintItem& sub : node.then_body) {
            SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, then_g, block_soft));
          }
          if (!node.else_body.empty()) {
            crave::NodePtr not_c(new crave::NotOpr(cond));
            crave::NodePtr else_g =
                guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, not_c)) : not_c;
            for (const ir::ConstraintItem& sub : node.else_body) {
              SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, else_g, block_soft));
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          std::vector<crave::NodePtr> elems;
          static const std::unordered_map<std::string, Logic4> kEmptyStateVals;
          const auto& fold_state =
              (lc.state_refs != nullptr) ? kEmptyStateVals : lc.req.state_values;
          const auto* arr_vals = (lc.state_refs != nullptr) ? nullptr : &lc.req.array_values;
          for (const ir::ConstraintExprPtr& t : node.targets) {
            if (!t) {
              continue;
            }
            if (const auto* vr = std::get_if<ir::CVarRefExpr>(&t->node); vr != nullptr) {
              if (const auto aeit = lc.array_elem_names.find(vr->name);
                  aeit != lc.array_elem_names.end()) {
                for (const std::string& en : aeit->second) {
                  elems.push_back(lc.vars.at(en).node);
                }
                continue;
              }
              if (lc.state_refs != nullptr &&
                  (lc.array_sizes.contains(vr->name) || lc.req.array_values.contains(vr->name))) {
                lc.state_refs->unsupported = true;
                return OkStatus();
              }
            } else if (const auto* idx = std::get_if<ir::CArrayIndexExpr>(&t->node);
                       idx != nullptr && !idx->field_suffix.empty()) {
              const auto ck = ResolveConcreteArrayKeyFromIndexExpr(
                  *idx, fold_state, lc.iter_env, lc.array_sizes, &lc.vars, arr_vals);
              if (ck.has_value() && !ck->empty()) {
                if (const auto aeit = lc.array_elem_names.find(*ck);
                    aeit != lc.array_elem_names.end()) {
                  for (const std::string& en : aeit->second) {
                    elems.push_back(lc.vars.at(en).node);
                  }
                  continue;
                }
                if (lc.state_refs != nullptr &&
                    (lc.array_sizes.contains(*ck) || lc.req.array_values.contains(*ck))) {
                  lc.state_refs->unsupported = true;
                  return OkStatus();
                }
              } else if (!ck.has_value() && lc.state_refs != nullptr) {
                lc.state_refs->unsupported = true;
                return OkStatus();
              }
            }
            SVPP_ASSIGN_OR_RETURN(crave::NodePtr enode, LowerConstraintExpr(lc, *t));
            elems.push_back(std::move(enode));
          }
          for (size_t a = 0; a < elems.size(); ++a) {
            for (size_t b = a + 1u; b < elems.size(); ++b) {
              crave::NodePtr neq(new crave::NotEqualOpr(elems[a], elems[b]));
              EmitConstraintNode(lc, bname, neq, guard, block_soft);
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          const ForeachIterRange rng = ResolveForeachItemRange(lc, node);
          const auto saved = lc.iter_env;
          for (size_t i = 0; i < rng.count; ++i) {
            lc.iter_env[node.iter_var] = rng.start + static_cast<int64_t>(i) * rng.step;
            for (const ir::ConstraintItem& sub : node.body) {
              SVPP_RETURN_IF_ERROR(EmitConstraintItem(lc, bname, sub, guard, block_soft));
            }
          }
          lc.iter_env = saved;
          return OkStatus();
        }
      },
      item.node);
}

}  // namespace svpp::crave_adapter::detail
