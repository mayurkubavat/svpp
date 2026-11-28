---
date: 2026-11-28
milestone: v0.6.0
tags: [svl, cpp23, dpi, vpi, cocotb, systemc, sva, provenance, hvl]
status: complete
---

# `v0.6.0` — Track 1 (Runtime & CLI Parity) + Track 2 (Verification Depth & SystemC 3.0 Rung-3)

Implemented on branch `feat/v0.6-tracks-1-2` off `main` (`8d418ae`), keeping 100% pure C++23 (`-fno-exceptions -fno-rtti`, `std::expected`), strict acyclic library DAG, zero-HTTP core purity, and the Simulation-Only HVL boundary (`rand`/`constraint`/`covergroup` still rejected with exit code `4`).

## Track 1: End-to-End Runtime & CLI Parity

1. **Live DPI-C & VPI / Real Python `cocotb 2.1.0`:**
   - Wired `svl_dpi` into `svl_ir`/`svl_frontend`/`svl_sim` via an abstract `sim::DpiDispatcher` hook so `svl_sim` never includes `svl_dpi` or `dlopen`. Verified live SV `import "DPI-C"` calling C and C calling back into SV via `export "DPI-C"` (`svl_dpi_invoke_export`).
   - Implemented all 16 IEEE 1800-2023 §36–§38 Annex K VPI routines required by `cocotb 2.1.0`'s `libcocotbvpi_icarus.so` (including `vpiInstance = 745` in `vpi_iterate`, `GPI_USERS = "<libpython>;<pygpi_entry>"`, and `ENABLE_EXPORTS ON` + `RetainVpiAbiSymbols()`). Verified real Python `@cocotb.test()` (`Clock` + `RisingEdge` + `Timer`, `TESTS=1 PASS=1 FAIL=0`) on `dev`, `asan-ubsan`, `tsan`, and `release`.
2. **Full `svl` CLI Surface (`apps/svl/main.cpp`):**
   - Added `inspect`, `cone`, `x-origin`, `wave-window`, `diff-traces`, `diagnose`, `cosim`, `cocotb`, `-f`/`-F` filelist parsing (comments, `+incdir+`, `+define+`, relative `-F`), `-sv_lib`, `--vpi`, and `--stats-json`.
3. **Studio Host RPC Completion (`apps/svl-studio/host/`):**
   - Wired `ask_ollama`, `diagnose_ollama` (`libs/svl_ai`), `run_diff_traces` (`WaveDb::DiffTraces`), and native macOS `NSOpenPanel` (`pick_native_file` in `host_macos.mm`, graceful `null` fallback on Linux/headless).
   - **ASan catch:** Caught and fixed a real `stack-use-after-scope` in `BuildWorkspaceSummaryJsonUnlocked()` where `yyjson_mut_obj_add_str` referenced a temporary `fmt::format(...)` `c_str()`; switched to `yyjson_mut_obj_add_strncpy`.

## Track 2: Verification Depth & SystemC 3.0 Rung-3 Expansion

1. **Full 10-Fixture Accellera SystemC 3.0 Rung-3 Suite (`tests/cosim/svl_sc_accellera_test.cpp`):**
   - Extended `libs/svl_sc` with `SettleDeltas()` (ordering `OnPostponed` as `AdvanceTo -> WritePort -> SettleDeltas -> ReadPort`) and `compare_start_time`.
   - Forked each fixture into a clean `sc_simcontext` process; verified **18/18** clean + bug/xbug/XGuard sub-runs across all 10 fixture families (`comb_alu`, `pipelined_alu`, `sync_fifo`, `rr_arbiter`, `cdc_async_rst_multiclk`, `wide_crypto_delta`, `axi_lite_regbank`, `dma_quantum_tlm`, `sig_types_probe`, `x_leak_guard`).
   - **Real kernel bugs uncovered & fixed:**
     - `always_comb` self-trigger loop in `pipelined_alu` (`if (pid == driver) continue;` per IEEE 1800-2023 §9.2.2.2).
     - `OnPostponed` firing after `$finish` aborted Active before NBA in `axi_lite_regbank` (`if (!impl_->stop_requested && hook_ != nullptr)`).
