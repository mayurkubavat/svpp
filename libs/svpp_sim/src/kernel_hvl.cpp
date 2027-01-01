// =============================================================================
// kernel_hvl.cpp — HVL Object Allocation, Checked Casts & Indexed Container Reads
// =============================================================================

/// @file kernel_hvl.cpp
/// @brief Implements IEEE 1800-2023 HVL heap allocation (`EvalHvlNew`),
///        checked dynamic casts (`PerformCheckedCast`), receiver kind/class
///        type inference (`InferReceiverHvlKind`, `InferReceiverClassId`),
///        and local string pooling.
///
/// Container/string/ref-array indexed reads (`EvalHvlIndexRead`) live in
/// `kernel_hvl_index.cpp`; member field reads and expression-level HVL method
/// dispatch live in `kernel_hvl_method.cpp`; DPI-C import calls live in
/// `kernel_dpi_call.cpp`.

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
  const auto mk_handle = [&](uint64_t h) {
    return EvalVal{.logic = Logic4::FromU64(64, h, false), .runtime_hvl_kind = ne.kind};
  };
  if (ShouldHaltExecution()) {
    return mk_handle(0u);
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
    return mk_handle(h);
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
    return mk_handle(h);
  }
  if (ne.kind == ir::HvlKind::kDynArray) {
    EvalVal res = EvalHvlNewDynArray(design, state, ne, locals, now, rec_depth);
    if (ne.fixed_index_lo != 0 || ne.fixed_index_descending) {
      const auto h = static_cast<uint32_t>(res.logic.ToU64().value_or(0));
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        da->index_lo = ne.fixed_index_lo;
        da->index_descending = ne.fixed_index_descending;
      }
    }
    return res;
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
      return mk_handle(0u);
    }
    RecordClassAlloc(ne.class_id);
    RegisterGcHvlProc(current_proc_);
    SeedNewObjectRng(oid);
    if (!InitObjectFields(design, state, oid, cdef, locals, now, rec_depth)) {
      return mk_handle(0u);
    }
    // Evaluate caller constructor args in caller scope, and default args under `oid`.
    if (cdef.constructor_id.has_value()) {
      ir::FuncCallIrExpr ctor =
          BuildEvaluatedMethodCall(design, state, *cdef.constructor_id, oid, ne.args,
                                   ne.default_arg_mask, locals, now, rec_depth);
      if (ShouldHaltExecution()) {
        return mk_handle(0u);
      }
      (void)EvalPureOrMutatingFunc(design, state, ctor, locals, now, rec_depth + 1, nullptr, oid,
                                   {}, /*args_pre_marshaled=*/true);
    }
    return mk_handle(oid.raw);
  }
  if (ne.kind == ir::HvlKind::kCovergroup && ne.covergroup_id.has_value() &&
      *ne.covergroup_id < design.covergroups.size()) {
    if (owner_kernel_ == nullptr || owner_kernel_->coverage_ == nullptr) {
      runtime_error = Error::Make(
          ErrorCode::kUnsupportedConstruct,
          "covergroup instantiation requires a CoverageCollector (disabled in --sim-only mode "
          "or built with SVPP_ENABLE_FC4SC=OFF)",
          SourceLoc::Unknown());
      return mk_handle(0u);
    }
    const ir::SimCovergroup& scg = design.covergroups[*ne.covergroup_id];
    const std::string iname = ne.inst_name.empty() ? scg.name : ne.inst_name;
    auto inst_res = owner_kernel_->coverage_->Instantiate(scg.name, iname);
    if (!inst_res.has_value()) {
      runtime_error = std::move(inst_res).error();
      return mk_handle(0u);
    }
    const uint32_t cg_h =
        hvl_heap.AllocCovergroup(*ne.covergroup_id, *inst_res, current_this_, iname);
    if (cg_h == 0u) {
      ReportHeapLimitIfExceeded();
      return mk_handle(0u);
    }
    if (!scg.event_sensitivity.empty()) {
      RegisterEventCovTrigger(design, cg_h, *ne.covergroup_id);
    }
    return mk_handle(cg_h);
  }
  return mk_handle(0u);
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
    const SignalId rs = ResolveActiveSignal(sr->signal);
    if (rs.IsValid() && rs.Index() < design.signals.size()) {
      return design.signals[rs.Index()].class_id;
    }
    return ClassId::Invalid();
  }
  if (const auto* ne = ir::GetBoxedIf<ir::HvlNewIrExpr>(recv.node); ne != nullptr) {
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
  if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(recv.node);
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
    if (const SignalId hs = ResolveActiveSignal(rd->handle_sig);
        hs.IsValid() && hs.Index() < design.signals.size()) {
      return design.signals[hs.Index()].class_id;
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
  if (const auto* cl = ir::GetBoxedIf<ir::CollectionLitIrExpr>(recv.node); cl != nullptr) {
    return cl->kind;
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    const SignalId rs = ResolveActiveSignal(sr->signal);
    return (rs.IsValid() && rs.Index() < design.signals.size())
               ? design.signals[rs.Index()].hvl_kind
               : ir::HvlKind::kNone;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
      return (*current_local_metas_)[lr->slot].hvl_kind;
    }
  }
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&recv.node)) {
    const ArrayId ra = ResolveActiveArray(ar->array);
    if (!ra.IsValid() || ra.Index() >= design.arrays.size()) {
      return ir::HvlKind::kNone;
    }
    const auto& array = design.arrays[ra.Index()];
    return ar->indices.size() == array.dims.size() ? array.hvl_elem_kind : ir::HvlKind::kDynArray;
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
  if (const auto* sl = std::get_if<ir::SliceIrExpr>(&recv.node); sl != nullptr) {
    if (sl->hvl_kind != ir::HvlKind::kNone) {
      return sl->hvl_kind;
    }
    if (sl->is_string) {
      return ir::HvlKind::kString;
    }
  }
  if (const auto* ne = ir::GetBoxedIf<ir::HvlNewIrExpr>(recv.node); ne != nullptr) {
    return ne->kind;
  }
  if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&recv.node);
      fc != nullptr && fc->subprogram_id < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[fc->subprogram_id];
    if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
      return sub.locals[sub.return_slot].hvl_kind;
    }
  }
  if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(recv.node); mc != nullptr) {
    if (mc->method == "__slice") {
      return (mc->receiver != nullptr &&
              InferReceiverHvlKind(design, *mc->receiver) == ir::HvlKind::kDynArray)
                 ? ir::HvlKind::kDynArray
                 : ir::HvlKind::kQueue;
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
        if (LookupScopeChild(sc_id, of->field_name).IsValid()) {
          return ir::HvlKind::kVirtualInterface;
        }
        if (check_sigs) {
          if (const SignalId sid = LookupScopeSignal(sc_id, of->field_name);
              sid.IsValid() && sid.Index() < design.signals.size()) {
            const ir::HvlKind hk = design.signals[sid.Index()].hvl_kind;
            if (!non_none_only || hk != ir::HvlKind::kNone) {
              return hk;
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

namespace {

[[nodiscard]] bool IsPureEnumBaseExpr(const ir::IrExpr& expr, uint32_t depth = 0u) noexcept {
  if (depth >= 16u) {
    return false;
  }
  if (std::holds_alternative<ir::ThisIrExpr>(expr.node) ||
      std::holds_alternative<ir::LocalReadExpr>(expr.node) ||
      std::holds_alternative<ir::SignalReadExpr>(expr.node) ||
      std::holds_alternative<ir::ConstExpr>(expr.node) ||
      std::holds_alternative<ir::StringConstExpr>(expr.node)) {
    return true;
  }
  if (const auto* un = std::get_if<ir::UnaryIrExpr>(&expr.node); un != nullptr) {
    const bool mutating = un->op == ir::IrUnaryOp::kPostInc || un->op == ir::IrUnaryOp::kPreInc ||
                          un->op == ir::IrUnaryOp::kPostDec || un->op == ir::IrUnaryOp::kPreDec;
    return !mutating && un->operand != nullptr && IsPureEnumBaseExpr(*un->operand, depth + 1u);
  }
  if (const auto* bin = std::get_if<ir::BinaryIrExpr>(&expr.node); bin != nullptr) {
    return bin->lhs != nullptr && bin->rhs != nullptr &&
           IsPureEnumBaseExpr(*bin->lhs, depth + 1u) && IsPureEnumBaseExpr(*bin->rhs, depth + 1u);
  }
  if (const auto* cast = std::get_if<ir::CastIrExpr>(&expr.node); cast != nullptr) {
    return cast->operand != nullptr && IsPureEnumBaseExpr(*cast->operand, depth + 1u);
  }
  if (const auto* te = std::get_if<ir::TernaryIrExpr>(&expr.node); te != nullptr) {
    return te->cond != nullptr && te->then_expr != nullptr && te->else_expr != nullptr &&
           IsPureEnumBaseExpr(*te->cond, depth + 1u) &&
           IsPureEnumBaseExpr(*te->then_expr, depth + 1u) &&
           IsPureEnumBaseExpr(*te->else_expr, depth + 1u);
  }
  if (const auto* sl = std::get_if<ir::SliceIrExpr>(&expr.node); sl != nullptr) {
    return sl->base != nullptr && IsPureEnumBaseExpr(*sl->base, depth + 1u) &&
           (sl->lsb_expr == nullptr || IsPureEnumBaseExpr(*sl->lsb_expr, depth + 1u));
  }
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&expr.node); ar != nullptr) {
    for (const ir::IrExprPtr& ix : ar->indices) {
      if (ix == nullptr || !IsPureEnumBaseExpr(*ix, depth + 1u)) {
        return false;
      }
    }
    return true;
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&expr.node);
      of != nullptr && of->obj_expr != nullptr) {
    return IsPureEnumBaseExpr(*of->obj_expr, depth + 1u);
  }
  if (const auto* hr = std::get_if<ir::HvlIndexReadIrExpr>(&expr.node); hr != nullptr) {
    if (hr->key_expr != nullptr && !IsPureEnumBaseExpr(*hr->key_expr, depth + 1u)) {
      return false;
    }
    return hr->handle_expr == nullptr || IsPureEnumBaseExpr(*hr->handle_expr, depth + 1u);
  }
  return false;
}

[[nodiscard]] std::optional<uint32_t> LookupClassMemberEnumId(const ir::SimDesign& design,
                                                              ClassId cid,
                                                              const std::string& field_name) {
  if (!cid.IsValid() || cid.Index() >= design.classes.size()) {
    return std::nullopt;
  }
  const ir::SimClassDef& cdef = design.classes[cid.Index()];
  if (const auto fit = cdef.field_index.find(field_name); fit != cdef.field_index.end()) {
    return cdef.fields[fit->second].enum_id;
  }
  if (const auto sfit = cdef.static_fields.find(field_name);
      sfit != cdef.static_fields.end() && sfit->second.Index() < design.signals.size()) {
    return design.signals[sfit->second.Index()].enum_id;
  }
  if (const auto mit = cdef.vtable.find(field_name);
      mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[mit->second];
    if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
      return sub.locals[sub.return_slot].enum_id;
    }
  }
  return std::nullopt;
}

}  // namespace

std::optional<uint32_t> Kernel::Impl::InferReceiverEnumId(const ir::SimDesign& design,
                                                          const ir::IrExpr& recv) const {
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    const SignalId rs = ResolveActiveSignal(sr->signal);
    return (rs.IsValid() && rs.Index() < design.signals.size()) ? design.signals[rs.Index()].enum_id
                                                                : std::nullopt;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
      return (*current_local_metas_)[lr->slot].enum_id;
    }
    return std::nullopt;
  }
  if (const auto* fc = std::get_if<ir::FuncCallIrExpr>(&recv.node);
      fc != nullptr && fc->subprogram_id < design.subprograms.size()) {
    const ir::SimSubprogram& sub = design.subprograms[fc->subprogram_id];
    if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
      return sub.locals[sub.return_slot].enum_id;
    }
    return std::nullopt;
  }
  if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(recv.node);
      mc != nullptr && mc->receiver != nullptr) {
    const ClassId cid = InferReceiverClassId(design, *mc->receiver);
    if (cid.IsValid() && cid.Index() < design.classes.size()) {
      const ir::SimClassDef& cdef = design.classes[cid.Index()];
      if (const auto mit = cdef.vtable.find(mc->method);
          mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
        const ir::SimSubprogram& sub = design.subprograms[mit->second];
        if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
          return sub.locals[sub.return_slot].enum_id;
        }
      }
    }
    return std::nullopt;
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node);
      of != nullptr && of->obj_expr != nullptr) {
    const ClassId cid = InferReceiverClassId(design, *of->obj_expr);
    if (const auto eid = LookupClassMemberEnumId(design, cid, of->field_name); eid.has_value()) {
      return eid;
    }
    if (const auto* sh = std::get_if<ir::ScopeHandleIrExpr>(&of->obj_expr->node); sh != nullptr) {
      if (const SignalId sid = LookupScopeSignal(sh->interface_scope, of->field_name);
          sid.IsValid() && sid.Index() < design.signals.size()) {
        return design.signals[sid.Index()].enum_id;
      }
    }
    return std::nullopt;
  }
  if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&recv.node);
      rd != nullptr && rd->elem_kind == ir::HvlKind::kNone) {
    if (const SignalId hs = ResolveActiveSignal(rd->handle_sig);
        hs.IsValid() && hs.Index() < design.signals.size()) {
      return design.signals[hs.Index()].enum_id;
    }
    if (rd->local_slot.has_value() && current_local_metas_ != nullptr &&
        *rd->local_slot < current_local_metas_->size()) {
      return (*current_local_metas_)[*rd->local_slot].enum_id;
    }
    if (rd->handle_expr != nullptr) {
      return InferReceiverEnumId(design, *rd->handle_expr);
    }
    return std::nullopt;
  }
  if (const auto* te = std::get_if<ir::TernaryIrExpr>(&recv.node); te != nullptr) {
    if (te->then_expr != nullptr) {
      if (const auto eid = InferReceiverEnumId(design, *te->then_expr); eid.has_value()) {
        return eid;
      }
    }
    if (te->else_expr != nullptr) {
      return InferReceiverEnumId(design, *te->else_expr);
    }
  }
  return std::nullopt;
}

