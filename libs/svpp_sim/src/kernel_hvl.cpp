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
    ClassId cur = obj->class_id;
    for (uint32_t guard = 0; guard < 64u && cur.IsValid(); ++guard) {
      if (cur == dest_lv.class_id) {
        CommitBlockingLvalue(design, state, dest_lv, src_bits, target_locs, now, driver);
        return true;
      }
      cur = design.classes[cur.Index()].base_class;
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
    const uint32_t h = hvl_heap.AllocDynArray(32, true, false);
    if (h == 0u) {
      hvl_heap.ReleaseBytes(elem_bytes);
      ReportHeapLimitIfExceeded();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      da->elems.resize(sz, HvlValue::FromLogic(Logic4::Zero(32, true)));
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, h, false)};
  }
  if (ne.kind == ir::HvlKind::kClassObject && ne.class_id.IsValid() &&
      ne.class_id.Index() < design.classes.size()) {
    const ir::SimClassDef& cdef = design.classes[ne.class_id.Index()];
    const ObjectId oid = hvl_heap.AllocObject(ne.class_id, cdef.fields.size());
    if (!oid.IsValid()) {
      ReportHeapLimitIfExceeded();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
      for (size_t i = 0; i < cdef.fields.size(); ++i) {
        if (cdef.fields[i].is_array) {
          const uint64_t fixed_bytes =
              static_cast<uint64_t>(cdef.fields[i].fixed_array_size) * sizeof(HvlValue);
          if (fixed_bytes > 0u && !CheckHeapBudget(fixed_bytes)) {
            return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
          }
          const uint32_t dh =
              hvl_heap.AllocDynArray(cdef.fields[i].elem_width, cdef.fields[i].elem_signed, false);
          if (dh == 0u) {
            hvl_heap.ReleaseBytes(fixed_bytes);
            ReportHeapLimitIfExceeded();
            return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
          }
          if (cdef.fields[i].fixed_array_size > 0u) {
            if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr) {
              da->elems.resize(cdef.fields[i].fixed_array_size,
                               HvlValue::FromLogic(Logic4::Zero(cdef.fields[i].elem_width,
                                                                cdef.fields[i].elem_signed)));
            }
          }
          // Re-fetch obj after potential vector growth (AllocDynArray touches dyn_arrays_, not
          // objects_)
          obj->fields[i] = HvlValue::FromHandle(dh);
        } else if (cdef.fields[i].hvl_kind == ir::HvlKind::kQueue) {
          const uint32_t qh =
              hvl_heap.AllocQueue(cdef.fields[i].elem_width, cdef.fields[i].elem_signed,
                                  cdef.fields[i].hvl_elem_is_string);
          obj->fields[i] = HvlValue::FromHandle(qh);
        } else if (cdef.fields[i].hvl_kind == ir::HvlKind::kAssocArray) {
          const uint32_t ah =
              hvl_heap.AllocAssocArray(cdef.fields[i].elem_width, cdef.fields[i].elem_signed,
                                       cdef.fields[i].hvl_key_is_string);
          obj->fields[i] = HvlValue::FromHandle(ah);
        } else if (cdef.fields[i].hvl_kind == ir::HvlKind::kEvent) {
          obj->fields[i] = HvlValue::FromHandle(hvl_heap.AllocEvent());
        } else if (cdef.fields[i].hvl_kind == ir::HvlKind::kString) {
          obj->fields[i] = HvlValue::FromString(cdef.fields[i].init_str);
        } else {
          obj->fields[i] = HvlValue::FromLogic(cdef.fields[i].init_val);
        }
      }
    }
    if (cdef.constructor_id.has_value()) {
      ir::FuncCallIrExpr ctor;
      ctor.subprogram_id = *cdef.constructor_id;
      for (const ir::IrExprPtr& a : ne.args) {
        const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
        ctor.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = av.is_string ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                                 : ir::IrExprVariant(ir::ConstExpr{.value = av.logic}),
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
  return std::nullopt;
}

Kernel::Impl::EvalVal Kernel::Impl::EvalHvlIndexRead(const ir::SimDesign& design,
                                                     const StateBuffer& state,
                                                     const ir::HvlIndexReadIrExpr& rd,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth) {
  uint32_t h = 0u;
  if (rd.handle_expr != nullptr) {
    const EvalVal hv = EvalExpr(design, state, *rd.handle_expr, locals, now, rec_depth + 1);
    h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
  } else if (rd.handle_sig.IsValid()) {
    h = static_cast<uint32_t>(
        state.ReadEffective(rd.handle_sig).value_or(Logic4::Zero(64)).ToU64().value_or(0));
  } else if (rd.local_slot.has_value() && *rd.local_slot < locals.size()) {
    h = static_cast<uint32_t>(locals[*rd.local_slot].ToU64().value_or(0));
  }
  const EvalVal kv = EvalExpr(design, state, *rd.key_expr, locals, now, rec_depth);

  if (rd.kind == ir::HvlKind::kQueue) {
    if (const auto* q = hvl_heap.GetQueue(h); q != nullptr && !q->elems.empty()) {
      const uint64_t idx = kv.logic.ToU64().value_or(0);
      const size_t pos = (idx == 0xFFFF'FFFFu) ? (q->elems.size() - 1u) : static_cast<size_t>(idx);
      if (pos < q->elems.size()) {
        const HvlValue& e = q->elems[pos];
        return EvalVal{.is_string = e.is_string, .logic = e.bits, .str = e.str};
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (rd.kind == ir::HvlKind::kDynArray) {
    if (const auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
      const auto pos = static_cast<size_t>(kv.logic.ToU64().value_or(0));
      if (pos < da->elems.size()) {
        const HvlValue& e = da->elems[pos];
        return EvalVal{.is_string = e.is_string, .logic = e.bits, .str = e.str};
      }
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
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
}

Kernel::Impl::EvalVal Kernel::Impl::EvalObjFieldRead(const ir::SimDesign& design,
                                                     const StateBuffer& state,
                                                     const ir::ObjFieldReadIrExpr& rd,
                                                     const std::vector<Logic4>& locals,
                                                     uint64_t now, uint32_t rec_depth) {
  const EvalVal base = EvalExpr(design, state, *rd.obj_expr, locals, now, rec_depth);
  const auto raw_handle = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
  const ir::HvlKind rkind = InferReceiverHvlKind(design, *rd.obj_expr);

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
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto fit = cdef.field_index.find(rd.field_name); fit != cdef.field_index.end()) {
      const HvlValue& fv = obj->fields[fit->second];
      return EvalVal{.is_string = fv.is_string, .logic = fv.bits, .str = fv.str};
    }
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

  // `process::self()` status method (IEEE 1800-2023 §9.7)
  if (rkind == ir::HvlKind::kProcess && mc.method == "status") {
    int64_t st_code = 0;  // FINISHED
    if (h > 0u && (h - 1u) < procs.size()) {
      const ProcRuntime& target = procs[h - 1u];
      if (target.killed) {
        st_code = 4;  // KILLED
      } else if (target.finished) {
        st_code = 0;  // FINISHED
      } else if (target.suspended) {
        st_code = 3;  // SUSPENDED
      } else if (ProcessId(h - 1u) == current_proc_) {
        st_code = 1;  // RUNNING
      } else {
        st_code = 2;  // WAITING
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, st_code, true)};
  }

  // String methods (IEEE 1800 §6.16)
  if (recv.is_string || rkind == ir::HvlKind::kString) {
    if (mc.method == "len") {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, recv.str.size(), true)};
    }
    if (mc.method == "toupper") {
      std::string s = recv.str;
      for (char& c : s)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = std::move(s)};
    }
    if (mc.method == "tolower") {
      std::string s = recv.str;
      for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = std::move(s)};
    }
    if (mc.method == "substr" && mc.args.size() >= 2) {
      const auto i = static_cast<size_t>(
          EvalExpr(design, state, *mc.args[0], locals, now, rec_depth).logic.ToU64().value_or(0));
      const auto j = static_cast<size_t>(
          EvalExpr(design, state, *mc.args[1], locals, now, rec_depth).logic.ToU64().value_or(0));
      if (i <= j && j < recv.str.size()) {
        return EvalVal{
            .is_string = true, .logic = Logic4::Zero(1), .str = recv.str.substr(i, j - i + 1u)};
      }
      return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = {}};
    }
    if (mc.method == "atoi") {
      return EvalVal{
          .is_string = false,
          .logic = Logic4::FromI64(32, std::strtoll(recv.str.c_str(), nullptr, 10), true)};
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
        if (!mb->get_waiters.empty()) {
          const ProcessId w = mb->get_waiters.front();
          mb->get_waiters.pop_front();
          EnqueueActive(w);
        }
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
          if (!mb->put_waiters.empty()) {
            const ProcessId w = mb->put_waiters.front();
            mb->put_waiters.pop_front();
            EnqueueActive(w);
          }
        }
        const std::optional<ir::IrLvalue>& dst = mc.arg_lvals[0];
        if (dst.has_value() && mut_state_for_calls_ != nullptr) {
          std::vector<Logic4> tmp_locs = locals;
          std::vector<Logic4>& target_locs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : tmp_locs;
          CommitBlockingLvalue(design, *mut_state_for_calls_, *dst, val.bits, target_locs, now,
                               current_proc_);
        }
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1, true)};
      }
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    }
  }

  // Queue methods (`size`, `pop_front`, `pop_back`)
  if (rkind == ir::HvlKind::kQueue) {
    auto* q = hvl_heap.GetQueue(h);
    if (q == nullptr)
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    if (mc.method == "size") {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, q->elems.size(), true)};
    }
    if (mc.method == "pop_front" && !q->elems.empty()) {
      HvlValue v = std::move(q->elems.front());
      hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(v));
      q->elems.pop_front();
      return EvalVal{.is_string = v.is_string, .logic = std::move(v.bits), .str = std::move(v.str)};
    }
    if (mc.method == "pop_back" && !q->elems.empty()) {
      HvlValue v = std::move(q->elems.back());
      hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(v));
      q->elems.pop_back();
      return EvalVal{.is_string = v.is_string, .logic = std::move(v.bits), .str = std::move(v.str)};
    }
  }

  // Dynamic array `.size()`
  if (rkind == ir::HvlKind::kDynArray && mc.method == "size") {
    const auto* da = hvl_heap.GetDynArray(h);
    const size_t sz = (da != nullptr) ? da->elems.size() : 0u;
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, sz, true)};
  }

  // Associative array `.num()`, `.size()`, `.exists(k)`
  if (rkind == ir::HvlKind::kAssocArray) {
    const auto* aa = hvl_heap.GetAssocArray(h);
    if (aa == nullptr)
      return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
    if (mc.method == "num" || mc.method == "size") {
      const size_t n = aa->key_is_string ? aa->str_map.size() : aa->int_map.size();
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, n, true)};
    }
    if (mc.method == "exists" && !mc.args.empty()) {
      const EvalVal kv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth);
      bool found = false;
      if (aa->key_is_string) {
        found = aa->str_map.contains(kv.str);
      } else {
        const auto key =
            static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
        found = aa->int_map.contains(key);
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, found ? 1u : 0u, true)};
    }
  }

  // OOP Class virtual method call (`obj.compute(...)`)!
  if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto mit = cdef.vtable.find(mc.method); mit != cdef.vtable.end()) {
      ir::FuncCallIrExpr call;
      call.subprogram_id = mit->second;
      for (const ir::IrExprPtr& a : mc.args) {
        const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
        call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = av.is_string ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                                 : ir::IrExprVariant(ir::ConstExpr{.value = av.logic}),
            .loc = a->loc,
        }));
      }
      const ObjectId saved = current_this_;
      current_this_ = ObjectId(h);
      const EvalVal res =
          EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1, &mc.arg_lvals);
      current_this_ = saved;
      return res;
    }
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
    if (sub.args[i].dir != ir::ArgDir::kOutput && i < args.size()) {
      const EvalVal av =
          EvalExpr(design, state, *args[i], caller_locals, now, rec_depth + 1, sub.args[i].width);
      dv.is_string = av.is_string || (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
      dv.is_real = av.is_real || (sub.args[i].dpi_type == ir::DpiTypeKind::kReal);
      dv.real_val = dv.is_real ? EvalValAsDouble(av) : 0.0;
      dv.str = av.str;
      dv.bits = dv.is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(dv.real_val), false)
                           : av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
    } else {
      dv.is_string = (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
      dv.is_real = (sub.args[i].dpi_type == ir::DpiTypeKind::kReal);
    }
    dpi_args.push_back(std::move(dv));
  }

  // Built-in IEEE 1801 `package UPF;` DPI-C bridge (`systemc_lp_upf_pkg.sv`):
  // routes directly into the attached `sim::PowerIntentEngine` so standard SV
  // `import UPF::*;` testbenches work out-of-the-box without external `-sv_lib`.
  if (owner_kernel_ != nullptr && owner_kernel_->lp_ != nullptr &&
      sub.dpi_c_name.starts_with("sclp_dpi_")) {
    PowerIntentEngine& lp = *owner_kernel_->lp_;
    const std::string_view arg0 =
        !dpi_args.empty() ? std::string_view(dpi_args[0].str) : std::string_view{};
    const double arg1 = (dpi_args.size() >= 2u) ? dpi_args[1].real_val : 1.0;

    auto apply_immediate_lp = [&]() {
      if (mut_state_for_calls_ == nullptr) {
        return;
      }
      std::vector<SignalId> changed;
      if (auto st = lp.OnPostDelta(now, current_delta, *mut_state_for_calls_, changed);
          !st.has_value()) {
        runtime_error = st.error();
        stop_requested = true;
        return;
      }
      auto pevs = lp.DrainPendingEvents();
      for (auto& ev : pevs) {
        if (owner_kernel_->hook_ != nullptr) {
          owner_kernel_->hook_->OnPowerDomainEvent(ev);
        }
        power_events.push_back(std::move(ev));
      }
      auto psts = lp.DrainPendingPstTransitions();
      for (auto& tr : psts) {
        if (owner_kernel_->hook_ != nullptr) {
          owner_kernel_->hook_->OnPstTransitionEvent(tr);
        }
        pst_transitions.push_back(std::move(tr));
      }
      for (SignalId sig : changed) {
        if (!sig.IsValid() || sig.Index() >= design.signals.size()) {
          continue;
        }
        if (const auto cur = mut_state_for_calls_->ReadEffective(sig); cur.has_value()) {
          const Logic4 prev =
              (sig.Index() < lp_prev_state.size()) ? lp_prev_state[sig.Index()] : *cur;
          OnSignalChanged(sig, prev, *cur, ProcessId::Invalid());
        }
      }
    };

    if (sub.dpi_c_name == "sclp_dpi_supply_on") {
      const bool ok = lp.SupplyOn(arg0, arg1);
      apply_immediate_lp();
      return EvalVal{.is_string = false, .logic = Bool1(ok)};
    }
    if (sub.dpi_c_name == "sclp_dpi_supply_off") {
      const bool ok = lp.SupplyOff(arg0);
      apply_immediate_lp();
      return EvalVal{.is_string = false, .logic = Bool1(ok)};
    }
    if (sub.dpi_c_name == "sclp_dpi_supply_partial_on") {
      const bool ok = lp.SupplyPartialOn(arg0, arg1);
      apply_immediate_lp();
      return EvalVal{.is_string = false, .logic = Bool1(ok)};
    }
    if (sub.dpi_c_name == "sclp_dpi_get_supply_state") {
      return EvalVal{.is_string = false,
                     .logic = Logic4::FromI64(32, lp.GetSupplyState(arg0), true)};
    }
    if (sub.dpi_c_name == "sclp_dpi_get_supply_voltage") {
      const double v = lp.GetSupplyVoltage(arg0);
      return EvalVal{.is_string = false,
                     .is_real = true,
                     .real_val = v,
                     .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(v), false)};
    }
    if (sub.dpi_c_name == "sclp_dpi_get_domain_simstate") {
      return EvalVal{.is_string = false,
                     .logic = Logic4::FromI64(32, lp.GetDomainSimstateInt(arg0), true)};
    }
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
        CommitBlockingLvalue(design, *mut_state_for_calls_, *lv,
                             dpi_args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed),
                             clocs, now, current_proc_,
                             dpi_args[i].is_string
                                 ? std::optional<std::string_view>(dpi_args[i].str)
                                 : std::nullopt);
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
