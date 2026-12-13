#include "driver_server.hpp"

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
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>

namespace svpp::studio {

namespace {

constexpr size_t kMaxHeaderBytes = size_t{64} * size_t{1024};
constexpr size_t kMaxBodyBytes = size_t{4} * size_t{1024} * size_t{1024};

constexpr int kSendFlags =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#else
    0;
#endif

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

#ifdef _WIN32
using SocketHandle = intptr_t;
constexpr SocketHandle kInvalidSocketHandle = static_cast<SocketHandle>(-1);

bool EnsureWinsock() noexcept {
  static const bool ok = []() noexcept {
    WSADATA wsa{};
    return ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }();
  return ok;
}

SOCKET ToWinSocket(SocketHandle s) noexcept {
  return static_cast<SOCKET>(s);
}
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocketHandle = -1;
#endif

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

std::filesystem::path TokenFilePathForPort(uint16_t port) {
  std::error_code ec;
#ifdef _WIN32
  const char* base = std::getenv("LOCALAPPDATA");
  std::filesystem::path dir = (base != nullptr && base[0] != '\0')
                                  ? (std::filesystem::path(base) / "SVpp")
                                  : std::filesystem::temp_directory_path(ec);
  std::filesystem::create_directories(dir, ec);
  return dir / fmt::format("svpp-studio-{}.token", port);
#else
  const char* base = std::getenv("XDG_RUNTIME_DIR");
  std::filesystem::path dir = (base != nullptr && base[0] != '\0')
                                  ? std::filesystem::path(base)
                                  : std::filesystem::temp_directory_path(ec);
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
                      std::string_view body, std::string_view allowed_origin = "",
                      std::string_view extra_headers = "") {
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
  // Ensure SSE `data:` stays single-line compliant (replace raw newlines if any).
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

}  // namespace

DriverServer::DriverServer(StudioController& controller, std::filesystem::path dist_dir,
                           uint16_t port)
    : controller_(controller), dist_dir_(std::move(dist_dir)), requested_port_(port) {}

DriverServer::~DriverServer() {
  Stop();
}

std::string DriverServer::BoundAddress() const {
  if (bound_addr_host_ == 0u) {
    return {};
  }
  in_addr addr{};
  addr.s_addr = htonl(bound_addr_host_);
  std::array<char, INET_ADDRSTRLEN> buf{};
  if (::inet_ntop(AF_INET, &addr, buf.data(), buf.size()) == nullptr) {
    return {};
  }
  return {buf.data()};
}

Status DriverServer::Start() {
  if (running_.load(std::memory_order_acquire)) {
    return OkStatus();
  }
  bound_port_ = 0;
  bound_addr_host_ = 0;
  used_ephemeral_fallback_ = false;

  int bind_err = 0;
  listen_fd_ = TryBindLoopbackSocket(requested_port_, bind_err);
#ifdef _WIN32
  const bool retry_ephemeral = (bind_err == WSAEADDRINUSE || bind_err == WSAEACCES);
#else
  const bool retry_ephemeral = (bind_err == EADDRINUSE || bind_err == EACCES);
#endif
  if (listen_fd_ == kInvalidSocketHandle && requested_port_ != 0u && retry_ephemeral) {
    // Automatic ephemeral loopback fallback when default port (e.g. 7474) is already busy.
    int fallback_err = 0;
    listen_fd_ = TryBindLoopbackSocket(0u, fallback_err);
    if (listen_fd_ != kInvalidSocketHandle) {
      used_ephemeral_fallback_ = true;
    } else {
      bind_err = fallback_err;
    }
  }
  if (listen_fd_ == kInvalidSocketHandle) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("failed to bind 127.0.0.1:{} (errno={})", requested_port_, bind_err)));
  }
