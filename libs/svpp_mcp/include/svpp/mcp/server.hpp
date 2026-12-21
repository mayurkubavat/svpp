/// @file server.hpp
/// @brief Pure-C++23 Stdio JSON-RPC 2.0 MCP Server (34 Tools) (`libs/svpp_mcp`).
///
/// Implements the Model Context Protocol (JSON-RPC 2.0 over newline-delimited
/// stdio) for `sv++ mcp`, exposing all 34 interactive simulation, evidence,
/// CRV/coverage/UPF low-power diagnostics, speculative `what_if`, waveform,
/// and HITL UI-bridge tools with ZERO HTTP, socket, CRAVE, FC4SC, or low-power
/// library header dependencies:
///   - Session lifecycle: `session_open`, `session_status`, `session_close`
///   - Execution:         `sim_run`, `sim_step`, `sim_script`, `sim_force`,
///                        `sim_release`, `sim_deposit`, `sim_breakpoint`,
///                        `wave_write_fst`
///   - Design & State:    `design_hierarchy`, `signal_read`, `signal_force`,
///                        `signal_release`
///   - Interactive Debug: `trace_query`, `why_changed`, `why_x`, `what_if`,
///                        `journal_export`
///   - Evidence Seams:    `inspect_state`, `active_driver_cone`, `find_x_origin`,
///                        `query_wave_window`, `diff_traces`
///   - CRV/Cov/UPF LP:    `coverage_summary`, `unsat_diagnostics`, `power_summary`
///   - Live Studio UI:    `ui_snapshot`, `ui_wait_decision`, `ui_control`,
///                        `ui_wave_diagram`, `ui_propose_decision`, `ui_resolve_decision`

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

/// Stdio JSON-RPC 2.0 Model Context Protocol (MCP) server for interactive simulation.
namespace svpp::mcp {

/// Optional dependency-injected leaf factories (keep `svpp_mcp` 100% free of
/// CRAVE/FC4SC/low-power headers while enabling CRV, coverage & UPF in `sv++ mcp`).
struct SessionFactories {
  /// Factory creating a constrained-random solver for the given seed and backend name.
  std::function<std::unique_ptr<sim::ConstraintSolver>(uint32_t seed, std::string_view solver)>
      create_solver;
  /// Factory creating a functional coverage collector for a session.
  std::function<std::unique_ptr<sim::CoverageCollector>()> create_coverage;
  /// Factory creating a UPF low-power engine for the given low-power options.
  std::function<std::unique_ptr<sim::PowerIntentEngine>(const sim::LpOptions&)> create_power_engine;
};

/// Stateful JSON-RPC 2.0 MCP server holding live simulation sessions and a `UiBridge`.
class McpServer {
 public:
  /// Constructs a server backed by a headless in-memory `UiBridge` (or a live
  /// `FileMailboxUiBridge` when `ui_bridge_dir` is provided).
  /// @param ui_bridge_dir Optional directory path for file-mailbox Studio UI bridge sync.
  /// @param factories Optional leaf factories for CRV, coverage, and UPF engines.
  explicit McpServer(std::optional<std::filesystem::path> ui_bridge_dir = std::nullopt,
                     SessionFactories factories = {});

  /// Destroys the server and all active simulation sessions in safe teardown order.
  ~McpServer();

  McpServer(const McpServer&) = delete;
  McpServer& operator=(const McpServer&) = delete;

  /// Handles one newline-delimited JSON-RPC 2.0 message.
  /// @param line Single JSON-RPC request or notification line.
  /// @return Serialized JSON-RPC response, or `std::nullopt` for notifications expecting no reply.
  [[nodiscard]] std::optional<std::string> HandleLine(std::string_view line);

  /// Runs the stdio read-eval-print loop until EOF.
  /// @param in Input stream supplying newline-delimited JSON-RPC messages.
  /// @param out Output stream receiving serialized JSON-RPC responses.
  /// @return Process exit status (`0` on clean EOF).
  int RunStdio(std::istream& in, std::ostream& out);

  /// Returns a mutable reference to the server's active `UiBridge`.
  /// @return Reference to the owned `UiBridge`.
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
    std::optional<sim::LpOptions> lp_options;
    // Declaration order invariant: `wavedb`, `recorder`, `solver`, `coverage`, and `power_engine`
    // MUST outlive `kernel`, which holds raw non-owning pointers to them (`PhaseHook*`, etc.).
    wavedb::WaveDb wavedb;
    std::unique_ptr<wavedb::WaveDbRecorder> recorder;
    std::unique_ptr<sim::ConstraintSolver> solver;
    std::unique_ptr<sim::CoverageCollector> coverage;
    std::unique_ptr<sim::PowerIntentEngine> power_engine;
    std::unique_ptr<sim::Kernel> kernel;
    query::ActionJournal journal;
    sim::RunResult last_result;
    bool has_run = false;
    size_t script_stdout_len = 0;
    std::string script_scope;
  };

  SessionFactories factories_;
  std::optional<std::filesystem::path> ui_bridge_dir_;
  std::unique_ptr<UiBridge> bridge_;
  std::unordered_map<std::string, std::unique_ptr<Session>> sessions_;
  uint64_t next_session_seq_ = 1;
  uint64_t wave_diagram_seq_ = 0;
};

}  // namespace svpp::mcp
