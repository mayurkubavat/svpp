---
date: 2026-11-27
milestone: v0.3.0
tags: [svrun, devlog, wavedb, evidence-packets, ollama, gemma, qwen, provenance, tier5]
status: completed
---

# 2026-11-27 — Phase 3A (`v0.3.0`) `svrun-wavedb` Evidence Engine & Local Ollama Companion (`apps/svrun-ai`)

Back to [[README]]. Architecture spec: [[local-ai-wavedb-architecture]]. Prior devlogs: [[2026-11-26-v0.1-and-phase2a-foundation]], [[2026-11-27-phase2b-v02-language-and-fst]].

## M1 — Source Provenance in `svrun::ir` & Runtime Attribution

1. **`svlang`-Free `SourceLoc` & `StmtMeta` (`src/ir.rs`, `src/frontend.rs`):**
   - Added `SimDesign::files: Vec<String>` (`file == 0` sentinel for `SourceLoc::UNKNOWN`), `SourceLoc { file, line, column, expansion }`, `StmtId(u32)`, `BranchKind::{If, Case, Ternary}`, and `StmtMeta { id, loc, summary }` inside `src/ir.rs` while preserving the strict acyclic DAG (`ir.rs` depends only on `crate::value`).
   - `src/frontend.rs` (the sole `svlang` adapter) lowers `svlang::Locator` spans and branch/condition source text onto scopes, signals, arrays, subroutines, processes, `Stmt::{If, Case, Assign}`, and `SimExpr::Cond`.
2. **Deterministic Write & Branch Attribution (`src/value.rs`, `src/backend.rs`, `src/scheduler.rs`, `src/trace.rs`):**
   - Added `BranchDecision { loc, kind, condition, evaluated, taken }` and `WriteAttribution { time, delta, signal, process, stmt_id, loc, branches }`, plus opt-in `TraceSink::wants_attribution()` / `TraceSink::on_write_attribution(&WriteAttribution)` so file-only sinks incur zero attribution overhead.
   - `CpuScalar` and `CpuParallel` (`PartitionWriteLog`) carry identical `StagedLoc` and `StagedBranch` records through canonical `(PartitionId, ProcessId, Seq)` merges, guaranteeing bit-exact JSON parity across Evidence Packets.

## M2 — `crates/svrun-wavedb`: Five Bounded `svrun.evidence/1` Seams & Compaction

1. **Zero-HTTP, Zero-`svrun`, Zero-`svlang` Workspace Crate (`crates/svrun-wavedb/`):**
   - `default = []` uses pure Rust `std` only; optional `--features fst` (`fst-reader = "0.17.1"`) and `--features serde` (`serde_json`) remain strictly feature-gated.
   - Mirrors `StateBuffer`'s planar `(val_words, xz_words)` layout in `WaveValue` (`crates/svrun-wavedb/src/value.rs`), enforces cumulative allocation limits (`WaveDbLimits`) in both VCD and FST readers, and guards `fst.rs` varint/gzip/time-table/alias decoding against malformed inputs.
2. **Five Deterministic Evidence Seams (`crates/svrun-wavedb/src/seams.rs`):**
   - `inspect_state`: settled historical/live 4-state reads with `has_x`, `has_z`, `xz_bit_count`, `xz_bits`, and `forced` flags.
   - `active_driver_cone`: backward dynamic causal walk preserving `SourceLoc` spans, `PacketBranchOutcome` predicates, static fallback (`StaticDriver`), and optional `WhatIfSummary` counterfactual snapshots.
   - `find_x_origin`: backward walk over planar `xz_words != 0` to the exact first `(time, delta)`, process, `XInjectionKind`, and `file:line` statement injecting `X`.
   - `query_wave_window`: transition counts, stuck-at & multi-signal `StallCondSpec` intervals, auto/explicit `FsmSpec` dwell timelines, and valid/ready `BurstSpec` summaries.
   - `diff_traces`: exact `T_div`, diverging signals, SV→SC 2-state X-guard violations (`PortMapping::is_two_state_ref`), and local causal cone at `T_div`.
