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

## 3. Core Module DAG & Extraction Boundaries

```text
error (zero deps)
value (zero deps; planar 4-state Logic4, flat StateBuffer, 128B PartitionWriteLog)
  └── ir (depends only on: value; zero svlang dep)
        ├── partition (static cone/level DAG for CPU-parallel & GPU)
        ├── frontend  (ONLY module permitted to import `svlang`)
        ├── trace     (TraceSink trait, VcdSink, MemoryTraceSink)
        ├── backend   (ExecutionBackend trait: CpuScalar, CpuParallel, Gpu seam)
        └── scheduler (IEEE 1800 §4.4 stratified wheel + IEEE 1666 hook seam)
              └── debug   (DebugSession stepping, force, hierarchy, driver/load cones)
                    └── session (zero-global SimOptions, Simulator, batch parallel)
```

---

## 4. Preserved Architectural Seams

### 4.1 `StateBuffer` (`src/value.rs`) — Apple M5 Max UMA + `svrun-sc` Boundary
- Planar contiguous `u32` arenas (`val_words`, `xz_words`) indexed by dense `SignalId(u32)`:
  - **Apple M5 Max:** Direct zero-copy mapping onto Metal `MTLStorageModeShared` buffers; `#[repr(align(128))]` per-partition write logs avoid P-core false sharing.
  - **Optional `svrun-sc` (C++17):** Zero-copy `SignalId` bindings directly into `StateBuffer` word offsets.
  - **Planned `force`/`deposit`/`release` planes:** Orthogonal mask/value word planes layered cleanly onto `StateBuffer` without changing signal indexing.
  - **Automatic SV→SC 4-state boundary guards:** Whenever a 4-state SV driver drives a 2-state SystemC port, checking `xz_words != 0` at the boundary flags X/Z leakage deterministically (closing Rung 2's 2-state proof assumption).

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

### 4.3 Unified Trace & Coverage (`src/trace.rs` & future coverage module)
- `TraceSink` is transport- and language-agnostic: SV signals, SystemC `sc_signal`s, and TLM-2.0 transactions can stream onto one unified timeline (VCD, future FST/XTrace, or live `apps/svrun-studio` / PulseWave ring buffer).
- Future coverage DB normalizes SV covergroups, SVA cover properties, RTL statement/branch/toggle coverage, and **FC4SC** coverage exports into one common schema for Rung 4 closure comparison.

---

## 5. AI-Controlled Live UI Architecture (Chrome-DevTools / AG-UI / MCP Apps Pattern)

To let a human engineer **observe the live UI in real time and steer decisions via clicks or prompts** while an AI agent operates the simulator and GUI autonomously, `svrun` separates the UI control plane into three clean layers (with **zero GUI crate dependencies** inside the core `svrun` crate):

1. **Domain-Level Semantic UI Control (`src/ui.rs` + `svrun mcp`, implemented in Phase 2A):**
   - `UiState` (`schema: svrun.ui_state/1`) is a compact semantic snapshot of the GUI (`active_panel`, `viewport` + `C1`/`C2` cursors, `watched_signals`, `highlighted_cone`, `selected_scope`, `annotations`, `decisions`, monotonic `revision`).
   - `UiCommand` + `UiBridge` (`ui_snapshot`, `ui_control`, `ui_propose_decision`, `ui_resolve_decision`) allow any agent to zoom to a bug timestamp, pin signals, highlight a `why_x` driver cone, drop timeline callouts, and present interactive HITL decision cards.
2. **Bidirectional Live Streaming & HITL Interrupts (AG-UI Pattern, planned for `apps/svrun-studio`):**
   - Connect `apps/svrun-studio` to `svrun mcp` via a local WebSocket/Unix socket carrying AG-UI-style live events (`StateSnapshot`, `StateDelta`, `ToolCallStart/End`, `Interrupt` on `UiDecision::Pending`, and `Resume` when the user clicks or enters a prompt).
   - Add `ui_capture` (optional PNG/SVG viewport snapshot) for multimodal inspection alongside deterministic semantic snapshots.
3. **Two Delivery Targets Sharing One `UiBridge`:**
   - **Embedded Agent Host UI (MCP Apps / `mcp-ui`):** Serve a lightweight sandboxed interactive waveform + causal-cone + decision-card view directly inside MCP-App-capable hosts (Antigravity, Claude, Cursor) with zero separate app launch.
   - **Native M5 Max Desktop Studio (`apps/svrun-studio`, `publish = false`):**
     - If built in **`egui` + `wgpu`** (120 FPS Metal): enable **AccessKit** (`ctx.enable_accesskit()`) and expose an embedded CDP-style `--driver <port>` endpoint returning semantic widget trees (`[ref=eN]`) plus `ui_click`/`ui_type` alongside domain `UiCommand`s — avoiding brittle pixel/coordinate automation.
     - If built in **Tauri 2.0** (reusing PulseWave Studio): expose the WebView remote-debugging CDP endpoint plus `UiBridge` WebSocket.

---

## 6. Deterministic Evidence Packets, `svrun-wavedb`, and Optional Local-AI Layer (`apps/svrun-ai`)

- **Core invariant:** `svrun` and `svrun-wavedb` stay **100% deterministic, zero-HTTP, and zero-LLM-SDK**. Raw multi-GB VCD/FST dumps or large RTL files are never fed directly into local models.
- Instead, deterministic Rust seams extract compact, `file:line`-cited **JSON Evidence Packets (~500–2,000 tokens, `schema: svrun.evidence/1`)**, shared identically by local Gemma/Qwen models, MCP frontier agents, and `apps/svrun-studio`:
  1. `inspect_state(scope_or_glob, time)` — reads flat `StateBuffer` / `WaveDb` with explicit 4-state `X`/`Z` flags.
  2. `active_driver_cone(signal, time, max_depth)` — dynamic backward causality chain preserving `svlang` `file:line` (`Loc`) spans and evaluated branch conditions (paired with `what_if` snapshots).
  3. `find_x_origin(signal, time)` — backward walk over planar `xz_words != 0` to the exact first cycle and statement that injected `X`.
  4. `query_wave_window(signals, t_start, t_end)` — transition counts, stuck-at/stall intervals (`cond` held ≥ N cycles), FSM timelines, and protocol bursts over FST/VCD/live `WaveDb`.
  5. `diff_traces(ref_trace, dut_trace, mapping)` — exact first-divergence timestamp `T_div`, diverging signals, SV→SC 2-state X-guard violations, and local causal cone at `T_div` (directly serving Rung 3 SC↔RTL co-sim).
- **Optional companion (`apps/svrun-ai`, `publish = false`):** Connects to local **Ollama (`localhost:11434`) / MLX / OpenAI-compatible** endpoints on Apple M5 Max UMA (zero API cost, zero IP egress):
  - **Gemma 3 (4B/12B/27B):** NL → deterministic `WaveDb` queries, auto-selecting 12–20 causal signals + zoom window into `UiBridge`, execution phase summaries, and bulk regression clustering by `(causal_cone_hash, T_div_hash)` into ~200-word cited briefs for frontier MCP agents.
  - **Qwen Coder (7B/14B/32B):** `svrun diagnose` cited RTL/SystemC root-cause analysis (optionally verified via `what_if` snapshot + `force`) and SystemC-vs-RTL divergence classification (RTL bug vs. SC abstraction/latency vs. 2-state X-coercion leak vs. delta-cycle race).

---

## 7. Monorepo vs. `crates.io` Policy

- **One private GitHub monorepo** (`mayurkubavat/svrun`) holds the Rust library/CLI crates, full docs (`docs/`), benchmarks (`benchmarks/`), regression corpora (`testdata/`), optional `svrun-sc` C++17 bridge, and future GUI (`apps/svrun-studio`, `publish = false`).
- When published to `crates.io`, `Cargo.toml`'s `exclude` strips non-crate directories so `svrun` (and any later extracted `svrun-*` crates) remain lean, headless, and tag-aligned (`v0.x.y`).
