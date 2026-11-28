#include "studio_controller.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "svpp/frontend/lower.hpp"

namespace svpp::studio {

namespace {

constexpr std::string_view kDemoXOriginSv = R"sv(
module x_origin_pipe;
  logic clk;
  logic rst_n;
  logic [7:0] data_in;
  logic [7:0] stage1_q;
  logic [7:0] stage2_q;
  logic [7:0] data_out;

  initial begin
    clk = 0;
    rst_n = 0;
    data_in = 8'h01;
  end

  always #5 clk = ~clk;

  always @(posedge clk) begin
    if (!rst_n) begin
      // Intentional bug: stage1_q omitted from reset!
      stage2_q <= 8'h00;
      data_out <= 8'h00;
    end else begin
      stage1_q <= stage1_q + data_in;
      stage2_q <= stage1_q;
      data_out <= stage2_q;
    end
  end

  initial begin
    #12; rst_n = 1;
    #50; $finish;
  end
endmodule
)sv";

constexpr std::string_view kDemoCounterSv = R"sv(
module counter_top;
  logic clk;
  logic rst_n;
  logic [7:0] count;

  initial begin clk = 0; rst_n = 0; end
  always #5 clk = ~clk;

  always @(posedge clk) begin
    if (!rst_n) count <= 8'h00;
    else count <= count + 8'h01;
  end

  initial begin
    #12; rst_n = 1;
    #80; $finish;
  end
endmodule
)sv";

constexpr std::string_view kDemoTristateSv = R"sv(
module tristate_top;
  logic oe_a, oe_b;
  logic [7:0] drv_a, drv_b;
  tri [7:0] bus;

  assign bus = oe_a ? drv_a : 8'hzz;
  assign bus = oe_b ? drv_b : 8'hzz;

  initial begin
    oe_a = 0; oe_b = 0; drv_a = 8'ha5; drv_b = 8'h5a; #10;
    oe_a = 1; #10;
    oe_a = 0; #10;
    oe_b = 1; #10;
    oe_a = 1; #10;
    $finish;
  end
endmodule
)sv";

std::string WriteMut(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::optional<std::string> OptStr(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_str(v)) {
    return std::string(yyjson_get_str(v), yyjson_get_len(v));
  }
  return std::nullopt;
}

std::optional<uint64_t> OptU64(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_uint(v)) {
    return yyjson_get_uint(v);
  }
  if (v != nullptr && yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) {
    return static_cast<uint64_t>(yyjson_get_sint(v));
  }
  return std::nullopt;
}

}  // namespace

StudioController::StudioController(std::optional<std::filesystem::path> mailbox_dir,
                                   uint16_t driver_port)
    : mailbox_dir_(std::move(mailbox_dir)), driver_port_(driver_port), ui_("studio-1") {
  (void)LoadDemo("x-origin");
}

void StudioController::SetNativeFilePicker(NativeFilePicker picker) {
  const std::scoped_lock lk(mu_);
  native_file_picker_ = std::move(picker);
}

void StudioController::SetOllamaEndpoint(ai::OllamaEndpoint endpoint) {
  const std::scoped_lock lk(mu_);
  ollama_endpoint_ = std::move(endpoint);
}

Status StudioController::LoadDemo(std::string_view demo_key) {
  const std::scoped_lock lk(mu_);
  if (demo_key == "counter") {
    return LoadFromSourceUnlocked("Demo: 8-bit Counter", "counter", "demo/counter_top.sv",
                                  std::string(kDemoCounterSv), 100);
  }
  if (demo_key == "tristate") {
    return LoadFromSourceUnlocked("Demo: Tri-State Bus", "tristate", "demo/tristate_top.sv",
                                  std::string(kDemoTristateSv), 80);
  }
  return LoadFromSourceUnlocked("Demo: X-Origin Pipeline", "x-origin", "demo/x_origin_pipe.sv",
                                std::string(kDemoXOriginSv), 100);
}

Status StudioController::LoadFile(const std::filesystem::path& path,
                                  std::optional<uint64_t> max_time) {
  std::ifstream in(path);
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}'", path.string())));
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::scoped_lock lk(mu_);
  return LoadFromSourceUnlocked(fmt::format("File: {}", path.filename().string()), std::nullopt,
                                path.string(), ss.str(), max_time);
}

