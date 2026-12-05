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
#include <unordered_set>
#include <utility>

#include "ollama_internal.hpp"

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
  std::string lower;
  lower.reserve(headers.size());
  for (char c : headers) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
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

void ChunkedDecoder::Feed(std::string_view raw, std::string& out) {
  buf_.append(raw);
  while (!done_) {
    if (need_crlf_) {
      if (buf_.size() < 2u) {
        return;
      }
      buf_.erase(0, 2u);
      need_crlf_ = false;
    }
    if (remaining_ == 0u) {
      const size_t eol = buf_.find("\r\n");
      if (eol == std::string::npos) {
        return;
      }
      std::string size_str = buf_.substr(0, eol);
      if (const size_t semi = size_str.find(';'); semi != std::string::npos) {
        size_str.resize(semi);
      }
      buf_.erase(0, eol + 2u);
      const auto chunk_sz = static_cast<size_t>(std::strtoull(size_str.c_str(), nullptr, 16));
      if (chunk_sz == 0u) {
        done_ = true;
        return;
      }
      remaining_ = chunk_sz;
    }
    const size_t take = std::min(remaining_, buf_.size());
    if (take == 0u) {
      return;
    }
    out.append(buf_.data(), take);
    buf_.erase(0, take);
    remaining_ -= take;
    if (remaining_ == 0u) {
      need_crlf_ = true;
    }
  }
}

Result<NativeSocket> ConnectLoopback(uint16_t port, uint32_t timeout_ms,
                                     const std::atomic<bool>* cancel) {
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

}  // namespace detail

namespace {

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string BuildGenerateBody(std::string_view model, std::string_view system_prompt,
                              std::string_view user_prompt, bool stream, uint32_t max_tokens) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strncpy(doc, root, "model", model.data(), model.size());
  yyjson_mut_obj_add_strncpy(doc, root, "system", system_prompt.data(), system_prompt.size());
  yyjson_mut_obj_add_strncpy(doc, root, "prompt", user_prompt.data(), user_prompt.size());
  yyjson_mut_obj_add_bool(doc, root, "stream", stream);
  yyjson_mut_obj_add_strncpy(doc, root, "keep_alive", kDefaultKeepAlive.data(),
                             kDefaultKeepAlive.size());
  yyjson_mut_val* opts = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_uint(doc, opts, "num_predict", max_tokens);
  yyjson_mut_obj_add_val(doc, root, "options", opts);
  return detail::WriteMut(doc);
}

std::unordered_set<std::string> ParsePsLoadedModels(std::string_view ps_body) {
  std::unordered_set<std::string> loaded;
  yyjson_doc* doc = yyjson_read(ps_body.data(), ps_body.size(), 0);
  if (doc == nullptr) {
    return loaded;
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (yyjson_val* arr = yyjson_obj_get(root, "models"); arr != nullptr && yyjson_is_arr(arr)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(arr, idx, max, item) {
      if (yyjson_val* name = yyjson_obj_get(item, "name"); name != nullptr && yyjson_is_str(name)) {
        loaded.emplace(yyjson_get_str(name), yyjson_get_len(name));
      }
      if (yyjson_val* model = yyjson_obj_get(item, "model");
          model != nullptr && yyjson_is_str(model)) {
        loaded.emplace(yyjson_get_str(model), yyjson_get_len(model));
      }
    }
  }
  yyjson_doc_free(doc);
  return loaded;
}

}  // namespace

