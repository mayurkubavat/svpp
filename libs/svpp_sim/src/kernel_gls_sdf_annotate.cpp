// =============================================================================
// kernel_gls_sdf_annotate.cpp — IEEE 1497-2001 SDF Annotator, §31.9 Solver & Waivers
// =============================================================================

/// @file kernel_gls_sdf_annotate.cpp
/// @brief IEEE 1497-2001 SDF delay/timing-check annotator and `$sdf_annotate` runtime.

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "kernel_internal.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/sim/gls_timing.hpp"

namespace svpp::sim {

namespace {

[[nodiscard]] int64_t RoundTicks(double v) noexcept {
  return detail::SafeDoubleToI64(v);
}

[[nodiscard]] ir::DelayTriplet ScaleTriplet(const ir::DelayTriplet& t, std::array<double, 3> sf,
                                            std::string_view scale_type) noexcept {
  const std::string st = base::ToUpperAscii(scale_type);
  ir::DelayTriplet out = t;
  auto pick = [&](const std::optional<double>& v, double factor) -> std::optional<double> {
    return v.has_value() ? std::optional<double>(*v * factor) : std::nullopt;
  };
  if (st == "FROM_MINIMUM") {
    const double base = t.Select(ir::MtmCorner::kMin);
    out.min_val = base * sf[0];
    out.typ_val = base * sf[1];
    out.max_val = base * sf[2];
  } else if (st == "FROM_TYPICAL") {
    const double base = t.Select(ir::MtmCorner::kTyp);
    out.min_val = base * sf[0];
    out.typ_val = base * sf[1];
    out.max_val = base * sf[2];
  } else if (st == "FROM_MAXIMUM") {
    const double base = t.Select(ir::MtmCorner::kMax);
    out.min_val = base * sf[0];
    out.typ_val = base * sf[1];
    out.max_val = base * sf[2];
  } else {
    out.min_val = pick(t.min_val, sf[0]);
    out.typ_val = pick(t.typ_val, sf[1]);
    out.max_val = pick(t.max_val, sf[2]);
  }
  return out;
}

[[nodiscard]] ir::DelayTuple ScaleTuple(const ir::DelayTuple& tup, std::array<double, 3> sf,
                                        std::string_view scale_type) {
  ir::DelayTuple out;
  out.values.reserve(tup.values.size());
  for (const ir::DelayTriplet& tri : tup.values) {
    out.values.push_back(ScaleTriplet(tri, sf, scale_type));
  }
  return out;
}

[[nodiscard]] ir::DelayTuple AddDelayTuples(const ir::DelayTuple& base, double base_scale,
                                            const ir::DelayTuple& inc, double inc_scale,
                                            ir::MtmCorner corner) {
  const size_t n = std::max({base.values.size(), inc.values.size(), size_t{1}});
  ir::DelayTuple out;
  out.values.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const double bv =
        base.Empty()
            ? 0.0
            : base.values[std::min(i, base.values.size() - 1u)].Select(corner) * base_scale;
    const double iv =
        inc.Empty() ? 0.0
                    : inc.values[std::min(i, inc.values.size() - 1u)].Select(corner) * inc_scale;
    out.values.push_back(ir::DelayTriplet::Single(bv + iv));
  }
  return out;
}

}  // namespace

