/// @file uvm_runtime.cpp
/// @brief Native SystemVerilog UVM 1.2 DPI-C bridge helpers (plusargs, regex matching, command-line
/// queries).

#include "svpp/sim/uvm_runtime.hpp"

#ifndef _WIN32
#include <regex.h>
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"
#ifdef _WIN32
#include "win_regex_internal.hpp"
#endif

namespace svpp::sim {

namespace {

std::string_view TrimHdlSpaces(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1u);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
    sv.remove_suffix(1u);
  }
  return sv;
}

std::string NormalizeUvmHdlPath(std::string_view raw) {
  raw = TrimHdlSpaces(raw);
  while (!raw.empty() && (raw.front() == '.' || raw.front() == '/')) {
    raw.remove_prefix(1u);
  }
  std::string out(raw);
  for (char& ch : out) {
    if (ch == '/') {
      ch = '.';
    }
  }
  return out;
}

bool ParseHdlInt32(std::string_view sv, int32_t& out) noexcept {
  sv = TrimHdlSpaces(sv);
  if (sv.empty()) {
    return false;
  }
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
  return ec == std::errc{} && ptr == sv.data() + sv.size();
}

enum class PartSelectKind : uint8_t { kNone, kRange, kPlus, kMinus };

struct ParsedPart {
  PartSelectKind kind = PartSelectKind::kNone;
  int32_t lhs = 0;
  int32_t rhs = 0;
};

std::optional<uint64_t> DimElemOffset(int32_t msb, int32_t lsb, int64_t user_idx) noexcept {
  const int64_t lo = std::min(msb, lsb);
  const int64_t hi = std::max(msb, lsb);
  if (user_idx < lo || user_idx > hi) {
    return std::nullopt;
  }
  const int64_t lsb64 = lsb;
  return static_cast<uint64_t>((msb >= lsb) ? (user_idx - lsb64) : (lsb64 - user_idx));
}

std::optional<std::pair<uint64_t, uint64_t>> ResolveDimPart(int32_t msb, int32_t lsb,
                                                            const ParsedPart& part) noexcept {
  const int64_t end_a = part.lhs;
  int64_t end_b = part.rhs;
  if (part.kind == PartSelectKind::kPlus || part.kind == PartSelectKind::kMinus) {
    if (part.rhs <= 0) {
      return std::nullopt;
    }
    const int64_t delta = static_cast<int64_t>(part.rhs) - 1;
    end_b = (part.kind == PartSelectKind::kPlus) ? (end_a + delta) : (end_a - delta);
  }
  const auto off_a = DimElemOffset(msb, lsb, end_a);
  const auto off_b = DimElemOffset(msb, lsb, end_b);
  if (!off_a.has_value() || !off_b.has_value() ||
      (part.kind == PartSelectKind::kRange && *off_a < *off_b)) {
    return std::nullopt;
  }
  const auto [lo, hi] = std::minmax(*off_a, *off_b);
  return std::pair<uint64_t, uint64_t>{lo, (hi - lo) + 1u};
}

struct KernelHdlTarget {
  SignalId sig = SignalId::Invalid();
  ArrayId arr = ArrayId::Invalid();
  uint32_t linear_idx = 0;
  bool is_slice = false;
  uint32_t slice_lsb = 0;
  uint32_t slice_width = 0;
  bool from_collapsed_input_alias = false;
};

bool IsCollapsedInputAliasPath(const ir::SimDesign& design, std::string_view path) noexcept {
  const auto aidx = design.FindSignalAlias(path);
  return aidx.has_value() && *aidx < design.signal_aliases.size() &&
         design.signal_aliases[*aidx].is_input_port;
}

Logic4 ExtractHdlSlice(const Logic4& sv, const KernelHdlTarget& tgt, uint32_t out_w) {
  const uint32_t dst_w = std::max<uint32_t>(1u, out_w);
  if (!tgt.is_slice) {
    return sv.Resize(dst_w, false);
  }
  Logic4 sl = Logic4::Zero(std::max<uint32_t>(1u, tgt.slice_width), false);
  for (uint32_t b = 0u; b < tgt.slice_width && (tgt.slice_lsb + b) < sv.Width(); ++b) {
    sl.SetBit(b, sv.Bit(tgt.slice_lsb + b));
  }
  return sl.Resize(dst_w, false);
}

