/// @file ollama_http.cpp
/// @brief Loopback POSIX/Winsock TCP transport, HTTP/1.1 framing, strict chunked transfer
///        decoding, and shared NDJSON streaming loop (`libs/svpp_ai`).

#include "svpp/ai/ollama.hpp"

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
#include <cstring>
#include <utility>

#include "ollama_internal.hpp"
#include "svpp/base/text_util.hpp"

namespace {

#ifdef _WIN32
bool EnsureWinsock() noexcept {
  static const bool ok = []() noexcept {
    WSADATA wsa{};
    return ::WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }();
  return ok;
}

SOCKET ToWinSocket(svpp::ai::detail::NativeSocket s) noexcept {
  return static_cast<SOCKET>(s);
}
#endif

void CloseNativeSocket(svpp::ai::detail::NativeSocket s) noexcept {
  if (s == svpp::ai::detail::kInvalidSocket) {
    return;
  }
#ifdef _WIN32
  ::closesocket(ToWinSocket(s));
#else
  ::close(s);
#endif
}

}  // namespace

namespace svpp::ai {

namespace detail {

std::string WriteMut(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

bool IsCancelled(const std::atomic<bool>* cancel) noexcept {
  return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

bool HasHeaderChunkedEncoding(std::string_view headers) {
  const std::string lower = svpp::base::ToLowerAscii(headers);
  const size_t te = lower.find("transfer-encoding:");
  if (te == std::string::npos) {
    return false;
  }
  const size_t eol = lower.find("\r\n", te);
  const std::string_view line(lower.data() + te,
                              eol == std::string::npos ? (lower.size() - te) : (eol - te));
  return line.find("chunked") != std::string_view::npos;
}

int ParseHttpStatusCode(std::string_view headers) {
  const size_t eol = headers.find("\r\n");
  const std::string_view status_line =
      (eol == std::string_view::npos) ? headers : headers.substr(0, eol);
  const size_t sp = status_line.find(' ');
  if (sp == std::string_view::npos || sp + 1u >= status_line.size()) {
    return 0;
  }
  const std::string code_str(status_line.substr(sp + 1u, 3u));
  return static_cast<int>(std::strtol(code_str.c_str(), nullptr, 10));
}

Status ValidateStatusLine(std::string_view headers) {
  const int code = ParseHttpStatusCode(headers);
  if (code != 200) {
    const size_t eol = headers.find("\r\n");
    const std::string_view status_line =
        (eol == std::string_view::npos) ? headers : headers.substr(0, eol);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("Ollama HTTP error: {}", status_line)));
  }
  return OkStatus();
}

std::string BuildHttpRequest(std::string_view method, std::string_view path, uint16_t port,
                             std::string_view body) {
  std::string req = fmt::format(
      "{} {} HTTP/1.1\r\n"
      "Host: 127.0.0.1:{}\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: {}\r\n"
      "Connection: close\r\n"
      "\r\n",
      method, path, port, body.size());
  req.append(body);
  return req;
}

SocketGuard::~SocketGuard() {
  CloseNativeSocket(fd);
}

Status ChunkedDecoder::Feed(std::string_view raw, std::string& out) {
  if (buf_.size() + raw.size() > kMaxHttpResponseBytes) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "HTTP chunked buffer exceeded size limit"));
  }
  buf_.append(raw);
  while (!done_) {
    if (need_crlf_) {
      if (buf_.size() < 2u) {
        return OkStatus();
      }
      if (buf_[0] != '\r' || buf_[1] != '\n') {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "malformed HTTP chunked framing (expected CRLF trailer)"));
      }
      buf_.erase(0, 2u);
      need_crlf_ = false;
    }
    if (remaining_ == 0u) {
      const size_t eol = buf_.find("\r\n");
      if (eol == std::string::npos) {
        if (buf_.size() > kMaxHttpHeaderBytes) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "malformed HTTP chunk size line exceeded limit"));
        }
        return OkStatus();
      }
      std::string size_str = buf_.substr(0, eol);
      if (const size_t semi = size_str.find(';'); semi != std::string::npos) {
        size_str.resize(semi);
      }
      // Trim optional surrounding OWS around hex chunk length (RFC 9112).
      size_t start = 0u;
      while (start < size_str.size() && (size_str[start] == ' ' || size_str[start] == '\t')) {
        ++start;
      }
      size_t end_pos = size_str.size();
      while (end_pos > start && (size_str[end_pos - 1u] == ' ' || size_str[end_pos - 1u] == '\t')) {
        --end_pos;
      }
      const std::string trimmed = size_str.substr(start, end_pos - start);
      if (trimmed.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "malformed HTTP chunked framing (empty chunk size)"));
      }
      for (char ch : trimmed) {
        if (std::isxdigit(static_cast<unsigned char>(ch)) == 0) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "malformed HTTP chunked framing (invalid hex length)"));
        }
      }
      buf_.erase(0, eol + 2u);
      char* parse_end = nullptr;
      errno = 0;
      const unsigned long long parsed = std::strtoull(trimmed.c_str(), &parse_end, 16);
      if (parse_end == trimmed.c_str() || *parse_end != '\0' || errno == ERANGE ||
          parsed > kMaxHttpResponseBytes) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, "malformed HTTP chunked framing (chunk size out of range)"));
      }
      const auto chunk_sz = static_cast<size_t>(parsed);
      if (chunk_sz == 0u) {
        done_ = true;
        return OkStatus();
      }
      remaining_ = chunk_sz;
    }
    const size_t take = std::min(remaining_, buf_.size());
    if (take == 0u) {
      return OkStatus();
    }
    if (out.size() + take > kMaxHttpResponseBytes) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "HTTP chunked response exceeded maximum size limit"));
    }
    out.append(buf_.data(), take);
    buf_.erase(0, take);
    remaining_ -= take;
    if (remaining_ == 0u) {
      need_crlf_ = true;
    }
  }
  return OkStatus();
}

