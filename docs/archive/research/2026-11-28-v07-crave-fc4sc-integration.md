---
date: 2026-11-28
milestone: v0.7.0
tags: [svl, crave, fc4sc, crv, coverage, cdg, ieee-1800, cpp23]
status: active
---

# `svl v0.7.0` — IEEE 1800-2023 §18 CRV (CRAVE) & §19 Functional Coverage (FC4SC) Integration

## Summary

`svl v0.7.0` integrates the forked Accellera **`CRAVE`** (with `Z3` and `CUDD` backends via `metaSMT`) and **`FC4SC`** (with UCIS XML persistence/merging and `fc4sc_crave.hpp` closed-loop CDG) libraries behind strict hexagonal `noexcept` ports (`sim::ConstraintSolver`, `sim::CoverageCollector`) while keeping every core `svl` library 100% pure C++23 with `-fno-exceptions -fno-rtti` and zero third-party solver/coverage/Boost/SystemC dependencies.

## Architecture & Separation of Concerns

```text
libs/svl_base ─▶ svl_lang (FeatureFlags: enable_crv, enable_coverage)
             ├─▶ svl_ir   (ir/crv.hpp, ir/cov.hpp — pure C++23, zero CRAVE/FC4SC)
             └─▶ svl_frontend ─▶ svl_sim (sim::ConstraintSolver, sim::CoverageCollector)
                                    ├── svl_wavedb (IllegalBinHit recording)
                                    │     └── svl_query ─▶ svl_mcp (27 tools: +coverage_summary, +unsat_diagnostics)
                                    ├── [LEAF, -fexceptions -frtti] svl_crave (SVL_ENABLE_CRAVE)
                                    └── [LEAF, -fexceptions -frtti] svl_fc4sc (SVL_ENABLE_FC4SC)
```

- **Strict Leaf Adapters:** Enforced by Stage 4 of `scripts/gate.sh` — no core library may include `<crave/`, `<fc4sc`, `<z3`, `<cudd`, `<boost/`, or `<systemc`, and no library may link `svl_crave` or `svl_fc4sc`.
- **Sim-Only Parity Preserved:** `--sim-only` (and builds configured with `-DSVL_ENABLE_CRAVE=OFF -DSVL_ENABLE_FC4SC=OFF`) explicitly disable both CRV and Functional Coverage and return `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).
- **Default CLI Mode:** When compiled with `SVL_HAS_CRAVE` / `SVL_HAS_FC4SC`, `svl` enables CRV & Coverage by default, adding `--seed <N>`, `--solver z3|cudd`, `--cov-out <ucis.xml>`, `--sim-only`, `svl cov-merge`, and `svl cov-report [--json]`.

## Key Engineering Highlights

1. **IEEE 1800-2023 §18 CRV (`M7.1` + `M7.2`):**
   - Full parsing & IR lowering for `rand`/`randc`, `constraint` blocks (named, `extern`, out-of-block `Cls::name`), `soft`, `dist` (`:=` vs `:/`), `solve a before b`, `->`, `<->`, `inside` (incl. `+:-`/`+:%`), `if/else`, `unique`, `foreach` on fixed/dynamic arrays, `obj.randomize() [with { ... }]`, `std::randomize(...) [with { ... }]`, `pre_randomize()`/`post_randomize()`, `rand_mode(0/1)`, `constraint_mode(0/1)`, `$onehot`/`$onehot0`/`$countones`.
   - `libs/svl_crave` lowers `ir::ConstraintClassIR` directly to CRAVE runtime IR (`VariableContainer`, `Context`, `ConstraintManager`, `FixWidthVisitor`, `ConstraintPartitioner`, `VariableGenerator`, `SolveOrder`) with arbitrary-width `DynamicDistRefExpr`, `Snapshot`/`Restore` (preserving PRNG & `randc` permutations across `RunWhatIf`), and `analyseContradiction()` UNSAT cores.
   - Differential oracle (`svl_crave_diff_test`): compares `Z3` vs `CUDD` vs an independent IEEE 1800 expression evaluator across 6 fixtures, verifies `randc` cycle+UNSAT rollback, `solve..before` & `dist` (`:=` vs `:/`) distributions, and runs 4-thread concurrent `Z3`+`CUDD` TSan/ASan torture.
2. **IEEE 1800-2023 §19 Functional Coverage (`M7.3` + `M7.4`):**
   - Full parsing & IR lowering for `covergroup [@(event) | with function sample(...)]`, `coverpoint expr [iff (cond)]`, explicit/array `[]`/fixed `[N]`/`default`/`default sequence`/`ignore_bins`/`illegal_bins`, transition bins (`=>`, `[*]`, `[->]`, `[=]`), `cross` with `binsof`/`intersect`/`!`/`&&`/`||`, `option.*`/`type_option.*`, `.sample()`, `.start()`, `.stop()`, `.get_coverage()`, `.get_inst_coverage()`, `$get_coverage()`, `$set_coverage_db_name`, `$load_coverage_db`.
   - `libs/svl_fc4sc` owns an isolated per-`Kernel` `fc4sc::global`, implements bit-width-aware IEEE 1800 §19.5.1 auto-binning, arity `2..8` `cross` dispatch via `cross_bin_array`, in-memory `Snapshot`/`Restore`, and UCIS XML save/load/merge/report.
   - Independent ground-truth oracle (`svl_fc4sc_oracle_test`): verifies bin counts & percentages across all bin kinds, transitions, crosses, `per_instance` vs `merge_instances`, UCIS XML multi-seed merge + `$load_coverage_db` round-trip, and 4-thread TSan/ASan torture.
3. **Closed-Loop CDG & MCP (`M7.5`):**
   - `svl_cdg_test` drives the real `tests/fixtures/systemc/rr_arbiter/rtl/rr_arbiter.sv` DUT inside `svl::sim::Kernel` using `fc4sc_crave.hpp` (`fc4sc::cross_hole_constraint` + `fc4sc::randomize_with_holes`), closing all 30 `(req, lock)` cross bins and 4 `gnt` bins in strictly fewer cycles than unconstrained random.
   - `svl_mcp` expands to 27 tools (`+coverage_summary`, `+unsat_diagnostics`) via dependency-injected `SessionFactories` (zero CRAVE/FC4SC link deps in `svl_mcp`).
4. **Fork Bug-Flushing:**
   - **18 concrete issues** (`CRAVE-01`..`CRAVE-06`, `FC4SC-01`..`FC4SC-12`) were honestly flushed and cataloged with exact file:line, reproducers, adapter defenses, and suggested minimal upstream patches in [[fork-issues-flushed]].
