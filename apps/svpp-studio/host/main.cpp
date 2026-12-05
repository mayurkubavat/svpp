// =============================================================================
// apps/svpp-studio/host/main.cpp — Pure-C++23 SV++ Studio Entry Point
// =============================================================================

#include <fmt/format.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#if !(defined(__APPLE__) && defined(SVPP_MAS_SANDBOX))
#include "driver_server.hpp"
#endif
#include "native_host.hpp"
#include "studio_controller.hpp"

namespace {

#if !(defined(__APPLE__) && defined(SVPP_MAS_SANDBOX))
std::atomic<bool> g_stop_web{false};

void OnSignal(int /*sig*/) {
  g_stop_web.store(true);
}
#endif

std::filesystem::path ResolveExecutablePath(const char* argv0) {
  std::error_code ec;
#ifdef __APPLE__
  std::array<char, 4096> buf{};
  auto size = static_cast<uint32_t>(buf.size());
  if (_NSGetExecutablePath(buf.data(), &size) == 0) {
    auto canon = std::filesystem::weakly_canonical(buf.data(), ec);
    if (!ec && !canon.empty()) {
      return canon;
    }
    return {buf.data()};
  }
#elif defined(__linux__)
  std::array<char, 4096> buf{};
  const ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
  if (n > 0) {
    buf[static_cast<size_t>(n)] = '\0';
    auto canon = std::filesystem::weakly_canonical(buf.data(), ec);
    if (!ec && !canon.empty()) {
      return canon;
    }
    return {buf.data()};
  }
#elif defined(_WIN32)
  std::array<wchar_t, 4096> wbuf{};
  const DWORD n = ::GetModuleFileNameW(nullptr, wbuf.data(), static_cast<DWORD>(wbuf.size()));
  if (n > 0 && n < wbuf.size()) {
    std::filesystem::path raw_exe(std::wstring(wbuf.data(), static_cast<size_t>(n)));
    auto canon = std::filesystem::weakly_canonical(raw_exe, ec);
    if (!ec && !canon.empty()) {
      return canon;
    }
    return raw_exe;
  }
#endif
  if (argv0 != nullptr && argv0[0] != '\0') {
    auto canon = std::filesystem::weakly_canonical(argv0, ec);
    if (!ec && !canon.empty()) {
      return canon;
    }
    return {argv0};
  }
  return {};
}

std::filesystem::path FindDistDir(const std::filesystem::path& exe_path) {
  std::error_code ec;
  if (const char* env_dist = std::getenv("SVPP_DIST_DIR");
      env_dist != nullptr && env_dist[0] != '\0') {
    const std::filesystem::path p(env_dist);
    if (std::filesystem::exists(p / "index.html", ec)) {
      return p;
    }
  }
  if (!exe_path.empty()) {
    // 0. Windows MSIX / portable flat layout: <pkg>/svpp-studio.exe -> <pkg>/dist
    auto flat_dist = exe_path.parent_path() / "dist";
    if (std::filesystem::exists(flat_dist / "index.html", ec)) {
      return flat_dist;
    }
    const auto prefix = exe_path.parent_path().parent_path();
    // 1. macOS bundle: SV++.app/Contents/MacOS/svpp-studio -> ../Resources/dist
    auto mac_dist = prefix / "Resources" / "dist";
    if (std::filesystem::exists(mac_dist / "index.html", ec)) {
      return mac_dist;
    }
    // 2. Linux Snap/Flatpak/DEB FHS layout: <prefix>/bin/svpp-studio -> <prefix>/share/svpp/dist
    auto linux_dist = prefix / "share" / "svpp" / "dist";
    if (std::filesystem::exists(linux_dist / "index.html", ec)) {
      return linux_dist;
    }
  }
  // 3. Development checkout: apps/svpp-studio/dist
  auto dev_dist = std::filesystem::current_path(ec) / "apps" / "svpp-studio" / "dist";
  if (std::filesystem::exists(dev_dist / "index.html", ec)) {
    return dev_dist;
  }
  return dev_dist;
}

}  // namespace

int main(int argc, char** argv) {
  uint16_t driver_port = 7474;
  std::optional<uint16_t> ollama_port;
  bool web_only = false;
  std::optional<std::filesystem::path> open_file;
  std::optional<std::filesystem::path> layout_file;
  std::optional<std::filesystem::path> mailbox_dir;
  const std::filesystem::path exe_path = ResolveExecutablePath(argc > 0 ? argv[0] : "svpp-studio");
  std::filesystem::path dist_dir = FindDistDir(exe_path);

#if !(defined(__APPLE__) && defined(SVPP_MAS_SANDBOX))
  if (const char* snap_common = std::getenv("SNAP_USER_COMMON");
      snap_common != nullptr && snap_common[0] != '\0') {
    mailbox_dir = std::filesystem::path(snap_common) / "live-bridge";
  } else if (const char* xdg_state = std::getenv("XDG_STATE_HOME");
             xdg_state != nullptr && xdg_state[0] != '\0') {
    mailbox_dir = std::filesystem::path(xdg_state) / "svpp" / "live-bridge";
  } else if (const char* local_app_data = std::getenv("LOCALAPPDATA");
             local_app_data != nullptr && local_app_data[0] != '\0') {
    mailbox_dir = std::filesystem::path(local_app_data) / "SVpp" / "live-bridge";
  } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    mailbox_dir = std::filesystem::path(home) / ".svpp" / "live-bridge";
  }
