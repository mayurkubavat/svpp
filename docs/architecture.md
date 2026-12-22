# `sv++` C++23 System Architecture (`v1.13.1`)

## 1. Mission & Standards Scope

`sv++` (`svpp`) is a local C++23 verification simulator and desktop workbench implementing open hardware verification standards:

- **IEEE 1800-2023 SystemVerilog & HVL:** 4-state RTL, tri-state nets and switch primitives, GLS/SDF timing, `interface` / `virtual interface`, dynamic concurrency (`fork..join*`, `process`), IPC (`event`, `semaphore`, `mailbox`), OOP classes, SVA concurrent & immediate assertions, X-propagation (`tmerge` / `xmerge`), line/branch/condition/toggle/FSM code coverage + UCIS, DPI-C (§35), and VPI / `cocotb` (§36–§38).
- **UVM 1.2 & UVM 2020:** Bundled Accellera libraries (`share/uvm`, `share/uvm2020`), plus mixed-signal UVM-MS (`share/uvm-ms`) and Verilog-AMS headers (`share/vams`).
- **IEEE 1666 SystemC 3.0 / TLM-2.0 & IEEE 1666.1 SystemC-AMS:** In-process co-simulation via `svpp_sc` (lockstep scheduler, planar `sc_lv` conversion, TLM-2.0 DMI, SV→SC X-guards) and optional `svpp_ams` (TDF/LSF/ELN analog/mixed-signal adapter).
- **IEEE 1801 UPF 3.1, §18 CRV & §19 Functional Coverage:** Optional leaf adapters (`svpp_lp`, `svpp_crave`, `svpp_fc4sc`) wired behind abstract ports on `svpp_sim`. In `--sim-only` builds (`SVPP_ENABLE_CRAVE=OFF`, `SVPP_ENABLE_FC4SC=OFF`, `SVPP_ENABLE_LP=OFF`), restricted constructs fail cleanly with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).
- **Cross-Platform Delivery:** Headless CLI (`apps/svpp`) and native desktop workbench (`apps/svpp-studio/host`) across macOS (`WKWebView`, Mac App Store & Direct DMG), Linux (`WebKitGTK 4.1` Snap + headless SSH `--web`), and Windows (`Edge WebView2` MSIX).

---

## 2. Acyclic Library DAG & Compiler Boundary

All core libraries compile with `-std=c++23 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Werror` and return errors via `svpp::Result<T>` (`std::expected<T, svpp::Error>`).

`CMakeLists.txt` and `scripts/gate.sh` (Stage 4) enforce a strict acyclic dependency graph across the `svlang/c++` frontend and the 18 C++23 libraries under `libs/`:

```text
svlang/c++:  sv::base ──▶ sv::syntax ──▶ sv::sema
                                            │
svpp_base (Result, Arena, Logic4, StateBuffer, 128B PartitionWriteLog, UiState, FileMailboxUiBridge)
  ├── svpp_ir        (SimDesign, PartitionPlan, CRV/Cov/Gate/GLS IR — ZERO sv::syntax/sv::sema dep)
  ├── svpp_dpi       (IEEE 1800 §35 svdpi.h + dlopen/dlsym export bridge)
  └── svpp_frontend  (ONLY library importing both sv::sema and svpp_ir; lowers AST/sema, GLS/SDF,
                      IEEE 1735 IP protection, and separate compilation / incremental elab)

svpp_ir ──▶ svpp_sim (IEEE 1800 §4.4 Kernel, Taskflow parallel wave, IR cache codegen, GLS/SDF,
                      X-prop, code coverage & UCIS, checkpoints, HvlHeap, UVM runtime, abstract ports)
              ├── svpp_wavedb (5 svpp.evidence/1 seams, 4-stage compactor, VCD & FST reader/writer)
              │     ├── svpp_control (Tcl-free SimController + WaveDumpManager multi-DB FST/VCD fan-out)
              │     │     └── [LEAF] svpp_tcl (optional embedded Tcl 8.6/9.x engine + dialect shims)
              │     ├── svpp_query (TraceIndex, RunWhatIf, ActionJournal, SyncUiFromEvidence)
              │     │     └── svpp_mcp (34-tool stdio JSON-RPC 2.0 `sv++ mcp` + `sim_script`; also links svpp_control)
              │     ├── svpp_sc    (in-process SystemC 3.0 / TLM-2.0 lockstep + DMI + XGuard)
              │     └── svpp_ai    (ISOLATED loopback-only POSIX HTTP -> local Ollama 127.0.0.1:11434)
              ├── svpp_vpi   (IEEE 1800 §36-§38 vpi_user.h + cocotb discovery)
              ├── svpp_sdk   (Frozen v1 PIMPL C++23 embedder facade: svpp::v1::Session)
              ├── [LEAF, -fexceptions -frtti] svpp_crave (optional Accellera CRAVE CRV adapter)
              ├── [LEAF, -fexceptions -frtti] svpp_fc4sc (optional Accellera FC4SC UCIS adapter)
              ├── [LEAF, -fexceptions -frtti] svpp_lp    (optional Accellera systemc-lp UPF 3.1 adapter)
              └── [LEAF, -fexceptions -frtti] svpp_ams   (optional Accellera SystemC-AMS 1666.1 adapter)
```

