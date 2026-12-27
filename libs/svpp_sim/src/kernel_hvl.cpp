// =============================================================================
// kernel_hvl.cpp — HVL Object Allocation, Checked Casts & Indexed Container Reads
// =============================================================================

/// @file kernel_hvl.cpp
/// @brief Implements IEEE 1800-2023 HVL heap allocation (`EvalHvlNew`),
///        checked dynamic casts (`PerformCheckedCast`), receiver kind/enum
///        type inference (`InferReceiverHvlKind`, `InferReceiverEnumId`),
///        local string pooling, and container/string/ref-array indexed reads
///        (`EvalHvlIndexRead`).
///
/// Member field reads and expression-level HVL method dispatch live in
/// `kernel_hvl_method.cpp`; DPI-C import calls live in `kernel_dpi_call.cpp`.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

// =============================================================================
// 1. Local String Pool & Checked Casts (IEEE 1800-2023 §6.24.2 / §6.19.4)
// =============================================================================

uint64_t Kernel::Impl::InternLocalString(std::string_view sv) {
  if (!CheckHeapBudget(sv.size() + 64u)) {
    return 0u;
  }
  const uint64_t id = next_local_str_id++;
  local_string_pool.emplace(id, std::string(sv));
  return id;
}

std::string Kernel::Impl::LookupLocalString(uint64_t id) const {
  const auto it = local_string_pool.find(id);
  return (it != local_string_pool.end()) ? it->second : std::string{};
}

bool Kernel::Impl::PerformCheckedCast(const ir::SimDesign& design, StateBuffer& state,
                                      const ir::IrLvalue& dest_lv, const Logic4& src_bits,
                                      std::optional<std::string_view> src_str,
                                      std::vector<Logic4>& target_locs, uint64_t now,
                                      ProcessId driver) {
  // 1. Class handle checked inheritance cast (IEEE 1800-2023 §6.24.2).
  if (dest_lv.hvl_kind == ir::HvlKind::kClassObject && dest_lv.class_id.IsValid()) {
    const auto h = static_cast<uint32_t>(src_bits.ToU64().value_or(0));
    if (h == 0u) {
      // `null` casts cleanly to any class handle.
      CommitBlockingLvalue(design, state, dest_lv, Logic4::Zero(64, false), target_locs, now,
                           driver);
      return true;
    }
    const auto* obj = hvl_heap.GetObject(ObjectId(h));
    if (obj == nullptr) {
      return false;
    }
    // Depth-first walk of base classes and implemented interface classes with cycle guard.
    std::vector<size_t> stack;
    stack.push_back(obj->class_id.Index());
    for (uint32_t guard = 0; guard < 128u && !stack.empty(); ++guard) {
      const size_t cur_idx = stack.back();
      stack.pop_back();
      if (cur_idx >= design.classes.size()) {
        continue;
      }
      const ir::SimClassDef& cdef = design.classes[cur_idx];
      if (cdef.id == dest_lv.class_id) {
        CommitBlockingLvalue(design, state, dest_lv, src_bits, target_locs, now, driver);
        return true;
      }
      if (cdef.base_class.IsValid()) {
        stack.push_back(cdef.base_class.Index());
      }
      for (const ClassId iid : cdef.implemented_interfaces) {
        if (iid.IsValid()) {
          stack.push_back(iid.Index());
        }
      }
    }
    return false;
  }

  // 2. Enum value membership checked cast (IEEE 1800-2023 §6.19.4).
  if (dest_lv.enum_id.has_value() && *dest_lv.enum_id < design.enums.size()) {
    const ir::SimEnumDef& edef = design.enums[*dest_lv.enum_id];
    const Logic4 resized = src_bits.Resize(edef.width, edef.is_signed);
    for (const auto& [mname, mval] : edef.members) {
      (void)mname;
      if (EvalCaseEq(resized, mval, false).IsTrue()) {
        CommitBlockingLvalue(design, state, dest_lv, resized, target_locs, now, driver);
        return true;
      }
    }
    return false;
  }

  // 3. Fallback: assign directly.
  CommitBlockingLvalue(design, state, dest_lv, src_bits, target_locs, now, driver, src_str);
  return true;
}

