// =============================================================================
// studio_phase3c.cpp — Phase 3C: Simulation Rewind, SimCompare Diff Overlay,
//                      UVM/RAL Telemetry & Isolated RTL Snippet Checks
// =============================================================================
// Implements (pure C++23, -fno-exceptions -fno-rtti, 100% MAS-sandbox safe):
//   - `StudioController::RewindToTimeJson` (`sim_rewind` / `sv++ studio rewind`)
//   - `StudioController::CaptureRewindCheckpointUnlocked`
//   - `StudioController::ComputeDiffOverlayJson` (`get_diff_overlay` / SimCompare)
//   - `StudioController::BuildUvmReportJson` (`get_uvm_report` / `sv++ studio uvm`)
//   - `StudioController::VerifyRtlPatchJson` (`verify_rtl_patch` — snippet only)
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::studio {

namespace {

void AddStr(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key, std::string_view val) {
  yyjson_mut_obj_add_strncpy(doc, obj, key, val.data(), val.size());
}

void PushStr(yyjson_mut_doc* doc, yyjson_mut_val* arr, std::string_view val) {
  yyjson_mut_arr_add_strncpy(doc, arr, val.data(), val.size());
}

}  // namespace

void StudioController::CaptureRewindCheckpointUnlocked() {
  if (kernel_ == nullptr) {
    return;
  }
  const uint64_t t = kernel_->CurrentTime();
  for (const auto& snap : rewind_checkpoints_) {
    if (snap.time == t) {
      return;
    }
  }
  if (rewind_checkpoints_.size() >= 16u) {
    // Keep t=0 baseline + most recent 15 checkpoints.
    rewind_checkpoints_.erase(rewind_checkpoints_.begin() + 1);
  }
  rewind_checkpoints_.push_back(kernel_->CaptureSnapshot());
}

Result<std::string> StudioController::RewindToTimeJson(uint64_t target_time) {
  std::string out_json;
  std::string ui_json;
  {
    const std::scoped_lock lk(mu_);
    if (kernel_ == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "sim_rewind: no live simulation kernel loaded"));
    }

    const uint64_t clamped_target = std::min(target_time, max_time_);
    const UiState prev_ui = ui_.Snapshot();
    // Checkpoints do not restore a drained event queue after $finish. Replay the
    // same elaborated project with a fresh queue, independent of attached source text.
    SVPP_RETURN_IF_ERROR(RestartKernelUnlocked());
    if (clamped_target > kernel_->CurrentTime()) {
      SVPP_ASSIGN_OR_RETURN(last_run_, kernel_->RunUntil(clamped_target));
    } else {
      last_run_.end_time = kernel_->CurrentTime();
      last_run_.finished_by_system_task = kernel_->IsFinished();
    }
    CaptureRewindCheckpointUnlocked();

    const uint64_t end_t = std::max<uint64_t>({20u, last_run_.end_time, wavedb_.MaxTime()});
    const uint64_t t_start = std::min(prev_ui.viewport.t_start, end_t);
    const uint64_t t_end =
        std::max(t_start + 1, std::min(std::max(prev_ui.viewport.t_end, end_t), end_t));
    (void)ui_.Apply(CmdFocusTime{
        .t_start = t_start,
        .t_end = t_end,
        .cursor_primary = kernel_->CurrentTime(),
        .cursor_secondary = prev_ui.viewport.cursor_secondary,
    });
    console_.push_back(ConsoleLine{
        .source = "debug",
        .headline = fmt::format("Rewound simulation to t={}", kernel_->CurrentTime()),
        .detail = "Replayed the compiled design from time zero",
    });
    PublishMailboxStateUnlocked();
    ui_json = ui_.Snapshot().ToJson();

    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    AddStr(doc, root, "schema", "svpp.rewind/1");
    yyjson_mut_obj_add_uint(doc, root, "target_time", clamped_target);
    yyjson_mut_obj_add_uint(doc, root, "restored_checkpoint_time", 0u);
    yyjson_mut_obj_add_bool(doc, root, "used_snapshot", false);
    yyjson_mut_obj_add_uint(doc, root, "current_time", kernel_->CurrentTime());
    yyjson_mut_obj_add_uint(doc, root, "checkpoints_available", rewind_checkpoints_.size());
    out_json = detail::WriteMut(doc);
  }
  PublishEvent("ui_state", std::move(ui_json));
  return out_json;
}

