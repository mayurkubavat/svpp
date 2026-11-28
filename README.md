# sv++ (`svpp`)

A pure modern **C++23** IEEE 1800-2023 SystemVerilog, IEEE 1666 SystemC 3.0 / TLM-2.0, and IEEE 1801 UPF 3.1 simulator: clean-room SV frontend (`svpp_lang`), bounded deterministic Evidence Engine (`svpp_wavedb`), 28-tool stdio MCP server (`svpp_mcp`), loopback-only local Ollama companion (`svpp_ai`), DPI-C / VPI (`cocotb 2.1.0`) runtime, optional Accellera leaf adapters (`CRAVE`, `FC4SC`, `systemc-lp`), and zero-Rust cross-platform desktop workbench (`SV++.app` / `svpp-studio`) with an Apple Calendar–inspired swappable theme engine.

> **Status: `v0.8.0` — 100% Pure C++23 (`-std=c++23 -fno-exceptions -fno-rtti` core), zero Rust, zero third-party `slang`, modular <=1,200 LOC C++23 TUs, macOS + Linux.**

## Architecture & Libraries

Read the self-documenting walkthroughs in [`docs/internals/`](docs/internals/):

| Library / App | Path | Purpose |
| --- | --- | --- |
| **`svpp_base`** | `libs/svpp_base/` | `Result<T>` (`std::expected`), `Arena`, planar 4-state `Logic4`, `StateBuffer`, 128B `PartitionWriteLog`, `yyjson` `UiState` + atomic `FileMailboxUiBridge` |
| **`svpp_lang`** | `libs/svpp_lang/` | Clean-room IEEE 1800-2023 `SourceManager`, `Lexer`, `Preprocessor`, modular Table 11-2 Pratt `Parser` (`parser_{core,decl,class,sva,crv_cov,stmt,expr}.cpp`), `Elaborator` |
| **`svpp_ir`** & **`svpp_frontend`** | `libs/svpp_ir/`, `libs/svpp_frontend/` | Dense-indexed `SimDesign` IR, connected-component `PartitionPlan`, and modular AST-to-IR lowering (`lower_{scope,behavior,class,crv,cov,stmt,lvalue,expr,sva,helpers}.cpp`) |
| **`svpp_sim`** | `libs/svpp_sim/` | Stratified IEEE 1800 §4.4 modular kernel (`kernel_{ops,scheduler,state,expr,hvl,crv_cov,systasks,stmt,sva}.cpp`), Taskflow parallel wave, VCD writer, value-semantic `HvlHeap` & `KernelSnapshot` |
| **`svpp_wavedb`** & **`svpp_query`** | `libs/svpp_wavedb/`, `libs/svpp_query/` | 5 bounded `svpp.evidence/1` seams (`inspect_state`, `active_driver_cone`, `find_x_origin`, `query_wave_window`, `diff_traces`) with UPF power-collapse attribution, 4-stage compactor, VCD loader, `TraceIndex`, `RunWhatIf` |
| **`svpp_mcp`** & **`svpp_ai`** | `libs/svpp_mcp/`, `libs/svpp_ai/` | 28-tool stdio JSON-RPC 2.0 `sv++ mcp` server (zero HTTP) and isolated loopback-only local Ollama (`127.0.0.1:11434`) companion |
| **`svpp_sc`**, **`svpp_dpi`**, **`svpp_vpi`** | `libs/svpp_{sc,dpi,vpi}/` | Zero-FFI native Accellera SystemC 3.0 / TLM-2.0 lockstep co-sim, IEEE 1800 §35 DPI-C (`svdpi.h`), and §36–§38 VPI (`vpi_user.h` + `cocotb 2.1.0`) |
| **`svpp_crave`**, **`svpp_fc4sc`**, **`svpp_lp`** | `libs/svpp_{crave,fc4sc,lp}/` | Optional leaf adapters (`-fexceptions -frtti`, zero leakage into core) for Accellera CRAVE (Z3/CUDD CRV), FC4SC (UCIS functional coverage), and `systemc-lp` (IEEE 1801 UPF 3.1) |
| **`sv++` (`svpp`)** & **`svpp-studio`** | `apps/svpp/`, `apps/svpp-studio/` | `g++`-style CLI `sv++` (`sv++ design.sv`, `sv++ --upf chip.upf`, `sv++ mcp`, `sv++ -gui`) and zero-Rust native `WKWebView` / `WebKitGTK` / `--web` Studio workbench with Apple Calendar Light default theme |

## Quick Start (macOS & Linux)

```bash
# Configure, build, and test Debug preset
cmake --preset dev
cmake --build --preset dev
ctest --preset dev --output-on-failure

# Build optimized Release preset (-O3; creates `svpp` + `sv++` symlink)
cmake --preset release
cmake --build --preset release

# Run headless CLI simulation
./out/build/release/apps/svpp/sv++ design.sv --backend parallel --threads 4 --vcd wave.vcd --json

# Run 28-tool stdio MCP server
./out/build/release/apps/svpp/sv++ mcp

# Launch SV++ Studio desktop GUI (or headless SSH --web mode)
./out/build/release/apps/svpp/sv++ -gui
./out/build/release/apps/svpp-studio/host/svpp-studio --web --driver 7474

# Full 6-stage quality, static analysis, DAG/purity/size guardrail, ASan/UBSan, TSan & Release gate
./scripts/gate.sh
```

## License

Apache License 2.0 — see [LICENSE](LICENSE).
