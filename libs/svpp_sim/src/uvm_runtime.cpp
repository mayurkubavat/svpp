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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kernel_internal.hpp"
#ifdef _WIN32
#include "win_regex_internal.hpp"
#endif

namespace svpp::sim {

namespace {

std::string NormalizeUvmHdlPath(std::string_view raw) {
  while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
    raw.remove_prefix(1u);
  }
  while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
    raw.remove_suffix(1u);
  }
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
  if (sv.empty()) {
    return false;
  }
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
  return ec == std::errc{} && ptr == sv.data() + sv.size();
}

std::optional<uint32_t> SignalBitOffset(const ir::SimSignal& sig, int32_t user_idx) noexcept {
  if (sig.width == 0u) {
    return std::nullopt;
  }
  if (sig.msb >= sig.lsb) {
    if (user_idx < sig.lsb || user_idx > sig.msb) {
      return std::nullopt;
    }
    return static_cast<uint32_t>(user_idx - sig.lsb);
  }
  if (user_idx > sig.lsb || user_idx < sig.msb) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(sig.lsb - user_idx);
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
  bool has_part = false;
  int32_t part_l = 0;
  int32_t part_r = 0;
  if (!cur.empty() && cur.back() == ']') {
    const size_t lb = cur.rfind('[');
    if (lb != std::string_view::npos) {
      const std::string_view inside = cur.substr(lb + 1u, cur.size() - lb - 2u);
      const size_t colon = inside.find(':');
      if (colon != std::string_view::npos && ParseHdlInt32(inside.substr(0u, colon), part_l) &&
          ParseHdlInt32(inside.substr(colon + 1u), part_r)) {
        has_part = true;
        cur = cur.substr(0u, lb);
      }
    }
  }

  std::vector<int32_t> rev_indices;
  while (!cur.empty() && cur.back() == ']') {
    const size_t lb = cur.rfind('[');
    if (lb == std::string_view::npos) {
      break;
    }
    const std::string_view inside = cur.substr(lb + 1u, cur.size() - lb - 2u);
    int32_t idx = 0;
    if (!ParseHdlInt32(inside, idx)) {
      break;
    }
    rev_indices.push_back(idx);
    cur = cur.substr(0u, lb);
  }
  const std::vector<int32_t> indices(rev_indices.rbegin(), rev_indices.rend());

  // Try unpacked array match first when trailing indices exist.
  if (!indices.empty() && !has_part) {
    const auto aid_opt = design.FindArray(cur);
    if (aid_opt.has_value() && aid_opt->Index() < design.arrays.size()) {
      const ArrayId aid = *aid_opt;
      if (!design.IsArrayVpiAllowed(aid)) {
        return std::nullopt;
      }
      const ir::SimArray& arr = design.arrays[aid.Index()];
      if (indices.size() == arr.dims.size()) {
        uint32_t lin = 0;
        bool ok = true;
        for (size_t d = 0; d < arr.dims.size(); ++d) {
          const ir::ArrayDimInfo& di = arr.dims[d];
          uint32_t off = 0;
          if (di.left <= di.right) {
            if (indices[d] < di.left || indices[d] > di.right) {
              ok = false;
              break;
            }
            off = static_cast<uint32_t>(indices[d] - di.left);
          } else {
            if (indices[d] > di.left || indices[d] < di.right) {
              ok = false;
              break;
            }
            off = static_cast<uint32_t>(di.left - indices[d]);
          }
          uint32_t stride = 1u;
          for (size_t k = d + 1u; k < arr.dims.size(); ++k) {
            stride *= std::max<uint32_t>(1u, arr.dims[k].count);
          }
          lin += off * stride;
        }
        if (ok && lin < arr.total_elems) {
          return KernelHdlTarget{.arr = aid, .linear_idx = lin};
        }
      }
    }
  }

  // Try signal with packed bit-select or part-select.
  if (const auto sid = design.FindSignal(cur);
      sid.has_value() && sid->Index() < design.signals.size()) {
    if (!design.IsSignalVpiAllowed(*sid)) {
      return std::nullopt;
    }
    const ir::SimSignal& sig = design.signals[sid->Index()];
    const bool from_collapsed_in = IsCollapsedInputAliasPath(design, cur);
    if (has_part && indices.empty()) {
      const auto lo = SignalBitOffset(sig, part_r);
      const auto hi = SignalBitOffset(sig, part_l);
      if (lo.has_value() && hi.has_value()) {
        const uint32_t lsb = std::min(*lo, *hi);
        const uint32_t msb = std::max(*lo, *hi);
        return KernelHdlTarget{
            .sig = *sid,
            .is_slice = true,
            .slice_lsb = lsb,
            .slice_width = (msb - lsb) + 1u,
            .from_collapsed_input_alias = from_collapsed_in,
        };
      }
    } else if (!has_part && indices.size() == 1u) {
      if (const auto bit_off = SignalBitOffset(sig, indices[0]); bit_off.has_value()) {
        return KernelHdlTarget{
            .sig = *sid,
            .is_slice = true,
            .slice_lsb = *bit_off,
            .slice_width = 1u,
            .from_collapsed_input_alias = from_collapsed_in,
        };
      }
    }
  }
  return std::nullopt;
}

