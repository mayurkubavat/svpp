# STATUS — svl

> Private GitHub repository (`https://github.com/mayurkubavat/svl`; local clone `~/Silicon/git/svl`, symlinked at `~/Silicon/active/svl`). Update before ending a session.

## Architectural Scope & Strategy

- **Standards-only verification surface (no bespoke Rust TB/UVM DSL):** `svl` targets standard **IEEE 1800-2023 (SystemVerilog / UVM)** and **IEEE 1666 (SystemC 3.0 / TLM-2.0 implemented via `crates/svl-sc`; `UVM-SystemC`, `CRAVE`, `FC4SC`, and `systemc-lp` deferred to future milestones / Rung 4)** inside one unified, deterministic Rust simulation kernel, integrated with `svlang`, `svcc`, and `InFormal`.
- **4-Rung SystemC ↔ RTL ↔ SV/UVM Proof Bar** (see `docs/architecture.md` for full contract and seams):
  1. **Rung 1 (Static Contract):** `svlang` + `svcc` verify pin, bit-width, signedness, 2-state-vs-4-state, clock, and reset parity between SV RTL and SystemC `SC_MODULE`/TLM headers.
  2. **Rung 2 (Formal Equivalence):** `svcc` (`rtl-prove`/`prove-sec`) + `InFormal` (`check_sec`) prove functional/C2RTL equivalence and emit explicit `NOT COVERED` boundaries (multi-clock, async reset, delta-cycle races, 4-state X/Z, UPF).
  3. **Rung 3 (Lockstep Dual-DUT Co-Sim in `svl` + `crates/svl-sc`):** Implemented for SystemC 3.0 `SC_MODULE` and loosely-timed TLM-2.0 (`b_transport` + `tlm_quantumkeeper`) alongside SV RTL inside `svl`'s unified scheduler under the same SV testbench to close formal `NOT COVERED` boundaries (delta cycles, multi-clock, async reset, 4-state X/Z).
  4. **Rung 4 (Cross-Language TB & Coverage Parity, deferred):** Support Swap-the-DUT (`UVM-SystemC`/`CRAVE`/`FC4SC` TB on SC model vs. SV RTL) and Swap-the-TB (SV-UVM vs. `UVM-SystemC`/`CRAVE`/`FC4SC` on the same RTL), unifying **FC4SC + SV covergroups + SVA + RTL code coverage** and comparing CRAVE vs. SV CRV closure.

## Current Milestone

**`v0.4.0-dev` (Phase 3A Deterministic Evidence Engine `svl-wavedb`, `apps/svl-ai` Local Ollama Companion, Optional SystemC 3.0 / TLM-2.0 Rung 3 Lockstep Co-Sim Adapter, Simulation-Only SV/HVL Runtime, and `InFormal.app`-Style Tauri 2 `apps/svl-studio` Workbench) is complete on `main`** (`svl` `0.3.0`, `crates/svl-wavedb` `0.3.0`, `apps/svl-ai` `0.3.0` with `publish = false`, `apps/svl-studio/src-tauri` `0.3.0` with `publish = false`, `crates/svl-sc` `0.3.0` with `publish = false` and `links = "svl_sc"`, `rust-version = "1.85"`, `svlang = "0.6.2"` from `crates.io`; `crates.io` publish intentionally deferred).

### Simulation-Only SV/HVL Runtime (`v0.4.0` — Zero Coverage / Zero Randomization)

- **`interface`, `modport`, `virtual interface`, and `clocking` (`src/{ir,frontend,scheduler}.rs`, `tests/v04_sim_hvl.rs`):**
  - Full interface declarations/instances, internal signals/nets/HVL vars, interface functions/blocking tasks, hierarchical `intf.sig`, interface & `modport` module port binding, `virtual interface` handles (`null` checks, rebinding, member access, `vif.cb`).
  - `clocking cb @(posedge clk); ... endclocking` with `@(cb)`/`@(vif.cb)`, `default clocking` + `##N`, Preponed `#1step` input sampling, explicit positive `#N` input skew historical reads, and `#0` NBA / `#N` output drives.
