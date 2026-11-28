# STATUS — svl

> Private GitHub repository (`https://github.com/mayurkubavat/svl`; local clone `~/Silicon/git/svl`, symlinked at `~/Silicon/active/svl`). Update before ending a session.

## Current Milestone

**`v0.5.0` — 100% Pure Modern C++23 Zero-Rust Architecture (`C0`–`C6` complete on branch `cpp-rewrite`; prior Rust `v0.4` baseline preserved on tag `archive/rust-v0.4` and `main`).**

- **Zero Rust, zero third-party `slang`, zero Tauri.**
- **Cross-platform macOS (Apple Clang 21+) + Linux (GCC 13+ / Clang 17+)** with CMake 3.28+ presets (`dev`, `release`, `asan-ubsan`, `tsan`, `linux-gcc`, `linux-clang`).
- **Self-documenting read-to-learn architecture:** literate module header banners, IEEE 1800-2023 / IEEE 1666 LRM clause citations, strong dense IDs, `-fno-exceptions -fno-rtti` + `std::expected<T, svl::Error>`, and 7 walkthrough guides in `docs/internals/00..06-*.md`.

## Implemented C++23 Milestones (`C0`–`C6` on `cpp-rewrite`)

| Milestone | Scope | Key Modules |
| --- | --- | --- |
| **`C0`** | Build system, 6-stage quality gate & core data primitives | `CMakePresets.json`, `scripts/gate.sh`, `libs/svl_base` (`Error`/`Result`, `Arena`, planar `Logic4`, `StateBuffer`, 128B `PartitionWriteLog`, `yyjson` `UiState` + `FileMailboxUiBridge`) |
| **`C1`** | Clean-room IEEE 1800-2023 C++23 frontend (no `slang`) | `libs/svl_lang` (`SourceManager`, `Lexer`, `Preprocessor`, Table 11-2 Pratt `Parser`, `Elaborator` with packed structs, `generate` unrolling, and Simulation-Only `rand`/`constraint`/`covergroup` rejection) |
| **`C2`** | IR, stratified §4.4 kernel, Taskflow parallel wave & CLI | `libs/svl_ir`, `libs/svl_frontend`, `libs/svl_sim` (`Kernel`, VCD writer, Taskflow parallel wave), `apps/svl` CLI (**19/19** `eval_harness.py` `insim` parity; **2.0× faster** than Rust `v0.4` release) |
| **`C3`** | Simulation-Only SV/HVL runtime (Zero Coverage / Zero CRV) | `HvlHeap`, `KernelSnapshot` rollback, `fork..join*`/`wait fork`/`disable fork`, named `event`/`semaphore`/`mailbox`, queues/dynamic/associative arrays/`string`, `interface`/`virtual interface`/`clocking` `#1step` Preponed sampling + `##N`, non-`rand` OOP `class` |
| **`C4`** | Evidence engine, query, 25-tool MCP & loopback Ollama | `libs/svl_wavedb` (5 `svl.evidence/1` seams + 4-stage compactor + VCD loader), `libs/svl_query` (`TraceIndex`, `RunWhatIf`, `ActionJournal`, `SyncUiFromEvidence`), `libs/svl_mcp` (`svl mcp` 25-tool stdio JSON-RPC 2.0 + `FileMailboxUiBridge`), isolated `libs/svl_ai` (POSIX loopback-only Ollama) |
| **`C5`** | Native zero-FFI SystemC 3.0 / TLM-2.0, DPI-C & VPI / `cocotb` | `libs/svl_sc` (planar `sc_lv`, SV→SC `XGuard`, TLM-2.0 quantum keeper, `CosimCoordinator` verified in-process with Accellera SystemC 3.0.3), `libs/svl_dpi` (`svdpi.h` + `dlopen`), `libs/svl_vpi` (`vpi_user.h` + `vlog_startup_routines` + `cocotb 2.1.0` discovery) |
| **`C6`** | Zero-Rust cross-platform `SVL.app` Studio host | `apps/svl-studio/host/` (`StudioController`, loopback `DriverServer` `127.0.0.1:7474`, macOS ObjC++ `WKWebView`, Linux `WebKitGTK` + `--web`), React 18 + Dockview 8 + CodeMirror 6 + ELK.js frontend (`@tauri-apps/api` removed) |

## Verification Summary (`cpp-rewrite`)

- `./scripts/gate.sh`: ALL 6 STAGES PASSED (`clang-format`, `dev`, `clang-tidy -warnings-as-errors=*`, strict acyclic DAG + zero-HTTP core purity, `asan-ubsan`, `tsan`, `release`).
- `python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"`: **19/19 passed, 19/19 `CpuScalar == CpuParallel` determinism, 19/19 `insim` oracle match** (`~1,400 µs` total wall time, `~280k deltas/sec` — **2.0× faster** than Rust `v0.4`).
- `cd apps/svl-studio && npm test && npm run build`: Vitest + TypeScript + Vite bundle clean.

## Pending User Confirmation

- Merging `cpp-rewrite` into `main` and pushing to GitHub (`origin`).
- Replacing `/Applications/SVL.app` (via `./scripts/install_macos_app.sh`) and `~/.local/bin/svl` with the verified C++23 release builds.
