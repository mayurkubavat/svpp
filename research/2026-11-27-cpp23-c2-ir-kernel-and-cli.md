---
date: 2026-11-27
milestone: cpp-c2
tags: [svl, cpp23, ir, kernel, taskflow, eval-harness, oracle, benchmark]
status: completed
---

# C++23 Migration Milestone C2: `svl_ir`, `svl_frontend`, `svl_sim` Event Kernel & `apps/svl` CLI

## Context & Goal
Milestone `C2` completes the end-to-end pure-C++23 RTL simulation pipeline with strict acyclic library boundaries (`svl_base` ← `svl_ir` ← `svl_sim`; `svl_lang` + `svl_ir` ← `svl_frontend`; `svl_frontend` + `svl_sim` ← `apps/svl`) and zero third-party compiler or Rust dependencies.

Delivered components:
- `libs/svl_ir`: Immutable `SimDesign` IR (dense `SignalId`, `ArrayId`, `NetId`, `DriverId`, `ScopeId`, `ProcessId`, `SimSubprogram`, `SimProcess`) and `PartitionPlan` (`partition.hpp/.cpp`). Zero dependency on `svl_lang`.
- `libs/svl_frontend`: Lowers `svl_lang::ElaboratedDesign` → `svl_ir::SimDesign`, including transitive `inout` port aliasing (full nets, slices, concatenations, `.*`, `tri0`/`tri1` pull propagation per IEEE 1800-2023 §23.3.3.2), packed struct field slices & `'{...}` assignment patterns, gate primitives & gate instance arrays (`bufif1`/`bufif0`/`notif1`/`notif0`), functions/tasks (`static` locals, `output`/`inout`/`ref` args, hierarchical calls), and transitive read-signal sensitivity extraction.
- `libs/svl_sim`: IEEE 1800-2023 §4.4 stratified event-driven kernel (`Active` → `Inactive` (`#0`) → `NBA` → `Postponed` (`$strobe` + VCD + `PhaseHook`)), procedural continuation stack supporting suspension inside tasks/loops, IEEE 1800 Table 28-6 tri-state gate truth tables, Taskflow `BackendKind::kCpuParallel` wave execution with macOS `QOS_CLASS_USER_INITIATED` P-core hint & `alignas(128) SimWriteLog` deterministic merge, `$display`/`$write`/`$strobe`, `$readmemh`/`$readmemb`, and IEEE 1364 VCD writer (`vcd.hpp/.cpp`).
- `apps/svl`: Unified `svl` CLI (`--top`, `-I`/`+incdir+`, `-D`/`+define+`, `-G`, `--backend scalar|parallel`, `--threads`, `--max-time`, `--strict-time-limit`, `--vcd`, `--json` `svl.run/1`, `-gui`/`--gui`, exit codes `0..5`).
- Companion walkthrough: `docs/internals/02-ir-and-event-kernel.md`.

## Key Differential-Oracle & Determinism Catches
1. **Empty `always @(*) begin end` suspension:** An `@(*)` block with an empty sensitivity list has no wakeable signals and must suspend permanently rather than re-entering `kAlwaysLoop`.
2. **Bit-slice continuous assigns under `--backend parallel`:** `t4_gpio_pad_ring` binds module outputs to single-bit slices (`in_v[0..3]`). Recording optional `(slice_lsb, slice_width)` inside `SimWriteLog::DirectWrite` restored 19/19 scalar == parallel bit-exact determinism.
3. **IEEE 1800-2023 §21.4 `$readmemh` default range on descending arrays:** For `logic [7:0] mem_desc [7:0]` with no explicit `start`/`finish`, default sweep runs `min(left, right) .. max(left, right)` incrementing `+1` (only explicit `start > finish` steps `-1`).

## Verification & Benchmark vs. Archived Rust `v0.4`
1. Full 6-stage `./scripts/gate.sh`: **ALL CHECKS PASSED** (`clang-format`, `dev` 16/16, `clang-tidy -warnings-as-errors=*`, DAG purity, `asan-ubsan` 16/16, `tsan` 16/16, `release` 16/16).
2. `python3 scripts/eval_harness.py` against `insim` reference oracle (19/19 cases):

| Build | Passed | Scalar == Parallel | `insim` Oracle Match | `total_wall_us` | `deltas_per_sec` |
| --- | ---: | ---: | ---: | ---: | ---: |
| **Pure C++23 `release` (`-O3 -march=native`)** | **19/19** | **19/19** | **19/19** | **1,371 µs** | **286,652** |
| Pure C++23 `asan-ubsan` | 19/19 | 19/19 | 19/19 | 29,434 µs | 13,352 |
| Pure C++23 `tsan` | 19/19 | 19/19 | 19/19 | 63,768 µs | 6,163 |
| Archived Rust `v0.4` release (`~/.local/bin/svl`) | 19/19 | 19/19 | 19/19 | 2,732 µs | 94,802 |

Pure C++23 is **2.0× faster end-to-end** (`1,371 µs` vs. `2,732 µs`) and **3.0× higher deltas/sec** than the archived Rust `v0.4` release, with zero leaks/UB under ASan+UBSan and zero data races under TSan across all 19 parallel Taskflow cases.

## Next
Proceed to Milestone `C3`: Simulation-Only SV/HVL Runtime (`interface`/`modport`/`virtual interface`/`clocking`, `fork..join*`/`wait fork`/`disable fork`, named `event`/`semaphore`/`mailbox`, queues/dynamic/associative arrays/`string`, and core non-`rand` OOP `class` runtime with `HvlHeap` + `KernelSnapshot`).
