// =============================================================================
// host_windows.cpp — Native Windows WebView2 & Common Item Dialog Host for SV++
// =============================================================================
//
// Supports Microsoft Store (MSIX `runFullTrust`) and standalone Windows builds:
//   - Embedded Edge WebView2 (`ICoreWebView2`) with per-monitor DPI awareness
//   - Writable `%LOCALAPPDATA%\SVpp\WebView2` user-data directory (mandatory
//     for read-only MSIX `WindowsApps` package directories)
//   - Native Win32 Common Item Dialogs (`IFileOpenDialog` / `IFileSaveDialog`)
//     marshaled synchronously onto the STA UI thread from `DriverServer` workers
//   - Clean headless `--web` fallback when compiled without the WebView2 SDK
// =============================================================================

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <fmt/format.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windows.h>

#ifdef SVPP_HAS_WEBVIEW2
#include <WebView2.h>
#endif

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "native_host.hpp"

namespace svpp::studio {

namespace {

constexpr UINT kWmSvppInvoke = WM_APP + 101;
constexpr wchar_t kWindowClassName[] = L"SVppMainWindowClass";

std::mutex g_win_mu;
HWND g_main_hwnd = nullptr;
DWORD g_ui_thread_id = 0;
std::atomic<bool> g_ui_running{false};

std::wstring Utf8ToWide(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  const int needed =
      ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) {
    return {};
  }
  std::wstring out(static_cast<size_t>(needed), L'\0');
  (void)::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(),
                              needed);
  return out;
}

std::string WideToUtf8(const wchar_t* wide) {
  if (wide == nullptr || wide[0] == L'\0') {
    return {};
  }
  const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1) {
    return {};
  }
  std::string out(static_cast<size_t>(needed - 1), '\0');
  (void)::WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed, nullptr, nullptr);
  return out;
}

std::filesystem::path ResolveWebView2UserDataDir() {
  PWSTR local_app_data = nullptr;
  std::filesystem::path base;
  if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr,
                                       &local_app_data)) &&
      local_app_data != nullptr) {
    base = std::filesystem::path(local_app_data);
    ::CoTaskMemFree(local_app_data);
  } else {
    std::error_code ec;
    base = std::filesystem::temp_directory_path(ec);
  }
  std::filesystem::path dir = base / L"SVpp" / L"WebView2";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

struct UiThreadCall {
  std::function<std::optional<std::string>()> fn;
  std::optional<std::string> result;
};

template <typename Fn>
std::optional<std::string> RunOnUiThread(Fn&& fn) {
  if (!g_ui_running.load(std::memory_order_acquire)) {
    return std::nullopt;
  }
  HWND hwnd = nullptr;
  DWORD ui_tid = 0;
  {
    const std::scoped_lock lk(g_win_mu);
    hwnd = g_main_hwnd;
    ui_tid = g_ui_thread_id;
  }
  if (hwnd == nullptr) {
    return std::nullopt;
  }
  if (::GetCurrentThreadId() == ui_tid) {
    return fn();
  }
  UiThreadCall call;
  call.fn = std::forward<Fn>(fn);
  (void)::SendMessageW(hwnd, kWmSvppInvoke, 0, reinterpret_cast<LPARAM>(&call));
  return std::move(call.result);
}

std::optional<std::string> ReadShellItemPath(IFileDialog* dialog) {
  IShellItem* item = nullptr;
  if (FAILED(dialog->GetResult(&item)) || item == nullptr) {
    return std::nullopt;
  }
  PWSTR raw_path = nullptr;
  std::optional<std::string> chosen;
  if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw_path)) && raw_path != nullptr) {
    chosen = WideToUtf8(raw_path);
    ::CoTaskMemFree(raw_path);
  }
  item->Release();
  return chosen;
}

std::wstring BuildWinPatternList(const std::vector<std::string>& exts) {
  std::wstring spec;
  for (const std::string& ext : exts) {
    if (ext.empty()) {
      continue;
    }
    if (!spec.empty()) {
      spec.push_back(L';');
    }
    spec.append(L"*.");
    spec.append(Utf8ToWide(ext));
  }
  return spec;
}

#ifdef SVPP_HAS_WEBVIEW2

struct WebViewHostState {
  HWND hwnd = nullptr;
  std::wstring initial_url;
  ICoreWebView2Controller* controller = nullptr;
  ICoreWebView2* webview = nullptr;

  void ResizeToClient() const noexcept {
    if (controller == nullptr || hwnd == nullptr) {
      return;
    }
    RECT bounds{};
    if (::GetClientRect(hwnd, &bounds) != 0) {
      (void)controller->put_Bounds(bounds);
    }
  }

  void Release() noexcept {
    if (webview != nullptr) {
      webview->Release();
      webview = nullptr;
    }
    if (controller != nullptr) {
      (void)controller->Close();
      controller->Release();
      controller = nullptr;
    }
  }
};

