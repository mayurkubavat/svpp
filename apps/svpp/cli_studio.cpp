/// @file cli_studio.cpp
/// @brief Remote CLI control for live loopback SV++ Studio (`sv++ studio`) (`apps/svpp`).
///
/// Architectural invariants:
///   - Loopback-only HTTP/1.1 client with strict response size cap (64 MiB), `SO_NOSIGPIPE`/
///     `MSG_NOSIGNAL`, and `EINTR` send/recv retry.
///   - Rejects CRLF injection in `SVPP_STUDIO_TOKEN` and port `0` / overflow in `SVPP_STUDIO_PORT`.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"
#include "cli_studio_internal.hpp"

namespace svpp::cli {

namespace studio_detail {

namespace {

constexpr size_t kMaxStudioResponseBytes = size_t{64} * 1024u * 1024u;
constexpr int kSendFlags =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#else
    0;
#endif

svpp::Result<std::string> ResolveStudioAuthToken(uint16_t port) {
  if (const char* env_tok = std::getenv("SVPP_STUDIO_TOKEN");
      env_tok != nullptr && env_tok[0] != '\0') {
    const std::string_view tok(env_tok);
    if (tok.find('\r') != std::string_view::npos || tok.find('\n') != std::string_view::npos) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          "sv++ studio: invalid SVPP_STUDIO_TOKEN containing CR/LF control characters"));
    }
    return std::string(tok);
  }
  std::error_code ec;
#ifdef _WIN32
  const char* base = std::getenv("LOCALAPPDATA");
  const std::filesystem::path dir = (base != nullptr && base[0] != '\0')
                                        ? (std::filesystem::path(base) / "SVpp")
                                        : std::filesystem::temp_directory_path(ec);
  const std::filesystem::path tok_path = dir / fmt::format("svpp-studio-{}.token", port);
#else
  std::filesystem::path dir;
  if (const char* base = std::getenv("XDG_RUNTIME_DIR"); base != nullptr && base[0] != '\0') {
    std::filesystem::path candidate(base);
    std::error_code dir_ec;
    if (std::filesystem::is_directory(candidate, dir_ec) && !dir_ec &&
        ::access(candidate.c_str(), R_OK | W_OK | X_OK) == 0) {
      dir = std::move(candidate);
    }
  }
  if (dir.empty()) {
    dir = std::filesystem::temp_directory_path(ec);
  }
  const std::filesystem::path tok_path =
      dir / fmt::format("svpp-studio-{}-{}.token", static_cast<uint64_t>(::getuid()), port);
#endif
  if (ec) {
    return std::string{};
  }
  std::ifstream in(tok_path, std::ios::binary);
  if (!in.is_open()) {
    return std::string{};
  }
  std::string tok;
  std::getline(in, tok);
  while (!tok.empty() && (tok.back() == '\r' || tok.back() == '\n' || tok.back() == ' ')) {
    tok.pop_back();
  }
  if (tok.find('\r') != std::string::npos || tok.find('\n') != std::string::npos) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "sv++ studio: malformed token file"));
  }
  return tok;
}

}  // namespace

std::optional<uint64_t> ParseU64(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  uint64_t v = 0;
  const char* begin = s.data();
  const char* end = s.data() + s.size();
  const auto [ptr, ec] = std::from_chars(begin, end, v, 10);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return v;
}

std::optional<std::pair<uint64_t, uint64_t>> ParseRange(std::string_view s) {
  const size_t colon = s.find(':');
  if (colon == std::string_view::npos) {
    return std::nullopt;
  }
  const auto lhs = ParseU64(s.substr(0, colon));
  const auto rhs = ParseU64(s.substr(colon + 1));
  if (!lhs.has_value() || !rhs.has_value()) {
    return std::nullopt;
  }
  return std::pair<uint64_t, uint64_t>{*lhs, *rhs};
}

std::string BuildRpcBody(std::string_view method, yyjson_mut_doc* doc, yyjson_mut_val* args_obj) {
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strncpy(doc, root, "method", method.data(), method.size());
  yyjson_mut_obj_add_val(doc, root, "args", args_obj != nullptr ? args_obj : yyjson_mut_obj(doc));
  return WriteMut(doc);
}

int EmitHttpResult(const svpp::Result<HttpResponse>& res) {
  if (!res.has_value()) {
    fmt::print(stderr, "{}\n", res.error().Format());
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  if (res->status < 200 || res->status >= 300) {
    fmt::print(stderr, "sv++ studio: HTTP {}: {}\n", res->status, res->body);
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  fmt::print("{}\n", res->body);
  return static_cast<int>(svpp::ExitCode::kOk);
}

svpp::Result<HttpResponse> PostLoopbackJson(uint16_t port, std::string_view path,
                                            std::string_view body) {
  if (port == 0u) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "sv++ studio: invalid port 0"));
  }
  SVPP_ASSIGN_OR_RETURN(const std::string token, ResolveStudioAuthToken(port));

