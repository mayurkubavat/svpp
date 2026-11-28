# `svl v0.7.0` Plan — Forked Accellera `CRAVE` + `FC4SC` Integration & Fork Bug-Flushing Harness

## 1. API Audit of Your Installed Forks (`/Users/mkubavat/.local/opt/accellera/`)

### 1.1 Forked `crave` (`crave-20261124-3f42ff7d5-uvm76dee61d0`)
**Already present and directly usable:**
- **Dual solver backends:** Ships both **`libcudd.a`** (CUDD BDD) and **`libz3.a` / `libz3.dylib`** (Z3 SMT via `metaSMT`), selectable via `FactoryMetaSMT::setSolverType("Z3" | "CUDD")`.
- **IEEE 1800-2017 §11.6 / §11.8 SV arithmetic & signedness:** `crave::set_sv_signedness(true)` is already implemented (`ConstrainedRandom.hpp:100`).
- **Rich runtime AST (`crave/ir/Node.hpp`):** Already includes `VariableExpr`, `Constant`, `VectorExpr`, `VectorReduction`, `VectorReduceWith`, `VectorContains`, `Inside`, `RangeExpr`, `TolPlusMinusExpr` (`[a +:- b]`), `TolPlusPctExpr` (`[a +:% b]`), `Bitslice`, `ExtendExpression`, `LogicalIffOpr` (`<->`), `IfThenElse`, `OneHotExpr`, `OneHot0Expr`, `CountOnesExpr`, `Clog2Expr`, `SelfDeterminedExpr`, `BoundsCheckExpr`.
- **SV §18 semantics:** Per-instance `Generator(std::unique_ptr<VariableContainer>)`, `Randc.hpp` (up to 16-bit cyclic `randc` + `undoRandcEntries`), `SolveOrder.hpp` (`solve x before y`), `soft_expr`, `DistReferenceExpr` (`:=` / `:/`), `analyseContradiction()` (UNSAT cores), `getInactiveSofts()`.
- **Type-erased bitstring read:** `VariableGenerator::read(int id, std::string& value)` handles arbitrary bitwidths without C++ templates.

**Gaps & bug-flushing targets spotted in `crave`:**
1. **Private runtime-IR entry points on `Generator`:** `ConstraintManager::makeConstraint(name, id, NodePtr, &ctx, soft, cover)`, `VariableGenerator::read(int id, std::string&)`, and `set_randc(int id, bool)` exist internally but `Generator` only exposes Boost.Proto-templated wrappers.
   - *Fix (small upstream patch to your `crave` fork — ~25 LOC):* Expose `addNodeConstraint(name, NodePtr, soft, cover)`, `setRandc(int id, unsigned bitsize, bool on)`, `addDistRef(...)`, and `readBits(int id, std::string& out)` publicly on `crave::Generator`. (Alternative without touching the fork: wrap via `crave::Variable<uint64_t>` / `crave::WriteReference`, which limits arbitrary widths >64-bit and forces template dispatch.)
2. **Global mutable state (TSan hazards):** `FactoryMetaSMT::solver_type_` (static global), `set_sv_signedness()` (global flag), `set_global_seed()` / `RandomSeedManager`, `new_constraint_id()`, and `RandcState` lifetime (`Generator.hpp:168` notes `RandcState` persists after generator destruction unless `randc(var, false)` is called — ASan leak / cross-run pollution risk).
3. **CMake transitive dependencies (`crave-config.cmake`):** Pulls `metaSMT::metaSMT`, `Boost::filesystem`, `SystemC::systemc`, `Threads::Threads` (compiled with exceptions & RTTI).

---

### 1.2 Forked `fc4sc` (`fc4sc-20261124-adb746d01`)
**Already present and directly usable:**
- **Header-only C++ library** (`FC4SC::fc4sc` target via `FC4SCConfig.cmake`).
- **Dynamic runtime construction:** `dynamic_covergroup_factory`, `dynamic_coverpoint_factory`, `dynamic_covergroup`, `extend()`, `set_iff()`, `sample_with(...)`, `add_cross_by_name<Args...>(name, cvp_names, restrictions...)`.
- **Per-simulation isolation:** `dynamic_covergroup` accepts an explicit `fc4sc::global* cntxt` pointer, enabling one isolated `fc4sc::global` per `svl::sim::Kernel`.
- **UCIS XML DB & merge:** `fc4sc_coverage_db.hpp` (`load_coverage_db`, `merge_coverage_db`, `xml_printer::coverage_save`).
- **Closed-loop CDG:** `fc4sc_crave.hpp` translates uncovered bins/intervals/cross tuples into CRAVE constraints.

