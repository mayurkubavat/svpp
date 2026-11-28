---
date: 2026-11-27
milestone: v0.3.0
tags: [svrun, devlog, ieee1666, ieee1800, systemc, tlm2, rung3, cosim, ffi, x-guard, wavedb]
status: completed
---

# 2026-11-27 — Optional `svrun-sc` C++17 SystemC 3.0 / TLM-2.0 Adapter & Rung 3 Lockstep Co-Sim

Back to [[README]]. Architecture spec: [[local-ai-wavedb-architecture]]. Prior devlogs: [[2026-11-26-v0.1-and-phase2a-foundation]], [[2026-11-27-phase2b-v02-language-and-fst]], [[2026-11-27-v03-wavedb-and-local-ai]].

## M1 — `svrun` Core Seams (`src/value.rs`, `src/scheduler.rs`, `src/session.rs`)

1. **Force-Blended Planar Reads (`src/value.rs`):**
   - Added `StateBuffer::effective_word` and `StateBuffer::read_effective_words` to blend `(val_words, xz_words)` with `(force_mask, force_val, force_xz)` cleanly across single- and multi-word signals without perturbing unforced driven storage.
2. **Backward-Compatible Co-Sim `PhaseHook` & External Writebacks (`src/scheduler.rs`, `src/session.rs`):**
   - Extended `PhaseHook` with default no-op methods (`on_initialize_with_state`, `on_delta_end_with_state`, `on_postponed_with_state`, `next_pending_time`), added `Kernel::next_event_time`, and aligned `step_delta` hook invocation with `step_time_inner`.
   - Added `Kernel::commit_external_writes` to commit SystemC `ScToSv` / `InOut` writes with `ProcessId(u32::MAX)` (`"<external>"` in `src/query.rs`) while **never** setting `self.under_ai = true` (preserving non-AI semantics distinct from `force_signal`/`deposit_signal`).
   - Updated `Simulator::what_if` to detach (`take_phase_hook`) and unconditionally restore (`set_phase_hook`) the active hook across counterfactual snapshots.
3. **`NbaTarget::Local` `(sub, call_id)` Routing & Mid-Statement `$stop` (`src/scheduler.rs`):**
   - Routed `NbaTarget::Local { pid, sub, call_id, slot, slice, four_state }` across `static_subroutine_locals` + `Frame::CallReturn` frames for static subroutines and strictly by `active_call_id == call_id` for automatic/top-level locals; added `Frame::CaseMatch` and `Frame::CallEvalArgs` so mid-expression `$stop` resumes cleanly.

## M2 — `crates/svrun-sc` Scaffold, SystemC 3.0 Discovery & Isolated C++17 FFI Runtime

1. **Discovery, Stub Fallback & Purity Boundaries (`crates/svrun-sc/build.rs`, `Cargo.toml`, `scripts/gate.sh`):**
   - `build.rs` probes `SVRUN_SC_NO_SYSTEMC=1|true` -> `$SYSTEMC_HOME` -> `pkg-config --atleast-version=3.0.0 systemc` -> `/usr/local/systemc-3.0.0`, `/opt/homebrew/opt/systemc`, `/usr/local`, falling back cleanly to safe Rust stubs (`cfg(not(svrun_has_systemc))`, `systemc_available() == false`, `ScRuntime::new` returning `ScError::Unsupported`).
   - `svrun` (`src/`) and `crates/svrun-wavedb` stay `#![forbid(unsafe_code)]`, zero-C++, zero-HTTP, zero-LLM-SDK, and `crates.io`-packageable (`"crates/"` in root `exclude`). All `unsafe` in `crates/svrun-sc` is confined strictly to `src/ffi.rs` (`#![forbid(unsafe_code)]` on all sibling modules).
2. **`sc_main` Retention Under macOS `-Wl,-dead_strip` (`crates/svrun-sc/cpp/svrun_sc_runtime.cpp`, `build.rs`):**
   - `libsystemc.dylib` carries an undefined `_sc_main` reference, whereas `cc::Build` archives C++ `.o`s into `libsvrun_sc_runtime.a`. `ld64` drops unreferenced archive members under `-Wl,-dead_strip`. Placing `extern "C" __attribute__((used)) int sc_main(int, char**) { return 0; }` in `svrun_sc_runtime.cpp` **plus** emitting `cargo:rustc-link-arg=-Wl,-u,_sc_main` on macOS keeps `_sc_main` linked even in empty test harnesses.