std::optional<KernelHdlTarget> ResolvePackedSignalSlice(const ir::SimDesign& design, SignalId sid,
                                                        const std::vector<int32_t>& indices,
                                                        const ParsedPart& part,
                                                        bool from_collapsed_in) {
  const ir::SimSignal& sig = design.signals[sid.Index()];
  const bool has_part = (part.kind != PartSelectKind::kNone);
  const size_t total_sel = indices.size() + (has_part ? 1u : 0u);
  if (sig.width == 0u || total_sel == 0u) {
    return std::nullopt;
  }

  std::vector<std::pair<int32_t, int32_t>> dims;
  std::vector<uint64_t> strides;
  if (const auto pdit = design.signal_packed_dims.find(sid.raw);
      pdit != design.signal_packed_dims.end() && pdit->second.size() >= 2u) {
    dims = pdit->second;
    strides.resize(dims.size(), 1u);
    uint64_t rem_w = sig.width;
    for (size_t d = 0u; d < dims.size(); ++d) {
      const int64_t msb = dims[d].first;
      const int64_t lsb = dims[d].second;
      const uint64_t span = static_cast<uint64_t>(msb >= lsb ? (msb - lsb) : (lsb - msb)) + 1u;
      if (span == 0u || rem_w < span || (rem_w % span) != 0u) {
        return std::nullopt;
      }
      rem_w /= span;
      strides[d] = rem_w;
    }
    if (rem_w > 1u && rem_w <= static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) + 1u) {
      dims.emplace_back(static_cast<int32_t>(rem_w - 1u), 0);
      strides.push_back(1u);
    }
  } else {
    dims.emplace_back(sig.msb, sig.lsb);
    strides.push_back(1u);
  }
  if (total_sel > dims.size()) {
    return std::nullopt;
  }

  uint64_t bit_lsb = 0u;
  for (size_t d = 0u; d < indices.size(); ++d) {
    const auto off = DimElemOffset(dims[d].first, dims[d].second, indices[d]);
    if (!off.has_value() || *off > (sig.width - bit_lsb) / strides[d]) {
      return std::nullopt;
    }
    bit_lsb += (*off) * strides[d];
  }

  uint64_t slice_w = 0u;
  if (has_part) {
    const size_t pd = indices.size();
    const auto pr = ResolveDimPart(dims[pd].first, dims[pd].second, part);
    if (!pr.has_value() || pr->first > (sig.width - bit_lsb) / strides[pd]) {
      return std::nullopt;
    }
    bit_lsb += pr->first * strides[pd];
    if (pr->second == 0u || pr->second > (sig.width - bit_lsb) / strides[pd]) {
      return std::nullopt;
    }
    slice_w = pr->second * strides[pd];
  } else {
    slice_w = strides[indices.size() - 1u];
  }
  if (slice_w == 0u || bit_lsb >= sig.width || slice_w > (sig.width - bit_lsb)) {
    return std::nullopt;
  }
  return KernelHdlTarget{.sig = sid,
                         .is_slice = true,
                         .slice_lsb = static_cast<uint32_t>(bit_lsb),
                         .slice_width = static_cast<uint32_t>(slice_w),
                         .from_collapsed_input_alias = from_collapsed_in};
}

