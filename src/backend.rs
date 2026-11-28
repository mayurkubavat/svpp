//! Pluggable execution backends: scalar CPU, multi-core CPU (`parallel` feature), and GPU seam.
//!
//! Every backend evaluates the exact same [`SimDesign`] and [`crate::partition::PartitionPlan`]
//! against an immutable `&StateBuffer`, staging writes into 128-byte-aligned
//! [`PartitionWriteLog`]s merged in canonical `(PartitionId, ProcessId, Seq)` order.
//! This guarantees bit-for-bit identical results between `--backend scalar` and
//! `--backend parallel`.

use std::collections::{BTreeMap, BTreeSet};

use crate::error::{SimError, SimResult};
use crate::ir::{
    ArrayId, BranchKind, CaseKind, DisplayKind, FormatArg, LhsTarget, LocalSlot, ParamDir,
    ProcessId, SignalId, SimBinaryOp, SimDesign, SimExpr, SimUnaryOp, SourceLoc, Stmt, StmtId,
    SubroutineId,
};
use crate::partition::{DataflowLevel, Partition};
use crate::value::{
    Bit4, Logic4, PartitionWriteLog, StagedArrayWrite, StagedBranch, StagedLoc, StagedWrite,
    StagedWriteAttr, StateBuffer,
};

/// Maximum nested subroutine call depth allowed before aborting with a runtime error.
const MAX_CALL_DEPTH: usize = 64;

/// Maximum loop iterations allowed inside combinational dataflow/function loops.
const MAX_LOOP_ITERS: u32 = 1_000_000;

/// Target execution engine selection.
#[non_exhaustive]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub enum BackendKind {
    /// Deterministic single-threaded CPU interpreter (always available, default).
    #[default]
    CpuScalar,
    /// Multi-core CPU execution via `rayon` (requires Cargo feature `parallel`).
    CpuParallel {
        /// Optional worker thread count (`None` uses hardware parallelism).
        threads: Option<usize>,
    },
    /// GPU compute offload seam (future `gpu-wgpu` / macOS `gpu-metal` backend).
    Gpu {
        /// Optional GPU device index (`None` selects the default adapter, e.g. Apple M5 Max GPU).
        device_index: Option<usize>,
        /// Lockstep batch size for multi-stimulus GPU runs.
        batch_size: usize,
    },
}

/// Determinism policy for parallel and accelerated backends.
#[non_exhaustive]
#[derive(Clone, Copy, Debug, PartialEq, Eq, Default)]
pub enum DeterminismMode {
    /// Bit-for-bit identical output across thread counts and backends (canonical merge order).
    #[default]
    Strict,
}

/// Hardware execution configuration stored on [`crate::session::SimOptions`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ExecutionConfig {
    /// Selected execution backend.
    pub backend: BackendKind,
    /// Determinism guarantee level.
    pub determinism: DeterminismMode,
    /// Minimum number of ready partitions in a level before dispatching onto the parallel thread pool.
    pub parallel_threshold: usize,
}

impl Default for ExecutionConfig {
    fn default() -> Self {
        Self {
            backend: BackendKind::CpuScalar,
            determinism: DeterminismMode::Strict,
            parallel_threshold: 2,
        }
    }
}

/// Provenance captured for one behavioral expression signal write in [`ExprSideEffects`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct BehavioralWriteAttr {
    /// Statement ID inside the called function or expression, if known.
    pub stmt_id: Option<StmtId>,
    /// Source location of the originating statement, if known.
    pub loc: Option<SourceLoc>,
    /// Conditional branch decisions evaluated along the path to this write.
    pub branches: Vec<StagedBranch>,
}

/// Side effects captured while evaluating a behavioral expression (e.g., combinational
/// `function` calls modifying signals, unpacked arrays, or emitting `$display`).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ExprSideEffects {
    /// Ordered signal writes emitted during expression evaluation.
    pub signal_writes: Vec<(SignalId, Logic4)>,
    /// Provenance aligned 1:1 with `signal_writes` when attribution collection is enabled.
    pub signal_write_attrs: Vec<BehavioralWriteAttr>,
    /// Branch decisions evaluated at the top-level expression (e.g., ternary `Cond`s).
    pub eval_branches: Vec<StagedBranch>,
    /// Ordered unpacked-array element writes emitted during expression evaluation.
    pub array_writes: Vec<(ArrayId, usize, Logic4)>,
    /// Ordered `$write` (`false`) / `$display` (`true`) formatted output segments.
    pub stdout_ops: Vec<(bool, String)>,
    /// Deferred `$strobe` calls captured alongside the active local frame.
    pub strobes: Vec<(Vec<FormatArg>, BTreeMap<LocalSlot, Logic4>)>,
    /// `true` if `$finish` executed inside a called function.
    pub finish: bool,
    /// `true` if `$stop` executed inside a called function.
    pub stop: bool,
    /// Optional `$dumpfile` override executed inside a called function.
    pub dumpfile: Option<String>,
    /// `true` if `$dumpvars` executed inside a called function.
    pub dumpvars: bool,
}

#[derive(Clone, Debug, Default)]
struct AttrState {
    current_stmt: Option<(Option<StmtId>, Option<SourceLoc>)>,
    branches: Vec<StagedBranch>,
}

enum AttrTrack<'b> {
    None,
    Borrowed(&'b mut AttrState),
    Owned(AttrState),
}

impl AttrTrack<'_> {
    fn state(&self) -> Option<&AttrState> {
        match self {
            Self::None => None,
            Self::Borrowed(s) => Some(s),
            Self::Owned(s) => Some(s),
        }
    }

    fn state_mut(&mut self) -> Option<&mut AttrState> {
        match self {
            Self::None => None,
            Self::Borrowed(s) => Some(s),
            Self::Owned(s) => Some(s),
        }
    }
}

const fn to_staged_loc(loc: SourceLoc) -> StagedLoc {
    StagedLoc {
        file: loc.file,
        line: loc.line,
        column: loc.column,
        expansion: loc.expansion,
    }
}

enum StaticStore<'a> {
    Owned {
        locals: BTreeMap<SubroutineId, BTreeMap<LocalSlot, Logic4>>,
        inited: BTreeMap<SubroutineId, BTreeSet<LocalSlot>>,
    },
    MapMut {
        locals: &'a mut BTreeMap<SubroutineId, BTreeMap<LocalSlot, Logic4>>,
        inited: &'a mut BTreeMap<SubroutineId, BTreeSet<LocalSlot>>,
    },
    SliceMut {
        locals: &'a mut [BTreeMap<LocalSlot, Logic4>],
        inited: &'a mut [BTreeSet<LocalSlot>],
    },
}

impl StaticStore<'_> {
    fn get_locals(&self, sub: SubroutineId) -> Option<&BTreeMap<LocalSlot, Logic4>> {
        match self {
            Self::Owned { locals, .. } => locals.get(&sub),
            Self::MapMut { locals, .. } => locals.get(&sub),
            Self::SliceMut { locals, .. } => locals.get(sub.0 as usize),
        }
    }

    fn save_locals(&mut self, sub: SubroutineId, map: BTreeMap<LocalSlot, Logic4>) {
        match self {
            Self::Owned { locals, .. } => {
                locals.insert(sub, map);
            }
            Self::MapMut { locals, .. } => {
                locals.insert(sub, map);
            }
            Self::SliceMut { locals, .. } => {
                if let Some(dst) = locals.get_mut(sub.0 as usize) {
                    *dst = map;
                }
            }
        }
    }

    fn mark_inited(&mut self, sub: SubroutineId, slot: LocalSlot) -> bool {
        match self {
            Self::Owned { inited, .. } => inited.entry(sub).or_default().insert(slot),
            Self::MapMut { inited, .. } => inited.entry(sub).or_default().insert(slot),
            Self::SliceMut { inited, .. } => inited
                .get_mut(sub.0 as usize)
                .is_none_or(|set| set.insert(slot)),
        }
    }
}

enum WriteSink<'a> {
    ReadOnly {
        signal_overlay: BTreeMap<u32, Logic4>,
        array_overlay: BTreeMap<(u32, usize), Logic4>,
    },
    Dataflow {
        proc_id: ProcessId,
        seq: &'a mut u32,
        log: &'a mut PartitionWriteLog,
        signal_overlay: &'a mut BTreeMap<u32, Logic4>,
        array_overlay: &'a mut BTreeMap<(u32, usize), Logic4>,
    },
    Behavioral {
        signal_overlay: BTreeMap<u32, Logic4>,
        array_overlay: BTreeMap<(u32, usize), Logic4>,
        effects: &'a mut ExprSideEffects,
    },
}

impl WriteSink<'_> {
    fn signal_overlay(&self) -> &BTreeMap<u32, Logic4> {
        match self {
            Self::ReadOnly { signal_overlay, .. } | Self::Behavioral { signal_overlay, .. } => {
                signal_overlay
            }
            Self::Dataflow { signal_overlay, .. } => signal_overlay,
        }
    }

    fn array_overlay(&self) -> &BTreeMap<(u32, usize), Logic4> {
        match self {
            Self::ReadOnly { array_overlay, .. } | Self::Behavioral { array_overlay, .. } => {
                array_overlay
            }
            Self::Dataflow { array_overlay, .. } => array_overlay,
        }
    }

    fn record_signal(&mut self, sig: SignalId, val: Logic4, attr: Option<&AttrState>) {
        match self {
            Self::ReadOnly { signal_overlay, .. } => {
                signal_overlay.insert(sig.0, val);
            }
            Self::Dataflow {
                proc_id,
                seq,
                log,
                signal_overlay,
                ..
            } => {
                signal_overlay.insert(sig.0, val.clone());
                let s = **seq;
                **seq += 1;
                log.writes.push(StagedWrite {
                    signal: sig.0,
                    slice: None,
                    process: proc_id.0,
                    seq: s,
                    value: val,
                });
                if let Some(a) = attr {
                    let branch_start = log.branches.len() as u32;
                    let branch_len = a.branches.len() as u32;
                    log.branches.extend(a.branches.iter().cloned());
                    log.write_attrs.push(StagedWriteAttr {
                        stmt_id: a.current_stmt.and_then(|(id, _)| id.map(|x| x.0)),
                        loc: a.current_stmt.and_then(|(_, loc)| loc.map(to_staged_loc)),
                        branch_start,
                        branch_len,
                    });
                }
            }
            Self::Behavioral {
                signal_overlay,
                effects,
                ..
            } => {
                signal_overlay.insert(sig.0, val.clone());
                effects.signal_writes.push((sig, val));
                if let Some(a) = attr {
                    effects.signal_write_attrs.push(BehavioralWriteAttr {
                        stmt_id: a.current_stmt.and_then(|(id, _)| id),
                        loc: a.current_stmt.and_then(|(_, loc)| loc),
                        branches: a.branches.clone(),
                    });
                }
            }
        }
    }

    fn record_signal_slice(
        &mut self,
        sig: SignalId,
        lo: u32,
        width: u32,
        full_overlay_val: Logic4,
        slice_val: Logic4,
        attr: Option<&AttrState>,
    ) {
        match self {
            Self::ReadOnly { signal_overlay, .. } => {
                signal_overlay.insert(sig.0, full_overlay_val);
            }
            Self::Dataflow {
                proc_id,
                seq,
                log,
                signal_overlay,
                ..
            } => {
                signal_overlay.insert(sig.0, full_overlay_val);
                let s = **seq;
                **seq += 1;
                log.writes.push(StagedWrite {
                    signal: sig.0,
                    slice: Some((lo, width)),
                    process: proc_id.0,
                    seq: s,
                    value: slice_val,
                });
                if let Some(a) = attr {
                    let branch_start = log.branches.len() as u32;
                    let branch_len = a.branches.len() as u32;
                    log.branches.extend(a.branches.iter().cloned());
                    log.write_attrs.push(StagedWriteAttr {
                        stmt_id: a.current_stmt.and_then(|(id, _)| id.map(|x| x.0)),
                        loc: a.current_stmt.and_then(|(_, loc)| loc.map(to_staged_loc)),
                        branch_start,
                        branch_len,
                    });
                }
            }
            Self::Behavioral {
                signal_overlay,
                effects,
                ..
            } => {
                signal_overlay.insert(sig.0, full_overlay_val.clone());
                effects.signal_writes.push((sig, full_overlay_val));
                if let Some(a) = attr {
                    effects.signal_write_attrs.push(BehavioralWriteAttr {
                        stmt_id: a.current_stmt.and_then(|(id, _)| id),
                        loc: a.current_stmt.and_then(|(_, loc)| loc),
                        branches: a.branches.clone(),
                    });
                }
            }
        }
    }

    fn record_array(&mut self, array: ArrayId, flat_idx: usize, val: Logic4) {
        match self {
            Self::ReadOnly { array_overlay, .. } => {
                array_overlay.insert((array.0, flat_idx), val);
            }
            Self::Dataflow {
                proc_id,
                seq,
                log,
                array_overlay,
                ..
            } => {
                array_overlay.insert((array.0, flat_idx), val.clone());
                let s = **seq;
                **seq += 1;
                log.array_writes.push(StagedArrayWrite {
                    array: array.0,
                    elem_idx: flat_idx as u32,
                    slice: None,
                    process: proc_id.0,
                    seq: s,
                    value: val,
                });
            }
            Self::Behavioral {
                array_overlay,
                effects,
                ..
            } => {
                array_overlay.insert((array.0, flat_idx), val.clone());
                effects.array_writes.push((array, flat_idx, val));
            }
        }
    }

    fn record_array_slice(
        &mut self,
        array: ArrayId,
        flat_idx: usize,
        lo: u32,
        width: u32,
        full_overlay_val: Logic4,
        slice_val: Logic4,
    ) {
        match self {
            Self::ReadOnly { array_overlay, .. } => {
                array_overlay.insert((array.0, flat_idx), full_overlay_val);
            }
            Self::Dataflow {
                proc_id,
                seq,
                log,
                array_overlay,
                ..
            } => {
                array_overlay.insert((array.0, flat_idx), full_overlay_val);
                let s = **seq;
                **seq += 1;
                log.array_writes.push(StagedArrayWrite {
                    array: array.0,
                    elem_idx: flat_idx as u32,
                    slice: Some((lo, width)),
                    process: proc_id.0,
                    seq: s,
                    value: slice_val,
                });
            }
            Self::Behavioral {
                array_overlay,
                effects,
                ..
            } => {
                array_overlay.insert((array.0, flat_idx), full_overlay_val.clone());
                effects
                    .array_writes
                    .push((array, flat_idx, full_overlay_val));
            }
        }
    }

    const fn allow_behavioral(&self) -> bool {
        matches!(self, Self::Behavioral { .. })
    }
}

struct EvalRuntime<'a, 'b> {
    design: Option<&'a SimDesign>,
    state: &'a StateBuffer,
    current_time: u64,
    caller_static_sub: Option<SubroutineId>,
    static_store: StaticStore<'b>,
    sink: WriteSink<'b>,
    attr: AttrTrack<'b>,
}

impl EvalRuntime<'_, '_> {
    fn record_signal(&mut self, sig: SignalId, val: Logic4) {
        self.sink.record_signal(sig, val, self.attr.state());
    }

    fn record_signal_slice(
        &mut self,
        sig: SignalId,
        lo: u32,
        width: u32,
        full_overlay_val: Logic4,
        slice_val: Logic4,
    ) {
        self.sink.record_signal_slice(
            sig,
            lo,
            width,
            full_overlay_val,
            slice_val,
            self.attr.state(),
        );
    }
}

enum FuncFlow {
    Continue,
    Return(Option<Logic4>),
}

#[inline]
fn default_logic4(width: u32, signed: bool, four_state: bool) -> Logic4 {
    if four_state {
        Logic4::all_x(width, signed)
    } else {
        Logic4::zero(width, signed)
    }
}

#[inline]
fn coerce_logic4(val: &Logic4, width: u32, signed: bool, four_state: bool) -> Logic4 {
    let coerced = val.resize(width, val.is_signed()).with_signed(signed);
    if four_state {
        coerced
    } else {
        coerced.to_two_state()
    }
}