- **Concurrency & Synchronization:** `fork..join` / `join_any` / `join_none` with lexical heap-cell capture, `wait fork`, recursive descendant `disable fork`, named `event` (`->`, `->>`, `@(e)`, level-sensitive `wait(e.triggered)` per IEEE 1800-2023 §15.5.3), built-in `semaphore` and bounded/unbounded `mailbox`.
- **Dynamic Containers & `string`:** Queues (`[$]`), dynamic arrays (`[]`), associative arrays (`[K]` for integer/bit-vector/string keys with `first`/`next`/`last`/`prev`), and `string` operators/methods + `%s` formatting.
- **Core OOP `class` Runtime (Simulation-Only):** Heap-allocated handles (`new`, `new src`, `null` runtime errors, aliasing), instance & `static` members, blocking class tasks, `this`/`super`, single inheritance (`extends`), `virtual` vtable dispatch, `extern` methods, parameterized classes, and `$cast`. Explicitly rejects `rand`/`randc`, `constraint`, `covergroup`, and `.randomize()` with `SimError::UnsupportedConstruct`. All HVL heap state lives in `Kernel::hvl` (`KernelSnapshot` / `what_if` rollback + `CpuScalar == CpuParallel` preserved; `14/14` tests in `tests/v04_sim_hvl.rs`).

### `InFormal.app`-Style Tauri 2 Workbench (`apps/svl-studio`, `publish = false`) & Live MCP Bridge

- **Tauri 2.5 + React 18 + TypeScript + Dockview 8 + CodeMirror 6 + ELK.js + SEP-1865 MCP App (`apps/svl-studio/`):**
  - Replaced the initial `egui` prototype with an `InFormal.app`-grade dockable workbench (`MenuBar`, `ContextBar`, `WelcomePane`, `CommandPalette` `Cmd+K`, `ShortcutSheet` `?`, Dark/Light theme, `DesignTree`, HiDPI Canvas `TraceView` with radix switching + `C1`/`C2` delta cursors + annotations, CodeMirror 6 `SourceView` with inline `@ C1` value widgets, ELK.js `ConeSchematic`, HITL `ProposalsCopilot` + local Ollama, `EvidenceConsole` + `diff_traces`, Sim Transport Bar, interactive `WhatIfDrawer`, and single-file MCP App bundle via `vite.mcp-app.config.ts`).
  - Rust Tauri 2.5 backend (`apps/svl-studio/src-tauri`, `#![forbid(unsafe_code)]`) exposes Tauri commands directly over `svl`, `svl-wavedb`, and `svl-ai`, retains the pure-`std` `127.0.0.1:7474` loopback AI `--driver` server, runs the live atomic filesystem mailbox `MailboxBridge` (`~/.svl/live-bridge`) synced with `svl mcp` (`FileMailboxUiBridge` in `src/ui.rs`, zero `std::net`), and pushes live `svl://ui-state` events to React.
  - CLI `svl` defaults to CLI simulation mode; `svl -gui` / `svl --gui [FILE|OPTIONS...]` launches `/Applications/SVL.app` (installed by `scripts/install_macos_app.sh`).

### IEEE 1800-2023 DPI-C (`crates/svl-dpi`) & VPI / `cocotb 2.1.0` Runner (`crates/svl-vpi`)

- **DPI-C (`crates/svl-dpi`, `publish = false`):** Pure-safe `DpiDispatcher` seam in `svl` core + isolated `ffi.rs` dynamic loader, standard `svdpi.h`, O(1) planar `svLogicVecVal` marshaling, `context` (`svGetScope`/`svSetScope`), C→SV `export "DPI-C"` trampolines, `chandle`, and `svl-dpi` CLI (`6/6` compiled-C tests).
- **VPI & `cocotb 2.1.0` (`crates/svl-vpi`, `publish = false`):** Exports all 20 IEEE 1800-2023 VPI C ABI symbols (`ffi.rs`), `PhaseHook`-coupled VPI callback engine (`cbStartOfSimulation`, `cbReadWriteSynch`, `cbReadOnlySynch`, `cbAfterDelay`, `cbValueChange`, `cbNextSimTime`, `vpiForceFlag`/`vpiReleaseFlag`), and `svl-vpi` CLI runner verified on compiled C VPI plugins and real `cocotb 2.1.0` Python `@cocotb.test()` DUT suites (`counter`, `alu`, `fifo`, failing-assertion; `6/6` tests).

