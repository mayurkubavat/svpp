---
date: 2026-11-27
milestone: v0.2.0
tags: [svrun, devlog, ieee1800, tristate, subroutines, structs, arrays, fst]
status: completed
---

# 2026-11-27 — Phase 2B (`v0.2.0`) Language Completeness & Optional FST Sink

Back to [[README]]. Related: [[2026-11-26-v0.1-and-phase2a-foundation]].

## M1 — Value Model, Planar Array Storage, Core IR & Partitioning

### Key Decisions & IEEE 1800-2023 Learnings

1. **Word-Parallel Tri-State Resolution (`src/value.rs`, IEEE 1800-2023 §6.5 / §28.14 / Table 6-1):**
   - Added `NetKind::{Wire, Tri, Tri0, Tri1}` with `NetKind::undriven_bit()` (`Z` for `wire`/`tri`, `Zero` for `tri0`, `One` for `tri1`).
   - Implemented branch-free 32-bit word-parallel `Logic4::resolve_tri(width, drivers, net_kind)` using three bit-planes (`seen_0`, `seen_1`, `seen_x`) derived directly from `(val, xz)` words (`0 = !v & !x`, `1 = v & !x`, `X = !v & x`, `Z = v & x`).
   - **Width-Masking Subtlety:** Because `Logic4::mask_top()` clears unused high bits above `d.width()` to `(0, 0)` (which encodes `Bit4::Zero` in raw words), resolving a narrower driver (`d.width < width`) without masking its top word to `top_word_mask(d.width)` would spuriously drive `0` onto upper net bits. Masking each driver's final word and treating words `>= d.val.len()` as `Z` ensures narrow slice/port drivers never corrupt upper net bits, while trailing `out.mask_top()` keeps unused bits above `width` clean.

2. **Flat Planar Unpacked Array Arenas & 128B Staging (`src/value.rs`, IEEE 1800-2023 §6.8 / §7.4):**
   - Preserved `StateBuffer::from_inits(specs: &[(u32, bool, bool, Logic4)])` and added `StateBuffer::from_inits_and_arrays(specs, arrays)` backed by contiguous `array_val_words` / `array_xz_words` and `ArrayLayout` descriptors (preserving Apple Silicon M5 Max `MTLStorageModeShared` and `svrun-sc` C++17 zero-copy seams).
   - Per **IEEE 1800-2023 §6.8 / §7.4**, 4-state unpacked arrays initialize to `'x` (with unused high word bits masked to `0`) and 2-state arrays initialize to `'0`; out-of-bounds element writes (`write_array_elem`) are silently ignored and return `false` (§7.4.6).
   - Extended `#[repr(align(128))] PartitionWriteLog` with `StagedArrayWrite { array, elem_idx, process, seq, value }` and `array_writes: Vec<StagedArrayWrite>`.

3. **Core IR Extensions & Transitive Subroutine I/O (`src/ir.rs`, IEEE 1800-2023 §7.2, §13, §21.4, §28.6):**
   - Kept `src/ir.rs` strictly dependent only on `crate::value` and `std::*`.
   - Added `SignalDecl::net_kind: Option<NetKind>`, `ArrayId`/`ArrayDecl` (with row-major bounds-checked `flat_index`), `SubroutineId`/`ParamDir`/`SubroutineParam`/`SubroutineDecl`/`CallArg`, `SimExpr::{TriBuf, Call, ArrayRead}`, `LhsTarget::{LocalSlice, ArrayElem}`, `Stmt::{Call, Return, ReadMem}`, and `ProcessDecl::{array_reads, array_writes}`.
   - Fixed `LhsTarget::collect_reads` so dynamic index expressions on `LhsTarget::ArrayElem` (e.g., `mem[addr] <= data`) are tracked as process reads, and added cycle-safe (`BTreeSet<SubroutineId>`) `SimDesign::collect_io_transitive` and `SimDesign::stmt_has_behavioral_effects` so pure combinational `function` calls inside `always_comb` / `assign` stay in `ExecDomain::Dataflow` while inheriting all module signals/arrays read or written inside the callee.

4. **Multi-Driver Net & Array Partitioning via DSU (`src/partition.rs`):**
   - Extended `Partition` with `array_reads` / `array_writes` and added `ArrayId` writer -> reader DAG edges in `PartitionPlan::build`.
   - Replaced single-match `find_map` write coalescing with Union-Find (DSU) over both shared `SignalId` writes and shared `ArrayId` writes per level. This fixes a latent multi-write bridging bug (where `p0->{s0}`, `p1->{s1}`, `p2->{s0, s1}` previously left `s1` split across two partitions) and guarantees multiple `Dataflow` drivers targeting the same tri-state net or array execute deterministically in canonical `ProcessId` order (`CpuScalar` == `CpuParallel`).

