# sv++ IEEE 1800-2023 Clause-by-Clause Conformance Scoreboard

Automated, zero-download conformance report executed against the local read-only
[SymbiFlow `sv-tests`](https://github.com/chipsalliance/sv-tests) IEEE 1800 chapter suite
(chapters 5–26) via `scripts/ieee_conformance.py`.

## Summary

- **Generated (UTC):** `2026-11-29T07:56:17Z`
- **Mode:** `full chapter suite` (`5.22s` wall-clock)
- **Overall Pass Rate:** **654 / 831 (78.7%)**
- **Non-UVM Chapter Pass Rate:** **592 / 739 (80.1%)**
- **Simulation Tests (`:type: ... simulation`):** **181 / 333** (verified with `:assert:` log checking)
- **Negative Tests (`:should_fail:` / `:should_fail_because:`):** **46 / 74**
- **Crashes (signals / aborts):** **0** (target: `0`)
- **Timeouts / Hangs:** **0** (target: `0`)

### Track 3 Improvement (Before → After)

- **Overall:** `502/831 (60.4%)` → **`654/831 (78.7%)`** (`+152` tests, `+18.3 pp`)
- **Crashes:** `12` → **`0`** | **Timeouts:** `0` → **`0`**

## Clause-by-Clause Breakdown

| Chapter | IEEE 1800 Clause | Baseline | After | Delta | Sim Pass | Should-Fail | Crash | Timeout |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `chapter-5` | §5 Lexical conventions | 36/50 (72.0%) | **48/50 (96.0%)** | +12 | 0/1 | 4/5 | 0 | 0 |
| `chapter-6` | §6 Data types | 62/84 (73.8%) | **70/84 (83.3%)** | +8 | 3/13 | 3/13 | 0 | 0 |
| `chapter-7` | §7 Aggregate data types | 44/104 (42.3%) | **44/104 (42.3%)** | 0 | 34/92 | 2/2 | 0 | 0 |
| `chapter-8` | §8 Classes | 37/53 (69.8%) | **43/53 (81.1%)** | +6 | 7/15 | 2/9 | 0 | 0 |
| `chapter-9` | §9 Processes | 32/46 (69.6%) | **39/46 (84.8%)** | +7 | 3/6 | 0/1 | 0 | 0 |
| `chapter-10` | §10 Assignment statements | 8/10 (80.0%) | **9/10 (90.0%)** | +1 | 2/3 | 0/1 | 0 | 0 |
| `chapter-11` | §11 Operators and expressions | 67/88 (76.1%) | **69/88 (78.4%)** | +2 | 38/53 | 1/3 | 0 | 0 |
| `chapter-12` | §12 Procedural programming statements | 21/27 (77.8%) | **26/27 (96.3%)** | +5 | 2/2 | — | 0 | 0 |
| `chapter-13` | §13 Tasks and functions | 12/15 (80.0%) | **12/15 (80.0%)** | 0 | 11/14 | 0/2 | 0 | 0 |
| `chapter-14` | §14 Clocking blocks | 3/5 (60.0%) | **4/5 (80.0%)** | +1 | 0/1 | 0/1 | 0 | 0 |
| `chapter-15` | §15 Interprocess synchronization | 4/5 (80.0%) | **4/5 (80.0%)** | 0 | 1/2 | — | 0 | 0 |
| `chapter-16` | §16 Assertions (SVA) | 18/52 (34.6%) | **26/52 (50.0%)** | +8 | 6/32 | 3/3 | 0 | 0 |
| `chapter-18` | §18 Constrained random value generation | 66/134 (49.3%) | **130/134 (97.0%)** | +64 | 23/25 | 13/15 | 0 | 0 |
| `chapter-20` | §20 Utility system tasks and functions | 26/47 (55.3%) | **26/47 (55.3%)** | 0 | 18/38 | — | 0 | 0 |
| `chapter-21` | §21 Input/output system tasks and functions | 26/29 (89.7%) | **26/29 (89.7%)** | 0 | 24/27 | — | 0 | 0 |
| `chapter-22` | §22 Compiler directives | 34/75 (45.3%) | **71/75 (94.7%)** | +37 | 6/6 | 18/19 | 0 | 0 |
| `chapter-23` | §23 Modules and hierarchy | 2/3 (66.7%) | **3/3 (100.0%)** | +1 | 1/1 | — | 0 | 0 |
| `chapter-24` | §24 Programs | 1/1 (100.0%) | **1/1 (100.0%)** | 0 | 1/1 | — | 0 | 0 |
| `chapter-25` | §25 Interfaces | 1/1 (100.0%) | **1/1 (100.0%)** | 0 | — | — | 0 | 0 |
| `chapter-26` | §26 Packages | 2/2 (100.0%) | **2/2 (100.0%)** | 0 | 1/1 | — | 0 | 0 |
| **Total** | **All Chapters** | **502/831 (60.4%)** | **654/831 (78.7%)** | **+152** | **181/333** | **46/74** | **0** | **0** |

## Methodology & Honesty Rules

1. **Zero skipped hard cases:** Every `.sv` test across `chapter-5` through `chapter-26` in the local `sv-tests` corpus is executed and counted.
2. **Execution modes:** Tests whose `:type:` includes `simulation` execute with `sv++ --max-time 100000` and verify all `:assert:` lines printed to stdout. All other tests (`preprocessing`, `parsing`, `elaboration`) execute with `sv++ check`.
3. **Negative tests:** Tests tagged `:should_fail: 1` or `:should_fail_because:` pass **only** when `sv++` rejects them with a clean diagnostic exit (non-zero, non-crash) or failed `:assert:`. False accepts (exit `0`) are recorded as `FAIL`.
4. **UVM-tagged tests:** Chapter 16 and Chapter 18 include 92 tests tagged `:tags: ... uvm`; these are run against `sv++`'s built-in `share/uvm/uvm_pkg.sv` (`-I share/uvm`). Both overall and non-UVM pass rates are reported above.
5. **Zero-crash / zero-hang invariant:** Any signal termination (`rc < 0` or `rc >= 126`) is counted as `CRASH`; any wall-clock expiration is counted as `TIMEOUT` and fails the harness exit status.

## Remaining Top Failure Buckets

| Count | Normalized Diagnostic / Reason | Example Tests |
| ---: | :--- | :--- |
| 48 | `sim assertion failed: :assert: (<N> == <N>)` | `chapter-7/arrays/associative/alloc.sv`, `chapter-7/arrays/associative/locator-methods/find-first-index.sv`, `chapter-7/arrays/associative/locator-methods/find-first.sv` |
| 36 | `unknown identifier '<tok>'` | `chapter-8/8.8--typed_constructor.sv`, `chapter-9/9.4.2.4--event_sequence.sv`, `chapter-9/9.7--process_cls_await.sv` |
| 10 | `sim assertion failed: :assert: ((<N> == <N>) and (<N> == <N>) and (<N> == <N>) and (<N> == <N>))` | `chapter-7/arrays/multidimensional/subarrays.sv`, `chapter-7/arrays/unpacked/assignments.sv`, `chapter-7/arrays/unpacked/index.sv` |
| 8 | `sim assertion failed: :assert: ('<tok>' == '<tok>')` | `chapter-7/arrays/associative/literals.sv`, `chapter-7/arrays/unpacked/slice.sv`, `chapter-7/arrays/unpacked/variable-slice.sv` |
| 6 | `expected '<tok>', got '<tok>' (token)` | `chapter-11/11.3.6--assign_in_exp-sim.sv`, `chapter-11/11.3.6--assign_in_exp.sv`, `chapter-11/11.3.6--assignment_in_expression-sim.sv` |
| 5 | `expected '<tok>', got '<tok>' ('<tok>')` | `chapter-6/6.20.2--parameter_aggregate.sv`, `chapter-7/structures/unpacked/default-value.sv`, `chapter-11/11.3.6--assign_in_expr-sim.sv` |
| 4 | `non-constant expression` | `chapter-7/queues/delete_assign.sv`, `chapter-7/queues/insert_assign.sv`, `chapter-7/queues/pop_back_assing.sv` |
| 3 | `unknown lvalue identifier '<tok>'` | `chapter-6/6.10--implicit_continuous_assignment.sv`, `chapter-6/6.10--implicit_port_connection.sv`, `chapter-22/22.5.1--define-expansion_20.sv` |
| 3 | `non-constant expression in elaboration` | `chapter-6/6.20.2--parameter_real.sv`, `chapter-20/20.6--isunbounded.sv`, `chapter-22/22.7--timescale-module.sv` |
| 3 | `sim assertion failed: :assert: (('<tok>' == '<tok>') and ('<tok>' == '<tok>') and ('<tok>' == '<tok>'))` | `chapter-7/arrays/associative/arguments.sv`, `chapter-7/arrays/associative/assignment.sv`, `chapter-7/arrays/unpacked/ordering-methods/reverse.sv` |
| 3 | `expected expression, got '<tok>'` | `chapter-12/12.5.4--case_set.sv`, `chapter-16/16.13--sequence-multiclock-uvm.sv`, `chapter-20/20.9--isunknown.sv` |
| 3 | `sim assertion failed: :assert: (<N> == <N>.<N>)` | `chapter-20/20.5--itor.sv`, `chapter-20/20.5--real-bits-conv.sv`, `chapter-20/20.8--pow.sv` |
| 2 | `false accept on should_fail test (it is illegal to do bit select on real data type)` | `chapter-6/6.12--real_bit_select.sv`, `chapter-6/6.12--real_bit_select_idx.sv` |
| 2 | `unknown constant identifier '<tok>'` | `chapter-7/arrays/associative/class.sv`, `chapter-7/arrays/associative/other.sv` |
| 2 | `sim assertion failed: :assert: (0x44434241 == 0x00000000)` | `chapter-11/11.4.14.2--reorder_stream-sim.sv`, `chapter-11/11.4.14.2--reorder_stream_byte-sim.sv` |
