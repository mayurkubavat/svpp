---
date: 2026-11-27
milestone: v0.3.0-studio
tags: [svrun, gui, egui, wgpu, metal, accesskit, ui-bridge, ollama]
status: completed
---

# Early `apps/svrun-studio` Native Metal Desktop App (`SVRun Studio.app`)

Pulled forward an early working desktop studio (`apps/svrun-studio`, `publish = false`) built on native Rust **`eframe` / `egui` 0.31 + `wgpu` (Apple Metal)** with **AccessKit** enabled, isolating all GUI dependencies away from `svrun` and `crates/svrun-wavedb`.

## Key Design Decisions

1. **Zero-copy in-process `WaveDb` + `Simulator` access:** Calling `svrun::Simulator` and `svrun_wavedb::WaveDb` directly inside the Rust render process avoids JSON/IPC marshaling during 120 FPS waveform pan/zoom and keeps the entire workspace on a single Rust toolchain (no Node/npm/TypeScript build chain).
2. **Chrome-DevTools-style `--driver <port>` loopback control plane (`src/driver.rs`):** A pure-`std` `TcpListener` on `127.0.0.1:7474` exposes `GET /health`, `GET /ui/state` (`svrun.ui_state/1`), `POST /ui/command`, and `POST /evidence/{inspect,cone,x-origin}` backed by the same `SharedController` (`UiBridge`) that renders the window, firing `egui::Context::request_repaint()` on every remote mutation.
3. **Instant runnable verification context (`src/demo.rs`):** Launching `/Applications/SVRun Studio.app` with no arguments simulates the built-in `X-Origin Pipeline Bug` SV design live on `svrun`, runs `find_x_origin`, highlights the causal cone, pins an `Error` timeline annotation, focuses `demo/x_origin_pipe.sv:<line>`, and opens an interactive `Pending` HITL `UiDecision` card.
4. **Non-blocking local Ollama copilot (`src/app.rs`):** Natural-language queries (`nl_query_wavedb_with_ui`) and root-cause diagnosis (`diagnose_with_ui`) run on a background thread against `http://localhost:11434` via `svrun-ai` and sync viewport/watched signals/cone highlights back into `StudioController`.

## Verification

- `./scripts/gate.sh`: all 6 stages passed (`cargo fmt`, `clippy::pedantic -D warnings`, `rustdoc -D warnings`, strict module DAG & purity checks, full workspace test matrix including `svrun-studio` integration tests `all_builtin_demos_load_and_x_origin_demo_populates_decision_card` and `live_driver_http_endpoint_drives_ui_and_evidence_seams`).
- `./scripts/install_macos_app.sh`: compiled `target/release/svrun-studio` (`17.10s`), packaged `/Applications/SVRun Studio.app` with `.icns` icon + `Info.plist`, launched via `open "/Applications/SVRun Studio.app"`, and verified live responses from `http://127.0.0.1:7474/health` and `http://127.0.0.1:7474/ui/state`.

Related: [[2026-11-27-v03-wavedb-and-local-ai]], [[2026-11-27-svrun-sc-rung3-cosim]], [[local-ai-wavedb-architecture]]
