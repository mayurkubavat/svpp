// =============================================================================
// kernel_crv_cov.cpp — Functional Coverage Sampling, UCIS DB & CRV Mode Control
// =============================================================================

/// @file kernel_crv_cov.cpp
/// @brief Implements IEEE 1800-2023 §19 covergroup runtime sampling
///        (`SampleCovergroupInstance`), UCIS coverage database statements
///        (`ExecCovDbStmt`), §18.8–18.9 `rand_mode`/`constraint_mode`
///        queries and mutations (`EvalCrvModeExpr`, `ExecCrvModeStmt`), and
///        nested constraint AST prefix-cloning (`CloneConstraintBlockWithPrefix`).
///
/// The `randomize()` solver driver lives in `kernel_crv_cov_rand.cpp`.

#include <fmt/format.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_crv_cov_internal.hpp"
#include "kernel_crv_rand_fields.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

// =============================================================================
// 1. Nested Rand Sub-Object Constraint Prefix Cloning
// =============================================================================

ir::ConstraintExprPtr CloneConstraintExprWithPrefix(
    const ir::ConstraintExprPtr& expr, std::string_view prefix,
    const std::unordered_set<std::string>& bound_iters);

std::vector<ir::CIndexedPathHop> CloneOuterHopsWithPrefix(
    const std::vector<ir::CIndexedPathHop>& hops, std::string_view prefix,
    const std::unordered_set<std::string>& bound_iters) {
  std::vector<ir::CIndexedPathHop> out;
  out.reserve(hops.size());
  for (size_t i = 0u; i < hops.size(); ++i) {
    std::string arr = hops[i].array_name;
    if (i == 0u && !bound_iters.contains(arr) && !arr.starts_with("__cap_") &&
        !arr.starts_with("__svpp_static_sig_")) {
      arr = fmt::format("{}.{}", prefix, arr);
    }
    out.push_back(ir::CIndexedPathHop{
        .array_name = std::move(arr),
        .index = CloneConstraintExprWithPrefix(hops[i].index, prefix, bound_iters),
        .member_suffix = hops[i].member_suffix,
    });
  }
  return out;
}

