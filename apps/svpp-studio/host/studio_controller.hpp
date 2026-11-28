// =============================================================================
// studio_controller.hpp — Pure-C++23 SV++ Studio Workbench Controller
// =============================================================================
//
// Owns the active simulation workspace (`SimDesign`, `Kernel`, `WaveDb`,
// `HeadlessUiBridge`, `AiCompanion`), exposes the JSON RPC contract consumed by
// `apps/svpp-studio/src/backend.ts`, and synchronizes live `FileMailboxUiBridge`
// commands arriving from `sv++ mcp`.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/ai/ollama.hpp"
#include "svpp/base/error.hpp"
#include "svpp/base/ui.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/query/query.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::studio {

/// Thread-safe backend controller serving both the GUI webview and HTTP driver.
class StudioController {
 public:
  using NativeFilePicker = std::function<std::optional<std::string>()>;

  explicit StudioController(std::optional<std::filesystem::path> mailbox_dir = std::nullopt,
                            uint16_t driver_port = 7474);

  /// Installs an optional platform native file picker (`NSOpenPanel` / GTK) for `pick_native_file`.
  void SetNativeFilePicker(NativeFilePicker picker);

  /// Configures the loopback Ollama endpoint (defaults to `127.0.0.1:11434`).
  void SetOllamaEndpoint(ai::OllamaEndpoint endpoint);

  /// Loads one of the built-in real-SV demos (`"x-origin"`, `"counter"`, `"tristate"`).
  [[nodiscard]] Status LoadDemo(std::string_view demo_key);

  /// Compiles and simulates an arbitrary SystemVerilog file from disk.
  [[nodiscard]] Status LoadFile(const std::filesystem::path& path,
                                std::optional<uint64_t> max_time = std::nullopt);

  /// Returns current `svpp.ui_state/1` JSON snapshot.
  [[nodiscard]] std::string GetUiStateJson();

  /// Applies a `UiCommand` wire JSON payload and returns the updated `UiState` JSON.
  [[nodiscard]] Result<std::string> ApplyUiCommandJson(std::string_view cmd_json);

  /// Dispatches any Studio frontend RPC method (`method`, `args_json`) -> JSON payload.
  [[nodiscard]] Result<std::string> DispatchRpc(std::string_view method,
                                                std::string_view args_json);

  /// Polls the filesystem atomic mailbox (`inbox/` -> `outbox/`) for live `sv++ mcp` commands.
  void PollMailboxOnce();

 private:
  struct ConsoleLine {
    std::string source;
    std::string headline;
    std::string detail;
  };

  Status LoadFromSourceUnlocked(std::string title, std::optional<std::string> demo_key,
                                std::string virtual_path, std::string source_text,
                                std::optional<uint64_t> max_time);
  std::string BuildWorkspaceSummaryJsonUnlocked() const;
  std::string BuildWaveformWindowJsonUnlocked(const std::vector<std::string>& filter_sigs,
                                              std::optional<uint64_t> t_start,
                                              std::optional<uint64_t> t_end) const;
  void PublishMailboxStateUnlocked();

  mutable std::mutex mu_;
  std::optional<std::filesystem::path> mailbox_dir_;
  uint16_t driver_port_ = 7474;

  std::string title_ = "SV++ Studio";
  std::optional<std::string> demo_key_;
  std::string source_path_;
  std::unordered_map<std::string, std::string> source_texts_;
  ir::SimDesign design_;
  std::unique_ptr<sim::Kernel> kernel_;
  wavedb::WaveDb wavedb_;
  sim::RunResult last_run_;
  uint64_t max_time_ = 100;

  struct SourceFocus {
    std::string file;
    uint32_t line = 0;
  };

  HeadlessUiBridge ui_;
  std::vector<ConsoleLine> console_;
  std::optional<std::string> last_evidence_json_;
  std::optional<SourceFocus> focused_source_;
  ai::OllamaEndpoint ollama_endpoint_;
  NativeFilePicker native_file_picker_;
  uint64_t mcp_commands_processed_ = 0;
  std::optional<std::string> mcp_last_command_;
};

}  // namespace svpp::studio