3. **`sc_stage_callback_if` Replacing `SC_ENABLE_SIMULATION_PHASE_CALLBACKS` (`cpp/svrun_sc_runtime.cpp`):**
   - SystemC 3.0 compiles `sc_stage_callback_if` unconditionally (without `SC_ENABLE_SIMULATION_PHASE_CALLBACKS`). `SvrunStageCallback` registers `SC_POST_UPDATE | SC_PRE_TIMESTEP | SC_PRE_PAUSE`, enabling `pause_on_update = true` only inside `svrun_sc_runtime_step_delta` and `false` inside `svrun_sc_runtime_advance_to` so `SC_RUN_TO_TIME` does not pause prematurely at entry `SC_POST_UPDATE` (`W571`).
4. **Pending Activity & `next_time` Pitfalls (`cpp/svrun_sc_runtime.cpp`):**
   - In SystemC 3.0, `sc_pending_activity_at_future_time()` discards the timestamp returned by `simc_p->next_time()`, and `sc_time_to_pending_activity()` returns `SC_ZERO_TIME` whenever current-time activity is pending (masking future timed events during delta loops). `svrun_sc_runtime_next_pending_ps` therefore queries `rt->simc->next_time(nt)` directly, while `step_delta` and `has_pending_current` check `sc_pending_activity_at_current_time(rt->simc)` to short-circuit empty delta slots without triggering `W571`.
5. **QuickThreads `sc_cor_qt::~sc_cor_qt()` Context Retirement (`cpp/svrun_sc_runtime.cpp`, `src/runtime.rs`):**
   - Deleting an `sc_simcontext` that still owns suspended `SC_THREAD`/`SC_CTHREAD` QuickThreads coroutines causes `SIGSEGV` in `sc_cor_qt::~sc_cor_qt()`. `svrun_sc_runtime_destroy` checks `rt->force_retire || has_live_threads(rt->simc)` **before** cleanup (before `~sc_module()` detaches child processes) plus `has_non_process_top_objects(rt->simc)`, retiring the context without `delete` and reporting `ScRuntime::last_teardown_retired()`. Concurrent sessions across threads serialize cleanly via `SESSION_OWNER` (`Mutex + Condvar`), while same-thread reentrancy returns `ScError::SessionActive`.

## M3 — Planar Port Bindings, Loosely-Timed TLM-2.0 & SV→SC 2-State X-Guards

1. **Planar Encoding Inversion & Pre-Elaboration Seeding (`src/bindings.rs`, `cpp/svrun_sc_ports.hpp`):**
   - `svrun` encodes 4-state logic as `0=(0,0), 1=(1,0), X=(0,1), Z=(1,1)` in `(val, xz)`, whereas SystemC `sc_lv`/`sc_logic` uses `Log_0=0, Log_1=1, Log_Z=2, Log_X=3` (`m_data=1, m_ctrl=1` for `X`; `m_data=0, m_ctrl=1` for `Z`). Both C++ and Rust apply `m_ctrl = xz`, `m_data = val ^ xz` with top-word masking across `Bool`, `ScUint(W)`, `ScInt(W)`, `ScBv(W)`, `ScLv(W)`, and `ScLogic`.
   - `SvrunSignal::set_initial_no_event` / `SvrunDynSignal::set_initial_no_event` (invoked by `init_sv_to_sc` prior to `ScRuntime::elaborate()`) seed `m_cur_val = m_new_val = v` without `request_update()`, avoiding spurious `t=0` `posedge` triggers and pre-`initial` X-guard false positives.
2. **Automatic SV→SC 2-State X-Guards (`src/xguard.rs`):**
   - On every SV→SC crossing to `Bool`, `ScUint`, `ScInt`, `ScBv`, or TLM-2.0 readback (`read_and_guard_signal`, `read_sv_signal_for_tlm`), `inspect_planar_words` checks effective `xz_words != 0`, logs a deterministic `XGuardEvent`, and coerces `X/Z -> 0` (`val & !xz`) before crossing FFI.
