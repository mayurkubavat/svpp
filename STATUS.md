# STATUS — svrun

> Private GitHub repository (`https://github.com/mayurkubavat/svrun`; local clone `~/Silicon/git/svrun`, symlinked at `~/Silicon/active/svrun`). Update before ending a session.

## Architectural Scope & Strategy

- **Standards-only verification surface (no bespoke Rust TB/UVM DSL):** `svrun` targets standard **IEEE 1800-2023 (SystemVerilog / UVM)** and **IEEE 1666 (SystemC 3.0 / UVM-SystemC / TLM-2.0 / CRAVE / FC4SC)** inside one unified, deterministic Rust simulation kernel, integrated with `svlang`, `svcc`, and `InFormal`.
- **4-Rung SystemC ↔ RTL ↔ SV/UVM Proof Bar** (see `docs/architecture.md` for full contract and seams):
  1. **Rung 1 (Static Contract):** `svlang` + `svcc` verify pin/width/signedness/2-state-vs-4-state/clock/reset parity between SV RTL and SystemC `SC_MODULE`/TLM headers.
  2. **Rung 2 (Formal Equivalence):** `svcc` (`rtl-prove`/`prove-sec`) + `InFormal` (`check_sec`) prove functional/C2RTL equivalence and emit explicit `NOT COVERED` boundaries (multi-clock, async reset, delta-cycle races, 4-state X/Z, UPF).
  3. **Rung 3 (Lockstep Dual-DUT Co-Sim in `svrun`):** Run the SystemC model and SV RTL side by side inside `svrun`'s unified scheduler under the *same* testbench (SV-UVM or UVM-SystemC/CRAVE/FC4SC) to close every formal `NOT COVERED` boundary.
  4. **Rung 4 (Cross-Language TB & Coverage Parity):** Support Swap-the-DUT (UVM-SystemC/CRAVE/FC4SC TB on SC model vs. SV RTL) and Swap-the-TB (SV-UVM vs. UVM-SystemC/CRAVE/FC4SC on the same RTL), unifying **FC4SC + SV covergroups + SVA + RTL code coverage** and comparing CRAVE vs. SV CRV closure.

## Current Milestone

Phase 2B (`v0.2.0` completion — Language Completeness & Optional FST Sink) is **complete** on `main` (`Cargo.toml` bumped to `0.2.0`, `rust-version = "1.85"`, `svlang = "0.6.2"` from `crates.io`; `crates.io` publish intentionally deferred):

### Phase 2A Foundation (Agent-Native Runtime, MCP Server & Self-Eval Harness)
- Agent & engineering governance files: `AGENTS.md` + `CLAUDE.md` (excluded from `crates.io`).
- `StateBuffer` (`src/value.rs`): orthogonal `force`/`deposit`/`release` flat `u32` planes, `has_unknown(sig)`, `read_driven(sig)`, `blend_forced(sig, driven)`, and `Logic4::parse_sv_literal`.
- `Kernel` (`src/scheduler.rs`): restorable `KernelSnapshot` (including `trace_enabled`, `net_drivers`, `array` state, `static_subroutine_locals`, and `CallReturn` frames), `PhaseHook` watchpoint / IEEE 1666 interleaving seam, and IEEE 1800 §21.2.1.3 `%0h`/`%0b` minimum-width formatting.
- Agentic query & counterfactual engine (`src/query.rs`, zero `svlang` dep): `TraceIndex` (`query_window`, `find_edge`, `find_first_x`), `why_changed`/`why_x` causal driver cone backtracer, zero-side-effect `what_if` with `"under_ai": true` D17 tainting, replayable `ActionJournal`, and `SimStats`.
- Optional MCP server (`src/mcp.rs`, `--features mcp`, `svrun mcp`): stdio JSON-RPC 2.0 server with 19 schema-versioned (`svrun.<kind>/1`) tools including Code-Mode `sim_script` and 4 Chrome-DevTools-style AI-controlled UI tools (`ui_snapshot`, `ui_control`, `ui_propose_decision`, `ui_resolve_decision`) backed by the zero-GUI-dep `UiBridge` / `HeadlessUiBridge` protocol (`src/ui.rs`).
- Agent-first CLI (`src/main.rs`): `--json`, `--stats-json`, `--strict-time-limit`, semantic exit codes (`0`..`5`), and fuzzy `did_you_mean` hints on `SimError::UnknownSignal`.
- AlphaEvolve-style differential & perf harness (`scripts/eval_harness.py`): scores conformance parity vs. local `insim`, `scalar` == `parallel` determinism, and throughput (`deltas_per_sec`).

