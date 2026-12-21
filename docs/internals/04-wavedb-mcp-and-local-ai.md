# 04 — Evidence Engine (`svpp_wavedb`), Query (`svpp_query`), 34-Tool MCP (`svpp_mcp`) & Local AI (`svpp_ai`)

> **Source files:**
> - [`libs/svpp_wavedb/include/svpp/wavedb/wavedb.hpp`](../../libs/svpp_wavedb/include/svpp/wavedb/wavedb.hpp), [`fst.hpp`](../../libs/svpp_wavedb/include/svpp/wavedb/fst.hpp), [`wavedb.cpp`](../../libs/svpp_wavedb/src/wavedb.cpp), [`wavedb_evidence.cpp`](../../libs/svpp_wavedb/src/wavedb_evidence.cpp), [`fst_reader.cpp`](../../libs/svpp_wavedb/src/fst_reader.cpp), [`fst_writer.cpp`](../../libs/svpp_wavedb/src/fst_writer.cpp)
> - [`libs/svpp_query/include/svpp/query/query.hpp`](../../libs/svpp_query/include/svpp/query/query.hpp) & [`query.cpp`](../../libs/svpp_query/src/query.cpp)
> - [`libs/svpp_mcp/include/svpp/mcp/server.hpp`](../../libs/svpp_mcp/include/svpp/mcp/server.hpp), [`server.cpp`](../../libs/svpp_mcp/src/server.cpp), [`server_tools.cpp`](../../libs/svpp_mcp/src/server_tools.cpp)
> - [`libs/svpp_ai/include/svpp/ai/ollama.hpp`](../../libs/svpp_ai/include/svpp/ai/ollama.hpp), [`chat_session.hpp`](../../libs/svpp_ai/include/svpp/ai/chat_session.hpp), [`ollama_http.cpp`](../../libs/svpp_ai/src/ollama_http.cpp), [`ollama_models.cpp`](../../libs/svpp_ai/src/ollama_models.cpp), [`ollama_generate.cpp`](../../libs/svpp_ai/src/ollama_generate.cpp), [`ollama_chat.cpp`](../../libs/svpp_ai/src/ollama_chat.cpp), [`chat_session.cpp`](../../libs/svpp_ai/src/chat_session.cpp)

---

## 1. Strict Purity & Acyclic DAG

```text
svpp_base ──▶ svpp_ir ──▶ svpp_sim ──▶ svpp_wavedb ──▶ svpp_query ──▶ svpp_mcp   (ZERO HTTP / ZERO sockets)
                                           │
                                           └──────────▶ svpp_ai                  (ISOLATED loopback POSIX HTTP -> 127.0.0.1:11434)
```

`scripts/gate.sh` Stage 4 enforces that `svpp_base`, `svpp_ir`, `svpp_frontend`, `svpp_sim`, `svpp_wavedb`, `svpp_query`, `svpp_mcp`, `svpp_sc`, `svpp_dpi`, `svpp_vpi`, and `svpp_sdk` include zero socket, HTTP, or LLM headers.

---

## 2. VCD / FST Storage & The Five Bounded `svpp.evidence/1` Seams

`WaveDbRecorder` attaches to `Kernel::SetPhaseHook(...)` to capture value transitions alongside driving `ProcessId`, `StmtId`, delta index, and branch decisions. `WaveDb` also loads and writes both IEEE 1364 `.vcd` and compressed binary `.fst` traces (`WaveDb::LoadVcd`, `WaveDb::LoadFst`, `FstWriter`, `FstRecorder`).

Every evidence seam emits an `EvidencePacket` serialized via zero-exception `yyjson` through a **4-stage byte-budget compactor** (`ToJson(budget_bytes)`):

| Seam | Method | Purpose |
| ---: | :--- | :--- |
| 1 | `InspectState(time, glob)` | Snapshot of matching signals with 4-state `X`/`Z` bit counts, bit indices, and active force masks |
| 2 | `ActiveDriverCone(sig, time, depth)` | Backward causal cone through driving `ProcessId` → `read_signals`, branch predicates, and `SourceLoc` |
| 3 | `FindXOrigin(sig, time, depth)` | Walks earliest `X` entry upstream to root-cause signal, UPF power-domain event (when enabled), and `file:line` |
| 4 | `QueryWaveWindow(glob, t0, t1)` | Bounded transition streams with transition counts, stall checks, FSM timelines, and protocol bursts |
| 5 | `DiffTraces(lhs, rhs, glob)` | First divergence timestamp `t_div` (`x_mismatch` / `value_mismatch` / `missing_signal`) and local causal cone |

---

## 3. Speculative `what_if`, 34-Tool Stdio MCP & Isolated Local Ollama

- **`svpp_query::RunWhatIf` & `TraceIndex`:** Runs a baseline and mutated `Kernel` side-by-side from a `KernelSnapshot` to return exact `SignalDiff`s and stdout diffs without mutating the active session, plus indexed edge/first-X queries and `SyncUiFromEvidence`.
- **`svpp_mcp::McpServer` (34 Frozen Tools):** Exposes 34 locked JSON-RPC 2.0 tools over stdio (`sv++ mcp [--ui-bridge-dir <dir>]`, documented in [`docs/api/mcp-tools-v1.md`](../api/mcp-tools-v1.md)): session lifecycle, simulation control/force/deposit/breakpoints, hierarchy/signal inspection, all 5 `svpp.evidence/1` seams, `why_changed`, `why_x`, `what_if`, `journal_export`, `wave_write_fst`, `coverage_summary`, `unsat_diagnostics`, `power_summary`, and live workbench UI controls (`ui_snapshot`, `ui_control`, `ui_wave_diagram`, `ui_propose_decision`, `ui_wait_decision`, `ui_resolve_decision`).
- **`svpp_ai::OllamaClient` & `ChatSession`:** Enforces `ValidateLoopback()` (`127.0.0.1` / `localhost` only) over portable POSIX sockets, routes fast and coder models via `/api/tags`, executes bounded tool calls grounded in `svpp.evidence/1` packets, and remains inactive unless the user explicitly invokes `sv++ diagnose` or toggles `svAgent` on.

## Next Layer

Continue to [05 — Co-Simulation (SystemC, SystemC-AMS, DPI-C, VPI) & Frozen v1 SDK](05-cosim-systemc-dpi-vpi.md).
