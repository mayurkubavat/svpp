// =============================================================================
// libs/svpp_sim/src/kernel_profiler_debug.cpp — Simulation Profiler, Hung-Process
//     Introspection, Driver/Load Connectivity, Dump Control & Transactions
// =============================================================================

/// @file kernel_profiler_debug.cpp
/// @brief Low-overhead process/constraint/class-allocation profiler and hung-process/fanout
/// introspection.

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <unordered_map>

#include "kernel_internal.hpp"
#include "svpp/sim/profiler_debug.hpp"

namespace svpp::sim {

namespace detail {
void AppendPhaseStatsToJson(yyjson_mut_doc* doc, yyjson_mut_val* root, const PhaseProfileStats& ps);
void AppendPhaseStatsText(std::string& out, const PhaseProfileStats& ps);
}  // namespace detail

namespace {

std::string_view ProcessKindName(ir::SimProcessKind kind) noexcept {
  switch (kind) {
    case ir::SimProcessKind::kInitial:
      return "initial";
    case ir::SimProcessKind::kFinal:
      return "final";
    case ir::SimProcessKind::kAlways:
      return "always";
    case ir::SimProcessKind::kAlwaysComb:
      return "always_comb";
    case ir::SimProcessKind::kAlwaysFf:
      return "always_ff";
    case ir::SimProcessKind::kAlwaysLatch:
      return "always_latch";
    case ir::SimProcessKind::kContinuousAssign:
      return "continuous_assign";
    case ir::SimProcessKind::kGatePrimitive:
      return "gate_primitive";
  }
  return "process";
}

std::string_view EdgeName(ir::IrEdge e) noexcept {
  switch (e) {
    case ir::IrEdge::kPosedge:
      return "posedge ";
    case ir::IrEdge::kNegedge:
      return "negedge ";
    case ir::IrEdge::kEdge:
      return "edge ";
    case ir::IrEdge::kLevel:
      return "";
  }
  return "";
}

std::string FormatDebugLoc(const ir::SimDesign& design, SourceLoc loc, ScopeId scope) {
  if (!design.IsScopeDebugAllowed(scope)) {
    return "<protected>";
  }
  if (!loc.IsKnown()) {
    return {};
  }
  const uint32_t eff_file = loc.HasExpansion() ? loc.expansion_file : loc.file;
  const uint32_t eff_line = loc.HasExpansion() ? loc.expansion_line : loc.line;
  if (eff_file >= 1u && (eff_file - 1u) < design.files.size()) {
    if (design.files[eff_file - 1u].ip_protected) {
      return "<protected>";
    }
    return fmt::format("{}:{}", design.files[eff_file - 1u].path, eff_line);
  }
  return fmt::format("file{}:{}", eff_file, eff_line);
}

}  // namespace

// =============================================================================
// Profiler Initialization, Recording & Report Serialization
// =============================================================================

void Kernel::Impl::InitProfiler(const ir::SimDesign& design, const RunOptions& opts) {
  profiler_enabled = opts.profile.enabled;
  profile_json_path = opts.profile.json_output_path;
  if (MatchTestPlusarg(opts.plusargs, "svpp_profile")) {
    profiler_enabled = true;
  }
  if (auto jpath = MatchValuePlusarg(opts.plusargs, "svpp_profile_json=%s", 64, false);
      jpath.has_value() && jpath->is_string && !jpath->str.empty()) {
    profiler_enabled = true;
    profile_json_path = std::filesystem::path(jpath->str);
  }
  proc_profile.assign(design.processes.size(), ProcProfileCounter{});
  constraint_profile.clear();
  class_alloc_counts.assign(design.classes.size(), 0u);
  InitPhaseProfiler(opts);
}

void Kernel::Impl::RecordProcessProfile(ProcessId pid, uint64_t elapsed_ns) noexcept {
  if (!profiler_enabled || !pid.IsValid()) {
    return;
  }
  if (pid.Index() >= proc_profile.size()) {
    proc_profile.resize(pid.Index() + 1u);
  }
  ProcProfileCounter& c = proc_profile[pid.Index()];
  ++c.call_count;
  c.total_ns += elapsed_ns;
  c.max_ns = std::max(c.max_ns, elapsed_ns);
}

void Kernel::Impl::RecordConstraintProfile(std::string_view class_name, bool sat,
                                           uint64_t elapsed_ns) {
  if (!profiler_enabled) {
    return;
  }
  ConstraintProfileCounter& c = constraint_profile[std::string(class_name)];
  ++c.call_count;
  if (sat) {
    ++c.sat_count;
  } else {
    ++c.unsat_count;
  }
  c.total_ns += elapsed_ns;
  c.max_ns = std::max(c.max_ns, elapsed_ns);
}

void Kernel::Impl::RecordClassAlloc(ClassId cid) noexcept {
  if (!cid.IsValid()) {
    return;
  }
  if (cid.Index() >= class_alloc_counts.size()) {
    class_alloc_counts.resize(cid.Index() + 1u, 0u);
  }
  ++class_alloc_counts[cid.Index()];
}

void Kernel::Impl::FlushProfilerOutputIfConfigured() const {
  if (!profiler_enabled || !profile_json_path.has_value() || owner_kernel_ == nullptr) {
    return;
  }
  std::filesystem::path out_p = *profile_json_path;
  if (out_p.is_relative() && !active_work_dir.empty()) {
    out_p = active_work_dir / out_p;
  }
  const ProfileReport rep = owner_kernel_->CaptureProfileReport();
  const Status st = rep.WriteJson(out_p);
  (void)st;
}

ProfileReport Kernel::CaptureProfileReport() const {
  ProfileReport rep;
  rep.enabled = impl_->profiler_enabled || impl_->phase_profile_enabled_;
  rep.sim_end_time = now_;
  rep.total_deltas = impl_->delta_count;
  rep.gc_stats = impl_->hvl_heap.GcStats();
  rep.phase_stats = impl_->phase_stats_;
  rep.phase_stats.enabled = impl_->phase_profile_enabled_;

  std::unordered_map<std::string, size_t> mod_idx;
  for (size_t i = 0; i < design_.processes.size(); ++i) {
    const ir::SimProcess& p = design_.processes[i];
    const auto ctr =
        (i < impl_->proc_profile.size()) ? impl_->proc_profile[i] : Impl::ProcProfileCounter{};
    std::string spath;
    std::string mname;
    if (p.scope.IsValid() && p.scope.Index() < design_.scopes.size()) {
      spath = design_.scopes[p.scope.Index()].full_path;
      mname = design_.scopes[p.scope.Index()].module_name;
    }
    rep.total_profiled_ns += ctr.total_ns;
    rep.processes.push_back(ProcessProfileEntry{
        .id = p.id,
        .scope_path = spath,
        .module_name = mname,
        .kind = std::string(ProcessKindName(p.kind)),
        .source_loc = FormatDebugLoc(design_, p.loc, p.scope),
        .call_count = ctr.call_count,
        .total_ns = ctr.total_ns,
        .max_ns = ctr.max_ns,
    });

    const std::string mkey = spath.empty() ? "<root>" : spath;
    auto it = mod_idx.find(mkey);
    if (it == mod_idx.end()) {
      const size_t idx = rep.modules.size();
      mod_idx.emplace(mkey, idx);
      rep.modules.push_back(ModuleProfileEntry{
          .scope_path = mkey,
          .module_name = mname,
          .process_count = 1u,
          .total_calls = ctr.call_count,
          .total_ns = ctr.total_ns,
      });
    } else {
      ModuleProfileEntry& me = rep.modules[it->second];
      ++me.process_count;
      me.total_calls += ctr.call_count;
      me.total_ns += ctr.total_ns;
    }
  }

  std::ranges::sort(rep.processes, [](const ProcessProfileEntry& a, const ProcessProfileEntry& b) {
    if (a.total_ns != b.total_ns) {
      return a.total_ns > b.total_ns;
    }
    return a.id.raw < b.id.raw;
  });
  std::ranges::sort(rep.modules, [](const ModuleProfileEntry& a, const ModuleProfileEntry& b) {
    if (a.total_ns != b.total_ns) {
      return a.total_ns > b.total_ns;
    }
    return a.scope_path < b.scope_path;
  });

  for (const auto& [cname, c] : impl_->constraint_profile) {
    rep.constraints.push_back(ConstraintProfileEntry{
        .class_name = cname,
        .call_count = c.call_count,
        .sat_count = c.sat_count,
        .unsat_count = c.unsat_count,
        .total_ns = c.total_ns,
        .max_ns = c.max_ns,
    });
  }
  std::ranges::sort(rep.constraints,
                    [](const ConstraintProfileEntry& a, const ConstraintProfileEntry& b) {
                      if (a.total_ns != b.total_ns) {
                        return a.total_ns > b.total_ns;
                      }
                      return a.class_name < b.class_name;
                    });

  // Live per-class HVL heap object & byte attribution.
  std::unordered_map<uint32_t, ClassHeapProfileEntry> by_class;
  const auto& objs = impl_->hvl_heap.Objects();
  for (uint32_t id = 1u; id < objs.size(); ++id) {
    if (!impl_->hvl_heap.IsObjectAlive(id)) {
      continue;
    }
    const ClassObjectSlot& slot = objs[id];
    const uint32_t cidx =
        slot.class_id.IsValid() ? static_cast<uint32_t>(slot.class_id.Index()) : UINT32_MAX;
    ClassHeapProfileEntry& entry = by_class[cidx];
    if (entry.class_name.empty()) {
      entry.class_name = (slot.class_id.IsValid() && slot.class_id.Index() < design_.classes.size())
                             ? design_.classes[slot.class_id.Index()].name
                             : "<anonymous_class>";
    }
    uint64_t obj_bytes = sizeof(ClassObjectSlot);
    for (const HvlValue& fv : slot.fields) {
      obj_bytes += HvlHeap::EstimateValueBytes(fv);
    }
    ++entry.live_objects;
    entry.live_bytes += obj_bytes;
    ++rep.total_live_objects;
    rep.total_live_heap_bytes += obj_bytes;
  }
  for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
    const uint64_t allocs =
        (ci < impl_->class_alloc_counts.size()) ? impl_->class_alloc_counts[ci] : 0u;
    if (allocs == 0u && !by_class.contains(static_cast<uint32_t>(ci))) {
      continue;
    }
    ClassHeapProfileEntry& e = by_class[static_cast<uint32_t>(ci)];
    if (e.class_name.empty()) {
      e.class_name = design_.classes[ci].name;
    }
    e.total_allocated = std::max(allocs, e.live_objects);
  }
  for (auto& [cid, e] : by_class) {
    (void)cid;
    if (e.total_allocated < e.live_objects) {
      e.total_allocated = e.live_objects;
    }
    rep.heap_classes.push_back(std::move(e));
  }
  std::ranges::sort(rep.heap_classes,
                    [](const ClassHeapProfileEntry& a, const ClassHeapProfileEntry& b) {
                      if (a.live_bytes != b.live_bytes) {
                        return a.live_bytes > b.live_bytes;
                      }
                      return a.class_name < b.class_name;
                    });

