// =============================================================================
// studio_source_trace.cpp — SourceCodeIndex WaveDb Binding, Tracing & JSON
// =============================================================================

#include "studio_source_index.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "studio_controller_internal.hpp"

namespace svpp::studio {

namespace {

std::string FormatWaveVal(const wavedb::WaveDb& db, std::string_view path, uint64_t t,
                          uint64_t* out_change_t = nullptr, bool* out_x = nullptr,
                          bool* out_z = nullptr) {
  if (const auto tv = db.ValueAtPath(path, t); tv.has_value()) {
    if (out_change_t != nullptr) {
      *out_change_t = tv->time;
    }
    if (out_x != nullptr) {
      *out_x = tv->value.HasX();
    }
    if (out_z != nullptr) {
      *out_z = tv->value.HasZ();
    }
    return tv->value.FormatCompactSv();
  }
  return "";
}

void AddStr(yyjson_mut_doc* d, yyjson_mut_val* obj, const char* key, std::string_view v) {
  yyjson_mut_obj_add_strncpy(d, obj, key, v.data(), v.size());
}

}  // namespace

size_t SourceCodeIndex::BindToWaveDb(wavedb::WaveDb& wavedb) const {
  size_t attached = 0;

  auto resolve_in_scope = [&](const std::string& scope, const std::string& base,
                              const std::string& member) -> std::string {
    if (member.empty()) {
      return fmt::format("{}.{}", scope, base);
    }
    return fmt::format("{}.{}.{}", scope, base, member);
  };

  for (size_t uidx = 0; uidx < units_.size(); ++uidx) {
    const IndexedUnit& unit = units_[uidx];
    const auto scopes = ScopesForUnit(uidx);

    // 1. Direct module/interface writes (`assign` / `always_*` / `initial`)
    // Group multiple writes to the same signal in this scope so `WaveDb::ActiveDriverCone`
    // gets the full set of upstream RHS inputs and prefers a non-constant driver line.
    for (const std::string& scope : scopes) {
      struct AggWrite {
        uint32_t line = 0;
        bool has_rhs = false;
        std::vector<std::string> reads;
      };
      std::unordered_map<std::string, AggWrite> by_wp;
      std::vector<std::string> order;
      for (const IndexedWriteSite& ws : unit.writes) {
        const std::string wp = resolve_in_scope(scope, ws.lhs_base, ws.lhs_member);
        if (!wavedb.FindSignal(wp).has_value()) {
          continue;
        }
        auto it = by_wp.find(wp);
        if (it == by_wp.end()) {
          order.push_back(wp);
          it = by_wp.emplace(wp, AggWrite{.line = ws.line, .has_rhs = false, .reads = {}}).first;
        }
        bool this_has_rhs = false;
        for (const std::string& rtok : ws.rhs_tokens) {
          const std::string rp = fmt::format("{}.{}", scope, rtok);
          if (wavedb.FindSignal(rp).has_value() && rp != wp) {
            this_has_rhs = true;
            if (std::ranges::find(it->second.reads, rp) == it->second.reads.end()) {
              it->second.reads.push_back(rp);
            }
          }
        }
        if (this_has_rhs && !it->second.has_rhs) {
          it->second.line = ws.line;
          it->second.has_rhs = true;
        }
      }
      for (const std::string& wp : order) {
        const AggWrite& agg = by_wp.at(wp);
        if (wavedb.AddStaticProcessMeta(fmt::format("{}:{}", unit.file, agg.line), agg.reads,
                                        {wp})) {
          ++attached;
        }
      }

      // 2. Port connections across module/interface boundaries
      for (const IndexedInstantiation& inst : unit.instances) {
        const std::string child_scope = fmt::format("{}.{}", scope, inst.inst_name);
        for (const IndexedPortConn& pc : inst.ports) {
          const std::string child_sig = fmt::format("{}.{}", child_scope, pc.port_name);
          const std::string parent_sig = fmt::format("{}.{}", scope, pc.actual_expr);
          if (!wavedb.FindSignal(child_sig).has_value() ||
              !wavedb.FindSignal(parent_sig).has_value()) {
            continue;
          }
          const std::string dir = LookupPortDirection(inst.target_unit, pc.port_name);
          const std::string loc = fmt::format("{}:{}", unit.file, pc.line);
          if (dir == "output") {
            if (wavedb.AddStaticProcessMeta(loc, {child_sig}, {parent_sig})) {
              ++attached;
            }
          } else if (dir == "inout") {
            if (wavedb.AddStaticProcessMeta(loc, {parent_sig}, {child_sig})) {
              ++attached;
            }
            if (wavedb.AddStaticProcessMeta(loc, {child_sig}, {parent_sig})) {
              ++attached;
            }
          } else {
            // `input` (default)
            if (wavedb.AddStaticProcessMeta(loc, {parent_sig}, {child_sig})) {
              ++attached;
            }
          }
        }
      }
    }

    // 3. Virtual-interface writes inside UVM classes (`vif.sig <= expr;`)
    if (unit.kind == "class" && !unit.vif_fields.empty()) {
      for (const IndexedWriteSite& ws : unit.writes) {
        if (ws.lhs_member.empty()) {
          continue;
        }
        for (const auto& [var_name, iface_type] : unit.vif_fields) {
          if (var_name != ws.lhs_base) {
            continue;
          }
          const auto iface_uidx = FindUnitByName(iface_type);
          if (!iface_uidx.has_value()) {
            continue;
          }
          for (const std::string& if_scope : ScopesForUnit(*iface_uidx)) {
            const std::string wp = fmt::format("{}.{}", if_scope, ws.lhs_member);
            if (!wavedb.FindSignal(wp).has_value()) {
              continue;
            }
            std::vector<std::string> reads;
            for (const std::string& rtok : ws.rhs_tokens) {
              if (rtok.starts_with(var_name + ".")) {
                const std::string rp =
                    fmt::format("{}.{}", if_scope, rtok.substr(var_name.size() + 1u));
                if (wavedb.FindSignal(rp).has_value() && rp != wp) {
                  reads.push_back(rp);
                }
              }
            }
            if (wavedb.AddStaticProcessMeta(fmt::format("{}:{}", unit.file, ws.line), reads,
                                            {wp})) {
              ++attached;
            }
          }
        }
      }
    }
  }

  return attached;
}

std::string SourceCodeIndex::ResolveSignalPath(std::string_view signal_or_symbol,
                                               std::string_view file_hint, uint32_t line_hint,
                                               const wavedb::WaveDb& wavedb) const {
  if (signal_or_symbol.empty()) {
    return "";
  }
  if (wavedb.FindSignal(signal_or_symbol).has_value()) {
    return std::string(signal_or_symbol);
  }
  const auto uidx = FindUnitAtLocation(file_hint, line_hint);
  if (uidx.has_value()) {
    const IndexedUnit& unit = units_[*uidx];
    // 1. Direct signal in unit's bound waveform scopes
    for (const std::string& sc : ScopesForUnit(*uidx)) {
      const std::string cand = fmt::format("{}.{}", sc, signal_or_symbol);
      if (wavedb.FindSignal(cand).has_value()) {
        return cand;
      }
    }
    // 2. Virtual interface member in UVM class (`vif.sig` or bare `sig` on a vif)
    const size_t dot = signal_or_symbol.find('.');
    for (const auto& [var_name, iface_type] : unit.vif_fields) {
      std::string_view member = signal_or_symbol;
      if (dot != std::string_view::npos) {
        if (signal_or_symbol.substr(0, dot) != var_name) {
          continue;
        }
        member = signal_or_symbol.substr(dot + 1u);
      }
      if (const auto if_uidx = FindUnitByName(iface_type); if_uidx.has_value()) {
        for (const std::string& if_sc : ScopesForUnit(*if_uidx)) {
          const std::string cand = fmt::format("{}.{}", if_sc, member);
          if (wavedb.FindSignal(cand).has_value()) {
            return cand;
          }
        }
      }
    }
  }
  // 3. Fallback suffix match across WaveDb signals
  const std::string suffix = fmt::format(".{}", signal_or_symbol);
  for (const auto& s : wavedb.Signals()) {
    if (s.path == signal_or_symbol || s.path.ends_with(suffix)) {
      return s.path;
    }
  }
  return "";
}

std::optional<CodeTraceHit> SourceCodeIndex::FindDeclaration(std::string_view signal_or_symbol,
                                                             std::string_view file_hint,
                                                             uint32_t line_hint) const {
  if (signal_or_symbol.empty()) {
    return std::nullopt;
  }

  // Case A: Hierarchical waveform signal path `scope.sig`
  if (const size_t dot = signal_or_symbol.rfind('.'); dot != std::string_view::npos) {
    const std::string scope(signal_or_symbol.substr(0, dot));
    const std::string_view leaf = signal_or_symbol.substr(dot + 1u);
    if (const auto it = scope_to_unit_.find(scope); it != scope_to_unit_.end()) {
      const IndexedUnit& unit = units_[it->second];
      for (const IndexedSignalDecl& sd : unit.signals) {
        if (sd.name == leaf) {
          return CodeTraceHit{
              .kind = "declaration",
              .signal = std::string(signal_or_symbol),
              .target_signal = std::string(signal_or_symbol),
              .process_kind = sd.direction,
              .file = unit.file,
              .line = sd.line,
              .snippet = sd.snippet,
          };
        }
      }
      return CodeTraceHit{
          .kind = "declaration",
          .signal = std::string(signal_or_symbol),
          .target_signal = std::string(signal_or_symbol),
          .process_kind = unit.kind,
          .file = unit.file,
          .line = unit.line,
          .snippet = fmt::format("{} {}", unit.kind, unit.name),
      };
    }
  }

  // Case B: Unit name match (e.g. clicking on `pcie7_ep_top` or `pcie7_flit_if`)
  if (const auto uidx = FindUnitByName(signal_or_symbol); uidx.has_value()) {
    const IndexedUnit& u = units_[*uidx];
    return CodeTraceHit{
        .kind = "declaration",
        .signal = std::string(signal_or_symbol),
        .target_signal = u.name,
        .process_kind = u.kind,
        .file = u.file,
        .line = u.line,
        .snippet = fmt::format("{} {}", u.kind, u.name),
    };
  }

  // Case C: Symbol inside the currently focused unit/file (or its vif interface)
  const std::string_view bare = [&]() -> std::string_view {
    const size_t d = signal_or_symbol.rfind('.');
    return (d == std::string_view::npos) ? signal_or_symbol : signal_or_symbol.substr(d + 1u);
  }();
  if (const auto uidx = FindUnitAtLocation(file_hint, line_hint); uidx.has_value()) {
    const IndexedUnit& u = units_[*uidx];
    for (const IndexedSignalDecl& sd : u.signals) {
      if (sd.name == bare) {
        return CodeTraceHit{
            .kind = "declaration",
            .signal = std::string(signal_or_symbol),
            .target_signal = sd.name,
            .process_kind = sd.direction,
            .file = u.file,
            .line = sd.line,
            .snippet = sd.snippet,
        };
      }
    }
    for (const auto& [var_name, iface_type] : u.vif_fields) {
      if (const auto if_uidx = FindUnitByName(iface_type); if_uidx.has_value()) {
        const IndexedUnit& ifu = units_[*if_uidx];
        for (const IndexedSignalDecl& sd : ifu.signals) {
          if (sd.name == bare) {
            return CodeTraceHit{
                .kind = "declaration",
                .signal = std::string(signal_or_symbol),
                .target_signal = fmt::format("{}.{}", var_name, sd.name),
                .process_kind = sd.direction,
                .file = ifu.file,
                .line = sd.line,
                .snippet = sd.snippet,
            };
          }
        }
      }
    }
  }

  // Case D: Global signal declaration fallback across all indexed units
  for (const IndexedUnit& u : units_) {
    for (const IndexedSignalDecl& sd : u.signals) {
      if (sd.name == bare) {
        return CodeTraceHit{
            .kind = "declaration",
            .signal = std::string(signal_or_symbol),
            .target_signal = sd.name,
            .process_kind = sd.direction,
            .file = u.file,
            .line = sd.line,
            .snippet = sd.snippet,
        };
      }
    }
  }
  return std::nullopt;
}

std::optional<CodeTraceHit> SourceCodeIndex::PrimaryTopUnit() const {
  const std::string* best_scope = nullptr;
  size_t best_uidx = 0;
  for (const auto& [sc, uidx] : scope_to_unit_) {
    if (best_scope == nullptr || sc.size() < best_scope->size() ||
        (sc.size() == best_scope->size() && sc < *best_scope)) {
      best_scope = &sc;
      best_uidx = uidx;
    }
  }
  if (best_scope != nullptr && best_uidx < units_.size()) {
    const IndexedUnit& u = units_[best_uidx];
    return CodeTraceHit{
        .kind = "declaration",
        .signal = *best_scope,
        .target_signal = u.name,
        .process_kind = u.kind,
        .file = u.file,
        .line = u.line,
        .snippet = fmt::format("{} {}", u.kind, u.name),
    };
  }
  return std::nullopt;
}

CodeTraceResult SourceCodeIndex::TraceSymbol(std::string_view action,
                                             std::string_view signal_or_symbol,
                                             std::string_view file_hint, uint32_t line_hint,
                                             const wavedb::WaveDb& wavedb,
                                             uint64_t query_time) const {
  CodeTraceResult res;
  res.action = std::string(action);
  res.symbol = std::string(signal_or_symbol);
  res.query_time = query_time;
  res.resolved_signal = ResolveSignalPath(signal_or_symbol, file_hint, line_hint, wavedb);
  if (!res.resolved_signal.empty()) {
    res.value_at_time = FormatWaveVal(wavedb, res.resolved_signal, query_time);
  }
  res.declaration = FindDeclaration(
      res.resolved_signal.empty() ? signal_or_symbol : std::string_view(res.resolved_signal),
      file_hint, line_hint);

  if (action == "declaration") {
    if (res.declaration.has_value()) {
      res.hits.push_back(*res.declaration);
    }
    return res;
  }

  const std::string target_sig =
      res.resolved_signal.empty() ? std::string(signal_or_symbol) : res.resolved_signal;
  const size_t last_dot = target_sig.rfind('.');
  const std::string target_scope =
      (last_dot == std::string::npos) ? "" : target_sig.substr(0, last_dot);
  const std::string target_leaf =
      (last_dot == std::string::npos) ? target_sig : target_sig.substr(last_dot + 1u);

  std::unordered_set<std::string> dedup;
  auto push_hit = [&](CodeTraceHit h) {
    const std::string key = fmt::format("{}|{}:{}|{}", h.kind, h.file, h.line, h.target_signal);
    if (!dedup.insert(key).second) {
      return;
    }
    if (!h.target_signal.empty()) {
      h.value = FormatWaveVal(wavedb, h.target_signal, query_time, &h.last_change_time, &h.has_x,
                              &h.has_z);
    }
    res.hits.push_back(std::move(h));
  };

  auto scope_matches_unit = [&](size_t uidx, std::string_view sc) -> bool {
    if (const auto it = scope_to_unit_.find(std::string(sc)); it != scope_to_unit_.end()) {
      return it->second == uidx;
    }
    return false;
  };

  if (action == "drivers") {
    // 1. Direct writes inside the unit owning `target_scope`
    for (size_t uidx = 0; uidx < units_.size(); ++uidx) {
      const IndexedUnit& u = units_[uidx];
      const bool owns_scope = !target_scope.empty() && scope_matches_unit(uidx, target_scope);
      const bool in_file_fallback = target_scope.empty() && u.file == file_hint;
      if (owns_scope || in_file_fallback) {
        for (const IndexedWriteSite& ws : u.writes) {
          if (ws.lhs_member.empty() && ws.lhs_base == target_leaf) {
            push_hit(CodeTraceHit{
                .kind = "driver",
                .signal = target_sig,
                .target_signal = target_sig,
                .process_kind = ws.process_kind,
                .file = u.file,
                .line = ws.line,
                .snippet = ws.snippet,
            });
          }
        }
      }

      // 2. Parent-scope writes into child interface (`u_if.sig = ...`) & port connections
      for (const std::string& pscope : ScopesForUnit(uidx)) {
        for (const IndexedWriteSite& ws : u.writes) {
          if (!ws.lhs_member.empty() &&
              fmt::format("{}.{}.{}", pscope, ws.lhs_base, ws.lhs_member) == target_sig) {
            push_hit(CodeTraceHit{
                .kind = "driver",
                .signal = target_sig,
                .target_signal = target_sig,
                .process_kind = ws.process_kind,
                .file = u.file,
                .line = ws.line,
                .snippet = ws.snippet,
            });
          }
        }
        for (const IndexedInstantiation& inst : u.instances) {
          const std::string cscope = fmt::format("{}.{}", pscope, inst.inst_name);
          for (const IndexedPortConn& pc : inst.ports) {
            const std::string csig = fmt::format("{}.{}", cscope, pc.port_name);
            const std::string psig = fmt::format("{}.{}", pscope, pc.actual_expr);
            const std::string dir = LookupPortDirection(inst.target_unit, pc.port_name);
            if (csig == target_sig && dir != "output") {
              push_hit(CodeTraceHit{
                  .kind = "port_conn",
                  .signal = target_sig,
                  .target_signal = psig,
                  .process_kind = "port_in",
                  .file = u.file,
                  .line = pc.line,
                  .snippet = pc.snippet,
              });
            } else if (psig == target_sig && (dir == "output" || dir == "inout")) {
              push_hit(CodeTraceHit{
                  .kind = "port_conn",
                  .signal = target_sig,
                  .target_signal = csig,
                  .process_kind = "port_out",
                  .file = u.file,
                  .line = pc.line,
                  .snippet = pc.snippet,
              });
            }
          }
        }
      }

      // 3. Virtual-interface class writes (`vif.sig <= ...`)
      if (u.kind == "class" && !u.vif_fields.empty() && !target_scope.empty()) {
        for (const auto& [var_name, iface_type] : u.vif_fields) {
          const auto if_uidx = FindUnitByName(iface_type);
          if (!if_uidx.has_value() || !scope_matches_unit(*if_uidx, target_scope)) {
            continue;
          }
          for (const IndexedWriteSite& ws : u.writes) {
            if (ws.lhs_base == var_name && ws.lhs_member == target_leaf) {
              push_hit(CodeTraceHit{
                  .kind = "driver",
                  .signal = target_sig,
                  .target_signal = target_sig,
                  .process_kind = fmt::format("{}::{}", u.name, ws.process_kind),
                  .file = u.file,
                  .line = ws.line,
                  .snippet = ws.snippet,
              });
            }
          }
        }
      }
    }
  } else if (action == "loads") {
    // Downstream loads (fan-out): direct reads + port fan-out into sub-instances + class vif reads
    std::vector<std::string> connected_child_sigs;
    for (size_t uidx = 0; uidx < units_.size(); ++uidx) {
      const IndexedUnit& u = units_[uidx];
      const bool owns_scope = !target_scope.empty() && scope_matches_unit(uidx, target_scope);
      const bool in_file_fallback = target_scope.empty() && u.file == file_hint;
      if (owns_scope || in_file_fallback) {
        for (const IndexedReadSite& rs : u.reads) {
          if (rs.target_member.empty() && rs.target_base == target_leaf) {
            const std::string wt =
                rs.write_target.empty()
                    ? target_sig
                    : (target_scope.empty() ? rs.write_target
                                            : fmt::format("{}.{}", target_scope, rs.write_target));
            push_hit(CodeTraceHit{
                .kind = "load",
                .signal = target_sig,
                .target_signal = wt,
                .process_kind = rs.process_kind,
                .file = u.file,
                .line = rs.line,
                .snippet = rs.snippet,
            });
          }
        }
      }

      for (const std::string& pscope : ScopesForUnit(uidx)) {
        for (const IndexedReadSite& rs : u.reads) {
          if (!rs.target_member.empty() &&
              fmt::format("{}.{}.{}", pscope, rs.target_base, rs.target_member) == target_sig) {
            const std::string wt = rs.write_target.empty()
                                       ? target_sig
                                       : fmt::format("{}.{}", pscope, rs.write_target);
            push_hit(CodeTraceHit{
                .kind = "load",
                .signal = target_sig,
                .target_signal = wt,
                .process_kind = rs.process_kind,
                .file = u.file,
                .line = rs.line,
                .snippet = rs.snippet,
            });
          }
        }

        for (const IndexedInstantiation& inst : u.instances) {
          const std::string cscope = fmt::format("{}.{}", pscope, inst.inst_name);
          for (const IndexedPortConn& pc : inst.ports) {
            const std::string csig = fmt::format("{}.{}", cscope, pc.port_name);
            const std::string psig = fmt::format("{}.{}", pscope, pc.actual_expr);
            const std::string dir = LookupPortDirection(inst.target_unit, pc.port_name);
            if (psig == target_sig && dir != "output") {
              push_hit(CodeTraceHit{
                  .kind = "port_conn",
                  .signal = target_sig,
                  .target_signal = csig,
                  .process_kind = fmt::format("port->{}", inst.inst_name),
                  .file = u.file,
                  .line = pc.line,
                  .snippet = pc.snippet,
              });
              connected_child_sigs.push_back(csig);
            } else if (csig == target_sig && (dir == "output" || dir == "inout")) {
              push_hit(CodeTraceHit{
                  .kind = "port_conn",
                  .signal = target_sig,
                  .target_signal = psig,
                  .process_kind = "port_out",
                  .file = u.file,
                  .line = pc.line,
                  .snippet = pc.snippet,
              });
              connected_child_sigs.push_back(psig);
            }
          }
        }
      }

      if (u.kind == "class" && !u.vif_fields.empty() && !target_scope.empty()) {
        for (const auto& [var_name, iface_type] : u.vif_fields) {
          const auto if_uidx = FindUnitByName(iface_type);
          if (!if_uidx.has_value() || !scope_matches_unit(*if_uidx, target_scope)) {
            continue;
          }
          for (const IndexedReadSite& rs : u.reads) {
            if (rs.target_base == var_name && rs.target_member == target_leaf) {
              push_hit(CodeTraceHit{
                  .kind = "load",
                  .signal = target_sig,
                  .target_signal = target_sig,
                  .process_kind = fmt::format("{}::{}", u.name, rs.process_kind),
                  .file = u.file,
                  .line = rs.line,
                  .snippet = rs.snippet,
              });
            }
          }
        }
      }
    }

    // One-hop follow-through into immediate port sinks (e.g. `u_if.rx_flit_seq` ->
    // `u_dut.rx_flit_seq`
    // -> `assign unused_rx_meta = ... ^ rx_flit_seq` in `pcie7_ep_top.sv`!)
    for (const std::string& next_sig : connected_child_sigs) {
      const size_t ndot = next_sig.rfind('.');
      if (ndot == std::string::npos) {
        continue;
      }
      const std::string nscope = next_sig.substr(0, ndot);
      const std::string nleaf = next_sig.substr(ndot + 1u);
      const auto it = scope_to_unit_.find(nscope);
      if (it == scope_to_unit_.end()) {
        continue;
      }
      const IndexedUnit& nu = units_[it->second];
      for (const IndexedReadSite& rs : nu.reads) {
        if (rs.target_member.empty() && rs.target_base == nleaf) {
          const std::string wt =
              rs.write_target.empty() ? next_sig : fmt::format("{}.{}", nscope, rs.write_target);
          push_hit(CodeTraceHit{
              .kind = "load",
              .signal = target_sig,
              .target_signal = wt,
              .process_kind = rs.process_kind,
              .file = nu.file,
              .line = rs.line,
              .snippet = rs.snippet,
          });
        }
      }
    }
  }

  return res;
}

std::string SourceCodeIndex::BuildOutlineJson(std::string_view attached_root) const {
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_str(d, r, "schema", "svpp.source_outline/1");
  if (!attached_root.empty()) {
    AddStr(d, r, "attached_root", attached_root);
  } else {
    yyjson_mut_obj_add_null(d, r, "attached_root");
  }

  yyjson_mut_val* files_arr = yyjson_mut_arr(d);
  for (const IndexedFileInfo& f : files_) {
    yyjson_mut_val* fo = yyjson_mut_obj(d);
    AddStr(d, fo, "path", f.path);
    AddStr(d, fo, "name", f.name);
    AddStr(d, fo, "dir", f.dir);
    yyjson_mut_obj_add_uint(d, fo, "line_count", f.line_count);
    yyjson_mut_val* units_arr = yyjson_mut_arr(d);
    for (size_t uidx : f.unit_indices) {
      const IndexedUnit& u = units_[uidx];
      yyjson_mut_val* uo = yyjson_mut_obj(d);
      AddStr(d, uo, "kind", u.kind);
      AddStr(d, uo, "name", u.name);
      yyjson_mut_obj_add_uint(d, uo, "line", u.line);
      yyjson_mut_obj_add_uint(d, uo, "end_line", u.end_line);
      yyjson_mut_val* scopes_arr = yyjson_mut_arr(d);
      for (const std::string& sc : ScopesForUnit(uidx)) {
        yyjson_mut_arr_add_strncpy(d, scopes_arr, sc.data(), sc.size());
      }
      yyjson_mut_obj_add_val(d, uo, "instance_scopes", scopes_arr);
      yyjson_mut_val* sigs_arr = yyjson_mut_arr(d);
      for (const IndexedSignalDecl& sd : u.signals) {
        yyjson_mut_val* so = yyjson_mut_obj(d);
        AddStr(d, so, "name", sd.name);
        AddStr(d, so, "direction", sd.direction);
        yyjson_mut_obj_add_uint(d, so, "line", sd.line);
        yyjson_mut_arr_append(sigs_arr, so);
      }
      yyjson_mut_obj_add_val(d, uo, "signals", sigs_arr);
      yyjson_mut_arr_append(units_arr, uo);
    }
    yyjson_mut_obj_add_val(d, fo, "units", units_arr);
    yyjson_mut_arr_append(files_arr, fo);
  }
  yyjson_mut_obj_add_val(d, r, "files", files_arr);

  yyjson_mut_val* bindings = yyjson_mut_obj(d);
  for (const auto& [scope, uidx] : scope_to_unit_) {
    const IndexedUnit& u = units_[uidx];
    yyjson_mut_val* bo = yyjson_mut_obj(d);
    AddStr(d, bo, "unit_name", u.name);
    AddStr(d, bo, "unit_kind", u.kind);
    AddStr(d, bo, "file", u.file);
    yyjson_mut_obj_add_uint(d, bo, "line", u.line);
    yyjson_mut_obj_add(bindings, yyjson_mut_strncpy(d, scope.data(), scope.size()), bo);
  }
  yyjson_mut_obj_add_val(d, r, "scope_bindings", bindings);
  return detail::WriteMut(d);
}

std::string SourceCodeIndex::SerializeTraceResultJson(const CodeTraceResult& res) {
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_str(d, r, "schema", "svpp.code_trace/1");
  AddStr(d, r, "action", res.action);
  AddStr(d, r, "symbol", res.symbol);
  if (!res.resolved_signal.empty()) {
    AddStr(d, r, "resolved_signal", res.resolved_signal);
  } else {
    yyjson_mut_obj_add_null(d, r, "resolved_signal");
  }
  AddStr(d, r, "value_at_time", res.value_at_time);
  yyjson_mut_obj_add_uint(d, r, "query_time", res.query_time);
  yyjson_mut_obj_add_uint(d, r, "count", res.hits.size());

  auto emit_hit = [&](const CodeTraceHit& h) -> yyjson_mut_val* {
    yyjson_mut_val* o = yyjson_mut_obj(d);
    AddStr(d, o, "kind", h.kind);
    AddStr(d, o, "signal", h.signal);
    AddStr(d, o, "target_signal", h.target_signal);
    AddStr(d, o, "process_kind", h.process_kind);
    AddStr(d, o, "file", h.file);
    yyjson_mut_obj_add_uint(d, o, "line", h.line);
    AddStr(d, o, "snippet", h.snippet);
    AddStr(d, o, "value", h.value);
    yyjson_mut_obj_add_uint(d, o, "last_change_time", h.last_change_time);
    yyjson_mut_obj_add_bool(d, o, "has_x", h.has_x);
    yyjson_mut_obj_add_bool(d, o, "has_z", h.has_z);
    return o;
  };

  if (res.declaration.has_value()) {
    yyjson_mut_obj_add_val(d, r, "declaration", emit_hit(*res.declaration));
  } else {
    yyjson_mut_obj_add_null(d, r, "declaration");
  }

  yyjson_mut_val* hits_arr = yyjson_mut_arr(d);
  for (const CodeTraceHit& h : res.hits) {
    yyjson_mut_arr_append(hits_arr, emit_hit(h));
  }
  yyjson_mut_obj_add_val(d, r, "hits", hits_arr);
  return detail::WriteMut(d);
}

}  // namespace svpp::studio