2. **Branch-Decision Provenance (`BranchDecision` → `WaveDb` → Studio):**
   - Recorded runtime `if`/`case` condition text, evaluated compact SV value, arm index, and `file:line` via `PhaseHook::OnBranchDecision`.
   - Attached causal `branches` to `DriverConeNode` in `ActiveDriverCone` and `FindXOrigin` (`svl.evidence/1`) and surfaced clickable jump pills in Studio `SourceView`.
3. **IEEE 1800-2023 §16 SVA Runtime Monitors:**
   - Parsed, lowered (with named `property`/`sequence` formal substitution), and evaluated immediate (`assert`/`assume`/`cover`) and concurrent SVA (`@(posedge/negedge clk)`, `disable iff`, `|->`, `|=>`, `##N`, `##[m:n]`, `$past`/`$rose`/`$fell`/`$stable`) via a multi-attempt Observed-region NFA with preponed per-clock history.
   - Emitted structured `AssertionEvent`s (`pass`/`fail`/`vacuous`/`cover`/`disabled`) into `WaveDb`, `RunResult`, CLI `--stats-json`, `svl_mcp`, and Studio.
4. **Richer SV RTL/HVL Coverage (`tests/sim/svl_hvl_v06_test.cpp`):**
   - `super.new(...)` & `super.method(...)` base dispatch preserving `this`.
   - Parameterized classes (`class Box #(type T = logic [7:0], int SCALE = 2)`) with compile-time specialization mangling across module and local declarations.
   - `extern` out-of-block class methods & constructors (`function Box::new(...)`, `function int Box::scaled()`).
   - Runtime checked `$cast(dest, src)` for class inheritance chains (including `null`) and enum membership (both function `0`/`1` and task `ErrorCode::kRuntime` forms).
   - Positive clocking block `input #N` (timestamped signal history lookup at `now - skew`) and `output #N` (delayed time-wheel drive at `now + skew`).
   - Full `enum` methods (`.first()`, `.last()`, `.next(N)`, `.prev(N)` with wrap-around, `.num()`, `.name()`).
   - Structured `disable <named_block>;` stack unwinding across nested loops & blocks.
   - `process::self()` fine-grained control (`.status()` returning `FINISHED`/`RUNNING`/`WAITING`/`SUSPENDED`/`KILLED`, `.kill()`, `.suspend()`, `.resume()`, `.await()`).
   - File I/O system tasks/functions (`$fopen`, `$fclose`, `$fwrite`, `$fdisplay`, `$fscanf`, `$feof`, `$fgets`, plus `$readmemh`/`$readmemb`).

## Verification Results

- `./scripts/gate.sh`: **ALL 6 STAGES PASSED** (`clang-format`, `dev` 47/47, `clang-tidy -warnings-as-errors=*`, DAG + zero-HTTP purity, `asan-ubsan` 46/46, `tsan` 46/46, `release` 47/47).
- `python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"`: **19/19 passed**, 19/19 determinism, 19/19 `insim` parity (`1,405 µs`, `279,715.3 deltas/sec`).
- `(cd apps/svl-studio && npm test && npm run build)`: **10/10 Vitest**, `tsc --noEmit`, Vite bundle clean.
- `./out/build/release/tests/svl_sc_accellera_test`: **18/18 sub-runs PASSED** (all 10 Accellera SystemC 3.0.3 + TLM-2.0 fixtures).
- `svl cocotb tests/fixtures/cocotb/cocotb_counter.sv --module test_cocotb_counter --pythonpath tests/fixtures/cocotb --max-time 500`: **`cocotb v2.1.0` — `TESTS=1 PASS=1 FAIL=0 SKIP=0`**.