#ifdef _WIN32
  if (::listen(ToWinSocket(listen_fd_), 32) != 0) {
#else
  if (::listen(listen_fd_, 32) != 0) {
#endif
    CloseSocketHandle(listen_fd_);
    listen_fd_ = kInvalidSocketHandle;
    return std::unexpected(Error::Make(ErrorCode::kIo, "failed to listen on Studio socket"));
  }

  sockaddr_in bound{};
#ifdef _WIN32
  int blen = static_cast<int>(sizeof(bound));
  if (::getsockname(ToWinSocket(listen_fd_), reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
#else
  socklen_t blen = sizeof(bound);
  if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
#endif
    CloseSocketHandle(listen_fd_);
    listen_fd_ = kInvalidSocketHandle;
    return std::unexpected(Error::Make(ErrorCode::kIo, "failed to inspect bound Studio socket"));
  }
  bound_port_ = ntohs(bound.sin_port);
  bound_addr_host_ = ntohl(bound.sin_addr.s_addr);
  if (bound_addr_host_ != INADDR_LOOPBACK) {
    CloseSocketHandle(listen_fd_);
    listen_fd_ = kInvalidSocketHandle;
    bound_port_ = 0;
    bound_addr_host_ = 0;
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "refusing non-loopback Studio socket binding"));
  }

  auth_token_ = GenerateAuthTokenHex();
  token_file_path_ = TokenFilePathForPort(bound_port_);
  WritePrivateTokenFile(token_file_path_, auth_token_);

  running_.store(true, std::memory_order_release);
#ifdef _WIN32
  workers_.reserve(kWorkerThreadCount);
  for (size_t i = 0; i < kWorkerThreadCount; ++i) {
    workers_.emplace_back([this]() { WorkerLoop(); });
  }
#else
  posix_workers_.reserve(kWorkerThreadCount);
  pthread_attr_t attr{};
  const bool have_attr = (::pthread_attr_init(&attr) == 0);
  if (have_attr) {
    // Give POSIX worker threads an 8 MiB stack so Debug/ASan SystemVerilog
    // parsing inside RPC handlers cannot overflow macOS's 512 KiB default.
    (void)::pthread_attr_setstacksize(&attr, size_t{8} * size_t{1024} * size_t{1024});
  }
  for (size_t i = 0; i < kWorkerThreadCount; ++i) {
    pthread_t tid{};
    if (::pthread_create(&tid, have_attr ? &attr : nullptr, &DriverServer::WorkerThreadEntry,
                         this) == 0) {
      posix_workers_.push_back(tid);
    }
  }
  if (have_attr) {
    (void)::pthread_attr_destroy(&attr);
  }
  if (posix_workers_.empty()) {
    running_.store(false, std::memory_order_release);
    CloseSocketHandle(listen_fd_);
    listen_fd_ = kInvalidSocketHandle;
    return std::unexpected(Error::Make(ErrorCode::kIo, "failed to spawn Studio worker threads"));
  }
#endif
  accept_thread_ = std::thread([this]() { AcceptLoop(); });
  return OkStatus();
}

