#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::studio {

Status StudioController::ControlSimulationUnlocked(std::string_view action, uint64_t ticks) {
  if (!kernel_) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "no live simulation kernel loaded"));
  }
  if (action == "reset") {
    SVPP_RETURN_IF_ERROR(RestartKernelUnlocked());
  } else {
    // The debugger tracks the last hit to resume past a time breakpoint.
    // Reinstalling breakpoints on every advance would clear that marker.
    Result<sim::RunResult> step_res = sim::RunResult{};
    if (action == "step_delta") {
      step_res = kernel_->StepDelta(1u);
    } else if (action == "step_time") {
      step_res = kernel_->StepTime(1u);
    } else if (action == "run_ticks") {
      // RunFor takes a relative duration and bypasses RunOptions::max_time.
      const uint64_t now = kernel_->CurrentTime();
      const uint64_t remaining = run_limit_ ? (*run_limit_ > now ? *run_limit_ - now : 0u) : ticks;
      step_res = kernel_->RunFor(std::min(ticks, remaining));
    } else if (action == "run_to_end") {
      // Bound a free-running design by work, independent of timescale. StepTime
      // honors the explicit time limit, breakpoints and $finish. On budget
      // exhaustion the kernel stays live for the next Run to End request.
      constexpr uint64_t kRunTimestampBudget = 10'000;
      step_res = kernel_->StepTime(kRunTimestampBudget);
    } else {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                         fmt::format("unknown simulation action '{}'", action)));
    }
    SVPP_ASSIGN_OR_RETURN(last_run_, std::move(step_res));
    max_time_ = std::max(max_time_, last_run_.end_time);
    CaptureRewindCheckpointUnlocked();
    SyncBreakpointsFromKernelUnlocked();
  }
  const auto end_t = std::max<uint64_t>({20u, last_run_.end_time, wavedb_.MaxTime()});
  (void)ui_.Apply(CmdFocusTime{
      .t_start = 0,
      .t_end = end_t,
      .cursor_primary = last_run_.end_time,
      .cursor_secondary = std::nullopt,
  });
  if (last_run_.stop_event.reason == sim::StopReason::kBreakpointLine ||
      last_run_.stop_event.reason == sim::StopReason::kBreakpointTime ||
      last_run_.stop_event.reason == sim::StopReason::kWatchpoint) {
    console_.push_back(ConsoleLine{
        .source = "debug",
        .headline = last_run_.stop_event.detail.empty()
                        ? std::string(sim::StopReasonName(last_run_.stop_event.reason))
                        : last_run_.stop_event.detail,
        .detail = fmt::format("t={} delta={}", last_run_.end_time, last_run_.stop_event.delta),
    });
  }
  PublishMailboxStateUnlocked();
  return OkStatus();
}

