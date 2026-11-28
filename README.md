# svl

A modular, deterministic IEEE 1800-2023 SystemVerilog event-driven simulator, bounded waveform Evidence Engine (`svl-wavedb`), local Ollama verification companion (`svl-ai`), and optional C++17 IEEE 1666 SystemC 3.0 / TLM-2.0 Rung 3 co-simulation adapter (`svl-sc`) written in Rust on [`svlang`](https://crates.io/crates/svlang).

> **Status: `v0.3.0` — IEEE 1800-2023 RTL Core + Deterministic Evidence Engine (`svl-wavedb`) + Local Ollama Companion (`apps/svl-ai`) + Optional SystemC 3.0 / TLM-2.0 Rung 3 Co-Sim (`crates/svl-sc`).**

## Workspace Crates

| Crate | Path | Version | Purpose |
| --- | --- | --- | --- |
| **`svl`** | `.` (`src/`) | `0.3.0` | Deterministic IEEE 1800-2023 simulator, CLI (including `svl cosim` delegation), `UiBridge`, and `--features mcp` / `--features fst` / `--features parallel` (`#![forbid(unsafe_code)]`, zero C++/HTTP/LLM) |
| **`svl-wavedb`** | `crates/svl-wavedb/` | `0.3.0` | Standalone planar 4-state `WaveDb`, VCD & `--features fst` FST readers, and 5 bounded `svl.evidence/1` seams (`#![forbid(unsafe_code)]`, zero `svl`/`svlang`/C++/HTTP/LLM) |
| **`svl-ai`** | `apps/svl-ai/` | `0.3.0` (`publish = false`) | Local Ollama (`http://localhost:11434`) companion for Gemma 3 + Qwen Coder over bounded `svl.evidence/1` packets (`#![forbid(unsafe_code)]`) |
| **`svl-sc`** | `crates/svl-sc/` | `0.3.0` (`publish = false`) | Optional C++17 IEEE 1666 SystemC 3.0 & loosely-timed TLM-2.0 adapter (`b_transport` + `tlm_quantumkeeper`), planar `StateBuffer` bindings, SV→SC 2-state X-guards, and Rung 3 lockstep dual-DUT co-sim (`unsafe` isolated to `src/ffi.rs`) |

## Capabilities (`v0.3.0`)

- **IEEE 1800-2023 Front End & Elaboration (`src/frontend.rs`, `src/ir.rs`):** Pure-Rust `svlang` compilation (`-s`/`--top`, `-f`/`-F`, `-I`/`+incdir+`, `-D`/`+define+`, `-G`, `--single-unit`), preserving `SourceLoc` (`file:line:column`), `StmtId`, and conditional branch metadata across scopes, signals, subroutines, packed structs, unpacked arrays, and `$readmemh`/`$readmemb`.
- **Planar 4-State `StateBuffer` & Multi-Driver Net Resolution (`src/value.rs`, `src/partition.rs`):** Contiguous planar `(val_words, xz_words)` arenas and orthogonal `force`/`deposit`/`release` planes, `wire`/`tri`/`tri0`/`tri1` + `bufif*`/`notif*` + `pullup`/`pulldown` + multi-module `inout` aliasing, and 128-byte-aligned `PartitionWriteLog`s for bit-exact `--backend scalar` vs. `--backend parallel` (`--features parallel`) execution.
- **IEEE 1800-2023 §4.4 Stratified Scheduler & Waveform Sinks (`src/scheduler.rs`, `src/trace.rs`):** `Active`, `Inactive`, `NBA`, `Observed`, `Reactive`, and `Postponed` regions, `KernelSnapshot` / `PhaseHook` seams, `VcdSink`, optional `FstSink` (`--features fst`), `MemoryTraceSink`, and live `SharedWaveDbSink` with 1:1 `WriteAttribution` & `BranchDecision` provenance.
- **Deterministic Evidence Engine (`crates/svl-wavedb`, `schema: svl.evidence/1`):** Five bounded (~500–2,000 tokens) JSON Evidence Packet seams exposed via Rust APIs, CLI, and MCP:
  1. `inspect_state` (`svl inspect`) — historical/live 4-state snapshot with explicit `X`/`Z`/`forced` flags.
  2. `active_driver_cone` (`svl cone`) — dynamic backward causal chain with `file:line` spans, evaluated branch conditions, and optional `--what-if` counterfactual snapshots.
  3. `find_x_origin` (`svl x-origin`) — backward walk over planar `xz_words != 0` to the exact cycle, delta, process, `XInjectionKind`, and `file:line` statement injecting `X`.
  4. `query_wave_window` (`svl wave-window`) — transition counts, stuck-at/condition stalls, auto/explicit FSM timelines, and protocol valid/ready bursts.
  5. `diff_traces` (`svl diff-traces`) — first-divergence timestamp `T_div`, diverging signals, SV→SC 2-state X-guard violations (`--port REF=DUT:2state`), and local causal cone at `T_div`.
- **Agent-First CLI, MCP Server & `UiBridge` (`src/main.rs`, `src/mcp.rs`, `src/ui.rs`):** Semantic exit codes (`0..5`), `--json` (`svl.run/1`), `--stats-json` (`svl.stats/1`), `svl mcp` (`--features mcp`, 24 schema-versioned `svl.<kind>/1` JSON-RPC 2.0 tools), and zero-GUI-dep `UiBridge` / `HeadlessUiBridge` (`svl.ui_state/1`).
- **Local Ollama Companion (`apps/svl-ai`, `publish = false`):** Pure-`std` HTTP/1.1 client targeting `http://localhost:11434` (`svl diagnose`, `svl-ai {diagnose, query, triage, ui-focus}`) with Gemma 3 + Qwen Coder model routing (`ModelRouter`), `BoundedPrompt` (`<= 2000` tokens), `verify_citations`, `UiBridge` focus updates, and SC-vs-RTL divergence triage/clustering.
- **Optional SystemC 3.0 / TLM-2.0 & Rung 3 Lockstep Co-Sim (`crates/svl-sc`, `publish = false`):**
  - Automatic build-time SystemC >= 3.0 discovery (`SVL_SC_NO_SYSTEMC=1` -> `$SYSTEMC_HOME` -> `pkg-config --atleast-version=3.0.0 systemc` -> `/usr/local/systemc-3.0.0`, `/opt/homebrew/opt/systemc`, `/usr/local`) with clean safe stub fallback when SystemC is absent.
  - Preserves `#![forbid(unsafe_code)]`, zero-C++, zero-HTTP, and zero-LLM-SDK in `svl` and `svl-wavedb`; isolates all `unsafe` C++17 FFI strictly to `crates/svl-sc/src/ffi.rs`.
  - IEEE 1666 ↔ IEEE 1800 delta/timed phase interleaving (`ScRuntime`), planar `(val ^ xz, xz)` ↔ `(m_data, m_ctrl)` `StateBuffer` port bindings (`SvlScModuleBridge`), automatic SV→SC 2-state X-guards (`XGuardEvent`), loosely-timed TLM-2.0 `b_transport` + `tlm_quantumkeeper`, and `run_lockstep` -> `svl.evidence/1` -> `svl-ai` / `UiBridge`. (`uvm-systemc`, `crave`, `fc4sc`, and `systemc-lp` are deferred to future milestones / Rung 4.)

## Quick Start

```bash
# Build all workspace crates and run simulation
cargo build --workspace --all-features
cargo run --all-features -- counter.sv --vcd wave.vcd --fst wave.fst

# Deterministic Evidence Engine CLI subcommands
cargo run --all-features -- inspect counter.sv --scope "top.*" --json
cargo run --all-features -- cone counter.sv --signal top.count --max-depth 4 --json
cargo run --all-features -- x-origin --vcd wave.vcd --signal top.count --json
cargo run --all-features -- wave-window --fst wave.fst --signal "top.*" --t-start 0 --t-end 100 --json
cargo run --all-features -- diff-traces --ref-vcd ref.vcd --dut-vcd dut.vcd --port top.out=top.out:2state --json

# MCP JSON-RPC 2.0 server (24 tools)
cargo run --features mcp -- mcp

# Local Ollama companion (requires Ollama running at http://localhost:11434)
cargo run -p svl-ai -- diagnose --signal top.count --time 50 counter.sv --json

# Optional SystemC 3.0 / TLM-2.0 Rung 3 lockstep co-simulation (or `svl cosim ...`)
# Discovery order: SVL_SC_NO_SYSTEMC=1 -> $SYSTEMC_HOME -> pkg-config -> /usr/local/systemc-3.0.0
SYSTEMC_HOME=/path/to/systemc cargo test -p svl-sc
SVL_SC_NO_SYSTEMC=1 cargo test -p svl-sc
cargo run -p svl-sc -- --sc-module CombAluRef --sc-instance comb_alu_ref --top tb_comb_alu --port 'tb_comb_alu.a=a:sv2sc:sc_uint<32>' --port 'tb_comb_alu.b=b:sv2sc:sc_uint<32>' --port 'tb_comb_alu.op=op:sv2sc:sc_uint<3>' --compare comb_alu_ref.y=tb_comb_alu.u_dut.y:2state --clock tb_comb_alu.clk --json crates/svl-sc/tests/fixtures/comb_alu/rtl/comb_alu_dut.sv crates/svl-sc/tests/fixtures/comb_alu/tb/tb_comb_alu.sv
```

## Verification & Documentation

- **Full 6-stage quality, DAG, rustdoc, test, and package gate:** `./scripts/gate.sh`
- **Determinism (`CpuScalar == CpuParallel`) & `insim` parity harness:** `cargo build --release --all-features && python3 scripts/eval_harness.py`
- **Architecture & Research Vault:** See [`STATUS.md`](STATUS.md), [`docs/architecture.md`](docs/architecture.md), and [`research/README.md`](research/README.md).

## License

Apache License 2.0 — see [LICENSE](LICENSE).
