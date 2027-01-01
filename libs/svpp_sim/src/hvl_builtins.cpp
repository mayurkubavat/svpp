// =============================================================================
// libs/svpp_sim/src/hvl_builtins.cpp — String, Queue & Assoc-Array Builtins
// =============================================================================
// Implements IEEE 1800-2023 built-in methods for:
//   - `string` (§6.16): len, substr, itoa, atoi, atohex, tolower, toupper,
//     compare, icompare, getc, putc
//   - Queues `T q[$]` (§7.10): size, push_back, push_front, pop_back,
//     pop_front, insert, delete
//   - Associative arrays `T aa[K]` (§7.9): exists, first, next, last, prev,
//     num, size, delete
// =============================================================================

/// @file hvl_builtins.cpp
/// @brief IEEE 1800-2023 built-in methods for strings (§6.16), queues (§7.10), and associative
/// arrays (§7.9).

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <iterator>
#include <string>
#include <string_view>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

std::string StripUnderscores(std::string_view sv) {
  std::string clean;
  clean.reserve(sv.size());
  for (char c : sv) {
    if (c != '_') {
      clean.push_back(c);
    }
  }
  return clean;
}

int32_t CompareStringsCaseInsensitive(std::string_view a, std::string_view b) noexcept {
  const size_t n = std::min(a.size(), b.size());
  for (size_t i = 0; i < n; ++i) {
    const int ca = std::tolower(static_cast<unsigned char>(a[i]));
    const int cb = std::tolower(static_cast<unsigned char>(b[i]));
    if (ca != cb) {
      return (ca < cb) ? -1 : 1;
    }
  }
  if (a.size() == b.size()) {
    return 0;
  }
  return (a.size() < b.size()) ? -1 : 1;
}

int64_t EvalAsSignedI64(const Logic4& bits) noexcept {
  return static_cast<int64_t>(bits.Resize(64, bits.IsSigned()).ToU64().value_or(0));
}

}  // namespace

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::EvalStringBuiltinMethod(
    const ir::SimDesign& design, const StateBuffer& state, const EvalVal& recv,
    const ir::HvlMethodCallIrExpr& mc, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth) {
  const auto scalar = [](Logic4 v) {
    return EvalVal{.logic = std::move(v), .runtime_hvl_kind = ir::HvlKind::kNone};
  };
  const auto str_ev = [](std::string s) {
    return EvalVal{.is_string = true,
                   .logic = Logic4::Zero(1),
                   .str = std::move(s),
                   .runtime_hvl_kind = ir::HvlKind::kString};
  };
  if (mc.method == "len" || mc.method == "__foreach_size") {
    return scalar(Logic4::FromU64(32, recv.str.size(), true));
  }
  if (mc.method == "toupper") {
    std::string s = recv.str;
    for (char& c : s) {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return str_ev(std::move(s));
  }
  if (mc.method == "tolower") {
    std::string s = recv.str;
    for (char& c : s) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return str_ev(std::move(s));
  }
  if (mc.method == "substr" && mc.args.size() >= 2u) {
    const int64_t i =
        EvalAsSignedI64(EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1).logic);
    const int64_t j =
        EvalAsSignedI64(EvalExpr(design, state, *mc.args[1], locals, now, rec_depth + 1).logic);
    const auto len = static_cast<int64_t>(recv.str.size());
    if (i >= 0 && j >= i && j < len) {
      return str_ev(recv.str.substr(static_cast<size_t>(i), static_cast<size_t>(j - i + 1)));
    }
    return str_ev({});
  }
  if (mc.method == "atoi" || mc.method == "atohex" || mc.method == "atobin" ||
      mc.method == "atooct") {
    const std::string clean = StripUnderscores(recv.str);
    if (mc.method == "atoi") {
      return scalar(Logic4::FromI64(32, std::strtoll(clean.c_str(), nullptr, 10), true));
    }
    const int base = (mc.method == "atohex") ? 16 : ((mc.method == "atobin") ? 2 : 8);
    return scalar(Logic4::FromU64(32, std::strtoull(clean.c_str(), nullptr, base), true));
  }
  if (mc.method == "atoreal") {
    const std::string clean = StripUnderscores(recv.str);
    const double dv = std::strtod(clean.c_str(), nullptr);
    return EvalVal{.is_real = true,
                   .real_val = dv,
                   .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false),
                   .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  if (mc.method == "compare" && !mc.args.empty()) {
    const EvalVal rhs = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
    const int cmp = recv.str.compare(rhs.str);
    const int64_t res = (cmp < 0) ? -1 : ((cmp > 0) ? 1 : 0);
    return scalar(Logic4::FromI64(32, res, true));
  }
  if (mc.method == "icompare" && !mc.args.empty()) {
    const EvalVal rhs = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
    const int32_t cmp = CompareStringsCaseInsensitive(recv.str, rhs.str);
    return scalar(Logic4::FromI64(32, cmp, true));
  }
  if (mc.method == "getc" && !mc.args.empty()) {
    const int64_t idx =
        EvalAsSignedI64(EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1).logic);
    uint64_t ch = 0u;
    if (idx >= 0 && static_cast<size_t>(idx) < recv.str.size()) {
      ch = static_cast<unsigned char>(recv.str[static_cast<size_t>(idx)]);
    }
    return scalar(Logic4::FromU64(8, ch, false));
  }
  return std::nullopt;
}

