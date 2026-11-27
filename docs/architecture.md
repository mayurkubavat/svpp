# svrun Architecture & Unified IEEE 1800 / IEEE 1666 Verification Plan

## 1. Scope Decision

`svrun` is a modular, deterministic Rust simulation kernel targeting **industry-standard verification languages only**:

- **IEEE 1800-2023**: SystemVerilog RTL, gate-level/SDF, UPF, SVA, functional/code coverage, and UVM 1800.2.
- **IEEE 1666**: SystemC 3.0, TLM-2.0, UVM-SystemC, CRAVE, and FC4SC (via an optional future C++17 `svrun-sc` adapter crate).

`svrun` deliberately **does not** introduce a bespoke Rust testbench or UVM DSL. Instead, it anchors the dynamic execution half of the `svlang` + `svcc` + `InFormal` + `svrun` toolchain.

---

## 2. The 4-Rung SystemC ↔ RTL ↔ SV/UVM Proof Bar

| Rung | Owner | Verification Guarantee |
| :--- | :--- | :--- |
| **1. Static Contract** | `svlang` + `svcc` | Verifies pin, bit-width, signedness, 2-state vs. 4-state, clock, and reset parity between SV RTL and SystemC `SC_MODULE`/TLM headers. |
| **2. Formal Equivalence** | `svcc` (`rtl-prove`/`prove-sec`) + `InFormal` (`check_sec`) | Proves functional / C2RTL equivalence and explicitly reports `NOT COVERED` boundaries (multi-clock, async reset, delta-cycle races, 4-state X/Z, UPF). |
| **3. Lockstep Dual-DUT Co-Sim** | `svrun` + `svrun-sc` | Executes SystemC model and SV RTL side-by-side inside `svrun`'s single unified scheduler under the **same** testbench (SV-UVM or UVM-SystemC/CRAVE/FC4SC) to close every formal `NOT COVERED` boundary (delta cycles, multi-clock, 4-state X/Z, UPF, long stress). |
| **4. Cross-Language TB & Coverage Parity** | `svrun` + `svrun-sc` | Supports **Swap-the-DUT** (UVM-SystemC/CRAVE/FC4SC TB on SC model vs. SV RTL) and **Swap-the-TB** (SV-UVM vs. UVM-SystemC/CRAVE/FC4SC on the same RTL), unifying **FC4SC + SV covergroups + SVA + RTL code coverage** and comparing CRAVE vs. SV CRV closure. |

---

## 3. Workspace Layout, Core Module DAG & Extraction Boundaries

The `svrun` Cargo workspace (`Cargo.toml`, `rust-version = "1.85"`, `unsafe_code = "forbid"`, `missing_docs = "warn"`, `clippy::pedantic -D warnings`) comprises three crates:

| Crate | Path | `crates.io` | Role & Dependencies |
| :--- | :--- | :--- | :--- |
| **`svrun`** | `.` (`src/`) | Publishable (`0.3.0`) | Core IEEE 1800-2023 simulator, CLI, and optional `--features mcp` / `--features fst` / `--features parallel`. Zero HTTP/LLM deps. |
| **`svrun-wavedb`** | `crates/svrun-wavedb/` | Publishable (`0.3.0`) | Standalone planar 4-state waveform DB, pure-Rust VCD reader, `--features fst` FST reader, `--features serde` JSON export, and 5 bounded `svrun.evidence/1` seams. Zero `svrun`, `svlang`, HTTP, or LLM deps. |
| **`svrun-ai`** | `apps/svrun-ai/` | `publish = false` (`0.3.0`) | Optional local Ollama companion (`localhost:11434`, pure-`std` `TcpStream` HTTP/1.1 + `serde_json`) for Gemma 3 + Qwen Coder workflows over bounded `svrun.evidence/1` packets and `UiBridge`. |

Inside the root `svrun` crate, `scripts/gate.sh` (Stage 4) mechanically enforces a **strict acyclic module DAG** and purity boundaries:

```text
error (zero crate:: deps)
value (zero crate:: deps; planar 4-state Logic4, flat StateBuffer w/ force/deposit/release, 128B PartitionWriteLog)
ui    (zero crate:: deps; zero GUI deps; UiState, UiCommand, UiBridge, HeadlessUiBridge)
  └── ir (depends only on: value; zero svlang / svrun_wavedb; files, SourceLoc, StmtId, BranchKind, StmtMeta)
        ├── partition (depends on: ir; static cone/level DAG + DSU multi-driver/array coalescing)
        ├── frontend  (depends on: error, ir, value; ONLY module permitted to import `svlang`; lowers Loc + branch metadata)
        ├── trace     (depends on: error, ir, value; TraceSink, BranchDecision, WriteAttribution, MemoryTraceSink, VcdSink, FstSink)
        ├── backend   (depends on: error, ir, partition, value; ExecutionBackend: CpuScalar, CpuParallel, Gpu seam)
        └── scheduler (depends on: backend, error, ir, partition, trace, value; IEEE 1800 §4.4 + PhaseHook + deterministic attribution)
              └── debug   (depends on: error, ir, scheduler, value; DebugSession stepping, force, hierarchy, driver/load cones)
              └── query   (depends on: error, ir, scheduler::StopReason, trace, ui, value, svrun_wavedb; zero svlang/frontend/session/mcp)
                    └── session (depends on core modules + svrun_wavedb; SimOptions, Simulator, wavedb(), batch parallel)
                          ├── mcp  (--features mcp; 24 stdio JSON-RPC 2.0 tools, `svrun.<kind>/1`)
                          └── main (human + agent-first CLI, Evidence subcommands, `svrun diagnose` subprocess delegation)
```

---

## 4. Preserved Architectural Seams & Provenance