class ControllerCompletedHandler final
    : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
 public:
  explicit ControllerCompletedHandler(WebViewHostState* state) : state_(state) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) {
      return E_POINTER;
    }
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)) {
      *ppv = static_cast<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG rem = static_cast<ULONG>(ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1);
    if (rem == 0) {
      delete this;
    }
    return rem;
  }

  HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Controller* controller) override {
    if (FAILED(result) || controller == nullptr || state_ == nullptr) {
      return S_OK;
    }
    state_->controller = controller;
    state_->controller->AddRef();

    ICoreWebView2* view = nullptr;
    if (SUCCEEDED(controller->get_CoreWebView2(&view)) && view != nullptr) {
      state_->webview = view;
      ICoreWebView2Settings* settings = nullptr;
      if (SUCCEEDED(view->get_Settings(&settings)) && settings != nullptr) {
        (void)settings->put_AreDefaultContextMenusEnabled(TRUE);
        (void)settings->put_IsStatusBarEnabled(FALSE);
        (void)settings->put_IsZoomControlEnabled(FALSE);
        settings->Release();
      }
      state_->ResizeToClient();
      (void)controller->put_IsVisible(TRUE);
      (void)view->Navigate(state_->initial_url.c_str());
    }
    return S_OK;
  }

 private:
  std::atomic<long> ref_count_{1};
  WebViewHostState* state_ = nullptr;
};

class EnvironmentCompletedHandler final
    : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
 public:
  explicit EnvironmentCompletedHandler(WebViewHostState* state) : state_(state) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr) {
      return E_POINTER;
    }
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)) {
      *ppv = static_cast<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG rem = static_cast<ULONG>(ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1);
    if (rem == 0) {
      delete this;
    }
    return rem;
  }

  HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Environment* env) override {
    if (FAILED(result) || env == nullptr || state_ == nullptr || state_->hwnd == nullptr) {
      return S_OK;
    }
    auto* handler = new ControllerCompletedHandler(state_);
    (void)env->CreateCoreWebView2Controller(state_->hwnd, handler);
    handler->Release();
    return S_OK;
  }

 private:
  std::atomic<long> ref_count_{1};
  WebViewHostState* state_ = nullptr;
};

LRESULT CALLBACK MainWindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  auto* state = reinterpret_cast<WebViewHostState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_NCCREATE: {
      const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      return ::DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    case WM_SIZE:
      if (state != nullptr) {
        state->ResizeToClient();
      }
      return 0;
    case kWmSvppInvoke: {
      auto* call = reinterpret_cast<UiThreadCall*>(lparam);
      if (call != nullptr && call->fn) {
        call->result = call->fn();
      }
      return 0;
    }
    case WM_DESTROY:
      if (state != nullptr) {
        state->Release();
      }
      ::PostQuitMessage(0);
      return 0;
    default:
      return ::DefWindowProcW(hwnd, msg, wparam, lparam);
  }
}

#endif  // SVPP_HAS_WEBVIEW2

}  // namespace

std::optional<std::string> PickNativeDesktopFile() {
  return RunOnUiThread([]() -> std::optional<std::string> {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(
            ::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog))) ||
        dialog == nullptr) {
      return std::nullopt;
    }
    (void)dialog->SetTitle(L"Open SystemVerilog, Waveform, or Layout File");
    DWORD opts = 0;
    if (SUCCEEDED(dialog->GetOptions(&opts))) {
      (void)dialog->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    }
    const COMDLG_FILTERSPEC filters[] = {
        {L"SystemVerilog / Waveforms / Layouts", L"*.sv;*.svh;*.v;*.vh;*.vcd;*.fst;*.svppw"},
        {L"All Files", L"*.*"},
    };
    (void)dialog->SetFileTypes(2u, filters);
    (void)dialog->SetFileTypeIndex(1u);

    std::optional<std::string> chosen;
    HWND owner = nullptr;
    {
      const std::scoped_lock lk(g_win_mu);
      owner = g_main_hwnd;
    }
    if (SUCCEEDED(dialog->Show(owner))) {
      chosen = ReadShellItemPath(dialog);
    }
    dialog->Release();
    return chosen;
  });
}

std::optional<std::string> PickNativeDesktopFolder() {
  return RunOnUiThread([]() -> std::optional<std::string> {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(
            ::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog))) ||
        dialog == nullptr) {
      return std::nullopt;
    }
    (void)dialog->SetTitle(L"Open SystemVerilog Project Folder");
    DWORD opts = 0;
    if (SUCCEEDED(dialog->GetOptions(&opts))) {
      (void)dialog->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }

    std::optional<std::string> chosen;
    HWND owner = nullptr;
    {
      const std::scoped_lock lk(g_win_mu);
      owner = g_main_hwnd;
    }
    if (SUCCEEDED(dialog->Show(owner))) {
      chosen = ReadShellItemPath(dialog);
    }
    dialog->Release();
    return chosen;
  });
}

