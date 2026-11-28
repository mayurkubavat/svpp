# `svl v0.8.0` Plan — IEEE 1801 UPF Low-Power Integration (`libs/svl_lp`) + Forked `systemc` / `uvm-systemc` / `systemc-lp` Stack

## 1. Fork Sync Check (Verified Against GitHub HEAD)
All five forked Accellera libraries under `/Users/mkubavat/.local/opt/accellera/` are **already built and installed at exact GitHub `HEAD`** — zero rebuild needed before starting:

| Library | GitHub Branch & HEAD | Installed Under `~/.local/opt/accellera/` | Key Features Ready for `svl v0.8.0` |
| --- | --- | --- | --- |
| `mayurkubavat/systemc` | `development` @ `bf26f3817` | `systemc-20261125-bf26f3817` | `sc_power_policy_if.h` (`sc_domain_policy_if`, `sc_channel_power_if`, resolved signals, Z-clamp, edge introspection) |
| `mayurkubavat/uvm-systemc` | `development` @ `76dee61d0` | `uvm-systemc-20261125-76dee61d0-scbf26f3817` | `uvm_reg_tlm_adapter`, `uvm_abstract_object/component_registry` proxies, `uvm_policy`/`uvm_copier`, `uvm_reg_block::get_root_blocks()` |
| `mayurkubavat/systemc-lp` | `main` @ `3739b0d47` | `systemc-lp-20261125-3739b0d47-scbf26f3817` | `sclp_tcl_loader` (UPF 3.1), `sclp_simcontext` (`external_var_ops`, `memory_array_ops`, static LP lint, inrush/brownout), `systemc_lp_upf_pkg.sv` (DPI-C), bridges (`uvm.h`, `tlm.h`, `fc4sc.h`, `crave.h`) |
| `mayurkubavat/crave` | `development` @ `3f42ff7d5` | `crave-20261124-3f42ff7d5-uvm76dee61d0` | Z3 + CUDD + SV signedness + `sclp_pst_rand_item` bridge |
| `mayurkubavat/fc4sc` | `development` @ `adb746d01` | `fc4sc-20261124-adb746d01` | Dynamic covergroups + UCIS XML + `sclp_fc4sc.h` PST state/transition covergroups |

---

## 2. Separation-of-Concerns Architecture (`libs/svl_lp`)

```text
  svl_sim (-fno-exceptions -fno-rtti, ZERO Tcl / UPF / SystemC / UVM deps)
    └── abstract noexcept port: sim::PowerIntentEngine
          • OnElaborate(SimDesign&, StateBuffer&)
          • OnPreTimestep(uint64_t time, StateBuffer&)
          • OnPostDelta(uint64_t time, uint32_t delta, StateBuffer&)
          • OnPostStop(StateBuffer&)
          • QueryDomainSimstate(domain) / QueryActivePst(pst) / Summary()
          • Emits PowerDomainEvent & PstTransitionEvent into WaveDb
                ▲
  libs/svl_lp [OPTIONAL: SVL_ENABLE_LP, -fexceptions -frtti]
    └── links SystemCLP::lp + SystemC::systemc (+ optional UVMSystemC, FC4SC, CRAVE)
          • Loads sidecar .upf via sclp_tcl_loader (Strict Flow A — zero RTL macros)
          • Registers SV sequential regs & power-switch/iso/ret control nets via external_var_ops
          • Registers SV unpacked SRAMs via memory_array_ops (dual-rail periphery/array)
          • Enforces 4-state Logic4 corruption (native IEEE 1801 X/Z + all 2-state policies)
          • Enforces isolation clamping (0 / 1 / Z / latch) via StateBuffer Force/Release
          • Wires `package UPF;` DPI-C symbols (`sclp_dpi_*`) directly into `svl_dpi`
          • Bridges UVM-SystemC RAL + TLM-2.0 DMI guard (`sclp_uvm.h`, `sclp_tlm_guard.h`)
            and SystemC kernel `sc_power_policy_if` in the SAME `sclp_simcontext`
```

### Core Guarantees
- `libs/svl_{base,lang,ir,frontend,sim,wavedb,query,mcp}` stay 100% `-fno-exceptions -fno-rtti` and free of `libtcl`, `SystemC`, `systemc-lp`, and `uvm-systemc`.
- `SVL_ENABLE_LP` auto-detects `$HOME/.local/opt/accellera/systemc-lp` (and `SystemC` + `UVMSystemC`), with clean `SVL_ENABLE_LP=OFF` build parity.
- Stage 4 of `scripts/gate.sh` enforces `svl_lp` as a strict leaf adapter.

---

## 3. Why `svl_lp` Elevates Both `svl` and `systemc-lp`

1. **Native 4-State IEEE 1801 UPF on SV RTL (Beyond 2-State Verilator):**
   - `svl_lp` maps `external_var_ops` onto planar 4-state `Logic4` in `StateBuffer`, supporting `--lp-corrupt=x` (true IEEE 1801 `X` corruption) alongside `systemc-lp`'s `flip|scramble|jitter|zero|one`, plus `clamp_value = 0|1|z|latch` isolation clamping via `StateBuffer::Force`/`Release`.