3. **TLM-2.0 `b_transport` & `tlm_quantumkeeper` Lockstep (`src/tlm.rs`, `src/ffi.rs`, `cpp/svrun_sc_tlm.*`):**
   - `TlmInitiatorBridge` supports immediate and `SC_THREAD`-backed `b_transport` + `qk_sync_threaded()`; `TlmTargetBridge` invokes Rust target closures guarded by `catch_unwind_ffi` (preventing panics from unwinding across `extern "C"`).
   - `QuantumKeeper::schedule_sync` delegates to `SvrunQuantumKeeperMod::schedule_target`, which allocates/coalesces pooled `SyncSlot` `sc_event`s (reclaiming expired slots and guarding `u64` overflow with `SVRUN_SC_ERR_INVALID_TIME`) so `ScRuntime::next_pending_ps()` surfaces deferred quantum sync timestamps to `svrun::Kernel`'s wheel.

## M4 — Rung 3 Lockstep Co-Sim, `WaveDb`/`diff_traces` Evidence, `svrun-ai`/`UiBridge` & CLI

- **Lockstep Loop & Timescale Alignment (`crates/svrun-sc/src/cosim.rs`):**
  - `run_lockstep` / `run_lockstep_with_setup` (`LockstepPhaseHook`) enables `record_trace_index` and `record_attribution`, computes `next_pending_ticks` via `ps.div_ceil(ps_per_tick)`, samples settled `Postponed` SystemC ports into `ref_wavedb`, aligns `ref_wavedb.set_timescale_exponent(dut_wavedb.timescale_exponent())`, runs `svrun_wavedb::diff_traces`, and merges runtime `XGuardEvent`s (`merge_x_guard_events`) into `svrun.evidence/1`.
- **AI Triage, `UiBridge` & CLI (`apps/svrun-ai`, `crates/svrun-sc/src/main.rs`, `src/main.rs`):**
  - `LockstepResult::evidence` feeds `svrun::sync_ui_from_evidence` (`UiBridge`) and `svrun_ai::triage_divergence_with_ui` (`svrun.ai_triage/1`).
  - `svrun-sc` CLI (also delegated from `svrun cosim [ARGS...]` via `SVRUN_COSIM_BIN` -> sibling `svrun-sc` -> `PATH`) exposes `--sc-module`, `--port`, `--compare`, `--clock`, `--max-time`, `--strict-time-limit`, `--stop-on-divergence`, `--stop-on-x-guard`, `--timescale-ps`, `--quantum-ps`, and `--json`.
- **Deferred Scope:** `uvm-systemc`, `crave`, `fc4sc`, and `systemc-lp` remain deferred to future milestones / Rung 4.

## Final Milestone — E2E Tiers 1–4 & Tier 5 Adversarial Hardening

1. **E2E Tiers 1–4 & `Kernel::step_delta` `MAX_DELTA_CYCLES` / `stopped_mid_delta` (`src/scheduler.rs`, `crates/svrun-sc/tests/e2e_*.rs`):**
   - Added `164` active / `68` stub E2E tests across 7 binaries (`e2e_discovery_and_abi`, `e2e_kernel_phase_interleaving`, `e2e_lockstep_evidence_ai_cli`, `e2e_planar_ports_and_xguard`, `e2e_real_world_arb_dma_cdc_crypto`, `e2e_real_world_axi_fifo_alu`, `e2e_tlm2_quantumkeeper`).
   - E2E `t2_f04_05_step_delta_and_step_time_abort_on_nba_loop` exposed that `Kernel::step_delta` previously failed to enforce `MAX_DELTA_CYCLES` (`100_000`) and diverged from `step_time` on mid-delta `$stop` resumption; added `stopped_mid_delta` tracking (saved/restored across `KernelSnapshot`) and aligned `MAX_DELTA_CYCLES` + `on_delta_end_with_state` hook parity between `step_delta` and `step_time`.