#ifdef _WIN32
  static const bool wsa_ok = []() noexcept {
    WSADATA wsa{};
    return ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }();
  if (!wsa_ok) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kIo, "sv++ studio: WSAStartup failed"));
  }
  const SOCKET fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd == INVALID_SOCKET) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo,
        fmt::format("sv++ studio: socket() failed (err={})", ::WSAGetLastError())));
  }
  const DWORD timeout_ms = 10000;
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms),
                     sizeof(timeout_ms));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms),
                     sizeof(timeout_ms));
#else
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kIo,
                          fmt::format("sv++ studio: socket() failed: {}", std::strerror(errno))));
  }
#ifdef SO_NOSIGPIPE
  int nosig = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
  struct timeval tv{};
  tv.tv_sec = 10;
  tv.tv_usec = 0;
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
#ifdef _WIN32
    const int err = ::WSAGetLastError();
    ::closesocket(fd);
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo,
        fmt::format("sv++ studio: cannot connect to 127.0.0.1:{} (err={})", port, err)));
#else
    const int err = errno;
    ::close(fd);
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo,
        fmt::format("sv++ studio: cannot connect to 127.0.0.1:{} ({})", port, std::strerror(err))));
#endif
  }

  const std::string auth_hdr =
      token.empty() ? std::string{} : fmt::format("X-SVPP-Token: {}\r\n", token);
  const std::string req = fmt::format(
      "POST {} HTTP/1.1\r\n"
      "Host: 127.0.0.1:{}\r\n"
      "{}"
      "Content-Type: application/json\r\n"
      "Content-Length: {}\r\n"
      "Connection: close\r\n"
      "\r\n"
      "{}",
      path, port, auth_hdr, body.size(), body);

  size_t total_sent = 0;
  while (total_sent < req.size()) {
#ifdef _WIN32
    const int chunk = static_cast<int>(std::min<size_t>(req.size() - total_sent, 65536u));
    const int n = ::send(fd, req.data() + total_sent, chunk, kSendFlags);
    if (n == SOCKET_ERROR) {
      if (::WSAGetLastError() == WSAEINTR) {
        continue;
      }
      ::closesocket(fd);
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo, "sv++ studio: failed sending HTTP request"));
    }
    if (n == 0) {
      ::closesocket(fd);
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo, "sv++ studio: connection closed during send"));
    }
#else
    const ssize_t n = ::send(fd, req.data() + total_sent, req.size() - total_sent, kSendFlags);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ::close(fd);
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo, "sv++ studio: failed sending HTTP request"));
    }
    if (n == 0) {
      ::close(fd);
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo, "sv++ studio: connection closed during send"));
    }
#endif
    total_sent += static_cast<size_t>(n);
  }

  std::string raw;
  std::array<char, 4096> buf{};
  while (true) {
#ifdef _WIN32
    const int n = ::recv(fd, buf.data(), static_cast<int>(buf.size()), 0);
    if (n == SOCKET_ERROR) {
      if (::WSAGetLastError() == WSAEINTR) {
        continue;
      }
      break;
    }
#else
    const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
#endif
    if (n == 0) {
      break;
    }
    if (raw.size() + static_cast<size_t>(n) > kMaxStudioResponseBytes) {
#ifdef _WIN32
      ::closesocket(fd);
#else
      ::close(fd);
#endif
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo, "sv++ studio: HTTP response exceeded maximum size limit"));
    }
    raw.append(buf.data(), static_cast<size_t>(n));
  }
#ifdef _WIN32
  ::closesocket(fd);
#else
  ::close(fd);
#endif

  const size_t hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == std::string::npos) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kIo, "sv++ studio: malformed HTTP response"));
  }
  const std::string_view header_block(raw.data(), hdr_end);
  const size_t status_line_end = header_block.find("\r\n");
  const std::string_view status_line = (status_line_end == std::string_view::npos)
                                           ? header_block
                                           : header_block.substr(0, status_line_end);
  int status_code = 0;
  const size_t sp1 = status_line.find(' ');
  if (sp1 != std::string_view::npos) {
    const std::string_view after_sp1 = status_line.substr(sp1 + 1);
    const size_t sp2 = after_sp1.find(' ');
    const std::string_view code_sv =
        (sp2 == std::string_view::npos) ? after_sp1 : after_sp1.substr(0, sp2);
    if (const auto parsed = ParseU64(code_sv); parsed.has_value()) {
      status_code = static_cast<int>(*parsed);
    }
  }

  HttpResponse resp;
  resp.status = status_code;
  resp.body = raw.substr(hdr_end + 4);
  return resp;
}

}  // namespace studio_detail