std::optional<uint32_t> Kernel::Impl::ResolveReceiverEnumId(const ir::SimDesign& design,
                                                            const StateBuffer& state,
                                                            const ir::IrExpr& recv,
                                                            const std::vector<Logic4>& locals,
                                                            uint64_t now, uint32_t rec_depth) {
  if (const auto eid = InferReceiverEnumId(design, recv); eid.has_value()) {
    return eid;
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node);
      of != nullptr && of->obj_expr != nullptr && IsPureEnumBaseExpr(*of->obj_expr)) {
    const EvalVal base = EvalExpr(design, state, *of->obj_expr, locals, now, rec_depth + 1u);
    const ir::HvlKind bkind = ResolveReceiverHvlKind(design, base, *of->obj_expr);
    if (detail::CanBeClassObjectKind(bkind) && !base.is_string && !base.is_real) {
      const auto oh = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
      if (const auto* obj = hvl_heap.GetObject(ObjectId(oh)); obj != nullptr) {
        return LookupClassMemberEnumId(design, obj->class_id, of->field_name);
      }
    }
  }
  if (const auto* mc = ir::GetBoxedIf<ir::HvlMethodCallIrExpr>(recv.node);
      mc != nullptr && mc->receiver != nullptr && IsPureEnumBaseExpr(*mc->receiver)) {
    const EvalVal base = EvalExpr(design, state, *mc->receiver, locals, now, rec_depth + 1u);
    const ir::HvlKind bkind = ResolveReceiverHvlKind(design, base, *mc->receiver);
    if (detail::CanBeClassObjectKind(bkind) && !base.is_string && !base.is_real) {
      const auto oh = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
      if (const auto* obj = hvl_heap.GetObject(ObjectId(oh));
          obj != nullptr && obj->class_id.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto mit = cdef.vtable.find(mc->method);
            mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
          const ir::SimSubprogram& sub = design.subprograms[mit->second];
          if (!sub.returns_void && sub.return_slot < sub.locals.size()) {
            return sub.locals[sub.return_slot].enum_id;
          }
        }
      }
    }
  }
  return std::nullopt;
}

