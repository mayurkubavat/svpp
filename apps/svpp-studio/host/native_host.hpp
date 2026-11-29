// =============================================================================
// native_host.hpp — Cross-Platform Native Desktop Host Bridge for SV++ Studio
// =============================================================================

#pragma once

#include <functional>
#include <optional>
#include <string>

#include "studio_controller.hpp"

namespace svpp::studio {

/// Host callbacks invoked from native macOS/Linux menus and OS file-open events.
struct NativeHostCallbacks {
  std::function<bool(const std::string& path)> on_open_file;
  std::function<bool(const std::string& folder_path)> on_open_folder;
  std::function<void()> on_shutdown;
};

[[nodiscard]] std::optional<std::string> PickNativeDesktopFile();
[[nodiscard]] std::optional<std::string> PickNativeDesktopFolder();
[[nodiscard]] std::optional<std::string> PickNativeDesktopSavePath(
    const NativeSaveDialogOptions& options);
void ReleaseNativeSecurityScopedResources();

int RunNativeDesktopWindow(const std::string& url, const std::string& title,
                           NativeHostCallbacks callbacks = {});

}  // namespace svpp::studio
