// =============================================================================
// host_linux.cpp — Native Linux WebKitGTK (or Headless `--web`) Host for SV++
// =============================================================================

#include <fmt/format.h>

#include <optional>
#include <string>

#include "native_host.hpp"

#ifdef SVPP_HAS_WEBKITGTK
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#endif

namespace svpp::studio {

std::optional<std::string> PickNativeDesktopFile() {
  return std::nullopt;
}

std::optional<std::string> PickNativeDesktopFolder() {
  return std::nullopt;
}

std::optional<std::string> PickNativeDesktopSavePath(const NativeSaveDialogOptions& /*options*/) {
  return std::nullopt;
}

void ReleaseNativeSecurityScopedResources() {}

int RunNativeDesktopWindow(const std::string& url, const std::string& title,
                           NativeHostCallbacks callbacks) {
#ifdef SVPP_HAS_WEBKITGTK
  if (gtk_init_check(nullptr, nullptr)) {
    GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), title.c_str());
    gtk_window_set_default_size(GTK_WINDOW(window), 1440, 900);
    GtkWidget* webview = webkit_web_view_new();
    gtk_container_add(GTK_CONTAINER(window), webview);
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(webview), url.c_str());
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);
    gtk_widget_show_all(window);
    gtk_main();
    if (callbacks.on_shutdown) {
      callbacks.on_shutdown();
    }
    return 0;
  }
#else
  (void)title;
  (void)callbacks;
#endif
  fmt::print("SV++ Studio (web mode) listening at {}\n", url);
  return 0;
}

}  // namespace svpp::studio
