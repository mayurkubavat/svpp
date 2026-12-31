// =============================================================================
// kernel_systasks.cpp — Combinational Fallback Evaluation & `$display` Formatter
// =============================================================================

/// @file kernel_systasks.cpp
/// @brief Implements fallback combinational gate/continuous-assign evaluation
///        (`EvalGateOutput`, `EvalCombinationalIntoLog`) and IEEE 1800-2023
///        §21.2 `$display`/`$write`/`$strobe`/`$sformatf` format expansion.

#include <fmt/format.h>

#include <bit>
#include <cctype>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Logic4 Kernel::Impl::EvalGateOutput(const ir::SimDesign& design, const StateBuffer& state,
                                    const ir::GateEvalSpec& spec, uint64_t now) {
  const std::vector<Logic4> empty_locals;
  const EvalVal d = EvalExpr(design, state, *spec.data_expr, empty_locals, now, 0);
  const uint32_t w = spec.width;

  if (spec.kind == ir::SimGateKind::kBufif1 || spec.kind == ir::SimGateKind::kBufif0 ||
      spec.kind == ir::SimGateKind::kNotif1 || spec.kind == ir::SimGateKind::kNotif0) {
    const EvalVal c = EvalExpr(design, state, *spec.ctrl_expr, empty_locals, now, 0);
    const bool inv_d =
        (spec.kind == ir::SimGateKind::kNotif1 || spec.kind == ir::SimGateKind::kNotif0);
    const bool inv_e =
        (spec.kind == ir::SimGateKind::kBufif0 || spec.kind == ir::SimGateKind::kNotif0);
    const bool broadcast_ctrl = (c.logic.Width() == 1u && w > 1u);
    Logic4 out(w, false);
    for (uint32_t b = 0; b < w; ++b) {
      const Bit4 db = (b < d.logic.Width()) ? d.logic.Bit(b) : Bit4::kZero;
      const Bit4 eb =
          broadcast_ctrl ? c.logic.Bit(0) : ((b < c.logic.Width()) ? c.logic.Bit(b) : Bit4::kZero);
      out.SetBit(b, EvalTriBufBit(db, eb, inv_d, inv_e));
    }
    return out;
  }

  if (spec.kind == ir::SimGateKind::kBuf) {
    return d.logic.Resize(w, false);
  }
  if (spec.kind == ir::SimGateKind::kNot) {
    return d.logic.Resize(w, false).BitNot();
  }

  Logic4 acc = d.logic.Resize(w, false);
  for (const ir::IrExprPtr& ex : spec.extra_inputs) {
    const Logic4 ev = EvalExpr(design, state, *ex, empty_locals, now, 0).logic.Resize(w, false);
    switch (spec.kind) {
      case ir::SimGateKind::kAnd:
      case ir::SimGateKind::kNand:
        acc = acc.BitAnd(ev);
        break;
      case ir::SimGateKind::kOr:
      case ir::SimGateKind::kNor:
        acc = acc.BitOr(ev);
        break;
      case ir::SimGateKind::kXor:
      case ir::SimGateKind::kXnor:
        acc = acc.BitXor(ev);
        break;
      default:
        break;
    }
  }
  if (spec.kind == ir::SimGateKind::kNand || spec.kind == ir::SimGateKind::kNor ||
      spec.kind == ir::SimGateKind::kXnor) {
    acc = acc.BitNot();
  }
  return acc;
}

