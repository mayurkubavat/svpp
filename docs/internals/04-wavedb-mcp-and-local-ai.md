# 04 — Evidence Engine (`svl_wavedb`), Query (`svl_query`), MCP (`svl_mcp`) & Local AI (`svl_ai`)

> **Source files:**
> - [`libs/svl_wavedb/include/svl/wavedb/wavedb.hpp`](../../libs/svl_wavedb/include/svl/wavedb/wavedb.hpp) & [`libs/svl_wavedb/src/wavedb.cpp`](../../libs/svl_wavedb/src/wavedb.cpp)
> - [`libs/svl_query/include/svl/query/query.hpp`](../../libs/svl_query/include/svl/query/query.hpp) & [`libs/svl_query/src/query.cpp`](../../libs/svl_query/src/query.cpp)
> - [`libs/svl_mcp/include/svl/mcp/server.hpp`](../../libs/svl_mcp/include/svl/mcp/server.hpp) & [`libs/svl_mcp/src/server.cpp`](../../libs/svl_mcp/src/server.cpp)
> - [`libs/svl_ai/include/svl/ai/ollama.hpp`](../../libs/svl_ai/include/svl/ai/ollama.hpp) & [`libs/svl_ai/src/ollama.cpp`](../../libs/svl_ai/src/ollama.cpp)

---

## 1. Strict Purity & Acyclic DAG

```
svl_base ──▶ svl_ir ──▶ svl_sim ──▶ svl_wavedb ──▶ svl_query ──▶ svl_mcp   (ZERO HTTP / ZERO sockets!)
                                        │
                                        └──────────▶ svl_ai                (ISOLATED loopback-only POSIX HTTP -> 127.0.0.1:11434)
```

`scripts/gate.sh` Stage 4 statically enforces that `svl_base`, `svl_lang`, `svl_ir`, `svl_frontend`, `svl_sim`, `svl_wavedb`, `svl_query`, and `svl_mcp` contain **zero** socket/HTTP headers (`sys/socket.h`, `curl`, `httplib`, etc.).

---

## 2. The Five Bounded `svl.evidence/1` Seams

`WaveDbRecorder` attaches to `Kernel::SetPhaseHook(...)` and records every value change alongside its driving `ProcessId` and delta index. `WaveDb` also ingests offline IEEE 1364 `.vcd` files via `WaveDb::LoadVcd`.

Every seam emits an `EvidencePacket` serialized via zero-exception `yyjson` with a **4-stage byte-budget compactor** (`ToJson(budget_bytes)`):

| Seam | Method | Purpose |
|------|--------|---------|
| 1 | `InspectState(time, glob)` | Snapshot of matching signals with X/Z bit counts & bit indices |
| 2 | `ActiveDriverCone(sig, time, depth)` | BFS backward causal cone through `driver` `ProcessId` → `read_signals` + `SourceLoc` |
| 3 | `FindXOrigin(sig, time, depth)` | Traces earliest X entry upstream to root-cause signal & `file:line` |
| 4 | `QueryWaveWindow(glob, t0, t1)` | Bounded transition streams with per-signal transition counts |
| 5 | `DiffTraces(lhs, rhs, glob)` | First divergence timestamp `t_div` (`x_mismatch` / `value_mismatch` / `missing_signal`) |

---

## 3. Speculative `what_if`, Stdio MCP & Local Ollama

- **`svl_query::RunWhatIf`** runs a baseline and mutated `Kernel` side-by-side (optionally seeded from a `KernelSnapshot`) and returns exact `SignalDiff`s + stdout diff without mutating the live session.
- **`svl_mcp::McpServer`** exposes all 25 interactive simulation, evidence, and Studio UI tools over newline-delimited stdio JSON-RPC 2.0 (`svl mcp [--ui-bridge-dir <dir>]`), connecting to a running `SVL.app` via `FileMailboxUiBridge`.
- **`svl_ai::OllamaClient`** strictly enforces `ValidateLoopback()` (`127.0.0.1` / `localhost` only — zero cloud exfiltration) over portable POSIX TCP sockets, routes `kFast` (`gemma3:12b`) and `kCoder` (`qwen2.5-coder:7b`) with `/api/tags` fallback, and grounds every diagnosis in a bounded `svl.evidence/1` packet.
