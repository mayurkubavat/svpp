// =============================================================================
// studio_controller.hpp — Pure-C++23 SV++ Studio Workbench Controller
// =============================================================================
//
// Owns the active simulation workspace (`SimDesign`, `Kernel`, `WaveDb`,
// `HeadlessUiBridge`, `AiCompanion`), exposes the JSON RPC contract consumed by
// `apps/svpp-studio/src/backend.ts`, broadcasts live SSE events (`/ui/events`),
// manages non-blocking/cancellable multi-turn `/api/chat` Ollama agent jobs,
// and synchronizes live `FileMailboxUiBridge` commands arriving from `sv++ mcp`.
//
// Lock ordering invariant (strict DAG, zero deadlocks):
//   `ai_join_mu_` (top-level only, never held with any other lock)
//   `mu_` -> `ai_mu_` -> `event_mu_`
//   Network I/O (Ollama HTTP / streaming) NEVER holds `mu_` or `ai_mu_`.
// =============================================================================

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "studio_source_index.hpp"
#include "svpp/ai/chat_session.hpp"
#include "svpp/ai/ollama.hpp"
#include "svpp/base/error.hpp"
#include "svpp/base/ui.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/query/query.hpp"
#include "svpp/sim/cov_port.hpp"
#include "svpp/sim/crv_port.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

struct yyjson_val;
struct yyjson_mut_doc;
struct yyjson_mut_val;

namespace svpp::frontend {
struct CompileResult;
}  // namespace svpp::frontend

namespace svpp::studio {

/// Single event published to Server-Sent Events (`/ui/events`) subscribers.
struct StudioEvent {
  uint64_t id = 0;
  std::string event;  ///< "ui_state" | "ollama_status" | "ollama_chunk" | "ollama_job" |
                      ///< "copilot_tool_start" | "copilot_tool_done" | "copilot_token" |
                      ///< "copilot_done" | "copilot_error"
  std::string data_json;
};

/// Snapshot of the active or most recent Ollama job (sync or async).
struct OllamaJobSnapshot {
  std::string job_id;
  std::string thread_id;
  std::string status = "idle";  ///< "idle" | "running" | "completed" | "cancelled" | "error"
  std::string mode = "ask";     ///< "ask" | "diagnose"
  std::string intent = "conversational";
  bool attach_evidence = false;
  std::string model;
  std::string headline;
  std::string detail;
  std::string partial_text;
  std::vector<std::string> citations;
  std::vector<ai::ChatUiToolRecord> tool_calls;
  ai::ChatMetrics metrics;
  bool tools_fallback_used = false;
  std::string error;
  bool cancelled = false;
  uint64_t updated_at_ms = 0;
};

/// Cached local Ollama reachability, live model discovery (`/api/tags` + `/api/ps`),
/// and active model selection snapshot.
struct CachedOllamaStatus {
  bool checked = false;
  bool reachable = false;
  std::string url = "http://127.0.0.1:11434";
  std::string host = "127.0.0.1";
  uint16_t port = 11434;
  std::vector<std::string> models;
  std::vector<ai::OllamaModelInfo> model_infos;
  std::optional<std::string> fast_model;
  std::optional<std::string> coder_model;
  std::optional<std::string> selected_model;
  std::string error;
  uint64_t checked_at_ms = 0;
};

/// User-configurable Copilot agent settings persisted in memory for the session.
struct CopilotSettings {
  std::string mode = "agent";  ///< "agent" | "ask"
  std::string keep_alive = std::string(ai::kDefaultKeepAlive);
  std::string custom_instructions;
  std::optional<std::string> selected_model;
};

/// Options passed to the native desktop `NSSavePanel` / save dialog callback.
struct NativeSaveDialogOptions {
  std::string title;
  std::string default_name;
  std::vector<std::string> allowed_extensions;
};

/// Discovers the built-in `share/uvm` directory relative to `executable_path` (e.g.
/// `SV++.app/Contents/MacOS/svpp-studio` -> `Contents/share/uvm`), optional `SVPP_SHARE_DIR` env
/// var, or current working directory. Never reads `$HOME` or `~/.local/share/uvm`.
[[nodiscard]] std::optional<std::filesystem::path> DiscoverBundleUvmShareDir(
    const std::filesystem::path& executable_path);

/// Thread-safe backend controller serving both the GUI webview and HTTP/SSE driver.
class StudioController {
 public:
  using NativeFilePicker = std::function<std::optional<std::string>()>;
  using NativeFolderPicker = std::function<std::optional<std::string>()>;
  using NativeSavePicker =
      std::function<std::optional<std::string>(const NativeSaveDialogOptions&)>;