void StudioController::PopulateDiffSpansFromPacketUnlocked(const wavedb::EvidencePacket& pkt,
                                                           std::string_view ref_label) {
  diff_ref_label_ = std::string(ref_label);
  diff_spans_.clear();
  const uint64_t max_t = std::max<uint64_t>({20u, last_run_.end_time, wavedb_.MaxTime()});
  for (const auto& d : pkt.diffs) {
    uint64_t span_end = std::min(max_t, d.time + 10u);
    if (const auto rec = wavedb_.FindSignal(d.path);
        rec.has_value() && rec->Index() < wavedb_.Signals().size()) {
      for (const auto& tr : wavedb_.Signals()[rec->Index()].transitions) {
        if (tr.time > d.time) {
          span_end = std::min(max_t, tr.time);
          break;
        }
      }
    }
    if (span_end <= d.time) {
      span_end = d.time + 1u;
    }
    diff_spans_.push_back(DiffMismatchSpan{
        .signal = d.path,
        .t_start = d.time,
        .t_end = span_end,
        .ref_value = d.lhs_value,
        .dut_value = d.rhs_value,
        .classification = d.classification,
    });
  }
  std::ranges::sort(diff_spans_, [](const DiffMismatchSpan& a, const DiffMismatchSpan& b) {
    if (a.t_start != b.t_start) {
      return a.t_start < b.t_start;
    }
    return a.signal < b.signal;
  });
}

std::string StudioController::BuildDiffOverlayJson() const {
  const std::scoped_lock lk(mu_);
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  AddStr(doc, root, "schema", "svpp.diff_overlay/1");
  AddStr(doc, root, "ref_label", diff_ref_label_);
  yyjson_mut_obj_add_uint(doc, root, "mismatch_count", diff_spans_.size());
  if (!diff_spans_.empty()) {
    yyjson_mut_obj_add_uint(doc, root, "first_divergence_time", diff_spans_.front().t_start);
  } else {
    yyjson_mut_obj_add_null(doc, root, "first_divergence_time");
  }
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const auto& sp : diff_spans_) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    AddStr(doc, o, "signal", sp.signal);
    yyjson_mut_obj_add_uint(doc, o, "t_start", sp.t_start);
    yyjson_mut_obj_add_uint(doc, o, "t_end", sp.t_end);
    AddStr(doc, o, "ref_value", sp.ref_value);
    AddStr(doc, o, "dut_value", sp.dut_value);
    AddStr(doc, o, "classification", sp.classification);
    yyjson_mut_arr_add_val(arr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "spans", arr);
  return detail::WriteMut(doc);
}

void StudioController::ClearDiffOverlay() {
  const std::scoped_lock lk(mu_);
  diff_ref_label_.clear();
  diff_spans_.clear();
}

std::string StudioController::BuildUvmReportJson() const {
  const std::scoped_lock lk(mu_);
  const uint64_t q_time = ui_.Snapshot().viewport.cursor_primary.value_or(last_run_.end_time);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  AddStr(doc, root, "schema", "svpp.uvm/1");
  yyjson_mut_obj_add_uint(doc, root, "query_time", q_time);
  const bool has_uvm = std::ranges::any_of(design_.classes, [](const auto& cls) {
    return cls.name == "uvm_component" || cls.name == "uvm_pkg::uvm_component";
  });
  yyjson_mut_obj_add_bool(doc, root, "has_uvm_classes", has_uvm);
  // Static classes and RTL scopes cannot establish live component connections,
  // objection counts, register addresses, or independent RAL mirror values.
  yyjson_mut_obj_add_bool(doc, root, "available", false);
  for (const char* key : {"components", "objections", "ral_registers"}) {
    yyjson_mut_obj_add_val(doc, root, key, yyjson_mut_arr(doc));
  }
  return detail::WriteMut(doc);
}

