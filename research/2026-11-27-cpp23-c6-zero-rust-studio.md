---
date: 2026-11-27
milestone: cpp23-c6
tags: [svl, cpp23, studio, wkwebview, webkitgtk, zero-rust, ui-bridge]
status: completed
---

# C++23 Migration Milestone C6 — Zero-Rust Cross-Platform `SVL.app` Studio Host

Completes the full zero-Rust C++23 rewrite on branch `cpp-rewrite` (builds on [[2026-11-27-cpp23-c5-cosim-sc-dpi-vpi]] and replaces the Tauri 2 Rust host from [[2026-11-27-svl-studio-tauri-workbench]]).

## Summary

1. **Zero-Rust Native C++23 Studio Host (`apps/svl-studio/host/`):**
   - `StudioController` (`studio_controller.hpp/.cpp`): compiles & simulates real SystemVerilog demos (`x-origin`, `counter`, `tristate`) and arbitrary `.sv` files live on `svl_lang` + `svl_sim`, computes `WaveDb` waveforms, `find_x_origin`, `active_driver_cone`, and speculative `what_if`, and polls the atomic `FileMailboxUiBridge` (`~/.svl/live-bridge`) for live `svl mcp` sync.
   - `DriverServer` (`driver_server.hpp/.cpp`): portable POSIX loopback HTTP server (`127.0.0.1:7474`) serving `GET /ui/state`, `POST /ui/command`, `POST /api/rpc`, and static `apps/svl-studio/dist/` assets.
   - Native desktop shells: ~50 LOC ObjC++ Cocoa + `WKWebView` (`host_macos.mm` for `SVL.app`), Linux `WebKitGTK` (`host_linux.cpp`), and headless SSH `--web` mode.
2. **React Frontend & Packaging (`apps/svl-studio/`):**
   - Removed `@tauri-apps/api` and `src-tauri/`; updated `src/backend.ts` to dispatch directly over loopback `POST /api/rpc` + `GET /ui/state` while preserving Vitest `jsdom` mock parity.
   - Updated `apps/svl/main.cpp` (`svl -gui` / `--gui`) and `scripts/install_macos_app.sh` to pure CMake C++23.

## Verification

- `./scripts/gate.sh` — all 6 stages passed across `dev`, `asan-ubsan`, `tsan`, and `release` (including `SvlStudioHostTest.DemosWaveformWhatIfAndLoopbackDriverServer`).
- `cd apps/svl-studio && npm test && npm run build` — Vitest + TypeScript + Vite production bundle passed with zero Tauri dependencies.
- `python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"` — 19/19 `insim` parity and scalar==parallel determinism preserved.
- Internals walkthrough: [`docs/internals/06-studio-host-and-ui-bridge.md`](../docs/internals/06-studio-host-and-ui-bridge.md).