std::optional<std::string> PickNativeDesktopSavePath(const NativeSaveDialogOptions& options) {
  return RunOnUiThread([&options]() -> std::optional<std::string> {
    IFileSaveDialog* dialog = nullptr;
    if (FAILED(
            ::CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dialog))) ||
        dialog == nullptr) {
      return std::nullopt;
    }
    const std::wstring title =
        options.title.empty() ? std::wstring(L"Save File") : Utf8ToWide(options.title);
    (void)dialog->SetTitle(title.c_str());

    DWORD opts = 0;
    if (SUCCEEDED(dialog->GetOptions(&opts))) {
      (void)dialog->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT);
    }
    if (!options.default_name.empty()) {
      const std::wstring def_name = Utf8ToWide(options.default_name);
      (void)dialog->SetFileName(def_name.c_str());
    }
    const std::wstring pat = BuildWinPatternList(options.allowed_extensions);
    if (!pat.empty()) {
      const COMDLG_FILTERSPEC filters[] = {
          {L"Supported Formats", pat.c_str()},
          {L"All Files", L"*.*"},
      };
      (void)dialog->SetFileTypes(2u, filters);
      (void)dialog->SetFileTypeIndex(1u);
      const std::wstring def_ext = Utf8ToWide(options.allowed_extensions.front());
      if (!def_ext.empty()) {
        (void)dialog->SetDefaultExtension(def_ext.c_str());
      }
    }

    std::optional<std::string> chosen;
    HWND owner = nullptr;
    {
      const std::scoped_lock lk(g_win_mu);
      owner = g_main_hwnd;
    }
    if (SUCCEEDED(dialog->Show(owner))) {
      chosen = ReadShellItemPath(dialog);
    }
    dialog->Release();
    return chosen;
  });
}

void ReleaseNativeSecurityScopedResources() {}

int RunNativeDesktopWindow(const std::string& url, const std::string& title,
                           NativeHostCallbacks callbacks) {
#ifdef SVPP_HAS_WEBVIEW2
  (void)::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const bool com_owned = SUCCEEDED(com_hr);

  HINSTANCE hinst = ::GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = &MainWindowProc;
  wc.hInstance = hinst;
  wc.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW (Unicode)
  wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  wc.lpszClassName = kWindowClassName;
  wc.hIcon = ::LoadIconW(hinst, MAKEINTRESOURCEW(101));
  wc.hIconSm = ::LoadIconW(hinst, MAKEINTRESOURCEW(101));
  (void)::RegisterClassExW(&wc);

  WebViewHostState state;
  state.initial_url = Utf8ToWide(url);
  const std::wstring wtitle = Utf8ToWide(title.empty() ? std::string("SV++") : title);

  HWND hwnd =
      ::CreateWindowExW(0, kWindowClassName, wtitle.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                        CW_USEDEFAULT, 1440, 900, nullptr, nullptr, hinst, &state);
  if (hwnd == nullptr) {
    if (com_owned) {
      ::CoUninitialize();
    }
    return 1;
  }
  state.hwnd = hwnd;

  {
    const std::scoped_lock lk(g_win_mu);
    g_main_hwnd = hwnd;
    g_ui_thread_id = ::GetCurrentThreadId();
  }
  g_ui_running.store(true, std::memory_order_release);

  ::ShowWindow(hwnd, SW_SHOWDEFAULT);
  ::UpdateWindow(hwnd);

  const std::filesystem::path user_data_dir = ResolveWebView2UserDataDir();
  auto* env_handler = new EnvironmentCompletedHandler(&state);
  const HRESULT wv_hr = ::CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data_dir.c_str(),
                                                                   nullptr, env_handler);
  env_handler->Release();
  if (FAILED(wv_hr)) {
    ::MessageBoxW(hwnd,
                  L"Microsoft Edge WebView2 Runtime is required to run SV++. "
                  L"Please install or repair the Evergreen WebView2 Runtime.",
                  L"SV++", MB_OK | MB_ICONERROR);
    ::DestroyWindow(hwnd);
  }

  MSG msg{};
  while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
    ::TranslateMessage(&msg);
    ::DispatchMessageW(&msg);
  }

  g_ui_running.store(false, std::memory_order_release);
  {
    const std::scoped_lock lk(g_win_mu);
    g_main_hwnd = nullptr;
    g_ui_thread_id = 0;
  }
  state.Release();
  if (com_owned) {
    ::CoUninitialize();
  }
  if (callbacks.on_shutdown) {
    callbacks.on_shutdown();
  }
  return 0;
#else
  (void)title;
  (void)callbacks;
  fmt::print("SV++ (web mode) listening at {}\n", url);
  return 0;
#endif
}

}  // namespace svpp::studio