Result<NativeSocket> ConnectLoopback(uint16_t port, uint32_t timeout_ms,
                                     const std::atomic<bool>* cancel) {
  if (port == 0u) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "refusing Ollama connection to invalid port 0"));
  }
  if (IsCancelled(cancel)) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "Ollama request cancelled"));
  }
#ifdef _WIN32
  if (!EnsureWinsock()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "WSAStartup failed"));
  }
  const SOCKET raw_sock = ::socket(AF_INET, SOCK_STREAM, 0);
  if (raw_sock == INVALID_SOCKET) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "failed to create TCP socket"));
  }
  const auto fd = static_cast<NativeSocket>(raw_sock);
  u_long nonblock = 1;
  (void)::ioctlsocket(raw_sock, FIONBIO, &nonblock);
#else
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "failed to create TCP socket"));
  }
#ifdef SO_NOSIGPIPE
  int nosig = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    const unsigned updated = static_cast<unsigned>(flags) | static_cast<unsigned>(O_NONBLOCK);
    (void)::fcntl(fd, F_SETFL, static_cast<int>(updated));
  }
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

#ifdef _WIN32
  const int rc = ::connect(ToWinSocket(fd), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
  if (rc == 0) {
    return fd;
  }
  const int werr = ::WSAGetLastError();
  if (werr != WSAEWOULDBLOCK && werr != WSAEINPROGRESS) {
    CloseNativeSocket(fd);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to connect to local Ollama at 127.0.0.1:{}", port)));
  }
#else
  const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
  if (rc == 0) {
    return fd;
  }
  if (errno != EINPROGRESS) {
    CloseNativeSocket(fd);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to connect to local Ollama at 127.0.0.1:{}", port)));
  }
#endif

  const auto deadline =
      Clock::now() + std::chrono::milliseconds(std::max<uint32_t>(100u, timeout_ms));
  while (true) {
    if (IsCancelled(cancel)) {
      CloseNativeSocket(fd);
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Ollama request cancelled"));
    }
    const auto now = Clock::now();
    if (now >= deadline) {
      CloseNativeSocket(fd);
      return std::unexpected(
          Error::Make(ErrorCode::kTimeLimit,
                      fmt::format("timed out connecting to Ollama at 127.0.0.1:{}", port)));
    }
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const int wait_ms = static_cast<int>(std::min<int64_t>(50, std::max<int64_t>(1, rem_ms)));
#ifdef _WIN32
    WSAPOLLFD pfd{};
    pfd.fd = ToWinSocket(fd);
    pfd.events = POLLWRNORM;
    const int ready = ::WSAPoll(&pfd, 1, wait_ms);
    if (ready < 0) {
      if (::WSAGetLastError() == WSAEINTR) {
        continue;
      }
      CloseNativeSocket(fd);
      return std::unexpected(Error::Make(ErrorCode::kIo, "poll failed connecting to Ollama"));
    }
#else
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int ready = ::poll(&pfd, 1, wait_ms);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      CloseNativeSocket(fd);
      return std::unexpected(Error::Make(ErrorCode::kIo, "poll failed connecting to Ollama"));
    }
#endif
    if (ready == 0) {
      continue;
    }
    int so_err = 0;
#ifdef _WIN32
    int so_len = static_cast<int>(sizeof(so_err));
    if (::getsockopt(ToWinSocket(fd), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err),
                     &so_len) != 0 ||
        so_err != 0) {
#else
    socklen_t so_len = sizeof(so_err);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
#endif
      CloseNativeSocket(fd);
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to connect to local Ollama at 127.0.0.1:{}", port)));
    }
    return fd;
  }
}