### Phase 3A & `apps/svl-ai` Capabilities (`v0.3.0`, M1–M6)

- **M1 — `svl::ir` `Loc` Spans & Runtime Attribution (`src/ir.rs`, `src/frontend.rs`, `src/value.rs`, `src/backend.rs`, `src/scheduler.rs`, `src/trace.rs`):**
  - Added `SimDesign::files: Vec<String>`, `SourceLoc { file, line, column, expansion }`, `StmtId`, `BranchKind::{If, Case, Ternary}`, and `StmtMeta` in `src/ir.rs` (zero `svlang` dep).
  - Lowered `svlang::Locator` source spans and evaluated/taken branch predicate metadata across scopes, signals, arrays, subroutines, processes, `Stmt::{If, Case, Assign}`, and `SimExpr::Cond` in `src/frontend.rs`.
  - Propagated deterministic write and branch attribution (`StagedLoc`, `StagedBranch`, `BranchDecision`, `WriteAttribution`, `TraceSink::wants_attribution`, `TraceSink::on_write_attribution`) across `CpuScalar` and `CpuParallel` (`PartitionWriteLog`) with bit-exact parity.
- **M2 — `crates/svl-wavedb` Crate & 5 Deterministic Evidence Seams (`crates/svl-wavedb/*`):**
  - Standalone workspace crate (`version = "0.3.0"`, `unsafe_code = "forbid"`, `missing_docs = "warn"`, `clippy::pedantic -D warnings`, zero `svl`/`svlang`/HTTP/LLM-SDK dependencies).
  - Features: `default = []` (pure `std`), `fst = ["dep:fst-reader"]`, `serde = ["dep:serde_json"]`.
  - Implemented planar 4-state `WaveValue` matching `StateBuffer`, pure-Rust IEEE 1364/1800 VCD reader (`WaveDb::from_vcd_str`, `WaveDb::from_vcd_file`), hardened feature-gated FST reader (`WaveDb::from_fst_file`, `WaveDb::from_fst_reader` with cumulative allocation caps and CRC/varint bounds checks), and 4-stage AST compaction + fixed-point `token_estimate` solver (`schema: "svl.evidence/1"`, bounded ~500–2,000 tokens, default `1800`).
  - Implemented all 5 `svl.evidence/1` seams (`crates/svl-wavedb/src/seams.rs`):
    1. `inspect_state(scope_or_glob, time, max_signals)` — historical/live 4-state `WaveDb`/`StateBuffer` read with explicit `has_x`/`has_z`/`xz_bit_count`/`xz_bits`/`forced` flags.
    2. `active_driver_cone(signal, time, max_depth, what_if)` — dynamic backward causality chain with `file:line` spans, `PacketBranchOutcome` predicates, static fallback, and optional `WhatIfSummary` attachment.
    3. `find_x_origin(signal, time)` — backward walk over planar `xz_words != 0` to the exact first cycle, delta, process, `XInjectionKind`, and `file:line` statement injecting `X`.
    4. `query_wave_window(signals, t_start, t_end, options)` — transition counts, stuck-at & multi-signal condition stalls (`StallCondSpec`), auto/explicit FSM dwell timelines (`FsmSpec`), and valid/ready protocol bursts (`BurstSpec`).
    5. `diff_traces(ref_trace, dut_trace, mapping)` — exact first-divergence timestamp `T_div`, diverging signals, SV→SC 2-state X-guard violations (`is_two_state_ref`), local causal cone at `T_div`, and timescale/0-posedge diagnostic warnings.