std::vector<ScopeId> GlsTimingEngine::ResolveSdfInstanceScopes(std::string_view inst_path,
                                                               char divider, ScopeId root_scope,
                                                               bool is_wildcard) const {
  std::vector<ScopeId> result;
  if (design_.scopes.empty()) {
    return result;
  }
  const ScopeId base = (root_scope.IsValid() && root_scope.Index() < design_.scopes.size())
                           ? root_scope
                           : design_.scopes[0].id;

  // Empty `(INSTANCE)` targets `base` itself.
  if (inst_path.empty()) {
    result.push_back(base);
    return result;
  }

  // `(INSTANCE *)` targets `base` and all descendant scopes.
  if (is_wildcard || inst_path == "*") {
    std::vector<ScopeId> stack = {base};
    while (!stack.empty()) {
      const ScopeId cur = stack.back();
      stack.pop_back();
      result.push_back(cur);
      for (ScopeId ch : design_.scopes[cur.Index()].children) {
        stack.push_back(ch);
      }
    }
    return result;
  }

  const std::vector<std::string> segs = ir::SplitHierPath(inst_path, divider);
  if (segs.empty()) {
    return result;
  }

  auto walk_from = [&](ScopeId start_scope, size_t seg_start) {
    std::vector<ScopeId> frontier = {start_scope};
    for (size_t si = seg_start; si < segs.size() && !frontier.empty(); ++si) {
      std::vector<ScopeId> next;
      const std::string& pat = segs[si];
      const bool has_glob =
          (pat.find('*') != std::string::npos || pat.find('?') != std::string::npos);
      for (ScopeId cur : frontier) {
        for (ScopeId ch : design_.scopes[cur.Index()].children) {
          const std::string& cname = design_.scopes[ch.Index()].name;
          if (has_glob ? ir::GlobMatchHier(pat, cname) : (cname == pat)) {
            next.push_back(ch);
          }
        }
      }
      frontier = std::move(next);
    }
    for (ScopeId found : frontier) {
      if (std::ranges::find(result, found) == result.end()) {
        result.push_back(found);
      }
    }
  };

  // 1. Relative to `base` (`$sdf_annotate` 2nd arg).
  walk_from(base, 0u);

  // 2. If the first segment equals `base.name`, also allow matching starting at `base` (absolute).
  if (result.empty() && segs[0] == design_.scopes[base.Index()].name) {
    if (segs.size() == 1u) {
      result.push_back(base);
    } else {
      walk_from(base, 1u);
    }
  }

  // 3. Fallback: absolute from any root scope (`!parent.IsValid()`) when `base` differs.
  if (result.empty()) {
    for (const ir::SimScope& sc : design_.scopes) {
      if (sc.parent.IsValid() || sc.id == base || segs[0] != sc.name) {
        continue;
      }
      if (segs.size() == 1u) {
        result.push_back(sc.id);
      } else {
        walk_from(sc.id, 1u);
      }
    }
  }

  return result;
}

std::optional<SignalId> GlsTimingEngine::ResolveSdfPortSignal(ScopeId scope,
                                                              std::string_view port_raw) const {
  if (!scope.IsValid() || scope.Index() >= design_.scopes.size()) {
    return std::nullopt;
  }
  const std::string clean = ir::UnescapeIdent(port_raw);
  // Strip optional bit-select `[idx]` to match vector port signal cleanly.
  std::string base_name = clean;
  if (const size_t lb = clean.rfind('['); lb != std::string::npos && clean.back() == ']') {
    const std::string candidate = clean.substr(0, lb);
    // Prefer exact escaped name first (e.g. `\u_bus[0]`), then vector base name (`addr`).
    for (SignalId sid : design_.scopes[scope.Index()].signals) {
      if (design_.signals[sid.Index()].name == clean) {
        return sid;
      }
    }
    base_name = candidate;
  }
  for (SignalId sid : design_.scopes[scope.Index()].signals) {
    if (design_.signals[sid.Index()].name == clean ||
        design_.signals[sid.Index()].name == base_name) {
      return sid;
    }
  }
  // Fallback for `inout`-aliased ports bound onto parent physical nets via specify/tchk IR.
  for (const RuntimeSpecifyPath& rp : specify_paths_) {
    if (rp.ir.scope != scope) {
      continue;
    }
    if ((rp.ir.src_port == clean || rp.ir.src_port == base_name) && rp.ir.src_sig.IsValid()) {
      return rp.ir.src_sig;
    }
    if ((rp.ir.dst_port == clean || rp.ir.dst_port == base_name) && rp.ir.dst_sig.IsValid()) {
      return rp.ir.dst_sig;
    }
  }
  for (const RuntimeTimingCheck& rtc : timing_checks_) {
    if (rtc.ir.scope != scope) {
      continue;
    }
    if ((rtc.ir.ref_port == clean || rtc.ir.ref_port == base_name) && rtc.ir.ref_sig.IsValid()) {
      return rtc.ir.ref_sig;
    }
    if ((rtc.ir.data_port == clean || rtc.ir.data_port == base_name) && rtc.ir.data_sig.IsValid()) {
      return rtc.ir.data_sig;
    }
  }
  // Fallback for ports collapsed into `SimSignalAlias` on non-specify cells.
  const std::string& scope_path = design_.scopes[scope.Index()].full_path;
  if (auto alias_sig = design_.FindSignal(fmt::format("{}.{}", scope_path, clean));
      alias_sig.has_value()) {
    return alias_sig;
  }
  if (base_name != clean) {
    if (auto alias_sig = design_.FindSignal(fmt::format("{}.{}", scope_path, base_name));
        alias_sig.has_value()) {
      return alias_sig;
    }
  }
  return std::nullopt;
}

