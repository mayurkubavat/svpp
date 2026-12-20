#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ranges>
#include <sstream>
#include <unordered_set>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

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
          fe.array_name = prefix_name(node.array_name);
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

}  // namespace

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
    stop_requested = true;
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
    stop_requested = true;
    return;
  }
  const EvalVal pv = EvalExpr(design, state, *stmt.path_expr, locals, now, rec_depth + 1);
  std::filesystem::path db(pv.str);
  if (db.is_relative() && !active_work_dir.empty() && !db.empty())
    db = active_work_dir / db;
  const std::string path = db.string();
  if (stmt.is_load) {
    auto res = owner_kernel_->coverage_->LoadUcis(path);
    if (!res.has_value()) {
      runtime_error = std::move(res).error();
      stop_requested = true;
    }
  } else {
    auto st = owner_kernel_->coverage_->SetDbName(path);
    if (!st.has_value()) {
      runtime_error = std::move(st).error();
      stop_requested = true;
    }
  }
}

Kernel::Impl::EvalVal Kernel::Impl::EvalRandomizeExpr(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::RandomizeIrExpr& re,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  if (owner_kernel_ == nullptr || owner_kernel_->solver_ == nullptr) {
    runtime_error = Error::Make(
        ErrorCode::kUnsupportedConstruct,
        "randomize() invoked without a ConstraintSolver attached (disabled in --sim-only mode "
        "or built with SVPP_ENABLE_CRAVE=OFF)",
        re.receiver != nullptr ? re.receiver->loc : SourceLoc::Unknown());
    stop_requested = true;
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  ConstraintSolver& solver = *owner_kernel_->solver_;

  SolveRequest req;
  if (re.inline_constraint.has_value()) {
    req.inline_constraints.push_back(*re.inline_constraint);
  }
  for (const auto& [cap_name, cap_expr] : re.captured_state) {
    const EvalVal cv = EvalExpr(design, state, *cap_expr, locals, now, rec_depth + 1);
    req.state_values.insert_or_assign(cap_name, cv.logic);
  }

  if (re.is_std_randomize) {
    req.class_id = ClassId::Invalid();
    req.object_id = ObjectId::Invalid();
    req.adhoc_fields = re.std_target_decls;
    req.rng_seed = NextProcessSolveSeed(current_proc_);
    const auto t0 = profiler_enabled ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
    auto res = solver.Solve(req);
    if (profiler_enabled) {
      RecordConstraintProfile(
          "std::randomize", res.has_value() && res->sat,
          static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count()));
    }
    if (!res.has_value()) {
      runtime_error = std::move(res).error();
      stop_requested = true;
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (!res->sat) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if (mut_state_for_calls_ != nullptr) {
      std::vector<Logic4> tmp_locs = locals;
      std::vector<Logic4>& target_locs =
          (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
      for (size_t i = 0; i < re.std_targets.size() && i < re.std_target_names.size(); ++i) {
        if (const auto ait = res->assignments.find(re.std_target_names[i]);
            ait != res->assignments.end()) {
          CommitBlockingLvalue(design, *mut_state_for_calls_, re.std_targets[i], ait->second,
                               target_locs, now, current_proc_);
        }
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
  }

  // Class object `obj.randomize() [with { ... }]` (IEEE 1800-2023 §18.6)
  const EvalVal rv = EvalExpr(design, state, *re.receiver, locals, now, rec_depth + 1);
  const auto raw_h = static_cast<uint32_t>(rv.logic.ToU64().value_or(0));
  const ObjectId oid(raw_h);
  auto* obj = hvl_heap.GetObject(oid);
  if (obj == nullptr || !obj->class_id.IsValid() ||
      obj->class_id.Index() >= design.classes.size()) {
    runtime_error = Error::Make(ErrorCode::kRuntime, "null object dereference in randomize()",
                                re.receiver->loc);
    stop_requested = true;
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  const ClassId cid = obj->class_id;
  const ir::SimClassDef& cdef = design.classes[cid.Index()];

  // 1. Invoke `pre_randomize()` hook if defined on class or base class (IEEE §18.6.1).
  if (const auto mit = cdef.vtable.find("pre_randomize"); mit != cdef.vtable.end()) {
    const ObjectId saved = current_this_;
    current_this_ = oid;
    ir::FuncCallIrExpr hook_call;
    hook_call.subprogram_id = mit->second;
    (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
    current_this_ = saved;
    obj = hvl_heap.GetObject(oid);
    if (obj == nullptr) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  // 2. Snapshot current field values, array values, and mode maps into SolveRequest.
  req.class_id = cid;
  req.object_id = oid;
  req.rng_seed = NextObjectSolveSeed(oid);
  req.field_rand_mode = obj->field_rand_mode;
  req.constraint_mode = obj->constraint_mode;
  std::unordered_set<std::string> only_set;
  if (re.check_only) {
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      req.field_rand_mode.insert_or_assign(fm.name, false);
    }
  } else if (!re.only_fields.empty()) {
    only_set.insert(re.only_fields.begin(), re.only_fields.end());
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      req.field_rand_mode.insert_or_assign(fm.name, only_set.contains(fm.name));
    }
  }

  // Fast path check: only walk nested class handles if at least one handle field is non-null.
  struct NestedRandObj {
    ObjectId oid = ObjectId::Invalid();
    ClassId cid = ClassId::Invalid();
    std::string prefix;
    bool active_rand = false;
  };
  auto is_obj_array_field = [](const ir::ClassFieldMeta& fm) noexcept {
    return fm.class_id.IsValid() && (fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
                                     fm.hvl_kind == ir::HvlKind::kQueue);
  };
  auto is_arr_or_q_field = [](const ir::ClassFieldMeta& fm) noexcept {
    return fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
           fm.hvl_kind == ir::HvlKind::kQueue;
  };
  std::vector<NestedRandObj> nested_objs;
  bool has_non_null_handle = false;
  for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid() &&
        obj->fields[i].AsHandle() != 0u) {
      has_non_null_handle = true;
      break;
    }
    if (is_obj_array_field(fm) && obj->fields[i].AsHandle() != 0u) {
      has_non_null_handle = true;
      break;
    }
  }

  if (has_non_null_handle) {
    std::unordered_set<uint32_t> visited;
    visited.insert(oid.raw);
    auto collect_nested = [&](auto& self, ObjectId parent_oid, const std::string& parent_prefix,
                              bool parent_active_rand, bool is_root) -> void {
      const auto* pobj = hvl_heap.GetObject(parent_oid);
      if (pobj == nullptr || !pobj->class_id.IsValid() ||
          pobj->class_id.Index() >= design.classes.size()) {
        return;
      }
      const ir::SimClassDef& pcdef = design.classes[pobj->class_id.Index()];
      struct ChildHandle {
        ObjectId sub_oid = ObjectId::Invalid();
        std::string sub_prefix;
        bool active_rand = false;
      };
      std::vector<ChildHandle> children;
      for (size_t i = 0; i < pcdef.fields.size() && i < pobj->fields.size(); ++i) {
        const ir::ClassFieldMeta& fm = pcdef.fields[i];
        const bool scalar_obj = (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid());
        const bool array_obj = is_obj_array_field(fm);
        if (!scalar_obj && !array_obj) {
          continue;
        }
        bool handle_active_rand = false;
        if (is_root && !only_set.empty()) {
          handle_active_rand = only_set.contains(fm.name);
        } else if (parent_active_rand && fm.rand_qual != ir::RandQualifier::kNone) {
          handle_active_rand = true;
          if (const auto mit = pobj->field_rand_mode.find(fm.name);
              mit != pobj->field_rand_mode.end() && !mit->second) {
            handle_active_rand = false;
          }
        }
        const std::string field_prefix =
            parent_prefix.empty() ? fm.name : fmt::format("{}.{}", parent_prefix, fm.name);
        if (scalar_obj) {
          const uint32_t sub_raw = pobj->fields[i].AsHandle();
          if (sub_raw == 0u) {
            continue;
          }
          children.push_back(ChildHandle{
              .sub_oid = ObjectId(sub_raw),
              .sub_prefix = field_prefix,
              .active_rand = handle_active_rand,
          });
        } else {
          const uint32_t ah = pobj->fields[i].AsHandle();
          if (const auto* da = hvl_heap.GetDynArray(ah); da != nullptr) {
            for (size_t idx = 0; idx < da->elems.size(); ++idx) {
              const uint32_t sub_raw = da->elems[idx].AsHandle();
              if (sub_raw == 0u) {
                continue;
              }
              children.push_back(ChildHandle{
                  .sub_oid = ObjectId(sub_raw),
                  .sub_prefix = fmt::format("{}__elem_{}", field_prefix, idx),
                  .active_rand = handle_active_rand,
              });
            }
          } else if (const auto* q = hvl_heap.GetQueue(ah); q != nullptr) {
            for (size_t idx = 0; idx < q->elems.size(); ++idx) {
              const uint32_t sub_raw = q->elems[idx].AsHandle();
              if (sub_raw == 0u) {
                continue;
              }
              children.push_back(ChildHandle{
                  .sub_oid = ObjectId(sub_raw),
                  .sub_prefix = fmt::format("{}__elem_{}", field_prefix, idx),
                  .active_rand = handle_active_rand,
              });
            }
          }
        }
      }

      for (const ChildHandle& ch : children) {
        if (!visited.insert(ch.sub_oid.raw).second) {
          continue;  // Cycle guard
        }
        auto* sobj = hvl_heap.GetObject(ch.sub_oid);
        if (sobj == nullptr || !sobj->class_id.IsValid() ||
            sobj->class_id.Index() >= design.classes.size()) {
          continue;
        }
        const ClassId sub_cid = sobj->class_id;
        const ir::SimClassDef& scdef = design.classes[sub_cid.Index()];

        // IEEE 1800-2023 §18.6.1: invoke `pre_randomize()` on active nested rand sub-objects.
        if (ch.active_rand) {
          if (const auto mit = scdef.vtable.find("pre_randomize"); mit != scdef.vtable.end()) {
            const ObjectId saved = current_this_;
            current_this_ = ch.sub_oid;
            ir::FuncCallIrExpr hook_call;
            hook_call.subprogram_id = mit->second;
            (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
            current_this_ = saved;
            sobj = hvl_heap.GetObject(ch.sub_oid);
            if (sobj == nullptr) {
              continue;
            }
          }
        }

        nested_objs.push_back(NestedRandObj{
            .oid = ch.sub_oid,
            .cid = sub_cid,
            .prefix = ch.sub_prefix,
            .active_rand = ch.active_rand,
        });

        for (size_t i = 0; i < scdef.fields.size() && i < sobj->fields.size(); ++i) {
          const ir::ClassFieldMeta& sfm = scdef.fields[i];
          if (sfm.class_id.IsValid() && sfm.hvl_kind == ir::HvlKind::kClassObject) {
            continue;
          }
          const bool sfm_arr = is_arr_or_q_field(sfm);
          const bool sfm_handle_elem = sfm.class_id.IsValid();
          const std::string pfx_name = fmt::format("{}.{}", ch.sub_prefix, sfm.name);
          bool sfm_rand = false;
          if (!sfm_handle_elem && ch.active_rand && !re.check_only &&
              sfm.rand_qual != ir::RandQualifier::kNone) {
            sfm_rand = true;
            if (const auto mit = sobj->field_rand_mode.find(sfm.name);
                mit != sobj->field_rand_mode.end() && !mit->second) {
              sfm_rand = false;
            }
          }
          req.field_rand_mode.insert_or_assign(pfx_name, sfm_rand);
          const uint32_t ew = sfm_arr ? std::max<uint32_t>(1u, sfm.elem_width) : sfm.width;
          req.adhoc_fields.push_back(ir::RandFieldDecl{
              .name = pfx_name,
              .field_index = sfm.field_index,
              .width = ew,
              .is_signed = sfm_arr ? sfm.elem_signed : sfm.is_signed,
              .qual = (!sfm_handle_elem && ch.active_rand && !re.check_only)
                          ? sfm.rand_qual
                          : ir::RandQualifier::kNone,
              .is_array = sfm_arr,
              .is_dynamic_array = sfm.is_dynamic_array ||
                                  (sfm.hvl_kind == ir::HvlKind::kQueue && !sfm_handle_elem &&
                                   sfm.rand_qual != ir::RandQualifier::kNone),
              .fixed_array_size = sfm.fixed_array_size,
              .elem_width = ew,
              .elem_signed = sfm.elem_signed,
              .loc = SourceLoc::Unknown(),
          });
          if (sfm_arr) {
            const uint32_t dh = sobj->fields[i].AsHandle();
            std::vector<Logic4> elems;
            if (const auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
              elems.reserve(da->elems.size());
              for (const HvlValue& ev : da->elems) {
                elems.push_back(ev.bits.Resize(ew, sfm.elem_signed));
              }
            } else if (const auto* q = hvl_heap.GetQueue(dh); q != nullptr) {
              elems.reserve(q->elems.size());
              for (const HvlValue& ev : q->elems) {
                elems.push_back(ev.bits.Resize(ew, sfm.elem_signed));
              }
            }
            req.array_values.insert_or_assign(pfx_name, std::move(elems));
          } else {
            req.state_values.insert_or_assign(
                pfx_name, sobj->fields[i].bits.Resize(sfm.width, sfm.is_signed));
          }
        }

        if (ch.active_rand) {
          for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
            if (cc.class_id != sub_cid) {
              continue;
            }
            for (const ir::ConstraintBlockIR& blk : cc.constraints) {
              bool enabled = blk.enabled_by_default;
              if (const auto mit = sobj->constraint_mode.find(blk.name);
                  mit != sobj->constraint_mode.end()) {
                enabled = mit->second;
              }
              if (enabled) {
                req.inline_constraints.push_back(
                    CloneConstraintBlockWithPrefix(blk, ch.sub_prefix));
              }
            }
            break;
          }
        }

        self(self, ch.sub_oid, ch.sub_prefix, ch.active_rand, /*is_root=*/false);
      }
    };
    collect_nested(collect_nested, oid, "", /*parent_active_rand=*/true, /*is_root=*/true);
    obj = hvl_heap.GetObject(oid);
    if (obj == nullptr) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.class_id.IsValid()) {
      continue;
    }
    if (fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
        fm.hvl_kind == ir::HvlKind::kDynArray) {
      const uint32_t dh = obj->fields[i].AsHandle();
      std::vector<Logic4> elems;
      const uint32_t ew = std::max<uint32_t>(1u, fm.elem_width);
      if (const auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
        elems.reserve(da->elems.size());
        for (const HvlValue& ev : da->elems) {
          elems.push_back(ev.bits.Resize(ew, fm.elem_signed));
        }
      } else if (const auto* q = hvl_heap.GetQueue(dh); q != nullptr) {
        elems.reserve(q->elems.size());
        for (const HvlValue& ev : q->elems) {
          elems.push_back(ev.bits.Resize(ew, fm.elem_signed));
        }
      }
      req.array_values.insert_or_assign(fm.name, std::move(elems));
    } else {
      req.state_values.insert_or_assign(fm.name,
                                        obj->fields[i].bits.Resize(fm.width, fm.is_signed));
    }
  }

  // 3. Call ConstraintSolver::Solve().
  const auto t0 =
      profiler_enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  auto res = solver.Solve(req);
  if (profiler_enabled) {
    RecordConstraintProfile(
        cdef.name, res.has_value() && res->sat,
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count()));
  }
  if (!res.has_value()) {
    runtime_error = std::move(res).error();
    stop_requested = true;
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (!res->sat) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  auto write_array_field = [&](ObjectId target_oid, size_t field_idx, const ir::ClassFieldMeta& fm,
                               const std::vector<Logic4>& vals) {
    auto* target_obj = hvl_heap.GetObject(target_oid);
    if (target_obj == nullptr || field_idx >= target_obj->fields.size()) {
      return;
    }
    const uint32_t ew = std::max<uint32_t>(1u, fm.elem_width);
    uint32_t dh = target_obj->fields[field_idx].AsHandle();
    if (fm.hvl_kind == ir::HvlKind::kQueue) {
      if (dh == 0u) {
        dh = hvl_heap.AllocQueue(ew, fm.elem_signed, false, fm.queue_capacity);
        target_obj = hvl_heap.GetObject(target_oid);
        if (target_obj == nullptr) {
          return;
        }
        target_obj->fields[field_idx] = HvlValue::FromHandle(dh);
      }
      if (auto* q = hvl_heap.GetQueue(dh); q != nullptr) {
        q->elems.clear();
        for (const Logic4& ev : vals) {
          q->elems.push_back(HvlValue::FromLogic(ev.Resize(ew, fm.elem_signed).ToTwoState()));
        }
      }
    } else {
      if (dh == 0u) {
        dh = hvl_heap.AllocDynArray(ew, fm.elem_signed, false);
        target_obj = hvl_heap.GetObject(target_oid);
        if (target_obj == nullptr) {
          return;
        }
        target_obj->fields[field_idx] = HvlValue::FromHandle(dh);
      }
      if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
        da->elems.clear();
        da->elems.reserve(vals.size());
        for (const Logic4& ev : vals) {
          da->elems.push_back(HvlValue::FromLogic(ev.Resize(ew, fm.elem_signed).ToTwoState()));
        }
      }
    }
  };

  // 4. Write solved assignments back to object fields (respecting rand_mode / randomize(args)).
  obj = hvl_heap.GetObject(oid);
  if (obj != nullptr && !re.check_only) {
    for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
      const ir::ClassFieldMeta& fm = cdef.fields[i];
      if (fm.class_id.IsValid()) {
        // IEEE 1800-2023 §18.4: Randomization shall never overwrite an object handle.
        continue;
      }
      if (!only_set.empty()) {
        if (!only_set.contains(fm.name)) {
          continue;
        }
      } else {
        if (fm.rand_qual == ir::RandQualifier::kNone) {
          continue;
        }
        if (const auto mit = obj->field_rand_mode.find(fm.name);
            mit != obj->field_rand_mode.end() && !mit->second) {
          continue;
        }
      }
      if (is_arr_or_q_field(fm)) {
        if (const auto ait = res->array_assignments.find(fm.name);
            ait != res->array_assignments.end()) {
          write_array_field(oid, i, fm, ait->second);
          obj = hvl_heap.GetObject(oid);
          if (obj == nullptr) {
            break;
          }
        }
      } else if (const auto ait = res->assignments.find(fm.name); ait != res->assignments.end()) {
        Logic4 v = ait->second.Resize(fm.width, fm.is_signed);
        if (!fm.four_state) {
          v = v.ToTwoState();
        }
        obj->fields[i] = HvlValue::FromLogic(std::move(v));
      }
    }

    // Write solved prefixed assignments back to each active nested sub-object.
    for (const NestedRandObj& nested : nested_objs) {
      if (!nested.active_rand) {
        continue;
      }
      auto* sobj = hvl_heap.GetObject(nested.oid);
      if (sobj == nullptr || !nested.cid.IsValid() || nested.cid.Index() >= design.classes.size()) {
        continue;
      }
      const ir::SimClassDef& scdef = design.classes[nested.cid.Index()];
      for (size_t i = 0; i < scdef.fields.size() && i < sobj->fields.size(); ++i) {
        const ir::ClassFieldMeta& sfm = scdef.fields[i];
        if (sfm.class_id.IsValid() || sfm.rand_qual == ir::RandQualifier::kNone) {
          continue;
        }
        if (const auto mit = sobj->field_rand_mode.find(sfm.name);
            mit != sobj->field_rand_mode.end() && !mit->second) {
          continue;
        }
        const std::string pfx_name = fmt::format("{}.{}", nested.prefix, sfm.name);
        if (is_arr_or_q_field(sfm)) {
          if (const auto ait = res->array_assignments.find(pfx_name);
              ait != res->array_assignments.end()) {
            write_array_field(nested.oid, i, sfm, ait->second);
            sobj = hvl_heap.GetObject(nested.oid);
            if (sobj == nullptr) {
              break;
            }
          }
        } else if (const auto ait = res->assignments.find(pfx_name);
                   ait != res->assignments.end()) {
          Logic4 v = ait->second.Resize(sfm.width, sfm.is_signed);
          if (!sfm.four_state) {
            v = v.ToTwoState();
          }
          sobj->fields[i] = HvlValue::FromLogic(std::move(v));
        }
      }
    }
  }

  // 5. Invoke `post_randomize()` hook if defined on root and active nested sub-objects (§18.6.1).
  if (const auto mit = cdef.vtable.find("post_randomize"); mit != cdef.vtable.end()) {
    const ObjectId saved = current_this_;
    current_this_ = oid;
    ir::FuncCallIrExpr hook_call;
    hook_call.subprogram_id = mit->second;
    (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
    current_this_ = saved;
  }
  for (const NestedRandObj& nested : nested_objs) {
    if (!nested.active_rand || !nested.cid.IsValid() ||
        nested.cid.Index() >= design.classes.size()) {
      continue;
    }
    const ir::SimClassDef& scdef = design.classes[nested.cid.Index()];
    if (const auto mit = scdef.vtable.find("post_randomize"); mit != scdef.vtable.end()) {
      const ObjectId saved = current_this_;
      current_this_ = nested.oid;
      ir::FuncCallIrExpr hook_call;
      hook_call.subprogram_id = mit->second;
      (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
      current_this_ = saved;
    }
  }

  return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
}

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
