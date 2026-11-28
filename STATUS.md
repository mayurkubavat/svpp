# STATUS — svl

> Private GitHub repository (`https://github.com/mayurkubavat/svl`; local clone `~/Silicon/git/svl`, symlinked at `~/Silicon/active/svl`). Update before ending a session.

## Current Milestone

**`v0.8.0` — IEEE 1801 UPF 3.1 Low-Power Simulation (`libs/svl_lp` via `systemc-lp`, 4-state `Logic4`, `WaveDb`/`FindXOrigin` power-collapse attribution, `package UPF;` DPI-C, 28-tool MCP `+power_summary`, and unified 5-fork Accellera co-verification) complete on branch `feat/v0.8-upf-lp` (branched off `feat/v0.7-crave-fc4sc` @ `91a2d22`).**

- **100% Pure Modern C++23 Core:** `-std=c++23 -fno-exceptions -fno-rtti` in all core libraries (`libs/svl_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`), `std::expected<T, svl::Error>`, zero Rust, zero third-party `slang`, zero Tauri, and **zero** link/header dependency on `systemc-lp`, `libtcl`, `SystemC`, `uvm-systemc`, `crave`, `fc4sc`, `z3`, `cudd`, or `Boost`.
- **Strict Acyclic Library DAG & Leaf Adapter Purity:** Verified by `scripts/gate.sh` Stage 4 — `libs/svl_crave` (`SVL_ENABLE_CRAVE`), `libs/svl_fc4sc` (`SVL_ENABLE_FC4SC`), and `libs/svl_lp` (`SVL_ENABLE_LP`) are strict leaf adapters compiled with `-fexceptions -frtti` that implement `sim::ConstraintSolver` / `sim::CoverageCollector` / `sim::PowerIntentEngine`, catch all exceptions (`std::exception`, `std::string`, `const char*`, `...`) at the boundary, and are wired only at the `apps/svl` composition root.
- **Strict Flow A UPF 3.1 & Sim-Only / LP-OFF Parity:** Default CLI builds with CRAVE/FC4SC/LP support `--upf <file>`, `--lp-lint=off|warn|error`, `--lp-corrupt=x|flip|scramble|jitter|zero|one`, `--lp-seed <N>`, and `--lp-ucis <file>` across simulation and all evidence subcommands (`inspect`, `cone`, `x-origin`, `wave-window`, `diagnose`), plus standard SV `import UPF::*;` DPI-C (`systemc_lp_upf_pkg.sv`). Builds with `SVL_ENABLE_LP=OFF` cleanly reject `--upf` with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).

## Implemented Milestones

| Milestone | Scope | Key Modules / Highlights |
| --- | --- | --- |
| **`v0.5.0` (`C0`–`C6`, merged on `main`)** | 100% pure C++23 clean-room compiler, kernel, evidence engine, MCP, SystemC/DPI/VPI foundations, zero-Rust Studio host | `libs/svl_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`, `apps/svl`, `apps/svl-studio` |
| **`v0.6.0` (Track 1 & Track 2, merged on `main`)** | Live DPI-C & VPI / `cocotb 2.1.0`, full CLI & filelists, Studio RPCs, 10-fixture SystemC 3.0.3 Rung-3 suite, branch provenance, IEEE 1800-2023 SVA, HVL/OOP/file-I/O | `libs/svl_{dpi,vpi,sc,wavedb,mcp}`, `apps/svl`, `apps/svl-studio/host` |
| **`v0.7.0` (`M7.0`–`M7.5`, on `feat/v0.7-crave-fc4sc`)** | IEEE 1800-2023 §18 CRV (`libs/svl_crave`: `Z3`/`CUDD`, `randc`, `dist`, `solve..before`, UNSAT cores) & §19 Functional Coverage (`libs/svl_fc4sc`: isolated `fc4sc::global`, arity 2..8 `cross`, UCIS XML, `Snapshot`/`Restore`), closed-loop CDG (`fc4sc_crave.hpp`), 27-tool `svl_mcp` | `libs/svl_{crave,fc4sc}`, `tests/crv_cov/svl_{crave,crave_diff,fc4sc,fc4sc_oracle,cdg}_test.cpp`, `docs/internals/08-v07-crv-coverage-plan.md` |
| **`v0.8.0` `M8.0`** | CMake discovery (`SVL_ENABLE_LP` for `SystemCLP::systemc-lp`, `SystemC::systemc`, `UVMSystemC`), pure `sim::PowerIntentEngine` port, `PowerDomainEvent`/`PstTransitionEvent` in `svl_sim`/`svl_wavedb`, `Kernel::SetPowerIntentEngine`, Stage 4 leaf-adapter DAG check | `cmake/Dependencies.cmake`, `libs/svl_sim/include/svl/sim/lp_port.hpp`, `libs/svl_sim/`, `libs/svl_wavedb/`, `scripts/gate.sh` |
| **`v0.8.0` `M8.1`** | Leaf `libs/svl_lp` UPF 3.1 adapter: Flow A Tcl loader, `external_var_ops`/`memory_array_ops`, native 4-state `Logic4` `X` + 2-state (`flip`/`scramble`/`jitter`/`zero`/`one`), isolation clamp (`0`/`1`/`z`/`latch`), retention save/restore/hazards, dual-rail SRAM disturb, static UPF lint, `package UPF;` (`systemc_lp_upf_pkg.sv`) DPI-C, `SimProcess::write_signals` & `real` lowering | `libs/svl_lp/`, `libs/svl_{ir,frontend,sim,dpi}/`, `tests/lp/svl_lp_test.cpp` |
| **`v0.8.0` `M8.2`** | `WaveDb`/`FindXOrigin`/`ActiveDriverCone` UPF power-collapse causality attribution (`svl.evidence/1`), CLI `--upf`/`--lp-lint`/`--lp-corrupt`/`--lp-seed`/`--lp-ucis`, 28-tool `svl_mcp` (`+power_summary` via `SessionFactories`) | `libs/svl_wavedb/`, `libs/svl_mcp/`, `apps/svl/`, `tests/lp/svl_lp_evidence_test.cpp` |
| **`v0.8.0` `M8.3`** | Unified SV + `SystemC 3.0.3` (`development`) + `uvm-systemc` (`development` abstract proxies, RAL, `uvm_reg_tlm_adapter`, `sclp_uvm_reg_guard_cb`, `notify_uvm_domain_por`) + `systemc-lp` (`sclp_tlm_domain_guard` DMI invalidation) + `FC4SC` (`sclp_fc4sc` PST UCIS) + `CRAVE` (`crv_sequence_item`) co-verification & bug-flushing | `tests/cosim/svl_lp_uvm_cosim_test.cpp`, `research/fork-issues-flushed.md` |
| **`v0.8.0` `M8.4`** | Version bump `0.8.0` (`CMakeLists.txt`, `apps/svl/main.cpp`, `libs/svl_mcp/src/server.cpp`, `apps/svl-studio/package.json`), plan archive (`docs/internals/09-v08-upf-low-power-plan.md`), Obsidian devlog (`research/2026-11-28-v08-upf-low-power-stack.md`), full verification gates | `CMakeLists.txt`, `docs/internals/09-v08-upf-low-power-plan.md`, `research/`, `STATUS.md`, `AGENTS.md` |