  for (uint32_t i = 1u; i < impl_->hvl_heap.Queues().size(); ++i) {
    if (impl_->hvl_heap.IsQueueAlive(i)) {
      ++rep.queue_count;
    }
  }
  for (uint32_t i = 1u; i < impl_->hvl_heap.DynArrays().size(); ++i) {
    if (impl_->hvl_heap.IsDynArrayAlive(i)) {
      ++rep.dyn_array_count;
    }
  }
  for (uint32_t i = 1u; i < impl_->hvl_heap.AssocArrays().size(); ++i) {
    if (impl_->hvl_heap.IsAssocArrayAlive(i)) {
      ++rep.assoc_array_count;
    }
  }
  return rep;
}

std::string ProfileReport::ToJson() const {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.profile/1");
  yyjson_mut_obj_add_bool(doc, root, "enabled", enabled);
  yyjson_mut_obj_add_uint(doc, root, "sim_end_time", sim_end_time);
  yyjson_mut_obj_add_uint(doc, root, "total_deltas", total_deltas);
  yyjson_mut_obj_add_uint(doc, root, "total_profiled_ns", total_profiled_ns);

  yyjson_mut_val* mods = yyjson_mut_arr(doc);
  for (const ModuleProfileEntry& m : modules) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "scope_path", m.scope_path.data(), m.scope_path.size());
    yyjson_mut_obj_add_strncpy(doc, o, "module_name", m.module_name.data(), m.module_name.size());
    yyjson_mut_obj_add_uint(doc, o, "process_count", m.process_count);
    yyjson_mut_obj_add_uint(doc, o, "total_calls", m.total_calls);
    yyjson_mut_obj_add_uint(doc, o, "total_ns", m.total_ns);
    yyjson_mut_arr_append(mods, o);
  }
  yyjson_mut_obj_add_val(doc, root, "modules", mods);

  yyjson_mut_val* procs_arr = yyjson_mut_arr(doc);
  for (const ProcessProfileEntry& p : processes) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "process_id", p.id.raw);
    yyjson_mut_obj_add_strncpy(doc, o, "scope_path", p.scope_path.data(), p.scope_path.size());
    yyjson_mut_obj_add_strncpy(doc, o, "kind", p.kind.data(), p.kind.size());
    yyjson_mut_obj_add_strncpy(doc, o, "source_loc", p.source_loc.data(), p.source_loc.size());
    yyjson_mut_obj_add_uint(doc, o, "call_count", p.call_count);
    yyjson_mut_obj_add_uint(doc, o, "total_ns", p.total_ns);
    yyjson_mut_obj_add_uint(doc, o, "max_ns", p.max_ns);
    yyjson_mut_arr_append(procs_arr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "processes", procs_arr);

  yyjson_mut_val* crv_arr = yyjson_mut_arr(doc);
  for (const ConstraintProfileEntry& c : constraints) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "class_name", c.class_name.data(), c.class_name.size());
    yyjson_mut_obj_add_uint(doc, o, "call_count", c.call_count);
    yyjson_mut_obj_add_uint(doc, o, "sat_count", c.sat_count);
    yyjson_mut_obj_add_uint(doc, o, "unsat_count", c.unsat_count);
    yyjson_mut_obj_add_uint(doc, o, "total_ns", c.total_ns);
    yyjson_mut_obj_add_uint(doc, o, "max_ns", c.max_ns);
    yyjson_mut_arr_append(crv_arr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "constraints", crv_arr);

  yyjson_mut_val* heap_obj = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_uint(doc, heap_obj, "total_live_objects", total_live_objects);
  yyjson_mut_obj_add_uint(doc, heap_obj, "total_live_heap_bytes", total_live_heap_bytes);
  yyjson_mut_obj_add_uint(doc, heap_obj, "queue_count", queue_count);
  yyjson_mut_obj_add_uint(doc, heap_obj, "dyn_array_count", dyn_array_count);
  yyjson_mut_obj_add_uint(doc, heap_obj, "assoc_array_count", assoc_array_count);
  yyjson_mut_obj_add_uint(doc, heap_obj, "gc_collections", gc_stats.collections);
  yyjson_mut_obj_add_uint(doc, heap_obj, "gc_reclaimed_objects", gc_stats.reclaimed_objects);
  yyjson_mut_val* cls_arr = yyjson_mut_arr(doc);
  for (const ClassHeapProfileEntry& ch : heap_classes) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "class_name", ch.class_name.data(), ch.class_name.size());
    yyjson_mut_obj_add_uint(doc, o, "live_objects", ch.live_objects);
    yyjson_mut_obj_add_uint(doc, o, "total_allocated", ch.total_allocated);
    yyjson_mut_obj_add_uint(doc, o, "live_bytes", ch.live_bytes);
    yyjson_mut_arr_append(cls_arr, o);
  }
  yyjson_mut_obj_add_val(doc, heap_obj, "classes", cls_arr);
  yyjson_mut_obj_add_val(doc, root, "heap", heap_obj);
  detail::AppendPhaseStatsToJson(doc, root, phase_stats);

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::string ProfileReport::ToText() const {
  std::string out;
  out += fmt::format("sv++ Simulation Profile (t={}, deltas={}, total_ns={})\n", sim_end_time,
                     total_deltas, total_profiled_ns);
  out += fmt::format("Modules ({}):\n", modules.size());
  for (const ModuleProfileEntry& m : modules) {
    out += fmt::format("  {} [{}]: procs={} calls={} total_ns={}\n", m.scope_path, m.module_name,
                       m.process_count, m.total_calls, m.total_ns);
  }
  if (!constraints.empty()) {
    out += fmt::format("Constraints ({}):\n", constraints.size());
    for (const ConstraintProfileEntry& c : constraints) {
      out += fmt::format("  {}: calls={} sat={} unsat={} total_ns={}\n", c.class_name, c.call_count,
                         c.sat_count, c.unsat_count, c.total_ns);
    }
  }
  out += fmt::format("Heap: live_objects={} live_bytes={} classes={}\n", total_live_objects,
                     total_live_heap_bytes, heap_classes.size());
  for (const ClassHeapProfileEntry& ch : heap_classes) {
    out += fmt::format("  {}: live={} alloc={} bytes={}\n", ch.class_name, ch.live_objects,
                       ch.total_allocated, ch.live_bytes);
  }
  detail::AppendPhaseStatsText(out, phase_stats);
  return out;
}