ir::ConstraintExprPtr CloneConstraintExprWithPrefix(
    const ir::ConstraintExprPtr& expr, std::string_view prefix,
    const std::unordered_set<std::string>& bound_iters) {
  if (!expr) {
    return nullptr;
  }
  auto prefix_name = [&](const std::string& name) -> std::string {
    if (bound_iters.contains(name) || name.starts_with("__cap_") ||
        name.starts_with("__svpp_static_sig_")) {
      return name;
    }
    return fmt::format("{}.{}", prefix, name);
  };
  ir::ConstraintExprVariant out_node = std::visit(
      [&](const auto& node) -> ir::ConstraintExprVariant {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return node;
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          return ir::CVarRefExpr{
              .name = prefix_name(node.name),
              .width = node.width,
              .is_signed = node.is_signed,
          };
        } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
          return ir::CArrayIndexExpr{
              .array_name = prefix_name(node.array_name),
              .index = CloneConstraintExprWithPrefix(node.index, prefix, bound_iters),
              .elem_width = node.elem_width,
              .elem_signed = node.elem_signed,
              .field_suffix = node.field_suffix,
              .outer_hops = CloneOuterHopsWithPrefix(node.outer_hops, prefix, bound_iters),
          };
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          return ir::CArraySizeExpr{
              .array_name = prefix_name(node.array_name),
              .outer_hops = CloneOuterHopsWithPrefix(node.outer_hops, prefix, bound_iters),
          };
        } else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>) {
          auto next_iters = bound_iters;
          if (!node.item_var.empty()) {
            next_iters.insert(node.item_var);
          }
          if (!node.index_var.empty()) {
            next_iters.insert(node.index_var);
          }
          return ir::CArrayReduceExpr{
              .array_name = prefix_name(node.array_name),
              .op = node.op,
              .with_expr = CloneConstraintExprWithPrefix(node.with_expr, prefix, next_iters),
              .item_var = node.item_var,
              .index_var = node.index_var,
              .elem_width = node.elem_width,
              .elem_signed = node.elem_signed,
              .is_obj_array = node.is_obj_array,
          };
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          return ir::CUnaryExpr{
              .op = node.op,
              .operand = CloneConstraintExprWithPrefix(node.operand, prefix, bound_iters),
          };
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          return ir::CBinaryExpr{
              .op = node.op,
              .lhs = CloneConstraintExprWithPrefix(node.lhs, prefix, bound_iters),
              .rhs = CloneConstraintExprWithPrefix(node.rhs, prefix, bound_iters),
          };
        } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
          return ir::CTernaryExpr{
              .cond = CloneConstraintExprWithPrefix(node.cond, prefix, bound_iters),
              .then_expr = CloneConstraintExprWithPrefix(node.then_expr, prefix, bound_iters),
              .else_expr = CloneConstraintExprWithPrefix(node.else_expr, prefix, bound_iters),
          };
        } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
          return ir::CSliceExpr{
              .base = CloneConstraintExprWithPrefix(node.base, prefix, bound_iters),
              .msb = node.msb,
              .lsb = node.lsb,
          };
        } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
          return ir::CCastExpr{
              .target_width = node.target_width,
              .target_signed = node.target_signed,
              .operand = CloneConstraintExprWithPrefix(node.operand, prefix, bound_iters),
          };
        } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
          return ir::CSysFuncExpr{
              .kind = node.kind,
              .arg = CloneConstraintExprWithPrefix(node.arg, prefix, bound_iters),
          };
        } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
          ir::CInsideExpr out;
          out.value = CloneConstraintExprWithPrefix(node.value, prefix, bound_iters);
          out.ranges.reserve(node.ranges.size());
          for (const ir::CInsideRange& r : node.ranges) {
            out.ranges.push_back(ir::CInsideRange{
                .low = CloneConstraintExprWithPrefix(r.low, prefix, bound_iters),
                .high = CloneConstraintExprWithPrefix(r.high, prefix, bound_iters),
                .is_tol_plus_minus = r.is_tol_plus_minus,
                .is_tol_plus_pct = r.is_tol_plus_pct,
            });
          }
          return out;
        } else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>) {
          auto next_iters = bound_iters;
          if (!node.iter_var.empty()) {
            next_iters.insert(node.iter_var);
          }
          if (!node.acc_var.empty()) {
            next_iters.insert(node.acc_var);
          }
          return ir::CLoopFoldExpr{
              .iter_var = node.iter_var,
              .iter_width = node.iter_width,
              .iter_signed = node.iter_signed,
              .init_expr = CloneConstraintExprWithPrefix(node.init_expr, prefix, bound_iters),
              .limit_expr = CloneConstraintExprWithPrefix(node.limit_expr, prefix, bound_iters),
              .cond_op = node.cond_op,
              .cond_signed = node.cond_signed,
              .cmp_width = node.cmp_width,
              .step_expr = CloneConstraintExprWithPrefix(node.step_expr, prefix, bound_iters),
              .acc_var = node.acc_var,
              .result_width = node.result_width,
              .result_signed = node.result_signed,
              .reverse_fold = node.reverse_fold,
              .init_acc = CloneConstraintExprWithPrefix(node.init_acc, prefix, bound_iters),
              .body_expr = CloneConstraintExprWithPrefix(node.body_expr, prefix, next_iters),
              .max_iters = node.max_iters,
          };
        }
      },
      expr->node);
  return std::make_shared<const ir::ConstraintExpr>(
      ir::ConstraintExpr{.node = std::move(out_node), .loc = expr->loc});
}