/// Evaluates a [`SimExpr`] against an immutable [`StateBuffer`] and procedural local frame.
pub fn eval_expr(
    expr: &SimExpr,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
    current_time: u64,
) -> SimResult<Logic4> {
    let mut locals_copy = locals.clone();
    let mut rt = EvalRuntime {
        design: None,
        state,
        current_time,
        caller_static_sub: None,
        static_store: StaticStore::Owned {
            locals: BTreeMap::new(),
            inited: BTreeMap::new(),
        },
        sink: WriteSink::ReadOnly {
            signal_overlay: BTreeMap::new(),
            array_overlay: BTreeMap::new(),
        },
        attr: AttrTrack::None,
    };
    eval_expr_core(expr, &mut locals_copy, &mut rt, 0)
}

/// Evaluates a [`SimExpr`] with full [`SimDesign`] metadata (supporting `Call` and `ArrayRead`).
pub fn eval_expr_with_design(
    expr: &SimExpr,
    design: &SimDesign,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
    current_time: u64,
) -> SimResult<Logic4> {
    let mut locals_copy = locals.clone();
    let mut rt = EvalRuntime {
        design: Some(design),
        state,
        current_time,
        caller_static_sub: None,
        static_store: StaticStore::Owned {
            locals: BTreeMap::new(),
            inited: BTreeMap::new(),
        },
        sink: WriteSink::ReadOnly {
            signal_overlay: BTreeMap::new(),
            array_overlay: BTreeMap::new(),
        },
        attr: AttrTrack::None,
    };
    eval_expr_core(expr, &mut locals_copy, &mut rt, 0)
}

/// Evaluates a [`SimExpr`] inside a behavioral process, mutating `locals`/`static_locals`
/// and returning any signal, array, or `$display` side effects produced by called functions.
pub fn eval_expr_with_effects(
    expr: &SimExpr,
    design: &SimDesign,
    state: &StateBuffer,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    static_locals: &mut [BTreeMap<LocalSlot, Logic4>],
    static_inited: &mut [BTreeSet<LocalSlot>],
    current_time: u64,
) -> SimResult<(Logic4, ExprSideEffects)> {
    eval_expr_with_effects_in_sub(
        expr,
        design,
        state,
        locals,
        None,
        static_locals,
        static_inited,
        current_time,
    )
}

/// Evaluates a [`SimExpr`] inside a behavioral process (optionally inside a `static`
/// subroutine frame `caller_static_sub`), mutating `locals`/`static_locals` and returning
/// any signal, array, or `$display` side effects produced by called functions.
#[allow(clippy::too_many_arguments)]
pub fn eval_expr_with_effects_in_sub(
    expr: &SimExpr,
    design: &SimDesign,
    state: &StateBuffer,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    caller_static_sub: Option<SubroutineId>,
    static_locals: &mut [BTreeMap<LocalSlot, Logic4>],
    static_inited: &mut [BTreeSet<LocalSlot>],
    current_time: u64,
) -> SimResult<(Logic4, ExprSideEffects)> {
    eval_expr_with_effects_in_sub_attr(
        expr,
        design,
        state,
        locals,
        caller_static_sub,
        static_locals,
        static_inited,
        current_time,
        false,
    )
}

/// Evaluates a [`SimExpr`] inside a behavioral process with optional branch and write
/// provenance capture when `collect_attribution` is `true`.
#[allow(clippy::too_many_arguments)]
pub fn eval_expr_with_effects_in_sub_attr(
    expr: &SimExpr,
    design: &SimDesign,
    state: &StateBuffer,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    caller_static_sub: Option<SubroutineId>,
    static_locals: &mut [BTreeMap<LocalSlot, Logic4>],
    static_inited: &mut [BTreeSet<LocalSlot>],
    current_time: u64,
    collect_attribution: bool,
) -> SimResult<(Logic4, ExprSideEffects)> {
    let mut effects = ExprSideEffects::default();
    let (val, eval_branches) = {
        let mut rt = EvalRuntime {
            design: Some(design),
            state,
            current_time,
            caller_static_sub,
            static_store: StaticStore::SliceMut {
                locals: static_locals,
                inited: static_inited,
            },
            sink: WriteSink::Behavioral {
                signal_overlay: BTreeMap::new(),
                array_overlay: BTreeMap::new(),
                effects: &mut effects,
            },
            attr: if collect_attribution {
                AttrTrack::Owned(AttrState::default())
            } else {
                AttrTrack::None
            },
        };
        let val = eval_expr_core(expr, locals, &mut rt, 0)?;
        let branches = match rt.attr {
            AttrTrack::Owned(state) => state.branches,
            _ => Vec::new(),
        };
        (val, branches)
    };
    effects.eval_branches = eval_branches;
    Ok((val, effects))
}

/// Formats a `$display` / `$write` / `$strobe` argument list with optional [`SimDesign`] metadata.
pub fn format_display_with_design(
    args: &[FormatArg],
    design: Option<&SimDesign>,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
    current_time: u64,
) -> SimResult<String> {
    let mut locals_copy = locals.clone();
    let mut rt = EvalRuntime {
        design,
        state,
        current_time,
        caller_static_sub: None,
        static_store: StaticStore::Owned {
            locals: BTreeMap::new(),
            inited: BTreeMap::new(),
        },
        sink: WriteSink::ReadOnly {
            signal_overlay: BTreeMap::new(),
            array_overlay: BTreeMap::new(),
        },
        attr: AttrTrack::None,
    };
    format_display_rt(args, &mut locals_copy, &mut rt, 0)
}

/// Formats a Postponed-region `$strobe` argument list against persistent `static` subroutine
/// storage without mutating design signals/arrays or scheduling events.
pub fn format_strobe_with_design(
    args: &[FormatArg],
    design: &SimDesign,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
    static_locals: &mut [BTreeMap<LocalSlot, Logic4>],
    static_inited: &mut [BTreeSet<LocalSlot>],
    current_time: u64,
) -> SimResult<String> {
    let mut locals_copy = locals.clone();
    let mut rt = EvalRuntime {
        design: Some(design),
        state,
        current_time,
        caller_static_sub: None,
        static_store: StaticStore::SliceMut {
            locals: static_locals,
            inited: static_inited,
        },
        sink: WriteSink::ReadOnly {
            signal_overlay: BTreeMap::new(),
            array_overlay: BTreeMap::new(),
        },
        attr: AttrTrack::None,
    };
    format_display_rt(args, &mut locals_copy, &mut rt, 0)
}

/// Formats a `$display` / `$write` argument list inside a behavioral process, capturing any
/// side effects produced by function calls embedded inside format expressions.
pub fn format_display_with_effects(
    args: &[FormatArg],
    design: &SimDesign,
    state: &StateBuffer,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    static_locals: &mut [BTreeMap<LocalSlot, Logic4>],
    static_inited: &mut [BTreeSet<LocalSlot>],
    current_time: u64,
) -> SimResult<(String, ExprSideEffects)> {
    format_display_with_effects_in_sub(
        args,
        design,
        state,
        locals,
        None,
        static_locals,
        static_inited,
        current_time,
    )
}

/// Formats a `$display` / `$write` argument list inside a behavioral process (optionally inside
/// a `static` subroutine frame `caller_static_sub`), capturing any side effects produced by
/// function calls embedded inside format expressions.
#[allow(clippy::too_many_arguments)]
pub fn format_display_with_effects_in_sub(
    args: &[FormatArg],
    design: &SimDesign,
    state: &StateBuffer,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    caller_static_sub: Option<SubroutineId>,
    static_locals: &mut [BTreeMap<LocalSlot, Logic4>],
    static_inited: &mut [BTreeSet<LocalSlot>],
    current_time: u64,
) -> SimResult<(String, ExprSideEffects)> {
    format_display_with_effects_in_sub_attr(
        args,
        design,
        state,
        locals,
        caller_static_sub,
        static_locals,
        static_inited,
        current_time,
        false,
    )
}

/// Formats a `$display` / `$write` argument list inside a behavioral process with optional
/// branch and write provenance capture when `collect_attribution` is `true`.
#[allow(clippy::too_many_arguments)]
pub fn format_display_with_effects_in_sub_attr(
    args: &[FormatArg],
    design: &SimDesign,
    state: &StateBuffer,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    caller_static_sub: Option<SubroutineId>,
    static_locals: &mut [BTreeMap<LocalSlot, Logic4>],
    static_inited: &mut [BTreeSet<LocalSlot>],
    current_time: u64,
    collect_attribution: bool,
) -> SimResult<(String, ExprSideEffects)> {
    let mut effects = ExprSideEffects::default();
    let (text, eval_branches) = {
        let mut rt = EvalRuntime {
            design: Some(design),
            state,
            current_time,
            caller_static_sub,
            static_store: StaticStore::SliceMut {
                locals: static_locals,
                inited: static_inited,
            },
            sink: WriteSink::Behavioral {
                signal_overlay: BTreeMap::new(),
                array_overlay: BTreeMap::new(),
                effects: &mut effects,
            },
            attr: if collect_attribution {
                AttrTrack::Owned(AttrState::default())
            } else {
                AttrTrack::None
            },
        };
        let text = format_display_rt(args, locals, &mut rt, 0)?;
        let branches = match rt.attr {
            AttrTrack::Owned(state) => state.branches,
            _ => Vec::new(),
        };
        (text, branches)
    };
    effects.eval_branches = eval_branches;
    Ok((text, effects))
}