Result<std::string> StudioController::VerifyRtlPatchJson(std::string_view virtual_path,
                                                         std::string_view patched_source,
                                                         std::optional<uint64_t> max_time) {
  uint64_t sim_max_time = 100;
  std::string path_str;
  {
    const std::scoped_lock lk(mu_);
    sim_max_time = max_time.value_or(max_time_);
    path_str = virtual_path.empty() ? (source_path_.empty() ? "patched.sv" : source_path_)
                                    : std::string(virtual_path);
  }

  frontend::CompileOptions copts;
  frontend::CompileResult comp =
      frontend::CompileStringWithDiagnostics(path_str, std::string(patched_source), copts);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  // Neither the project build inputs nor its original test are replayed here. Even matching
  // module names and lower X counts cannot establish that the failing check executed.
  AddStr(doc, root, "schema", "svpp.verify_patch/2");
  AddStr(doc, root, "scope", "snippet");
  yyjson_mut_obj_add_bool(doc, root, "verified", false);
  AddStr(doc, root, "path", path_str);

  yyjson_mut_val* err_arr = yyjson_mut_arr(doc);
  for (const auto& d : comp.diagnostics.Diagnostics()) {
    if (d.severity == DiagnosticSeverity::kError) {
      PushStr(doc, err_arr, fmt::format("{}:{}: {}", path_str, d.span.line, d.message));
    }
  }
  yyjson_mut_obj_add_val(doc, root, "compile_errors", err_arr);

  const bool compiled = comp.Ok() && comp.design.has_value();
  yyjson_mut_obj_add_bool(doc, root, "compile_ok", compiled);
  const auto receipt = [&](bool failed, std::string_view reason, std::string_view summary) {
    AddStr(doc, root, "verdict", failed ? "FAIL" : "UNVERIFIED");
    AddStr(doc, root, "reason", reason);
    AddStr(doc, root, "summary", summary);
    return detail::WriteMut(doc);
  };
  if (!compiled) {
    return receipt(true, "compile_error", "Snippet compilation failed.");
  }

  sim::RunOptions ropts;
  ropts.max_time = sim_max_time;
  ropts.allow_sv_file_io = false;
  sim::Kernel k(*comp.design, ropts);
  const auto run = k.Run();
  if (!run.has_value()) {
    return receipt(true, "runtime_error",
                   fmt::format("Snippet failed at runtime. {}", run.error().message));
  }
  yyjson_mut_obj_add_uint(doc, root, "assertions_passed", run->assertions_passed);
  yyjson_mut_obj_add_uint(doc, root, "assertions_failed", run->assertions_failed);
  yyjson_mut_obj_add_uint(doc, root, "error_count", run->error_count);
  yyjson_mut_obj_add_uint(doc, root, "fatal_count", run->fatal_count);
  yyjson_mut_obj_add_uint(doc, root, "end_time", run->end_time);
  yyjson_mut_obj_add_bool(doc, root, "hit_time_limit", run->hit_time_limit);
  yyjson_mut_obj_add_bool(doc, root, "stopped_externally", run->stopped_externally);
  if (run->assertions_failed != 0 || run->error_count != 0 || run->fatal_count != 0) {
    return receipt(
        true, "check_failed",
        fmt::format("Snippet failed with {} assertion failures, {} errors and {} fatal errors.",
                    run->assertions_failed, run->error_count, run->fatal_count));
  }
  if (run->hit_time_limit) {
    return receipt(false, "time_limit", "Snippet reached its time limit. Fix unverified.");
  }
  if (run->stopped_externally) {
    return receipt(false, "interrupted", "Snippet stopped early. Fix unverified.");
  }
  if (run->assertions_passed == 0) {
    return receipt(false, "no_checks",
                   "No assertion passed in the snippet. Rerun the original test.");
  }
  return receipt(false, "snippet_only",
                 "Snippet ran in isolation. Rerun the original test to verify the fix.");
}

}  // namespace svpp::studio
