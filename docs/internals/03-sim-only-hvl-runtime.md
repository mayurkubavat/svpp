# 03 — HVL, UVM 1.2/2020, X-Prop, Coverage, CRV & UPF Runtime

> **Source files:**
> - [`libs/svpp_sim/include/svpp/sim/hvl_heap.hpp`](../../libs/svpp_sim/include/svpp/sim/hvl_heap.hpp) & [`hvl_heap.cpp`](../../libs/svpp_sim/src/hvl_heap.cpp) & [`uvm_runtime.hpp`](../../libs/svpp_sim/include/svpp/sim/uvm_runtime.hpp)
> - [`libs/svpp_sim/src/kernel_xprop.cpp`](../../libs/svpp_sim/src/kernel_xprop.cpp) & [`kernel_xprop_ext.cpp`](../../libs/svpp_sim/src/kernel_xprop_ext.cpp)
> - [`libs/svpp_sim/include/svpp/sim/code_coverage.hpp`](../../libs/svpp_sim/include/svpp/sim/code_coverage.hpp) & [`ucis_db.hpp`](../../libs/svpp_sim/include/svpp/sim/ucis_db.hpp)
> - [`libs/svpp_sim/include/svpp/sim/crv_port.hpp`](../../libs/svpp_sim/include/svpp/sim/crv_port.hpp), [`cov_port.hpp`](../../libs/svpp_sim/include/svpp/sim/cov_port.hpp), [`lp_port.hpp`](../../libs/svpp_sim/include/svpp/sim/lp_port.hpp)
> - Optional leaf adapters: [`libs/svpp_crave/include/svpp/crave/crave_solver.hpp`](../../libs/svpp_crave/include/svpp/crave/crave_solver.hpp), [`libs/svpp_fc4sc/include/svpp/fc4sc/fc4sc_collector.hpp`](../../libs/svpp_fc4sc/include/svpp/fc4sc/fc4sc_collector.hpp), [`libs/svpp_lp/include/svpp/lp/lp_engine.hpp`](../../libs/svpp_lp/include/svpp/lp/lp_engine.hpp)

---

## 1. Value-Semantic `HvlHeap` & `KernelSnapshot` Rollback

Every dynamic IEEE 1800-2023 testbench entity lives inside flat `std::vector` arenas in `HvlHeap`, indexed by 1-based handles (`0 == null`):

```text
KernelSnapshot (plain C++23 value copy)
├── time              : uint64_t
├── state             : StateBuffer   (packed vectors + unpacked arrays + force masks)
├── string_signals    : vector<string>
├── net_drivers       : vector<vector<Logic4>>
└── hvl_heap          : HvlHeap
      ├── events_     : vector<EventSlot>       (1-based handle -> last_triggered_time + waiters)
      ├── semaphores_ : vector<SemaphoreSlot>   (1-based handle -> keys + FIFO waiter deque)
      ├── mailboxes_  : vector<MailboxSlot>     (1-based handle -> bound + queue + waiters)
      ├── queues_     : vector<QueueSlot>       (1-based handle -> deque<HvlValue>)
      ├── dyn_arrays_ : vector<DynArraySlot>    (1-based handle -> vector<HvlValue>)
      ├── assoc_arrays_: vector<AssocArraySlot> (1-based handle -> map<int64_t|string, HvlValue>)
      └── objects_    : vector<ClassObjectSlot> (1-based ObjectId -> ClassId + vector<HvlValue>)
```

Cloning a `KernelSnapshot` (for speculative `RunWhatIf` probes in `svpp_query` / `svpp_mcp` or workbench rewind) copies both `StateBuffer` and the full OOP/HVL heap in one deterministic, ASan/TSan-clean copy with zero dangling pointers.

---

## 2. UVM 1.2 & UVM 2020 Runtime (`share/uvm`, `share/uvm2020`)

`sv++` bundles unmodified Accellera UVM 1.2 (`share/uvm`) and IEEE 1800.2 UVM 2020 (`share/uvm2020`), selected via `-uvm` / `-uvm2020` and backed by [`uvm_runtime.cpp`](../../libs/svpp_sim/src/uvm_runtime.cpp) and VPI/HDL backdoor helpers ([`vpi_uvm_hdl.cpp`](../../libs/svpp_vpi/src/vpi_uvm_hdl.cpp)):

