#include "studio_controller.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_map>

#include "studio_controller_internal.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::studio {

namespace {

constexpr size_t kMaxBufferedEvents = 128;

constexpr int32_t SignedExpToI32(int8_t exp) noexcept {
  const auto u = static_cast<uint8_t>(exp);
  return (u >= 128u) ? (static_cast<int32_t>(u) - 256) : static_cast<int32_t>(u);
}

}  // namespace

StudioController::StudioController(std::optional<std::filesystem::path> mailbox_dir,
                                   uint16_t driver_port)
    : mailbox_dir_(std::move(mailbox_dir)), driver_port_(driver_port), ui_("studio-1") {
  ollama_status_.host = ollama_endpoint_.host;
  ollama_status_.port = ollama_endpoint_.port;
  ollama_status_.url = fmt::format("http://{}:{}", ollama_endpoint_.host, ollama_endpoint_.port);
  {
    const std::scoped_lock ai_lk(ai_mu_);
    (void)EnsureActiveThreadLocked();
  }
  if (const auto st = LoadDemo("x-origin"); !st.has_value()) {
    console_.push_back(ConsoleLine{
        .source = "error",
        .headline = "Failed to initialize default demo",
        .detail = st.error().message,
    });
  }
}

StudioController::~StudioController() {
  {
    const std::scoped_lock lk(ai_mu_);
    CancelActiveOllamaJobLocked();
  }
  {
    const std::scoped_lock join_lk(ai_join_mu_);
    if (ai_worker_.joinable()) {
      ai_worker_.join();
    }
  }
  NotifyEventWaiters();
}

void StudioController::SetNativeFilePicker(NativeFilePicker picker) {
  const std::scoped_lock lk(mu_);
  native_file_picker_ = std::move(picker);
}

void StudioController::SetOllamaEndpoint(ai::OllamaEndpoint endpoint) {
  {
    const std::scoped_lock lk(mu_);
    ollama_endpoint_ = endpoint;
  }
  CachedOllamaStatus reset_st;
  reset_st.checked = false;
  reset_st.reachable = false;
  reset_st.host = endpoint.host;
  reset_st.port = endpoint.port;
  reset_st.url = fmt::format("http://{}:{}", endpoint.host, endpoint.port);
  {
    const std::scoped_lock ai_lk(ai_mu_);
    ollama_status_ = reset_st;
  }
  PublishEvent("ollama_status", detail::SerializeOllamaStatusJson(reset_st));
}

Status StudioController::LoadDemo(std::string_view demo_key) {
  const std::scoped_lock lk(mu_);
  if (demo_key == "counter") {
    return LoadFromSourceUnlocked("Demo: 8-bit Counter", "counter", "demo/counter_top.sv",
                                  std::string(detail::kDemoCounterSv), 100);
  }
  if (demo_key == "tristate") {
    return LoadFromSourceUnlocked("Demo: Tri-State Bus", "tristate", "demo/tristate_top.sv",
                                  std::string(detail::kDemoTristateSv), 80);
  }
  return LoadFromSourceUnlocked("Demo: X-Origin Pipeline", "x-origin", "demo/x_origin_pipe.sv",
                                std::string(detail::kDemoXOriginSv), 100);
}