Status ProfileReport::WriteJson(const std::filesystem::path& path) const {
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to write profile JSON '{}'", path.string())));
  }
  const std::string json = ToJson();
  ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
  ofs.flush();
  return ofs.good() ? OkStatus()
                    : std::unexpected(Error::Make(
                          ErrorCode::kIo,
                          fmt::format("failed flushing profile JSON '{}'", path.string())));
}

// =============================================================================
// Hung-Process & UVM Objection Call-Stack Introspection
// =============================================================================

HungProcessReport Kernel::InspectHungProcesses() const {
  HungProcessReport rep;
  rep.time = now_;
  rep.delta = impl_->current_delta;

  // Build reverse maps for wait reasons: dynamic signal waiters, delays, events, semaphores,
  // mailboxes, cond waiters, and wait_order waiters.
  std::unordered_map<uint32_t, std::string> wait_desc;
  for (size_t si = 0; si < impl_->static_edge_fanout_.size() && si < design_.signals.size(); ++si) {
    impl_->static_edge_fanout_[si].ForEach([&](const auto& w) {
      if (w.proc.IsValid() && w.proc.Index() < impl_->procs.size() &&
          impl_->procs[w.proc.Index()].waiting_on_static_event) {
        const std::string item =
            fmt::format("@({}{})", EdgeName(w.edge), design_.signals[si].full_path);
        auto& s = wait_desc[w.proc.raw];
        if (!s.empty()) {
          s += ", ";
        }
        s += item;
      }
    });
  }
  for (size_t si = 0; si < impl_->dynamic_waiters.size() && si < design_.signals.size(); ++si) {
    for (const auto& w : impl_->dynamic_waiters[si]) {
      if (!w.proc.IsValid() || w.proc.Index() >= impl_->procs.size() ||
          w.wait_gen != impl_->procs[w.proc.Index()].wait_gen) {
        continue;
      }
      const std::string item =
          fmt::format("@({}{})", EdgeName(w.edge), design_.signals[si].full_path);
      auto& s = wait_desc[w.proc.raw];
      if (!s.empty()) {
        s += ", ";
      }
      s += item;
    }
  }
  for (ProcessId cpid : impl_->cond_waiters) {
    wait_desc[cpid.raw] = "wait(condition)";
  }
  for (const auto& [wake_t, slot] : impl_->time_wheel) {
    for (ProcessId pid : slot.wake_procs) {
      wait_desc[pid.raw] = fmt::format("#delay (wake at t={})", wake_t);
    }
  }
  for (size_t ei = 1u; ei < impl_->hvl_heap.Events().size(); ++ei) {
    for (ProcessId pid : impl_->hvl_heap.Events()[ei].waiters) {
      wait_desc[pid.raw] = fmt::format("@(event #{})", ei);
    }
  }
  for (size_t si = 1u; si < impl_->hvl_heap.Semaphores().size(); ++si) {
    const SemaphoreSlot& sem = impl_->hvl_heap.Semaphores()[si];
    for (const auto& w : sem.waiters) {
      wait_desc[w.proc.raw] =
          fmt::format("semaphore(#{}).get({}) [keys={}]", si, w.requested, sem.keys);
    }
  }
  for (size_t mi = 1u; mi < impl_->hvl_heap.Mailboxes().size(); ++mi) {
    const MailboxSlot& mb = impl_->hvl_heap.Mailboxes()[mi];
    for (ProcessId pid : mb.get_waiters) {
      wait_desc[pid.raw] = fmt::format("mailbox(#{}).get() [size=0]", mi);
    }
    for (ProcessId pid : mb.put_waiters) {
      wait_desc[pid.raw] = fmt::format("mailbox(#{}).put() [full bound={}]", mi, mb.bound);
    }
  }
  for (const auto& wo : impl_->wait_order_waiters) {
    wait_desc[wo.proc.raw] =
        fmt::format("wait_order(step {}/{})", wo.next_idx, wo.event_handles.size());
  }

  for (size_t i = 0; i < impl_->procs.size(); ++i) {
    const Impl::ProcRuntime& pr = impl_->procs[i];
    if (pr.IsTerminal()) {
      continue;
    }
    const ProcessId pid(static_cast<uint32_t>(i));
    ProcessDebugInfo info;
    info.id = pid;
    if (pr.owner_scope.IsValid() && pr.owner_scope.Index() < design_.scopes.size()) {
      info.scope_path = design_.scopes[pr.owner_scope.Index()].full_path;
    }
    if (i < design_.processes.size()) {
      info.process_kind = std::string(ProcessKindName(design_.processes[i].kind));
    } else {
      info.process_kind = "fork_branch";
    }

    // Classify live wait state.
    if (pr.suspended) {
      info.state = "suspended";
      info.wait_reason = "process.suspend()";
      info.is_hung_candidate = true;
    } else if (pr.IsBlockedOn(Impl::ProcWaitKind::kFork)) {
      info.state = "waiting_fork";
      info.wait_reason = pr.waiting_fork_group == 0u
                             ? "wait fork"
                             : fmt::format("fork..join(group #{})", pr.waiting_fork_group);
      info.is_hung_candidate = true;
    } else if (pr.IsBlockedOn(Impl::ProcWaitKind::kDelay)) {
      info.state = "waiting_delay";
      info.wait_reason = wait_desc.contains(pid.raw) ? wait_desc[pid.raw] : "#delay";
      info.is_hung_candidate = false;
    } else if (pr.IsBlockedOn(Impl::ProcWaitKind::kInactiveZero)) {
      info.state = "waiting_inactive";
      info.wait_reason = "#0";
      info.is_hung_candidate = false;
    } else if (pr.IsBlocked() || wait_desc.contains(pid.raw)) {
      info.state = "waiting";
      info.wait_reason = wait_desc.contains(pid.raw) ? wait_desc[pid.raw] : "waiting_event";
      info.is_hung_candidate = true;
    } else if (pr.queued_active) {
      info.state = "ready";
      info.wait_reason = "queued_active";
      info.is_hung_candidate = false;
    } else {
      info.state = "idle";
      info.wait_reason = "idle";
    }

    // Reconstruct active call-stack frames bottom-to-top.
    auto frame_kind_name = [](Impl::ExecFrame::Kind k) -> std::string_view {
      switch (k) {
        case Impl::ExecFrame::Kind::kStmt:
          return "stmt";
        case Impl::ExecFrame::Kind::kBlock:
          return "block";
        case Impl::ExecFrame::Kind::kFor:
          return "for";
        case Impl::ExecFrame::Kind::kWhile:
          return "while";
        case Impl::ExecFrame::Kind::kRepeat:
          return "repeat";
        case Impl::ExecFrame::Kind::kForever:
          return "forever";
        case Impl::ExecFrame::Kind::kAlwaysLoop:
          return "always";
        case Impl::ExecFrame::Kind::kTaskCall:
          return "task_call";
        case Impl::ExecFrame::Kind::kCycleDelay:
          return "cycle_delay";
        case Impl::ExecFrame::Kind::kDpiTaskResume:
          return "dpi_task";
        case Impl::ExecFrame::Kind::kBlockingIntraDelay:
          return "blocking_intra_delay";
      }
      return "frame";
    };
    for (const Impl::ExecFrame& fr : pr.frames) {
      CallStackFrame cf;
      cf.frame_kind = std::string(frame_kind_name(fr.kind));
      if (fr.kind == Impl::ExecFrame::Kind::kTaskCall &&
          fr.subprogram_id < design_.subprograms.size()) {
        const ir::SimSubprogram& sub = design_.subprograms[fr.subprogram_id];
        cf.name = sub.full_path;
        cf.source_loc = FormatDebugLoc(design_, sub.loc, pr.owner_scope);
      } else {
        cf.name = info.scope_path.empty()
                      ? info.process_kind
                      : fmt::format("{}.{}", info.scope_path, info.process_kind);
        if (fr.stmt != nullptr) {
          cf.source_loc = FormatDebugLoc(design_, fr.stmt->loc, pr.owner_scope);
        } else if (i < design_.processes.size()) {
          cf.source_loc = FormatDebugLoc(design_, design_.processes[i].loc, pr.owner_scope);
        }
      }
      info.stack_frames.push_back(std::move(cf));
    }
    if (info.stack_frames.empty() && i < design_.processes.size()) {
      info.stack_frames.push_back(CallStackFrame{
          .name = fmt::format("{}.{}", info.scope_path, info.process_kind),
          .frame_kind = "process_entry",
          .source_loc = FormatDebugLoc(design_, design_.processes[i].loc, pr.owner_scope),
      });
    }

    if (info.is_hung_candidate) {
      rep.hung_processes.push_back(info);
    }
    rep.active_processes.push_back(std::move(info));
  }

  // Scan live HVL heap for raised UVM objections (classes named `*objection*` with count > 0).
  const auto& objs = impl_->hvl_heap.Objects();
  for (uint32_t id = 1u; id < objs.size(); ++id) {
    if (!impl_->hvl_heap.IsObjectAlive(id)) {
      continue;
    }
    const ClassObjectSlot& slot = objs[id];
    if (!slot.class_id.IsValid() || slot.class_id.Index() >= design_.classes.size()) {
      continue;
    }
    const ir::SimClassDef& cdef = design_.classes[slot.class_id.Index()];
    std::string low_name = cdef.name;
    for (char& c : low_name) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (!low_name.contains("objection")) {
      continue;
    }
    int64_t raised = 0;
    std::string obj_name = cdef.name;
    for (const ir::ClassFieldMeta& fm : cdef.fields) {
      if (fm.field_index >= slot.fields.size()) {
        continue;
      }
      const HvlValue& fv = slot.fields[fm.field_index];
      if ((fm.name == "m_name" || fm.name == "name") && fv.is_string && !fv.str.empty()) {
        obj_name = fv.str;
      } else if (fm.name == "m_total_count" || fm.name == "m_objection_count" ||
                 fm.name == "raised_count" || fm.name == "count") {
        const auto v = static_cast<int64_t>(fv.bits.Resize(64, true).ToU64().value_or(0));
        raised = std::max(raised, v);
      }
    }
    if (raised > 0) {
      rep.active_objections.push_back(ActiveObjectionInfo{
          .class_name = cdef.name,
          .object_id = ObjectId(id),
          .name = std::move(obj_name),
          .raised_count = raised,
      });
    }
  }
  return rep;
}