## Verification Summary (`feat/v0.8-upf-lp`)

- `./scripts/gate.sh`: **ALL 6 STAGES PASSED** (`clang-format`, `dev` **79/79** in `3.99s`, `clang-tidy -warnings-as-errors=*` on all **25** library `.cpp` files, strict acyclic DAG + zero-HTTP + leaf-adapter purity, `asan-ubsan` **78/78** in `6.91s`, `tsan` **78/78** in `32.70s`, `release` **79/79** in `2.48s`) with `SVL_ENABLE_CRAVE=ON`, `SVL_ENABLE_FC4SC=ON`, `SVL_ENABLE_LP=ON`, `SVL_HAS_UVM_SYSTEMC=ON`.
- Clean Sim-Only / LP-OFF build (`cmake -S . -B out/build/sim-only -DSVL_ENABLE_CRAVE=OFF -DSVL_ENABLE_FC4SC=OFF -DSVL_ENABLE_LP=OFF -G Ninja`): **50/50 CTest passed** (`1.56s`), zero CRAVE/FC4SC/LP dependencies.
- `python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"`: **19/19 passed, 19/19 `CpuScalar == CpuParallel` determinism, 19/19 `insim` oracle match** (`2177 us`, `180,523.66 deltas/sec`).
- `(cd apps/svl-studio && npm test && npm run build)`: **10/10 Vitest tests passed**, `tsc --noEmit` & Vite production bundle clean (`svl-studio-ui@0.8.0`).
- Release verification suites:
  - `./out/build/release/tests/svl_lp_test`: **6/6 PASSED** (`15 ms`).
  - `./out/build/release/tests/svl_lp_evidence_test`: **3/3 PASSED** (`43 ms`).
  - `./out/build/release/tests/svl_lp_uvm_cosim_test`: **PASSED** (unified SV + SystemC + UVM-SystemC + systemc-lp + FC4SC + CRAVE UPF co-verification).
  - `./out/build/release/tests/svl_sc_accellera_test`: **18/18 sub-runs PASSED** across all 10 Accellera SystemC 3.0.3 + TLM-2.0 fixtures.
  - `./out/build/release/tests/svl_crave_diff_test`: **4/4 PASSED** (`238 ms`).
  - `./out/build/release/tests/svl_fc4sc_oracle_test`: **5/5 PASSED** (`4 ms`).
  - `./out/build/release/tests/svl_cdg_test`: **2/2 PASSED** (`35 ms`).
- Fork bug-flushing: **34 total concrete issues** (**16 new in `v0.8.0`**: `SCLP-01`..`SCLP-11`, `SYSC-01`..`SYSC-02`, `UVMSC-01`..`UVMSC-02`, `CRAVE-07`, plus 18 from `v0.7.0`: `CRAVE-01`..`CRAVE-06`, `FC4SC-01`..`FC4SC-12`) documented with file:line, reproducers, adapter defenses, and suggested upstream patches in `research/fork-issues-flushed.md`.

## Pending User Actions

- Review and merge `feat/v0.8-upf-lp` (which includes `feat/v0.7-crave-fc4sc`) into `main` (and push to `origin` when desired).
- Review and upstream-patch the 34 flushed issues cataloged in `research/fork-issues-flushed.md` into the forked Accellera `systemc`, `systemc-lp`, `uvm-systemc`, `crave`, and `fc4sc` repos.
- Optionally reinstall `/Applications/SVL.app` and `~/.local/bin/svl` from the `v0.8.0` release build.
