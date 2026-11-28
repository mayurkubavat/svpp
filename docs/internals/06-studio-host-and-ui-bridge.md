# 06 — Zero-Rust Cross-Platform SVL Studio Host (`apps/svl-studio/host/`)

> **Source files:**
> - [`apps/svl-studio/host/studio_controller.hpp`](../../apps/svl-studio/host/studio_controller.hpp) & [`studio_controller.cpp`](../../apps/svl-studio/host/studio_controller.cpp)
> - [`apps/svl-studio/host/driver_server.hpp`](../../apps/svl-studio/host/driver_server.hpp) & [`driver_server.cpp`](../../apps/svl-studio/host/driver_server.cpp)
> - [`apps/svl-studio/host/host_macos.mm`](../../apps/svl-studio/host/host_macos.mm) & [`host_linux.cpp`](../../apps/svl-studio/host/host_linux.cpp) & [`main.cpp`](../../apps/svl-studio/host/main.cpp)
> - [`apps/svl-studio/src/backend.ts`](../../apps/svl-studio/src/backend.ts)

---

## 1. Architecture: One C++23 Backend, Three GUI Delivery Modes

Reuses 100% of the React 18 + Dockview 8 + CodeMirror 6 + ELK.js workbench (`apps/svl-studio/src/`) with **zero Rust and zero Tauri**:

```
svl -gui [file.sv]  ──▶  svl-studio (C++23)
                           ├── StudioController (SimDesign, Kernel, WaveDb, RunWhatIf, UiBridge)
                           ├── FileMailboxUiBridge poll (~/.svl/live-bridge <-> `svl mcp`)
                           ├── DriverServer (127.0.0.1:7474)
                           │     ├── GET  /ui/state     (AI driver snapshot)
                           │     ├── POST /ui/command   (AI driver control)
                           │     ├── POST /api/rpc      (React frontend RPC)
                           │     └── GET  /*            (serves apps/svl-studio/dist/)
                           └── Display Host:
                                 ├── macOS : ObjC++ Cocoa + WKWebView (`host_macos.mm`, SVL.app)
                                 ├── Linux : WebKitGTK 4.1 (`host_linux.cpp`)
                                 └── SSH   : `--web` loopback server (any local browser via SSH tunnel)
```

Serving static assets and RPC from the in-process loopback `DriverServer` eliminates platform-specific custom URL scheme CSP bugs while unifying desktop, Linux, SSH remote (`--web`), and AI driver automation (`127.0.0.1:7474`) behind one transport.
