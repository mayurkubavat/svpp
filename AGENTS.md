# sv++ (`svpp`) — Agent & Contributor Engineering Guide (C++23)

Read `STATUS.md` and `docs/internals/` first. Update `STATUS.md` before ending any session that changes this repository.

## Mission & Scope

`sv++` (`svpp`) is a C++23 (no Rust, no third-party SystemVerilog frontend) IEEE 1800-2023 SystemVerilog and IEEE 1666 SystemC 3.0 / TLM-2.0 simulator and desktop workbench:
- **IEEE 1800-2023 SystemVerilog & HVL:** 4-state RTL, tri-state nets, `interface`/`virtual interface`/`clocking`, `fork..join*`, `event`/`semaphore`/`mailbox`, dynamic containers, OOP `class`, DPI-C (§35), VPI / `cocotb` (§36–§38), bundled UVM 1.2 + RAL (`share/uvm/`), plus optional IEEE 1800 §18 CRV (`libs/svpp_crave`), §19 Functional Coverage (`libs/svpp_fc4sc`), and IEEE 1801 UPF 3.1 low-power (`libs/svpp_lp`) behind abstract `svpp_sim` ports. `--sim-only` (and `SVPP_ENABLE_CRAVE=OFF`/`SVPP_ENABLE_FC4SC=OFF`/`SVPP_ENABLE_LP=OFF` builds) reject `rand`/`randc`/`constraint`/`covergroup`/`coverpoint`/`cross`/`--upf` with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).
- **IEEE 1666 SystemC 3.0 / TLM-2.0 & IEEE 1801 UPF 3.1:** In-process co-simulation via `libs/svpp_sc`, plus sidecar UPF 3.1 (`--upf`, `--lp-lint`, `--lp-corrupt`, `--lp-seed`, `--lp-ucis`) and `import UPF::*;` DPI-C via `libs/svpp_lp`.
- **Cross-platform:** Native macOS (Apple Clang 21+ / Cocoa `WKWebView` / `SV++.app`) and Linux (Clang 20+ / GCC 13+ / `WebKitGTK` + headless SSH `--web`), with a token-driven swappable theme engine defaulting to Graphite Mono Light.

## Workbench UX, Light Theme, Naming & Copy Policy

1. **Always Default to Light Theme (`graphite-mono-light`):** Match the SV++ Light logo across initial launch, documentation, README assets, Mac App Store listings, and Snapcraft (`snapcraft.io/svpp`) screenshots. Dark and High-Contrast themes remain optional user-selectable presets and must not be used as the default in product screenshots.
2. **Right-Pane `svAgent` Always OFF by Default:** On startup and preset changes, keep the right-pane `svAgent` toggled **OFF** (`paneVisibility.right = false`) so **svTree**, **svWave**, **svSource**, and **svCone** receive full viewport width. Open `svAgent` only when the user explicitly toggles it on (`⌥⌘B`, toolbar button, or `View` menu).
3. **First-Party SV++ Window Names & Zero Third-Party Tool Mentions:** Never name third-party commercial or open-source EDA/waveform tools in UI chrome, window titles, tooltips, READMEs, App Store/Snapcraft listings, or screenshot captions. Use SV++'s window names consistently:
   - `svTree` (Design Hierarchy & Signals), `svWave` (4-State & Analog Waveform Viewer), `svSource` (SystemVerilog Source & Inline Annotations), `svCone` (Causal Driver/Load Schematic), `svConsole` (Evidence & Simulation Console), `svAgent` (Optional Local Assistant, off by default), `svCov` (Coverage & UCIS), `svPower` (UPF 3.1 Power), `svAssert` (SVA Assertions), `svDiag` (Diagnostics), `svDebug` (Breakpoints & Forces), `svUVM` (UVM & RAL Inspector), `svDiff` (Golden-vs-Actual Trace Diff Overlay).
   - Technical file extensions (`.sv`, `.svh`, `.v`, `.vcd`, `.fst`, `.gtkw`, `.svppw`, `.svpp-session`) and open standards (IEEE 1800-2023, IEEE 1666, IEEE 1801 UPF 3.1, UVM 1.2, UCIS, WCP v0) are allowed where technically accurate.
4. **No Word `"Studio"` and No LLM-Sheen Copy:** Brand the product and desktop app simply as **`SV++`** (never `"SV++ Studio"` in user-facing titles, docs, or store descriptions; keep internal build paths like `apps/svpp-studio` only in developer commands). Keep public copy direct and concrete — avoid promotional filler words (`"pure"`, `"clean-room"`, `"engineered for"`, `"powered by"`, em-dash hype triads) and run `paper-sheen-lint` on updated docs.

## C++23 Coding Standards & Architecture Invariants