fn eval_expr_core(
    expr: &SimExpr,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<Logic4> {
    match expr {
        SimExpr::Const(v) => Ok(v.clone()),
        SimExpr::Signal(id) => read_signal_expr(*id, rt),
        SimExpr::Local(slot) => read_local_expr(*slot, locals),
        SimExpr::SysTime => Ok(Logic4::from_u64(64, false, rt.current_time)),
        SimExpr::Unary { op, arg } => {
            let v = eval_expr_core(arg, locals, rt, depth)?;
            Ok(apply_unary(*op, v))
        }
        SimExpr::Binary { op, lhs, rhs } => {
            let a = eval_expr_core(lhs, locals, rt, depth)?;
            let b = eval_expr_core(rhs, locals, rt, depth)?;
            Ok(apply_binary(*op, &a, &b))
        }
        SimExpr::Cond {
            cond,
            then_val,
            else_val,
            meta,
        } => {
            let cond_v = eval_expr_core(cond, locals, rt, depth)?;
            let truth = cond_v.truth_4state();
            if let Some(attr) = rt.attr.state_mut() {
                let (loc, condition) = meta
                    .and_then(|id| rt.design.and_then(|d| d.stmt_meta(id)))
                    .map_or_else(
                        || (StagedLoc::default(), cond.display_compact(rt.design)),
                        |m| (to_staged_loc(m.loc), m.summary.clone()),
                    );
                attr.branches.push(StagedBranch {
                    loc,
                    kind: BranchKind::Ternary.as_u8(),
                    condition,
                    evaluated: cond_v.format_compact(),
                    taken: truth == Some(true),
                });
            }
            match truth {
                Some(true) => eval_expr_core(then_val, locals, rt, depth),
                Some(false) => eval_expr_core(else_val, locals, rt, depth),
                None => eval_cond_ambiguous(then_val, else_val, locals, rt, depth),
            }
        }
        SimExpr::Concat(parts) => eval_concat(parts, locals, rt, depth),
        SimExpr::Replicate { count, expr } => {
            let v = eval_expr_core(expr, locals, rt, depth)?;
            Ok(v.replicate(*count))
        }
        SimExpr::Slice { base, lo, width } => {
            let v = eval_expr_core(base, locals, rt, depth)?;
            Ok(v.slice(*lo, *width))
        }
        SimExpr::DynSelect {
            base,
            index,
            bounds,
            elem_width,
        } => {
            let b = eval_expr_core(base, locals, rt, depth)?;
            let idx_val = eval_expr_core(index, locals, rt, depth)?;
            Ok(apply_dyn_select(&b, &idx_val, *bounds, *elem_width))
        }
        SimExpr::Resize { arg, width, signed } => {
            let v = eval_expr_core(arg, locals, rt, depth)?;
            Ok(v.resize(*width, *signed))
        }
        SimExpr::CastSign { arg, signed } => {
            let v = eval_expr_core(arg, locals, rt, depth)?;
            Ok(v.with_signed(*signed))
        }
        SimExpr::CastFourState { arg, four_state } => {
            let v = eval_expr_core(arg, locals, rt, depth)?;
            Ok(if *four_state { v } else { v.to_two_state() })
        }
        SimExpr::TriBuf {
            invert_data,
            active_low,
            data,
            enable,
        } => {
            let d = eval_expr_core(data, locals, rt, depth)?;
            let en = eval_expr_core(enable, locals, rt, depth)?;
            Ok(eval_tribuf(*invert_data, *active_low, &d, &en))
        }
        SimExpr::ArrayRead { array, indices } => {
            eval_array_read(*array, indices, locals, rt, depth)
        }
        SimExpr::Call { sub, args } => eval_subroutine_call(*sub, args, locals, rt, depth),
        _ => Err(SimError::Runtime(
            "dynamic HVL expression requires behavioral kernel evaluation".to_string(),
        )),
    }
}

#[inline(never)]
fn read_signal_expr(id: SignalId, rt: &EvalRuntime<'_, '_>) -> SimResult<Logic4> {
    if let Some(v) = rt.sink.signal_overlay().get(&id.0) {
        rt.state
            .blend_forced(id.0 as usize, v)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", id.0)))
    } else {
        rt.state
            .read(id.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", id.0)))
    }
}

#[inline(never)]
fn read_local_expr(slot: LocalSlot, locals: &BTreeMap<LocalSlot, Logic4>) -> SimResult<Logic4> {
    locals
        .get(&slot)
        .cloned()
        .ok_or_else(|| SimError::Runtime(format!("uninitialized local slot {}", slot.0)))
}

#[inline(never)]
fn apply_unary(op: SimUnaryOp, v: Logic4) -> Logic4 {
    match op {
        SimUnaryOp::Plus => v,
        SimUnaryOp::Neg => v.neg(),
        SimUnaryOp::BitNot => v.bit_not(),
        SimUnaryOp::LogNot => v.log_not(),
        SimUnaryOp::RedAnd => v.red_and(),
        SimUnaryOp::RedNand => v.red_and().log_not(),
        SimUnaryOp::RedOr => v.red_or(),
        SimUnaryOp::RedNor => v.red_or().log_not(),
        SimUnaryOp::RedXor => v.red_xor(),
        SimUnaryOp::RedXnor => v.red_xor().log_not(),
    }
}

#[inline(never)]
fn apply_binary(op: SimBinaryOp, a: &Logic4, b: &Logic4) -> Logic4 {
    match op {
        SimBinaryOp::Add => a.add(b),
        SimBinaryOp::Sub => a.sub(b),
        SimBinaryOp::Mul => a.mul(b),
        SimBinaryOp::Div => a.div(b),
        SimBinaryOp::Mod => a.rem(b),
        SimBinaryOp::BitAnd => a.bit_and(b),
        SimBinaryOp::BitOr => a.bit_or(b),
        SimBinaryOp::BitXor => a.bit_xor(b),
        SimBinaryOp::BitXnor => a.bit_xnor(b),
        SimBinaryOp::LogAnd => a.log_and(b),
        SimBinaryOp::LogOr => a.log_or(b),
        SimBinaryOp::Shl => a.shl(b),
        SimBinaryOp::LShr => a.lshr(b),
        SimBinaryOp::AShr => a.ashr(b),
        SimBinaryOp::Eq => a.log_eq(b),
        SimBinaryOp::Neq => a.log_eq(b).log_not(),
        SimBinaryOp::CaseEq => a.case_eq(b),
        SimBinaryOp::CaseNeq => a.case_eq(b).log_not(),
        SimBinaryOp::WildEq => a.wild_eq(b),
        SimBinaryOp::WildNeq => a.wild_eq(b).log_not(),
        SimBinaryOp::Lt => eval_rel(a.cmp_ord(b), std::cmp::Ordering::is_lt),
        SimBinaryOp::Le => eval_rel(a.cmp_ord(b), std::cmp::Ordering::is_le),
        SimBinaryOp::Gt => eval_rel(a.cmp_ord(b), std::cmp::Ordering::is_gt),
        SimBinaryOp::Ge => eval_rel(a.cmp_ord(b), std::cmp::Ordering::is_ge),
    }
}

#[inline(never)]
fn eval_cond_ambiguous(
    then_val: &SimExpr,
    else_val: &SimExpr,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<Logic4> {
    // IEEE 1800-2023 §11.4.11: ambiguous X/Z condition combines branches bitwise.
    let then_v = eval_expr_core(then_val, locals, rt, depth)?;
    let else_v = eval_expr_core(else_val, locals, rt, depth)?;
    let width = then_v.width().max(else_v.width());
    let signed = then_v.is_signed() && else_v.is_signed();
    let tr = then_v.resize(width, signed);
    let er = else_v.resize(width, signed);
    let mut out = Logic4::zero(width, signed);
    for i in 0..width {
        let tb = tr.bit(i);
        let eb = er.bit(i);
        out.set_bit(i, if tb == eb { tb } else { Bit4::X });
    }
    Ok(out)
}

#[inline(never)]
fn eval_concat(
    parts: &[SimExpr],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<Logic4> {
    let mut vals = Vec::with_capacity(parts.len());
    for p in parts {
        vals.push(eval_expr_core(p, locals, rt, depth)?);
    }
    Ok(Logic4::concat(&vals))
}

#[inline(never)]
fn apply_dyn_select(
    base: &Logic4,
    idx_val: &Logic4,
    bounds: (i128, i128),
    elem_width: u32,
) -> Logic4 {
    let Some(idx) = idx_val.to_i128() else {
        return Logic4::all_x(elem_width, false);
    };
    let (left, right) = bounds;
    let offset = if left >= right {
        if idx < right || idx > left {
            return Logic4::all_x(elem_width, false);
        }
        (idx - right) as u32 * elem_width
    } else {
        if idx < left || idx > right {
            return Logic4::all_x(elem_width, false);
        }
        (right - idx) as u32 * elem_width
    };
    base.slice(offset, elem_width)
}

fn eval_rel(ord: Option<std::cmp::Ordering>, pred: fn(std::cmp::Ordering) -> bool) -> Logic4 {
    match ord {
        Some(o) => Logic4::from_bool(pred(o)),
        None => Logic4::all_x(1, false),
    }
}

/// Evaluates IEEE 1800-2023 §28.6 tri-state buffer (`bufif0` / `bufif1` / `notif0` / `notif1`).
fn eval_tribuf(invert_data: bool, active_low: bool, data: &Logic4, enable: &Logic4) -> Logic4 {
    let w = data.width();
    let per_bit_enable = enable.width() == w;
    let mut out = Logic4::zero(w, false);
    for i in 0..w {
        let en_bit = if per_bit_enable {
            enable.bit(i)
        } else {
            enable.bit(0)
        };
        let active = match (active_low, en_bit) {
            (false, Bit4::One) | (true, Bit4::Zero) => Some(true),
            (false, Bit4::Zero) | (true, Bit4::One) => Some(false),
            _ => None,
        };
        let bit = match active {
            Some(false) => Bit4::Z,
            None => Bit4::X,
            Some(true) => match (data.bit(i), invert_data) {
                (Bit4::Zero, false) | (Bit4::One, true) => Bit4::Zero,
                (Bit4::One, false) | (Bit4::Zero, true) => Bit4::One,
                (Bit4::X | Bit4::Z, _) => Bit4::X,
            },
        };
        out.set_bit(i, bit);
    }
    out
}

fn eval_array_read(
    array: ArrayId,
    indices: &[SimExpr],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<Logic4> {
    let design = rt.design.ok_or_else(|| {
        SimError::Runtime("unpacked array read requires elaborated SimDesign".to_string())
    })?;
    let decl = design
        .array(array)
        .ok_or_else(|| SimError::Runtime(format!("invalid array id {}", array.0)))?;

    let mut idx_vals: Option<Vec<i128>> = Some(Vec::with_capacity(indices.len()));
    for idx_expr in indices {
        let val = eval_expr_core(idx_expr, locals, rt, depth)?;
        if let (Some(vec), Some(n)) = (&mut idx_vals, val.to_i128()) {
            vec.push(n);
        } else {
            idx_vals = None;
        }
    }

    let Some(flat) = idx_vals.and_then(|v| decl.flat_index(&v)) else {
        // IEEE 1800-2023 §7.4.6: out-of-bounds or X/Z index returns 'x (4-state) or '0 (2-state).
        return Ok(default_logic4(
            decl.elem_width,
            decl.signed,
            decl.four_state,
        ));
    };

    if let Some(v) = rt.sink.array_overlay().get(&(array.0, flat)) {
        return Ok(v.clone().with_signed(decl.signed));
    }

    rt.state
        .read_array_elem(array.0, flat)
        .map(|v| v.with_signed(decl.signed))
        .ok_or_else(|| {
            SimError::Runtime(format!(
                "array {} flat index {} out of StateBuffer bounds",
                array.0, flat
            ))
        })
}

fn read_lhs_value(
    target: &LhsTarget,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<Logic4> {
    match target {
        LhsTarget::Signal(sig) => {
            if let Some(v) = rt.sink.signal_overlay().get(&sig.0) {
                rt.state
                    .blend_forced(sig.0 as usize, v)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))
            } else {
                rt.state
                    .read(sig.0 as usize)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))
            }
        }
        LhsTarget::SignalSlice { sig, lo, width } => {
            let base = if let Some(v) = rt.sink.signal_overlay().get(&sig.0) {
                rt.state
                    .blend_forced(sig.0 as usize, v)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?
            } else {
                rt.state
                    .read(sig.0 as usize)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?
            };
            Ok(base.slice(*lo, *width))
        }
        LhsTarget::Local(slot) => locals
            .get(slot)
            .cloned()
            .ok_or_else(|| SimError::Runtime(format!("uninitialized local slot {}", slot.0))),
        LhsTarget::LocalSlice {
            slot, lo, width, ..
        } => {
            let base = locals
                .get(slot)
                .ok_or_else(|| SimError::Runtime(format!("uninitialized local slot {}", slot.0)))?;
            Ok(base.slice(*lo, *width))
        }
        LhsTarget::ArrayElem {
            array,
            indices,
            slice,
        } => {
            let elem = eval_array_read(*array, indices, locals, rt, depth)?;
            Ok(match slice {
                Some((lo, width)) => elem.slice(*lo, *width),
                None => elem,
            })
        }
        LhsTarget::Concat(parts) => {
            let mut vals = Vec::with_capacity(parts.len());
            for p in parts {
                vals.push(read_lhs_value(p, locals, rt, depth)?);
            }
            Ok(Logic4::concat(&vals))
        }
        _ => Err(SimError::Runtime(
            "dynamic HVL LHS read requires behavioral kernel evaluation".to_string(),
        )),
    }
}

fn write_lhs_in_rt(
    lhs: &LhsTarget,
    rhs: &Logic4,
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<()> {
    match lhs {
        LhsTarget::Signal(sig) => {
            let lay = rt
                .state
                .layout(sig.0 as usize)
                .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
            let v = coerce_logic4(rhs, lay.width, lay.signed, lay.four_state);
            rt.record_signal(*sig, v);
            Ok(())
        }
        LhsTarget::SignalSlice { sig, lo, width } => {
            let is_net = rt
                .design
                .and_then(|d| d.signal(*sig))
                .is_some_and(|s| s.net_kind.is_some());
            let mut cur = if let Some(v) = rt.sink.signal_overlay().get(&sig.0) {
                v.clone()
            } else if is_net {
                let lay = rt
                    .state
                    .layout(sig.0 as usize)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
                Logic4::all_z(lay.width, lay.signed)
            } else {
                rt.state
                    .read_driven(sig.0 as usize)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?
            };
            cur.write_slice(*lo, *width, rhs);
            let four_state = rt.design.and_then(|d| d.signal(*sig)).map_or_else(
                || {
                    rt.state
                        .layout(sig.0 as usize)
                        .is_some_and(|l| l.four_state)
                },
                |s| s.four_state,
            );
            if !is_net && !four_state {
                cur = cur.to_two_state();
            }
            if is_net {
                rt.record_signal(*sig, cur);
            } else {
                let mut slice_val = rhs.resize(*width, false);
                if !four_state {
                    slice_val = slice_val.to_two_state();
                }
                rt.record_signal_slice(*sig, *lo, *width, cur, slice_val);
            }
            Ok(())
        }
        LhsTarget::Local(slot) => {
            let four_state = rt.design.is_none_or(|d| d.local_four_state(*slot));
            let mut updated = if let Some(prev) = locals.get(slot) {
                rhs.resize(prev.width(), rhs.is_signed())
                    .with_signed(prev.is_signed())
            } else {
                rhs.clone()
            };
            if !four_state {
                updated = updated.to_two_state();
            }
            locals.insert(*slot, updated);
            Ok(())
        }
        LhsTarget::LocalSlice {
            slot,
            lo,
            width,
            four_state,
        } => {
            let cur = locals
                .get_mut(slot)
                .ok_or_else(|| SimError::Runtime(format!("uninitialized local slot {}", slot.0)))?;
            cur.write_slice(*lo, *width, rhs);
            if !*four_state {
                *cur = cur.to_two_state();
            }
            Ok(())
        }
        LhsTarget::ArrayElem {
            array,
            indices,
            slice,
        } => {
            let design = rt.design.ok_or_else(|| {
                SimError::Runtime("unpacked array write requires elaborated SimDesign".to_string())
            })?;
            let decl = design
                .array(*array)
                .ok_or_else(|| SimError::Runtime(format!("invalid array id {}", array.0)))?;
            let mut idx_vals: Option<Vec<i128>> = Some(Vec::with_capacity(indices.len()));
            for idx_expr in indices {
                let val = eval_expr_core(idx_expr, locals, rt, depth)?;
                if let (Some(vec), Some(n)) = (&mut idx_vals, val.to_i128()) {
                    vec.push(n);
                } else {
                    idx_vals = None;
                }
            }
            let Some(flat) = idx_vals.and_then(|v| decl.flat_index(&v)) else {
                // IEEE 1800-2023 §7.4.6: OOB or X/Z index write is silently ignored.
                return Ok(());
            };
            if let Some((lo, width)) = *slice {
                let mut cur = if let Some(v) = rt.sink.array_overlay().get(&(array.0, flat)) {
                    v.clone()
                } else {
                    let Some(v) = rt.state.read_array_elem(array.0, flat) else {
                        return Ok(());
                    };
                    v
                };
                cur.write_slice(lo, width, rhs);
                let mut coerced = cur.with_signed(decl.signed);
                if !decl.four_state {
                    coerced = coerced.to_two_state();
                }
                let mut slice_val = rhs.resize(width, false);
                if !decl.four_state {
                    slice_val = slice_val.to_two_state();
                }
                rt.sink
                    .record_array_slice(*array, flat, lo, width, coerced, slice_val);
            } else {
                let elem_val = coerce_logic4(rhs, decl.elem_width, decl.signed, decl.four_state);
                rt.sink.record_array(*array, flat, elem_val);
            }
            Ok(())
        }
        LhsTarget::Concat(parts) => {
            let mut widths = Vec::with_capacity(parts.len());
            for p in parts {
                widths.push(lhs_width_with_design(p, rt.design, rt.state, locals)?);
            }
            let total: u32 = widths.iter().sum();
            let wide = rhs.resize(total.max(1), false);
            let mut bit_cursor = total;
            for (part, w) in parts.iter().zip(widths) {
                bit_cursor -= w;
                let slice = wide.slice(bit_cursor, w);
                write_lhs_in_rt(part, &slice, locals, rt, depth)?;
            }
            Ok(())
        }
        _ => Err(SimError::Runtime(
            "dynamic HVL LHS write requires behavioral kernel evaluation".to_string(),
        )),
    }
}

fn save_sub_static_locals(
    decl: &crate::ir::SubroutineDecl,
    locals: &BTreeMap<LocalSlot, Logic4>,
    store: &mut StaticStore<'_>,
) {
    if !decl.is_automatic {
        store.save_locals(decl.id, locals.clone());
    } else if !decl.static_locals.is_empty() {
        let mut filtered = BTreeMap::new();
        for &(slot, _, _, _) in &decl.static_locals {
            if let Some(v) = locals.get(&slot) {
                filtered.insert(slot, v.clone());
            }
        }
        store.save_locals(decl.id, filtered);
    }
}

fn eval_subroutine_call(
    sub: SubroutineId,
    args: &[crate::ir::CallArg],
    caller_locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<Logic4> {
    if depth >= MAX_CALL_DEPTH {
        return Err(SimError::Runtime(format!(
            "function call recursion depth exceeded {MAX_CALL_DEPTH}"
        )));
    }
    let design = rt.design.ok_or_else(|| {
        SimError::Runtime("subroutine call requires elaborated SimDesign".to_string())
    })?;
    let decl = design
        .subroutine(sub)
        .ok_or_else(|| SimError::Runtime(format!("invalid subroutine id {}", sub.0)))?;
    if decl.is_task {
        return Err(SimError::Runtime(format!(
            "cannot call task '{}' in combinational/expression context",
            decl.name
        )));
    }

    // Evaluate `input`/`inout`/`ref` arguments in the caller frame before entering callee.
    let mut in_vals = Vec::with_capacity(decl.params.len());
    for (param, arg) in decl.params.iter().zip(args.iter()) {
        if matches!(param.dir, ParamDir::Input | ParamDir::Inout | ParamDir::Ref) {
            let raw = if let Some(expr) = &arg.expr {
                eval_expr_core(expr, caller_locals, rt, depth)?
            } else if let Some(target) = &arg.target {
                read_lhs_value(target, caller_locals, rt, depth)?
            } else {
                default_logic4(param.width, param.signed, param.four_state)
            };
            in_vals.push(Some(coerce_logic4(
                &raw,
                param.width,
                param.signed,
                param.four_state,
            )));
        } else {
            in_vals.push(None);
        }
    }

    // Flush any pending writes to the caller's static frame before entering callee.
    if let Some(cs) = rt.caller_static_sub {
        if let Some(cs_decl) = design.subroutine(cs) {
            save_sub_static_locals(cs_decl, caller_locals, &mut rt.static_store);
        }
    }

    // Build callee local frame (`automatic` fresh vs `static` persistent, with per-slot `static_locals`).
    let mut sub_locals = if decl.is_automatic {
        let mut map = BTreeMap::new();
        if !decl.static_locals.is_empty() {
            let saved = rt.static_store.get_locals(sub);
            for &(slot, w, s, fs) in &decl.static_locals {
                let val = saved
                    .and_then(|m| m.get(&slot))
                    .cloned()
                    .unwrap_or_else(|| default_logic4(w, s, fs));
                map.insert(slot, val);
            }
        }
        map
    } else {
        rt.static_store.get_locals(sub).cloned().unwrap_or_default()
    };

    if let Some(rs) = decl.ret_slot {
        sub_locals.entry(rs).or_insert_with(|| {
            default_logic4(decl.ret_width, decl.ret_signed, decl.ret_four_state)
        });
    }
    if !decl.is_automatic {
        for &(slot, w, s, fs) in &decl.static_locals {
            sub_locals
                .entry(slot)
                .or_insert_with(|| default_logic4(w, s, fs));
        }
    }
    for (param, val_opt) in decl.params.iter().zip(in_vals) {
        match val_opt {
            Some(v) => {
                sub_locals.insert(param.slot, v);
            }
            None => {
                if decl.is_automatic {
                    sub_locals.insert(
                        param.slot,
                        default_logic4(param.width, param.signed, param.four_state),
                    );
                } else {
                    sub_locals.entry(param.slot).or_insert_with(|| {
                        default_logic4(param.width, param.signed, param.four_state)
                    });
                }
            }
        }
    }

    let fn_entry = rt.attr.state().map(|a| (a.current_stmt, a.branches.len()));
    let prev_caller_sub = rt.caller_static_sub;
    rt.caller_static_sub = if !decl.is_automatic || !decl.static_locals.is_empty() {
        Some(decl.id)
    } else {
        None
    };
    let flow_res = exec_func_stmt(
        &decl.body,
        decl.id,
        decl.is_automatic,
        &decl.static_locals,
        &mut sub_locals,
        rt,
        depth + 1,
    );
    rt.caller_static_sub = prev_caller_sub;
    if let (Some((saved_stmt, mark)), Some(a)) = (fn_entry, rt.attr.state_mut()) {
        a.branches.truncate(mark);
        a.current_stmt = saved_stmt;
    }
    let flow = flow_res?;

    let raw_ret = match flow {
        FuncFlow::Return(Some(v)) => v,
        FuncFlow::Return(None) | FuncFlow::Continue => {
            if let Some(rs) = decl.ret_slot {
                sub_locals.get(&rs).cloned().unwrap_or_else(|| {
                    default_logic4(decl.ret_width, decl.ret_signed, decl.ret_four_state)
                })
            } else {
                default_logic4(decl.ret_width, decl.ret_signed, decl.ret_four_state)
            }
        }
    };
    let ret = coerce_logic4(
        &raw_ret,
        decl.ret_width,
        decl.ret_signed,
        decl.ret_four_state,
    );

    save_sub_static_locals(decl, &sub_locals, &mut rt.static_store);

    // Refresh static caller frame BEFORE writebacks (retaining mutual-recursion side effects)
    // and flush AFTER writebacks so output/inout/ref writes are never clobbered.
    if let Some(cs) = rt.caller_static_sub {
        if let Some(updated) = rt.static_store.get_locals(cs) {
            if let Some(cs_decl) = design.subroutine(cs) {
                if cs_decl.is_automatic {
                    for &(slot, _, _, _) in &cs_decl.static_locals {
                        if let Some(v) = updated.get(&slot) {
                            caller_locals.insert(slot, v.clone());
                        }
                    }
                } else {
                    for (k, v) in updated {
                        caller_locals.insert(*k, v.clone());
                    }
                }
            }
        }
    }

    // Write back `output`/`inout`/`ref` parameters into the caller frame.
    for (param, arg) in decl.params.iter().zip(args.iter()) {
        if matches!(
            param.dir,
            ParamDir::Output | ParamDir::Inout | ParamDir::Ref
        ) {
            if let Some(target) = &arg.target {
                let wb_val = sub_locals
                    .get(&param.slot)
                    .cloned()
                    .unwrap_or_else(|| default_logic4(param.width, param.signed, param.four_state));
                write_lhs_in_rt(target, &wb_val, caller_locals, rt, depth)?;
            }
        }
    }

    if let Some(cs) = rt.caller_static_sub {
        if let Some(cs_decl) = design.subroutine(cs) {
            save_sub_static_locals(cs_decl, caller_locals, &mut rt.static_store);
        }
    }

    Ok(ret)
}

fn exec_func_stmt(
    stmt: &Stmt,
    sub: SubroutineId,
    is_automatic: bool,
    static_locals: &[(LocalSlot, u32, bool, bool)],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<FuncFlow> {
    match stmt {
        Stmt::Noop => Ok(FuncFlow::Continue),
        Stmt::Block(stmts) => {
            for s in stmts {
                let flow = exec_func_stmt(s, sub, is_automatic, static_locals, locals, rt, depth)?;
                if matches!(flow, FuncFlow::Return(_)) {
                    return Ok(flow);
                }
            }
            Ok(FuncFlow::Continue)
        }
        Stmt::LocalDecl {
            slot,
            width,
            signed,
            four_state,
            init,
        } => exec_func_local_decl(
            *slot,
            *width,
            *signed,
            *four_state,
            init.as_ref(),
            sub,
            is_automatic,
            static_locals,
            locals,
            rt,
            depth,
        ),
        Stmt::Assign { lhs, rhs, .. } => {
            let mark = rt.attr.state().map(|a| a.branches.len());
            let val = eval_expr_core(rhs, locals, rt, depth)?;
            let res = write_lhs_in_rt(lhs, &val, locals, rt, depth);
            if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
                a.branches.truncate(m);
            }
            res?;
            Ok(FuncFlow::Continue)
        }
        Stmt::If {
            cond,
            then_branch,
            else_branch,
        } => {
            let mark = rt.attr.state().map(|a| a.branches.len());
            let c = eval_expr_core(cond, locals, rt, depth)?;
            let taken = c.is_truthy();
            if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
                a.branches.truncate(m);
                if taken || else_branch.is_some() {
                    let (loc, condition) = a
                        .current_stmt
                        .and_then(|(id_opt, _)| id_opt)
                        .and_then(|id| rt.design.and_then(|d| d.stmt_meta(id)))
                        .map_or_else(
                            || (StagedLoc::default(), cond.display_compact(rt.design)),
                            |meta| (to_staged_loc(meta.loc), meta.summary.clone()),
                        );
                    a.branches.push(StagedBranch {
                        loc,
                        kind: BranchKind::If.as_u8(),
                        condition,
                        evaluated: c.format_compact(),
                        taken,
                    });
                }
            }
            let res = if taken {
                exec_func_stmt(
                    then_branch,
                    sub,
                    is_automatic,
                    static_locals,
                    locals,
                    rt,
                    depth,
                )
            } else if let Some(eb) = else_branch {
                exec_func_stmt(eb, sub, is_automatic, static_locals, locals, rt, depth)
            } else {
                Ok(FuncFlow::Continue)
            };
            if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
                a.branches.truncate(m);
            }
            res
        }
        Stmt::Case {
            kind,
            expr,
            arms,
            default,
        } => exec_func_case(
            *kind,
            expr,
            arms,
            default.as_deref(),
            sub,
            is_automatic,
            static_locals,
            locals,
            rt,
            depth,
        ),
        Stmt::Repeat { count, body } => exec_func_repeat(
            count,
            body,
            sub,
            is_automatic,
            static_locals,
            locals,
            rt,
            depth,
        ),
        Stmt::While { cond, body } => exec_func_while(
            cond,
            body,
            sub,
            is_automatic,
            static_locals,
            locals,
            rt,
            depth,
        ),
        Stmt::For {
            init,
            cond,
            step,
            body,
        } => exec_func_for(
            init.as_deref(),
            cond.as_ref(),
            step.as_deref(),
            body,
            sub,
            is_automatic,
            static_locals,
            locals,
            rt,
            depth,
        ),
        Stmt::Return(opt_expr) => {
            let val = if let Some(expr) = opt_expr {
                Some(eval_expr_core(expr, locals, rt, depth)?)
            } else {
                None
            };
            Ok(FuncFlow::Return(val))
        }
        Stmt::Call {
            sub: callee_sub,
            args,
        } => {
            let mark = rt.attr.state().map(|a| a.branches.len());
            let res = exec_func_call(*callee_sub, args, locals, rt, depth);
            if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
                a.branches.truncate(m);
            }
            res
        }
        Stmt::Display { kind, args } => exec_func_display(*kind, args, locals, rt, depth),
        Stmt::Finish | Stmt::Stop | Stmt::DumpFile(_) | Stmt::DumpVars => {
            exec_func_sys_stmt(stmt, rt)
        }
        Stmt::Delay { .. } | Stmt::EventWait { .. } | Stmt::ReadMem { .. } => {
            Err(SimError::Runtime(
                "timing controls and $readmem* are not allowed inside combinational functions"
                    .to_string(),
            ))
        }
        Stmt::HvlLocalDecl { .. }
        | Stmt::Fork { .. }
        | Stmt::WaitFork
        | Stmt::DisableFork
        | Stmt::WaitCond { .. }
        | Stmt::EventTrigger { .. }
        | Stmt::DynamicEventWait { .. }
        | Stmt::MethodCall { .. }
        | Stmt::VifMethodCall { .. }
        | Stmt::DpiCall { .. }
        | Stmt::BuiltinStmt { .. }
        | Stmt::CastStmt { .. }
        | Stmt::Sformat { .. }
        | Stmt::Foreach { .. }
        | Stmt::DoWhile { .. }
        | Stmt::Break
        | Stmt::Continue
        | Stmt::CycleDelay { .. } => Err(SimError::Runtime(
            "dynamic HVL statement requires behavioral kernel evaluation".to_string(),
        )),
        Stmt::Meta { id, inner } => {
            if let Some(a) = rt.attr.state_mut() {
                let prev_stmt = a.current_stmt;
                let mark = a.branches.len();
                let loc = rt.design.and_then(|d| d.stmt_meta(*id).map(|m| m.loc));
                a.current_stmt = Some((Some(*id), loc));
                let res =
                    exec_func_stmt(inner, sub, is_automatic, static_locals, locals, rt, depth);
                if let Some(a_after) = rt.attr.state_mut() {
                    a_after.branches.truncate(mark);
                    a_after.current_stmt = prev_stmt;
                }
                res
            } else {
                exec_func_stmt(inner, sub, is_automatic, static_locals, locals, rt, depth)
            }
        }
    }
}

#[inline(never)]
#[allow(clippy::too_many_arguments)]
fn exec_func_local_decl(
    slot: LocalSlot,
    width: u32,
    signed: bool,
    four_state: bool,
    init: Option<&SimExpr>,
    sub: SubroutineId,
    _is_automatic: bool,
    static_locals: &[(LocalSlot, u32, bool, bool)],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<FuncFlow> {
    if static_locals.iter().any(|&(s, _, _, _)| s == slot) {
        let first_init = rt.static_store.mark_inited(sub, slot);
        if !first_init && locals.contains_key(&slot) {
            return Ok(FuncFlow::Continue);
        }
    }
    let val = if let Some(expr) = init {
        let raw = eval_expr_core(expr, locals, rt, depth)?;
        coerce_logic4(&raw, width, signed, four_state)
    } else {
        default_logic4(width, signed, four_state)
    };
    locals.insert(slot, val);
    Ok(FuncFlow::Continue)
}

#[inline(never)]
#[allow(clippy::too_many_arguments)]
fn exec_func_case(
    kind: CaseKind,
    expr: &SimExpr,
    arms: &[(Vec<SimExpr>, Stmt)],
    default: Option<&Stmt>,
    sub: SubroutineId,
    is_automatic: bool,
    static_locals: &[(LocalSlot, u32, bool, bool)],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<FuncFlow> {
    let mark = rt.attr.state().map(|a| a.branches.len());
    let disc = match eval_expr_core(expr, locals, rt, depth) {
        Ok(v) => v,
        Err(e) => {
            if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
                a.branches.truncate(m);
            }
            return Err(e);
        }
    };
    if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
        a.branches.truncate(m);
    }
    let case_stmt_id = rt
        .attr
        .state()
        .and_then(|a| a.current_stmt.and_then(|(id_opt, _)| id_opt));
    let case_meta = case_stmt_id.and_then(|id| rt.design.and_then(|d| d.stmt_meta(id)));
    let disc_eval = disc.format_compact();

    for (arm_idx, (pats, body)) in arms.iter().enumerate() {
        for pat in pats {
            let pv = match eval_expr_core(pat, locals, rt, depth) {
                Ok(v) => v,
                Err(e) => {
                    if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
                        a.branches.truncate(m);
                    }
                    return Err(e);
                }
            };
            if case_matches(kind, &disc, &pv) {
                if let Some(a) = rt.attr.state_mut() {
                    let (loc, condition) = case_stmt_id
                        .and_then(|cid| rt.design.and_then(|d| d.case_arm_meta(cid, arm_idx)))
                        .map_or_else(
                            || {
                                let cond_str = pats
                                    .iter()
                                    .map(|p| p.display_compact(rt.design))
                                    .collect::<Vec<_>>()
                                    .join(", ");
                                let fallback_loc = case_meta
                                    .map_or(StagedLoc::default(), |cm| to_staged_loc(cm.loc));
                                (fallback_loc, cond_str)
                            },
                            |(l, s)| (to_staged_loc(l), s.to_string()),
                        );
                    a.branches.push(StagedBranch {
                        loc,
                        kind: BranchKind::Case.as_u8(),
                        condition,
                        evaluated: disc_eval,
                        taken: true,
                    });
                }
                let res = exec_func_stmt(body, sub, is_automatic, static_locals, locals, rt, depth);
                if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
                    a.branches.truncate(m);
                }
                return res;
            }
            if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
                a.branches.truncate(m);
            }
        }
    }
    if let Some(def) = default {
        if let Some(a) = rt.attr.state_mut() {
            let def_loc = case_stmt_id
                .and_then(|cid| rt.design.and_then(|d| d.case_default_loc(cid)))
                .map_or_else(
                    || case_meta.map_or(StagedLoc::default(), |cm| to_staged_loc(cm.loc)),
                    to_staged_loc,
                );
            a.branches.push(StagedBranch {
                loc: def_loc,
                kind: BranchKind::Case.as_u8(),
                condition: "default".to_string(),
                evaluated: disc_eval,
                taken: true,
            });
        }
        let res = exec_func_stmt(def, sub, is_automatic, static_locals, locals, rt, depth);
        if let (Some(m), Some(a)) = (mark, rt.attr.state_mut()) {
            a.branches.truncate(m);
        }
        res
    } else {
        Ok(FuncFlow::Continue)
    }
}

