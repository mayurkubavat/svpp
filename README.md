# svrun

A modular, deterministic IEEE 1800-2023 SystemVerilog event-driven simulator, bounded waveform Evidence Engine (`svrun-wavedb`), local Ollama verification companion (`svrun-ai`), and optional C++17 IEEE 1666 SystemC 3.0 / TLM-2.0 Rung 3 co-simulation adapter (`svrun-sc`) written in Rust on [`svlang`](https://crates.io/crates/svlang).

> **Status: `v0.3.0` — IEEE 1800-2023 RTL Core + Deterministic Evidence Engine (`svrun-wavedb`) + Local Ollama Companion (`apps/svrun-ai`) + Optional SystemC 3.0 / TLM-2.0 Rung 3 Co-Sim (`crates/svrun-sc`).**

## Workspace Crates

| Crate | Path | Version | Purpose |
| --- | --- | --- | --- |
| **`svrun`** | `.` (`src/`) | `0.3.0` | Deterministic IEEE 1800-2023 simulator, CLI (including `svrun cosim` delegation), `UiBridge`, and `--features mcp` / `--features fst` / `--features parallel` (`#![forbid(unsafe_code)]`, zero C++/HTTP/LLM) |
| **`svrun-wavedb`** | `crates/svrun-wavedb/` | `0.3.0` | Standalone planar 4-state `WaveDb`, VCD & `--features fst` FST readers, and 5 bounded `svrun.evidence/1` seams (`#![forbid(unsafe_code)]`, zero `svrun`/`svlang`/C++/HTTP/LLM) |
| **`svrun-ai`** | `apps/svrun-ai/` | `0.3.0` (`publish = false`) | Local Ollama (`http://localhost:11434`) companion for Gemma 3 + Qwen Coder over bounded `svrun.evidence/1` packets (`#![forbid(unsafe_code)]`) |
| **`svrun-sc`** | `crates/svrun-sc/` | `0.3.0` (`publish = false`) | Optional C++17 IEEE 1666 SystemC 3.0 & loosely-timed TLM-2.0 adapter (`b_transport` + `tlm_quantumkeeper`), planar `StateBuffer` bindings, SV→SC 2-state X-guards, and Rung 3 lockstep dual-DUT co-sim (`unsafe` isolated to `src/ffi.rs`) |

## Capabilities (`v0.3.0`)

- **IEEE 1800-2023 Front End & Elaboration (`src/frontend.rs`, `src/ir.rs`):** Pure-Rust `svlang` compilation (`-s`/`--top`, `-f`/`-F`, `-I`/`+incdir+`, `-D`/`+define+`, `-G`, `--single-unit`), preserving `SourceLoc` (`file:line:column`), `StmtId`, and conditional branch metadata across scopes, signals, subroutines, packed structs, unpacked arrays, and `$readmemh`/`$readmemb`.
- **Planar 4-State `StateBuffer` & Multi-Driver Net Resolution (`src/value.rs`, `src/partition.rs`):** Contiguous planar `(val_words, xz_words)` arenas and orthogonal `force`/`deposit`/`release` planes, `wire`/`tri`/`tri0`/`tri1` + `bufif*`/`notif*` + `pullup`/`pulldown` + multi-module `inout` aliasing, and 128-byte-aligned `PartitionWriteLog`s for bit-exact `--backend scalar` vs. `--backend parallel` (`--features parallel`) execution.
- **IEEE 1800-2023 §4.4 Stratified Scheduler & Waveform Sinks (`src/scheduler.rs`, `src/trace.rs`):** `Active`, `Inactive`, `NBA`, `Observed`, `Reactive`, and `Postponed` regions, `KernelSnapshot` / `PhaseHook` seams, `VcdSink`, optional `FstSink` (`--features fst`), `MemoryTraceSink`, and live `SharedWaveDbSink` with 1:1 `WriteAttribution` & `BranchDecision` provenance.
- **Deterministic Evidence Engine (`crates/svrun-wavedb`, `schema: svrun.evidence/1`):** Five bounded (~500–2,000 tokens) JSON Evidence Packet seams exposed via Rust APIs, CLI, and MCP:
  1. `inspect_state` (`svrun inspect`) — historical/live 4-state snapshot with explicit `X`/`Z`/`forced` flags.
  2. `active_driver_cone` (`svrun cone`) — dynamic backward causal chain with `file:line` spans, evaluated branch conditions, and optional `--what-if` counterfactual snapshots.
  3. `find_x_origin` (`svrun x-origin`) — backward walk over planar `xz_words != 0` to the exact cycle, delta, process, `XInjectionKind`, and `file:line` statement injecting `X`.
  4. `query_wave_window` (`svrun wave-window`) — transition counts, stuck-at/condition stalls, auto/explicit FSM timelines, and protocol valid/ready bursts.
  5. `diff_traces` (`svrun diff-traces`) — first-divergence timestamp `T_div`, diverging signals, SV→SC 2-state X-guard violations (`--port REF=DUT:2state`), and local causal cone at `T_div`.
- **Agent-First CLI, MCP Server & `UiBridge` (`src/main.rs`, `src/mcp.rs`, `src/ui.rs`):** Semantic exit codes (`0..5`), `--json` (`svrun.run/1`), `--stats-json` (`svrun.stats/1`), `svrun mcp` (`--features mcp`, 24 schema-versioned `svrun.<kind>/1` JSON-RPC 2.0 tools), and zero-GUI-dep `UiBridge` / `HeadlessUiBridge` (`svrun.ui_state/1`).
- **Local Ollama Companion (`apps/svrun-ai`, `publish = false`):** Pure-`std` HTTP/1.1 client targeting `http://localhost:11434` (`svrun diagnose`, `svrun-ai {diagnose, query, triage, ui-focus}`) with Gemma 3 + Qwen Coder model routing (`ModelRouter`), `BoundedPrompt` (`<= 2000` tokens), `verify_citations`, `UiBridge` focus updates, and SC-vs-RTL divergence triage/clustering.
- **Optional SystemC 3.0 / TLM-2.0 & Rung 3 Lockstep Co-Sim (`crates/svrun-sc`, `publish = false`):**
  - Automatic build-time SystemC >= 3.0 discovery (`SVRUN_SC_NO_SYSTEMC=1` -> `$SYSTEMC_HOME` -> `pkg-config --atleast-version=3.0.0 systemc` -> `/usr/local/systemc-3.0.0`, `/opt/homebrew/opt/systemc`, `/usr/local`) with clean safe stub fallback when SystemC is absent.
  - Preserves `#![forbid(unsafe_code)]`, zero-C++, zero-HTTP, and zero-LLM-SDK in `svrun` and `svrun-wavedb`; isolates all `unsafe` C++17 FFI strictly to `crates/svrun-sc/src/ffi.rs`.
  - IEEE 1666 ↔ IEEE 1800 delta/timed phase interleaving (`ScRuntime`), planar `(val ^ xz, xz)` ↔ `(m_data, m_ctrl)` `StateBuffer` port bindings (`SvrunScModuleBridge`), automatic SV→SC 2-state X-guards (`XGuardEvent`), loosely-timed TLM-2.0 `b_transport` + `tlm_quantumkeeper`, and `run_lockstep` -> `svrun.evidence/1` -> `svrun-ai` / `UiBridge`. (`uvm-systemc`, `crave`, `fc4sc`, and `systemc-lp` are deferred to future milestones / Rung 4.)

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
cargo run -p svrun-ai -- diagnose --signal top.count --time 50 counter.sv --json

# Optional SystemC 3.0 / TLM-2.0 Rung 3 lockstep co-simulation (or `svrun cosim ...`)
# Discovery order: SVRUN_SC_NO_SYSTEMC=1 -> $SYSTEMC_HOME -> pkg-config -> /usr/local/systemc-3.0.0
SYSTEMC_HOME=/path/to/systemc cargo test -p svrun-sc
SVRUN_SC_NO_SYSTEMC=1 cargo test -p svrun-sc
cargo run -p svrun-sc -- --sc-module CombAluRef --sc-instance comb_alu_ref --top tb_comb_alu --port 'tb_comb_alu.a=a:sv2sc:sc_uint<32>' --port 'tb_comb_alu.b=b:sv2sc:sc_uint<32>' --port 'tb_comb_alu.op=op:sv2sc:sc_uint<3>' --compare comb_alu_ref.y=tb_comb_alu.u_dut.y:2state --clock tb_comb_alu.clk --json crates/svrun-sc/tests/fixtures/comb_alu/rtl/comb_alu_dut.sv crates/svrun-sc/tests/fixtures/comb_alu/tb/tb_comb_alu.sv
```

## Verification & Documentation

- **Full 6-stage quality, DAG, rustdoc, test, and package gate:** `./scripts/gate.sh`
- **Determinism (`CpuScalar == CpuParallel`) & `insim` parity harness:** `cargo build --release --all-features && python3 scripts/eval_harness.py`
- **Architecture & Research Vault:** See [`STATUS.md`](STATUS.md), [`docs/architecture.md`](docs/architecture.md), and [`research/README.md`](research/README.md).

## License

Apache License 2.0 — see [LICENSE](LICENSE).