#endif

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--web") {
      web_only = true;
    } else if (arg == "--driver" && i + 1 < argc) {
      driver_port = static_cast<uint16_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--ollama-port" && i + 1 < argc) {
      ollama_port = static_cast<uint16_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--dist" && i + 1 < argc) {
      dist_dir = argv[++i];
    } else if (arg == "--ui-bridge-dir" && i + 1 < argc) {
      mailbox_dir = argv[++i];
    } else if (arg == "--layout" && i + 1 < argc) {
      layout_file = argv[++i];
    } else if (arg.starts_with("-psn_")) {
      // Ignore macOS LaunchServices process serial number flag.
      continue;
    } else if (!arg.empty() && arg[0] != '-') {
      const std::filesystem::path candidate(arg);
      if (candidate.extension() == ".svppw") {
        layout_file = candidate;
      } else {
        open_file = candidate;
      }
    }
  }

  auto controller = std::make_shared<svpp::studio::StudioController>(mailbox_dir, driver_port);
  controller->SetExecutablePath(exe_path);
  if (ollama_port.has_value()) {
    controller->SetOllamaEndpoint({.host = "127.0.0.1", .port = *ollama_port, .timeout_ms = 10000});
  }
#if defined(__APPLE__) && defined(SVPP_MAS_SANDBOX)
  controller->SetNativeFilePicker(svpp::studio::PickNativeDesktopFile);
  controller->SetNativeFolderPicker(svpp::studio::PickNativeDesktopFolder);
  controller->SetNativeSavePicker(svpp::studio::PickNativeDesktopSavePath);
#else
  if (!web_only) {
    controller->SetNativeFilePicker(svpp::studio::PickNativeDesktopFile);
    controller->SetNativeFolderPicker(svpp::studio::PickNativeDesktopFolder);
    controller->SetNativeSavePicker(svpp::studio::PickNativeDesktopSavePath);
  }
#endif
  if (open_file.has_value()) {
    if (auto st = controller->LoadFile(*open_file); !st.has_value()) {
      fmt::print(stderr, "warning: {}\n", st.error().Format());
    }
  }
  if (layout_file.has_value()) {
    if (auto st = controller->LoadFile(*layout_file); !st.has_value()) {
      fmt::print(stderr, "warning: {}\n", st.error().Format());
    }
  }

#if defined(__APPLE__) && defined(SVPP_MAS_SANDBOX)
  // Mac App Store App Sandbox mode: never bind/listen on any TCP socket.
  // Static assets, RPCs, and live UI events flow in-process via
  // WKURLSchemeHandler (`svpp://app/`) + WKScriptMessageHandlerWithReply.
  (void)web_only;
  controller->SetDriverPort(0);
  const std::string url = "svpp://app/index.html";

  svpp::studio::NativeHostCallbacks callbacks;
  callbacks.on_open_file = [controller](const std::string& path) -> bool {
    if (auto st = controller->LoadFile(path); !st.has_value()) {
      fmt::print(stderr, "warning: {}\n", st.error().Format());
      return false;
    }
    return true;
  };
  callbacks.on_open_folder = [controller](const std::string& folder) -> bool {
    if (auto st = controller->LoadFolder(folder); !st.has_value()) {
      fmt::print(stderr, "warning: {}\n", st.error().Format());
      return false;
    }
    return true;
  };
  callbacks.on_shutdown = []() { svpp::studio::ReleaseNativeSecurityScopedResources(); };
  callbacks.in_process_controller = controller;
  callbacks.in_process_dist_dir = dist_dir;

  const int rc = svpp::studio::RunNativeDesktopWindow(url, "SV++", std::move(callbacks));
  svpp::studio::ReleaseNativeSecurityScopedResources();
  return rc;
#else
  svpp::studio::DriverServer server(*controller, dist_dir, driver_port);
  if (auto st = server.Start(); !st.has_value()) {
    fmt::print(stderr, "error: {}\n", st.error().Format());
    return 1;
  }
  // Propagate the actual bound loopback port (e.g. after ephemeral fallback on EADDRINUSE).
  controller->SetDriverPort(server.Port());

  const std::string url = fmt::format("http://127.0.0.1:{}/", server.Port());
  if (web_only) {
    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);
    fmt::print("SV++ (web mode) listening at {}\n", url);
    while (!g_stop_web.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.Stop();
    return 0;
  }

  svpp::studio::NativeHostCallbacks callbacks;
  callbacks.on_open_file = [controller](const std::string& path) -> bool {
    if (auto st = controller->LoadFile(path); !st.has_value()) {
      fmt::print(stderr, "warning: {}\n", st.error().Format());
      return false;
    }
    return true;
  };
  callbacks.on_open_folder = [controller](const std::string& folder) -> bool {
    if (auto st = controller->LoadFolder(folder); !st.has_value()) {
      fmt::print(stderr, "warning: {}\n", st.error().Format());
      return false;
    }
    return true;
  };
  callbacks.on_shutdown = []() { svpp::studio::ReleaseNativeSecurityScopedResources(); };

  const int rc = svpp::studio::RunNativeDesktopWindow(url, "SV++", std::move(callbacks));
  server.Stop();
  svpp::studio::ReleaseNativeSecurityScopedResources();
  return rc;
#endif
}