#[inline(never)]
#[allow(clippy::too_many_arguments)]
fn exec_func_repeat(
    count: &SimExpr,
    body: &Stmt,
    sub: SubroutineId,
    is_automatic: bool,
    static_locals: &[(LocalSlot, u32, bool, bool)],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<FuncFlow> {
    let cv = eval_expr_core(count, locals, rt, depth)?;
    let n = cv.to_i128().unwrap_or(0).max(0) as usize;
    for _ in 0..n {
        let flow = exec_func_stmt(body, sub, is_automatic, static_locals, locals, rt, depth)?;
        if matches!(flow, FuncFlow::Return(_)) {
            return Ok(flow);
        }
    }
    Ok(FuncFlow::Continue)
}

#[inline(never)]
#[allow(clippy::too_many_arguments)]
fn exec_func_while(
    cond: &SimExpr,
    body: &Stmt,
    sub: SubroutineId,
    is_automatic: bool,
    static_locals: &[(LocalSlot, u32, bool, bool)],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<FuncFlow> {
    let mut guard = 0u32;
    while eval_expr_core(cond, locals, rt, depth)?.is_truthy() {
        guard += 1;
        if guard > MAX_LOOP_ITERS {
            return Err(SimError::Runtime(
                "function while loop exceeded iteration limit".to_string(),
            ));
        }
        let flow = exec_func_stmt(body, sub, is_automatic, static_locals, locals, rt, depth)?;
        if matches!(flow, FuncFlow::Return(_)) {
            return Ok(flow);
        }
    }
    Ok(FuncFlow::Continue)
}

#[inline(never)]
#[allow(clippy::too_many_arguments)]
fn exec_func_for(
    init: Option<&Stmt>,
    cond: Option<&SimExpr>,
    step: Option<&Stmt>,
    body: &Stmt,
    sub: SubroutineId,
    is_automatic: bool,
    static_locals: &[(LocalSlot, u32, bool, bool)],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<FuncFlow> {
    if let Some(i) = init {
        let flow = exec_func_stmt(i, sub, is_automatic, static_locals, locals, rt, depth)?;
        if matches!(flow, FuncFlow::Return(_)) {
            return Ok(flow);
        }
    }
    let mut guard = 0u32;
    loop {
        if let Some(c) = cond {
            if !eval_expr_core(c, locals, rt, depth)?.is_truthy() {
                break;
            }
        }
        guard += 1;
        if guard > MAX_LOOP_ITERS {
            return Err(SimError::Runtime(
                "function for loop exceeded iteration limit".to_string(),
            ));
        }
        let flow = exec_func_stmt(body, sub, is_automatic, static_locals, locals, rt, depth)?;
        if matches!(flow, FuncFlow::Return(_)) {
            return Ok(flow);
        }
        if let Some(st) = step {
            let sflow = exec_func_stmt(st, sub, is_automatic, static_locals, locals, rt, depth)?;
            if matches!(sflow, FuncFlow::Return(_)) {
                return Ok(sflow);
            }
        }
    }
    Ok(FuncFlow::Continue)
}

#[inline(never)]
fn exec_func_call(
    callee_sub: SubroutineId,
    args: &[crate::ir::CallArg],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<FuncFlow> {
    let _ = eval_subroutine_call(callee_sub, args, locals, rt, depth)?;
    Ok(FuncFlow::Continue)
}

#[inline(never)]
fn exec_func_display(
    kind: DisplayKind,
    args: &[FormatArg],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<FuncFlow> {
    if !rt.sink.allow_behavioral() {
        return Err(SimError::Runtime(
            "system display task is not allowed inside dataflow/read-only function evaluation"
                .to_string(),
        ));
    }
    match kind {
        DisplayKind::Display => {
            let line = format_display_rt(args, locals, rt, depth)?;
            if let WriteSink::Behavioral { effects, .. } = &mut rt.sink {
                effects.stdout_ops.push((true, line));
            }
        }
        DisplayKind::Write => {
            let line = format_display_rt(args, locals, rt, depth)?;
            if let WriteSink::Behavioral { effects, .. } = &mut rt.sink {
                effects.stdout_ops.push((false, line));
            }
        }
        DisplayKind::Strobe => {
            let captured = locals.clone();
            if let WriteSink::Behavioral { effects, .. } = &mut rt.sink {
                effects.strobes.push((args.to_vec(), captured));
            }
        }
    }
    Ok(FuncFlow::Continue)
}

#[inline(never)]
fn exec_func_sys_stmt(stmt: &Stmt, rt: &mut EvalRuntime<'_, '_>) -> SimResult<FuncFlow> {
    if !rt.sink.allow_behavioral() {
        return Err(SimError::Runtime(
            "behavioral system task is not allowed inside dataflow/read-only function evaluation"
                .to_string(),
        ));
    }
    match stmt {
        Stmt::Finish => {
            if let WriteSink::Behavioral { effects, .. } = &mut rt.sink {
                effects.finish = true;
            }
            Ok(FuncFlow::Return(None))
        }
        Stmt::Stop => {
            if let WriteSink::Behavioral { effects, .. } = &mut rt.sink {
                effects.stop = true;
            }
            Ok(FuncFlow::Return(None))
        }
        Stmt::DumpFile(path) => {
            if let WriteSink::Behavioral { effects, .. } = &mut rt.sink {
                effects.dumpfile = Some(path.clone());
            }
            Ok(FuncFlow::Continue)
        }
        Stmt::DumpVars => {
            if let WriteSink::Behavioral { effects, .. } = &mut rt.sink {
                effects.dumpvars = true;
            }
            Ok(FuncFlow::Continue)
        }
        _ => Ok(FuncFlow::Continue),
    }
}

fn format_display_rt(
    args: &[FormatArg],
    locals: &mut BTreeMap<LocalSlot, Logic4>,
    rt: &mut EvalRuntime<'_, '_>,
    depth: usize,
) -> SimResult<String> {
    let mut out = String::new();
    let mut i = 0;
    while i < args.len() {
        match &args[i] {
            FormatArg::Literal(fmt_str) => {
                i += 1;
                let mut chars = fmt_str.chars().peekable();
                while let Some(c) = chars.next() {
                    if c != '%' {
                        out.push(c);
                        continue;
                    }
                    if chars.peek() == Some(&'%') {
                        chars.next();
                        out.push('%');
                        continue;
                    }
                    // Consume optional width/zero specifier (e.g. `%0d`, `%0t`, `%04h`).
                    let mut min_width = String::new();
                    while let Some(&d) = chars.peek() {
                        if d.is_ascii_digit() {
                            min_width.push(d);
                            chars.next();
                        } else {
                            break;
                        }
                    }
                    let spec = chars.next().unwrap_or('d');
                    let Some(val_arg) = args.get(i) else {
                        continue;
                    };
                    i += 1;
                    let val = match val_arg {
                        FormatArg::Expr(e) => eval_expr_core(e, locals, rt, depth)?,
                        FormatArg::Literal(s) => {
                            out.push_str(s);
                            continue;
                        }
                    };
                    let mut formatted = match spec.to_ascii_lowercase() {
                        'b' => val.format_bin(),
                        'h' | 'x' => val.format_hex(),
                        't' => val
                            .to_u64()
                            .map_or_else(|| val.format_dec(), |t| t.to_string()),
                        _ => val.format_dec(),
                    };
                    // IEEE 1800-2023 §21.2.1.3: `%0h`/`%0b` prints minimum width (no leading zeros).
                    if min_width == "0" && matches!(spec.to_ascii_lowercase(), 'b' | 'h' | 'x') {
                        let trimmed = formatted.trim_start_matches('0');
                        formatted = if trimmed.is_empty() {
                            "0".to_string()
                        } else {
                            trimmed.to_string()
                        };
                    } else if let Ok(pad) = min_width.parse::<usize>() {
                        if pad > formatted.len() {
                            let fill = if min_width.starts_with('0') { '0' } else { ' ' };
                            for _ in 0..(pad - formatted.len()) {
                                out.push(fill);
                            }
                        }
                    }
                    out.push_str(&formatted);
                }
            }
            FormatArg::Expr(e) => {
                let v = eval_expr_core(e, locals, rt, depth)?;
                out.push_str(&v.format_dec());
                i += 1;
            }
        }
    }
    Ok(out)
}

/// Scratchpad context for evaluating one pure dataflow process into a [`PartitionWriteLog`].
pub struct DataflowCtx<'a> {
    /// Elaborated design metadata (signals, arrays, subroutines).
    pub design: &'a SimDesign,
    /// Active process ID.
    pub proc_id: ProcessId,
    /// Immutable snapshot of design signal values.
    pub state: &'a StateBuffer,
    /// Current simulation timestamp.
    pub current_time: u64,
    /// Procedural local variable bindings.
    pub locals: BTreeMap<LocalSlot, Logic4>,
    /// Intra-process signal write overlay so later statements read earlier blocking writes.
    pub overlay: BTreeMap<u32, Logic4>,
    /// Intra-process unpacked-array write overlay so later reads see earlier element writes.
    pub array_overlay: BTreeMap<(u32, usize), Logic4>,
    /// Process-local storage for `!is_automatic` subroutine static locals (race-free under `CpuParallel`).
    pub static_locals: BTreeMap<SubroutineId, BTreeMap<LocalSlot, Logic4>>,
    /// Tracks once-only initialization of static locals within this process evaluation.
    pub static_inited: BTreeMap<SubroutineId, BTreeSet<LocalSlot>>,
    /// Monotonic write sequence number within this process.
    pub seq: u32,
    /// Destination partition write log.
    pub log: &'a mut PartitionWriteLog,
    /// Enables runtime write and branch provenance collection when `true`.
    pub collect_attribution: bool,
    attr: AttrState,
}

fn eval_dataflow_expr(ctx: &mut DataflowCtx<'_>, expr: &SimExpr) -> SimResult<Logic4> {
    let mut rt = EvalRuntime {
        design: Some(ctx.design),
        state: ctx.state,
        current_time: ctx.current_time,
        caller_static_sub: None,
        static_store: StaticStore::MapMut {
            locals: &mut ctx.static_locals,
            inited: &mut ctx.static_inited,
        },
        sink: WriteSink::Dataflow {
            proc_id: ctx.proc_id,
            seq: &mut ctx.seq,
            log: ctx.log,
            signal_overlay: &mut ctx.overlay,
            array_overlay: &mut ctx.array_overlay,
        },
        attr: if ctx.collect_attribution {
            AttrTrack::Borrowed(&mut ctx.attr)
        } else {
            AttrTrack::None
        },
    };
    eval_expr_core(expr, &mut ctx.locals, &mut rt, 0)
}

/// Evaluates a pure dataflow statement (`ContinuousAssign` / `AlwaysComb`) into `ctx.log`.
pub fn eval_dataflow_stmt(ctx: &mut DataflowCtx<'_>, stmt: &Stmt) -> SimResult<()> {
    match stmt {
        Stmt::Noop => Ok(()),
        Stmt::Meta { id, inner } => {
            if !ctx.collect_attribution {
                return eval_dataflow_stmt(ctx, inner);
            }
            let prev_stmt = ctx.attr.current_stmt;
            let mark = ctx.attr.branches.len();
            let loc = ctx.design.stmt_meta(*id).map(|m| m.loc);
            ctx.attr.current_stmt = Some((Some(*id), loc));
            let res = eval_dataflow_stmt(ctx, inner);
            ctx.attr.branches.truncate(mark);
            ctx.attr.current_stmt = prev_stmt;
            res
        }
        Stmt::Block(stmts) => {
            for s in stmts {
                eval_dataflow_stmt(ctx, s)?;
            }
            Ok(())
        }
        Stmt::LocalDecl {
            slot,
            width,
            signed,
            four_state,
            init,
        } => {
            let val = if let Some(expr) = init {
                let raw = eval_dataflow_expr(ctx, expr)?;
                coerce_logic4(&raw, *width, *signed, *four_state)
            } else {
                default_logic4(*width, *signed, *four_state)
            };
            ctx.locals.insert(*slot, val);
            Ok(())
        }
        Stmt::Assign { lhs, rhs, .. } => {
            if !ctx.collect_attribution {
                let val = eval_dataflow_expr(ctx, rhs)?;
                return stage_lhs_write(ctx, lhs, &val);
            }
            let mark = ctx.attr.branches.len();
            let val = eval_dataflow_expr(ctx, rhs)?;
            let res = stage_lhs_write(ctx, lhs, &val);
            ctx.attr.branches.truncate(mark);
            res
        }
        Stmt::If {
            cond,
            then_branch,
            else_branch,
        } => {
            if !ctx.collect_attribution {
                let c = eval_dataflow_expr(ctx, cond)?;
                return if c.is_truthy() {
                    eval_dataflow_stmt(ctx, then_branch)
                } else if let Some(eb) = else_branch {
                    eval_dataflow_stmt(ctx, eb)
                } else {
                    Ok(())
                };
            }
            let mark = ctx.attr.branches.len();
            let c = eval_dataflow_expr(ctx, cond)?;
            ctx.attr.branches.truncate(mark);
            let taken = c.is_truthy();
            let res = if taken || else_branch.is_some() {
                let (loc, condition) = ctx
                    .attr
                    .current_stmt
                    .and_then(|(id_opt, _)| id_opt)
                    .and_then(|id| ctx.design.stmt_meta(id))
                    .map_or_else(
                        || (StagedLoc::default(), cond.display_compact(Some(ctx.design))),
                        |m| (to_staged_loc(m.loc), m.summary.clone()),
                    );
                ctx.attr.branches.push(StagedBranch {
                    loc,
                    kind: BranchKind::If.as_u8(),
                    condition,
                    evaluated: c.format_compact(),
                    taken,
                });
                if taken {
                    eval_dataflow_stmt(ctx, then_branch)
                } else if let Some(eb) = else_branch {
                    eval_dataflow_stmt(ctx, eb)
                } else {
                    Ok(())
                }
            } else {
                Ok(())
            };
            ctx.attr.branches.truncate(mark);
            res
        }
        Stmt::Case {
            kind,
            expr,
            arms,
            default,
        } => {
            if !ctx.collect_attribution {
                let disc = eval_dataflow_expr(ctx, expr)?;
                for (pats, body) in arms {
                    for pat in pats {
                        let pv = eval_dataflow_expr(ctx, pat)?;
                        if case_matches(*kind, &disc, &pv) {
                            return eval_dataflow_stmt(ctx, body);
                        }
                    }
                }
                if let Some(def) = default {
                    eval_dataflow_stmt(ctx, def)?;
                }
                return Ok(());
            }
            let mark = ctx.attr.branches.len();
            let disc = match eval_dataflow_expr(ctx, expr) {
                Ok(v) => v,
                Err(e) => {
                    ctx.attr.branches.truncate(mark);
                    return Err(e);
                }
            };
            ctx.attr.branches.truncate(mark);
            let case_stmt_id = ctx.attr.current_stmt.and_then(|(id_opt, _)| id_opt);
            let case_meta = case_stmt_id.and_then(|id| ctx.design.stmt_meta(id));
            let disc_eval = disc.format_compact();
            let mut matched = false;
            let mut res = Ok(());
            for (arm_idx, (pats, body)) in arms.iter().enumerate() {
                let mut arm_hit = false;
                for pat in pats {
                    let pv = match eval_dataflow_expr(ctx, pat) {
                        Ok(v) => v,
                        Err(e) => {
                            ctx.attr.branches.truncate(mark);
                            return Err(e);
                        }
                    };
                    if case_matches(*kind, &disc, &pv) {
                        arm_hit = true;
                        break;
                    }
                    ctx.attr.branches.truncate(mark);
                }
                if arm_hit {
                    let (loc, condition) = case_stmt_id
                        .and_then(|cid| ctx.design.case_arm_meta(cid, arm_idx))
                        .map_or_else(
                            || {
                                let cond_str = pats
                                    .iter()
                                    .map(|p| p.display_compact(Some(ctx.design)))
                                    .collect::<Vec<_>>()
                                    .join(", ");
                                let fallback_loc = case_meta
                                    .map_or(StagedLoc::default(), |m| to_staged_loc(m.loc));
                                (fallback_loc, cond_str)
                            },
                            |(l, s)| (to_staged_loc(l), s.to_string()),
                        );
                    ctx.attr.branches.push(StagedBranch {
                        loc,
                        kind: BranchKind::Case.as_u8(),
                        condition,
                        evaluated: disc_eval.clone(),
                        taken: true,
                    });
                    res = eval_dataflow_stmt(ctx, body);
                    matched = true;
                    break;
                }
            }
            if !matched {
                if let Some(def) = default {
                    let def_loc = case_stmt_id
                        .and_then(|cid| ctx.design.case_default_loc(cid))
                        .map_or_else(
                            || case_meta.map_or(StagedLoc::default(), |m| to_staged_loc(m.loc)),
                            to_staged_loc,
                        );
                    ctx.attr.branches.push(StagedBranch {
                        loc: def_loc,
                        kind: BranchKind::Case.as_u8(),
                        condition: "default".to_string(),
                        evaluated: disc_eval,
                        taken: true,
                    });
                    res = eval_dataflow_stmt(ctx, def);
                }
            }
            ctx.attr.branches.truncate(mark);
            res
        }
        Stmt::Repeat { count, body } => {
            let cv = eval_dataflow_expr(ctx, count)?;
            let n = cv.to_i128().unwrap_or(0).max(0) as usize;
            for _ in 0..n {
                eval_dataflow_stmt(ctx, body)?;
            }
            Ok(())
        }
        Stmt::While { cond, body } => {
            let mut guard = 0u32;
            while eval_dataflow_expr(ctx, cond)?.is_truthy() {
                guard += 1;
                if guard > MAX_LOOP_ITERS {
                    return Err(SimError::Runtime(
                        "dataflow while loop exceeded iteration limit".to_string(),
                    ));
                }
                eval_dataflow_stmt(ctx, body)?;
            }
            Ok(())
        }
        Stmt::For {
            init,
            cond,
            step,
            body,
        } => {
            if let Some(i) = init {
                eval_dataflow_stmt(ctx, i)?;
            }
            let mut guard = 0u32;
            loop {
                if let Some(c) = cond {
                    if !eval_dataflow_expr(ctx, c)?.is_truthy() {
                        break;
                    }
                }
                guard += 1;
                if guard > MAX_LOOP_ITERS {
                    return Err(SimError::Runtime(
                        "dataflow for loop exceeded iteration limit".to_string(),
                    ));
                }
                eval_dataflow_stmt(ctx, body)?;
                if let Some(st) = step {
                    eval_dataflow_stmt(ctx, st)?;
                }
            }
            Ok(())
        }
        Stmt::Call { sub, args } => {
            let mark = ctx.attr.branches.len();
            let res = {
                let mut rt = EvalRuntime {
                    design: Some(ctx.design),
                    state: ctx.state,
                    current_time: ctx.current_time,
                    caller_static_sub: None,
                    static_store: StaticStore::MapMut {
                        locals: &mut ctx.static_locals,
                        inited: &mut ctx.static_inited,
                    },
                    sink: WriteSink::Dataflow {
                        proc_id: ctx.proc_id,
                        seq: &mut ctx.seq,
                        log: ctx.log,
                        signal_overlay: &mut ctx.overlay,
                        array_overlay: &mut ctx.array_overlay,
                    },
                    attr: if ctx.collect_attribution {
                        AttrTrack::Borrowed(&mut ctx.attr)
                    } else {
                        AttrTrack::None
                    },
                };
                eval_subroutine_call(*sub, args, &mut ctx.locals, &mut rt, 0).map(|_| ())
            };
            if ctx.collect_attribution {
                ctx.attr.branches.truncate(mark);
            }
            res
        }
        _ => Err(SimError::Runtime(format!(
            "unexpected behavioral statement inside dataflow process {}",
            ctx.proc_id.0
        ))),
    }
}

fn stage_lhs_write(ctx: &mut DataflowCtx<'_>, lhs: &LhsTarget, rhs: &Logic4) -> SimResult<()> {
    let mut rt = EvalRuntime {
        design: Some(ctx.design),
        state: ctx.state,
        current_time: ctx.current_time,
        caller_static_sub: None,
        static_store: StaticStore::MapMut {
            locals: &mut ctx.static_locals,
            inited: &mut ctx.static_inited,
        },
        sink: WriteSink::Dataflow {
            proc_id: ctx.proc_id,
            seq: &mut ctx.seq,
            log: ctx.log,
            signal_overlay: &mut ctx.overlay,
            array_overlay: &mut ctx.array_overlay,
        },
        attr: if ctx.collect_attribution {
            AttrTrack::Borrowed(&mut ctx.attr)
        } else {
            AttrTrack::None
        },
    };
    write_lhs_in_rt(lhs, rhs, &mut ctx.locals, &mut rt, 0)
}

/// Computes the bit width of an [`LhsTarget`].
pub fn lhs_width(
    lhs: &LhsTarget,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
) -> SimResult<u32> {
    lhs_width_with_design(lhs, None, state, locals)
}

/// Computes the bit width of an [`LhsTarget`], consulting `design` when available.
pub fn lhs_width_with_design(
    lhs: &LhsTarget,
    design: Option<&SimDesign>,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
) -> SimResult<u32> {
    match lhs {
        LhsTarget::Signal(sig) => state
            .layout(sig.0 as usize)
            .map(|l| l.width)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0))),
        LhsTarget::SignalSlice { width, .. } | LhsTarget::LocalSlice { width, .. } => Ok(*width),
        LhsTarget::Local(slot) => locals
            .get(slot)
            .map(Logic4::width)
            .ok_or_else(|| SimError::Runtime(format!("unknown local slot {}", slot.0))),
        LhsTarget::ArrayElem {
            slice: Some((_, w)),
            ..
        } => Ok(*w),
        LhsTarget::ArrayElem {
            array, slice: None, ..
        } => {
            if let Some(d) = design {
                d.array(*array)
                    .map(|a| a.elem_width)
                    .ok_or_else(|| SimError::Runtime(format!("invalid array id {}", array.0)))
            } else {
                state
                    .array_layout(array.0)
                    .map(|l| l.elem_width)
                    .ok_or_else(|| SimError::Runtime(format!("invalid array id {}", array.0)))
            }
        }
        LhsTarget::Concat(parts) => {
            let mut sum = 0u32;
            for p in parts {
                sum += lhs_width_with_design(p, design, state, locals)?;
            }
            Ok(sum)
        }
        _ => Ok(32),
    }
}

/// Evaluates IEEE 1800-2023 §12.5 `case` / `casez` / `casex` matching.
#[must_use]
pub fn case_matches(kind: CaseKind, disc: &Logic4, pat: &Logic4) -> bool {
    let w = disc.width().max(pat.width());
    let s = disc.is_signed() && pat.is_signed();
    let a = disc.resize(w, s);
    let b = pat.resize(w, s);
    for i in 0..w {
        let ab = a.bit(i);
        let bb = b.bit(i);
        match kind {
            CaseKind::Case => {
                if ab != bb {
                    return false;
                }
            }
            CaseKind::CaseZ => {
                if ab == Bit4::Z || bb == Bit4::Z {
                    continue;
                }
                if ab != bb {
                    return false;
                }
            }
            CaseKind::CaseX => {
                if matches!(ab, Bit4::X | Bit4::Z) || matches!(bb, Bit4::X | Bit4::Z) {
                    continue;
                }
                if ab != bb {
                    return false;
                }
            }
        }
    }
    true
}

/// Evaluates one static [`Partition`] against an immutable `&StateBuffer`.
pub fn eval_partition(
    design: &SimDesign,
    partition: &Partition,
    active_procs: &[ProcessId],
    state: &StateBuffer,
    current_time: u64,
) -> SimResult<PartitionWriteLog> {
    eval_partition_with_attribution(design, partition, active_procs, state, current_time, false)
}

/// Evaluates one static [`Partition`] against an immutable `&StateBuffer`, optionally
/// recording per-write statement and branch attribution into [`PartitionWriteLog`].
pub fn eval_partition_with_attribution(
    design: &SimDesign,
    partition: &Partition,
    active_procs: &[ProcessId],
    state: &StateBuffer,
    current_time: u64,
    collect_attribution: bool,
) -> SimResult<PartitionWriteLog> {
    let mut log = PartitionWriteLog::new(partition.id.0);
    for &pid in &partition.processes {
        if active_procs.binary_search(&pid).is_err() {
            continue;
        }
        let Some(p) = design.process(pid) else {
            continue;
        };
        let mut ctx = DataflowCtx {
            design,
            proc_id: pid,
            state,
            current_time,
            locals: BTreeMap::new(),
            overlay: BTreeMap::new(),
            array_overlay: BTreeMap::new(),
            static_locals: BTreeMap::new(),
            static_inited: BTreeMap::new(),
            seq: 0,
            log: &mut log,
            collect_attribution,
            attr: AttrState::default(),
        };
        eval_dataflow_stmt(&mut ctx, &p.body)?;
    }
    Ok(log)
}

/// Trait implemented by pluggable dataflow execution backends.
pub trait ExecutionBackend {
    /// Human-readable backend name for diagnostics and benchmarks.
    fn name(&self) -> &'static str;

    /// Evaluates every active partition in `level` against an immutable `state` snapshot
    /// and returns staged write logs in canonical [`crate::ir::PartitionId`] order.
    fn eval_dataflow_level(
        &self,
        design: &SimDesign,
        level: &DataflowLevel,
        active_procs: &[ProcessId],
        state: &StateBuffer,
        current_time: u64,
    ) -> SimResult<Vec<PartitionWriteLog>>;

    /// Evaluates every active partition in `level` with optional write and branch attribution.
    fn eval_dataflow_level_attributed(
        &self,
        design: &SimDesign,
        level: &DataflowLevel,
        active_procs: &[ProcessId],
        state: &StateBuffer,
        current_time: u64,
        _collect_attribution: bool,
    ) -> SimResult<Vec<PartitionWriteLog>> {
        self.eval_dataflow_level(design, level, active_procs, state, current_time)
    }
}

/// Deterministic single-threaded CPU execution backend.
#[derive(Clone, Copy, Debug, Default)]
pub struct CpuScalarBackend;

impl ExecutionBackend for CpuScalarBackend {
    fn name(&self) -> &'static str {
        "cpu-scalar"
    }

    fn eval_dataflow_level(
        &self,
        design: &SimDesign,
        level: &DataflowLevel,
        active_procs: &[ProcessId],
        state: &StateBuffer,
        current_time: u64,
    ) -> SimResult<Vec<PartitionWriteLog>> {
        self.eval_dataflow_level_attributed(design, level, active_procs, state, current_time, false)
    }

    fn eval_dataflow_level_attributed(
        &self,
        design: &SimDesign,
        level: &DataflowLevel,
        active_procs: &[ProcessId],
        state: &StateBuffer,
        current_time: u64,
        collect_attribution: bool,
    ) -> SimResult<Vec<PartitionWriteLog>> {
        let mut logs = Vec::with_capacity(level.partitions.len());
        for part in &level.partitions {
            let log = eval_partition_with_attribution(
                design,
                part,
                active_procs,
                state,
                current_time,
                collect_attribution,
            )?;
            if !log.is_empty() {
                logs.push(log);
            }
        }
        Ok(logs)
    }
}