- **M3 — `svl` CLI, MCP, `UiBridge` & Workspace Integration (`src/query.rs`, `src/session.rs`, `src/ui.rs`, `src/mcp.rs`, `src/main.rs`, `src/lib.rs`, `scripts/gate.sh`):**
  - Added `SharedWaveDbSink`, `build_wavedb`, `build_wavedb_with_event_counts`, `build_live_wavedb`, `sync_ui_from_evidence`, and `UiBridge::focus_causal_evidence` + `UiCommand::SetWatchedSignals`, plus `Simulator::{wavedb, inspect_state, active_driver_cone, find_x_origin, query_wave_window}` (and `*_with_budget` variants).
  - Exposed CLI subcommands `svl inspect`, `svl cone`, `svl x-origin`, `svl wave-window`, `svl diff-traces` (emitting `svl.evidence/1` JSON via `--json`) and `svl diagnose` (subprocess delegation to `svl-ai`).
  - Extended `svl mcp` (`--features mcp`) from 19 to **24** schema-versioned (`svl.<kind>/1`) JSON-RPC 2.0 tools by adding `inspect_state`, `active_driver_cone`, `find_x_origin`, `query_wave_window`, and `diff_traces`.
- **M4 — `apps/svl-ai` Local Ollama Companion (`apps/svl-ai/*`, `publish = false`):**
  - Pure-`std` HTTP/1.1 client over `std::net::TcpStream` (`src/http.rs`, `src/ollama.rs`) targeting local Ollama (`localhost:11434`, zero external HTTP/LLM-SDK crates; `svl` and `svl-wavedb` retain zero HTTP/LLM dependencies).
  - `ModelRouter` (`src/router.rs`) with `/api/tags` discovery and fallback across `ModelRole::Fast` (`gemma3:12b` -> `gemma3:4b` -> installed) and `ModelRole::Coder` (`qwen2.5-coder:7b` -> `qwen*` -> `gemma3*`).
  - `BoundedPrompt` + `verify_citations` (`src/prompt.rs`) enforcing `<= 2000` tokens per packet and `<= 128` catalog signals (never sending raw VCD/FST or full RTL).
  - Workflows (`src/workflows.rs`, `src/main.rs`): `diagnose` (`svl.ai_diagnose/1`), `nl_query_wavedb` (`svl.ai_query/1`), `populate_ui_from_nl` (`svl.ui_state/1`), `triage_divergence` (`svl.ai_triage/1`), and `cluster_triage_cases` (`ClusterKey` over `(causal_cone_hash, T_div_hash)`), exposed via `svl-ai {diagnose, query, triage, ui-focus}`.
- **M5 & M6 — Opaque-Box E2E Suite (Tiers 1–4) & Tier-5 Adversarial Hardening:**
  - `128` opaque-box `TEST_PLAN` requirement IDs (`130` `#[test]` functions across `wavedb_evidence_e2e`, `v03_evidence_e2e`, `v03_mcp_evidence_e2e`, `svl_ai_e2e`) covering Tiers 1–4 across all features.
  - Tier-5 white-box adversarial hardening resolved sequential same-delta blocking overwrites, NBA loop + trailing override coalescing (`dirty_vars` / `NbaTarget::SignalSlices` replacing `seen_var_attrs`), `SharedWaveDbSink::fallback_floor` multi-timestamp isolation, `MemoryTraceSink::event_attr_counts` + `build_wavedb_with_event_counts` + `later_delta_attrs` event-to-attribution alignment, exact `(time, delta)` attribution matching in `find_x_origin`/`active_driver_cone`, IEEE 1800 `byte` signedness in VCD/FST (`WaveDb::record_sample` normalization), `diff_traces` timescale/0-posedge warnings, and `svl diff-traces --port` empty `REF`/`DUT` validation.

### SystemC 3.0 / TLM-2.0 Adapter & Rung 3 Lockstep Co-Sim (`crates/svl-sc`, `0.3.0`)

