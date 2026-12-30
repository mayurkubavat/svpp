# sv++ (`svpp`)

`sv++` is a C++23 simulator and desktop verification workbench for IEEE 1800-2023 SystemVerilog, UVM 1.2 & UVM 2020, IEEE 1666 SystemC 3.0 / TLM-2.0, IEEE 1666.1 SystemC-AMS, and IEEE 1801 UPF 3.1. It runs locally on macOS, Linux, and Windows with no license server, cloud dependency, or telemetry.

> **Release: `v1.15.0`** (C++23, `-std=c++23 -fno-exceptions -fno-rtti`), macOS (`SV++.app`, Mac App Store & Direct DMG), Linux (`svpp` Snap on Ubuntu App Center, headless SSH `--web` mode), and Windows (MSIX / Edge WebView2) — with IEEE 1800-2023 Constrained-Random Verification (CRAVE/Z3) and Functional Coverage (FC4SC) enabled by default.

## Desktop Workbench Windows

SV++ launches in the **Warm Archival Lab (`archival-lab-light`)** light theme by default — with Graphite Mono Light, Dark, and High-Contrast themes available as user-selectable presets — and keeps `svAgent` toggled off by default so hierarchy, waveforms, source, and schematics occupy the full window:

- **`svTree`**: Collapsible design hierarchy tree and 3-column signals table (name, kind/width, live value at cursor `C1`), filter bar, and drag-to-waveform selection.
- **`svWave`**: HiDPI 2D Canvas 4-state (`0/1/X/Z`) and analog waveform viewer with SystemVerilog timescale snapping, `C1`/`C2` cursors (`Δt` and frequency readout), markers, search, bus expansion, protocol decoders, SVA/UPF overlays, `svDiff` mismatch spans, and `.svppw` / `.gtkw` / `.svpp-session` interchange.
- **`svSource`**: SystemVerilog source viewer with synchronized line highlighting, inline signal values, and double-click driver jumping from `svWave`.
- **`svCone`**: Backward driver-cone, forward load-fanout, and `X`-origin schematic graph (ELK layout) linked to `file:line` source locations.
- **`svConsole`**: Structured `svpp.evidence/1` log and simulation console.
- **`svCov`**, **`svPower`**, **`svAssert`**, **`svDiag`**, **`svDebug`**, **`svUVM`**: Dockable panels for line/branch/toggle/FSM/UCIS coverage (with coverage-hole jump to `svWave`), UPF 3.1 power domains, SVA assertions, compiler diagnostics, breakpoints/live force/deposit/release, simulation rewind, and UVM topology/objections/RAL registers.
- **`svAgent`** *(optional, hidden by default; toggle with `⌥⌘B`)*: Local loopback assistant (`127.0.0.1:11434` Ollama) with tool calls and in-memory RTL patch verification receipts.

## Architecture & Libraries

Full system architecture lives in [`docs/architecture.md`](docs/architecture.md), subsystem walkthroughs live in [`docs/internals/`](docs/internals/00-base-and-memory-layout.md), and the frozen v1 API reference lives in [`docs/api/README.md`](docs/api/README.md).

| Library / App | Path | Purpose |
| --- | --- | --- |
| **`svlang/c++`** | `sv::base`, `sv::syntax`, `sv::sema` | Shared IEEE 1800-2023 SystemVerilog lexer, preprocessor, parser, and semantic elaborator |
| **`svpp_base`** | `libs/svpp_base/` | `Result<T>` (`std::expected`), `Arena`, planar 4-state `Logic4`, `StateBuffer`, 128B `PartitionWriteLog`, `yyjson` `UiState`, atomic `FileMailboxUiBridge` |
| **`svpp_ir`** & **`svpp_frontend`** | `libs/svpp_ir/`, `libs/svpp_frontend/` | Dense-indexed `SimDesign` IR, `PartitionPlan`, `svlang/c++` AST/sema-to-IR lowering, GLS/SDF timing, IEEE 1735 IP protection, separate compilation |
| **`svpp_sim`** | `libs/svpp_sim/` | Stratified IEEE 1800 §4.4 event kernel, Taskflow parallel wave execution, IR cache codegen, GLS/SDF timing, X-prop (`tmerge`/`xmerge`), code coverage & UCIS, checkpoints, `HvlHeap`, UVM 1.2 & 2020 runtime (`share/uvm`, `share/uvm2020`) |
| **`svpp_wavedb`** & **`svpp_query`** | `libs/svpp_wavedb/`, `libs/svpp_query/` | Bounded `svpp.evidence/1` queries (`inspect_state`, `active_driver_cone`, `find_x_origin`, `query_wave_window`, `diff_traces`), 4-stage compactor, VCD/FST reader & writer, `TraceIndex`, `RunWhatIf` |
| **`svpp_mcp`** & **`svpp_ai`** | `libs/svpp_mcp/`, `libs/svpp_ai/` | 34-tool stdio JSON-RPC 2.0 `sv++ mcp` server and isolated loopback-only Ollama client (`127.0.0.1:11434`) |
| **`svpp_sc`**, **`svpp_dpi`**, **`svpp_vpi`** | `libs/svpp_{sc,dpi,vpi}/` | In-process Accellera SystemC 3.0 / TLM-2.0 lockstep co-simulation, IEEE 1800 §35 DPI-C (`svdpi.h`), and §36–§38 VPI (`vpi_user.h`, `cocotb`) |
| **`svpp_sdk`** | `libs/svpp_sdk/` | Frozen v1 PIMPL-isolated C++23 embedder SDK (`svpp::v1::Session`, `libs/svpp_sdk/include/svpp/sdk.hpp`) |
| **`svpp_crave`**, **`svpp_fc4sc`**, **`svpp_lp`**, **`svpp_ams`** | `libs/svpp_{crave,fc4sc,lp,ams}/` | Optional leaf adapters (`-fexceptions -frtti`) for Accellera CRAVE (CRV), FC4SC (UCIS functional coverage), `systemc-lp` (IEEE 1801 UPF 3.1), and SystemC-AMS (IEEE 1666.1, `share/uvm-ms`, `share/vams`) |
| **`sv++` (`svpp`)** & workbench host | `apps/svpp/`, `apps/svpp-studio/` | CLI simulator (`sv++ design.sv`, `sv++ --upf chip.upf`, `sv++ mcp`, `sv++ -gui`) and native `WKWebView` / `WebKitGTK` / `WebView2` / `--web` desktop host |

## Quick Start (macOS, Linux & Windows)

```bash
# Configure, build, and test Debug preset
cmake --preset dev
cmake --build --preset dev
ctest --preset dev --output-on-failure

# Build Release preset (-O3; produces `svpp` and `sv++` symlink)
cmake --preset release
cmake --build --preset release

# Run headless CLI simulation
./out/build/release/apps/svpp/sv++ design.sv --backend parallel --threads 4 --vcd wave.vcd --json

# Run 34-tool stdio MCP server
./out/build/release/apps/svpp/sv++ mcp

# Launch SV++ desktop app (or headless SSH --web mode)
./out/build/release/apps/svpp/sv++ -gui
./out/build/release/apps/svpp-studio/host/svpp-studio --web --driver 7474

# Full 6-stage format, clang-tidy, DAG/size, ASan/UBSan, TSan, and Release gate
./scripts/gate.sh
```

Release and store packaging instructions for macOS (App Store Connect), Linux (Ubuntu App Center / Snap Store), and Windows (MSIX) are in [`docs/release-playbook.md`](docs/release-playbook.md).

## License

Apache License 2.0 (see [LICENSE](LICENSE)).