  explicit StudioController(std::optional<std::filesystem::path> mailbox_dir = std::nullopt,
                            uint16_t driver_port = 7474);
  ~StudioController();

  StudioController(const StudioController&) = delete;
  StudioController& operator=(const StudioController&) = delete;

  /// Installs an optional platform native file picker (`NSOpenPanel` / GTK) for `pick_native_file`.
  void SetNativeFilePicker(NativeFilePicker picker);

  /// Installs an optional platform native folder picker (`NSOpenPanel`) for `pick_folder`.
  void SetNativeFolderPicker(NativeFolderPicker picker);

  /// Installs an optional platform native save dialog (`NSSavePanel`) for `save_file_dialog`.
  void SetNativeSavePicker(NativeSavePicker picker);

  /// Updates the active loopback driver port (e.g., after ephemeral fallback on `EADDRINUSE`).
  void SetDriverPort(uint16_t port);

  /// Records the executable path used for bundle-relative `Contents/share/uvm` discovery.
  void SetExecutablePath(std::filesystem::path exe_path);

  /// Configures the loopback Ollama endpoint (defaults to `127.0.0.1:11434`).
  void SetOllamaEndpoint(ai::OllamaEndpoint endpoint);

  /// Loads one of the built-in real-SV demos (`"x-origin"`, `"counter"`, `"tristate"`).
  [[nodiscard]] Status LoadDemo(std::string_view demo_key);

  /// Compiles and simulates an arbitrary SystemVerilog file, loads a `.vcd`/`.fst` waveform, or
  /// restores a `.svppw` waveform layout from disk.
  [[nodiscard]] Status LoadFile(const std::filesystem::path& path,
                                std::optional<uint64_t> max_time = std::nullopt);

  /// Loads, compiles, and simulates a multi-file SystemVerilog project directory (with `` `include
  /// `` support across subdirectories and bundle-relative `share/uvm` discovery).
  [[nodiscard]] Status LoadFolder(const std::filesystem::path& folder_path,
                                  std::optional<uint64_t> max_time = std::nullopt);

  /// Attaches SystemVerilog sources (folder, `.f` filelist, or `.sv`/`.v` file) onto the
  /// currently loaded waveform without clearing or re-simulating recorded transitions.
  [[nodiscard]] Status AttachSourcesToWaveform(const std::filesystem::path& path);

  /// Writes a `.svppw` waveform layout JSON payload to `path` (building a default layout from
  /// current `UiState` when `content_override` is not provided).
  [[nodiscard]] Result<size_t> SaveLayoutToPath(
      const std::filesystem::path& path,
      std::optional<std::string_view> content_override = std::nullopt);

  /// Exports unified UCIS XML coverage report to `path`.
  [[nodiscard]] Status ExportUcisToPath(const std::filesystem::path& path);

  /// Exports the active `WaveDb` trace to `.vcd` or `.fst` at `path`.
  [[nodiscard]] Status ExportWaveformToPath(const std::filesystem::path& path,
                                            std::string_view format_hint = "");

  /// Returns current `svpp.ui_state/1` JSON snapshot.
  [[nodiscard]] std::string GetUiStateJson();

  /// Returns cached Ollama health/model status JSON without performing blocking network I/O.
  [[nodiscard]] std::string GetOllamaStatusJson();

  /// Applies a `UiCommand` wire JSON payload and returns the updated `UiState` JSON.
  [[nodiscard]] Result<std::string> ApplyUiCommandJson(std::string_view cmd_json);

