---
date: 2026-11-27
milestone: v0.4.0-mcp-live-studio
tags: [svrun, mcp, studio, tauri, ui-bridge, mailbox, what-if, hitl, simulation]
status: completed
---

# Live `svrun mcp` ↔ `SVRun Studio.app` Atomic Mailbox Bridge & Interactive Sim / `what_if` Controls

Connected `svrun mcp` directly to a live `SVRun Studio.app` desktop workbench using a **100% pure-`std` atomic filesystem mailbox** (`FileMailboxUiBridge` ↔ `MailboxBridge`) with **zero networking / HTTP / `unsafe` dependencies** in `svrun` core, while upgrading `apps/svrun-studio` with live interactive simulation transport controls and a zero-side-effect `Simulator::what_if` counterfactual force drawer.

## Architecture

### 1. Pure-`std` Atomic Filesystem Mailbox (`src/ui.rs`, `src/mcp.rs`, `src/main.rs`)

- **Stage 4 Purity Preserved**: `src/ui.rs` retains zero `crate::` imports, zero external crates (`serde_json` is not used in `src/ui.rs`), zero `std::net::` / `TcpStream` / HTTP dependencies, and `#![forbid(unsafe_code)]`.
- **Self-Contained JSON Codec**: Added pure-`std` `UiState::from_json`, `UiCommand::to_json`, `StudioHeartbeat::{to_json, from_json}`, and `write_atomic_file` (sibling `.tmp-*` write + atomic `fs::rename` so concurrent readers never observe partial JSON).
- **Mailbox Directory Layout** (`$SVRUN_STUDIO_BRIDGE_DIR` or `~/.svrun/live-bridge`):
  - `heartbeat.json`: refreshed periodically by `SVRun Studio` with `{"pid", "driver_port", "updated_ms"}`.
  - `ui_state.json`: atomically rewritten on every `StudioController` mutation (Tauri UI click, HITL decision resolution, sim step, `--driver` HTTP call, or MCP command).
  - `inbox/cmd-<seq>-<id>.json`: atomically dropped by `FileMailboxUiBridge::apply` and drained FIFO by `MailboxBridge`.
  - `outbox/ack-<id>.json`: atomically written by `MailboxBridge` with `{"id", "ok", "ui_state"}` after applying the command to `SharedController` and emitting `svrun://ui-state` to React.
- **Graceful Headless Fallback**: When `heartbeat.json` is absent or stale (TTL 10s), `FileMailboxUiBridge` falls back transparently to its local `HeadlessUiBridge` mirror without touching the filesystem.
- **MCP HITL Decision Wait**: Extended `ui_snapshot` with optional `wait_decision_id`, `wait_revision_gt`, `timeout_ms`, and `poll_ms` parameters (plus `ui_wait_decision` dispatch alias) so an MCP agent can propose a HITL Decision Card in `SVRun Studio.app` and wait cleanly until the human engineer clicks an option + optional guidance note. Keeps `tools/list` at 24 tools for full backward compatibility.
- **CLI Controls**: Added `--studio-bridge [DIR]` and `--no-studio-bridge` on `svrun mcp`, with automatic attachment via `SVRUN_STUDIO_BRIDGE_DIR` or `~/.svrun/live-bridge/heartbeat.json` unless opted out.

### 2. `SVRun Studio` Backend Upgrades (`apps/svrun-studio/src-tauri/src/`)

