// =============================================================================
// svl/mcp/server.hpp — Pure-C++23 Stdio JSON-RPC 2.0 MCP Server (25 Tools)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the Model Context Protocol (JSON-RPC 2.0 over newline-delimited
// stdio) for `svl mcp`, exposing all 25 interactive simulation, evidence,
// speculative `what_if`, and HITL UI-bridge tools with ZERO HTTP / socket
// dependencies:
//   - Session lifecycle: `session_open`, `session_status`, `session_close`
//   - Execution:         `sim_run`, `sim_step`, `sim_script`
//   - Design & State:    `design_hierarchy`, `signal_read`, `signal_force`,
//                        `signal_release`
//   - Interactive Debug: `trace_query`, `why_changed`, `why_x`, `what_if`,
//                        `journal_export`
//   - Evidence Seams:    `inspect_state`, `active_driver_cone`, `find_x_origin`,
//                        `query_wave_window`, `diff_traces`
//   - Live Studio UI:    `ui_snapshot`, `ui_wait_decision`, `ui_control`,
//                        `ui_propose_decision`, `ui_resolve_decision`
// =============================================================================

#pragma once

#include <filesystem>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>

#include "svl/base/error.hpp"
#include "svl/base/ui.hpp"
#include "svl/ir/design.hpp"
#include "svl/query/query.hpp"
#include "svl/sim/kernel.hpp"
#include "svl/wavedb/wavedb.hpp"

namespace svl::mcp {

/// Stateful JSON-RPC 2.0 MCP server holding live simulation sessions and a `UiBridge`.
class McpServer {
 public:
  /// Constructs a server backed by a headless in-memory `UiBridge` (or a live
  /// `FileMailboxUiBridge` when `ui_bridge_dir` is provided).
  explicit McpServer(std::optional<std::filesystem::path> ui_bridge_dir = std::nullopt);
  ~McpServer();

  McpServer(const McpServer&) = delete;
  McpServer& operator=(const McpServer&) = delete;

  /// Handles one newline-delimited JSON-RPC 2.0 message. Returns `std::nullopt`
  /// for notifications that expect no response.
  [[nodiscard]] std::optional<std::string> HandleLine(std::string_view line);

  /// Runs the stdio read-eval-print loop until EOF.
  int RunStdio(std::istream& in, std::ostream& out);

  [[nodiscard]] UiBridge& Bridge() noexcept { return *bridge_; }

 private:
  struct Session {
    std::string id;
    ir::SimDesign design;
    sim::RunOptions options;
    std::unique_ptr<sim::Kernel> kernel;
    wavedb::WaveDb wavedb;
    std::unique_ptr<wavedb::WaveDbRecorder> recorder;
    query::ActionJournal journal;
    sim::RunResult last_result;
    bool has_run = false;
  };

  std::unique_ptr<UiBridge> bridge_;
  std::unordered_map<std::string, std::unique_ptr<Session>> sessions_;
  uint64_t next_session_seq_ = 1;
};

}  // namespace svl::mcp