void DriverServer::Stop() {
  if (!running_.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  {
    const std::scoped_lock lk(queue_mu_);
  }
  queue_cv_.notify_all();
  controller_.NotifyEventWaiters();

  if (accept_thread_.joinable()) {
    accept_thread_.join();
  }
#ifdef _WIN32
  for (std::thread& w : workers_) {
    if (w.joinable()) {
      w.join();
    }
  }
  workers_.clear();
#else
  for (pthread_t w : posix_workers_) {
    (void)::pthread_join(w, nullptr);
  }
  posix_workers_.clear();
#endif

  // Join all active SSE threads cleanly (zero detached threads -> TSan/ASan clean).
  std::vector<std::shared_ptr<SseSlot>> slots;
  {
    const std::scoped_lock lk(sse_mu_);
    slots.swap(sse_slots_);
  }
  for (const auto& slot : slots) {
    if (slot->thread.joinable()) {
      slot->thread.join();
    }
  }

  {
    const std::scoped_lock lk(queue_mu_);
    while (!pending_fds_.empty()) {
      CloseSocketHandle(pending_fds_.front());
      pending_fds_.pop_front();
    }
  }
  if (listen_fd_ != kInvalidSocketHandle) {
    CloseSocketHandle(listen_fd_);
    listen_fd_ = kInvalidSocketHandle;
  }
  if (!token_file_path_.empty()) {
    std::error_code ec;
    std::filesystem::remove(token_file_path_, ec);
    token_file_path_.clear();
  }
}

void DriverServer::AcceptLoop() {
  while (running_.load(std::memory_order_acquire)) {
    controller_.PollMailboxOnce();
#ifdef _WIN32
    WSAPOLLFD pfd{};
    pfd.fd = ToWinSocket(listen_fd_);
    pfd.events = POLLRDNORM;
    const int ready = ::WSAPoll(&pfd, 1, 50);
    if (ready <= 0 ||
        (static_cast<unsigned>(pfd.revents) & static_cast<unsigned>(POLLRDNORM)) == 0u) {
      continue;
    }
    const SOCKET raw_cfd = ::accept(ToWinSocket(listen_fd_), nullptr, nullptr);
    if (raw_cfd == INVALID_SOCKET) {
      continue;
    }
    const auto cfd = static_cast<SocketHandle>(raw_cfd);
#else
    pollfd pfd{};
    pfd.fd = listen_fd_;
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, 50);
    if (ready <= 0 || (static_cast<unsigned>(pfd.revents) & static_cast<unsigned>(POLLIN)) == 0u) {
      continue;
    }
    const int cfd = ::accept(listen_fd_, nullptr, nullptr);
    if (cfd < 0) {
      continue;
    }
#endif
    ConfigureClientSocket(cfd);

    bool queued = false;
    {
      const std::scoped_lock lk(queue_mu_);
      if (pending_fds_.size() < kMaxPendingConnections) {
        pending_fds_.push_back(cfd);
        queued = true;
      }
    }
    if (queued) {
      queue_cv_.notify_one();
    } else {
      SendHttpResponse(cfd, "503 Service Unavailable", "application/json; charset=utf-8",
                       R"({"error":"server overloaded"})");
      CloseSocketHandle(cfd);
    }
  }
}

#ifndef _WIN32
void* DriverServer::WorkerThreadEntry(void* arg) {
  static_cast<DriverServer*>(arg)->WorkerLoop();
  return nullptr;
}
#endif

void DriverServer::WorkerLoop() {
  while (true) {
    SocketHandle cfd = kInvalidSocketHandle;
    {
      std::unique_lock lk(queue_mu_);
      queue_cv_.wait(
          lk, [&]() { return !running_.load(std::memory_order_acquire) || !pending_fds_.empty(); });
      if (!running_.load(std::memory_order_acquire) && pending_fds_.empty()) {
        return;
      }
      if (pending_fds_.empty()) {
        continue;
      }
      cfd = pending_fds_.front();
      pending_fds_.pop_front();
    }
    const bool handed_to_sse = HandleClient(cfd);
    if (!handed_to_sse) {
      CloseSocketHandle(cfd);
    }
  }
}

void DriverServer::ReapFinishedSseSlotsLocked() {
  auto it = sse_slots_.begin();
  while (it != sse_slots_.end()) {
    if ((*it)->done.load(std::memory_order_acquire)) {
      if ((*it)->thread.joinable()) {
        (*it)->thread.join();
      }
      it = sse_slots_.erase(it);
    } else {
      ++it;
    }
  }
}