Status StudioController::LoadFromSourceUnlocked(std::string title,
                                                std::optional<std::string> demo_key,
                                                std::string virtual_path, std::string source_text,
                                                std::optional<uint64_t> max_time) {
  SVPP_ASSIGN_OR_RETURN(ir::SimDesign compiled, frontend::CompileString(virtual_path, source_text));

  sim::RunOptions ropts;
  ropts.max_time = max_time.value_or(200);
  wavedb::WaveDb db;
  wavedb::WaveDbRecorder rec(db, compiled);
  auto k = std::make_unique<sim::Kernel>(compiled, ropts);
  rec.CaptureInitial(k->State());
  k->SetPhaseHook(&rec);
  SVPP_ASSIGN_OR_RETURN(sim::RunResult rr, k->Run());

  title_ = std::move(title);
  demo_key_ = std::move(demo_key);
  source_path_ = virtual_path;
  source_texts_.clear();
  source_texts_.emplace(std::move(virtual_path), std::move(source_text));
  design_ = std::move(compiled);
  kernel_ = std::move(k);
  wavedb_ = std::move(db);
  last_run_ = std::move(rr);
  max_time_ = ropts.max_time.value_or(200);

  std::vector<std::string> watch;
  watch.reserve(std::min<size_t>(design_.signals.size(), 12u));
  for (size_t i = 0; i < std::min<size_t>(design_.signals.size(), 12u); ++i) {
    watch.push_back(design_.signals[i].full_path);
  }
  (void)ui_.Apply(CmdSetWatchedSignals{.signals = watch});
  (void)ui_.Apply(CmdFocusTime{
      .t_start = 0,
      .t_end = std::max<uint64_t>(20, last_run_.end_time),
      .cursor_primary = last_run_.end_time,
      .cursor_secondary = std::nullopt,
  });
  console_.push_back(ConsoleLine{
      .source = "sim",
      .headline = fmt::format("Compiled & simulated {}", title_),
      .detail = fmt::format("end_time={} deltas={} wall_us={}", last_run_.end_time,
                            last_run_.delta_count, last_run_.wall_us),
  });
  PublishMailboxStateUnlocked();
  return OkStatus();
}

std::string StudioController::GetUiStateJson() {
  const std::scoped_lock lk(mu_);
  return ui_.Snapshot().ToJson();
}

Result<std::string> StudioController::ApplyUiCommandJson(std::string_view cmd_json) {
  SVPP_ASSIGN_OR_RETURN(UiCommand cmd, UiCommandFromJson(cmd_json));
  const std::scoped_lock lk(mu_);
  const UiState st = ui_.Apply(cmd);
  PublishMailboxStateUnlocked();
  return st.ToJson();
}

