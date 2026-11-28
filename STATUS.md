# STATUS — svl

> Private GitHub repository (`https://github.com/mayurkubavat/svl`; local clone `~/Silicon/git/svl`, symlinked at `~/Silicon/active/svl`). Update before ending a session.

## Current Milestone

**`v0.6.0` — Track 1 (End-to-End Runtime & CLI Parity) + Track 2 (Verification Depth & SystemC 3.0 Rung-3 Expansion) complete on branch `feat/v0.6-tracks-1-2` (branched off `main` @ `8d418ae`, where `v0.5.0` C++23 `C0`–`C6` merged).**

- **100% Pure Modern C++23:** `-std=c++23 -fno-exceptions -fno-rtti` in all core libraries, `std::expected<T, svl::Error>`, zero Rust, zero third-party `slang`, zero Tauri.
- **Strict Acyclic Library DAG & Zero-HTTP Core Purity:** Verified by `scripts/gate.sh` Stage 4 — only `libs/svl_ai` and `apps/svl-studio/host` touch loopback POSIX sockets; `libs/svl_sim` stays free of frontend/DPI/VPI/AI/HTTP dependencies via abstract hooks (`DpiDispatcher`, `PhaseHook`, cooperative VPI scheduling).
- **Simulation-Only HVL Boundary Preserved:** `rand`/`randc`/`constraint`/`covergroup`/`coverpoint`/`cross` continue to be rejected with `ErrorCode::kUnsupportedConstruct` (exit code `4`).

## Implemented Milestones

| Milestone | Scope | Key Modules / Highlights |
| --- | --- | --- |
| **`v0.5.0` (`C0`–`C6`, merged on `main`)** | 100% pure C++23 clean-room compiler, kernel, evidence engine, MCP, SystemC/DPI/VPI foundations, zero-Rust Studio host | `libs/svl_{base,lang,ir,frontend,sim,wavedb,query,mcp,ai,sc,dpi,vpi}`, `apps/svl`, `apps/svl-studio` |
| **`v0.6.0` Track 1.1** | Live DPI-C & VPI / real Python `cocotb 2.1.0` execution | `libs/svl_dpi` (`DpiRuntime`, `import`/`export "DPI-C"`, `svl_dpi_invoke_export`), `libs/svl_vpi` (16 IEEE 1800 §36–§38 Annex K symbols + `GPI_USERS` bootstrap for `libcocotbvpi_icarus.so`), `tests/fixtures/cocotb/` |
| **`v0.6.0` Track 1.2** | Full `svl` CLI subcommands & filelists | `apps/svl/main.cpp`: `inspect`, `cone`, `x-origin`, `wave-window`, `diff-traces`, `diagnose`, `cosim`, `cocotb`, `-f`/`-F` filelists (`+incdir+`, `+define+`, relative `-F`), `-sv_lib`, `--vpi`, `--stats-json` |
| **`v0.6.0` Track 1.3** | Studio Host RPC completion | `apps/svl-studio/host/`: `ask_ollama`, `diagnose_ollama` (`libs/svl_ai`), `run_diff_traces` (`WaveDb::DiffTraces`), native macOS `NSOpenPanel` (`pick_native_file` in `host_macos.mm`, graceful fallback on Linux/headless) |
| **`v0.6.0` Track 2.1** | Full 10-fixture Accellera SystemC 3.0 Rung-3 lockstep suite | `libs/svl_sc` (`SettleDeltas`, `compare_start_time`), `libs/svl_sim` (`always_comb` self-trigger fix, `$finish` Postponed suppression), `tests/cosim/svl_sc_accellera_test.cpp` (**18/18** clean + bug/xbug/XGuard sub-runs across all 10 fixture families) |
| **`v0.6.0` Track 2.2** | Runtime branch-decision provenance & source attribution | `BranchDecision` (`if`/`case` condition, evaluated value, arm, `file:line`) in `svl_sim` → `WaveDb` (`ActiveDriverCone` & `FindXOrigin` `svl.evidence/1` `branches` array) → `svl_mcp` → Studio `SourceView` clickable branch pills |
| **`v0.6.0` Track 2.3** | IEEE 1800-2023 SVA runtime monitors | Immediate (`assert`/`assume`/`cover` + pass/fail action blocks) and concurrent SVA (`assert`/`assume`/`cover property`, named `property`/`sequence` expansion, `@(posedge/negedge clk)`, `disable iff`, `\|->`, `\|=>`, `##N`, `##[m:n]`, `$past`/`$rose`/`$fell`/`$stable`) with structured `AssertionEvent`s in `WaveDb`, CLI, MCP, and Studio |
| **`v0.6.0` Track 2.4** | Richer SV RTL/HVL language coverage | `super.new(...)`/`super.method(...)`, parameterized classes (`class Box #(type T, int N)`), `extern` out-of-block class methods (`Foo::bar`/`Foo::new`), checked `$cast(dest, src)` (class & enum, function & task forms), clocking positive `input #N` / `output #N` skews, `enum` methods (`.first/.last/.next/.prev/.num/.name`), `disable <named_block>`, `process::self()` (`.status/.kill/.suspend/.resume/.await`), file I/O (`$fopen`/`$fclose`/`$fwrite`/`$fdisplay`/`$fscanf`/`$feof`/`$fgets`/`$readmemh`/`$readmemb`) |

## Verification Summary (`feat/v0.6-tracks-1-2`)

- `./scripts/gate.sh`: **ALL 6 STAGES PASSED** (`clang-format`, `dev` 47/47, `clang-tidy -warnings-as-errors=*` on 22 files, strict acyclic DAG + zero-HTTP purity, `asan-ubsan` 46/46, `tsan` 46/46, `release` 47/47).
- `python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"`: **19/19 passed, 19/19 `CpuScalar == CpuParallel` determinism, 19/19 `insim` oracle match** (`1,405 µs` total wall time, `279,715.3 deltas/sec`).
- `(cd apps/svl-studio && npm test && npm run build)`: **10/10 Vitest tests passed**, `tsc --noEmit` & Vite production bundle clean.
- `./out/build/release/tests/svl_sc_accellera_test`: **18/18 sub-runs PASSED** across all 10 Accellera SystemC 3.0.3 + TLM-2.0 fixtures.
- `COCOTB_RESULTS_FILE=/tmp/svl_cocotb_verify.xml ./out/build/release/apps/svl/svl cocotb tests/fixtures/cocotb/cocotb_counter.sv --module test_cocotb_counter --pythonpath tests/fixtures/cocotb --max-time 500`: **`cocotb v2.1.0` on `svl 0.6.0` — `TESTS=1 PASS=1 FAIL=0 SKIP=0` (`71.00 ns`, `215,124.80 ns/s`)**.

## Pending User Actions

- Review and merge `feat/v0.6-tracks-1-2` into `main` (and push to `origin` when desired).
- Optionally reinstall `/Applications/SVL.app` and `~/.local/bin/svl` from the `v0.6.0` release build.