void Kernel::Impl::EvalCombinationalIntoLog(const ir::SimDesign& design, const StateBuffer& state,
                                            const ir::SimProcess& proc, uint64_t now,
                                            SimWriteLog& log) {
  const std::vector<Logic4> empty_locals;
  if (proc.kind == ir::SimProcessKind::kGatePrimitive && proc.gate_spec.has_value()) {
    const ir::GateEvalSpec& spec = *proc.gate_spec;
    Logic4 val = EvalGateOutput(design, state, spec, now);
    if (spec.net_target.has_value()) {
      log.net_writes.push_back(SimWriteLog::NetDriverWrite{
          .proc = proc.id,
          .net = spec.net_target->net,
          .driver = spec.net_target->driver,
          .value = std::move(val),
      });
    } else if (spec.direct_target.has_value()) {
      if (const auto* sl = std::get_if<ir::SignalLval>(&spec.direct_target->target);
          sl != nullptr) {
        std::optional<int64_t> slice_lsb;
        uint32_t slice_w = 0;
        Logic4 write_val = std::move(val);
        if (sl->slice.has_value()) {
          const uint32_t sig_w = design.signals[sl->signal.Index()].width;
          const ResolvedBitSlice r =
              ResolveBitSliceChain(*sl->slice, sig_w, [&](const ir::IrExpr& e) {
                return EvalExpr(design, state, e, empty_locals, now, 0).logic;
              });
          if (r.unknown) {
            return;
          }
          const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
          if (!cl.has_value()) {
            return;
          }
          if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
            write_val = ExtractSlice(write_val.Resize(r.width, false), cl->src_bit_offset,
                                     cl->write_width, false);
          }
          slice_lsb = static_cast<int64_t>(cl->dst_bit_offset);
          slice_w = cl->write_width;
        }
        log.direct_writes.push_back(SimWriteLog::DirectWrite{
            .proc = proc.id,
            .sig = sl->signal,
            .slice_lsb = slice_lsb,
            .slice_width = slice_w,
            .value = std::move(write_val),
        });
      }
    }
    return;
  }

  if (proc.kind == ir::SimProcessKind::kContinuousAssign) {
    const ScopedTemplateContext tmpl_guard(*this, design, proc);
    const ProcessId saved_proc = current_proc_;
    current_proc_ = proc.id;
    struct ProcGuard {
      ProcessId& cur;
      ProcessId saved;
      ~ProcGuard() noexcept { cur = saved; }
    } proc_guard{current_proc_, saved_proc};
    if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
      owner_kernel_->code_cov_->RecordLineHit(proc.scope, proc.loc);
    }
    const ir::IrExpr* cont_rhs = design.ProcessContRhs(proc);
    const ir::IrStmt* pbody = design.ProcessBody(proc);
    if (proc.cont_net_target.has_value() && cont_rhs != nullptr) {
      EvalVal rv =
          EvalExpr(design, state, *cont_rhs, empty_locals, now, 0, proc.cont_net_target->width);
      const ir::SimNet& target_net = design.nets[proc.cont_net_target->net.Index()];
      if (target_net.is_real && !rv.is_real) {
        const double dv = EvalValAsDouble(rv);
        rv.logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
      }
      log.net_writes.push_back(SimWriteLog::NetDriverWrite{
          .proc = proc.id,
          .net = proc.cont_net_target->net,
          .driver = proc.cont_net_target->driver,
          .value = std::move(rv.logic),
      });
    } else if (pbody != nullptr) {
      if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&pbody->node); asgn != nullptr) {
        EvalVal rv = EvalExpr(design, state, *asgn->rhs, empty_locals, now, 0, asgn->lhs.width);
        CoerceAssignRhs(design, asgn->lhs, rv);
        if (const auto* sl = std::get_if<ir::SignalLval>(&asgn->lhs.target); sl != nullptr) {
          const SignalId rs = ResolveActiveSignal(sl->signal);
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          Logic4 write_val = std::move(rv.logic);
          if (sl->slice.has_value()) {
            const uint32_t sig_w = design.signals[rs.Index()].width;
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*sl->slice, sig_w, [&](const ir::IrExpr& e) {
                  return EvalExpr(design, state, e, empty_locals, now, 0).logic;
                });
            if (r.unknown) {
              return;
            }
            const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
            if (!cl.has_value()) {
              return;
            }
            if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
              write_val = ExtractSlice(write_val.Resize(r.width, false), cl->src_bit_offset,
                                       cl->write_width, false);
            }
            slice_lsb = static_cast<int64_t>(cl->dst_bit_offset);
            slice_w = cl->write_width;
          }
          log.direct_writes.push_back(SimWriteLog::DirectWrite{
              .proc = proc.id,
              .sig = rs,
              .slice_lsb = slice_lsb,
              .slice_width = slice_w,
              .value = std::move(write_val),
          });
        } else if (const auto* al = ir::GetBoxedIf<ir::ArrayLval>(asgn->lhs.target);
                   al != nullptr) {
          const ArrayId ra = ResolveActiveArray(al->array);
          const ir::SimArray& arr = design.arrays[ra.Index()];
          const auto lin =
              EvalArrayLinearIndex(design, state, arr, al->indices, empty_locals, now, 0);
          if (lin.has_value()) {
            std::optional<int64_t> slice_lsb;
            uint32_t slice_w = 0;
            Logic4 write_val = std::move(rv.logic);
            if (al->slice.has_value()) {
              const ResolvedBitSlice r =
                  ResolveBitSliceChain(*al->slice, arr.elem_width, [&](const ir::IrExpr& e) {
                    return EvalExpr(design, state, e, empty_locals, now, 0).logic;
                  });
              if (r.unknown) {
                return;
              }
              const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
              if (!cl.has_value()) {
                return;
              }
              if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
                write_val = ExtractSlice(write_val.Resize(r.width, false), cl->src_bit_offset,
                                         cl->write_width, false);
              }
              slice_lsb = static_cast<int64_t>(cl->dst_bit_offset);
              slice_w = cl->write_width;
            }
            log.array_writes.push_back(SimWriteLog::ArrayWrite{
                .proc = proc.id,
                .arr = ra,
                .linear_idx = *lin,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = std::move(write_val),
            });
          }
        }
      }
    }
  }
}

