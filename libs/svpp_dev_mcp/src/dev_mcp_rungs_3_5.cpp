/// @file dev_mcp_rungs_3_5.cpp
/// @brief Rung 3 (interactive runtime state, signal connectivity, profiler) and Rung 5
///        (differential backend & IR-cache pinpointing) tools for `libs/svpp_dev_mcp`.

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "dev_mcp_internal.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::dev_mcp {

namespace {

bool ExprReferencesSignal(const ir::IrExpr* expr, SignalId target) {
  if (expr == nullptr) {
    return false;
  }
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&expr->node)) {
    return sr->signal == target;
  }
  if (const auto* un = std::get_if<ir::UnaryIrExpr>(&expr->node)) {
    return ExprReferencesSignal(un->operand.get(), target);
  }
  if (const auto* bin = std::get_if<ir::BinaryIrExpr>(&expr->node)) {
    return ExprReferencesSignal(bin->lhs.get(), target) ||
           ExprReferencesSignal(bin->rhs.get(), target);
  }
  if (const auto* tern = std::get_if<ir::TernaryIrExpr>(&expr->node)) {
    return ExprReferencesSignal(tern->cond.get(), target) ||
           ExprReferencesSignal(tern->then_expr.get(), target) ||
           ExprReferencesSignal(tern->else_expr.get(), target);
  }
  if (const auto* sl = std::get_if<ir::SliceIrExpr>(&expr->node)) {
    return ExprReferencesSignal(sl->base.get(), target) ||
           ExprReferencesSignal(sl->lsb_expr.get(), target);
  }
  if (const auto* cat = std::get_if<ir::ConcatIrExpr>(&expr->node)) {
    for (const auto& elem : cat->parts) {
      if (ExprReferencesSignal(elem.get(), target)) {
        return true;
      }
    }
  }
  if (const auto* sf = std::get_if<ir::SysFuncIrExpr>(&expr->node)) {
    for (const auto& arg : sf->args) {
      if (ExprReferencesSignal(arg.get(), target)) {
        return true;
      }
    }
  }
  return false;
}

bool SeqNodeReferencesSignal(const ir::SvaSeqNode* node, SignalId target) {
  if (node == nullptr) {
    return false;
  }
  if (node->clock.sig == target || ExprReferencesSignal(node->expr.get(), target)) {
    return true;
  }
  return SeqNodeReferencesSignal(node->lhs.get(), target) ||
         SeqNodeReferencesSignal(node->rhs.get(), target);
}

bool PropNodeReferencesSignal(const ir::SvaPropNode* node, SignalId target) {
  if (node == nullptr) {
    return false;
  }
  if (node->clock.sig == target || ExprReferencesSignal(node->cond.get(), target) ||
      SeqNodeReferencesSignal(node->seq.get(), target)) {
    return true;
  }
  return PropNodeReferencesSignal(node->lhs.get(), target) ||
         PropNodeReferencesSignal(node->rhs.get(), target);
}

bool AssertionReferencesSignal(const ir::SimConcurrentAssert& a, SignalId target) {
  if (a.clock_sig == target) {
    return true;
  }
  for (const auto& ec : a.extra_clocks) {
    if (ec.sig == target) {
      return true;
    }
  }
  for (const SignalId s : a.disable_signals) {
    if (s == target) {
      return true;
    }
  }
  for (const SignalId s : a.async_abort_signals) {
    if (s == target) {
      return true;
    }
  }
  if (ExprReferencesSignal(a.disable_iff.get(), target)) {
    return true;
  }
  for (const auto& st : a.antecedent) {
    if (ExprReferencesSignal(st.expr.get(), target)) {
      return true;
    }
  }
  for (const auto& st : a.consequent) {
    if (ExprReferencesSignal(st.expr.get(), target)) {
      return true;
    }
  }
  return PropNodeReferencesSignal(a.root_prop.get(), target) ||
         SeqNodeReferencesSignal(a.event_sequence.get(), target);
}

void AppendDriverLoadEdges(yyjson_mut_doc* doc, yyjson_mut_val* parent, const char* key,
                           const std::vector<sim::SignalDriverLoadEdge>& edges) {
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const auto& e : edges) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "process_id", e.process.raw);
    yyjson_mut_obj_add_strncpy(doc, o, "scope_path", e.scope_path.data(), e.scope_path.size());
    yyjson_mut_obj_add_strncpy(doc, o, "process_kind", e.process_kind.data(),
                               e.process_kind.size());
    yyjson_mut_obj_add_strncpy(doc, o, "source_loc", e.source_loc.data(), e.source_loc.size());
    yyjson_mut_arr_append(arr, o);
  }
  yyjson_mut_obj_add_val(doc, parent, key, arr);
}