ir::ConstraintItem CloneConstraintItemWithPrefix(
    const ir::ConstraintItem& item, std::string_view prefix,
    const std::unordered_set<std::string>& bound_iters) {
  auto prefix_name = [&](const std::string& name) -> std::string {
    if (bound_iters.contains(name) || name.starts_with("__cap_") ||
        name.starts_with("__svpp_static_sig_")) {
      return name;
    }
    return fmt::format("{}.{}", prefix, name);
  };
  ir::ConstraintItemVariant out_node = std::visit(
      [&](const auto& node) -> ir::ConstraintItemVariant {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
          return ir::ConstraintExprItem{
              .expr = CloneConstraintExprWithPrefix(node.expr, prefix, bound_iters),
              .is_soft = node.is_soft,
              .is_disable_soft = node.is_disable_soft,
          };
        } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
          ir::DistConstraintItem dc;
          dc.target = CloneConstraintExprWithPrefix(node.target, prefix, bound_iters);
          dc.is_soft = node.is_soft;
          dc.items.reserve(node.items.size());
          for (const ir::DistItemIR& di : node.items) {
            dc.items.push_back(ir::DistItemIR{
                .low = CloneConstraintExprWithPrefix(di.low, prefix, bound_iters),
                .high = CloneConstraintExprWithPrefix(di.high, prefix, bound_iters),
                .weight = CloneConstraintExprWithPrefix(di.weight, prefix, bound_iters),
                .kind = di.kind,
            });
          }
          return dc;
        } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
          ir::SolveOrderItem so;
          so.before.reserve(node.before.size());
          for (const std::string& b : node.before) {
            so.before.push_back(prefix_name(b));
          }
          so.after.reserve(node.after.size());
          for (const std::string& a : node.after) {
            so.after.push_back(prefix_name(a));
          }
          so.before_exprs.reserve(node.before_exprs.size());
          for (const ir::ConstraintExprPtr& e : node.before_exprs) {
            so.before_exprs.push_back(CloneConstraintExprWithPrefix(e, prefix, bound_iters));
          }
          so.after_exprs.reserve(node.after_exprs.size());
          for (const ir::ConstraintExprPtr& e : node.after_exprs) {
            so.after_exprs.push_back(CloneConstraintExprWithPrefix(e, prefix, bound_iters));
          }
          return so;
        } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
          ir::ImplicationConstraintItem imp;
          imp.cond = CloneConstraintExprWithPrefix(node.cond, prefix, bound_iters);
          imp.body.reserve(node.body.size());
          for (const ir::ConstraintItem& sub : node.body) {
            imp.body.push_back(CloneConstraintItemWithPrefix(sub, prefix, bound_iters));
          }
          return imp;
        } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
          ir::IfElseConstraintItem ie;
          ie.cond = CloneConstraintExprWithPrefix(node.cond, prefix, bound_iters);
          ie.then_body.reserve(node.then_body.size());
          for (const ir::ConstraintItem& sub : node.then_body) {
            ie.then_body.push_back(CloneConstraintItemWithPrefix(sub, prefix, bound_iters));
          }
          ie.else_body.reserve(node.else_body.size());
          for (const ir::ConstraintItem& sub : node.else_body) {
            ie.else_body.push_back(CloneConstraintItemWithPrefix(sub, prefix, bound_iters));
          }
          return ie;
        } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
          ir::UniqueConstraintItem uq;
          uq.targets.reserve(node.targets.size());
          for (const ir::ConstraintExprPtr& t : node.targets) {
            uq.targets.push_back(CloneConstraintExprWithPrefix(t, prefix, bound_iters));
          }
          return uq;
        } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
          ir::ForeachConstraintItem fe;
          fe.array_name = node.array_name.starts_with("__fixed:") ? node.array_name
                                                                  : prefix_name(node.array_name);
          fe.iter_var = node.iter_var;
          fe.outer_hops = CloneOuterHopsWithPrefix(node.outer_hops, prefix, bound_iters);
          auto next_iters = bound_iters;
          next_iters.insert(node.iter_var);
          fe.body.reserve(node.body.size());
          for (const ir::ConstraintItem& sub : node.body) {
            fe.body.push_back(CloneConstraintItemWithPrefix(sub, prefix, next_iters));
          }
          return fe;
        }
      },
      item.node);
  return ir::ConstraintItem{.node = std::move(out_node), .loc = item.loc};
}

}  // namespace

namespace detail {

ir::ConstraintBlockIR CloneConstraintBlockWithPrefix(const ir::ConstraintBlockIR& blk,
                                                     std::string_view prefix) {
  ir::ConstraintBlockIR out;
  out.name = fmt::format("{}.{}", prefix, blk.name);
  out.is_soft = blk.is_soft;
  out.enabled_by_default = blk.enabled_by_default;
  out.loc = blk.loc;
  const std::unordered_set<std::string> empty_iters;
  out.items.reserve(blk.items.size());
  for (const ir::ConstraintItem& item : blk.items) {
    out.items.push_back(CloneConstraintItemWithPrefix(item, prefix, empty_iters));
  }
  return out;
}

}  // namespace detail

// =============================================================================
// 2. Functional Coverage Sampling & UCIS Database Statements (IEEE §19)
// =============================================================================

