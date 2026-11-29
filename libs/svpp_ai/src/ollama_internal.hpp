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
[[nodiscard]] Result<int> ConnectLoopback(uint16_t port, uint32_t timeout_ms,
                                          const std::atomic<bool>* cancel);
[[nodiscard]] Status SendAll(int fd, std::string_view data, uint32_t timeout_ms,
                             const std::atomic<bool>* cancel);

struct SocketGuard {
  int fd = -1;
  ~SocketGuard();
  SocketGuard(const SocketGuard&) = delete;
  SocketGuard& operator=(const SocketGuard&) = delete;
  explicit SocketGuard(int f) : fd(f) {}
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