OllamaModelCapabilities OllamaClient::InferModelCapabilities(std::string_view model_name,
                                                             std::string_view family) {
  const std::string low = ToLowerAscii(model_name);
  const std::string fam = ToLowerAscii(family);

  OllamaModelCapabilities caps;
  caps.chat = true;

  const bool is_vl =
      low.find("vl") != std::string::npos || low.find("vision") != std::string::npos ||
      low.find("llava") != std::string::npos || low.find("moondream") != std::string::npos ||
      low.find("minicpm-v") != std::string::npos || fam.find("vl") != std::string::npos ||
      fam.find("clip") != std::string::npos;
  caps.vision = is_vl;

  const bool is_embed =
      low.find("embed") != std::string::npos || low.find("bge-") != std::string::npos;
  if (is_embed) {
    caps.chat = false;
    caps.tools = false;
    return caps;
  }

  // Known local models with native Ollama tool-calling templates.
  const bool strong_tool_family =
      low.find("qwen2.5") != std::string::npos || low.find("qwen3") != std::string::npos ||
      low.find("llama3.1") != std::string::npos || low.find("llama3.2") != std::string::npos ||
      low.find("llama3.3") != std::string::npos || low.find("mistral") != std::string::npos ||
      low.find("mixtral") != std::string::npos || low.find("firefunction") != std::string::npos ||
      low.find("command-r") != std::string::npos || low.find("deepseek-r1") != std::string::npos ||
      low.find("gpt-oss") != std::string::npos || low.find("granite3") != std::string::npos;

  // Vision-only / VL models (e.g., qwen2.5vl, llava) generally lack reliable agent tool calling.
  if (is_vl) {
    caps.tools = false;
    caps.vision_only_warning = true;
    return caps;
  }

  // Gemma 2/3 and older models often reject `tools` on Ollama unless fine-tuned.
  if (low.find("gemma") != std::string::npos || low.find("phi3") != std::string::npos ||
      low.find("codellama") != std::string::npos) {
    caps.tools = false;
    return caps;
  }

  caps.tools = strong_tool_family;
  return caps;
}

Status OllamaClient::ValidateLoopback() const {
  if (endpoint_.host != "127.0.0.1" && endpoint_.host != "localhost") {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("refusing non-loopback Ollama host '{}' (loopback-only policy)",
                                endpoint_.host)));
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
    resp.append(buf.data(), static_cast<size_t>(n));
  }

  const size_t sep = resp.find("\r\n\r\n");
  if (sep == std::string::npos) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "malformed HTTP response from Ollama"));
  }
  const std::string_view hdrs(resp.data(), sep);
  SVPP_RETURN_IF_ERROR(detail::ValidateStatusLine(hdrs));

  const std::string_view raw_body(resp.data() + sep + 4u, resp.size() - (sep + 4u));
  if (detail::HasHeaderChunkedEncoding(hdrs)) {
    detail::ChunkedDecoder dec;
    std::string decoded;
    dec.Feed(raw_body, decoded);
    return decoded;
  }
  return std::string(raw_body);
}

Result<std::vector<OllamaModelInfo>> OllamaClient::ListModelInfos(
    const std::atomic<bool>* cancel, uint32_t timeout_override_ms) const {
  SVPP_ASSIGN_OR_RETURN(const std::string tags_body,
                        RawHttpRequest("GET", "/api/tags", "", cancel, timeout_override_ms));

  std::unordered_set<std::string> loaded_vram;
  const uint32_t ps_timeout =
      (timeout_override_ms > 0u) ? std::min<uint32_t>(timeout_override_ms, 600u) : 600u;
  if (auto ps_res = RawHttpRequest("GET", "/api/ps", "", cancel, ps_timeout); ps_res.has_value()) {
    loaded_vram = ParsePsLoadedModels(*ps_res);
  }

  yyjson_doc* doc = yyjson_read(tags_body.data(), tags_body.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid JSON from Ollama /api/tags"));
  }

  std::vector<OllamaModelInfo> infos;
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (yyjson_val* arr = yyjson_obj_get(root, "models"); arr != nullptr && yyjson_is_arr(arr)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(arr, idx, max, item) {
      yyjson_val* name = yyjson_obj_get(item, "name");
      if (name == nullptr || !yyjson_is_str(name)) {
        continue;
      }
      OllamaModelInfo info;
      info.name.assign(yyjson_get_str(name), yyjson_get_len(name));
      if (yyjson_val* sz = yyjson_obj_get(item, "size"); sz != nullptr && yyjson_is_uint(sz)) {
        info.size_bytes = yyjson_get_uint(sz);
      }
      if (yyjson_val* det = yyjson_obj_get(item, "details"); det != nullptr && yyjson_is_obj(det)) {
        if (yyjson_val* ps = yyjson_obj_get(det, "parameter_size");
            ps != nullptr && yyjson_is_str(ps)) {
          info.parameter_size.assign(yyjson_get_str(ps), yyjson_get_len(ps));
        }
        if (yyjson_val* ql = yyjson_obj_get(det, "quantization_level");
            ql != nullptr && yyjson_is_str(ql)) {
          info.quantization.assign(yyjson_get_str(ql), yyjson_get_len(ql));
        }
        if (yyjson_val* fam = yyjson_obj_get(det, "family"); fam != nullptr && yyjson_is_str(fam)) {
          info.family.assign(yyjson_get_str(fam), yyjson_get_len(fam));
        }
      }
      info.loaded_in_vram = loaded_vram.contains(info.name);
      info.capabilities = InferModelCapabilities(info.name, info.family);
      infos.push_back(std::move(info));
    }
  }
  yyjson_doc_free(doc);
  return infos;
}