namespace {

// IEEE 1800-2023 §21.2.1.2 & Table 21-3 octal formatting (3-bit groups, x/X/z/Z).
std::string FormatOctal(const Logic4& v, bool trim_zeros) {
  const uint32_t digits = std::max<uint32_t>(1u, (v.Width() + 2u) / 3u);
  std::string s;
  s.reserve(digits);
  for (uint32_t n = digits; n-- > 0;) {
    uint32_t val = 0;
    uint32_t x_cnt = 0;
    uint32_t z_cnt = 0;
    uint32_t active = 0;
    for (uint32_t b = 0; b < 3u; ++b) {
      const uint32_t bit_idx = n * 3u + b;
      if (bit_idx >= v.Width()) {
        continue;
      }
      ++active;
      const Bit4 bit = v.Bit(bit_idx);
      if (bit == Bit4::kOne)
        val |= (1u << b);
      else if (bit == Bit4::kX)
        ++x_cnt;
      else if (bit == Bit4::kZ)
        ++z_cnt;
    }
    if (x_cnt > 0u) {
      s.push_back((x_cnt == active) ? 'x' : 'X');
    } else if (z_cnt > 0u) {
      s.push_back((z_cnt == active) ? 'z' : 'Z');
    } else {
      s.push_back(static_cast<char>('0' + val));
    }
  }
  if (!trim_zeros) {
    return s;
  }
  size_t pos = 0;
  while (pos + 1u < s.size() && s[pos] == '0') {
    ++pos;
  }
  return s.substr(pos);
}

// IEEE 1800-2023 §21.2.1.4 unformatted 2-state (`%u`/`%U`) and 4-state (`%z`/`%Z`) binary data.
void AppendLittleEndianU32(std::string& out, uint32_t word) {
  out.push_back(static_cast<char>(word & 0xFFu));
  out.push_back(static_cast<char>((word >> 8u) & 0xFFu));
  out.push_back(static_cast<char>((word >> 16u) & 0xFFu));
  out.push_back(static_cast<char>((word >> 24u) & 0xFFu));
}

void AppendUnformattedBinary(std::string& out, const Logic4& v, bool four_state) {
  const uint32_t words = std::max<uint32_t>(1u, (v.Width() + 31u) / 32u);
  for (uint32_t w = 0u; w < words; ++w) {
    uint32_t aval = 0u;
    uint32_t bval = 0u;
    for (uint32_t b = 0u; b < 32u; ++b) {
      const uint32_t idx = w * 32u + b;
      if (idx >= v.Width()) {
        break;
      }
      const Bit4 bit = v.Bit(idx);
      if (bit == Bit4::kOne) {
        aval |= (1u << b);
      } else if (four_state && bit == Bit4::kZ) {
        bval |= (1u << b);
      } else if (four_state && bit == Bit4::kX) {
        aval |= (1u << b);
        bval |= (1u << b);
      }
    }
    AppendLittleEndianU32(out, aval);
    if (four_state) {
      AppendLittleEndianU32(out, bval);
    }
  }
}

// IEEE 1800-2023 §21.2.1.7. The low byte is the last character. A null byte
// occupies a space, except that an explicit field width strips leading nulls.
std::string FormatPackedString(const Logic4& value, bool trim) {
  const auto words = value.ValWords();
  const auto unknown = value.XzWords();
  const size_t bytes = (static_cast<size_t>(value.Width()) + 7u) / 8u;
  std::string text;
  text.reserve(bytes);
  for (size_t i = bytes; i != 0; --i) {
    const size_t byte = i - 1u;
    const size_t word = byte / 4u;
    const uint32_t known_bits = words[word] & ~unknown[word];
    const auto ch = static_cast<char>((known_bits >> (8u * (byte % 4u))) & 0xffu);
    if (ch == 0 && trim && text.empty()) {
      continue;
    }
    text.push_back(ch == 0 ? ' ' : ch);
  }
  return text;
}

}  // namespace