std::optional<SignalId> GlsTimingEngine::ResolveSdfInterconnectEndpoint(
    ScopeId base_scope, std::string_view endpoint_raw, char divider) const {
  const std::vector<std::string> segs = ir::SplitHierPath(endpoint_raw, divider);
  if (segs.empty()) {
    return std::nullopt;
  }
  if (segs.size() == 1u) {
    return ResolveSdfPortSignal(base_scope, segs[0]);
  }
  // All segments except last identify instance scope; last segment is port name.
  std::string inst_sub;
  for (size_t i = 0; i + 1u < segs.size(); ++i) {
    if (i > 0u) {
      inst_sub.push_back(divider);
    }
    inst_sub += segs[i];
  }
  const auto scopes = ResolveSdfInstanceScopes(inst_sub, divider, base_scope, false);
  for (ScopeId sc : scopes) {
    if (auto sig = ResolveSdfPortSignal(sc, segs.back()); sig.has_value()) {
      return sig;
    }
  }
  return std::nullopt;
}

Status GlsTimingEngine::AnnotateSdf(const ir::SdfFile& sdf, std::string_view sdf_label,
                                    ScopeId target_scope,
                                    std::optional<ir::MtmCorner> corner_override,
                                    std::array<double, 3> scale_factors,
                                    std::string_view scale_type, StateBuffer& state, uint64_t now) {
  (void)state;
  (void)now;
  ++stats_.sdf_files_annotated;

  const ir::MtmCorner eff_corner = corner_override.value_or(corner_);
  if (corner_override.has_value()) {
    corner_ = *corner_override;
  }

  // Convert SDF timescale seconds -> global simulation precision ticks.
  const double global_prec_s = std::pow(10.0, static_cast<double>(design_.timescale.precision_exp));
  const double sdf_unit_s = sdf.has_timescale
                                ? sdf.timescale_seconds
                                : std::pow(10.0, static_cast<double>(design_.timescale.unit_exp));
  const double sdf_to_ticks = sdf_unit_s / global_prec_s;

  const ScopeId root = (target_scope.IsValid() && target_scope.Index() < design_.scopes.size())
                           ? target_scope
                           : (!design_.scopes.empty() ? design_.scopes[0].id : ScopeId::Invalid());

  for (const ir::SdfCell& cell : sdf.cells) {
    const auto matched_scopes =
        ResolveSdfInstanceScopes(cell.instance, sdf.divider, root, cell.is_wildcard);

    if (matched_scopes.empty()) {
      diagnostics_.push_back(ir::SdfDiagnostic{
          .kind = ir::SdfDiagKind::kUnannotatedCell,
          .severity = ir::SdfDiagSeverity::kWarning,
          .sdf_file = std::string(sdf_label),
          .line = cell.line,
          .instance_path = cell.instance,
          .celltype = cell.celltype,
          .port_name = {},
          .message = fmt::format(
              "SDF unannotated cell: instance '{}' (CELLTYPE '{}') not found under scope '{}'",
              cell.instance, cell.celltype,
              root.IsValid() ? design_.scopes[root.Index()].full_path : "$root"),
      });
      continue;
    }

    for (ScopeId sc : matched_scopes) {
      const ir::SimScope& sim_sc = design_.scopes[sc.Index()];
      if (!cell.celltype.empty() && sim_sc.module_name != cell.celltype) {
        if (cell.is_wildcard || cell.instance.find('*') != std::string::npos) {
          continue;  // Wildcard filters to matching CELLTYPEs silently.
        }
        diagnostics_.push_back(ir::SdfDiagnostic{
            .kind = ir::SdfDiagKind::kCelltypeMismatch,
            .severity = ir::SdfDiagSeverity::kWarning,
            .sdf_file = std::string(sdf_label),
            .line = cell.line,
            .instance_path = sim_sc.full_path,
            .celltype = cell.celltype,
            .port_name = {},
            .message = fmt::format(
                "SDF CELLTYPE mismatch on '{}': SDF specifies '{}', design has module '{}'",
                sim_sc.full_path, cell.celltype, sim_sc.module_name),
        });
        continue;
      }

      ++stats_.sdf_cells_annotated;

      // 1. Annotate DELAY entries (`IOPATH`, `INTERCONNECT`, `PORT`, `NETDELAY`, `DEVICE`).
      for (const ir::SdfDelayEntry& de : cell.delays) {
        const ir::DelayTuple scaled = ScaleTuple(de.delays, scale_factors, scale_type);

        if (de.kind == ir::SdfDelayEntry::Kind::kIopath) {
          const auto src_sig = ResolveSdfPortSignal(sc, de.src.port);
          const auto dst_sig = ResolveSdfPortSignal(sc, de.dst.port);
          if (!src_sig.has_value() || !dst_sig.has_value()) {
            const std::string& missing = !src_sig.has_value() ? de.src.port : de.dst.port;
            diagnostics_.push_back(ir::SdfDiagnostic{
                .kind = ir::SdfDiagKind::kMissingPort,
                .severity = ir::SdfDiagSeverity::kWarning,
                .sdf_file = std::string(sdf_label),
                .line = de.line,
                .instance_path = sim_sc.full_path,
                .celltype = cell.celltype,
                .port_name = missing,
                .message = fmt::format("SDF IOPATH missing port '{}' on instance '{}' ({})",
                                       missing, sim_sc.full_path, sim_sc.module_name),
            });
            continue;
          }

          bool updated_existing = false;
          for (RuntimeSpecifyPath& rp : specify_paths_) {
            if (rp.ir.scope == sc && rp.ir.src_sig == *src_sig && rp.ir.dst_sig == *dst_sig) {
              if (de.src.edge != ir::GlsEdgeKind::kAny && rp.ir.src_edge != ir::GlsEdgeKind::kAny &&
                  rp.ir.src_edge != de.src.edge) {
                continue;
              }
              if (de.is_increment) {
                rp.active_delays = AddDelayTuples(rp.active_delays, rp.delay_scale, scaled,
                                                  sdf_to_ticks, eff_corner);
                rp.delay_scale = 1.0;
              } else {
                rp.active_delays = scaled;
                rp.delay_scale = sdf_to_ticks;
              }
              rp.has_sdf_override = true;
              updated_existing = true;
            }
          }
          if (!updated_existing) {
            ir::SpecifyPathIR sp;
            sp.scope = sc;
            sp.scope_path = sim_sc.full_path;
            sp.module_name = sim_sc.module_name;
            sp.src_port = ir::UnescapeIdent(de.src.port);
            sp.dst_port = ir::UnescapeIdent(de.dst.port);
            sp.src_sig = *src_sig;
            sp.dst_sig = *dst_sig;
            sp.src_edge = de.src.edge;
            sp.is_edge_sensitive = (de.src.edge != ir::GlsEdgeKind::kAny);
            sp.delays = scaled;
            sp.unit_to_precision_scale = sdf_to_ticks;
            specify_paths_.push_back(RuntimeSpecifyPath{
                .ir = std::move(sp),
                .active_delays = scaled,
                .delay_scale = sdf_to_ticks,
                .has_sdf_override = true,
            });
          }
          ++stats_.sdf_iopaths_annotated;
        } else if (de.kind == ir::SdfDelayEntry::Kind::kInterconnect) {
          const auto dst_sig = ResolveSdfInterconnectEndpoint(sc, de.dst.port, sdf.divider);
          if (!dst_sig.has_value()) {
            diagnostics_.push_back(ir::SdfDiagnostic{
                .kind = ir::SdfDiagKind::kMissingPort,
                .severity = ir::SdfDiagSeverity::kWarning,
                .sdf_file = std::string(sdf_label),
                .line = de.line,
                .instance_path = sim_sc.full_path,
                .celltype = cell.celltype,
                .port_name = de.dst.port,
                .message = fmt::format("SDF INTERCONNECT destination '{}' not found under '{}'",
                                       de.dst.port, sim_sc.full_path),
            });
            continue;
          }
          RuntimePortDelay& pd = port_delays_by_sig_[dst_sig->raw];
          pd.sig = *dst_sig;
          pd.scope = design_.signals[dst_sig->Index()].scope;
          if (de.is_increment && pd.has_interconnect) {
            pd.iopath_or_interconnect = AddDelayTuples(
                pd.iopath_or_interconnect, pd.interconnect_scale, scaled, sdf_to_ticks, eff_corner);
            pd.interconnect_scale = 1.0;
          } else {
            pd.iopath_or_interconnect = scaled;
            pd.interconnect_scale = sdf_to_ticks;
          }
          pd.has_interconnect = true;
          ++stats_.sdf_interconnects_annotated;
        } else if (de.kind == ir::SdfDelayEntry::Kind::kPort ||
                   de.kind == ir::SdfDelayEntry::Kind::kNetDelay) {
          const auto dst_sig = ResolveSdfPortSignal(sc, de.dst.port);
          if (!dst_sig.has_value()) {
            diagnostics_.push_back(ir::SdfDiagnostic{
                .kind = ir::SdfDiagKind::kMissingPort,
                .severity = ir::SdfDiagSeverity::kWarning,
                .sdf_file = std::string(sdf_label),
                .line = de.line,
                .instance_path = sim_sc.full_path,
                .celltype = cell.celltype,
                .port_name = de.dst.port,
                .message = fmt::format("SDF PORT '{}' not found on instance '{}'", de.dst.port,
                                       sim_sc.full_path),
            });
            continue;
          }
          RuntimePortDelay& pd = port_delays_by_sig_[dst_sig->raw];
          pd.sig = *dst_sig;
          pd.scope = sc;
          if (de.is_increment && pd.has_port) {
            pd.port_delay =
                AddDelayTuples(pd.port_delay, pd.port_scale, scaled, sdf_to_ticks, eff_corner);
            pd.port_scale = 1.0;
          } else {
            pd.port_delay = scaled;
            pd.port_scale = sdf_to_ticks;
          }
          pd.has_port = true;
          ++stats_.sdf_ports_annotated;
        }
      }

      // 2. Annotate TIMINGCHECK entries (respecting IEEE 1497-2001 §5.4.2 port order!).
      for (const ir::SdfTimingCheckEntry& stc : cell.timing_checks) {
        const bool data_first =
            (stc.kind == ir::TimingCheckKind::kSetup || stc.kind == ir::TimingCheckKind::kHold ||
             stc.kind == ir::TimingCheckKind::kSetupHold);
        const bool single_port =
            (stc.kind == ir::TimingCheckKind::kWidth || stc.kind == ir::TimingCheckKind::kPeriod);

        const ir::SdfPortSpec& ref_spec = data_first ? stc.arg2 : stc.arg1;
        const ir::SdfPortSpec& data_spec = data_first ? stc.arg1 : stc.arg2;

        const auto ref_sig = ResolveSdfPortSignal(sc, ref_spec.port);
        std::optional<SignalId> data_sig;
        if (!single_port) {
          data_sig = ResolveSdfPortSignal(sc, data_spec.port);
        }
        if (!ref_sig.has_value() || (!single_port && !data_sig.has_value())) {
          const std::string& missing = !ref_sig.has_value() ? ref_spec.port : data_spec.port;
          diagnostics_.push_back(ir::SdfDiagnostic{
              .kind = ir::SdfDiagKind::kMissingPort,
              .severity = ir::SdfDiagSeverity::kWarning,
              .sdf_file = std::string(sdf_label),
              .line = stc.line,
              .instance_path = sim_sc.full_path,
              .celltype = cell.celltype,
              .port_name = missing,
              .message = fmt::format("SDF TIMINGCHECK {} missing port '{}' on '{}'",
                                     ir::TimingCheckKindName(stc.kind), missing, sim_sc.full_path),
          });
          continue;
        }

        const ir::DelayTriplet l1 = ScaleTriplet(stc.limit1, scale_factors, scale_type);
        const ir::DelayTriplet l2 = ScaleTriplet(stc.limit2, scale_factors, scale_type);
        bool matched_existing = false;
        for (RuntimeTimingCheck& rtc : timing_checks_) {
          if (rtc.ir.scope != sc || rtc.ir.kind != stc.kind || rtc.ir.ref_sig != *ref_sig) {
            continue;
          }
          if (!single_port && rtc.ir.data_sig != *data_sig) {
            continue;
          }
          if (l1.HasAny()) {
            rtc.ir.limit1 = l1;
            rtc.ir.unit_to_precision_scale = sdf_to_ticks;
            rtc.limit1_ticks = RoundTicks(l1.Select(eff_corner) * sdf_to_ticks);
          }
          if (l2.HasAny()) {
            rtc.ir.limit2 = l2;
            rtc.limit2_ticks = RoundTicks(l2.Select(eff_corner) * sdf_to_ticks);
          }
          matched_existing = true;
        }
        if (!matched_existing) {
          ir::TimingCheckIR tc;
          tc.scope = sc;
          tc.scope_path = sim_sc.full_path;
          tc.module_name = sim_sc.module_name;
          tc.kind = stc.kind;
          tc.ref_port = ir::UnescapeIdent(ref_spec.port);
          tc.data_port = single_port ? std::string{} : ir::UnescapeIdent(data_spec.port);
          tc.ref_sig = *ref_sig;
          tc.data_sig = data_sig.value_or(SignalId::Invalid());
          tc.ref_edge = ref_spec.edge;
          tc.data_edge = single_port ? ir::GlsEdgeKind::kAny : data_spec.edge;
          tc.limit1 = l1;
          tc.limit2 = l2;
          tc.unit_to_precision_scale = sdf_to_ticks;
          RuntimeTimingCheck rtc{.ir = std::move(tc)};
          rtc.limit1_ticks = RoundTicks(l1.Select(eff_corner) * sdf_to_ticks);
          rtc.limit2_ticks = RoundTicks(l2.Select(eff_corner) * sdf_to_ticks);
          timing_checks_.push_back(std::move(rtc));
        }
        ++stats_.sdf_tchecks_annotated;
      }
    }
  }

  RebuildSignalIndexes();
  RecomputeAllCheckLimits();
  SolveNegativeLimits(sdf_label, 0);
  RecomputeWaivers();
  if (hook_refresh_fn_) {
    hook_refresh_fn_();
  }
  return OkStatus();
}