3. **4-Stage AST Compaction & Fixed-Point Token Solver (`crates/svrun-wavedb/src/packet.rs`):**
   - `EvidencePacket::compact_and_finalize()` converges `token_estimate == to_json().len().div_ceil(4)` via a 4-pass fixed-point loop and applies 3 deterministic compaction stages (trimming verbose strings/bit indices, iteratively halving collections, and emergency minimal envelope fallback) to stay within `max_tokens` (default `1800`, ceiling `2000`).

## M3 — CLI, 24-Tool MCP Server & `UiBridge` Integration

- **Live & Offline `WaveDb` Construction (`src/query.rs`, `src/session.rs`):** Added `SharedWaveDbSink`, `build_wavedb`, `build_wavedb_with_event_counts`, `build_live_wavedb`, and `Simulator::wavedb()` + seam wrappers.
- **CLI & MCP (`src/main.rs`, `src/mcp.rs`, `src/ui.rs`):**
  - Added `svrun inspect`, `svrun cone`, `svrun x-origin`, `svrun wave-window`, `svrun diff-traces` (supporting `--vcd`, `--fst`, or live SV inputs and `--json`), plus `svrun diagnose` subprocess delegation to `svrun-ai`.
  - Extended `svrun mcp` (`--features mcp`) from 19 to **24** schema-versioned (`svrun.<kind>/1`) tools, wiring `sync_ui_from_evidence` and `UiBridge::focus_causal_evidence` so Evidence Packet queries automatically focus `UiState` panels, viewports, cursors, watched signals, cone highlights, and severity-tagged annotations.

## M4 — `apps/svrun-ai`: Local Ollama Companion (`publish = false`)

- **Pure-`std` HTTP/1.1 & Prompt Boundedness (`apps/svrun-ai/src/{http,ollama,prompt,router,workflows,main}.rs`):**
  - Implements an HTTP/1.1 client directly over `std::net::TcpStream` targeting `http://localhost:11434` (`SVRUN_AI_OLLAMA_URL > OLLAMA_HOST > http://localhost:11434`) with zero external HTTP/TLS/LLM-SDK dependencies.
  - `ModelRouter` queries `/api/tags` and routes `ModelRole::Fast` (`gemma3:12b` -> `gemma3:4b` -> fallback) for NL-to-`WaveDb` query planning (`nl_query_wavedb`), UI auto-focus (`populate_ui_from_nl`), and regression clustering (`cluster_triage_cases` keyed by `(causal_cone_hash, T_div_hash)`), and `ModelRole::Coder` (`qwen2.5-coder:7b` -> `qwen*` -> `gemma3*`) for cited root-cause diagnosis (`diagnose`) and SC-vs-RTL divergence triage (`triage_divergence`).
  - `BoundedPrompt` enforces `<= 2000` tokens per `svrun.evidence/1` packet and `<= 128` catalog signals (`DesignCatalogSummary`), while `verify_citations` validates model-cited `file:line` spans and signals against the supplied packets.

## M5 & M6 — Tier-5 White-Box Adversarial Hardening Learnings

Adversarial testing across Tier-5 (two challenger/reviewer iterations) surfaced and resolved subtle simulator-to-WaveDb attribution and parser edge cases:

1. **Same-Delta Sequential Overwrites & NBA-Loop Coalescing (`src/scheduler.rs`):**
   - An earlier `seen_var_attrs` / `commit_signal_write_attr_dedup` optimization suppressed attributions when an NBA loop (`for (...) q <= lut[i];`) or trailing override mutated the same signal multiple times within a timestamp, losing the true final writer's `SourceLoc`.
   - **Fix:** Removed `seen_var_attrs` / `commit_signal_write_attr_dedup`, preserving strict 1:1 chronological `on_change` + `on_write_attribution` emission in `commit_signal_write_attr` / `notify_signal_change_attr`, while coalescing *only* intra-statement `LhsTarget::Concat` parts via `dirty_vars` + `flush_dirty_vars` (blocking/subroutine writebacks) and `NbaTarget::SignalSlices` (NBA).