uint32_t Kernel::Impl::AllocUnpackedDimsContainer(
    std::span<const ir::ClassFieldDim> dims, uint32_t elem_width, bool elem_signed,
    bool elem_four_state, bool elem_is_string, bool elem_is_handle, ir::HvlKind leaf_elem_kind,
    uint32_t leaf_elem_queue_cap, const std::vector<uint32_t>& leaf_handle_offsets,
    const std::vector<ir::HvlKind>& leaf_handle_kinds) {
  if (dims.empty()) return 0u;
  static const std::vector<uint32_t> kNoOffs;
  static const std::vector<ir::HvlKind> kNoKinds;
  const auto alloc_dim = [&](auto&& self, size_t idx) -> uint32_t {
    const ir::ClassFieldDim& dim = dims[idx];
    const bool is_leaf = (idx + 1u == dims.size());
    const uint32_t ew = is_leaf ? elem_width : 64u;
    const bool esg = is_leaf ? elem_signed : false;
    const bool estr = is_leaf && elem_is_string;
    const bool ehandle = !is_leaf || elem_is_handle ||
                         (dims.size() == 1u && detail::IsGcTracedHvlKind(leaf_elem_kind));
    const uint32_t nqcap = (!is_leaf && dims[idx + 1u].kind == ir::HvlKind::kQueue)
                               ? dims[idx + 1u].queue_capacity
                               : (is_leaf ? leaf_elem_queue_cap : 0u);
    const ir::HvlKind ekind =
        !is_leaf ? dims[idx + 1u].kind
                 : ((dims.size() == 1u || leaf_elem_kind == ir::HvlKind::kProcess)
                        ? leaf_elem_kind
                        : ir::HvlKind::kNone);
    const auto& offs = is_leaf ? leaf_handle_offsets : kNoOffs;
    const auto& kinds = is_leaf ? leaf_handle_kinds : kNoKinds;
    if (dim.kind == ir::HvlKind::kDynArray) {
      const uint32_t dh = hvl_heap.AllocDynArray(
          ew, esg, estr, dim.fixed_size, (is_leaf && !ehandle) ? elem_four_state : false,
          dim.fixed_lo, dim.fixed_descending, ehandle, offs, nqcap, ekind, kinds);
      if (dh == 0u) {
        ReportHeapLimitIfExceeded();
        return 0u;
      }
      if (is_leaf && dim.fixed_size > 0u && leaf_elem_kind == ir::HvlKind::kEvent)
        detail::InitFixedEventDynArray(hvl_heap, dh);
      if (!is_leaf && dim.fixed_size > 0u) {
        for (uint32_t k = 0u; k < dim.fixed_size; ++k) {
          const uint32_t ch = self(self, idx + 1u);
          if (ch == 0u) return 0u;
          if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr && k < da->Size())
            da->Set(k, HvlValue::FromHandle(ch));
        }
      }
      return dh;
    }
    if (dim.kind == ir::HvlKind::kQueue) {
      const uint32_t qh = hvl_heap.AllocQueue(ew, esg, estr, dim.queue_capacity, ehandle, offs,
                                              nqcap, ekind, kinds,
                                              (is_leaf && !ehandle) ? elem_four_state : false);
      if (qh == 0u) ReportHeapLimitIfExceeded();
      return qh;
    }
    uint32_t aa_ew = ew;
    bool aa_esg = esg, aa_estr = estr, aa_e4s = is_leaf && !ehandle && elem_four_state, efh = false;
    uint32_t fsz = 0u;
    int64_t flo = 0;
    bool fdesc = false;
    const auto* aa_offs = &offs;
    const auto* aa_kinds = &kinds;
    if (!is_leaf && dims[idx + 1u].kind == ir::HvlKind::kDynArray &&
        dims[idx + 1u].fixed_size > 0u) {
      const ir::ClassFieldDim& nd = dims[idx + 1u];
      const bool next_leaf = (idx + 2u == dims.size());
      fsz = nd.fixed_size;
      flo = nd.fixed_lo;
      fdesc = nd.fixed_descending;
      aa_ew = next_leaf ? elem_width : 64u;
      aa_esg = next_leaf && elem_signed;
      aa_estr = next_leaf && elem_is_string;
      efh = !next_leaf || elem_is_handle;
      aa_e4s = next_leaf && !efh && elem_four_state;
      if (next_leaf) {
        aa_offs = &leaf_handle_offsets;
        aa_kinds = &leaf_handle_kinds;
      }
    }
    const uint32_t ah = hvl_heap.AllocAssocArray(
        aa_ew, aa_esg, dim.key_is_string, ehandle, dim.key_class_id.IsValid(), *aa_offs, aa_estr,
        nqcap, ekind, *aa_kinds, dim.key_width, dim.key_signed, aa_e4s, std::nullopt, fsz, flo,
        fdesc, efh);
    if (ah == 0u) ReportHeapLimitIfExceeded();
    return ah;
  };
  return alloc_dim(alloc_dim, 0u);
}

}  // namespace svpp::sim