Status GlsTimingEngine::AnnotateSdfFile(const std::filesystem::path& path, ScopeId target_scope,
                                        std::optional<ir::MtmCorner> corner_override,
                                        std::array<double, 3> scale_factors,
                                        std::string_view scale_type, StateBuffer& state,
                                        uint64_t now) {
  auto parsed = ir::ParseSdfFile(path);
  if (!parsed.has_value()) {
    diagnostics_.push_back(ir::SdfDiagnostic{
        .kind = ir::SdfDiagKind::kParseError,
        .severity = ir::SdfDiagSeverity::kError,
        .sdf_file = path.string(),
        .line = 0,
        .instance_path = {},
        .celltype = {},
        .port_name = {},
        .message = parsed.error().message,
    });
    return std::unexpected(std::move(parsed).error());
  }
  return AnnotateSdf(*parsed, path.string(), target_scope, corner_override, scale_factors,
                     scale_type, state, now);
}

Status GlsTimingEngine::AnnotateSdfString(std::string_view sdf_text, std::string_view virtual_name,
                                          ScopeId target_scope,
                                          std::optional<ir::MtmCorner> corner_override,
                                          std::array<double, 3> scale_factors,
                                          std::string_view scale_type, StateBuffer& state,
                                          uint64_t now) {
  auto parsed = ir::ParseSdfString(sdf_text, virtual_name);
  if (!parsed.has_value()) {
    diagnostics_.push_back(ir::SdfDiagnostic{
        .kind = ir::SdfDiagKind::kParseError,
        .severity = ir::SdfDiagSeverity::kError,
        .sdf_file = std::string(virtual_name),
        .line = 0,
        .instance_path = {},
        .celltype = {},
        .port_name = {},
        .message = parsed.error().message,
    });
    return std::unexpected(std::move(parsed).error());
  }
  return AnnotateSdf(*parsed, virtual_name, target_scope, corner_override, scale_factors,
                     scale_type, state, now);
}