- **`bridge.rs` (`MailboxBridge`)**: Background watcher running alongside `DriverServer` (`127.0.0.1:7474`), configurable via `--bridge-dir <DIR>` / `SVRUN_STUDIO_BRIDGE_DIR` / `--no-bridge`. Registers an auxiliary state hook on `StudioController` (supporting multiple hooks so Tauri `svrun://ui-state` pushes and atomic `ui_state.json` writes both fire synchronously), tags MCP-proposed decision IDs (`mcp_decision_ids`), and streams `[mcp]` command telemetry into `EvidenceConsole`.
- **Safe Actor-Backed Live `Simulator` (`demo.rs`: `LiveSimHandle`)**: Because `svrun::Simulator` holds non-`Send` trait objects (`TraceSink`, `ExecutionBackend`, `PhaseHook`), `LiveSimHandle` confines the live `Simulator` to a dedicated OS thread with message-passing channels—keeping `StudioController: Send` with `#![forbid(unsafe_code)]`.
- **Interactive Simulation Transport & Counterfactual `what_if`**:
  - `sim_control` Tauri command & `POST /sim/control`: `reset`, `step_delta`, `step_time`, `run_ticks`, `run_to_end` dynamically advance the live `Simulator`, refresh `WaveDb`, expand the waveform viewport, and emit `svrun://ui-state`.
  - `run_what_if` Tauri command & `POST /sim/what-if`: runs zero-side-effect `Simulator::what_if` directly on the live simulator when mid-run (exact snapshot + rollback), or via a deterministic scratch replay at `at_time` / cursor `C1` when already finished, returning `changed_signals` (`before` → `after`) and `stdout_delta`.

### 3. `SVRun Studio` Frontend Upgrades (`apps/svrun-studio/src/`)

- **Live MCP Bridge Status Pill**: Displayed in `MenuBar` alongside `127.0.0.1:7474 • rev #N` (`MCP: live` / `MCP: live (N)` with bridge path & last command tooltip).
- **Sim Transport Bar (`ContextBar.tsx`)**: `Reset`, `Step Δ`, `Step Time`, `Run +50t`, `Run to End`, live `t=<time> · Δ<delta>` readout pill, and `What-If` trigger.
- **Interactive `WhatIfDrawer` (`WhatIfDrawer.tsx`)**: Accessible from `ContextBar`, `CommandPalette` (`Cmd+K`), `Evidence` menu, and `DesignTree` (`W?` button & right-click). Supports multiple simultaneous 4-state forces, literal presets (`1'b0`, `1'b1`, `8'h00`, `8'hff`, `'x`, `4'bzzzz`), custom tick window + start time, `before → after` diff table with one-click `Jump` to `TraceView`, and `stdout_delta` display.
- **MCP HITL Decision Card Polish (`ProposalsCopilot.tsx`)**: Highlights external MCP agent decision cards with an `MCP Agent` badge, pending wait hint, and `synced to MCP` confirmation upon click.

## Verification

- **Frontend & MCP App**: `cd apps/svrun-studio && npm ci && npm run build && npm run build:mcp-app && npm test` — TypeScript `tsc --noEmit`, Vite desktop bundle, single-file SEP-1865 MCP App bundle, and 10/10 Vitest tests green.
- **Rust Formatting, Clippy, Docs & Purity**: `cargo fmt --all -- --check`, `cargo clippy -p svrun` (default, `mcp`, `--all-features`) & `-p svrun-studio` (default, `--all-features`) with `-D warnings`, `RUSTDOCFLAGS="-D warnings" cargo doc -p svrun -p svrun-studio --no-deps --all-features`, and Stage 4 purity checks (zero `crate::` in `src/ui.rs`, zero `std::net::`/`TcpStream`/HTTP in `src/*.rs`, zero `unsafe` in `src/`) all clean.
- **Rust Tests**: `cargo test -p svrun`, `cargo test -p svrun --all-features` (including new `tests/v04_mcp_studio_bridge.rs` E2E bidirectional + HITL decision wait suite), and `cargo test -p svrun-studio --all-features` (4/4 integration tests covering real `MailboxBridge` ↔ `FileMailboxUiBridge` HITL sync, live sim stepping, and zero-side-effect `what_if`).
- **Release Bundle**: `cargo build --release -p svrun-studio --features custom-protocol` compiles cleanly with embedded `dist/` assets.

Related: [[2026-11-27-svrun-studio-tauri-workbench]], [[2026-11-27-v04-sim-only-hvl]], [[2026-11-27-v03-wavedb-and-local-ai]], [[local-ai-wavedb-architecture]]
