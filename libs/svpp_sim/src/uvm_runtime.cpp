#include "svpp/sim/uvm_runtime.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

#include "kernel_internal.hpp"

namespace svpp::sim {

bool EvalTestPlusargs(const std::vector<std::string>& plusargs, std::string_view prefix) noexcept {
  for (const std::string& arg : plusargs) {
    if (std::string_view(arg).starts_with(prefix)) {
      return true;
    }
  }
  return false;
}

ParsedPlusargValue EvalValuePlusargs(const std::vector<std::string>& plusargs,
                                     std::string_view fmt_str, uint32_t target_width,
                                     bool target_signed) {
  ParsedPlusargValue out;
  const size_t pct = fmt_str.find('%');
  if (pct == std::string_view::npos || pct + 1u >= fmt_str.size()) {
    return out;
  }
  const std::string_view prefix = fmt_str.substr(0, pct);
  size_t spec_pos = pct + 1u;
  while (spec_pos < fmt_str.size() &&
         std::isdigit(static_cast<unsigned char>(fmt_str[spec_pos])) != 0) {
    ++spec_pos;
  }
  if (spec_pos >= fmt_str.size()) {
    return out;
  }
  const char spec = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt_str[spec_pos])));
  const uint32_t w = (target_width > 0u) ? target_width : 32u;

  for (const std::string& arg : plusargs) {
    const std::string_view av(arg);
    if (!av.starts_with(prefix)) {
      continue;
    }
    const std::string_view val_sv = av.substr(prefix.size());
    out.matched = true;
    if (spec == 's') {
      out.is_string = true;
      out.str = std::string(val_sv);
      out.bits = Logic4::Zero(64, false);
      return out;
    }
    const std::string val_str(val_sv);
    if (spec == 'd') {
      const int64_t v = std::strtoll(val_str.c_str(), nullptr, 10);
      out.bits = Logic4::FromI64(w, v, target_signed);
    } else if (spec == 'u') {
      const uint64_t v = std::strtoull(val_str.c_str(), nullptr, 10);
      out.bits = Logic4::FromU64(w, v, target_signed);
    } else if (spec == 'h' || spec == 'x') {
      const uint64_t v = std::strtoull(val_str.c_str(), nullptr, 16);
      out.bits = Logic4::FromU64(w, v, target_signed);
    } else if (spec == 'o') {
      const uint64_t v = std::strtoull(val_str.c_str(), nullptr, 8);
      out.bits = Logic4::FromU64(w, v, target_signed);
    } else if (spec == 'b') {
      const uint64_t v = std::strtoull(val_str.c_str(), nullptr, 2);
      out.bits = Logic4::FromU64(w, v, target_signed);
    } else {
      out.is_string = true;
      out.str = val_str;
      out.bits = Logic4::Zero(64, false);
    }
    return out;
  }
  return out;
}

