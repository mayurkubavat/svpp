# STATUS — sv++ (`svpp`)

> Private GitHub repository (currently `mayurkubavat/svl`, pending user rename to `mayurkubavat/svpp`; local clone `~/Silicon/git/svl`). Update before ending a session.

## Current Milestone

**`v0.9.0` (Phase 1 Hardening — Tracks 1A, 1B & 2 + D3 Logo) integrated and verified on branch `feat/v090-hardening` (branched off `main` @ `537b90e`).**

- **Track 1A — Multi-Diagnostic Compiler Engine, Recovery & Frozen CLI Exit-Code Contract (`wt/diag-compiler`):**
  - Added `libs/svpp_base/{include/svpp/base/diagnostic.hpp,src/diagnostic.cpp,src/diagnostic_render.cpp}` (`Diagnostic`, `DiagnosticSeverity`, `DiagnosticCode`, `DiagnosticSpan`, macro-expansion `DiagnosticNote` stack, `DiagnosticFilter` for `-Werror`/`-Wno-<id>`, `DiagnosticBag`, and `human`/`json`/`sarif` v2.1.0 renderers) while preserving 100% `svpp::Error`/`Result<T>` compatibility.
  - Added panic-mode parser error recovery (`Synchronize` across compilation units, modules, packages, classes, subprograms, `begin..end`, generate, and constraint blocks), multi-error lex/preprocess/elab/lowering collection, macro-expansion backtraces, and `DidYouMean` Levenshtein hints.
  - Added `apps/svpp/cli_diag.cpp`, `--diag-format=human|json|sarif`, `-Werror`, `-Wno-<id>`, `sv++ check` subcommand, and frozen CLI exit codes (`0`=pass, `1`=compile/elab, `2`=runtime/SVA, `3`=CLI usage/I/O, `4`=unsupported/`--sim-only`, `5`=watchdog/resource/internal).
- **Track 1B — Runtime Watchdogs, Resource Caps & Graceful Shutdown (`wt/runtime-safety`):**
  - Added configurable `RunOptions`/`KernelConfig` limits (`--max-loop-iters`, `--max-recursion-depth`, `--max-deltas-per-time`, `--max-mem-mb`, `--max-wave-mb`), `ErrorCode::kWatchdogTimeout`/`kResourceLimit` (exit `5`), procedural + function + continuous-assign loop & recursion watchdogs, `HvlHeap` byte accounting/release, RAII `OutputFlushGuard`, and lock-free `std::atomic` `Kernel::RequestStop()` / `ScopedSignalStopGuard` (`SIGINT`/`SIGTERM` -> clean VCD/`$fopen`/UCIS flush and exit `128 + sig`).
  - Added `WaveDb` memory caps (`SetMemoryCapMb`/`SetMemoryCapBytes`/`Stats()`, `svpp.wavedb_stats/1`, clean truncation surfaced in `EvidencePacket` JSON, `LoadVcd` byte cap).
- **Track 2 — Studio Reliability, Streaming SSE & Bidirectional Host <-> UI Contract Tests + D3 Logo (`wt/studio-reliability`):**
  - Upgraded `libs/svpp_ai/` (`ollama.cpp`, `intent.cpp`) with non-blocking `poll()` loopback HTTP, cooperative cancellation, chunked NDJSON streaming (`GenerateStream`), `ProbeHealth()`, and intent classification (`ClassifyPromptIntent`) routing conversational/general-SV prompts without spurious `FindXOrigin` dumps.
  - Modularized `apps/svpp-studio/host/` (`studio_controller_{json,rpc,ai}.cpp`), upgraded `DriverServer` to an 8-worker HTTP pool + bounded 16-slot `/ui/events` SSE dispatcher with strict lock hierarchy (`mu_ -> ai_mu_ -> event_mu_`; zero locks during Ollama I/O) and hardened static-file path-traversal defense.
  - Added canonical `apps/svpp-studio/src/contracts/evidenceContract.ts`, `/ui/events` SSE + polling fallback in `backend.ts`, Ollama health/progress/cancel UX, and bidirectional C++23 <-> Vitest contract suites (`tests/studio/svpp_studio_reliability_test.cpp`, `apps/svpp-studio/src/__tests__/hostContract.test.tsx`).
  - Updated `sv++` icon & `Logo.tsx` to **D3 (Die Keyline + Silicon Indigo `++`, 150% scale)** across `scripts/generate_app_icon.py` and generated SVGs.
- **100% Pure Modern C++23 Core:** `-std=c++23 -fno-exceptions -fno-rtti` in all core libraries (`libs/svpp_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`), `std::expected<T, svpp::Error>`, zero Rust, zero third-party `slang`, zero Tauri, and **zero** link/header dependency on `systemc-lp`, `libtcl`, `SystemC`, `uvm-systemc`, `crave`, `fc4sc`, `z3`, `cudd`, or `Boost`.

## Implemented Milestones