### 4.1 `StateBuffer` (`src/value.rs`) — Apple M5 Max UMA + `svrun-sc` Boundary
- Planar contiguous `u32` arenas (`val_words`, `xz_words`, `array_val_words`, `array_xz_words`) and orthogonal `force_mask`, `force_val`, `force_xz` planes indexed by dense `SignalId(u32)` and `ArrayId(u32)`:
  - **Apple M5 Max:** Direct zero-copy mapping onto Metal `MTLStorageModeShared` buffers; `#[repr(align(128))]` per-partition `PartitionWriteLog` (with `StagedWrite`, `StagedArrayWrite`, `StagedLoc`, `StagedBranch`) avoids P-core false sharing while keeping `CpuScalar` and `CpuParallel` bit-exact.
  - **Optional `svrun-sc` (C++17):** Zero-copy `SignalId` bindings directly into `StateBuffer` word offsets.
  - **Orthogonal `force`/`deposit`/`release` planes:** Implemented cleanly without changing signal indexing (`read_driven` preserves unforced driven bits; `blend_forced` preserves intra-block `force` observation).
  - **Automatic SV→SC 4-state boundary guards:** Whenever a 4-state SV driver drives a 2-state SystemC port, checking `xz_words != 0` at the boundary flags X/Z leakage deterministically (implemented in `svrun-wavedb::diff_traces` via `PortMapping::is_two_state_ref`, closing Rung 2's 2-state proof assumption).

### 4.2 Stratified Event Scheduler (`src/scheduler.rs`) — IEEE 1800 ↔ IEEE 1666 Interleaving
`Kernel` executes IEEE 1800-2023 §4.4 regions in strict order per timestamp, aligning directly with IEEE 1666 SystemC simulation phases for future lockstep interleaving:

| IEEE 1800-2023 Region (`svrun`) | IEEE 1666 SystemC Phase (`svrun-sc`) |
| :--- | :--- |
| `Active` | `Evaluate` (SC_METHOD / SC_THREAD) |
| `Inactive` (`#0`) | Immediate notification (`notify()`) |
| `NBA` (`<=`) | `Update` (`sc_signal::update()`) |
| Delta-cycle convergence loop | `Delta-Notify` (`notify(SC_ZERO_TIME)`) |
| Time wheel (`BTreeMap<u64, TimeSlot>`) | `Timed-Notify` (`notify(t)`) & TLM-2.0 quantum sync |
| `Postponed` (`$strobe`) | End-of-time-slot lockstep comparator & trace commit |

### 4.3 Source Provenance & Deterministic Trace Attribution (`src/ir.rs`, `src/frontend.rs`, `src/trace.rs`, `src/query.rs`)
- `SimDesign` stores `files: Vec<String>` (`file == 0` sentinel for `SourceLoc::UNKNOWN`), `stmt_table: Vec<StmtMeta>`, and `SourceLoc` spans lowered from `svlang::Locator` in `src/frontend.rs` for scopes, signals, arrays, subroutines, processes, statements, and `SimExpr::Cond`.
- During simulation, `BranchDecision { loc, kind, condition, evaluated, taken }` and `WriteAttribution { time, delta, signal, process, stmt_id, loc, branches }` stream through `TraceSink::wants_attribution()` / `TraceSink::on_write_attribution(&WriteAttribution)` in strict 1:1 chronological pairing with `TraceSink::on_change` (`src/scheduler.rs`).
- `MemoryTraceSink` maintains 1:1 `event_attr_counts: Vec<usize>` aligned with `TraceEvent`s (`SharedMemorySink::event_attr_counts_snapshot`), consumed by `build_wavedb_with_event_counts` in `SimSession::wavedb()`, while `SharedWaveDbSink` provides direct live `(time, delta)` streaming into `svrun_wavedb::WaveDb`.
- `TraceSink` remains transport- and language-agnostic (`VcdSink`, `--features fst` `FstSink`, `MemoryTraceSink`, `SharedWaveDbSink`, `TeeSink`), ready for future unified SV + SystemC coverage/trace streams.

---

## 5. AI-Controlled Live UI Architecture (Chrome-DevTools / AG-UI / MCP Apps Pattern)

To let a human engineer **observe the live UI in real time and steer decisions via clicks or prompts** while an AI agent operates the simulator and GUI autonomously, `svrun` separates the UI control plane into three clean layers (with **zero GUI crate dependencies** inside the core `svrun` crate):

1. **Domain-Level Semantic UI Control (`src/ui.rs` + `src/query.rs` + `svrun mcp`, implemented in Phase 2A & extended in `v0.3.0`):**
   - `UiState` (`schema: svrun.ui_state/1`) is a compact semantic snapshot of the GUI (`active_panel`, `viewport` + `C1`/`C2` cursors, `watched_signals`, `highlighted_cone`, `selected_scope`, `annotations`, `decisions`, monotonic `revision`).
   - `UiCommand` (`SetPanel`, `FocusTime`, `AddSignals`, `SetWatchedSignals`, `RemoveSignals`, `HighlightCone`, `SelectScope`, `AddAnnotation`, `ClearAnnotations`, `ProposeDecision`, `ResolveDecision`, `DismissDecision`) + `UiBridge` / `HeadlessUiBridge` (`ui_snapshot`, `ui_control`, `ui_propose_decision`, `ui_resolve_decision`) allow agents to focus bug timestamps, pin signals, highlight causal cones, drop callouts, and present interactive HITL decision cards.
   - `UiBridge::focus_causal_evidence` and `query::sync_ui_from_evidence(&mut dyn UiBridge, &EvidencePacket)` automatically synchronize panels, viewport windows, cursors, watched signals, cone highlights, and severity-tagged annotations directly from any `svrun.evidence/1` packet (used by `svrun mcp` and `apps/svrun-ai`).
2. **Bidirectional Live Streaming & HITL Interrupts (AG-UI Pattern, planned for `apps/svrun-studio`):**
   - Connect `apps/svrun-studio` to `svrun mcp` via a local WebSocket/Unix socket carrying AG-UI-style live events (`StateSnapshot`, `StateDelta`, `ToolCallStart/End`, `Interrupt` on `UiDecision::Pending`, and `Resume` when the user clicks or enters a prompt).
   - Add `ui_capture` (optional PNG/SVG viewport snapshot) for multimodal inspection alongside deterministic semantic snapshots.
3. **Two Delivery Targets Sharing One `UiBridge`:**
   - **Embedded Agent Host UI (MCP Apps / `mcp-ui`):** Serve a lightweight sandboxed interactive waveform + causal-cone + decision-card view directly inside MCP-App-capable hosts (Antigravity, Claude, Cursor) with zero separate app launch.
   - **Native M5 Max Desktop Studio (`apps/svrun-studio`, `publish = false`):**
     - If built in **`egui` + `wgpu`** (120 FPS Metal): enable **AccessKit** (`ctx.enable_accesskit()`) and expose an embedded CDP-style `--driver <port>` endpoint returning semantic widget trees (`[ref=eN]`) plus `ui_click`/`ui_type` alongside domain `UiCommand`s — avoiding brittle pixel/coordinate automation.
     - If built in **Tauri 2.0** (reusing PulseWave Studio): expose the WebView remote-debugging CDP endpoint plus `UiBridge` WebSocket.

---

## 6. Deterministic Evidence Packets (`crates/svrun-wavedb`) & Local-AI Layer (`apps/svrun-ai`)

- **Core invariant:** `svrun` and `svrun-wavedb` are **100% deterministic, zero-HTTP, and zero-LLM-SDK**. Raw multi-GB VCD/FST dumps or large RTL files are never fed directly into local models.
- Instead, `crates/svrun-wavedb` distills live simulation or VCD/FST traces into bounded, `file:line`-cited **JSON Evidence Packets (`schema: "svrun.evidence/1"`, ~500–2,000 tokens via a 4-stage AST compactor + fixed-point `token_estimate` solver defaulting to `1800`)**, shared identically across Rust APIs, CLI, MCP, `apps/svrun-ai`, and future `apps/svrun-studio`:
  1. `inspect_state(scope_or_glob, time, max_signals)` (`svrun inspect`, MCP `inspect_state`) — historical/live flat `StateBuffer` / `WaveDb` reads with explicit 4-state `has_x`/`has_z`/`xz_bit_count`/`xz_bits`/`forced` flags.
  2. `active_driver_cone(signal, time, max_depth, what_if)` (`svrun cone`, MCP `active_driver_cone`) — dynamic backward causality chain preserving `svlang` `file:line` (`SourceLoc`) spans and `PacketBranchOutcome` predicates, static fallback when unattributed, and optional `WhatIfSummary` counterfactual snapshots.
  3. `find_x_origin(signal, time)` (`svrun x-origin`, MCP `find_x_origin`) — backward walk over planar `xz_words != 0` to the exact first cycle, delta, process, `XInjectionKind`, and `file:line` statement that injected `X`.
  4. `query_wave_window(signals, t_start, t_end, options)` (`svrun wave-window`, MCP `query_wave_window`) — transition counts, stuck-at & multi-signal condition stalls (`StallCondSpec`), auto/explicit FSM timelines (`FsmSpec`), and valid/ready protocol bursts (`BurstSpec`) over VCD/FST/live `WaveDb`.
  5. `diff_traces(ref_trace, dut_trace, mapping)` (`svrun diff-traces`, MCP `diff_traces`) — exact first-divergence timestamp `T_div`, diverging signals, SV→SC 2-state X-guard violations (`PortMapping::is_two_state_ref`), local causal cone at `T_div`, and timescale/0-posedge diagnostic warnings (directly serving Rung 3 SC↔RTL co-sim).
- **CLI & MCP Integration (`src/main.rs`, `src/mcp.rs`):**
  - `svrun` CLI adds `inspect`, `cone`, `x-origin`, `wave-window`, `diff-traces` (supporting `--vcd`, `--fst`, or live SV sources), and `diagnose` (clean subprocess delegation to `svrun-ai`).
  - `svrun mcp` (`--features mcp`) exposes **24** schema-versioned (`svrun.<kind>/1`) JSON-RPC 2.0 tools: the 19 Phase 2A session/debug/trace/UI tools plus the 5 `svrun.evidence/1` seams.
- **Local Ollama Companion (`apps/svrun-ai`, `publish = false`):**
  - Pure-`std` HTTP/1.1 client (`http.rs`, `ollama.rs`) over `std::net::TcpStream` targeting local **Ollama (`http://localhost:11434`)** (zero external HTTP/TLS/LLM-SDK dependencies; zero IP egress).
  - **`ModelRouter` (`router.rs`):** Discovers installed tags via `/api/tags` and routes `ModelRole::Fast` (`gemma3:12b` -> `gemma3:4b` -> fallback) for NL-to-`WaveDb` planning (`nl_query_wavedb`, `svrun.ai_query/1`), `UiBridge` auto-population (`populate_ui_from_nl`, `svrun.ui_state/1`), and regression cluster briefs (`cluster_triage_cases` keyed by `(causal_cone_hash, T_div_hash)`), and `ModelRole::Coder` (`qwen2.5-coder:7b` -> `qwen*` -> `gemma3*`) for cited root-cause diagnosis (`diagnose`, `svrun.ai_diagnose/1`) and SC-vs-RTL divergence triage (`triage_divergence`, `svrun.ai_triage/1`).
  - **Prompt Boundedness & Citation Guard (`prompt.rs`):** `BoundedPrompt` enforces `<= 2000` tokens per `svrun.evidence/1` packet and `<= 128` signals in `DesignCatalogSummary`, while `verify_citations` checks model-cited `file:line` spans and signals against the supplied evidence.

---

## 7. Monorepo vs. `crates.io` Policy

- **One private GitHub monorepo** (`mayurkubavat/svrun`) holds the publishable Rust crates (`svrun`, `crates/svrun-wavedb`), local-only companion apps (`apps/svrun-ai` and future `apps/svrun-studio`, `publish = false`), full docs (`docs/`), research vault (`research/`), scripts (`scripts/`), and optional `svrun-sc` C++17 bridge.
- When published to `crates.io`, `Cargo.toml`'s `exclude` strips non-crate directories (`apps/`, `crates/`, `docs/`, `research/`, `scripts/`, etc.) so `svrun` and `svrun-wavedb` remain lean, headless, and tag-aligned (`v0.x.y`).
