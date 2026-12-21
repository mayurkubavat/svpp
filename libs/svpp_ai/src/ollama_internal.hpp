/// @file ollama_internal.hpp
/// @brief Internal POSIX/Winsock HTTP/1.1, chunked decoding, and NDJSON streaming helpers
///        shared across `ollama_http.cpp`, `ollama_models.cpp`, `ollama_generate.cpp`, and
///        `ollama_chat.cpp` (`libs/svpp_ai`).
///
/// Architectural invariants:
///   - `svpp_ai` is the ONLY library allowed to include OS socket headers.
///   - All HTTP header, response, and NDJSON line buffers enforce strict upper size caps.

#pragma once

#include <yyjson.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "svpp/ai/ollama.hpp"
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

/// Maximum HTTP header block size accepted from loopback Ollama (64 KiB).
inline constexpr size_t kMaxHttpHeaderBytes = size_t{64} * 1024u;
/// Maximum buffered HTTP response size accepted for non-streaming calls (64 MiB).
inline constexpr size_t kMaxHttpResponseBytes = size_t{64} * 1024u * 1024u;
/// Maximum single buffered NDJSON line / chunk size during streaming (16 MiB).
inline constexpr size_t kMaxNdjsonBufferBytes = size_t{16} * 1024u * 1024u;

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

/// Incremental HTTP/1.1 `Transfer-Encoding: chunked` decoder with strict hex & CRLF validation.
class ChunkedDecoder {
 public:
  [[nodiscard]] Status Feed(std::string_view raw, std::string& out);
  [[nodiscard]] bool Done() const noexcept { return done_; }

 private:
  std::string buf_;
  size_t remaining_ = 0u;
  bool need_crlf_ = false;
  bool done_ = false;
};

/// Callback invoked once HTTP response headers arrive. Set `stop_early = true` to finish cleanly
/// without reading body frames (e.g. HTTP 400 tool-rejection fallback).
using StreamHeadersCallback =
    std::function<Status(std::string_view headers, int status_code, bool& stop_early)>;

/// Callback invoked for each trimmed, non-empty NDJSON line. Set `saw_done = true` to terminate.
using StreamNdjsonLineCallback = std::function<Status(std::string_view line, bool& saw_done)>;

/// Shared loopback HTTP POST + optional chunked decoding + NDJSON streaming loop used by both
/// `OllamaClient::GenerateStream` and `OllamaClient::ChatStream`.
[[nodiscard]] Status StreamNdjsonPost(const OllamaEndpoint& endpoint, std::string_view path,
                                      std::string_view req_body, const std::atomic<bool>* cancel,
                                      const StreamHeadersCallback& on_headers,
                                      const StreamNdjsonLineCallback& on_line,
                                      std::string_view stream_label);

}  // namespace svpp::ai::detail
