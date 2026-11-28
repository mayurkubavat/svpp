---
date: 2026-11-27
milestone: v0.3.0-studio-tauri
tags: [svrun, gui, tauri, react, dockview, codemirror, elkjs, mcp-app, ui-bridge, ollama]
status: completed
---

# `apps/svrun-studio` Tauri 2 + React 18 + Dockview + CodeMirror 6 + ELK.js + MCP App Workbench

Upgraded `apps/svrun-studio` from the early `egui` prototype into an **`InFormal.app`-grade Tauri 2 + React 18 + TypeScript + Dockview 8 + CodeMirror 6 + ELK.js + SEP-1865 MCP App** verification workbench while keeping `svrun` and `crates/svrun-wavedb` 100% pure (zero HTTP, LLM, GUI, or `unsafe` dependencies).

## Key Architectural Decisions

1. **In-process Rust Tauri 2.5 backend (`apps/svrun-studio/src-tauri/`):**
   - Preserves `#![forbid(unsafe_code)]`, `clippy::pedantic -D warnings`, `rustdoc -D warnings`, and zero `unwrap`/`expect`/`panic` in our library/binary code.
   - Exposes 15 Tauri IPC commands (`get_workspace_summary`, `load_demo`, `load_file`, `pick_native_file`, `get_ui_state`, `apply_ui_command`, `get_waveform_window`, `run_inspect_state`, `run_active_driver_cone`, `run_find_x_origin`, `run_wave_window`, `run_diff_traces`, `get_source_file`, `ask_ollama`, `diagnose_ollama`) backed directly by `SharedController` (`svrun::Simulator`, `svrun_wavedb::WaveDb`, `svrun_ai`).
   - Structured 4-state waveform extraction (`src-tauri/src/waveform.rs`) emits settled `0`/`1`/`X`/`Z` segments with hex/bin/unsigned-dec/signed-dec formatting and causal-cone flags for crisp HiDPI Canvas rendering.
   - Seam 5 (`run_diff_traces`) enables Rung 3 SC↔RTL trace divergence (`T_div`) and SV→SC 2-state X-guard inspection directly inside the studio.
2. **Real-time `127.0.0.1:7474` AI Driver → `svrun://ui-state` event bridge (`src-tauri/src/driver.rs`, `src-tauri/src/tauri_app.rs`):**
   - Reuses and extends the pure-`std` loopback HTTP/JSON Chrome-DevTools-style control plane (`GET /health`, `GET /workspace`, `GET /ui/state`, `POST /ui/command`, `POST /evidence/{inspect,cone,x-origin,window,diff}`).
   - `StudioController::set_state_hook` emits Tauri `svrun://ui-state` events on every mutation (whether triggered by `curl`, `svrun mcp`, local Ollama, or user interaction), updating the live React Dockview UI immediately.
3. **`InFormal.app`-grade Frontend (`apps/svrun-studio/src/`):**
   - Mirrors `InFormal.app`'s warm graphite/stone & muted teal dark/light CSS token system (`styles.css`), `MenuBar` (macOS `Overlay` drag region, Driver badge `127.0.0.1:7474 • rev #N`, theme toggle, `⌘K`, `?`), `ContextBar`, `WelcomePane`, `CommandPalette` (`Cmd+K`), and `ShortcutSheet` (`?`).
   - **`WorkbenchDock` (Dockview 8):** Draggable/resizable/tabbable multi-pane layouts (`Debug`, `Wave+Source`, `Full`) hosting:
     1. **`DesignTree`**: Filterable scope & signal tree with bit widths, live 4-state badges @ `C1`, Pin/Unpin, `Cone`, and `X?`.
     2. **`TraceView`**: HiDPI `<canvas>` 4-state waveform renderer (`0` cyan, `1` emerald, `X` red diagonal hatch, `Z` amber mid-line, hexagonal multi-bit bus envelopes), `Hex`/`Bin`/`Dec`/`Signed` radix switcher, pointer-anchored wheel zoom, drag pan, `C1` / Shift+`C2` (`Δt`), causal-cone row highlight, clickable `UiAnnotation` flags, and signal reordering/removal.
     3. **`SourceView` (CodeMirror 6)**: SystemVerilog syntax highlighting, active driver gutter marker (`▶`), focus/causal line tint, and inline live `@ C1` value widgets.
     4. **`ConeSchematic` (ELK.js)**: Auto-laid-out backward causality / X-origin DAG showing processes, evaluated branch predicates (`if`/`case`/`ternary`), `file:line` labels, and click-to-focus waveform + source.
     5. **`ProposalsCopilot`**: Interactive HITL `UiDecision` cards (Pending/Resolved/Dismissed, clickable options, guidance notes) + local Ollama copilot (`Ask`, `Diagnose @ C1`, clickable `file:line` citations).
     6. **`EvidenceConsole`**: Pretty `svrun.evidence/1` JSON viewer, `diff_traces` divergence & X-guard table, and `$display` / activity console.
4. **SEP-1865 Single-File MCP App (`vite.mcp-app.config.ts` & `src/mcpApp.ts`):**
   - Uses `@modelcontextprotocol/ext-apps` and `vite-plugin-singlefile` to produce a standalone `dist-mcp-app/index.html` (`ui://svrun/workbench.html`) with seamless browser/Vitest fallback in `src/backend.ts`.

## Verification

- Frontend & MCP App: `cd apps/svrun-studio && npm ci && npm run build && npm run build:mcp-app && npm test` (TypeScript `tsc --noEmit`, Vite desktop bundle, single-file MCP App bundle, Vitest suite).
- Workspace Gate: `./scripts/gate.sh` (all 6 stages green: `cargo fmt`, `clippy::pedantic -D warnings`, `rustdoc -D warnings`, DAG/purity checks, full workspace tests including `svrun-studio` integration tests, crates.io manifests).
- Release binary: `cargo build --release -p svrun-studio` compiles cleanly with bundled `dist/` assets; `scripts/install_macos_app.sh` ready for `/Applications/SVRun Studio.app` installation.

Related: [[2026-11-27-svrun-studio-native-metal-gui]], [[2026-11-27-v03-wavedb-and-local-ai]], [[2026-11-27-svrun-sc-rung3-cosim]], [[local-ai-wavedb-architecture]]