2. **Causal X-Origin Power Attribution in `WaveDb` / `svl_mcp` / `SVL.app`:**
   - Every `ENTER_CORRUPT`, `EXIT_CORRUPT`, `RETENTION_SAVE`, `RETENTION_RESTORE`, `RETENTION_HAZARD`, isolation assert/deassert, and PST state transition is recorded in `WaveDb` as a `PowerDomainEvent`.
   - `FindXOrigin` and `ActiveDriverCone` surface UPF causality directly (e.g., *"X originated from power collapse of domain `PD_CORE` at t=120ns (`SW_CORE` off)"*).
3. **Standard IEEE 1801 `import UPF::*;` in SV Testbenches:**
   - Auto-exposes `systemc_lp_upf_pkg.sv`'s 6 DPI-C functions (`sclp_dpi_supply_on/off/partial_on`, `sclp_dpi_get_supply_state/voltage`, `sclp_dpi_get_domain_simstate`) through `svl_dpi` so standard SV UPF testbenches run unmodified.
4. **Unified SV RTL + SystemC (`development`) + UVM-SystemC Proxy/RAL Co-Verification:**
   - One `.upf` governs both SV RTL domains (in `svl`) and SystemC modules (`sc_domain_policy_if`/`sc_channel_power_if`) + UVM-SystemC RAL (`sclp_uvm_reg_guard_cb` + `uvm_reg_tlm_adapter` + abstract factory proxies) + TLM-2.0 DMI (`sclp_tlm_domain_guard`) in lockstep.
5. **Fork Bug-Flushing Targets (Recorded in `research/fork-issues-flushed.md`):**
   - `sclp_simcontext::instance()` & `sclp_uvm_ral_manager::instance()` singleton re-initialization / multi-run teardown under `asan-ubsan` and `tsan`.
   - Missing native 4-state `X`/`Z` enum values in `corrupt_policy_e` / `external_var_ops` (vs 2-state Verilator policies).
   - Edge cases in UPF 3.1 `set_isolation`, `set_retention_control` (`posedge`/`negedge`), `create_power_switch` ack delays, dual-rail SRAM write-disturb, illegal PST transitions, and UVM-SystemC RAL unread-after-collapse / POR reset interaction (`notify_uvm_domain_por`).
   - Cross-bridge stress combining `systemc-lp` + `uvm-systemc` + `fc4sc` (`sclp_fc4sc.h` PST covergroups + UCIS) + `crave` (`sclp_crave.h` PST-bounded random stimulus).

---

## 4. Phased Implementation Milestones (`M8.0`–`M8.4`)

| Phase | Scope | Verification Gate |
| --- | --- | --- |
| **`M8.0`** | CMake discovery (`SVL_ENABLE_LP` for `SystemCLP::lp`, `SystemC::systemc`, optional `UVMSystemC`), `sim::PowerIntentEngine` pure port + `PowerDomainEvent`/`PstTransitionEvent` in `svl_sim`/`svl_wavedb`, Stage 4 DAG update in `scripts/gate.sh` | `./scripts/gate.sh` green with `SVL_ENABLE_LP=ON` and `OFF` |
| **`M8.1`** | `libs/svl_lp` core UPF adapter: `.upf` Tcl loader, SV `external_var_ops` & `memory_array_ops` binding, 4-state `Logic4` corruption (`x|flip|scramble|jitter|zero|one`) + isolation clamping (`0|1|z|latch`) + retention save/restore/hazard, static UPF lint (`--lp-lint=off|warn|error`), and built-in `package UPF;` DPI-C symbol registration | `svl_lp_test` (SV RTL power switch, isolation clamp, retention save/restore, corruption, dual-rail SRAM disturb, `import UPF::*;` DPI test) |
| **`M8.2`** | `WaveDb` / `FindXOrigin` power-collapse attribution + CLI flags (`--upf <file>`, `--lp-lint`, `--lp-corrupt`, `--lp-seed`, `--lp-ucis`) + `svl_mcp` power-domain/PST summary tools | `svl_lp_evidence_test` (`find_x_origin` traces X to `PD_CORE` collapse + `svl --upf` CLI test) |
| **`M8.3`** | Full **SystemC (`development`) + `uvm-systemc` RAL/proxy + `systemc-lp` + `fc4sc` + `crave`** integrated co-verification & bug-flushing testbed (`tests/cosim/svl_lp_uvm_cosim_test.cpp`): SV RTL DUT + SystemC `sc_power_policy_if` + UVM-SystemC `uvm_reg_block` + `uvm_reg_tlm_adapter` + `sclp_uvm_reg_guard_cb` + `sclp_tlm_domain_guard` + `sclp_fc4sc` PST covergroups/UCIS + `sclp_crave` PST stimulus | Passes under `dev`, `asan-ubsan`, `tsan`, `release`; all flushed fork bugs logged in `research/fork-issues-flushed.md` |
| **`M8.4`** | Bump to `0.8.0`, copy plan to `docs/internals/09-v08-upf-low-power-plan.md`, update `STATUS.md` and Obsidian devlog in `research/` | Full `./scripts/gate.sh` (all 6 stages) + `eval_harness.py` 19/19 + `SVL_ENABLE_LP=OFF` clean build + Studio Vitest/build |