std::optional<KernelHdlTarget> ResolveKernelHdlTarget(const ir::SimDesign& design,
                                                      std::string_view raw_path) {
  const std::string norm = NormalizeUvmHdlPath(raw_path);
  if (norm.empty()) {
    return std::nullopt;
  }
  if (const auto sid = design.FindSignal(norm); sid.has_value()) {
    if (!design.IsSignalVpiAllowed(*sid)) {
      return std::nullopt;
    }
    return KernelHdlTarget{
        .sig = *sid,
        .from_collapsed_input_alias = IsCollapsedInputAliasPath(design, norm),
    };
  }

  std::string_view cur = norm;
  ParsedPart part;
  if (!cur.empty() && cur.back() == ']') {
    if (const size_t lb = cur.rfind('['); lb != std::string_view::npos) {
      const std::string_view inside = cur.substr(lb + 1u, cur.size() - lb - 2u);
      if (const size_t colon = inside.find(':'); colon != std::string_view::npos) {
        std::string_view lhs_sv = inside.substr(0u, colon);
        PartSelectKind kind = PartSelectKind::kRange;
        if (colon > 0u && (inside[colon - 1u] == '+' || inside[colon - 1u] == '-')) {
          kind = (inside[colon - 1u] == '+') ? PartSelectKind::kPlus : PartSelectKind::kMinus;
          lhs_sv.remove_suffix(1u);
        }
        int32_t lhs = 0;
        int32_t rhs = 0;
        if (ParseHdlInt32(lhs_sv, lhs) && ParseHdlInt32(inside.substr(colon + 1u), rhs)) {
          part = ParsedPart{.kind = kind, .lhs = lhs, .rhs = rhs};
          cur = cur.substr(0u, lb);
        }
      }
    }
  }

  std::vector<int32_t> rev_indices;
  while (!cur.empty() && cur.back() == ']') {
    const size_t lb = cur.rfind('[');
    int32_t idx = 0;
    if (lb == std::string_view::npos ||
        !ParseHdlInt32(cur.substr(lb + 1u, cur.size() - lb - 2u), idx)) {
      break;
    }
    rev_indices.push_back(idx);
    cur = cur.substr(0u, lb);
  }
  const std::vector<int32_t> indices(rev_indices.rbegin(), rev_indices.rend());

  // Try unpacked array match first when trailing indices exist.
  if (!indices.empty() && part.kind == PartSelectKind::kNone) {
    const auto aid_opt = design.FindArray(cur);
    if (aid_opt.has_value() && aid_opt->Index() < design.arrays.size()) {
      const ArrayId aid = *aid_opt;
      if (!design.IsArrayVpiAllowed(aid)) {
        return std::nullopt;
      }
      const ir::SimArray& arr = design.arrays[aid.Index()];
      if (indices.size() == arr.dims.size() && arr.total_elems > 0u) {
        uint64_t lin = 0u;
        bool ok = true;
        for (size_t d = 0u; d < arr.dims.size(); ++d) {
          const auto off = arr.NormalizeIndex(d, indices[d]);
          const uint64_t cnt = std::max<uint32_t>(1u, arr.dims[d].count);
          if (!off.has_value() || lin > arr.total_elems / cnt) {
            ok = false;
            break;
          }
          lin = lin * cnt + *off;
          if (lin >= arr.total_elems) {
            ok = false;
            break;
          }
        }
        if (ok) {
          return KernelHdlTarget{.arr = aid, .linear_idx = static_cast<uint32_t>(lin)};
        }
      }
    }
  }

  // Try signal with 1D or multi-dimensional packed index / part-select.
  if (const auto sid = design.FindSignal(cur);
      sid.has_value() && sid->Index() < design.signals.size() && design.IsSignalVpiAllowed(*sid)) {
    return ResolvePackedSignalSlice(design, *sid, indices, part,
                                    IsCollapsedInputAliasPath(design, cur));
  }
  return std::nullopt;
}

std::string DeglobUvmPattern(std::string_view g, bool with_brackets) {
  if (g.empty() || g == "/") {
    return {};
  }
  if (g.size() >= 2u && g.front() == '/' && g.back() == '/') {
    return with_brackets ? std::string(g) : std::string(g.substr(1u, g.size() - 2u));
  }
  std::string out;
  out.reserve(g.size() * 2u + 4u);
  if (with_brackets) {
    out.push_back('/');
  }
  if (g.front() != '^') {
    out.push_back('^');
  }
  for (char c : g) {
    if (c == '*') {
      out += ".*";
    } else if (c == '+') {
      out += ".+";
    } else if (c == '?') {
      out.push_back('.');
    } else if (c == '.' || c == '[' || c == ']' || c == '(' || c == ')') {
      out.push_back('\\');
      out.push_back(c);
    } else {
      out.push_back(c);
    }
  }
  if (!out.empty() && out.back() != '$') {
    out.push_back('$');
  }
  if (with_brackets) {
    out.push_back('/');
  }
  return out;
}

std::string StripRegexBrackets(std::string_view re) {
  return (re.size() >= 2u && re.front() == '/' && re.back() == '/')
             ? std::string(re.substr(1u, re.size() - 2u))
             : std::string(re);
}