### Phase 2B Capabilities (`v0.2.0`)
- **R1 Multi-module `inout` & tri-state net resolution (`src/value.rs`, `src/ir.rs`, `src/partition.rs`, `src/frontend.rs`, `src/backend.rs`, `src/scheduler.rs`):**
  - `NetKind::{Wire, Tri, Tri0, Tri1}` with word-parallel `Logic4::resolve_tri` and heterogeneous `Logic4::resolve_tri_per_bit` (`SimDesign::per_bit_net_kind`), `Kernel::net_drivers` glitch-free per-level resolution, and `pullup`/`pulldown` weak-pull lowering.
  - `bufif0`/`bufif1`/`notif0`/`notif1` tri-state gates (`SimExpr::TriBuf`, IEEE §28.6 4-state truth tables including scalar and matched-width vector enables) plus logic gate primitives (`buf`/`not`/`and`/`nand`/`or`/`nor`/`xor`/`xnor`).
  - Multi-pass Union-Find `inout` port aliasing (`.name`, `.*`, positional/named) and `NetAlias` collapsing, CST `decl_node` `NetKind` recovery, and partial-slice / `Concat` bit-remapping without combinational feedback latches.
- **R2 Combinational `function` & procedural `task` calls (`src/ir.rs`, `src/frontend.rs`, `src/backend.rs`, `src/scheduler.rs`):**
  - Unified `eval_expr_core` supporting `SimExpr::Call` (`Dataflow` and `Behavioral`) and `ProcRuntime` `Frame::CallReturn` stacks for `Stmt::Call` / `Stmt::Return` across `#delay` and `@(event)` suspensions.
  - `automatic` vs. `static` lifetimes (including explicit `static` locals inside `automatic` subroutines and `!decl.is_automatic` static-fn retention in `always_comb`/`assign`), `output`/`inout`/`ref` writebacks, hierarchical `CallExpr` pre-binding (`m0.s0.fn()`), and `MAX_CALL_DEPTH = 64` guard.
- **R3 Packed `struct` member reads/writes (`src/frontend.rs`, `src/ir.rs`, `src/backend.rs`, `src/scheduler.rs`):**
  - `s.field`, nested structs (`o.inner.s4`), field bit/part-selects (`s.mid[3:0]`), field signedness preservation (`SimExpr::CastSign`), `AssignPattern` (`'{...}` positional/named/`default:`), `LhsTarget::LocalSlice`, and composed `SignalSlice`/`ArrayElem` canonical RMW merging.
- **R4 Fixed-size unpacked arrays & `$readmemh`/`$readmemb` (`src/value.rs`, `src/ir.rs`, `src/partition.rs`, `src/frontend.rs`, `src/backend.rs`, `src/scheduler.rs`, `src/session.rs`):**
  - Contiguous flat planar `StateBuffer` array arenas (`array_val_words`, `array_xz_words`), `#[repr(align(128))] PartitionWriteLog::array_writes` (`StagedArrayWrite`), 1D/2D ascending/descending/negative-bound indexing, packed-struct array elements, IEEE §7.4.6 OOB/X/Z handling (`'x` for 4-state, `'0` for 2-state, ignored OOB writes), `array_fanout` wakeups, and `Simulator::read_array_elem` / `read_array_elem_by_path` (`DebugSession`).
  - `$readmemh`/`$readmemb` (`Stmt::ReadMem`): 2/3/4 arguments (`start <= finish` and `start > finish`), `@hex_addr`, `_`, `//` and `/* ... */` comments, `x`/`z`/`?`, and 2D row-major loading.
- **R5 Optional FST waveform sink (`Cargo.toml`, `src/trace.rs`, `src/session.rs`, `src/main.rs`, `src/mcp.rs`, `scripts/gate.sh`):**
  - Feature-gated behind `--features fst` using `fst-writer = "0.3.2"` (which requires `rust-version = "1.85"` MSRV and `fst-reader = "0.17.1"` dev-dep), exposed via `SimOptions::fst_path` / `SimOptions::with_fst`, CLI `--fst <path>`, and MCP `session_open.fst_path` (returning clean `SimError::InvalidOption` / `exit_code::USAGE = 2` when `--features fst` is disabled).
  - Implements `t=0` section-0 frame patching (`OffsetWriter<W>` + `patch_fst_t0_frame`) so `end_time == 0` runs preserve initial/delta values alongside single-finalization `TimeLimit` semantics, `initial_pos != 0` panic guard, and IEEE 1364-2005 §18.2.1 Table 18-1 `Logic4::to_vcd_bits` compaction.

