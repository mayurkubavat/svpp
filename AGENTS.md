# svl — Agent & Contributor Engineering Guide (Pure C++23)

Read `STATUS.md` and `docs/internals/` first. Update `STATUS.md` before ending any session that changes this repository.

## Mission & Scope

`svl` is a **100% pure modern C++23** (zero Rust, zero third-party `slang`) IEEE 1800-2023 SystemVerilog & IEEE 1666 SystemC 3.0 / TLM-2.0 simulator targeting **industry-standard verification languages only**:
- **IEEE 1800-2023 SystemVerilog & HVL:** Full RTL, tri-state nets, `interface`/`virtual interface`/`clocking`, `fork..join*`, `event`/`semaphore`/`mailbox`, dynamic containers, OOP `class`, DPI-C (§35), VPI / `cocotb` (§36–§38), plus optional IEEE 1800 §18 CRV (`libs/svl_crave`), §19 Functional Coverage (`libs/svl_fc4sc`), and IEEE 1801 UPF 3.1 low-power (`libs/svl_lp`) behind pure abstract `svl_sim` ports. `--sim-only` (and `SVL_ENABLE_CRAVE=OFF`/`SVL_ENABLE_FC4SC=OFF`/`SVL_ENABLE_LP=OFF` builds) strictly reject `rand`/`randc`/`constraint`/`covergroup`/`coverpoint`/`cross`/`--upf` with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).
- **IEEE 1666 SystemC 3.0 / TLM-2.0 & IEEE 1801 UPF 3.1:** Native zero-FFI in-process co-simulation via `libs/svl_sc`, plus sidecar UPF 3.1 (`--upf`, `--lp-lint`, `--lp-corrupt`, `--lp-seed`, `--lp-ucis`) and `import UPF::*;` DPI-C via `libs/svl_lp`.
- **Cross-platform:** Native macOS (Apple Clang 21+ / Cocoa `WKWebView`) and Linux (GCC 13+ / Clang 17+ / `WebKitGTK` + headless SSH `--web`).

## C++23 Coding Standards & Architecture Invariants

1. **Core Library Discipline:** `-std=c++23 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Werror` + `clang-tidy -warnings-as-errors=*`.
2. **Error Handling:** `svl::Result<T>` (`std::expected<T, svl::Error>`) with `SVL_ASSIGN_OR_RETURN` / `SVL_RETURN_IF_ERROR`. No C++ exceptions in core libraries.
3. **Strict Acyclic Library DAG (enforced by `CMakeLists.txt` & `scripts/gate.sh`):**
   ```text
   svl_base (Error, Arena, Logic4, StateBuffer, 128B PartitionWriteLog, UiState/FileMailboxUiBridge)
     ├── svl_lang     (clean-room IEEE 1800-2023 Lexer/Preprocessor/Parser/Elaborator)
     ├── svl_ir       (SimDesign, PartitionPlan — ZERO svl_lang dep)
     ├── svl_dpi      (IEEE 1800 §35 svdpi.h + dlopen)
     └── svl_frontend (ONLY library importing both svl_lang and svl_ir)
   svl_ir ──▶ svl_sim (IEEE 1800 §4.4 Kernel, HvlHeap, Taskflow parallel wave, VCD, ConstraintSolver, CoverageCollector & PowerIntentEngine ports)
               ├── svl_wavedb (5 svl.evidence/1 seams + 4-stage compaction + VCD reader + IllegalBinHit + UPF PowerDomainEvent/FindXOrigin attribution)
               │     ├── svl_query (TraceIndex, RunWhatIf, ActionJournal, SyncUiFromEvidence)
               │     │     └── svl_mcp (28-tool stdio JSON-RPC 2.0 `svl mcp`: +coverage_summary, +unsat_diagnostics, +power_summary)
               │     ├── svl_sc (native SystemC 3.0 / TLM-2.0 lockstep + XGuard)
               │     └── svl_ai (ISOLATED loopback-only POSIX HTTP -> local Ollama 127.0.0.1:11434)
               ├── svl_vpi (IEEE 1800 §36-§38 vpi_user.h + cocotb discovery)
               ├── [LEAF, -fexceptions -frtti] svl_crave (optional Accellera CRAVE Z3/CUDD adapter)
               ├── [LEAF, -fexceptions -frtti] svl_fc4sc (optional Accellera FC4SC UCIS XML adapter)
               └── [LEAF, -fexceptions -frtti] svl_lp    (optional Accellera systemc-lp IEEE 1801 UPF 3.1 adapter)
   ```
4. **Zero-HTTP Core Purity:** `svl_base`, `svl_lang`, `svl_ir`, `svl_frontend`, `svl_sim`, `svl_wavedb`, `svl_query`, `svl_mcp`, `svl_sc`, `svl_dpi`, and `svl_vpi` must contain **zero** socket/HTTP/LLM headers.
5. **Self-Documenting Read-to-Learn Code:** Every header includes a top-of-file architecture banner, ASCII memory/pipeline diagrams where helpful, IEEE LRM clause citations, and matching walkthroughs in `docs/internals/`.
6. **Obsidian Devlogs (`research/`):** Log every major milestone/learning in `research/YYYY-MM-DD-<slug>.md` with YAML frontmatter and link from `research/README.md`.

## Verification Commands ("Done" Means Green)

```bash
./scripts/gate.sh                                                      # 6-stage format/dev/clang-tidy/DAG/ASan+UBSan/TSan/Release gate
python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"  # 19/19 insim parity + scalar==parallel determinism
(cd apps/svl-studio && npm test && npm run build)                      # React 18 Studio frontend tests + build
```