bool CompilePosixRegex(const std::string& pat, std::string& err_out) {
#ifndef _WIN32
  regex_t rx{};
  if (const int err = regcomp(&rx, pat.c_str(), REG_EXTENDED | REG_NOSUB); err != 0) {
    std::array<char, 256> err_buf{};
    regerror(err, &rx, err_buf.data(), err_buf.size());
    err_out = err_buf.data();
    return false;
  }
  regfree(&rx);
#else
  (void)pat;
  (void)err_out;
#endif
  return true;
}

int ExecPosixRegex(const std::string& pat, const std::string& target) {
  if (pat.empty()) {
    return 0;
  }
#ifdef _WIN32
  return detail::MatchWinRegex(pat, target) ? 0 : 1;
#else
  regex_t rx{};
  if (regcomp(&rx, pat.c_str(), REG_EXTENDED | REG_NOSUB) != 0) {
    return 1;
  }
  const int rc = regexec(&rx, target.c_str(), 0, nullptr, 0);
  regfree(&rx);
  return (rc == 0) ? 0 : 1;
#endif
}

}  // namespace

bool EvalTestPlusargs(const std::vector<std::string>& plusargs, std::string_view prefix) noexcept {
  return MatchTestPlusarg(plusargs, prefix);
}

std::optional<ParsedPlusargValue> EvalValuePlusargs(const std::vector<std::string>& plusargs,
                                                    std::string_view fmt_str, uint32_t target_width,
                                                    bool target_signed) {
  return MatchValuePlusarg(plusargs, fmt_str, target_width, target_signed);
}