Result<std::string> HandleSimControl(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  const auto action = GetOptStr(args, "action");
  if (!action.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "svdev_sim_control requires 'action'"));
  }

  sim::RunOptions base_opts;
  base_opts.interactive_stop = true;
  base_opts.threads = state.options.default_threads;

  if (*action == "reset") {
    SVPP_RETURN_IF_ERROR(sess->EnsureKernel(base_opts, /*force_reset=*/true));
    if (GetOptBool(args, "clear_snapshots").value_or(false)) {
      sess->snapshots.clear();
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_str(doc, root, "action", "reset");
    yyjson_mut_obj_add_uint(doc, root, "sim_time", sess->kernel->CurrentTime());
    yyjson_mut_obj_add_uint(doc, root, "snapshot_count", sess->snapshots.size());
    return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
  }

  SVPP_RETURN_IF_ERROR(sess->EnsureKernel(base_opts, /*force_reset=*/false));

  if (*action == "run" || *action == "run_until") {
    Result<sim::RunResult> r =
        std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing run target"));
    if (*action == "run_until") {
      const auto target_t = GetOptU64(args, "time");
      if (!target_t.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                           "svdev_sim_control action 'run_until' requires 'time'"));
      }
      r = sess->kernel->RunUntil(*target_t);
    } else if (const auto dur = GetOptU64(args, "duration"); dur.has_value()) {
      r = sess->kernel->RunFor(*dur);
    } else if (const auto target_t = GetOptU64(args, "time"); target_t.has_value()) {
      r = sess->kernel->RunUntil(*target_t);
    } else {
      r = sess->kernel->Run();
    }
    if (!r.has_value()) {
      return std::unexpected(r.error());
    }
    sess->last_run = std::move(*r);
    sess->has_run = true;
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_strncpy(doc, root, "action", action->data(), action->size());
    yyjson_mut_obj_add_uint(doc, root, "sim_time", sess->kernel->CurrentTime());
    yyjson_mut_obj_add_uint(doc, root, "delta_count", sess->last_run.delta_count);
    yyjson_mut_obj_add_bool(doc, root, "finished", sess->kernel->IsFinished());
    yyjson_mut_obj_add_uint(doc, root, "assertions_passed", sess->last_run.assertions_passed);
    yyjson_mut_obj_add_uint(doc, root, "assertions_failed", sess->last_run.assertions_failed);
    return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
  }

  if (*action == "snapshot") {
    const std::string name = GetOptStr(args, "name").value_or("default");
    if (!sess->snapshots.contains(name) && sess->snapshots.size() >= kMaxSnapshotsPerSession) {
      return std::unexpected(Error::Make(
          ErrorCode::kResourceLimit,
          fmt::format("snapshot limit per session reached ({}/{}); overwrite an existing name or "
                      "reset with clear_snapshots=true",
                      sess->snapshots.size(), kMaxSnapshotsPerSession)));
    }
    sim::KernelSnapshot snap = sess->kernel->CaptureSnapshot();
    const uint64_t snap_t = snap.time;
    sess->snapshots.insert_or_assign(name, std::move(snap));
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_str(doc, root, "action", "snapshot");
    yyjson_mut_obj_add_strncpy(doc, root, "name", name.data(), name.size());
    yyjson_mut_obj_add_uint(doc, root, "sim_time", snap_t);
    yyjson_mut_obj_add_uint(doc, root, "snapshot_count", sess->snapshots.size());
    return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
  }

  if (*action == "restore") {
    const std::string name = GetOptStr(args, "name").value_or("default");
    const auto it = sess->snapshots.find(name);
    if (it == sess->snapshots.end()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown snapshot '{}'", name)));
    }
    sess->kernel->RestoreSnapshot(it->second);
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_str(doc, root, "action", "restore");
    yyjson_mut_obj_add_strncpy(doc, root, "name", name.data(), name.size());
    yyjson_mut_obj_add_uint(doc, root, "sim_time", sess->kernel->CurrentTime());
    return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
  }

  if (*action == "read_signal") {
    auto sp = GetOptStr(args, "signal_path");
    if (!sp.has_value()) {
      sp = GetOptStr(args, "path");
    }
    if (!sp.has_value() || sp->empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption,
                      "svdev_sim_control action 'read_signal' requires 'signal_path'"));
    }
    const ir::SimDesign& design = *sess->design;
    if (const auto sid = design.FindSignal(*sp); sid.has_value()) {
      const ir::SimSignal& meta = design.signals[sid->Index()];
      std::string val_str;
      if (meta.hvl_kind == ir::HvlKind::kString) {
        val_str = sess->kernel->ReadStringSignal(*sid);
      } else {
        SVPP_ASSIGN_OR_RETURN(const Logic4 v, sess->kernel->State().ReadEffective(*sid));
        val_str = v.FormatCompactSv();
      }
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* root = yyjson_mut_obj(doc);
      yyjson_mut_doc_set_root(doc, root);
      yyjson_mut_obj_add_bool(doc, root, "ok", true);
      yyjson_mut_obj_add_str(doc, root, "action", "read_signal");
      yyjson_mut_obj_add_str(doc, root, "kind", "signal");
      yyjson_mut_obj_add_strncpy(doc, root, "signal_path", sp->data(), sp->size());
      yyjson_mut_obj_add_strncpy(doc, root, "value", val_str.data(), val_str.size());
      yyjson_mut_obj_add_uint(doc, root, "width", meta.width);
      yyjson_mut_obj_add_bool(doc, root, "forced", sess->kernel->State().IsForced(*sid));
      yyjson_mut_obj_add_uint(doc, root, "sim_time", sess->kernel->CurrentTime());
      return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
    }
    if (const auto aid = design.FindArray(*sp); aid.has_value()) {
      const ir::SimArray& ameta = design.arrays[aid->Index()];
      uint64_t raw_idx = 0u;
      if (yyjson_val* idx_val = yyjson_obj_get(args, "index");
          idx_val != nullptr && !yyjson_is_null(idx_val)) {
        if (yyjson_is_uint(idx_val)) {
          raw_idx = yyjson_get_uint(idx_val);
        } else if (yyjson_is_sint(idx_val)) {
          const int64_t sidx = yyjson_get_sint(idx_val);
          if (sidx < 0) {
            return std::unexpected(Error::Make(
                ErrorCode::kInvalidOption,
                fmt::format("array index {} out of bounds for '{}' (total_elems={})", sidx, *sp,
                            ameta.total_elems)));
          }
          raw_idx = static_cast<uint64_t>(sidx);
        } else {
          return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                             "array 'index' must be a non-negative integer"));
        }
      }
      if (raw_idx >= static_cast<uint64_t>(ameta.total_elems)) {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("array index {} out of bounds for '{}' (total_elems={})", raw_idx, *sp,
                        ameta.total_elems)));
      }
      const uint32_t idx = static_cast<uint32_t>(raw_idx);
      SVPP_ASSIGN_OR_RETURN(const Logic4 v, sess->kernel->State().ReadArrayElem(*aid, idx));
      const std::string val_str = v.FormatCompactSv();
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* root = yyjson_mut_obj(doc);
      yyjson_mut_doc_set_root(doc, root);
      yyjson_mut_obj_add_bool(doc, root, "ok", true);
      yyjson_mut_obj_add_str(doc, root, "action", "read_signal");
      yyjson_mut_obj_add_str(doc, root, "kind", "array");
      yyjson_mut_obj_add_strncpy(doc, root, "signal_path", sp->data(), sp->size());
      yyjson_mut_obj_add_uint(doc, root, "index", idx);
      yyjson_mut_obj_add_uint(doc, root, "total_elems", ameta.total_elems);
      yyjson_mut_obj_add_strncpy(doc, root, "value", val_str.data(), val_str.size());
      yyjson_mut_obj_add_uint(doc, root, "sim_time", sess->kernel->CurrentTime());
      return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
    }
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal or array '{}'", *sp)));
  }

  if (*action == "status") {
    const sim::HungProcessReport hung = sess->kernel->InspectHungProcesses();
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_str(doc, root, "action", "status");
    yyjson_mut_obj_add_uint(doc, root, "sim_time", sess->kernel->CurrentTime());
    yyjson_mut_obj_add_uint(doc, root, "delta", sess->kernel->CurrentDelta());
    yyjson_mut_obj_add_uint(doc, root, "total_deltas", sess->kernel->TotalDeltas());
    yyjson_mut_obj_add_bool(doc, root, "finished", sess->kernel->IsFinished());
    yyjson_mut_val* snaps = yyjson_mut_arr(doc);
    for (const auto& [sn, _] : sess->snapshots) {
      yyjson_mut_arr_add_strncpy(doc, snaps, sn.data(), sn.size());
    }
    yyjson_mut_obj_add_val(doc, root, "snapshots", snaps);
    yyjson_mut_obj_add_uint(doc, root, "active_process_count", hung.active_processes.size());
    yyjson_mut_obj_add_uint(doc, root, "hung_process_count", hung.hung_processes.size());
    yyjson_mut_val* blocked = yyjson_mut_arr(doc);
    for (size_t i = 0; i < std::min<size_t>(hung.active_processes.size(), 24u); ++i) {
      const auto& p = hung.active_processes[i];
      yyjson_mut_val* po = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_uint(doc, po, "process_id", p.id.raw);
      yyjson_mut_obj_add_strncpy(doc, po, "scope_path", p.scope_path.data(), p.scope_path.size());
      yyjson_mut_obj_add_strncpy(doc, po, "kind", p.process_kind.data(), p.process_kind.size());
      yyjson_mut_obj_add_strncpy(doc, po, "state", p.state.data(), p.state.size());
      yyjson_mut_obj_add_strncpy(doc, po, "wait_reason", p.wait_reason.data(),
                                 p.wait_reason.size());
      yyjson_mut_obj_add_bool(doc, po, "is_hung_candidate", p.is_hung_candidate);
      yyjson_mut_arr_append(blocked, po);
    }
    yyjson_mut_obj_add_val(doc, root, "waiting_processes", blocked);
    return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
  }

  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption,
                  fmt::format("unknown svdev_sim_control action '{}'", *action)));
}

