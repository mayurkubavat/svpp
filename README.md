# svl

A pure modern **C++23** IEEE 1800-2023 SystemVerilog & IEEE 1666 SystemC 3.0 / TLM-2.0 simulator, clean-room SV frontend (`svl_lang`), bounded deterministic Evidence Engine (`svl_wavedb`), 25-tool stdio MCP server (`svl_mcp`), loopback-only local Ollama companion (`svl_ai`), DPI-C / VPI (`cocotb 2.1.0`) runtime, and zero-Rust cross-platform desktop workbench (`SVL.app` / `svl-studio`).

> **Status: `v0.5.0` — 100% Pure C++23 (`-std=c++23 -fno-exceptions -fno-rtti`), zero Rust, zero third-party `slang`, macOS + Linux.**

## Architecture & Libraries

Read the self-documenting walkthroughs in [`docs/internals/`](docs/internals/):

| Library / App | Path | Purpose |
| --- | --- | --- |
| **`svl_base`** | `libs/svl_base/` | `Result<T>` (`std::expected`), `Arena`, planar 4-state `Logic4`, `StateBuffer`, 128B `PartitionWriteLog`, `yyjson` `UiState` + atomic `FileMailboxUiBridge` |
| **`svl_lang`** | `libs/svl_lang/` | Clean-room IEEE 1800-2023 `SourceManager`, `Lexer`, `Preprocessor`, Table 11-2 Pratt `Parser`, `Elaborator` |
| **`svl_ir`** & **`svl_frontend`** | `libs/svl_ir/`, `libs/svl_frontend/` | Dense-indexed `SimDesign` IR, connected-component `PartitionPlan`, and AST-to-IR lowering |
| **`svl_sim`** | `libs/svl_sim/` | Stratified IEEE 1800 §4.4 kernel, Taskflow parallel wave, VCD writer, value-semantic `HvlHeap` & `KernelSnapshot` |
| **`svl_wavedb`** & **`svl_query`** | `libs/svl_wavedb/`, `libs/svl_query/` | 5 bounded `svl.evidence/1` seams (`inspect_state`, `active_driver_cone`, `find_x_origin`, `query_wave_window`, `diff_traces`), 4-stage compactor, VCD loader, `TraceIndex`, `RunWhatIf` |
| **`svl_mcp`** & **`svl_ai`** | `libs/svl_mcp/`, `libs/svl_ai/` | 25-tool stdio JSON-RPC 2.0 `svl mcp` server (zero HTTP) and isolated loopback-only local Ollama (`127.0.0.1:11434`) companion |
| **`svl_sc`**, **`svl_dpi`**, **`svl_vpi`** | `libs/svl_{sc,dpi,vpi}/` | Zero-FFI native Accellera SystemC 3.0 / TLM-2.0 lockstep co-sim, IEEE 1800 §35 DPI-C (`svdpi.h`), and §36–§38 VPI (`vpi_user.h` + `cocotb 2.1.0`) |
| **`svl`** & **`svl-studio`** | `apps/svl/`, `apps/svl-studio/` | Default CLI `svl` (`svl design.sv`, `svl mcp`, `svl -gui`) and zero-Rust native `WKWebView` / `WebKitGTK` / `--web` Studio workbench |

## Quick Start (macOS & Linux)

```bash
# Configure, build, and test Debug preset
cmake --preset dev
cmake --build --preset dev
ctest --preset dev --output-on-failure

# Build optimized Release preset (-O3)
cmake --preset release
cmake --build --preset release

# Run headless CLI simulation
./out/build/release/apps/svl/svl design.sv --backend parallel --threads 4 --vcd wave.vcd --json

# Run 25-tool stdio MCP server
./out/build/release/apps/svl/svl mcp

# Launch SVL Studio desktop GUI (or headless SSH --web mode)
./out/build/release/apps/svl/svl -gui
./out/build/release/apps/svl-studio/host/svl-studio --web --driver 7474

# Full 6-stage quality, static analysis, DAG, ASan/UBSan, TSan & Release gate
./scripts/gate.sh
```

## License

Apache License 2.0 — see [LICENSE](LICENSE).