---

## M2 — Optional FST Sink, CLI & Gate

### Key Decisions & Learnings

1. **FST Streaming Architecture (`src/trace.rs`, `FstSink<W: Write + Seek>`):**
   - `fst-writer = "0.3.2"` enforces consuming state transitions (`FstHeaderWriter::finish(self) -> FstBodyWriter<W>` and `FstBodyWriter::finish(self) -> W`) and asserts `stream_position() == 0` on header creation. `FstSink` models this without `unsafe` via `FstState<W>` (`Header(W)` -> `Body(Box<FstBodyWriter<W>>)` -> `Finished(W)` + `Invalid`, boxing `FstBodyWriter<W>` to satisfy `clippy::large_enum_variant`).
   - `SignalDecl` maps `NetKind::{Wire, Tri, Tri0, Tri1}` to `FstVarType::{Wire, Tri, Tri0, Tri1}` (falling back to `Wire` for `is_net`, `Logic` for 4-state variables, and `Bit` for 2-state variables).
   - Values are encoded into a reusable exact-`width` MSB-first ASCII buffer (`b'0'|b'1'|b'x'|b'z'`) rather than `Logic4::to_vcd_bits()`, taking `fst-writer`'s zero-allocation `Cow::Borrowed` fast path across arbitrary bit widths (`1`..`256+` bits).

2. **`fst-writer 0.3.2` Quirks & Mitigations:**
   - **`FstBodyWriter::finish()` missing `flush()`:** `FstBodyWriter::finish` seeks back and writes 32 header bytes (`update_header`) without flushing; `FstSink::on_finish` and `Drop` explicitly call `flush()`, verified pre-drop by `fst_create_flushes_header_before_drop` and live MCP probes.
   - **Single-finalization `TimeLimit` semantics:** Consuming `finish(self)` finalizes the FST permanently on `on_finish` (including `TimeLimit` stops), documented on `FstSink`, `SimOptions::fst_path`, and `SimOptions::with_fst`.
   - **512-byte hierarchy name `debug_assert!`:** Guarded upfront in `validate_fst_name` (length `<= 512` and no interior NUL) returning `SimError::Runtime`.
   - **Post-`flush()` `todo!()` panic:** Periodic 64 MiB flushes occur *only* immediately before `time_change(t > last_time)` when `last_time > 0`.
   - **Zero-duration (`end_time == 0`) frame snapshot:** `on_finish(end_time)` emits `time_change(end_time)` whenever `end_time > last_time`, preserving `t=0` values for any `end_time > 0` run (runs ending at `end_time == 0` retain `'x'` in section 0 per `fst-writer 0.3.2`).

3. **MSRV `1.85` & Feature-Gated CLI/Session/MCP/Gate (`Cargo.toml`, `src/session.rs`, `src/main.rs`, `src/mcp.rs`, `scripts/gate.sh`):**
   - `fst-writer 0.3.2` (`rust-version = "1.85.0"`, `edition = "2024"`) and `fst-reader 0.17.1` (`edition = "2024"`) required bumping `Cargo.toml` `rust-version` from `"1.82"` to `"1.85"` alongside `version = "0.2.0"`.
   - Kept `SimOptions::fst_path`, CLI `--fst <PATH>`, and MCP `session_open.fst_path` unconditional while returning an early `SimError::InvalidOption` (`exit_code::USAGE = 2`) before elaboration/file creation when `--features fst` is disabled, with `scripts/gate.sh` Stages 2 and 5 extended for `--features fst`.

## M3 — Execution Engine Semantics (`backend.rs`, `scheduler.rs`, `debug.rs`)

### Key Decisions & IEEE 1800-2023 Learnings

