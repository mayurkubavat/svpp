# sv++ (`svpp`) — Agent & Contributor Engineering Guide (Pure C++23)

Read `STATUS.md` and `docs/internals/` first. Update `STATUS.md` before ending any session that changes this repository.

## Mission & Scope

`sv++` (`svpp`) is a **100% pure modern C++23** (zero Rust, zero third-party `slang`) IEEE 1800-2023 SystemVerilog & IEEE 1666 SystemC 3.0 / TLM-2.0 simulator targeting **industry-standard verification languages only**:
- **IEEE 1800-2023 SystemVerilog & HVL:** Full RTL, tri-state nets, `interface`/`virtual interface`/`clocking`, `fork..join*`, `event`/`semaphore`/`mailbox`, dynamic containers, OOP `class`, DPI-C (§35), VPI / `cocotb` (§36–§38), plus optional IEEE 1800 §18 CRV (`libs/svpp_crave`), §19 Functional Coverage (`libs/svpp_fc4sc`), and IEEE 1801 UPF 3.1 low-power (`libs/svpp_lp`) behind pure abstract `svpp_sim` ports. `--sim-only` (and `SVPP_ENABLE_CRAVE=OFF`/`SVPP_ENABLE_FC4SC=OFF`/`SVPP_ENABLE_LP=OFF` builds) strictly reject `rand`/`randc`/`constraint`/`covergroup`/`coverpoint`/`cross`/`--upf` with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).
- **IEEE 1666 SystemC 3.0 / TLM-2.0 & IEEE 1801 UPF 3.1:** Native zero-FFI in-process co-simulation via `libs/svpp_sc`, plus sidecar UPF 3.1 (`--upf`, `--lp-lint`, `--lp-corrupt`, `--lp-seed`, `--lp-ucis`) and `import UPF::*;` DPI-C via `libs/svpp_lp`.
- **Cross-platform:** Native macOS (Apple Clang 21+ / Cocoa `WKWebView` / `SV++.app`) and Linux (GCC 13+ / Clang 17+ / `WebKitGTK` + headless SSH `--web`), with a token-driven swappable Studio theme engine defaulting to Apple Calendar Light.

## C++23 Coding Standards & Architecture Invariants

1. **Core Library Discipline:** `-std=c++23 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Werror` + `clang-tidy -warnings-as-errors=*`.
2. **Modular File-Size Guardrail:** Every `.cpp` under `libs/` and `apps/` is enforced by `scripts/gate.sh` Stage 4 (soft target <=800 LOC warning, hard limit <=1,200 LOC failure). Keep new features modular across cohesive translation units sharing private `src/*_internal.hpp` headers.
3. **Error Handling:** `svpp::Result<T>` (`std::expected<T, svpp::Error>`) with `SVPP_ASSIGN_OR_RETURN` / `SVPP_RETURN_IF_ERROR`. No C++ exceptions in core libraries.
4. **Strict Acyclic Library DAG (enforced by `CMakeLists.txt` & `scripts/gate.sh`):**
   ```text
   svpp_base (Error, Arena, Logic4, StateBuffer, 128B PartitionWriteLog, UiState/FileMailboxUiBridge)
     ├── svpp_lang     (clean-room IEEE 1800-2023 Lexer/Preprocessor/Parser/Elaborator)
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
5. **Zero-HTTP Core Purity:** `svpp_base`, `svpp_lang`, `svpp_ir`, `svpp_frontend`, `svpp_sim`, `svpp_wavedb`, `svpp_query`, `svpp_mcp`, `svpp_sc`, `svpp_dpi`, and `svpp_vpi` must contain **zero** socket/HTTP/LLM headers.
6. **Self-Documenting Read-to-Learn Code:** Every header includes a top-of-file architecture banner, ASCII memory/pipeline diagrams where helpful, IEEE LRM clause citations, and matching walkthroughs in `docs/internals/`.
7. **Obsidian Devlogs (`research/`):** Log every major milestone/learning in `research/YYYY-MM-DD-<slug>.md` with YAML frontmatter and link from `research/README.md`.

## Verification Commands ("Done" Means Green)

```bash
./scripts/gate.sh                                                            # 6-stage format/dev/clang-tidy/DAG+size/ASan+UBSan/TSan/Release gate
python3 scripts/eval_harness.py --svpp "$(pwd)/out/build/release/apps/svpp/sv++"  # 19/19 insim parity + scalar==parallel determinism
(cd apps/svpp-studio && npm test && npm run build)                           # React 18 Studio frontend tests + build
```