bool Kernel::Impl::ExecStringBuiltinStmt(const ir::SimDesign& design, StateBuffer& state,
                                         const EvalVal& recv, const ir::HvlMethodCallIrStmt& node,
                                         std::vector<Logic4>& locals, uint64_t now, ProcessId pid,
                                         uint32_t rec_depth) {
  if (node.method == "itoa" && !node.args.empty()) {
    const EvalVal nv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
    const int64_t val = EvalAsSignedI64(nv.logic);
    const std::string formatted = std::to_string(val);
    if (node.receiver_lval.has_value()) {
      CommitBlockingLvalue(design, state, *node.receiver_lval, Logic4::Zero(64, false), locals, now,
                           pid, std::string_view(formatted));
    }
    return true;
  }
  if ((node.method == "hextoa" || node.method == "octtoa" || node.method == "bintoa") &&
      !node.args.empty()) {
    const EvalVal nv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
    const uint64_t val = nv.logic.ToU64().value_or(0);
    std::string formatted;
    if (node.method == "hextoa") {
      formatted = fmt::format("{:x}", val);
    } else if (node.method == "octtoa") {
      formatted = fmt::format("{:o}", val);
    } else {
      formatted = fmt::format("{:b}", val);
    }
    if (node.receiver_lval.has_value()) {
      CommitBlockingLvalue(design, state, *node.receiver_lval, Logic4::Zero(64, false), locals, now,
                           pid, std::string_view(formatted));
    }
    return true;
  }
  if (node.method == "realtoa" && !node.args.empty()) {
    const EvalVal nv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
    const double dv = nv.is_real ? nv.real_val : static_cast<double>(EvalAsSignedI64(nv.logic));
    const std::string formatted = fmt::format("{:g}", dv);
    if (node.receiver_lval.has_value()) {
      CommitBlockingLvalue(design, state, *node.receiver_lval, Logic4::Zero(64, false), locals, now,
                           pid, std::string_view(formatted));
    }
    return true;
  }
  if (node.method == "putc" && node.args.size() >= 2u) {
    const int64_t idx =
        EvalAsSignedI64(EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1).logic);
    const EvalVal cv = EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
    char ch = '\0';
    if (cv.is_string) {
      ch = cv.str.empty() ? '\0' : cv.str[0];
    } else {
      ch = static_cast<char>(cv.logic.ToU64().value_or(0) & 0xFFu);
    }
    // IEEE 1800-2023 §6.16.3: out-of-range index or NUL byte leaves string unchanged.
    if (idx >= 0 && static_cast<size_t>(idx) < recv.str.size() && ch != '\0') {
      std::string updated = recv.str;
      updated[static_cast<size_t>(idx)] = ch;
      if (node.receiver_lval.has_value()) {
        CommitBlockingLvalue(design, state, *node.receiver_lval, Logic4::Zero(64, false), locals,
                             now, pid, std::string_view(updated));
      }
    }
    return true;
  }
  return false;
}

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::EvalQueueBuiltinMethod(
    uint32_t handle, const ir::HvlMethodCallIrExpr& mc) {
  auto* q = hvl_heap.GetQueue(handle);
  const auto elem_hk =
      (q != nullptr && q->elem_string)
          ? std::optional<ir::HvlKind>(ir::HvlKind::kString)
          : ((q != nullptr && q->elem_kind != ir::HvlKind::kNone)
                 ? std::optional<ir::HvlKind>(q->elem_kind)
                 : ((q != nullptr && !q->elem_is_handle)
                        ? std::optional<ir::HvlKind>(ir::HvlKind::kNone)
                        : std::nullopt));
  if (q == nullptr) {
    return EvalVal{.logic = Logic4::Zero(32, true), .runtime_hvl_kind = ir::HvlKind::kNone};
  }
  if (mc.method == "pop_front" || mc.method == "pop_back") {
    if (q->Empty()) {
      return q->elem_string ? EvalVal{.is_string = true,
                                      .logic = Logic4::Zero(1),
                                      .runtime_hvl_kind = ir::HvlKind::kString}
                            : EvalVal{.logic = Logic4::Zero(q->elem_width, q->elem_signed),
                                      .runtime_hvl_kind = elem_hk};
    }
    const bool is_front = (mc.method == "pop_front");
    q->BeforeErase(is_front ? 0u : (q->Size() - 1u));
    HvlValue v = is_front ? q->PopFront() : q->PopBack();
    hvl_heap.ReleaseBytes(q->SingleElemBytes(v));
    return EvalVal{.is_string = v.is_string,
                   .logic = std::move(v.bits),
                   .str = std::move(v.str),
                   .runtime_hvl_kind = v.is_string ? ir::HvlKind::kString : elem_hk};
  }
  return std::nullopt;
}

