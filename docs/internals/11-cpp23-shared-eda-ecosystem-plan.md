# Pure C++23 Shared EDA Infrastructure & Ecosystem Unification Plan

> **Status:** Active — **Stage 0 (`sv::base`) & Stage 1 (`sv::syntax` + `sv::sema` + lossless trivia + `svlang-cpp` CLI; `svpp/libs/svpp_lang/` deleted) COMPLETED & VERIFIED (2026-11-29)**; Stage 2 (`sv::ir_rtl` + `svcc/c++`) next.
> **Date:** 2026-11-29
> **Underlying Deep Research Report:** [`docs/archive/research/2026-11-29-cpp23-shared-eda-infra-research.md`](../archive/research/2026-11-29-cpp23-shared-eda-infra-research.md) (317 cited sources across LLVM/MLIR/CIRCT, Slang, Surelog/UHDM, Verilator, Yosys, Roslyn, Clang/LibTooling, and commercial EDA KDB architectures).

---

## 1. Objective

Unify the suite onto a shared **pure modern C++23** (`-std=c++23 -fno-exceptions -fno-rtti` core, leaf adapters quarantined behind `noexcept` `std::expected` boundaries) hosted in **`svlang/c++`**, consumed natively via CMake by:

- **`sv++` (`svpp`)** — IEEE 1800-2023 / SystemC 3.0 / UPF 3.1 simulator & Studio workbench
- **`svcc/c++`** — bidirectional SV ↔ SystemC C++17 translator + Z3 equivalence checker
- **`systemc-lp`** — IEEE 1801 UPF 3.1 low-power library
- **`InFormal`** — formal property verification suite (initially via decoupled artifact boundary, zero FFI)
- Future horizontal/vertical EDA tools (CDC/RDC, schematic extraction, AI/MCP tool backends)

**Core Goal:** Eliminate Rust-to-C FFI bridging and duplicated frontends so every downstream application serves as a differential proof/stress harness that continuously hardens one shared SystemVerilog compiler & IR spine.

---

## 2. Ground-Truth Audit Across the 5 Repositories (2026-11-29)

Any unification plan must start from what actually exists in the repos rather than assuming a greenfield rewrite:

| Repository | Language & Measured Size | Existing Assets | Strategic Implication |
| :--- | :--- | :--- | :--- |
| **`svpp`** | **C++23 — 106.4K LOC** | Already implements `-fno-exceptions -fno-rtti` core: `svpp_base` (3.9K: `Arena` with `is_trivially_destructible_v`, `StrongId<Tag>`, `std::expected` `Result<T>`, `Diagnostic`, `Logic4`), `svpp_lang` (15.9K: lexer/PP/parser/elab), `svpp_ir` (1.9K), `svpp_frontend` (13.4K), plus isolated `-fexceptions -frtti` leaf adapters (`svpp_{lp,crave,fc4sc,sc,dpi,vpi}`). Passes 79.4% `sv-tests` (`660/831`), 0 parse/elab errors on Accellera `uvm-1.2`, bit-exact `ibex_alu RV32BFull` vs Verilator, 245/245 tests clean under ASan/UBSan/TSan. | **Seed `svlang/c++` by extracting from `svpp`, not rewriting from scratch.** `svpp_base` + `svpp_lang` (~20K LOC) is already battle-tested on real silicon IP. |
| **`svlang`** | **Rust — 157.3K LOC** | Compiler SDK + `sv-netlist` + BTOR2/AIGER/Yosys (~78K), **`svlang-lint` (64.2K)**, `svlang-lsp` (6.0K), `svlang-cli` (3.6K), `svlang-py` (1.7K). Root `CMakeLists.txt` already builds dev-only Slang differential dumpers (`tools/oracles/`, `tools/gates/`). | `sv-netlist` (27.7K) is the blueprint for `sv::ir_rtl`. `svlang-lint` (64K LOC, 41% of repo) must be migrated incrementally, never bundled into Phase 1. |
| **`svcc`** | **Rust — 33.5K LOC** | **Bidirectional** SV ↔ SystemC translator (`svcc-front-sv` 7.5K, `svcc-front-sc` 5.7K, `svcc-ir` 3.8K, `svcc-emit-sc` 3.4K, `svcc-passes` 3.0K, `svcc-equiv` 2.3K, `svcc-emit-sv` 1.8K, `svcc-svlang` 246 LOC). | Small, self-contained, high-signal **#1 pilot consumer** of `sv::ir_rtl` + Z3 equivalence. (Both SV→SC and SC→SV directions must be preserved.) |
| **`informal`** | **Rust — 200.2K LOC** (~160K excl. `tools/rIC3`) | 29 Rust crates (`informal-upf` 34.4K, `informal-session` 23.1K, `informal-fpv` 17.2K, `informal-svlang` 14.5K, `informal-mcp` 12.8K, `informal-bmc` 10.3K, SAT/AIG/Bitwuzla/Tauri UI). Consumes Rust `svlang` via Cargo. | Rewriting 160K LOC of formal engines into C++23 is a separate multi-quarter project. Decouple via compiled artifacts (BTOR2/AIGER/`.svkdb` + SVA + UPF) first—zero FFI, immediate CEX replay flywheel. |
| **`systemc-lp`** | **C++17 — 11.4K LOC** | Pure C++ (`src/sysc_lp` 8.0K), already integrated into `svpp` via `libs/svpp_lp`. | Clean consumer for `sv::ir_power`. |