- **`svl` Core Co-Sim Seams (`src/value.rs`, `src/scheduler.rs`, `src/session.rs`, `src/main.rs`):**
  - Added `StateBuffer::effective_word` and `StateBuffer::read_effective_words` to blend `(val_words, xz_words)` with active `force_mask`/`force_val`/`force_xz` planes at external boundaries.
  - Extended `PhaseHook` with backward-compatible defaults (`on_initialize_with_state`, `on_delta_end_with_state`, `on_postponed_with_state`, `next_pending_time`), added `Kernel::next_event_time` and `Kernel::commit_external_writes` (recording `WriteAttribution` under `ProcessId(u32::MAX)` / `"<external>"` while **never** setting `under_ai = true`), aligned `step_delta` hook invocation with `step_time`, preserved hooks across `Simulator::what_if`, and routed `NbaTarget::Local` by `(sub, call_id)` with resumable mid-statement `$stop` frames.
  - Added `svl cosim [ARGS...]` subprocess delegation (`find_cosim_bin()` resolving `SVL_COSIM_BIN` -> sibling `svl-sc` -> `PATH`) while keeping `svl` and `crates/svl-wavedb` `#![forbid(unsafe_code)]`, zero-C++, zero-HTTP, zero-LLM-SDK, and `crates.io`-packageable without SystemC.
- **Optional `crates/svl-sc` Discovery, FFI Isolation & Runtime (`build.rs`, `src/{lib,error,ffi,runtime}.rs`, `cpp/svl_sc_runtime.*`):**
  - Workspace member (`0.3.0`, `publish = false`, `links = "svl_sc"`, `unsafe_code = "deny"`). Discovery order: `SVL_SC_NO_SYSTEMC=1|true` -> `$SYSTEMC_HOME` -> `pkg-config --atleast-version=3.0.0 systemc` -> `/usr/local/systemc-3.0.0`, `/opt/homebrew/opt/systemc`, `/usr/local` -> clean safe Rust stub fallback (`systemc_available() == false`, `ScRuntime::new` returns `ScError::Unsupported`).
  - All `unsafe` FFI lives strictly in `crates/svl-sc/src/ffi.rs` (`#![forbid(unsafe_code)]` on every other `.rs` file in `crates/svl-sc`), guarded by process-global `SESSION_OWNER` `Mutex + Condvar` serialization, `!Send + !Sync` `ScRuntime` thread affinity, `ACTIVE_SESSION` `session_id` handle checks, `try/catch` + `sc_report_handler` + `catch_unwind_ffi`, and safe QuickThreads `sc_simcontext` retirement (`ScRuntime::last_teardown_retired()`).
  - Implemented IEEE 1666 ↔ IEEE 1800 phase interleaving (`Evaluate`↔`Active`, `Update`↔`NBA`, `Delta-Notify` loop, `Timed-Notify`/quantum sync↔`Kernel::wheel`, `Postponed` trace commit) via `sc_stage_callback_if` (`SC_POST_UPDATE | SC_PRE_TIMESTEP | SC_PRE_PAUSE`), `sc_pending_activity_at_current_time()`, and `simc->next_time(nt)`.
- **Planar `StateBuffer` Bindings, TLM-2.0 & SV→SC X-Guards (`src/{bindings,tlm,xguard}.rs`, `cpp/svl_sc_{ports,tlm}.*`):**
  - Implemented `SvlScModuleBridge` and `ScPortType::{Bool, ScUint(u32), ScInt(u32), ScBv(u32), ScLv(u32), ScLogic}` with exact planar conversion (`m_ctrl = xz`, `m_data = val ^ xz`) and pre-elaboration `init_sv_to_sc` (`set_initial_no_event`) seeding.
  - Implemented loosely-timed TLM-2.0 `b_transport` + `tlm_quantumkeeper` (`TlmInitiatorBridge`, `TlmTargetBridge`, `TlmTxn`, `QuantumKeeper`, and `QuantumKeeper::schedule_sync` pooled `SyncSlot` `sc_event` scheduling).
  - Enforced automatic SV→SC 2-state X-guards (`XGuardEvent`, `XGuardLog`, `read_and_guard_signal`, `read_sv_signal_for_tlm`) inspecting effective `xz_words != 0` and coercing `X/Z -> 0`.