namespace {

void PrintStudioHelp() {
  fmt::print(
      "Usage:\n"
      "  sv++ studio [--port <N>] [--json] <subcommand> [args...]\n"
      "\n"
      "Options:\n"
      "  --port <N>    Loopback Studio HTTP port (default: $SVPP_STUDIO_PORT or 7474)\n"
      "  --json        Emit raw JSON response (default for structured endpoints)\n"
      "  -h, --help    Show this help message\n"
      "\n"
      "Subcommands:\n"
      "  status                                    Query live workspace & sim summary\n"
      "  open <file.sv|trace.vcd|trace.fst>        Load a source or waveform file\n"
      "  add-signals <sig...> [--recursive]        Add signals or scope to waveform\n"
      "  remove-signals <sig...>                   Remove signals from waveform\n"
      "  color <sig> <preset>                      Set signal track color (green|cyan|amber|...)\n"
      "  cursor <t> [--c2 <t2>] [--zoom <s:e>]     Move primary/secondary cursors\n"
      "  zoom <fit|s:e>                            Zoom waveform to fit or [s, e]\n"
      "  sim <reset|step-delta|step-time|run|run-end|stop> [--ticks N]\n"
      "                                            Control live simulation kernel\n"
      "  reload                                    Hot-reload workspace preserving "
      "signals/cursors\n"
      "  loads <sig> [--time T]                    Trace active downstream loads\n"
      "  diagram arrow <s1@t1> <s2@t2> [--style spline|ortho|straight|span] [--label L] [--color "
      "C]\n"
      "  diagram ref-clock <sig|off> [--edge posedge|negedge]\n"
      "  diagram fold <t0:t1> [--label L] | diagram unfold [id|all]\n"
      "  diagram group <id> <name> [--parent P] [--signals s1,s2] [--color C]\n"
      "  diagram causal <on|off> | diagram patch '<json>' | diagram clear | diagram get\n"
      "  wcp '<json>'                              Send raw WCP v0 JSON command to /api/wcp\n");
}

}  // namespace