---

## 3. Architectural Decisions (What to Adopt vs. Defer)

### Adopt Early (High Leverage, Low Regret)
1. **Tiered Acyclic Vertical Spine:**
   `sv::base → sv::syntax → sv::sema → {sv::ir_rtl, sv::ir_behav, sv::ir_power} → sv::kdb`
   Enforce one-way `#include` DAG in CI (extending `svpp`'s `scripts/gate.sh` discipline).
2. **Data-Oriented 32-Bit Handles + External `SideTable<Id, V>`:**
   Reuse `svpp::StrongId<Tag>` and `svpp::Arena` (`requires std::is_trivially_destructible_v<T>`). Add a ~60 LOC epoch-reset `SideTable<Id, Value>` so downstream tools attach CDC/UPF/waiver/lowering metadata in O(1) without modifying core headers or using intrusive Verilator-style `user1..user5` fields.
3. **Hexagonal `noexcept` Leaf Adapters & Pure-C Z3 API:**
   Keep SystemC 3.0, UVM-SystemC, `systemc-lp`, CRAVE, and FC4SC quarantined in `PRIVATE` `-fexceptions -frtti` adapter targets behind `noexcept` `std::expected` ports (proven in `svpp`). For `svcc/c++`, bind Z3's **pure C API (`z3.h`)** with thin `-fno-exceptions` RAII wrappers instead of `z3++.h`.
4. **Dual-Mode CMake + Local Superbuild:**
   - Every `svlang/c++` target exports identical namespaced aliases (`sv::base`, `sv::syntax`, etc.) with `FILE_SET HEADERS`.
   - Standalone repos consume via `FetchContent_Declare(svlang ... SOURCE_SUBDIR c++ FIND_PACKAGE_ARGS 1.0 CONFIG)`.
   - Note: `svlang/CMakeLists.txt` at repo root builds `svlang_oracles` (`tools/oracles/`). Keep `svlang/c++/CMakeLists.txt` fully self-contained so downstream `FetchContent` never pulls in upstream Slang.
   - Optional local `eda-workspace/CMakeLists.txt` uses `OVERRIDE_FIND_PACKAGE` for single-Ninja atomic refactoring across repos (no Git submodules).
   - Enable `CMAKE_VERIFY_INTERFACE_HEADER_SETS=ON` in CI to guarantee self-contained public headers.
5. **Mutual Differential Oracles & Dual Comparators:**
   Reuse `svlang/tools/gates/{pp_parity,cst_parity,sym_gate,expr_gate,ieee_gate,slang_unit_gate,netlist_gate}.py` (strict span/name/type comparators, per the `slang-uhdm` 6.3% structural-vs-strict lesson) alongside `svpp`'s `ieee_conformance.py`, `ieee_expr_oracle.py`, and `real_ip_gate.py`.
6. **Concept-Based `PassManager` for `sv::ir_rtl`:**
   Use value-struct passes satisfying `IRPass` + `PreservedAnalyses` for RTL optimization/lowering passes (replacing `svcc-passes` and `sv-netlist` transforms).

### Defer Until Proven Necessary (Avoid Premature Complexity)
1. **Full Salsa Red-Green Query Engine & Roslyn Green/Red CST:**
   Start with a **Slang-style lossless CST with attached Trivia** over immutable frozen `Arena`s (sufficient for exact spans, formatting, `--fix`, and lock-free multithreaded reads). For LSP, start with coarse file/preamble caching; only implement full Salsa durability tiers + cooperative `CancelToken` if measured p95 LSP latency exceeds ~20 ms on real SoCs.
2. **`BUILD_SHARED_LIBS=ON`, `libabigail`/`abidiff`, PIMPL Facades & Dynamic C-ABI Plugins:**
   Run **static-only** through Stage 3 while keeping ABI-ready hygiene from Day 1 (`sv::Context&` with zero mutable global singletons, clean header sets). Defer DSO binary-ABI freezing and `SV_PLUGIN_API_VERSION` until `v1.0` once external plugins or dynamic Studio passes actually require it.
3. **FlatBuffers `.svkdb` Disk Persistence & Heavy TableGen/ODS Codegen:**
   FlatBuffers is the right format over Cap'n Proto (due to `kj` exceptions and alignment), **but introduce `.svkdb` in Stage 3** after `svpp` and `svcc/c++` stabilize `sv::ir_rtl`/`sv::ir_behav`/`sv::ir_power`. Keep codegen minimal (small Python generator for `SyntaxKind`/diagnostics, matching `svlang/tools/codegen/`).
4. **Rewriting `InFormal` (160K+ LOC Rust) or `svlang-lint` (64K LOC Rust) Up Front:**
   Keep Rust `svlang` `crates/` intact on `main` (it is published on `crates.io` as `0.6.2` and consumed by `informal`) while `svlang/c++/` grows side-by-side.

---

## 4. Phased Execution Roadmap (Strangler-Fig)

| Stage & Horizon | Scope & Deliverables | Active Consumers | Hard Exit Gate (Go / No-Go) |
| :--- | :--- | :--- | :--- |
| **Stage 0: `svlang/c++` Spine & Workspace** *(1–2 weeks)* | Create `svlang/c++/` with `sv::base` extracted from `svpp_base` (`Arena`, `StrongId`, `Result<T>` + `SV_TRY`, `Diagnostic`, `Logic4`, plus `SideTable<Id,V>` and `sv::Context`). Dual-mode CMake (`FILE_SET HEADERS`, `FIND_PACKAGE_ARGS`, `SOURCE_SUBDIR c++`), `VERIFY_INTERFACE_HEADER_SETS=ON`, DAG check, ASan/UBSan/TSan presets, and local `eda-workspace` superbuild. | `svpp` links `sv::base` via `FetchContent` (replaces duplicate `svpp_base` code). | `svlang/c++` 100% green under GCC/Clang ASan+UBSan+TSan; `svpp` `./scripts/gate.sh` 6/6 PASS (245/245 tests). |
| **Stage 1: Unified `sv::syntax` + `sv::sema`** *(3–6 weeks)* | Lift `svpp_lang` (15.9K LOC) into `svlang/c++` (`sv::syntax` + `sv::sema`). Add lossless token trivia + full source spans for linter `--fix` and LSP; close remaining IEEE §11/elaboration gaps against Rust `svlang`. | `svpp` deletes `libs/svpp_lang` and links `sv::syntax` + `sv::sema`. Both `svlang` Slang oracle gates and `svpp` compliance gates run on `svlang/c++`. | `svpp` 245/245 + `sv-tests` ≥79.4% + `ibex_alu` bit-exact + `uvm-1.2` 0 parse/elab errors + zero TSan violations in concurrent read stress test. |
| **Stage 2: `sv::ir_rtl` + `svcc/c++` Port** *(4–8 weeks)* | Port `svlang/crates/{sv-netlist,sv-btor2,sv-aiger,sv-yosys}` (~33K LOC Rust) into `sv::ir_rtl` with concept-based `PassManager` + `SideTable`. Port all of `svcc` (33.5K LOC: SV→SC, SC→SV, Z3 equiv) to `svcc/c++` over `sv::sema` + `sv::ir_rtl` + pure-C `z3.h` RAII wrapper. | `svcc/c++` replaces Rust `svcc`. **Flywheel #1 live:** `svcc/c++` Z3 equivalence + `sv++` native-SV vs emitted-SystemC co-sim on `common_cells` & `ibex`. | `svlang/tools/gates/netlist_gate.py` 100% green on `sv::ir_rtl`; `svcc/c++` 100% Z3 equivalence + cycle-accurate `sv++` co-sim parity; Rust `svcc` retired. |
| **Stage 3: `sv::ir_power`, `InFormal` Bridge & `.svkdb` v1** *(4–8 weeks)* | Extract `svpp` UPF 3.1 binder into `sv::ir_power` shared with `systemc-lp`. Freeze FlatBuffers `.svkdb` v1 schema (`sv::kdb`) over stabilized IRs. Emit hierarchy-preserving BTOR2/AIGER/UPF/`.svkdb` from `svlang/c++`. | `svpp` + `systemc-lp` consume `sv::ir_power`; `InFormal` ingests compiled `svlang/c++` artifacts (retiring `informal-svlang` 14.5K LOC without FFI or rewriting 160K LOC of Rust formal engines). **Flywheel #2 live:** `InFormal` CEX witness → `sv++` replay. | Closed-loop `InFormal` CEX reproduces exact failing cycle in `sv++`; `systemc-lp` + `svpp_lp` 100% green; `.svkdb` round-trip fuzz-clean under ASan/UBSan. |
| **Stage 4: `svlang-lsp`, `svlang-lint` & ABI v1.0** *(Ongoing / demand-driven)* | Port `svlang-lsp` (6K LOC) with file/preamble caching (add Salsa incremental queries only if p95 latency >20 ms). Port `svlang-lint` (64K LOC) rule-family by rule-family using `testdata/rules/{bad,good}.sv` + `test_fix_invariants.py` as oracle. Enable `BUILD_SHARED_LIBS=ON` + `abidiff` + plugin C-ABI when external plugins/Studio passes need it. | `svlang` CLI/LSP/linter run natively on C++23; Rust `svlang` retired only at 100% lint rule parity. | 100% `test_fix_invariants.py` + rule catalog parity; LSP p95 latency gate; `abidiff` clean on `v1.0` DSO release. |

---

## 5. Open Decisions to Confirm Before Starting Stage 0

1. **`InFormal` long-term boundary:** Keep `InFormal` in Rust consuming compiled `svlang/c++` artifacts (BTOR2/AIGER/`.svkdb` + SVA + UPF) permanently, or treat Stage 3 as a bridge toward an eventual C++23 rewrite of `InFormal`?
2. **`svlang` side-by-side repo layout:** Confirm keeping `svlang/crates/` intact on `main` (preserving `crates.io` `0.6.2` and `informal` builds) while developing `svlang/c++/` side-by-side through Stages 0–3.
