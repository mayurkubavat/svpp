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

namespace svpp::sim {

using namespace detail;

namespace {

// =============================================================================
// 1. Nested Rand Sub-Object Constraint Prefix Cloning
// =============================================================================

ir::ConstraintExprPtr CloneConstraintExprWithPrefix(
    const ir::ConstraintExprPtr& expr, std::string_view prefix,
    const std::unordered_set<std::string>& bound_iters) {
  if (!expr) {
    return nullptr;
  }
  auto prefix_name = [&](const std::string& name) -> std::string {
    if (bound_iters.contains(name) || name.starts_with("__cap_")) {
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
          };
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          return ir::CArraySizeExpr{.array_name = prefix_name(node.array_name)};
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
    if (bound_iters.contains(name) || name.starts_with("__cap_")) {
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
            obj->constraint_mode.insert_or_assign(blk.name, enable);
          }
        }
      }
    } else {
      obj->constraint_mode.insert_or_assign(ms.target_name, enable);
    }
  } else {
    if (ms.target_name.empty()) {
      for (const ir::ClassFieldMeta& fm : cdef.fields) {
        if (fm.rand_qual != ir::RandQualifier::kNone) {
          obj->field_rand_mode.insert_or_assign(fm.name, enable);
        }
      }
    } else {
      obj->field_rand_mode.insert_or_assign(ms.target_name, enable);
    }
  }
}

}  // namespace svpp::sim