Kernel::Impl::EvalVal Kernel::Impl::EvalQueueIndex(const ir::SimDesign& design,
                                                   const StateBuffer& state, uint32_t handle,
                                                   const ir::IrExpr& expr,
                                                   const std::vector<Logic4>& locals, uint64_t now,
                                                   uint32_t rec_depth, bool allow_preponed) {
  const QueueSlot* q = LookupPreponedQueue(state, handle, allow_preponed);
  const auto previous = queue_last_index;
  queue_last_index = q ? static_cast<int64_t>(q->Size()) - 1 : -1;
  auto result = EvalExpr(design, state, expr, locals, now, rec_depth);
  queue_last_index = previous;
  return result;
}

void Kernel::Impl::EnforceQueueBound(QueueSlot& q) {
  if (!q.max_bound || q.Size() <= q.max_bound) {
    return;
  }
  EmitStdout("Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
  q.BeforeErase(q.max_bound, q.Size() - q.max_bound);
  while (q.Size() > q.max_bound) {
    const HvlValue popped = q.PopBack();
    hvl_heap.ReleaseBytes(q.SingleElemBytes(popped));
  }
}

Status Kernel::Impl::ExecQueueBuiltinStmt(const ir::SimDesign& design, const StateBuffer& state,
                                          uint32_t handle, const ir::HvlMethodCallIrStmt& node,
                                          const std::vector<Logic4>& locals, uint64_t now,
                                          SourceLoc loc, uint32_t rec_depth) {
  auto* q = hvl_heap.GetQueue(handle);
  if (q == nullptr) {
    return OkStatus();
  }
  const bool insert = node.method == "insert";
  if ((insert && node.args.size() >= 2u) ||
      ((node.method == "push_back" || node.method == "push_front") && !node.args.empty())) {
    std::optional<uint64_t> index;
    if (insert) {
      const auto arg =
          EvalQueueIndex(design, state, handle, *node.args[0], locals, now, rec_depth + 1);
      index = arg.logic.ToU64();
    }
    const auto& actual = *node.args[insert ? 1u : 0u];
    const EvalVal v = EvalExpr(design, state, actual, locals, now, rec_depth + 1);
    // Evaluating an argument may have allocated another queue.
    q = hvl_heap.GetQueue(handle);
    if (insert && (!index || *index > q->Size())) {
      EmitStdout("Warning: invalid queue insertion index\n");
      return OkStatus();
    }
    const size_t pos = index.value_or(node.method == "push_front" ? 0u : q->Size());
    if (q->max_bound && pos >= q->max_bound) {
      EmitStdout(
          "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 §7.10.5)\n");
      return OkStatus();
    }
    const bool is_cont_elem =
        (q->elem_kind == ir::HvlKind::kQueue || q->elem_kind == ir::HvlKind::kDynArray ||
         q->elem_kind == ir::HvlKind::kAssocArray);
    HvlValue hv =
        v.is_string
            ? HvlValue::FromString(v.str)
            : (is_cont_elem
                   ? HvlValue::FromLogic(CloneContainerIfNeeded(
                         q->elem_kind, ResolveReceiverHvlKind(design, v, actual), v.logic,
                         q->elem_max_bound, std::nullopt, 0u,
                         q->elem_four_state ? std::optional<bool>(true) : std::nullopt))
                   : PrepareContainerElemWrite(q->elem_kind, q->elem_max_bound,
                                               q->elem_handle_offsets, q->elem_handle_kinds,
                                               ResolveReceiverHvlKind(design, v, actual), v.logic,
                                               q->elem_width, q->elem_signed, true));
    q = hvl_heap.GetQueue(handle);
    if (q == nullptr || !CheckHeapBudget(q->PushDeltaBytes(hv), loc)) {
      return std::unexpected(
          runtime_error.value_or(Error::Make(ErrorCode::kResourceLimit, "heap limit")));
    }
    q->BeforeInsert(pos);
    if (pos == q->Size()) {
      q->PushBack(std::move(hv));
    } else if (pos == 0u) {
      q->PushFront(std::move(hv));
    } else {
      q->Insert(pos, std::move(hv));
    }
    EnforceQueueBound(*q);
  } else if (node.method == "pop_back" && !q->Empty()) {
    q->BeforeErase(q->Size() - 1u);
    const HvlValue popped = q->PopBack();
    hvl_heap.ReleaseBytes(q->SingleElemBytes(popped));
  } else if (node.method == "pop_front" && !q->Empty()) {
    q->BeforeErase(0);
    const HvlValue popped = q->PopFront();
    hvl_heap.ReleaseBytes(q->SingleElemBytes(popped));
  } else if (node.method == "delete") {
    if (node.args.empty()) {
      q->BeforeErase(0, q->Size());
      hvl_heap.ReleaseBytes(q->ElemBytes());
      q->Clear();
    } else {
      const auto index =
          EvalQueueIndex(design, state, handle, *node.args[0], locals, now, rec_depth + 1);
      const int64_t idx = EvalAsSignedI64(index.logic);
      q = hvl_heap.GetQueue(handle);
      if (index.logic.IsKnown() && idx >= 0 && static_cast<size_t>(idx) < q->Size()) {
        const auto pos = static_cast<size_t>(idx);
        q->BeforeErase(pos);
        hvl_heap.ReleaseBytes(q->IsPacked() ? q->PackedStrideBytes()
                                            : HvlHeap::EstimateValueBytes(q->Get(pos)));
        q->Erase(pos);
      }
    }
  }
  return OkStatus();
}

bool Kernel::Impl::StepAssocArrayIter(const ir::SimDesign& design, StateBuffer& state,
                                      uint32_t handle, std::string_view method,
                                      const std::vector<ir::IrExprPtr>& args,
                                      const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
                                      std::vector<Logic4>& locals, uint64_t now, ProcessId pid,
                                      uint32_t rec_depth) {
  const auto* aa = hvl_heap.GetAssocArray(handle);
  if (aa == nullptr || args.empty() || arg_lvals.empty()) {
    return false;
  }
  const std::optional<ir::IrLvalue>& dst_opt = arg_lvals[0];
  if (!dst_opt.has_value()) {
    return false;
  }
  const ir::IrLvalue& dst = *dst_opt;

  if (aa->key_is_string) {
    if (aa->str_map.empty()) {
      return false;
    }
    auto it = aa->str_map.end();
    if (method == "first") {
      it = aa->str_map.begin();
    } else if (method == "last") {
      it = std::prev(aa->str_map.end());
    } else if (method == "next") {
      const EvalVal kv = EvalExpr(design, state, *args[0], locals, now, rec_depth + 1);
      it = aa->str_map.upper_bound(kv.str);
    } else if (method == "prev") {
      const EvalVal kv = EvalExpr(design, state, *args[0], locals, now, rec_depth + 1);
      auto lb = aa->str_map.lower_bound(kv.str);
      if (lb != aa->str_map.begin()) {
        it = std::prev(lb);
      }
    }
    if (it == aa->str_map.end()) {
      return false;
    }
    CommitBlockingLvalue(design, state, dst, Logic4::Zero(64, false), locals, now, pid,
                         std::string_view(it->first));
    return true;
  }

  int64_t cur_k = 0;
  if (method == "next" || method == "prev") {
    const EvalVal kv = EvalExpr(design, state, *args[0], locals, now, rec_depth + 1);
    cur_k = aa->NormalizeIntKey(kv.logic);
  }
  const auto stepped = aa->StepIntKey(method, cur_k);
  if (!stepped.has_value()) {
    return false;
  }
  CommitBlockingLvalue(design, state, dst, Logic4::FromI64(dst.width, *stepped, dst.is_signed),
                       locals, now, pid);
  return true;
}

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::EvalAssocArrayBuiltinMethod(
    const ir::SimDesign& design, const StateBuffer& state, uint32_t handle,
    const ir::HvlMethodCallIrExpr& mc, const std::vector<Logic4>& locals, uint64_t now,
    uint32_t rec_depth) {
  const auto scalar = [](uint64_t v) {
    return EvalVal{.logic = Logic4::FromU64(32, v, true), .runtime_hvl_kind = ir::HvlKind::kNone};
  };
  const auto* aa = LookupPreponedAssocArray(state, handle, !IsAutoLocalExpr(mc.receiver.get()));
  if (aa == nullptr) {
    return scalar(0u);
  }
  if (mc.method == "exists" && !mc.args.empty()) {
    const EvalVal kv = EvalExpr(design, state, *mc.args[0], locals, now, rec_depth + 1);
    bool found = false;
    if (aa->key_is_string) {
      found = aa->str_map.contains(kv.str);
    } else if (kv.logic.IsKnown()) {
      found = aa->int_map.contains(aa->NormalizeIntKey(kv.logic));
    }
    return scalar(found ? 1u : 0u);
  }
  if (mc.method == "first" || mc.method == "last" || mc.method == "next" || mc.method == "prev") {
    if (mut_state_for_calls_ == nullptr) {
      return scalar(0u);
    }
    std::vector<Logic4> fallback_locs = locals;
    std::vector<Logic4>& target_locs =
        (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
    const bool ok = StepAssocArrayIter(design, *mut_state_for_calls_, handle, mc.method, mc.args,
                                       mc.arg_lvals, target_locs, now, current_proc_, rec_depth);
    return scalar(ok ? 1u : 0u);
  }
  return std::nullopt;
}

void Kernel::Impl::ExecAssocArrayBuiltinStmt(const ir::SimDesign& design, StateBuffer& state,
                                             uint32_t handle, const ir::HvlMethodCallIrStmt& node,
                                             std::vector<Logic4>& locals, uint64_t now,
                                             ProcessId pid, uint32_t rec_depth) {
  if (node.method == "first" || node.method == "last" || node.method == "next" ||
      node.method == "prev") {
    (void)StepAssocArrayIter(design, state, handle, node.method, node.args, node.arg_lvals, locals,
                             now, pid, rec_depth);
    return;
  }
  if (node.method == "delete") {
    auto* aa = hvl_heap.GetAssocArray(handle);
    if (aa == nullptr) {
      return;
    }
    if (node.args.empty()) {
      for (const auto& [k, v] : aa->str_map) {
        hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(v) + k.size() + 64u);
      }
      for (const auto& [k, v] : aa->int_map) {
        (void)k;
        hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(v) + 64u);
      }
      aa->int_map.clear();
      aa->str_map.clear();
    } else {
      const EvalVal kv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
      if (aa->key_is_string) {
        if (const auto it = aa->str_map.find(kv.str); it != aa->str_map.end()) {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(it->second) + it->first.size() + 64u);
          aa->str_map.erase(it);
        }
      } else if (kv.logic.IsKnown()) {
        const int64_t key = aa->NormalizeIntKey(kv.logic);
        if (const auto it = aa->int_map.find(key); it != aa->int_map.end()) {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(it->second) + 64u);
          aa->int_map.erase(it);
        }
      }
    }
  }
}

