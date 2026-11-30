---
date: 2026-11-28
milestone: v0.8.0
tags: [svl, upf, ieee-1801, systemc-lp, systemc, uvm-systemc, crave, fc4sc, wavedb, mcp, devlog]
status: complete
---

# `svl v0.8.0` — IEEE 1801 UPF 3.1 Low-Power Stack & Full Accellera Co-Verification

## Overview

`v0.8.0` (`M8.0`–`M8.4` on `feat/v0.8-upf-lp`) integrates IEEE 1801 (UPF 3.1) low-power simulation into `svl` while preserving the strict acyclic C++23 library DAG and `-fno-exceptions -fno-rtti` core purity established in `v0.5.0`–`v0.7.0`.

## Architecture Highlights

1. **Pure Abstract `sim::PowerIntentEngine` Port (`M8.0`):**
   - `libs/svl_sim/include/svl/sim/lp_port.hpp` defines a zero-exception, zero-RTTI abstract interface (`OnElaborate`, `OnPostDelta`, `OnPreTimestep`, `OnPostStop`, `QueryDomainSimstate`, `QueryActivePst`, `DomainForSignal`, `Summary`, `DrainPendingEvents`, `DrainPendingPstTransitions`, and `SupplyOn`/`SupplyOff`/`SupplyPartialOn`/`GetSupplyState`/`GetSupplyVoltage` DPI-C hooks).
   - `scripts/gate.sh` Stage 4 enforces `libs/svl_lp` as a strict leaf adapter and forbids `<sysc_lp/`, `<systemc-lp`, `<uvm`, and `<tcl.h>` from all core libraries.

2. **Strict Flow-A UPF 3.1 Adapter (`M8.1` — `libs/svl_lp`):**
   - Parses external sidecar `.upf` scripts via `sc_lp::sclp_tcl_loader` (zero macros in SV RTL), with per-instance `upf_design_intent` isolation for standalone multi-threaded runs and optional `use_global_simcontext = true` binding onto `sc_lp::sclp_simcontext::instance()` for unified SV+SystemC co-simulation.
   - Binds SV signals onto `svl::StateBuffer` via `sc_lp::external_var_ops` and unpacked SRAM arrays via `sc_lp::memory_array_ops` (dual-rail periphery/array retention & write-disturb checks).
   - Implements native **4-state `Logic4` `X` corruption (`--lp-corrupt=x`, default)** plus 2-state policies (`flip|scramble|jitter|zero|one`), isolation clamping (`0|1|z|latch`) via `StateBuffer::Force`/`Release`, retention save/restore/hazards, PST state/transition tracking + UCIS XML export (`--lp-ucis`), static UPF sign-off lint (`--lp-lint=off|warn|error`), and standard IEEE 1801 `package UPF;` (`systemc_lp_upf_pkg.sv`) `import "DPI-C"` functions (`sclp_dpi_supply_on`, `sclp_dpi_supply_off`, `sclp_dpi_supply_partial_on`, `sclp_dpi_get_supply_state`, `sclp_dpi_get_supply_voltage`, `sclp_dpi_get_domain_simstate`).
   - Also populated `SimProcess::write_signals` in `libs/svl_frontend/src/lower.cpp` (`FinalizeProcessSensitivities`) so both `svl_lp` sequential/combinational classification and `WaveDb` static driver lookup are exact.

3. **`WaveDb` UPF X-Origin Attribution, CLI & 28-Tool MCP (`M8.2`):**
   - `WaveDb::FindXOrigin` and `WaveDb::ActiveDriverCone` trace 4-state `X` values (ignoring intra-timestep delta glitches via settled per-timestamp backward walk) back to the exact `PowerDomainEvent` (`x_origin_power_domain`, `x_origin_power_event`, `x_origin_power_detail`, plus per-node `power_domain`/`power_cause` in `svl.evidence/1` JSON).
   - `apps/svl` adds `--upf <file>`, `--lp-lint=off|warn|error`, `--lp-corrupt=x|flip|scramble|jitter|zero|one`, `--lp-seed <N>`, and `--lp-ucis <file>` across simulation and all evidence subcommands (`inspect`, `cone`, `x-origin`, `wave-window`, `diagnose`). Builds with `SVL_ENABLE_LP=OFF` exit cleanly with `ExitCode::kUnsupported` (`4`).
   - `libs/svl_mcp` adds the 28th MCP tool `power_summary` (returning `svl.power/1` JSON via dependency-injected `SessionFactories::create_power_engine`, keeping `svl_mcp` 100% free of `svl_lp`/`systemc-lp` headers).

4. **Full Accellera 5-Fork Co-Verification & Bug Flushing (`M8.3`):**
   - `tests/cosim/svl_lp_uvm_cosim_test.cpp` runs ONE shared UPF 3.1 script governing a 4-state SV RTL DUT (`svl` + `WaveDb`), `SystemC 3.0.3` (`development` `sc_domain_policy_if`/`sc_channel_power_if`), `uvm-systemc` (`development` abstract factory proxies `UVM_OBJECT_ABSTRACT_UTILS`/`UVM_COMPONENT_ABSTRACT_UTILS`, `uvm_reg_block`, `uvm_reg_tlm_adapter`, `sclp_uvm_reg_guard_cb` cold-collapse detection & `notify_uvm_domain_por`), `systemc-lp` (`sclp_tlm_domain_guard` automatic DMI invalidation & OFF gating), `FC4SC` (`sclp_fc4sc` PST state/transition covergroups + UCIS XML), and `CRAVE` (`crv_sequence_item` constrained PST randomization) — green across `dev`, `asan-ubsan`, `tsan`, and `release`.
   - Flushed **16 new upstream issues** (`SCLP-01`..`SCLP-11`, `SYSC-01`..`SYSC-02`, `UVMSC-01`..`UVMSC-02`, `CRAVE-07`) — including the critical macOS C++17-vs-C++23 `constexpr std::string` dyld-coalescing pre-`main()` SIGBUS in `uvm_queue.h:110` (`UVMSC-01`) and the non-compiling `sclp_crave.h` bridge (`SCLP-09`/`SCLP-11`) — all logged in [[fork-issues-flushed]].
