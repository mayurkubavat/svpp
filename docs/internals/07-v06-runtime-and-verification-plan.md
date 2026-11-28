# 07 — `v0.6.0` Track 1 & Track 2 Implementation Plan

> **Branch:** `feat/v0.6-tracks-1-2` (off `main` @ `8d418ae`)
> **Scope:** Track 1 (End-to-End Runtime & CLI Parity) + Track 2 (Verification Depth & SystemC 3.0 Rung-3 Expansion)
> **Invariants:** 100% Pure C++23 (`-std=c++23 -fno-exceptions -fno-rtti`), strict acyclic library DAG, zero-HTTP core purity, simulation-only HVL boundary (`rand`/`constraint`/`covergroup` exit code `4`).

---

## 1. Library DAG Impact (Zero Cycles, Zero Purity Regressions)

```text
svl_base
  ├── svl_lang       (+ SVA AST, parameterized class, extern methods, enum metadata)
  ├── svl_ir         (+ SimDpiImport/Export, SimAssertion, BranchLoc metadata, EnumTypeMeta)
  └── svl_frontend   (ONLY crate importing both svl_lang & svl_ir)
svl_ir ──▶ svl_sim   (+ DpiDispatcher hook, VPI callback scheduling, PhaseHook::OnBranchDecision,
                       PhaseHook::OnAssertionEvent, SVA runtime engine, file I/O, process::self)
            ├── svl_dpi    (implements svl::sim::DpiDispatcher via dlopen + IEEE §35 svdpi.h)
            ├── svl_vpi    (full 16-symbol IEEE §36-§38 VPI ABI for cocotb 2.1.0 + libcocotbvpi)
            ├── svl_wavedb (+ branch provenance log, assertion event log, richer svl.evidence/1)
            │     ├── svl_query
            │     │     └── svl_mcp (+ assertion summary & branch provenance in evidence)
            │     ├── svl_sc    (10-fixture Accellera SystemC 3.0 Rung-3 lockstep coverage)
            │     └── svl_ai    (ISOLATED loopback-only POSIX HTTP -> 127.0.0.1:11434)
            └── apps/svl & apps/svl-studio/host (link higher layers cleanly)
```

Notice `libs/svl_sim` never includes `svl/dpi/*` or `svl/vpi/*` — it exposes abstract hooks (`DpiDispatcher`, `PhaseHook`, external VPI scheduling methods on `Kernel`) so `scripts/gate.sh` Stage 4 remains strictly satisfied.

---

## 2. Track 1: End-to-End Runtime & CLI Parity

### 1.1 Live DPI-C & VPI / `cocotb 2.1.0` Execution
- **DPI-C (`libs/svl_lang`, `svl_ir`, `svl_frontend`, `svl_sim`, `svl_dpi`, `apps/svl`):**
  - Elaborate and lower `import "DPI-C"` and `export "DPI-C"` declarations (`SimDpiImport`, `SimDpiExport`, `DpiCallIrExpr`, `DpiCallIrStmt`).
  - Add `DpiDispatcher` abstract hook to `svl::sim::Kernel` + `Kernel::InvokeSubprogramById` for `export "DPI-C"` C→SV callbacks.
  - Implement `svl::dpi::DpiRuntime` in `libs/svl_dpi` loading `-sv_lib <path>` shared libraries via `dlopen`, marshaling `int`/`int64_t`/`unsigned`/`double`/`const char*`/`svLogicVecVal*`/`svBitVecVal*` and `output`/`inout` args, setting `svSetScope`, and registering `export "DPI-C"` trampolines.
  - Wire `-sv_lib <path>` into `apps/svl/main.cpp` (with `ENABLE_EXPORTS ON` on `svl` so loaded `.dylib`/`.so` resolve `svdpi.h` symbols).
  - **Check:** End-to-end SV + compiled-C `.dylib`/`.so` test in `tests/cosim/svl_c5_test.cpp` (both `import` and `export` live inside SV `initial`/`always` blocks) + CLI `-sv_lib` test.
