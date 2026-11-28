# STATUS — svl

> Private GitHub repository (`https://github.com/mayurkubavat/svl`; local clone `~/Silicon/git/svl`, symlinked at `~/Silicon/active/svl`). Update before ending a session.

## Current Milestone

**`v0.7.0` — IEEE 1800-2023 §18 CRV (`CRAVE` `Z3`/`CUDD`) & §19 Functional Coverage (`FC4SC` + UCIS XML + CDG) integration complete on branch `feat/v0.7-crave-fc4sc` (branched off `main` @ `fc6fba7`).**

- **100% Pure Modern C++23 Core:** `-std=c++23 -fno-exceptions -fno-rtti` in all core libraries (`libs/svl_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`), `std::expected<T, svl::Error>`, zero Rust, zero third-party `slang`, zero Tauri, and **zero** link/header dependency on `crave`, `fc4sc`, `z3`, `cudd`, `Boost`, or `SystemC`.
- **Strict Acyclic Library DAG & Leaf Adapter Purity:** Verified by `scripts/gate.sh` Stage 4 — `libs/svl_crave` (`SVL_ENABLE_CRAVE`) and `libs/svl_fc4sc` (`SVL_ENABLE_FC4SC`) are strict leaf adapters compiled with `-fexceptions -frtti` that implement `sim::ConstraintSolver` / `sim::CoverageCollector`, catch all exceptions (`std::exception`, `std::string`, `const char*`, `...`) at the boundary, and are wired only at the `apps/svl` composition root.
- **Default Mode & Sim-Only Parity:** Default CLI builds with CRAVE/FC4SC enable CRV & functional coverage automatically (`--seed`, `--solver z3|cudd`, `--cov-out`, `svl cov-merge`, `svl cov-report`); `--sim-only` and `SVL_ENABLE_CRAVE=OFF -DSVL_ENABLE_FC4SC=OFF` builds strictly reject `rand`/`randc`/`constraint`/`covergroup`/`coverpoint`/`cross` with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).

## Implemented Milestones

| Milestone | Scope | Key Modules / Highlights |
| --- | --- | --- |
| **`v0.5.0` (`C0`–`C6`, merged on `main`)** | 100% pure C++23 clean-room compiler, kernel, evidence engine, MCP, SystemC/DPI/VPI foundations, zero-Rust Studio host | `libs/svl_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`, `apps/svl`, `apps/svl-studio` |
| **`v0.6.0` (Track 1 & Track 2, merged on `main`)** | Live DPI-C & VPI / `cocotb 2.1.0`, full CLI & filelists, Studio RPCs, 10-fixture SystemC 3.0.3 Rung-3 suite, branch provenance, IEEE 1800-2023 SVA, HVL/OOP/file-I/O | `libs/svl_{dpi,vpi,sc,wavedb,mcp}`, `apps/svl`, `apps/svl-studio/host` |
| **`v0.7.0` `M7.0`** | CMake discovery (`SVL_ENABLE_CRAVE`, `SVL_ENABLE_FC4SC`), format-neutral CRV/Cov IR, abstract `noexcept` ports, `FeatureFlags`, Stage 4 leaf-adapter DAG check | `cmake/Dependencies.cmake`, `libs/svl_ir/include/svl/ir/{crv,cov}.hpp`, `libs/svl_sim/include/svl/sim/{crv,cov}_port.hpp`, `scripts/gate.sh` |
| **`v0.7.0` `M7.1`** | IEEE 1800-2023 §18 CRV parsing, IR lowering, and `Kernel` port dispatch (`rand`/`randc`, `constraint`, `soft`, `dist`, `solve..before`, `->`/`<->`, `inside`, `if/else`, `unique`, `foreach`, `randomize() [with]`, `std::randomize`, `pre_randomize`/`post_randomize`, `rand_mode`/`constraint_mode`) | `libs/svl_lang`, `libs/svl_ir`, `libs/svl_frontend`, `libs/svl_sim` |
| **`v0.7.0` `M7.2`** | Leaf `libs/svl_crave` adapter (`Z3`/`CUDD`, arbitrary-width `DynamicDistRefExpr`, `randc` cycle+snapshot, UNSAT cores) + differential soundness oracle | `libs/svl_crave/`, `tests/crv_cov/svl_crave_test.cpp`, `tests/crv_cov/svl_crave_diff_test.cpp` |
| **`v0.7.0` `M7.3`** | IEEE 1800-2023 §19 Functional Coverage parsing, IR lowering, and Observed-region `Kernel` dispatch (`covergroup`, `coverpoint`, `bins`/`[]`/`[N]`/`default`/`ignore_bins`/`illegal_bins`, transition bins `=>`/`[*]`/`[->]`/`[=]`, `cross` with `binsof`/`intersect`/`!`/`&&`/`||`, `option.*`/`type_option.*`, `$set_coverage_db_name`/`$load_coverage_db`) | `libs/svl_lang`, `libs/svl_ir`, `libs/svl_frontend`, `libs/svl_sim` |
| **`v0.7.0` `M7.4`** | Leaf `libs/svl_fc4sc` adapter (isolated per-`Kernel` `fc4sc::global`, bit-width-aware auto-bins, arity 2..8 `cross`, UCIS XML save/load/merge/report, in-memory `Snapshot`/`Restore`) + ground-truth oracle | `libs/svl_fc4sc/`, `tests/crv_cov/svl_fc4sc_test.cpp`, `tests/crv_cov/svl_fc4sc_oracle_test.cpp` |
| **`v0.7.0` `M7.5`** | CLI (`--sim-only`, `--seed`, `--solver z3\|cudd`, `--cov-out`, `svl cov-merge`, `svl cov-report`), `WaveDb` `IllegalBinHit`, 27-tool `svl_mcp` (`+coverage_summary`, `+unsat_diagnostics`), closed-loop CDG (`fc4sc_crave.hpp` on `rr_arbiter.sv`), fork bug-flushing catalog | `apps/svl/`, `libs/svl_wavedb/`, `libs/svl_mcp/`, `tests/crv_cov/svl_cdg_test.cpp`, `research/fork-issues-flushed.md`, `docs/internals/08-v07-crv-coverage-plan.md` |

