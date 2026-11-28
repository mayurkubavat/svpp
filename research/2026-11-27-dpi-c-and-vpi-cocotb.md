---
date: 2026-11-27
milestone: v0.4.0
tags: [svrun, devlog, ieee1800, dpi-c, vpi, cocotb, ffi, python, verification]
status: completed
---

# 2026-11-27 — IEEE 1800-2023 DPI-C (`svrun-dpi`) + VPI & `cocotb 2.1.0` Runner (`svrun-vpi`)

Back to [[README]]. Architecture spec: [[local-ai-wavedb-architecture]]. Prior devlogs: [[2026-11-26-v0.1-and-phase2a-foundation]], [[2026-11-27-phase2b-v02-language-and-fst]], [[2026-11-27-v03-wavedb-and-local-ai]], [[2026-11-27-v04-sim-only-hvl]], [[2026-11-27-svrun-sc-rung3-cosim]].

## Architecture Summary

Both IEEE 1800-2023 foreign-language interfaces ship as optional workspace crates (`publish = false`) layered cleanly above `svrun` core, preserving `#![forbid(unsafe_code)]`, zero C/C++ dependencies, zero globals, and acyclic module boundaries in `src/` and `crates/svrun-wavedb`:

- **Safe `svrun` core seams (`src/{value,ir,frontend,backend,scheduler,session,query,lib}.rs`)**:
  - Extended `SimValue` / `HvlType` with IEEE 754 `Real` (`f64::to_bits()` for deterministic `Eq` semantics) and `Chandle(u64)` (`0` == `null`), plus real literals (`SimExpr::RealConst`) and `%f`/`%g`/`%e` display formatting.
  - Lowered `import "DPI-C" [pure|context] [c_name =] function|task ...` and `export "DPI-C" [c_name =] function|task ...` from `svlang` CST (`SyntaxKind::DpiImport` / `SyntaxKind::DpiExport`) across `$unit`, packages, and elaborated instances into `SimDesign::{dpi_imports, dpi_exports}`, `SimExpr::DpiCall`, and `Stmt::DpiCall`.
  - Added pure-safe `DpiValue`, `DpiContext<'_>`, and `DpiDispatcher` trait installed via `Simulator::set_dpi_dispatcher(Option<Arc<dyn DpiDispatcher>>)`. Using `Arc<dyn DpiDispatcher>` permits re-entrant SV -> C -> SV (`export "DPI-C"`) -> C call chains without borrowing conflicts or `unsafe`.
  - Recorded module port directions (`SimDesign::signal_port_dirs`), explicit packed bounds (`SimDesign::signal_ranges`), and `` `timescale `` (`SimDesign::timescale`), and exposed safe VPI host stepping seams on `Simulator` (`initialize`, `advance_time_to`, `has_events_at_current_time`, `step_single_delta_at_current_time`, `run_postponed_at_current_time`, `request_finish`, `request_stop`, `finish_trace`, `write_signal_external`, `force_signal_external`, `release_signal_external`, `write_array_elem_external`).

## Part A — IEEE 1800-2023 Clause 35 DPI-C (`crates/svrun-dpi`)

1. **Standard Annex I Header & C Runtime (`include/svdpi.h`, `c_src/svdpi_runtime.c`, `build.rs`)**:
   - Ships `svdpi.h` (`svBit`, `svLogic`, `svBitVecVal`, `svLogicVecVal`, `svScope`, `svDpiVersion`, `svGetScope`/`svSetScope`/`svGetScopeFromName`/`svGetNameFromScope`, `svPutUserData`/`svGetUserData`, `svGetBitsel*`/`svPutBitsel*`/`svGetPartsel*`/`svPutPartsel*`).
   - Uses system `libffi` (`<ffi/ffi.h>` on macOS, `<ffi.h>` on Linux) through a small C shim (`svrun_dpi_ffi_call`) for ABI-exact dynamic calls across `arm64` and `x86_64` for arbitrary mixes of integer, `float`/`double`, `const char*`, `void*`, `svBitVecVal*`, and `svLogicVecVal*` parameters.
2. **O(1) 4-State Planar Conversion (`src/marshal.rs`)**:
   - `svrun`'s `Logic4` stores `(val, xz)` as `0=(0,0), 1=(1,0), X=(0,1), Z=(1,1)`, whereas IEEE 1800 `svLogicVecVal` / `s_vpi_vecval` stores `(aval, bval)` as `0=(0,0), 1=(1,0), Z=(0,1), X=(1,1)`. Conversion is an exact, branchless word-level XOR (`aval = val ^ xz`, `bval = xz`; inverse `val = aval ^ bval`, `xz = bval`) with top-word masking.
3. **C→SV `export "DPI-C"` Trampoline Generation (`src/trampoline.rs`, `src/ffi.rs`)**:
   - When `SimDesign::dpi_exports` is non-empty, `DpiLibraryDispatcher::load_for_design` synthesizes and compiles a temporary C trampoline shared library defining each exported C symbol and loads it with `RTLD_NOW | RTLD_GLOBAL` before loading user DPI libraries, so standard `extern int sv_accumulate(...);` calls in user C code resolve automatically and execute against the live `Kernel`.
   - Keeping `ActiveFrameGuard` alive until *after* output `const char**` and return `const char*` values are copied into owned Rust `String`s guarantees pointers returned from `svGetNameFromScope()` or exported `string` functions remain valid through unmarshaling.
4. **CLI & Compiled-C Integration Tests (`src/main.rs`, `tests/dpi_integration.rs`)**:
   - Ships `svrun-dpi run <sv_files...> --dpi-lib <lib>` and `svrun-dpi include-dir`.
   - Verified with real `clang -shared -fPIC` shared libraries: IEEE 802.3 CRC-32 (`0xcbf43926`) + `longint` + `real` golden model, 68-bit 4-state `svLogicVecVal` + 40-bit `svBitVecVal` + `string` + `output`/`inout`, `context` `svGetScope`/`svGetNameFromScope`/`svGetScopeFromName` + `export "DPI-C"` C→SV callback, `chandle` `malloc`/`free` state across calls, and the `svrun-dpi` CLI binary.

## Part B — IEEE 1800-2023 Clauses 36–38 VPI & `cocotb 2.1.0` Runner (`crates/svrun-vpi`)

1. **Isolated VPI C ABI & Safe Engine (`src/ffi.rs`, `src/engine.rs`, `src/constants.rs`, `c_src/vpi_varargs.c`)**:
   - Confines all `unsafe` code strictly to `src/ffi.rs` while `engine.rs`, `constants.rs`, `cocotb.rs`, `error.rs`, `lib.rs`, and `main.rs` enforce `#![deny(unsafe_code)]`.
   - Exports all 20 IEEE 1800-2023 VPI symbols (`vpi_handle`, `vpi_handle_by_name`, `vpi_handle_by_index`, `vpi_iterate`, `vpi_scan`, `vpi_free_object`, `vpi_release_handle`, `vpi_get`, `vpi_get64`, `vpi_get_str`, `vpi_get_value`, `vpi_put_value`, `vpi_get_time`, `vpi_register_cb`, `vpi_remove_cb`, `vpi_control`, `vpi_get_vlog_info`, `vpi_chk_error`, `vpi_printf`, `vpi_mcd_printf`) and retains them with `-Wl,-export_dynamic` so `dlopen`'d VPI plugins and `cocotb 2.1.0`'s `libcocotbvpi_icarus.so` resolve symbols directly.