- **VPI / `cocotb 2.1.0` (`libs/svl_sim`, `libs/svl_vpi`, `apps/svl`):**
  - Implement all 16 VPI symbols required by `libcocotbvpi_icarus.so` (`vpi_chk_error`, `vpi_control`, `vpi_free_object`, `vpi_get`, `vpi_get_str`, `vpi_get_time`, `vpi_get_value`, `vpi_get_vlog_info`, `vpi_handle`, `vpi_handle_by_index`, `vpi_handle_by_name`, `vpi_iterate`, `vpi_put_value`, `vpi_register_cb`, `vpi_remove_cb`, `vpi_scan`).
  - Extend `svl::sim::Kernel` with cooperative VPI event integration: `ScheduleCallback(delay, cb)`, `ScheduleReadWriteSynch(cb)`, `ScheduleReadOnlySynch(cb)`, `ScheduleNextSimTime(cb)`, `RequestFinish()`, and `VpiDeposit`/`VpiForce`/`VpiRelease` that properly wake sensitive RTL processes.
  - Wire `--vpi <lib>` and `svl cocotb <files...> --module <py_mod> [--top <mod>] [--python <bin>]` in `apps/svl/main.cpp`.
  - **Check:** Real Python `@cocotb.test()` test driving clocks/inputs, awaiting `Timer` & `RisingEdge`, checking DUT outputs end-to-end against `svl` using host `cocotb 2.1.0`.

### 1.2 Full CLI Subcommand Surface (`apps/svl`)
- Subcommands: `inspect`, `cone`, `x-origin`, `wave-window`, `diff-traces`, `diagnose`, `cosim`, `cocotb`, `mcp`.
- Filelists: `-f <filelist>` (paths relative to CWD) and `-F <filelist>` (paths relative to filelist directory), supporting `//` / `#` / `/* */` comments, `+incdir+`, `+define+`, `-I`, `-D`, nested `-f`/`-F`.
- `--stats-json` output (signal/process/net/scope/delta/wall_us/assertion summary).
- **Check:** Dedicated CLI test suite (`tests/cli/svl_cli_test.cpp`) exercising every subcommand, `-f`/`-F`, `--stats-json`, `-sv_lib`, `--vpi`, and `cocotb`.

### 1.3 Studio Host RPC Completion (`apps/svl-studio/host` & `apps/svl-studio/src`)
- Wire `ask_ollama` and `diagnose_ollama` in `StudioController` via `svl::ai::AiCompanion` (grounded in live `WaveDb` `FindXOrigin`/`ActiveDriverCone` evidence; clean fallback message if Ollama is offline).
- Wire `run_diff_traces` via `WaveDb::LoadVcd` or `CompileFiles` + `WaveDb::DiffTraces` against the active workspace.
- Wire native macOS `NSOpenPanel` (`PickNativeFile()` in `host_macos.mm`, dispatched on main queue) with graceful `std::nullopt` fallback on Linux/headless (`host_linux.cpp` + unit test hook).
- Ensure `focused_source` updates from `ActiveDriverCone`/`FindXOrigin` and `EvidencePacket` JSON matches `apps/svl-studio/src/types.ts` (`branches`, `focused_source`, `assertions`).
- **Check:** Extended `tests/studio/svl_c6_studio_test.cpp` + `(cd apps/svl-studio && npm test && npm run build)`.

---

## 3. Track 2: Verification Depth & SystemC 3.0 Rung-3 Expansion

### 2.1 Full 10-Fixture Accellera SystemC 3.0 Rung-3 Lockstep Suite
- Extend `libs/svl_sc` (wide `sc_bv`/`sc_lv` >64b helpers, multi-clock/async-reset support, per-port skew/reset tolerance options if needed).
- Expand `tests/cosim/svl_sc_accellera_test.cpp` to run all 10 fixture pairs under `tests/fixtures/systemc/` in-process against Accellera SystemC 3.0.3:
  1. `comb_alu` (clean match + `_bug` divergence)
  2. `pipelined_alu` (clean match + `_bug` divergence)
  3. `sync_fifo` (clean match + `_xbug` divergence)
  4. `rr_arbiter` (clean match + `_bug` divergence)
  5. `cdc_async_rst_multiclk` (multi-clock + async reset clean match + `_bug` divergence)
  6. `wide_crypto_delta` (128-bit wide vectors + delta-cycle chain clean match + `_bug` divergence)
  7. `axi_lite_regbank` (AXI4-Lite RTL ↔ TLM-2.0 `TlmRegBankTarget` clean match + `_bug` divergence)
  8. `dma_quantum_tlm` (DMA burst RTL ↔ TLM-2.0 quantum-keeper `DmaQuantumRef` + `SramTlmTarget`)
  9. `sig_types_probe` (signed/unsigned/wide/4-state `sc_lv`/`sc_bv`/`sc_int`/`sc_uint` probe)
  10. `x_leak_guard` (SV→SC 2-state `XGuard` detection on `x_pipe_dut` ↔ `XSinkRef`/`XSinkConsumer`)
- **Check:** `ctest -R SvlScAccelleraNativeCosim --output-on-failure` (all 10 fixtures verified).

