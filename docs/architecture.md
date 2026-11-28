# svrun Architecture & Unified IEEE 1800 / IEEE 1666 Verification Plan

## 1. Scope Decision

`svrun` is a modular, deterministic Rust simulation kernel targeting **industry-standard verification languages only**:

- **IEEE 1800-2023**: SystemVerilog RTL, gate-level/SDF, UPF, SVA, functional/code coverage, and UVM 1800.2.
- **IEEE 1666**: SystemC 3.0 and TLM-2.0 (`b_transport` + `tlm_quantumkeeper`) via the optional C++17 `crates/svrun-sc` adapter crate (`UVM-SystemC`, `CRAVE`, `FC4SC`, and `systemc-lp` deferred to future milestones / Rung 4).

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

The `svrun` Cargo workspace (`Cargo.toml`, `rust-version = "1.85"`, `missing_docs = "warn"`, `clippy::pedantic -D warnings`) comprises four crates (`svrun`, `svrun-wavedb`, and `svrun-ai` enforce `unsafe_code = "forbid"`, while `svrun-sc` sets `unsafe_code = "deny"` and confines all `unsafe` strictly to `crates/svrun-sc/src/ffi.rs`):

| Crate | Path | `crates.io` | Role & Dependencies |
| :--- | :--- | :--- | :--- |
| **`svrun`** | `.` (`src/`) | Publishable (`0.3.0`) | Core IEEE 1800-2023 simulator, CLI (including `svrun cosim` subprocess delegation), and optional `--features mcp` / `--features fst` / `--features parallel`. `#![forbid(unsafe_code)]`; zero `svrun-sc`, C++, HTTP, or LLM deps. |
| **`svrun-wavedb`** | `crates/svrun-wavedb/` | Publishable (`0.3.0`) | Standalone planar 4-state waveform DB, pure-Rust VCD reader, `--features fst` FST reader, `--features serde` JSON export, and 5 bounded `svrun.evidence/1` seams. `#![forbid(unsafe_code)]`; zero `svrun`, `svlang`, `svrun-sc`, C++, HTTP, or LLM deps. |
| **`svrun-ai`** | `apps/svrun-ai/` | `publish = false` (`0.3.0`) | Optional local Ollama companion (`localhost:11434`, pure-`std` `TcpStream` HTTP/1.1 + `serde_json`) for Gemma 3 + Qwen Coder workflows over bounded `svrun.evidence/1` packets and `UiBridge` (including `triage_divergence_with_ui`). `#![forbid(unsafe_code)]`. |
| **`svrun-sc`** | `crates/svrun-sc/` | `publish = false` (`0.3.0`, `links = "svrun_sc"`) | Optional C++17 IEEE 1666 SystemC 3.0 & TLM-2.0 (`b_transport` + `tlm_quantumkeeper`) adapter, planar `StateBuffer` bindings, SV→SC 2-state X-guards, and Rung 3 lockstep co-sim harness (`svrun-sc` CLI). Builds cleanly in safe stub mode when SystemC is absent (`SVRUN_SC_NO_SYSTEMC=1`). |

Inside the root `svrun` crate, `scripts/gate.sh` (Stage 4) mechanically enforces a **strict acyclic module DAG** and purity boundaries (including zero `svrun-sc`, C++, or `unsafe` in `svrun`/`svrun-wavedb` and strict isolation of `unsafe` to `crates/svrun-sc/src/ffi.rs`):

```text
error (zero crate:: deps)
value (zero crate:: deps; planar 4-state Logic4, flat StateBuffer w/ effective_word + force/deposit/release, 128B PartitionWriteLog)
ui    (zero crate:: deps; zero GUI deps; UiState, UiCommand, UiBridge, HeadlessUiBridge)
  └── ir (depends only on: value; zero svlang / svrun_wavedb; files, SourceLoc, StmtId, BranchKind, StmtMeta)
        ├── partition (depends on: ir; static cone/level DAG + DSU multi-driver/array coalescing)
        ├── frontend  (depends on: error, ir, value; ONLY module permitted to import `svlang`; lowers Loc + branch metadata)
        ├── trace     (depends on: error, ir, value; TraceSink, BranchDecision, WriteAttribution, MemoryTraceSink, VcdSink, FstSink)
        ├── backend   (depends on: error, ir, partition, value; ExecutionBackend: CpuScalar, CpuParallel, Gpu seam)
        └── scheduler (depends on: backend, error, ir, partition, trace, value; IEEE 1800 §4.4 + PhaseHook co-sim seams + deterministic attribution)
              └── debug   (depends on: error, ir, scheduler, value; DebugSession stepping, force, hierarchy, driver/load cones)
              └── query   (depends on: error, ir, scheduler::StopReason, trace, ui, value, svrun_wavedb; zero svlang/frontend/session/mcp)
                    └── session (depends on core modules + svrun_wavedb; SimOptions, Simulator, wavedb(), batch parallel)
                          ├── mcp  (--features mcp; 24 stdio JSON-RPC 2.0 tools, `svrun.<kind>/1`)
                          └── main (human + agent-first CLI, Evidence subcommands, `svrun diagnose` & `svrun cosim` subprocess delegation)
```