Status SendAll(NativeSocket fd, std::string_view data, uint32_t timeout_ms,
               const std::atomic<bool>* cancel) {
  const auto deadline =
      Clock::now() + std::chrono::milliseconds(std::max<uint32_t>(200u, timeout_ms));
  size_t sent = 0;
  while (sent < data.size()) {
    if (IsCancelled(cancel)) {
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Ollama request cancelled"));
    }
    const auto now = Clock::now();
    if (now >= deadline) {
      return std::unexpected(
          Error::Make(ErrorCode::kTimeLimit, "timed out writing HTTP request to Ollama"));
    }
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const int wait_ms = static_cast<int>(std::min<int64_t>(50, std::max<int64_t>(1, rem_ms)));
#ifdef _WIN32
    WSAPOLLFD pfd{};
    pfd.fd = ToWinSocket(fd);
    pfd.events = POLLWRNORM;
    const int ready = ::WSAPoll(&pfd, 1, wait_ms);
    if (ready < 0) {
      if (::WSAGetLastError() == WSAEINTR) {
        continue;
      }
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed writing HTTP request to Ollama"));
    }
#else
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int ready = ::poll(&pfd, 1, wait_ms);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed writing HTTP request to Ollama"));
    }
#endif
    if (ready == 0) {
      continue;
    }
#ifdef _WIN32
    const int chunk = static_cast<int>(std::min<size_t>(data.size() - sent, 65536u));
    const int n = ::send(ToWinSocket(fd), data.data() + sent, chunk, kSendFlags);
    if (n == SOCKET_ERROR) {
      const int err = ::WSAGetLastError();
      if (err == WSAEWOULDBLOCK || err == WSAEINTR) {
        continue;
      }
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed writing HTTP request to Ollama"));
    }
#else
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, kSendFlags);
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        continue;
      }
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed writing HTTP request to Ollama"));
    }
#endif
    if (n == 0) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "Ollama closed socket during send"));
    }
    sent += static_cast<size_t>(n);
  }
  return OkStatus();
}

int PollReadable(NativeSocket fd, int wait_ms) noexcept {
#ifdef _WIN32
  WSAPOLLFD pfd{};
  pfd.fd = ToWinSocket(fd);
  pfd.events = POLLRDNORM;
  const int ready = ::WSAPoll(&pfd, 1, std::max(1, wait_ms));
  if (ready < 0) {
    return (::WSAGetLastError() == WSAEINTR) ? -1 : -2;
  }
  return ready;
#else
  pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int ready = ::poll(&pfd, 1, std::max(1, wait_ms));
  if (ready < 0) {
    return (errno == EINTR) ? -1 : -2;
  }
  return ready;
#endif
}

ptrdiff_t RecvNonBlocking(NativeSocket fd, char* buf, size_t len) noexcept {
#ifdef _WIN32
  const int chunk = static_cast<int>(std::min<size_t>(len, 65536u));
  const int n = ::recv(ToWinSocket(fd), buf, chunk, 0);
  if (n == SOCKET_ERROR) {
    const int err = ::WSAGetLastError();
    return (err == WSAEWOULDBLOCK || err == WSAEINTR) ? -1 : -2;
  }
  return static_cast<ptrdiff_t>(n);
#else
  const ssize_t n = ::recv(fd, buf, len, 0);
  if (n < 0) {
    return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? -1 : -2;
  }
  return static_cast<ptrdiff_t>(n);
#endif
}

