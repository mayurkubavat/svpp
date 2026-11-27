# svrun

A modular, deterministic IEEE 1800-2023 SystemVerilog event-driven simulator written in Rust, built on [`svlang`](https://crates.io/crates/svlang).

> **Status: `0.1.0` — early foundational release.**

## Scope (`0.1.0`)

- Pure-Rust IEEE 1800-2023 front end via `svlang` (filelists, preprocessor, CST, elaboration, expression binding)
- Planar 4-state (`0`/`1`/`X`/`Z`) flat `StateBuffer` designed for SIMD, multi-core CPU (`--features parallel`), and future unified-memory GPU offload
- IEEE 1800-2023 §4.4 stratified event scheduler (`Active`, `Inactive`, `NBA`, `Observed`, `Reactive`, `Postponed`)
- Continuous assignments, procedural blocks (`initial`, `always`, `always_comb`, `always_ff`, `always_latch`), blocking/NBA assignments, `#delay`, `@(posedge/negedge/edge/level)`, control flow, `$display`/`$strobe`/`$time`/`$finish`, and streaming VCD output
- Zero-global `SimOptions` / `Simulator` API and `DebugSession` step/probe interface

## Quick Start

```bash
cargo install svrun
svrun counter.sv --vcd wave.vcd
```

## License

Apache License 2.0 — see [LICENSE](LICENSE).