std::string StudioController::BuildWorkspaceSummaryJsonUnlocked() const {
  const UiState st = ui_.Snapshot();
  const uint64_t c1 = st.viewport.cursor_primary.value_or(last_run_.end_time);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_strncpy(doc, root, "title", title_.data(), title_.size());
  if (demo_key_.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, root, "demo_key", demo_key_->data(), demo_key_->size());
  } else {
    yyjson_mut_obj_add_null(doc, root, "demo_key");
  }
  yyjson_mut_obj_add_strncpy(doc, root, "source_path", source_path_.data(), source_path_.size());
  yyjson_mut_obj_add_uint(doc, root, "end_time", last_run_.end_time);
  yyjson_mut_obj_add_uint(doc, root, "signal_count", design_.signals.size());
  yyjson_mut_obj_add_uint(doc, root, "assertions_passed", last_run_.assertions_passed);
  yyjson_mut_obj_add_uint(doc, root, "assertions_failed", last_run_.assertions_failed);
  yyjson_mut_obj_add_uint(doc, root, "assertions_covered", last_run_.assertions_covered);
  yyjson_mut_obj_add_uint(doc, root, "driver_port", driver_port_);

  // mcp_bridge
  yyjson_mut_val* mb = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_bool(doc, mb, "enabled", mailbox_dir_.has_value());
  if (mailbox_dir_.has_value()) {
    const std::string d = mailbox_dir_->string();
    yyjson_mut_obj_add_strncpy(doc, mb, "dir", d.data(), d.size());
  } else {
    yyjson_mut_obj_add_null(doc, mb, "dir");
  }
  yyjson_mut_obj_add_uint(doc, mb, "commands_processed", mcp_commands_processed_);
  if (mcp_last_command_.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, mb, "last_command", mcp_last_command_->data(),
                               mcp_last_command_->size());
  } else {
    yyjson_mut_obj_add_null(doc, mb, "last_command");
  }
  yyjson_mut_obj_add_val(doc, root, "mcp_bridge", mb);

  // sim_control
  yyjson_mut_val* sc = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_bool(doc, sc, "available", kernel_ != nullptr);
  yyjson_mut_obj_add_uint(doc, sc, "time", kernel_ != nullptr ? kernel_->CurrentTime() : 0u);
  yyjson_mut_obj_add_uint(doc, sc, "delta_count", last_run_.delta_count);
  yyjson_mut_obj_add_str(doc, sc, "stop_reason",
                         last_run_.finished_by_system_task ? "finished" : "time_limit");
  yyjson_mut_obj_add_bool(doc, sc, "finished", last_run_.finished_by_system_task);
  yyjson_mut_obj_add_uint(doc, sc, "max_time", max_time_);
  yyjson_mut_obj_add_str(doc, sc, "backend", "cpp23-scalar");
  yyjson_mut_obj_add_bool(doc, sc, "under_ai", false);
  yyjson_mut_obj_add_uint(doc, sc, "forced_count", 0u);
  yyjson_mut_obj_add_val(doc, root, "sim_control", sc);

  yyjson_mut_obj_add_val(doc, root, "mcp_decision_ids", yyjson_mut_arr(doc));
  const std::string ollama_url =
      fmt::format("http://{}:{}", ollama_endpoint_.host, ollama_endpoint_.port);
  yyjson_mut_obj_add_strncpy(doc, root, "ollama_url", ollama_url.data(), ollama_url.size());
  yyjson_mut_obj_add_bool(doc, root, "ai_busy", false);
  yyjson_mut_obj_add_strncpy(doc, root, "sim_stdout", last_run_.stdout_text.data(),
                             last_run_.stdout_text.size());
  if (focused_source_.has_value()) {
    yyjson_mut_val* fs = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, fs, "file", focused_source_->file.data(),
                               focused_source_->file.size());
    yyjson_mut_obj_add_uint(doc, fs, "line", focused_source_->line);
    yyjson_mut_obj_add_val(doc, root, "focused_source", fs);
  } else {
    yyjson_mut_obj_add_null(doc, root, "focused_source");
  }

  yyjson_mut_val* sfiles = yyjson_mut_arr(doc);
  for (const auto& [fp, _] : source_texts_) {
    yyjson_mut_arr_add_strncpy(doc, sfiles, fp.data(), fp.size());
  }
  yyjson_mut_obj_add_val(doc, root, "source_files", sfiles);

  // scopes
  yyjson_mut_val* scopes = yyjson_mut_arr(doc);
  for (const ir::SimScope& scope : design_.scopes) {
    yyjson_mut_val* so = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, so, "scope", scope.full_path.data(), scope.full_path.size());
    yyjson_mut_val* sigs = yyjson_mut_arr(doc);
    for (SignalId sid : scope.signals) {
      const ir::SimSignal& s = design_.signals[sid.Index()];
      const auto tv = wavedb_.ValueAt(sid, c1);
      const Logic4 lv = tv.has_value() ? tv->value : Logic4::AllX(s.width, s.is_signed);
      const std::string vs = lv.FormatCompactSv();
      yyjson_mut_val* sjo = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, sjo, "path", s.full_path.data(), s.full_path.size());
      yyjson_mut_obj_add_strncpy(doc, sjo, "name", s.name.data(), s.name.size());
      yyjson_mut_obj_add_strncpy(doc, sjo, "scope", scope.full_path.data(), scope.full_path.size());
      yyjson_mut_obj_add_uint(doc, sjo, "width", s.width);
      yyjson_mut_obj_add_bool(doc, sjo, "signed", s.is_signed);
      yyjson_mut_obj_add_strncpy(doc, sjo, "value_at_c1", vs.data(), vs.size());
      yyjson_mut_obj_add_bool(doc, sjo, "has_x", lv.HasX());
      yyjson_mut_obj_add_bool(doc, sjo, "has_z", lv.HasZ());
      yyjson_mut_obj_add_bool(
          doc, sjo, "watched",
          std::ranges::find(st.watched_signals, s.full_path) != st.watched_signals.end());
      yyjson_mut_obj_add_bool(
          doc, sjo, "in_cone",
          std::ranges::find(st.highlighted_cone, s.full_path) != st.highlighted_cone.end());
      yyjson_mut_arr_append(sigs, sjo);
    }
    yyjson_mut_obj_add_val(doc, so, "signals", sigs);
    yyjson_mut_arr_append(scopes, so);
  }
  yyjson_mut_obj_add_val(doc, root, "scopes", scopes);

  // console
  yyjson_mut_val* cons = yyjson_mut_arr(doc);
  for (const ConsoleLine& cl : console_) {
    yyjson_mut_val* co = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, co, "source", cl.source.data(), cl.source.size());
    yyjson_mut_obj_add_strncpy(doc, co, "headline", cl.headline.data(), cl.headline.size());
    yyjson_mut_obj_add_strncpy(doc, co, "detail", cl.detail.data(), cl.detail.size());
    yyjson_mut_arr_append(cons, co);
  }
  yyjson_mut_obj_add_val(doc, root, "console", cons);

  // Embed `ui_state` parsed from `st.ToJson()`.
  const std::string ui_json = st.ToJson();
  if (yyjson_doc* udoc = yyjson_read(ui_json.data(), ui_json.size(), 0); udoc != nullptr) {
    yyjson_mut_obj_add_val(doc, root, "ui_state",
                           yyjson_val_mut_copy(doc, yyjson_doc_get_root(udoc)));
    yyjson_doc_free(udoc);
  }

  if (last_evidence_json_.has_value()) {
    if (yyjson_doc* edoc = yyjson_read(last_evidence_json_->data(), last_evidence_json_->size(), 0);
        edoc != nullptr) {
      yyjson_mut_obj_add_val(doc, root, "last_evidence",
                             yyjson_val_mut_copy(doc, yyjson_doc_get_root(edoc)));
      yyjson_doc_free(edoc);
    }
  } else {
    yyjson_mut_obj_add_null(doc, root, "last_evidence");
  }

  return WriteMut(doc);
}