Result<std::string> HandleSignalConnectivity(DevMcpState& state, yyjson_val* args,
                                             size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  sim::RunOptions base_opts;
  base_opts.interactive_stop = true;
  base_opts.threads = state.options.default_threads;
  SVPP_RETURN_IF_ERROR(sess->EnsureKernel(base_opts, /*force_reset=*/false));

  auto sp = GetOptStr(args, "signal_path");
  if (!sp.has_value()) {
    sp = GetOptStr(args, "path");
  }
  if (!sp.has_value() || sp->empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       "svdev_signal_connectivity requires 'signal_path'"));
  }
  const ir::SimDesign& design = *sess->design;
  const auto sid_opt = design.FindSignal(*sp);
  if (!sid_opt.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("unknown signal '{}'", *sp)));
  }
  const SignalId sid = *sid_opt;
  const ir::SimSignal& meta = design.signals[sid.Index()];
  const sim::SignalConnectivityReport conn = sess->kernel->TraceSignalDriversAndLoads(*sp);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", true);
  yyjson_mut_obj_add_strncpy(doc, root, "signal_path", meta.full_path.data(),
                             meta.full_path.size());
  yyjson_mut_obj_add_uint(doc, root, "id", sid.raw);
  yyjson_mut_obj_add_uint(doc, root, "width", meta.width);
  yyjson_mut_obj_add_bool(doc, root, "four_state", meta.four_state);
  yyjson_mut_obj_add_bool(doc, root, "is_signed", meta.is_signed);
  const std::string_view nk = NetKindName(meta.net_kind);
  const std::string_view hk = HvlKindName(meta.hvl_kind);
  yyjson_mut_obj_add_strncpy(doc, root, "net_kind", nk.data(), nk.size());
  yyjson_mut_obj_add_strncpy(doc, root, "hvl_kind", hk.data(), hk.size());
  yyjson_mut_obj_add_bool(doc, root, "has_explicit_init", meta.has_explicit_init);
  yyjson_mut_obj_add_bool(doc, root, "is_port", meta.is_port);
  yyjson_mut_obj_add_strncpy(doc, root, "current_value", conn.current_value.data(),
                             conn.current_value.size());
  yyjson_mut_obj_add_bool(doc, root, "has_x", conn.has_x);
  yyjson_mut_obj_add_bool(doc, root, "forced", sess->kernel->State().IsForced(sid));

  AppendDriverLoadEdges(doc, root, "drivers", conn.drivers);
  AppendDriverLoadEdges(doc, root, "loads", conn.loads);

  yyjson_mut_val* fanout_arr = yyjson_mut_arr(doc);
  yyjson_mut_val* assigns_arr = yyjson_mut_arr(doc);
  for (const ir::SimProcess& p : design.processes) {
    bool reads = std::find(p.read_signals.begin(), p.read_signals.end(), sid) !=
                 p.read_signals.end();
    if (!reads) {
      for (const auto& sens : p.sensitivity) {
        if (design.ResolveProcessSignal(p, sens.signal) == sid) {
          reads = true;
          break;
        }
      }
    }
    const bool writes =
        std::find(p.write_signals.begin(), p.write_signals.end(), sid) != p.write_signals.end();
    const std::string scope_p =
        (p.scope.IsValid() && p.scope.Index() < design.scopes.size())
            ? design.scopes[p.scope.Index()].full_path
            : "";
    if (p.kind == ir::SimProcessKind::kContinuousAssign) {
      if (reads || writes) {
        yyjson_mut_val* ao = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, ao, "process_id", p.id.raw);
        yyjson_mut_obj_add_strncpy(doc, ao, "scope_path", scope_p.data(), scope_p.size());
        yyjson_mut_obj_add_bool(doc, ao, "reads", reads);
        yyjson_mut_obj_add_bool(doc, ao, "writes", writes);
        yyjson_mut_arr_append(assigns_arr, ao);
      }
    } else if (reads) {
      yyjson_mut_val* fo = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_uint(doc, fo, "process_id", p.id.raw);
      yyjson_mut_obj_add_strncpy(doc, fo, "scope_path", scope_p.data(), scope_p.size());
      const std::string_view pk = SimProcKindName(p.kind);
      yyjson_mut_obj_add_strncpy(doc, fo, "kind", pk.data(), pk.size());
      yyjson_mut_arr_append(fanout_arr, fo);
    }
  }
  yyjson_mut_obj_add_val(doc, root, "fanout_processes", fanout_arr);
  yyjson_mut_obj_add_val(doc, root, "continuous_assigns", assigns_arr);

  yyjson_mut_val* asserts_arr = yyjson_mut_arr(doc);
  for (const ir::SimConcurrentAssert& a : design.assertions) {
    if (!AssertionReferencesSignal(a, sid)) {
      continue;
    }
    yyjson_mut_val* aso = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, aso, "id", a.id);
    yyjson_mut_obj_add_strncpy(doc, aso, "label", a.label.data(), a.label.size());
    yyjson_mut_obj_add_strncpy(doc, aso, "scope_path", a.hier_scope_path.data(),
                               a.hier_scope_path.size());
    yyjson_mut_arr_append(asserts_arr, aso);
  }
  yyjson_mut_obj_add_val(doc, root, "assertions", asserts_arr);
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

