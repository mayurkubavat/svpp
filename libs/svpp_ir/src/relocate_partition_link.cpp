// =============================================================================
// svpp_ir/src/relocate_partition_link.cpp — Single-Pass Multi-Partition Linker
// =============================================================================

/// @file relocate_partition_link.cpp
/// @brief Implements `LinkModulePartitions()` for deterministic multi-partition
///        linking with optional Taskflow-parallel clone and ID relocation.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#if defined(SVPP_HAS_TASKFLOW)
#include <taskflow/algorithm/for_each.hpp>
#include <taskflow/taskflow.hpp>
#endif

#include "relocate_internal.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/ir/relocate.hpp"

namespace svpp::ir {

namespace {

using namespace reloc_detail;

struct MountTask {
  size_t part_idx = 0u;
  ScopeId stub_root = ScopeId::Invalid();
  std::string stub_full_path;
};

struct MountPlan {
  size_t part_idx = 0u;
  IdRelocationTable inst_reloc;
  ScopeId mounted_root = ScopeId::Invalid();
  ScopeId stub_parent = ScopeId::Invalid();
  std::string stub_name;
  std::unordered_set<uint32_t> absorbed_sigs;
  std::unordered_set<uint32_t> merged_nets;
  std::vector<std::pair<ScopeId, ScopeId>> reparent_children;
  std::vector<std::pair<ScopeId, uint32_t>> attach_aliases;
  std::vector<std::pair<SignalId, NetId>> adopt_stub_nets;
};

}  // namespace

Result<LinkPartitionsResult> LinkModulePartitions(SimDesign&& host_skeleton,
                                                  std::span<const PartitionMountSpec> mounts,
                                                  const LinkPartitionsOptions& opts) {
  LinkPartitionsResult res;
  if (mounts.empty()) {
    host_skeleton.RebuildPathIndices();
    PrecomputeExprTypes(host_skeleton);
    res.design = std::move(host_skeleton);
    return res;
  }

  host_skeleton.RebuildPathIndices();

  std::vector<PartitionState> parts(mounts.size());
  std::vector<MountTask> tasks;
  std::unordered_set<uint32_t> seen_stub_scopes;

  // Stage A0: Resolve stub paths, locate partition root scopes, validate parameters,
  // and canonically sort mount tasks by stub full path.
  for (size_t p = 0; p < mounts.size(); ++p) {
    const PartitionMountSpec& spec = mounts[p];
    if (spec.partition_design == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "partition_design pointer is null"));
    }
    if (spec.module_name.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "partition module_name is empty"));
    }
    if (spec.target_stub_full_paths.empty()) {
      return std::unexpected(Error::Make(
          ErrorCode::kInvalidOption,
          fmt::format("partition '{}' has no target_stub_full_paths", spec.module_name)));
    }

    ScopeId part_root_id = ScopeId::Invalid();
    for (const SimScope& sc : spec.partition_design->scopes) {
      if (sc.module_name != spec.module_name) {
        continue;
      }
      if (!sc.parent.IsValid()) {
        part_root_id = sc.id;
        break;
      }
      if (!part_root_id.IsValid()) {
        part_root_id = sc.id;
      }
    }
    if (!part_root_id.IsValid()) {
      return ElabErr(
          fmt::format("partition design has no scope for top module '{}'", spec.module_name));
    }
    parts[p].root_id = part_root_id;
    parts[p].root_path = spec.partition_design->scopes[part_root_id.Index()].full_path;

    std::unordered_map<std::string_view, const Logic4*> part_lps;
    for (const auto& [k, v] : spec.partition_design->scopes[part_root_id.Index()].localparams) {
      part_lps.emplace(k, &v);
    }
    for (const auto& [ek, ev] : spec.expected_params) {
      if (const auto pit = part_lps.find(ek);
          pit != part_lps.end() && !ParamTextMatches(ev, *pit->second)) {
        return ElabErr(fmt::format("expected parameter '{}' mismatch against partition '{}' root",
                                   ek, spec.module_name));
      }
    }

    for (const std::string& stub_path : spec.target_stub_full_paths) {
      const auto stub_opt = host_skeleton.FindScope(stub_path);
      if (!stub_opt.has_value()) {
        return ElabErr(fmt::format("missing stub scope '{}' for partition module '{}'", stub_path,
                                   spec.module_name));
      }
      const ScopeId sid = *stub_opt;
      if (!seen_stub_scopes.insert(sid.raw).second) {
        return ElabErr(fmt::format("duplicate stub scope '{}' in partition mount list", stub_path));
      }
      const SimScope& stub_sc = host_skeleton.scopes[sid.Index()];
      if (!stub_sc.module_name.empty() && stub_sc.module_name != spec.module_name) {
        return ElabErr(fmt::format("stub scope '{}' has module '{}' but expected '{}'", stub_path,
                                   stub_sc.module_name, spec.module_name));
      }
      for (const auto& [k, v] : stub_sc.localparams) {
        if (const auto pit = part_lps.find(k);
            pit != part_lps.end() && (*pit->second != v || pit->second->IsSigned() != v.IsSigned())) {
          return ElabErr(fmt::format("parameter '{}' mismatch between stub '{}' and partition '{}'",
                                     k, stub_path, spec.module_name));
        }
        if (const auto oit = spec.expected_params.find(k);
            oit != spec.expected_params.end() && !ParamTextMatches(oit->second, v)) {
          return ElabErr(fmt::format("parameter '{}' mismatch between stub '{}' and expected '{}'",
                                     k, stub_path, spec.module_name));
        }
      }
      tasks.push_back(MountTask{.part_idx = p, .stub_root = sid, .stub_full_path = stub_path});
    }
  }

  std::sort(tasks.begin(), tasks.end(),
            [](const MountTask& a, const MountTask& b) { return a.stub_full_path < b.stub_full_path; });

  // Stage A1: Timescale alignment & per-partition global deduplication / `$unit` isolation.
  SimDesign merged = std::move(host_skeleton);
  StampMissingTimescales(merged);
  int32_t finest_prec = merged.timescale.precision_exp;
  for (size_t p = 0; p < mounts.size(); ++p) {
    parts[p].base = CloneSimDesign(*mounts[p].partition_design);
    StampMissingTimescales(parts[p].base);
    finest_prec = std::min(finest_prec, parts[p].base.timescale.precision_exp);
  }
  SVPP_RETURN_IF_ERROR(RescaleDesignTimescale(merged, finest_prec));
  for (PartitionState& part : parts) {
    SVPP_RETURN_IF_ERROR(RescaleDesignTimescale(part.base, finest_prec));
  }

  HostGlobalIndex host_idx = BuildHostGlobalIndex(merged);
  for (size_t p = 0; p < parts.size(); ++p) {
    SVPP_RETURN_IF_ERROR(
        DedupAndStagePartitionGlobals(parts[p], p, merged, host_idx, res.deduped_pkg_syms));
  }

  // Pre-allocate backing nets on host alias targets whenever a mounted partition port has a net.
  for (const MountTask& task : tasks) {
    const PartitionState& part = parts[task.part_idx];
    for (const SimSignalAlias& al : merged.signal_aliases) {
      const auto r = RelPath(al.full_path, task.stub_full_path);
      if (!r || !al.target.IsValid() || al.target.Index() >= merged.signals.size()) {
        continue;
      }
      const auto pit = part.sig_by_rel.find(std::string(*r));
      if (pit == part.sig_by_rel.end()) {
        continue;
      }
      const SimSignal& psig = part.base.signals[pit->second.Index()];
      SimSignal& tsig = merged.signals[al.target.Index()];
      if (psig.backing_net.IsValid() && !tsig.backing_net.IsValid()) {
        const auto nid = NetId(static_cast<uint32_t>(merged.nets.size()));
        merged.nets.push_back(SimNet{nid, tsig.id, part.base.nets[psig.backing_net.Index()].kind,
                                     tsig.width, tsig.is_real, std::nullopt, {}});
        tsig.backing_net = nid;
      }
    }
  }

  // Stage A2: Disjoint contiguous ID allocation & sequential boundary matching / MergeNet.
  const auto pre_scope = static_cast<uint32_t>(merged.scopes.size());
  const auto pre_sig = static_cast<uint32_t>(merged.signals.size());
  const auto pre_arr = static_cast<uint32_t>(merged.arrays.size());
  const auto pre_net = static_cast<uint32_t>(merged.nets.size());
  const auto pre_sub = static_cast<uint32_t>(merged.subprograms.size());
  const auto pre_cg = static_cast<uint32_t>(merged.covergroups.size());

  uint32_t next_scope = pre_scope;
  uint32_t next_sig = pre_sig;
  uint32_t next_arr = pre_arr;
  uint32_t next_net = pre_net;
  uint32_t next_sub = pre_sub;
  uint32_t next_cg = pre_cg;
  auto next_alias = static_cast<uint32_t>(merged.signal_aliases.size());
  auto next_cb = static_cast<uint32_t>(merged.clockings.size());
  auto next_assert = static_cast<uint32_t>(merged.assertions.size());
  auto next_proc = static_cast<uint32_t>(merged.processes.size());

  IdRelocationTable host_reloc;
  std::unordered_set<uint32_t> dead_scopes;
  std::unordered_set<uint32_t> dead_sigs;
  std::unordered_set<uint32_t> dead_arrs;

  std::vector<MountPlan> plans(tasks.size());
  for (size_t m = 0; m < tasks.size(); ++m) {
    const MountTask& task = tasks[m];
    const PartitionState& part = parts[task.part_idx];
    const SimDesign& base = part.base;
    const ScopeId stub_root = task.stub_root;
    const std::string& mount_path = task.stub_full_path;

    MountPlan& plan = plans[m];
    plan.part_idx = task.part_idx;
    plan.stub_parent = merged.scopes[stub_root.Index()].parent;
    plan.stub_name = merged.scopes[stub_root.Index()].name;
    plan.inst_reloc = part.global_reloc;
    plan.inst_reloc.old_root_prefix = part.root_path;
    plan.inst_reloc.new_root_prefix = mount_path;
    plan.inst_reloc.alias_offset = next_alias;
    plan.inst_reloc.clocking_offset = next_cb;
    plan.inst_reloc.assertion_offset = next_assert;

    for (const SimSubprogram& sub : base.subprograms) {
      if (!part.global_subs.contains(sub.id)) {
        plan.inst_reloc.subprogram_overrides[sub.id] = next_sub++;
      }
    }
    for (const SimArray& a : base.arrays) {
      if (!part.global_arrs.contains(a.id.raw)) {
        plan.inst_reloc.array_overrides[a.id.raw] = ArrayId(next_arr++);
      }
    }
    for (const SimScope& sc : base.scopes) {
      if (!part.inst_scopes.contains(sc.id.raw)) {
        continue;
      }
      const auto nid = ScopeId(next_scope++);
      plan.inst_reloc.scope_overrides[sc.id.raw] = nid;
      if (sc.id == part.root_id) {
        plan.mounted_root = nid;
      }
    }

    // Deterministic BFS traversal of stub scope subtree.
    std::vector<std::pair<uint32_t, ScopeId>> matched_stub_vec;
    std::unordered_set<uint32_t> matched_stub_set;
    for (std::queue<ScopeId> q({stub_root}); !q.empty(); q.pop()) {
      const ScopeId ssc = q.front();
      const SimScope& sc = merged.scopes[ssc.Index()];
      const auto r = RelPath(sc.full_path, mount_path);
      if (!r) {
        continue;
      }
      const auto pit = part.scope_by_rel.find(std::string(*r));
      if (pit == part.scope_by_rel.end()) {
        continue;
      }
      const ScopeId msc = plan.inst_reloc.scope_overrides[pit->second.raw];
      matched_stub_vec.emplace_back(ssc.raw, msc);
      matched_stub_set.insert(ssc.raw);
      host_reloc.scope_overrides[ssc.raw] = msc;
      dead_scopes.insert(ssc.raw);
      for (ScopeId ch : sc.children) {
        if (!ch.IsValid() || ch.Index() >= merged.scopes.size()) {
          continue;
        }
        const auto cr = RelPath(merged.scopes[ch.Index()].full_path, mount_path);
        if (cr && part.scope_by_rel.contains(std::string(*cr))) {
          q.push(ch);
        } else {
          plan.reparent_children.emplace_back(msc, ch);
        }
      }
    }

    std::unordered_set<uint32_t> bound_part_sigs;
    for (const auto& [ssc, msc] : matched_stub_vec) {
      for (const uint32_t aidx : merged.scopes[ssc].signal_aliases) {
        if (aidx >= merged.signal_aliases.size()) {
          continue;
        }
        const SimSignalAlias& al = merged.signal_aliases[aidx];
        const auto r = RelPath(al.full_path, mount_path);
        if (!r || !al.target.IsValid()) {
          continue;
        }
        const auto pit = part.sig_by_rel.find(std::string(*r));
        if (pit == part.sig_by_rel.end() || part.global_sigs.contains(pit->second.raw)) {
          continue;
        }
        const SignalId p_sid = pit->second;
        bound_part_sigs.insert(p_sid.raw);
        if (plan.absorbed_sigs.contains(p_sid.raw)) {
          continue;
        }
        const SimSignal& p_sig = base.signals[p_sid.Index()];
        const SimSignal& host_tgt = merged.signals[al.target.Index()];
        if (p_sig.scope == part.root_id && p_sig.is_port &&
            (p_sig.width != host_tgt.width || p_sig.is_real != host_tgt.is_real ||
             p_sig.hvl_kind != host_tgt.hvl_kind)) {
          return ElabErr(fmt::format(
              "partition top-level port '{}' on instance '{}' type/width mismatch against host "
              "alias target (partition width={}, is_real={}, hvl={} vs host width={}, "
              "is_real={}, hvl={})",
              p_sig.name, mount_path, p_sig.width, p_sig.is_real,
              static_cast<uint32_t>(p_sig.hvl_kind), host_tgt.width, host_tgt.is_real,
              static_cast<uint32_t>(host_tgt.hvl_kind)));
        }
        plan.inst_reloc.signal_overrides[p_sid.raw] = al.target;
        plan.absorbed_sigs.insert(p_sid.raw);
        plan.attach_aliases.emplace_back(msc, aidx);
        ++res.remapped_signals;
        if (p_sig.backing_net.IsValid() && host_tgt.backing_net.IsValid()) {
          MergeNet(base.nets[p_sig.backing_net.Index()], merged.nets[host_tgt.backing_net.Index()],
                   part.global_reloc.file_offset, plan.inst_reloc);
          plan.merged_nets.insert(p_sig.backing_net.raw);
          ++res.merged_inout_nets;
        }
      }
    }
    for (const SimSignal& s : base.signals) {
      if (!part.global_sigs.contains(s.id.raw) && !plan.absorbed_sigs.contains(s.id.raw)) {
        plan.inst_reloc.signal_overrides[s.id.raw] = SignalId(next_sig++);
      }
    }
    for (const auto& [ssc, msc] : matched_stub_vec) {
      (void)msc;
      const SimScope& sc = merged.scopes[ssc];
      for (const SignalId stub_sid : sc.signals) {
        if (!stub_sid.IsValid() || stub_sid.Index() >= merged.signals.size()) {
          continue;
        }
        const SimSignal& stub_sig = merged.signals[stub_sid.Index()];
        const auto r = RelPath(stub_sig.full_path, mount_path);
        if (!r) {
          continue;
        }
        const auto pit = part.sig_by_rel.find(std::string(*r));
        if (pit == part.sig_by_rel.end()) {
          continue;
        }
        const SignalId p_sid = pit->second;
        const SimSignal& p_sig = base.signals[p_sid.Index()];
        if (p_sig.scope == part.root_id && p_sig.is_port &&
            (p_sig.width != stub_sig.width || p_sig.is_real != stub_sig.is_real ||
             p_sig.hvl_kind != stub_sig.hvl_kind)) {
          return ElabErr(fmt::format(
              "partition top-level port '{}' on instance '{}' type/width mismatch against stub "
              "port (partition width={}, is_real={}, hvl={} vs stub width={}, is_real={}, "
              "hvl={})",
              p_sig.name, mount_path, p_sig.width, p_sig.is_real,
              static_cast<uint32_t>(p_sig.hvl_kind), stub_sig.width, stub_sig.is_real,
              static_cast<uint32_t>(stub_sig.hvl_kind)));
        }
        bound_part_sigs.insert(p_sid.raw);
        const SignalId real_sid = plan.inst_reloc.signal_overrides.at(p_sid.raw);
        host_reloc.signal_overrides[stub_sid.raw] = real_sid;
        dead_sigs.insert(stub_sid.raw);
        ++res.remapped_signals;
        if (stub_sig.backing_net.IsValid()) {
          if (p_sig.backing_net.IsValid() && !plan.merged_nets.contains(p_sig.backing_net.raw)) {
            MergeNet(base.nets[p_sig.backing_net.Index()],
                     merged.nets[stub_sig.backing_net.Index()], part.global_reloc.file_offset,
                     plan.inst_reloc);
            plan.merged_nets.insert(p_sig.backing_net.raw);
            ++res.merged_inout_nets;
          } else if (!p_sig.backing_net.IsValid()) {
            plan.adopt_stub_nets.emplace_back(real_sid, stub_sig.backing_net);
          }
        }
      }
      for (const ArrayId stub_aid : sc.arrays) {
        if (!stub_aid.IsValid() || stub_aid.Index() >= merged.arrays.size()) {
          continue;
        }
        if (const auto r = RelPath(merged.arrays[stub_aid.Index()].full_path, mount_path)) {
          if (const auto pit = part.arr_by_rel.find(std::string(*r)); pit != part.arr_by_rel.end()) {
            host_reloc.array_overrides[stub_aid.raw] =
                plan.inst_reloc.array_overrides.at(pit->second.raw);
            dead_arrs.insert(stub_aid.raw);
          }
        }
      }
    }

    // Fail closed if any partition top-level port could not be bound to the stub boundary.
    for (const SimSignal& s : base.signals) {
      if (s.scope == part.root_id && s.is_port && !bound_part_sigs.contains(s.id.raw)) {
        return ElabErr(fmt::format(
            "partition top-level port '{}' on instance '{}' could not be bound to stub boundary",
            s.name, mount_path));
      }
    }

    for (uint32_t i = 0; i < static_cast<uint32_t>(merged.clockings.size()); ++i) {
      const auto& cb = merged.clockings[i];
      if (!cb.owner_scope.IsValid() || !matched_stub_set.contains(cb.owner_scope.raw)) {
        continue;
      }
      if (const auto r = RelPath(merged.scopes[cb.owner_scope.Index()].full_path, mount_path)) {
        if (const auto pit = part.cb_by_key.find(std::string(*r) + ":" + cb.name);
            pit != part.cb_by_key.end()) {
          host_reloc.clocking_overrides[i] = pit->second + next_cb;
        }
      }
    }
    for (const SimNet& n : base.nets) {
      if (!part.global_nets.contains(n.id.raw) && !plan.merged_nets.contains(n.id.raw)) {
        plan.inst_reloc.net_overrides[n.id.raw] = NetId(next_net++);
      }
    }
    for (const SimCovergroup& cg : base.covergroups) {
      if (!part.global_cgs.contains(cg.id)) {
        plan.inst_reloc.covergroup_overrides[cg.id] = next_cg++;
      }
    }
    plan.inst_reloc.process_offset = next_proc;
    next_proc += part.inst_proc_count;
    next_alias += static_cast<uint32_t>(base.signal_aliases.size());
    next_cb += static_cast<uint32_t>(base.clockings.size());
    next_assert += static_cast<uint32_t>(base.assertions.size());
  }

  for (size_t m = 0; m < plans.size(); ++m) {
    for (const auto& [msc, aidx] : plans[m].attach_aliases) {
      (void)msc;
      if (aidx < merged.signal_aliases.size() && merged.signal_aliases[aidx].target.IsValid() &&
          dead_sigs.contains(merged.signal_aliases[aidx].target.raw)) {
        return ElabErr(fmt::format(
            "stub signal alias '{}' on instance '{}' targets a dead stub signal",
            merged.signal_aliases[aidx].full_path, tasks[m].stub_full_path));
      }
    }
  }

  // Stage B: Lock-free parallel per-mount CloneSimDesign + global strip + RemapSimDesignIds.
  const size_t mount_count = tasks.size();
  std::vector<SimDesign> mounted_designs(mount_count);
  auto exec_mount = [&](size_t m) {
    const MountPlan& plan = plans[m];
    const PartitionState& part = parts[plan.part_idx];
    SimDesign d = CloneSimDesign(part.base);
    std::erase_if(d.dpi_exports,
                  [&](const SimDpiExport& ex) { return part.global_subs.contains(ex.subprogram_id); });

    std::vector<SimProcess> inst_procs;
    inst_procs.reserve(part.inst_proc_count);
    std::unordered_map<uint32_t, ProcessId> proc_map;
    proc_map.reserve(part.inst_proc_count);
    for (SimProcess& p : d.processes) {
      if (part.global_procs.contains(p.id.raw)) {
        continue;
      }
      const auto npid = ProcessId(static_cast<uint32_t>(inst_procs.size()));
      proc_map[p.id.raw] = npid;
      p.id = npid;
      inst_procs.push_back(std::move(p));
    }
    d.processes = std::move(inst_procs);
    for (auto& dm : d.gate_switch.driver_meta) {
      if (dm.proc.IsValid()) {
        const auto it = proc_map.find(dm.proc.raw);
        dm.proc = (it != proc_map.end()) ? it->second : ProcessId::Invalid();
      }
    }
    RemapSimDesignIds(d, plan.inst_reloc);
    mounted_designs[m] = std::move(d);
  };