---

## 4. Preserved Architectural Seams & Provenance

### 4.1 `StateBuffer` (`src/value.rs`) — Apple M5 Max UMA + `svrun-sc` Boundary
- Planar contiguous `u32` arenas (`val_words`, `xz_words`, `array_val_words`, `array_xz_words`) and orthogonal `force_mask`, `force_val`, `force_xz` planes indexed by dense `SignalId(u32)` and `ArrayId(u32)`:
  - **Apple M5 Max:** Direct zero-copy mapping onto Metal `MTLStorageModeShared` buffers; `#[repr(align(128))]` per-partition `PartitionWriteLog` (with `StagedWrite`, `StagedArrayWrite`, `StagedLoc`, `StagedBranch`) avoids P-core false sharing while keeping `CpuScalar` and `CpuParallel` bit-exact.
  - **Optional `svrun-sc` (C++17) Boundary (`src/value.rs`, `crates/svrun-sc/src/bindings.rs`):** `StateBuffer::effective_word` and `StateBuffer::read_effective_words` blend `(val_words, xz_words)` with active `force_mask`/`force_val`/`force_xz` words cleanly. `SvrunScModuleBridge` maps `SignalId` layouts to SystemC `sc_lv`/`sc_logic` using `(m_data = val ^ xz, m_ctrl = xz)` (reconciling `svrun`'s `X=(0,1), Z=(1,1)` with SystemC's `Log_Z=(0,1), Log_X=(1,1)`).
  - **Orthogonal `force`/`deposit`/`release` planes:** Implemented cleanly without changing signal indexing (`read_driven` preserves unforced driven bits; `blend_forced` preserves intra-block `force` observation).
  - **Automatic SV→SC 2-state boundary guards (`crates/svrun-sc/src/xguard.rs`, `svrun-wavedb`):** On every 4-state SV → 2-state SystemC (`bool`, `sc_uint`, `sc_int`, `sc_bv`, or TLM-2.0 readback) crossing, `read_and_guard_signal` / `read_sv_signal_for_tlm` inspects effective `xz_words != 0`, logs a deterministic `XGuardEvent`, and coerces `X/Z -> 0` (`val & !xz`). In Rung 3 lockstep co-sim, `merge_x_guard_events` merges runtime `XGuardEvent`s with `svrun-wavedb::diff_traces` (`PortMapping::is_two_state_ref`) into `svrun.evidence/1`.

### 4.2 Stratified Event Scheduler (`src/scheduler.rs`) — IEEE 1800 ↔ IEEE 1666 Interleaving
`Kernel` executes IEEE 1800-2023 §4.4 regions in strict order per timestamp, aligning directly with IEEE 1666 SystemC simulation phases via backward-compatible `PhaseHook` extensions (`on_initialize_with_state`, `on_delta_end_with_state`, `on_postponed_with_state`, `next_pending_time`), `Kernel::next_event_time`, `Kernel::commit_external_writes` (attributing external writes to `ProcessId(u32::MAX)` / `"<external>"` without setting `under_ai = true`), and `step_delta` hook parity. `LockstepPhaseHook` (`crates/svrun-sc/src/cosim.rs`) drives `ScRuntime` via `sc_stage_callback_if` (`SC_POST_UPDATE | SC_PRE_TIMESTEP | SC_PRE_PAUSE`), `sc_pending_activity_at_current_time()`, `simc->next_time(nt)`, and `tlm_quantumkeeper`:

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
- `TraceSink` remains transport- and language-agnostic (`VcdSink`, `--features fst` `FstSink`, `MemoryTraceSink`, `SharedWaveDbSink`, `TeeSink`), serving alongside Rung 3 reference `WaveDb` capture and ready for future Rung 4 unified SV + SystemC coverage/trace streams.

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

## 7. Optional SystemC 3.0 / TLM-2.0 Bridge & Rung 3 Lockstep Co-Sim (`crates/svrun-sc`)

1. **SystemC 3.0 Discovery & Stub Mode (`crates/svrun-sc/build.rs`, `src/runtime.rs`):**
   - Build-time discovery follows the strict precedence order: `SVRUN_SC_NO_SYSTEMC=1|true` (stub mode) -> `$SYSTEMC_HOME` -> `pkg-config --atleast-version=3.0.0 systemc` -> `/usr/local/systemc-3.0.0` -> `/opt/homebrew/opt/systemc` -> `/usr/local`.
   - Requires SystemC >= 3.0 headers (`SC_VERSION_MAJOR >= 3`) and a dynamic `libsystemc` (`libsystemc.dylib` / `libsystemc.so`), compiling C++17 shims (`-std=c++17`) with `-Wl,-rpath,<libdir>` (and macOS `-Wl,-u,_sc_main` retention). When absent or disabled, `crates/svrun-sc` compiles safe Rust stubs (`cfg(not(svrun_has_systemc))`) where `systemc_available()` returns `false` and `ScRuntime::new` returns `Err(ScError::Unsupported)`.