bool Kernel::Impl::InitObjectFields(const ir::SimDesign& design, const StateBuffer& state,
                                    ObjectId oid, const ir::SimClassDef& cdef,
                                    const std::vector<Logic4>& locals, uint64_t now,
                                    uint32_t rec_depth) {
  const auto alloc_dim = [&](auto&& self, const ir::ClassFieldMeta& fm,
                             const ir::ClassFieldDim& dim, size_t dim_idx,
                             size_t ndims) -> uint32_t {
    const bool is_leaf = (dim_idx + 1u == ndims);
    const uint32_t ew = is_leaf ? fm.elem_width : 64u;
    const bool esg = is_leaf ? fm.elem_signed : false;
    const bool estr = is_leaf && fm.hvl_elem_is_string;
    const bool ehandle = !is_leaf || fm.class_id.IsValid() || fm.hvl_elem_is_handle ||
                         (ndims == 1u && detail::IsGcTracedHvlKind(fm.hvl_elem_kind));
    const uint32_t nqcap = (!is_leaf && fm.unpacked_dims[dim_idx + 1u].kind == ir::HvlKind::kQueue)
                               ? fm.unpacked_dims[dim_idx + 1u].queue_capacity
                               : (is_leaf ? fm.elem_queue_capacity : 0u);
    const ir::HvlKind ekind = !is_leaf ? fm.unpacked_dims[dim_idx + 1u].kind
                                       : ((ndims == 1u || fm.hvl_elem_kind == ir::HvlKind::kProcess)
                                              ? fm.hvl_elem_kind
                                              : ir::HvlKind::kNone);
    static const std::vector<uint32_t> kNoOffs;
    static const std::vector<ir::HvlKind> kNoKinds;
    const auto& offs = is_leaf ? fm.embedded_handle_offsets : kNoOffs;
    const auto& kinds = is_leaf ? fm.embedded_handle_kinds : kNoKinds;
    if (dim.kind == ir::HvlKind::kDynArray) {
      const uint32_t dh = hvl_heap.AllocDynArray(
          ew, esg, estr, dim.fixed_size, (is_leaf && !ehandle) ? fm.four_state : false,
          dim.fixed_lo, dim.fixed_descending, ehandle, offs, nqcap, ekind, kinds);
      if (dh == 0u) {
        ReportHeapLimitIfExceeded();
        return 0u;
      }
      if (is_leaf && dim.fixed_size > 0u && fm.hvl_elem_kind == ir::HvlKind::kEvent)
        detail::InitFixedEventDynArray(hvl_heap, dh);
      if (!is_leaf && dim.fixed_size > 0u) {
        for (uint32_t k = 0u; k < dim.fixed_size; ++k) {
          const uint32_t ch = self(self, fm, fm.unpacked_dims[dim_idx + 1u], dim_idx + 1u, ndims);
          if (ch == 0u) {
            return 0u;
          }
          if (auto* da = hvl_heap.GetDynArray(dh); da != nullptr && k < da->Size()) {
            da->Set(k, HvlValue::FromHandle(ch));
          }
        }
      }
      return dh;
    }
    uint32_t h = 0u;
    if (dim.kind == ir::HvlKind::kQueue) {
      h = hvl_heap.AllocQueue(ew, esg, estr, dim.queue_capacity, ehandle, offs, nqcap, ekind, kinds,
                              (is_leaf && !ehandle) ? fm.four_state : false);
    } else {
      uint32_t aa_ew = ew;
      bool aa_esg = esg;
      bool aa_estr = estr;
      bool aa_e4s = is_leaf && !ehandle && fm.four_state;
      uint32_t fsz = 0u;
      int64_t flo = 0;
      bool fdesc = false;
      bool efh = false;
      const auto* aa_offs = &offs;
      const auto* aa_kinds = &kinds;
      if (!is_leaf && (dim_idx + 1u) < fm.unpacked_dims.size() &&
          fm.unpacked_dims[dim_idx + 1u].kind == ir::HvlKind::kDynArray &&
          fm.unpacked_dims[dim_idx + 1u].fixed_size > 0u) {
        const auto& ndim = fm.unpacked_dims[dim_idx + 1u];
        const bool next_leaf = (dim_idx + 2u == ndims);
        fsz = ndim.fixed_size;
        flo = ndim.fixed_lo;
        fdesc = ndim.fixed_descending;
        aa_ew = next_leaf ? fm.elem_width : 64u;
        aa_esg = next_leaf && fm.elem_signed;
        aa_estr = next_leaf && fm.hvl_elem_is_string;
        efh = !next_leaf || fm.class_id.IsValid() || fm.hvl_elem_is_handle;
        aa_e4s = next_leaf && !efh && fm.four_state;
        if (next_leaf) {
          aa_offs = &fm.embedded_handle_offsets;
          aa_kinds = &fm.embedded_handle_kinds;
        }
      }
      h = hvl_heap.AllocAssocArray(aa_ew, aa_esg, dim.key_is_string, ehandle,
                                   dim.key_class_id.IsValid(), *aa_offs, aa_estr, nqcap, ekind,
                                   *aa_kinds, dim.key_width, dim.key_signed, aa_e4s, std::nullopt,
                                   fsz, flo, fdesc, efh);
    }
    if (h == 0u) {
      ReportHeapLimitIfExceeded();
    }
    return h;
  };
  for (size_t i = 0; i < cdef.fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (!fm.unpacked_dims.empty() || fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
        fm.hvl_kind == ir::HvlKind::kAssocArray) {
      const ir::ClassFieldDim fallback{.kind = fm.is_array ? ir::HvlKind::kDynArray : fm.hvl_kind,
                                       .fixed_size = fm.fixed_array_size,
                                       .fixed_lo = fm.fixed_array_lo,
                                       .fixed_descending = fm.fixed_array_descending,
                                       .queue_capacity = fm.queue_capacity,
                                       .key_is_string = fm.hvl_key_is_string,
                                       .key_width = fm.hvl_key_width,
                                       .key_signed = fm.hvl_key_signed,
                                       .key_class_id = fm.hvl_key_class_id,
                                       .key_enum_id = fm.hvl_key_enum_id};
      const size_t nd = fm.unpacked_dims.empty() ? 1u : fm.unpacked_dims.size();
      const uint32_t h = alloc_dim(
          alloc_dim, fm, fm.unpacked_dims.empty() ? fallback : fm.unpacked_dims[0], 0u, nd);
      if (h == 0u) {
        return false;
      }
      if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
        obj->fields[i] = HvlValue::FromHandle(h);
      }
    } else if (fm.hvl_kind == ir::HvlKind::kEvent) {
      const uint32_t eh = hvl_heap.AllocEvent();
      if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
        obj->fields[i] = HvlValue::FromHandle(eh);
      }
    } else if (fm.hvl_kind == ir::HvlKind::kSemaphore && fm.init_new) {
      const auto keys = static_cast<int64_t>(fm.init_val.Resize(64, true).ToU64().value_or(0));
      const uint32_t sh = hvl_heap.AllocSemaphore(keys);
      if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
        obj->fields[i] = HvlValue::FromHandle(sh);
      }
    } else if (fm.hvl_kind == ir::HvlKind::kMailbox && fm.init_new) {
      const auto bound = static_cast<uint32_t>(fm.init_val.ToU64().value_or(0));
      const uint32_t mh = hvl_heap.AllocMailbox(bound);
      if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
        obj->fields[i] = HvlValue::FromHandle(mh);
      }
    } else if (fm.hvl_kind == ir::HvlKind::kClassObject && fm.init_new &&
               !cdef.constructor_id.has_value() && fm.class_id.IsValid() && rec_depth < 64u) {
      ir::HvlNewIrExpr sub_ne{.kind = ir::HvlKind::kClassObject, .class_id = fm.class_id};
      const EvalVal sub_v = EvalHvlNew(design, state, sub_ne, locals, now, rec_depth + 1u);
      if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
        obj->fields[i] = HvlValue::FromLogic(sub_v.logic);
      }
    } else if (fm.hvl_kind == ir::HvlKind::kString) {
      if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
        obj->fields[i] = HvlValue::FromString(fm.init_str);
      }
    } else if (auto* obj = hvl_heap.GetObject(oid); obj != nullptr) {
      obj->fields[i] = HvlValue::FromLogic(fm.init_val);
    }
  }
  return true;
}