**Real bugs & gaps already spotted in `fc4sc` during this audit:**
1. **Bug #1 — Non-`std::exception` throws:** `fc4sc_covergroup.hpp:1000` and `:1031` throw a raw `std::string` (`throw ("Cannot have multiple coverpoints...")`), and `fc4sc_master.hpp:102` throws a raw `const char*`. Any `catch (const std::exception&)` misses these and aborts via `std::terminate()`.
   - *Defense in `svl_fc4sc`:* Always wrap adapter boundaries in `catch (const std::exception&)` + `catch (const std::string&)` + `catch (const char*)` + `catch (...)`.
   - *Upstream fork fix:* Convert raw string/`const char*` throws to `std::invalid_argument` / `std::runtime_error`.
2. **Dynamic-arity `cross`:** `cross<Args...>` is variadic at compile time. Because `svl_fc4sc` can normalize SV coverpoint samples to `int64_t` (signed) / `uint64_t` (unsigned), arities `2..8` can be dispatched cleanly in `svl_fc4sc` via a small arity switch today; `N > 8` (or mixed signed/unsigned crosses) benefits from a runtime-arity `dynamic_cross` in the `fc4sc` fork.
3. **In-memory `Snapshot()` / `Restore()` for `RunWhatIf`:** `fc4sc` currently persists via UCIS XML, not fast in-memory hit-count snapshots. `svl_fc4sc` needs lightweight hit-count save/restore so speculative `KernelSnapshot` rollbacks never pollute live coverage.
4. **ASan ownership audit:** `covergroup` allocates `covergroup_data_model* cvg_data = new covergroup_data_model;` (`fc4sc_covergroup.hpp:66`) managed via `fc4sc::global` teardown; verify zero leaks and zero double-frees across repeated `Kernel` create/destroy cycles under `asan-ubsan`.

---

## 2. Separation-of-Concerns Architecture in `svl`

### 2.1 Library DAG (Strictly Acyclic, Zero Core Contamination)

```text
  svl_base  (-fno-exceptions -fno-rtti)
     ▲
  svl_lang  (parses rand/randc/constraint/covergroup/coverpoint/cross behind FeatureFlags)
     ▲
  svl_ir    (flat ConstraintClassIR + CovergroupIR; pure POD/dense IDs)
     ▲
  svl_frontend  (lowers SV AST -> IR; respects --sim-only vs CRV/Coverage enabled)
     ▲
  svl_sim   (-fno-exceptions -fno-rtti, ZERO Boost/Z3/CUDD/CRAVE/FC4SC deps)
     │   Defines two pure abstract noexcept ports:
     │     • sim::ConstraintSolver   (RegisterClass, Solve, SetMode, Snapshot/Restore, Diagnostics)
     │     • sim::CoverageCollector  (RegisterCovergroup, Instantiate, Sample, Query, SaveUcis, LoadUcis, Snapshot/Restore)
     ▲
     ├── libs/svl_crave  [OPTIONAL: SVL_ENABLE_CRAVE, -fexceptions -frtti]
     │     Implements sim::ConstraintSolver using crave::crave (Z3 + CUDD)
     │     Translates all exceptions -> svl::Error at the boundary
     │
     ├── libs/svl_fc4sc  [OPTIONAL: SVL_ENABLE_FC4SC, -fexceptions -frtti]
     │     Implements sim::CoverageCollector using FC4SC::fc4sc (+ optional fc4sc_crave CDG)
     │     Owns isolated std::unique_ptr<fc4sc::global> per Kernel
     │
     └── apps/svl, libs/svl_mcp, apps/svl-studio/host
           Injects SvLCraveSolver / SvlFc4scCollector when enabled;
           exposes coverage reports, UNSAT cores, and CDG hints to CLI/MCP/Studio
```

