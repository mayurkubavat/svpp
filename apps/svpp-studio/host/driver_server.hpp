// =============================================================================
// driver_server.hpp — Loopback-Only POSIX HTTP Server for SV++ Studio & AI Driver
// =============================================================================
//
// Serves three surfaces on `127.0.0.1:<port>` (default 7474, or ephemeral `0`):
//   - `GET  /ui/state`    : live `svpp.ui_state/1` snapshot (AI driver contract)
//   - `POST /ui/command`  : applies `UiCommand` JSON and returns updated `UiState`
//   - `POST /api/rpc`     : dispatches `StudioController::DispatchRpc` for the
//                           React 18 + Dockview 8 + CodeMirror 6 frontend
//   - `GET  /<asset>`     : serves static `apps/svpp-studio/dist/` files for both
//                           native `WKWebView`/`WebKitGTK` and `--web` SSH mode
// =============================================================================

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <thread>

#include "studio_controller.hpp"
#include "svpp/base/error.hpp"

namespace svpp::studio {

class DriverServer {
 public:
  DriverServer(StudioController& controller, std::filesystem::path dist_dir, uint16_t port = 7474);
  ~DriverServer();

  DriverServer(const DriverServer&) = delete;
  DriverServer& operator=(const DriverServer&) = delete;

  [[nodiscard]] Status Start();
  void Stop();

  [[nodiscard]] uint16_t Port() const noexcept { return bound_port_; }

 private:
  void ServeLoop();
  void HandleClient(int client_fd);

  StudioController& controller_;
  std::filesystem::path dist_dir_;
  uint16_t requested_port_ = 7474;
  uint16_t bound_port_ = 0;
  int listen_fd_ = -1;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}  // namespace svpp::studio
