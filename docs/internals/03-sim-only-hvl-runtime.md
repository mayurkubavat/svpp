# 03 — Simulation-Only SV/HVL Runtime (`HvlHeap`, Dynamic Processes & OOP)

> **Source files:**
> - [`libs/svl_sim/include/svl/sim/hvl_heap.hpp`](../../libs/svl_sim/include/svl/sim/hvl_heap.hpp) & [`libs/svl_sim/src/hvl_heap.cpp`](../../libs/svl_sim/src/hvl_heap.cpp)
> - [`libs/svl_ir/include/svl/ir/design.hpp`](../../libs/svl_ir/include/svl/ir/design.hpp)
> - [`libs/svl_frontend/src/lower.cpp`](../../libs/svl_frontend/src/lower.cpp)
> - [`libs/svl_sim/src/kernel.cpp`](../../libs/svl_sim/src/kernel.cpp)

---

## 1. Design Philosophy: Simulation-Only HVL Track

`svl` targets **standards-only IEEE 1800-2023 hardware simulation and testbenches** while explicitly rejecting constrained-randomization and functional-coverage constructs (`rand`, `randc`, `constraint`, `covergroup`, `coverpoint`, `cross`) at parse time with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).

Every other IEEE 1800-2023 testbench building block needed for directed, BFM, scoreboard, and co-sim verification runs natively on the C++23 kernel:

1. **Dynamic concurrency (§9.3.2, §9.6):** `fork..join`, `fork..join_any`, `fork..join_none`, `wait fork`, `disable fork`.
2. **IPC & synchronization (§15):** named `event` (`->`, `->>`, `@(ev)`, `ev.triggered`), `semaphore` (`new`, `get`, `try_get`, `put`), bounded/unbounded `mailbox` (`new`, `put`, `try_put`, `get`, `try_get`, `peek`, `try_peek`, `num`).
3. **Dynamic collections & strings (§6.16, §7.5–7.10):** queues `T[$]`, dynamic arrays `T[]`, associative arrays `T[int]` / `T[string]`, `string` methods (`len`, `toupper`, `tolower`, `substr`, `atoi`) and `$sformatf`.
4. **Interfaces & clocking blocks (§14, §25):** `interface`, `modport`, `virtual interface` handles, `clocking` blocks with exact `#1step` Preponed sampling and `##N` cycle delays.
5. **Non-`rand` OOP classes (§8):** `class`, `extends`, `new()`, `this`, `null`, flat inherited field tables, and `virtual` method vtable dispatch.

---

## 2. Value-Semantic `HvlHeap` & `KernelSnapshot` Rollback

Unlike pointer-graph simulators where speculative rollback requires custom tracing collectors, `svl` stores **every** dynamic HVL entity inside flat `std::vector` arenas in `HvlHeap` indexed by 1-based handles (`0 == null`):

```
KernelSnapshot (plain C++23 value copy!)
├── time              : uint64_t
├── state             : StateBuffer   (all RTL packed vectors + unpacked arrays + force masks)
├── string_signals    : vector<string>
├── net_drivers       : vector<vector<Logic4>>
└── hvl_heap          : HvlHeap
      ├── events_     : vector<EventSlot>      (1-based handle -> last_triggered_time + waiters)
      ├── semaphores_ : vector<SemaphoreSlot>  (1-based handle -> keys + FIFO waiter deque)
      ├── mailboxes_  : vector<MailboxSlot>    (1-based handle -> bound + queue + put/get waiters)
      ├── queues_     : vector<QueueSlot>      (1-based handle -> deque<HvlValue>)
      ├── dyn_arrays_ : vector<DynArraySlot>   (1-based handle -> vector<HvlValue>)
      ├── assoc_arrays_: vector<AssocArraySlot>(1-based handle -> map<int64_t|string, HvlValue>)
      └── objects_    : vector<ClassObjectSlot>(1-based ObjectId -> ClassId + vector<HvlValue>)
```

Cloning a `KernelSnapshot` (for `what_if` speculative debugging in `svl_query` / `svl_mcp`) copies both the RTL `StateBuffer` and the full OOP/HVL `HvlHeap` in one deterministic, ASan/TSan-clean value copy with zero dangling pointers.

---

## 3. Dynamic Processes (`fork` / `wait fork` / `disable fork`)

Each procedural thread lives in `Kernel::Impl::procs` (indexed by `ProcessId`):
- Static processes occupy `[0 .. design.processes.size() - 1]`.
- `fork` allocates a unique `fork_group_id` and appends child `ProcRuntime` entries to `procs`, recording `parent_proc = pid` and copying the parent's `locals` and `current_this`.
- To avoid vector reallocation invalidation during `RunProceduralProcess`, the loop re-indexes `procs[pid.Index()]` on every iteration rather than caching a `ProcRuntime&` across `ForkIrStmt`.
- `fork..join` and `fork..join_any` suspend the parent with `waiting_fork = true`. When any child empties its `frames` stack, `NotifyForkChildFinished` wakes the parent once the `join` (all in group) or `join_any` (first in group) condition is met.
- `disable fork` calls `DisableDescendants(pid)` recursively, marking descendant threads `finished = true` and purging their `ProcessId` from every `HvlHeap` event/semaphore/mailbox wait queue via `HvlHeap::CancelWaiter`.

### Indexed process handles

IEEE 1800-2023 §9.7 defines the process methods used here. For a declaration such as `process pending[int]`, the receiver of `pending[key()].kill()` is the selected process. The numeric handle alone cannot identify its type because different runtime tables can reuse an integer ID.

The frontend records the declared element kind on signal and field metadata. It carries the kind through `HvlIndexReadIrExpr::elem_kind` for collection reads. For fixed module arrays of processes, `SimArray` stores the element kind and a null initial value for each 64-bit slot. An `ArrayReadExpr` selects a process once the number of supplied indices matches the number of declared dimensions.

Package variables and static class members resolve through a `SignalId`. For a one-dimensional fixed array of processes, `SimSignal` retains the element count, lower bound and direction in `fixed_array_size`, `fixed_array_lo` and `fixed_array_descending`. The kernel allocates that many null handles in the same array store used by automatic variables. The regression checks an ascending package declaration and a descending class declaration, leaves two slots null, kills distinct processes and awaits a surviving sibling.

`Kernel::Impl::InferReceiverHvlKind` reads this metadata without evaluating the index. The expression evaluator reads the key once, even if calling the key function changes state. The process regression increments a counter in that function, checks `process::KILLED` on the intended child, and verifies that a sibling still runs.

The [UVM differential regression](../../tests/sim/svpp_uvm_diff_test.cpp) exercises the same path through an objection. The first drop at time 10 starts a ten-unit drain. Raising the objection at 15 must cancel that process. The drop at 17 starts a new drain. The test requires both check and report at 27, normal completion, and zero UVM errors and fatals under each bundled UVM library. A transcript ending at 20 identifies the earlier drain waking after cancellation.

---

## 4. Preponed `#1step` Clocking Sampling

At the start of every new simulation timestamp in `Kernel::Run()` (before executing the Active region delta loop), the kernel snapshots:

```cpp
impl_->preponed_state = state_;
```

Clocking block input reads (`bus.cb.data`, `vif.cb.data`, lowered with `ObjFieldReadIrExpr::preponed_sample = true`) read from `preponed_state`, guaranteeing exact IEEE 1800-2023 §4.4.2.1 / §14.4 `#1step` pre-edge sampling even when blocking assignments mutate `bus.data` in the Active region at the same clock edge.
