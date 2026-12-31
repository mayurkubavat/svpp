// =============================================================================
// kernel_expr_sysfunc.cpp — IEEE 1800-2023 §20–§21 System Function Evaluator
// =============================================================================

/// @file kernel_expr_sysfunc.cpp
/// @brief Evaluates SystemVerilog system function expressions (`SysFuncIrExpr`)
///        including `$time`/`$stime`, `$signed`/`$unsigned`, wide `$clog2`,
///        bit-query functions (`$bits`, `$onehot`, `$onehot0`, `$countones`,
///        `$countbits`, `$isunknown`), `$sformatf`, `$cast`, `$sscanf`/`$fscanf`,
///        `$get_coverage`, `$test$plusargs`/`$value$plusargs`, `$random`/`$urandom`,
///        sampled-value functions, and RNM math/distribution functions.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/wait.h>
#endif

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::EvalVal Kernel::Impl::EvalSysFuncExpr(const ir::SimDesign& design,
                                                    const StateBuffer& state,
                                                    const ir::SysFuncIrExpr& node,
                                                    const std::vector<Logic4>& locals, uint64_t now,
                                                    uint32_t rec_depth) {
  const auto scalar = [](Logic4 v) {
    return EvalVal{.logic = std::move(v), .runtime_hvl_kind = ir::HvlKind::kNone};
  };
  switch (node.kind) {
    case ir::SysFuncKind::kTime: {
      const uint64_t t = ScaleTimeToScopeInt(design, now);
      return scalar(Logic4::FromU64(64, t, false));
    }
    case ir::SysFuncKind::kStime: {
      const uint64_t t = ScaleTimeToScopeInt(design, now);
      return scalar(Logic4::FromU64(32, t & 0xFFFF'FFFFu, false));
    }
    case ir::SysFuncKind::kSigned: {
      if (node.args.empty()) {
        return EvalVal{.runtime_hvl_kind = ir::HvlKind::kNone};
      }
      const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
      return scalar(a.logic.Resize(a.logic.Width(), true));
    }
    case ir::SysFuncKind::kUnsigned: {
      if (node.args.empty()) {
        return EvalVal{.runtime_hvl_kind = ir::HvlKind::kNone};
      }
      const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
      return scalar(a.logic.Resize(a.logic.Width(), false));
    }
    case ir::SysFuncKind::kClog2: {
      if (node.args.empty()) {
        return EvalVal{.runtime_hvl_kind = ir::HvlKind::kNone};
      }
      const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
      // IEEE 1800-2023 §20.8.1: X/Z bits are treated as 0 (2-state unsigned conversion).
      const Logic4 clean = a.logic.IsKnown() ? a.logic : a.logic.ToTwoState();
      uint32_t bits = 0;
      if (clean.Width() <= 64u) {
        const uint64_t v = clean.ToU64().value_or(0);
        if (v > 1u) {
          uint64_t x = v - 1u;
          while (x > 0u) {
            x >>= 1u;
            ++bits;
          }
        }
      } else {
        // Wide unsigned vector: `$clog2(0) == 0` and `$clog2(1) == 0` (avoid `0 - 1` underflow).
        bool gt_one = false;
        for (uint32_t b = 1u; b < clean.Width(); ++b) {
          if (clean.Bit(b) == Bit4::kOne) {
            gt_one = true;
            break;
          }
        }
        if (gt_one) {
          const Logic4 minus_one =
              EvalBinary(ir::IrBinaryOp::kSub, clean, Logic4::FromU64(clean.Width(), 1u, false));
          for (uint32_t b = clean.Width(); b > 0u; --b) {
            if (minus_one.Bit(b - 1u) == Bit4::kOne) {
              bits = b;
              break;
            }
          }
        }
      }
      return scalar(Logic4::FromU64(32, bits, true));
    }
    case ir::SysFuncKind::kBits: {
      if (node.args.empty()) {
        return EvalVal{.runtime_hvl_kind = ir::HvlKind::kNone};
      }
      const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
      const ir::HvlKind hk = ResolveReceiverHvlKind(design, a, *node.args[0]);
      const bool allow_prep = !IsAutoLocalExpr(node.args[0].get());
      if (hk == ir::HvlKind::kQueue) {
        const auto h = static_cast<uint32_t>(a.logic.ToU64().value_or(0));
        if (const auto* q = LookupPreponedQueue(state, h, allow_prep); q != nullptr) {
          return scalar(Logic4::FromU64(32, q->elems.size() * q->elem_width, true));
        }
      } else if (hk == ir::HvlKind::kDynArray) {
        const auto h = static_cast<uint32_t>(a.logic.ToU64().value_or(0));
        if (const auto* da = LookupPreponedDynArray(state, h, allow_prep); da != nullptr) {
          return scalar(Logic4::FromU64(32, da->elems.size() * da->elem_width, true));
        }
      }
      return scalar(Logic4::FromU64(32, a.logic.Width(), true));
    }
    case ir::SysFuncKind::kOneHot:
    case ir::SysFuncKind::kOneHot0:
    case ir::SysFuncKind::kCountOnes: {
      if (node.args.empty()) {
        return EvalVal{.runtime_hvl_kind = ir::HvlKind::kNone};
      }
      const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
      uint32_t ones = 0;
      for (uint32_t b = 0; b < a.logic.Width(); ++b) {
        if (a.logic.Bit(b) == Bit4::kOne) {
          ++ones;
        }
      }
      if (node.kind == ir::SysFuncKind::kCountOnes) {
        return scalar(Logic4::FromU64(32, ones, true));
      }
      const bool ok = (node.kind == ir::SysFuncKind::kOneHot) ? (ones == 1u) : (ones <= 1u);
      return scalar(Bool1(ok));
    }
    case ir::SysFuncKind::kCountBits: {
      if (node.args.size() < 2u) {
        return scalar(Logic4::Zero(32, true));
      }
      const EvalVal val = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
      std::array<bool, 4> match{false, false, false, false};
      for (size_t ci = 1u; ci < node.args.size(); ++ci) {
        const EvalVal cb = EvalExpr(design, state, *node.args[ci], locals, now, rec_depth);
        match[static_cast<size_t>(cb.logic.Bit(0))] = true;
      }
      uint32_t cnt = 0;
      for (uint32_t b = 0; b < val.logic.Width(); ++b) {
        if (match[static_cast<size_t>(val.logic.Bit(b))]) {
          ++cnt;
        }
      }
      return scalar(Logic4::FromU64(32, cnt, true));
    }
    case ir::SysFuncKind::kIsUnknown: {
      if (node.args.empty()) {
        return scalar(Bool1(false));
      }
      const EvalVal a = EvalExpr(design, state, *node.args[0], locals, now, rec_depth);
      return scalar(Bool1(!a.logic.IsKnown()));
    }
    case ir::SysFuncKind::kSformatf: {
      std::string formatted = FormatDisplayArgs(design, state, node.args, locals, now);
      return EvalVal{.is_string = true,
                     .logic = Logic4::Zero(1),
                     .str = std::move(formatted),
                     .runtime_hvl_kind = ir::HvlKind::kString};
    }
    case ir::SysFuncKind::kCast: {
      if (node.args.size() < 2u || node.arg_lvals.empty() || mut_state_for_calls_ == nullptr) {
        return scalar(Logic4::Zero(32, true));
      }
      const std::optional<ir::IrLvalue>& dst_opt = node.arg_lvals[0];
      if (!dst_opt.has_value()) {
        return scalar(Logic4::Zero(32, true));
      }
      const EvalVal src_v = EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
      std::vector<Logic4> fallback_locs = locals;
      std::vector<Logic4>& target_locs =
          (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
      const bool ok = PerformCheckedCast(
          design, *mut_state_for_calls_, *dst_opt, src_v.logic,
          src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt, target_locs,
          now, current_proc_);
      return scalar(Logic4::FromU64(32, ok ? 1u : 0u, true));
    }
    case ir::SysFuncKind::kProcessSelf: {
      const uint64_t ph =
          current_proc_.IsValid() ? (static_cast<uint64_t>(current_proc_.raw) + 1u) : 0u;
      return EvalVal{.is_string = false,
                     .logic = Logic4::FromU64(64, ph, false),
                     .runtime_hvl_kind = ir::HvlKind::kProcess};
    }
    case ir::SysFuncKind::kFopen:
    case ir::SysFuncKind::kFseek:
    case ir::SysFuncKind::kFtell:
    case ir::SysFuncKind::kRewind:
    case ir::SysFuncKind::kFgetc:
    case ir::SysFuncKind::kUngetc:
    case ir::SysFuncKind::kFeof:
    case ir::SysFuncKind::kFgets:
    case ir::SysFuncKind::kFread:
    case ir::SysFuncKind::kFerror:
      return EvalFileIoSysFunc(design, state, node, locals, now, rec_depth);
    case ir::SysFuncKind::kCoverageGet:
    case ir::SysFuncKind::kCoverageGetMax:
    case ir::SysFuncKind::kCoverageControl:
    case ir::SysFuncKind::kCoverageSave:
    case ir::SysFuncKind::kCoverageMerge: {
      // §20.14 code metrics are separate from functional covergroup UCIS data.
      std::string target;
      std::array<int32_t, 4> values{};
      for (size_t i = 0; i < node.args.size() && i < values.size(); ++i) {
        const auto v = EvalExpr(design, state, *node.args[i], locals, now, rec_depth + 1);
        if (i + 1 == node.args.size()) {
          target = v.str;
        }
        values[i] = static_cast<int32_t>(v.logic.ToU64().value_or(0));
      }
      const bool control = node.kind == ir::SysFuncKind::kCoverageControl;
      const bool db = node.kind == ir::SysFuncKind::kCoverageSave ||
                      node.kind == ir::SysFuncKind::kCoverageMerge;
      const int32_t metric = values[control ? 1 : 0];
      const int32_t scope = values[control ? 2 : 1];
      const bool invalid = db || metric < 20 || metric > 23 || (scope != 10 && scope != 11) ||
                           (control && (values[0] < 0 || values[0] > 3));
      const auto status = [](int32_t rc) {
        return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, rc, true)};
      };
      if (invalid) {
        return status(-1);
      }
      if (!owner_kernel_ || !owner_kernel_->code_cov_) {
        return status(0);
      }
      const auto report = owner_kernel_->code_cov_->BuildReport();
      const auto selected = [&](const std::string& path) {
        if (target == "$root") {
          return true;
        }
        const auto sc = design.FindScope(path);
        if (!sc.has_value()) {
          return false;
        }
        for (auto id = *sc; id.IsValid();) {
          const auto& instance = design.scopes[id.Index()];
          if (instance.full_path == target || instance.module_name == target) {
            return true;
          }
          if (scope != 11) {
            break;
          }
          id = instance.parent;
        }
        return false;
      };
      uint64_t total = 0;
      uint64_t covered = 0;
      if (metric == 23) {
        for (const auto& item : report.toggles) {
          if (selected(item.scope)) {
            total += item.total_bins;
            covered += item.covered_bins;
          }
        }
      } else if (metric == 22) {
        for (const auto& item : report.lines) {
          if (selected(item.scope)) {
            ++total;
            if (item.hits) {
              ++covered;
            }
          }
        }
      } else if (metric == 21) {
        for (const auto& item : report.fsms) {
          if (selected(item.scope)) {
            total += item.total_states;
            covered += item.covered_states;
          }
        }
      }
      if (!total) {
        return status(0);
      }
      if (control) {
        return status(values[0] == 3 ? 1 : -1);
      }
      const uint64_t n = node.kind == ir::SysFuncKind::kCoverageGetMax ? total : covered;
      return status(n > INT32_MAX ? -2 : static_cast<int32_t>(n));
    }
    case ir::SysFuncKind::kSscanf:
    case ir::SysFuncKind::kFscanf: {
      if (node.args.size() < 2u) {
        return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, -1, true)};
      }
      auto input = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
      auto fmt_v = EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
      const auto scan_text = [](EvalVal& value) {
        if (!value.is_string) {
          if (!value.logic.IsKnown()) {
            return false;
          }
          const size_t bytes = (static_cast<size_t>(value.logic.Width()) + 7u) / 8u;
          const auto words = value.logic.ValWords();
          value.str.reserve(bytes);
          for (size_t i = bytes; i != 0; --i) {
            const size_t b = i - 1u;
            const char ch = static_cast<char>((words[b / 4u] >> (8u * (b % 4u))) & 0xffu);
            if (ch != 0 || !value.str.empty()) {
              value.str.push_back(ch);
            }
          }
        }
        std::ranges::replace(value.str, '\0', ' ');
        return true;
      };
      if (!scan_text(fmt_v) || (node.kind == ir::SysFuncKind::kSscanf && !scan_text(input))) {
        return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, -1, true)};
      }
      std::vector<Logic4> fallback_locs = locals;
      std::vector<Logic4>& target_locs =
          (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
      if (node.kind == ir::SysFuncKind::kSscanf) {
        std::istringstream stream(std::move(input.str));
        const int32_t n = ExecScan(design, stream, fmt_v.str, node.arg_lvals, 0u, target_locs, now);
        return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, n, true)};
      }
      const auto fd = static_cast<int32_t>(input.logic.Resize(32, true).ToU64().value_or(0));
      const int32_t n = ExecFscanfImpl(design, fd, fmt_v.str, node.arg_lvals, 2u, target_locs, now);
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, n, true)};
    }
    case ir::SysFuncKind::kGetCoverage: {
      double pct = 0.0;
      if (owner_kernel_ != nullptr && owner_kernel_->coverage_ != nullptr) {
        pct = owner_kernel_->coverage_->GetTotalCoverage();
      }
      return EvalVal{
          .is_string = false,
          .is_real = true,
          .real_val = pct,
          .logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(pct), false),
      };
    }
    case ir::SysFuncKind::kTestPlusargs: {
      if (node.args.empty() || owner_kernel_ == nullptr) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      const EvalVal pv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
      const bool matched = owner_kernel_->TestPlusarg(pv.str);
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, matched ? 1u : 0u, true)};
    }
    case ir::SysFuncKind::kValuePlusargs: {
      if (node.args.size() < 2u || owner_kernel_ == nullptr) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      const EvalVal fv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
      const ir::IrLvalue* dst_lv = nullptr;
      if (node.arg_lvals.size() >= 2u) {
        if (const std::optional<ir::IrLvalue>& opt = node.arg_lvals[1]; opt.has_value()) {
          dst_lv = &(*opt);
        }
      }
      const uint32_t w = (dst_lv != nullptr) ? dst_lv->width : 32u;
      const bool sg = (dst_lv != nullptr) ? dst_lv->is_signed : true;
      const auto parsed = owner_kernel_->ValuePlusarg(fv.str, w, sg);
      if (!parsed.has_value()) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      if (dst_lv != nullptr && mut_state_for_calls_ != nullptr) {
        EvalVal rhs_val{
            .is_string = parsed->is_string,
            .is_real = parsed->is_real,
            .real_val = parsed->real_val,
            .logic = parsed->bits,
            .str = parsed->str,
        };
        CoerceAssignRhs(design, *dst_lv, rhs_val);
        std::vector<Logic4> fallback_locs = locals;
        std::vector<Logic4>& target_locs =
            (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
        CommitBlockingLvalue(
            design, *mut_state_for_calls_, *dst_lv, rhs_val.logic, target_locs, now, current_proc_,
            rhs_val.is_string ? std::optional<std::string_view>(rhs_val.str) : std::nullopt);
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
    }
    case ir::SysFuncKind::kRandom:
    case ir::SysFuncKind::kUrandom: {
      uint64_t& rng =
          (node.kind == ir::SysFuncKind::kUrandom) ? ActivePrngState(current_proc_) : prng_state;
      if (node.kind == ir::SysFuncKind::kUrandom && !node.args.empty()) {
        const EvalVal sv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        const auto seed =
            static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
        ProcessSrandom(current_proc_, seed);
      }
      uint64_t z = (rng += 0x9E3779B97F4A7C15ULL);
      z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
      z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
      z = z ^ (z >> 31u);
      const bool is_signed = (node.kind == ir::SysFuncKind::kRandom);
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, z & 0xFFFF'FFFFu, is_signed)};
    }
    case ir::SysFuncKind::kUrandomRange: {
      uint64_t hi = 0;
      uint64_t lo = 0;
      if (!node.args.empty()) {
        hi = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                 .logic.ToU64()
                 .value_or(0);
      }
      if (node.args.size() >= 2u) {
        lo = EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1)
                 .logic.ToU64()
                 .value_or(0);
      }
      if (lo > hi) {
        std::swap(lo, hi);
      }
      uint64_t& rng = ActivePrngState(current_proc_);
      uint64_t z = (rng += 0x9E3779B97F4A7C15ULL);
      z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
      z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
      z = z ^ (z >> 31u);
      const uint64_t span = (hi - lo) + 1u;
      const uint64_t val = (span == 0u) ? z : (lo + (z % span));
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, val & 0xFFFF'FFFFu, false)};
    }
    case ir::SysFuncKind::kSampled:
    case ir::SysFuncKind::kPast:
    case ir::SysFuncKind::kRose:
    case ir::SysFuncKind::kFell:
    case ir::SysFuncKind::kStable:
    case ir::SysFuncKind::kChanged:
      return EvalSampledValueFunc(design, state, node, locals, now, rec_depth);
    case ir::SysFuncKind::kSeqTriggered: {
      bool matched_now = false;
      if (!node.args.empty() && node.args[0] != nullptr) {
        const EvalVal idv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        const auto mid = static_cast<uint32_t>(idv.logic.ToU64().value_or(UINT32_MAX));
        if (mid < sva_monitors.size()) {
          if (const auto mt = sva_monitors[mid].last_event_match_time;
              mt.has_value() && *mt == now) {
            matched_now = true;
          }
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(1, matched_now ? 1u : 0u, false)};
    }
    case ir::SysFuncKind::kTrBegin:
      return EvalTrBeginSysFunc(design, state, node, locals, now, rec_depth);
    case ir::SysFuncKind::kSystem: {
      int rc = 0;
      if (node.args.empty() || node.args[0] == nullptr) {
        rc = std::system(nullptr);
      } else {
        const EvalVal av = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
        if (ShouldHaltExecution()) {
          return scalar(Logic4::FromI64(32, -1, true));
        }
        const std::string cmd = av.is_string ? av.str : detail::UnpackBitsToString(av.logic);
        const int raw = std::system(cmd.c_str());
#ifndef _WIN32
        if (raw < 0) {
          rc = -1;
        } else if (WIFEXITED(raw)) {
          rc = WEXITSTATUS(raw);
        } else if (WIFSIGNALED(raw)) {
          rc = 128 + WTERMSIG(raw);
        } else {
          rc = -1;
        }
#else
        rc = raw;
#endif
      }
      return scalar(Logic4::FromI64(32, rc, true));
    }
    case ir::SysFuncKind::kRealtime:
    case ir::SysFuncKind::kItor:
    case ir::SysFuncKind::kRtoi:
    case ir::SysFuncKind::kRealToBits:
    case ir::SysFuncKind::kBitsToReal:
    case ir::SysFuncKind::kShortRealToBits:
    case ir::SysFuncKind::kBitsToShortReal:
    case ir::SysFuncKind::kSin:
    case ir::SysFuncKind::kCos:
    case ir::SysFuncKind::kTan:
    case ir::SysFuncKind::kAsin:
    case ir::SysFuncKind::kAcos:
    case ir::SysFuncKind::kAtan:
    case ir::SysFuncKind::kAtan2:
    case ir::SysFuncKind::kSinh:
    case ir::SysFuncKind::kCosh:
    case ir::SysFuncKind::kTanh:
    case ir::SysFuncKind::kAsinh:
    case ir::SysFuncKind::kAcosh:
    case ir::SysFuncKind::kAtanh:
    case ir::SysFuncKind::kExp:
    case ir::SysFuncKind::kLn:
    case ir::SysFuncKind::kLog10:
    case ir::SysFuncKind::kSqrt:
    case ir::SysFuncKind::kPow:
    case ir::SysFuncKind::kFloor:
    case ir::SysFuncKind::kCeil:
    case ir::SysFuncKind::kHypot:
    case ir::SysFuncKind::kDistUniform:
    case ir::SysFuncKind::kDistNormal:
    case ir::SysFuncKind::kDistExponential:
    case ir::SysFuncKind::kDistPoisson:
    case ir::SysFuncKind::kDistChiSquare:
    case ir::SysFuncKind::kDistT:
    case ir::SysFuncKind::kDistErlang:
      return EvalRnmSysFunc(design, state, node, locals, now, rec_depth);
  }
  return EvalVal{};
}

}  // namespace svpp::sim
