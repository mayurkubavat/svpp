// =============================================================================
// kernel_timescale_fmt.cpp — Mixed Timescales, `$printtimescale`, `$timeformat`, `%p`
// =============================================================================

/// @file kernel_timescale_fmt.cpp
/// @brief Mixed-timescale scaling, `$printtimescale`, `$timeformat`, and `%p` assignment-pattern
/// formatting.

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <string>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

std::string FormatTimescaleUnitStr(int32_t exp) {
  switch (exp) {
    case 2:
      return "100s";
    case 1:
      return "10s";
    case 0:
      return "1s";
    case -1:
      return "100ms";
    case -2:
      return "10ms";
    case -3:
      return "1ms";
    case -4:
      return "100us";
    case -5:
      return "10us";
    case -6:
      return "1us";
    case -7:
      return "100ns";
    case -8:
      return "10ns";
    case -9:
      return "1ns";
    case -10:
      return "100ps";
    case -11:
      return "10ps";
    case -12:
      return "1ps";
    case -13:
      return "100fs";
    case -14:
      return "10fs";
    case -15:
      return "1fs";
    default:
      return fmt::format("1e{}s", exp);
  }
}

std::string FormatEnumOrDecimal(const ir::SimDesign& design, std::optional<uint32_t> enum_id,
                                const Logic4& v) {
  if (enum_id.has_value() && *enum_id < design.enums.size()) {
    const ir::SimEnumDef& ed = design.enums[*enum_id];
    for (const auto& [mname, mval] : ed.members) {
      if (EvalCaseEq(v.Resize(ed.width, ed.is_signed), mval.Resize(ed.width, ed.is_signed), false)
              .IsTrue()) {
        return mname;
      }
    }
  }
  return FormatDecimal(v, true);
}

}  // namespace

std::string Kernel::Impl::FormatStructFields(const ir::SimDesign& design, const Logic4& val,
                                             const std::vector<ir::PrintFieldInfo>& fields) const {
  std::string out = "'{";
  for (size_t i = 0; i < fields.size(); ++i) {
    if (i > 0u) {
      out += ", ";
    }
    const auto& f = fields[i];
    out += f.name;
    out.push_back(':');
    if (f.is_void || f.width == 0u) {
      out += "void";
      continue;
    }
    const Logic4 slice = ExtractSlice(val, f.lsb_offset, f.width, f.is_signed);
    if (!f.sub_fields.empty()) {
      out += FormatStructFields(design, slice, f.sub_fields);
    } else if (f.is_real) {
      const auto dv = std::bit_cast<double>(slice.Resize(64, false).ToU64().value_or(0));
      out += FormatRealDisplay(dv, 'g', false, 0, false, 0);
    } else if (f.is_string) {
      const uint64_t sid = slice.Resize(64, false).ToU64().value_or(0);
      out += fmt::format("\"{}\"", LookupLocalString(sid));
    } else {
      out += FormatEnumOrDecimal(design, f.enum_id, slice);
    }
  }
  out.push_back('}');
  return out;
}

ScopeId Kernel::Impl::ActiveScopeId(const ir::SimDesign& design) const noexcept {
  if (current_scope_override_.IsValid()) {
    return current_scope_override_;
  }
  if (current_proc_.IsValid()) {
    if (current_proc_.Index() < procs.size() &&
        procs[current_proc_.Index()].owner_scope.IsValid()) {
      return procs[current_proc_.Index()].owner_scope;
    }
    ProcessId cur = current_proc_;
    for (uint32_t hop = 0; hop < 64u && cur.IsValid(); ++hop) {
      if (cur.Index() < design.processes.size()) {
        return design.processes[cur.Index()].scope;
      }
      if (cur.Index() >= procs.size()) {
        break;
      }
      const ProcessId par = procs[cur.Index()].parent_proc;
      if (!par.IsValid() || par == cur) {
        break;
      }
      cur = par;
    }
  }
  return design.scopes.empty() ? ScopeId::Invalid() : design.scopes[0].id;
}

ir::TimescaleInfo Kernel::Impl::ActiveTimescale(const ir::SimDesign& design) const noexcept {
  if (current_subprogram_id_.has_value() && *current_subprogram_id_ < design.subprograms.size() &&
      design.subprograms[*current_subprogram_id_].has_timescale) {
    return design.subprograms[*current_subprogram_id_].timescale;
  }
  const ScopeId sid = ActiveScopeId(design);
  if (sid.IsValid() && sid.Index() < design.scopes.size() &&
      design.scopes[sid.Index()].has_timescale) {
    return design.scopes[sid.Index()].timescale;
  }
  return design.timescale;
}