void Kernel::Impl::ExecSyncHvlMethodStmt(const ir::SimDesign& design, const StateBuffer& state,
                                         const ir::HvlMethodCallIrStmt& node,
                                         std::vector<Logic4>& locals, uint64_t now,
                                         uint32_t rec_depth) {
  const EvalVal recv = EvalExpr(design, state, *node.receiver, locals, now, rec_depth + 1);
  const ir::HvlKind rkind = InferReceiverHvlKind(design, *node.receiver);
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  if (rkind == ir::HvlKind::kCovergroup) {
    const auto* cg_slot = hvl_heap.GetCovergroup(h);
    if (cg_slot != nullptr && owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
      if (node.method == "sample") {
        SampleCovergroupInstance(design, state, h, node.args, locals, now, rec_depth + 1);
      } else if (node.method == "start") {
        owner_kernel_->coverage_->Start(cg_slot->collector_handle);
      } else if (node.method == "stop") {
        owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kQueue) {
    auto* q = hvl_heap.GetQueue(h);
    if (q == nullptr) {
      return;
    }
    if (node.method == "push_back" && !node.args.empty()) {
      const EvalVal v = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
      HvlValue hv = v.is_string ? HvlValue::FromString(v.str) : HvlValue::FromLogic(v.logic);
      if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
        q->elems.push_back(std::move(hv));
      }
    } else if (node.method == "push_front" && !node.args.empty()) {
      const EvalVal v = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
      HvlValue hv = v.is_string ? HvlValue::FromString(v.str) : HvlValue::FromLogic(v.logic);
      if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
        q->elems.push_front(std::move(hv));
      }
    } else if (node.method == "pop_back" && !q->elems.empty()) {
      hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(q->elems.back()));
      q->elems.pop_back();
    } else if (node.method == "pop_front" && !q->elems.empty()) {
      hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(q->elems.front()));
      q->elems.pop_front();
    } else if (node.method == "delete") {
      if (node.args.empty()) {
        for (const HvlValue& e : q->elems) {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(e));
        }
        q->elems.clear();
      } else {
        const auto idx =
            static_cast<size_t>(EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                                    .logic.ToU64()
                                    .value_or(0));
        if (idx < q->elems.size()) {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(q->elems[idx]));
          q->elems.erase(q->elems.begin() + static_cast<std::ptrdiff_t>(idx));
        }
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kDynArray) {
    if (node.method == "delete") {
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        for (const HvlValue& e : da->elems) {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(e));
        }
        da->elems.clear();
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kAssocArray) {
    if (node.method == "delete") {
      if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
        if (node.args.empty()) {
          aa->int_map.clear();
          aa->str_map.clear();
        } else {
          const EvalVal kv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
          if (aa->key_is_string) {
            aa->str_map.erase(kv.str);
          } else {
            const auto key =
                static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
            aa->int_map.erase(key);
          }
        }
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kMailbox) {
    if ((node.method == "try_put" || node.method == "put") && !node.args.empty()) {
      if (auto* mb = hvl_heap.GetMailbox(h);
          mb != nullptr && (mb->bound == 0u || mb->queue.size() < mb->bound)) {
        const EvalVal item = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        HvlValue hv =
            item.is_string ? HvlValue::FromString(item.str) : HvlValue::FromLogic(item.logic);
        if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
          mb->queue.push_back(std::move(hv));
          if (!mb->get_waiters.empty()) {
            const ProcessId w = mb->get_waiters.front();
            mb->get_waiters.pop_front();
            EnqueueActive(w);
          }
        }
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kSemaphore) {
    if (node.method == "put") {
      if (auto* sem = hvl_heap.GetSemaphore(h); sem != nullptr) {
        int64_t n = 1;
        if (!node.args.empty()) {
          n = static_cast<int64_t>(
              EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                  .logic.Resize(64, true)
                  .ToU64()
                  .value_or(1));
        }
        sem->keys += n;
        while (!sem->waiters.empty() && sem->keys >= sem->waiters.front().requested) {
          const ProcessId w = sem->waiters.front().proc;
          sem->waiters.pop_front();
          EnqueueActive(w);
        }
      }
    }
    return;
  }

  // Synchronous OOP class void-method dispatch (`ap.write(tx)`, `child.build_phase(phase)`, etc.)!
  if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
    const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
    if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
      ir::FuncCallIrExpr call;
      call.subprogram_id = mit->second;
      for (const ir::IrExprPtr& a : node.args) {
        const EvalVal av = EvalExpr(design, state, *a, locals, now, rec_depth + 1);
        call.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = av.is_string ? ir::IrExprVariant(ir::StringConstExpr{.value = av.str})
                                 : ir::IrExprVariant(ir::ConstExpr{.value = av.logic}),
            .loc = a->loc,
        }));
      }
      const ObjectId saved = current_this_;
      std::vector<Logic4>* saved_caller_locs = caller_locals_for_calls_;
      current_this_ = ObjectId(h);
      caller_locals_for_calls_ = &locals;
      (void)EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1,
                                   &node.arg_lvals);
      caller_locals_for_calls_ = saved_caller_locs;
      current_this_ = saved;
    }
  }
}

}  // namespace svpp::sim