void Kernel::Impl::ExecSyncHvlMethodStmt(const ir::SimDesign& design, const StateBuffer& state,
                                         const ir::HvlMethodCallIrStmt& node,
                                         std::vector<Logic4>& locals, uint64_t now,
                                         uint32_t rec_depth) {
  const EvalVal recv = IsConstRefExpr(node.receiver.get())
                           ? EvalExpr(design, state, *node.receiver, locals, now, rec_depth + 1)
                           : EvalHvlStmtReceiver(design, state, node, locals, now, rec_depth + 1);
  const ir::HvlKind rkind = ResolveReceiverHvlKind(design, recv, *node.receiver);
  const auto h = static_cast<uint32_t>(recv.logic.ToU64().value_or(0));

  if (rkind == ir::HvlKind::kProcess) {
    if (h > 0u && (h - 1u) < procs.size()) {
      const ProcessId target_pid(h - 1u);
      if (node.method == "kill") {
        KillProcess(target_pid);
      } else if (node.method == "suspend") {
        SuspendProcess(target_pid, target_pid == current_proc_);
      } else if (node.method == "resume") {
        ResumeProcess(target_pid);
      } else if (node.method == "srandom" && !node.args.empty()) {
        const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        const auto seed =
            static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
        ProcessSrandom(target_pid, seed);
      } else if (node.method == "set_randstate" && !node.args.empty()) {
        const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        ProcessSetRandstate(target_pid, sv.str);
      }
    }
    return;
  }

  if (rkind == ir::HvlKind::kCovergroup) {
    const auto* cg_slot = hvl_heap.GetCovergroup(h);
    if (cg_slot != nullptr && owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
      if (node.method == "sample") {
        SampleCovergroupInstance(design, state, h, node.args, locals, now, rec_depth + 1);
      } else if (node.method == "start") {
        owner_kernel_->coverage_->Start(cg_slot->collector_handle);
      } else if (node.method == "stop") {
        owner_kernel_->coverage_->Stop(cg_slot->collector_handle);
      } else if (node.method == "set_inst_name" && !node.args.empty()) {
        const EvalVal nv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        if (auto st = owner_kernel_->coverage_->SetInstName(cg_slot->collector_handle, nv.str);
            !st.has_value()) {
          runtime_error = std::move(st).error();
        }
      }
    }
    return;
  }

  if (recv.is_string || rkind == ir::HvlKind::kString) {
    if (mut_state_for_calls_ != nullptr &&
        ExecStringBuiltinStmt(design, *mut_state_for_calls_, recv, node, locals, now, current_proc_,
                              rec_depth)) {
      return;
    }
  }

  if (rkind == ir::HvlKind::kQueue) {
    if (IsConstRefExpr(node.receiver.get())) {
      return;
    }
    uint32_t qh = h;
    if (qh == 0u && mut_state_for_calls_ != nullptr && node.receiver != nullptr &&
        (node.method == "push_back" || node.method == "push_front" || node.method == "insert")) {
      if (std::holds_alternative<ir::SliceIrExpr>(node.receiver->node) ||
          std::holds_alternative<ir::TernaryIrExpr>(node.receiver->node)) {
        qh = EnsureStructQueueHandle(design, *mut_state_for_calls_, node, locals, now,
                                     current_proc_);
      }
      if (qh == 0u) {
        qh = EnsureWritableContainerForStmt(design, *mut_state_for_calls_, node, rkind, locals, now,
                                            current_proc_);
      }
    }
    if (auto st = ExecQueueBuiltinStmt(design, state, qh, node, locals, now, SourceLoc::Unknown(),
                                       rec_depth);
        !st.has_value()) {
      runtime_error = st.error();
    }
    return;
  }

  if (rkind == ir::HvlKind::kDynArray) {
    if (node.method == "delete" && !IsConstRefExpr(node.receiver.get())) {
      if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
        for (const HvlValue& e : da->elems) hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(e));
        da->elems.clear();
      }
    }
    return;
  }
  if (rkind == ir::HvlKind::kAssocArray) {
    if (mut_state_for_calls_ != nullptr &&
        !(node.method == "delete" && IsConstRefExpr(node.receiver.get()))) {
      ExecAssocArrayBuiltinStmt(design, *mut_state_for_calls_, h, node, locals, now, current_proc_,
                                rec_depth);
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
          WakeNextMailboxGetter(*mb);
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
          n = static_cast<int64_t>(EvalExpr(design, state, *node.args[0], locals, now,
                                            rec_depth + 1)
                                       .logic.Resize(64, true)
                                       .ToU64()
                                       .value_or(1));
        }
        sem->keys += n;
        DrainSemaphoreWaiters(*sem);
      }
    }
    return;
  }

  std::optional<uint32_t> target_sub_id;
  ObjectId target_this = ObjectId::Invalid();

  // IEEE 1800-2023 §25.9: Virtual interface void-function call (`vif.reset()`,
  // `parent_vif.sub_if.bump()`). Check before `hvl_heap.GetObject` to avoid ID collision.
  if (std::holds_alternative<ir::ScopeHandleIrExpr>(node.receiver->node) ||
      rkind == ir::HvlKind::kVirtualInterface) {
    if (h > 0u && (h - 1u) < design.scopes.size()) {
      const ir::SimScope& sc = design.scopes[h - 1u];
      if (const auto mit = sc.subprograms.find(node.method); mit != sc.subprograms.end()) {
        target_sub_id = mit->second;
      }
    }
  } else if (detail::CanBeClassObjectKind(rkind) && !recv.is_string && !recv.is_real) {
    if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
      if (TryExecObjectRngMethodStmt(design, state, ObjectId(h), node, locals, now, rec_depth)) {
        return;
      }
      // Synchronous OOP class void-method dispatch (static if non-virtual per §8.20, else dynamic).
      if (node.static_subprogram_id.has_value()) {
        target_sub_id = *node.static_subprogram_id;
        target_this = ObjectId(h);
      } else {
        const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
        if (const auto mit = cdef.vtable.find(node.method); mit != cdef.vtable.end()) {
          target_sub_id = mit->second;
          target_this = ObjectId(h);
        }
      }
    }
  }

  if (target_sub_id.has_value() && *target_sub_id < design.subprograms.size()) {
    ir::FuncCallIrExpr call =
        BuildEvaluatedMethodCall(design, state, *target_sub_id, target_this, node.args,
                                 node.default_arg_mask, locals, now, rec_depth);
    if (ShouldHaltExecution()) {
      return;
    }
    const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &locals);
    (void)EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1, &node.arg_lvals,
                                 target_this, {}, /*args_pre_marshaled=*/true);
  }
}

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::TryCallUvmDpiBridge(
    const ir::SimDesign& design, const StateBuffer& state, const ir::SimSubprogram& sub,
    std::vector<DpiArgVal>& dpi_args, uint64_t /*now*/) {
  const auto make_int = [](int64_t v) {
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32u, v, true)};
  };
  const auto make_str = [](std::string s) {
    return EvalVal{.is_string = true, .logic = Logic4::Zero(64, false), .str = std::move(s)};
  };
  const auto make_u64 = [](uint64_t v) {
    return EvalVal{.is_string = false, .logic = Logic4::FromU64(64u, v, false)};
  };

  // 1. Accellera UVM 1.2 & 1800.2-2020 cmdline DPI bridge (`uvm_svcmd_dpi.svh`).
  if (sub.dpi_c_name == "uvm_dpi_get_next_arg_c") {
    const int64_t init_flag =
        !dpi_args.empty() ? static_cast<int64_t>(dpi_args[0].bits.ToU64().value_or(0)) : 0;
    if (init_flag != 0) {
      uvm_dpi_arg_idx_ = 0;
    }
    std::string out_arg;
    if (owner_kernel_ != nullptr) {
      if (!owner_kernel_->options_.raw_argv.empty()) {
        if (uvm_dpi_arg_idx_ < owner_kernel_->options_.raw_argv.size()) {
          out_arg = owner_kernel_->options_.raw_argv[uvm_dpi_arg_idx_++];
        }
      } else if (uvm_dpi_arg_idx_ == 0u) {
        out_arg = "sv++";
        ++uvm_dpi_arg_idx_;
      } else if (const size_t pidx = uvm_dpi_arg_idx_ - 1u;
                 pidx < owner_kernel_->options_.plusargs.size()) {
        out_arg = "+" + owner_kernel_->options_.plusargs[pidx];
        ++uvm_dpi_arg_idx_;
      }
    }
    return make_str(std::move(out_arg));
  }
  if (sub.dpi_c_name == "uvm_dpi_get_tool_name_c") {
    return make_str("SV++");
  }
  if (sub.dpi_c_name == "uvm_dpi_get_tool_version_c") {
    return make_str("1.15.0");
  }

  // 2. Accellera UVM 1.2 & 1800.2-2020 POSIX regex DPI bridge (`uvm_regex.svh`).
  if (sub.dpi_c_name == "uvm_re_deglobbed") {
    const std::string g = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const bool with_brackets =
        (dpi_args.size() >= 2u) && (dpi_args[1].bits.ToU64().value_or(0) != 0u);
    return make_str(DeglobUvmPattern(g, with_brackets));
  }
  if (sub.dpi_c_name == "uvm_re_buffer") {
    return make_str(uvm_dpi_regex_err_);
  }
  if (sub.dpi_c_name == "uvm_dpi_regcomp" || sub.dpi_c_name == "uvm_re_comp") {
    std::string pat = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const bool deglob = (sub.dpi_c_name == "uvm_re_comp" && dpi_args.size() >= 2u &&
                         dpi_args[1].bits.ToU64().value_or(0) != 0u);
    pat = deglob ? DeglobUvmPattern(pat, false) : StripRegexBrackets(pat);
    if (!CompilePosixRegex(pat, uvm_dpi_regex_err_)) {
      return make_u64(0u);
    }
    uvm_dpi_regex_err_.clear();
    uvm_dpi_regex_patterns_.push_back(std::move(pat));
    return make_u64(static_cast<uint64_t>(uvm_dpi_regex_patterns_.size()));
  }
  if (sub.dpi_c_name == "uvm_dpi_regexec" || sub.dpi_c_name == "uvm_re_exec") {
    const uint64_t h = !dpi_args.empty() ? dpi_args[0].bits.ToU64().value_or(0) : 0u;
    const std::string target = (dpi_args.size() >= 2u) ? dpi_args[1].str : std::string{};
    if (h == 0u || h > uvm_dpi_regex_patterns_.size()) {
      return make_int(1);
    }
    return make_int(ExecPosixRegex(uvm_dpi_regex_patterns_[h - 1u], target));
  }
  if (sub.dpi_c_name == "uvm_dpi_regfree" || sub.dpi_c_name == "uvm_re_free" ||
      sub.dpi_c_name == "uvm_dump_re_cache") {
    return make_int(0);
  }
  if (sub.dpi_c_name == "uvm_re_compexec" || sub.dpi_c_name == "uvm_re_compexecfree") {
    std::string pat = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const std::string target = (dpi_args.size() >= 2u) ? dpi_args[1].str : std::string{};
    const bool deglob = (dpi_args.size() >= 3u) && (dpi_args[2].bits.ToU64().value_or(0) != 0u);
    pat = deglob ? DeglobUvmPattern(pat, false) : StripRegexBrackets(pat);
    const bool compiled = CompilePosixRegex(pat, uvm_dpi_regex_err_);
    const int exec_rc = compiled ? ExecPosixRegex(pat, target) : 1;
    if (dpi_args.size() >= 4u) {
      dpi_args[3].bits = Logic4::FromI64(32u, exec_rc, true);
    }
    if (sub.dpi_c_name == "uvm_re_compexecfree") {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(1u, compiled ? 1u : 0u, false)};
    }
    if (!compiled) {
      return make_u64(0u);
    }
    uvm_dpi_regex_patterns_.push_back(std::move(pat));
    return make_u64(static_cast<uint64_t>(uvm_dpi_regex_patterns_.size()));
  }
  if (sub.dpi_c_name == "uvm_glob_to_re") {
    return make_str(DeglobUvmPattern(!dpi_args.empty() ? dpi_args[0].str : std::string{}, true));
  }
  if (sub.dpi_c_name == "uvm_re_match") {
    const std::string re = !dpi_args.empty() ? StripRegexBrackets(dpi_args[0].str) : std::string{};
    const std::string target = (dpi_args.size() >= 2u) ? dpi_args[1].str : std::string{};
    return make_int(ExecPosixRegex(re, target));
  }

  // 3. IEEE 1800.2-2020 §21 UVM HDL Backdoor DPI (`uvm_hdl.svh`):
  // Delegates to VPI (`vpi_uvm_hdl.cpp`) when `VpiSession` is attached, and falls back
  // directly to live `Kernel` state/force/release when running standalone without VPI.
  if (sub.dpi_c_name == "uvm_hdl_check_path") {
    const std::string path = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const bool ok = (owner_kernel_ != nullptr && owner_kernel_->uvm_hdl_hook_ != nullptr)
                        ? owner_kernel_->uvm_hdl_hook_->CheckPath(path)
                        : ResolveKernelHdlTarget(design, path).has_value();
    return make_int(ok ? 1 : 0);
  }

  if (sub.dpi_c_name == "uvm_hdl_read") {
    const std::string path = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const uint32_t out_w = (sub.args.size() >= 2u) ? sub.args[1].width : 1024u;
    std::optional<Logic4> val;
    if (owner_kernel_ != nullptr && owner_kernel_->uvm_hdl_hook_ != nullptr) {
      val = owner_kernel_->uvm_hdl_hook_->Read(path, out_w);
    } else if (const auto tgt = ResolveKernelHdlTarget(design, path); tgt.has_value()) {
      if (tgt->arr.IsValid()) {
        if (const auto ev = ReadArrayElemWithOverlay(state, tgt->arr, tgt->linear_idx);
            ev.has_value()) {
          val = ev->Resize(std::max<uint32_t>(1u, out_w), false);
        }
      } else if (tgt->sig.IsValid()) {
        if (const auto sv = ReadEffectiveSignal(state, tgt->sig); sv.has_value()) {
          val = ExtractHdlSlice(*sv, *tgt, out_w);
        }
      }
    }
    if (val.has_value() && dpi_args.size() >= 2u) {
      dpi_args[1].bits = std::move(*val);
      return make_int(1);
    }
    return make_int(0);
  }

  if (sub.dpi_c_name == "uvm_hdl_deposit" || sub.dpi_c_name == "uvm_hdl_force") {
    const bool is_force = (sub.dpi_c_name == "uvm_hdl_force");
    const std::string path = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const Logic4 in_val = (dpi_args.size() >= 2u) ? dpi_args[1].bits : Logic4::Zero(32u, false);
    bool ok = false;
    if (owner_kernel_ != nullptr && owner_kernel_->uvm_hdl_hook_ != nullptr) {
      ok = is_force ? owner_kernel_->uvm_hdl_hook_->Force(path, in_val)
                    : owner_kernel_->uvm_hdl_hook_->Deposit(path, in_val);
    } else if (owner_kernel_ != nullptr) {
      if (const auto tgt = ResolveKernelHdlTarget(design, path); tgt.has_value()) {
        if (tgt->arr.IsValid()) {
          const ir::SimArray& arr = design.arrays[tgt->arr.Index()];
          const Logic4 sized = in_val.Resize(arr.elem_width, arr.elem_signed);
          ok = is_force ? owner_kernel_->ExternalForceArrayElem(tgt->arr, tgt->linear_idx, sized)
                              .has_value()
                        : owner_kernel_->ExternalWriteArrayElem(tgt->arr, tgt->linear_idx, sized)
                              .has_value();
        } else if (tgt->sig.IsValid() && !tgt->from_collapsed_input_alias) {
          const ir::SimSignal& meta = design.signals[tgt->sig.Index()];
          if (is_force) {
            ok = (tgt->is_slice
                      ? owner_kernel_->ExternalForceSlice(tgt->sig, tgt->slice_lsb,
                                                          tgt->slice_width, in_val)
                      : owner_kernel_->ExternalForce(tgt->sig,
                                                     in_val.Resize(meta.width, meta.is_signed)))
                     .has_value();
          } else {
            Logic4 full_val = in_val.Resize(meta.width, meta.is_signed);
            if (tgt->is_slice) {
              full_val = owner_kernel_->State()
                             .ReadDriven(tgt->sig)
                             .value_or(Logic4::Zero(meta.width, meta.is_signed));
              const Logic4 sized_in = in_val.Resize(tgt->slice_width, false);
              for (uint32_t b = 0u; b < tgt->slice_width && (tgt->slice_lsb + b) < meta.width;
                   ++b) {
                full_val.SetBit(tgt->slice_lsb + b, sized_in.Bit(b));
              }
            }
            ok = owner_kernel_->ExternalDeposit(tgt->sig, full_val).has_value();
          }
        }
      }
    }
    return make_int(ok ? 1 : 0);
  }

  if (sub.dpi_c_name == "uvm_hdl_release" || sub.dpi_c_name == "uvm_hdl_release_and_read") {
    const bool with_read = (sub.dpi_c_name == "uvm_hdl_release_and_read");
    const std::string path = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const uint32_t out_w = (sub.args.size() >= 2u) ? sub.args[1].width : 1024u;
    bool ok = false;
    std::optional<Logic4> val;
    if (owner_kernel_ != nullptr && owner_kernel_->uvm_hdl_hook_ != nullptr) {
      if (with_read) {
        val = owner_kernel_->uvm_hdl_hook_->ReleaseAndRead(path, out_w);
      } else {
        ok = owner_kernel_->uvm_hdl_hook_->Release(path);
      }
    } else if (owner_kernel_ != nullptr) {
      if (const auto tgt = ResolveKernelHdlTarget(design, path); tgt.has_value()) {
        if (tgt->arr.IsValid() &&
            owner_kernel_->ExternalReleaseArrayElem(tgt->arr, tgt->linear_idx).has_value()) {
          if (!with_read) {
            ok = true;
          } else if (const auto av =
                         owner_kernel_->State().ReadArrayElem(tgt->arr, tgt->linear_idx);
                     av.has_value()) {
            val = av->Resize(std::max<uint32_t>(1u, out_w), false);
          }
        } else if (tgt->sig.IsValid() && !tgt->from_collapsed_input_alias) {
          const auto rel_st =
              tgt->is_slice
                  ? owner_kernel_->ExternalReleaseSlice(tgt->sig, tgt->slice_lsb, tgt->slice_width)
                  : owner_kernel_->ExternalRelease(tgt->sig);
          if (rel_st.has_value()) {
            if (!with_read) {
              ok = true;
            } else if (const auto sv = ReadLiveEffectiveSignal(tgt->sig); sv.has_value()) {
              val = ExtractHdlSlice(*sv, *tgt, out_w);
            }
          }
        }
      }
    }
    if (with_read && val.has_value() && dpi_args.size() >= 2u) {
      dpi_args[1].bits = std::move(*val);
      ok = true;
    }
    return make_int(ok ? 1 : 0);
  }

  return std::nullopt;
}

}  // namespace svpp::sim