Result<std::string> HandleProfileReport(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  bool reloaded = false;
  SVPP_RETURN_IF_ERROR(sess->EnsureCompiled(reloaded));

  sim::RunOptions opts;
  opts.profile.enabled = true;
  opts.profile.phase_profile = true;
  SVPP_ASSIGN_OR_RETURN(opts.threads, ResolveThreads(args, state.options.default_threads));
  if (const auto be = GetOptStr(args, "backend"); be.has_value() && *be == "parallel") {
    opts.backend = sim::BackendKind::kCpuParallel;
  }
  if (const auto mt = GetOptU64(args, "max_time"); mt.has_value()) {
    opts.max_time = *mt;
  }

  sim::Kernel kernel(*sess->design, opts);
  SVPP_ASSIGN_OR_RETURN(const sim::RunResult run_res, kernel.Run());
  const sim::ProfileReport prof = kernel.CaptureProfileReport();
  const sim::RuntimeHistoryStats hist = kernel.HistoryStats();
  const sim::HvlGcStats gc = kernel.GcStats();

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", true);
  yyjson_mut_obj_add_uint(doc, root, "sim_end_time", run_res.end_time);
  yyjson_mut_obj_add_uint(doc, root, "total_deltas", prof.total_deltas);
  yyjson_mut_obj_add_uint(doc, root, "wall_us", run_res.wall_us);

  yyjson_mut_val* ps = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_bool(doc, ps, "enabled", prof.phase_stats.enabled);
  yyjson_mut_obj_add_uint(doc, ps, "preponed_sync_ns", prof.phase_stats.preponed_sync_ns);
  yyjson_mut_obj_add_uint(doc, ps, "preponed_sync_calls", prof.phase_stats.preponed_sync_calls);
  yyjson_mut_obj_add_uint(doc, ps, "active_eval_ns", prof.phase_stats.active_eval_ns);
  yyjson_mut_obj_add_uint(doc, ps, "active_eval_calls", prof.phase_stats.active_eval_calls);
  yyjson_mut_obj_add_uint(doc, ps, "nba_commit_ns", prof.phase_stats.nba_commit_ns);
  yyjson_mut_obj_add_uint(doc, ps, "nba_commit_calls", prof.phase_stats.nba_commit_calls);
  yyjson_mut_obj_add_uint(doc, ps, "signal_fanout_ns", prof.phase_stats.signal_fanout_ns);
  yyjson_mut_obj_add_uint(doc, ps, "signal_fanout_calls", prof.phase_stats.signal_fanout_calls);
  yyjson_mut_obj_add_uint(doc, ps, "sva_eval_ns", prof.phase_stats.sva_eval_ns);
  yyjson_mut_obj_add_uint(doc, ps, "hvl_gc_ns", prof.phase_stats.hvl_gc_ns);
  yyjson_mut_obj_add_uint(doc, ps, "wave_dump_ns", prof.phase_stats.wave_dump_ns);
  yyjson_mut_obj_add_uint(doc, ps, "total_timesteps", prof.phase_stats.total_timesteps);
  yyjson_mut_obj_add_uint(doc, ps, "total_dirty_signals_synced",
                          prof.phase_stats.total_dirty_signals_synced);
  yyjson_mut_obj_add_val(doc, root, "phase_stats", ps);

  yyjson_mut_val* preponed = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_bool(doc, preponed, "needs_preponed_signals", hist.needs_preponed_signals);
  yyjson_mut_obj_add_bool(doc, preponed, "needs_preponed_arrays", hist.needs_preponed_arrays);
  yyjson_mut_obj_add_uint(doc, preponed, "preponed_array_count", hist.preponed_array_count);
  yyjson_mut_obj_add_uint(doc, preponed, "total_dirty_signals_synced",
                          prof.phase_stats.total_dirty_signals_synced);
  yyjson_mut_obj_add_val(doc, root, "preponed_sync", preponed);

  yyjson_mut_val* heap = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_uint(doc, heap, "total_live_objects", prof.total_live_objects);
  yyjson_mut_obj_add_uint(doc, heap, "total_live_heap_bytes", prof.total_live_heap_bytes);
  yyjson_mut_obj_add_uint(doc, heap, "queue_count", prof.queue_count);
  yyjson_mut_obj_add_uint(doc, heap, "dyn_array_count", prof.dyn_array_count);
  yyjson_mut_obj_add_uint(doc, heap, "assoc_array_count", prof.assoc_array_count);
  yyjson_mut_obj_add_val(doc, root, "hvl_heap", heap);

  yyjson_mut_val* gco = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_uint(doc, gco, "collections", gc.collections);
  yyjson_mut_obj_add_uint(doc, gco, "live_objects", gc.live_objects);
  yyjson_mut_obj_add_uint(doc, gco, "reclaimed_objects", gc.reclaimed_objects);
  yyjson_mut_obj_add_uint(doc, gco, "peak_live_objects", gc.peak_live_objects);
  yyjson_mut_obj_add_uint(doc, gco, "total_allocated_objects", gc.total_allocated_objects);
  yyjson_mut_obj_add_uint(doc, gco, "peak_estimated_bytes", gc.peak_estimated_bytes);
  yyjson_mut_obj_add_val(doc, root, "gc_stats", gco);

  yyjson_mut_val* mods = yyjson_mut_arr(doc);
  for (size_t i = 0; i < std::min<size_t>(prof.modules.size(), 16u); ++i) {
    const auto& m = prof.modules[i];
    yyjson_mut_val* mo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, mo, "scope_path", m.scope_path.data(), m.scope_path.size());
    yyjson_mut_obj_add_strncpy(doc, mo, "module_name", m.module_name.data(), m.module_name.size());
    yyjson_mut_obj_add_uint(doc, mo, "total_calls", m.total_calls);
    yyjson_mut_obj_add_uint(doc, mo, "total_ns", m.total_ns);
    yyjson_mut_arr_append(mods, mo);
  }
  yyjson_mut_obj_add_val(doc, root, "top_modules", mods);
  return EnforceBudgetJson(WriteMutDoc(doc), budget_bytes);
}