### 2.2 Preserving Existing Invariants
- **Core purity:** `libs/svl_{base,lang,ir,frontend,sim,wavedb,query,mcp}` stay 100% `-fno-exceptions -fno-rtti`, zero HTTP, zero third-party solver/coverage dependencies.
- **Simulation-Only mode intact:** Passing `--sim-only` (or building with `SVL_ENABLE_CRAVE=OFF` / `SVL_ENABLE_FC4SC=OFF`) keeps exact exit-code `4` (`ErrorCode::kUnsupportedConstruct`) behavior.
- **Swappable engines:** Any future native Bitwuzla solver or alternative coverage engine implements the same `sim::ConstraintSolver` / `sim::CoverageCollector` interface with zero changes to `svl_lang`, `svl_ir`, or `svl_sim`.
- **Gate integration (`scripts/gate.sh`):** Update Stage 4 DAG checker to validate `svl_crave` and `svl_fc4sc` as strict leaf adapters (never depended on by core `svl_*` libraries).

---

## 3. IEEE 1800-2023 Feature Coverage Map

### 3.1 Constrained Randomization (`sim::ConstraintSolver` ↔ `libs/svl_crave`)
| IEEE 1800-2023 Construct (§18) | `svl_ir` Representation | `libs/svl_crave` Lowering | Notes |
| --- | --- | --- | --- |
| `rand` / `randc` class fields | `RandFieldDecl` (id, width, signed, cyclic) | `VariableExpr` + `setRandc` | `randc` ≤ 16-bit per §18.4.2 |
| `constraint c { ... }` | `ConstraintBlock` (name, expr tree, `is_soft`) | `crave::NodePtr` + `ConstraintManager` | `crave::set_sv_signedness(true)` |
| Operators: arithmetic, bitwise, shift, compare, `?:`, `->`, `<->`, `inside { ... }` | `ConstraintExpr` DAG | Direct 1:1 map to `crave/ir/Node.hpp` | Includes `[a +:- b]`, `$onehot`, `$countones`, `$clog2` |
| `soft expr;` | `ConstraintItem::is_soft = true` | `makeConstraint(..., soft=true)` | Surfaces `getInactiveSofts()` to evidence/CLI |
| `x dist { v := w, [a:b] :/ w }` | `DistConstraint` | `DistReferenceExpr` / `crave::distribution` | Verify `:=` vs `:/` statistical weights |
| `solve a before b;` | `SolveOrderEdge(a, b)` | `Generator::addSolveOrder(a, b)` | Detects cycles cleanly |
| `obj.randomize() with { ... }` | Inline `ConstraintBlock` | Scoped temporary constraint + `next()` | Plus `pre_randomize()` / `post_randomize()` hooks |
| `obj.rand_mode(0/1)` / `c.constraint_mode(0/1)` | Runtime mode map on object | `keepValues()` / `enableConstraint()`/`disableConstraint()` | Preserves state vars when `rand_mode(0)` |
| `std::randomize(a, b) with { ... }` | Ad-hoc var list + inline constraint | Ephemeral `Generator(owned_vcon)` | Works in modules & tasks without classes |
| `unique { a, b, c }` & `foreach (arr[i])` | `UniqueConstraint` / `ForeachConstraint` | Pairwise `NotEqualOpr` / `VectorGenerator` | Phase 2 after scalar/class CRV |
| Contradiction / UNSAT diagnostics | `SolveResult::unsat_cores` | `Generator::analyseContradiction()` | Exposed in CLI, `svl_mcp`, and Studio |