/// Multi-core CPU execution backend backed by a dedicated `rayon::ThreadPool`.
///
/// Active when compiled with `--features parallel`. Evaluates independent
/// partitions within a [`DataflowLevel`] concurrently across CPU cores (e.g.
/// Apple Silicon M5 Max performance cores) while preserving strict canonical
/// merge order (`PartitionId` ascending).
#[cfg(feature = "parallel")]
pub struct CpuParallelBackend {
    pool: rayon::ThreadPool,
    threshold: usize,
}

#[cfg(feature = "parallel")]
impl std::fmt::Debug for CpuParallelBackend {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("CpuParallelBackend")
            .field("threads", &self.pool.current_num_threads())
            .field("threshold", &self.threshold)
            .finish()
    }
}

#[cfg(feature = "parallel")]
impl CpuParallelBackend {
    /// Builds a [`CpuParallelBackend`] with an optional explicit worker thread count.
    pub fn new(threads: Option<usize>, threshold: usize) -> SimResult<Self> {
        let mut builder = rayon::ThreadPoolBuilder::new();
        if let Some(n) = threads {
            if n == 0 {
                return Err(SimError::InvalidOption(
                    "parallel thread count must be >= 1".to_string(),
                ));
            }
            builder = builder.num_threads(n);
        }
        let pool = builder
            .build()
            .map_err(|e| SimError::Runtime(format!("failed to initialize rayon pool: {e}")))?;
        Ok(Self {
            pool,
            threshold: threshold.max(1),
        })
    }

