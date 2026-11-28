// =============================================================================
// apps/svpp-studio/host/main.cpp — Pure-C++23 SV++ Studio Entry Point
// =============================================================================

#include <fmt/format.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "driver_server.hpp"
#include "studio_controller.hpp"

namespace svpp::studio {
int RunNativeDesktopWindow(const std::string& url, const std::string& title);
std::optional<std::string> PickNativeDesktopFile();
}  // namespace svpp::studio

namespace {

std::atomic<bool> g_stop_web{false};

void OnSignal(int /*sig*/) {
  g_stop_web.store(true);
}

std::filesystem::path FindDistDir(const char* argv0) {
  std::error_code ec;
  const auto exe = std::filesystem::canonical(argv0, ec);
  if (!ec) {
    // 1. macOS bundle: SV++.app/Contents/MacOS/svpp-studio -> ../Resources/dist
    const auto bundle_dist = exe.parent_path().parent_path() / "Resources" / "dist";
    if (std::filesystem::exists(bundle_dist / "index.html", ec)) {
      return bundle_dist;
    }
  }
  // 2. Development checkout: apps/svpp-studio/dist
  const auto dev_dist = std::filesystem::current_path() / "apps" / "svpp-studio" / "dist";
  if (std::filesystem::exists(dev_dist / "index.html", ec)) {
    return dev_dist;
  }
  return dev_dist;
}

}  // namespace

int main(int argc, char** argv) {
  uint16_t driver_port = 7474;
  bool web_only = false;
  std::optional<std::filesystem::path> open_file;
  std::optional<std::filesystem::path> mailbox_dir;
  std::filesystem::path dist_dir = FindDistDir(argc > 0 ? argv[0] : "svpp-studio");

  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    mailbox_dir = std::filesystem::path(home) / ".svpp" / "live-bridge";
  }

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--web") {
      web_only = true;
    } else if (arg == "--driver" && i + 1 < argc) {
      driver_port = static_cast<uint16_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--dist" && i + 1 < argc) {
      dist_dir = argv[++i];
    } else if (arg == "--ui-bridge-dir" && i + 1 < argc) {
      mailbox_dir = argv[++i];
    } else if (!arg.empty() && arg[0] != '-') {
      open_file = arg;
    }
  }

  svpp::studio::StudioController controller(mailbox_dir, driver_port);
  if (!web_only) {
    controller.SetNativeFilePicker(svpp::studio::PickNativeDesktopFile);
  }
  if (open_file.has_value()) {
    if (auto st = controller.LoadFile(*open_file); !st.has_value()) {
      fmt::print(stderr, "warning: {}\n", st.error().Format());
    }
  }

  svpp::studio::DriverServer server(controller, dist_dir, driver_port);
  if (auto st = server.Start(); !st.has_value()) {
    fmt::print(stderr, "error: {}\n", st.error().Format());
    return 1;
  }

  const std::string url = fmt::format("http://127.0.0.1:{}/", server.Port());
  if (web_only) {
    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);
    fmt::print("SV++ Studio (web mode) listening at {}\n", url);
    while (!g_stop_web.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.Stop();
    return 0;
  }

  const int rc = svpp::studio::RunNativeDesktopWindow(url, "SV++ Studio");
  server.Stop();
  return rc;
}
