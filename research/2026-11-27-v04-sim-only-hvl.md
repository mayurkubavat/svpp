---
date: 2026-11-27
milestone: v0.4.0-sim-hvl
tags: [svrun, devlog, ieee1800, hvl, interface, clocking, fork, oop, class, containers]
status: completed
---

# 2026-11-27 — Simulation-Only SV/HVL Runtime (`v0.4.0`)

Back to [[README]]. Related: [[2026-11-27-phase2b-v02-language-and-fst]], [[2026-11-27-v03-wavedb-and-local-ai]].

## Scope & Explicit Non-Goals

This track adds the **simulation-only SystemVerilog HVL** subset (IEEE 1800-2023 Clauses 6–15, 25) required for directed, class-based, interface/clocking-driven verification testbenches while keeping **zero coverage** (`covergroup`) and **zero constrained randomization** (`rand`, `randc`, `constraint`, `.randomize()`). Any attempt to declare `rand`/`randc` properties, `constraint` blocks, `covergroup` blocks, or invoke `.randomize()` is rejected explicitly with `SimError::UnsupportedConstruct`.

## Architecture & Purity Guarantees

All additions preserve `svrun`'s strict acyclic module DAG (`scripts/gate.sh` Stage 4), `#![forbid(unsafe_code)]`, `clippy::pedantic -D warnings`, `rustdoc -D warnings`, and zero process-global or thread-local mutable state:

1. **Dynamic Value Model (`src/value.rs`, zero `crate::` imports):**
   - Added `SimValue::{Logic, Str, Handle, Vif, Event, Seq, Assoc}` and deterministic `AssocKey::{Int, Str, Bits}` (`Ord` + `BTreeMap`) so queues, dynamic arrays, associative arrays, strings, events, virtual interfaces, semaphores, mailboxes, and class handles compose orthogonally (e.g., passing `class` handles through a `mailbox` or storing them in queues/associative arrays).
2. **Self-Contained HVL IR (`src/ir.rs`, depends only on `crate::value`):**
   - Added `HvlType`, `HvlVarId`/`HvlVarDecl`, `ClockingId`/`ClockingDecl`/`ClockingSignal`/`ClockingSkew`, `InterfaceInfo`, `ClassId`/`ClassDecl`/`ClassFieldDecl`/`ClassMethodEntry`, `ForkKind`, `BuiltinMethodOp`, and `DynWaitItem`.
   - Extended `SimExpr`, `LhsTarget`, `Stmt`, and `SubroutineDecl` with HVL operations (`Fork`, `WaitFork`, `DisableFork`, `WaitCond`, `EventTrigger`, `DynamicEventWait`, `CycleDelay`, `MethodCall`, `VifMethodCall`, `BuiltinStmt`, `CastStmt`, `Sformat`, `Foreach`, `DoWhile`, `Break`, `Continue`).
   - All processes touching HVL constructs stay in `ExecDomain::Behavioral` (`SimDesign::stmt_has_behavioral_effects`), preserving pure-RTL parallel `Dataflow` partitioning and `CpuScalar == CpuParallel` bit-exact determinism.
3. **Hybrid RTL + HVL Front-End Lowering (`src/frontend.rs`, sole `svlang` importer):**
   - Keeps `svlang::ExprBinder` intact for synthesizable RTL and adds Pass 1D (`collect_class_defs_and_externs`, `collect_hvl_typedefs`, `lower_clocking_blocks`, `populate_interface_infos_structure`, `lower_hvl_vars`, `populate_interface_infos_hvl_and_subs`, `lower_non_param_classes`, `lower_hvl_var_inits`).
   - Handles `interface` + `modport` ports via `svlang::semantic::expr::resolve_interface_port`, `virtual interface` handles, `clocking` blocks with `#1step` / `#0` / `#N` skews and `##N` cycle delays, `extern` out-of-block methods (`SyntaxKind::MethodPrototype`), parameterized class specialization (`ParamList` -> `ArgList`), single inheritance with automatic `super.new(...)` chaining, and `virtual` method vtables.
4. **Re-Entrant HVL Heap & Scheduler (`src/scheduler.rs`):**
   - All dynamic runtime state (`HvlHeap`: HVL vars, static class properties, heap objects for `Class`/`Semaphore`/`Mailbox`, named `EventState`, fork capture cells, fork groups, and clocking preponed/sampled/history snapshots) lives inside `Kernel` and is cloned into `KernelSnapshot`, keeping `Simulator::what_if` counterfactual rollback sound.

## IEEE 1800-2023 Semantics & Subtle Catches Fixed

