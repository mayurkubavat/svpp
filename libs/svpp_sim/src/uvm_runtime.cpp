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
                         ReadArrayElemWithOverlay(owner_kernel_->State(), tgt->arr,
                                                  tgt->linear_idx);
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