uint64_t Kernel::Impl::ScaleDelayToTicks(const ir::SimDesign& design, const EvalVal& dv,
                                         bool is_step) const noexcept {
  if (is_step) {
    return 1u;
  }
  const ir::TimescaleInfo ts = ActiveTimescale(design);
  const int32_t global_prec = design.timescale.precision_exp;
  const uint64_t scope_steps_per_unit = ts.TicksPerUnit();
  const uint64_t global_ticks_per_step = ts.GlobalTicksPerPrecisionStep(global_prec);
  const uint64_t global_ticks_per_unit = ts.GlobalTicksPerUnit(global_prec);

  if (dv.is_real) {
    if (!std::isfinite(dv.real_val) || dv.real_val <= 0.0) {
      return 0u;
    }
    const double raw_steps = dv.real_val * static_cast<double>(scope_steps_per_unit);
    if (!std::isfinite(raw_steps) || raw_steps <= 0.0) {
      return 0u;
    }
    constexpr double kMaxSafeI64 = 9.0e18;
    if (raw_steps >= kMaxSafeI64) {
      return std::numeric_limits<uint64_t>::max();
    }
    const uint64_t scope_steps = detail::SafeDoubleToU64(raw_steps);
    if (scope_steps == 0u) {
      return 0u;
    }
    return (scope_steps <= std::numeric_limits<uint64_t>::max() / global_ticks_per_step)
               ? (scope_steps * global_ticks_per_step)
               : std::numeric_limits<uint64_t>::max();
  }
  const uint64_t raw = dv.logic.ToU64().value_or(0);
  if (raw == 0u) {
    return 0u;
  }
  return (raw <= std::numeric_limits<uint64_t>::max() / global_ticks_per_unit)
             ? (raw * global_ticks_per_unit)
             : std::numeric_limits<uint64_t>::max();
}

uint64_t Kernel::Impl::ScaleTimeToScopeInt(const ir::SimDesign& design,
                                           uint64_t now) const noexcept {
  const ir::TimescaleInfo ts = ActiveTimescale(design);
  const uint64_t scale = ts.GlobalTicksPerUnit(design.timescale.precision_exp);
  if (scale <= 1u) {
    return now;
  }
  const uint64_t half = scale / 2u;
  return (now <= std::numeric_limits<uint64_t>::max() - half) ? ((now + half) / scale)
                                                              : (now / scale);
}

double Kernel::Impl::ScaleTimeToScopeReal(const ir::SimDesign& design,
                                          uint64_t now) const noexcept {
  const ir::TimescaleInfo ts = ActiveTimescale(design);
  const uint64_t scale = ts.GlobalTicksPerUnit(design.timescale.precision_exp);
  return (scale <= 1u) ? static_cast<double>(now)
                       : (static_cast<double>(now) / static_cast<double>(scale));
}