- Full OOP inheritance, parameterized classes, virtual methods, factory overrides, `uvm_config_db`, TLM ports/exports/`uvm_tlm_analysis_fifo`, phases, objections with `drain_time`, sequences/sequencers, and RAL (`uvm_reg_block` / `uvm_reg_map` / `uvm_reg_adapter`).
- Structured `svpp.uvm/1` inspection captures component topology, objection timelines, and RAL register mirrors for `svUVM` and CLI reporting.

### Dynamic Processes & Indexed Process Handles (`IEEE 1800-2023 §9.7`)

Each procedural thread lives in `Kernel::Impl::procs` indexed by `ProcessId`. `fork..join`, `fork..join_any`, `fork..join_none`, `wait fork`, and `disable fork` track child groups cleanly without invalidating iterators across reallocations.

For indexed collections of process handles (such as `process pending[int]`), the frontend preserves declared element kinds on `HvlIndexReadIrExpr::elem_kind`, `SimArray`, and one-dimensional fixed arrays on `SimSignal`. `Kernel::Impl::InferReceiverHvlKind` resolves the receiver kind without double-evaluating the index expression. The [UVM differential regression](../../tests/sim/svpp_uvm_diff_test.cpp) verifies objection `drain_time` cancellation and re-arming across both bundled UVM 1.2 and UVM 2020 libraries.

---

## 3. X-Propagation (`tmerge` / `xmerge`), Code Coverage & UCIS

- **X-Propagation ([`kernel_xprop.cpp`](../../libs/svpp_sim/src/kernel_xprop.cpp)):** Supports `--xprop off|tmerge|xmerge` with per-scope/per-module include/exclude globs, ambiguous clock/reset edge merging, and 4-state-to-2-state truncation counters.
- **Code Coverage & UCIS ([`code_coverage.cpp`](../../libs/svpp_sim/src/code_coverage.cpp), [`code_coverage_mcdc.cpp`](../../libs/svpp_sim/src/code_coverage_mcdc.cpp), [`ucis_db.cpp`](../../libs/svpp_sim/src/ucis_db.cpp)):** Tracks line, branch, condition/MC/DC, toggle, and FSM state/transition coverage, merges runs (`sv++ cov-merge`), applies waivers/exclusions ([`ucis_exclusions.cpp`](../../libs/svpp_sim/src/ucis_exclusions.cpp)), ranks tests ([`ucis_merge_rank.cpp`](../../libs/svpp_sim/src/ucis_merge_rank.cpp)), and exports UCIS XML.

---

## 4. Optional Leaf Adapters: CRV (`svpp_crave`), Functional Coverage (`svpp_fc4sc`) & UPF 3.1 (`svpp_lp`)

`svpp_sim` defines zero-exception abstract ports (`ConstraintSolver`, `CoverageCollector`, `PowerIntentEngine`) implemented by three optional `-fexceptions -frtti` leaf libraries:

- **`svpp_crave`:** IEEE 1800 §18 `randomize()`, `rand`/`randc`, `dist`, `solve..before`, soft constraints, dynamic array constraints, and UNSAT core diagnostics (`unsat_diagnostics` MCP tool).
- **`svpp_fc4sc`:** IEEE 1800 §19 `covergroup`/`coverpoint`/`cross`, transition bins, `iff` guards, `illegal_bins` evidence alerts, and UCIS XML export.
- **`svpp_lp`:** IEEE 1801 UPF 3.1 power domains, supply nets/sets, PST states, isolation/retention/level-shifter rules, power-down corruption (`--lp-corrupt`, `--lp-seed`), `import UPF::*;` DPI-C, UPF lint (`--lp-lint`), and power-domain attribution in `find_x_origin`.

In `--sim-only` builds, these adapters are omitted and restricted constructs return `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).

---

## 5. Preponed `#1step` Sampling

At the start of every new simulation timestamp in `Kernel::Run()` (before the `Active` region delta loop), the kernel captures `impl_->preponed_state = state_`. Clocking input reads and concurrent SVA sampled values read from `preponed_state`, matching IEEE 1800-2023 §4.4.2.1 / §14.4 even when blocking assignments mutate signals in the `Active` region at the same clock edge.

## Next Layer

Continue to [04 — Evidence Engine (`svpp_wavedb`), Query, 34-Tool MCP & Local AI](04-wavedb-mcp-and-local-ai.md).