std::string Kernel::Impl::FormatDisplayArgs(const ir::SimDesign& design, const StateBuffer& state,
                                            const std::vector<ir::IrExprPtr>& args,
                                            const std::vector<Logic4>& locals, uint64_t now) {
  std::string out;
  size_t i = 0;
  while (i < args.size()) {
    const EvalVal v = EvalExpr(design, state, *args[i], locals, now, 0);
    ++i;
    if (!v.is_string) {
      out += FormatDecimal(v.logic, false);
      continue;
    }
    const std::string_view fmt_str = v.str;
    size_t p = 0;
    while (p < fmt_str.size()) {
      if (fmt_str[p] != '%') {
        out.push_back(fmt_str[p++]);
        continue;
      }
      ++p;
      if (p < fmt_str.size() && fmt_str[p] == '%') {
        out.push_back('%');
        ++p;
        continue;
      }
      bool left_align = false;
      if (p < fmt_str.size() && fmt_str[p] == '-') {
        left_align = true;
        ++p;
      }
      bool has_width = false;
      bool leading_zero = false;
      uint32_t field_width = 0;
      bool has_prec = false;
      uint32_t prec = 6u;
      if (p < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[p])) != 0) {
        has_width = true;
        leading_zero = (!left_align && fmt_str[p] == '0');
        while (p < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[p])) != 0) {
          const auto d = static_cast<uint32_t>(fmt_str[p] - '0');
          if (field_width < 1024u) {
            field_width = field_width * 10u + d;
          }
          ++p;
        }
      }
      if (p < fmt_str.size() && fmt_str[p] == '.') {
        has_prec = true;
        prec = 0u;
        ++p;
        while (p < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[p])) != 0) {
          const auto d = static_cast<uint32_t>(fmt_str[p] - '0');
          if (prec < 64u) {
            prec = prec * 10u + d;
          }
          ++p;
        }
      }
      const bool zero_width = has_width && (field_width == 0u);
      auto apply_pad = [&](std::string s, bool is_decimal) -> std::string {
        if (!has_width || field_width == 0u || s.size() >= field_width) {
          return s;
        }
        const size_t pad_len = field_width - s.size();
        if (left_align) {
          return s + std::string(pad_len, ' ');
        }
        const char pad_ch = leading_zero ? '0' : (is_decimal ? ' ' : '0');
        if (pad_ch == '0' && !s.empty() && s[0] == '-') {
          return "-" + std::string(pad_len, '0') + s.substr(1);
        }
        return std::string(pad_len, pad_ch) + s;
      };
      if (p >= fmt_str.size()) {
        break;
      }
      const auto spec = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt_str[p++])));
      if (spec == 'm') {
        if (!current_subprogram_full_path_.empty()) {
          out += current_subprogram_full_path_;
        } else {
          const ScopeId sid = ActiveScopeId(design);
          if (sid.IsValid() && sid.Index() < design.scopes.size()) {
            out += design.scopes[sid.Index()].full_path;
          }
        }
        continue;
      }
      if (i >= args.size()) {
        break;
      }
      const auto& source = *args[i++];
      const EvalVal arg = EvalExpr(design, state, source, locals, now, 0);
      switch (spec) {
        case 'd':
          if (arg.is_real) {
            const double rounded = std::isfinite(arg.real_val) ? std::round(arg.real_val) : 0.0;
            out += apply_pad(rounded == 0.0 ? "0" : fmt::format("{:.0f}", rounded), true);
          } else {
            out += apply_pad(FormatDecimal(arg.logic, zero_width), true);
          }
          break;
        case 'h':
        case 'x':
          out += apply_pad(FormatHex(arg.logic, has_width), false);
          break;
        case 'o':
          out += apply_pad(FormatOctal(arg.logic, has_width), false);
          break;
        case 'b':
          out += apply_pad(FormatBinary(arg.logic, has_width), false);
          break;
        case 'u':
          AppendUnformattedBinary(out, arg.logic, /*four_state=*/false);
          break;
        case 'z':
          AppendUnformattedBinary(out, arg.logic, /*four_state=*/true);
          break;
        case 't':
          out += FormatTimeDisplay(design, arg, now, has_width, field_width, has_prec, prec);
          break;
        case 'f':
        case 'e':
        case 'g':
          out +=
              FormatRealDisplay(EvalValAsDouble(arg), spec, has_width, field_width, has_prec, prec);
          break;
        case 's': {
          const auto text = arg.is_string ? arg.str : FormatPackedString(arg.logic, has_width);
          if (left_align) {
            out += text;
            if (field_width > text.size()) {
              out.append(field_width - text.size(), ' ');
            }
          } else {
            if (field_width > text.size()) {
              out.append(field_width - text.size(), ' ');
            }
            out += text;
          }
          break;
        }
        case 'p':
          out += FormatPercentP(design, state, source, arg, zero_width);
          break;
        case 'c':
          out.push_back(static_cast<char>(arg.logic.ToU64().value_or(0) & 0xFFu));
          break;
        default:
          out += FormatDecimal(arg.logic, zero_width);
          break;
      }
    }
  }
  return out;
}

