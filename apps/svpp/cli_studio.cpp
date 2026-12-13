// =============================================================================
// apps/svpp/cli_studio.cpp — Remote CLI Control for Live SV++ Studio (`sv++ studio`)
// =============================================================================
// Drives a running loopback SV++ Studio host (`127.0.0.1:<port>`) over HTTP/1.1
// via `/api/rpc` and WCP v0 (`/api/wcp`) without requiring any external HTTP
// client library.
// =============================================================================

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
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"

namespace svpp::cli {

namespace {

constexpr uint16_t kDefaultStudioPort = 7474;

std::optional<uint64_t> ParseU64(std::string_view s);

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

struct HttpResponse {
  int status = 0;
  std::string body;
};

std::string ResolveStudioAuthToken(uint16_t port) {
  if (const char* env_tok = std::getenv("SVPP_STUDIO_TOKEN");
      env_tok != nullptr && env_tok[0] != '\0') {
    return env_tok;
  }
  std::error_code ec;
#ifdef _WIN32
  const char* base = std::getenv("LOCALAPPDATA");
  const std::filesystem::path dir = (base != nullptr && base[0] != '\0')
                                        ? (std::filesystem::path(base) / "SVpp")
                                        : std::filesystem::temp_directory_path(ec);
  const std::filesystem::path tok_path = dir / fmt::format("svpp-studio-{}.token", port);
#else
  const char* base = std::getenv("XDG_RUNTIME_DIR");
  const std::filesystem::path dir = (base != nullptr && base[0] != '\0')
                                        ? std::filesystem::path(base)
                                        : std::filesystem::temp_directory_path(ec);
  const std::filesystem::path tok_path =
      dir / fmt::format("svpp-studio-{}-{}.token", static_cast<uint64_t>(::getuid()), port);
#endif
  std::ifstream in(tok_path, std::ios::binary);
  if (!in.is_open()) {
    return {};
  }
  std::string tok;
  std::getline(in, tok);
  while (!tok.empty() && (tok.back() == '\r' || tok.back() == '\n' || tok.back() == ' ')) {
    tok.pop_back();
  }
  return tok;
}

svpp::Result<HttpResponse> PostLoopbackJson(uint16_t port, std::string_view path,
                                            std::string_view body) {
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

  const std::string token = ResolveStudioAuthToken(port);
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
    const int n = ::send(fd, req.data() + total_sent, chunk, 0);
    if (n <= 0) {
      ::closesocket(fd);
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo, "sv++ studio: failed sending HTTP request"));
    }
#else
    const ssize_t n = ::send(fd, req.data() + total_sent, req.size() - total_sent, 0);
    if (n <= 0) {
      ::close(fd);
      return std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kIo, "sv++ studio: failed sending HTTP request"));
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
  int status_code = 0;
  const size_t sp1 = header_block.find(' ');
  if (sp1 != std::string_view::npos) {
    const std::string_view after_sp1 = header_block.substr(sp1 + 1);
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

std::optional<uint64_t> ParseU64(std::string_view s) {
  if (s.empty()) {
    return std::nullopt;
  }
  uint64_t v = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    v = v * 10u + static_cast<uint64_t>(c - '0');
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

}  // namespace

int HandleStudioSubcommand(int argc, char** argv) {
  uint16_t port = kDefaultStudioPort;
  if (const char* env_port = std::getenv("SVPP_STUDIO_PORT");
      env_port != nullptr && env_port[0] != '\0') {
    if (const auto parsed = ParseU64(env_port); parsed.has_value() && *parsed <= 65535u) {
      port = static_cast<uint16_t>(*parsed);
    }
  }

  std::vector<std::string_view> pos;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if ((arg == "--port" || arg == "-p") && i + 1 < argc) {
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
    if (std::filesystem::exists(p, ec)) {
      p = std::filesystem::canonical(p, ec);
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
      if (pos[i] == "--c2" && i + 1 < pos.size()) {
        c2 = ParseU64(pos[++i]);
        if (!c2.has_value()) {
          fmt::print(stderr, "error: invalid --c2 value '{}'\n", pos[i]);
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
      } else if (pos[i] == "--zoom" && i + 1 < pos.size()) {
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
      if (pos[i] == "--ticks" && i + 1 < pos.size()) {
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
      if (pos[i] == "--time" && i + 1 < pos.size()) {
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
    if (pos.size() < 2) {
      fmt::print(stderr,
                 "usage: sv++ studio diagram "
                 "<arrow|ref-clock|fold|unfold|group|causal|patch|clear|get> ...\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    const std::string_view sub = pos[1];
    if (sub == "get") {
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      const std::string body = BuildRpcBody("get_wave_diagram", doc, yyjson_mut_obj(doc));
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    if (sub == "clear") {
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* args = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, args, "op", "clear");
      const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    if (sub == "patch") {
      if (pos.size() < 3) {
        fmt::print(stderr, "usage: sv++ studio diagram patch '<json>' | --file <path.json>\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      std::string raw_json(pos[2]);
      if (raw_json == "--file") {
        if (pos.size() < 4) {
          fmt::print(stderr, "usage: sv++ studio diagram patch --file <path.json>\n");
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        std::ifstream fin{std::string(pos[3])};
        if (!fin.is_open()) {
          fmt::print(stderr, "error: failed to read '{}'\n", pos[3]);
          return static_cast<int>(svpp::ExitCode::kUsage);
        }
        std::ostringstream ss;
        ss << fin.rdbuf();
        raw_json = ss.str();
      }
      const std::string body =
          fmt::format(R"({{"method":"apply_wave_diagram","args":{}}})", raw_json);
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    if (sub == "causal") {
      if (pos.size() < 3 || (pos[2] != "on" && pos[2] != "off")) {
        fmt::print(stderr, "usage: sv++ studio diagram causal <on|off>\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* args = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, args, "op", "merge");
      yyjson_mut_obj_add_bool(doc, args, "showCausalArrows", pos[2] == "on");
      const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    if (sub == "ref-clock") {
      if (pos.size() < 3) {
        fmt::print(stderr,
                   "usage: sv++ studio diagram ref-clock <sig|off> [--edge posedge|negedge]\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      std::string_view edge = "posedge";
      for (size_t k = 3; k + 1 < pos.size(); ++k) {
        if (pos[k] == "--edge") {
          edge = pos[++k];
        }
      }
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* args = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, args, "op", "merge");
      if (pos[2] == "off" || pos[2] == "none" || pos[2] == "clear") {
        yyjson_mut_obj_add_null(doc, args, "refClock");
      } else {
        yyjson_mut_val* rc = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strncpy(doc, rc, "signal", pos[2].data(), pos[2].size());
        yyjson_mut_obj_add_strncpy(doc, rc, "edge", edge.data(), edge.size());
        yyjson_mut_obj_add_bool(doc, rc, "showEdgeArrows", true);
        yyjson_mut_obj_add_bool(doc, rc, "showCycleRuler", true);
        yyjson_mut_obj_add_val(doc, args, "refClock", rc);
      }
      const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    if (sub == "fold") {
      if (pos.size() < 3) {
        fmt::print(stderr, "usage: sv++ studio diagram fold <t0:t1> [--label L] [--id ID]\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      const auto colon = pos[2].find(':');
      if (colon == std::string_view::npos) {
        fmt::print(stderr, "error: expected <t0:t1> range, got '{}'\n", pos[2]);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      const auto t0 = ParseU64(pos[2].substr(0, colon));
      const auto t1 = ParseU64(pos[2].substr(colon + 1));
      if (!t0.has_value() || !t1.has_value()) {
        fmt::print(stderr, "error: invalid fold range '{}'\n", pos[2]);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      std::string_view label;
      std::string id = fmt::format("fold-{}-{}", *t0, *t1);
      for (size_t k = 3; k + 1 < pos.size(); ++k) {
        if (pos[k] == "--label") {
          label = pos[++k];
        } else if (pos[k] == "--id") {
          id = std::string(pos[++k]);
        }
      }
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* args = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, args, "op", "merge");
      yyjson_mut_val* arr = yyjson_mut_arr(doc);
      yyjson_mut_val* f = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, f, "id", id.data(), id.size());
      yyjson_mut_obj_add_uint(doc, f, "tStart", *t0);
      yyjson_mut_obj_add_uint(doc, f, "tEnd", *t1);
      if (!label.empty()) {
        yyjson_mut_obj_add_strncpy(doc, f, "label", label.data(), label.size());
      }
      yyjson_mut_arr_append(arr, f);
      yyjson_mut_obj_add_val(doc, args, "timeFolds", arr);
      const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    if (sub == "unfold") {
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* args = yyjson_mut_obj(doc);
      if (pos.size() >= 3 && pos[2] != "all") {
        yyjson_mut_obj_add_str(doc, args, "op", "merge");
        yyjson_mut_val* arr = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_strncpy(doc, arr, pos[2].data(), pos[2].size());
        yyjson_mut_obj_add_val(doc, args, "removeTimeFolds", arr);
      } else {
        yyjson_mut_obj_add_str(doc, args, "op", "merge");
        yyjson_mut_obj_add_val(doc, args, "removeTimeFolds", yyjson_mut_arr(doc));
        yyjson_mut_obj_add_val(doc, args, "timeFolds", yyjson_mut_arr(doc));
      }
      const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    if (sub == "arrow") {
      if (pos.size() < 4) {
        fmt::print(stderr,
                   "usage: sv++ studio diagram arrow <sig1@t1> <sig2@t2> [--style "
                   "spline|ortho|straight|span] [--label L] [--color C] [--id ID]\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      auto parse_ep = [](std::string_view spec) -> std::optional<std::pair<std::string, uint64_t>> {
        const auto at = spec.rfind('@');
        if (at == std::string_view::npos || at == 0 || at + 1 >= spec.size()) {
          return std::nullopt;
        }
        const auto t = ParseU64(spec.substr(at + 1));
        if (!t.has_value()) {
          return std::nullopt;
        }
        return std::make_pair(std::string(spec.substr(0, at)), *t);
      };
      const auto ep1 = parse_ep(pos[2]);
      const auto ep2 = parse_ep(pos[3]);
      if (!ep1.has_value() || !ep2.has_value()) {
        fmt::print(stderr, "error: expected <signal@time> endpoints, got '{}' '{}'\n", pos[2],
                   pos[3]);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      std::string_view style = "spline";
      std::string_view label;
      std::string_view color = "indigo";
      std::string id =
          fmt::format("rel-{}-{}-{}-{}", ep1->first, ep1->second, ep2->first, ep2->second);
      for (size_t k = 4; k + 1 < pos.size(); ++k) {
        if (pos[k] == "--style") {
          style = pos[++k];
        } else if (pos[k] == "--label") {
          label = pos[++k];
        } else if (pos[k] == "--color") {
          color = pos[++k];
        } else if (pos[k] == "--id") {
          id = std::string(pos[++k]);
        }
      }
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* args = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, args, "op", "merge");
      yyjson_mut_val* arr = yyjson_mut_arr(doc);
      yyjson_mut_val* r = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, r, "id", id.data(), id.size());
      yyjson_mut_obj_add_strncpy(doc, r, "fromSignal", ep1->first.data(), ep1->first.size());
      yyjson_mut_obj_add_uint(doc, r, "fromTime", ep1->second);
      yyjson_mut_obj_add_strncpy(doc, r, "toSignal", ep2->first.data(), ep2->first.size());
      yyjson_mut_obj_add_uint(doc, r, "toTime", ep2->second);
      yyjson_mut_obj_add_strncpy(doc, r, "style", style.data(), style.size());
      yyjson_mut_obj_add_strncpy(doc, r, "color", color.data(), color.size());
      yyjson_mut_obj_add_str(doc, r, "source", "mcp");
      if (!label.empty()) {
        yyjson_mut_obj_add_strncpy(doc, r, "label", label.data(), label.size());
      }
      yyjson_mut_arr_append(arr, r);
      yyjson_mut_obj_add_val(doc, args, "relations", arr);
      const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    if (sub == "group") {
      if (pos.size() < 4) {
        fmt::print(stderr,
                   "usage: sv++ studio diagram group <id> <name> [--parent P] [--signals s1,s2] "
                   "[--color C]\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      const std::string_view gid = pos[2];
      const std::string_view gname = pos[3];
      std::string_view parent;
      std::string_view color;
      std::vector<std::string_view> sigs;
      for (size_t k = 4; k + 1 < pos.size(); ++k) {
        if (pos[k] == "--parent") {
          parent = pos[++k];
        } else if (pos[k] == "--color") {
          color = pos[++k];
        } else if (pos[k] == "--signals") {
          const std::string_view raw = pos[++k];
          size_t start = 0;
          while (start <= raw.size()) {
            const size_t comma = raw.find(',', start);
            const std::string_view item = raw.substr(
                start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
            if (!item.empty()) {
              sigs.push_back(item);
            }
            if (comma == std::string_view::npos) {
              break;
            }
            start = comma + 1;
          }
        }
      }
      yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
      yyjson_mut_val* args = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, args, "op", "merge");
      yyjson_mut_val* garr = yyjson_mut_arr(doc);
      yyjson_mut_val* g = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, g, "id", gid.data(), gid.size());
      yyjson_mut_obj_add_strncpy(doc, g, "name", gname.data(), gname.size());
      yyjson_mut_obj_add_bool(doc, g, "collapsed", false);
      if (!parent.empty()) {
        yyjson_mut_obj_add_strncpy(doc, g, "parentId", parent.data(), parent.size());
      }
      if (!color.empty()) {
        yyjson_mut_obj_add_strncpy(doc, g, "color", color.data(), color.size());
      }
      yyjson_mut_arr_append(garr, g);
      yyjson_mut_obj_add_val(doc, args, "groups", garr);
      if (!sigs.empty()) {
        yyjson_mut_val* sarr = yyjson_mut_arr(doc);
        yyjson_mut_val* cfgs = yyjson_mut_obj(doc);
        for (const std::string_view s : sigs) {
          yyjson_mut_arr_add_strncpy(doc, sarr, s.data(), s.size());
          yyjson_mut_val* sc = yyjson_mut_obj(doc);
          yyjson_mut_obj_add_strncpy(doc, sc, "groupId", gid.data(), gid.size());
          if (!color.empty()) {
            yyjson_mut_obj_add_strncpy(doc, sc, "color", color.data(), color.size());
          }
          yyjson_mut_obj_add(cfgs, yyjson_mut_strncpy(doc, s.data(), s.size()), sc);
        }
        yyjson_mut_obj_add_val(doc, args, "signals", sarr);
        yyjson_mut_obj_add_val(doc, args, "signalConfigs", cfgs);
      }
      const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
      return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
    }
    fmt::print(stderr, "error: unknown 'sv++ studio diagram' subcommand '{}'\n", sub);
    return static_cast<int>(svpp::ExitCode::kUsage);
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
