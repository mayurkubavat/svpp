---
date: 2026-11-28
milestone: v0.7.0
tags: [svl, research, index, moc]
status: active
---

# svl Research & Development Logs (MOC)

Obsidian-compatible Map of Content (MOC) for `svl` engineering decisions, IEEE 1800-2023 / IEEE 1666 learnings, differential-oracle catches, Apple Silicon M5 Max performance notes, and Tool+AI-first research.

## Development Logs

- [[2026-11-26-v0.1-and-phase2a-foundation]] — Clean-room `svl` architecture on `svlang`, M5 Max UMA/128B seams, 4-Rung IEEE 1800/1666 proof bar, Phase 2A MCP/UI protocol, and first differential oracle catch (`%0h` formatting).
- [[2026-11-27-phase2b-v02-language-and-fst]] — Phase 2B (`v0.2.0`, completed) devlog: multi-module `inout`/tri-state resolution, combinational functions & procedural tasks, packed structs, unpacked arrays + `$readmemh`/`$readmemb`, optional `--features fst`, differential oracle catches, and Tier 5 adversarial hardening.
- [[local-ai-wavedb-architecture]] — Deterministic Evidence Packet seams (`svl-wavedb`) and optional M5 Max local-AI companion (`apps/svl-ai` with Ollama/MLX Gemma 3 + Qwen Coder).
- [[2026-11-27-v03-wavedb-and-local-ai]] — Phase 3A (`v0.3.0`, completed) devlog: `SourceLoc`/`BranchDecision` provenance, `svl-wavedb` 5 `svl.evidence/1` seams & 4-stage compaction, 24-tool MCP / CLI / `UiBridge`, `apps/svl-ai` local Ollama workflows, and Tier-5 adversarial hardening learnings.
- [[2026-11-27-svl-sc-rung3-cosim]] — Rung 3 (`crates/svl-sc`, completed) devlog: `svl` `PhaseHook`/`StateBuffer` seams, SystemC 3.0 discovery & stub fallback, isolated `ffi.rs` + QuickThreads `sc_simcontext` retirement, `sc_stage_callback_if` interleaving, `(m_data = val ^ xz, m_ctrl = xz)` planar bindings + SV→SC X-guards, TLM-2.0 `b_transport` + `tlm_quantumkeeper`, and lockstep `WaveDb`/`diff_traces`/`svl-ai`/`UiBridge` integration.
- [[2026-11-27-svl-studio-native-metal-gui]] — Early `apps/svl-studio` (`SVL.app`) devlog: native Rust `egui`+`wgpu` Metal 4-state waveform viewer, AccessKit + loopback `--driver 7474` HTTP `UiBridge` control server, interactive HITL `UiDecision` cards, async local Ollama copilot, and macOS `.app` packaging.
- [[2026-11-27-v04-sim-only-hvl]] — Simulation-Only SV/HVL (`v0.4.0`, completed) devlog: `interface`/`modport`/`virtual interface`/`clocking` (`#1step` Preponed + skews), `fork..join*`/`wait fork`/`disable fork`, named `event`/`semaphore`/`mailbox`, queues/dynamic/associative arrays/`string`, and core non-`rand` OOP `class` runtime (`HvlHeap` + `KernelSnapshot` rollback).
- [[2026-11-27-svl-studio-tauri-workbench]] — `InFormal.app`-style Tauri 2 + React 18 + Dockview 8 + CodeMirror 6 + ELK.js + SEP-1865 MCP App `apps/svl-studio` workbench upgrade devlog, live `svl://ui-state` event sync from the `127.0.0.1:7474` AI driver, and macOS `.app` installer.
- [[2026-11-27-dpi-c-and-vpi-cocotb]] — IEEE 1800-2023 §35 DPI-C (`crates/svl-dpi` with `svdpi.h`, 4-state `svLogicVecVal`, `context`/`svGetScope`, C→SV `export "DPI-C"` trampolines) and §36–§38 VPI + `cocotb 2.1.0` Python runner (`crates/svl-vpi`).
- [[2026-11-27-mcp-live-studio-bridge]] — Pure-`std` zero-`std::net` atomic mailbox `FileMailboxUiBridge` connecting `svl mcp` (`ui_snapshot` HITL wait + `ui_wait_decision`) directly to live `SVL.app`, plus interactive Sim Transport Bar and `WhatIfDrawer`.
- [[2026-11-27-cpp23-c0-base-and-scaffold]] — C++23 Migration Milestone `C0` (completed): zero-Rust CMake 3.28+ presets (`dev`, `asan-ubsan`, `tsan`, `release`, `linux-gcc`, `linux-clang`), 6-stage quality gate, `libs/svl_base` (`Error`/`Result`, `Arena`, planar `Logic4`, `StateBuffer`, 128B `PartitionWriteLog`, `yyjson` `UiState`/`FileMailboxUiBridge`), and `docs/internals/00-base-and-memory-layout.md`.
- [[2026-11-27-cpp23-c1-clean-room-svl-lang]] — C++23 Migration Milestone `C1` (completed): clean-room IEEE 1800-2023 C++23 frontend `libs/svl_lang` (zero `slang`: `SourceManager`, `Lexer`, `Preprocessor` with macro provenance & `timescale`, Table 11-2 Pratt `Parser`, `Elaborator` with `generate` unrolling & packed structs, 28/28 real SystemC SV fixtures parsed under ASan/TSan).
- [[2026-11-27-cpp23-c2-ir-kernel-and-cli]] — C++23 Migration Milestone `C2` (completed): `libs/svl_ir`, `libs/svl_frontend`, `libs/svl_sim` (IEEE 1800 §4.4 kernel + Taskflow parallel wave + VCD), and `apps/svl` CLI — **19/19** `eval_harness.py` `insim` parity across `release` (2.0× faster than Rust `v0.4`!), `asan-ubsan`, and `tsan`.
- [[2026-11-27-cpp23-c3-sim-only-hvl]] — C++23 Migration Milestone `C3` (completed): Simulation-Only SV/HVL runtime (`HvlHeap`, `fork..join*`/`wait fork`/`disable fork`, `event`/`semaphore`/`mailbox`, queues/dynamic/associative arrays/`string`, `interface`/`virtual interface`/`clocking` `#1step` Preponed sampling + `##N`, non-`rand` OOP `class` + `KernelSnapshot` rollback, 22/22 GoogleTests across all sanitizers).
- [[2026-11-27-cpp23-c4-wavedb-mcp-ai]] — C++23 Migration Milestone `C4` (completed): `libs/svl_wavedb` (5 `svl.evidence/1` seams + 4-stage compaction + VCD loader), `libs/svl_query` (`TraceIndex`, speculative `what_if`, `ActionJournal`, UI sync), `libs/svl_mcp` (25-tool stdio JSON-RPC 2.0 `svl mcp` + `FileMailboxUiBridge`), and isolated loopback-only `libs/svl_ai` Ollama companion (26/26 GoogleTests across all sanitizers).
- [[2026-11-27-cpp23-c5-cosim-sc-dpi-vpi]] — C++23 Migration Milestone `C5` (completed): zero-FFI native in-process Accellera SystemC 3.0 + TLM-2.0 (`libs/svl_sc`, `XGuard`, lockstep `DiffTraces`), IEEE 1800 §35 DPI-C (`libs/svl_dpi` + compiled-C `svLogicVecVal` shared lib), and §36–§38 VPI + `cocotb 2.1.0` (`libs/svl_vpi` + compiled-C `vlog_startup_routines` plugin).
- [[2026-11-27-cpp23-c6-zero-rust-studio]] — C++23 Migration Milestone `C6` (completed): zero-Rust cross-platform `SVL.app` Studio host (`apps/svl-studio/host/`: C++23 `StudioController`, loopback `DriverServer` `127.0.0.1:7474`, macOS ObjC++ `WKWebView`, Linux `WebKitGTK` + `--web`, zero Tauri/Rust, React 18 + Dockview 8 + CodeMirror 6 + ELK.js preserved).
- [[2026-11-28-v06-tracks-1-2-runtime-and-verification]] — `v0.6.0` Track 1 & Track 2 (completed): live DPI-C + VPI / real Python `cocotb 2.1.0`, full `svl` CLI + filelists, Studio host RPCs (`ask_ollama`, `diagnose_ollama`, `run_diff_traces`, macOS `NSOpenPanel`), full 10-fixture (18/18 sub-run) Accellera SystemC 3.0.3 Rung-3 suite, runtime branch-decision provenance, IEEE 1800-2023 immediate & concurrent SVA monitors, and Track 2.4 HVL/OOP/file-I/O constructs.
- [[2026-11-28-v07-crave-fc4sc-integration]] — `v0.7.0` (`M7.0`–`M7.5`, completed) devlog: IEEE 1800-2023 §18 CRV (`libs/svl_crave` with `Z3`/`CUDD`, `randc`, `dist`, `solve..before`, UNSAT cores) & §19 Functional Coverage (`libs/svl_fc4sc` with isolated `fc4sc::global`, arity 2..8 `cross`, UCIS XML save/load/merge, `Snapshot`/`Restore`), closed-loop CDG (`fc4sc_crave.hpp` on `rr_arbiter.sv`), CLI (`--sim-only`, `--seed`, `--solver`, `--cov-out`, `cov-merge`, `cov-report`), and 27-tool `svl_mcp`.
- [[fork-issues-flushed]] — Complete catalog of 18 forked Accellera `CRAVE` (`CRAVE-01`..`CRAVE-06`) & `FC4SC` (`FC4SC-01`..`FC4SC-12`) bugs, sanitizer findings, and API gaps flushed during `v0.7.0` with exact file:line, reproducers, adapter defenses, and suggested minimal upstream patches.

## Conventions

- Every phase or significant technical investigation adds/updates a note here with YAML frontmatter (`date`, `milestone`, `tags`, `status`) and links it from this index.
- Prefer concise, evidence-backed notes: cite exact LRM clauses (`IEEE 1800-2023 §...`), benchmark numbers, and reproduction commands.
- `research/` is excluded from `crates.io` tarballs via `Cargo.toml`.