std::string SummarizeStdoutDiff(std::string_view lhs, std::string_view rhs) {
  if (lhs == rhs) {
    return "";
  }
  std::istringstream ls((std::string(lhs)));
  std::istringstream rs((std::string(rhs)));
  std::string ll;
  std::string rl;
  size_t line_no = 1;
  while (true) {
    const bool has_l = static_cast<bool>(std::getline(ls, ll));
    const bool has_r = static_cast<bool>(std::getline(rs, rl));
    if (!has_l && !has_r) {
      break;
    }
    if (has_l != has_r || ll != rl) {
      return fmt::format("line {}: lhs='{}' vs rhs='{}'", line_no,
                         has_l ? Utf8SafePrefix(ll, 80u) : std::string_view("<eof>"),
                         has_r ? Utf8SafePrefix(rl, 80u) : std::string_view("<eof>"));
    }
    ++line_no;
  }
  return fmt::format("length diff: lhs={} bytes vs rhs={} bytes", lhs.size(), rhs.size());
}

Result<std::string> HandleDiffBackends(DevMcpState& state, yyjson_val* args, size_t budget_bytes) {
  SVPP_ASSIGN_OR_RETURN(DevSession * sess, ResolveSession(state, args));
  const std::string mode = GetOptStr(args, "mode").value_or("scalar_vs_parallel");
  if (mode != "scalar_vs_parallel" && mode != "source_vs_ircache") {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("unknown diff mode '{}' (expected scalar_vs_parallel|source_vs_ircache)",
                    mode)));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t threads,
                        ResolveThreads(args, state.options.default_threads));
  const auto max_time = GetOptU64(args, "max_time");

  bool reloaded = false;
  SVPP_RETURN_IF_ERROR(sess->EnsureCompiled(reloaded));

  sim::RunOptions lhs_opts;
  lhs_opts.backend = sim::BackendKind::kCpuScalar;
  lhs_opts.threads = 1u;
  lhs_opts.max_time = max_time;

  std::optional<ir::SimDesign> cached_design;
  const ir::SimDesign* rhs_design = &*sess->design;
  sim::RunOptions rhs_opts = lhs_opts;

  if (mode == "scalar_vs_parallel") {
    rhs_opts.backend = sim::BackendKind::kCpuParallel;
    rhs_opts.threads = threads;
  } else {
    std::error_code ec;
    const auto tmp_dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("cannot resolve temp directory: {}", ec.message())));
    }
    const uint64_t nonce =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const uint64_t sid_hash = base::Fnv1a64(sess->id);
    const auto cache_path =
        tmp_dir / fmt::format("svpp_dev_diff_{:016x}_{}.ircache", sid_hash, nonce);
    ScopedTempFile temp_guard(cache_path);
    SVPP_ASSIGN_OR_RETURN(const auto saved_meta,
                          sim::SaveSimDesignCache(*sess->design, cache_path));
    (void)saved_meta;
    SVPP_ASSIGN_OR_RETURN(ir::SimDesign loaded, sim::LoadSimDesignCache(cache_path));
    cached_design = std::move(loaded);
    rhs_design = &*cached_design;
  }

  sim::Kernel lhs_kernel(*sess->design, lhs_opts);
  const auto lhs_run = lhs_kernel.Run();
  sim::Kernel rhs_kernel(*rhs_design, rhs_opts);
  const auto rhs_run = rhs_kernel.Run();

  if (!lhs_run.has_value() || !rhs_run.has_value()) {
    const std::string lhs_err = lhs_run.has_value() ? "" : lhs_run.error().Format();
    const std::string rhs_err = rhs_run.has_value() ? "" : rhs_run.error().Format();
    const std::string_view lout = lhs_run.has_value() ? std::string_view(lhs_run->stdout_text)
                                                      : lhs_kernel.StdoutText();
    const std::string_view rout = rhs_run.has_value() ? std::string_view(rhs_run->stdout_text)
                                                      : rhs_kernel.StdoutText();
    const bool stdout_match = (lout == rout);
    const std::string stdout_diff = SummarizeStdoutDiff(lout, rout);
    const bool same_err = !lhs_run.has_value() && !rhs_run.has_value() && lhs_err == rhs_err;
    return BuildBoundedListJson(
        "diverging_signals", {}, 0u, 0u, budget_bytes,
        [&](yyjson_mut_doc* doc, yyjson_mut_val* root) {
          yyjson_mut_obj_add_strncpy(doc, root, "mode", mode.data(), mode.size());
          yyjson_mut_obj_add_bool(doc, root, "match", same_err && stdout_match);
          yyjson_mut_obj_add_bool(doc, root, "lhs_ok", lhs_run.has_value());
          yyjson_mut_obj_add_bool(doc, root, "rhs_ok", rhs_run.has_value());
          yyjson_mut_obj_add_strncpy(doc, root, "lhs_error", lhs_err.data(), lhs_err.size());
          yyjson_mut_obj_add_strncpy(doc, root, "rhs_error", rhs_err.data(), rhs_err.size());
          yyjson_mut_obj_add_uint(doc, root, "signals_compared", 0u);
          yyjson_mut_obj_add_uint(doc, root, "diverging_count", 0u);
          yyjson_mut_obj_add_bool(doc, root, "stdout_match", stdout_match);
          yyjson_mut_obj_add_strncpy(doc, root, "stdout_diff_summary", stdout_diff.data(),
                                     stdout_diff.size());
          yyjson_mut_obj_add_uint(
              doc, root, "lhs_end_time",
              lhs_run.has_value() ? lhs_run->end_time : lhs_kernel.CurrentTime());
          yyjson_mut_obj_add_uint(
              doc, root, "rhs_end_time",
              rhs_run.has_value() ? rhs_run->end_time : rhs_kernel.CurrentTime());
        });
  }

  const sim::RunResult& lhs_res = *lhs_run;
  const sim::RunResult& rhs_res = *rhs_run;

  const ir::SimDesign& lhs_design = *sess->design;
  const size_t n_sigs = std::min(lhs_design.signals.size(), rhs_design->signals.size());
  std::vector<std::string> div_entries;

  for (size_t i = 0; i < n_sigs; ++i) {
    const ir::SimSignal& lmeta = lhs_design.signals[i];
    const SignalId sid(static_cast<uint32_t>(i));
    std::string lval;
    std::string rval;
    if (lmeta.hvl_kind == ir::HvlKind::kString) {
      lval = lhs_kernel.ReadStringSignal(sid);
      rval = rhs_kernel.ReadStringSignal(sid);
    } else {
      const auto lv = lhs_kernel.State().ReadEffective(sid);
      const auto rv = rhs_kernel.State().ReadEffective(sid);
      if (!lv.has_value() || !rv.has_value()) {
        continue;
      }
      lval = lv->FormatCompactSv();
      rval = rv->FormatCompactSv();
    }
    if (lval != rval) {
      const std::string scope_p =
          (lmeta.scope.IsValid() && lmeta.scope.Index() < lhs_design.scopes.size())
              ? lhs_design.scopes[lmeta.scope.Index()].full_path
              : "";
      const sim::SignalConnectivityReport conn =
          lhs_kernel.TraceSignalDriversAndLoads(lmeta.full_path);
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* o = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, o);
      yyjson_mut_obj_add_strncpy(d, o, "signal_path", lmeta.full_path.data(),
                                 lmeta.full_path.size());
      yyjson_mut_obj_add_strncpy(d, o, "lhs_val", lval.data(), lval.size());
      yyjson_mut_obj_add_strncpy(d, o, "rhs_val", rval.data(), rval.size());
      yyjson_mut_obj_add_strncpy(d, o, "scope", scope_p.data(), scope_p.size());
      AppendDriverLoadEdges(d, o, "drivers", conn.drivers);
      div_entries.push_back(WriteMutDoc(d));
    }
  }

  const bool stdout_match = (lhs_res.stdout_text == rhs_res.stdout_text);
  const std::string stdout_diff = SummarizeStdoutDiff(lhs_res.stdout_text, rhs_res.stdout_text);
  const bool match = div_entries.empty() && stdout_match &&
                     lhs_design.signals.size() == rhs_design->signals.size() &&
                     lhs_res.end_time == rhs_res.end_time &&
                     lhs_res.assertions_failed == rhs_res.assertions_failed;

  return BuildBoundedListJson(
      "diverging_signals", div_entries, 0u, div_entries.size(), budget_bytes,
      [&](yyjson_mut_doc* doc, yyjson_mut_val* root) {
        yyjson_mut_obj_add_strncpy(doc, root, "mode", mode.data(), mode.size());
        yyjson_mut_obj_add_bool(doc, root, "match", match);
        yyjson_mut_obj_add_bool(doc, root, "lhs_ok", true);
        yyjson_mut_obj_add_bool(doc, root, "rhs_ok", true);
        yyjson_mut_obj_add_uint(doc, root, "signals_compared", n_sigs);
        yyjson_mut_obj_add_uint(doc, root, "diverging_count", div_entries.size());
        yyjson_mut_obj_add_bool(doc, root, "stdout_match", stdout_match);
        yyjson_mut_obj_add_strncpy(doc, root, "stdout_diff_summary", stdout_diff.data(),
                                   stdout_diff.size());
        yyjson_mut_obj_add_uint(doc, root, "lhs_end_time", lhs_res.end_time);
        yyjson_mut_obj_add_uint(doc, root, "rhs_end_time", rhs_res.end_time);
      });
}

}  // namespace

Result<std::string> DispatchRung35(DevMcpState& state, std::string_view tool, yyjson_val* args,
                                   size_t budget_bytes) {
  if (tool == "svdev_sim_control") {
    return HandleSimControl(state, args, budget_bytes);
  }
  if (tool == "svdev_signal_connectivity") {
    return HandleSignalConnectivity(state, args, budget_bytes);
  }
  if (tool == "svdev_profile_report") {
    return HandleProfileReport(state, args, budget_bytes);
  }
  if (tool == "svdev_diff_backends") {
    return HandleDiffBackends(state, args, budget_bytes);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("unhandled tool '{}'", tool)));
}

}  // namespace svpp::dev_mcp
