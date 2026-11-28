#include "driver_server.hpp"

#include <arpa/inet.h>
#include <fmt/format.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <yyjson.h>

#include <array>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace svpp::studio {

namespace {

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

void SendHttpResponse(int fd, std::string_view status, std::string_view content_type,
                      std::string_view body) {
  const std::string header = fmt::format(
      "HTTP/1.1 {}\r\n"
      "Content-Type: {}\r\n"
      "Content-Length: {}\r\n"
      "Access-Control-Allow-Origin: *\r\n"
      "Access-Control-Allow-Headers: Content-Type\r\n"
      "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
      "Connection: close\r\n"
      "\r\n",
      status, content_type, body.size());
  (void)::send(fd, header.data(), header.size(), 0);
  if (!body.empty()) {
    (void)::send(fd, body.data(), body.size(), 0);
  }
}

}  // namespace

DriverServer::DriverServer(StudioController& controller, std::filesystem::path dist_dir,
                           uint16_t port)
    : controller_(controller), dist_dir_(std::move(dist_dir)), requested_port_(port) {}

DriverServer::~DriverServer() {
  Stop();
}

Status DriverServer::Start() {
  if (running_.load()) {
    return OkStatus();
  }
  listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "failed to create Studio listen socket"));
  }
  int reuse = 1;
  (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  timeval tv{};
  tv.tv_sec = 0;
  tv.tv_usec = 100'000;  // 100ms accept poll timeout for clean Stop() + mailbox polling.
  (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(requested_port_);
  addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
  if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to bind 127.0.0.1:{}", requested_port_)));
  }
  if (::listen(listen_fd_, 16) != 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
    return std::unexpected(Error::Make(ErrorCode::kIo, "failed to listen on Studio socket"));
  }

  sockaddr_in bound{};
  socklen_t blen = sizeof(bound);
  if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
    bound_port_ = ntohs(bound.sin_port);
  }

  running_.store(true);
  thread_ = std::thread([this]() { ServeLoop(); });
  return OkStatus();
}

void DriverServer::Stop() {
  if (!running_.exchange(false)) {
    return;
  }
  if (thread_.joinable()) {
    thread_.join();
  }
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
}

void DriverServer::ServeLoop() {
  while (running_.load()) {
    controller_.PollMailboxOnce();
    pollfd pfd{};
    pfd.fd = listen_fd_;
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, 50);
    if (ready <= 0 || (pfd.revents & POLLIN) == 0) {
      continue;
    }
    const int cfd = ::accept(listen_fd_, nullptr, nullptr);
    if (cfd < 0) {
      continue;
    }
    HandleClient(cfd);
    ::close(cfd);
  }
}

void DriverServer::HandleClient(int client_fd) {
  std::string raw;
  std::array<char, 4096> buf{};
  size_t content_length = 0;
  size_t header_end = std::string::npos;

  while (true) {
    const ssize_t n = ::recv(client_fd, buf.data(), buf.size(), 0);
    if (n <= 0) {
      break;
    }
    raw.append(buf.data(), static_cast<size_t>(n));
    if (header_end == std::string::npos) {
      header_end = raw.find("\r\n\r\n");
      if (header_end != std::string::npos) {
        const std::string_view hdr(raw.data(), header_end);
        const size_t cl = hdr.find("Content-Length:");
        if (cl != std::string_view::npos) {
          content_length = static_cast<size_t>(std::strtoull(hdr.data() + cl + 15u, nullptr, 10));
        }
      }
    }
    if (header_end != std::string::npos && raw.size() >= header_end + 4u + content_length) {
      break;
    }
  }

  if (header_end == std::string::npos) {
    return;
  }
  const std::string_view req_line(raw.data(), raw.find("\r\n"));
  const size_t sp1 = req_line.find(' ');
  const size_t sp2 = (sp1 != std::string_view::npos) ? req_line.find(' ', sp1 + 1u) : sp1;
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
    SendHttpResponse(client_fd, "400 Bad Request", "text/plain", "bad request");
    return;
  }
  const std::string_view method = req_line.substr(0, sp1);
  std::string_view path = req_line.substr(sp1 + 1u, sp2 - sp1 - 1u);
  if (const size_t q = path.find('?'); q != std::string_view::npos) {
    path = path.substr(0, q);
  }
  const std::string_view body(raw.data() + header_end + 4u,
                              std::min(content_length, raw.size() - (header_end + 4u)));

  if (method == "OPTIONS") {
    SendHttpResponse(client_fd, "204 No Content", "text/plain", "");
    return;
  }

  if (method == "GET" && path == "/ui/state") {
    const std::string st = controller_.GetUiStateJson();
    SendHttpResponse(client_fd, "200 OK", "application/json; charset=utf-8", st);
    return;
  }

  if (method == "POST" && path == "/ui/command") {
    auto res = controller_.ApplyUiCommandJson(body);
    if (res.has_value()) {
      SendHttpResponse(client_fd, "200 OK", "application/json; charset=utf-8", *res);
    } else {
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       fmt::format(R"({{"error":"{}"}})", res.error().message));
    }
    return;
  }

  if (method == "POST" && path == "/api/rpc") {
    yyjson_doc* doc = yyjson_read(body.data(), body.size(), 0);
    if (doc == nullptr) {
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       R"({"error":"invalid JSON"})");
      return;
    }
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* mval = yyjson_obj_get(root, "method");
    yyjson_val* aval = yyjson_obj_get(root, "args");
    if (mval == nullptr || !yyjson_is_str(mval)) {
      yyjson_doc_free(doc);
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       R"({"error":"missing method"})");
      return;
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
      SendHttpResponse(client_fd, "200 OK", "application/json; charset=utf-8", *res);
    } else {
      SendHttpResponse(client_fd, "400 Bad Request", "application/json; charset=utf-8",
                       fmt::format(R"({{"error":"{}"}})", res.error().message));
    }
    return;
  }

  // Static asset serving from `dist_dir_` (prevents path traversal).
  if (method == "GET") {
    std::string rel = (path == "/" || path.empty()) ? "index.html" : std::string(path.substr(1));
    if (rel.find("..") != std::string::npos) {
      SendHttpResponse(client_fd, "403 Forbidden", "text/plain", "forbidden");
      return;
    }
    const std::filesystem::path fpath = dist_dir_ / rel;
    std::ifstream in(fpath, std::ios::binary);
    if (!in.is_open()) {
      SendHttpResponse(client_fd, "404 Not Found", "text/plain", "not found");
      return;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    SendHttpResponse(client_fd, "200 OK", GuessMimeType(fpath), ss.str());
    return;
  }

  SendHttpResponse(client_fd, "404 Not Found", "text/plain", "not found");
}

}  // namespace svpp::studio