1. **Tri-State Buffers & Glitch-Free Multi-Driver Net Resolution (`src/backend.rs`, `src/scheduler.rs`, IEEE 1800-2023 §6.5, §28.6, §28.14):**
   - Implemented `SimExpr::TriBuf` (`bufif0`, `bufif1`, `notif0`, `notif1`) per IEEE 1800-2023 Table 28-4 in 4-state logic: inactive enable drives `Bit4::Z`, unknown/Z enable drives `Bit4::X`, and active enable with `Bit4::Z` data drives `Bit4::X` (supporting scalar and matched-width vector enables).
   - Fixed net slice writes (`LhsTarget::SignalSlice` when `net_kind.is_some()`): in `Dataflow`, the first slice write within a process starts from `Logic4::all_z(width, signed)` and subsequent slices compose via `DataflowCtx::overlay`; in `Behavioral`/NBA (`apply_blocking_lhs_inner` and `apply_nba_update`), slice writes seed from `net_drivers[sig][driver_id]` (or `Logic4::all_z` if absent) so disjoint slice writes (`{bus[7:4], bus[3:0]}` or multi-`output` task writebacks) from the same `ProcessId` compose without clobbering earlier lanes or leaking `StateBuffer` bits from other drivers. Also coerced 2-state `SignalSlice` writes in `Dataflow` (`write_lhs_in_rt`) before `signal_overlay` / `StagedWrite` insertion.
   - Added per-net driver tables `Kernel::net_drivers: Vec<BTreeMap<u32, Logic4>>` keyed by `driver_id` (`ProcessId.0` or `DESIGN_INIT_DRIVER = u32::MAX` for constant net declarations like `wire w = 1'b1;`), settling `tri0`/`tri1`/constant nets in `Kernel::new` before time-0 `on_initial`, and keeping `force`/`release`/`deposit` orthogonal.
   - **Same-Level Contention Glitch Prevention:** `DataflowLevel` commits, NBA region commits, blocking `LhsTarget::Concat` assignments, and multi-output `finish_call_return` writebacks accumulate `dirty_nets: BTreeSet<SignalId>` across all drivers in the operation/pass and invoke `Logic4::resolve_tri` once per net in deterministic `SignalId` order, preventing phantom `z -> 1 -> x` or partial-`Concat` transitions while preserving bit-exact `CpuScalar` == `CpuParallel` parity.

2. **Subroutine Execution & Suspension (`function` & `task`, `src/backend.rs`, `src/scheduler.rs`, IEEE 1800-2023 §13):**
   - Unified `eval_expr` and `eval_expr_with_overlay` into `eval_expr_core` (with `eval_expr_with_design`, `eval_expr_with_effects` / `eval_expr_with_effects_in_sub`, `format_display_with_design`, and `format_display_with_effects` / `format_display_with_effects_in_sub`), fixing the latent eager `SimExpr::Cond` evaluation bug when `overlay` was non-empty so recursive functions short-circuit cleanly.
   - Implemented `SimExpr::Call` and `Stmt::Call` / `Stmt::Return` for combinational `function`s (in both `Dataflow` and `Behavioral` via `ExprSideEffects`) and `Frame::CallReturn` stacks on `ProcRuntime` for procedural `task`s supporting `#delay` and `@(event)` suspension, `automatic` vs `static` local lifetimes (once-only `static_locals_inited` tracking and suspend/resume frame sync), `output`/`inout`/`ref` caller-frame writebacks, and a stack-safe `MAX_CALL_DEPTH = 64` guard (`SimError::Runtime`).
   - **Static Caller Writeback Ordering:** In `eval_subroutine_call` (`EvalRuntime::caller_static_sub`) and `scheduler.rs` (`eval_stmt_expr`, `Stmt::Display`, `finish_call_return`), the `static` caller's frame is flushed to `static_store`/`static_subroutine_locals` *before* entering the callee, refreshed *before* applying `output`/`inout`/`ref` writebacks (retaining mutual-recursion side effects), and flushed *after* writebacks so pre-call static snapshots never clobber writebacks to the caller's own static locals (`Local` or `LocalSlice`).

