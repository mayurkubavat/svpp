/// @file server_internal.hpp
/// @brief Internal shared JSON helpers, session lookup, and kernel lifecycle helpers
///        shared between `server.cpp` and `server_tools.cpp` (`libs/svpp_mcp`).

#pragma once

#include <yyjson.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/mcp/server.hpp"

namespace svpp::mcp {

namespace detail {

std::optional<sim::LpCorruptPolicy> ParseMcpLpCorrupt(std::string_view s) noexcept;
std::optional<sim::LpLintMode> ParseMcpLpLint(std::string_view s) noexcept;
std::string WriteMutDoc(yyjson_mut_doc* doc);
std::optional<std::string> GetOptStr(yyjson_val* obj, const char* key);
std::optional<bool> GetOptBool(yyjson_val* obj, const char* key);
std::optional<uint64_t> GetOptU64(yyjson_val* obj, const char* key);
std::vector<std::string> GetStrArray(yyjson_val* obj, const char* key);
std::string FormatSvVal(const Logic4& v);
Result<Logic4> ParseValLiteral(std::string_view lit, uint32_t width, bool is_signed);

}  // namespace detail

struct McpToolDispatcher {
  static Result<McpServer::Session*> LookupSession(McpServer& server, yyjson_val* args,
                                                   const char* key = "session_id");
  static void InitOrResetSessionKernel(McpServer& server, McpServer::Session& session,
                                       bool clear_wavedb);
  static Result<std::string> DispatchAnalysisOrUiTool(McpServer& server, std::string_view tool_name,
                                                      yyjson_val* args);
};

}  // namespace svpp::mcp
