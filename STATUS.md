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

`v0.1.0` clean-room foundational release built directly on `svlang = "0.6.2"` (tagged `v0.1.0` on private GitHub; `crates.io` publish intentionally deferred for now):
- Strict acyclic module DAG (`error` -> `value` -> `ir` -> `partition` / `frontend` / `trace` / `backend` -> `scheduler` -> `debug` -> `session`).
- Flat planar `(val_words, xz_words)` `u32` `StateBuffer` and 128-byte cache-line aligned `PartitionWriteLog` (Apple Silicon M5 Max UMA + P-core ready, and zero-copy `SignalId` binding ready for future `svrun-sc`).
- Configurable `ExecutionConfig` (`CpuScalar`, optional `--features parallel` `CpuParallel` via `rayon`, and `Gpu` backend seam).
- `DebugSession` step/probe interface + `TraceSink` (`VcdSink`, `MemoryTraceSink`) ready for future `apps/svrun-studio` GUI, MCP integration, and unified SV + SystemC/TLM timelines.

## Preserved Architectural Seams (Do Not Break)

1. **`StateBuffer` (`src/value.rs`):** Keep flat planar `(val_words, xz_words)` `u32` arenas suitable for zero-copy `SignalId` bindings from an optional C++17 `svrun-sc` adapter crate, future `force`/`deposit`/`release` planes, and automatic **SV→SC 4-state X/Z boundary guards** (`xz_words != 0` detection when driving 2-state SystemC inputs).
2. **`Scheduler` (`src/scheduler.rs`):** Keep IEEE 1800 §4.4 stratified regions cleanly hookable for deterministic **IEEE 1666 SystemC phase interleaving** (`Evaluate` ↔ `Active`, `Update` ↔ `NBA`, `Delta-Notify` ↔ delta loop, `Timed-Notify` ↔ time wheel, TLM-2.0 sync hooks) to close `svcc`'s delta-cycle verification gap.
3. **`TraceSink` (`src/trace.rs`) & Coverage DB:** Keep trace and future coverage sinks format-neutral so SV + SystemC/TLM timelines and normalized `FC4SC` + SV covergroup/SVA/code coverage export share one schema.

## Next Milestones

- `v0.2.0`: Multi-module `inout`/tri-state resolution, functions/tasks, packed structs/unpacked arrays, `$readmemh`/`$readmemb`, `force`/`deposit`/`release` planes in `StateBuffer`, FST waveforms, and `Scheduler` phase-hook seam for IEEE 1666 interleaving.
- `v0.3.0`: Optional `svrun-sc` C++17 adapter crate (SystemC 3.0 `SC_MODULE` / TLM-2.0 phase interleaving, zero-copy `StateBuffer` bindings, automatic SV→SC `xz_words != 0` boundary guards, Rung 3 lockstep SC↔RTL dual-DUT co-sim) + dynamic SV/HVL foundation (`class`, queues/dynamic/assoc arrays, `fork..join`, events/semaphores/mailboxes, interfaces, clocking blocks).
- `v0.4.0`: Unified verification & coverage engine: constrained randomization (SV CSP solver + Annex N `$random`), covergroups/crosses + RTL code coverage DB + normalized **FC4SC** / SV coverage parity export (Rung 4 with UVM-SystemC/CRAVE/FC4SC), concurrent SVA (via `svlang::SvaBinder`) & `$assertcontrol`.
- `v0.5.0`: DPI-C, IEEE 1800 VPI + `cocotb` runner, gate-level UDPs/strengths/`specify`/SDF, IEEE 1801 UPF power-aware sim (closing PA formal boundaries in Rung 3), and `gpu-wgpu` / macOS M5 Max `gpu-metal` dataflow offload.
- `v0.6.0+`: Bytecode VM + Cranelift JIT/AOT, 2-state fast path, warm design cache, save/restore checkpoints, full UVM 1800.2 regression parity, and `apps/svrun-studio` GUI (`publish = false`).
