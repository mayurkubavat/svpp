/// @file cli_studio_internal.hpp
/// @brief Internal shared loopback HTTP client and JSON helpers for `cli_studio.cpp` and
///        `cli_studio_diagram.cpp` (`apps/svpp`).

#pragma once

#include <yyjson.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"

namespace svpp::cli::studio_detail {

struct HttpResponse {
  int status = 0;
  std::string body;
};

[[nodiscard]] svpp::Result<HttpResponse> PostLoopbackJson(uint16_t port, std::string_view path,
                                                          std::string_view body);
[[nodiscard]] std::optional<uint64_t> ParseU64(std::string_view s);
[[nodiscard]] std::optional<std::pair<uint64_t, uint64_t>> ParseRange(std::string_view s);
[[nodiscard]] std::string BuildRpcBody(std::string_view method, yyjson_mut_doc* doc,
                                       yyjson_mut_val* args_obj);
int EmitHttpResult(const svpp::Result<HttpResponse>& res);
int HandleStudioDiagramCommand(uint16_t port, const std::vector<std::string_view>& pos);

}  // namespace svpp::cli::studio_detail