  /// Applies a composable `svpp.wave_diagram/1` patch (relation arrows, ref clock, folds,
  /// groups/subgroups, colors, markers) and broadcasts it via SSE `wave_diagram_patch`.
  [[nodiscard]] Result<std::string> ApplyWaveDiagramJson(std::string_view patch_json);

  /// Returns the last active `svpp.wave_diagram/1` patch JSON (or `"null"`).
  [[nodiscard]] std::string GetWaveDiagramJson();

  /// Dispatches any Studio frontend RPC method (`method`, `args_json`) -> JSON payload.
  [[nodiscard]] Result<std::string> DispatchRpc(std::string_view method,
                                                std::string_view args_json);

  /// Dispatches a Waveform Control Protocol v0 (WCP) JSON command (`POST /api/wcp`).
  [[nodiscard]] Result<std::string> DispatchWcpCommand(std::string_view wcp_json);

  /// Hot-reloads the active folder, file or demo while preserving watched signals & viewport
  /// cursors.
  [[nodiscard]] Status ReloadWorkspace();

  /// Traces downstream active loads (fan-out) reading `signal_path` at `query_time`
  /// (`svpp.loads/1`).
  [[nodiscard]] Result<std::string> TraceActiveLoadsJson(std::string_view signal_path,
                                                         uint64_t query_time);

  /// Phase 3C: Replays the active compiled design from time zero to `target_time`.
  [[nodiscard]] Result<std::string> RewindToTimeJson(uint64_t target_time);

  /// Phase 3C: Returns active SimCompare golden-vs-actual mismatch spans (`svpp.diff_overlay/1`).
  [[nodiscard]] std::string BuildDiffOverlayJson() const;

  /// Phase 3C: Clears active SimCompare diff overlay spans.
  void ClearDiffOverlay();

  /// Phase 3C: Returns UVM topology, objection timeline & RAL mirror-drift report (`svpp.uvm/1`).
  [[nodiscard]] std::string BuildUvmReportJson() const;

  /// Phase 3C: Runs an isolated snippet in memory. `svpp.verify_patch/2` cannot certify a fix.
  [[nodiscard]] Result<std::string> VerifyRtlPatchJson(
      std::string_view virtual_path, std::string_view patched_source,
      std::optional<uint64_t> max_time = std::nullopt);

  /// Polls the filesystem atomic mailbox (`inbox/` -> `outbox/`) for live `sv++ mcp` commands.
  void PollMailboxOnce();

  // --- Server-Sent Events (`/ui/events`) Hub ---

  /// Returns the latest published SSE event sequence ID.
  [[nodiscard]] uint64_t LatestEventId() const;

  /// Blocks until at least one event with `id > after_id` is published, `running` becomes false,
  /// or `timeout` elapses. Returns all matching buffered events in sequence order.
  [[nodiscard]] std::vector<StudioEvent> WaitForEvents(uint64_t after_id,
                                                       const std::atomic<bool>& running,
                                                       std::chrono::milliseconds timeout) const;

  /// Wakes all SSE subscriber threads (called during `DriverServer::Stop()`).
  void NotifyEventWaiters() const;

 private:
  struct ConsoleLine {
    std::string source;
    std::string headline;
    std::string detail;
  };

  struct SourceFocus {
    std::string file;
    uint32_t line = 0;
  };

  struct PendingToolProposal {
    uint64_t decision_id = 0;
    std::string tool_name;
    std::string arguments_json;
  };

  struct OllamaRunParams {
    std::string mode = "ask";  ///< "ask" | "diagnose"
    std::string copilot_mode;  ///< optional override: "agent" | "ask"
    std::string model;         ///< optional per-chat model override
    std::string thread_id;     ///< optional thread id (defaults to active thread)
    std::string question;
    std::string signal;
    std::optional<uint64_t> time;
    std::vector<std::string> mentions;
    bool explicit_evidence = false;
  };

  struct OllamaExecutionResult {
    std::string job_id;
    std::string thread_id;
    std::string status;
    std::string intent;
    bool used_evidence = false;
    bool cancelled = false;
    bool tools_fallback_used = false;
    std::string model;
    std::string headline;
    std::string detail;
    std::vector<std::string> citations;
    std::vector<ai::ChatUiToolRecord> tool_calls;
    ai::ChatMetrics metrics;
    std::string error;
  };