| Milestone | Scope | Key Modules / Highlights |
| --- | --- | --- |
| **`v0.5.0` (`C0`–`C6`)** | 100% pure C++23 clean-room compiler, kernel, evidence engine, MCP, SystemC/DPI/VPI foundations, zero-Rust Studio host | `libs/svpp_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`, `apps/svpp`, `apps/svpp-studio` |
| **`v0.6.0` (Track 1 & Track 2)** | Live DPI-C & VPI / `cocotb 2.1.0`, full CLI & filelists, Studio RPCs, 10-fixture SystemC 3.0.3 Rung-3 suite, branch provenance, IEEE 1800-2023 SVA, HVL/OOP/file-I/O | `libs/svpp_{dpi,vpi,sc,wavedb,mcp}`, `apps/svpp`, `apps/svpp-studio/host` |
| **`v0.7.0` (`M7.0`–`M7.5`)** | IEEE 1800-2023 §18 CRV (`libs/svpp_crave`: `Z3`/`CUDD`, `randc`, `dist`, `solve..before`, UNSAT cores) & §19 Functional Coverage (`libs/svpp_fc4sc`: isolated `fc4sc::global`, arity 2..8 `cross`, UCIS XML, `Snapshot`/`Restore`), closed-loop CDG (`fc4sc_crave.hpp`), 27-tool `svpp_mcp` | `libs/svpp_{crave,fc4sc}`, `tests/crv_cov/svpp_{crave,crave_diff,fc4sc,fc4sc_oracle,cdg}_test.cpp`, `docs/internals/08-v07-crv-coverage-plan.md` |
| **`v0.8.0` (`M8.0`–`M8.4`)** | IEEE 1801 UPF 3.1 low-power (`libs/svpp_lp` via `systemc-lp`, 4-state `Logic4` `X` + 2-state policies, isolation, retention, dual-rail SRAM, static lint, `import UPF::*;` DPI-C), `WaveDb`/`FindXOrigin` power-collapse attribution, 28-tool `svpp_mcp` (`+power_summary`), unified 5-fork Accellera co-sim | `libs/svpp_lp/`, `tests/lp/svpp_lp{,_evidence}_test.cpp`, `tests/cosim/svpp_lp_uvm_cosim_test.cpp`, `docs/internals/09-v08-upf-low-power-plan.md` |
| **`v0.8.0` Modularization, `sv++` Rename & Theme** | Pass A split of all 10 `>1,000` LOC `.cpp` megafiles + Stage 4 file-size guardrail; Pass B atomic `svl` → `sv++` (`svpp`) rename, Apple Calendar `sv++` icon generator, and 4-preset swappable Studio theme engine (default Apple Calendar Light) | `scripts/{gate.sh,generate_app_icon.py,install_macos_app.sh,eval_harness.py}`, `apps/svpp/`, `apps/svpp-studio/src/themes.ts`, `docs/internals/10-svpp-modular-rename-and-theme.md` |
| **`v0.9.0` Phase 1 Hardening (Tracks 1A, 1B & 2)** | Multi-diagnostic engine (`human`/`json`/`sarif`), panic-mode parser/elab recovery, frozen exit codes (`0..5`), runtime watchdogs/heap/WaveDb caps & `SIGINT`/`SIGTERM` graceful flush, concurrent Studio `DriverServer` + `/ui/events` SSE + streaming/cancellable intent-aware Ollama + C++23 <-> Vitest contract parity + D3 logo | `libs/svpp_{base,lang,frontend,sim,wavedb,ai}`, `apps/svpp/`, `apps/svpp-studio/`, `tests/{base,lang,cli,sim,wavedb,studio}/` |

## Verification Summary (`feat/v090-hardening`)

- `./scripts/gate.sh`: **ALL 6 STAGES PASSED** (`clang-format`, `dev` **101/101** in `6.61s`, `clang-tidy -warnings-as-errors=*` on all library `.cpp` files, strict acyclic DAG + zero-HTTP + leaf-adapter purity + file-size guardrail with max `.cpp` = `939` LOC in `libs/svpp_lang/src/lexer.cpp`, `asan-ubsan` **100/100** in `10.52s`, `tsan` **100/100** in `38.12s`, `release` **101/101** in `3.45s`) with `SVPP_ENABLE_CRAVE=ON`, `SVPP_ENABLE_FC4SC=ON`, `SVPP_ENABLE_LP=ON`, `SVPP_HAS_UVM_SYSTEMC=ON`.
- Clean Sim-Only / LP-OFF build (`cmake -S . -B out/build/sim-only -DSVPP_ENABLE_CRAVE=OFF -DSVPP_ENABLE_FC4SC=OFF -DSVPP_ENABLE_LP=OFF -G Ninja`): **72/72 CTest passed** (`2.52s`), zero CRAVE/FC4SC/LP dependencies.
- `python3 scripts/eval_harness.py --svpp "$(pwd)/out/build/release/apps/svpp/sv++"`: **19/19 passed, 19/19 `CpuScalar == CpuParallel` determinism, 19/19 `insim` oracle match** (`1769 us`, `222,159.41 deltas/sec`).
- `(cd apps/svpp-studio && npm test && npm run build)`: **18/18 Vitest tests passed** (`4/4` test files including `hostContract.test.tsx`, `themes.test.ts`, `backend.test.ts`, `App.test.tsx`), `tsc --noEmit` & Vite production bundle clean (`svpp-studio-ui@0.8.0`).

## Pending User Actions

- Review and merge `feat/v090-hardening` into `main` (and push to `origin` + remove `out/wt/*` worktrees when confirmed).
- Proceed to Phase 2 (Tracks 3 & 4: Accellera fork upstream hardening & libFuzzer / differential RTL corpus fuzzing).
- When ready, run `./scripts/install_macos_app.sh` to reinstall `/Applications/SV++.app` (with D3 icon) and `~/.local/bin/sv++`.
