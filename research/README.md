---
date: 2026-11-27
milestone: v0.3.0
tags: [svrun, research, index, moc]
status: active
---

# svrun Research & Development Logs (MOC)

Obsidian-compatible Map of Content (MOC) for `svrun` engineering decisions, IEEE 1800-2023 / IEEE 1666 learnings, differential-oracle catches, Apple Silicon M5 Max performance notes, and Tool+AI-first research.

## Development Logs

- [[2026-11-26-v0.1-and-phase2a-foundation]] — Clean-room `svrun` architecture on `svlang`, M5 Max UMA/128B seams, 4-Rung IEEE 1800/1666 proof bar, Phase 2A MCP/UI protocol, and first differential oracle catch (`%0h` formatting).
- [[2026-11-27-phase2b-v02-language-and-fst]] — Phase 2B (`v0.2.0`, completed) devlog: multi-module `inout`/tri-state resolution, combinational functions & procedural tasks, packed structs, unpacked arrays + `$readmemh`/`$readmemb`, optional `--features fst`, differential oracle catches, and Tier 5 adversarial hardening.
- [[local-ai-wavedb-architecture]] — Deterministic Evidence Packet seams (`svrun-wavedb`) and optional M5 Max local-AI companion (`apps/svrun-ai` with Ollama/MLX Gemma 3 + Qwen Coder).
- [[2026-11-27-v03-wavedb-and-local-ai]] — Phase 3A (`v0.3.0`, completed) devlog: `SourceLoc`/`BranchDecision` provenance, `svrun-wavedb` 5 `svrun.evidence/1` seams & 4-stage compaction, 24-tool MCP / CLI / `UiBridge`, `apps/svrun-ai` local Ollama workflows, and Tier-5 adversarial hardening learnings.
- [[2026-11-27-svrun-sc-rung3-cosim]] — Rung 3 (`crates/svrun-sc`, completed) devlog: `svrun` `PhaseHook`/`StateBuffer` seams, SystemC 3.0 discovery & stub fallback, isolated `ffi.rs` + QuickThreads `sc_simcontext` retirement, `sc_stage_callback_if` interleaving, `(m_data = val ^ xz, m_ctrl = xz)` planar bindings + SV→SC X-guards, TLM-2.0 `b_transport` + `tlm_quantumkeeper`, and lockstep `WaveDb`/`diff_traces`/`svrun-ai`/`UiBridge` integration.
- [[2026-11-27-svrun-studio-native-metal-gui]] — Early `apps/svrun-studio` (`SVRun Studio.app`) devlog: native Rust `egui`+`wgpu` Metal 4-state waveform viewer, AccessKit + loopback `--driver 7474` HTTP `UiBridge` control server, interactive HITL `UiDecision` cards, async local Ollama copilot, and macOS `.app` packaging.
- [[2026-11-27-v04-sim-only-hvl]] — Simulation-Only SV/HVL (`v0.4.0`, completed) devlog: `interface`/`modport`/`virtual interface`/`clocking` (`#1step` Preponed + skews), `fork..join*`/`wait fork`/`disable fork`, named `event`/`semaphore`/`mailbox`, queues/dynamic/associative arrays/`string`, and core non-`rand` OOP `class` runtime (`HvlHeap` + `KernelSnapshot` rollback).
- [[2026-11-27-svrun-studio-tauri-workbench]] — `InFormal.app`-style Tauri 2 + React 18 + Dockview 8 + CodeMirror 6 + ELK.js + SEP-1865 MCP App `apps/svrun-studio` workbench upgrade devlog, live `svrun://ui-state` event sync from the `127.0.0.1:7474` AI driver, and macOS `.app` installer.

## Conventions

- Every phase or significant technical investigation adds/updates a note here with YAML frontmatter (`date`, `milestone`, `tags`, `status`) and links it from this index.
- Prefer concise, evidence-backed notes: cite exact LRM clauses (`IEEE 1800-2023 §...`), benchmark numbers, and reproduction commands.
- `research/` is excluded from `crates.io` tarballs via `Cargo.toml`.
