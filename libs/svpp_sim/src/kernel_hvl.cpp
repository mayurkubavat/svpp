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

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlNew(const ir::SimDesign& design,
                                               const StateBuffer& state, const ir::HvlNewIrExpr& ne,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               uint32_t rec_depth) {
  if (runtime_error.has_value() || stop_requested) {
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
    if (!ne.args.empty() && ne.args[0] != nullptr) {
      const EvalVal src_v = EvalExpr(design, state, *ne.args[0], locals, now, rec_depth + 1);
      const auto src_h = static_cast<uint32_t>(src_v.logic.ToU64().value_or(0));
      if (const auto* src_da = hvl_heap.GetDynArray(src_h); src_da != nullptr) {
        init_elems = src_da->elems;
        elem_w = src_da->elem_width;
        elem_sg = src_da->elem_signed;
        elem_str = src_da->elem_string;
        elem_is_h = src_da->elem_is_handle;
      } else if (const auto* src_q = hvl_heap.GetQueue(src_h); src_q != nullptr) {
        init_elems.assign(src_q->elems.begin(), src_q->elems.end());
        elem_w = src_q->elem_width;
        elem_sg = src_q->elem_signed;
        elem_str = src_q->elem_string;
        elem_is_h = src_q->elem_is_handle;
      }
    }
    const uint32_t h =
        hvl_heap.AllocDynArray(elem_w, elem_sg, elem_str, 0u, false, 0, false, elem_is_h);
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
    SeedNewObjectRng(oid);
    if (!InitObjectFields(design, state, oid, cdef, locals, now, rec_depth)) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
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
      stop_requested = true;
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    const ir::SimCovergroup& scg = design.covergroups[*ne.covergroup_id];
    const std::string iname = ne.inst_name.empty() ? scg.name : ne.inst_name;
    auto inst_res = owner_kernel_->coverage_->Instantiate(scg.name, iname);
    if (!inst_res.has_value()) {
      runtime_error = std::move(inst_res).error();
      stop_requested = true;
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    const uint32_t cg_h =
        hvl_heap.AllocCovergroup(*ne.covergroup_id, *inst_res, current_this_, iname);
    if (cg_h == 0u) {
      ReportHeapLimitIfExceeded();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    if (!scg.event_sensitivity.empty()) {
      event_cov_triggers.push_back(EventCovTrigger{.cg_handle = cg_h, .cg_id = *ne.covergroup_id});
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, cg_h, false)};
  }
  return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
}

ir::HvlKind Kernel::Impl::InferReceiverHvlKind(const ir::SimDesign& design,
                                               const ir::IrExpr& recv) const {
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&recv.node); sr != nullptr) {
    return design.signals[sr->signal.Index()].hvl_kind;
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&recv.node); lr != nullptr) {
    if (current_local_metas_ != nullptr && lr->slot < current_local_metas_->size()) {
      return (*current_local_metas_)[lr->slot].hvl_kind;
    }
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
  if (const auto* mc = std::get_if<ir::HvlMethodCallIrExpr>(&recv.node);
      mc != nullptr && mc->method == "__slice") {
    return ir::HvlKind::kQueue;
  }
  if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&recv.node);
      rd != nullptr && rd->elem_kind != ir::HvlKind::kNone) {
    return rd->elem_kind;
  }
  if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&recv.node); of != nullptr) {
    if (std::holds_alternative<ir::ThisIrExpr>(of->obj_expr->node) && current_this_.IsValid()) {
      if (const auto* obj = hvl_heap.GetObject(current_this_);
          obj != nullptr && obj->class_id.Index() < design.classes.size()) {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto fit = cdef.field_index.find(of->field_name); fit != cdef.field_index.end()) {
          return cdef.fields[fit->second].hvl_kind;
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
          return cdef.fields[fit->second].hvl_kind;
        }
      }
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

uint32_t Kernel::Impl::EnsureNestedQueueHandle(const ir::SimDesign& design,
                                               const StateBuffer& state, const ir::IrExpr& recv,
                                               const std::vector<Logic4>& locals, uint64_t now,
                                               uint32_t rec_depth) {
  const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&recv.node);
  if (rd == nullptr || rd->elem_kind != ir::HvlKind::kQueue ||
      (rd->kind != ir::HvlKind::kAssocArray && rd->kind != ir::HvlKind::kDynArray &&
       rd->kind != ir::HvlKind::kQueue)) {
    return 0u;
  }
  uint32_t outer_h = 0u;
  if (rd->handle_expr != nullptr) {
    const EvalVal hv = EvalExpr(design, state, *rd->handle_expr, locals, now, rec_depth + 1);
    outer_h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
  } else if (rd->handle_sig.IsValid()) {
    outer_h = static_cast<uint32_t>(
        state.ReadEffective(rd->handle_sig).value_or(Logic4::Zero(64)).ToU64().value_or(0));
  } else if (rd->local_slot.has_value()) {
    const uint32_t slot = *rd->local_slot;
    if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
        (*active_ref_bindings_)[slot].has_value()) {
      const EvalVal hv =
          ReadRefBinding(design, state, *(*active_ref_bindings_)[slot], now, rec_depth + 1);
      outer_h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
    } else if (slot < locals.size()) {
      outer_h = static_cast<uint32_t>(ReadLocalSlot(slot, locals).ToU64().value_or(0));
    }
  }
  if (rd->kind == ir::HvlKind::kAssocArray) {
    const auto* aa0 = hvl_heap.GetAssocArray(outer_h);
    if (aa0 == nullptr) {
      return 0u;
    }
    const uint32_t ew = aa0->elem_width;
    const bool es = aa0->elem_signed;
    const bool e_is_h = aa0->elem_is_handle;
    const bool key_is_str = aa0->key_is_string;
    const EvalVal kv = EvalExpr(design, state, *rd->key_expr, locals, now, rec_depth + 1);
    const uint32_t qh = hvl_heap.AllocQueue(ew, es, false, 0u, e_is_h);
    if (qh == 0u) {
      ReportHeapLimitIfExceeded();
      return 0u;
    }
    if (auto* aa = hvl_heap.GetAssocArray(outer_h); aa != nullptr) {
      const HvlValue hv = HvlValue::FromHandle(qh);
      if (key_is_str) {
        aa->str_map.insert_or_assign(kv.str, hv);
      } else {
        const auto key =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
        aa->int_map.insert_or_assign(key, hv);
      }
    }
    return qh;
  }
  if (rd->kind == ir::HvlKind::kDynArray) {
    const auto* da0 = hvl_heap.GetDynArray(outer_h);
    if (da0 == nullptr) {
      return 0u;
    }
    const uint32_t ew = da0->elem_width;
    const bool es = da0->elem_signed;
    const bool estr = da0->elem_string;
    const bool e_is_h = da0->elem_is_handle;
    const EvalVal kv = EvalExpr(design, state, *rd->key_expr, locals, now, rec_depth + 1);
    if (!kv.logic.IsKnown()) {
      return 0u;
    }
    const auto raw_idx =
        static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
    const auto pos = da0->ResolveIndex(raw_idx);
    if (!pos.has_value()) {
      return 0u;
    }
    const uint32_t qh = hvl_heap.AllocQueue(ew, es, estr, 0u, e_is_h);
    if (qh == 0u) {
      ReportHeapLimitIfExceeded();
      return 0u;
    }
    if (auto* da = hvl_heap.GetDynArray(outer_h); da != nullptr && *pos < da->elems.size()) {
      da->elems[*pos] = HvlValue::FromHandle(qh);
    }
    return qh;
  }
  if (rd->kind == ir::HvlKind::kQueue) {
    const auto* q0 = hvl_heap.GetQueue(outer_h);
    if (q0 == nullptr) {
      return 0u;
    }
    const uint32_t ew = q0->elem_width;
    const bool es = q0->elem_signed;
    const bool estr = q0->elem_string;
    const bool e_is_h = q0->elem_is_handle;
    const EvalVal kv =
        EvalQueueIndex(design, state, outer_h, *rd->key_expr, locals, now, rec_depth + 1);
    if (!kv.logic.IsKnown()) {
      return 0u;
    }
    const size_t pos = kv.logic.ToU64().value_or(q0->elems.size());
    if (pos >= q0->elems.size()) {
      return 0u;
    }
    const uint32_t qh = hvl_heap.AllocQueue(ew, es, estr, 0u, e_is_h);
    if (qh == 0u) {
      ReportHeapLimitIfExceeded();
      return 0u;
    }
    if (auto* q = hvl_heap.GetQueue(outer_h); q != nullptr && pos < q->elems.size()) {
      q->elems[pos] = HvlValue::FromHandle(qh);
    }
    return qh;
  }
  return 0u;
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

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlIndexRead(const ir::SimDesign& design,
                                                     const StateBuffer& state,
                                                     const ir::HvlIndexReadIrExpr& rd,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth) {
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
        const auto v = state.ReadArrayElem(aid, *norm);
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
        state.ReadEffective(rd.handle_sig).value_or(Logic4::Zero(64)).ToU64().value_or(0));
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

  if (rd.kind == ir::HvlKind::kQueue) {
    if (const auto* q = hvl_heap.GetQueue(h); q != nullptr && !q->elems.empty()) {
      const size_t pos = kv.logic.ToU64().value_or(q->elems.size());
      if (pos < q->elems.size()) {
        const HvlValue& e = q->elems[pos];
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
    if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      const auto raw_idx =
          static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
      if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
        const HvlValue& e = da->elems[*pos];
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
    if (const auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
      if (aa->key_is_string) {
        if (const auto it = aa->str_map.find(kv.str); it != aa->str_map.end()) {
          return EvalVal{
              .is_string = it->second.is_string, .logic = it->second.bits, .str = it->second.str};
        }
      } else {
        const auto key =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
        if (const auto it = aa->int_map.find(key); it != aa->int_map.end()) {
          return EvalVal{
              .is_string = it->second.is_string, .logic = it->second.bits, .str = it->second.str};
        }
      }
      if (aa->default_value) {
        const auto& value = *aa->default_value;
        return EvalVal{.is_string = value.is_string, .logic = value.bits, .str = value.str};
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
}

namespace {

// IEEE 1800-2023 §§7.5.2, 7.9.1, 7.10.2.1 and A.8.2. A call without
// parentheses reaches the kernel as a member read. Resolve both spellings
// by receiver kind since collection and class handles share numeric IDs.
std::optional<size_t> CollectionCount(HvlHeap& heap, ir::HvlKind kind, uint32_t handle,
                                      std::string_view method) {
  if (kind == ir::HvlKind::kAssocArray && (method == "num" || method == "size")) {
    const auto* aa = heap.GetAssocArray(handle);
    if (aa == nullptr) {
      return 0u;
    }
    return aa->key_is_string ? aa->str_map.size() : aa->int_map.size();
  }
  if (method == "size" || method == "__foreach_size") {
    if (kind == ir::HvlKind::kQueue) {
      const auto* q = heap.GetQueue(handle);
      return q != nullptr ? q->elems.size() : 0u;
    }
    if (kind == ir::HvlKind::kDynArray) {
      const auto* da = heap.GetDynArray(handle);
      return da != nullptr ? da->elems.size() : 0u;
    }
  }
  return std::nullopt;
}

}  // namespace

Kernel::Impl::EvalVal Kernel::Impl::EvalObjFieldRead(const ir::SimDesign& design,
                                                     const StateBuffer& state,
                                                     const ir::ObjFieldReadIrExpr& rd,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth) {
  const EvalVal base = EvalExpr(design, state, *rd.obj_expr, locals, now, rec_depth);
  const auto raw_handle = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  const ir::HvlKind rkind = InferReceiverHvlKind(design, *rd.obj_expr);

  if (const auto count = CollectionCount(hvl_heap, rkind, raw_handle, rd.field_name)) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, *count, true)};
  }

  // IEEE 1800-2023 §9.7 / §13.5: Paren-less `process::status` & `get_randstate` reads.
  if (rkind == ir::HvlKind::kProcess && rd.field_name == "get_randstate") {
    const ProcessId tpid = (raw_handle > 0u && (raw_handle - 1u) < procs.size())
                               ? ProcessId(raw_handle - 1u)
                               : ProcessId::Invalid();
    return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = ProcessGetRandstate(tpid)};
  }
  if (rkind == ir::HvlKind::kProcess && rd.field_name == "status") {
    int64_t st_code = 0;  // FINISHED
    if (raw_handle > 0u && (raw_handle - 1u) < procs.size()) {
      const ProcRuntime& target = procs[raw_handle - 1u];
      if (target.killed) {
        st_code = 4;  // KILLED
      } else if (target.finished) {
        st_code = 0;  // FINISHED
      } else if (target.suspended) {
        st_code = 3;  // SUSPENDED
      } else if (ProcessId(raw_handle - 1u) == current_proc_) {
        st_code = 1;  // RUNNING
      } else {
        st_code = 2;  // WAITING
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, st_code, true)};
  }

  // Virtual interface or clocking block (`ScopeHandleIrExpr` or `kVirtualInterface`)!
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(rd.obj_expr->node) ||
      rkind == ir::HvlKind::kVirtualInterface) {
    if (raw_handle > 0u && (raw_handle - 1u) < design.scopes.size()) {
      const ir::SimScope& sc = design.scopes[raw_handle - 1u];
      for (SignalId sid : sc.signals) {
        if (design.signals[sid.Index()].name == rd.field_name) {
          if (rd.input_skew > 0 && track_clocking_history && sid.Index() < sig_history.size() &&
              !sig_history[sid.Index()].empty()) {
            const uint64_t sample_t = (now >= rd.input_skew) ? (now - rd.input_skew) : 0u;
            const auto& hist = sig_history[sid.Index()];
            Logic4 sampled = hist.front().second;
            for (const auto& [ht, hv] : hist) {
              if (ht <= sample_t) {
                sampled = hv;
              } else {
                break;
              }
            }
            return EvalVal{.is_string = false, .logic = std::move(sampled)};
          }
          const StateBuffer& src_buf =
              (rd.preponed_sample && preponed_state.SignalCount() == state.SignalCount())
                  ? preponed_state
                  : state;
          return EvalVal{
              .is_string = false,
              .logic = src_buf.ReadEffective(sid).value_or(Logic4::AllX(1)),
          };
        }
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::AllX(1)};
  }

  // Class object field read (`this.x` / `obj.x`).
  if (const auto* obj = hvl_heap.GetObject(ObjectId(raw_handle)); obj != nullptr) {
    if (rd.field_name == "get_randstate") {
      return EvalVal{.is_string = true,
                     .logic = Logic4::Zero(1),
                     .str = ObjectGetRandstate(ObjectId(raw_handle))};
    }
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto fit = cdef.field_index.find(rd.field_name); fit != cdef.field_index.end()) {
      const HvlValue& fv = obj->fields[fit->second];
      if (cdef.fields[fit->second].is_real) {
        const auto rv = std::bit_cast<double>(fv.bits.Resize(64, false).ToU64().value_or(0));
        return EvalVal{.is_string = false, .is_real = true, .real_val = rv, .logic = fv.bits};
      }
      return EvalVal{.is_string = fv.is_string, .logic = fv.bits, .str = fv.str};
    }
    if (const auto sfit = cdef.static_fields.find(rd.field_name);
        sfit != cdef.static_fields.end()) {
      const ir::SimSignal& s = design.signals[sfit->second.Index()];
      if (s.hvl_kind == ir::HvlKind::kString) {
        const std::string& sv = (sfit->second.Index() < string_signals.size())
                                    ? string_signals[sfit->second.Index()]
                                    : std::string{};
        return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = sv};
      }
      const Logic4 v = state.ReadEffective(sfit->second).value_or(Logic4::Zero(s.width));
      if (s.is_real) {
        const auto rv = std::bit_cast<double>(v.Resize(64, false).ToU64().value_or(0));
        return EvalVal{.is_string = false, .is_real = true, .real_val = rv, .logic = v};
      }
      return EvalVal{.is_string = false, .logic = v};
    }
    // IEEE 1800-2023 §13.5.5: Paren-less zero-argument class method call (`obj.size`,
    // `op.get_op_type`) dispatches dynamically when no field of that name exists.
    if (const auto mit = cdef.vtable.find(rd.field_name);
        mit != cdef.vtable.end() && mit->second < design.subprograms.size()) {
      ir::FuncCallIrExpr call;
      call.subprogram_id = mit->second;
      const ObjectId saved = current_this_;
      current_this_ = ObjectId(raw_handle);
      const EvalVal res = EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1);
      current_this_ = saved;
      return res;
    }
  } else if (rkind == ir::HvlKind::kClassObject && raw_handle == 0u) {
    ReportNullHandleDeref("reading member", rd.field_name, rd.obj_expr->loc);
  }
  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
}

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlMethodExpr(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::HvlMethodCallIrExpr& mc,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  const EvalVal recv = EvalExpr(design, state, *mc.receiver, locals, now, rec_depth);
  const ir::HvlKind rkind = InferReceiverHvlKind(design, *mc.receiver);
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  // Enum methods (IEEE 1800-2023 §6.19.5: first, last, next, prev, num, name)
  if (const auto eid = InferReceiverEnumId(design, *mc.receiver);
      eid.has_value() && *eid < design.enums.size()) {
    const ir::SimEnumDef& edef = design.enums[*eid];
    if (!edef.members.empty()) {
      if (mc.method == "first") {
        return EvalVal{.is_string = false, .logic = edef.members.front().second};
      }
      if (mc.method == "last") {
        return EvalVal{.is_string = false, .logic = edef.members.back().second};
      }
      if (mc.method == "num") {
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, edef.members.size(), true)};
      }
      const Logic4 cur = recv.logic.Resize(edef.width, edef.is_signed);
      std::optional<size_t> cur_idx;
      for (size_t i = 0; i < edef.members.size(); ++i) {
        if (EvalCaseEq(cur, edef.members[i].second, false).IsTrue()) {
          cur_idx = i;
          break;
        }
      }
      if (mc.method == "name") {
        return EvalVal{
            .is_string = true,
            .logic = Logic4::Zero(1),
            .str = cur_idx.has_value() ? edef.members[*cur_idx].first : std::string{},
        };
      }
      if (mc.method == "next" || mc.method == "prev") {
        int64_t step = 1;
        if (!mc.args.empty()) {
          const EvalVal sv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
          step = static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(1));
        }
        if (!cur_idx.has_value()) {
          return EvalVal{.is_string = false, .logic = edef.members.front().second};
        }
        const auto n = static_cast<int64_t>(edef.members.size());
        const int64_t delta = (mc.method == "next") ? step : -step;
        int64_t next_idx = (static_cast<int64_t>(*cur_idx) + delta) % n;
        if (next_idx < 0) {
          next_idx += n;
        }
        return EvalVal{.is_string = false,
                       .logic = edef.members[static_cast<size_t>(next_idx)].second};
      }
    }
  }

  // `process` methods (`status`, `get_randstate`, `srandom`, `set_randstate`, IEEE §9.7)
  if (rkind == ir::HvlKind::kProcess) {
    if (auto res = EvalProcessMethodExpr(design, state, h, mc, locals, now, rec_depth);
        res.has_value()) {
      return std::move(*res);
    }
  }

  // String methods (IEEE 1800-2023 §6.16)
  if (recv.is_string || rkind == ir::HvlKind::kString) {
    if (auto res = EvalStringBuiltinMethod(design, state, recv, mc, locals, now, rec_depth);
        res.has_value()) {
      return std::move(*res);
    }
  }

  // Covergroup methods (`get_inst_coverage`, `get_coverage`, `sample`, `start`, `stop`)
  if (rkind == ir::HvlKind::kCovergroup) {
    const auto* cg_slot = hvl_heap.GetCovergroup(h);
    if (cg_slot != nullptr && owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr &&
        cg_slot->covergroup_id < design.covergroups.size()) {
      const ir::SimCovergroup& scg = design.covergroups[cg_slot->covergroup_id];
      if (mc.method == "get_inst_coverage") {
        const double pct = owner_kernel_->coverage_->GetInstCoverage(cg_slot->collector_handle);
        return EvalVal{.is_string = false,
                       .logic = Logic4::FromI64(32, static_cast<int64_t>(std::llround(pct)), true)};
      }
      if (mc.method == "get_coverage") {
        const double pct = owner_kernel_->coverage_->GetTypeCoverage(scg.name);
        return EvalVal{.is_string = false,
                       .logic = Logic4::FromI64(32, static_cast<int64_t>(std::llround(pct)), true)};
      }
      if (mc.method == "sample") {
        SampleCovergroupInstance(design, state, h, mc.args, locals, now, rec_depth + 1);
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (mc.method == "start") {
        owner_kernel_->coverage_->Start(cg_slot->collector_handle);
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (mc.method == "stop") {
        owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (mc.method == "set_inst_name" && !mc.args.empty()) {
        const EvalVal nv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
        if (auto st = owner_kernel_->coverage_->SetInstName(cg_slot->collector_handle, nv.str);
            !st.has_value()) {
          runtime_error = std::move(st).error();
          stop_requested = true;
        }
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  // Event `.triggered` (IEEE 1800 §15.5.3)
  if (rkind == ir::HvlKind::kEvent && mc.method == "triggered") {
    const auto* ev = hvl_heap.GetEvent(h);
    const bool trig =
        (ev != nullptr && ev->last_triggered_time.has_value() && *ev->last_triggered_time == now);
    return EvalVal{.is_string = false, .logic = Bool1(trig)};
  }

  // Semaphore `.try_get(n)`
  if (rkind == ir::HvlKind::kSemaphore && mc.method == "try_get") {
    int64_t n = 1;
    if (!mc.args.empty()) {
      n = static_cast<int64_t>(
          EvalExpr(design, state, *mc.args[0], locals, now, rec_depth).logic.ToU64().value_or(1));
    }
    if (auto* sem = hvl_heap.GetSemaphore(h); sem != nullptr && sem->keys >= n) {
      sem->keys -= n;
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  // Mailbox `.num()`, `.try_put()`, `.try_get()`, `.try_peek()`
  if (rkind == ir::HvlKind::kMailbox) {
    auto* mb = hvl_heap.GetMailbox(h);
    if (mb == nullptr)
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    if (mc.method == "num") {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, mb->queue.size(), true)};
    }
    if (mc.method == "try_put" && !mc.args.empty()) {
      if (mb->bound == 0u || mb->queue.size() < mb->bound) {
        const EvalVal item = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth);
        HvlValue hv =
            item.is_string ? HvlValue::FromString(item.str) : HvlValue::FromLogic(item.logic);
        if (!CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
          return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
        }
        mb->queue.push_back(std::move(hv));
        WakeNextMailboxGetter(*mb);
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
    if ((mc.method == "try_get" || mc.method == "try_peek") && !mc.arg_lvals.empty()) {
      if (!mb->queue.empty()) {
        const HvlValue val = mb->queue.front();
        if (mc.method == "try_get") {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(val));
          mb->queue.pop_front();
          WakeNextMailboxPutter(*mb);
        }
        const std::optional<ir::IrLvalue>& dst = mc.arg_lvals[0];
        if (dst.has_value() && mut_state_for_calls_ != nullptr) {
          std::vector<Logic4> tmp_locs = locals;
          std::vector<Logic4>& target_locs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
          CommitBlockingLvalue(
              design, *mut_state_for_calls_, *dst, val.bits, target_locs, now, current_proc_,
              val.is_string ? std::optional<std::string_view>(val.str) : std::nullopt);
        }
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  if (const auto count = CollectionCount(hvl_heap, rkind, h, mc.method)) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, *count, true)};
  }

  // Queue methods (`pop_front`, `pop_back`, `__slice`, IEEE 1800-2023 §7.10)
  if (rkind == ir::HvlKind::kQueue) {
    if (mc.method == "__slice" && mc.args.size() >= 2u) {
      const EvalVal lo_v =
          EvalQueueIndex(design, state, h, *mc.args[0], locals, now, rec_depth + 1);
      const EvalVal hi_v =
          EvalQueueIndex(design, state, h, *mc.args[1], locals, now, rec_depth + 1);
      uint32_t ew = 32u;
      bool es = false;
      bool estr = false;
      if (const auto* q0 = hvl_heap.GetQueue(h); q0 != nullptr) {
        ew = q0->elem_width;
        es = q0->elem_signed;
        estr = q0->elem_string;
      }
      const uint32_t new_h = hvl_heap.AllocQueue(ew, es, estr);
      // Re-fetch source queue after AllocQueue (vector growth may reallocate).
      const auto* q = hvl_heap.GetQueue(h);
      auto* dst_q = hvl_heap.GetQueue(new_h);
      if (q && dst_q && lo_v.logic.IsKnown() && hi_v.logic.IsKnown()) {
        const auto n = static_cast<int64_t>(q->elems.size());
        const int64_t lo = std::max<int64_t>(
            0, static_cast<int64_t>(lo_v.logic.Resize(64, true).ToU64().value_or(0)));
        const int64_t hi = std::min<int64_t>(
            n - 1, static_cast<int64_t>(hi_v.logic.Resize(64, true).ToU64().value_or(0)));
        for (int64_t i = lo; i <= hi; ++i) {
          dst_q->elems.push_back(q->elems[static_cast<size_t>(i)]);
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, new_h, false)};
    }
    if (auto res = EvalQueueBuiltinMethod(h, mc); res.has_value()) {
      return std::move(*res);
    }
  }

  // Associative array methods (`exists`, `first`, `last`, `next`, `prev`, §7.9)
  if (rkind == ir::HvlKind::kAssocArray) {
    if (auto res = EvalAssocArrayBuiltinMethod(design, state, h, mc, locals, now, rec_depth);
        res.has_value()) {
      return std::move(*res);
    }
  }

  std::optional<uint32_t> target_sub_id;
  ObjectId target_this = ObjectId::Invalid();

  // IEEE 1800-2023 §25.9: Virtual interface function call (`vif.get_count(...)`).
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(mc.receiver->node) ||
      rkind == ir::HvlKind::kVirtualInterface) {
    if (h > 0u && (h - 1u) < design.scopes.size()) {
      const ir::SimScope& sc = design.scopes[h - 1u];
      if (const auto mit = sc.subprograms.find(mc.method); mit != sc.subprograms.end()) {
        target_sub_id = mit->second;
      }
    }
  } else if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
    if (auto rng_res =
            TryEvalObjectRngMethodExpr(design, state, ObjectId(h), mc, locals, now, rec_depth);
        rng_res.has_value()) {
      return std::move(*rng_res);
    }
    // OOP Class virtual method call (`obj.compute(...)`)!
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto mit = cdef.vtable.find(mc.method); mit != cdef.vtable.end()) {
      target_sub_id = mit->second;
      target_this = ObjectId(h);
    }
  } else if (rkind == ir::HvlKind::kClassObject && h == 0u) {
    ReportNullHandleDeref("calling method", mc.method, mc.receiver->loc);
  }

  if (target_sub_id.has_value() && *target_sub_id < design.subprograms.size()) {
    ir::FuncCallIrExpr call;
    call.subprogram_id = *target_sub_id;
    for (const ir::IrExprPtr& a : mc.args) {
      const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
      call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = av.is_string
                      ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                      : ir::IrExprVariant(ir::ConstExpr{.value = av.logic, .is_real = av.is_real}),
          .loc = a->loc,
      }));
    }
    const ObjectId saved = current_this_;
    current_this_ = target_this;
    const EvalVal res =
        EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1, &mc.arg_lvals);
    current_this_ = saved;
    return res;
  }

  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
}