uint32_t OllamaClient::QueryModelContextLength(std::string_view model,
                                               const std::atomic<bool>* cancel) const {
  if (model.empty()) {
    return kDefaultContextLength;
  }
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strncpy(doc, root, "model", model.data(), model.size());
  const std::string body = detail::WriteMut(doc);

  auto resp = RawHttpRequest("POST", "/api/show", body, cancel, 700u);
  if (!resp.has_value()) {
    return kDefaultContextLength;
  }
  yyjson_doc* rdoc = yyjson_read(resp->data(), resp->size(), 0);
  if (rdoc == nullptr) {
    return kDefaultContextLength;
  }
  uint32_t ctx = kDefaultContextLength;
  yyjson_val* rroot = yyjson_doc_get_root(rdoc);
  if (yyjson_val* mi = yyjson_obj_get(rroot, "model_info"); mi != nullptr && yyjson_is_obj(mi)) {
    yyjson_obj_iter iter = yyjson_obj_iter_with(mi);
    yyjson_val* key = nullptr;
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
      const std::string_view ksv(yyjson_get_str(key), yyjson_get_len(key));
      if (ksv.ends_with(".context_length")) {
        yyjson_val* val = yyjson_obj_iter_get_val(key);
        if (val != nullptr && yyjson_is_uint(val) && yyjson_get_uint(val) >= 1024u) {
          ctx = static_cast<uint32_t>(std::min<uint64_t>(yyjson_get_uint(val), 1048576u));
          break;
        }
      }
    }
  }
  yyjson_doc_free(rdoc);
  return ctx;
}

Result<std::vector<std::string>> OllamaClient::ListModels(const std::atomic<bool>* cancel) const {
  SVPP_ASSIGN_OR_RETURN(const std::string body, RawHttpRequest("GET", "/api/tags", "", cancel));
  yyjson_doc* doc = yyjson_read(body.data(), body.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid JSON from Ollama /api/tags"));
  }
  std::vector<std::string> models;
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (yyjson_val* arr = yyjson_obj_get(root, "models"); arr != nullptr && yyjson_is_arr(arr)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(arr, idx, max, item) {
      if (yyjson_val* name = yyjson_obj_get(item, "name"); name != nullptr && yyjson_is_str(name)) {
        models.emplace_back(yyjson_get_str(name), yyjson_get_len(name));
      }
    }
  }
  yyjson_doc_free(doc);
  return models;
}

OllamaHealth OllamaClient::ProbeHealth(const ModelRouter& router, uint32_t probe_timeout_ms) const {
  OllamaHealth health;
  health.host = endpoint_.host;
  health.port = endpoint_.port;
  if (auto lb = ValidateLoopback(); !lb.has_value()) {
    health.error = lb.error().message;
    return health;
  }

  const uint32_t eff_ms = std::min<uint32_t>(std::max<uint32_t>(150u, probe_timeout_ms),
                                             std::max<uint32_t>(150u, endpoint_.timeout_ms));
  auto infos_res = ListModelInfos(nullptr, eff_ms);
  if (!infos_res.has_value()) {
    health.error = infos_res.error().message;
    return health;
  }

  health.model_infos = std::move(*infos_res);
  health.models.reserve(health.model_infos.size());
  for (const OllamaModelInfo& info : health.model_infos) {
    health.models.push_back(info.name);
  }
  health.reachable = true;
  if (!health.models.empty()) {
    if (auto fast = router.ResolveFromInstalled(health.models, ModelRole::kFast);
        fast.has_value()) {
      health.fast_model = fast->resolved;
    }
    if (auto coder = router.ResolveFromInstalled(health.models, ModelRole::kCoder);
        coder.has_value()) {
      health.coder_model = coder->resolved;
    }
  } else {
    health.error = "Ollama reachable, but no local models are installed";
  }
  return health;
}