void Kernel::Impl::ExecTimeSysTask(const ir::SimDesign& design, const StateBuffer& state,
                                   const ir::TimeSysTaskIrStmt& stmt,
                                   const std::vector<Logic4>& locals, uint64_t now) {
  if (stmt.kind == ir::TimeSysTaskIrStmt::Kind::kSdfAnnotate) {
    ExecSdfAnnotate(design, owner_kernel_->state_, stmt, locals, now);
    return;
  }
  if (stmt.kind == ir::TimeSysTaskIrStmt::Kind::kPrintTimescale) {
    ScopeId sid = stmt.target_scope.IsValid() ? stmt.target_scope : ActiveScopeId(design);
    if (!sid.IsValid() && !design.scopes.empty()) {
      sid = design.scopes[0].id;
    }
    const ir::TimescaleInfo ts = (sid.IsValid() && sid.Index() < design.scopes.size() &&
                                  design.scopes[sid.Index()].has_timescale)
                                     ? design.scopes[sid.Index()].timescale
                                     : design.timescale;
    const std::string scope_name = (sid.IsValid() && sid.Index() < design.scopes.size())
                                       ? design.scopes[sid.Index()].full_path
                                       : "$root";
    EmitStdout(fmt::format("Time scale of ({}) is {} / {}\n", scope_name,
                           FormatTimescaleUnitStr(ts.unit_exp),
                           FormatTimescaleUnitStr(ts.precision_exp)));
    return;
  }

  time_format.configured = true;
  time_format.units_exp = design.timescale.precision_exp;
  time_format.prec_digits = 0;
  time_format.suffix.clear();
  time_format.min_width = 20;
  if (!stmt.args.empty() && stmt.args[0] != nullptr) {
    const EvalVal v = EvalExpr(design, state, *stmt.args[0], locals, now, 0);
    const auto u = static_cast<int32_t>(v.logic.Resize(32, true).ToU64().value_or(0));
    time_format.units_exp = std::clamp(u, -15, 0);
  }
  if (stmt.args.size() >= 2u && stmt.args[1] != nullptr) {
    const EvalVal v = EvalExpr(design, state, *stmt.args[1], locals, now, 0);
    const auto p = static_cast<int32_t>(v.logic.Resize(32, true).ToU64().value_or(0));
    time_format.prec_digits = static_cast<uint32_t>(std::clamp(p, 0, 15));
  }
  if (stmt.args.size() >= 3u && stmt.args[2] != nullptr) {
    const EvalVal v = EvalExpr(design, state, *stmt.args[2], locals, now, 0);
    time_format.suffix = v.str;
  }
  if (stmt.args.size() >= 4u && stmt.args[3] != nullptr) {
    const EvalVal v = EvalExpr(design, state, *stmt.args[3], locals, now, 0);
    const auto w = static_cast<int32_t>(v.logic.Resize(32, true).ToU64().value_or(20));
    time_format.min_width = static_cast<uint32_t>(std::clamp(w, 0, 256));
  }
}

std::string Kernel::Impl::FormatTimeDisplay(const ir::SimDesign& design, const EvalVal& arg,
                                            uint64_t now, bool has_width, uint32_t field_width,
                                            bool has_prec, uint32_t prec) const {
  if (!time_format.configured) {
    if (arg.is_real) {
      return FormatRealDisplay(arg.real_val, 'g', has_width, field_width, has_prec, prec);
    }
    const uint64_t tv = arg.logic.ToU64().value_or(now);
    return fmt::format("{}", tv);
  }

  const ir::TimescaleInfo ts = ActiveTimescale(design);
  double val = arg.is_real ? arg.real_val : static_cast<double>(arg.logic.ToU64().value_or(now));
  const int32_t exp_diff = ts.unit_exp - time_format.units_exp;
  if (exp_diff > 0) {
    for (int32_t i = 0; i < exp_diff; ++i) {
      val *= 10.0;
    }
  } else if (exp_diff < 0) {
    for (int32_t i = 0; i < -exp_diff; ++i) {
      val *= 0.1;
    }
  }
  std::string body = fmt::format("{:.{}f}{}", val, time_format.prec_digits, time_format.suffix);
  const uint32_t target_w = has_width ? field_width : time_format.min_width;
  if (target_w > 0u && body.size() < target_w) {
    body.insert(0, target_w - body.size(), ' ');
  }
  return body;
}