int HandleStudioSubcommand(int argc, char** argv) {
  using studio_detail::BuildRpcBody;
  using studio_detail::EmitHttpResult;
  using studio_detail::HandleStudioDiagramCommand;
  using studio_detail::ParseRange;
  using studio_detail::ParseU64;
  using studio_detail::PostLoopbackJson;

  uint16_t port = 7474u;
  if (const char* env_port = std::getenv("SVPP_STUDIO_PORT");
      env_port != nullptr && env_port[0] != '\0') {
    const auto parsed = ParseU64(env_port);
    if (!parsed.has_value() || *parsed == 0u || *parsed > 65535u) {
      fmt::print(stderr, "error: invalid SVPP_STUDIO_PORT '{}' (expected 1..65535)\n", env_port);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    port = static_cast<uint16_t>(*parsed);
  }

  std::vector<std::string_view> pos;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--port" || arg == "-p") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "error: missing argument for option '{}'\n", arg);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      const auto p = ParseU64(argv[++i]);
      if (!p.has_value() || *p == 0 || *p > 65535u) {
        fmt::print(stderr, "error: invalid --port '{}'\n", argv[i]);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      port = static_cast<uint16_t>(*p);
      continue;
    }
    if (arg == "--json") {
      continue;
    }
    if (arg == "-h" || arg == "--help") {
      PrintStudioHelp();
      return static_cast<int>(svpp::ExitCode::kOk);
    }
    pos.push_back(arg);
  }

  if (pos.empty()) {
    PrintStudioHelp();
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  const std::string_view cmd = pos[0];

  if (cmd == "status") {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    const std::string body = BuildRpcBody("get_workspace_summary", doc, yyjson_mut_obj(doc));
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }

  if (cmd == "open") {
    if (pos.size() < 2) {
      fmt::print(stderr, "usage: sv++ studio open <path>\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    std::error_code ec;
    std::filesystem::path p(pos[1]);
    if (std::filesystem::exists(p, ec) && !ec) {
      const auto canon = std::filesystem::canonical(p, ec);
      if (!ec) {
        p = canon;
      }
    }
    const std::string path_str = p.string();
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, args, "path", path_str.data(), path_str.size());
    const std::string body = BuildRpcBody("open_file", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }

  if (cmd == "add-signals") {
    bool recursive = false;
    std::vector<std::string_view> sigs;
    for (size_t i = 1; i < pos.size(); ++i) {
      if (pos[i] == "--recursive" || pos[i] == "-r") {
        recursive = true;
      } else {
        sigs.push_back(pos[i]);
      }
    }
    if (sigs.empty()) {
      fmt::print(stderr, "usage: sv++ studio add-signals <sig...> [--recursive]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "command");
    yyjson_mut_obj_add_str(doc, root, "command", "add_items");
    yyjson_mut_obj_add_bool(doc, root, "recursive", recursive);
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (const auto s : sigs) {
      yyjson_mut_arr_add_strncpy(doc, arr, s.data(), s.size());
    }
    yyjson_mut_obj_add_val(doc, root, "items", arr);
    return EmitHttpResult(PostLoopbackJson(port, "/api/wcp", WriteMut(doc)));
  }

  if (cmd == "remove-signals") {
    if (pos.size() < 2) {
      fmt::print(stderr, "usage: sv++ studio remove-signals <sig...>\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "command");
    yyjson_mut_obj_add_str(doc, root, "command", "remove_items");
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 1; i < pos.size(); ++i) {
      yyjson_mut_arr_add_strncpy(doc, arr, pos[i].data(), pos[i].size());
    }
    yyjson_mut_obj_add_val(doc, root, "ids", arr);
    return EmitHttpResult(PostLoopbackJson(port, "/api/wcp", WriteMut(doc)));
  }

  if (cmd == "color") {
    if (pos.size() < 3) {
      fmt::print(stderr, "usage: sv++ studio color <signal> <preset>\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "command");
    yyjson_mut_obj_add_str(doc, root, "command", "set_item_color");
    yyjson_mut_obj_add_strncpy(doc, root, "id", pos[1].data(), pos[1].size());
    yyjson_mut_obj_add_strncpy(doc, root, "color", pos[2].data(), pos[2].size());
    return EmitHttpResult(PostLoopbackJson(port, "/api/wcp", WriteMut(doc)));
  }

  if (cmd == "cursor") {
    if (pos.size() < 2) {
      fmt::print(stderr, "usage: sv++ studio cursor <t> [--c2 <t2>] [--zoom <s:e>]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    const auto ts = ParseU64(pos[1]);
    if (!ts.has_value()) {
      fmt::print(stderr, "error: invalid cursor timestamp '{}'\n", pos[1]);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    std::optional<uint64_t> c2;
    std::optional<std::pair<uint64_t, uint64_t>> zoom_range;
    for (size_t i = 2; i < pos.size(); ++i) {
      if (pos[i] == "--c2") {
        if (i + 1 >= pos.size()) {
          fmt::print(stderr, "error: missing argument for '--c2'\n");
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        c2 = ParseU64(pos[++i]);
        if (!c2.has_value()) {
          fmt::print(stderr, "error: invalid --c2 value '{}'\n", pos[i]);
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
      } else if (pos[i] == "--zoom") {
        if (i + 1 >= pos.size()) {
          fmt::print(stderr, "error: missing argument for '--zoom'\n");
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        zoom_range = ParseRange(pos[++i]);
        if (!zoom_range.has_value()) {
          fmt::print(stderr, "error: invalid --zoom range '{}' (expected s:e)\n", pos[i]);
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
      }
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "command");
    yyjson_mut_obj_add_str(doc, root, "command", "cursor_set");
    yyjson_mut_obj_add_uint(doc, root, "timestamp", *ts);
    if (c2.has_value()) {
      yyjson_mut_obj_add_uint(doc, root, "secondary", *c2);
    }
    const auto cur_res = PostLoopbackJson(port, "/api/wcp", WriteMut(doc));
    if (!cur_res.has_value() || cur_res->status < 200 || cur_res->status >= 300) {
      return EmitHttpResult(cur_res);
    }
    if (zoom_range.has_value()) {
      yyjson_mut_doc* zdoc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* zroot = yyjson_mut_obj(zdoc);
      yyjson_mut_doc_set_root(zdoc, zroot);
      yyjson_mut_obj_add_str(zdoc, zroot, "type", "command");
      yyjson_mut_obj_add_str(zdoc, zroot, "command", "focus_range");
      yyjson_mut_obj_add_uint(zdoc, zroot, "start", zoom_range->first);
      yyjson_mut_obj_add_uint(zdoc, zroot, "end", zoom_range->second);
      return EmitHttpResult(PostLoopbackJson(port, "/api/wcp", WriteMut(zdoc)));
    }
    return EmitHttpResult(cur_res);
  }

  if (cmd == "zoom") {
    if (pos.size() < 2) {
      fmt::print(stderr, "usage: sv++ studio zoom <fit|s:e>\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "command");
    if (pos[1] == "fit") {
      yyjson_mut_obj_add_str(doc, root, "command", "zoom_to_fit");
    } else {
      const auto r = ParseRange(pos[1]);
      if (!r.has_value()) {
        yyjson_mut_doc_free(doc);
        fmt::print(stderr, "error: invalid zoom target '{}' (expected 'fit' or 'start:end')\n",
                   pos[1]);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      yyjson_mut_obj_add_str(doc, root, "command", "focus_range");
      yyjson_mut_obj_add_uint(doc, root, "start", r->first);
      yyjson_mut_obj_add_uint(doc, root, "end", r->second);
    }
    return EmitHttpResult(PostLoopbackJson(port, "/api/wcp", WriteMut(doc)));
  }

  if (cmd == "sim") {
    if (pos.size() < 2) {
      fmt::print(
          stderr,
          "usage: sv++ studio sim <reset|step-delta|step-time|run|run-end|stop> [--ticks N]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    std::string_view action;
    if (pos[1] == "reset") {
      action = "reset";
    } else if (pos[1] == "step-delta") {
      action = "step_delta";
    } else if (pos[1] == "step-time") {
      action = "step_time";
    } else if (pos[1] == "run") {
      action = "run_ticks";
    } else if (pos[1] == "run-end") {
      action = "run_to_end";
    } else if (pos[1] == "stop") {
      action = "stop";
    } else {
      fmt::print(stderr, "error: unknown sim action '{}'\n", pos[1]);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    uint64_t ticks = 50;
    for (size_t i = 2; i < pos.size(); ++i) {
      if (pos[i] == "--ticks") {
        if (i + 1 >= pos.size()) {
          fmt::print(stderr, "error: missing argument for '--ticks'\n");
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        const auto parsed = ParseU64(pos[++i]);
        if (!parsed.has_value()) {
          fmt::print(stderr, "error: invalid --ticks '{}'\n", pos[i]);
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        ticks = *parsed;
      }
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, args, "action", action.data(), action.size());
    yyjson_mut_obj_add_uint(doc, args, "ticks", ticks);
    const std::string body = BuildRpcBody("sim_control", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }

  if (cmd == "reload") {
    return EmitHttpResult(
        PostLoopbackJson(port, "/api/wcp", R"({"type":"command","command":"reload"})"));
  }

  if (cmd == "loads") {
    if (pos.size() < 2) {
      fmt::print(stderr, "usage: sv++ studio loads <signal> [--time T]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    std::optional<uint64_t> q_time;
    for (size_t i = 2; i < pos.size(); ++i) {
      if (pos[i] == "--time") {
        if (i + 1 >= pos.size()) {
          fmt::print(stderr, "error: missing argument for '--time'\n");
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        q_time = ParseU64(pos[++i]);
        if (!q_time.has_value()) {
          fmt::print(stderr, "error: invalid --time '{}'\n", pos[i]);
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
      }
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, args, "signal", pos[1].data(), pos[1].size());
    if (q_time.has_value()) {
      yyjson_mut_obj_add_uint(doc, args, "time", *q_time);
    }
    const std::string body = BuildRpcBody("trace_active_loads", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }

  if (cmd == "rewind") {
    if (pos.size() < 2) {
      fmt::print(stderr, "usage: sv++ studio rewind <time>\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    const auto ts = ParseU64(pos[1]);
    if (!ts.has_value()) {
      fmt::print(stderr, "error: invalid rewind timestamp '{}'\n", pos[1]);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, args, "time", *ts);
    const std::string body = BuildRpcBody("sim_rewind", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }

  if (cmd == "uvm") {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    const std::string body = BuildRpcBody("get_uvm_report", doc, yyjson_mut_obj(doc));
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }

  if (cmd == "diagram") {
    return HandleStudioDiagramCommand(port, pos);
  }

  if (cmd == "wcp") {
    if (pos.size() < 2) {
      fmt::print(stderr, "usage: sv++ studio wcp '<json>'\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    return EmitHttpResult(PostLoopbackJson(port, "/api/wcp", pos[1]));
  }

  fmt::print(stderr, "error: unknown 'sv++ studio' subcommand '{}'\n", cmd);
  return static_cast<int>(svpp::ExitCode::kUsage);
}

}  // namespace svpp::cli