1. **Core Library Discipline:** `-std=c++23 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Werror` + `clang-tidy -warnings-as-errors=*`.
2. **Modular File-Size Guardrail:** Every `.cpp` under `libs/` and `apps/` is checked by `scripts/gate.sh` Stage 4 (soft target <=800 LOC warning, hard limit <=1,200 LOC failure). Keep new features modular across cohesive translation units sharing private `src/*_internal.hpp` headers.
3. **Error Handling:** `svpp::Result<T>` (`std::expected<T, svpp::Error>`) with `SVPP_ASSIGN_OR_RETURN` / `SVPP_RETURN_IF_ERROR`. No C++ exceptions in core libraries.
4. **Strict Acyclic Library DAG (enforced by `CMakeLists.txt` & `scripts/gate.sh`):**
   ```text
   svpp_base (Error, Arena, Logic4, StateBuffer, 128B PartitionWriteLog, UiState/FileMailboxUiBridge)
     ├── svpp_lang     (IEEE 1800-2023 Lexer/Preprocessor/Parser/Elaborator)
     ├── svpp_ir       (SimDesign, PartitionPlan — ZERO svpp_lang dep)
     ├── svpp_dpi      (IEEE 1800 §35 svdpi.h + dlopen)
     └── svpp_frontend (ONLY library importing both svpp_lang and svpp_ir)
   svpp_ir ──▶ svpp_sim (IEEE 1800 §4.4 Kernel, HvlHeap, Taskflow parallel wave, VCD, ConstraintSolver, CoverageCollector & PowerIntentEngine ports)
               ├── svpp_wavedb (5 svpp.evidence/1 seams + 4-stage compaction + VCD reader + IllegalBinHit + UPF PowerDomainEvent/FindXOrigin attribution)
               │     ├── svpp_query (TraceIndex, RunWhatIf, ActionJournal, SyncUiFromEvidence)
               │     │     └── svpp_mcp (28-tool stdio JSON-RPC 2.0 `sv++ mcp`: +coverage_summary, +unsat_diagnostics, +power_summary)
               │     ├── svpp_sc (native SystemC 3.0 / TLM-2.0 lockstep + XGuard)
               │     └── svpp_ai (ISOLATED loopback-only POSIX HTTP -> local Ollama 127.0.0.1:11434)
               ├── svpp_vpi (IEEE 1800 §36-§38 vpi_user.h + cocotb discovery)
               ├── [LEAF, -fexceptions -frtti] svpp_crave (optional Accellera CRAVE Z3/CUDD adapter)
               ├── [LEAF, -fexceptions -frtti] svpp_fc4sc (optional Accellera FC4SC UCIS XML adapter)
               └── [LEAF, -fexceptions -frtti] svpp_lp    (optional Accellera systemc-lp IEEE 1801 UPF 3.1 adapter)
   ```
5. **Zero-HTTP Core Boundary:** `svpp_base`, `svpp_lang`, `svpp_ir`, `svpp_frontend`, `svpp_sim`, `svpp_wavedb`, `svpp_query`, `svpp_mcp`, `svpp_sc`, `svpp_dpi`, and `svpp_vpi` must contain zero socket, HTTP, or LLM headers.
6. **Self-Documenting Code:** Every header includes a top-of-file architecture banner, ASCII memory/pipeline diagrams where helpful, IEEE LRM clause citations, and matching walkthroughs in `docs/internals/`.
7. **Obsidian Devlogs (`research/`):** Log major milestones in `research/YYYY-MM-DD-<slug>.md` with YAML frontmatter and link from `research/README.md`.

## macOS App Store (MAS) & Release Invariants

1. **In-Process IPC & Minimum Entitlements (Guideline 2.4.5):** MAS builds (`SVPP_MAS_SANDBOX=ON`) must use `WKURLSchemeHandler` (`svpp://app/`) + `WKScriptMessageHandlerWithReply` (`svppRpc`), exclude `driver_server.cpp`, and import zero `_bind`/`_listen`/`_accept`/`_system`/`_popen`/`_fork`/`_posix_spawn`/`_dlopen` symbols. Keep `packaging/macos/entitlements-mas.plist` limited to `app-sandbox`, `files.user-selected.read-write`, and `network.client` (never `network.server`, never probe Ollama on startup).
2. **TestFlight Identity & Mach-O Purity (ITMS-90886 / ITMS-90208):** Build MAS with `-DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 -DSVPP_USE_STATIC_FMT=ON` (every Mach-O `LC_BUILD_VERSION minos <= LSMinimumSystemVersion`, 0 Homebrew dylib leaks, compiled `Assets.car`, no `NSAppTransportSecurity` in MAS `Info.plist`). Let `scripts/package_macos_release.sh` merge `com.apple.application-identifier` and `com.apple.developer.team-identifier` from `embedded.provisionprofile` at sign time — never hardcode Team IDs in git.
3. **Native Sandbox UX & Store Accuracy (Guidelines 2.1 / 2.3 / 5.1):** Route all file open/save/export actions in `WKWebView` through native `NSOpenPanel`/`NSSavePanel` RPCs (never rely on `<a download>`). Keep App Store copy, `PRIVACY.md`, and `2880×1800` Light-theme screenshots strictly aligned with actual MAS capabilities.
4. **References:** `packaging/macos/README.md`, `packaging/macos/entitlements-mas.plist`, `PRIVACY.md`, `scripts/package_macos_release.sh`, `scripts/verify_macos_bundle.sh`, [App Review Guidelines (2.1 / 2.3 / 2.4.5 / 5.1)](https://developer.apple.com/app-store/review/guidelines/), and [macOS App Sandbox](https://developer.apple.com/documentation/security/app-sandbox).

## Verification Commands ("Done" Means Green)

```bash
./scripts/gate.sh                                                            # 6-stage format/dev/clang-tidy/DAG+size/ASan+UBSan/TSan/Release gate
python3 scripts/eval_harness.py --svpp "$(pwd)/out/build/release/apps/svpp/sv++"  # 19/19 parity + scalar==parallel determinism
(cd apps/svpp-studio && npm test && npm run build)                           # React 18 workbench frontend tests + build
./scripts/verify_macos_bundle.sh --mode mas                                  # MAS entitlements/ITMS-90886/minos/symbol/codesign gate
```