2. **`SharedWaveDbSink::fallback_floor` & Multi-Timestamp Isolation (`src/query.rs`):**
   - When an unattributed sample (`alloc_fallback_delta`) precedes an attributed write at the same `(signal, time)`, `fallback_floor[(signal, time)]` ensures `effective_delta = attr.delta.max(floor)` never places the attributed write chronologically behind the fallback sample, while keeping `(signal, time)` keys isolated across distinct timestamps.
3. **`MemoryTraceSink::event_attr_counts` & `build_wavedb_with_event_counts` (`src/trace.rs`, `src/query.rs`, `src/session.rs`):**
   - Multi-event `delta=0` / `delta=1` sequences on the same `(signal, time)` previously misaligned events with attributions in `build_wavedb`.
   - **Fix:** `MemoryTraceSink` records 1:1 `event_attr_counts: Vec<usize>` aligned with `events` (`SharedMemorySink::event_attr_counts_snapshot`), consumed by `SimSession::wavedb()` via `build_wavedb_with_event_counts`. When raw `build_wavedb` is called without counts, `later_delta_attrs` reserves events for multi-event later deltas accurately.
4. **Exact `(time, delta)` Matching in `find_x_origin` & `active_driver_cone` (`crates/svrun-wavedb/src/seams.rs`):**
   - When `(t, delta=0)` is attributed (`good_reset_proc`) and `(t, delta=1)` is an unattributed `X` write, matching attributions by `(time, delta)` rather than `time` alone prevents falsely blaming `good_reset_proc` for `delta=1` (`active_driver_cone` reports `"primary_or_unattributed"`).
5. **IEEE 1800 `byte` Signedness & `WaveDb::record_sample` Normalization (`crates/svrun-wavedb/src/{vcd,fst,model}.rs`):**
   - VCD `$var byte` and FST `FstVarType::SvByte` now classify as `signed = true` (matching `int`/`shortint`/`longint`), and `WaveDb::record_sample` calls `value.into_resized(width, meta.signed)` so `from_vcd_bits` samples inherit `meta.signed` consistently.
6. **`diff_traces` Diagnostic Warnings & CLI `--port` Validation (`crates/svrun-wavedb/src/seams.rs`, `src/main.rs`):**
   - `diff_traces` emits explicit `warnings` when `ref_trace` and `dut_trace` have mismatched timescale exponents (comparing raw tick timestamps without rescaling) or when a specified `clock_signal` has 0 posedges in `[t_start, t_end]`; `svrun diff-traces --port` rejects empty `REF` or `DUT` sides (`exit_code::USAGE = 2`).

## Final Verification Results (`v0.3.0`)

- **`./scripts/gate.sh` (all 6 stages green):** `fmt`, `clippy -D warnings` (13 crate/feature combos), `RUSTDOCFLAGS="-D warnings" cargo doc --workspace --no-deps --all-features`, strict module DAG & purity checks, `cargo test --workspace --all-features` (**414 passed; 0 failed; 2 `#[ignore]` live-Ollama tests**), and `cargo package --list` (`svrun` + `svrun-wavedb`).
- **`python3 scripts/eval_harness.py`:** `19/19` passed, `19/19` `CpuScalar == CpuParallel` determinism, `19/19` `insim` oracle parity (`120,018.54 deltas/sec`).
- **Live Ollama (`http://localhost:11434`, `SVRUN_AI_LIVE_OLLAMA=1`):** Both `tests/live_ollama.rs` and `tests/svrun_ai_e2e.rs::t4_app_06_live_ollama_smoke_if_enabled` passed (`2/2`) alongside `32/32` deterministic mock/unit tests in `svrun-ai`.
