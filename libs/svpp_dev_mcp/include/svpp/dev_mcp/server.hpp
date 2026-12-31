/// @file server.hpp
/// @brief Opt-in Pure-C++23 Development Diagnostics MCP Server (`libs/svpp_dev_mcp`).
///
/// Implements the opt-in `sv++ development-mcp` JSON-RPC 2.0 server and single-shot
/// tool runner, isolated from the frozen v1 `sv++ mcp` surface (`libs/svpp_mcp`).
/// Exposes progressive-disclosure developer diagnostic tools (`svdev_*`) across
/// triage, preprocessor/AST/elaboration inspection, IR and `.ircache` inspection,
/// runtime control/profiling, differential backend checks, and syntax-guided
/// reproducer reduction and anonymization.

#pragma once

#include <cstddef>
#include <cstdint>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

#include "svpp/base/error.hpp"

/// Opt-in developer diagnostic MCP server (`sv++ development-mcp`).
namespace svpp::dev_mcp {

/// @brief Runtime configuration options for `DevMcpServer`.
struct DevMcpOptions {
  /// Default maximum serialized response payload size in bytes enforced by tools.
  size_t default_budget_bytes = 16384u;
  /// Lower clamp bound for per-call `budget_bytes` overrides.
  size_t min_budget_bytes = 512u;
  /// Upper clamp bound for per-call `budget_bytes` overrides.
  size_t max_budget_bytes = 262144u;
  /// Default worker thread count used for parallel runs and differential checks.
  uint32_t default_threads = 4u;
};

struct DevMcpState;

/// @brief Stateful JSON-RPC 2.0 stdio and direct-call server for `sv++ development-mcp`.
class DevMcpServer {
 public:
  /// @brief Constructs a development MCP server with the supplied configuration options.
  /// @param options Budget and thread configuration applied to tool calls.
  explicit DevMcpServer(DevMcpOptions options = {});

  /// @brief Destroys the server and releases all active session state in safe teardown order.
  ~DevMcpServer();

  /// @brief Deleted copy constructor.
  DevMcpServer(const DevMcpServer&) = delete;

  /// @brief Deleted copy assignment operator.
  DevMcpServer& operator=(const DevMcpServer&) = delete;

  /// @brief Runs the newline-delimited JSON-RPC 2.0 stdio loop until EOF.
  /// @param in Input stream supplying newline-delimited JSON-RPC requests.
  /// @param out Output stream receiving serialized JSON-RPC responses.
  /// @return Process exit status (`0` on clean EOF).
  [[nodiscard]] int RunStdio(std::istream& in, std::ostream& out);

  /// @brief Processes one newline-delimited JSON-RPC 2.0 request or notification.
  /// @param request_json Raw JSON-RPC 2.0 request line.
  /// @return Serialized JSON-RPC response string, or `std::nullopt` for notifications.
  [[nodiscard]] std::optional<std::string> HandleRequestJson(std::string_view request_json);

  /// @brief Directly invokes a registered `svdev_*` tool with a JSON argument object.
  /// @param name Registered tool name (for example `"svdev_discover_tools"`).
  /// @param args_json JSON object string containing tool arguments (empty defaults to `"{}"`).
  /// @return Bounded JSON tool payload string on success, or an error status.
  [[nodiscard]] Result<std::string> CallTool(std::string_view name, std::string_view args_json);

  /// @brief Returns compact JSON metadata for all registered `svdev_*` tools.
  /// @return JSON string containing a `"tools"` array suitable for `tools/list` or `--list-tools`.
  [[nodiscard]] std::string ListToolsJson() const;

  /// @brief Returns progressive-disclosure documentation and schemas for tools in a rung.
  /// @param rung_filter Rung selector (`"0"`, `"1"`, `"2"`, `"3"`, `"5"`, `"6"`, or `"all"`).
  /// @return JSON string detailing matching tools, parameters, and example invocations.
  [[nodiscard]] std::string ListToolCatalogJson(std::string_view rung_filter = "all") const;

 private:
  std::unique_ptr<DevMcpState> state_;
};

}  // namespace svpp::dev_mcp