// =============================================================================
// 2. HVL Heap Allocation (`new` for Semaphores, Mailboxes, Arrays, Objects, CGs)
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlNew(const ir::SimDesign& design,
                                               const StateBuffer& state, const ir::HvlNewIrExpr& ne,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               uint32_t rec_depth) {
  if (ShouldHaltExecution()) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
  }
  if (ne.kind == ir::HvlKind::kSemaphore) {
    int64_t keys = 0;
    if (ne.size_or_bound != nullptr) {
      const EvalVal kv = EvalExpr(design, state, *ne.size_or_bound, locals, now, rec_depth);
      keys = static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
    }
    const uint32_t h = hvl_heap.AllocSemaphore(keys);
    if (h == 0u) {
      ReportHeapLimitIfExceeded();
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, h, false)};
  }
  if (ne.kind == ir::HvlKind::kMailbox) {
    uint32_t bound = 0;
    if (ne.size_or_bound != nullptr) {
      const EvalVal bv = EvalExpr(design, state, *ne.size_or_bound, locals, now, rec_depth);
      bound = static_cast<uint32_t>(bv.logic.ToU64().value_or(0));
    }
    const uint32_t h = hvl_heap.AllocMailbox(bound);
    if (h == 0u) {
      ReportHeapLimitIfExceeded();
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, h, false)};
  }
  if (ne.kind == ir::HvlKind::kDynArray) {
    uint32_t sz = 0;
    if (ne.size_or_bound != nullptr) {
      const EvalVal sv = EvalExpr(design, state, *ne.size_or_bound, locals, now, rec_depth);
      sz = static_cast<uint32_t>(sv.logic.ToU64().value_or(0));
    }
    const uint64_t elem_bytes = static_cast<uint64_t>(sz) * sizeof(HvlValue);
    if (!CheckHeapBudget(elem_bytes)) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    // IEEE 1800-2023 §7.5.1: Dynamic array copy-constructor `new [N] (src_arr)`.
    std::vector<HvlValue> init_elems;
    uint32_t elem_w = ne.elem_width;
    bool elem_sg = ne.elem_signed;
    bool elem_str = ne.elem_is_string;
    bool elem_is_h = ne.elem_is_handle;
    uint32_t elem_max_b = ne.elem_max_bound;
    if (!ne.args.empty() && ne.args[0] != nullptr) {
      const EvalVal src_v = EvalExpr(design, state, *ne.args[0], locals, now, rec_depth + 1);
      const auto src_h = static_cast<uint32_t>(src_v.logic.ToU64().value_or(0));
      if (const auto* src_da = hvl_heap.GetDynArray(src_h); src_da != nullptr) {
        init_elems = src_da->elems;
        elem_w = src_da->elem_width;
        elem_sg = src_da->elem_signed;
        elem_str = src_da->elem_string;
        elem_is_h = src_da->elem_is_handle;
        if (elem_max_b == 0u) {
          elem_max_b = src_da->elem_max_bound;
        }
      } else if (const auto* src_q = hvl_heap.GetQueue(src_h); src_q != nullptr) {
        init_elems.assign(src_q->elems.begin(), src_q->elems.end());
        elem_w = src_q->elem_width;
        elem_sg = src_q->elem_signed;
        elem_str = src_q->elem_string;
        elem_is_h = src_q->elem_is_handle;
        if (elem_max_b == 0u) {
          elem_max_b = src_q->elem_max_bound;
        }
      }
    }
    const uint32_t h = hvl_heap.AllocDynArray(elem_w, elem_sg, elem_str, 0u, false, 0, false,
                                              elem_is_h, {}, elem_max_b);
    if (h == 0u) {
      hvl_heap.ReleaseBytes(elem_bytes);
      ReportHeapLimitIfExceeded();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      da->elems.resize(sz, HvlValue::FromLogic(Logic4::Zero(elem_w, elem_sg)));
      const size_t copy_n = std::min<size_t>(sz, init_elems.size());
      for (size_t ci = 0; ci < copy_n; ++ci) {
        da->elems[ci] = std::move(init_elems[ci]);
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, h, false)};
  }
  if (ne.is_shallow_copy && ne.kind == ir::HvlKind::kClassObject) {
    return EvalShallowCopyObject(design, state, ne, locals, now, rec_depth);
  }
  if (ne.kind == ir::HvlKind::kClassObject && ne.class_id.IsValid() &&
      ne.class_id.Index() < design.classes.size()) {
    const ir::SimClassDef& cdef = design.classes[ne.class_id.Index()];
    const ObjectId oid = hvl_heap.AllocObject(ne.class_id, cdef.fields.size());
    if (!oid.IsValid()) {
      ReportHeapLimitIfExceeded();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    RecordClassAlloc(ne.class_id);
    RegisterGcHvlProc(current_proc_);
    SeedNewObjectRng(oid);
    if (!InitObjectFields(design, state, oid, cdef, locals, now, rec_depth)) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    // Evaluate constructor arguments in caller scope before switching `current_this_`.
    if (cdef.constructor_id.has_value()) {
      ir::FuncCallIrExpr ctor;
      ctor.subprogram_id = *cdef.constructor_id;
      for (const ir::IrExprPtr& a : ne.args) {
        const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
        ctor.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = av.is_string ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                                 : ir::IrExprVariant(
                                       ir::ConstExpr{.value = av.logic, .is_real = av.is_real}),
            .loc = a->loc,
        }));
      }
      const ObjectId saved = current_this_;
      current_this_ = oid;
      (void)EvalPureOrMutatingFunc(design, state, ctor, locals, now, rec_depth + 1);
      current_this_ = saved;
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, oid.raw, false)};
  }
  if (ne.kind == ir::HvlKind::kCovergroup && ne.covergroup_id.has_value() &&
      *ne.covergroup_id < design.covergroups.size()) {
    if (owner_kernel_ == nullptr || owner_kernel_->coverage_ == nullptr) {
      runtime_error = Error::Make(
          ErrorCode::kUnsupportedConstruct,
          "covergroup instantiation requires a CoverageCollector (disabled in --sim-only mode "
          "or built with SVPP_ENABLE_FC4SC=OFF)",
          SourceLoc::Unknown());
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    const ir::SimCovergroup& scg = design.covergroups[*ne.covergroup_id];
    const std::string iname = ne.inst_name.empty() ? scg.name : ne.inst_name;
    auto inst_res = owner_kernel_->coverage_->Instantiate(scg.name, iname);
    if (!inst_res.has_value()) {
      runtime_error = std::move(inst_res).error();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    const uint32_t cg_h =
        hvl_heap.AllocCovergroup(*ne.covergroup_id, *inst_res, current_this_, iname);
    if (cg_h == 0u) {
      ReportHeapLimitIfExceeded();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    if (!scg.event_sensitivity.empty()) {
      RegisterEventCovTrigger(design, cg_h, *ne.covergroup_id);
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, cg_h, false)};
  }
  return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
}

// =============================================================================
// 3. Receiver Kind & Enum Type Inference
// =============================================================================

ClassId Kernel::Impl::InferReceiverClassId(const ir::SimDesign& design, const ir::IrExpr& recv,
                                           uint32_t depth) const {
  if (depth >= 16u) {
    return ClassId::Invalid();
  }
  if (std::holds_alternative<ir::ThisIrExpr>(recv.node)) {
    if (current_this_.IsValid()) {
      if (const auto* obj = hvl_heap.GetObject(current_this_); obj != nullptr) {
        return obj->class_id;
      }
    }
    return ClassId::Invalid();
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
      return (*current_local_metas_)[lr->slot].class_id;
    }
    return ClassId::Invalid();
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    if (sr->signal.Index() < design.signals.size()) {
      return design.signals[sr->signal.Index()].class_id;
    }
    return ClassId::Invalid();
  }
  if (const auto* ne = std::get_if<ir::HvlNewIrExpr>(&recv.node); ne != nullptr) {
    return ne->class_id;
  }
  if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&recv.node);
      fc != nullptr && fc->subprogram_id < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[fc->subprogram_id];
    if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
      return sub.locals[sub.return_slot].class_id;
    }
    return ClassId::Invalid();
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node);
      of != nullptr && of->obj_expr != nullptr) {
    const ClassId base_cid = InferReceiverClassId(design, *of->obj_expr, depth + 1u);
    if (base_cid.IsValid() && base_cid.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[base_cid.Index()];
      if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
        return cdef.fields[fit->second].class_id;
      }
      if (const auto sfit = cdef.static_fields.find(of->field_name);
          sfit != cdef.static_fields.end() && sfit->second.Index() < design.signals.size()) {
        return design.signals[sfit->second.Index()].class_id;
      }
      if (const auto mit = cdef.vtable.find(of->field_name);
          mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
        const ir::SimSubprogram& sub = design.subprograms[mit->second];
        if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
          return sub.locals[sub.return_slot].class_id;
        }
      }
    }
    return ClassId::Invalid();
  }
  if (const auto* mc = std::get_if<ir::HvlMethodCallIrExpr>(&recv.node);
      mc != nullptr && mc->receiver != nullptr) {
    const ClassId base_cid = InferReceiverClassId(design, *mc->receiver, depth + 1u);
    if (base_cid.IsValid() && base_cid.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[base_cid.Index()];
      if (const auto mit = cdef.vtable.find(mc->method);
          mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
        const ir::SimSubprogram& sub = design.subprograms[mit->second];
        if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
          return sub.locals[sub.return_slot].class_id;
        }
      }
    }
    return ClassId::Invalid();
  }
  if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&recv.node); rd != nullptr) {
    if (rd->elem_kind != ir::HvlKind::kNone && rd->elem_kind != ir::HvlKind::kClassObject) {
      return ClassId::Invalid();
    }
    if (rd->handle_expr != nullptr) {
      return InferReceiverClassId(design, *rd->handle_expr, depth + 1u);
    }
    if (rd->handle_sig.IsValid() && rd->handle_sig.Index() < design.signals.size()) {
      return design.signals[rd->handle_sig.Index()].class_id;
    }
    if (rd->local_slot.has_value() && current_local_metas_ != nullptr &&
        *rd->local_slot < current_local_metas_->size()) {
      return (*current_local_metas_)[*rd->local_slot].class_id;
    }
    return ClassId::Invalid();
  }
  if (const auto* te = std::get_if<ir::TernaryIrExpr>(&recv.node); te != nullptr) {
    if (te->then_expr != nullptr) {
      if (const ClassId tc = InferReceiverClassId(design, *te->then_expr, depth + 1u);
          tc.IsValid()) {
        return tc;
      }
    }
    if (te->else_expr != nullptr) {
      return InferReceiverClassId(design, *te->else_expr, depth + 1u);
    }
    return ClassId::Invalid();
  }
  return ClassId::Invalid();
}

