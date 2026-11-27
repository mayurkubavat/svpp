# svrun — Agent & Contributor Engineering Guide

Read `STATUS.md` and `docs/architecture.md` first. Update `STATUS.md` before ending any session that changes this repository.

## Mission & Scope

`svrun` is a modular, deterministic Rust simulation kernel targeting **industry-standard verification languages only**:
- **IEEE 1800-2023**: SystemVerilog RTL, gate-level/SDF, UPF, SVA, coverage, UVM 1800.2 (front end via `svlang`).
- **IEEE 1666**: SystemC 3.0, TLM-2.0, UVM-SystemC, CRAVE, FC4SC (via future optional C++17 `svrun-sc` adapter crate).
- **No bespoke Rust testbench/UVM DSL.**

## Tool+AI-First Engineering Principles

Every feature in `svrun` must be designed simultaneously for human DV engineers, the future GUI (`apps/svrun-studio`), and autonomous AI agents (`svrun mcp` / CLI `--json`):

1. **Structured, Schema-Versioned Contracts:** Every JSON/MCP payload includes `"schema": "svrun.<kind>/1"`. Never require callers to scrape free-form console text.
2. **Agent-First CLI Discipline:** Zero interactive prompts; native `--json` / `--stats-json` output; deterministic semantic exit codes (`0` ok, `1` runtime/sim failure, `2` CLI usage error, `3` compile/elaboration error, `4` unsupported SV construct, `5` time/delta limit).
3. **Self-Healing Diagnostics:** Every `SimError` exposes a stable machine code (`E_*`), optional closest-match suggestions (`did_you_mean`), and an actionable recovery hint (`suggested_action`).
4. **D17 Truthfulness (`under_ai` Tainting):** AI agents may inspect anything and test counterfactuals (`what_if`), but any session with active AI forces/deposits is explicitly tagged `"under_ai": true` and every mutating action is recorded in the replayable `ActionJournal`.
5. **Bounded Context Payloads:** Never dump unbounded traces or logs into tool replies; always paginate or bound windows (`TraceIndex`).
6. **AI-Controlled Live UI (`src/ui.rs`, Chrome-DevTools-Style):** Keep UI state (`UiState`, viewport, cursors, watched signals, highlighted causal cones, timeline annotations, interactive `UiDecision` cards) behind the zero-GUI-dep `UiBridge` trait so AI agents can drive and annotate the live GUI while humans observe and resolve decisions via clicks or prompts.

## Architectural Invariants (Enforced by `scripts/gate.sh`)

1. **Strict Acyclic Module DAG (Extraction-Ready):**
   ```text
   error (zero deps)
   value (zero internal deps; flat planar u32 StateBuffer + 128B PartitionWriteLog)
     └── ir (depends only on: value; zero svlang dep)
           ├── partition (depends only on: ir)
           ├── frontend  (ONLY module allowed to import `svlang`)
           ├── trace     (TraceSink trait, VcdSink, MemoryTraceSink)
           ├── backend   (ExecutionBackend: CpuScalar, CpuParallel, Gpu seam)
           └── scheduler (IEEE 1800 §4.4 wheel + PhaseHook for IEEE 1666)
                 ├── debug  (DebugSession trait)
                 ├── query  (TraceIndex, why_changed/why_x, what_if, ActionJournal)
                 ├── session (SimOptions, Simulator, SimStats — zero globals)
                 └── mcp    (feature `mcp`: JSON-RPC 2.0 MCP server)
   ```
   - **Never** import `svlang` outside `src/frontend.rs`.
   - **Never** add internal `crate::` imports to `src/value.rs` or `src/error.rs`.
   - **Never** add process-global or thread-local mutable state.
2. **Apple Silicon M5 Max & Accelerator Seams:**
   - Keep `StateBuffer` backed by flat contiguous planar `u32` arenas (`val_words`, `xz_words`, `force_*`) for zero-copy Metal `MTLStorageModeShared` and `svrun-sc` C++17 bindings.
   - Keep `PartitionWriteLog` aligned to 128 bytes (`#[repr(align(128))]`).
   - Every parallel optimization must prove **bit-exact parity** between `CpuScalar` and `CpuParallel`.
3. **Preserved IEEE 1666 (`svrun-sc`) Seams:**
   - Keep `StateBuffer::has_unknown` / `force` / `deposit` / `release` planes intact.
   - Keep `Kernel` `PhaseHook` aligned with IEEE 1800 §4.4 ↔ IEEE 1666 phase boundaries.
4. **Monorepo vs. `crates.io`:**
   - Keep `apps/`, `benchmarks/`, `docs/`, `research/`, `scripts/`, `testdata/`, `AGENTS.md`, `CLAUDE.md`, and `STATUS.md` in `Cargo.toml`'s `exclude` list.
   - Keep optional heavy dependencies (`parallel` → `rayon`, `mcp` → `serde`/`serde_json`, future `fst`, `gpu-*`) strictly feature-gated.

## Documentation & Lint Rules

- `unsafe_code = "forbid"`, `missing_docs = "warn"`, `clippy::pedantic`, `unwrap_used`/`expect_used`/`panic` denied in library code (tests exempt via `clippy.toml`).
- Cite IEEE 1800-2023 (or IEEE 1666) sections (e.g., `§4.4`, `§9.4.2`) in doc comments and regression tests for non-obvious semantics.
- Every public item must carry rustdoc comments; `RUSTDOCFLAGS="-D warnings" cargo doc --no-deps --all-features` must stay clean.

## Obsidian Development Logs & Learnings (`research/`)

Maintain Obsidian-compatible Markdown notes inside `research/` (excluded from `crates.io`, tracked in git) so every engineering milestone compounds institutional knowledge for both humans and future AI agents:

- **Index:** Keep `research/README.md` updated with `[[wikilinks]]` to every log and learning note.
- **Per-phase / per-topic notes:** Name files `YYYY-MM-DD-<slug>.md` (development logs) or `<topic>.md` (evergreen technical notes) with YAML frontmatter:
  ```yaml
  ---
  date: YYYY-MM-DD
  milestone: v0.2.0
  tags: [svrun, devlog, ieee1800]
  status: active
  ---
  ```
- **What to log:** Architectural decisions and trade-offs, IEEE 1800-2023 / IEEE 1666 edge-case learnings, bugs surfaced by `scripts/eval_harness.py` or differential oracles, M5 Max performance measurements, and AI/MCP/UI ergonomics findings.
- **Cross-link** related notes with Obsidian `[[wikilinks]]` and cite exact source files/LRM sections.

## Verification Command ("Done" Means Green)

```bash
./scripts/gate.sh
```

`gate.sh` checks: `cargo fmt --check`, `cargo clippy --all-targets` (default + `--all-features`, `-D warnings`), `cargo doc -D warnings`, module DAG import boundaries, `cargo test` (default + `--all-features`), and `cargo package --list`.
