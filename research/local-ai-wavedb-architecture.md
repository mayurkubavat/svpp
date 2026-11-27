---
date: 2026-11-27
milestone: v0.3.0
tags: [svrun, architecture, wavedb, local-ai, ollama, gemma, qwen, m5-max, evidence-packets]
status: implemented
---

# Deterministic Evidence Packets (`svrun-wavedb`) & Optional Local-AI Layer (`apps/svrun-ai`)

Back to [[README]]. Builds on [[2026-11-26-v0.1-and-phase2a-foundation]] and [[2026-11-27-phase2b-v02-language-and-fst]].

## Architectural Principle

- `svrun` core and `svrun-wavedb` remain **100% deterministic, zero-HTTP, and zero-LLM-SDK**.
- Raw multi-GB VCD/FST dumps or large RTL files are **never** fed directly into LLMs.
- Deterministic Rust seams distill simulation/trace state into compact, `file:line`-cited **JSON Evidence Packets (~500–2,000 tokens, `schema: svrun.evidence/1`)**.
- An optional `publish = false` companion (`apps/svrun-ai`) talks to local **Ollama (`localhost:11434`) / MLX / OpenAI-compatible** servers running **Gemma 3 (4B/12B/27B)** and **Qwen Coder (7B/14B/32B)** on Apple M5 Max UMA (zero API cost, zero IP egress).

## Five Deterministic Evidence Seams (`svrun-wavedb`, `v0.3.0`)

1. `inspect_state(scope_or_glob, time)` — historical/live `StateBuffer` & `WaveDb` reads with explicit 4-state `X`/`Z` flags.
2. `active_driver_cone(signal, time, max_depth)` — dynamic backward causality chain with preserved `svlang` `file:line` (`Loc`) spans and evaluated branch conditions, paired with `what_if` snapshot verification.
3. `find_x_origin(signal, time)` — backward walk over planar `xz_words != 0` to the exact first cycle and statement that injected `X`.
4. `query_wave_window(signals, t_start, t_end)` — transition counts, stuck-at/stall intervals (`cond` held ≥ N cycles), FSM timelines, and protocol bursts over FST/VCD/live storage.
5. `diff_traces(ref_trace, dut_trace, mapping)` — exact first-divergence timestamp `T_div`, diverging signals, SV→SC 2-state X-guard violations, and local causal cone at `T_div` (directly serving Rung 3 SC↔RTL co-sim).

## Local Model Routing on M5 Max UMA (`apps/svrun-ai`)

- **Gemma 3 (4B/12B/27B):** NL → deterministic `WaveDb` queries; auto-selecting 12–20 causal signals + `[t_start, t_end]` zoom window into `UiBridge`; execution phase summaries; bulk regression clustering by `(causal_cone_hash, T_div_hash)` into ~200-word cited briefs for frontier MCP agents (`v0.4.0`).
- **Qwen Coder (7B/14B/32B):** `svrun diagnose` cited RTL/SystemC root-cause explanation (optionally verified via `what_if` snapshot + `force`) and SC-vs-RTL divergence triage (RTL bug vs. SC abstraction/latency vs. 2-state X-coercion leak vs. delta-cycle race).