2. **FFI Isolation & Safety Invariants (`crates/svrun-sc/src/ffi.rs`, `src/runtime.rs`, `cpp/svrun_sc_runtime.cpp`):**
   - `crates/svrun-sc` sets `unsafe_code = "deny"` and confines every `unsafe` block strictly to `src/ffi.rs` (`#![forbid(unsafe_code)]` on every sibling module).
   - Safety invariants: process-global `SESSION_OWNER` `Mutex<Option<ThreadId>> + Condvar` serializes concurrent sessions across OS threads while failing fast on same-thread re-entrancy (`ScError::SessionActive`); `ScRuntime` is `!Send + !Sync` to bind QuickThreads coroutines to their creating OS thread; handle tokens validate thread-local `ACTIVE_SESSION` `session_id`; `ContextHandle::drop` destroys the C++ runtime before releasing pinned `TlmTargetCallbackState` closures; C++ `try/catch` + `sc_report_handler` + Rust `catch_unwind_ffi` prevent exceptions/panics from crossing FFI; and teardown retires `sc_simcontext` rather than deleting suspended `SC_THREAD`/`SC_CTHREAD` QuickThreads contexts (`ScRuntime::last_teardown_retired()`).
3. **Planar Port Bindings & SV→SC 2-State X-Guards (`src/bindings.rs`, `src/xguard.rs`, `cpp/svrun_sc_ports.*`):**
   - `SvrunScModuleBridge` binds `SignalId`s via `PortBindingSpec` across `BindingDirection::{SvToSc, ScToSv, InOut}` and `ScPortType::{Bool, ScUint(u32), ScInt(u32), ScBv(u32), ScLv(u32), ScLogic}` (supporting arbitrary `sc_bv`/`sc_lv` widths via `SvrunDynSignalPort` and pre-elaboration `init_sv_to_sc` / `set_initial_no_event` seeding).
   - Planar 4-state translation applies `m_ctrl = xz`, `m_data = val ^ xz`. Every SV→SC crossing to a 2-state target (`Bool`, `ScUint`, `ScInt`, `ScBv`, or TLM-2.0 readback) runs `read_and_guard_signal` / `read_sv_signal_for_tlm` (`crates/svrun-sc/src/xguard.rs`), recording deterministic `XGuardEvent`s whenever effective `xz_words != 0` and coercing `X/Z -> 0`.
4. **Loosely-Timed TLM-2.0 & `QuantumKeeper` Scheduling (`src/tlm.rs`, `cpp/svrun_sc_tlm.*`):**
   - Exposes `TlmInitiatorBridge` (immediate and `SC_THREAD`-backed `b_transport` + `qk_sync_threaded`), `TlmTargetBridge` (safe Rust handler closures wrapped in `catch_unwind_ffi`), `TlmTxn` (`TlmCmd`, `TlmStatus`), and `QuantumKeeper` (`set_global_quantum`, `inc`, `need_sync`, `sync`, and `schedule_sync` via pooled `SyncSlot` `sc_event`s surfaced through `ScRuntime::next_pending_ps()`).
5. **Rung 3 Lockstep Co-Sim, Evidence & Companion Integration (`src/cosim.rs`, `src/main.rs`, `apps/svrun-ai`):**
   - `run_lockstep` / `run_lockstep_with_setup` (`LockstepPhaseHook`) synchronizes SV and SystemC delta loops and time-wheel wakeups (`next_pending_ticks = ps.div_ceil(ps_per_tick)`), records settled `Postponed` SystemC outputs into `ref_wavedb` (timescale-aligned to `dut_wavedb`), runs `svrun_wavedb::diff_traces` + `merge_x_guard_events` to emit `svrun.evidence/1`, and feeds `svrun::sync_ui_from_evidence` (`UiBridge`) and `svrun_ai::triage_divergence_with_ui` (`svrun.ai_triage/1`).
   - Exposed via the `svrun-sc` CLI binary and `svrun cosim [ARGS...]` subprocess delegation (`SVRUN_COSIM_BIN` -> sibling `svrun-sc` -> `PATH`). `uvm-systemc`, `crave`, `fc4sc`, and `systemc-lp` remain deferred to future milestones / Rung 4.

---

## 8. Monorepo vs. `crates.io` Policy

- **One private GitHub monorepo** (`mayurkubavat/svrun`) holds the publishable Rust crates (`svrun`, `crates/svrun-wavedb`), local-only companion apps (`apps/svrun-ai` and future `apps/svrun-studio`, `publish = false`), full docs (`docs/`), research vault (`research/`), scripts (`scripts/`), and optional `svrun-sc` C++17 bridge.
- When published to `crates.io`, `Cargo.toml`'s `exclude` strips non-crate directories (`apps/`, `crates/`, `docs/`, `research/`, `scripts/`, etc.) so `svrun` and `svrun-wavedb` remain lean, headless, and tag-aligned (`v0.x.y`).