void Kernel::Impl::SampleCovergroupInstance(const ir::SimDesign& design, const StateBuffer& state,
                                            uint32_t cg_handle,
                                            const std::vector<ir::IrExprPtr>& args,
                                            const std::vector<Logic4>& caller_locals, uint64_t now,
                                            uint32_t rec_depth) {
  if (owner_kernel_ == nullptr || owner_kernel_->coverage_ == nullptr) {
    return;
  }
  const auto* slot = hvl_heap.GetCovergroup(cg_handle);
  if (slot == nullptr || slot->covergroup_id >= design.covergroups.size()) {
    return;
  }
  const ir::SimCovergroup& scg = design.covergroups[slot->covergroup_id];
  std::vector<Logic4> cg_locals;
  cg_locals.reserve(scg.sample_arg_slots.size());
  for (size_t i = 0; i < scg.sample_arg_slots.size(); ++i) {
    if (i < args.size()) {
      const EvalVal av = EvalExpr(design, state, *args[i], caller_locals, now, rec_depth + 1);
      cg_locals.push_back(
          av.logic.Resize(scg.sample_arg_slots[i].width, scg.sample_arg_slots[i].is_signed));
    } else {
      cg_locals.push_back(scg.sample_arg_slots[i].init_val);
    }
  }

  // Bind embedded covergroup owner object (`this`) and sample-argument metadata for expression
  // eval.
  const ObjectId saved_this = current_this_;
  const auto* saved_lmeta = current_local_metas_;
  const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &cg_locals);
  if (slot->owner_obj.IsValid()) {
    current_this_ = slot->owner_obj;
  }
  current_local_metas_ = &scg.sample_arg_slots;

  std::vector<SamplePointValue> vals;
  vals.reserve(scg.runtime_coverpoints.size() + scg.runtime_crosses.size());
  for (const ir::SimCoverpointRuntime& cp : scg.runtime_coverpoints) {
    SamplePointValue sp;
    sp.coverpoint_name = cp.name;
    sp.is_signed = cp.is_signed;
    if (cp.iff_expr != nullptr) {
      const EvalVal iv = EvalExpr(design, state, *cp.iff_expr, cg_locals, now, rec_depth + 1);
      sp.iff_pass = iv.logic.IsTrue();
    }
    if (sp.iff_pass && cp.expr != nullptr) {
      const EvalVal ev = EvalExpr(design, state, *cp.expr, cg_locals, now, rec_depth + 1);
      const Logic4 sized = ev.logic.Resize(cp.width, cp.is_signed);
      sp.has_xz = !sized.IsKnown();
      sp.raw_val = sized;
      if (!sp.has_xz) {
        if (cp.is_signed) {
          sp.signed_val = static_cast<int64_t>(sized.Resize(64, true).ToU64().value_or(0));
          sp.unsigned_val = static_cast<uint64_t>(sp.signed_val);
        } else {
          sp.unsigned_val = sized.ToU64().value_or(0);
          sp.signed_val = static_cast<int64_t>(sp.unsigned_val);
        }
      }
      bool any_bin_iff = false;
      for (const ir::IrExprPtr& biff : cp.bin_iff_exprs) {
        if (biff != nullptr) {
          any_bin_iff = true;
          break;
        }
      }
      if (any_bin_iff) {
        sp.bin_iff_pass.reserve(cp.bin_iff_exprs.size());
        for (const ir::IrExprPtr& biff : cp.bin_iff_exprs) {
          if (biff == nullptr) {
            sp.bin_iff_pass.push_back(1u);
          } else {
            const EvalVal biv = EvalExpr(design, state, *biff, cg_locals, now, rec_depth + 1);
            sp.bin_iff_pass.push_back(biv.logic.IsTrue() ? 1u : 0u);
          }
        }
      }
    }
    vals.push_back(std::move(sp));
  }
  for (const ir::SimCrossRuntime& cx : scg.runtime_crosses) {
    bool any_bin_iff = false;
    for (const ir::IrExprPtr& biff : cx.bin_iff_exprs) {
      if (biff != nullptr) {
        any_bin_iff = true;
        break;
      }
    }
    if (cx.iff_expr == nullptr && !any_bin_iff) {
      continue;
    }
    SamplePointValue sp;
    sp.coverpoint_name = cx.name;
    sp.is_cross = true;
    if (cx.iff_expr != nullptr) {
      const EvalVal iv = EvalExpr(design, state, *cx.iff_expr, cg_locals, now, rec_depth + 1);
      sp.iff_pass = iv.logic.IsTrue();
    }
    if (sp.iff_pass && any_bin_iff) {
      sp.bin_iff_pass.reserve(cx.bin_iff_exprs.size());
      for (const ir::IrExprPtr& biff : cx.bin_iff_exprs) {
        if (biff == nullptr) {
          sp.bin_iff_pass.push_back(1u);
        } else {
          const EvalVal biv = EvalExpr(design, state, *biff, cg_locals, now, rec_depth + 1);
          sp.bin_iff_pass.push_back(biv.logic.IsTrue() ? 1u : 0u);
        }
      }
    }
    vals.push_back(std::move(sp));
  }

  current_this_ = saved_this;
  current_local_metas_ = saved_lmeta;

  auto res = owner_kernel_->coverage_->Sample(slot->collector_handle, now, vals);
  if (!res.has_value()) {
    runtime_error = std::move(res).error();
    return;
  }
  for (IllegalBinHit& hit : *res) {
    if (owner_kernel_->hook_ != nullptr) {
      owner_kernel_->hook_->OnIllegalBinHit(hit);
    }
    illegal_bin_hits.push_back(std::move(hit));
  }
}