std::string StudioController::BuildWaveformWindowJsonUnlocked(
    const std::vector<std::string>& filter_sigs, std::optional<uint64_t> t_start,
    std::optional<uint64_t> t_end) const {
  const UiState st = ui_.Snapshot();
  const uint64_t ts = t_start.value_or(st.viewport.t_start);
  const uint64_t te = t_end.value_or(std::max<uint64_t>(st.viewport.t_end, last_run_.end_time));
  const uint64_t c1 = st.viewport.cursor_primary.value_or(last_run_.end_time);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_uint(doc, root, "t_start", ts);
  yyjson_mut_obj_add_uint(doc, root, "t_end", te);
  yyjson_mut_obj_add_uint(doc, root, "end_time", last_run_.end_time);
  if (st.viewport.cursor_primary.has_value()) {
    yyjson_mut_obj_add_uint(doc, root, "cursor_primary", *st.viewport.cursor_primary);
  } else {
    yyjson_mut_obj_add_null(doc, root, "cursor_primary");
  }
  if (st.viewport.cursor_secondary.has_value()) {
    yyjson_mut_obj_add_uint(doc, root, "cursor_secondary", *st.viewport.cursor_secondary);
  } else {
    yyjson_mut_obj_add_null(doc, root, "cursor_secondary");
  }

  const std::vector<std::string>& target_list =
      !filter_sigs.empty() ? filter_sigs : st.watched_signals;
  yyjson_mut_val* rows = yyjson_mut_arr(doc);
  for (const std::string& path : target_list) {
    const auto sid = design_.FindSignal(path);
    if (!sid.has_value()) {
      continue;
    }
    const ir::SimSignal& s = design_.signals[sid->Index()];
    const auto& tx = wavedb_.Signals()[sid->Index()].transitions;
    const auto tv1 = wavedb_.ValueAt(*sid, c1);
    const Logic4 lv1 = tv1.has_value() ? tv1->value : Logic4::AllX(s.width, s.is_signed);
    const std::string v1 = lv1.FormatCompactSv();
    const std::string b1 = lv1.ToVcdBits();

    yyjson_mut_val* row = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, row, "path", s.full_path.data(), s.full_path.size());
    const std::string& sc_path = design_.scopes[s.scope.Index()].full_path;
    yyjson_mut_obj_add_strncpy(doc, row, "scope", sc_path.data(), sc_path.size());
    yyjson_mut_obj_add_strncpy(doc, row, "name", s.name.data(), s.name.size());
    yyjson_mut_obj_add_uint(doc, row, "width", s.width);
    yyjson_mut_obj_add_bool(doc, row, "signed", s.is_signed);
    yyjson_mut_obj_add_bool(
        doc, row, "in_cone",
        std::ranges::find(st.highlighted_cone, s.full_path) != st.highlighted_cone.end());
    yyjson_mut_obj_add_strncpy(doc, row, "value_at_c1", v1.data(), v1.size());
    yyjson_mut_obj_add_strncpy(doc, row, "hex_at_c1", v1.data(), v1.size());
    yyjson_mut_obj_add_strncpy(doc, row, "bin_at_c1", b1.data(), b1.size());
    yyjson_mut_obj_add_null(doc, row, "dec_at_c1");
    yyjson_mut_obj_add_null(doc, row, "signed_dec_at_c1");
    yyjson_mut_obj_add_bool(doc, row, "has_x_at_c1", lv1.HasX());
    yyjson_mut_obj_add_bool(doc, row, "has_z_at_c1", lv1.HasZ());
    yyjson_mut_obj_add_uint(doc, row, "transitions", tx.size());

    yyjson_mut_val* segs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < tx.size(); ++i) {
      const uint64_t seg_start = tx[i].time;
      const uint64_t seg_end = (i + 1u < tx.size()) ? tx[i + 1u].time : std::max(te, seg_start + 1);
      const std::string sv = tx[i].value.FormatCompactSv();
      const std::string sb = tx[i].value.ToVcdBits();
      yyjson_mut_val* seg = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_uint(doc, seg, "t_start", seg_start);
      yyjson_mut_obj_add_uint(doc, seg, "t_end", seg_end);
      yyjson_mut_obj_add_strncpy(doc, seg, "value", sv.data(), sv.size());
      yyjson_mut_obj_add_strncpy(doc, seg, "hex", sv.data(), sv.size());
      yyjson_mut_obj_add_strncpy(doc, seg, "bin", sb.data(), sb.size());
      yyjson_mut_obj_add_null(doc, seg, "dec");
      yyjson_mut_obj_add_null(doc, seg, "signed_dec");
      if (s.width == 1u) {
        const char ch = Bit4ToChar(tx[i].value.Bit(0));
        const char upper = (ch == 'x') ? 'X' : ((ch == 'z') ? 'Z' : ch);
        const std::string one(1, upper);
        yyjson_mut_obj_add_strncpy(doc, seg, "bit4", one.data(), one.size());
      } else {
        yyjson_mut_obj_add_null(doc, seg, "bit4");
      }
      yyjson_mut_obj_add_bool(doc, seg, "has_x", tx[i].value.HasX());
      yyjson_mut_obj_add_bool(doc, seg, "has_z", tx[i].value.HasZ());
      yyjson_mut_obj_add_bool(doc, seg, "forced", tx[i].forced);
      yyjson_mut_arr_append(segs, seg);
    }
    yyjson_mut_obj_add_val(doc, row, "segments", segs);
    yyjson_mut_arr_append(rows, row);
  }
  yyjson_mut_obj_add_val(doc, root, "rows", rows);
  return WriteMut(doc);
}

