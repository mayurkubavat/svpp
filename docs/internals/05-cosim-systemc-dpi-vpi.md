# 05 — Zero-FFI SystemC 3.0 / TLM-2.0 (`svl_sc`), DPI-C (`svl_dpi`) & VPI / `cocotb` (`svl_vpi`)

> **Source files:**
> - [`libs/svl_sc/include/svl/sc/cosim.hpp`](../../libs/svl_sc/include/svl/sc/cosim.hpp) & [`libs/svl_sc/src/cosim.cpp`](../../libs/svl_sc/src/cosim.cpp)
> - [`libs/svl_dpi/include/svl/dpi/svdpi.h`](../../libs/svl_dpi/include/svl/dpi/svdpi.h), [`dpi.hpp`](../../libs/svl_dpi/include/svl/dpi/dpi.hpp) & [`dpi.cpp`](../../libs/svl_dpi/src/dpi.cpp)
> - [`libs/svl_vpi/include/svl/vpi/vpi_user.h`](../../libs/svl_vpi/include/svl/vpi/vpi_user.h), [`vpi.hpp`](../../libs/svl_vpi/include/svl/vpi/vpi.hpp) & [`vpi.cpp`](../../libs/svl_vpi/src/vpi.cpp)

---

## 1. Zero-FFI Native SystemC 3.0 + TLM-2.0 (`libs/svl_sc`)

Moving `svl` to pure C++23 eliminates the entire Rust-to-C++ SystemC FFI bridge: Accellera `sc_core::sc_module` and `tlm::tlm_generic_payload` models instantiate **directly in the same process** alongside `svl::sim::Kernel`:

- **Planar 4-state mapping (`Logic4ToScLv` / `ScLvToLogic4`):** Exact bit-parallel word XOR matching IEEE 1666 `sc_dt::sc_lv` (`m_data = val ^ xz`, `m_ctrl = xz`).
- **SV → SC X-Leak Guard (`XGuardMode`):** Intercepts any 4-state `X`/`Z` crossing into a 2-state SystemC port (`bool` / `sc_uint<W>`) and records an `XGuardViolation` instead of silently turning `X` into `0`.
- **Lockstep Co-Sim Coordinator (`CosimCoordinator`):** Hooks `Kernel::SetPhaseHook` (`OnPostponed`), drives SV→SC ports, calls `sc_core::sc_start(...)`, records both SV and SC traces into dual `WaveDb`s, and invokes `WaveDb::DiffTraces` to pinpoint the exact first divergence `t_div`.

---

## 2. IEEE 1800-2023 §35 DPI-C (`libs/svl_dpi`)

- Ships standard Annex I [`svdpi.h`](../../libs/svl_dpi/include/svl/dpi/svdpi.h) and `extern "C"` implementations of `svDpiVersion`, `svGetScope`, `svSetScope`, `svGetNameFromScope`, `svGetScopeFromName`, `svPutUserData`, `svGetUserData`, and bit-select helpers.
- Planar `Logic4 <-> svLogicVecVal` conversion (`aval = val ^ xz`, `bval = xz`) preserves all 4-state `0`/`1`/`X`/`Z` bits across compiled C shared libraries loaded via portable POSIX `dlopen`/`dlsym`/`dlclose`.
- `RegisterExportCallback` / `InvokeExportCallback` supports C→SV `export "DPI-C"` callbacks.

---

## 3. IEEE 1800-2023 §36–§38 VPI & `cocotb 2.1.0` (`libs/svl_vpi`)

- Ships standard Annex K [`vpi_user.h`](../../libs/svl_vpi/include/svl/vpi/vpi_user.h) and live `VpiSession` backing `vpi_handle_by_name`, `vpi_iterate`/`vpi_scan`, `vpi_get`/`vpi_get_str`, `vpi_get_value`/`vpi_put_value` (`vpiIntVal`, `vpiBinStrVal`, `vpiVectorVal`, `vpiForceFlag`, `vpiReleaseFlag`), and callbacks (`cbStartOfSimulation`, `cbValueChange` via `PhaseHook`, `cbEndOfSimulation`).
- Loads real compiled-C VPI plugins via `dlopen` + `vlog_startup_routines` and auto-discovers `cocotb 2.1.0` (`libcocotbvpi_icarus.so`, `libpython`, `pygpi_entry_point`) via `DiscoverCocotbEnv`.