std::string Kernel::Impl::FormatSvCallStack(const ir::SimDesign& design) const {
  std::vector<SvCallFrame> frames;
  if (current_proc_.IsValid() && current_proc_.Index() < procs.size() &&
      procs[current_proc_.Index()].lifecycle == ProcLifecycle::kRunning) {
    for (const ExecFrame& f : procs[current_proc_.Index()].frames) {
      if (f.kind == ExecFrame::Kind::kTaskCall && f.subprogram_id < design.subprograms.size()) {
        const ir::SimSubprogram& sub = design.subprograms[f.subprogram_id];
        frames.push_back(SvCallFrame{.subprogram = sub.full_path, .call_loc = sub.loc});
      }
    }
  }
  for (const SvCallFrame& sf : sv_call_stack_) {
    frames.push_back(sf);
  }
  if (frames.empty()) {
    return {};
  }
  std::string out = "SV call stack:\n";
  const size_t limit = std::min<size_t>(frames.size(), kMaxSvCallStackDepth);
  for (size_t i = 0u; i < limit; ++i) {
    const SvCallFrame& fr = frames[frames.size() - 1u - i];
    std::string loc_str;
    if (fr.call_loc.IsKnown() && fr.call_loc.file > 0u && fr.call_loc.file <= design.files.size()) {
      loc_str = fmt::format(" ({}:{})", design.files[fr.call_loc.file - 1u].path, fr.call_loc.line);
    }
    out += fmt::format("  #{} {}{}\n", i, fr.subprogram, loc_str);
  }
  return out;
}

void Kernel::Impl::AttachSvCallStackIfNeeded(const ir::SimDesign& design, Error& err) const {
  if (err.code != ErrorCode::kRuntime || err.message.find("SV call stack:") != std::string::npos) {
    return;
  }
  std::string stack = FormatSvCallStack(design);
  if (stack.empty()) {
    return;
  }
  while (!stack.empty() && stack.back() == '\n') {
    stack.pop_back();
  }
  err.message += "\n";
  err.message += stack;
}

std::string Kernel::Impl::FormatDisplay(const ir::SimDesign& design, const StateBuffer& state,
                                        const ir::DisplayIrStmt& ds,
                                        const std::vector<Logic4>& locals, uint64_t now) {
  std::string out = FormatDisplayArgs(design, state, ds.args, locals, now);
  if (ds.kind != ir::DisplayKind::kWrite) {
    out.push_back('\n');
  }
  if (ds.kind == ir::DisplayKind::kFatal) {
    const std::string stack = FormatSvCallStack(design);
    if (!stack.empty()) {
      out += stack;
    }
  }
  return out;
}

std::span<const AssertionStats> Kernel::GetAssertionStats() const noexcept {
  return impl_->assertion_stats;
}

}  // namespace svpp::sim