std::string HungProcessReport::ToJson() const {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.hung_processes/1");
  yyjson_mut_obj_add_uint(doc, root, "time", time);
  yyjson_mut_obj_add_uint(doc, root, "delta", delta);

  auto encode_procs = [&](const std::vector<ProcessDebugInfo>& list) {
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (const ProcessDebugInfo& p : list) {
      yyjson_mut_val* o = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_uint(doc, o, "process_id", p.id.raw);
      yyjson_mut_obj_add_strncpy(doc, o, "scope_path", p.scope_path.data(), p.scope_path.size());
      yyjson_mut_obj_add_strncpy(doc, o, "kind", p.process_kind.data(), p.process_kind.size());
      yyjson_mut_obj_add_strncpy(doc, o, "state", p.state.data(), p.state.size());
      yyjson_mut_obj_add_strncpy(doc, o, "wait_reason", p.wait_reason.data(), p.wait_reason.size());
      yyjson_mut_obj_add_bool(doc, o, "is_hung_candidate", p.is_hung_candidate);
      yyjson_mut_val* frs = yyjson_mut_arr(doc);
      for (const CallStackFrame& fr : p.stack_frames) {
        yyjson_mut_val* fo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strncpy(doc, fo, "name", fr.name.data(), fr.name.size());
        yyjson_mut_obj_add_strncpy(doc, fo, "frame_kind", fr.frame_kind.data(),
                                   fr.frame_kind.size());
        yyjson_mut_obj_add_strncpy(doc, fo, "source_loc", fr.source_loc.data(),
                                   fr.source_loc.size());
        yyjson_mut_arr_append(frs, fo);
      }
      yyjson_mut_obj_add_val(doc, o, "stack_frames", frs);
      yyjson_mut_arr_append(arr, o);
    }
    return arr;
  };

  yyjson_mut_obj_add_val(doc, root, "hung_processes", encode_procs(hung_processes));
  yyjson_mut_obj_add_val(doc, root, "active_processes", encode_procs(active_processes));

  yyjson_mut_val* objs = yyjson_mut_arr(doc);
  for (const ActiveObjectionInfo& ob : active_objections) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "class_name", ob.class_name.data(), ob.class_name.size());
    yyjson_mut_obj_add_uint(doc, o, "object_id", ob.object_id.raw);
    yyjson_mut_obj_add_strncpy(doc, o, "name", ob.name.data(), ob.name.size());
    yyjson_mut_obj_add_sint(doc, o, "raised_count", ob.raised_count);
    yyjson_mut_arr_append(objs, o);
  }
  yyjson_mut_obj_add_val(doc, root, "active_objections", objs);

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::string HungProcessReport::ToText() const {
  std::string out = fmt::format(
      "Hung-Process Introspection @ t={} delta={} (hung={}, active={}, "
      "objections={})\n",
      time, delta, hung_processes.size(), active_processes.size(), active_objections.size());
  for (const ProcessDebugInfo& p : hung_processes) {
    out += fmt::format("  [proc #{}] {} ({}) state={} wait='{}'\n", p.id.raw, p.scope_path,
                       p.process_kind, p.state, p.wait_reason);
    for (const CallStackFrame& fr : p.stack_frames) {
      out += fmt::format("      -> {} [{}] ({})\n", fr.name, fr.frame_kind, fr.source_loc);
    }
  }
  for (const ActiveObjectionInfo& ob : active_objections) {
    out += fmt::format("  [objection] {} '{}' raised_count={}\n", ob.class_name, ob.name,
                       ob.raised_count);
  }
  return out;
}