### 3.2 Functional Coverage (`sim::CoverageCollector` ↔ `libs/svl_fc4sc`)
| IEEE 1800-2023 Construct (§19) | `svl_ir` Representation | `libs/svl_fc4sc` Lowering | Notes |
| --- | --- | --- | --- |
| `covergroup cg @(event); ... endgroup` | `CovergroupDecl` + sampling trigger | `dynamic_covergroup_factory` + `dynamic_covergroup` | Supports both event-triggered and manual `.sample(...)` |
| `coverpoint expr iff (cond) { ... }` | `CoverpointDecl` (width, signed, bins, iff) | `create_coverpoint<int64_t/uint64_t>` | Evaluates SV expr/iff in `Kernel`, pushes sample value |
| Explicit, array `bins b[]`, fixed `bins b[N]`, `default`, `ignore_bins`, `illegal_bins` | `BinSpec` list | `fc4sc::bin`, `ignore_bin`, `illegal_bin` | Illegal bin hits emit structured `WaveDb` event |
| Transition bins (`a => b`, `a [* m:n]`) | `TransitionBinSpec` | `fc4sc` transition bin API | Verify sequence reset/overlap behavior |
| `cross cp1, cp2 { binsof(...) intersect {...} }` | `CrossDecl` + `CrossSelectExpr` AST | `add_cross_with_bins` (arity 2..8 dispatch) | `binsof`, `&&`, `||`, `!`, `intersect` |
| `option.per_instance`, `weight`, `goal`, `at_least`, `auto_bin_max` | `CoverageOptions` | Mapped to `cvg_option` / `cvp_option` | Both instance & type options |
| `.get_coverage()`, `.get_inst_coverage()`, `.start()`, `.stop()` | Built-in covergroup methods | Direct delegation to `dynamic_covergroup` | Available inside SV expressions |
| `$set_coverage_db_name`, `$load_coverage_db`, UCIS merge | System tasks + `svl coverage` CLI | `fc4sc_coverage_db.hpp` + `xml_printer` | Round-trip verified against ground-truth oracle |

---

## 4. Fork Bug-Flushing & Differential Oracle Harness (`tests/crv_cov/`)

This is a first-class deliverable alongside the adapters — designed specifically to find and flush issues in your forked `crave` and `fc4sc` repos:

1. **Differential Solver Soundness Oracle (`svl_crave_diff_test`):**
   - Runs every SV constraint fixture under **both `Z3` and `CUDD`** backends (with fixed seeds).
   - Independently evaluates every hard constraint in `svl`'s own IEEE 1800 expression evaluator on every returned model: **any model violation is an immediate hard test failure** pinpointing the exact `crave` operator/width bug.
   - Flags SAT/UNSAT disagreements between `Z3` and `CUDD` on identical constraint sets (catches spurious UNSATs or `FixWidthVisitor` divergence).
2. **Statistical & Semantic Invariant Tests:**
   - `randc` exhaustion test (exact permutation of all legal values before repeat + exact `undoRandcEntries` rollback when a subsequent `randomize()` fails).
   - `solve a before b` chi-squared distribution check (e.g., `a -> b == 0` yields ~50/50 on `a`, not `2^-32`).
   - `dist` (`:=` vs `:/`) frequency convergence checks over N=2000 draws.
   - `soft` priority & inline `with {}` override checks + `analyseContradiction()` minimal UNSAT core check.
3. **UCIS Round-Trip & Ground-Truth Coverage Oracle (`svl_fc4sc_oracle_test`):**
   - Runs SV covergroup suites (auto bins, explicit/array bins, `ignore_bins`, `illegal_bins`, transition bins, `cross` with `binsof`/`intersect`, `iff` guards, multiple instances with `per_instance=1` vs `0`).
   - Compares `fc4sc` bin counts and percentages against a tiny independent reference tally in C++ — catches any off-by-one range, signedness, or cross-filtering discrepancy.
   - Writes UCIS XML → reloads via `$load_coverage_db` → merges two different seeds via `merge_coverage_db` → asserts exact additive bin counts and merged percentages.
4. **Sanitizer & Concurrency Torture (Integrated into `./scripts/gate.sh`):**
   - **ASan + UBSan:** Repeatedly creates/destroys `Kernel` + `SvlCraveSolver` + `SvlFc4scCollector` + `KernelSnapshot`/`RunWhatIf` rollbacks to catch `crave::Node` leaks, `RandcState` leaks, `fc4sc::global` / `covergroup_data_model` leaks, and UB.
   - **TSan:** Runs multiple independent `Kernel`s concurrently across threads with different seeds and covergroups to expose any unsynchronized globals in `crave` or `fc4sc`.
5. **Closed-Loop CDG Smoke (`svl_cdg_test`):**
   - Exercises `fc4sc_crave.hpp` feedback (uncovered SV coverpoint/cross bins → generated CRAVE constraints → faster closure vs unconstrained random) on a real SV DUT (e.g., `axi_lite_regbank` or `rr_arbiter`).