void Kernel::Impl::ExecCovDbStmt(const ir::SimDesign& design, const StateBuffer& state,
                                 const ir::CovDbIrStmt& stmt, const std::vector<Logic4>& locals,
                                 uint64_t now, uint32_t rec_depth) {
  if (owner_kernel_ == nullptr || owner_kernel_->coverage_ == nullptr ||
      stmt.path_expr == nullptr) {
    return;
  }
  if (!owner_kernel_->options_.allow_sv_file_io) {
    runtime_error =
        Error::Make(ErrorCode::kIo, "Simulator file I/O disabled for coverage database");
    return;
  }
  const EvalVal pv = EvalExpr(design, state, *stmt.path_expr, locals, now, rec_depth + 1);
  std::filesystem::path db(pv.str);
  if (db.is_relative() && !active_work_dir.empty() && !db.empty()) {
    db = active_work_dir / db;
  }
  const std::string path = db.string();
  if (stmt.is_load) {
    auto res = owner_kernel_->coverage_->LoadUcis(path);
    if (!res.has_value()) {
      runtime_error = std::move(res).error();
    }
  } else {
    auto st = owner_kernel_->coverage_->SetDbName(path);
    if (!st.has_value()) {
      runtime_error = std::move(st).error();
    }
  }
}

// =============================================================================
// 3. CRV `rand_mode()` & `constraint_mode()` Queries and Mutations (§18.8–18.9)
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalCrvModeExpr(const ir::SimDesign& design,
                                                    const StateBuffer& state,
                                                    const ir::CrvModeIrExpr& mq,
                                                    const std::vector<Logic4>& locals, uint64_t now,
                                                    uint32_t rec_depth) {
  const EvalVal ov = EvalExpr(design, state, *mq.obj_expr, locals, now, rec_depth + 1);
  const auto raw_h = static_cast<uint32_t>(ov.logic.ToU64().value_or(0));
  const auto* obj = hvl_heap.GetObject(ObjectId(raw_h));
  if (obj == nullptr || !obj->class_id.IsValid() ||
      obj->class_id.Index() >= design.classes.size()) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (mq.is_constraint_mode) {
    if (const auto it = obj->constraint_mode.find(mq.target_name);
        it != obj->constraint_mode.end()) {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, it->second ? 1u : 0u, true)};
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
  }
  if (mq.target_name.empty()) {
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromU64(32, obj->rand_mode_disabled ? 0u : 1u, true)};
  }
  if (const auto it = obj->field_rand_mode.find(mq.target_name); it != obj->field_rand_mode.end()) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, it->second ? 1u : 0u, true)};
  }
  const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
  if (const auto fit = cdef.field_index.find(mq.target_name); fit != cdef.field_index.end()) {
    const bool on = cdef.fields[fit->second].rand_qual != ir::RandQualifier::kNone;
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, on ? 1u : 0u, true)};
  }
  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
}