ir::HvlKind Kernel::Impl::InferReceiverHvlKind(const ir::SimDesign& design,
                                               const ir::IrExpr& recv) const {
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(recv.node) ||
      std::holds_alternative<ir::ScopeArrayIndexIrExpr>(recv.node)) {
    return ir::HvlKind::kVirtualInterface;
  }
  if (const auto* cl = std::get_if<ir::CollectionLitIrExpr>(&recv.node); cl != nullptr) {
    return cl->kind;
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    return design.signals[sr->signal.Index()].hvl_kind;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
      return (*current_local_metas_)[lr->slot].hvl_kind;
    }
  }
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&recv.node)) {
    const auto& array = design.arrays[ar->array.Index()];
    return ar->indices.size() == array.dims.size() ? array.hvl_elem_kind : ir::HvlKind::kNone;
  }
  if (std::holds_alternative<ir::ThisIrExpr>(recv.node)) {
    return ir::HvlKind::kClassObject;
  }
  if (const auto* sf = std::get_if<ir::SysFuncIrExpr>(&recv.node);
      sf != nullptr && sf->kind == ir::SysFuncKind::kProcessSelf) {
    return ir::HvlKind::kProcess;
  }
  if (const auto* am = std::get_if<ir::ArrayMethodIrExpr>(&recv.node); am != nullptr) {
    if (am->kind != ir::ArrayMethodKind::kSum && am->kind != ir::ArrayMethodKind::kProduct &&
        am->kind != ir::ArrayMethodKind::kAnd && am->kind != ir::ArrayMethodKind::kOr &&
        am->kind != ir::ArrayMethodKind::kXor) {
      return ir::HvlKind::kQueue;
    }
  }
  if (const auto* sl = std::get_if<ir::SliceIrExpr>(&recv.node); sl != nullptr && sl->is_string) {
    return ir::HvlKind::kString;
  }
  if (const auto* ne = std::get_if<ir::HvlNewIrExpr>(&recv.node); ne != nullptr) {
    return ne->kind;
  }
  if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&recv.node);
      fc != nullptr && fc->subprogram_id < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[fc->subprogram_id];
    if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
      return sub.locals[sub.return_slot].hvl_kind;
    }
  }
  if (const auto* mc = std::get_if<ir::HvlMethodCallIrExpr>(&recv.node); mc != nullptr) {
    if (mc->method == "__slice") {
      return ir::HvlKind::kQueue;
    }
    if (mc->receiver != nullptr) {
      const ClassId cid = InferReceiverClassId(design, *mc->receiver);
      if (cid.IsValid() && cid.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[cid.Index()];
        if (const auto mit = cdef.vtable.find(mc->method);
            mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
          const ir::SimSubprogram& sub = design.subprograms[mit->second];
          if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
            return sub.locals[sub.return_slot].hvl_kind;
          }
        }
      }
    }
  }
  if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&recv.node);
      rd != nullptr && rd->elem_kind != ir::HvlKind::kNone) {
    return rd->elem_kind;
  }
  if (const auto* te = std::get_if<ir::TernaryIrExpr>(&recv.node); te != nullptr) {
    if (te->then_expr != nullptr) {
      if (const ir::HvlKind tk = InferReceiverHvlKind(design, *te->then_expr);
          tk != ir::HvlKind::kNone) {
        return tk;
      }
    }
    if (te->else_expr != nullptr) {
      return InferReceiverHvlKind(design, *te->else_expr);
    }
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node);
      of != nullptr && of->obj_expr != nullptr) {
    if (InferReceiverHvlKind(design, *of->obj_expr) == ir::HvlKind::kVirtualInterface) {
      auto resolve_scope = [&](ScopeId sc_id, bool check_sigs,
                               bool non_none_only) -> std::optional<ir::HvlKind> {
        if (!sc_id.IsValid() || sc_id.Index() >= design.scopes.size()) {
          return std::nullopt;
        }
        const ir::SimScope& sc = design.scopes[sc_id.Index()];
        if (ResolveScopeChildHandle(design, sc, of->field_name).has_value()) {
          return ir::HvlKind::kVirtualInterface;
        }
        if (check_sigs) {
          for (SignalId sid : sc.signals) {
            if (sid.IsValid() && sid.Index() < design.signals.size() &&
                design.signals[sid.Index()].name == of->field_name) {
              const ir::HvlKind hk = design.signals[sid.Index()].hvl_kind;
              if (!non_none_only || hk != ir::HvlKind::kNone) {
                return hk;
              }
            }
          }
        }
        return std::nullopt;
      };
      if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&of->obj_expr->node); sh != nullptr) {
        return resolve_scope(sh->interface_scope, true, false).value_or(ir::HvlKind::kNone);
      }
      if (const auto* sa = std::get_if<ir::ScopeArrayIndexIrExpr>(&of->obj_expr->node);
          sa != nullptr) {
        for (ScopeId es : sa->elem_scopes) {
          if (const auto hk = resolve_scope(es, true, false); hk.has_value()) {
            return *hk;
          }
        }
        return ir::HvlKind::kNone;
      }
      for (bool check_sigs : {false, true}) {
        for (const ir::SimScope& sc : design.scopes) {
          if (const auto hk = resolve_scope(sc.id, check_sigs, true); hk.has_value()) {
            return *hk;
          }
        }
      }
      return ir::HvlKind::kNone;
    }
    const ClassId cid = InferReceiverClassId(design, *of->obj_expr);
    if (cid.IsValid() && cid.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[cid.Index()];
      if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
        return cdef.fields[fit->second].hvl_kind;
      }
      if (const auto sfit = cdef.static_fields.find(of->field_name);
          sfit != cdef.static_fields.end() && sfit->second.Index() < design.signals.size()) {
        return design.signals[sfit->second.Index()].hvl_kind;
      }
      if (const auto mit = cdef.vtable.find(of->field_name);
          mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
        const ir::SimSubprogram& sub = design.subprograms[mit->second];
        if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
          return sub.locals[sub.return_slot].hvl_kind;
        }
      }
      return ir::HvlKind::kNone;
    }
    for (const ir::SimClassDef& cdef : design.classes) {
      if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
        if (cdef.fields[fit->second].hvl_kind != ir::HvlKind::kNone) {
          return cdef.fields[fit->second].hvl_kind;
        }
      }
    }
  }
  return ir::HvlKind::kNone;
}

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlStmtReceiver(const ir::SimDesign& design,
                                                        const StateBuffer& state,
                                                        const ir::HvlMethodCallIrStmt& node,
                                                        const std::vector<Logic4>& locals,
                                                        uint64_t now, uint32_t rec_depth) {
  // A first push needs a writable slot. Resolve it during the read so neither
  // the outer expression nor the index runs again when the handle is null.
  if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&node.receiver->node);
      rd != nullptr && rd->elem_kind == ir::HvlKind::kQueue &&
      (node.method == "push_back" || node.method == "push_front" || node.method == "insert")) {
    return EvalHvlIndexRead(design, state, *rd, locals, now, rec_depth, /*create_queue=*/true);
  }
  return EvalExpr(design, state, *node.receiver, locals, now, rec_depth);
}