Kernel::Impl::EvalVal Kernel::Impl::EvalDpiCall(
    const ir::SimDesign& design, const StateBuffer& state, const ir::SimSubprogram& sub,
    const std::vector<ir::IrExprPtr>& args,
    const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
    const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth) {
  std::vector<DpiArgVal> dpi_args;
  dpi_args.reserve(sub.args.size());
  for (size_t i = 0; i < sub.args.size(); ++i) {
    DpiArgVal dv;
    dv.bits = Logic4::Zero(sub.args[i].width, sub.args[i].is_signed);
    if (sub.args[i].is_open_array && i < args.size()) {
      (void)MarshalDpiOpenArrayIn(design, state, sub.args[i], *args[i], caller_locals, now,
                                  rec_depth, dv);
    } else if (sub.args[i].dir != ir::ArgDir::kOutput && i < args.size()) {
      const EvalVal av =
          EvalExpr(design, state, *args[i], caller_locals, now, rec_depth + 1, sub.args[i].width);
      dv.is_string = av.is_string || (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
      dv.is_real = av.is_real || (sub.args[i].dpi_type == ir::DpiTypeKind::kReal) ||
                   (sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal);
      dv.real_val = dv.is_real ? EvalValAsDouble(av) : 0.0;
      dv.str = av.str;
      dv.bits = dv.is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(dv.real_val), false)
                           : av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
    } else {
      dv.is_string = (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
      dv.is_real = (sub.args[i].dpi_type == ir::DpiTypeKind::kReal) ||
                   (sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal);
    }
    dpi_args.push_back(std::move(dv));
  }

  // Built-in Accellera UVM 1.2 & 1800.2-2020 cmdline, POSIX regex & HDL backdoor DPI bridge.
  StateBuffer* target_state = (mut_state_for_calls_ != nullptr)
                                  ? mut_state_for_calls_
                                  : (owner_kernel_ != nullptr ? &owner_kernel_->state_ : nullptr);
  if (target_state != nullptr) {
    if (auto uvm_res = TryCallUvmDpiBridge(design, *target_state, sub, dpi_args, now);
        uvm_res.has_value()) {
      for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
        const std::optional<ir::IrLvalue>& lv = arg_lvals[i];
        if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
          std::vector<Logic4> fallback_locs = caller_locals;
          std::vector<Logic4>& clocs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
          CommitBlockingLvalue(design, *target_state, *lv,
                               dpi_args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed),
                               clocs, now, current_proc_,
                               dpi_args[i].is_string
                                   ? std::optional<std::string_view>(dpi_args[i].str)
                                   : std::nullopt);
        }
      }
      return *uvm_res;
    }
  }

  // Built-in IEEE 1801 `package UPF;` DPI-C bridge (`systemc_lp_upf_pkg.sv` / builtin `UPF`):
  // routes directly into the attached `sim::PowerIntentEngine` so standard SV
  // `import UPF::*;` testbenches work out-of-the-box without external `-sv_lib`.
  if (auto upf_res = TryCallUpfDpiBridge(design, sub, dpi_args, now); upf_res.has_value()) {
    return *upf_res;
  }

  if (owner_kernel_ == nullptr || owner_kernel_->dpi_ == nullptr) {
    runtime_error = Error::Make(
        ErrorCode::kRuntime,
        fmt::format("DPI-C import '{}' invoked without loaded library (-sv_lib)", sub.dpi_c_name),
        sub.loc);
    stop_requested = true;
    return EvalVal{.is_string = false, .logic = Logic4::AllX(sub.return_width, sub.return_signed)};
  }

  std::string_view scope_path;
  if (sub.dpi_scope.IsValid() && sub.dpi_scope.Index() < design.scopes.size()) {
    scope_path = design.scopes[sub.dpi_scope.Index()].full_path;
  } else if (current_exec_scope_.IsValid() && current_exec_scope_.Index() < design.scopes.size()) {
    scope_path = design.scopes[current_exec_scope_.Index()].full_path;
  } else if (current_proc_.IsValid() && current_proc_.Index() < design.processes.size()) {
    const ScopeId psc = design.processes[current_proc_.Index()].scope;
    if (psc.IsValid() && psc.Index() < design.scopes.size()) {
      scope_path = design.scopes[psc.Index()].full_path;
    }
  }

  auto res = owner_kernel_->dpi_->CallImport(sub, scope_path, dpi_args);
  if (!res.has_value()) {
    runtime_error = res.error();
    stop_requested = true;
    return EvalVal{.is_string = false, .logic = Logic4::AllX(sub.return_width, sub.return_signed)};
  }

  if (mut_state_for_calls_ != nullptr) {
    for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
      const std::optional<ir::IrLvalue>& lv = arg_lvals[i];
      if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
        std::vector<Logic4> fallback_locs = caller_locals;
        std::vector<Logic4>& clocs =
            (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
        if (sub.args[i].is_open_array && dpi_args[i].is_open_array) {
          MarshalDpiOpenArrayOut(design, *mut_state_for_calls_, sub.args[i], *lv, clocs,
                                 dpi_args[i]);
        } else if (sub.args[i].dpi_type == ir::DpiTypeKind::kReal ||
                   sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal) {
          const double rv =
              dpi_args[i].is_real
                  ? dpi_args[i].real_val
                  : std::bit_cast<double>(dpi_args[i].bits.Resize(64, false).ToU64().value_or(0));
          CommitBlockingLvalue(design, *mut_state_for_calls_, *lv,
                               Logic4::FromU64(64u, std::bit_cast<uint64_t>(rv), false), clocs, now,
                               current_proc_);
        } else {
          CommitBlockingLvalue(design, *mut_state_for_calls_, *lv,
                               dpi_args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed),
                               clocs, now, current_proc_,
                               dpi_args[i].is_string
                                   ? std::optional<std::string_view>(dpi_args[i].str)
                                   : std::nullopt);
        }
      }
    }
  }

  if (sub.returns_void) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(1)};
  }
  return EvalVal{
      .is_string = res->is_string,
      .is_real = res->is_real,
      .real_val = res->real_val,
      .logic = res->is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(res->real_val), false)
                            : res->bits.Resize(sub.return_width, sub.return_signed),
      .str = std::move(res->str),
  };
}

}  // namespace svpp::sim