void Kernel::Impl::ExecCrvModeStmt(const ir::SimDesign& design, const StateBuffer& state,
                                   const ir::CrvModeIrStmt& ms, const std::vector<Logic4>& locals,
                                   uint64_t now, uint32_t rec_depth) {
  const EvalVal ov = EvalExpr(design, state, *ms.obj_expr, locals, now, rec_depth + 1);
  const auto raw_h = static_cast<uint32_t>(ov.logic.ToU64().value_or(0));
  auto* obj = hvl_heap.GetObject(ObjectId(raw_h));
  if (obj == nullptr || !obj->class_id.IsValid() ||
      obj->class_id.Index() >= design.classes.size()) {
    return;
  }
  const EvalVal vv = EvalExpr(design, state, *ms.value_expr, locals, now, rec_depth + 1);
  const bool enable = vv.logic.IsTrue();
  const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
  if (ms.is_constraint_mode) {
    if (ms.target_name.empty()) {
      for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
        if (cc.class_id == obj->class_id) {
          for (const ir::ConstraintBlockIR& blk : cc.constraints) {
            if (blk.name.starts_with("__svpp_")) {
              continue;
            }
            obj->constraint_mode.insert_or_assign(blk.name, enable);
          }
        }
      }
    } else {
      obj->constraint_mode.insert_or_assign(ms.target_name, enable);
    }
  } else {
    if (ms.target_name.empty()) {
      obj->rand_mode_disabled = !enable;
      for (const ir::ClassFieldMeta& fm : cdef.fields) {
        if (fm.rand_qual != ir::RandQualifier::kNone) {
          obj->field_rand_mode.insert_or_assign(fm.name, enable);
        }
      }
    } else {
      if (enable) {
        obj->rand_mode_disabled = false;
      }
      obj->field_rand_mode.insert_or_assign(ms.target_name, enable);
    }
  }
}

void Kernel::Impl::SnapshotStdRandArrays(const ir::SimDesign& design, const StateBuffer& state,
                                         const ir::RandomizeIrExpr& re,
                                         const std::vector<Logic4>& locals, uint64_t now,
                                         uint32_t rec_depth, SolveRequest& req) {
  const size_t n =
      std::min({re.std_targets.size(), re.std_target_names.size(), re.std_target_decls.size()});
  for (size_t i = 0; i < n; ++i) {
    const ir::RandFieldDecl& decl = re.std_target_decls[i];
    if (!decl.is_array) {
      continue;
    }
    const ir::IrLvalue& lv = re.std_targets[i];
    const uint32_t ew = std::max<uint32_t>(1u, decl.elem_width);
    std::vector<Logic4> elems;
    if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
        al != nullptr && al->indices.empty() && al->array.IsValid() &&
        al->array.Index() < design.arrays.size()) {
      const ir::SimArray& sa = design.arrays[al->array.Index()];
      elems.reserve(sa.total_elems);
      for (uint32_t k = 0u; k < sa.total_elems; ++k) {
        elems.push_back(ReadArrayElemWithOverlay(state, al->array, k)
                            .value_or(sa.elem_init)
                            .Resize(ew, decl.elem_signed));
      }
      req.array_values.insert_or_assign(re.std_target_names[i], std::move(elems));
      continue;
    }
    uint32_t dh = 0u;
    if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target); ll != nullptr) {
      if (active_ref_bindings_ != nullptr && ll->slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[ll->slot].has_value()) {
        const RefBinding& rb = *(*active_ref_bindings_)[ll->slot];
        if (rb.fixed_array.IsValid() && rb.fixed_array.Index() < design.arrays.size()) {
          const ir::SimArray& sa = design.arrays[rb.fixed_array.Index()];
          elems.reserve(sa.total_elems);
          for (uint32_t k = 0u; k < sa.total_elems; ++k) {
            elems.push_back(ReadArrayElemWithOverlay(state, rb.fixed_array, k)
                                .value_or(sa.elem_init)
                                .Resize(ew, decl.elem_signed));
          }
          req.array_values.insert_or_assign(re.std_target_names[i], std::move(elems));
          continue;
        }
        const EvalVal rv = ReadRefBinding(design, state, rb, now, rec_depth + 1);
        dh = static_cast<uint32_t>(rv.logic.ToU64().value_or(0));
      } else if (ll->slot < locals.size()) {
        dh = static_cast<uint32_t>(locals[ll->slot].ToU64().value_or(0));
      }
    } else if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target);
               sl != nullptr && sl->signal.IsValid()) {
      if (const auto sv = ReadEffectiveSignal(state, sl->signal); sv.has_value()) {
        dh = static_cast<uint32_t>(sv->ToU64().value_or(0));
      }
    } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target);
               ofl != nullptr && ofl->obj_expr != nullptr) {
      const EvalVal ov = EvalExpr(design, state, *ofl->obj_expr, locals, now, rec_depth + 1);
      const ObjectId oid(static_cast<uint32_t>(ov.logic.ToU64().value_or(0)));
      if (const auto* obj = hvl_heap.GetObject(oid);
          obj != nullptr && obj->class_id.IsValid() &&
          obj->class_id.Index() < design.classes.size()) {
        const auto& cdef = design.classes[obj->class_id.Index()];
        if (const auto fit = cdef.field_index.find(ofl->field_name);
            fit != cdef.field_index.end() && fit->second < obj->fields.size()) {
          dh = obj->fields[fit->second].AsHandle();
        }
      }
    }
    if (lv.hvl_kind == ir::HvlKind::kQueue) {
      if (const auto* q = hvl_heap.GetQueue(dh); q != nullptr) {
        const size_t qn = q->Size();
        elems.reserve(qn);
        for (size_t k = 0u; k < qn; ++k) {
          elems.push_back(q->Get(k).bits.Resize(ew, decl.elem_signed));
        }
      }
    } else if (lv.hvl_kind == ir::HvlKind::kAssocArray) {
      elems = SnapshotAssocArrayValues(hvl_heap, dh, ew, decl.elem_signed, re.std_target_names[i],
                                       nullptr);
    } else if (const auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
      const size_t dn = da->Size();
      elems.reserve(dn);
      for (size_t k = 0u; k < dn; ++k) {
        elems.push_back(da->Get(k).bits.Resize(ew, decl.elem_signed));
      }
    }
    req.array_values.insert_or_assign(re.std_target_names[i], std::move(elems));
  }
}