### Library Inventory (18 Libraries under `libs/`)

| Layer | Libraries | Key Responsibility |
| :--- | :--- | :--- |
| **Foundation** | `svpp_base` | Dense typed IDs, zero-exception `Result<T>`, bump `Arena`, planar 4-state `Logic4`, flat SoA `StateBuffer`, 128-byte aligned `PartitionWriteLog`, `UiState` / `FileMailboxUiBridge` |
| **IR & Lowering** | `svpp_ir`, `svpp_frontend` | Immutable simulation IR decoupled from `svlang/c++` AST; hierarchical elaboration, `inout` slice aliasing, SDF back-annotation, IEEE 1735 decryption, separate-compile snapshots |
| **Execution** | `svpp_sim` | Stratified §4.4 event kernel, deterministic Taskflow parallel waves, compiled IR cache codegen, checkpoints, HVL heap, UVM 1.2/2020 hooks, X-prop, code coverage & UCIS |
| **Control** | `svpp_control` | Tcl-free `SimController` & live multi-database FST/VCD `WaveDumpManager` shared across CLI, Tcl, and MCP |
| **Evidence & AI** | `svpp_wavedb`, `svpp_query`, `svpp_mcp`, `svpp_ai` | Bounded `svpp.evidence/1` packets, VCD/FST I/O, counterfactual `RunWhatIf`, 34-tool stdio MCP server, loopback-only local Ollama companion |
| **Co-Sim & SDK** | `svpp_sc`, `svpp_dpi`, `svpp_vpi`, `svpp_sdk` | Native SystemC/TLM-2.0 lockstep, standard `svdpi.h` & `vpi_user.h` C ABIs, frozen v1 PIMPL C++23 embedder SDK |
| **Optional Leaf Adapters** | `svpp_crave`, `svpp_fc4sc`, `svpp_lp`, `svpp_ams`, `svpp_tcl` | Isolated adapters: `-fexceptions -frtti` Accellera adapters (CRAVE, FC4SC, `systemc-lp`, SystemC-AMS `1666.1`) and `-fno-exceptions -fno-rtti` embedded Tcl 8.6/9.x engine (`svpp_tcl`, `SVPP_ENABLE_TCL=AUTO\|ON\|OFF`) |

---

## 3. Core Purity & Security Invariants

1. **Zero-HTTP & Zero-Tcl Core Boundary:** `svpp_base`, `svpp_ir`, `svpp_frontend`, `svpp_sim`, `svpp_wavedb`, `svpp_control`, `svpp_query`, `svpp_mcp`, `svpp_sc`, `svpp_dpi`, `svpp_vpi`, `svpp_sdk`, and all Accellera leaf adapters (`svpp_crave`, `svpp_fc4sc`, `svpp_lp`, `svpp_ams`) contain zero socket, HTTP, LLM, or Tcl headers. Network access is strictly isolated to `svpp_ai` (loopback-only `127.0.0.1` / `localhost` Ollama), and embedded `libtcl` is strictly isolated to `libs/svpp_tcl/src/` inside the optional leaf `svpp_tcl` library (`SVPP_ENABLE_TCL=AUTO|ON|OFF`; forced `OFF` when `SVPP_MAS_SANDBOX=ON`).
2. **Mac App Store Sandbox Purity (`SVPP_MAS_SANDBOX=ON`):** MAS builds exclude the HTTP `DriverServer` entirely, serve the workbench UI in-process via `WKURLSchemeHandler` (`svpp://app/`) and `WKScriptMessageHandlerWithReply` (`svppRpc`), link zero `_bind`/`_listen`/`_accept`/`_system`/`_popen`/`_fork`/`_posix_spawn`/`_dlopen` symbols, and restrict `packaging/macos/entitlements-mas.plist` to `app-sandbox`, `files.user-selected.read-write`, and `network.client`.
3. **File-Size & Modularity Discipline:** `scripts/gate.sh` Stage 4 checks every `.cpp` under `libs/` and `apps/` against a soft 800 LOC target and hard 1,200 LOC failure limit.

