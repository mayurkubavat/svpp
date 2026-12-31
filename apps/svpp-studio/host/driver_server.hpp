// =============================================================================
// driver_server.hpp — Concurrent Loopback HTTP/SSE Server for SV++ Studio Host
// =============================================================================
//
// Serves four surfaces on `127.0.0.1:<port>` (default 7474, or ephemeral `0`)
// with a bounded worker thread pool + dedicated bounded SSE subscriber slots so
// slow Ollama HTTP calls NEVER block `/ui/state`, waveform queries, stepping,
// cancellation RPCs, or live UI events:
//   - `GET  /ui/state`    : live `svpp.ui_state/1` snapshot (AI driver contract)
//   - `GET  /ui/events`   : Server-Sent Events stream (`ui_state`, `ollama_status`,
//                           `ollama_chunk`, `ollama_job`)
//   - `POST /ui/command`  : applies `UiCommand` JSON and returns updated `UiState`
//   - `POST /api/rpc`     : dispatches `StudioController::DispatchRpc`
//   - `GET  /<asset>`     : serves static `apps/svpp-studio/dist/` files
// =============================================================================

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#ifndef _WIN32
#include <pthread.h>
#endif
#include <thread>
#include <vector>

#include "studio_controller.hpp"
#include "svpp/base/error.hpp"

namespace svpp::studio {

class DriverServer {
 public:
  static constexpr size_t kWorkerThreadCount = 8;
  static constexpr size_t kMaxPendingConnections = 64;
  static constexpr size_t kMaxSseClients = 16;

  DriverServer(StudioController& controller, std::filesystem::path dist_dir, uint16_t port = 7474);
  ~DriverServer();

  DriverServer(const DriverServer&) = delete;
  DriverServer& operator=(const DriverServer&) = delete;

  [[nodiscard]] Status Start();
  void Stop();

  [[nodiscard]] uint16_t Port() const noexcept { return bound_port_; }
  [[nodiscard]] uint32_t BoundAddrHostOrder() const noexcept { return bound_addr_host_; }
  [[nodiscard]] std::string BoundAddress() const;
  [[nodiscard]] bool UsedEphemeralFallback() const noexcept { return used_ephemeral_fallback_; }
  [[nodiscard]] const std::string& AuthToken() const noexcept { return auth_token_; }
  [[nodiscard]] const std::filesystem::path& TokenFilePath() const noexcept {
    return token_file_path_;
  }
  [[nodiscard]] static std::filesystem::path TokenFilePathForPort(uint16_t port);

 private:
  struct SseSlot {
    std::atomic<bool> done{false};
    std::thread thread;
  };

  void AcceptLoop();
  void WorkerLoop();
#ifndef _WIN32
  static void* WorkerThreadEntry(void* arg);
#endif
  /// Handles a client connection. Returns true if ownership of `client_fd` was
  /// transferred to an SSE subscriber thread (caller must NOT close it).
#ifdef _WIN32
  using SocketHandle = intptr_t;
  static constexpr SocketHandle kInvalidSocketHandle = static_cast<SocketHandle>(-1);
#else
  using SocketHandle = int;
  static constexpr SocketHandle kInvalidSocketHandle = -1;
#endif

  bool HandleClient(SocketHandle client_fd);
  bool DispatchSseClient(SocketHandle client_fd, std::string allowed_origin);
  void ServeSseClient(SocketHandle client_fd, const std::shared_ptr<SseSlot>& slot,
                      const std::string& allowed_origin);
  void ReapFinishedSseSlotsLocked();

  StudioController& controller_;
  std::filesystem::path dist_dir_;
  uint16_t requested_port_ = 7474;
  uint16_t bound_port_ = 0;
  uint32_t bound_addr_host_ = 0;
  bool used_ephemeral_fallback_ = false;
  std::string auth_token_;
  std::filesystem::path token_file_path_;
  SocketHandle listen_fd_ = kInvalidSocketHandle;
  std::atomic<bool> running_{false};

  std::thread accept_thread_;
#ifdef _WIN32
  std::vector<std::thread> workers_;
#else
  std::vector<pthread_t> posix_workers_;
#endif

  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::deque<SocketHandle> pending_fds_;

  std::mutex sse_mu_;
  std::vector<std::shared_ptr<SseSlot>> sse_slots_;
};

}  // namespace svpp::studio