Result<std::string> StudioController::DispatchRpc(std::string_view method,
                                                  std::string_view args_json) {
  yyjson_doc* adoc =
      args_json.empty() ? nullptr : yyjson_read(args_json.data(), args_json.size(), 0);
  yyjson_val* args = (adoc != nullptr) ? yyjson_doc_get_root(adoc) : nullptr;

  auto run = [&]() -> Result<std::string> {
    if (auto ai_res = TryHandleAiRpc(method, args); ai_res.has_value()) {
      return std::move(*ai_res);
    }
    if (auto panel_res = TryHandlePanelRpc(method, args); panel_res.has_value()) {
      return std::move(*panel_res);
    }

    if (method == "get_workspace_summary") {
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "load_demo") {
      SVPP_RETURN_IF_ERROR(LoadDemo(detail::OptStr(args, "demo").value_or("x-origin")));
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "load_file" || method == "open_file") {
      auto p = detail::OptStr(args, "path");
      if (!p.has_value() || p->empty()) {
        NativeFilePicker picker;
        {
          const std::scoped_lock lk(mu_);
          picker = native_file_picker_;
        }
        if (picker) {
          p = picker();
        }
      }
      if (!p.has_value() || p->empty()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
      }
      SVPP_RETURN_IF_ERROR(LoadFile(*p, detail::OptU64(args, "maxTime")));
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "open_folder" || method == "load_folder") {
      auto p = detail::OptStr(args, "path");
      if (!p.has_value() || p->empty()) {
        NativeFolderPicker picker;
        {
          const std::scoped_lock lk(mu_);
          picker = native_folder_picker_;
        }
        if (picker) {
          p = picker();
        }
      }
      if (!p.has_value() || p->empty()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
      }
      SVPP_RETURN_IF_ERROR(LoadFolder(*p, detail::OptU64(args, "maxTime")));
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "reload_workspace") {
      SVPP_RETURN_IF_ERROR(ReloadWorkspace());
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "attach_sources") {
      auto p = detail::OptStr(args, "path");
      const std::string kind = detail::OptStr(args, "kind").value_or("folder");
      if (!p.has_value() || p->empty()) {
        if (kind == "file") {
          NativeFilePicker picker;
          {
            const std::scoped_lock lk(mu_);
            picker = native_file_picker_;
          }
          if (picker) {
            p = picker();
          }
        } else {
          NativeFolderPicker picker;
          {
            const std::scoped_lock lk(mu_);
            picker = native_folder_picker_;
          }
          if (picker) {
            p = picker();
          }
        }
      }
      if (!p.has_value() || p->empty()) {
        const std::scoped_lock lk(mu_);
        return BuildWorkspaceSummaryJsonUnlocked();
      }
      SVPP_RETURN_IF_ERROR(AttachSourcesToWaveform(*p));
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "get_source_outline") {
      const std::scoped_lock lk(mu_);
      return source_index_.BuildOutlineJson(attached_source_root_);
    }
    if (method == "trace_code_symbol") {
      const std::string action = detail::OptStr(args, "action").value_or("drivers");
      const std::string symbol =
          detail::OptStr(args, "symbol").value_or(detail::OptStr(args, "signal").value_or(""));
      if (symbol.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, "trace_code_symbol: missing 'symbol'"));
      }
      const std::string file_hint = detail::OptStr(args, "file").value_or("");
      const uint32_t line_hint = static_cast<uint32_t>(detail::OptU64(args, "line").value_or(0u));
      std::string out_json;
      std::string ui_json;
      bool publish_ui = false;
      {
        const std::scoped_lock lk(mu_);
        const uint64_t q_time =
            detail::OptU64(args, "time")
                .value_or(ui_.Snapshot().viewport.cursor_primary.value_or(last_run_.end_time));
        CodeTraceResult trace =
            source_index_.TraceSymbol(action, symbol, file_hint, line_hint, wavedb_, q_time);

        // When tracing drivers for a waveform signal, also update `svCone` (`ActiveDriverCone`)
        // and prepend any dynamic cone nodes that carry a `file:line` source location.
        if (action == "drivers" && !trace.resolved_signal.empty()) {
          const auto pkt = wavedb_.ActiveDriverCone(trace.resolved_signal, q_time, 6u);
          query::SyncUiFromEvidence(ui_, pkt);
          last_evidence_json_ = pkt.ToJson();
          publish_ui = true;
          for (const auto& node : pkt.cone) {
            if (!node.source_loc.empty()) {
              const size_t colon = node.source_loc.rfind(':');
              if (colon != std::string::npos) {
                const std::string f = node.source_loc.substr(0, colon);
                const uint32_t ln = static_cast<uint32_t>(
                    std::strtoul(node.source_loc.c_str() + colon + 1, nullptr, 10));
                const bool already = std::ranges::any_of(trace.hits, [&](const CodeTraceHit& h) {
                  return h.file == f && h.line == ln && h.target_signal == node.signal;
                });
                if (!already && ln > 0u) {
                  trace.hits.push_back(CodeTraceHit{
                      .kind = "driver",
                      .signal = trace.resolved_signal,
                      .target_signal = node.signal,
                      .process_kind = "cone",
                      .file = f,
                      .line = ln,
                      .snippet = fmt::format("{} = {} @ t={}", node.signal, node.value,
                                             node.last_change_time),
                      .value = node.value,
                      .last_change_time = node.last_change_time,
                  });
                }
              }
            }
          }
        }

        // Focus the first hit (or declaration) in `svSource`
        if (!trace.hits.empty() && !trace.hits.front().file.empty() &&
            trace.hits.front().line > 0u) {
          focused_source_ =
              SourceFocus{.file = trace.hits.front().file, .line = trace.hits.front().line};
        } else if (trace.declaration.has_value() && !trace.declaration->file.empty() &&
                   trace.declaration->line > 0u) {
          focused_source_ =
              SourceFocus{.file = trace.declaration->file, .line = trace.declaration->line};
        }

        if (publish_ui) {
          PublishMailboxStateUnlocked();
          ui_json = ui_.Snapshot().ToJson();
        }
        out_json = SourceCodeIndex::SerializeTraceResultJson(trace);
      }
      if (publish_ui) {
        PublishEvent("ui_state", std::move(ui_json));
      }
      return out_json;
    }
    if (method == "wcp_command") {
      return DispatchWcpCommand(args_json);
    }
    if (method == "trace_active_loads") {
      const auto sig = detail::OptStr(args, "signal");
      if (!sig.has_value() || sig->empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, "trace_active_loads: missing 'signal'"));
      }
      uint64_t q_time = 0;
      {
        const std::scoped_lock lk(mu_);
        q_time = detail::OptU64(args, "time")
                     .value_or(ui_.Snapshot().viewport.cursor_primary.value_or(last_run_.end_time));
      }
      return TraceActiveLoadsJson(*sig, q_time);
    }
    if (method == "sim_rewind") {
      const uint64_t target_t = detail::OptU64(args, "time").value_or(0u);
      return RewindToTimeJson(target_t);
    }
    if (method == "get_diff_overlay") {
      return BuildDiffOverlayJson();
    }
    if (method == "clear_diff_overlay") {
      ClearDiffOverlay();
      return BuildDiffOverlayJson();
    }
    if (method == "get_uvm_report") {
      return BuildUvmReportJson();
    }
    if (method == "verify_rtl_patch") {
      const auto patched = detail::OptStr(args, "source");
      if (!patched.has_value() || patched->empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, "verify_rtl_patch: missing 'source'"));
      }
      const std::string vpath = detail::OptStr(args, "path").value_or("");
      return VerifyRtlPatchJson(vpath, *patched, detail::OptU64(args, "maxTime"));
    }
    if (method == "get_ui_state") {
      return GetUiStateJson();
    }
    if (method == "get_loaded_layout") {
      const std::scoped_lock lk(mu_);
      if (!loaded_layout_json_.has_value()) {
        return std::string("null");
      }
      return *loaded_layout_json_;
    }
    if (method == "apply_wave_diagram") {
      return ApplyWaveDiagramJson(args_json);
    }
    if (method == "get_wave_diagram") {
      return GetWaveDiagramJson();
    }
    if (method == "apply_ui_command") {
      if (args != nullptr && yyjson_is_obj(args)) {
        if (yyjson_val* c = yyjson_obj_get(args, "command"); c != nullptr) {
          size_t len = 0;
          char* raw = yyjson_val_write(c, 0, &len);
          std::string s(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
          std::free(raw);
          return ApplyUiCommandJson(s);
        }
      }
      return ApplyUiCommandJson(args_json);
    }
    if (method == "get_waveform_window") {
      const std::scoped_lock lk(mu_);
      std::vector<std::string> filter;
      if (args != nullptr && yyjson_is_obj(args)) {
        if (yyjson_val* arr = yyjson_obj_get(args, "signals");
            arr != nullptr && yyjson_is_arr(arr)) {
          size_t idx = 0;
          size_t max = 0;
          yyjson_val* it = nullptr;
          yyjson_arr_foreach(arr, idx, max, it) {
            if (yyjson_is_str(it)) {
              filter.emplace_back(yyjson_get_str(it), yyjson_get_len(it));
            }
          }
        }
      }
      return BuildWaveformWindowJsonUnlocked(filter, detail::OptU64(args, "tStart"),
                                             detail::OptU64(args, "tEnd"));
    }
    if (method == "get_delta_cycles") {
      const std::scoped_lock lk(mu_);
      const UiState st = ui_.Snapshot();
      const uint64_t query_time =
          detail::OptU64(args, "time")
              .value_or(st.viewport.cursor_primary.value_or(last_run_.end_time));
      const std::vector<std::string> filter = detail::ParseStringArray(args, "signals");
      return BuildDeltaCyclesJsonUnlocked(query_time, filter);
    }
    if (method == "run_inspect_state") {
      const std::scoped_lock lk(mu_);
      const auto pkt = wavedb_.InspectState(
          detail::OptU64(args, "time").value_or(last_run_.end_time),
          detail::OptStr(args, "query").value_or("*"),
          static_cast<size_t>(detail::OptU64(args, "maxSignals").value_or(64)));
      std::string j = pkt.ToJson();
      last_evidence_json_ = j;
      return j;
    }
    if (method == "run_active_driver_cone") {
      std::string out_json;
      std::string ui_json;
      {
        const std::scoped_lock lk(mu_);
        const auto pkt = wavedb_.ActiveDriverCone(
            detail::OptStr(args, "signal").value_or(""),
            detail::OptU64(args, "time").value_or(last_run_.end_time),
            static_cast<uint32_t>(detail::OptU64(args, "maxDepth").value_or(6)));
        query::SyncUiFromEvidence(ui_, pkt);
        bool found_loc = false;
        for (const auto& node : pkt.cone) {
          if (!node.source_loc.empty()) {
            const size_t colon = node.source_loc.rfind(':');
            if (colon != std::string::npos) {
              focused_source_ = SourceFocus{
                  .file = node.source_loc.substr(0, colon),
                  .line = static_cast<uint32_t>(
                      std::strtoul(node.source_loc.c_str() + colon + 1, nullptr, 10)),
              };
              found_loc = true;
              break;
            }
          }
        }
        if (!found_loc && !source_index_.Empty()) {
          const std::string sig = detail::OptStr(args, "signal").value_or("");
          if (const auto decl = source_index_.FindDeclaration(sig);
              decl.has_value() && !decl->file.empty() && decl->line > 0u) {
            focused_source_ = SourceFocus{.file = decl->file, .line = decl->line};
          }
        }
        out_json = pkt.ToJson();
        last_evidence_json_ = out_json;
        PublishMailboxStateUnlocked();
        ui_json = ui_.Snapshot().ToJson();
      }
      PublishEvent("ui_state", std::move(ui_json));
      return out_json;
    }
    if (method == "run_find_x_origin") {
      std::string out_json;
      std::string ui_json;
      {
        const std::scoped_lock lk(mu_);
        const auto pkt =
            wavedb_.FindXOrigin(detail::OptStr(args, "signal").value_or(""),
                                detail::OptU64(args, "time").value_or(last_run_.end_time));
        query::SyncUiFromEvidence(ui_, pkt);
        if (pkt.x_origin_loc.has_value() && !pkt.x_origin_loc->empty()) {
          const size_t colon = pkt.x_origin_loc->rfind(':');
          if (colon != std::string::npos) {
            focused_source_ = SourceFocus{
                .file = pkt.x_origin_loc->substr(0, colon),
                .line = static_cast<uint32_t>(
                    std::strtoul(pkt.x_origin_loc->c_str() + colon + 1, nullptr, 10)),
            };
          }
        }
        out_json = pkt.ToJson();
        last_evidence_json_ = out_json;
        PublishMailboxStateUnlocked();
        ui_json = ui_.Snapshot().ToJson();
      }
      PublishEvent("ui_state", std::move(ui_json));
      return out_json;
    }
    if (method == "run_wave_window") {
      const std::scoped_lock lk(mu_);
      const auto pkt =
          wavedb_.QueryWaveWindow("*", detail::OptU64(args, "tStart").value_or(0),
                                  detail::OptU64(args, "tEnd").value_or(last_run_.end_time));
      std::string j = pkt.ToJson();
      last_evidence_json_ = j;
      return j;
    }
    if (method == "run_diff_traces") {
      const auto ref_path_str = detail::OptStr(args, "refPath");
      if (!ref_path_str.has_value() || ref_path_str->empty()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'refPath'"));
      }
      const auto dut_path_str = detail::OptStr(args, "dutPath");
      const auto diff_max_time = detail::OptU64(args, "maxTime");
      uint64_t default_max_time = 200;
      {
        const std::scoped_lock lk(mu_);
        default_max_time = max_time_;
      }

      auto load_trace = [&](const std::filesystem::path& p) -> Result<wavedb::WaveDb> {
        if (p.extension() == ".vcd" || p.extension() == ".fst") {
          return wavedb::WaveDb::LoadAuto(p);
        }
        SVPP_ASSIGN_OR_RETURN(ir::SimDesign compiled, frontend::CompileFiles({p}));
        sim::RunOptions ropts;
        ropts.max_time = diff_max_time.value_or(default_max_time);
        wavedb::WaveDb db;
        wavedb::WaveDbRecorder rec(db, compiled);
        sim::Kernel k(compiled, ropts);
        rec.CaptureInitial(k.State());
        k.SetPhaseHook(&rec);
        SVPP_RETURN_IF_ERROR(k.Run().transform([](const auto&) {}));
        return db;
      };

      SVPP_ASSIGN_OR_RETURN(wavedb::WaveDb ref_db, load_trace(*ref_path_str));
      std::optional<wavedb::WaveDb> custom_dut;
      if (dut_path_str.has_value() && !dut_path_str->empty()) {
        SVPP_ASSIGN_OR_RETURN(custom_dut, load_trace(*dut_path_str));
      }

      std::string out;
      std::string ui_json;
      {
        const std::scoped_lock lk(mu_);
        const wavedb::WaveDb& dut_db = custom_dut.has_value() ? *custom_dut : wavedb_;
        const auto pkt = wavedb::WaveDb::DiffTraces(ref_db, dut_db, "*");
        query::SyncUiFromEvidence(ui_, pkt);
        PopulateDiffSpansFromPacketUnlocked(pkt, *ref_path_str);
        const size_t compared = std::max(ref_db.Signals().size(), dut_db.Signals().size());
        out = detail::BuildDiffTracesEvidenceJson(pkt, compared);
        last_evidence_json_ = out;
        console_.push_back(ConsoleLine{
            .source = "diff",
            .headline = fmt::format("diff_traces vs {}: {}", *ref_path_str, pkt.summary),
            .detail = "",
        });
        PublishMailboxStateUnlocked();
        ui_json = ui_.Snapshot().ToJson();
      }
      PublishEvent("ui_state", std::move(ui_json));
      return out;
    }
    if (method == "pick_native_file") {
      NativeFilePicker picker;
      {
        const std::scoped_lock lk(mu_);
        picker = native_file_picker_;
      }
      if (!picker) {
        return std::string("null");
      }
      const auto chosen = picker();
      if (!chosen.has_value()) {
        return std::string("null");
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_doc_set_root(d, yyjson_mut_strncpy(d, chosen->data(), chosen->size()));
      return detail::WriteMut(d);
    }
    if (method == "pick_folder" || method == "pick_native_folder") {
      NativeFolderPicker picker;
      {
        const std::scoped_lock lk(mu_);
        picker = native_folder_picker_;
      }
      if (!picker) {
        return std::string("null");
      }
      const auto chosen = picker();
      if (!chosen.has_value()) {
        return std::string("null");
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_doc_set_root(d, yyjson_mut_strncpy(d, chosen->data(), chosen->size()));
      return detail::WriteMut(d);
    }
    if (method == "save_file_dialog") {
      NativeSavePicker picker;
      {
        const std::scoped_lock lk(mu_);
        picker = native_save_picker_;
      }
      if (!picker) {
        return std::string("null");
      }
      const std::string kind = detail::OptStr(args, "kind").value_or("layout");
      NativeSaveDialogOptions opts;
      if (kind == "ucis") {
        opts.title = detail::OptStr(args, "title").value_or("Export UCIS Coverage XML");
        opts.default_name = detail::OptStr(args, "defaultName").value_or("coverage.xml");
        opts.allowed_extensions = {"xml"};
      } else if (kind == "vcd") {
        opts.title = detail::OptStr(args, "title").value_or("Export VCD Waveform");
        opts.default_name = detail::OptStr(args, "defaultName").value_or("waveform.vcd");
        opts.allowed_extensions = {"vcd"};
      } else if (kind == "fst") {
        opts.title = detail::OptStr(args, "title").value_or("Export FST Waveform");
        opts.default_name = detail::OptStr(args, "defaultName").value_or("waveform.fst");
        opts.allowed_extensions = {"fst"};
      } else {
        opts.title = detail::OptStr(args, "title").value_or("Save Waveform Layout");
        opts.default_name = detail::OptStr(args, "defaultName").value_or("waveform.svppw");
        opts.allowed_extensions = {"svppw"};
      }
      if (const auto custom_exts = detail::ParseStringArray(args, "extensions");
          !custom_exts.empty()) {
        opts.allowed_extensions = custom_exts;
      }
      const auto chosen = picker(opts);
      if (!chosen.has_value()) {
        return std::string("null");
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_doc_set_root(d, yyjson_mut_strncpy(d, chosen->data(), chosen->size()));
      return detail::WriteMut(d);
    }
    if (method == "save_text_file") {
      auto target_path = detail::OptStr(args, "path");
      if (!target_path.has_value() || target_path->empty()) {
        NativeSavePicker picker;
        {
          const std::scoped_lock lk(mu_);
          picker = native_save_picker_;
        }
        if (picker) {
          NativeSaveDialogOptions opts;
          opts.title = detail::OptStr(args, "title").value_or("Save File");
          opts.default_name = detail::OptStr(args, "defaultName").value_or("export.txt");
          if (args != nullptr && yyjson_is_obj(args)) {
            if (yyjson_val* exts = yyjson_obj_get(args, "extensions");
                exts != nullptr && yyjson_is_arr(exts)) {
              size_t idx = 0;
              size_t max = 0;
              yyjson_val* item = nullptr;
              yyjson_arr_foreach(exts, idx, max, item) {
                if (yyjson_is_str(item)) {
                  opts.allowed_extensions.emplace_back(yyjson_get_str(item), yyjson_get_len(item));
                }
              }
            }
          }
          target_path = picker(opts);
        }
      }
      if (!target_path.has_value() || target_path->empty()) {
        return std::string(R"({"saved":false,"cancelled":true,"path":null})");
      }
      if (target_path->find('\0') != std::string::npos) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption, "save_text_file: invalid NUL byte in path"));
      }
      const std::filesystem::path save_fs_path(*target_path);
      for (const auto& part : save_fs_path) {
        if (part == "..") {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption, "save_text_file: path traversal ('..') is not allowed"));
        }
      }
      const std::string content = detail::OptStr(args, "content").value_or(std::string{});
      std::ofstream out(save_fs_path, std::ios::binary | std::ios::trunc);
      if (!out.is_open()) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("failed to open '{}' for writing", *target_path)));
      }
      out.write(content.data(), static_cast<std::streamsize>(content.size()));
      if (!out.good()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, fmt::format("failed to write '{}'", *target_path)));
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_bool(d, r, "saved", true);
      yyjson_mut_obj_add_bool(d, r, "cancelled", false);
      yyjson_mut_obj_add_strncpy(d, r, "path", target_path->data(), target_path->size());
      yyjson_mut_obj_add_uint(d, r, "bytes", static_cast<uint64_t>(content.size()));
      return detail::WriteMut(d);
    }

    if (method == "save_layout" || method == "save_layout_as") {
      auto target_path = detail::OptStr(args, "path");
      if (!target_path.has_value() || target_path->empty()) {
        NativeSavePicker picker;
        {
          const std::scoped_lock lk(mu_);
          picker = native_save_picker_;
        }
        if (picker) {
          NativeSaveDialogOptions opts;
          opts.title = "Save Waveform Layout";
          opts.default_name = detail::OptStr(args, "defaultName").value_or("waveform.svppw");
          opts.allowed_extensions = {"svppw"};
          target_path = picker(opts);
        }
      }
      if (!target_path.has_value() || target_path->empty()) {
        return std::string(R"({"saved":false,"cancelled":true,"path":null})");
      }
      std::optional<std::string> content_buf = detail::OptStr(args, "content");
      if (!content_buf.has_value() && args != nullptr && yyjson_is_obj(args)) {
        if (yyjson_val* lay = yyjson_obj_get(args, "layout");
            lay != nullptr && yyjson_is_obj(lay)) {
          size_t len = 0;
          char* raw = yyjson_val_write(lay, YYJSON_WRITE_PRETTY, &len);
          if (raw != nullptr) {
            content_buf.emplace(raw, len);
            std::free(raw);
          }
        }
      }
      SVPP_ASSIGN_OR_RETURN(
          const size_t bytes,
          SaveLayoutToPath(*target_path, content_buf.has_value()
                                             ? std::optional<std::string_view>(*content_buf)
                                             : std::nullopt));
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_bool(d, r, "saved", true);
      yyjson_mut_obj_add_bool(d, r, "cancelled", false);
      yyjson_mut_obj_add_strncpy(d, r, "path", target_path->data(), target_path->size());
      yyjson_mut_obj_add_uint(d, r, "bytes", bytes);
      return detail::WriteMut(d);
    }
    if (method == "export_ucis") {
      auto target_path = detail::OptStr(args, "path");
      if (!target_path.has_value() || target_path->empty()) {
        NativeSavePicker picker;
        {
          const std::scoped_lock lk(mu_);
          picker = native_save_picker_;
        }
        if (picker) {
          NativeSaveDialogOptions opts;
          opts.title = "Export UCIS Coverage XML";
          opts.default_name = "coverage.xml";
          opts.allowed_extensions = {"xml"};
          target_path = picker(opts);
        }
      }
      if (!target_path.has_value() || target_path->empty()) {
        return std::string(R"({"saved":false,"cancelled":true,"path":null})");
      }
      SVPP_RETURN_IF_ERROR(ExportUcisToPath(*target_path));
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_bool(d, r, "saved", true);
      yyjson_mut_obj_add_bool(d, r, "cancelled", false);
      yyjson_mut_obj_add_strncpy(d, r, "path", target_path->data(), target_path->size());
      yyjson_mut_obj_add_str(d, r, "format", "ucis-xml");
      return detail::WriteMut(d);
    }
    if (method == "export_waveform") {
      const std::string fmt_hint = detail::OptStr(args, "format").value_or("");
      auto target_path = detail::OptStr(args, "path");
      if (!target_path.has_value() || target_path->empty()) {
        NativeSavePicker picker;
        {
          const std::scoped_lock lk(mu_);
          picker = native_save_picker_;
        }
        if (picker) {
          const bool want_fst = (fmt_hint == "fst");
          NativeSaveDialogOptions opts;
          opts.title = want_fst ? "Export FST Waveform" : "Export VCD Waveform";
          opts.default_name = want_fst ? "waveform.fst" : "waveform.vcd";
          opts.allowed_extensions =
              want_fst ? std::vector<std::string>{"fst"} : std::vector<std::string>{"vcd", "fst"};
          target_path = picker(opts);
        }
      }
      if (!target_path.has_value() || target_path->empty()) {
        return std::string(R"({"saved":false,"cancelled":true,"path":null})");
      }
      SVPP_RETURN_IF_ERROR(ExportWaveformToPath(*target_path, fmt_hint));
      const bool is_fst =
          (fmt_hint == "fst") ||
          (fmt_hint.empty() && std::filesystem::path(*target_path).extension() == ".fst");
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_bool(d, r, "saved", true);
      yyjson_mut_obj_add_bool(d, r, "cancelled", false);
      yyjson_mut_obj_add_strncpy(d, r, "path", target_path->data(), target_path->size());
      yyjson_mut_obj_add_str(d, r, "format", is_fst ? "fst" : "vcd");
      return detail::WriteMut(d);
    }
    if (method == "run_what_if") {
      const std::scoped_lock lk(mu_);
      std::vector<query::WhatIfMutation> muts;
      if (args != nullptr && yyjson_is_obj(args)) {
        if (yyjson_val* arr = yyjson_obj_get(args, "forces");
            arr != nullptr && yyjson_is_arr(arr)) {
          size_t idx = 0;
          size_t max = 0;
          yyjson_val* it = nullptr;
          yyjson_arr_foreach(arr, idx, max, it) {
            if (yyjson_is_obj(it)) {
              muts.push_back(query::WhatIfMutation{
                  .signal_path = detail::OptStr(it, "path").value_or(""),
                  .value_literal = detail::OptStr(it, "value").value_or("0"),
                  .is_force = true,
              });
            }
          }
        }
      }
      const uint64_t ticks = detail::OptU64(args, "ticks").value_or(20);
      SVPP_ASSIGN_OR_RETURN(const query::WhatIfReport rep,
                            query::RunWhatIf(design_, muts, max_time_));
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_uint(d, r, "start_time", 0u);
      yyjson_mut_obj_add_uint(d, r, "end_time", rep.end_time);
      yyjson_mut_obj_add_uint(d, r, "ticks", ticks);
      yyjson_mut_obj_add_str(d, r, "stop_reason", "time_limit");
      yyjson_mut_obj_add_bool(d, r, "under_ai", true);
      yyjson_mut_obj_add_bool(d, r, "rolled_back", true);
      yyjson_mut_obj_add_null(d, r, "used_probe_time");
      yyjson_mut_obj_add_strncpy(d, r, "stdout_delta", rep.mutated_stdout.data(),
                                 rep.mutated_stdout.size());
      yyjson_mut_obj_add_val(d, r, "forces", yyjson_mut_arr(d));
      yyjson_mut_val* ch = yyjson_mut_arr(d);
      for (const query::SignalDiff& sd : rep.signal_diffs) {
        yyjson_mut_val* o = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strncpy(d, o, "path", sd.path.data(), sd.path.size());
        yyjson_mut_obj_add_strncpy(d, o, "before", sd.baseline_value.data(),
                                   sd.baseline_value.size());
        yyjson_mut_obj_add_strncpy(d, o, "after", sd.mutated_value.data(), sd.mutated_value.size());
        yyjson_mut_obj_add_bool(d, o, "before_has_x",
                                sd.baseline_value.find('x') != std::string::npos);
        yyjson_mut_obj_add_bool(d, o, "after_has_x",
                                sd.mutated_value.find('x') != std::string::npos);
        yyjson_mut_arr_append(ch, o);
      }
      yyjson_mut_obj_add_val(d, r, "changed_signals", ch);
      return detail::WriteMut(d);
    }
    if (method == "sim_control") {
      const std::string action = detail::OptStr(args, "action").value_or("run_to_end");
      const uint64_t ticks = detail::OptU64(args, "ticks").value_or(50);
      std::string out_json;
      std::string ui_json;
      {
        const std::scoped_lock lk(mu_);
        if (action == "stop") {
          if (kernel_ != nullptr) {
            kernel_->RequestStop();
          }
          return BuildWorkspaceSummaryJsonUnlocked();
        }
        SVPP_RETURN_IF_ERROR(ControlSimulationUnlocked(action, ticks));
        ui_json = ui_.Snapshot().ToJson();
        out_json = BuildWorkspaceSummaryJsonUnlocked();
      }
      PublishEvent("ui_state", std::move(ui_json));
      return out_json;
    }
    if (method == "get_source_file") {
      const std::scoped_lock lk(mu_);
      const auto requested = detail::OptStr(args, "path");
      auto it = source_texts_.find(requested.value_or(source_path_));
      if (it == source_texts_.end() && requested) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, fmt::format("source '{}' is not loaded", *requested)));
      }
      if (!requested && focused_source_ && source_texts_.contains(focused_source_->file)) {
        it = source_texts_.find(focused_source_->file);
      }
      if (it == source_texts_.end()) {
        it = source_texts_.begin();
      }
      const std::string& p = it == source_texts_.end() ? source_path_ : it->first;
      const std::string_view text = it == source_texts_.end() ? "" : std::string_view(it->second);
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "path", p.data(), p.size());
      yyjson_mut_obj_add_strncpy(d, r, "text", text.data(), text.size());
      return detail::WriteMut(d);
    }
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown Studio RPC '{}'", method)));
  };

  auto res = run();
  if (adoc != nullptr) {
    yyjson_doc_free(adoc);
  }
  return res;
}

}  // namespace svpp::studio
