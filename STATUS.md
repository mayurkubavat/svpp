# STATUS — svrun

> Private GitHub repository (`https://github.com/mayurkubavat/svrun`; local clone `~/Silicon/git/svrun`, symlinked at `~/Silicon/active/svrun`). Update before ending a session.

## Architectural Scope & Strategy

- **Standards-only verification surface (no bespoke Rust TB/UVM DSL):** `svrun` targets standard **IEEE 1800-2023 (SystemVerilog / UVM)** and **IEEE 1666 (SystemC 3.0 / UVM-SystemC / TLM-2.0 / CRAVE / FC4SC)** inside one unified, deterministic Rust simulation kernel, integrated with `svlang`, `svcc`, and `InFormal`.
- **4-Rung SystemC ↔ RTL ↔ SV/UVM Proof Bar** (see `docs/architecture.md` for full contract and seams):
  1. **Rung 1 (Static Contract):** `svlang` + `svcc` verify pin, bit-width, signedness, 2-state-vs-4-state, clock, and reset parity between SV RTL and SystemC `SC_MODULE`/TLM headers.
  2. **Rung 2 (Formal Equivalence):** `svcc` (`rtl-prove`/`prove-sec`) + `InFormal` (`check_sec`) prove functional/C2RTL equivalence and emit explicit `NOT COVERED` boundaries (multi-clock, async reset, delta-cycle races, 4-state X/Z, UPF).
  3. **Rung 3 (Lockstep Dual-DUT Co-Sim in `svrun`):** Run the SystemC model and SV RTL side by side inside `svrun`'s unified scheduler under the *same* testbench (SV-UVM or UVM-SystemC/CRAVE/FC4SC) to close every formal `NOT COVERED` boundary.
  4. **Rung 4 (Cross-Language TB & Coverage Parity):** Support Swap-the-DUT (UVM-SystemC/CRAVE/FC4SC TB on SC model vs. SV RTL) and Swap-the-TB (SV-UVM vs. UVM-SystemC/CRAVE/FC4SC on the same RTL), unifying **FC4SC + SV covergroups + SVA + RTL code coverage** and comparing CRAVE vs. SV CRV closure.

## Current Milestone

**`v0.3.0` (Phase 3A Deterministic Evidence Engine `svrun-wavedb` + `apps/svrun-ai` Local Ollama Companion, Milestones M1–M6) is complete on `main`** (`svrun` `0.3.0`, `crates/svrun-wavedb` `0.3.0`, `apps/svrun-ai` `0.3.0` with `publish = false`, `rust-version = "1.85"`, `svlang = "0.6.2"` from `crates.io`; `crates.io` publish intentionally deferred).

### Phase 3A & `apps/svrun-ai` Capabilities (`v0.3.0`, M1–M6)

- **M1 — `svrun::ir` `Loc` Spans & Runtime Attribution (`src/ir.rs`, `src/frontend.rs`, `src/value.rs`, `src/backend.rs`, `src/scheduler.rs`, `src/trace.rs`):**
  - Added `SimDesign::files: Vec<String>`, `SourceLoc { file, line, column, expansion }`, `StmtId`, `BranchKind::{If, Case, Ternary}`, and `StmtMeta` in `src/ir.rs` (zero `svlang` dep).
  - Lowered `svlang::Locator` source spans and evaluated/taken branch predicate metadata across scopes, signals, arrays, subroutines, processes, `Stmt::{If, Case, Assign}`, and `SimExpr::Cond` in `src/frontend.rs`.
  - Propagated deterministic write and branch attribution (`StagedLoc`, `StagedBranch`, `BranchDecision`, `WriteAttribution`, `TraceSink::wants_attribution`, `TraceSink::on_write_attribution`) across `CpuScalar` and `CpuParallel` (`PartitionWriteLog`) with bit-exact parity.