Result<std::string> OllamaClient::Generate(std::string_view model, std::string_view system_prompt,
                                           std::string_view user_prompt, uint32_t max_tokens,
                                           const std::atomic<bool>* cancel) const {
  const std::string req_body =
      BuildGenerateBody(model, system_prompt, user_prompt, false, max_tokens);
  SVPP_ASSIGN_OR_RETURN(const std::string resp_body,
                        RawHttpRequest("POST", "/api/generate", req_body, cancel));

  yyjson_doc* rdoc = yyjson_read(resp_body.data(), resp_body.size(), 0);
  if (rdoc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid JSON from Ollama /api/generate"));
  }
  yyjson_val* rroot = yyjson_doc_get_root(rdoc);
  if (yyjson_val* err = yyjson_obj_get(rroot, "error"); err != nullptr && yyjson_is_str(err)) {
    std::string msg(yyjson_get_str(err), yyjson_get_len(err));
    yyjson_doc_free(rdoc);
    return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("Ollama error: {}", msg)));
  }
  yyjson_val* rtext = yyjson_obj_get(rroot, "response");
  if (rtext == nullptr || !yyjson_is_str(rtext)) {
    yyjson_doc_free(rdoc);
    return std::unexpected(Error::Make(ErrorCode::kIo, "Ollama response missing 'response' field"));
  }
  std::string out(yyjson_get_str(rtext), yyjson_get_len(rtext));
  yyjson_doc_free(rdoc);
  return out;
}