void Kernel::Impl::ReportNullHandleDeref(std::string_view op, std::string_view member,
                                         SourceLoc loc) {
  if (!runtime_error.has_value()) {
    runtime_error = Error::Make(
        ErrorCode::kRuntime,
        fmt::format("null class handle dereference {} '{}' (IEEE 1800-2023 §8.4)", op, member),
        loc);
  }
}

Kernel::Impl::EvalVal Kernel::Impl::EvalShallowCopyObject(const ir::SimDesign& design,
                                                          const StateBuffer& state,
                                                          const ir::HvlNewIrExpr& ne,
                                                          const std::vector<Logic4>& locals,
                                                          uint64_t now, uint32_t rec_depth) {
  if (ne.args.empty() || ne.args[0] == nullptr) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
  }
  const EvalVal src_v = EvalExpr(design, state, *ne.args[0], locals, now, rec_depth + 1);
  const auto src_h = static_cast<uint32_t>(src_v.logic.ToU64().value_or(0));
  const auto* src_obj = hvl_heap.GetObject(ObjectId(src_h));
  if (src_h == 0u || src_obj == nullptr || src_obj->class_id.Index() >= design.classes.size()) {
    if (!runtime_error.has_value()) {
      runtime_error = Error::Make(
          ErrorCode::kRuntime,
          "cannot shallow-copy null class object handle (IEEE 1800-2023 §8.12)", ne.args[0]->loc);
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
  }
  const ClassId src_cid = src_obj->class_id;
  std::vector<HvlValue> copied_fields = src_obj->fields;
  const ir::SimClassDef& cdef = design.classes[src_cid.Index()];
  const ObjectId dst_oid = hvl_heap.AllocObject(src_cid, copied_fields.size());
  if (!dst_oid.IsValid()) {
    ReportHeapLimitIfExceeded();
    return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
  }
  RecordClassAlloc(src_cid);
  SeedNewObjectRng(dst_oid);
  for (size_t i = 0; i < copied_fields.size() && i < cdef.fields.size(); ++i) {
    const ir::ClassFieldMeta& fm = cdef.fields[i];
    if (fm.is_array || fm.hvl_kind == ir::HvlKind::kDynArray ||
        fm.hvl_kind == ir::HvlKind::kQueue || fm.hvl_kind == ir::HvlKind::kAssocArray) {
      const ir::HvlKind hk =
          (fm.hvl_kind != ir::HvlKind::kNone) ? fm.hvl_kind : ir::HvlKind::kDynArray;
      const Logic4 cloned =
          CloneContainerIfNeeded(hk, hk, copied_fields[i].bits, fm.queue_capacity,
                                 detail::FixedArrayBoundsOf(fm), 0u, fm.four_state,
                                 fm.unpacked_dims);
      copied_fields[i] = HvlValue::FromLogic(cloned);
    } else if (fm.hvl_kind == ir::HvlKind::kNone && !fm.embedded_handle_kinds.empty()) {
      copied_fields[i] = HvlValue::FromLogic(CloneEmbeddedStructContainers(
          copied_fields[i].bits, fm.embedded_handle_offsets, fm.embedded_handle_kinds));
    }
  }
  if (auto* dst_obj = hvl_heap.GetObject(dst_oid); dst_obj != nullptr) {
    dst_obj->fields = std::move(copied_fields);
  }
  return EvalVal{.is_string = false,
                 .logic = Logic4::FromU64(64, dst_oid.raw, false),
                 .runtime_hvl_kind = ir::HvlKind::kClassObject};
}

