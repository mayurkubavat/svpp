---
date: 2026-11-27
milestone: cpp23-c3
tags: [svl, cpp23, hvl, simulation-only, fork-join, clocking, oop]
status: completed
---

# C++23 Migration Milestone C3 — Simulation-Only SV/HVL Runtime

Part of the zero-Rust C++23 rewrite on branch `cpp-rewrite` (builds on [[2026-11-27-cpp23-c2-ir-kernel-and-cli]] and parallels [[2026-11-27-v04-sim-only-hvl]]).

## Summary

Implemented the complete IEEE 1800-2023 **Simulation-Only SV/HVL Runtime** in pure C++23 (`-fno-exceptions -fno-rtti`) across `libs/svl_ir`, `libs/svl_frontend`, and `libs/svl_sim`:

1. **Value-Semantic `HvlHeap` (`libs/svl_sim/include/svl/sim/hvl_heap.hpp`):**
   - Dense 1-based arenas (`0 == null`) for named `event`, `semaphore`, bounded/unbounded `mailbox`, queues `[$]`, dynamic arrays `[]`, associative arrays `[int]`/`[string]`, and non-`rand` OOP `class` objects (`ObjectId`).
   - Trivially copyable for `Kernel::CaptureSnapshot()` / `Kernel::RestoreSnapshot()` speculative rollback (`what_if`) with zero raw pointers.
2. **Dynamic Concurrency (IEEE 1800-2023 §9.3.2, §9.6):**
   - `fork..join`, `fork..join_any`, `fork..join_none`, `wait fork`, and recursive `disable fork` (canceling pending event/semaphore/mailbox waiters via `HvlHeap::CancelWaiter`).
3. **IPC, Collections, Strings & Interfaces/Clocking (§6.16, §7.5–7.10, §14, §15, §25):**
   - `->` / `->>` (NBA-scheduled event trigger), `@(ev)`, `ev.triggered`, `semaphore`, `mailbox`, queues (`$`), dynamic/associative arrays, `string` methods + `$sformatf`.
   - `interface`, `virtual interface` handles, `clocking` blocks with exact `#1step` Preponed sampling (`preponed_state` snapshot at entry of every time step) and `##N` cycle delays.
4. **Non-`rand` OOP Classes (§8) & Simulation-Only Track Enforcement:**
   - `class`, `extends`, `new()`, `this`, `null`, flattened field layouts, `virtual` vtable dispatch; `rand`/`randc`/`constraint`/`covergroup`/`coverpoint`/`cross` continue to fail deterministically with `ErrorCode::kUnsupportedConstruct`.

## Key Engineering Catch

- **Clocking block registration order:** Registering `clocking` blocks inside per-scope `LowerScopeBehavior` caused parent scopes (`top`) to lower `bus.cb.data` / `vif.cb.data` *before* child interface instances (`top.bus`) registered their `SimClockingBlock`. Splitting registration into `RegisterAllClockingBlocks()` right after Pass 1 (`AllocateScopeTree`) fixed both static (`bus.cb.data`) and virtual-interface (`vif.cb.data`) Preponed sampling cleanly.

## Verification

- `./scripts/gate.sh` — all 6 stages passed (`clang-format`, `dev` 22/22, `clang-tidy`, DAG purity, `asan-ubsan` 22/22, `tsan` 22/22, `release` 22/22).
- `python3 scripts/eval_harness.py --svl "$(pwd)/out/build/release/apps/svl/svl"` — 19/19 `insim` parity and scalar==parallel determinism preserved.
- Internals walkthrough: [`docs/internals/03-sim-only-hvl-runtime.md`](../docs/internals/03-sim-only-hvl-runtime.md).