void Kernel::Impl::WritebackStdRandTargets(const ir::SimDesign& design, StateBuffer& state,
                                           const ir::RandomizeIrExpr& re,
                                           const SolveOutcome& outcome,
                                           std::vector<Logic4>& target_locs, uint64_t now,
                                           uint32_t rec_depth) {
  const size_t n = std::min(re.std_targets.size(), re.std_target_names.size());
  for (size_t i = 0; i < n; ++i) {
    const bool is_arr = (i < re.std_target_decls.size() && re.std_target_decls[i].is_array);
    if (!is_arr) {
      const ir::IrLvalue& lv = re.std_targets[i];
      const auto* whole_al = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
      const bool is_whole_arr = whole_al != nullptr && whole_al->indices.empty();
      if (lv.hvl_kind != ir::HvlKind::kNone || lv.is_real || is_whole_arr) {
        continue;
      }
      if (const auto ait = outcome.assignments.find(re.std_target_names[i]);
          ait != outcome.assignments.end()) {
        CommitBlockingLvalue(design, state, lv, ait->second, target_locs, now, current_proc_);
      }
      continue;
    }
    const auto ait = outcome.array_assignments.find(re.std_target_names[i]);
    if (ait == outcome.array_assignments.end()) {
      continue;
    }
    const ir::RandFieldDecl& decl = re.std_target_decls[i];
    const ir::IrLvalue& lv = re.std_targets[i];
    const uint32_t ew = std::max<uint32_t>(1u, decl.elem_width);
    const std::vector<Logic4>& vals = ait->second;
    if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
        al != nullptr && al->indices.empty() && al->array.IsValid() &&
        al->array.Index() < design.arrays.size()) {
      const ir::SimArray& sa = design.arrays[al->array.Index()];
      const size_t cnt = std::min<size_t>(vals.size(), sa.total_elems);
      for (size_t k = 0u; k < cnt; ++k) {
        CommitArrayWrite(state, al->array, static_cast<uint32_t>(k),
                         vals[k].Resize(ew, decl.elem_signed).ToTwoState(), std::nullopt, 0u);
      }
      continue;
    }
    uint32_t dh = 0u;
    uint32_t qcap = 0u;
    bool elem_4s = true;
    if (const auto* ll = std::get_if<ir::LocalLval>(&lv.target); ll != nullptr) {
      if (active_ref_bindings_ != nullptr && ll->slot < active_ref_bindings_->size() &&
          (*active_ref_bindings_)[ll->slot].has_value()) {
        const RefBinding& rb = *(*active_ref_bindings_)[ll->slot];
        if (rb.is_const) {
          continue;
        }
        if (rb.fixed_array.IsValid() && rb.fixed_array.Index() < design.arrays.size()) {
          const ir::SimArray& sa = design.arrays[rb.fixed_array.Index()];
          const size_t cnt = std::min<size_t>(vals.size(), sa.total_elems);
          for (size_t k = 0u; k < cnt; ++k) {
            CommitArrayWrite(state, rb.fixed_array, static_cast<uint32_t>(k),
                             vals[k].Resize(ew, decl.elem_signed).ToTwoState(), std::nullopt, 0u);
          }
          continue;
        }
        const EvalVal rv = ReadRefBinding(design, state, rb, now, rec_depth + 1);
        dh = static_cast<uint32_t>(rv.logic.ToU64().value_or(0));
      } else if (ll->slot < target_locs.size()) {
        dh = static_cast<uint32_t>(target_locs[ll->slot].ToU64().value_or(0));
      }
      if (current_local_metas_ != nullptr && ll->slot < current_local_metas_->size()) {
        qcap = (*current_local_metas_)[ll->slot].queue_capacity;
        elem_4s = (*current_local_metas_)[ll->slot].hvl_elem_four_state;
      }
    } else if (const auto* sl = std::get_if<ir::SignalLval>(&lv.target);
               sl != nullptr && sl->signal.IsValid()) {
      if (const auto sv = ReadEffectiveSignal(state, sl->signal); sv.has_value()) {
        dh = static_cast<uint32_t>(sv->ToU64().value_or(0));
      }
      if (sl->signal.Index() < design.signals.size()) {
        qcap = design.signals[sl->signal.Index()].queue_capacity;
        elem_4s = design.signals[sl->signal.Index()].hvl_elem_four_state;
      }
    } else if (const auto* ofl = ir::GetBoxedIf<ir::ObjFieldLval>(lv.target);
               ofl != nullptr && ofl->obj_expr != nullptr) {
      const EvalVal ov = EvalExpr(design, state, *ofl->obj_expr, target_locs, now, rec_depth + 1);
      const ObjectId oid(static_cast<uint32_t>(ov.logic.ToU64().value_or(0)));
      const auto* obj = hvl_heap.GetObject(oid);
      if (obj == nullptr || !obj->class_id.IsValid() ||
          obj->class_id.Index() >= design.classes.size()) {
        ReportNullHandleDeref("in std::randomize() for field", ofl->field_name, ofl->obj_expr->loc);
        continue;
      }
      const auto& cdef = design.classes[obj->class_id.Index()];
      if (const auto fit = cdef.field_index.find(ofl->field_name);
          fit != cdef.field_index.end() && fit->second < obj->fields.size()) {
        dh = obj->fields[fit->second].AsHandle();
        qcap = cdef.fields[fit->second].queue_capacity;
        elem_4s = cdef.fields[fit->second].four_state;
      } else {
        continue;
      }
    }
    if (lv.hvl_kind == ir::HvlKind::kQueue) {
      if (dh == 0u) {
        dh = hvl_heap.AllocQueue(ew, decl.elem_signed, false, qcap, false, {}, 0u,
                                 ir::HvlKind::kNone, {}, elem_4s);
        CommitBlockingLvalue(design, state, lv, Logic4::FromU64(64u, dh, false), target_locs, now,
                             current_proc_);
      }
      if (auto* q = hvl_heap.GetQueue(dh); q != nullptr) {
        const uint64_t old_bytes = q->ElemBytes();
        q->Clear();
        const size_t lim =
            (q->max_bound > 0u) ? std::min<size_t>(vals.size(), q->max_bound) : vals.size();
        for (size_t k = 0u; k < lim; ++k) {
          q->PushBack(HvlValue::FromLogic(vals[k].Resize(ew, decl.elem_signed).ToTwoState()));
        }
        if (!hvl_heap.AdjustSlotBytes(old_bytes, q->ElemBytes())) {
          ReportHeapLimitIfExceeded();
        }
      }
    } else if (lv.hvl_kind == ir::HvlKind::kAssocArray) {
      WriteAssocArrayValues(hvl_heap, dh, ew, decl.elem_signed, vals);
    } else {
      if (dh == 0u) {
        dh = hvl_heap.AllocDynArray(ew, decl.elem_signed, false, 0u, elem_4s, decl.fixed_array_lo,
                                    decl.fixed_array_descending);
        CommitBlockingLvalue(design, state, lv, Logic4::FromU64(64u, dh, false), target_locs, now,
                             current_proc_);
      }
      if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
        const uint64_t old_bytes = da->ElemBytes();
        const size_t lim = (!decl.is_dynamic_array && decl.fixed_array_size > 0u)
                               ? std::min<size_t>(vals.size(), decl.fixed_array_size)
                               : vals.size();
        da->Clear();
        da->Reserve(lim);
        for (size_t k = 0u; k < lim; ++k) {
          da->PushBack(HvlValue::FromLogic(vals[k].Resize(ew, decl.elem_signed).ToTwoState()));
        }
        if (!hvl_heap.AdjustSlotBytes(old_bytes, da->ElemBytes())) {
          ReportHeapLimitIfExceeded();
        }
      }
    }
  }
}

}  // namespace svpp::sim