  [[nodiscard]] std::optional<sim::CodeCoverageReport> BuildCodeCoverageReportUnlocked() const;
  void ClearRunUnlocked();
  void SetInitialViewUnlocked();
  Status StartKernelUnlocked(bool run_initial);
  Status RestartKernelUnlocked();
  Status ControlSimulationUnlocked(std::string_view action, uint64_t ticks);
  Status InstallDesignUnlocked(frontend::CompileResult comp, std::string title,
                               std::optional<std::string> demo_key, std::string primary_path,
                               std::unordered_map<std::string, std::string> source_texts,
                               std::optional<uint64_t> max_time,
                               std::optional<std::filesystem::path> folder);
  Status LoadFromSourceUnlocked(std::string title, std::optional<std::string> demo_key,
                                std::string virtual_path, std::string source_text,
                                std::optional<uint64_t> max_time);
  Status LoadFromFilesUnlocked(std::string title, const std::vector<std::filesystem::path>& files,
                               const std::vector<std::filesystem::path>& include_dirs,
                               std::unordered_map<std::string, std::string> source_texts,
                               std::optional<uint64_t> max_time, bool allow_no_modules,
                               std::optional<std::filesystem::path> folder = std::nullopt);
  Status LoadWaveformFileUnlocked(const std::filesystem::path& path);
  Status AttachSourcesUnlocked(const std::filesystem::path& path, bool is_auto_companion = false);
  Status LoadLayoutFileUnlocked(const std::filesystem::path& path);
  [[nodiscard]] std::string BuildDefaultLayoutJsonUnlocked() const;
  void SyncBreakpointsToKernelUnlocked();
  void SyncBreakpointsFromKernelUnlocked();
  std::string BuildWorkspaceSummaryJsonUnlocked() const;
  std::string BuildWaveformWindowJsonUnlocked(const std::vector<std::string>& filter_sigs,
                                              std::optional<uint64_t> t_start,
                                              std::optional<uint64_t> t_end) const;
  std::string BuildDeltaCyclesJsonUnlocked(uint64_t query_time,
                                           const std::vector<std::string>& filter_sigs) const;
  void PublishMailboxStateUnlocked();
  void PublishEvent(std::string event, std::string data_json);

  // Copilot tools (`copilot_tools.cpp`).
  [[nodiscard]] ai::ToolExecutionResult ExecuteCopilotTool(const ai::ChatToolCall& call,
                                                           std::string_view copilot_mode);

  // AI / Ollama RPC handlers (`studio_controller_ai.cpp`).
  [[nodiscard]] std::optional<Result<std::string>> TryHandleAiRpc(std::string_view method,
                                                                  yyjson_val* args);
  // Feature panel & interactive debug RPC handlers (`studio_controller_panels.cpp`).
  [[nodiscard]] std::optional<Result<std::string>> TryHandlePanelRpc(std::string_view method,
                                                                     yyjson_val* args);
  [[nodiscard]] CachedOllamaStatus ProbeOllamaStatus(bool force_refresh);
  [[nodiscard]] OllamaExecutionResult ExecuteOllamaJob(
      const OllamaRunParams& params, const std::string& job_id,
      const std::shared_ptr<std::atomic<bool>>& cancel_token);
  void CancelActiveOllamaJobLocked();
  ai::ChatThread& EnsureActiveThreadLocked();
  ai::ChatThread* FindThreadLocked(std::string_view id);

  mutable std::mutex mu_;
  std::optional<std::filesystem::path> mailbox_dir_;
  uint16_t driver_port_ = 7474;