#if defined(SVPP_HAS_TASKFLOW)
  if (opts.max_jobs != 1u && mount_count > 1u) {
    const size_t hw = std::max<size_t>(1u, std::thread::hardware_concurrency());
    const size_t num_workers = (opts.max_jobs == 0u)
                                   ? std::min<size_t>(hw, mount_count)
                                   : std::min<size_t>(static_cast<size_t>(opts.max_jobs), mount_count);
    tf::Executor executor(num_workers);
    tf::Taskflow taskflow;
    taskflow.for_each_index(size_t{0}, mount_count, size_t{1},
                            [&](size_t m) { exec_mount(m); });
    executor.run(taskflow).wait();
  } else
#endif
  {
    (void)opts;
    for (size_t m = 0; m < mount_count; ++m) {
      exec_mount(m);
    }
  }

  // Stage C: Single deterministic host remap & canonical splice of all mounted instances.
  RemapSimDesignIds(merged, host_reloc);
  for (uint32_t sc_raw : dead_scopes) {
    merged.scopes[sc_raw] = SimScope{.id = ScopeId(sc_raw)};
  }
  for (uint32_t sig_raw : dead_sigs) {
    auto& s = merged.signals[sig_raw];
    s.id = SignalId(sig_raw);
    s.scope = ScopeId::Invalid();
    s.full_path.clear();
    s.backing_net = NetId::Invalid();
  }
  for (uint32_t arr_raw : dead_arrs) {
    auto& a = merged.arrays[arr_raw];
    a.id = ArrayId(arr_raw);
    a.scope = ScopeId::Invalid();
    a.full_path.clear();
  }

  merged.scopes.resize(next_scope);
  merged.signals.resize(next_sig);
  merged.arrays.resize(next_arr);
  merged.nets.resize(next_net);
  merged.subprograms.resize(next_sub);
  merged.covergroups.resize(next_cg);

  for (size_t m = 0; m < mount_count; ++m) {
    const MountPlan& plan = plans[m];
    SimDesign& md = mounted_designs[m];

    std::unordered_set<uint32_t> absorbed_targets;
    for (const auto& [msc, aidx] : plan.attach_aliases) {
      (void)msc;
      if (aidx < merged.signal_aliases.size() && merged.signal_aliases[aidx].target.IsValid()) {
        absorbed_targets.insert(merged.signal_aliases[aidx].target.raw);
      }
    }
    ScopeId effective_parent = plan.stub_parent;
    if (effective_parent.IsValid()) {
      if (const auto pit = host_reloc.scope_overrides.find(effective_parent.raw);
          pit != host_reloc.scope_overrides.end()) {
        effective_parent = pit->second;
      }
    }
    for (SimScope& sc : md.scopes) {
      if (!sc.id.IsValid() || sc.id.raw < pre_scope) {
        continue;
      }
      if (!absorbed_targets.empty()) {
        std::erase_if(sc.signals, [&](SignalId sid) { return absorbed_targets.contains(sid.raw); });
      }
      if (sc.id == plan.mounted_root) {
        sc.name = plan.stub_name;
        sc.parent = effective_parent;
      }
      merged.scopes[sc.id.Index()] = std::move(sc);
    }
    for (const auto& [msc, ch] : plan.reparent_children) {
      merged.scopes[msc.Index()].children.push_back(ch);
    }
    for (const auto& [msc, aidx] : plan.attach_aliases) {
      merged.scopes[msc.Index()].signal_aliases.push_back(aidx);
    }
    std::unordered_set<uint32_t> keep_sigs;
    for (SimSignal& s : md.signals) {
      if (s.id.IsValid() && s.id.raw >= pre_sig) {
        keep_sigs.insert(s.id.raw);
        merged.signals[s.id.Index()] = std::move(s);
      }
    }
    for (const auto& [rsid, snet] : plan.adopt_stub_nets) {
      merged.signals[rsid.Index()].backing_net = snet;
    }
    for (auto& [k, v] : md.signal_packed_dims) {
      if (keep_sigs.contains(k)) {
        merged.signal_packed_dims.emplace(k, std::move(v));
      }
    }
    for (auto& [k, v] : md.signal_unpacked_dims) {
      if (keep_sigs.contains(k)) {
        merged.signal_unpacked_dims.emplace(k, std::move(v));
      }
    }
    for (SimArray& a : md.arrays) {
      if (a.id.IsValid() && a.id.raw >= pre_arr) {
        merged.arrays[a.id.Index()] = std::move(a);
      }
    }
    for (SimNet& n : md.nets) {
      if (n.id.IsValid() && n.id.raw >= pre_net) {
        merged.nets[n.id.Index()] = std::move(n);
      }
    }
    for (SimCovergroup& cg : md.covergroups) {
      if (cg.id >= pre_cg) {
        merged.covergroup_by_name.try_emplace(cg.name, cg.id);
        merged.covergroups[cg.id] = std::move(cg);
      }
    }
    for (SimSubprogram& sub : md.subprograms) {
      if (sub.id >= pre_sub) {
        merged.subprograms[sub.id] = std::move(sub);
      }
    }
    AppendMove(merged.signal_aliases, md.signal_aliases);
    AppendMove(merged.clockings, md.clockings);
    AppendMove(merged.assertions, md.assertions);
    AppendMove(merged.dpi_exports, md.dpi_exports);
    AppendMove(merged.processes, md.processes);
    AppendMove(merged.gls.udp_instances, md.gls.udp_instances);
    AppendMove(merged.gls.specify_paths, md.gls.specify_paths);
    AppendMove(merged.gls.timing_checks, md.gls.timing_checks);
    AppendMove(merged.gate_switch.switches, md.gate_switch.switches);
    AppendMove(merged.gate_switch.pulls, md.gate_switch.pulls);
    AppendMove(merged.gate_switch.aliases, md.gate_switch.aliases);
    AppendMove(merged.gate_switch.array_bridges, md.gate_switch.array_bridges);
    AppendMove(merged.gate_switch.net_meta, md.gate_switch.net_meta);
    AppendMove(merged.gate_switch.driver_meta, md.gate_switch.driver_meta);
  }

  for (uint32_t i = 0; i < static_cast<uint32_t>(merged.processes.size()); ++i) {
    merged.processes[i].id = ProcessId(i);
  }
  std::stable_partition(merged.processes.begin(), merged.processes.end(),
                        [](const SimProcess& p) { return p.is_var_init; });
  std::vector<ProcessId> old_to_new(merged.processes.size(), ProcessId::Invalid());
  for (uint32_t i = 0; i < static_cast<uint32_t>(merged.processes.size()); ++i) {
    if (const auto old_idx = static_cast<uint32_t>(merged.processes[i].id.Index());
        old_idx < old_to_new.size()) {
      old_to_new[old_idx] = ProcessId(i);
    }
    merged.processes[i].id = ProcessId(i);
  }
  for (auto& dm : merged.gate_switch.driver_meta) {
    if (dm.proc.IsValid() && dm.proc.Index() < old_to_new.size()) {
      dm.proc = old_to_new[dm.proc.Index()];
    }
  }
  RebuildGateSwitchMaps(merged.gate_switch);
  merged.RebuildPathIndices();
  PrecomputeExprTypes(merged);

  res.design = std::move(merged);
  res.mounted_partitions = static_cast<uint32_t>(mounts.size());
  res.mounted_instances = static_cast<uint32_t>(mount_count);
  return res;
}

}  // namespace svpp::ir