Result<std::string> StudioController::DispatchRpc(std::string_view method,
                                                  std::string_view args_json) {
  yyjson_doc* adoc =
      args_json.empty() ? nullptr : yyjson_read(args_json.data(), args_json.size(), 0);
  yyjson_val* args = (adoc != nullptr) ? yyjson_doc_get_root(adoc) : nullptr;

  auto run = [&]() -> Result<std::string> {
    if (method == "get_workspace_summary") {
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "load_demo") {
      SVPP_RETURN_IF_ERROR(LoadDemo(OptStr(args, "demo").value_or("x-origin")));
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "load_file") {
      const auto p = OptStr(args, "path");
      if (!p.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'path'"));
      }
      SVPP_RETURN_IF_ERROR(LoadFile(*p, OptU64(args, "maxTime")));
      const std::scoped_lock lk(mu_);
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "get_ui_state") {
      return GetUiStateJson();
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
      return BuildWaveformWindowJsonUnlocked(filter, OptU64(args, "tStart"), OptU64(args, "tEnd"));
    }
    if (method == "run_inspect_state") {
      const std::scoped_lock lk(mu_);
      const auto pkt = wavedb_.InspectState(
          OptU64(args, "time").value_or(last_run_.end_time), OptStr(args, "query").value_or("*"),
          static_cast<size_t>(OptU64(args, "maxSignals").value_or(64)));
      std::string j = pkt.ToJson();
      last_evidence_json_ = j;
      return j;
    }
    if (method == "run_active_driver_cone") {
      const std::scoped_lock lk(mu_);
      const auto pkt = wavedb_.ActiveDriverCone(
          OptStr(args, "signal").value_or(""), OptU64(args, "time").value_or(last_run_.end_time),
          static_cast<uint32_t>(OptU64(args, "maxDepth").value_or(6)));
      query::SyncUiFromEvidence(ui_, pkt);
      for (const auto& node : pkt.cone) {
        if (!node.source_loc.empty()) {
          const size_t colon = node.source_loc.rfind(':');
          if (colon != std::string::npos) {
            focused_source_ = SourceFocus{
                .file = node.source_loc.substr(0, colon),
                .line = static_cast<uint32_t>(
                    std::strtoul(node.source_loc.c_str() + colon + 1, nullptr, 10)),
            };
            break;
          }
        }
      }
      std::string j = pkt.ToJson();
      last_evidence_json_ = j;
      return j;
    }
    if (method == "run_find_x_origin") {
      const std::scoped_lock lk(mu_);
      const auto pkt = wavedb_.FindXOrigin(OptStr(args, "signal").value_or(""),
                                           OptU64(args, "time").value_or(last_run_.end_time));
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
      std::string j = pkt.ToJson();
      last_evidence_json_ = j;
      return j;
    }
    if (method == "run_wave_window") {
      const std::scoped_lock lk(mu_);
      const auto pkt = wavedb_.QueryWaveWindow("*", OptU64(args, "tStart").value_or(0),
                                               OptU64(args, "tEnd").value_or(last_run_.end_time));
      std::string j = pkt.ToJson();
      last_evidence_json_ = j;
      return j;
    }
    if (method == "run_diff_traces") {
      const auto ref_path_str = OptStr(args, "refPath");
      if (!ref_path_str.has_value() || ref_path_str->empty()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'refPath'"));
      }
      const auto dut_path_str = OptStr(args, "dutPath");
      const auto diff_max_time = OptU64(args, "maxTime");

      auto load_trace = [&](const std::filesystem::path& p) -> Result<wavedb::WaveDb> {
        if (p.extension() == ".vcd") {
          return wavedb::WaveDb::LoadVcd(p);
        }
        SVPP_ASSIGN_OR_RETURN(ir::SimDesign compiled, frontend::CompileFiles({p}));
        sim::RunOptions ropts;
        ropts.max_time = diff_max_time.value_or(max_time_);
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

      const std::scoped_lock lk(mu_);
      const wavedb::WaveDb& dut_db = custom_dut.has_value() ? *custom_dut : wavedb_;
      const auto pkt = wavedb::WaveDb::DiffTraces(ref_db, dut_db, "*");
      query::SyncUiFromEvidence(ui_, pkt);

      // Build `svpp.evidence/1` payload matching Studio `DiffTracesPayload`.
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_str(d, r, "schema", "svpp.evidence/1");
      yyjson_mut_obj_add_str(d, r, "kind", "diff_traces");
      const bool equiv = !pkt.first_divergence_time.has_value() && pkt.diffs.empty();
      yyjson_mut_obj_add_str(d, r, "status", equiv ? "ok" : "diverged");
      yyjson_mut_obj_add_uint(d, r, "token_estimate", 256u);
      yyjson_mut_obj_add_uint(d, r, "max_tokens", 1800u);
      yyjson_mut_obj_add_bool(d, r, "truncated", pkt.truncated);

      yyjson_mut_val* payload = yyjson_mut_obj(d);
      yyjson_mut_obj_add_bool(d, payload, "equivalent", equiv);
      if (pkt.first_divergence_time.has_value()) {
        yyjson_mut_obj_add_uint(d, payload, "t_div", *pkt.first_divergence_time);
      } else {
        yyjson_mut_obj_add_null(d, payload, "t_div");
      }
      yyjson_mut_obj_add_uint(d, payload, "compared_ports",
                              std::max(ref_db.Signals().size(), dut_db.Signals().size()));
      yyjson_mut_val* divs = yyjson_mut_arr(d);
      yyjson_mut_val* xgs = yyjson_mut_arr(d);
      for (const auto& de : pkt.diffs) {
        yyjson_mut_val* o = yyjson_mut_obj(d);
        yyjson_mut_obj_add_uint(d, o, "time", de.time);
        yyjson_mut_obj_add_strncpy(d, o, "ref_signal", de.path.data(), de.path.size());
        yyjson_mut_obj_add_strncpy(d, o, "dut_signal", de.path.data(), de.path.size());
        yyjson_mut_obj_add_strncpy(d, o, "ref_value", de.lhs_value.data(), de.lhs_value.size());
        yyjson_mut_obj_add_strncpy(d, o, "dut_value", de.rhs_value.data(), de.rhs_value.size());
        yyjson_mut_obj_add_strncpy(d, o, "kind", de.classification.data(),
                                   de.classification.size());
        yyjson_mut_arr_append(divs, o);
        if (de.classification == "x_mismatch") {
          yyjson_mut_val* xo = yyjson_mut_obj(d);
          yyjson_mut_obj_add_uint(d, xo, "time", de.time);
          yyjson_mut_obj_add_strncpy(d, xo, "ref_signal", de.path.data(), de.path.size());
          yyjson_mut_obj_add_strncpy(d, xo, "dut_signal", de.path.data(), de.path.size());
          yyjson_mut_obj_add_strncpy(d, xo, "dut_value", de.rhs_value.data(), de.rhs_value.size());
          yyjson_mut_arr_append(xgs, xo);
        }
      }
      yyjson_mut_obj_add_val(d, payload, "divergences", divs);
      yyjson_mut_obj_add_val(d, payload, "x_guard_violations", xgs);
      yyjson_mut_obj_add_val(d, payload, "local_causal_cone", yyjson_mut_arr(d));
      yyjson_mut_obj_add_val(d, r, "payload", payload);

      std::string out = WriteMut(d);
      last_evidence_json_ = out;
      console_.push_back(ConsoleLine{
          .source = "diff",
          .headline = fmt::format("diff_traces vs {}: {}", *ref_path_str, pkt.summary),
          .detail = "",
      });
      PublishMailboxStateUnlocked();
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
      return WriteMut(d);
    }
    if (method == "ask_ollama" || method == "diagnose_ollama") {
      wavedb::EvidencePacket pkt;
      std::string question;
      std::string headline;
      ai::OllamaEndpoint ep;
      {
        const std::scoped_lock lk(mu_);
        ep = ollama_endpoint_;
        if (method == "ask_ollama") {
          question = OptStr(args, "question").value_or("Explain the active waveform state.");
          const query::TraceIndex idx(wavedb_);
          if (const auto xhit = idx.FindFirstX("*"); xhit.has_value()) {
            pkt = wavedb_.FindXOrigin(xhit->path, last_run_.end_time);
            headline = fmt::format("Ollama Answer ({})", xhit->path);
          } else {
            pkt = wavedb_.InspectState(last_run_.end_time, "*");
            headline = "Ollama Answer (inspect_state)";
          }
        } else {
          const uint64_t t = OptU64(args, "time").value_or(last_run_.end_time);
          std::string sig = OptStr(args, "signal").value_or("");
          if (sig.empty()) {
            const query::TraceIndex idx(wavedb_);
            if (const auto xhit = idx.FindFirstX("*"); xhit.has_value()) {
              sig = xhit->path;
            }
          }
          pkt = sig.empty() ? wavedb_.InspectState(t, "*") : wavedb_.FindXOrigin(sig, t);
          headline = sig.empty() ? "Diagnosis (workspace)" : fmt::format("Diagnosis ({})", sig);
          question = "Identify the root cause and cite exact file:line locations.";
        }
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
        last_evidence_json_ = pkt.ToJson();
      }

      std::vector<std::string> citations;
      if (pkt.x_origin_loc.has_value() && !pkt.x_origin_loc->empty()) {
        citations.push_back(*pkt.x_origin_loc);
      }
      for (const auto& node : pkt.cone) {
        if (!node.source_loc.empty() &&
            std::ranges::find(citations, node.source_loc) == citations.end()) {
          citations.push_back(node.source_loc);
        }
      }

      ai::AiCompanion companion(ep);
      auto diag = companion.DiagnoseFromEvidence(pkt, question);
      std::string model_name;
      std::string detail;
      if (diag.has_value()) {
        model_name = diag->selection.resolved;
        detail = diag->analysis;
      } else {
        model_name = "offline (evidence-only)";
        detail = fmt::format("Local Ollama unavailable ({}). Grounded evidence summary: {}",
                             diag.error().message, pkt.summary);
      }

      const std::scoped_lock lk(mu_);
      console_.push_back(ConsoleLine{
          .source = "ollama",
          .headline = headline,
          .detail = detail,
      });
      PublishMailboxStateUnlocked();

      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "model", model_name.data(), model_name.size());
      yyjson_mut_obj_add_strncpy(d, r, "headline", headline.data(), headline.size());
      yyjson_mut_obj_add_strncpy(d, r, "detail", detail.data(), detail.size());
      yyjson_mut_val* cits = yyjson_mut_arr(d);
      for (const std::string& c : citations) {
        yyjson_mut_arr_add_strncpy(d, cits, c.data(), c.size());
      }
      yyjson_mut_obj_add_val(d, r, "citations", cits);
      const std::string ws_json = BuildWorkspaceSummaryJsonUnlocked();
      if (yyjson_doc* wdoc = yyjson_read(ws_json.data(), ws_json.size(), 0); wdoc != nullptr) {
        yyjson_mut_obj_add_val(d, r, "workspace",
                               yyjson_val_mut_copy(d, yyjson_doc_get_root(wdoc)));
        yyjson_doc_free(wdoc);
      }
      return WriteMut(d);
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
                  .signal_path = OptStr(it, "path").value_or(""),
                  .value_literal = OptStr(it, "value").value_or("0"),
                  .is_force = true,
              });
            }
          }
        }
      }
      const uint64_t ticks = OptU64(args, "ticks").value_or(20);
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
      return WriteMut(d);
    }
    if (method == "sim_control") {
      const std::string action = OptStr(args, "action").value_or("run_to_end");
      const uint64_t ticks = OptU64(args, "ticks").value_or(20);
      const std::scoped_lock lk(mu_);
      const uint64_t next_max = (action == "reset") ? 0u : (max_time_ + ticks);
      if (const auto it = source_texts_.find(source_path_); it != source_texts_.end()) {
        SVPP_RETURN_IF_ERROR(
            LoadFromSourceUnlocked(title_, demo_key_, source_path_, it->second, next_max));
      }
      return BuildWorkspaceSummaryJsonUnlocked();
    }
    if (method == "get_source_file") {
      const std::scoped_lock lk(mu_);
      const std::string p = OptStr(args, "path").value_or(source_path_);
      std::string text;
      if (const auto it = source_texts_.find(p); it != source_texts_.end()) {
        text = it->second;
      } else if (!source_texts_.empty()) {
        text = source_texts_.begin()->second;
      }
      yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* r = yyjson_mut_obj(d);
      yyjson_mut_doc_set_root(d, r);
      yyjson_mut_obj_add_strncpy(d, r, "path", p.data(), p.size());
      yyjson_mut_obj_add_strncpy(d, r, "text", text.data(), text.size());
      return WriteMut(d);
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

void StudioController::PollMailboxOnce() {
  if (!mailbox_dir_.has_value()) {
    return;
  }
  const std::filesystem::path inbox = *mailbox_dir_ / "inbox";
  const std::filesystem::path outbox = *mailbox_dir_ / "outbox";
  std::error_code ec;
  if (!std::filesystem::exists(inbox, ec)) {
    return;
  }
  for (const auto& entry : std::filesystem::directory_iterator(inbox, ec)) {
    if (entry.path().extension() != ".json") {
      continue;
    }
    std::ifstream in(entry.path());
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string raw = ss.str();
    std::filesystem::remove(entry.path(), ec);
    if (auto applied = ApplyUiCommandJson(raw); applied.has_value()) {
      const std::scoped_lock lk(mu_);
      ++mcp_commands_processed_;
      mcp_last_command_ = entry.path().filename().string();
      (void)WriteAtomicFile(outbox / entry.path().filename(), *applied);
    }
  }
}

void StudioController::PublishMailboxStateUnlocked() {
  if (!mailbox_dir_.has_value()) {
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(*mailbox_dir_ / "inbox", ec);
  std::filesystem::create_directories(*mailbox_dir_ / "outbox", ec);
  (void)WriteAtomicFile(*mailbox_dir_ / "ui_state.json", ui_.Snapshot().ToJson());
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  (void)WriteAtomicFile(*mailbox_dir_ / "heartbeat.json",
                        fmt::format(R"({{"schema":"svpp.heartbeat/1","ts_ms":{}}})", now_ms));
}

}  // namespace svpp::studio
