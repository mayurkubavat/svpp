// =============================================================================
// svpp/mcp/server.hpp — Pure-C++23 Stdio JSON-RPC 2.0 MCP Server (28 Tools)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the Model Context Protocol (JSON-RPC 2.0 over newline-delimited
// stdio) for `svl mcp`, exposing all 28 interactive simulation, evidence,
// CRV/coverage/UPF low-power diagnostics, speculative `what_if`, and HITL
// UI-bridge tools with ZERO HTTP / socket / CRAVE / FC4SC / systemc-lp deps:
//   - Session lifecycle: `session_open`, `session_status`, `session_close`
//   - Execution:         `sim_run`, `sim_step`, `sim_script`
//   - Design & State:    `design_hierarchy`, `signal_read`, `signal_force`,
//                        `signal_release`
//   - Interactive Debug: `trace_query`, `why_changed`, `why_x`, `what_if`,
//                        `journal_export`
//   - Evidence Seams:    `inspect_state`, `active_driver_cone`, `find_x_origin`,
//                        `query_wave_window`, `diff_traces`
//   - CRV/Cov/UPF LP:    `coverage_summary`, `unsat_diagnostics`, `power_summary`
//   - Live Studio UI:    `ui_snapshot`, `ui_wait_decision`, `ui_control`,
//                        `ui_propose_decision`, `ui_resolve_decision`
// =============================================================================

#pragma once

#include <filesystem>
#include <functional>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>

#include "svpp/base/error.hpp"
#include "svpp/base/ui.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/query/query.hpp"
#include "svpp/sim/cov_port.hpp"
#include "svpp/sim/crv_port.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/lp_port.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::mcp {

/// Optional dependency-injected leaf factories (keep `svpp_mcp` 100% free of
/// CRAVE/FC4SC/systemc-lp headers while enabling CRV, coverage & UPF in `svl mcp`).
struct SessionFactories {
  std::function<std::unique_ptr<sim::ConstraintSolver>(uint32_t seed, std::string_view solver)>
      create_solver;
  std::function<std::unique_ptr<sim::CoverageCollector>()> create_coverage;
  std::function<std::unique_ptr<sim::PowerIntentEngine>(const sim::LpOptions&)> create_power_engine;
};

/// Stateful JSON-RPC 2.0 MCP server holding live simulation sessions and a `UiBridge`.
class McpServer {
 public:
  /// Constructs a server backed by a headless in-memory `UiBridge` (or a live
  /// `FileMailboxUiBridge` when `ui_bridge_dir` is provided).
  explicit McpServer(std::optional<std::filesystem::path> ui_bridge_dir = std::nullopt,
                     SessionFactories factories = {});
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
  friend struct McpToolDispatcher;
  struct Session {
    std::string id;
    ir::SimDesign design;
    sim::RunOptions options;
    bool sim_only = false;
    uint32_t seed = 1;
    std::string solver_name = "z3";
    std::unique_ptr<sim::ConstraintSolver> solver;
    std::unique_ptr<sim::CoverageCollector> coverage;
    std::optional<sim::LpOptions> lp_options;
    std::unique_ptr<sim::PowerIntentEngine> power_engine;
    std::unique_ptr<sim::Kernel> kernel;
    wavedb::WaveDb wavedb;
    std::unique_ptr<wavedb::WaveDbRecorder> recorder;
    query::ActionJournal journal;
    sim::RunResult last_result;
    bool has_run = false;
  };

  SessionFactories factories_;
  std::optional<std::filesystem::path> ui_bridge_dir_;
  std::unique_ptr<UiBridge> bridge_;
  std::unordered_map<std::string, std::unique_ptr<Session>> sessions_;
  uint64_t next_session_seq_ = 1;
  uint64_t wave_diagram_seq_ = 0;
  std::string last_wave_diagram_json_ = R"({"op":"merge"})";
};

}  // namespace svpp::mcp
