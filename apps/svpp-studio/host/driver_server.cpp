#include "driver_server.hpp"

#include "driver_server_http.hpp"

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace svpp::studio {

using namespace driver_detail;

std::filesystem::path DriverServer::TokenFilePathForPort(uint16_t port) {
  return ResolveTokenFilePathForPort(port);
}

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