- **Rung 3 Lockstep Co-Sim, Evidence, `svl-ai`/`UiBridge` & CLI (`src/{cosim,main}.rs`):**
  - `run_lockstep` / `run_lockstep_with_setup` (`LockstepPhaseHook`, `LockstepConfig`, `LockstepResult`) drives SV RTL and a compiled C++17 `SC_MODULE` side-by-side, captures settled `Postponed` SystemC reference outputs into `WaveDb` (aligned `timescale_exponent`), feeds `svl_wavedb::diff_traces` + `merge_x_guard_events` (`schema: "svl.evidence/1"`), and integrates directly with `svl::sync_ui_from_evidence` (`UiBridge`) and `apps/svl-ai::triage_divergence_with_ui` (`schema: "svl.ai_triage/1"`).
  - Added the `svl-sc` CLI binary (also invoked via `svl cosim`) supporting `--sc-module`, `--sc-instance`, `--port`, `--compare`, `--clock`, `--max-time`, `--strict-time-limit`, `--stop-on-divergence`, `--stop-on-x-guard`, `--cone-depth`, `--max-tokens`, `--timescale-ps`, `--quantum-ps`, and `--json`.
  - Scope boundary: SystemC 3.0 + TLM-2.0 only; `uvm-systemc`, `crave`, `fc4sc`, and `systemc-lp` are deferred to future milestones / Rung 4.
- **E2E Tiers 1–4 & Tier 5 Adversarial Hardening (`crates/svl-sc/tests/`, `src/scheduler.rs`, `crates/svl-wavedb/src/seams.rs`):**
  - Added `164` active / `68` stub Tiers 1–4 E2E tests across 7 suites (`e2e_discovery_and_abi`, `e2e_kernel_phase_interleaving`, `e2e_lockstep_evidence_ai_cli`, `e2e_planar_ports_and_xguard`, `e2e_real_world_arb_dma_cdc_crypto`, `e2e_real_world_axi_fifo_alu`, `e2e_tlm2_quantumkeeper`) plus `11` active / `1` stub Tier 5 adversarial hardening tests (`e2e_tier5_adversarial`) alongside `51` active / `16` stub lib+unit tests (`226` active / `85` stub total across 18 `svl-sc` test binaries).
  - Hardened `Kernel::step_delta` `MAX_DELTA_CYCLES` & `stopped_mid_delta` parity (exposed by `t2_f04_05`), `merge_x_guard_events` `T_div` scoping & `strip_sc_instance_prefix` qualification, `WaveDb::extract_clock_posedges` settled last-delta sampling ignoring 0-delay clock glitches, `SvlStageCallback` per-timestamp delta limit during `advance_to`, and `fatal_faulted` fast-fail on `SC_FATAL`.

### Verification Summary