## Verification Summary (`feat/v0.7-crave-fc4sc`)

- `./scripts/gate.sh`: **ALL 6 STAGES PASSED** (`clang-format`, `dev` **69/69**, `clang-tidy -warnings-as-errors=*` on all **24** library `.cpp` files, strict acyclic DAG + zero-HTTP + leaf-adapter purity, `asan-ubsan` **68/68**, `tsan` **68/68**, `release` **69/69** in `1.73s`).
- Clean Sim-Only build (`cmake -S . -B out/build/sim-only -DSVL_ENABLE_CRAVE=OFF -DSVL_ENABLE_FC4SC=OFF -G Ninja`): **50/50 CTest passed** (`1.24s`), zero CRAVE/FC4SC dependencies.
- `python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"`: **19/19 passed, 19/19 `CpuScalar == CpuParallel` determinism, 19/19 `insim` oracle match**.
- `(cd apps/svl-studio && npm test && npm run build)`: **10/10 Vitest tests passed**, `tsc --noEmit` & Vite production bundle clean.
- Release verification suites:
  - `./out/build/release/tests/svl_crave_diff_test`: **4/4 PASSED** (`232 ms`).
  - `./out/build/release/tests/svl_fc4sc_oracle_test`: **5/5 PASSED** (`4 ms`).
  - `./out/build/release/tests/svl_cdg_test`: **2/2 PASSED** (`33 ms` — closed-loop CDG on `rr_arbiter.sv` + 27-tool MCP `coverage_summary`/`unsat_diagnostics`).
  - `./out/build/release/tests/svl_sc_accellera_test`: **18/18 sub-runs PASSED** across all 10 Accellera SystemC 3.0.3 + TLM-2.0 fixtures.
- Fork bug-flushing: **18 concrete issues** (`CRAVE-01`..`CRAVE-06`, `FC4SC-01`..`FC4SC-12`) documented with reproducers, adapter defenses, and upstream patches in `research/fork-issues-flushed.md`.

## Pending User Actions

- Review and merge `feat/v0.7-crave-fc4sc` into `main` (and push to `origin` when desired).
- Review and upstream-patch the 18 flushed issues cataloged in `research/fork-issues-flushed.md` into the forked Accellera `crave` and `fc4sc` repos.
- Optionally reinstall `/Applications/SVL.app` and `~/.local/bin/svl` from the `v0.7.0` release build.