Status StudioController::LoadFile(const std::filesystem::path& path,
                                  std::optional<uint64_t> max_time) {
  std::string ext = path.extension().string();
  std::ranges::transform(ext, ext.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (ext == ".fst" || ext == ".vcd") {
    const std::scoped_lock lk(mu_);
    return LoadWaveformFileUnlocked(path);
  }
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

Status StudioController::LoadWaveformFileUnlocked(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(wavedb::WaveDb db, wavedb::WaveDb::LoadAuto(path));

  kernel_.reset();
  recorder_.reset();
  code_cov_.reset();
  active_forces_.clear();
  diagnostics_.clear();

  ir::SimDesign synth;
  synth.timescale.unit_exp = SignedExpToI32(db.TimeunitExp());
  synth.timescale.precision_exp = SignedExpToI32(db.TimescaleExp());
  std::unordered_map<std::string, ScopeId> scope_ids;
  auto get_scope = [&](const std::string& sc_path) -> ScopeId {
    if (const auto it = scope_ids.find(sc_path); it != scope_ids.end()) {
      return it->second;
    }
    const ScopeId sid(static_cast<uint32_t>(synth.scopes.size()));
    ir::SimScope sc;
    sc.id = sid;
    sc.full_path = sc_path;
    const size_t dot = sc_path.rfind('.');
    sc.name = (dot == std::string::npos) ? sc_path : sc_path.substr(dot + 1u);
    sc.module_name = sc.name;
    synth.scopes.push_back(std::move(sc));
    scope_ids.emplace(sc_path, sid);
    return sid;
  };

  for (size_t i = 0; i < db.Signals().size(); ++i) {
    const wavedb::WaveSignalRecord& rec = db.Signals()[i];
    const size_t dot = rec.path.rfind('.');
    const std::string sc_path = (dot == std::string::npos) ? "top" : rec.path.substr(0, dot);
    const std::string leaf = (dot == std::string::npos) ? rec.path : rec.path.substr(dot + 1u);
    const ScopeId sc_id = get_scope(sc_path);
    const SignalId sig_id(static_cast<uint32_t>(i));
    ir::SimSignal s;
    s.id = sig_id;
    s.scope = sc_id;
    s.name = leaf;
    s.full_path = rec.path;
    s.width = rec.width;
    s.is_signed = rec.is_signed;
    synth.signals.push_back(std::move(s));
    synth.signal_by_path.emplace(rec.path, sig_id);
    synth.scopes[sc_id.Index()].signals.push_back(sig_id);
  }

  title_ = fmt::format("Waveform: {}", path.filename().string());
  demo_key_.reset();
  source_path_ = path.string();
  source_texts_.clear();
  design_ = std::move(synth);
  wavedb_ = std::move(db);
  last_run_ = sim::RunResult{};
  last_run_.end_time = wavedb_.MaxTime();
  max_time_ = std::max<uint64_t>(20, wavedb_.MaxTime());
  last_evidence_json_.reset();
  focused_source_.reset();

  std::vector<std::string> watch;
  watch.reserve(std::min<size_t>(design_.signals.size(), 12u));
  for (size_t i = 0; i < std::min<size_t>(design_.signals.size(), 12u); ++i) {
    watch.push_back(design_.signals[i].full_path);
  }
  (void)ui_.Apply(CmdSetWatchedSignals{.signals = watch});
  (void)ui_.Apply(CmdFocusTime{
      .t_start = 0,
      .t_end = std::max<uint64_t>(20, wavedb_.MaxTime()),
      .cursor_primary = wavedb_.MaxTime(),
      .cursor_secondary = std::nullopt,
  });
  console_.push_back(ConsoleLine{
      .source = "wave",
      .headline =
          fmt::format("Loaded {} ({} signals)", path.filename().string(), design_.signals.size()),
      .detail = fmt::format("end_time={}", wavedb_.MaxTime()),
  });
  PublishMailboxStateUnlocked();
  PublishEvent("ui_state", ui_.Snapshot().ToJson());
  return OkStatus();
}

Status StudioController::LoadFromSourceUnlocked(std::string title,
                                                std::optional<std::string> demo_key,
                                                std::string virtual_path, std::string source_text,
                                                std::optional<uint64_t> max_time,
                                                bool run_initial) {
  frontend::CompileResult comp = frontend::CompileStringWithDiagnostics(virtual_path, source_text);

  diagnostics_.clear();
  for (size_t i = 0; i < comp.diagnostics.Diagnostics().size(); ++i) {
    const Diagnostic& diag = comp.diagnostics.Diagnostics()[i];
    std::string fpath = diag.span.file_path.empty() ? virtual_path : diag.span.file_path;
    diagnostics_.push_back(DiagnosticRecord{
        .id = fmt::format("diag-{}", i + 1u),
        .code = std::string(DiagnosticCodeId(diag.code)),
        .severity = std::string(DiagnosticSeverityName(diag.severity)),
        .message = diag.message,
        .file = std::move(fpath),
        .line = diag.span.line > 0u ? diag.span.line : 1u,
        .col = diag.span.column > 0u ? diag.span.column : 1u,
        .snippet = {},
        .caret_len = std::max<uint32_t>(1u, diag.span.length),
    });
  }
  if (!comp.Ok() || !comp.design.has_value()) {
    return std::unexpected(comp.diagnostics.FirstError());
  }

  // Tear down previous kernel before replacing `design_`, `wavedb_`, `code_cov_`, `recorder_`.
  kernel_.reset();
  recorder_.reset();
  code_cov_.reset();
  active_forces_.clear();

  title_ = std::move(title);
  demo_key_ = std::move(demo_key);
  source_path_ = virtual_path;
  source_texts_.clear();
  source_texts_.emplace(virtual_path, std::move(source_text));
  design_ = std::move(*comp.design);
  wavedb_ = wavedb::WaveDb{};

  sim::RunOptions ropts;
  ropts.max_time = max_time.value_or(200);
  code_cov_ = std::make_unique<sim::CodeCoverageCollector>(design_);
  recorder_ = std::make_unique<wavedb::WaveDbRecorder>(wavedb_, design_);
  kernel_ = std::make_unique<sim::Kernel>(design_, ropts);
  kernel_->SetCodeCoverageCollector(code_cov_.get());
  recorder_->CaptureInitial(kernel_->State());
  kernel_->SetPhaseHook(recorder_.get());

  sim::RunResult rr;
  if (run_initial) {
    SVPP_ASSIGN_OR_RETURN(rr, kernel_->Run());
  } else {
    SyncBreakpointsToKernelUnlocked();
  }
  last_run_ = std::move(rr);
  max_time_ = ropts.max_time.value_or(200);
  last_evidence_json_.reset();
  focused_source_.reset();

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
  PublishEvent("ui_state", ui_.Snapshot().ToJson());
  return OkStatus();
}

std::string StudioController::GetUiStateJson() {
  const std::scoped_lock lk(mu_);
  return ui_.Snapshot().ToJson();
}

std::string StudioController::GetOllamaStatusJson() {
  const std::scoped_lock ai_lk(ai_mu_);
  return detail::SerializeOllamaStatusJson(ollama_status_);
}

Result<std::string> StudioController::ApplyUiCommandJson(std::string_view cmd_json) {
  SVPP_ASSIGN_OR_RETURN(UiCommand cmd, UiCommandFromJson(cmd_json));
  std::optional<PendingToolProposal> approved_proposal;
  std::string out_json;
  {
    const std::scoped_lock lk(mu_);
    const UiState st = ui_.Apply(cmd);
    if (const auto* res = std::get_if<CmdResolveDecision>(&cmd);
        res != nullptr && res->option_id == "approve") {
      auto it = std::ranges::find_if(pending_tool_proposals_, [&](const PendingToolProposal& p) {
        return p.decision_id == res->decision_id;
      });
      if (it != pending_tool_proposals_.end()) {
        approved_proposal = *it;
        pending_tool_proposals_.erase(it);
      }
    } else if (const auto* dis = std::get_if<CmdDismissDecision>(&cmd); dis != nullptr) {
      std::erase_if(pending_tool_proposals_, [&](const PendingToolProposal& p) {
        return p.decision_id == dis->decision_id;
      });
    }
    PublishMailboxStateUnlocked();
    out_json = st.ToJson();
  }
  PublishEvent("ui_state", out_json);
  if (approved_proposal.has_value()) {
    const ai::ChatToolCall tc{
        .id = fmt::format("approved-{}", approved_proposal->decision_id),
        .name = approved_proposal->tool_name,
        .arguments_json = approved_proposal->arguments_json,
    };
    (void)ExecuteCopilotTool(tc, "agent");
    const std::scoped_lock lk(mu_);
    out_json = ui_.Snapshot().ToJson();
  }
  return out_json;
}

void StudioController::PollMailboxOnce() {
  std::optional<std::filesystem::path> mb;
  {
    const std::scoped_lock lk(mu_);
    mb = mailbox_dir_;
  }
  if (!mb.has_value()) {
    return;
  }
  const std::filesystem::path inbox = *mb / "inbox";
  const std::filesystem::path outbox = *mb / "outbox";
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
      if (const auto wst = WriteAtomicFile(outbox / entry.path().filename(), *applied);
          !wst.has_value()) {
        // Best-effort mailbox reply write.
      }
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
  if (const auto st1 = WriteAtomicFile(*mailbox_dir_ / "ui_state.json", ui_.Snapshot().ToJson());
      !st1.has_value()) {
    return;
  }
  if (const auto st2 = WriteAtomicFile(
          *mailbox_dir_ / "heartbeat.json",
          fmt::format(R"({{"schema":"svpp.heartbeat/1","ts_ms":{}}})", detail::NowEpochMs()));
      !st2.has_value()) {
    return;
  }
}

void StudioController::PublishEvent(std::string event, std::string data_json) {
  {
    const std::scoped_lock lk(event_mu_);
    ++next_event_id_;
    event_log_.push_back(StudioEvent{
        .id = next_event_id_,
        .event = std::move(event),
        .data_json = std::move(data_json),
    });
    while (event_log_.size() > kMaxBufferedEvents) {
      event_log_.pop_front();
    }
  }
  event_cv_.notify_all();
}

uint64_t StudioController::LatestEventId() const {
  const std::scoped_lock lk(event_mu_);
  return next_event_id_;
}

std::vector<StudioEvent> StudioController::WaitForEvents(uint64_t after_id,
                                                         const std::atomic<bool>& running,
                                                         std::chrono::milliseconds timeout) const {
  std::unique_lock lk(event_mu_);
  (void)event_cv_.wait_for(lk, timeout, [&]() {
    return !running.load(std::memory_order_acquire) || next_event_id_ > after_id;
  });
  std::vector<StudioEvent> out;
  for (const StudioEvent& ev : event_log_) {
    if (ev.id > after_id) {
      out.push_back(ev);
    }
  }
  return out;
}

void StudioController::NotifyEventWaiters() const {
  {
    const std::scoped_lock lk(event_mu_);
  }
  event_cv_.notify_all();
}

}  // namespace svpp::studio
