---
date: 2026-11-27
milestone: cpp23-c5
tags: [svl, cpp23, systemc, tlm2, dpi-c, vpi, cocotb]
status: completed
---

# C++23 Migration Milestone C5 — Native SystemC 3.0 / TLM-2.0, DPI-C & VPI / `cocotb`

Part of the zero-Rust C++23 rewrite on branch `cpp-rewrite` (builds on [[2026-11-27-cpp23-c4-wavedb-mcp-ai]] and supersedes the Rust FFI bridges in [[2026-11-27-svl-sc-rung3-cosim]] and [[2026-11-27-dpi-c-and-vpi-cocotb]]).

## Summary

Implemented three zero-HTTP, cross-platform (macOS + Linux) C++23 co-simulation libraries:

1. **`libs/svl_sc` (IEEE 1666 SystemC 3.0 / TLM-2.0):**
   - Planar `Logic4 <-> sc_lv` conversion (`m_data = val ^ xz`, `m_ctrl = xz`), SV→SC `XGuardViolation` detection, `TlmQuantumKeeper`, and `CosimCoordinator` (`PhaseHook` lockstep + `WaveDb::DiffTraces`).
   - Verified zero-FFI in-process execution against **real Accellera SystemC 3.0 + TLM-2.0** (`tests/cosim/svl_sc_accellera_test.cpp` instantiating `CombAluRef` + `SramTlmTarget` in `sc_main` alongside `svl::sim::Kernel`).
2. **`libs/svl_dpi` (IEEE 1800-2023 §35 DPI-C):**
   - Standard Annex I `svdpi.h` C ABI, planar `Logic4 <-> svLogicVecVal` 4-state marshaling, thread-local `svGetScope`/`svSetScope`/`svGetScopeFromName`, POSIX `dlopen`/`dlsym`, and `export "DPI-C"` callbacks.
   - Verified against real compiled-C shared library `tests/cosim/dpi_sample_lib.c`.
3. **`libs/svl_vpi` (IEEE 1800-2023 §36–§38 VPI + `cocotb 2.1.0`):**
   - Standard Annex K `vpi_user.h` C ABI, live `VpiSession` with `PhaseHook`-driven `cbValueChange`, `dlopen` + `vlog_startup_routines` plugin loader, and `DiscoverCocotbEnv` (`cocotb 2.1.0`).
   - Verified against real compiled-C VPI plugin `tests/cosim/vpi_sample_plugin.c` and host `cocotb 2.1.0`.

## Key Engineering Catches

- **Lockstep SystemC oracle caught a real `always_comb` re-wake bug in `svl_sim`:** `RunProceduralProcess` previously marked `kAlwaysComb` processes `finished = true` after t=0 evaluation, causing `EnqueueActive` to skip subsequent sensitivity wakeups at t>0 (`top.y` stayed at t=0 value `42` while `CombAluRef` updated to `0x0ff0` at `t_div=5`). Leaving `kAlwaysComb` processes non-finished fixed both the lockstep suite and real Accellera SystemC 3.0 co-sim immediately.
- **Accellera SystemC 3.0 C++ ABI tag:** The host `libsystemc.dylib` was built with C++17 (`sc_api_version_3_0_3_cxx201703L`), so defining `-DSC_CPLUSPLUS=201703L` on `svl_sc_accellera_test` lets C++23 `svl` headers link directly with the C++17-built SystemC library in-process with zero FFI.

## Verification

- `./scripts/gate.sh` — all 6 stages passed (`dev`, `asan-ubsan`, `tsan`, `release`, including `SvlScAccelleraNativeCosim` in `dev` & `release`).
- Internals walkthrough: [`docs/internals/05-cosim-systemc-dpi-vpi.md`](../docs/internals/05-cosim-systemc-dpi-vpi.md).