- **M2 — `crates/svrun-wavedb` Crate & 5 Deterministic Evidence Seams (`crates/svrun-wavedb/*`):**
  - Standalone workspace crate (`version = "0.3.0"`, `unsafe_code = "forbid"`, `missing_docs = "warn"`, `clippy::pedantic -D warnings`, zero `svrun`/`svlang`/HTTP/LLM-SDK dependencies).
  - Features: `default = []` (pure `std`), `fst = ["dep:fst-reader"]`, `serde = ["dep:serde_json"]`.
  - Implemented planar 4-state `WaveValue` matching `StateBuffer`, pure-Rust IEEE 1364/1800 VCD reader (`WaveDb::from_vcd_str`, `WaveDb::from_vcd_file`), hardened feature-gated FST reader (`WaveDb::from_fst_file`, `WaveDb::from_fst_reader` with cumulative allocation caps and CRC/varint bounds checks), and 4-stage AST compaction + fixed-point `token_estimate` solver (`schema: "svrun.evidence/1"`, bounded ~500–2,000 tokens, default `1800`).
  - Implemented all 5 `svrun.evidence/1` seams (`crates/svrun-wavedb/src/seams.rs`):
    1. `inspect_state(scope_or_glob, time, max_signals)` — historical/live 4-state `WaveDb`/`StateBuffer` read with explicit `has_x`/`has_z`/`xz_bit_count`/`xz_bits`/`forced` flags.
    2. `active_driver_cone(signal, time, max_depth, what_if)` — dynamic backward causality chain with `file:line` spans, `PacketBranchOutcome` predicates, static fallback, and optional `WhatIfSummary` attachment.
    3. `find_x_origin(signal, time)` — backward walk over planar `xz_words != 0` to the exact first cycle, delta, process, `XInjectionKind`, and `file:line` statement injecting `X`.
    4. `query_wave_window(signals, t_start, t_end, options)` — transition counts, stuck-at & multi-signal condition stalls (`StallCondSpec`), auto/explicit FSM dwell timelines (`FsmSpec`), and valid/ready protocol bursts (`BurstSpec`).
    5. `diff_traces(ref_trace, dut_trace, mapping)` — exact first-divergence timestamp `T_div`, diverging signals, SV→SC 2-state X-guard violations (`is_two_state_ref`), local causal cone at `T_div`, and timescale/0-posedge diagnostic warnings.
- **M3 — `svrun` CLI, MCP, `UiBridge` & Workspace Integration (`src/query.rs`, `src/session.rs`, `src/ui.rs`, `src/mcp.rs`, `src/main.rs`, `src/lib.rs`, `scripts/gate.sh`):**
  - Added `SharedWaveDbSink`, `build_wavedb`, `build_wavedb_with_event_counts`, `build_live_wavedb`, `sync_ui_from_evidence`, and `UiBridge::focus_causal_evidence` + `UiCommand::SetWatchedSignals`, plus `Simulator::{wavedb, inspect_state, active_driver_cone, find_x_origin, query_wave_window}` (and `*_with_budget` variants).
  - Exposed CLI subcommands `svrun inspect`, `svrun cone`, `svrun x-origin`, `svrun wave-window`, `svrun diff-traces` (emitting `svrun.evidence/1` JSON via `--json`) and `svrun diagnose` (subprocess delegation to `svrun-ai`).
  - Extended `svrun mcp` (`--features mcp`) from 19 to **24** schema-versioned (`svrun.<kind>/1`) JSON-RPC 2.0 tools by adding `inspect_state`, `active_driver_cone`, `find_x_origin`, `query_wave_window`, and `diff_traces`.
- **M4 — `apps/svrun-ai` Local Ollama Companion (`apps/svrun-ai/*`, `publish = false`):**
  - Pure-`std` HTTP/1.1 client over `std::net::TcpStream` (`src/http.rs`, `src/ollama.rs`) targeting local Ollama (`localhost:11434`, zero external HTTP/LLM-SDK crates; `svrun` and `svrun-wavedb` retain zero HTTP/LLM dependencies).
  - `ModelRouter` (`src/router.rs`) with `/api/tags` discovery and fallback across `ModelRole::Fast` (`gemma3:12b` -> `gemma3:4b` -> installed) and `ModelRole::Coder` (`qwen2.5-coder:7b` -> `qwen*` -> `gemma3*`).
  - `BoundedPrompt` + `verify_citations` (`src/prompt.rs`) enforcing `<= 2000` tokens per packet and `<= 128` catalog signals (never sending raw VCD/FST or full RTL).
  - Workflows (`src/workflows.rs`, `src/main.rs`): `diagnose` (`svrun.ai_diagnose/1`), `nl_query_wavedb` (`svrun.ai_query/1`), `populate_ui_from_nl` (`svrun.ui_state/1`), `triage_divergence` (`svrun.ai_triage/1`), and `cluster_triage_cases` (`ClusterKey` over `(causal_cone_hash, T_div_hash)`), exposed via `svrun-ai {diagnose, query, triage, ui-focus}`.
