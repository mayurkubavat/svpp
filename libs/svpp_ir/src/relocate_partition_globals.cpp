// =============================================================================
// svpp_ir/src/relocate_partition_globals.cpp — Partition Global Dedup & Staging
// =============================================================================

/// @file relocate_partition_globals.cpp
/// @brief Global package deduplication, per-partition `$unit_p<p>::` isolation,
///        `ProcessTemplate` single-copy staging, and `is_var_init` splitting for
///        `LinkModulePartitions()`.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "relocate_internal.hpp"

namespace svpp::ir::reloc_detail {

HostGlobalIndex BuildHostGlobalIndex(const SimDesign& d) {
  HostGlobalIndex idx;
  idx.scopes.reserve(d.scopes.size());
  for (const SimScope& sc : d.scopes) {
    if (!sc.full_path.empty()) {
      idx.scopes.try_emplace(sc.full_path, sc.id);
    }
  }
  idx.signals.reserve(d.signals.size());
  for (const SimSignal& s : d.signals) {
    if (!s.full_path.empty()) {
      idx.signals.try_emplace(s.full_path, s.id);
    }
  }
  idx.arrays.reserve(d.arrays.size());
  for (const SimArray& a : d.arrays) {
    if (!a.full_path.empty()) {
      idx.arrays.try_emplace(a.full_path, a.id);
    }
  }
  idx.enums.reserve(d.enums.size());
  for (const SimEnumDef& e : d.enums) {
    if (!e.name.empty()) {
      idx.enums.try_emplace(e.name, e.id);
    }
  }
  idx.subs.reserve(d.subprograms.size());
  for (const SimSubprogram& s : d.subprograms) {
    if (!s.full_path.empty()) {
      idx.subs.try_emplace(s.full_path, s.id);
    }
  }
  return idx;
}

Status DedupAndStagePartitionGlobals(PartitionState& part, size_t part_idx, SimDesign& merged,
                                     HostGlobalIndex& host_idx, uint32_t& deduped_pkg_syms) {
  SimDesign& base = part.base;
  const std::string unit_prefix = fmt::format("$unit_p{}", part_idx);

  std::unordered_set<std::string> inst_scope_paths;
  if (!part.root_path.empty()) inst_scope_paths.insert(part.root_path);
  part.inst_scopes.insert(part.root_id.raw);
  for (std::queue<ScopeId> q({part.root_id}); !q.empty(); q.pop()) {
    const SimScope& cur_sc = base.scopes[q.front().Index()];
    if (!cur_sc.full_path.empty()) inst_scope_paths.insert(cur_sc.full_path);
    for (ScopeId ch : cur_sc.children) {
      if (ch.IsValid() && ch.Index() < base.scopes.size() && part.inst_scopes.insert(ch.raw).second) {
        q.push(ch);
      }
    }
  }
  auto is_inst_local_path = [&](std::string_view p) -> bool {
    const size_t sep = p.find("::");
    if (sep == std::string_view::npos || sep == 0u) return false;
    return inst_scope_paths.contains(std::string(p.substr(0u, sep)));
  };

  std::unordered_map<uint32_t, std::vector<std::string>> class_keys;
  for (const auto& [k, cid] : base.class_by_name) {
    class_keys[cid.raw].push_back(k);
  }
  for (auto& [cid_raw, keys] : class_keys) {
    (void)cid_raw;
    std::sort(keys.begin(), keys.end());
  }
  struct ClassInfo {
    bool is_unit = false;
    bool is_mod_local = false;
    std::string pkg_key;
  };
  std::vector<ClassInfo> class_infos(base.classes.size());
  std::unordered_set<uint32_t> pkg_owned_sigs;
  std::unordered_set<uint32_t> pkg_owned_subs;
  std::unordered_set<uint32_t> isolated_classes;
  std::unordered_set<uint32_t> isolated_class_sigs;
  std::unordered_set<uint32_t> isolated_class_subs;
  std::vector<std::string> isolated_class_prefixes;
  auto is_pkg_class_key = [&](std::string_view p) -> bool {
    const size_t hash_pos = p.find("#(");
    const std::string_view head = (hash_pos == std::string_view::npos) ? p : p.substr(0, hash_pos);
    return IsPkgPath(head) && !is_inst_local_path(p);
  };
  for (const SimClassDef& c : base.classes) {
    ClassInfo ci;
    ci.is_unit = IsUnitPath(c.name);
    ci.is_mod_local = is_inst_local_path(c.name);
    if (const auto kit = class_keys.find(c.id.raw); kit != class_keys.end()) {
      for (const std::string& k : kit->second) {
        if (IsUnitPath(k)) ci.is_unit = true;
        if (is_inst_local_path(k)) ci.is_mod_local = true;
      }
    }
    if (!ci.is_unit && !ci.is_mod_local) {
      if (is_pkg_class_key(c.name)) {
        ci.pkg_key = c.name;
      } else if (const auto kit = class_keys.find(c.id.raw); kit != class_keys.end()) {
        const std::string exact_suffix = "::" + c.name;
        for (const std::string& k : kit->second) {
          if (!is_pkg_class_key(k)) continue;
          if (!c.name.empty() && k.ends_with(exact_suffix)) {
            ci.pkg_key = k;
            break;
          }
          if (ci.pkg_key.empty()) ci.pkg_key = k;
        }
      }
      if (!ci.pkg_key.empty()) {
        for (const auto& [fn, sid] : c.static_fields) {
          (void)fn;
          if (sid.IsValid()) pkg_owned_sigs.insert(sid.raw);
        }
        for (const auto& [mn, sub_id] : c.vtable) {
          (void)mn;
          pkg_owned_subs.insert(sub_id);
        }
        for (const auto& [mn, sub_id] : c.static_methods) {
          (void)mn;
          pkg_owned_subs.insert(sub_id);
        }
        if (c.constructor_id.has_value()) pkg_owned_subs.insert(*c.constructor_id);
      } else {
        // Any non-package class (including parameterized `$unit` specializations such as `Box#(8)`)
        // must remain isolated per partition so statics, methods, and covergroups never collide.
        ci.is_unit = true;
      }
    }
    class_infos[c.id.Index()] = std::move(ci);
  }
  for (const SimClassDef& c : base.classes) {
    const ClassInfo& ci = class_infos[c.id.Index()];
    if (!ci.is_unit && !ci.is_mod_local) continue;
    isolated_classes.insert(c.id.raw);
    if (!c.name.empty()) isolated_class_prefixes.push_back(c.name + "::");
    for (const auto& [fn, sid] : c.static_fields) {
      (void)fn;
      if (sid.IsValid() && !pkg_owned_sigs.contains(sid.raw)) {
        isolated_class_sigs.insert(sid.raw);
      }
    }
    for (const auto& [mn, sub_id] : c.vtable) {
      (void)mn;
      if (!pkg_owned_subs.contains(sub_id)) isolated_class_subs.insert(sub_id);
    }
    for (const auto& [mn, sub_id] : c.static_methods) {
      (void)mn;
      if (!pkg_owned_subs.contains(sub_id)) isolated_class_subs.insert(sub_id);
    }
    if (c.constructor_id.has_value() && !pkg_owned_subs.contains(*c.constructor_id)) {
      isolated_class_subs.insert(*c.constructor_id);
    }
  }
  auto matches_isolated_prefix = [&](std::string_view p) -> bool {
    for (const std::string& pfx : isolated_class_prefixes) {
      if (p.starts_with(pfx)) return true;
    }
    return false;
  };

  part.global_reloc.file_offset = static_cast<uint32_t>(merged.files.size());
  for (SourceFileInfo f : base.files) {
    if (f.id != 0u) {
      f.id += part.global_reloc.file_offset;
    }
    merged.files.push_back(std::move(f));
  }

  std::unordered_set<uint32_t> unit_scopes;
  std::unordered_set<uint32_t> deduped_pkg_sigs;
  std::unordered_set<uint32_t> deduped_pkg_arrs;
  std::unordered_set<uint32_t> deduped_subs;
  std::unordered_set<uint32_t> deduped_classes;
  SimDesign gstage;

  for (const SimScope& sc : base.scopes) {
    if (part.inst_scopes.contains(sc.id.raw)) {
      continue;
    }
    const bool is_unit_sc = IsUnitScopePath(sc.full_path);
    if (is_unit_sc) {
      unit_scopes.insert(sc.id.raw);
    } else if (const auto it = host_idx.scopes.find(sc.full_path); it != host_idx.scopes.end()) {
      part.global_reloc.scope_overrides[sc.id.raw] = it->second;
      continue;
    }
    const auto nid = ScopeId(static_cast<uint32_t>(merged.scopes.size()));
    part.global_reloc.scope_overrides[sc.id.raw] = nid;
    merged.scopes.emplace_back();
    SimScope copy = sc;
    if (is_unit_sc) {
      copy.full_path = RenameUnitScopePathWithPrefix(sc.full_path, unit_prefix);
      if (copy.name == "$unit") {
        copy.name = unit_prefix;
      } else if (copy.name.starts_with("__svpp_sfcu_unit_")) {
        copy.name = RenameUnitWithPrefix(copy.name, unit_prefix);
      }
    } else if (!copy.full_path.empty()) {
      host_idx.scopes.try_emplace(copy.full_path, nid);
    }
    gstage.scopes.push_back(std::move(copy));
  }

  for (const SimEnumDef& e : base.enums) {
    const auto it = (!e.name.empty()) ? host_idx.enums.find(e.name) : host_idx.enums.end();
    if (it != host_idx.enums.end() && merged.enums[it->second].width == e.width &&
        merged.enums[it->second].is_signed == e.is_signed &&
        merged.enums[it->second].members == e.members) {
      part.global_reloc.enum_overrides[e.id] = it->second;
      ++deduped_pkg_syms;
    } else {
      const auto nid = static_cast<uint32_t>(merged.enums.size());
      part.global_reloc.enum_overrides[e.id] = nid;
      SimEnumDef copy = e;
      copy.id = nid;
      if (!copy.name.empty()) {
        host_idx.enums.try_emplace(copy.name, nid);
      }
      merged.enums.push_back(std::move(copy));
    }
  }

  for (const SimSignal& s : base.signals) {
    const bool is_isolated_sig =
        IsUnitPath(s.full_path) || (s.scope.IsValid() && unit_scopes.contains(s.scope.raw)) ||
        isolated_class_sigs.contains(s.id.raw) || is_inst_local_path(s.full_path) ||
        matches_isolated_prefix(s.full_path);
    const bool is_pkg_sig = !is_isolated_sig && IsPkgPath(s.full_path);
    if (!is_pkg_sig && !is_isolated_sig && s.scope.IsValid() &&
        part.inst_scopes.contains(s.scope.raw)) {
      continue;
    }
    part.global_sigs.insert(s.id.raw);
    if (is_pkg_sig) {
      if (const auto it = host_idx.signals.find(s.full_path); it != host_idx.signals.end()) {
        const SimSignal& ts = merged.signals[it->second.Index()];
        if (s.width != ts.width || s.is_signed != ts.is_signed ||
            s.four_state != ts.four_state || s.hvl_kind != ts.hvl_kind) {
          return ElabErr(
              fmt::format("incompatible package signal '{}' between partition and host", s.full_path));
        }
        part.global_reloc.signal_overrides[s.id.raw] = it->second;
        deduped_pkg_sigs.insert(s.id.raw);
        ++deduped_pkg_syms;
        continue;
      }
    }
    const auto nid = SignalId(static_cast<uint32_t>(merged.signals.size()));
    part.global_reloc.signal_overrides[s.id.raw] = nid;
    merged.signals.emplace_back();
    SimSignal copy = s;
    if (copy.scope.IsValid() && part.inst_scopes.contains(copy.scope.raw)) {
      copy.scope = ScopeId::Invalid();
    }
    if (is_isolated_sig) {
      copy.full_path = RenameUnitItemWithPrefix(copy.full_path, unit_prefix);
    } else if (!copy.full_path.empty()) {
      host_idx.signals.try_emplace(copy.full_path, nid);
    }
    gstage.signals.push_back(std::move(copy));
    if (const auto it = base.signal_packed_dims.find(s.id.raw); it != base.signal_packed_dims.end()) {
      gstage.signal_packed_dims.emplace(s.id.raw, it->second);
    }
    if (const auto it = base.signal_unpacked_dims.find(s.id.raw);
        it != base.signal_unpacked_dims.end()) {
      gstage.signal_unpacked_dims.emplace(s.id.raw, it->second);
    }
  }

  for (const SimArray& a : base.arrays) {
    const bool is_isolated_arr =
        IsUnitPath(a.full_path) || (a.scope.IsValid() && unit_scopes.contains(a.scope.raw)) ||
        is_inst_local_path(a.full_path) || matches_isolated_prefix(a.full_path);
    const bool is_pkg_arr = !is_isolated_arr && IsPkgPath(a.full_path);
    if (!is_pkg_arr && !is_isolated_arr && a.scope.IsValid() &&
        part.inst_scopes.contains(a.scope.raw)) {
      continue;
    }
    part.global_arrs.insert(a.id.raw);
    if (is_pkg_arr) {
      if (const auto it = host_idx.arrays.find(a.full_path); it != host_idx.arrays.end()) {
        const SimArray& ta = merged.arrays[it->second.Index()];
        if (a.elem_width != ta.elem_width || a.elem_signed != ta.elem_signed ||
            a.elem_four_state != ta.elem_four_state || a.net_kind != ta.net_kind ||
            a.elem_is_real != ta.elem_is_real || a.hvl_elem_kind != ta.hvl_elem_kind ||
            a.total_elems != ta.total_elems || !SameArrayDims(a.dims, ta.dims)) {
          return ElabErr(
              fmt::format("incompatible package array '{}' between partition and host", a.full_path));
        }
        part.global_reloc.array_overrides[a.id.raw] = it->second;
        deduped_pkg_arrs.insert(a.id.raw);
        ++deduped_pkg_syms;
        continue;
      }
    }
    const auto nid = ArrayId(static_cast<uint32_t>(merged.arrays.size()));
    part.global_reloc.array_overrides[a.id.raw] = nid;
    merged.arrays.emplace_back();
    SimArray copy = a;
    if (copy.scope.IsValid() && part.inst_scopes.contains(copy.scope.raw)) {
      copy.scope = ScopeId::Invalid();
    }
    if (is_isolated_arr) {
      copy.full_path = RenameUnitItemWithPrefix(copy.full_path, unit_prefix);
    } else if (!copy.full_path.empty()) {
      host_idx.arrays.try_emplace(copy.full_path, nid);
    }
    gstage.arrays.push_back(std::move(copy));
  }

  for (const SimNet& net : base.nets) {
    if (!net.signal.IsValid() || !part.global_sigs.contains(net.signal.raw)) {
      continue;
    }
    part.global_nets.insert(net.id.raw);
    if (deduped_pkg_sigs.contains(net.signal.raw)) {
      if (const NetId bn = merged.signals[part.global_reloc.signal_overrides[net.signal.raw].Index()]
                               .backing_net;
          bn.IsValid()) {
        part.global_reloc.net_overrides[net.id.raw] = bn;
      }
    } else {
      part.global_reloc.net_overrides[net.id.raw] = NetId(static_cast<uint32_t>(merged.nets.size()));
      merged.nets.emplace_back();
      gstage.nets.push_back(net);
    }
  }

  for (const SimClassDef& c : base.classes) {
    const ClassInfo& ci = class_infos[c.id.Index()];
    const bool is_isolated_cls = ci.is_unit || ci.is_mod_local;
    if (!is_isolated_cls && !ci.pkg_key.empty()) {
      if (const auto it = merged.class_by_name.find(ci.pkg_key); it != merged.class_by_name.end()) {
        part.global_reloc.class_overrides[c.id.raw] = it->second;
        deduped_classes.insert(c.id.raw);
        ++deduped_pkg_syms;
        continue;
      }
    }
    const auto nid = ClassId(static_cast<uint32_t>(merged.classes.size()));
    part.global_reloc.class_overrides[c.id.raw] = nid;
    merged.classes.emplace_back();
    SimClassDef copy = c;
    if (is_isolated_cls) {
      copy.name = RenameUnitItemWithPrefix(copy.name, unit_prefix);
      merged.class_by_name.try_emplace(copy.name, nid);
      if (const auto kit = class_keys.find(c.id.raw); kit != class_keys.end()) {
        for (const std::string& k : kit->second) {
          if (IsUnitPath(k) || is_inst_local_path(k)) {
            merged.class_by_name.try_emplace(RenameUnitItemWithPrefix(k, unit_prefix), nid);
          }
        }
      }
    } else {
      if (!ci.pkg_key.empty()) {
        merged.class_by_name.try_emplace(ci.pkg_key, nid);
      }
      merged.class_by_name.try_emplace(copy.name, nid);
    }
    gstage.classes.push_back(std::move(copy));
  }
  for (const auto& cc : base.constraint_classes) {
    if (!deduped_classes.contains(cc.class_id.raw)) {
      gstage.constraint_classes.push_back(cc);
    }
  }

  for (const SimCovergroup& cg : base.covergroups) {
    if (cg.owner_scope.IsValid() && part.inst_scopes.contains(cg.owner_scope.raw)) {
      continue;
    }
    part.global_cgs.insert(cg.id);
    if (cg.owner_class.IsValid()) {
      if (deduped_classes.contains(cg.owner_class.raw)) {
        const ClassId target_cls = part.global_reloc.class_overrides[cg.owner_class.raw];
        const auto tit = std::ranges::find_if(merged.covergroups, [&](const SimCovergroup& cur) {
          return cur.owner_class == target_cls && cur.name == cg.name;
        });
        if (tit != merged.covergroups.end()) {
          part.global_reloc.covergroup_overrides[cg.id] = tit->id;
          ++deduped_pkg_syms;
          continue;
        }
      }
      const auto nid = static_cast<uint32_t>(merged.covergroups.size());
      part.global_reloc.covergroup_overrides[cg.id] = nid;
      merged.covergroups.emplace_back();
      SimCovergroup copy = CloneSimCovergroup(cg);
      if (isolated_classes.contains(cg.owner_class.raw)) {
        copy.name = RenameUnitItemWithPrefix(copy.name, unit_prefix);
        copy.spec.name = copy.name;
      }
      merged.covergroup_by_name.try_emplace(copy.name, nid);
      gstage.covergroups.push_back(std::move(copy));
      continue;
    }
    const bool is_unit_cg =
        IsUnitPath(cg.name) || (cg.owner_scope.IsValid() && unit_scopes.contains(cg.owner_scope.raw));
    if (!is_unit_cg && IsPkgPath(cg.name)) {
      if (const auto it = merged.covergroup_by_name.find(cg.name);
          it != merged.covergroup_by_name.end()) {
        part.global_reloc.covergroup_overrides[cg.id] = it->second;
        ++deduped_pkg_syms;
        continue;
      }
    }
    const auto nid = static_cast<uint32_t>(merged.covergroups.size());
    part.global_reloc.covergroup_overrides[cg.id] = nid;
    merged.covergroups.emplace_back();
    SimCovergroup copy = CloneSimCovergroup(cg);
    if (is_unit_cg || !IsPkgPath(cg.name)) {
      copy.name = RenameUnitItemWithPrefix(copy.name, unit_prefix);
      copy.spec.name = copy.name;
    }
    merged.covergroup_by_name.try_emplace(copy.name, nid);
    gstage.covergroups.push_back(std::move(copy));
  }

  for (const SimSubprogram& sub : base.subprograms) {
    const bool is_isolated_sub =
        IsUnitPath(sub.full_path) ||
        (sub.owner_scope.IsValid() && unit_scopes.contains(sub.owner_scope.raw)) ||
        isolated_class_subs.contains(sub.id) || is_inst_local_path(sub.full_path) ||
        matches_isolated_prefix(sub.full_path);
    const bool is_pkg_sub = !is_isolated_sub && IsPkgPath(sub.full_path);
    if (!is_pkg_sub && !is_isolated_sub && sub.owner_scope.IsValid() &&
        part.inst_scopes.contains(sub.owner_scope.raw)) {
      continue;
    }
    part.global_subs.insert(sub.id);
    if (!is_isolated_sub) {
      if (const auto it = host_idx.subs.find(sub.full_path); it != host_idx.subs.end()) {
        part.global_reloc.subprogram_overrides[sub.id] = it->second;
        deduped_subs.insert(sub.id);
        ++deduped_pkg_syms;
        continue;
      }
    }
    const auto nid = static_cast<uint32_t>(merged.subprograms.size());
    part.global_reloc.subprogram_overrides[sub.id] = nid;
    merged.subprograms.emplace_back();
    SimSubprogram copy = CloneSimSubprogram(sub);
    if (copy.owner_scope.IsValid() && part.inst_scopes.contains(copy.owner_scope.raw)) {
      copy.owner_scope = ScopeId::Invalid();
    }
    if (is_isolated_sub) {
      copy.full_path = RenameUnitItemWithPrefix(copy.full_path, unit_prefix);
    } else if (!copy.full_path.empty()) {
      host_idx.subs.try_emplace(copy.full_path, nid);
    }
    gstage.subprograms.push_back(std::move(copy));
  }

  for (const SimDpiExport& ex : base.dpi_exports) {
    if (!part.global_subs.contains(ex.subprogram_id)) {
      continue;
    }
    const bool dup_in_host = deduped_subs.contains(ex.subprogram_id) &&
                             std::ranges::any_of(merged.dpi_exports, [&](const SimDpiExport& cur) {
                               return cur.c_name == ex.c_name && cur.sv_name == ex.sv_name;
                             });
    if (!dup_in_host) {
      gstage.dpi_exports.push_back(ex);
    }
  }

  for (uint32_t i = 0; i < static_cast<uint32_t>(base.gls.udp_defs.size()); ++i) {
    const UdpDefIR& u = base.gls.udp_defs[i];
    if (const auto it = merged.gls.udp_def_by_name.find(u.name);
        it != merged.gls.udp_def_by_name.end()) {
      part.global_reloc.udp_def_overrides[i] = it->second;
      ++deduped_pkg_syms;
    } else {
      const auto nid = static_cast<uint32_t>(merged.gls.udp_defs.size());
      part.global_reloc.udp_def_overrides[i] = nid;
      merged.gls.udp_def_by_name.emplace(u.name, nid);
      merged.gls.udp_defs.push_back(u);
    }
  }

  // Stage process_templates once per unique partition so all mounted instances share them.
  part.global_reloc.template_offset = static_cast<uint32_t>(merged.process_templates.size());
  for (ProcessTemplate& t : base.process_templates) {
    merged.process_templates.emplace_back();
    gstage.process_templates.push_back(std::move(t));
  }
  base.process_templates.clear();

  for (SimProcess& p : base.processes) {
    if (p.is_var_init && p.body != nullptr) {
      if (StmtTargetsOnly(p.body.get(), deduped_pkg_sigs, deduped_pkg_arrs)) {
        part.global_procs.insert(p.id.raw);
        continue;
      }
      if (auto* blk = std::get_if<BlockIrStmt>(&p.body->node)) {
        std::vector<IrStmtPtr> glob_stmts;
        std::vector<IrStmtPtr> inst_stmts;
        for (IrStmtPtr& st : blk->stmts) {
          if (StmtTargetsOnly(st.get(), deduped_pkg_sigs, deduped_pkg_arrs)) {
            continue;
          }
          if (StmtTargetsOnly(st.get(), part.global_sigs, part.global_arrs)) {
            glob_stmts.push_back(std::move(st));
          } else {
            inst_stmts.push_back(std::move(st));
          }
        }
        if (!glob_stmts.empty()) {
          SimProcess gp = CloneSimProcess(p);
          gp.body = std::make_unique<IrStmt>(
              IrStmt{BlockIrStmt{blk->label, std::move(glob_stmts), blk->auto_local_slots},
                     p.body->loc});
          gp.write_signals.clear();
          CollectStmtWriteSignals(gp.body.get(), gp.write_signals);
          DedupSignalIds(gp.write_signals);
          std::erase_if(gp.read_signals, [&](SignalId s) { return !part.global_sigs.contains(s.raw); });
          std::erase_if(gp.read_arrays, [&](ArrayId a) { return !part.global_arrs.contains(a.raw); });
          if (gp.scope.IsValid() && part.inst_scopes.contains(gp.scope.raw)) {
            gp.scope = ScopeId::Invalid();
          }
          gstage.processes.push_back(std::move(gp));
        }
        if (inst_stmts.empty()) {
          part.global_procs.insert(p.id.raw);
          continue;
        }
        blk->stmts = std::move(inst_stmts);
        p.write_signals.clear();
        CollectStmtWriteSignals(p.body.get(), p.write_signals);
        DedupSignalIds(p.write_signals);
      } else if (StmtTargetsOnly(p.body.get(), part.global_sigs, part.global_arrs)) {
        SimProcess gp = CloneSimProcess(p);
        std::erase_if(gp.read_signals, [&](SignalId s) { return !part.global_sigs.contains(s.raw); });
        std::erase_if(gp.read_arrays, [&](ArrayId a) { return !part.global_arrs.contains(a.raw); });
        if (gp.scope.IsValid() && part.inst_scopes.contains(gp.scope.raw)) {
          gp.scope = ScopeId::Invalid();
        }
        part.global_procs.insert(p.id.raw);
        gstage.processes.push_back(std::move(gp));
        continue;
      }
    }
    if (!p.scope.IsValid() || !part.inst_scopes.contains(p.scope.raw)) {
      part.global_procs.insert(p.id.raw);
      gstage.processes.push_back(CloneSimProcess(p));
    }
  }

  part.inst_proc_count = 0u;
  for (const SimProcess& p : base.processes) {
    if (!part.global_procs.contains(p.id.raw)) {
      ++part.inst_proc_count;
    }
  }

  RemapSimDesignIds(gstage, part.global_reloc);
  SpliceStrong(merged.scopes, gstage.scopes);
  SpliceStrong(merged.signals, gstage.signals);
  SpliceStrong(merged.arrays, gstage.arrays);
  SpliceStrong(merged.nets, gstage.nets);
  SpliceStrong(merged.classes, gstage.classes);
  SpliceStrong(merged.process_templates, gstage.process_templates);
  SpliceU32(merged.covergroups, gstage.covergroups);
  SpliceU32(merged.subprograms, gstage.subprograms);
  AppendMove(merged.dpi_exports, gstage.dpi_exports);
  AppendMove(merged.constraint_classes, gstage.constraint_classes);
  for (auto& [k, v] : gstage.signal_packed_dims) {
    merged.signal_packed_dims.emplace(k, std::move(v));
  }
  for (auto& [k, v] : gstage.signal_unpacked_dims) {
    merged.signal_unpacked_dims.emplace(k, std::move(v));
  }
  for (auto& p : gstage.processes) {
    p.id = ProcessId(static_cast<uint32_t>(merged.processes.size()));
    merged.processes.push_back(std::move(p));
  }

  for (const auto& sc : base.scopes) {
    if (part.inst_scopes.contains(sc.id.raw)) {
      if (const auto r = RelPath(sc.full_path, part.root_path)) {
        part.scope_by_rel.emplace(std::string(*r), sc.id);
      }
    }
  }
  for (const auto& s : base.signals) {
    if (!part.global_sigs.contains(s.id.raw)) {
      if (const auto r = RelPath(s.full_path, part.root_path)) {
        part.sig_by_rel.emplace(std::string(*r), s.id);
      }
    }
  }
  for (const auto& al : base.signal_aliases) {
    if (const auto r = RelPath(al.full_path, part.root_path)) {
      part.sig_by_rel.try_emplace(std::string(*r), al.target);
    }
  }
  for (const auto& a : base.arrays) {
    if (!part.global_arrs.contains(a.id.raw)) {
      if (const auto r = RelPath(a.full_path, part.root_path)) {
        part.arr_by_rel.emplace(std::string(*r), a.id);
      }
    }
  }
  for (uint32_t i = 0; i < static_cast<uint32_t>(base.clockings.size()); ++i) {
    const auto& cb = base.clockings[i];
    if (cb.owner_scope.IsValid() && part.inst_scopes.contains(cb.owner_scope.raw)) {
      if (const auto r = RelPath(base.scopes[cb.owner_scope.Index()].full_path, part.root_path)) {
        part.cb_by_key.emplace(std::string(*r) + ":" + cb.name, i);
      }
    }
  }
  return OkStatus();
}

}  // namespace svpp::ir::reloc_detail