    /// Number of worker threads in this backend's pool.
    #[must_use]
    pub fn num_threads(&self) -> usize {
        self.pool.current_num_threads()
    }
}

#[cfg(feature = "parallel")]
impl ExecutionBackend for CpuParallelBackend {
    fn name(&self) -> &'static str {
        "cpu-parallel"
    }

    fn eval_dataflow_level(
        &self,
        design: &SimDesign,
        level: &DataflowLevel,
        active_procs: &[ProcessId],
        state: &StateBuffer,
        current_time: u64,
    ) -> SimResult<Vec<PartitionWriteLog>> {
        self.eval_dataflow_level_attributed(design, level, active_procs, state, current_time, false)
    }

    fn eval_dataflow_level_attributed(
        &self,
        design: &SimDesign,
        level: &DataflowLevel,
        active_procs: &[ProcessId],
        state: &StateBuffer,
        current_time: u64,
        collect_attribution: bool,
    ) -> SimResult<Vec<PartitionWriteLog>> {
        use rayon::prelude::*;

        let ready_parts: Vec<&Partition> = level
            .partitions
            .iter()
            .filter(|part| {
                part.processes
                    .iter()
                    .any(|pid| active_procs.binary_search(pid).is_ok())
            })
            .collect();

        if ready_parts.len() < self.threshold {
            return CpuScalarBackend.eval_dataflow_level_attributed(
                design,
                level,
                active_procs,
                state,
                current_time,
                collect_attribution,
            );
        }

        let results: Vec<SimResult<PartitionWriteLog>> = self.pool.install(|| {
            ready_parts
                .into_par_iter()
                .map(|part| {
                    eval_partition_with_attribution(
                        design,
                        part,
                        active_procs,
                        state,
                        current_time,
                        collect_attribution,
                    )
                })
                .collect()
        });

        // `rayon::IndexedParallelIterator::collect` preserves input order, which is
        // already canonical `PartitionId` ascending order.
        let mut logs = Vec::with_capacity(results.len());
        for res in results {
            let log = res?;
            if !log.is_empty() {
                logs.push(log);
            }
        }
        logs.sort_by_key(|l| crate::ir::PartitionId(l.partition_id));
        Ok(logs)
    }
}

