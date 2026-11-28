---
date: 2026-11-27
milestone: cpp23-c4
tags: [svl, cpp23, wavedb, evidence, query, mcp, ollama, local-ai]
status: completed
---

# C++23 Migration Milestone C4 — WaveDb, Query, MCP & Local Ollama

Part of the zero-Rust C++23 rewrite on branch `cpp-rewrite` (builds on [[2026-11-27-cpp23-c3-sim-only-hvl]] and parallels [[2026-11-27-v03-wavedb-and-local-ai]] and [[2026-11-27-mcp-live-studio-bridge]]).

## Summary

Implemented four modular C++23 (`-fno-exceptions -fno-rtti`) libraries and wired `svl mcp` into the unified CLI:

1. **`libs/svl_wavedb` (zero HTTP / zero `svl_lang`):**
   - Live `WaveDbRecorder` (`svl::sim::PhaseHook`) + offline IEEE 1364 `WaveDb::LoadVcd`.
   - All five bounded `svl.evidence/1` seams (`InspectState`, `ActiveDriverCone`, `FindXOrigin`, `QueryWaveWindow`, `DiffTraces`) + 4-stage `yyjson` byte-budget compaction.
2. **`libs/svl_query` (zero HTTP / zero `svl_lang`):**
   - `TraceIndex` (`FindEdge`, `FindFirstX`), speculative `RunWhatIf` over `KernelSnapshot`, `ActionJournal` JSON export, and `SyncUiFromEvidence`.
3. **`libs/svl_mcp` (zero HTTP / zero sockets):**
   - Complete 25-tool stdio JSON-RPC 2.0 MCP server (`svl mcp [--ui-bridge-dir <dir>]`) integrating `FileMailboxUiBridge` HITL decision flows (`ui_propose_decision`, `ui_resolve_decision`, `ui_wait_decision`).
4. **`libs/svl_ai` (isolated loopback-only companion):**
   - Portable POSIX TCP HTTP/1.1 client strictly enforcing `127.0.0.1` / `localhost` (zero `libcurl`/OpenSSL), `ModelRouter` (`gemma3:12b` / `qwen2.5-coder:7b` with `/api/tags` fallback), and `AiCompanion::DiagnoseFromEvidence` / `TriageDivergence`.

## Verification

- `./scripts/gate.sh` — all 6 stages passed (26/26 GoogleTests across `dev`, `asan-ubsan`, `tsan`, `release`; zero `clang-tidy` warnings; strict DAG & zero-HTTP core boundary verified).
- Internals walkthrough: [`docs/internals/04-wavedb-mcp-and-local-ai.md`](../docs/internals/04-wavedb-mcp-and-local-ai.md).