6. **Fork Issue Log (`research/fork-issues-flushed.md`):**
   - Every bug discovered in `crave` or `fc4sc` is recorded with minimal reproducer, sanitizer/oracle stack trace, whether patched in the fork or worked around at the adapter boundary, and regression test ID.

---

## 5. Phased Implementation Milestones (`v0.7.0`)

| Phase | Scope | Verification Gate |
| --- | --- | --- |
| **`M7.0`** | CMake discovery (`SVL_ENABLE_CRAVE`, `SVL_ENABLE_FC4SC`), pure abstract ports (`sim::ConstraintSolver`, `sim::CoverageCollector`) in `libs/svl_sim`, DAG gate rule update in `scripts/gate.sh` | `./scripts/gate.sh` green with both `OFF` (Sim-Only parity) and `ON` |
| **`M7.1`** | `svl_lang` + `svl_ir` + `svl_frontend` parsing & lowering for `rand`/`randc`, `constraint`, `soft`, `dist`, `solve..before`, `randomize() [with {}]`, `pre/post_randomize`, `rand_mode`, `constraint_mode`, `std::randomize` (gated behind `SimFeatures::enable_crv`) | `svl_lang` parser/elab unit tests + Sim-Only exit-code `4` still enforced when disabled |
| **`M7.2`** | `libs/svl_crave` adapter (`SV IR -> crave::NodePtr`, Z3/CUDD selection, seed & snapshot/restore, UNSAT core diagnostics) + **Differential Z3 vs CUDD vs SV-evaluator bug-flushing suite** | `svl_crave_test` + `svl_crave_diff_test` pass under `dev`, `asan-ubsan`, `tsan`, `release` |
| **`M7.3`** | `svl_lang` + `svl_ir` + `svl_frontend` parsing & lowering for `covergroup`, `coverpoint`, `bins`/`ignore_bins`/`illegal_bins`, transition bins, `cross`/`binsof`/`intersect`, `iff`, options, `.sample()`/`.get_coverage()`, `$load_coverage_db` (gated behind `SimFeatures::enable_coverage`) | `svl_lang` coverage parser/elab tests + Sim-Only exit-code `4` when disabled |
| **`M7.4`** | `libs/svl_fc4sc` adapter (isolated `fc4sc::global`, dynamic covergroup/coverpoint/cross, UCIS XML save/load/merge, `Snapshot/Restore`) + **Ground-truth & UCIS round-trip bug-flushing suite** | `svl_fc4sc_test` + `svl_fc4sc_oracle_test` pass under `dev`, `asan-ubsan`, `tsan`, `release` |
| **`M7.5`** | CLI (`svl --seed`, `--solver z3|cudd`, `--cov-out`, `svl cov-merge`, `svl cov-report`), `WaveDb`/`svl_mcp` coverage & UNSAT tools, optional closed-loop `fc4sc_crave` CDG test, `STATUS.md` + devlog + `fork-issues-flushed.md` | Full `./scripts/gate.sh` (all 6 stages) + `eval_harness.py` 19/19 + Studio tests |

---

## 6. Three Decisions Needed Before Starting `M7.0`

1. **Fork patching policy:** When we hit a clean upstream improvement or bug in your `crave` or `fc4sc` fork (like exposing the ~25-LOC public `NodePtr` façade on `crave::Generator`, or fixing the raw `std::string` throws in `fc4sc_covergroup.hpp:1000`), should we **report them in `fork-issues-flushed.md` for you to patch in the fork repos**, or also **locate & patch the local fork source repos directly**?
2. **Default CLI behavior when adapters are compiled in:** Should `svl` enable CRV + Coverage **by default** when built with `SVL_ENABLE_CRAVE=ON`/`SVL_ENABLE_FC4SC=ON` (with `--sim-only` opting back into exit-code `4`), or keep Simulation-Only as default and require `--enable-crv` / `--enable-cov`?
3. **Implementation scope for the first sprint:** Start with **`M7.0–M7.2` (Ports + `libs/svl_crave` + Z3/CUDD bug-flushing harness)** first and review any flushed `crave` bugs before `M7.3–M7.5` (`libs/svl_fc4sc`), or execute **`M7.0–M7.5` end-to-end** in one subagent run?
