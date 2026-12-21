# 05 — Co-Simulation (`svpp_sc`, `svpp_ams`, `svpp_dpi`, `svpp_vpi`) & Frozen v1 SDK (`svpp_sdk`)

> **Source files:**
> - [`libs/svpp_sc/include/svpp/sc/cosim.hpp`](../../libs/svpp_sc/include/svpp/sc/cosim.hpp), [`tlm_dmi.hpp`](../../libs/svpp_sc/include/svpp/sc/tlm_dmi.hpp), [`cosim.cpp`](../../libs/svpp_sc/src/cosim.cpp), [`tlm_dmi.cpp`](../../libs/svpp_sc/src/tlm_dmi.cpp)
> - [`libs/svpp_ams/include/svpp/ams/sca_adapter.hpp`](../../libs/svpp_ams/include/svpp/ams/sca_adapter.hpp) & [`sca_adapter.cpp`](../../libs/svpp_ams/src/sca_adapter.cpp)
> - [`libs/svpp_dpi/include/svpp/dpi/svdpi.h`](../../libs/svpp_dpi/include/svpp/dpi/svdpi.h), [`dpi.hpp`](../../libs/svpp_dpi/include/svpp/dpi/dpi.hpp), [`dpi.cpp`](../../libs/svpp_dpi/src/dpi.cpp)
> - [`libs/svpp_vpi/include/svpp/vpi/vpi_user.h`](../../libs/svpp_vpi/include/svpp/vpi/vpi_user.h), [`vpi.hpp`](../../libs/svpp_vpi/include/svpp/vpi/vpi.hpp), [`vpi_session.cpp`](../../libs/svpp_vpi/src/vpi_session.cpp)
> - [`libs/svpp_sdk/include/svpp/sdk.hpp`](../../libs/svpp_sdk/include/svpp/sdk.hpp) & [`sdk.cpp`](../../libs/svpp_sdk/src/sdk.cpp)

---

## 1. In-Process SystemC 3.0 / TLM-2.0 Co-Simulation (`libs/svpp_sc`)

Because `sv++` is written in C++23, Accellera `sc_core::sc_module` and `tlm::tlm_generic_payload` models instantiate directly in the same process alongside `svpp::sim::Kernel`:

- **Planar 4-state mapping (`Logic4ToScLv` / `ScLvToLogic4`):** Exact bit-parallel word XOR matching IEEE 1666 `sc_dt::sc_lv` (`m_data = val ^ xz`, `m_ctrl = xz`), plus VHDL `std_logic` conversion helpers.
- **SV → SC X-Leak Guard (`XGuardMode`):** Intercepts any 4-state `X`/`Z` crossing into a 2-state SystemC port (`bool` / `sc_uint<W>`) and records an `XGuardViolation` instead of silently turning `X` into `0`.
- **TLM-2.0 Direct Memory Interface (`tlm_dmi.hpp`):** Provides DMI region descriptors, invalidation hooks, and zero-copy read/write fast paths alongside `b_transport`.
- **Lockstep Co-Sim Coordinator (`CosimCoordinator`):** Hooks `Kernel::SetPhaseHook`, drives SV→SC ports, advances SystemC time quanta, records dual `WaveDb` traces, and invokes `WaveDb::DiffTraces` to pinpoint the exact first divergence `t_div`.

---

## 2. Optional SystemC-AMS IEEE 1666.1 Adapter (`libs/svpp_ams`)

`libs/svpp_ams` is an optional `-fexceptions -frtti` leaf adapter (`SVPP_ENABLE_AMS=AUTO|ON|OFF`) providing `ScaCosimAdapter` for analog/mixed-signal co-simulation:

- Synchronizes SystemC-AMS Timed Data Flow (TDF), Linear Signal Flow (LSF), and Electrical Linear Networks (ELN) models with the digital event kernel.
- Pairs with the bundled mixed-signal UVM-MS (`share/uvm-ms`) and Verilog-AMS (`share/vams`) support libraries and real-number modeling (`libs/svpp_frontend/src/lower_rnm.cpp`, `libs/svpp_sim/src/kernel_rnm.cpp`).

---

## 3. IEEE 1800-2023 §35 DPI-C (`libs/svpp_dpi`)

- Ships standard Annex I [`svdpi.h`](../../libs/svpp_dpi/include/svpp/dpi/svdpi.h) and `extern "C"` implementations of `svDpiVersion`, `svGetScope`, `svSetScope`, `svGetNameFromScope`, `svGetScopeFromName`, `svPutUserData`, `svGetUserData`, open-array helpers ([`dpi_open_array.cpp`](../../libs/svpp_dpi/src/dpi_open_array.cpp)), and bit-select utilities.
- Planar `Logic4 <-> svLogicVecVal` conversion (`aval = val ^ xz`, `bval = xz`) preserves all 4-state `0`/`1`/`X`/`Z` bits across compiled C shared libraries loaded via `dlopen`/`dlsym`/`dlclose` (excluded from MAS sandbox builds).
- `RegisterExportCallback` / `svpp_dpi_invoke_export_args` supports C→SV `export "DPI-C"` functions and time-consuming export tasks ([`dpi_fiber_abi.cpp`](../../libs/svpp_dpi/src/dpi_fiber_abi.cpp)).

---

## 4. IEEE 1800-2023 §36–§38 VPI & `cocotb` (`libs/svpp_vpi`)

- Ships standard Annex K [`vpi_user.h`](../../libs/svpp_vpi/include/svpp/vpi/vpi_user.h) and `VpiSession` backing `vpi_handle_by_name`, `vpi_iterate`/`vpi_scan`, `vpi_get`/`vpi_get_str`, `vpi_get_value`/`vpi_put_value` (`vpiIntVal`, `vpiBinStrVal`, `vpiVectorVal`, `vpiForceFlag`, `vpiReleaseFlag`), delay callbacks ([`vpi_delays.cpp`](../../libs/svpp_vpi/src/vpi_delays.cpp)), checkpoint hooks ([`vpi_checkpoint.cpp`](../../libs/svpp_vpi/src/vpi_checkpoint.cpp)), and `cbStartOfSimulation`/`cbValueChange`/`cbEndOfSimulation`.
- Loads compiled-C VPI plugins via `vlog_startup_routines` and discovers `cocotb` (`libcocotbvpi`, `libpython`, `pygpi_entry_point`) via `DiscoverCocotbEnv` and `share/cocotb`.

---

## 5. Frozen v1 C++23 Embedder SDK (`libs/svpp_sdk`)

[`libs/svpp_sdk/include/svpp/sdk.hpp`](../../libs/svpp_sdk/include/svpp/sdk.hpp) exposes the frozen, additive-only `svpp::v1` API (`kApiVersionMajor = 1u`, CMake target `svpp::sdk`):

- **Zero internal header leakage:** Includes only standard C++23 headers; all frontend/IR/kernel/WaveDb types stay hidden behind a PIMPL (`Session::Impl` in [`sdk.cpp`](../../libs/svpp_sdk/src/sdk.cpp)).
- **Direct embedding:** Provides `CompileString`, `CompileFiles`, `Run` (including parallel threads, plusargs, VCD output, and X-prop options), `SignalPaths`, `ReadSignal`, `InspectStateJson`, `ActiveDriverConeJson`, `FindXOriginJson`, `WriteVcd`, `WriteFst`, and `DiffTraceFilesJson`.
- Verified automatically by `scripts/verify_api_freeze.py` and documented in [`docs/api/cpp-sdk-v1.md`](../api/cpp-sdk-v1.md).

## Next Layer

Continue to [06 — Native Workbench Host & UI Bridge](06-workbench-host-and-ui-bridge.md).
