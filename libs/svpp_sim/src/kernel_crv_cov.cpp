#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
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
      sp.has_xz = !ev.logic.IsKnown();
      if (!sp.has_xz) {
        const Logic4 sized = ev.logic.Resize(cp.width, cp.is_signed);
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
  const EvalVal pv = EvalExpr(design, state, *stmt.path_expr, locals, now, rec_depth + 1);
  const std::string path = pv.str;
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
    auto res = solver.Solve(req);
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
  for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (fm.is_array) {
      const uint32_t dh = obj->fields[i].AsHandle();
      std::vector<Logic4> elems;
      if (const auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
        elems.reserve(da->elems.size());
        for (const HvlValue& ev : da->elems) {
          elems.push_back(ev.bits.Resize(fm.elem_width, fm.elem_signed));
        }
      }
      req.array_values.insert_or_assign(fm.name, std::move(elems));
    } else {
      req.state_values.insert_or_assign(fm.name,
                                        obj->fields[i].bits.Resize(fm.width, fm.is_signed));
    }
  }

  // 3. Call ConstraintSolver::Solve().
  auto res = solver.Solve(req);
  if (!res.has_value()) {
    runtime_error = std::move(res).error();
    stop_requested = true;
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (!res->sat) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  // 4. Write solved assignments back to object fields (respecting rand_mode / randomize(args)).
  obj = hvl_heap.GetObject(oid);
  if (obj != nullptr && !re.check_only) {
    for (size_t i = 0; i < cdef.fields.size() && i < obj->fields.size(); ++i) {
      const ir::ClassFieldMeta& fm = cdef.fields[i];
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
      if (fm.is_array) {
        if (const auto ait = res->array_assignments.find(fm.name);
            ait != res->array_assignments.end()) {
          uint32_t dh = obj->fields[i].AsHandle();
          if (dh == 0u) {
            dh = hvl_heap.AllocDynArray(fm.elem_width, fm.elem_signed, false);
            obj = hvl_heap.GetObject(oid);
            if (obj == nullptr) {
              break;
            }
            obj->fields[i] = HvlValue::FromHandle(dh);
          }
          if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
            da->elems.clear();
            da->elems.reserve(ait->second.size());
            for (const Logic4& ev : ait->second) {
              da->elems.push_back(
                  HvlValue::FromLogic(ev.Resize(fm.elem_width, fm.elem_signed).ToTwoState()));
            }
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
  }

  // 5. Invoke `post_randomize()` hook if defined (IEEE §18.6.1).
  if (const auto mit = cdef.vtable.find("post_randomize"); mit != cdef.vtable.end()) {
    const ObjectId saved = current_this_;
    current_this_ = oid;
    ir::FuncCallIrExpr hook_call;
    hook_call.subprogram_id = mit->second;
    (void)EvalPureOrMutatingFunc(design, state, hook_call, locals, now, rec_depth + 1);
    current_this_ = saved;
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