bool DriverServer::DispatchSseClient(SocketHandle client_fd, std::string allowed_origin) {
  const std::scoped_lock lk(sse_mu_);
  ReapFinishedSseSlotsLocked();
  if (!running_.load(std::memory_order_acquire) || sse_slots_.size() >= kMaxSseClients) {
    SendHttpResponse(client_fd, "503 Service Unavailable", "application/json; charset=utf-8",
                     R"({"error":"too many SSE subscribers"})", allowed_origin);
    return false;
  }
  auto slot = std::make_shared<SseSlot>();
  slot->thread = std::thread([this, client_fd, slot, origin = std::move(allowed_origin)]() {
    ServeSseClient(client_fd, slot, origin);
  });
  sse_slots_.push_back(std::move(slot));
  return true;
}

void DriverServer::ServeSseClient(SocketHandle client_fd, const std::shared_ptr<SseSlot>& slot,
                                  const std::string& allowed_origin) {
  std::string cors_hdr;
  if (!allowed_origin.empty()) {
    cors_hdr = fmt::format("Access-Control-Allow-Origin: {}\r\nVary: Origin\r\n", allowed_origin);
  }
  const std::string hdr = fmt::format(
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/event-stream; charset=utf-8\r\n"
      "Cache-Control: no-cache, no-transform\r\n"
      "Connection: keep-alive\r\n"
      "X-Accel-Buffering: no\r\n"
      "{}"
      "\r\n",
      cors_hdr);

  uint64_t last_id = controller_.LatestEventId();
  bool ok = SendAll(client_fd, hdr);
  if (ok) {
    ok = SendSseEvent(client_fd, last_id, "ui_state", controller_.GetUiStateJson());
  }
  if (ok) {
    ok = SendSseEvent(client_fd, last_id, "ollama_status", controller_.GetOllamaStatusJson());
  }

  auto last_ping = std::chrono::steady_clock::now();
  while (ok && running_.load(std::memory_order_acquire)) {
    if (IsPeerClosed(client_fd)) {
      break;
    }
    const auto events =
        controller_.WaitForEvents(last_id, running_, std::chrono::milliseconds(150));
    if (!running_.load(std::memory_order_acquire)) {
      break;
    }
    if (!events.empty()) {
      for (const StudioEvent& ev : events) {
        if (!SendSseEvent(client_fd, ev.id, ev.event, ev.data_json)) {
          ok = false;
          break;
        }
        last_id = std::max(last_id, ev.id);
      }
      last_ping = std::chrono::steady_clock::now();
    } else {
      const auto now = std::chrono::steady_clock::now();
      if (now - last_ping >= std::chrono::seconds(10)) {
        if (!SendAll(client_fd, ": keepalive\n\n")) {
          break;
        }
        last_ping = now;
      }
    }
  }

  CloseSocketHandle(client_fd);
  slot->done.store(true, std::memory_order_release);
}

