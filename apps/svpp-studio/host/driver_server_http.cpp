// =============================================================================
// driver_server_http.cpp — HTTP, Socket & Auth Token Helpers for DriverServer
// =============================================================================

#include "driver_server_http.hpp"

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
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
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <utility>

namespace svpp::studio::driver_detail {

namespace {

constexpr int kSendFlags =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#else
    0;
#endif

#ifdef _WIN32
bool EnsureWinsock() noexcept {
  static const bool ok = []() noexcept {
    WSADATA wsa{};
    return ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }();
  return ok;
}
#endif

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view TrimAsciiWs(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1u);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1u);
  }
  return s;
}

}  // namespace

std::string_view GuessMimeType(const std::filesystem::path& p) {
  const std::string ext = p.extension().string();
  if (ext == ".html") {
    return "text/html; charset=utf-8";
  }
  if (ext == ".js" || ext == ".mjs") {
    return "application/javascript; charset=utf-8";
  }
  if (ext == ".css") {
    return "text/css; charset=utf-8";
  }
  if (ext == ".svg") {
    return "image/svg+xml";
  }
  if (ext == ".png") {
    return "image/png";
  }
  if (ext == ".json") {
    return "application/json; charset=utf-8";
  }
  return "application/octet-stream";
}

void CloseSocketHandle(SocketHandle fd) noexcept {
  if (fd == kInvalidSocketHandle) {
    return;
  }
#ifdef _WIN32
  ::closesocket(ToWinSocket(fd));
#else
  ::close(fd);
#endif
}