- **`./scripts/gate.sh` (all 6 stages green):**
  - `[1/6]` `cargo fmt --all -- --check`: **PASS**
  - `[2/6]` `cargo clippy --all-targets -- -D warnings` (`svl` x5 features, `svl-wavedb` x4 features, `svl-ai` x3 features, `svl-sc` active default & `--all-features`, `SVL_SC_NO_SYSTEMC=1` check & clippy, `--workspace --all-targets --all-features`): **PASS** (`0` warnings)
  - `[3/6]` `RUSTDOCFLAGS="-D warnings" cargo doc --workspace --no-deps --all-features`: **PASS** (`0` warnings)
  - `[4/6]` Strict module DAG & purity boundaries (zero non-`frontend` `svlang`, zero `crate::` in `error`/`value`/`ui`, `ir` depends only on `value`, `query` free of `svlang`/`frontend`/`session`/`mcp`, `svl-wavedb` free of `svl`/`svlang`, zero HTTP/LLM/`svl-sc`/`unsafe` in `svl` & `svl-wavedb`, and `unsafe` confined strictly to `crates/svl-sc/src/ffi.rs`): **PASS**
  - `[5/6]` `cargo test` workspace feature matrix (**0 failures**):
    - `svl` (`default`): `60` lib + `6` `e2e` + `4` `v02_agent_mcp` + `106` `v02_language` + `15` `v03_attribution` + `14` `v03_cosim_seams` + `49` `v03_evidence_e2e` + `5` `v03_integration` + `1` doctest = **`260 passed; 0 failed`**
    - `svl --features parallel`: `60` lib + `7` `e2e` + `4` `v02_agent_mcp` + `111` `v02_language` + `16` `v03_attribution` + `14` `v03_cosim_seams` + `52` `v03_evidence_e2e` + `6` `v03_integration` + `1` doctest = **`271 passed; 0 failed`**
    - `svl --features mcp`: `60` lib + `6` `e2e` + `5` `v02_agent_mcp` + `106` `v02_language` + `15` `v03_attribution` + `14` `v03_cosim_seams` + `49` `v03_evidence_e2e` + `7` `v03_integration` + `7` `v03_mcp_evidence_e2e` + `1` doctest = **`270 passed; 0 failed`**
    - `svl --features fst`: `70` lib + `6` `e2e` + `4` `v02_agent_mcp` + `117` `v02_language` + `16` `v03_attribution` + `15` `v03_cosim_seams` + `50` `v03_evidence_e2e` + `5` `v03_integration` + `1` doctest = **`284 passed; 0 failed`**
    - `svl --all-features`: `70` lib + `7` `e2e` + `5` `v02_agent_mcp` + `124` `v02_language` + `17` `v03_attribution` + `15` `v03_cosim_seams` + `54` `v03_evidence_e2e` + `8` `v03_integration` + `7` `v03_mcp_evidence_e2e` + `1` doctest = **`308 passed; 0 failed`**
    - `svl-wavedb` (`default`): `11` lib + `15` `vcd_and_live` + `57` `wavedb_evidence_e2e` = **`83 passed; 0 failed`**
    - `svl-wavedb --features fst`: `13` lib + `11` `fst_seams` + `15` `vcd_and_live` + `60` `wavedb_evidence_e2e` = **`99 passed; 0 failed`**
    - `svl-wavedb --features serde`: `11` lib + `2` `serde_parity` + `15` `vcd_and_live` + `58` `wavedb_evidence_e2e` = **`86 passed; 0 failed`**
    - `svl-wavedb --all-features`: `13` lib + `11` `fst_seams` + `2` `serde_parity` + `15` `vcd_and_live` + `61` `wavedb_evidence_e2e` = **`102 passed; 0 failed`**
    - `svl-ai` (`default`, `--features fst`, `--all-features`): `8` lib + `9` `mock_ollama` + `15` `svl_ai_e2e` = **`32 passed; 0 failed; 2 ignored`** (deterministic mock Ollama)
    - `svl-sc` (`default`, `--all-features`; verified identically on SystemC 3.0.3 via `$SYSTEMC_HOME` and SystemC 3.0.1 via `SYSTEMC_HOME=/usr/local/systemc-3.0.0` across 18 test binaries): **`226 passed; 0 failed`** = `51` lib+unit (`2` lib + `3` `unit_cosim_ai_ui_cli` + `11` `unit_cosim_divergence_xguard` + `8` `unit_cosim_equivalence` + `2` `unit_cosim_tlm_threads` + `12` `unit_ports_tlm` + `3` `unit_ports_tlm_threads` + `6` `unit_runtime` + `4` `unit_runtime_multi`) + `164` Tiers 1–4 E2E (`42` `e2e_discovery_and_abi` + `23` `e2e_kernel_phase_interleaving` + `55` `e2e_lockstep_evidence_ai_cli` + `25` `e2e_planar_ports_and_xguard` + `4` `e2e_real_world_arb_dma_cdc_crypto` + `3` `e2e_real_world_axi_fifo_alu` + `12` `e2e_tlm2_quantumkeeper`) + `11` Tier 5 adversarial (`e2e_tier5_adversarial`)
    - `SVL_SC_NO_SYSTEMC=1 cargo test -p svl -p svl-wavedb -p svl-sc` (stub mode): **`431 passed; 0 failed`** in `gate.sh` (`svl` **`260 passed`** [`259` + `1` doctest], `svl-wavedb` **`86 passed`**, `svl-sc` **`85 passed`** across 18 test binaries: `16` lib+unit [`2` lib + `2` `unit_cosim_ai_ui_cli` + `1` `unit_cosim_divergence_xguard` + `1` `unit_cosim_equivalence` + `1` `unit_cosim_tlm_threads` + `4` `unit_ports_tlm` + `1` `unit_ports_tlm_threads` + `3` `unit_runtime` + `1` `unit_runtime_multi`] + `68` Tiers 1–4 E2E [`28` `e2e_discovery_and_abi` + `11` `e2e_kernel_phase_interleaving` + `23` `e2e_lockstep_evidence_ai_cli` + `3` `e2e_planar_ports_and_xguard` + `1` `e2e_real_world_arb_dma_cdc_crypto` + `1` `e2e_real_world_axi_fifo_alu` + `1` `e2e_tlm2_quantumkeeper`] + `1` Tier 5 adversarial [`e2e_tier5_adversarial`]); `--all-targets`: **`430 passed; 0 failed`** (`svl` `259`, `svl-wavedb` `86`, `svl-sc` `85`).
    - `--workspace --all-features`: **`668 passed; 0 failed; 2 ignored`** (`svl` `308`, `svl-wavedb` `102`, `svl-ai` `32` + `2` ignored, `svl-sc` `226`).
  - `[6/6]` `cargo package --list --allow-dirty` (`svl` and `svl-wavedb`): **PASS**