Result<std::string> OllamaClient::GenerateStream(
    std::string_view model, std::string_view system_prompt, std::string_view user_prompt,
    const StreamCallback& on_chunk, const std::atomic<bool>* cancel, uint32_t max_tokens) const {
  SVPP_RETURN_IF_ERROR(ValidateLoopback());
  const uint32_t idle_timeout_ms = std::max<uint32_t>(250u, endpoint_.timeout_ms);
  const std::string req_body =
      BuildGenerateBody(model, system_prompt, user_prompt, true, max_tokens);

  SVPP_ASSIGN_OR_RETURN(detail::NativeSocket raw_fd,
                        detail::ConnectLoopback(endpoint_.port, idle_timeout_ms, cancel));
  detail::SocketGuard sock(raw_fd);

  const std::string req =
      detail::BuildHttpRequest("POST", "/api/generate", endpoint_.port, req_body);
  SVPP_RETURN_IF_ERROR(detail::SendAll(sock.fd, req, idle_timeout_ms, cancel));

  bool headers_parsed = false;
  bool is_chunked = false;
  bool saw_done = false;
  std::string raw_hdr_buf;
  detail::ChunkedDecoder chunked;
  std::string payload_buf;
  std::string accumulated;

  auto process_lines = [&](bool flush_trailing) -> Status {
    while (true) {
      const size_t nl = payload_buf.find('\n');
      if (nl == std::string::npos && !flush_trailing) {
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
      yyjson_doc* ldoc = yyjson_read(line.data(), line.size(), 0);
      if (ldoc == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid NDJSON chunk from Ollama /api/generate"));
      }
      yyjson_val* root = yyjson_doc_get_root(ldoc);
      if (yyjson_val* err = yyjson_obj_get(root, "error"); err != nullptr && yyjson_is_str(err)) {
        std::string msg(yyjson_get_str(err), yyjson_get_len(err));
        yyjson_doc_free(ldoc);
        return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("Ollama error: {}", msg)));
      }
      if (yyjson_val* resp = yyjson_obj_get(root, "response");
          resp != nullptr && yyjson_is_str(resp)) {
        const std::string_view piece(yyjson_get_str(resp), yyjson_get_len(resp));
        if (!piece.empty()) {
          accumulated.append(piece);
          if (on_chunk) {
            on_chunk(piece);
          }
        }
      }
      if (yyjson_val* done = yyjson_obj_get(root, "done");
          done != nullptr && yyjson_is_bool(done) && yyjson_get_bool(done)) {
        saw_done = true;
      }
      yyjson_doc_free(ldoc);
      if (saw_done || nl == std::string::npos) {
        break;
      }
    }
    return OkStatus();
  };

  std::array<char, 4096> buf{};
  auto last_activity = detail::Clock::now();
  while (!saw_done) {
    if (detail::IsCancelled(cancel)) {
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Ollama request cancelled"));
    }
    const auto now = detail::Clock::now();
    const auto idle_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_activity).count();
    if (std::cmp_greater_equal(idle_ms, idle_timeout_ms)) {
      return std::unexpected(
          Error::Make(ErrorCode::kTimeLimit, "timed out waiting for Ollama stream chunk"));
    }
    const int wait_ms =
        static_cast<int>(std::min<int64_t>(50, static_cast<int64_t>(idle_timeout_ms) - idle_ms));
    const int ready = detail::PollReadable(sock.fd, std::max(1, wait_ms));
    if (ready == -1) {
      continue;
    }
    if (ready < -1) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "poll failed reading Ollama stream"));
    }
    if (ready == 0) {
      continue;
    }
    const ptrdiff_t n = detail::RecvNonBlocking(sock.fd, buf.data(), buf.size());
    if (n == -1) {
      continue;
    }
    if (n < -1) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed reading Ollama stream"));
    }
    if (n == 0) {
      break;
    }
    last_activity = detail::Clock::now();
    std::string_view incoming(buf.data(), static_cast<size_t>(n));
    if (!headers_parsed) {
      raw_hdr_buf.append(incoming);
      const size_t sep = raw_hdr_buf.find("\r\n\r\n");
      if (sep == std::string::npos) {
        continue;
      }
      const std::string_view hdrs(raw_hdr_buf.data(), sep);
      SVPP_RETURN_IF_ERROR(detail::ValidateStatusLine(hdrs));
      is_chunked = detail::HasHeaderChunkedEncoding(hdrs);
      headers_parsed = true;
      incoming = std::string_view(raw_hdr_buf.data() + sep + 4u, raw_hdr_buf.size() - (sep + 4u));
    }
    if (!incoming.empty()) {
      if (is_chunked) {
        chunked.Feed(incoming, payload_buf);
      } else {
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
  SVPP_RETURN_IF_ERROR(process_lines(true));
  return accumulated;
}

Result<ModelSelection> ModelRouter::ResolveFromInstalled(const std::vector<std::string>& installed,
                                                         ModelRole role) const {
  if (installed.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "no models installed in local Ollama"));
  }

  const std::string requested = (role == ModelRole::kFast)
                                    ? fast_override.value_or(std::string(kDefaultFastModel))
                                    : coder_override.value_or(std::string(kDefaultCoderModel));

  if (std::ranges::find(installed, requested) != installed.end()) {
    return ModelSelection{
        .role = role,
        .requested = requested,
        .resolved = requested,
        .fallback_used = false,
        .available_models = installed,
    };
  }

  std::string chosen = installed[0];
  for (const std::string& m : installed) {
    const auto caps = OllamaClient::InferModelCapabilities(m);
    if (role == ModelRole::kCoder && caps.tools &&
        (m.find("coder") != std::string::npos || m.find("qwen") != std::string::npos)) {
      chosen = m;
      break;
    }
    if (role == ModelRole::kFast && m.find("gemma") != std::string::npos) {
      chosen = m;
      break;
    }
  }
  return ModelSelection{
      .role = role,
      .requested = requested,
      .resolved = std::move(chosen),
      .fallback_used = true,
      .available_models = installed,
  };
}

Result<ModelSelection> ModelRouter::Resolve(const OllamaClient& client, ModelRole role,
                                            const std::atomic<bool>* cancel) const {
  SVPP_ASSIGN_OR_RETURN(std::vector<std::string> installed, client.ListModels(cancel));
  return ResolveFromInstalled(installed, role);
}

}  // namespace svpp::ai