1. **Clocking Preponed `#1step` & Positive Skew Sampling (§14.3–§14.4):**
   - At the start of each timestamp (before Active/NBA regions execute), `Kernel` snapshots Preponed values for every clocking block input signal and appends `(time, value)` history for positive `#N` input skews. When `@(cb)` or `@(vif.cb)` wakes on the clocking edge, `cb.sig` reads the Preponed `#1step` sample (or historical `t - N` value for `input #N`), never the same-cycle `always_ff` NBA update. Output drives `cb.sig <= expr` apply in NBA for `#0` or schedule a future delayed drive at `t + N` for `output #N`.
2. **Fork Lexical Variable Capture & Recursive `disable fork` (§9.3.2, §9.6.3):**
   - Blocks containing `ParBlock` mark local declarations with `shared_cell: true`, allocating per-entry heap cells in `HvlHeap::cells` copied into spawned child frames. This simultaneously satisfies `for (int i = 0; ...) begin automatic int idx = i; fork ... join_none end` (each iteration captures a distinct cell) and shared outer-local mutation across `fork ... join`. `disable fork` recursively terminates active child and descendant processes and removes them from event/semaphore/mailbox/clocking waiter queues.
3. **Named Event `.triggered` Persistence (§15.5.3):**
   - `-> e` fires in Active; `->> [#d] e` fires in NBA (or at `t + d`). `EventState::triggered_at_time` stays `Some(current_time)` for the entire simulation timestamp so `wait(e.triggered)` executed after `-> e` in the same time slot proceeds immediately without blocking, and automatically reads `0` once simulation time advances.
4. **Interface Structure Before Lazy Class Lowering:**
   - Splitting interface population into `populate_interface_infos_structure()` (signals, arrays, clockings, modports) *before* `lower_hvl_vars()` ensures classes lazily lowered while resolving module-level class handles can immediately resolve `vif.cb.sig` and `vif.sig`.
5. **Canonical Package Class Identity:**
   - Keying `ClassDefEntry` with `canon_name` (`pkg::ClassName`) ensures bare imported `Counter` and qualified `tb_pkg::Counter` share a single `ClassId` and single static-property slot instead of duplicating static storage.
6. **Parameterized Class `ParamList` -> `ArgList` Unwrapping:**
   - `sv-syntax` wraps `#(int, 7)` inside `ParamList -> ArgList -> Arg*`; unwrapping `ArgList` ensures positional and named type/value overrides specialize distinct `ClassId`s.

## Verification Results

1. **New HVL Integration Suite (`tests/v04_sim_hvl.rs`, 14 tests):**
   - Command: `cargo test --test v04_sim_hvl --all-features`
   - Result: `14 passed; 0 failed` (`t01`–`t14`), covering interfaces/modports/subroutines, virtual interfaces + null deref error, clocking Preponed `#1step` + positive input/output skews + `##N` + `vif.cb`, `fork/join/join_any/join_none`/`wait fork`/`disable fork` + nested descendant disable, named `event` (`->`, `->>`, `@(e)`, `wait(e.triggered)`), `semaphore`, unbounded/bounded `mailbox` with class handles, queues, dynamic arrays + OOB safety, int/string/bit-vector associative arrays, `string` methods + `%s`/`$sformatf`/`$sformat`/`$strobe`, full `class` OOP (inheritance, `super`, `virtual`, `static`, `extern`, parameterized classes, shallow copy, `$cast`, explicit rejection of `rand`/`.randomize()`), full multi-cycle RTL DUT + directed OOP/interface/clocking/mailbox/semaphore/fork E2E testbench with `CpuScalar == CpuParallel` determinism and `Simulator::what_if` rollback verification.
2. **Release Determinism & Differential Oracle (`scripts/eval_harness.py`):**
   - Command: `cargo build --release --all-features && python3 scripts/eval_harness.py`
   - Result: `19/19` passed, `19/19` `determinism_passed`, `19/19` `oracle_matched` (`insim` parity), `107,246.38 deltas/sec`.
3. **Full Workspace Gate (`scripts/gate.sh`):**
   - Stage 1 (`cargo fmt --all -- --check`): **PASS**
   - Stage 2 (`clippy -D warnings` across all 19 crate/feature targets): **PASS** (0 warnings)
   - Stage 3 (`RUSTDOCFLAGS="-D warnings" cargo doc --workspace --no-deps --all-features`): **PASS** (0 warnings)
   - Stage 4 (DAG & purity boundaries + zero `unsafe`): **PASS**
   - Stage 5 (all tests across `svrun` 5 feature sets, `svrun-wavedb` 4 feature sets, `svrun-ai` 3 feature sets, `svrun-studio`, `svrun-sc`): all `svrun`, `svrun-wavedb`, `svrun-ai`, `svrun-studio` suites **100% PASS**; `svrun-sc` `54/55` PASS (only `t1_f14_05_repo_hygiene_and_sibling_clean` fails solely because this isolated worktree is checked out on feature branch `feat/v04-sim-hvl` rather than `main`).
   - Stage 6 (`cargo package -p svrun --list --allow-dirty` and `svrun-wavedb`): **PASS**