std::string DeglobUvmPattern(std::string_view g, bool with_brackets) {
  if (g.empty() || g == "/") {
    return {};
  }
  if (g.size() >= 2u && g.front() == '/' && g.back() == '/') {
    if (with_brackets) {
      return std::string(g);
    }
    return std::string(g.substr(1u, g.size() - 2u));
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
  if (re.size() >= 2u && re.front() == '/' && re.back() == '/') {
    return std::string(re.substr(1u, re.size() - 2u));
  }
  return std::string(re);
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
      qh = EnsureStructQueueHandle(design, *mut_state_for_calls_, node, locals, now, current_proc_);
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
        for (const HvlValue& e : da->elems) {
          hvl_heap.ReleaseBytes(HvlHeap::EstimateValueBytes(e));
        }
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
          n = static_cast<int64_t>(
              EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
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
  } else if (const auto* obj = hvl_heap.GetObject(ObjectId(h)); obj != nullptr) {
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

  if (target_sub_id.has_value() && *target_sub_id < design.subprograms.size()) {
    ir::FuncCallIrExpr call =
        BuildEvaluatedMethodCall(design, state, *target_sub_id, target_this, node.args,
                                 node.default_arg_mask, locals, now, rec_depth);
    if (ShouldHaltExecution()) {
      return;
    }
    const ScopedCallerLocals loc_guard(caller_locals_for_calls_, &locals);
    (void)EvalPureOrMutatingFunc(design, state, call, locals, now, rec_depth + 1, &node.arg_lvals,
                                 target_this);
  }
}

std::optional<Kernel::Impl::EvalVal> Kernel::Impl::TryCallUvmDpiBridge(
    const ir::SimDesign& design, const StateBuffer& state, const ir::SimSubprogram& sub,
    std::vector<DpiArgVal>& dpi_args, uint64_t /*now*/) {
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
          out_arg = owner_kernel_->options_.raw_argv[uvm_dpi_arg_idx_];
          ++uvm_dpi_arg_idx_;
        }
      } else if (uvm_dpi_arg_idx_ == 0u) {
        out_arg = "sv++";
        ++uvm_dpi_arg_idx_;
      } else {
        const size_t pidx = uvm_dpi_arg_idx_ - 1u;
        if (pidx < owner_kernel_->options_.plusargs.size()) {
          out_arg = "+" + owner_kernel_->options_.plusargs[pidx];
          ++uvm_dpi_arg_idx_;
        }
      }
    }
    return EvalVal{.is_string = true, .logic = Logic4::Zero(64, false), .str = std::move(out_arg)};
  }
  if (sub.dpi_c_name == "uvm_dpi_get_tool_name_c") {
    return EvalVal{.is_string = true, .logic = Logic4::Zero(64, false), .str = "SV++"};
  }
  if (sub.dpi_c_name == "uvm_dpi_get_tool_version_c") {
    return EvalVal{.is_string = true, .logic = Logic4::Zero(64, false), .str = "1.15.0"};
  }

  // 2. Accellera UVM 1.2 & 1800.2-2020 POSIX regex DPI bridge (`uvm_regex.svh`).
  if (sub.dpi_c_name == "uvm_re_deglobbed") {
    const std::string g = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const bool with_brackets =
        (dpi_args.size() >= 2u) && (dpi_args[1].bits.ToU64().value_or(0) != 0u);
    return EvalVal{
        .is_string = true,
        .logic = Logic4::Zero(64, false),
        .str = DeglobUvmPattern(g, with_brackets),
    };
  }
  if (sub.dpi_c_name == "uvm_re_buffer") {
    return EvalVal{.is_string = true, .logic = Logic4::Zero(64, false), .str = uvm_dpi_regex_err_};
  }
  if (sub.dpi_c_name == "uvm_dpi_regcomp" || sub.dpi_c_name == "uvm_re_comp") {
    std::string pat = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const bool deglob = (sub.dpi_c_name == "uvm_re_comp" && dpi_args.size() >= 2u &&
                         dpi_args[1].bits.ToU64().value_or(0) != 0u);
    pat = deglob ? DeglobUvmPattern(pat, false) : StripRegexBrackets(pat);
#ifndef _WIN32
    regex_t rx{};
    if (const int err = regcomp(&rx, pat.c_str(), REG_EXTENDED | REG_NOSUB); err != 0) {
      std::array<char, 256> err_buf{};
      regerror(err, &rx, err_buf.data(), err_buf.size());
      uvm_dpi_regex_err_ = err_buf.data();
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    regfree(&rx);
#endif
    uvm_dpi_regex_err_.clear();
    uvm_dpi_regex_patterns_.push_back(std::move(pat));
    return EvalVal{
        .is_string = false,
        .logic = Logic4::FromU64(64u, static_cast<uint64_t>(uvm_dpi_regex_patterns_.size()), false),
    };
  }
  if (sub.dpi_c_name == "uvm_dpi_regexec" || sub.dpi_c_name == "uvm_re_exec") {
    const uint64_t h = !dpi_args.empty() ? dpi_args[0].bits.ToU64().value_or(0) : 0u;
    const std::string target = (dpi_args.size() >= 2u) ? dpi_args[1].str : std::string{};
    if (h == 0u || h > uvm_dpi_regex_patterns_.size()) {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32u, 1u, true)};
    }
    const int rc = ExecPosixRegex(uvm_dpi_regex_patterns_[h - 1u], target);
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromU64(32u, static_cast<uint64_t>(rc), true)};
  }
  if (sub.dpi_c_name == "uvm_dpi_regfree" || sub.dpi_c_name == "uvm_re_free") {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }
  if (sub.dpi_c_name == "uvm_re_compexec" || sub.dpi_c_name == "uvm_re_compexecfree") {
    std::string pat = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const std::string target = (dpi_args.size() >= 2u) ? dpi_args[1].str : std::string{};
    const bool deglob = (dpi_args.size() >= 3u) && (dpi_args[2].bits.ToU64().value_or(0) != 0u);
    pat = deglob ? DeglobUvmPattern(pat, false) : StripRegexBrackets(pat);
    bool compiled = true;
#ifndef _WIN32
    regex_t rx{};
    if (const int err = regcomp(&rx, pat.c_str(), REG_EXTENDED | REG_NOSUB); err != 0) {
      std::array<char, 256> err_buf{};
      regerror(err, &rx, err_buf.data(), err_buf.size());
      uvm_dpi_regex_err_ = err_buf.data();
      compiled = false;
    } else {
      regfree(&rx);
    }
#endif
    const int exec_rc = compiled ? ExecPosixRegex(pat, target) : 1;
    if (dpi_args.size() >= 4u) {
      dpi_args[3].bits = Logic4::FromI64(32u, exec_rc, true);
    }
    if (sub.dpi_c_name == "uvm_re_compexecfree") {
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(1u, compiled ? 1u : 0u, false)};
    }
    if (!compiled) {
      return EvalVal{.is_string = false, .logic = Logic4::Zero(64, false)};
    }
    uvm_dpi_regex_patterns_.push_back(std::move(pat));
    return EvalVal{
        .is_string = false,
        .logic = Logic4::FromU64(64u, static_cast<uint64_t>(uvm_dpi_regex_patterns_.size()), false),
    };
  }
  if (sub.dpi_c_name == "uvm_glob_to_re") {
    const std::string g = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    return EvalVal{
        .is_string = true,
        .logic = Logic4::Zero(64, false),
        .str = DeglobUvmPattern(g, true),
    };
  }
  if (sub.dpi_c_name == "uvm_re_match") {
    const std::string re = !dpi_args.empty() ? StripRegexBrackets(dpi_args[0].str) : std::string{};
    const std::string target = (dpi_args.size() >= 2u) ? dpi_args[1].str : std::string{};
    const int rc = ExecPosixRegex(re, target);
    return EvalVal{.is_string = false,
                   .logic = Logic4::FromU64(32u, static_cast<uint64_t>(rc), true)};
  }
  if (sub.dpi_c_name == "uvm_dump_re_cache") {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
  }

  // 3. IEEE 1800.2-2020 §21 UVM HDL Backdoor DPI (`uvm_hdl.svh`):
  // Delegates to VPI (`vpi_uvm_hdl.cpp`) when `VpiSession` is attached, and falls back
  // directly to live `Kernel` state/force/release when running standalone without VPI.
  if (sub.dpi_c_name == "uvm_hdl_check_path") {
    const std::string path = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    bool ok = false;
    if (owner_kernel_ != nullptr && owner_kernel_->uvm_hdl_hook_ != nullptr) {
      ok = owner_kernel_->uvm_hdl_hook_->CheckPath(path);
    } else {
      ok = ResolveKernelHdlTarget(design, path).has_value();
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32u, ok ? 1 : 0, true)};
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
          val = ev->Resize(out_w, false);
        }
      } else if (tgt->sig.IsValid()) {
        if (const auto sv = ReadEffectiveSignal(state, tgt->sig); sv.has_value()) {
          if (tgt->is_slice) {
            Logic4 sl = Logic4::Zero(tgt->slice_width, false);
            for (uint32_t b = 0; b < tgt->slice_width && (tgt->slice_lsb + b) < sv->Width(); ++b) {
              sl.SetBit(b, sv->Bit(tgt->slice_lsb + b));
            }
            val = sl.Resize(out_w, false);
          } else {
            val = sv->Resize(out_w, false);
          }
        }
      }
    }
    if (val.has_value() && dpi_args.size() >= 2u) {
      dpi_args[1].bits = std::move(*val);
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32u, 1, true)};
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32u, true)};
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
            if (tgt->is_slice) {
              ok = owner_kernel_
                       ->ExternalForceSlice(tgt->sig, tgt->slice_lsb, tgt->slice_width, in_val)
                       .has_value();
            } else {
              ok = owner_kernel_->ExternalForce(tgt->sig, in_val.Resize(meta.width, meta.is_signed))
                       .has_value();
            }
          } else {
            Logic4 full_val = in_val.Resize(meta.width, meta.is_signed);
            if (tgt->is_slice) {
              full_val = owner_kernel_->State().ReadDriven(tgt->sig).value_or(
                  Logic4::Zero(meta.width, meta.is_signed));
              for (uint32_t b = 0; b < tgt->slice_width && (tgt->slice_lsb + b) < meta.width; ++b) {
                full_val.SetBit(tgt->slice_lsb + b, in_val.Bit(b));
              }
            }
            ok = owner_kernel_->ExternalDeposit(tgt->sig, full_val).has_value();
          }
        }
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32u, ok ? 1 : 0, true)};
  }

  if (sub.dpi_c_name == "uvm_hdl_release") {
    const std::string path = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    bool ok = false;
    if (owner_kernel_ != nullptr && owner_kernel_->uvm_hdl_hook_ != nullptr) {
      ok = owner_kernel_->uvm_hdl_hook_->Release(path);
    } else if (owner_kernel_ != nullptr) {
      if (const auto tgt = ResolveKernelHdlTarget(design, path); tgt.has_value()) {
        if (tgt->arr.IsValid()) {
          ok = owner_kernel_->ExternalReleaseArrayElem(tgt->arr, tgt->linear_idx).has_value();
        } else if (tgt->sig.IsValid() && !tgt->from_collapsed_input_alias) {
          ok = tgt->is_slice
                   ? owner_kernel_->ExternalReleaseSlice(tgt->sig, tgt->slice_lsb, tgt->slice_width)
                         .has_value()
                   : owner_kernel_->ExternalRelease(tgt->sig).has_value();
        }
      }
    }
    return EvalVal{.is_string = false, .logic = Logic4::FromI64(32u, ok ? 1 : 0, true)};
  }

  if (sub.dpi_c_name == "uvm_hdl_release_and_read") {
    const std::string path = !dpi_args.empty() ? dpi_args[0].str : std::string{};
    const uint32_t out_w = (sub.args.size() >= 2u) ? sub.args[1].width : 1024u;
    std::optional<Logic4> val;
    if (owner_kernel_ != nullptr && owner_kernel_->uvm_hdl_hook_ != nullptr) {
      val = owner_kernel_->uvm_hdl_hook_->ReleaseAndRead(path, out_w);
    } else if (owner_kernel_ != nullptr) {
      if (const auto tgt = ResolveKernelHdlTarget(design, path); tgt.has_value()) {
        if (tgt->arr.IsValid()) {
          if (owner_kernel_->ExternalReleaseArrayElem(tgt->arr, tgt->linear_idx).has_value()) {
            if (const auto av = owner_kernel_->State().ReadArrayElem(tgt->arr, tgt->linear_idx);
                av.has_value()) {
              val = av->Resize(out_w, false);
            }
          }
        } else if (tgt->sig.IsValid() && !tgt->from_collapsed_input_alias) {
          const bool rel_ok =
              tgt->is_slice
                  ? owner_kernel_->ExternalReleaseSlice(tgt->sig, tgt->slice_lsb, tgt->slice_width)
                        .has_value()
                  : owner_kernel_->ExternalRelease(tgt->sig).has_value();
          if (rel_ok) {
            if (const auto sv = ReadLiveEffectiveSignal(tgt->sig); sv.has_value()) {
              if (tgt->is_slice) {
                Logic4 sl = Logic4::Zero(tgt->slice_width, false);
                for (uint32_t b = 0; b < tgt->slice_width && (tgt->slice_lsb + b) < sv->Width();
                     ++b) {
                  sl.SetBit(b, sv->Bit(tgt->slice_lsb + b));
                }
                val = sl.Resize(out_w, false);
              } else {
                val = sv->Resize(out_w, false);
              }
            }
          }
        }
      }
    }
    if (val.has_value() && dpi_args.size() >= 2u) {
      dpi_args[1].bits = std::move(*val);
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32u, 1, true)};
    }
    return EvalVal{.is_string = false, .logic = Logic4::Zero(32u, true)};
  }

  return std::nullopt;
}

}  // namespace svpp::sim