- **`python3 scripts/eval_harness.py` (vs. local `insim` oracle):** `19/19` passed, `19/19` `CpuScalar == CpuParallel` determinism, `19/19` `oracle_matched` (`259` deltas, `124,579.12 deltas/sec`), `0` warnings.
- **Live Ollama verification (`v0.3.0`, `http://localhost:11434`, `SVL_AI_LIVE_OLLAMA=1`):** Both `#[ignore]` integration tests (`tests/live_ollama.rs` and `tests/svl_ai_e2e.rs::t4_app_06_live_ollama_smoke_if_enabled`) passed (`2/2`) against installed local models (`gemma3:4b`, `gemma3:12b`, `qwen2.5vl:7b`).

### Prior Foundations (`v0.1.0` – `v0.2.0`)
- **Phase 2A (`v0.2.0-phase2a`):** Clean-room kernel on `svlang`, `StateBuffer` `force`/`deposit`/`release` planes, `KernelSnapshot`, `PhaseHook`, `TraceIndex`, `why_changed`/`why_x`, zero-side-effect `what_if`, `ActionJournal`, `UiBridge` / `HeadlessUiBridge` (`src/ui.rs`), initial 19-tool `svl mcp`, semantic CLI exit codes `0..5`, and `scripts/eval_harness.py`.
- **Phase 2B (`v0.2.0`):** Multi-module `inout` & `wire`/`tri`/`tri0`/`tri1` + `bufif*`/`notif*` + `pullup`/`pulldown`, combinational `function` & procedural `task` calls (`automatic` vs. `static`, hierarchical `CallExpr`), packed `struct` members/`'{...}`, fixed unpacked arrays + `$readmemh`/`$readmemb`, and optional `--features fst` (`fst-writer`) sink with `t=0` section-0 frame patching.

## Next Milestones

- `v0.3.x` / `v0.4.0`:
  - **Rung 4 IEEE 1666 ecosystem (deferred from `crates/svl-sc` Rung 3):** `uvm-systemc`, `crave`, `fc4sc`, and `systemc-lp` bridges enabling Swap-the-DUT / Swap-the-TB parity and unified **FC4SC + SV covergroups + SVA + RTL code coverage**.
  - **Dynamic SV/HVL foundation:** `class`, queues/dynamic/assoc arrays, `fork..join`, events/semaphores/mailboxes, interfaces, clocking blocks.
  - **Unified verification & coverage engine:** Constrained randomization CSP solver + Annex N `$random`, covergroups/crosses + RTL code coverage DB + normalized **FC4SC** / SV coverage parity export for Rung 4, concurrent SVA via `svlang::SvaBinder` & `$assertcontrol`.
- `v0.5.0`: DPI-C, IEEE 1800 VPI + `cocotb` runner, gate-level UDPs/strengths/`specify`/SDF, IEEE 1801 UPF power-aware sim (closing PA formal boundaries in Rung 3), `gpu-wgpu` / macOS M5 Max `gpu-metal` dataflow offload, and live `apps/svl-studio` GUI (`publish = false`, AG-UI + HITL interrupts + AccessKit/Tauri).
- `v0.6.0+`: Bytecode VM + Cranelift JIT/AOT, 2-state fast path, warm design cache, save/restore checkpoints, and full UVM 1800.2 regression parity.