3. **Packed `struct` `LocalSlice`, Unpacked `ArrayElem` NBA Semantics & `$readmem*` (`src/backend.rs`, `src/scheduler.rs`, `src/debug.rs`, IEEE 1800-2023 §7.2, §7.4, §10.4.2, §21.4):**
   - Implemented `LhsTarget::LocalSlice` RMW and `SimExpr::ArrayRead` / `LhsTarget::ArrayElem` multi-dimensional indexing via `ArrayDecl::flat_index` (preserving `ArrayDecl::signed` via `.with_signed(decl.signed)`, returning `'x`/`'0` on OOB or X/Z index, ignoring OOB/X writes per §7.4.6, and enforcing 2-state coercion).
   - Updated `CpuScalarBackend` and `CpuParallelBackend` to check `!log.is_empty()` instead of `!log.writes.is_empty()` so array-only dataflow writes are never dropped.
   - Separated Active-region index evaluation from NBA-region element slice RMW via `NbaTarget::{Signal, ArrayElem, Local}`, ensuring `for (i = ...) mem[i] <= i` evaluates `i` in Active while `mem[0].a <= x; mem[0].b <= y` compose without clobbering in NBA, and wired `array_fanout` + transitive `array_waiters` (`SimDesign::collect_io_transitive` in `Stmt::EventWait` so behavioral `always @*` blocks calling helper functions that read arrays wake up reliably).
   - Implemented `$readmemh`/`$readmemb` (`Stmt::ReadMem`): `//` and `/* ... */` comment stripping, `_` separators, `?` -> `Z` and MSB `x`/`z`/`?` extension, `@hex_addr`, `start <= finish` and `start > finish`, 2-arg `[7:0]` descending lowest-to-highest address ordering matching `insim`, multi-dim row-major addressing, and `SimError::Io` on unreadable files.
   - Added `Kernel::read_array_elem` / `Kernel::read_array_elem_by_path` and defaulted `DebugSession::read_array_elem` / `read_array_elem_by_path` in `src/debug.rs` (keeping `src/session.rs` untouched until M4/M5 wiring), and snapshotted all new kernel state in `KernelSnapshot`.
   - **Dataflow Non-Net & Unpacked-Array Write Coalescing (`src/scheduler.rs`, Iteration 3):** In `Kernel::step_delta_inner`, non-net `log.writes` (`dirty_vars: BTreeMap<SignalId, Logic4>`) and `log.array_writes` (`dirty_arrays: BTreeMap<(ArrayId, usize), Logic4>`) now coalesce across `logs` in canonical `(PartitionId, ProcessId, Seq)` order before committing once per `DataflowLevel` (matching `dirty_nets`). This prevents `always_comb` default-then-override idioms (`s = '0; s[3:0] = val;`, `mem[0] = '0; mem[0][7:0] = val;`) from emitting transient `steady -> default -> steady` delta loops or phantom trace/`@(s)` glitches while keeping full intra-process traces in `PartitionWriteLog`.
   - **Postponed `$strobe` Static Subroutine Storage (`src/backend.rs`, `src/scheduler.rs`):** Added `format_strobe_with_design` (`StaticStore::SliceMut` + `WriteSink::ReadOnly`) and `StrobeItem::caller_sub` so Postponed `$strobe` expressions observe and persist `static_subroutine_locals`/`static_locals_inited` (without re-initializing or scheduling active events) and static tasks' `$strobe` arguments observe their postponed static locals.
   - **Follow-Up Caveats:** `src/ir.rs:1659` (`call_has_effects_rec`) still classifies `!is_automatic` functions with `static_locals` and no timing/system statements as `Dataflow` (guarded race-free in `DataflowCtx`); `Simulator` (`src/session.rs`) inherits default `None` from `DebugSession::read_array_elem` until delegated to `self.kernel.read_array_elem`.

## M4 — SystemVerilog Front-End Lowering & Option B Cross-Layer Refinements (`frontend.rs`, `value.rs`, `ir.rs`, `backend.rs`, `scheduler.rs`)

### Key Decisions & IEEE 1800-2023 Learnings

1. **Multi-Pass `inout`, `NetKind` CST Recovery, Per-Bit `NetKind`, & Zero-Feedback Alias Lowering (IEEE 1800-2023 §6.5, §10.6, §23.3.3.2, §28):**
   - **CST `decl_node` `NetKind` Recovery:** `svlang`'s `SymbolKind::Port { is_net: true, .. }` omits the `wire`/`tri`/`tri0`/`tri1` keyword, so `frontend.rs` precomputes CST parent tables (`parents: Vec<Vec<u32>>`) and walks `sym.decl_node` parents: ANSI `Port` nodes inherit prior `PortList` net keywords (supporting comma-separated `inout tri0 a, b`), while non-ANSI `DataDecl` ports fall back to scanning enclosing `ModuleDecl` `DataDecl`s for split declarations (`tri0 s; inout s;`). Unsupported nettypes (`wand`, `wor`, `trireg`, `uwire`, `supply0`/`supply1`, `interconnect`), non-net `inout`, and `ref` module ports fail cleanly with `SimError::UnsupportedConstruct`.
   - **Union-Find Whole-Net Collapsing & `Input` Default Contention Fix:** Pass 1B runs Union-Find over whole-net `inout` connections (iterating `inst.ports` across positional, explicit named, implicit `.name`, and `.*` wildcard connections) and `ElabItemKind::NetAlias`, picking the outermost non-port canonical root `(inst_depth, is_port, sym_id)` and merging `NetKind` (`Tri0`/`Tri1` > `Tri` > `Wire`, rejecting `Tri0` + `Tri1`). Only the root `SignalId` is registered in `ScopeInfo::signals` (ensuring VCD/FST uniqueness) while all aliased paths map in `signal_by_path` and non-root `cval` initializers emit `ContinuousAssign` so conflicting initializers contend to `'x'`. `PortDir::Input` default `cval`/`init_node`s are skipped in Pass 1/2 and emitted in Pass 3 only when unconnected, avoiding spurious `DESIGN_INIT_DRIVER` contention; undriven `tri0`/`tri1` nets keep `SignalDecl::init = all_z` so `Kernel::new` leaves `net_drivers` empty and strong drivers override weak pulls cleanly.
   - **Partial-Slice / Concat `inout` & `NetAlias` Bit-Remapping:** Non-whole-net `inout` connections (`.io(bus[3:0])`, `.bus({ch, cl})`) and partial-slice `NetAlias` (`alias a[1:0] = b[3:2];`, `alias w = {hi, lo};`) resolve iteratively to fixed-point bit maps (`net_alias_segments: BTreeMap<SymbolId, Vec<(SignalId, u32, u32)>>`), preserving signedness with `SimExpr::CastSign` and coalescing contiguous runs. Internal reads/writes bypass any mirror signal directly to `(sig, lo, width)` segments (eliminating combinational feedback latches when drivers release to `'z`), while wholly-aliased symbols receive a write-only mirror `SignalDecl` driven by `ContinuousAssign` for `signal_by_path`/VCD/FST visibility. Notably, fixed-point cycle detection distinguishes unaliased self-bits `(k, idx)` on partially-aliased nets from true cycles.
   - **Cross-Layer Per-Bit `NetKind` (`Logic4::resolve_tri_per_bit` & `SimDesign::per_bit_net_kind`) for Partial `alias` & `pullup`/`pulldown` (IEEE 1800-2023 §28.10):** Rather than splitting heterogeneous nets into synthetic slice `SignalDecl`s (which would leak into VCD/FST/`mcp`), `src/value.rs` adds `Logic4::resolve_tri_per_bit` and `src/ir.rs` adds `SimDesign::per_bit_net_kind: BTreeMap<SignalId, Vec<NetKind>>` (preserving `SignalDecl` backwards compatibility with `trace.rs` and zero `crate::` imports in `value.rs`). In `frontend.rs`, Pass 1B merges `NetKind` per bit across `bit_maps` (catching `tri0` vs `tri1` conflicts on partial `alias a[1:0] = b[1:0]` and propagating `Tri0`/`Tri1` on `alias w[1:0] = t0[1:0]` without corrupting `w[3:2]`), and `lower_gate_inst` lowers `pullup`/`pulldown` (whole, sliced `bus[0]`, or `Concat`) directly into `SimDesign::per_bit_net_kind` / `SignalDecl::net_kind` without emitting strong `ContinuousAssign` processes—preserving weak-pull semantics when strong drivers override or release to `'z` and resolving at time 0 in `Kernel::new` / `resolve_and_commit_net`.
   - **Tri-State & Logic Gate Primitives (`ElabItemKind::GateInst`):** Lowered `bufif0`/`bufif1`/`notif0`/`notif1` -> `SimExpr::TriBuf` (including `SyntaxKind::Dim` gate arrays and scalar/vector enables) and `buf`/`not`/`and`/`nand`/`or`/`nor`/`xor`/`xnor`.