std::optional<GlsTimingEngine::SpecifyPathDelayView> GlsTimingEngine::GetSpecifyPathDelay(
    size_t idx) const {
  if (idx >= specify_paths_.size()) {
    return std::nullopt;
  }
  const RuntimeSpecifyPath& rp = specify_paths_[idx];
  return SpecifyPathDelayView{
      .scope = rp.ir.scope,
      .src_port = rp.ir.src_port,
      .dst_port = rp.ir.dst_port,
      .delays = rp.active_delays,
      .delay_scale = rp.delay_scale,
      .has_pathpulse = rp.ir.has_pathpulse,
      .pulse_reject = rp.ir.pulse_reject,
      .pulse_error = rp.ir.pulse_error,
      .pulse_scale = rp.ir.unit_to_precision_scale,
  };
}

bool GlsTimingEngine::PutSpecifyPathDelay(size_t idx, const ir::DelayTuple& delays, double scale,
                                          bool append, bool pulse_re,
                                          const ir::DelayTriplet* pulse_reject,
                                          const ir::DelayTriplet* pulse_error) {
  if (idx >= specify_paths_.size()) {
    return false;
  }
  RuntimeSpecifyPath& rp = specify_paths_[idx];
  if (pulse_re) {
    if (pulse_reject != nullptr) {
      rp.ir.has_pathpulse = true;
      rp.ir.pulse_reject = *pulse_reject;
      rp.ir.pulse_error = (pulse_error != nullptr) ? *pulse_error : *pulse_reject;
      rp.ir.unit_to_precision_scale = scale;
    }
    return true;
  }
  if (append) {
    rp.active_delays = AddDelayTuples(rp.active_delays, rp.delay_scale, delays, scale, corner_);
    rp.delay_scale = 1.0;
  } else {
    rp.active_delays = delays;
    rp.delay_scale = scale;
  }
  rp.has_sdf_override = true;
  RebuildSignalIndexes();
  if (hook_refresh_fn_) {
    hook_refresh_fn_();
  }
  return true;
}

