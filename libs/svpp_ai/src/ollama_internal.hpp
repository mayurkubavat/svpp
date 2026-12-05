// =============================================================================
// ollama_internal.hpp — Internal POSIX HTTP/1.1 & Chunked Decoding Helpers
// =============================================================================

#pragma once

#include <yyjson.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "svpp/base/error.hpp"

namespace svpp::ai::detail {

using Clock = std::chrono::steady_clock;

#ifdef _WIN32
using NativeSocket = intptr_t;
inline constexpr NativeSocket kInvalidSocket = static_cast<NativeSocket>(-1);
#else
using NativeSocket = int;
inline constexpr NativeSocket kInvalidSocket = -1;
#endif

inline constexpr int kSendFlags =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#else
    0;
#endif

[[nodiscard]] std::string WriteMut(yyjson_mut_doc* doc);
[[nodiscard]] bool IsCancelled(const std::atomic<bool>* cancel) noexcept;
[[nodiscard]] bool HasHeaderChunkedEncoding(std::string_view headers);
[[nodiscard]] int ParseHttpStatusCode(std::string_view headers);
[[nodiscard]] Status ValidateStatusLine(std::string_view headers);
[[nodiscard]] std::string BuildHttpRequest(std::string_view method, std::string_view path,
                                           uint16_t port, std::string_view body);
[[nodiscard]] Result<NativeSocket> ConnectLoopback(uint16_t port, uint32_t timeout_ms,
                                                   const std::atomic<bool>* cancel);
[[nodiscard]] Status SendAll(NativeSocket fd, std::string_view data, uint32_t timeout_ms,
                             const std::atomic<bool>* cancel);
/// Polls a socket for readability (`wait_ms` > 0). Returns >0 if ready, 0 on timeout,
/// -1 on transient EINTR, -2 on fatal error.
[[nodiscard]] int PollReadable(NativeSocket fd, int wait_ms) noexcept;
/// Non-blocking recv wrapper. Returns >0 bytes, 0 on EOF, -1 on would-block/EINTR, -2 on error.
[[nodiscard]] ptrdiff_t RecvNonBlocking(NativeSocket fd, char* buf, size_t len) noexcept;

struct SocketGuard {
  NativeSocket fd = kInvalidSocket;
  ~SocketGuard();
  SocketGuard(const SocketGuard&) = delete;
  SocketGuard& operator=(const SocketGuard&) = delete;
  explicit SocketGuard(NativeSocket f) : fd(f) {}
};

/// Incremental HTTP/1.1 `Transfer-Encoding: chunked` decoder.
class ChunkedDecoder {
 public:
  void Feed(std::string_view raw, std::string& out);
  [[nodiscard]] bool Done() const noexcept { return done_; }

 private:
  std::string buf_;
  size_t remaining_ = 0u;
  bool need_crlf_ = false;
  bool done_ = false;
};

}  // namespace svpp::ai::detail