- **M5 & M6 — Opaque-Box E2E Suite (Tiers 1–4) & Tier-5 Adversarial Hardening:**
  - `128` opaque-box `TEST_PLAN` requirement IDs (`130` `#[test]` functions across `wavedb_evidence_e2e`, `v03_evidence_e2e`, `v03_mcp_evidence_e2e`, `svrun_ai_e2e`) covering Tiers 1–4 across all features.
  - Tier-5 white-box adversarial hardening resolved sequential same-delta blocking overwrites, NBA loop + trailing override coalescing (`dirty_vars` / `NbaTarget::SignalSlices` replacing `seen_var_attrs`), `SharedWaveDbSink::fallback_floor` multi-timestamp isolation, `MemoryTraceSink::event_attr_counts` + `build_wavedb_with_event_counts` + `later_delta_attrs` event-to-attribution alignment, exact `(time, delta)` attribution matching in `find_x_origin`/`active_driver_cone`, IEEE 1800 `byte` signedness in VCD/FST (`WaveDb::record_sample` normalization), `diff_traces` timescale/0-posedge warnings, and `svrun diff-traces --port` empty `REF`/`DUT` validation.

### Verification Summary (`v0.3.0`)

- **`./scripts/gate.sh` (all 6 stages green):**
  - `[1/6]` `cargo fmt --all -- --check`: **PASS**
  - `[2/6]` `cargo clippy --all-targets -- -D warnings` (`svrun` x5 features, `svrun-wavedb` x4 features, `svrun-ai` x3 features, `--workspace --all-targets --all-features`): **PASS** (`0` warnings)
  - `[3/6]` `RUSTDOCFLAGS="-D warnings" cargo doc --workspace --no-deps --all-features`: **PASS** (`0` warnings)
  - `[4/6]` Strict module DAG & purity boundaries (zero non-`frontend` `svlang`, zero `crate::` in `error`/`value`/`ui`, `ir` depends only on `value`, `query` free of `svlang`/`frontend`/`session`/`mcp`, `svrun-wavedb` free of `svrun`/`svlang`, zero HTTP/LLM in `svrun` & `svrun-wavedb`): **PASS**
  - `[5/6]` `cargo test` workspace feature matrix (**0 failures**):
    - `svrun` (`default`): `49` lib + `6` `e2e` + `4` `v02_agent_mcp` + `106` `v02_language` + `15` `v03_attribution` + `49` `v03_evidence_e2e` + `5` `v03_integration` + `1` doctest = **`235 passed; 0 failed`**
    - `svrun --features parallel`: `49` lib + `7` `e2e` + `4` `v02_agent_mcp` + `111` `v02_language` + `16` `v03_attribution` + `52` `v03_evidence_e2e` + `6` `v03_integration` + `1` doctest = **`246 passed; 0 failed`**
    - `svrun --features mcp`: `49` lib + `6` `e2e` + `5` `v02_agent_mcp` + `106` `v02_language` + `15` `v03_attribution` + `49` `v03_evidence_e2e` + `7` `v03_integration` + `7` `v03_mcp_evidence_e2e` + `1` doctest = **`245 passed; 0 failed`**
    - `svrun --features fst`: `58` lib + `6` `e2e` + `4` `v02_agent_mcp` + `117` `v02_language` + `16` `v03_attribution` + `50` `v03_evidence_e2e` + `5` `v03_integration` + `1` doctest = **`257 passed; 0 failed`**
    - `svrun --all-features`: `58` lib + `7` `e2e` + `5` `v02_agent_mcp` + `124` `v02_language` + `17` `v03_attribution` + `54` `v03_evidence_e2e` + `8` `v03_integration` + `7` `v03_mcp_evidence_e2e` + `1` doctest = **`281 passed; 0 failed`**
    - `svrun-wavedb` (`default`): `11` lib + `15` `vcd_and_live` + `56` `wavedb_evidence_e2e` = **`82 passed; 0 failed`**
    - `svrun-wavedb --features fst`: `13` lib + `11` `fst_seams` + `15` `vcd_and_live` + `59` `wavedb_evidence_e2e` = **`98 passed; 0 failed`**
    - `svrun-wavedb --features serde`: `11` lib + `2` `serde_parity` + `15` `vcd_and_live` + `57` `wavedb_evidence_e2e` = **`85 passed; 0 failed`**
    - `svrun-wavedb --all-features`: `13` lib + `11` `fst_seams` + `2` `serde_parity` + `15` `vcd_and_live` + `60` `wavedb_evidence_e2e` = **`101 passed; 0 failed`**
    - `svrun-ai` (`default`, `--features fst`, `--all-features`): `8` lib + `9` `mock_ollama` + `15` `svrun_ai_e2e` = **`32 passed; 0 failed; 2 ignored`** (deterministic mock Ollama)
    - `--workspace --all-features`: **`414 passed; 0 failed; 2 ignored`**
  - `[6/6]` `cargo package --list --allow-dirty` (`svrun` and `svrun-wavedb`): **PASS**
