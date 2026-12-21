# 06 — Native Workbench Host & UI Bridge (`apps/svpp-studio/host/`)

> **Source files:**
> - [`apps/svpp-studio/host/studio_controller.hpp`](../../apps/svpp-studio/host/studio_controller.hpp) & [`studio_controller.cpp`](../../apps/svpp-studio/host/studio_controller.cpp) & [`studio_controller_rpc.cpp`](../../apps/svpp-studio/host/studio_controller_rpc.cpp)
> - [`apps/svpp-studio/host/driver_server.hpp`](../../apps/svpp-studio/host/driver_server.hpp) & [`driver_server.cpp`](../../apps/svpp-studio/host/driver_server.cpp)
> - [`apps/svpp-studio/host/host_macos.mm`](../../apps/svpp-studio/host/host_macos.mm), [`host_linux.cpp`](../../apps/svpp-studio/host/host_linux.cpp), [`host_windows.cpp`](../../apps/svpp-studio/host/host_windows.cpp), [`main.cpp`](../../apps/svpp-studio/host/main.cpp)
> - [`apps/svpp-studio/host/studio_wcp.cpp`](../../apps/svpp-studio/host/studio_wcp.cpp)
> - [`apps/svpp-studio/src/backend.ts`](../../apps/svpp-studio/src/backend.ts) & [`apps/svpp-studio/src/backend/rpcTransport.ts`](../../apps/svpp-studio/src/backend/rpcTransport.ts)

---

## 1. Architecture: One C++23 Controller, Four Delivery Modes

The native host renders the React 18 + Dockview + 2D Canvas + CodeMirror 6 + ELK workbench (`apps/svpp-studio/src/`) across macOS, Linux, Windows, and headless SSH remote sessions without an external browser runtime or Rust bridge:

```text
sv++ -gui [file.sv]  ──▶  svpp-studio (C++23 native host)
                            ├── StudioController (SimDesign, Kernel, WaveDb, RunWhatIf, UiBridge)
                            │     ├── studio_controller_{rpc,json,panels,ai}.cpp
                            │     ├── studio_source_{files,index,trace}.cpp
                            │     └── studio_wcp.cpp (Waveform Control Protocol v0)
                            ├── FileMailboxUiBridge poll (live-bridge <-> `sv++ mcp`)
                            ├── Transport Layer:
                            │     ├── MAS Sandbox (SVPP_MAS_SANDBOX=ON):
                            │     │     ├── WKURLSchemeHandler (`svpp://app/*` static assets)
                            │     │     └── WKScriptMessageHandlerWithReply (`svppRpc` in-process)
                            │     └── Direct / Linux / Windows / `--web`:
                            │           └── DriverServer (127.0.0.1:7474)
                            │                 ├── GET  /ui/state    (semantic UiState snapshot)
                            │                 ├── POST /ui/command  (semantic UiCommand control)
                            │                 ├── POST /api/rpc     (workbench JSON RPC)
                            │                 └── GET  /*           (serves apps/svpp-studio/dist/)
                            └── Native Display Host:
                                  ├── macOS   : ObjC++ Cocoa + WKWebView (`host_macos.mm`, SV++.app)
                                  ├── Linux   : GTK + WebKitGTK 4.1 + xdg-desktop-portal (`host_linux.cpp`)
                                  ├── Windows : Win32 + Microsoft Edge WebView2 (`host_windows.cpp`)
                                  └── SSH     : `--web` loopback server (local browser over SSH tunnel)
```

---

## 2. Mac App Store Sandbox IPC (`SVPP_MAS_SANDBOX=ON`)

In Mac App Store builds (`host_macos.mm`), `driver_server.cpp` is excluded from compilation entirely so the binary imports zero listening-socket symbols (`_bind`, `_listen`, `_accept`) and requires no `network.server` entitlement:

1. **Asset Serving (`WKURLSchemeHandler`):** Serves `Contents/Resources/dist/` directly from memory under `svpp://app/`.
2. **In-Process RPC (`WKScriptMessageHandlerWithReply`):** `apps/svpp-studio/src/backend/rpcTransport.ts` detects `window.webkit.messageHandlers.svppRpc` and dispatches every RPC call directly into `StudioController` on a worker queue, replying via WebKit's native promise callback.
3. **Native Sandbox File Dialogs:** File open, save, `.svppw` export, and project-folder selection route through `NSOpenPanel` / `NSSavePanel` (macOS), `GtkFileChooserNative` portal dialogs (Linux), or `IFileOpenDialog` / `IFileSaveDialog` (Windows).

---

## 3. UI Defaults & Live MCP Bridge

- **Light Default & Theme Presets:** The workbench boots in **Warm Archival Light (`archival-lab-light`)**, with Graphite Mono Light, Dark, and High-Contrast themes selectable at runtime via `apps/svpp-studio/src/themes.ts`.
- **`svAgent` Off by Default:** On launch and preset resets, the right-pane `svAgent` starts hidden (`paneVisibility.right = false`) so `svTree`, `svWave`, `svSource`, and `svCone` occupy full viewport width.
- **Bidirectional MCP Sync:** `FileMailboxUiBridge` exchanges `svpp.ui_state/1` snapshots and `UiCommand` messages atomically between `sv++ mcp` and a running desktop host without opening a network socket.