std::optional<Logic4> Kernel::Impl::EvalContainerEquality(const StateBuffer& state,
                                                          ir::IrBinaryOp op, ir::HvlKind lk,
                                                          ir::HvlKind rk, uint32_t lh, uint32_t rh,
                                                          uint32_t depth) {
  if (depth >= 32u) return std::nullopt;
  const bool is_case = (op == ir::IrBinaryOp::kCaseEq || op == ir::IrBinaryOp::kCaseNeq);
  const bool is_neg = (op == ir::IrBinaryOp::kNeq || op == ir::IrBinaryOp::kCaseNeq);
  const auto is_cont = [](ir::HvlKind k) noexcept {
    return k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray || k == ir::HvlKind::kAssocArray;
  };
  auto elem_eq = [&](const HvlValue& a, const HvlValue& b, ir::HvlKind lek,
                     ir::HvlKind rek) -> Logic4 {
    if (is_cont(lek) && is_cont(rek)) {
      const ir::IrBinaryOp sub_op = is_case ? ir::IrBinaryOp::kCaseEq : ir::IrBinaryOp::kEq;
      if (auto sub = EvalContainerEquality(state, sub_op, lek, rek, a.AsHandle(), b.AsHandle(),
                                           depth + 1u);
          sub.has_value())
        return *sub;
    }
    if (a.is_string || b.is_string) return Bool1(a.str == b.str);
    if (is_case) return EvalCaseEq(a.bits, b.bits, false);
    const uint32_t w = std::max(a.bits.Width(), b.bits.Width());
    const bool sg = a.bits.IsSigned() && b.bits.IsSigned();
    return EvalBinary(ir::IrBinaryOp::kEq, a.bits.Resize(w, sg), b.bits.Resize(w, sg));
  };

  const bool l_seq = (lk == ir::HvlKind::kQueue || lk == ir::HvlKind::kDynArray);
  const bool r_seq = (rk == ir::HvlKind::kQueue || rk == ir::HvlKind::kDynArray);
  if (l_seq && r_seq) {
    auto seq_meta = [&](ir::HvlKind k, uint32_t h) -> std::pair<size_t, ir::HvlKind> {
      if (k == ir::HvlKind::kQueue) {
        const auto* q = LookupPreponedQueue(state, h);
        return q ? std::pair{q->Size(), q->elem_kind} : std::pair{size_t{0}, ir::HvlKind::kNone};
      }
      const auto* d = LookupPreponedDynArray(state, h);
      return d ? std::pair{d->Size(), d->elem_kind} : std::pair{size_t{0}, ir::HvlKind::kNone};
    };
    auto seq_at = [&](ir::HvlKind k, uint32_t h, size_t idx) -> HvlValue {
      return (k == ir::HvlKind::kQueue) ? LookupPreponedQueue(state, h)->Get(idx)
                                        : LookupPreponedDynArray(state, h)->Get(idx);
    };
    const auto [ln, lek] = seq_meta(lk, lh);
    const auto [rn, rek] = seq_meta(rk, rh);
    if (ln != rn) return Bool1(is_neg);
    bool saw_unknown = false;
    for (size_t i = 0; i < ln; ++i) {
      const Logic4 eq = elem_eq(seq_at(lk, lh, i), seq_at(rk, rh, i), lek, rek);
      if (!eq.IsKnown()) saw_unknown = true;
      else if (!eq.IsTrue()) return Bool1(is_neg);
    }
    return saw_unknown ? Logic4::AllX(1) : Bool1(!is_neg);
  }
  if (lk == ir::HvlKind::kAssocArray && rk == ir::HvlKind::kAssocArray) {
    const auto* la = LookupPreponedAssocArray(state, lh);
    const auto* ra = LookupPreponedAssocArray(state, rh);
    const size_t ln = la ? (la->key_is_string ? la->str_map.size() : la->int_map.size()) : 0u;
    const size_t rn = ra ? (ra->key_is_string ? ra->str_map.size() : ra->int_map.size()) : 0u;
    if (ln != rn) return Bool1(is_neg);
    if (ln == 0u) return Bool1(!is_neg);
    const ir::HvlKind lek = (la->elem_fixed_size > 0u) ? ir::HvlKind::kDynArray : la->elem_kind;
    const ir::HvlKind rek = (ra->elem_fixed_size > 0u) ? ir::HvlKind::kDynArray : ra->elem_kind;
    auto cmp_map = [&](const auto& lm, const auto& rm) -> Logic4 {
      bool saw_unknown = false;
      for (const auto& [k, v] : lm) {
        const auto it = rm.find(k);
        if (it == rm.end()) return Bool1(is_neg);
        const Logic4 eq = elem_eq(v, it->second, lek, rek);
        if (!eq.IsKnown()) saw_unknown = true;
        else if (!eq.IsTrue()) return Bool1(is_neg);
      }
      return saw_unknown ? Logic4::AllX(1) : Bool1(!is_neg);
    };
    return la->key_is_string ? cmp_map(la->str_map, ra->str_map)
                             : cmp_map(la->int_map, ra->int_map);
  }
  return std::nullopt;
}

}  // namespace svpp::sim
