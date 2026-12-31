// =============================================================================
// driver_server_http.hpp — Internal HTTP, Socket & Auth Helpers for DriverServer
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

namespace svpp::studio::driver_detail {

inline constexpr size_t kMaxHeaderBytes = size_t{64} * size_t{1024};
inline constexpr size_t kMaxBodyBytes = size_t{4} * size_t{1024} * size_t{1024};

#ifdef _WIN32
using SocketHandle = intptr_t;
inline constexpr SocketHandle kInvalidSocketHandle = static_cast<SocketHandle>(-1);

[[nodiscard]] inline SOCKET ToWinSocket(SocketHandle s) noexcept {
  return static_cast<SOCKET>(s);
}
#else
using SocketHandle = int;
inline constexpr SocketHandle kInvalidSocketHandle = -1;
#endif

[[nodiscard]] std::string_view GuessMimeType(const std::filesystem::path& p);
void CloseSocketHandle(SocketHandle fd) noexcept;
[[nodiscard]] bool SendAll(SocketHandle fd, std::string_view data);
[[nodiscard]] std::string MakeErrorJson(std::string_view msg);
[[nodiscard]] std::string GenerateAuthTokenHex();
[[nodiscard]] std::filesystem::path ResolveTokenFilePathForPort(uint16_t port);
void WritePrivateTokenFile(const std::filesystem::path& path, std::string_view token);
[[nodiscard]] bool ConstantTimeEquals(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] std::optional<std::string_view> FindHeaderValue(std::string_view headers,
                                                              std::string_view name_lower);
[[nodiscard]] bool IsLoopbackHostHeader(std::string_view host, uint16_t bound_port);
[[nodiscard]] bool IsAllowedOrigin(std::string_view origin, uint16_t bound_port);
[[nodiscard]] bool IsJsonContentType(std::string_view ct);
[[nodiscard]] std::optional<std::string_view> ExtractAuthTokenFromHeaders(std::string_view headers);
[[nodiscard]] std::optional<std::string_view> ExtractQueryParam(std::string_view query,
                                                                std::string_view key);
[[nodiscard]] std::string InjectAuthTokenIntoHtml(std::string html, std::string_view token);
void SendHttpResponse(SocketHandle fd, std::string_view status, std::string_view content_type,
                      std::string_view body, std::string_view allowed_origin = "",
                      std::string_view extra_headers = "");
void ConfigureClientSocket(SocketHandle fd);
[[nodiscard]] size_t ParseContentLength(std::string_view headers);
[[nodiscard]] bool IsPeerClosed(SocketHandle fd);
[[nodiscard]] bool SendSseEvent(SocketHandle fd, uint64_t id, std::string_view event_name,
                                std::string_view data_json);
[[nodiscard]] SocketHandle TryBindLoopbackSocket(uint16_t port, int& out_errno);

}  // namespace svpp::studio::driver_detail