### 2.2 Branch-Decision Provenance & Source Attribution
- Add `BranchOutcome` struct (`uint64_t time`, `uint32_t delta`, `ProcessId proc`, `SourceLoc loc`, `std::string kind` (`"if"`/`"case"`), `std::string condition`, `std::string evaluated`, `bool taken`, `int32_t arm_index`).
- Lower condition text / source location in `svl_frontend` onto `IfIrStmt` and `CaseIrStmt`.
- Emit `PhaseHook::OnBranchDecision(const BranchOutcome&)` from `svl::sim::Kernel` on every `if`/`else`/`case` execution.
- Store branch provenance in `WaveDb` indexed by `(ProcessId, time, delta)`, attach matching `branches` to `DriverConeNode` in `ActiveDriverCone` and `FindXOrigin`, serialize into `svl.evidence/1` JSON, propagate to `svl_mcp`, and highlight/jump in Studio `SourceView` (`focused_source` + branch badges).
- **Check:** Dedicated unit tests in `tests/wavedb/svl_c4_test.cpp` & `tests/studio/svl_c6_studio_test.cpp` verifying exact `file:line`, `condition`, `evaluated`, and `taken` attribution.

### 2.3 IEEE 1800-2023 SVA Runtime Monitors
- **Frontend (`svl_lang`, `svl_ir`, `svl_frontend`):**
  - Immediate `assert` / `assume` / `cover` with optional `pass_stmt` / `else fail_stmt` and optional label.
  - Concurrent `assert property`, `assume property`, `cover property`, named `property ... endproperty` and `sequence ... endsequence` (with optional formal args), clocking event `@(posedge/negedge clk)`, `disable iff (expr)`, implication `|->` (overlapping) and `|=>` (non-overlapping), cycle delays `##N` and `##[m:n]`, sampled-value functions `$past(expr[, n])`, `$rose(expr)`, `$fell(expr)`, `$stable(expr)`.
- **Runtime (`svl_sim`, `svl_wavedb`, `svl_mcp`, `apps/svl`, Studio):**
  - Preponed-sampled value history buffer per clock edge for `$past`/`$rose`/`$fell`/`$stable`.
  - Multi-threaded attempt evaluator per concurrent assertion supporting overlapping attempts, `disable iff` async abort, `|->` / `|=>` vacuous pass vs non-vacuous pass vs cycle-accurate fail, and `##N` / `##[m:n]` sequence expansion.
  - Emit structured `AssertionEvent` (`pass`/`fail`/`vacuous`/`cover`, label, kind, time, cycle, `SourceLoc`, message) via `PhaseHook::OnAssertionEvent` into `WaveDb`, `RunResult`, CLI `--stats-json`, `svl_mcp`, and Studio summary.
- **Check:** Dedicated SVA test suite in `tests/sim/svl_sva_test.cpp`.

### 2.4 Richer SV RTL/HVL Language Coverage
- `super.new(...)` and `super.method(...)` dispatch (resolving base class constructor/vtable entry).
- Parameterized classes (`class Box #(type T = int, int N = 4);` with specialized `Box #(logic [7:0], 8)`).
- `extern` class method declarations and out-of-block definitions (`function void Foo::bar();`).
- `$cast(dest, src)` checked runtime cast for class inheritance hierarchy & enums (both task form raising runtime error on failure and function form returning `1`/`0`).
- Clocking block positive input/output skews (`input #1`, `output #2`, `default input #1step output #0`) with input sampling offset & delayed output drives.
- `enum` type metadata & methods (`.first()`, `.last()`, `.next(N)`, `.prev(N)`, `.num()`, `.name()`).
- `disable <named_block>;` structured exit from named `begin : lbl ... end` blocks and enclosing loops.
- `process::self()` fine-grained process control (`.status()`, `.kill()`, `.suspend()`, `.resume()`, `.await()`).
- File I/O system tasks/functions: `$fopen`, `$fclose`, `$fwrite`, `$fdisplay`, `$fscanf`, `$feof`, `$fgets`, `$readmemh`, `$readmemb`.
- **Check:** Comprehensive tests in `tests/sim/svl_hvl_test.cpp` covering every construct.

---

## 4. Mandatory Final Verification Gate
1. `./scripts/gate.sh` (all 6 stages green)
2. `python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"` (19/19 parity + determinism)
3. `(cd apps/svl-studio && npm test && npm run build)`
4. `ctest --preset release -R SvlScAccelleraNativeCosim --output-on-failure` (all 10 Accellera SystemC 3.0 fixtures)
5. Real Python `@cocotb.test()` execution via `svl cocotb` / `libcocotbvpi_icarus.so`
