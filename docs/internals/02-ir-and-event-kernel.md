# 02 — Simulation IR (`svpp_ir`) & Event Kernel (`svpp_sim`)

> **Source files:**
> - [`libs/svpp_ir/include/svpp/ir/design.hpp`](../../libs/svpp_ir/include/svpp/ir/design.hpp), [`partition.hpp`](../../libs/svpp_ir/include/svpp/ir/partition.hpp), [`gate_switch.hpp`](../../libs/svpp_ir/include/svpp/ir/gate_switch.hpp), [`gls_timing.hpp`](../../libs/svpp_ir/include/svpp/ir/gls_timing.hpp)
> - [`libs/svpp_sim/include/svpp/sim/kernel.hpp`](../../libs/svpp_sim/include/svpp/sim/kernel.hpp), [`parallel_wave_pool.hpp`](../../libs/svpp_sim/include/svpp/sim/parallel_wave_pool.hpp), [`ir_cache_codegen.hpp`](../../libs/svpp_sim/include/svpp/sim/ir_cache_codegen.hpp)
> - [`libs/svpp_sim/include/svpp/sim/gls_timing.hpp`](../../libs/svpp_sim/include/svpp/sim/gls_timing.hpp), [`checkpoint.hpp`](../../libs/svpp_sim/include/svpp/sim/checkpoint.hpp), [`vcd.hpp`](../../libs/svpp_sim/include/svpp/sim/vcd.hpp)

---

## 1. Acyclic Module Boundary

```text
  sv::sema ──▶ svpp_frontend ──▶ svpp_ir ◄── svpp_sim ◄── apps/svpp
                    │               ▲           ▲
                    └─── svpp_base ─┴───────────┘
```

- `libs/svpp_ir` has **zero dependency on `svlang/c++` (`sv::syntax` / `sv::sema`) or `svpp_frontend`**: once lowering finishes, simulation runs strictly over immutable dense-indexed `SimDesign` tables (`SignalId`, `ArrayId`, `NetId`, `ScopeId`, `ProcessId`, `StmtId`).
- `libs/svpp_sim` depends only on `svpp_base`, `svpp_ir`, and header-only Taskflow, keeping CRV, functional coverage, and UPF behind abstract ports (`crv_port.hpp`, `cov_port.hpp`, `lp_port.hpp`).

---

## 2. Multi-Driver `inout` Aliasing Without Delta Lag

When a child module declares an `inout` port connected to a parent net, bit slice (`full_bus[3:0]`), or concatenation (`{nib_a, nib_b}`), `svpp_frontend` resolves the binding transitively through arbitrary hierarchy depths (`top -> mid_io -> leaf_io`) into physical `InoutSlice{phys_sig, phys_lsb, child_lsb, width}` pieces:

- Pull kinds (`tri0` / `tri1`) merge onto every physical backing `SimNet` per IEEE 1800-2023 §23.3.3.2.
- Every child continuous `assign`, tri-state gate (`bufif1`/`bufif0`/`notif1`/`notif0`), or switch primitive allocates a `NetDriverSlot` directly on the physical `SimNet` slice.
- Every child read lowers directly to a `SignalReadExpr` / `SliceIrExpr` / `ConcatIrExpr` of the physical net(s), avoiding synthetic copy deltas.

---

## 3. Stratified Event Loop & Deterministic Parallel Wave Execution

`Kernel` (`libs/svpp_sim/src/kernel_scheduler.cpp`, [`kernel_regions.cpp`](../../libs/svpp_sim/src/kernel_regions.cpp)) executes IEEE 1800-2023 §4.4 simulation regions in strict order per timestamp: `Preponed` (`#1step` snapshot) → `Active` → `Inactive` (`#0`) → `NBA` (`<=`) → `Observed` (concurrent SVA) → `Reactive` / `Re-Inactive` / `Re-NBA` → `Postponed` (`$strobe`, trace & co-sim hooks).

During every `Active` delta, combinational processes (`kContinuousAssign` and `kGatePrimitive`) are partitioned via connected-component analysis (`libs/svpp_ir/src/partition.cpp`). Under `--backend parallel` ([`kernel_parallel.cpp`](../../libs/svpp_sim/src/kernel_parallel.cpp)):
1. Taskflow workers execute with macOS `QOS_CLASS_USER_INITIATED` P-core hints while reading the frozen pre-wave `StateBuffer`.
2. Each worker stages writes into its own `alignas(128) PartitionWriteLog` tagged with `ProcessId` (zero false sharing, zero locks).
3. After the wave barrier, the coordinator commits all staged write logs in ascending `ProcessId` order, guaranteeing bit-exact parity with `--backend scalar`.

---

## 4. Compiled Tier (`ir_cache_codegen.hpp`), GLS/SDF Timing & Checkpoints

- **Compiled Execution Tier & IR Serialization:** [`ir_cache_serialize.cpp`](../../libs/svpp_sim/src/ir_cache_serialize.cpp) persists lowered `SimDesign` snapshots to disk for `sv++ elaborate` / `sv++ simulate`, while [`ir_native_codegen.cpp`](../../libs/svpp_sim/src/ir_native_codegen.cpp) emits C++ native fast-path kernels for hot combinational and clocked partitions.
- **GLS / SDF Timing & Timing Checks:** [`kernel_gls_timing.cpp`](../../libs/svpp_sim/src/kernel_gls_timing.cpp), [`kernel_gls_sdf_annotate.cpp`](../../libs/svpp_sim/src/kernel_gls_sdf_annotate.cpp), and [`kernel_gls_tchk.cpp`](../../libs/svpp_sim/src/kernel_gls_tchk.cpp) handle inertial/transport pulse filtering, IOPATH/INTERCONNECT SDF back-annotation, `$setup`/`$hold`/`$recovery`/`$removal`/`$width` checks, notifier toggling, and waiver tables.
- **Simulation Checkpoints & Save/Restore:** [`checkpoint.cpp`](../../libs/svpp_sim/src/checkpoint.cpp) and [`checkpoint_hvl.cpp`](../../libs/svpp_sim/src/checkpoint_hvl.cpp) serialize full kernel state (`StateBuffer`, scheduled time wheel, `HvlHeap`, and VPI/LP hooks) to disk for deterministic restart and rewind debugging.

## Next Layer

Continue to [03 — HVL, UVM 1.2/2020, X-Prop, Coverage, CRV & UPF Runtime](03-sim-only-hvl-runtime.md).