---

## 4. Planar 4-State Memory Layout & Deterministic Parallelism

`StateBuffer` (`libs/svpp_base/include/svpp/base/state_buffer.hpp`) stores all packed signals and unpacked arrays as contiguous 32-bit `val` and `xz` planes plus orthogonal `force_mask`, `force_val`, and `force_xz` override planes:

- **Planar Encoding:** `0=(0,0)`, `1=(1,0)`, `X=(0,1)`, `Z=(1,1)`. Releasing a forced signal restores the driven bit immediately without re-evaluation.
- **Bit-Exact Scalar == Parallel Determinism:** During each `Active` delta under `--backend parallel`, Taskflow workers evaluate independent partitions against the frozen pre-wave `StateBuffer`, staging writes into cache-line-aligned `alignas(128) PartitionWriteLog` buffers. After the wave barrier, the coordinator commits staged writes in ascending `ProcessId` order so parallel runs match `--backend scalar` bit-for-bit.
- **Value-Semantic Rollback:** `KernelSnapshot` clones both `StateBuffer` and the flat arena-backed `HvlHeap` (events, semaphores, mailboxes, queues, dynamic/associative arrays, OOP objects) in one deterministic copy for `RunWhatIf` counterfactuals and simulation rewind.

---

## 5. Evidence Engine (`svpp.evidence/1`), 34-Tool MCP & Workbench Host

Rather than streaming multi-gigabyte waveforms to external consumers, `svpp_wavedb` and `svpp_query` distill live or VCD/FST traces into bounded, `file:line`-cited JSON evidence packets (`svpp.evidence/1`) compacted through a 4-stage byte-budget solver:

1. `inspect_state` — historical/live 4-state signal snapshots with explicit `X`/`Z` bit counts and force flags.
2. `active_driver_cone` — dynamic backward causality cone with source locations and branch predicates.
3. `find_x_origin` — backward walk over planar `xz_words != 0` to the earliest `X` injection cycle, delta, process, and source line.
4. `query_wave_window` — bounded transitions, stall detection, FSM timelines, and protocol bursts.
5. `diff_traces` — first-divergence timestamp `T_div`, diverging signals, SV→SC X-guard violations, and local causal cones.

The same `StudioController` and `UiBridge` abstractions serve:
- **Headless CLI (`apps/svpp`):** Direct simulation, `check`, `analyze`/`elaborate`/`simulate`, evidence subcommands, `cov-merge`/`cov-report`, `cosim`, `cocotb`, and 34-tool stdio `sv++ mcp`.
- **Native Desktop Workbench (`apps/svpp-studio/host`):** React 18 + Dockview + 2D Canvas waveform + CodeMirror 6 + ELK schematic hosted inside Cocoa `WKWebView` (macOS), `WebKitGTK 4.1` (Linux), `Edge WebView2` (Windows), or `--web` loopback mode for remote SSH debugging. Launches in **Warm Archival Lab (`archival-lab-light`)** with `svAgent` off by default.

---

## 6. Further Reading

- [00 — Base & Memory Layout](internals/00-base-and-memory-layout.md)
- [01 — Frontend (`svlang/c++`) & Lowering (`svpp_frontend`)](internals/01-frontend-svlang-bridge.md)
- [02 — Simulation IR (`svpp_ir`) & Event Kernel (`svpp_sim`)](internals/02-ir-and-event-kernel.md)
- [03 — HVL, UVM 1.2/2020, X-Prop, Coverage, CRV & UPF Runtime](internals/03-sim-only-hvl-runtime.md)
- [04 — Evidence Engine (`svpp_wavedb`), Query, 34-Tool MCP & Local AI](internals/04-wavedb-mcp-and-local-ai.md)
- [05 — Co-Simulation (SystemC, SystemC-AMS, DPI-C, VPI) & Frozen v1 SDK](internals/05-cosim-systemc-dpi-vpi.md)
- [06 — Native Workbench Host & UI Bridge](internals/06-workbench-host-and-ui-bridge.md)
- [Frozen v1 API Reference](api/README.md)