2. **Tier 5 White-Box Adversarial Hardening (`crates/svrun-sc/tests/e2e_tier5_adversarial.rs`, `11` active / `1` stub):**
   - **`merge_x_guard_events` `T_div` scoping & `strip_sc_instance_prefix` qualification (`crates/svrun-sc/src/cosim.rs`):** Deduplicated `XGuardViolation` emission when `SvToSc` inputs also appear in `comparisons`; reconciled `diff.divergences` when an earlier `SvToSc` `XGuardEvent` lowers `t_div` (clearing stale post-`t_div` entries and refreshing `local_causal_cone`/`x_origin_summary` strictly at `v.time == t_div` for `UiBridge` & `compute_t_div_hash`); ignored post-`t_div` `XGuardEvent`s in `DiffTraces` while keeping `LockstepResult::x_guard_events` complete; and replaced `!sc_port.starts_with(inst_name)` with segment-aware `strip_sc_instance_prefix(&ev.sc_port, inst_name) == ev.sc_port && !ev.sc_port.contains('.')` (preventing bare prefix collisions such as `sc_instance_name = "o"` with `sc_port = "op"`).
   - **`WaveDb::extract_clock_posedges` settled last-delta sampling (`crates/svrun-wavedb/src/seams.rs`):** Samples the settled (last-delta) clock bit at each timestamp rather than transient intra-delta spikes, ignoring 0-delay clock glitches (`0 -> 1 -> 0` settling back to `0` at `Postponed`) so `diff_traces` and `LockstepPhaseHook` agree.
   - **`SvrunStageCallback` per-timestamp delta limit during `advance_to` (`crates/svrun-sc/cpp/svrun_sc_runtime.cpp`):** Enforces `max_sc_deltas` per timestamp (`reset_delta_guard` across `SC_POST_UPDATE` during `SC_RUN_TO_TIME`) so timed SystemC delta loops at `t > 0` fail cleanly with `ScError::DeltaLimitExceeded`.
   - **`fatal_faulted` fast-fail on `SC_FATAL` (`crates/svrun-sc/cpp/svrun_sc_runtime.{hpp,cpp}`):** Latches `rt->fatal_faulted = true` on `SC_FATAL` reports and exceptions so `is_stopped()` returns `true` and subsequent `elaborate()`, `step_delta()`, `advance_to()`, and `b_transport()` calls fail fast with `ScError::Stopped`.

## Verification Results

| Check | Scope / Mode | Result | Exact Breakdown |
|---|---|---|---|
| `cargo test --workspace --all-features` | All 4 workspace crates (SystemC 3.0.3) | **PASS** (`668 passed; 0 failed; 2 ignored`) | `svrun` `308` (incl. `1` doctest), `svrun-wavedb` `102`, `svrun-ai` `32` (`2` ignored live-Ollama), `svrun-sc` `226` |
| `cargo test -p svrun-sc --all-targets` | Active SystemC 3.0.3 (`$SYSTEMC_HOME`) | **PASS** (`226 passed; 0 failed`) | `18` binaries: `51` lib+unit + `164` Tiers 1–4 E2E + `11` Tier 5 adversarial |
| `SYSTEMC_HOME=/usr/local/systemc-3.0.0 cargo test -p svrun-sc --all-targets` | Active SystemC 3.0.1 | **PASS** (`226 passed; 0 failed`) | Identical per-binary counts (`51` lib+unit + `164` Tiers 1–4 E2E + `11` Tier 5 adversarial) |
| `SVRUN_SC_NO_SYSTEMC=1 cargo test -p svrun -p svrun-wavedb -p svrun-sc --all-targets` | Stub mode (`--all-targets`) | **PASS** (`430 passed; 0 failed`) | `svrun` `259`, `svrun-wavedb` `86`, `svrun-sc` `85` (`16` lib+unit + `68` Tiers 1–4 E2E + `1` Tier 5 across `18` binaries) |
| `cargo build --release --all-features && python3 scripts/eval_harness.py` | Determinism & `insim` parity | **PASS** (`19/19`) | `19/19` `CpuScalar == CpuParallel`, `19/19` `oracle_matched`, `259` deltas, `124,579.12 deltas/sec`, `0` warnings |
| `./scripts/gate.sh` (`[1/6]`–`[6/6]`) | `fmt`, `clippy` (17 targets), `rustdoc`, DAG/purity, full test matrix, `cargo package --list` | **PASS** (`6/6` stages, `0` warnings) | Stub stage `[5/6]` (`cargo test -p svrun -p svrun-wavedb -p svrun-sc`): `431 passed` (`svrun` `260` incl. `1` doctest, `svrun-wavedb` `86`, `svrun-sc` `85`) |

- **Per-crate feature matrix in `./scripts/gate.sh` `[5/6]`:**
  - `svrun`: `260` (`default`), `271` (`--features parallel`), `270` (`--features mcp`), `284` (`--features fst`), `308` (`--all-features`).
  - `svrun-wavedb`: `83` (`default`), `99` (`--features fst`), `86` (`--features serde`), `102` (`--all-features`).
  - `svrun-ai`: `32 passed; 0 failed; 2 ignored` (`default`, `--features fst`, `--all-features`).
  - `svrun-sc`: `226` active (`default`, `--all-features`, SystemC 3.0.3 & 3.0.1); `85` stub (`SVRUN_SC_NO_SYSTEMC=1`).