### Phase 2B Verification Summary (`v0.2.0`)
- **`./scripts/gate.sh` (all 6 stages green):**
  - `[1/6]` `cargo fmt --all -- --check`: PASS
  - `[2/6]` `cargo clippy --all-targets -- -D warnings` (`default`, `parallel`, `mcp`, `fst`, `--all-features`): PASS (`0` warnings)
  - `[3/6]` `RUSTDOCFLAGS="-D warnings" cargo doc --no-deps --all-features`: PASS (`0` warnings)
  - `[4/6]` Strict module DAG boundary checks: PASS
  - `[5/6]` `cargo test` feature matrix:
    - `default`: `47` lib + `0` bin + `6` `e2e` + `4` `v02_agent_mcp` + `106` `v02_language` + `1` doctest = **`164 passed; 0 failed`**
    - `--features mcp`: `47` lib + `0` bin + `6` `e2e` + `5` `v02_agent_mcp` + `106` `v02_language` + `1` doctest = **`165 passed; 0 failed`**
    - `--features fst`: `56` lib + `0` bin + `6` `e2e` + `4` `v02_agent_mcp` + `117` `v02_language` + `1` doctest = **`184 passed; 0 failed`**
    - `--features parallel`: `47` lib + `0` bin + `7` `e2e` + `4` `v02_agent_mcp` + `111` `v02_language` + `1` doctest = **`170 passed; 0 failed`**
    - `--all-features`: `56` lib + `0` bin + `7` `e2e` + `5` `v02_agent_mcp` + `124` `v02_language` + `1` doctest = **`193 passed; 0 failed`**
  - `[6/6]` `cargo package --list --allow-dirty`: PASS
- **`scripts/eval_harness.py` (vs. local `insim` oracle):** `19/19` passed, `19/19` `CpuScalar`==`CpuParallel` determinism, `19/19` `oracle_matched`, `0` warnings.

## Next Milestones

- `v0.3.0`:
  - **`svrun-wavedb` + `Loc` spans:** Preserve `svlang` `file:line` spans and taken branch predicates in `ir`, extract `svrun-wavedb` implementing all 5 deterministic Evidence Packet seams (`inspect_state`, `active_driver_cone`, `find_x_origin`, `query_wave_window` w/ stalls/FSMs/bursts, `diff_traces` w/ `T_div` + SV→SC X-guards).
  - **Optional `svrun-sc` C++17 adapter crate:** SystemC 3.0 `SC_MODULE` / TLM-2.0 phase interleaving, zero-copy `StateBuffer` bindings, automatic SV→SC `xz_words != 0` boundary guards, Rung 3 lockstep SC↔RTL dual-DUT co-sim feeding `diff_traces`.
  - **Optional `apps/svrun-ai` (`publish = false`):** Local Ollama (`localhost:11434`) / MLX client for Gemma 3 + Qwen Coder on M5 Max UMA (`svrun diagnose`, NL→`WaveDb`, auto-populating causal waveforms/zoom into `UiBridge`, SC-vs-RTL divergence triage).
  - **Dynamic SV/HVL foundation:** `class`, queues/dynamic/assoc arrays, `fork..join`, events/semaphores/mailboxes, interfaces, clocking blocks.
- `v0.4.0`: Unified verification & coverage engine (constrained randomization CSP solver + Annex N `$random`, covergroups/crosses + RTL code coverage DB + normalized **FC4SC** / SV coverage parity export for Rung 4, concurrent SVA via `svlang::SvaBinder` & `$assertcontrol`) + local Gemma bulk regression clustering (`(causal_cone_hash, T_div_hash)` → ~200-word cited MCP briefs).
- `v0.5.0`: DPI-C, IEEE 1800 VPI + `cocotb` runner, gate-level UDPs/strengths/`specify`/SDF, IEEE 1801 UPF power-aware sim (closing PA formal boundaries in Rung 3), `gpu-wgpu` / macOS M5 Max `gpu-metal` dataflow offload, and live `apps/svrun-studio` GUI (`publish = false`, AG-UI + HITL interrupts + AccessKit/Tauri).
- `v0.6.0+`: Bytecode VM + Cranelift JIT/AOT, 2-state fast path, warm design cache, save/restore checkpoints, and full UVM 1800.2 regression parity.
