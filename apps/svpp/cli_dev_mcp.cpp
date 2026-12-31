/// @file cli_dev_mcp.cpp
/// @brief `sv++ development-mcp` subcommand handler supporting JSON-RPC 2.0 stdio mode,
///        `--list-tools`, `--catalog [rung]`, and single-shot `--call <tool> [json_args]`
///        (`apps/svpp`).

#include <fmt/format.h>

#include <iostream>
#include <optional>
#include <string>
#include <string_view>

#include "cli_internal.hpp"
#include "svpp/dev_mcp/server.hpp"

namespace svpp::cli {

namespace {

void PrintDevMcpHelp() {
  fmt::print(
      "Usage:\n"
      "  sv++ development-mcp [--budget-bytes <N>] [--threads <N>]\n"
      "  sv++ development-mcp --list-tools\n"
      "  sv++ development-mcp --catalog [0|1|2|3|5|6|all]\n"
      "  sv++ development-mcp --call <tool_name> ['<json_args>']\n"
      "\n"
      "Options:\n"
      "  --list-tools               Print compact JSON list of registered svdev_* tools and exit\n"
      "  --catalog [rung]           Print progressive-disclosure catalog for a rung and exit\n"
      "  --call <tool> [json_args]  Execute one svdev_* tool directly and print JSON result\n"
      "  --budget-bytes <N>         Default response byte budget (clamped to [512, 262144])\n"
      "  --threads <N>              Default worker thread count for parallel/diff runs\n"
      "  -h, --help                 Print this help message and exit\n");
}

}  // namespace

int HandleDevMcpSubcommand(int argc, char** argv) {
  svpp::dev_mcp::DevMcpOptions opts;
  bool list_tools = false;
  std::optional<std::string> catalog_rung;
  std::optional<std::string> call_tool;
  std::string call_args = "{}";

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      PrintDevMcpHelp();
      return static_cast<int>(svpp::ExitCode::kOk);
    }
    if (arg == "--list-tools") {
      list_tools = true;
      continue;
    }
    if (arg == "--catalog") {
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        catalog_rung = argv[++i];
      } else {
        catalog_rung = "all";
      }
      continue;
    }
    if (arg == "--call") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "error: missing tool name for '--call'\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      call_tool = argv[++i];
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        call_args = argv[++i];
      }
      continue;
    }
    if (arg == "--budget-bytes") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "error: missing value for '--budget-bytes'\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      auto parsed = ParseCliU64("--budget-bytes", argv[++i]);
      if (!parsed.has_value()) {
        fmt::print(stderr, "error: {}\n", parsed.error().Format());
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      opts.default_budget_bytes = static_cast<size_t>(*parsed);
      continue;
    }
    if (arg == "--threads") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "error: missing value for '--threads'\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      auto parsed = ParseCliU32("--threads", argv[++i]);
      if (!parsed.has_value()) {
        fmt::print(stderr, "error: {}\n", parsed.error().Format());
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      opts.default_threads = *parsed;
      continue;
    }
    fmt::print(stderr, "error: unknown option '{}' for 'sv++ development-mcp'\n", arg);
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  svpp::dev_mcp::DevMcpServer server(opts);
  if (list_tools) {
    fmt::print("{}\n", server.ListToolsJson());
    return static_cast<int>(svpp::ExitCode::kOk);
  }
  if (catalog_rung.has_value()) {
    fmt::print("{}\n", server.ListToolCatalogJson(*catalog_rung));
    return static_cast<int>(svpp::ExitCode::kOk);
  }
  if (call_tool.has_value()) {
    const auto res = server.CallTool(*call_tool, call_args);
    if (!res.has_value()) {
      fmt::print(stderr, "error: {}\n", res.error().Format());
      return static_cast<int>(res.error().CliExitCode());
    }
    fmt::print("{}\n", *res);
    return static_cast<int>(svpp::ExitCode::kOk);
  }

  return server.RunStdio(std::cin, std::cout);
}

}  // namespace svpp::cli