bool SendAll(SocketHandle fd, std::string_view data) {
  size_t sent = 0;
  while (sent < data.size()) {
#ifdef _WIN32
    const int chunk = static_cast<int>(std::min<size_t>(data.size() - sent, 65536u));
    const int n = ::send(ToWinSocket(fd), data.data() + sent, chunk, kSendFlags);
    if (n == SOCKET_ERROR) {
      if (::WSAGetLastError() == WSAEINTR) {
        continue;
      }
      return false;
    }
#else
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, kSendFlags);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
#endif
    if (n == 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

std::string MakeErrorJson(std::string_view msg) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strncpy(doc, root, "error", msg.data(), msg.size());
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : R"({"error":"internal"})", raw != nullptr ? len : 20u);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::string GenerateAuthTokenHex() {
  std::array<uint8_t, 32> raw{};
#ifdef __APPLE__
  ::arc4random_buf(raw.data(), raw.size());
#elif defined(_WIN32)
  std::random_device rd;
  for (size_t i = 0; i < raw.size(); i += 4u) {
    const uint32_t v = rd();
    raw[i] = static_cast<uint8_t>(v & 0xFFu);
    raw[i + 1u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    raw[i + 2u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    raw[i + 3u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
  }
#else
  bool got_os_rand = false;
  const int rfd = ::open("/dev/urandom", O_RDONLY);
  if (rfd >= 0) {
    size_t got = 0u;
    while (got < raw.size()) {
      const ssize_t n = ::read(rfd, raw.data() + got, raw.size() - got);
      if (n <= 0) {
        break;
      }
      got += static_cast<size_t>(n);
    }
    ::close(rfd);
    got_os_rand = (got == raw.size());
  }
  if (!got_os_rand) {
    std::random_device rd;
    for (size_t i = 0; i < raw.size(); i += 4u) {
      const uint32_t v = rd();
      raw[i] = static_cast<uint8_t>(v & 0xFFu);
      raw[i + 1u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
      raw[i + 2u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
      raw[i + 3u] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
    }
  }
#endif
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(raw.size() * 2u);
  for (uint8_t b : raw) {
    out.push_back(kHex[b >> 4u]);
    out.push_back(kHex[b & 0x0Fu]);
  }
  return out;
}

std::filesystem::path ResolveTokenFilePathForPort(uint16_t port) {
  std::error_code ec;
#ifdef _WIN32
  const char* base = std::getenv("LOCALAPPDATA");
  std::filesystem::path dir = (base != nullptr && base[0] != '\0')
                                  ? (std::filesystem::path(base) / "SVpp")
                                  : std::filesystem::temp_directory_path(ec);
  if (ec || dir.empty()) {
    return {};
  }
  std::filesystem::create_directories(dir, ec);
  return dir / fmt::format("svpp-studio-{}.token", port);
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
  if (ec || dir.empty()) {
    return {};
  }
  return dir / fmt::format("svpp-studio-{}-{}.token", static_cast<uint64_t>(::getuid()), port);
#endif
}

void WritePrivateTokenFile(const std::filesystem::path& path, std::string_view token) {
  if (path.empty()) {
    return;
  }
#ifdef _WIN32
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (out.is_open()) {
    out.write(token.data(), static_cast<std::streamsize>(token.size()));
  }
#else
  std::error_code ec;
  std::filesystem::remove(path, ec);
  int flags = O_WRONLY | O_CREAT | O_EXCL | O_TRUNC;
#ifdef O_NOFOLLOW
  flags |= O_NOFOLLOW;
#endif
  const int fd = ::open(path.c_str(), flags, 0600);
  if (fd >= 0) {
    size_t written = 0u;
    while (written < token.size()) {
      const ssize_t n = ::write(fd, token.data() + written, token.size() - written);
      if (n <= 0) {
        break;
      }
      written += static_cast<size_t>(n);
    }
    ::close(fd);
  }
#endif
}

bool ConstantTimeEquals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  unsigned int diff = 0u;
  for (size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned int>(static_cast<unsigned char>(a[i])) ^
            static_cast<unsigned int>(static_cast<unsigned char>(b[i]));
  }
  return diff == 0u;
}

std::optional<std::string_view> FindHeaderValue(std::string_view headers,
                                                std::string_view name_lower) {
  size_t pos = headers.find("\r\n");
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }
  pos += 2u;
  while (pos < headers.size()) {
    const size_t eol = headers.find("\r\n", pos);
    const std::string_view line =
        (eol == std::string_view::npos) ? headers.substr(pos) : headers.substr(pos, eol - pos);
    if (const size_t colon = line.find(':'); colon != std::string_view::npos) {
      if (ToLowerAscii(line.substr(0, colon)) == name_lower) {
        return TrimAsciiWs(line.substr(colon + 1u));
      }
    }
    if (eol == std::string_view::npos) {
      break;
    }
    pos = eol + 2u;
  }
  return std::nullopt;
}

bool IsLoopbackHostHeader(std::string_view host, uint16_t bound_port) {
  const std::string h = ToLowerAscii(TrimAsciiWs(host));
  const std::string p = std::to_string(bound_port);
  return h == "127.0.0.1" || h == "localhost" || h == "[::1]" || h == ("127.0.0.1:" + p) ||
         h == ("localhost:" + p) || h == ("[::1]:" + p);
}

bool IsAllowedOrigin(std::string_view origin, uint16_t bound_port) {
  const std::string o = ToLowerAscii(TrimAsciiWs(origin));
  const std::string p = std::to_string(bound_port);
  return o == ("http://127.0.0.1:" + p) || o == ("http://localhost:" + p) ||
         o == ("http://[::1]:" + p);
}

bool IsJsonContentType(std::string_view ct) {
  const size_t semi = ct.find(';');
  const std::string_view media = (semi == std::string_view::npos) ? ct : ct.substr(0, semi);
  return ToLowerAscii(TrimAsciiWs(media)) == "application/json";
}

std::optional<std::string_view> ExtractAuthTokenFromHeaders(std::string_view headers) {
  if (const auto tok = FindHeaderValue(headers, "x-svpp-token"); tok.has_value() && !tok->empty()) {
    return tok;
  }
  if (const auto auth = FindHeaderValue(headers, "authorization");
      auth.has_value() && auth->size() > 7u) {
    if (ToLowerAscii(auth->substr(0, 7u)) == "bearer ") {
      const std::string_view tok = TrimAsciiWs(auth->substr(7u));
      if (!tok.empty()) {
        return tok;
      }
    }
  }
  return std::nullopt;
}

std::optional<std::string_view> ExtractQueryParam(std::string_view query, std::string_view key) {
  size_t pos = 0u;
  while (pos < query.size()) {
    const size_t amp = query.find('&', pos);
    const std::string_view pair =
        (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
    if (const size_t eq = pair.find('='); eq != std::string_view::npos) {
      if (pair.substr(0, eq) == key) {
        return pair.substr(eq + 1u);
      }
    }
    if (amp == std::string_view::npos) {
      break;
    }
    pos = amp + 1u;
  }
  return std::nullopt;
}

std::string InjectAuthTokenIntoHtml(std::string html, std::string_view token) {
  const std::string script =
      fmt::format("<script>window.__SVPP_AUTH_TOKEN__=\"{}\";</script>", token);
  if (const size_t pos = html.find("</head>"); pos != std::string::npos) {
    html.insert(pos, script);
    return html;
  }
  if (const size_t pos = html.find("<body"); pos != std::string::npos) {
    html.insert(pos, script);
    return html;
  }
  return script + html;
}

void SendHttpResponse(SocketHandle fd, std::string_view status, std::string_view content_type,
                      std::string_view body, std::string_view allowed_origin,
                      std::string_view extra_headers) {
  std::string cors_headers;
  if (!allowed_origin.empty()) {
    cors_headers = fmt::format(
        "Access-Control-Allow-Origin: {}\r\n"
        "Access-Control-Allow-Headers: Content-Type, Authorization, X-SVPP-Token\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Vary: Origin\r\n",
        allowed_origin);
  }
  const std::string header = fmt::format(
      "HTTP/1.1 {}\r\n"
      "Content-Type: {}\r\n"
      "Content-Length: {}\r\n"
      "{}"
      "{}"
      "Connection: close\r\n"
      "\r\n",
      status, content_type, body.size(), cors_headers, extra_headers);
  if (SendAll(fd, header) && !body.empty()) {
    (void)SendAll(fd, body);
  }
}

void ConfigureClientSocket(SocketHandle fd) {
#ifdef _WIN32
  const DWORD timeout_ms = 5000;
  (void)::setsockopt(ToWinSocket(fd), SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
  (void)::setsockopt(ToWinSocket(fd), SOL_SOCKET, SO_SNDTIMEO,
                     reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
  timeval tv{};
  tv.tv_sec = 5;
  tv.tv_usec = 0;
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
  int nosig = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
#endif
}

size_t ParseContentLength(std::string_view headers) {
  std::string lower;
  lower.reserve(headers.size());
  for (char c : headers) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  const size_t pos = lower.find("content-length:");
  if (pos == std::string::npos) {
    return 0u;
  }
  return static_cast<size_t>(std::strtoull(lower.c_str() + pos + 15u, nullptr, 10));
}

bool IsPeerClosed(SocketHandle fd) {
#ifdef _WIN32
  WSAPOLLFD pfd{};
  pfd.fd = ToWinSocket(fd);
  pfd.events = POLLRDNORM;
  const int ready = ::WSAPoll(&pfd, 1, 0);
  if (ready < 0) {
    return true;
  }
  const auto revents = static_cast<unsigned>(pfd.revents);
  constexpr unsigned kErrMask = static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLHUP) |
                                static_cast<unsigned>(POLLNVAL);
  if ((revents & kErrMask) != 0u) {
    return true;
  }
  if ((revents & static_cast<unsigned>(POLLRDNORM)) != 0u) {
    u_long avail = 0;
    if (::ioctlsocket(ToWinSocket(fd), FIONREAD, &avail) != 0 || avail == 0) {
      return true;
    }
  }
  return false;
#else
  pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int ready = ::poll(&pfd, 1, 0);
  if (ready < 0) {
    return true;
  }
  const auto revents = static_cast<unsigned>(pfd.revents);
  constexpr unsigned kErrMask = static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLHUP) |
                                static_cast<unsigned>(POLLNVAL);
  if ((revents & kErrMask) != 0u) {
    return true;
  }
  if ((revents & static_cast<unsigned>(POLLIN)) != 0u) {
    char tmp = 0;
    const ssize_t n = ::recv(fd, &tmp, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) {
      return true;
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      return true;
    }
  }
  return false;
#endif
}

bool SendSseEvent(SocketHandle fd, uint64_t id, std::string_view event_name,
                  std::string_view data_json) {
  std::string frame;
  frame.reserve(event_name.size() + data_json.size() + 48u);
  if (id > 0u) {
    frame.append(fmt::format("id: {}\n", id));
  }
  frame.append("event: ");
  frame.append(event_name);
  frame.append("\ndata: ");
  for (char c : data_json) {
    if (c != '\r' && c != '\n') {
      frame.push_back(c);
    }
  }
  frame.append("\n\n");
  return SendAll(fd, frame);
}

SocketHandle TryBindLoopbackSocket(uint16_t port, int& out_errno) {
  out_errno = 0;
#ifdef _WIN32
  if (!EnsureWinsock()) {
    out_errno = WSAENETDOWN;
    return kInvalidSocketHandle;
  }
  const SOCKET raw_sock = ::socket(AF_INET, SOCK_STREAM, 0);
  if (raw_sock == INVALID_SOCKET) {
    out_errno = ::WSAGetLastError();
    return kInvalidSocketHandle;
  }
  const auto fd = static_cast<SocketHandle>(raw_sock);
  BOOL reuse = TRUE;
  (void)::setsockopt(raw_sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
                     sizeof(reuse));
#else
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    out_errno = errno;
    return kInvalidSocketHandle;
  }
  int reuse = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif

  // Strictly bind IPv4 loopback 127.0.0.1 (NEVER INADDR_ANY / 0.0.0.0).
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
  if (::bind(ToWinSocket(fd), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    out_errno = ::WSAGetLastError();
    CloseSocketHandle(fd);
    return kInvalidSocketHandle;
  }
#else
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    out_errno = errno;
    CloseSocketHandle(fd);
    return kInvalidSocketHandle;
  }
#endif
  return fd;
}

}  // namespace svpp::studio::driver_detail