std::string Kernel::Impl::FormatPercentP(const ir::SimDesign& design, const StateBuffer& state,
                                         const ir::IrExpr& source, const EvalVal& arg,
                                         bool zero_width) const {
  const auto& info = source.format_print;
  if (info == nullptr) {
    if (arg.is_string) {
      return fmt::format("\"{}\"", arg.str);
    }
    if (arg.is_real) {
      return FormatRealDisplay(arg.real_val, 'g', false, 0, false, 0);
    }
    return FormatDecimal(arg.logic, zero_width);
  }

  switch (info->kind) {
    case ir::FormatPrintInfo::Kind::kTaggedUnion: {
      const auto tag = ExtractSlice(arg.logic, info->tag_lsb, info->tag_width, false).ToU64();
      if (!tag || *tag >= info->members.size()) {
        return "x";
      }
      const auto& field = info->members[*tag];
      std::string out = "'{" + field.name;
      if (!field.is_void && field.width != 0u) {
        const auto payload =
            ExtractSlice(arg.logic, field.lsb_offset, field.width, field.is_signed);
        out.push_back(':');
        if (!field.sub_fields.empty()) {
          out += FormatStructFields(design, payload, field.sub_fields);
        } else {
          out += FormatDecimal(payload, true);
        }
      }
      out.push_back('}');
      return out;
    }
    case ir::FormatPrintInfo::Kind::kStruct:
      return FormatStructFields(design, arg.logic, info->members);
    case ir::FormatPrintInfo::Kind::kEnum:
      return FormatEnumOrDecimal(design, info->enum_id, arg.logic);
    case ir::FormatPrintInfo::Kind::kFixedArray: {
      if (!info->array_id.IsValid() || info->array_id.Index() >= design.arrays.size()) {
        return "'{}";
      }
      const ir::SimArray& arr = design.arrays[info->array_id.Index()];
      auto fmt_elem = [&](const Logic4& v) -> std::string {
        if (!info->members.empty()) {
          return FormatStructFields(design, v, info->members);
        }
        if (info->elem_is_real) {
          const auto dv = std::bit_cast<double>(v.Resize(64, false).ToU64().value_or(0));
          return FormatRealDisplay(dv, 'g', false, 0, false, 0);
        }
        return FormatEnumOrDecimal(design, info->elem_enum_id, v);
      };
      if (arr.dims.size() == 2u) {
        const uint32_t rows = arr.dims[0].count;
        const uint32_t cols = arr.dims[1].count;
        std::string out = "'{";
        for (uint32_t r = 0; r < rows; ++r) {
          if (r > 0u) {
            out += ", ";
          }
          out += "'{";
          for (uint32_t c = 0; c < cols; ++c) {
            if (c > 0u) {
              out += ", ";
            }
            const Logic4 v = ReadArrayElemWithOverlay(state, info->array_id, r * cols + c)
                                 .value_or(Logic4::AllX(arr.elem_width, arr.elem_signed));
            out += fmt_elem(v);
          }
          out.push_back('}');
        }
        out.push_back('}');
        return out;
      }
      std::string out = "'{";
      for (uint32_t i = 0; i < arr.total_elems; ++i) {
        if (i > 0u) {
          out += ", ";
        }
        const Logic4 v = ReadArrayElemWithOverlay(state, info->array_id, i)
                             .value_or(Logic4::AllX(arr.elem_width, arr.elem_signed));
        out += fmt_elem(v);
      }
      out.push_back('}');
      return out;
    }
    case ir::FormatPrintInfo::Kind::kHvlContainer: {
      const auto h = static_cast<uint32_t>(arg.logic.ToU64().value_or(0));
      auto fmt_hvl_val = [&](const HvlValue& hv) -> std::string {
        if (info->elem_is_string) {
          return fmt::format("\"{}\"", hv.str);
        }
        if (info->elem_is_real) {
          const auto dv = std::bit_cast<double>(hv.bits.Resize(64, false).ToU64().value_or(0));
          return FormatRealDisplay(dv, 'g', false, 0, false, 0);
        }
        return FormatEnumOrDecimal(design, info->elem_enum_id, hv.bits);
      };
      if (info->hvl_kind == ir::HvlKind::kQueue) {
        const auto* q = hvl_heap.GetQueue(h);
        if (q == nullptr) {
          return "'{}";
        }
        std::string out = "'{";
        for (size_t i = 0; i < q->elems.size(); ++i) {
          if (i > 0u) {
            out += ", ";
          }
          out += fmt_hvl_val(q->elems[i]);
        }
        out.push_back('}');
        return out;
      }
      if (info->hvl_kind == ir::HvlKind::kDynArray) {
        const auto* da = hvl_heap.GetDynArray(h);
        if (da == nullptr) {
          return "'{}";
        }
        std::string out = "'{";
        for (size_t i = 0; i < da->elems.size(); ++i) {
          if (i > 0u) {
            out += ", ";
          }
          out += fmt_hvl_val(da->elems[i]);
        }
        out.push_back('}');
        return out;
      }
      if (info->hvl_kind == ir::HvlKind::kAssocArray) {
        const auto* aa = hvl_heap.GetAssocArray(h);
        if (aa == nullptr) {
          return "'{}";
        }
        std::string out = "'{";
        bool first = true;
        if (aa->key_is_string) {
          for (const auto& [k, v] : aa->str_map) {
            if (!first) {
              out += ", ";
            }
            first = false;
            out += fmt::format("\"{}\":{}", k, fmt_hvl_val(v));
          }
        } else {
          for (const auto& [k, v] : aa->int_map) {
            if (!first) {
              out += ", ";
            }
            first = false;
            out += fmt::format("{}:{}", k, fmt_hvl_val(v));
          }
        }
        out.push_back('}');
        return out;
      }
      return "'{}";
    }
  }
  return FormatDecimal(arg.logic, zero_width);
}

}  // namespace svpp::sim
