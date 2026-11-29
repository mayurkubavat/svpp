// =============================================================================
// host_linux.cpp — Native Linux WebKitGTK (or Headless `--web`) Host for SV++
// =============================================================================
//
// Supports Snap (`strict` confinement), Flatpak, and native desktop Linux:
//   - Portal-backed file/folder/save dialogs via `GtkFileChooserNative`
//     (routes automatically through `xdg-desktop-portal` inside Snap/Flatpak)
//   - Thread-safe dispatch onto the GTK main loop when invoked from
//     `DriverServer` worker threads
//   - Headless `--web` fallback when compiled without WebKitGTK or no display
// =============================================================================

#include <fmt/format.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "native_host.hpp"

#ifdef SVPP_HAS_WEBKITGTK
#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#endif

namespace svpp::studio {

namespace {

#ifdef SVPP_HAS_WEBKITGTK

std::mutex g_gtk_mu;
GtkWidget* g_main_window = nullptr;
std::atomic<bool> g_gtk_running{false};

template <typename Fn>
std::optional<std::string> RunOnGtkMainThread(Fn&& fn) {
  if (!g_gtk_running.load()) {
    return std::nullopt;
  }
  if (g_main_context_is_owner(g_main_context_default()) != 0) {
    return fn();
  }
  struct InvokeCtx {
    Fn* func = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::optional<std::string> result;
  };
  InvokeCtx ctx;
  ctx.func = &fn;
  auto trampoline = [](gpointer data) -> gboolean {
    auto* c = static_cast<InvokeCtx*>(data);
    auto res = (*c->func)();
    {
      const std::scoped_lock lk(c->mu);
      c->result = std::move(res);
      c->done = true;
    }
    c->cv.notify_one();
    return G_SOURCE_REMOVE;
  };
  g_main_context_invoke_full(nullptr, G_PRIORITY_DEFAULT, trampoline, &ctx, nullptr);
  std::unique_lock lk(ctx.mu);
  ctx.cv.wait(lk, [&ctx] { return ctx.done; });
  return std::move(ctx.result);
}

void AddExtensionFilters(GtkFileChooser* chooser, const std::vector<std::string>& exts,
                         const char* filter_name) {
  if (exts.empty()) {
    return;
  }
  GtkFileFilter* filt = gtk_file_filter_new();
  gtk_file_filter_set_name(filt, filter_name);
  for (const std::string& ext : exts) {
    if (ext.empty()) {
      continue;
    }
    const std::string pat = "*." + ext;
    gtk_file_filter_add_pattern(filt, pat.c_str());
  }
  gtk_file_chooser_add_filter(chooser, filt);

  GtkFileFilter* all = gtk_file_filter_new();
  gtk_file_filter_set_name(all, "All Files");
  gtk_file_filter_add_pattern(all, "*");
  gtk_file_chooser_add_filter(chooser, all);
}

GtkWindow* ParentGtkWindow() {
  const std::scoped_lock lk(g_gtk_mu);
  return g_main_window != nullptr ? GTK_WINDOW(g_main_window) : nullptr;
}

#endif  // SVPP_HAS_WEBKITGTK

}  // namespace

std::optional<std::string> PickNativeDesktopFile() {
#ifdef SVPP_HAS_WEBKITGTK
  return RunOnGtkMainThread([]() -> std::optional<std::string> {
    GtkFileChooserNative* native = gtk_file_chooser_native_new(
        "Open SystemVerilog, Waveform, or Layout File", ParentGtkWindow(),
        GTK_FILE_CHOOSER_ACTION_OPEN, "_Open", "_Cancel");
    AddExtensionFilters(GTK_FILE_CHOOSER(native), {"sv", "svh", "v", "vh", "vcd", "fst", "svppw"},
                        "SystemVerilog / Waveforms / Layouts");
    std::optional<std::string> chosen;
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(native)) == GTK_RESPONSE_ACCEPT) {
      if (char* fname = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(native)); fname != nullptr) {
        chosen = std::string(fname);
        g_free(fname);
      }
    }
    g_object_unref(native);
    return chosen;
  });
#else
  return std::nullopt;
#endif
}

std::optional<std::string> PickNativeDesktopFolder() {
#ifdef SVPP_HAS_WEBKITGTK
  return RunOnGtkMainThread([]() -> std::optional<std::string> {
    GtkFileChooserNative* native = gtk_file_chooser_native_new(
        "Open SystemVerilog Project Folder", ParentGtkWindow(),
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, "_Open Folder", "_Cancel");
    std::optional<std::string> chosen;
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(native)) == GTK_RESPONSE_ACCEPT) {
      if (char* fname = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(native)); fname != nullptr) {
        chosen = std::string(fname);
        g_free(fname);
      }
    }
    g_object_unref(native);
    return chosen;
  });
#else
  return std::nullopt;
#endif
}

std::optional<std::string> PickNativeDesktopSavePath(const NativeSaveDialogOptions& options) {
#ifdef SVPP_HAS_WEBKITGTK
  return RunOnGtkMainThread([&options]() -> std::optional<std::string> {
    const std::string title = options.title.empty() ? "Save File" : options.title;
    GtkFileChooserNative* native = gtk_file_chooser_native_new(
        title.c_str(), ParentGtkWindow(), GTK_FILE_CHOOSER_ACTION_SAVE, "_Save", "_Cancel");
    GtkFileChooser* chooser = GTK_FILE_CHOOSER(native);
    gtk_file_chooser_set_do_overwrite_confirmation(chooser, TRUE);
    if (!options.default_name.empty()) {
      gtk_file_chooser_set_current_name(chooser, options.default_name.c_str());
    }
    AddExtensionFilters(chooser, options.allowed_extensions, "Supported Formats");
    std::optional<std::string> chosen;
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(native)) == GTK_RESPONSE_ACCEPT) {
      if (char* fname = gtk_file_chooser_get_filename(chooser); fname != nullptr) {
        chosen = std::string(fname);
        g_free(fname);
      }
    }
    g_object_unref(native);
    return chosen;
  });
#else
  (void)options;
  return std::nullopt;
#endif
}

void ReleaseNativeSecurityScopedResources() {}

int RunNativeDesktopWindow(const std::string& url, const std::string& title,
                           NativeHostCallbacks callbacks) {
#ifdef SVPP_HAS_WEBKITGTK
  if (gtk_init_check(nullptr, nullptr)) {
    g_set_prgname("com.mayurkubavat.svpp");
    g_set_application_name("SV++");

    GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), title.c_str());
    gtk_window_set_default_size(GTK_WINDOW(window), 1440, 900);
    gtk_window_set_icon_name(GTK_WINDOW(window), "com.mayurkubavat.svpp");

    GtkWidget* webview = webkit_web_view_new();
    gtk_container_add(GTK_CONTAINER(window), webview);
    webkit_web_view_load_uri(WEBKIT_WEB_VIEW(webview), url.c_str());
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);

    {
      const std::scoped_lock lk(g_gtk_mu);
      g_main_window = window;
    }
    g_gtk_running.store(true);
    gtk_widget_show_all(window);
    gtk_main();
    g_gtk_running.store(false);
    {
      const std::scoped_lock lk(g_gtk_mu);
      g_main_window = nullptr;
    }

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