std::optional<GlsTimingEngine::TimingCheckLimitView> GlsTimingEngine::GetTimingCheckLimits(
    size_t idx) const {
  if (idx >= timing_checks_.size()) {
    return std::nullopt;
  }
  const RuntimeTimingCheck& tc = timing_checks_[idx];
  return TimingCheckLimitView{
      .scope = tc.ir.scope,
      .kind = tc.ir.kind,
      .ref_port = tc.ir.ref_port,
      .data_port = tc.ir.data_port,
      .limit1 = tc.ir.limit1,
      .limit2 = tc.ir.limit2,
      .scale = tc.ir.unit_to_precision_scale,
  };
}

bool GlsTimingEngine::PutTimingCheckLimits(size_t idx, const ir::DelayTriplet& limit1,
                                           const std::optional<ir::DelayTriplet>& limit2,
                                           double scale, bool append) {
  if (idx >= timing_checks_.size()) {
    return false;
  }
  RuntimeTimingCheck& tc = timing_checks_[idx];
  if (append) {
    const double cur1 = tc.ir.limit1.Select(corner_) * tc.ir.unit_to_precision_scale;
    const double add1 = limit1.Select(corner_) * scale;
    tc.ir.limit1 = ir::DelayTriplet::Single(cur1 + add1);
    if (limit2.has_value()) {
      const double cur2 = tc.ir.limit2.Select(corner_) * tc.ir.unit_to_precision_scale;
      const double add2 = limit2->Select(corner_) * scale;
      tc.ir.limit2 = ir::DelayTriplet::Single(cur2 + add2);
    }
    tc.ir.unit_to_precision_scale = 1.0;
  } else {
    tc.ir.limit1 = limit1;
    if (limit2.has_value()) {
      tc.ir.limit2 = *limit2;
    }
    tc.ir.unit_to_precision_scale = scale;
  }
  RecomputeAllCheckLimits();
  SolveNegativeLimits("<vpi>", 0);
  return true;
}