2. **Exact IEEE 1800 Phase Scheduling (`drive_vpi_loop` in `src/engine.rs`)**:
   - Drives `cbStartOfSimulation` -> per-timestamp (`cbNextSimTime` / `cbAtStartOfSimTime` -> delayed `vpi_put_value` commits -> `cbAfterDelay` + SV Active/Inactive/NBA deltas + `cbValueChange` via `PhaseHook` -> `cbReadWriteSynch` convergence loop -> SV Postponed + `cbReadOnlySynch` with illegal-put rejection -> `cbEndOfSimulation` + trace finalization).
3. **Automatic `cocotb 2.1.0` Discovery & Runner (`src/cocotb.rs`, `src/main.rs`)**:
   - Probes `cocotb_tools.config` and `find_libpython` to locate `libcocotbvpi_icarus.so`, `libpython3.13.dylib`, and `pygpi_entry_point`, populating `GPI_USERS`, `PYGPI_PYTHON_BIN`, `PYTHONPATH`, `COCOTB_TEST_MODULES`, `COCOTB_TOPLEVEL`, and `TOPLEVEL_LANG` automatically when `--cocotb-module <mod>` is passed to `svrun-vpi`.
4. **Verification (`tests/vpi_c_plugin.rs`, `tests/cocotb_e2e.rs`)**:
   - Compiled C VPI plugin (`clang -shared -fPIC`) verified hierarchy traversal, port iteration, 4-state `s_vpi_vecval`, `vpiForceFlag`/`vpiReleaseFlag`, `cbValueChange`, `cbAfterDelay`, `cbReadWriteSynch`, `cbReadOnlySynch` (including `vpi_chk_error` on illegal read-only write), and `vpi_control(vpiFinish)`.
   - Real `cocotb 2.1.0` Python 3.13 `@cocotb.test()` E2E tests verified synchronous 8-bit counter (`Clock`, `RisingEdge`, `ReadOnly`, load/reset/count), 16-bit combinational ALU (`Timer`, `ReadOnly`), 4-deep synchronous FIFO (`full`/`empty`/`count`/data ordering), and clean failing-assertion reporting in both stdout and JUnit XML (`results.xml`).