Status StreamNdjsonPost(const OllamaEndpoint& endpoint, std::string_view path,
                        std::string_view req_body, const std::atomic<bool>* cancel,
                        const StreamHeadersCallback& on_headers,
                        const StreamNdjsonLineCallback& on_line, std::string_view stream_label) {
  const uint32_t idle_timeout_ms = std::max<uint32_t>(250u, endpoint.timeout_ms);

  SVPP_ASSIGN_OR_RETURN(NativeSocket raw_fd,
                        ConnectLoopback(endpoint.port, idle_timeout_ms, cancel));
  SocketGuard sock(raw_fd);

  const std::string http_req = BuildHttpRequest("POST", path, endpoint.port, req_body);
  SVPP_RETURN_IF_ERROR(SendAll(sock.fd, http_req, idle_timeout_ms, cancel));

  bool headers_parsed = false;
  bool is_chunked = false;
  bool saw_done = false;
  bool stopped_early = false;
  std::string raw_hdr_buf;
  ChunkedDecoder chunked;
  std::string payload_buf;

  auto process_lines = [&](bool flush_trailing) -> Status {
    while (true) {
      const size_t nl = payload_buf.find('\n');
      if (nl == std::string::npos && !flush_trailing) {
        if (payload_buf.size() > kMaxNdjsonBufferBytes) {
          return std::unexpected(Error::Make(
              ErrorCode::kIo, fmt::format("NDJSON line exceeded limit on {}", stream_label)));
        }
        break;
      }
      std::string line;
      if (nl != std::string::npos) {
        line = payload_buf.substr(0, nl);
        payload_buf.erase(0, nl + 1u);
      } else {
        line = std::move(payload_buf);
        payload_buf.clear();
      }
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
      }
      if (line.empty()) {
        if (nl == std::string::npos) {
          break;
        }
        continue;
      }
      SVPP_RETURN_IF_ERROR(on_line(line, saw_done));
      if (saw_done || nl == std::string::npos) {
        break;
      }
    }
    return OkStatus();
  };

  std::array<char, 4096> buf{};
  auto last_activity = Clock::now();
  while (!saw_done) {
    if (IsCancelled(cancel)) {
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Ollama request cancelled"));
    }
    const auto now = Clock::now();
    const auto idle_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_activity).count();
    if (std::cmp_greater_equal(idle_ms, idle_timeout_ms)) {
      return std::unexpected(Error::Make(ErrorCode::kTimeLimit,
                                         fmt::format("timed out waiting for {}", stream_label)));
    }
    const int wait_ms =
        static_cast<int>(std::min<int64_t>(50, static_cast<int64_t>(idle_timeout_ms) - idle_ms));
    const int ready = PollReadable(sock.fd, std::max(1, wait_ms));
    if (ready == -1) {
      continue;
    }
    if (ready < -1) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("poll failed reading {}", stream_label)));
    }
    if (ready == 0) {
      continue;
    }
    const ptrdiff_t n = RecvNonBlocking(sock.fd, buf.data(), buf.size());
    if (n == -1) {
      continue;
    }
    if (n < -1) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("failed reading {}", stream_label)));
    }
    if (n == 0) {
      break;
    }
    last_activity = Clock::now();
    std::string_view incoming(buf.data(), static_cast<size_t>(n));
    if (!headers_parsed) {
      if (raw_hdr_buf.size() + incoming.size() > kMaxHttpHeaderBytes + buf.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "HTTP response headers from Ollama exceeded size limit"));
      }
      raw_hdr_buf.append(incoming);
      const size_t sep = raw_hdr_buf.find("\r\n\r\n");
      if (sep == std::string::npos) {
        if (raw_hdr_buf.size() > kMaxHttpHeaderBytes) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "HTTP response headers from Ollama exceeded size limit"));
        }
        continue;
      }
      const std::string_view hdrs(raw_hdr_buf.data(), sep);
      if (on_headers) {
        SVPP_RETURN_IF_ERROR(on_headers(hdrs, ParseHttpStatusCode(hdrs), stopped_early));
        if (stopped_early) {
          return OkStatus();
        }
      } else {
        SVPP_RETURN_IF_ERROR(ValidateStatusLine(hdrs));
      }
      is_chunked = HasHeaderChunkedEncoding(hdrs);
      headers_parsed = true;
      incoming = std::string_view(raw_hdr_buf.data() + sep + 4u, raw_hdr_buf.size() - (sep + 4u));
    }
    if (!incoming.empty()) {
      if (is_chunked) {
        SVPP_RETURN_IF_ERROR(chunked.Feed(incoming, payload_buf));
      } else {
        if (payload_buf.size() + incoming.size() > kMaxNdjsonBufferBytes) {
          return std::unexpected(Error::Make(
              ErrorCode::kIo, fmt::format("NDJSON buffer exceeded limit on {}", stream_label)));
        }
        payload_buf.append(incoming);
      }
      SVPP_RETURN_IF_ERROR(process_lines(false));
      if (is_chunked && chunked.Done()) {
        break;
      }
    }
  }

  if (!headers_parsed) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "malformed HTTP response from Ollama"));
  }
  if (is_chunked && !chunked.Done()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("truncated chunked HTTP stream on {}", stream_label)));
  }
  if (!saw_done) {
    SVPP_RETURN_IF_ERROR(process_lines(true));
  }
  return OkStatus();
}

}  // namespace detail