std::optional<std::pair<ir::DelayTuple, double>> GlsTimingEngine::GetSignalPortDelay(
    SignalId sig) const {
  if (!sig.IsValid()) {
    return std::nullopt;
  }
  const auto it = port_delays_by_sig_.find(sig.raw);
  if (it == port_delays_by_sig_.end()) {
    return std::nullopt;
  }
  if (it->second.has_interconnect) {
    return std::make_pair(it->second.iopath_or_interconnect, it->second.interconnect_scale);
  }
  if (it->second.has_port) {
    return std::make_pair(it->second.port_delay, it->second.port_scale);
  }
  return std::nullopt;
}

void GlsTimingEngine::PutSignalPortDelay(SignalId sig, const ir::DelayTuple& delays, double scale,
                                         bool append) {
  if (!sig.IsValid() || sig.Index() >= design_.signals.size()) {
    return;
  }
  RuntimePortDelay& pd = port_delays_by_sig_[sig.raw];
  pd.sig = sig;
  pd.scope = design_.signals[sig.Index()].scope;
  if (append && pd.has_interconnect) {
    pd.iopath_or_interconnect =
        AddDelayTuples(pd.iopath_or_interconnect, pd.interconnect_scale, delays, scale, corner_);
    pd.interconnect_scale = 1.0;
  } else {
    pd.iopath_or_interconnect = delays;
    pd.interconnect_scale = scale;
  }
  pd.has_interconnect = true;
  RebuildSignalIndexes();
  if (hook_refresh_fn_) {
    hook_refresh_fn_();
  }
}

}  // namespace svpp::sim