// =============================================================================
// Driver / Load Structural & Live Signal Connectivity Trace
// =============================================================================

SignalConnectivityReport Kernel::TraceSignalDriversAndLoads(std::string_view signal_path) const {
  SignalConnectivityReport rep;
  rep.signal_path = std::string(signal_path);
  const auto sid = design_.FindSignal(signal_path);
  if (!sid.has_value()) {
    return rep;
  }
  if (!design_.IsSignalDebugAllowed(*sid)) {
    rep.protected_redacted = true;
    rep.current_value = "<protected>";
    return rep;
  }
  if (const auto val = state_.ReadEffective(*sid); val.has_value()) {
    rep.current_value = val->FormatCompactSv();
    rep.has_x = val->HasX();
  }
  auto build_edge = [&](const ir::SimProcess& p) {
    SignalDriverLoadEdge edge;
    edge.process = p.id;
    edge.process_kind = std::string(ProcessKindName(p.kind));
    if (p.scope.IsValid() && p.scope.Index() < design_.scopes.size()) {
      edge.scope_path = design_.scopes[p.scope.Index()].full_path;
    }
    edge.source_loc = FormatDebugLoc(design_, p.loc, p.scope);
    for (SignalId r : p.read_signals) {
      if (r.IsValid() && r.Index() < design_.signals.size() && design_.IsSignalDebugAllowed(r)) {
        edge.inputs.push_back(design_.signals[r.Index()].full_path);
      }
    }
    for (SignalId w : p.write_signals) {
      if (w.IsValid() && w.Index() < design_.signals.size() && design_.IsSignalDebugAllowed(w)) {
        edge.outputs.push_back(design_.signals[w.Index()].full_path);
      }
    }
    return edge;
  };
  for (const ir::SimProcess& p : design_.processes) {
    if (std::ranges::find(p.write_signals, *sid) != p.write_signals.end()) {
      rep.drivers.push_back(build_edge(p));
    }
    if (std::ranges::find(p.read_signals, *sid) != p.read_signals.end()) {
      rep.loads.push_back(build_edge(p));
    }
  }
  return rep;
}

}  // namespace svpp::sim