  std::string title_ = "SV++";
  std::optional<std::string> demo_key_;
  // A folder reload must rescan its root. source_path_ is only the primary editor file.
  std::optional<std::filesystem::path> project_folder_;
  uint64_t source_revision_ = 0;  // Changes only on successful source replacement.
  std::string source_path_;
  std::string attached_source_root_;
  std::unordered_map<std::string, std::string> source_texts_;
  SourceCodeIndex source_index_;
  ir::SimDesign design_;
  wavedb::WaveDb wavedb_;
  std::unique_ptr<sim::CodeCoverageCollector> code_cov_;
  std::unique_ptr<sim::ConstraintSolver> crv_solver_;
  std::unique_ptr<sim::CoverageCollector> func_cov_;
  std::unique_ptr<wavedb::WaveDbRecorder> recorder_;
  std::unique_ptr<sim::Kernel> kernel_;
  sim::RunResult last_run_;
  // A user cap limits the entire run. The preview/replay horizon can grow when uncapped.
  std::optional<uint64_t> run_limit_;
  uint64_t max_time_ = 100;

  HeadlessUiBridge ui_;
  std::vector<ConsoleLine> console_;
  std::optional<std::string> last_evidence_json_;
  std::optional<SourceFocus> focused_source_;
  [[nodiscard]] yyjson_mut_val* BuildActiveForcesJsonUnlocked(yyjson_mut_doc* doc) const;
  struct ActiveForceState {
    std::string path;
    std::string value;
    std::string kind = "force";  ///< "force" | "deposit"
    uint64_t applied_at_time = 0;
  };

  struct BreakpointState {
    uint64_t id = 0;
    uint32_t kernel_bp_id = 0;
    std::string kind = "line";  ///< "line" | "signal" | "time"
    bool enabled = true;
    std::string file;
    uint32_t line = 0;
    std::string signal;
    std::string condition_value;
    std::optional<uint64_t> time;
    uint64_t hit_count = 0;
  };

  struct DiagnosticRecord {
    std::string id;
    std::string code;
    std::string severity = "warning";
    std::string message;
    std::string file;
    uint32_t line = 1;
    uint32_t col = 1;
    std::string snippet;
    uint32_t caret_len = 1;
  };

  void CaptureRewindCheckpointUnlocked();
  void PopulateDiffSpansFromPacketUnlocked(const wavedb::EvidencePacket& pkt,
                                           std::string_view ref_label);

  struct DiffMismatchSpan {
    std::string signal;
    uint64_t t_start = 0;
    uint64_t t_end = 0;
    std::string ref_value;
    std::string dut_value;
    std::string classification;
  };

  std::vector<sim::KernelSnapshot> rewind_checkpoints_;
  std::string diff_ref_label_;
  std::vector<DiffMismatchSpan> diff_spans_;

  std::vector<PendingToolProposal> pending_tool_proposals_;
  std::vector<ActiveForceState> active_forces_;
  std::vector<BreakpointState> breakpoints_;
  uint64_t next_breakpoint_id_ = 0;
  std::vector<DiagnosticRecord> diagnostics_;
  std::optional<std::string> loaded_layout_json_;
  std::optional<std::string> wave_diagram_json_;
  ai::OllamaEndpoint ollama_endpoint_;
  NativeFilePicker native_file_picker_;
  NativeFolderPicker native_folder_picker_;
  NativeSavePicker native_save_picker_;
  std::optional<std::filesystem::path> workspace_dir_;
  std::filesystem::path executable_path_;
  uint64_t mcp_commands_processed_ = 0;
  std::optional<std::string> mcp_last_command_;

  // Async/cancellable Ollama & multi-turn Copilot thread state (lock order: `mu_` -> `ai_mu_`).
  mutable std::mutex ai_mu_;
  CachedOllamaStatus ollama_status_;
  OllamaJobSnapshot active_job_;
  std::shared_ptr<std::atomic<bool>> active_cancel_;
  uint64_t job_seq_ = 0;
  CopilotSettings copilot_settings_;
  std::vector<ai::ChatThread> threads_;
  std::string active_thread_id_;
  uint64_t thread_seq_ = 0;

  // Serializes background Ollama worker thread creation/joining (never held with `mu_`/`ai_mu_`).
  std::mutex ai_join_mu_;
  std::thread ai_worker_;

  // Server-Sent Events ring buffer (leaf lock: never acquires `mu_` or `ai_mu_`).
  mutable std::mutex event_mu_;
  mutable std::condition_variable event_cv_;
  std::deque<StudioEvent> event_log_;
  uint64_t next_event_id_ = 0;
};

}  // namespace svpp::studio