std::optional<uint32_t> Kernel::Impl::InferReceiverEnumId(const ir::SimDesign& design,
                                                          const ir::IrExpr& recv) const {
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    return design.signals[sr->signal.Index()].enum_id;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
      return (*current_local_metas_)[lr->slot].enum_id;
    }
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node); of != nullptr) {
    if (std::holds_alternative<ir::ThisIrExpr>(of->obj_expr->node) && current_this_.IsValid()) {
      if (const auto* obj = hvl_heap.GetObject(current_this_);
          obj != nullptr && obj->class_id.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].enum_id;
        }
      }
    }
    if (const auto* lr = std::get_if<ir::LocalReadExpr>(&of->obj_expr->node);
        lr != nullptr && current_local_metas_ != nullptr &&
        lr->slot < current_local_metas_->size()) {
      const ClassId cid = (*current_local_metas_)[lr->slot].class_id;
      if (cid.IsValid() && cid.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[cid.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].enum_id;
        }
      }
    }
  }
  return std::nullopt;
}

// =============================================================================
// 4. Container, String & Fixed-Array-Ref Indexed Reads
// =============================================================================

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlIndexRead(const ir::SimDesign& design,
                                                     const StateBuffer& state,
                                                     const ir::HvlIndexReadIrExpr& rd,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth,
                                                     bool create_queue, bool create_assoc_key_str) {
  if (rd.kind == ir::HvlKind::kString) {
    std::string sv;
    if (rd.handle_expr != nullptr) {
      sv = EvalExpr(design, state, *rd.handle_expr, locals, now, rec_depth + 1).str;
    } else if (rd.handle_sig.IsValid()) {
      if (rd.handle_sig.Index() < string_signals.size()) {
        sv = string_signals[rd.handle_sig.Index()];
      }
    } else if (rd.local_slot.has_value()) {
      const uint32_t slot = *rd.local_slot;
      if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size()) {
        if (const auto& rb_opt = (*active_ref_bindings_)[slot]; rb_opt.has_value()) {
          sv = ReadRefBinding(design, state, *rb_opt, now, rec_depth + 1).str;
        } else if (slot < locals.size()) {
          sv = LookupLocalString(ReadLocalSlot(slot, locals).ToU64().value_or(0));
        }
      } else if (slot < locals.size()) {
        sv = LookupLocalString(ReadLocalSlot(slot, locals).ToU64().value_or(0));
      }
    }
    const EvalVal kv = EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth);
    if (!kv.logic.IsKnown()) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(8u, false)};
    }
    const auto idx =
        static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
    const uint8_t ch = (idx >= 0 && static_cast<size_t>(idx) < sv.size())
                           ? static_cast<uint8_t>(sv[static_cast<size_t>(idx)])
                           : 0u;
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(8u, ch, false)};
  }
  if (rd.kind == ir::HvlKind::kFixedArrayRef && rd.local_slot.has_value() &&
      active_ref_bindings_ != nullptr && *rd.local_slot < active_ref_bindings_->size()) {
    const std::optional<RefBinding>& rb_opt = (*active_ref_bindings_)[*rd.local_slot];
    if (rb_opt.has_value() && rb_opt->fixed_array.IsValid()) {
      const ArrayId aid = rb_opt->fixed_array;
      const ir::SimArray& arr = design.arrays[aid.Index()];
      const EvalVal kv = EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth);
      if (!kv.logic.IsKnown()) {
        return EvalVal{.is_string = false,
                       .logic = arr.elem_four_state
                                    ? Logic4::AllX(arr.elem_width, arr.elem_signed)
                                    : Logic4::Zero(arr.elem_width, arr.elem_signed)};
      }
      const auto idx_i64 =
          static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      if (const auto norm = arr.NormalizeIndex(0, idx_i64); norm.has_value()) {
        const auto v = ReadArrayElemWithOverlay(state, aid, *norm);
        return EvalVal{.is_string = false,
                       .logic = v.has_value() ? *v : Logic4::AllX(arr.elem_width)};
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(arr.elem_width, arr.elem_signed)};
    }
  }
  uint32_t h = 0u;
  if (rd.handle_expr != nullptr) {
    const EvalVal hv = EvalExpr(design, state, *rd.handle_expr, locals, now, rec_depth + 1);
    h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
  } else if (rd.handle_sig.IsValid()) {
    h = static_cast<uint32_t>(
        ReadEffectiveSignal(state, rd.handle_sig).value_or(Logic4::Zero(64)).ToU64().value_or(0));
  } else if (rd.local_slot.has_value()) {
    const uint32_t slot = *rd.local_slot;
    if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
        (*active_ref_bindings_)[slot].has_value()) {
      const std::optional<RefBinding>& rb_opt = (*active_ref_bindings_)[slot];
      if (rb_opt.has_value()) {
        const EvalVal hv = ReadRefBinding(design, state, *rb_opt, now, rec_depth + 1);
        h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
      }
    } else if (slot < locals.size()) {
      h = static_cast<uint32_t>(ReadLocalSlot(slot, locals).ToU64().value_or(0));
    }
  }
  const EvalVal kv = rd.kind == ir::HvlKind::kQueue
                         ? EvalQueueIndex(design, state, h, *rd.key_expr, locals, now, rec_depth)
                         : EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth);

  // An X/Z index must not alias an already populated queue at index zero.
  if (rd.elem_kind == ir::HvlKind::kQueue && !kv.logic.IsKnown() &&
      (rd.kind == ir::HvlKind::kDynArray || rd.kind == ir::HvlKind::kQueue)) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(64)};
  }
  const auto create = [&](const auto& outer, bool elem_string, auto store) {
    const uint32_t qh =
        (rd.elem_kind == ir::HvlKind::kAssocArray)
            ? hvl_heap.AllocAssocArray(outer.elem_width, outer.elem_signed, create_assoc_key_str,
                                       false, false, {}, elem_string, outer.elem_max_bound)
            : hvl_heap.AllocQueue(outer.elem_width, outer.elem_signed, elem_string,
                                  outer.elem_max_bound, outer.elem_is_handle);
    if (qh == 0u) {
      ReportHeapLimitIfExceeded();
    } else {
      store(HvlValue::FromHandle(qh));
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, qh, false)};
  };

  if (rd.kind == ir::HvlKind::kQueue) {
    if (const auto* q = hvl_heap.GetQueue(h); q != nullptr && !q->elems.empty()) {
      const size_t pos = kv.logic.ToU64().value_or(q->elems.size());
      if (pos < q->elems.size()) {
        const HvlValue& e = q->elems[pos];
        if (create_queue && e.AsHandle() == 0u) {
          return create(*q, q->elem_string, [&](HvlValue value) {
            // AllocQueue can relocate the outer queue.
            hvl_heap.GetQueue(h)->elems[pos] = std::move(value);
          });
        }
        if (rd.elem_is_real) {
          const auto rv = std::bit_cast<double>(e.bits.Resize(64, false).ToU64().value_or(0));
          return EvalVal{.is_string = false, .is_real = true, .real_val = rv, .logic = e.bits};
        }
        return EvalVal{.is_string = e.is_string, .logic = e.bits, .str = e.str};
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (rd.kind == ir::HvlKind::kDynArray) {
    if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      if (!kv.logic.IsKnown()) {
        return EvalVal{.is_string = (rd.elem_kind == ir::HvlKind::kNone) && da->elem_string,
                       .logic = Logic4::Zero(da->elem_width, da->elem_signed),
                       .str = {}};
      }
      const auto raw_idx =
          static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
        const HvlValue& e = da->elems[*pos];
        if (create_queue && e.AsHandle() == 0u) {
          return create(*da, da->elem_string,
                        [&](HvlValue value) { da->elems[*pos] = std::move(value); });
        }
        if (rd.elem_is_real) {
          const auto rv = std::bit_cast<double>(e.bits.Resize(64, false).ToU64().value_or(0));
          return EvalVal{.is_string = false, .is_real = true, .real_val = rv, .logic = e.bits};
        }
        if (rd.elem_kind != ir::HvlKind::kNone) {
          return EvalVal{.is_string = false, .logic = e.bits};
        }
        return EvalVal{.is_string = e.is_string, .logic = e.bits, .str = e.str};
      }
      return EvalVal{.is_string = (rd.elem_kind == ir::HvlKind::kNone) && da->elem_string,
                     .logic = Logic4::Zero(da->elem_width, da->elem_signed),
                     .str = {}};
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (rd.kind == ir::HvlKind::kAssocArray) {
    if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
      const auto read_key = [&](auto& entries, const auto& key) -> EvalVal {
        const auto it = entries.find(key);
        const HvlValue* value = it != entries.end() ? &it->second
                                : aa->default_value ? &*aa->default_value
                                                    : nullptr;
        if (create_queue && (value == nullptr || value->AsHandle() == 0u)) {
          const auto key_copy = key;
          return create(*aa, aa->elem_string, [&](HvlValue handle) {
            if (auto* aa2 = hvl_heap.GetAssocArray(h); aa2 != nullptr) {
              if constexpr (std::is_same_v<std::decay_t<decltype(key_copy)>, std::string>) {
                aa2->str_map.insert_or_assign(key_copy, std::move(handle));
              } else {
                aa2->int_map.insert_or_assign(key_copy, std::move(handle));
              }
            }
          });
        }
        if (value != nullptr) {
          return EvalVal{.is_string = value->is_string, .logic = value->bits, .str = value->str};
        }
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      };
      if (aa->key_is_string) {
        return read_key(aa->str_map, kv.str);
      }
      if (!kv.logic.IsKnown()) {
        if (aa->default_value && !create_queue) {
          const auto& value = *aa->default_value;
          return EvalVal{.is_string = value.is_string, .logic = value.bits, .str = value.str};
        }
        return EvalVal{.is_string = (rd.elem_kind == ir::HvlKind::kNone) && aa->elem_string,
                       .logic = Logic4::Zero(create_queue ? 64u : aa->elem_width,
                                             create_queue ? false : aa->elem_signed),
                       .str = {}};
      }
      const auto key =
          static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      return read_key(aa->int_map, key);
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
}

}  // namespace svpp::sim