bool DriverServer::HandleClient(SocketHandle client_fd) {
  std::string raw;
  std::array<char, 4096> buf{};
  size_t content_length = 0;
  size_t header_end = std::string::npos;

  while (true) {
#ifdef _WIN32
    const int n = ::recv(ToWinSocket(client_fd), buf.data(), static_cast<int>(buf.size()), 0);
    if (n == SOCKET_ERROR) {
      if (::WSAGetLastError() == WSAEINTR) {
        continue;
      }
      break;
    }
#else
    const ssize_t n = ::recv(client_fd, buf.data(), buf.size(), 0);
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
    if (header_end == std::string::npos) {
      header_end = raw.find("\r\n\r\n");
      if (header_end == std::string::npos && raw.size() > kMaxHeaderBytes) {
        SendHttpResponse(client_fd, "431 Request Header Fields Too Large", "text/plain",
                         "headers too large");
        return false;
      }
      if (header_end != std::string::npos) {
        content_length = ParseContentLength(std::string_view(raw.data(), header_end));
        if (content_length > kMaxBodyBytes) {
          SendHttpResponse(client_fd, "413 Payload Too Large", "text/plain", "payload too large");
          return false;
        }
      }
    }
    if (header_end != std::string::npos && raw.size() >= header_end + 4u + content_length) {
      break;
    }
  }

  if (header_end == std::string::npos) {
    return false;
  }
  const std::string_view headers_block(raw.data(), header_end);
  const std::string_view req_line(raw.data(), raw.find("\r\n"));
  const size_t sp1 = req_line.find(' ');
  const size_t sp2 = (sp1 != std::string_view::npos) ? req_line.find(' ', sp1 + 1u) : sp1;
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
    SendHttpResponse(client_fd, "400 Bad Request", "text/plain", "bad request");
    return false;
  }
  const std::string_view method = req_line.substr(0, sp1);
  std::string_view path = req_line.substr(sp1 + 1u, sp2 - sp1 - 1u);
  std::string_view query;
  if (const size_t q = path.find('?'); q != std::string_view::npos) {
    query = path.substr(q + 1u);
    path = path.substr(0, q);
  }
  const std::string_view body(raw.data() + header_end + 4u,
                              std::min(content_length, raw.size() - (header_end + 4u)));

  // Reject DNS-rebinding / non-loopback Host headers on every request.
  const auto host_hdr = FindHeaderValue(headers_block, "host");
  if (!host_hdr.has_value() || !IsLoopbackHostHeader(*host_hdr, bound_port_)) {
    SendHttpResponse(client_fd, "403 Forbidden", "application/json; charset=utf-8",
                     R"({"error":"forbidden host"})");
    return false;
  }

  // Enforce strict same-origin loopback CORS (never wildcard `*`).
  std::string allowed_origin;
  if (const auto origin_hdr = FindHeaderValue(headers_block, "origin"); origin_hdr.has_value()) {
    if (!IsAllowedOrigin(*origin_hdr, bound_port_)) {
      SendHttpResponse(client_fd, "403 Forbidden", "application/json; charset=utf-8",
                       R"({"error":"forbidden origin"})");
      return false;
    }
    allowed_origin = std::string(*origin_hdr);
  }

  if (method == "OPTIONS") {
    SendHttpResponse(client_fd, "204 No Content", "text/plain", "", allowed_origin);
    return false;
  }

  const bool is_protected_api =
      (path == "/ui/events" || path == "/ui/state" || path == "/ui/command" || path == "/api/wcp" ||
       path == "/api/rpc" || path.starts_with("/rpc/"));
  if (is_protected_api) {
    auto tok = ExtractAuthTokenFromHeaders(headers_block);
    if (!tok.has_value() && method == "GET" && path == "/ui/events") {
      tok = ExtractQueryParam(query, "token");
    }
    if (!tok.has_value() || !ConstantTimeEquals(*tok, auth_token_)) {
      SendHttpResponse(client_fd, "403 Forbidden", "application/json; charset=utf-8",
                       R"({"error":"unauthorized"})", allowed_origin);
      return false;
    }
    if (method == "POST") {
      const auto ct = FindHeaderValue(headers_block, "content-type");
      if (!ct.has_value() || !IsJsonContentType(*ct)) {
        SendHttpResponse(client_fd, "415 Unsupported Media Type", "application/json; charset=utf-8",
                         R"({"error":"Content-Type must be application/json"})", allowed_origin);
        return false;
      }
    }
  }

  if (method == "GET" && path == "/ui/events") {
    return DispatchSseClient(client_fd, std::move(allowed_origin));
  }

  if (method == "GET" && path == "/ui/state") {
    const std::string st = controller_.GetUiStateJson();
    SendHttpResponse(client_fd, "200 OK", "application/json; charset=utf-8", st, allowed_origin);
    return false;
  }

  if (method == "POST" && path == "/ui/command") {
    auto res = controller_.ApplyUiCommandJson(body);
    if (res.has_value()) {
      SendHttpResponse(client_fd, "200 OK", "application/json; charset=utf-8", *res,
                       allowed_origin);
    } else {
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       MakeErrorJson(res.error().message), allowed_origin);
    }
    return false;
  }

  if (method == "POST" && path == "/api/wcp") {
    auto res = controller_.DispatchWcpCommand(body);
    if (res.has_value()) {
      SendHttpResponse(client_fd, "200 OK", "application/json; charset=utf-8", *res,
                       allowed_origin);
    } else {
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       MakeErrorJson(res.error().message), allowed_origin);
    }
    return false;
  }

  if (method == "POST" && path == "/api/rpc") {
    yyjson_doc* doc = yyjson_read(body.data(), body.size(), 0);
    if (doc == nullptr) {
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       R"({"error":"invalid JSON"})", allowed_origin);
      return false;
    }
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* mval = yyjson_obj_get(root, "method");
    yyjson_val* aval = yyjson_obj_get(root, "args");
    if (mval == nullptr || !yyjson_is_str(mval)) {
      yyjson_doc_free(doc);
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       R"({"error":"missing method"})", allowed_origin);
      return false;
    }
    const std::string rpc_method(yyjson_get_str(mval), yyjson_get_len(mval));
    std::string args_str = "{}";
    if (aval != nullptr) {
      size_t alen = 0;
      char* araw = yyjson_val_write(aval, 0, &alen);
      if (araw != nullptr) {
        args_str.assign(araw, alen);
        std::free(araw);
      }
    }
    yyjson_doc_free(doc);

    auto res = controller_.DispatchRpc(rpc_method, args_str);
    if (res.has_value()) {
      SendHttpResponse(client_fd, "200 OK", "application/json; charset=utf-8", *res,
                       allowed_origin);
    } else {
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       MakeErrorJson(res.error().message), allowed_origin);
    }
    return false;
  }

  // Direct `/rpc/<name>` JSON RPC routes (`/rpc/coverage`, `/rpc/power`, `/rpc/assertions`,
  // `/rpc/diagnostics`, `/rpc/force`, `/rpc/release`, `/rpc/deposit`, `/rpc/breakpoints`).
  if ((method == "GET" || method == "POST") && path.starts_with("/rpc/")) {
    const std::string_view rpc_name = path.substr(5u);
    const std::string_view args_str = (method == "POST" && !body.empty()) ? body : "{}";
    auto res = controller_.DispatchRpc(rpc_name, args_str);
    if (res.has_value()) {
      SendHttpResponse(client_fd, "200 OK", "application/json; charset=utf-8", *res,
                       allowed_origin);
    } else {
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       MakeErrorJson(res.error().message), allowed_origin);
    }
    return false;
  }

  // Static asset serving from `dist_dir_` (prevents path traversal & absolute-path override).
  if (method == "GET") {
    std::string rel = (path == "/" || path.empty()) ? "index.html" : std::string(path.substr(1));
    if (rel.empty() || rel.front() == '/' || rel.find("..") != std::string::npos ||
        rel.find('\\') != std::string::npos || !std::filesystem::path(rel).is_relative()) {
      SendHttpResponse(client_fd, "403 Forbidden", "text/plain", "forbidden", allowed_origin);
      return false;
    }
    const std::filesystem::path fpath = dist_dir_ / rel;
    std::ifstream in(fpath, std::ios::binary);
    if (!in.is_open()) {
      SendHttpResponse(client_fd, "404 Not Found", "text/plain", "not found", allowed_origin);
      return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string payload = ss.str();
    std::string_view extra_hdrs;
    if (rel == "index.html") {
      payload = InjectAuthTokenIntoHtml(std::move(payload), auth_token_);
      extra_hdrs = "Cache-Control: no-store\r\n";
    }
    SendHttpResponse(client_fd, "200 OK", GuessMimeType(fpath), payload, allowed_origin,
                     extra_hdrs);
    return false;
  }

  SendHttpResponse(client_fd, "404 Not Found", "text/plain", "not found", allowed_origin);
  return false;
}

}  // namespace svpp::studio