- **`python3 scripts/eval_harness.py` (vs. local `insim` oracle):** `19/19` passed, `19/19` `CpuScalar == CpuParallel` determinism, `19/19` `oracle_matched` (`120,018.54 deltas/sec`), `0` warnings.
- **Live Ollama verification (`http://localhost:11434`, `SVRUN_AI_LIVE_OLLAMA=1`):** Both `#[ignore]` integration tests (`tests/live_ollama.rs` and `tests/svrun_ai_e2e.rs::t4_app_06_live_ollama_smoke_if_enabled`) passed (`2/2`) against installed local models (`gemma3:4b`, `gemma3:12b`, `qwen2.5vl:7b`).

### Prior Foundations (`v0.1.0` – `v0.2.0`)
- **Phase 2A (`v0.2.0-phase2a`):** Clean-room kernel on `svlang`, `StateBuffer` `force`/`deposit`/`release` planes, `KernelSnapshot`, `PhaseHook`, `TraceIndex`, `why_changed`/`why_x`, zero-side-effect `what_if`, `ActionJournal`, `UiBridge` / `HeadlessUiBridge` (`src/ui.rs`), initial 19-tool `svrun mcp`, semantic CLI exit codes `0..5`, and `scripts/eval_harness.py`.
- **Phase 2B (`v0.2.0`):** Multi-module `inout` & `wire`/`tri`/`tri0`/`tri1` + `bufif*`/`notif*` + `pullup`/`pulldown`, combinational `function` & procedural `task` calls (`automatic` vs. `static`, hierarchical `CallExpr`), packed `struct` members/`'{...}`, fixed unpacked arrays + `$readmemh`/`$readmemb`, and optional `--features fst` (`fst-writer`) sink with `t=0` section-0 frame patching.

## Next Milestones

- `v0.3.x` / `v0.4.0`:
  - **Optional `svrun-sc` C++17 adapter crate:** SystemC 3.0 `SC_MODULE` / TLM-2.0 phase interleaving, zero-copy `StateBuffer` bindings, automatic SV→SC `xz_words != 0` boundary guards, Rung 3 lockstep SC↔RTL dual-DUT co-sim feeding `svrun-wavedb::diff_traces`.
  - **Dynamic SV/HVL foundation:** `class`, queues/dynamic/assoc arrays, `fork..join`, events/semaphores/mailboxes, interfaces, clocking blocks.
  - **Unified verification & coverage engine:** Constrained randomization CSP solver + Annex N `$random`, covergroups/crosses + RTL code coverage DB + normalized **FC4SC** / SV coverage parity export for Rung 4, concurrent SVA via `svlang::SvaBinder` & `$assertcontrol`.
- `v0.5.0`: DPI-C, IEEE 1800 VPI + `cocotb` runner, gate-level UDPs/strengths/`specify`/SDF, IEEE 1801 UPF power-aware sim (closing PA formal boundaries in Rung 3), `gpu-wgpu` / macOS M5 Max `gpu-metal` dataflow offload, and live `apps/svrun-studio` GUI (`publish = false`, AG-UI + HITL interrupts + AccessKit/Tauri).
- `v0.6.0+`: Bytecode VM + Cranelift JIT/AOT, 2-state fast path, warm design cache, save/restore checkpoints, and full UVM 1800.2 regression parity.
