# STATUS — sv++ (`svpp`)

> Private GitHub repository (currently `mayurkubavat/svl`, pending user rename to `mayurkubavat/svpp`; local clone `~/Silicon/git/svl`). Update before ending a session.

## Current Milestone

**`v0.8.0` — Modularization, Atomic `svl` → `sv++` (`svpp`) Rename, Apple Calendar–Style Icon & Swappable Studio Theme Engine complete on branch `feat/svpp-modular-and-theme` (branched off `main` @ `22b4056`).**

- **Pass A — Zero-Behavior-Change Modularization + File-Size Guardrail:** All 10 `.cpp` megafiles exceeding 1,000 LOC (`lower.cpp`, `kernel.cpp`, `parser.cpp`, `lp_engine.cpp`, `fc4sc_collector.cpp`, `main.cpp`, `crave_solver.cpp`, `wavedb.cpp`, `vpi.cpp`, `server.cpp`) split into cohesive **180–912 LOC** translation units sharing private `src/*_internal.hpp` headers, with an automated Stage 4 file-size guardrail in `scripts/gate.sh` (warn >800 LOC, fail >1,200 LOC).
- **Pass B — Atomic `svl` → `sv++` (`svpp`) Rename + Apple Calendar Logo & Swappable Theme Engine:**
  - Renamed `libs/svl_*` → `libs/svpp_*`, `include/svl/` → `include/svpp/`, `apps/svl` → `apps/svpp`, `apps/svl-studio` → `apps/svpp-studio`, `namespace svl` → `namespace svpp`, CMake targets/options `SVPP_ENABLE_*`, evidence schemas `svpp.evidence/1`, MCP server `"svpp"`, and test suites `svpp_*_test.cpp`.
  - Added CMake `POST_BUILD` symlink `sv++ -> svpp` beside `svpp`; both `sv++ --version` and `svpp --version` report `sv++ 0.8.0 (C++23)`.
  - Added deterministic Apple Calendar–style icon generator (`scripts/generate_app_icon.py`) generating `apps/svpp-studio/assets/svpp-icon.svg`, `public/favicon.svg`, `public/logo.svg`, and macOS `AppIcon.icns`, and updated `scripts/install_macos_app.sh` for `/Applications/SV++.app` (`com.mayurkubavat.svpp`) + `~/.local/bin/sv++`.
  - Built Swappable Studio Theme Engine (`apps/svpp-studio/src/themes.ts`) with 4 presets (`apple-calendar-light` default, `apple-calendar-dark`, `silicon-dark`, `high-contrast`) wired across App chrome, Dockview, CodeMirror 6 `Compartment`, and `TraceView` `<canvas>`, persisted in `localStorage["svpp.theme"]`, with top-bar switcher dropdown and Vitest coverage.
- **100% Pure Modern C++23 Core:** `-std=c++23 -fno-exceptions -fno-rtti` in all core libraries (`libs/svpp_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`), `std::expected<T, svpp::Error>`, zero Rust, zero third-party `slang`, zero Tauri, and **zero** link/header dependency on `systemc-lp`, `libtcl`, `SystemC`, `uvm-systemc`, `crave`, `fc4sc`, `z3`, `cudd`, or `Boost`.

## Implemented Milestones