Status OllamaClient::ValidateLoopback() const {
  if (endpoint_.host != "127.0.0.1" && endpoint_.host != "localhost") {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("refusing non-loopback Ollama host '{}' (loopback-only policy)",
                                endpoint_.host)));
  }
  if (endpoint_.port == 0u) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "refusing invalid Ollama port 0"));
  }
  return OkStatus();
}

Result<std::string> OllamaClient::RawHttpRequest(std::string_view method, std::string_view path,
                                                 std::string_view body,
                                                 const std::atomic<bool>* cancel,
                                                 uint32_t timeout_override_ms) const {
  SVPP_RETURN_IF_ERROR(ValidateLoopback());
  const uint32_t eff_timeout = (timeout_override_ms > 0u)
                                   ? timeout_override_ms
                                   : std::max<uint32_t>(200u, endpoint_.timeout_ms);

  SVPP_ASSIGN_OR_RETURN(detail::NativeSocket raw_fd,
                        detail::ConnectLoopback(endpoint_.port, eff_timeout, cancel));
  detail::SocketGuard sock(raw_fd);

  const std::string req = detail::BuildHttpRequest(method, path, endpoint_.port, body);
  SVPP_RETURN_IF_ERROR(detail::SendAll(sock.fd, req, eff_timeout, cancel));

  std::string resp;
  std::array<char, 4096> buf{};
  const auto deadline = detail::Clock::now() + std::chrono::milliseconds(eff_timeout);
  while (true) {
    if (detail::IsCancelled(cancel)) {
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Ollama request cancelled"));
    }
    const auto now = detail::Clock::now();
    if (now >= deadline) {
      return std::unexpected(
          Error::Make(ErrorCode::kTimeLimit, "timed out waiting for Ollama HTTP response"));
    }
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const int ready = detail::PollReadable(
        sock.fd, static_cast<int>(std::min<int64_t>(50, std::max<int64_t>(1, rem_ms))));
    if (ready == -1) {
      continue;
    }
    if (ready < -1) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "poll failed reading Ollama response"));
    }
    if (ready == 0) {
      continue;
    }
    const ptrdiff_t n = detail::RecvNonBlocking(sock.fd, buf.data(), buf.size());
    if (n == -1) {
      continue;
    }
    if (n < -1) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed reading Ollama response"));
    }
    if (n == 0) {
      break;
    }
    if (resp.size() + static_cast<size_t>(n) > detail::kMaxHttpResponseBytes) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "Ollama HTTP response exceeded maximum size limit"));
    }
    resp.append(buf.data(), static_cast<size_t>(n));
  }

  const size_t sep = resp.find("\r\n\r\n");
  if (sep == std::string::npos) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "malformed HTTP response from Ollama"));
  }
  if (sep > detail::kMaxHttpHeaderBytes) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "HTTP response headers from Ollama exceeded size limit"));
  }
  const std::string_view hdrs(resp.data(), sep);
  SVPP_RETURN_IF_ERROR(detail::ValidateStatusLine(hdrs));

  const std::string_view raw_body(resp.data() + sep + 4u, resp.size() - (sep + 4u));
  if (detail::HasHeaderChunkedEncoding(hdrs)) {
    detail::ChunkedDecoder dec;
    std::string decoded;
    SVPP_RETURN_IF_ERROR(dec.Feed(raw_body, decoded));
    if (!dec.Done()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated chunked HTTP response from Ollama"));
    }
    return decoded;
  }
  return std::string(raw_body);
}

}  // namespace svpp::ai