2. **On-Demand Subroutine Lowering, Hierarchical `CallExpr` Pre-Binding, & `static` Locals in `automatic` Subroutines (IEEE 1800-2023 §6.21, §13):**
   - Converted expression/LHS lowering methods to `&mut self` and implemented `ensure_subroutine_lowered` keyed by `(Option<InstanceId>, scope_prefix, tree_idx, decl_node.0)` with placeholder `SubroutineDecl` pre-insertion into `SimDesign::subroutines` *before* body lowering—supporting direct/mutual recursion, module/generate/package/`$unit`/`pkg::sub`, and hierarchical `inst.sub()` calls, while ensuring `SimDesign::subroutines` is populated before `push_process` calls `collect_io_transitive` / `stmt_has_behavioral_effects`.
   - **Hierarchical `CallExpr` in Expressions (`bind_expr_into_arena`):** Because `svlang::ExprBinder` rejects `SyntaxKind::MemberExpr` callees (other than 0-arg enum methods), `bind_expr_into_arena` unifies `SelfExpr`, `Cond`, and `Assigned` expression binding (plus `lower_lhs_node`, unpacked array inits, and `try_lower_whole_array_assign`): it walks for outermost hierarchical `CallExpr`s (`m0.s0.fn(5)`, `$root.top.m0.s0.fn(5)`, generate-scoped `m0.g[0].gfn(7)`), resolves targets via `resolve_hier_subroutine` (cleanly rejecting `TaskDecl` in expression context), pre-binds arguments/return types into `ExprArena`, and splices `__svrun_hcall_k` placeholders via `svlang::syntax::parse_source` + `ExprBinder::extra_tree` / `expr_substs` so compound expressions (`1 + m0.s0.fn(u1.g(5)) * 2`, `(m0.s0.get_s(5)).lo`, `'{hi: m0.s0.fn(1), ...}`, `signed'(m0.s0.fn(-12))`) inherit exact IEEE §11.6/§11.8 context-determined sizing and signedness.
   - **Explicit `static` Locals Inside `automatic` Subroutines & `call_has_effects_rec`:** `lower_local_decl` tracks explicit `static` locals (`own.contains(&"static")`) inside `automatic` subroutines in `SubroutineDecl::static_locals` (while keeping `for`-loop init variables and non-ANSI formal port `DataDecl`s out of `static_locals`). `backend.rs` (`eval_subroutine_call`, `exec_func_local_decl`) and `scheduler.rs` (`Kernel::new`, `save_proc_static_locals`, `Stmt::LocalDecl`, `Stmt::Call`, `finish_call_return`) load, save, and once-initialize (`static_locals_inited`) `decl.static_locals` whenever `!decl.static_locals.is_empty()` regardless of `decl.is_automatic`—leaving `params`, `ret_slot`, and non-static locals fresh per frame so recursive `automatic` functions with `static` counters and `task automatic` delays work cleanly. Additionally, `call_has_effects_rec` (`src/ir.rs`) now returns `true` when `!decl.static_locals.is_empty()`, and `Kernel::new` initializes `ExecDomain::Behavioral` `AlwaysComb`/`AlwaysLatch`/`ContinuousAssign` stacks with immediate time-0 execution followed by `AlwaysLoop(EventWait(sensitivity, body))`, preserving `CpuScalar` == `CpuParallel` parity for combinational blocks calling stateful functions.
   - Upgraded `lower_timed_stmt` `@*` from non-transitive `body.collect_io` to `self.design.collect_io_transitive`, bypassed `ExprBinder::bind_self` in `lower_expr_stmt` / `lower_sys_call_stmt` (sharing `resolve_hier_subroutine`), and peeled `Resize`/`CastSign`/`CastFourState` via `strip_output_casts` for `FuncCall` `output`/`inout`/`ref` writebacks.