/// Instantiates the concrete [`ExecutionBackend`] requested by `config`.
pub fn build_backend(config: &ExecutionConfig) -> SimResult<Box<dyn ExecutionBackend>> {
    match config.backend {
        BackendKind::CpuScalar => Ok(Box::new(CpuScalarBackend)),
        BackendKind::CpuParallel { threads } => {
            #[cfg(feature = "parallel")]
            {
                Ok(Box::new(CpuParallelBackend::new(threads, config.parallel_threshold)?))
            }
            #[cfg(not(feature = "parallel"))]
            {
                let _ = threads;
                Err(SimError::UnsupportedBackend(
                    "CpuParallel backend requires compiling svrun with `--features parallel`"
                        .to_string(),
                ))
            }
        }
        BackendKind::Gpu { device_index, batch_size } => Err(SimError::UnsupportedBackend(
            format!(
                "GPU backend (device={device_index:?}, batch_size={batch_size}) is planned for a future release (`gpu-wgpu` / macOS `gpu-metal`)"
            ),
        )),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ir::{
        ArrayDecl, CallArg, ExecDomain, PartitionId, ProcessDecl, ProcessKind, ScopeId, ScopeInfo,
        SignalDecl, SubroutineDecl, SubroutineParam,
    };
    use crate::partition::PartitionPlan;
    use crate::value::NetKind;

    fn empty_design() -> SimDesign {
        SimDesign {
            top: "top".to_string(),
            scopes: vec![ScopeInfo {
                id: ScopeId(0),
                name: "top".to_string(),
                full_path: "top".to_string(),
                module: "top".to_string(),
                parent: None,
                children: Vec::new(),
                signals: Vec::new(),
            }],
            ..SimDesign::default()
        }
    }

    fn sig_decl(
        id: u32,
        name: &str,
        width: u32,
        signed: bool,
        four_state: bool,
        net_kind: Option<NetKind>,
        init: Logic4,
    ) -> SignalDecl {
        SignalDecl {
            id: SignalId(id),
            name: name.to_string(),
            full_path: format!("top.{name}"),
            scope: ScopeId(0),
            width,
            signed,
            four_state,
            is_net: net_kind.is_some(),
            net_kind,
            init,
        }
    }

    #[test]
    fn tribuf_ieee_truth_table_all_four_gates() -> SimResult<()> {
        let bits = [Bit4::Zero, Bit4::One, Bit4::X, Bit4::Z];
        let state = StateBuffer::from_inits(&[]);
        let locals = BTreeMap::new();

        for (invert_data, active_low) in
            [(false, false), (false, true), (true, false), (true, true)]
        {
            for &d in &bits {
                for &e in &bits {
                    let expr = SimExpr::TriBuf {
                        invert_data,
                        active_low,
                        data: Box::new(SimExpr::Const(Logic4::filled(1, false, d))),
                        enable: Box::new(SimExpr::Const(Logic4::filled(1, false, e))),
                    };
                    let got = eval_expr(&expr, &state, &locals, 0)?.bit(0);
                    let expected = match (active_low, e) {
                        (false, Bit4::Zero) | (true, Bit4::One) => Bit4::Z,
                        (false | true, Bit4::X | Bit4::Z) => Bit4::X,
                        (false, Bit4::One) | (true, Bit4::Zero) => match (d, invert_data) {
                            (Bit4::Zero, false) | (Bit4::One, true) => Bit4::Zero,
                            (Bit4::One, false) | (Bit4::Zero, true) => Bit4::One,
                            (Bit4::X | Bit4::Z, _) => Bit4::X,
                        },
                    };
                    assert_eq!(
                        got, expected,
                        "invert={invert_data} active_low={active_low} d={d:?} e={e:?}"
                    );
                }
            }
        }

        // Vector data with scalar vs matched-width enable.
        let mut d_vec = Logic4::zero(4, false);
        d_vec.set_bit(0, Bit4::Zero);
        d_vec.set_bit(1, Bit4::One);
        d_vec.set_bit(2, Bit4::Zero);
        d_vec.set_bit(3, Bit4::One);
        let mut en_vec = Logic4::zero(4, false);
        en_vec.set_bit(0, Bit4::One);
        en_vec.set_bit(1, Bit4::Zero);
        en_vec.set_bit(2, Bit4::X);
        en_vec.set_bit(3, Bit4::One);

        let per_bit = eval_expr(
            &SimExpr::TriBuf {
                invert_data: true,
                active_low: false,
                data: Box::new(SimExpr::Const(d_vec.clone())),
                enable: Box::new(SimExpr::Const(en_vec)),
            },
            &state,
            &locals,
            0,
        )?;
        assert_eq!(per_bit.bit(0), Bit4::One);
        assert_eq!(per_bit.bit(1), Bit4::Z);
        assert_eq!(per_bit.bit(2), Bit4::X);
        assert_eq!(per_bit.bit(3), Bit4::Zero);

        let scalar_en = eval_expr(
            &SimExpr::TriBuf {
                invert_data: false,
                active_low: true,
                data: Box::new(SimExpr::Const(d_vec)),
                enable: Box::new(SimExpr::Const(Logic4::from_u64(1, false, 0))),
            },
            &state,
            &locals,
            0,
        )?;
        assert_eq!(scalar_en.to_u64(), Some(0b1010));
        Ok(())
    }

    #[test]
    fn net_slice_writes_pad_with_z_and_compose_in_same_process() -> SimResult<()> {
        let mut design = empty_design();
        // Net bus already holding 8'hFF in StateBuffer; slice write [3:0] = 4'h5 must NOT RMW 1s!
        design.signals.push(sig_decl(
            0,
            "bus",
            8,
            false,
            true,
            Some(NetKind::Wire),
            Logic4::from_u64(8, false, 0xFF),
        ));
        // Second net composed across two slices in one process: [3:0]=4'h3 then [7:4]=4'hA -> 0xA3.
        design.signals.push(sig_decl(
            1,
            "bus2",
            8,
            false,
            true,
            Some(NetKind::Tri),
            Logic4::from_u64(8, false, 0xFF),
        ));

        let p0 = ProcessDecl {
            id: ProcessId(0),
            name: "drv".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0), SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(0),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x5)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(1),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0x3)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(1),
                        lo: 4,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xA)),
                    nonblocking: false,
                },
            ]),
        };
        design.processes.push(p0);

        let state = StateBuffer::from_inits(&[
            (8, false, true, Logic4::from_u64(8, false, 0xFF)),
            (8, false, true, Logic4::from_u64(8, false, 0xFF)),
        ]);
        let part = Partition {
            id: PartitionId(0),
            processes: vec![ProcessId(0)],
            reads: Vec::new(),
            writes: vec![SignalId(0), SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
        };
        let log = eval_partition(&design, &part, &[ProcessId(0)], &state, 0)?;
        assert_eq!(log.writes.len(), 3);
        // First write to bus: upper 4 bits MUST be Z, lower 4 bits 0101.
        let bus_w = &log.writes[0].value;
        assert_eq!(bus_w.slice(0, 4).to_u64(), Some(0x5));
        for b in 4..8 {
            assert_eq!(bus_w.bit(b), Bit4::Z);
        }
        // Final write to bus2: composed 0xA3.
        assert_eq!(log.writes[2].value.to_u64(), Some(0xA3));
        Ok(())
    }

    #[test]
    fn cond_short_circuits_with_overlay_for_recursive_function() -> SimResult<()> {
        let mut design = empty_design();
        design.signals.push(sig_decl(
            0,
            "s",
            32,
            true,
            true,
            None,
            Logic4::from_u64(32, true, 0),
        ));
        design.signals.push(sig_decl(
            1,
            "out",
            32,
            true,
            true,
            None,
            Logic4::from_u64(32, true, 0),
        ));

        // function automatic int fact(input int n); return (n <= 1) ? 1 : n * fact(n - 1); endfunction
        let n_slot = LocalSlot(0);
        let fact_sub = SubroutineDecl {
            id: SubroutineId(0),
            name: "fact".to_string(),
            is_task: false,
            is_automatic: true,
            params: vec![SubroutineParam {
                slot: n_slot,
                name: "n".to_string(),
                dir: ParamDir::Input,
                width: 32,
                signed: true,
                four_state: true,
                hvl_ty: None,
            }],
            ret_slot: None,
            ret_width: 32,
            ret_signed: true,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
            static_locals: Vec::new(),
            body: Stmt::Return(Some(SimExpr::Cond {
                cond: Box::new(SimExpr::Binary {
                    op: SimBinaryOp::Le,
                    lhs: Box::new(SimExpr::Local(n_slot)),
                    rhs: Box::new(SimExpr::Const(Logic4::from_u64(32, true, 1))),
                }),
                then_val: Box::new(SimExpr::Const(Logic4::from_u64(32, true, 1))),
                else_val: Box::new(SimExpr::Binary {
                    op: SimBinaryOp::Mul,
                    lhs: Box::new(SimExpr::Local(n_slot)),
                    rhs: Box::new(SimExpr::Call {
                        sub: SubroutineId(0),
                        args: vec![CallArg {
                            expr: Some(SimExpr::Binary {
                                op: SimBinaryOp::Sub,
                                lhs: Box::new(SimExpr::Local(n_slot)),
                                rhs: Box::new(SimExpr::Const(Logic4::from_u64(32, true, 1))),
                            }),
                            target: None,
                        }],
                    }),
                }),
                meta: None,
            })),
        };
        design.subroutines.push(fact_sub);

        // Dataflow process sets signal s=5 (making `overlay` non-empty!) then computes out = fact(s).
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "df".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysComb,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0), SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(32, true, 5)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Call {
                        sub: SubroutineId(0),
                        args: vec![CallArg {
                            expr: Some(SimExpr::Signal(SignalId(0))),
                            target: None,
                        }],
                    },
                    nonblocking: false,
                },
            ]),
        });

        let state = StateBuffer::from_inits(&[
            (32, true, true, Logic4::zero(32, true)),
            (32, true, true, Logic4::zero(32, true)),
        ]);
        let part = Partition {
            id: PartitionId(0),
            processes: vec![ProcessId(0)],
            reads: Vec::new(),
            writes: vec![SignalId(0), SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
        };
        let log = eval_partition(&design, &part, &[ProcessId(0)], &state, 0)?;
        assert_eq!(log.writes.len(), 2);
        assert_eq!(log.writes[1].value.to_i128(), Some(120));

        // Exceeding MAX_CALL_DEPTH returns SimError::Runtime cleanly.
        let err = eval_expr_with_design(
            &SimExpr::Call {
                sub: SubroutineId(0),
                args: vec![CallArg {
                    expr: Some(SimExpr::Const(Logic4::from_u64(32, true, 300))),
                    target: None,
                }],
            },
            &design,
            &state,
            &BTreeMap::new(),
            0,
        )
        .expect_err("deep recursion must hit MAX_CALL_DEPTH");
        assert!(matches!(err, SimError::Runtime(_)));
        Ok(())
    }

    #[test]
    fn subroutine_static_automatic_writebacks_and_array_only_dataflow_parity() -> SimResult<()> {
        let mut design = empty_design();
        design.arrays.push(ArrayDecl {
            id: ArrayId(0),
            name: "mem".to_string(),
            full_path: "top.mem".to_string(),
            scope: ScopeId(0),
            dims: vec![(0, 1), (0, 3)],
            elem_width: 16,
            signed: true,
            four_state: true,
        });
        design.arrays.push(ArrayDecl {
            id: ArrayId(1),
            name: "two_state".to_string(),
            full_path: "top.two_state".to_string(),
            scope: ScopeId(0),
            dims: vec![(3, 0)],
            elem_width: 8,
            signed: false,
            four_state: false,
        });

        // Static function `acc`: static int total = 10; total += x; out_arg = total; return total;
        let x_slot = LocalSlot(0);
        let out_slot = LocalSlot(1);
        let total_slot = LocalSlot(2);
        let ret_slot = LocalSlot(3);
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(0),
            name: "acc".to_string(),
            is_task: false,
            is_automatic: false,
            params: vec![
                SubroutineParam {
                    slot: x_slot,
                    name: "x".to_string(),
                    dir: ParamDir::Input,
                    width: 16,
                    signed: true,
                    four_state: true,
                    hvl_ty: None,
                },
                SubroutineParam {
                    slot: out_slot,
                    name: "out_arg".to_string(),
                    dir: ParamDir::Output,
                    width: 16,
                    signed: true,
                    four_state: true,
                    hvl_ty: None,
                },
            ],
            ret_slot: Some(ret_slot),
            ret_width: 16,
            ret_signed: true,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
            static_locals: vec![(total_slot, 16, true, true)],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: total_slot,
                    width: 16,
                    signed: true,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_i64(16, true, 10))),
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(total_slot),
                    rhs: SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Local(total_slot)),
                        rhs: Box::new(SimExpr::Local(x_slot)),
                    },
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(out_slot),
                    rhs: SimExpr::Local(total_slot),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(ret_slot),
                    rhs: SimExpr::Local(total_slot),
                    nonblocking: false,
                },
            ]),
        });

        // Dataflow process writing ONLY to an unpacked array (verifies `!log.is_empty()` fix!).
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "arr_df".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysComb,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: Vec::new(),
            array_reads: Vec::new(),
            array_writes: vec![ArrayId(0), ArrayId(1)],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: LocalSlot(10),
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::zero(16, false))),
                },
                Stmt::Assign {
                    lhs: LhsTarget::LocalSlice {
                        slot: LocalSlot(10),
                        lo: 8,
                        width: 8,
                        four_state: true,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xFF)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::ArrayElem {
                        array: ArrayId(0),
                        indices: vec![
                            SimExpr::Const(Logic4::from_u64(32, false, 1)),
                            SimExpr::Const(Logic4::from_u64(32, false, 2)),
                        ],
                        slice: None,
                    },
                    rhs: SimExpr::Const(Logic4::from_i64(16, true, -5)),
                    nonblocking: false,
                },
                // Slice RMW on 2D signed array element [1][2][7:0] = 8'hFE -> 16'hFFFE (-2).
                Stmt::Assign {
                    lhs: LhsTarget::ArrayElem {
                        array: ArrayId(0),
                        indices: vec![
                            SimExpr::Const(Logic4::from_u64(32, false, 1)),
                            SimExpr::Const(Logic4::from_u64(32, false, 2)),
                        ],
                        slice: Some((0, 8)),
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 0xFE)),
                    nonblocking: false,
                },
                // 4'bxxxx written to 2-state array coerces to 0.
                Stmt::Assign {
                    lhs: LhsTarget::ArrayElem {
                        array: ArrayId(1),
                        indices: vec![SimExpr::Const(Logic4::from_u64(32, false, 3))],
                        slice: None,
                    },
                    rhs: SimExpr::Const(Logic4::all_x(8, false)),
                    nonblocking: false,
                },
            ]),
        });

        let plan = PartitionPlan::build(&design);
        let state = StateBuffer::from_inits_and_arrays(&[], &[(8, 16, true), (4, 8, false)]);

        let scalar_logs = CpuScalarBackend.eval_dataflow_level(
            &design,
            &plan.dataflow_levels[0],
            &[ProcessId(0)],
            &state,
            0,
        )?;
        assert_eq!(
            scalar_logs.len(),
            1,
            "array-only write log must not be dropped"
        );
        assert_eq!(scalar_logs[0].array_writes.len(), 3);
        assert_eq!(scalar_logs[0].array_writes[0].elem_idx, 6); // 1 * 4 + 2
        assert_eq!(scalar_logs[0].array_writes[0].slice, None);
        assert_eq!(scalar_logs[0].array_writes[0].value.to_i128(), Some(-5));
        assert!(scalar_logs[0].array_writes[0].value.is_signed());
        assert_eq!(scalar_logs[0].array_writes[1].elem_idx, 6); // 1 * 4 + 2
        assert_eq!(scalar_logs[0].array_writes[1].slice, Some((0, 8)));
        assert_eq!(scalar_logs[0].array_writes[1].value.to_u64(), Some(0xFE));
        assert_eq!(scalar_logs[0].array_writes[2].elem_idx, 0); // dims [(3, 0)] -> idx 3 is flat 0
        assert_eq!(scalar_logs[0].array_writes[2].value.to_u64(), Some(0));

        // Verify behavioral `eval_expr_with_effects` static persistence + output writeback to LocalSlice.
        let mut caller_locals = BTreeMap::new();
        caller_locals.insert(LocalSlot(20), Logic4::zero(32, false));
        let mut static_locals = vec![BTreeMap::new()];
        let mut static_inited = vec![BTreeSet::new()];

        let call_expr = SimExpr::Call {
            sub: SubroutineId(0),
            args: vec![
                CallArg {
                    expr: Some(SimExpr::Const(Logic4::from_i64(16, true, 5))),
                    target: None,
                },
                CallArg {
                    expr: None,
                    target: Some(LhsTarget::LocalSlice {
                        slot: LocalSlot(20),
                        lo: 16,
                        width: 16,
                        four_state: true,
                    }),
                },
            ],
        };
        let (r1, _) = eval_expr_with_effects(
            &call_expr,
            &design,
            &state,
            &mut caller_locals,
            &mut static_locals,
            &mut static_inited,
            0,
        )?;
        assert_eq!(r1.to_i128(), Some(15));
        assert_eq!(
            caller_locals[&LocalSlot(20)].slice(16, 16).to_u64(),
            Some(15)
        );

        let (r2, _) = eval_expr_with_effects(
            &call_expr,
            &design,
            &state,
            &mut caller_locals,
            &mut static_locals,
            &mut static_inited,
            0,
        )?;
        // Static `total` was NOT re-initialized to 10; 15 + 5 = 20!
        assert_eq!(r2.to_i128(), Some(20));
        assert_eq!(
            caller_locals[&LocalSlot(20)].slice(16, 16).to_u64(),
            Some(20)
        );

        // OOB and X-index ArrayRead return 'x (4-state) / '0 (2-state) with declared signedness.
        let oob_4s = eval_expr_with_design(
            &SimExpr::ArrayRead {
                array: ArrayId(0),
                indices: vec![
                    SimExpr::Const(Logic4::all_x(32, false)),
                    SimExpr::Const(Logic4::from_u64(32, false, 0)),
                ],
            },
            &design,
            &state,
            &BTreeMap::new(),
            0,
        )?;
        assert!(!oob_4s.is_known());
        assert!(oob_4s.is_signed());
        assert_eq!(oob_4s.width(), 16);

        let oob_2s = eval_expr_with_design(
            &SimExpr::ArrayRead {
                array: ArrayId(1),
                indices: vec![SimExpr::Const(Logic4::from_u64(32, false, 99))],
            },
            &design,
            &state,
            &BTreeMap::new(),
            0,
        )?;
        assert_eq!(oob_2s.to_u64(), Some(0));
        assert!(!oob_2s.is_signed());

        // lhs_width_with_design resolves whole-element ArrayElem inside Concat.
        let w = lhs_width_with_design(
            &LhsTarget::Concat(vec![
                LhsTarget::ArrayElem {
                    array: ArrayId(0),
                    indices: vec![],
                    slice: None,
                },
                LhsTarget::LocalSlice {
                    slot: LocalSlot(20),
                    lo: 0,
                    width: 4,
                    four_state: true,
                },
            ]),
            Some(&design),
            &state,
            &caller_locals,
        )?;
        assert_eq!(w, 20);

        Ok(())
    }

    #[test]
    fn static_subroutine_output_writeback_and_mutual_recursion() -> SimResult<()> {
        // Sub 0 (`callee`): output `out_v = 99`, inout `io_v = io_v + 5`, ref `r_v = 77`.
        // Sub 1 (`f_static`): static function with static locals `z` (slot 10 = 10), `packed` (slot 11 = 0x1111),
        //   calling `callee` via `Stmt::Call` (Local & LocalSlice) AND via `SimExpr::Call`.
        // Sub 2 (`mut_helper`): static/automatic helper that calls `mut_caller` (Sub 3) to mutate
        //   `mut_caller`'s static local `side` (slot 21) while also writing back `output` to `mut_caller`'s `z` (slot 20).
        let mut design = empty_design();
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(0),
            name: "callee".to_string(),
            is_task: false,
            is_automatic: true,
            params: vec![
                SubroutineParam {
                    slot: LocalSlot(0),
                    name: "out_v".to_string(),
                    dir: ParamDir::Output,
                    width: 16,
                    signed: false,
                    four_state: true,
                    hvl_ty: None,
                },
                SubroutineParam {
                    slot: LocalSlot(1),
                    name: "io_v".to_string(),
                    dir: ParamDir::Inout,
                    width: 16,
                    signed: false,
                    four_state: true,
                    hvl_ty: None,
                },
                SubroutineParam {
                    slot: LocalSlot(2),
                    name: "r_v".to_string(),
                    dir: ParamDir::Ref,
                    width: 16,
                    signed: false,
                    four_state: true,
                    hvl_ty: None,
                },
            ],
            ret_slot: None,
            ret_width: 16,
            ret_signed: false,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
            static_locals: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(16, false, 99)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(1)),
                    rhs: SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Local(LocalSlot(1))),
                        rhs: Box::new(SimExpr::Const(Logic4::from_u64(16, false, 5))),
                    },
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(2)),
                    rhs: SimExpr::Const(Logic4::from_u64(16, false, 0x00AB)),
                    nonblocking: false,
                },
                Stmt::Return(Some(SimExpr::Const(Logic4::from_u64(16, false, 123)))),
            ]),
        });

        let z_slot = LocalSlot(10);
        let packed_slot = LocalSlot(11);
        let ret_slot = LocalSlot(12);
        let io_slot = LocalSlot(13);
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(1),
            name: "f_static".to_string(),
            is_task: false,
            is_automatic: false,
            params: Vec::new(),
            ret_slot: Some(ret_slot),
            ret_width: 32,
            ret_signed: false,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
            static_locals: vec![
                (z_slot, 16, false, true),
                (packed_slot, 32, false, true),
                (io_slot, 16, false, true),
            ],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: z_slot,
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(16, false, 10))),
                },
                Stmt::LocalDecl {
                    slot: packed_slot,
                    width: 32,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(32, false, 0x1111_2222))),
                },
                Stmt::LocalDecl {
                    slot: io_slot,
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(16, false, 20))),
                },
                // Call via `Stmt::Call` (`exec_func_call`) targeting static `Local` and `LocalSlice`.
                Stmt::Call {
                    sub: SubroutineId(0),
                    args: vec![
                        CallArg {
                            expr: None,
                            target: Some(LhsTarget::Local(z_slot)),
                        },
                        CallArg {
                            expr: Some(SimExpr::Local(io_slot)),
                            target: Some(LhsTarget::Local(io_slot)),
                        },
                        CallArg {
                            expr: Some(SimExpr::Slice {
                                base: Box::new(SimExpr::Local(packed_slot)),
                                lo: 16,
                                width: 16,
                            }),
                            target: Some(LhsTarget::LocalSlice {
                                slot: packed_slot,
                                lo: 16,
                                width: 16,
                                four_state: true,
                            }),
                        },
                    ],
                },
                // Pack `z_slot` (99) into bits [15:0] and `io_slot` (25) into bits [31:16],
                // plus verify `packed_slot[31:16]` was written back (`0x00AB_2222`).
                Stmt::Return(Some(SimExpr::Binary {
                    op: SimBinaryOp::Add,
                    lhs: Box::new(SimExpr::Local(z_slot)),
                    rhs: Box::new(SimExpr::Binary {
                        op: SimBinaryOp::Add,
                        lhs: Box::new(SimExpr::Local(io_slot)),
                        rhs: Box::new(SimExpr::Slice {
                            base: Box::new(SimExpr::Local(packed_slot)),
                            lo: 16,
                            width: 16,
                        }),
                    }),
                })),
            ]),
        });

        // Mutual recursion sanity check:
        // Sub 2 (`mut_helper`): if flag == 0, calls `mut_caller(1)` (which mutates `side`), then sets `out = 99`.
        // Sub 3 (`mut_caller`): static function with `mode` input, `z` (slot 20 = 10) and `side` (slot 21 = 1).
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(2),
            name: "mut_helper".to_string(),
            is_task: false,
            is_automatic: true,
            params: vec![SubroutineParam {
                slot: LocalSlot(0),
                name: "out_z".to_string(),
                dir: ParamDir::Output,
                width: 16,
                signed: false,
                four_state: true,
                hvl_ty: None,
            }],
            ret_slot: None,
            ret_width: 16,
            ret_signed: false,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
            static_locals: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(0)),
                    rhs: SimExpr::Call {
                        sub: SubroutineId(3),
                        args: vec![CallArg {
                            expr: Some(SimExpr::Const(Logic4::from_u64(1, false, 1))),
                            target: None,
                        }],
                    },
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Local(LocalSlot(0)),
                    rhs: SimExpr::Const(Logic4::from_u64(16, false, 99)),
                    nonblocking: false,
                },
                Stmt::Return(Some(SimExpr::Const(Logic4::from_u64(16, false, 1)))),
            ]),
        });
        let m_mode = LocalSlot(0);
        let m_z = LocalSlot(20);
        let m_side = LocalSlot(21);
        design.subroutines.push(SubroutineDecl {
            id: SubroutineId(3),
            name: "mut_caller".to_string(),
            is_task: false,
            is_automatic: false,
            params: vec![SubroutineParam {
                slot: m_mode,
                name: "mode".to_string(),
                dir: ParamDir::Input,
                width: 1,
                signed: false,
                four_state: true,
                hvl_ty: None,
            }],
            ret_slot: None,
            ret_width: 32,
            ret_signed: false,
            ret_four_state: true,
            ret_hvl_ty: None,
            owner_class: None,
            is_constructor: false,
            static_locals: vec![(m_z, 16, false, true), (m_side, 16, false, true)],
            body: Stmt::Block(vec![
                Stmt::LocalDecl {
                    slot: m_z,
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(16, false, 10))),
                },
                Stmt::LocalDecl {
                    slot: m_side,
                    width: 16,
                    signed: false,
                    four_state: true,
                    init: Some(SimExpr::Const(Logic4::from_u64(16, false, 1))),
                },
                Stmt::If {
                    cond: SimExpr::Local(m_mode),
                    then_branch: Box::new(Stmt::Block(vec![
                        Stmt::Assign {
                            lhs: LhsTarget::Local(m_side),
                            rhs: SimExpr::Const(Logic4::from_u64(16, false, 77)),
                            nonblocking: false,
                        },
                        Stmt::Return(Some(SimExpr::Const(Logic4::from_u64(32, false, 0)))),
                    ])),
                    else_branch: Some(Box::new(Stmt::Block(vec![
                        Stmt::Call {
                            sub: SubroutineId(2),
                            args: vec![CallArg {
                                expr: None,
                                target: Some(LhsTarget::Local(m_z)),
                            }],
                        },
                        Stmt::Return(Some(SimExpr::Binary {
                            op: SimBinaryOp::Add,
                            lhs: Box::new(SimExpr::Local(m_z)),
                            rhs: Box::new(SimExpr::Local(m_side)),
                        })),
                    ]))),
                },
            ]),
        });

        let state = StateBuffer::from_inits(&[]);
        let mut locals = BTreeMap::new();
        let mut static_locals = vec![BTreeMap::new(); 4];
        let mut static_inited = vec![BTreeSet::new(); 4];

        let (sum1, _) = eval_expr_with_effects(
            &SimExpr::Call {
                sub: SubroutineId(1),
                args: Vec::new(),
            },
            &design,
            &state,
            &mut locals,
            &mut static_locals,
            &mut static_inited,
            0,
        )?;
        // 99 (z) + 25 (io) + 0xAB (171, packed[31:16]) = 295.
        assert_eq!(sum1.to_u64(), Some(99 + 25 + 0xAB));
        // Second call: `io_slot` retained 25 -> 25 + 5 = 30; total = 99 + 30 + 0xAB = 300.
        let (sum2, _) = eval_expr_with_effects(
            &SimExpr::Call {
                sub: SubroutineId(1),
                args: Vec::new(),
            },
            &design,
            &state,
            &mut locals,
            &mut static_locals,
            &mut static_inited,
            0,
        )?;
        assert_eq!(sum2.to_u64(), Some(99 + 30 + 0xAB));

        // Mutual recursion: `mut_caller(0)` -> `mut_helper` -> `mut_caller(1)` sets `m_side = 77`,
        // then `mut_helper` writes `99` back to `m_z`, yielding 99 + 77 = 176.
        let (mut_res, _) = eval_expr_with_effects(
            &SimExpr::Call {
                sub: SubroutineId(3),
                args: vec![CallArg {
                    expr: Some(SimExpr::Const(Logic4::zero(1, false))),
                    target: None,
                }],
            },
            &design,
            &state,
            &mut locals,
            &mut static_locals,
            &mut static_inited,
            0,
        )?;
        assert_eq!(mut_res.to_u64(), Some(99 + 77));
        assert_eq!(
            static_locals[3].get(&m_z).and_then(Logic4::to_u64),
            Some(99)
        );
        assert_eq!(
            static_locals[3].get(&m_side).and_then(Logic4::to_u64),
            Some(77)
        );
        Ok(())
    }

    #[test]
    fn two_state_signal_slice_intra_process_overlay_coerces_xz() -> SimResult<()> {
        let mut design = empty_design();
        // sig 0: 8-bit 2-state variable initialized to 8'hF0.
        design.signals.push(sig_decl(
            0,
            "v2",
            8,
            false,
            false,
            None,
            Logic4::from_u64(8, false, 0xF0),
        ));
        // sig 1: 8-bit 4-state observer capturing intra-process read-after-partial-write.
        design.signals.push(sig_decl(
            1,
            "obs",
            8,
            false,
            true,
            None,
            Logic4::all_x(8, false),
        ));
        let p0 = ProcessDecl {
            id: ProcessId(0),
            name: "p".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysComb,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0), SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(0),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Const(
                        Logic4::parse_sv_literal("4'b1x0z")
                            .ok_or_else(|| SimError::Runtime("bad literal".to_string()))?,
                    ),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Signal(SignalId(0)),
                    nonblocking: false,
                },
            ]),
        };
        design.processes.push(p0);
        let plan = PartitionPlan::build(&design);
        let state = StateBuffer::from_inits(&[
            (8, false, false, Logic4::from_u64(8, false, 0xF0)),
            (8, false, true, Logic4::all_x(8, false)),
        ]);
        let logs = CpuScalarBackend.eval_dataflow_level(
            &design,
            &plan.dataflow_levels[0],
            &[ProcessId(0)],
            &state,
            0,
        )?;
        assert_eq!(logs.len(), 1);
        // 4'b1x0z coerced to 2-state becomes 4'b1000 (slice), and overlay combined with 8'hF0 gives 8'hF8 (known!).
        let staged_v2 = &logs[0].writes[0];
        let staged_obs = &logs[0].writes[1].value;
        assert_eq!(staged_v2.slice, Some((0, 4)));
        assert!(
            staged_v2.value.is_known(),
            "2-state SignalSlice staged write must coerce X/Z"
        );
        assert!(
            staged_obs.is_known(),
            "intra-process read-after-partial-write must see 2-state value"
        );
        assert_eq!(staged_v2.value.to_u64(), Some(0x8));
        assert_eq!(staged_obs.to_u64(), Some(0xF8));
        Ok(())
    }

    #[test]
    fn disjoint_and_overlapping_signal_slice_dataflow_staging_parity() -> SimResult<()> {
        let mut design = empty_design();
        design.signals.push(sig_decl(
            0,
            "vec",
            8,
            false,
            true,
            None,
            Logic4::all_x(8, false),
        ));
        design.signals.push(sig_decl(
            1,
            "comb",
            8,
            false,
            true,
            None,
            Logic4::all_x(8, false),
        ));
        // P0 drives vec[3:0] = 4'hA, P1 drives vec[7:2] = 6'b10_1101 (overlaps bits [3:2]).
        // P2 runs default-then-override on `comb`: `comb = 8'h50; comb[3:0] = 4'hC;`.
        design.processes.push(ProcessDecl {
            id: ProcessId(0),
            name: "p0".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(0),
                    lo: 0,
                    width: 4,
                },
                rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xA)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(1),
            name: "p1".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::ContinuousAssign,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(0)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Assign {
                lhs: LhsTarget::SignalSlice {
                    sig: SignalId(0),
                    lo: 2,
                    width: 6,
                },
                rhs: SimExpr::Const(Logic4::from_u64(6, false, 0b10_1101)),
                nonblocking: false,
            },
        });
        design.processes.push(ProcessDecl {
            id: ProcessId(2),
            name: "p2".to_string(),
            scope: ScopeId(0),
            kind: ProcessKind::AlwaysComb,
            domain: ExecDomain::Dataflow,
            sensitivity: Vec::new(),
            reads: Vec::new(),
            writes: vec![SignalId(1)],
            array_reads: Vec::new(),
            array_writes: Vec::new(),
            body: Stmt::Block(vec![
                Stmt::Assign {
                    lhs: LhsTarget::Signal(SignalId(1)),
                    rhs: SimExpr::Const(Logic4::from_u64(8, false, 0x50)),
                    nonblocking: false,
                },
                Stmt::Assign {
                    lhs: LhsTarget::SignalSlice {
                        sig: SignalId(1),
                        lo: 0,
                        width: 4,
                    },
                    rhs: SimExpr::Const(Logic4::from_u64(4, false, 0xC)),
                    nonblocking: false,
                },
            ]),
        });

        let plan = PartitionPlan::build(&design);
        let state = StateBuffer::from_inits(&[
            (8, false, true, Logic4::all_x(8, false)),
            (8, false, true, Logic4::all_x(8, false)),
        ]);
        let active = [ProcessId(0), ProcessId(1), ProcessId(2)];
        let scalar_logs = CpuScalarBackend.eval_dataflow_level(
            &design,
            &plan.dataflow_levels[0],
            &active,
            &state,
            0,
        )?;

        #[cfg(feature = "parallel")]
        {
            let parallel_logs = CpuParallelBackend::new(Some(2), 1)?.eval_dataflow_level(
                &design,
                &plan.dataflow_levels[0],
                &active,
                &state,
                0,
            )?;
            assert_eq!(scalar_logs.len(), parallel_logs.len());
            for (s_log, p_log) in scalar_logs.iter().zip(parallel_logs.iter()) {
                assert_eq!(s_log.writes, p_log.writes);
                assert_eq!(s_log.array_writes, p_log.array_writes);
            }
        }

        let all_writes: Vec<&StagedWrite> = scalar_logs.iter().flat_map(|l| &l.writes).collect();
        assert_eq!(all_writes.len(), 4);
        assert_eq!(all_writes[0].slice, Some((0, 4)));
        assert_eq!(all_writes[0].value.to_u64(), Some(0xA));
        assert_eq!(all_writes[1].slice, Some((2, 6)));
        assert_eq!(all_writes[1].value.to_u64(), Some(0b10_1101));
        assert_eq!(all_writes[2].slice, None);
        assert_eq!(all_writes[2].value.to_u64(), Some(0x50));
        assert_eq!(all_writes[3].slice, Some((0, 4)));
        assert_eq!(all_writes[3].value.to_u64(), Some(0xC));
        Ok(())
    }
}
