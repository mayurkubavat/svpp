# 02 — Simulation IR (`svl_ir`), Lowering (`svl_frontend`), and Event Kernel (`svl_sim`)

## Acyclic Module Boundary

```
  svl_base ◄── svl_lang ◄── svl_frontend ──► svl_ir ◄── svl_sim ◄── apps/svl
     ▲                                          ▲
     └──────────────────────────────────────────┘
```

- `libs/svl_ir` has **zero dependency on `libs/svl_lang`**: once lowering finishes, the entire AST can be freed and simulation runs strictly over immutable dense-indexed `SimDesign` tables (`SignalId`, `ArrayId`, `NetId`, `ScopeId`, `ProcessId`).
- `libs/svl_sim` depends ONLY on `svl_ir` (+ header-only `Taskflow`).

## Multi-Driver `inout` Aliasing Without Delta Lag

When a child module declares an `inout` port connected to a parent net, bit slice (`full_bus[3:0]`), or concatenation (`{nib_a, nib_b}`), `svl_frontend` resolves the binding transitively through arbitrary hierarchy depths (`top -> mid_io -> leaf_io`) into a list of physical `InoutSlice{phys_sig, phys_lsb, child_lsb, width}` pieces:

- Pull kinds (`tri0` / `tri1`) merge onto every physical backing `SimNet` per IEEE 1800-2023 §23.3.3.2.
- Every child continuous `assign` or tri-state gate (`bufif1`/`bufif0`/`notif1`/`notif0`) allocates a `NetDriverSlot` directly on the physical `SimNet` slice.
- Every child read lowers directly to a `SignalReadExpr` / `SliceIrExpr` / `ConcatIrExpr` of the physical net(s).

## Deterministic Parallel Wave Execution

During every `Active` delta, pure combinational processes (`kContinuousAssign` and `kGatePrimitive`) are separated from procedural processes (`kInitial`, `kAlways`, `kAlwaysFf`, `kAlwaysComb`). Under `--backend parallel`:
1. Taskflow workers run with macOS `QOS_CLASS_USER_INITIATED` (P-core hint) reading the frozen pre-wave `StateBuffer`.
2. Each worker appends evaluated outputs into its own `alignas(128) SimWriteLog` tagged with `ProcessId` (zero false sharing, zero locks).
3. After the Taskflow wave barrier, the coordinator merges all write logs in strict ascending `ProcessId` order, guaranteeing 100% bit-exact determinism with `--backend scalar`.
