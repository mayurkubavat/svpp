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

Phase 2A (Agent-Native Runtime, MCP Server & Self-Eval Harness) complete on `main` (on top of `v0.1.0` tag; `crates.io` publish intentionally deferred for now):
- Agent & engineering governance files: `AGENTS.md` + `CLAUDE.md` (excluded from `crates.io`).
- `StateBuffer` (`src/value.rs`): orthogonal `force`/`deposit`/`release` flat `u32` planes, `has_unknown(sig)`, and `Logic4::parse_sv_literal`.
- `Kernel` (`src/scheduler.rs`): restorable `KernelSnapshot`, `PhaseHook` watchpoint / IEEE 1666 interleaving seam, and IEEE 1800 §21.2.1.3 `%0h`/`%0b` minimum-width formatting.
- Agentic query & counterfactual engine (`src/query.rs`, zero `svlang` dep): `TraceIndex` (`query_window`, `find_edge`, `find_first_x`), `why_changed`/`why_x` causal driver cone backtracer, zero-side-effect `what_if` with `"under_ai": true` D17 tainting, replayable `ActionJournal`, and `SimStats`.
- Optional MCP server (`src/mcp.rs`, `--features mcp`, `svrun mcp`): stdio JSON-RPC 2.0 server with 19 schema-versioned (`svrun.<kind>/1`) tools including Code-Mode `sim_script` and 4 Chrome-DevTools-style AI-controlled UI tools (`ui_snapshot`, `ui_control`, `ui_propose_decision`, `ui_resolve_decision`) backed by the zero-GUI-dep `UiBridge` / `HeadlessUiBridge` protocol (`src/ui.rs`).
- Agent-first CLI (`src/main.rs`): `--json`, `--stats-json`, `--strict-time-limit`, semantic exit codes (`0`..`5`), and fuzzy `did_you_mean` hints on `SimError::UnknownSignal`.
- AlphaEvolve-style differential & perf harness (`scripts/eval_harness.py`): scores conformance parity vs. local `insim`, `scalar` == `parallel` determinism, and throughput (`deltas_per_sec`).

## Next Milestones

- Phase 2B (`v0.2.0` completion): Multi-module `inout`/tri-state resolution, functions/tasks, packed structs/unpacked arrays, `$readmemh`/`$readmemb`, and optional FST waveforms (`--features fst`).
- `v0.3.0`: Optional `svrun-sc` C++17 adapter crate (SystemC 3.0 `SC_MODULE` / TLM-2.0 phase interleaving, zero-copy `StateBuffer` bindings, automatic SV→SC `xz_words != 0` boundary guards, Rung 3 lockstep SC↔RTL dual-DUT co-sim) + dynamic SV/HVL foundation (`class`, queues/dynamic/assoc arrays, `fork..join`, events/semaphores/mailboxes, interfaces, clocking blocks).
- `v0.4.0`: Unified verification & coverage engine: constrained randomization (SV CSP solver + Annex N `$random`), covergroups/crosses + RTL code coverage DB + normalized **FC4SC** / SV coverage parity export (Rung 4 with UVM-SystemC/CRAVE/FC4SC), concurrent SVA (via `svlang::SvaBinder`) & `$assertcontrol`.
- `v0.5.0`: DPI-C, IEEE 1800 VPI + `cocotb` runner, gate-level UDPs/strengths/`specify`/SDF, IEEE 1801 UPF power-aware sim (closing PA formal boundaries in Rung 3), and `gpu-wgpu` / macOS M5 Max `gpu-metal` dataflow offload.
- `v0.6.0+`: Bytecode VM + Cranelift JIT/AOT, 2-state fast path, warm design cache, save/restore checkpoints, full UVM 1800.2 regression parity, and `apps/svrun-studio` GUI (`publish = false`).