| Milestone | Scope | Key Modules / Highlights |
| --- | --- | --- |
| **`v0.5.0` (`C0`–`C6`)** | 100% pure C++23 clean-room compiler, kernel, evidence engine, MCP, SystemC/DPI/VPI foundations, zero-Rust Studio host | `libs/svpp_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`, `apps/svpp`, `apps/svpp-studio` |
| **`v0.6.0` (Track 1 & Track 2)** | Live DPI-C & VPI / `cocotb 2.1.0`, full CLI & filelists, Studio RPCs, 10-fixture SystemC 3.0.3 Rung-3 suite, branch provenance, IEEE 1800-2023 SVA, HVL/OOP/file-I/O | `libs/svpp_{dpi,vpi,sc,wavedb,mcp}`, `apps/svpp`, `apps/svpp-studio/host` |
| **`v0.7.0` (`M7.0`–`M7.5`)** | IEEE 1800-2023 §18 CRV (`libs/svpp_crave`: `Z3`/`CUDD`, `randc`, `dist`, `solve..before`, UNSAT cores) & §19 Functional Coverage (`libs/svpp_fc4sc`: isolated `fc4sc::global`, arity 2..8 `cross`, UCIS XML, `Snapshot`/`Restore`), closed-loop CDG (`fc4sc_crave.hpp`), 27-tool `svpp_mcp` | `libs/svpp_{crave,fc4sc}`, `tests/crv_cov/svpp_{crave,crave_diff,fc4sc,fc4sc_oracle,cdg}_test.cpp`, `docs/internals/08-v07-crv-coverage-plan.md` |
| **`v0.8.0` (`M8.0`–`M8.4`)** | IEEE 1801 UPF 3.1 low-power (`libs/svpp_lp` via `systemc-lp`, 4-state `Logic4` `X` + 2-state policies, isolation, retention, dual-rail SRAM, static lint, `import UPF::*;` DPI-C), `WaveDb`/`FindXOrigin` power-collapse attribution, 28-tool `svpp_mcp` (`+power_summary`), unified 5-fork Accellera co-sim | `libs/svpp_lp/`, `tests/lp/svpp_lp{,_evidence}_test.cpp`, `tests/cosim/svpp_lp_uvm_cosim_test.cpp`, `docs/internals/09-v08-upf-low-power-plan.md` |
| **`v0.8.0` Modularization, `sv++` Rename & Theme** | Pass A split of all 10 `>1,000` LOC `.cpp` megafiles + Stage 4 file-size guardrail; Pass B atomic `svl` → `sv++` (`svpp`) rename, Apple Calendar `sv++` icon generator, and 4-preset swappable Studio theme engine (default Apple Calendar Light) | `scripts/{gate.sh,generate_app_icon.py,install_macos_app.sh,eval_harness.py}`, `apps/svpp/`, `apps/svpp-studio/src/themes.ts`, `docs/internals/10-svpp-modular-rename-and-theme.md` |

## Verification Summary (`feat/svpp-modular-and-theme`)

- `./scripts/gate.sh`: **ALL 6 STAGES PASSED** (`clang-format`, `dev` **79/79** in `4.64s`, `clang-tidy -warnings-as-errors=*` on all **58** library `.cpp` files, strict acyclic DAG + zero-HTTP + leaf-adapter purity + file-size guardrail with max `.cpp` = `990` LOC, `asan-ubsan` **78/78** in `7.33s`, `tsan` **78/78** in `33.57s`, `release` **79/79** in `2.69s`) with `SVPP_ENABLE_CRAVE=ON`, `SVPP_ENABLE_FC4SC=ON`, `SVPP_ENABLE_LP=ON`, `SVPP_HAS_UVM_SYSTEMC=ON`.
- Clean Sim-Only / LP-OFF build (`cmake -S . -B out/build/sim-only -DSVPP_ENABLE_CRAVE=OFF -DSVPP_ENABLE_FC4SC=OFF -DSVPP_ENABLE_LP=OFF -G Ninja`): **50/50 CTest passed** (`1.29s`), zero CRAVE/FC4SC/LP dependencies.
- `out/build/release/apps/svpp/sv++ --version` and `out/build/release/apps/svpp/svpp --version`: both output `sv++ 0.8.0 (C++23)`.
- `python3 scripts/eval_harness.py --svpp "$(pwd)/out/build/release/apps/svpp/sv++"`: **19/19 passed, 19/19 `CpuScalar == CpuParallel` determinism, 19/19 `insim` oracle match** (`1441 us`, `272,727.27 deltas/sec`).
- `(cd apps/svpp-studio && npm test && npm run build)`: **13/13 Vitest tests passed** (`3/3` test files including `themes.test.ts` and `App.test.tsx`), `tsc --noEmit` & Vite production bundle clean (`svpp-studio-ui@0.8.0`).
- `python3 scripts/generate_app_icon.py --icns out/test-icon/AppIcon.icns`: valid macOS `AppIcon.icns` (`Mac OS X icon, 174098 bytes, "ic12" type`), verified via `file` and `iconutil -c iconset`.

## Pending User Actions

- Review and merge `feat/svpp-modular-and-theme` into `main` (and push to `origin` when desired).
- When ready, rename GitHub repository (`gh repo rename svpp`), rename local directory (`~/Silicon/git/svl` → `~/Silicon/git/svpp`), update `~/Silicon/active/svpp` symlink, and run `./scripts/install_macos_app.sh` to install `/Applications/SV++.app` and `~/.local/bin/sv++`.
- Review and upstream-patch the 34 flushed Accellera fork issues cataloged in `research/fork-issues-flushed.md`.