3. **Packed `struct` Signedness, True LHS Types, Unpacked Arrays & `$readmem*` (IEEE 1800-2023 §7.2, §7.4, §21.4):**
   - **Signedness & `AssignPattern` Preservation:** Because `Logic4::slice` always returns unsigned, `ExprKind::Member` wraps `SimExpr::Slice` in `SimExpr::CastSign { signed: true }` whenever `be.ty.is_signed()`. Changing `lower_lhs_node` to return `(LhsTarget, RtlType)` directly from `arena.get(eid).ty` (replacing `infer_lhs_type`'s `Integral` erasure) enables `ExprBinder::bind_assign_pattern` natively for `s = '{...}`, `o.inner = '{...}`, `local_s = '{...}`, and `mem[i] = '{...}`, while `apply_lhs_slice` composes nested `Member`/`BitSelect`/`PartSelect`/`IndexedPartSelect`/`Concat` targets into `SignalSlice`, `LocalSlice`, and `ArrayElem { slice }`.
   - **Fixed-Size Unpacked Arrays & `$readmem*`:** Allocated `RtlType::UnpackedArray` into `SimDesign::arrays` (`sym_to_array` + `array_by_path`), lowered Pass 2/procedural `AssignPattern` array initializers—fixing Pass 2 to **not** skip `sym.cval.is_some()` for `sym_to_array` symbols (because `svlang`'s `eval_init` emits a packed-width `CVal` for `'{default: ...}` / `'{idx: ..., default: ...}` on unpacked arrays while Pass 1C ignores `sym_to_array`)—peeled nested `ExprKind::ArrayIndex` outer-to-inner for `SimExpr::ArrayRead` / `LhsTarget::ArrayElem` (including `mem[i].field`), and lowered 2/3/4-arg `$readmemh`/`$readmemb` calls in `lower_sys_call_stmt` into `Stmt::ReadMem`.

## M5 — Final Milestone: E2E Tiers 1–4, Tier 5 Adversarial Hardening & Release Hygiene

Back to [[README]] | Prior devlog: [[2026-11-26-v0.1-and-phase2a-foundation]].

### Phase 1 — E2E Tiers 1–4 Fixes & Differential Oracle Parity

1. **Disjoint `SignalSlice` `Dataflow` Staging & Canonical RMW Merging (`src/value.rs`, `src/backend.rs`, `src/scheduler.rs`):**
   - **Caught by:** `tests/v02_language.rs` (`tier4_s3_gpio_pad_ring`) and `scripts/eval_harness.py` (`t4_gpio_pad_ring`), where per-bit child `output` port assignments (`.in_val(in_pd[0])`, `.in_val(in_pd[1])`) emitted separate `Dataflow` processes targeting non-net `logic` vectors, causing later writers in the same `Partition` to clobber sibling bits with pre-delta `x`/stale bits (`idle=1xxx` vs `1100`).
   - **Fix:** Added `pub slice: Option<(u32, u32)>` to `StagedWrite` and `StagedArrayWrite` (`src/value.rs`, preserving `#[repr(align(128))]` on `PartitionWriteLog` and zero `crate::` imports). `WriteSink::record_signal_slice` / `record_array_slice` (`src/backend.rs`) keep full-width intra-process `signal_overlay` / `array_overlay` for RAW and `always_comb` default-then-override while staging slice-scoped `StagedWrite` / `StagedArrayWrite` entries (`is_net` keeps Z-padded full-width `slice: None`). `Kernel::step_delta_inner` (`src/scheduler.rs`) merges `dirty_vars` and `dirty_arrays` in canonical `(PartitionId, ProcessId, Seq)` order, seeding `Entry::Vacant` from `state.read_driven` / `state.read_array_elem`, preserving `CpuScalar` == `CpuParallel` determinism.

2. **`FstSink` `t=0` Section-0 Frame Patching (`src/trace.rs`):**
   - **Caught by:** `tests/v02_language.rs` (`f9_t2_fst_t0_only_simulation`), because `fst-writer 0.3.2` skips emitting time-0 signal values when `end_time == 0` (`on_finish(0)` skips `time_change(0)` since `0 > last_time` is false).
   - **Fix:** Added `OffsetWriter<W: Write + Seek>`, `t0_frame` byte mirroring, `vc0_block_pos` capture, and `patch_fst_t0_frame` (`on_finish(0)` / `Drop` when `!has_advanced_time`) to patch section 0's uncompressed initial frame bytes directly at `end_time == 0` with zero `unsafe`/`unwrap`/`expect`/`panic!` and zero overhead when `end_time > 0`.

3. **Session Array Introspection & Harness Hardening (`src/session.rs`, `scripts/eval_harness.py`):**
   - Wired `DebugSession::read_array_elem` and `read_array_elem_by_path` on `Simulator` (`src/session.rs`) directly to `self.kernel`, closing the M3/M4 caveat.
   - Hardened `scripts/eval_harness.py`: non-zero oracle exits record `oracle_error` and fail (`exit 1`) instead of silently skipping `oracle_checked`; nonexistent `--cases-dir` exits `2` with the `svrun.eval/1` JSON error schema; `materialize_case` rejects unsafe `case.name` and escaping `case.files` paths before directory creation.

### Differential Oracle Catches & `insim 0.1.0` Quirks

Running `svrun` (`scalar` and `parallel`) against `/Users/mkubavat/Silicon/git/active/insim/target/release/insim --no-cache` surfaced both genuine `svrun` bugs and concrete `insim 0.1.0` specification divergences (where `svrun` follows IEEE 1800-2023):

1. **`t4_gpio_pad_ring` caught Bug 1:** `insim` produced `idle=1100 / drv1=1001 / conf=1x01 / rel2=1101`, immediately exposing `svrun`'s pre-M5 disjoint `SignalSlice` `Dataflow` sibling-slice clobber (`idle=1xxx / ...`).
2. **`always_comb` / `assign` stateful function `t=0` evaluation (IEEE 1800-2023 §9.2.2.2.2):** `svrun` executes `always_comb` and continuous `assign` calling stateful functions at `t=0` before subsequent input transitions, whereas `insim 0.1.0` omits the `t=0` invocation.
3. **`always @*` constant-only RHS (IEEE 1800-2023 §9.4.2.2):** `svrun` derives an empty sensitivity list for `always @* c = 8'hA5;` (staying `00`), whereas `insim 0.1.0` triggers it once (`a5`).
4. **2-state `bit` & `>64b` X/Z coercion (IEEE 1800-2023 §6.11.1, §7.4.6):** `svrun` coerces X/Z to `'0` across 2-state `bit` variables, multi-word `>64b` vectors, local/slice writebacks, and 2-state unpacked array X/Z-index reads (`bit [3:0] a2[0:3]`, `f7_t2_xz_index_read_4state_and_2state`), whereas `insim 0.1.0` returned `'x` on unknown-index 2-state array reads.
5. **`/* ... */` block comments in `$readmemh`/`$readmemb` (IEEE 1800-2023 §21.4):** `svrun` strips both single-line and multiline `/* ... */` comments in `.hex`/`.bin` fixtures; `insim 0.1.0` only supports `//` comments.
6. **Mixed multi-bit enables on gate arrays & 2-level nested packed structs:** `svrun` evaluates mixed vector enables on `bufif*`/`notif*` arrays per IEEE §28.3.2 / §28.6 and 2-level nested signed/part-select struct fields (`o.inner.s4`, `o2.inner.u8[3:0]`) per IEEE §7.2.1; `insim 0.1.0` mis-handles both.

### Phase 2a — Tier 5 White-Box Adversarial Hardening (8 Bugs Caught & Fixed Across 3 Challenger Iterations)

1. **`StateBuffer::read_driven` under `force_signal` (`src/value.rs`, `src/backend.rs`, `src/scheduler.rs`):** Non-net `SignalSlice` RMW seeding (`step_delta_inner`, `apply_nba_update`, `apply_blocking_lhs_inner`, `write_lhs_in_rt`) previously called `StateBuffer::read` (blending `force_mask`), corrupting unforced sibling bits after `release_signal`. Adding `StateBuffer::read_driven` preserves unforced driven bits.
2. **`SimDesign::call_has_effects_rec` `!decl.is_automatic` (`src/ir.rs`):** Static functions without explicit `static_locals` declarations were misclassified into `ExecDomain::Dataflow`, wiping static `ret_slot`/parameter storage across calls. Checking `!decl.is_automatic` routes them to `ExecDomain::Behavioral`.
3. **2-state `Local` / `LocalSlice` / `NbaTarget::Local` coercion (`src/ir.rs`, `src/frontend.rs`, `src/backend.rs`, `src/scheduler.rs`):** Tracked `local_four_state` per `LocalSlot` and `four_state` on `LhsTarget::LocalSlice` and `NbaTarget::Local`, preventing `X`/`Z` leakage into `bit`/`int` subroutine formals and locals.
4. **`FstSink::on_header` non-zero stream offset guard (`src/trace.rs`):** Rejects `initial_pos != 0` with `Err(SimError::Runtime(_))` before `fst-writer`'s internal `assert_eq!` can panic (`panic = "deny"` compliance).
5. **`KernelSnapshot::trace_enabled` (`src/scheduler.rs`):** Snapshots and restores `trace_enabled` so `$dumpvars` inside speculative `what_if` / snapshot runs cannot leak trace output after `Kernel::restore`.
6. **`StateBuffer::blend_forced` on `signal_overlay` reads (`src/value.rs`, `src/backend.rs`):** `read_signal_expr` and `read_lhs_value` blend `force_mask` onto `signal_overlay` hits so intra-block `always_comb` and `Behavioral` read-after-write observes forced values per IEEE §10.6.2 while `write_lhs_in_rt` continues staging unforced driven bits.
7. **`IrLowerer::local_widths` in `lhs_target_width` (`src/frontend.rs`):** Replaced hardcoded `LhsTarget::Local(_) => 32` with recorded `local_widths`, fixing sliced `Concat` LHS bit offsets for non-32-bit and `>64b` locals.
8. **IEEE 1364-2005 §18.2.1 Table 18-1 `Logic4::to_vcd_bits` compaction (`src/value.rs`, `src/frontend.rs:7027`):** Stopped stripping leading `'0'` before `'x'`/`'z'` and stopped stripping the sole leading `'x'`/`'z'` bit before distinct bits (e.g., `4'b0zz1` -> `"0zz1"`, `4'bzz10` -> `"z10"`, `4'bx101` -> `"x101"`), fixing VCD left-extension semantics and updating the previously masked assertion in `src/frontend.rs:7027` (`"bzz1 !"` -> `"b0zz1 !"`).

### Final Verification Results (`v0.2.0`)

- **`cargo build --release --all-features`:** PASS (`0` warnings)
- **`./scripts/gate.sh` (all 6 stages green):**
  - `[1/6]` `cargo fmt --all -- --check`: PASS
  - `[2/6]` `cargo clippy --all-targets -- -D warnings` (`default`, `parallel`, `mcp`, `fst`, `--all-features`): PASS (`0` warnings)
  - `[3/6]` `RUSTDOCFLAGS="-D warnings" cargo doc --no-deps --all-features`: PASS (`0` warnings)
  - `[4/6]` Strict module DAG boundary checks: PASS
  - `[5/6]` `cargo test` matrix:
    - `default`: `47` lib + `0` bin + `6` `e2e` + `4` `v02_agent_mcp` + `106` `v02_language` + `1` doctest = **`164 passed; 0 failed`**
    - `--features mcp`: `47` lib + `0` bin + `6` `e2e` + `5` `v02_agent_mcp` + `106` `v02_language` + `1` doctest = **`165 passed; 0 failed`**
    - `--features fst`: `56` lib + `0` bin + `6` `e2e` + `4` `v02_agent_mcp` + `117` `v02_language` + `1` doctest = **`184 passed; 0 failed`**
    - `--features parallel`: `47` lib + `0` bin + `7` `e2e` + `4` `v02_agent_mcp` + `111` `v02_language` + `1` doctest = **`170 passed; 0 failed`**
    - `--all-features`: `56` lib + `0` bin + `7` `e2e` + `5` `v02_agent_mcp` + `124` `v02_language` + `1` doctest = **`193 passed; 0 failed`**
  - `[6/6]` `cargo package --list --allow-dirty`: PASS
- **`scripts/eval_harness.py` (`cargo build --release --all-features && python3 scripts/eval_harness.py`):**
  - `total_cases: 19`, `passed: 19`, `determinism_passed: 19` (`CpuScalar` == `CpuParallel`), `oracle_available: true`, `oracle_checked: 19`, `oracle_matched: 19`, `0` `[insim][warning]` lines.
