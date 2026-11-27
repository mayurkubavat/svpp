//! Pluggable execution backends: scalar CPU, multi-core CPU (`parallel` feature), and GPU seam.
//!
//! Every backend evaluates the exact same [`SimDesign`] and [`crate::partition::PartitionPlan`]
//! against an immutable `&StateBuffer`, staging writes into 128-byte-aligned
//! [`PartitionWriteLog`]s merged in canonical `(PartitionId, ProcessId, Seq)` order.
//! This guarantees bit-for-bit identical results between `--backend scalar` and
//! `--backend parallel`.

use std::collections::BTreeMap;

use crate::error::{SimError, SimResult};
use crate::ir::{
    CaseKind, LhsTarget, LocalSlot, ProcessId, SimBinaryOp, SimDesign, SimExpr, SimUnaryOp, Stmt,
};
use crate::partition::{DataflowLevel, Partition};
use crate::value::{Bit4, Logic4, PartitionWriteLog, StagedWrite, StateBuffer};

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

/// Evaluates a [`SimExpr`] against an immutable [`StateBuffer`] and procedural local frame.
pub fn eval_expr(
    expr: &SimExpr,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
    current_time: u64,
) -> SimResult<Logic4> {
    match expr {
        SimExpr::Const(v) => Ok(v.clone()),
        SimExpr::Signal(id) => state
            .read(id.0 as usize)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", id.0))),
        SimExpr::Local(slot) => locals
            .get(slot)
            .cloned()
            .ok_or_else(|| SimError::Runtime(format!("uninitialized local slot {}", slot.0))),
        SimExpr::SysTime => Ok(Logic4::from_u64(64, false, current_time)),
        SimExpr::Unary { op, arg } => {
            let v = eval_expr(arg, state, locals, current_time)?;
            Ok(match op {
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
            })
        }
        SimExpr::Binary { op, lhs, rhs } => {
            let a = eval_expr(lhs, state, locals, current_time)?;
            let b = eval_expr(rhs, state, locals, current_time)?;
            Ok(match op {
                SimBinaryOp::Add => a.add(&b),
                SimBinaryOp::Sub => a.sub(&b),
                SimBinaryOp::Mul => a.mul(&b),
                SimBinaryOp::Div => a.div(&b),
                SimBinaryOp::Mod => a.rem(&b),
                SimBinaryOp::BitAnd => a.bit_and(&b),
                SimBinaryOp::BitOr => a.bit_or(&b),
                SimBinaryOp::BitXor => a.bit_xor(&b),
                SimBinaryOp::BitXnor => a.bit_xnor(&b),
                SimBinaryOp::LogAnd => a.log_and(&b),
                SimBinaryOp::LogOr => a.log_or(&b),
                SimBinaryOp::Shl => a.shl(&b),
                SimBinaryOp::LShr => a.lshr(&b),
                SimBinaryOp::AShr => a.ashr(&b),
                SimBinaryOp::Eq => a.log_eq(&b),
                SimBinaryOp::Neq => a.log_eq(&b).log_not(),
                SimBinaryOp::CaseEq => a.case_eq(&b),
                SimBinaryOp::CaseNeq => a.case_eq(&b).log_not(),
                SimBinaryOp::WildEq => a.wild_eq(&b),
                SimBinaryOp::WildNeq => a.wild_eq(&b).log_not(),
                SimBinaryOp::Lt => eval_rel(a.cmp_ord(&b), std::cmp::Ordering::is_lt),
                SimBinaryOp::Le => eval_rel(a.cmp_ord(&b), std::cmp::Ordering::is_le),
                SimBinaryOp::Gt => eval_rel(a.cmp_ord(&b), std::cmp::Ordering::is_gt),
                SimBinaryOp::Ge => eval_rel(a.cmp_ord(&b), std::cmp::Ordering::is_ge),
            })
        }
        SimExpr::Cond {
            cond,
            then_val,
            else_val,
        } => {
            let cond_v = eval_expr(cond, state, locals, current_time)?;
            match cond_v.truth_4state() {
                Some(true) => eval_expr(then_val, state, locals, current_time),
                Some(false) => eval_expr(else_val, state, locals, current_time),
                None => {
                    // IEEE 1800-2023 §11.4.11: ambiguous X/Z condition combines branches bitwise.
                    let then_v = eval_expr(then_val, state, locals, current_time)?;
                    let else_v = eval_expr(else_val, state, locals, current_time)?;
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
            }
        }
        SimExpr::Concat(parts) => {
            let mut vals = Vec::with_capacity(parts.len());
            for p in parts {
                vals.push(eval_expr(p, state, locals, current_time)?);
            }
            Ok(Logic4::concat(&vals))
        }
        SimExpr::Replicate { count, expr } => {
            let v = eval_expr(expr, state, locals, current_time)?;
            Ok(v.replicate(*count))
        }
        SimExpr::Slice { base, lo, width } => {
            let v = eval_expr(base, state, locals, current_time)?;
            Ok(v.slice(*lo, *width))
        }
        SimExpr::DynSelect {
            base,
            index,
            bounds,
            elem_width,
        } => {
            let b = eval_expr(base, state, locals, current_time)?;
            let idx_val = eval_expr(index, state, locals, current_time)?;
            let Some(idx) = idx_val.to_i128() else {
                return Ok(Logic4::all_x(*elem_width, false));
            };
            let (left, right) = *bounds;
            let offset = if left >= right {
                if idx < right || idx > left {
                    return Ok(Logic4::all_x(*elem_width, false));
                }
                (idx - right) as u32 * *elem_width
            } else {
                if idx < left || idx > right {
                    return Ok(Logic4::all_x(*elem_width, false));
                }
                (right - idx) as u32 * *elem_width
            };
            Ok(b.slice(offset, *elem_width))
        }
        SimExpr::Resize { arg, width, signed } => {
            let v = eval_expr(arg, state, locals, current_time)?;
            Ok(v.resize(*width, *signed))
        }
        SimExpr::CastSign { arg, signed } => {
            let v = eval_expr(arg, state, locals, current_time)?;
            Ok(v.with_signed(*signed))
        }
        SimExpr::CastFourState { arg, four_state } => {
            let v = eval_expr(arg, state, locals, current_time)?;
            Ok(if *four_state { v } else { v.to_two_state() })
        }
    }
}

fn eval_rel(ord: Option<std::cmp::Ordering>, pred: fn(std::cmp::Ordering) -> bool) -> Logic4 {
    match ord {
        Some(o) => Logic4::from_bool(pred(o)),
        None => Logic4::all_x(1, false),
    }
}

/// Scratchpad context for evaluating one pure dataflow process into a [`PartitionWriteLog`].
pub struct DataflowCtx<'a> {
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
    /// Monotonic write sequence number within this process.
    pub seq: u32,
    /// Destination partition write log.
    pub log: &'a mut PartitionWriteLog,
}

/// Evaluates a pure dataflow statement (`ContinuousAssign` / `AlwaysComb`) into `ctx.log`.
pub fn eval_dataflow_stmt(ctx: &mut DataflowCtx<'_>, stmt: &Stmt) -> SimResult<()> {
    match stmt {
        Stmt::Noop => Ok(()),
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
                let raw = eval_expr_with_overlay(
                    expr,
                    ctx.state,
                    &ctx.locals,
                    &ctx.overlay,
                    ctx.current_time,
                )?;
                let r = raw.resize(*width, raw.is_signed()).with_signed(*signed);
                if *four_state {
                    r
                } else {
                    r.to_two_state()
                }
            } else if *four_state {
                Logic4::all_x(*width, *signed)
            } else {
                Logic4::zero(*width, *signed)
            };
            ctx.locals.insert(*slot, val);
            Ok(())
        }
        Stmt::Assign { lhs, rhs, .. } => {
            let val = eval_expr_with_overlay(
                rhs,
                ctx.state,
                &ctx.locals,
                &ctx.overlay,
                ctx.current_time,
            )?;
            stage_lhs_write(ctx, lhs, &val)
        }
        Stmt::If {
            cond,
            then_branch,
            else_branch,
        } => {
            let c = eval_expr_with_overlay(
                cond,
                ctx.state,
                &ctx.locals,
                &ctx.overlay,
                ctx.current_time,
            )?;
            if c.is_truthy() {
                eval_dataflow_stmt(ctx, then_branch)
            } else if let Some(eb) = else_branch {
                eval_dataflow_stmt(ctx, eb)
            } else {
                Ok(())
            }
        }
        Stmt::Case {
            kind,
            expr,
            arms,
            default,
        } => {
            let disc = eval_expr_with_overlay(
                expr,
                ctx.state,
                &ctx.locals,
                &ctx.overlay,
                ctx.current_time,
            )?;
            for (pats, body) in arms {
                for pat in pats {
                    let pv = eval_expr_with_overlay(
                        pat,
                        ctx.state,
                        &ctx.locals,
                        &ctx.overlay,
                        ctx.current_time,
                    )?;
                    if case_matches(*kind, &disc, &pv) {
                        return eval_dataflow_stmt(ctx, body);
                    }
                }
            }
            if let Some(def) = default {
                eval_dataflow_stmt(ctx, def)?;
            }
            Ok(())
        }
        Stmt::Repeat { count, body } => {
            let cv = eval_expr_with_overlay(
                count,
                ctx.state,
                &ctx.locals,
                &ctx.overlay,
                ctx.current_time,
            )?;
            let n = cv.to_i128().unwrap_or(0).max(0) as usize;
            for _ in 0..n {
                eval_dataflow_stmt(ctx, body)?;
            }
            Ok(())
        }
        Stmt::While { cond, body } => {
            let mut guard = 0u32;
            while eval_expr_with_overlay(
                cond,
                ctx.state,
                &ctx.locals,
                &ctx.overlay,
                ctx.current_time,
            )?
            .is_truthy()
            {
                guard += 1;
                if guard > 1_000_000 {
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
                    if !eval_expr_with_overlay(
                        c,
                        ctx.state,
                        &ctx.locals,
                        &ctx.overlay,
                        ctx.current_time,
                    )?
                    .is_truthy()
                    {
                        break;
                    }
                }
                guard += 1;
                if guard > 1_000_000 {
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
        _ => Err(SimError::Runtime(format!(
            "unexpected behavioral statement inside dataflow process {}",
            ctx.proc_id.0
        ))),
    }
}

fn eval_expr_with_overlay(
    expr: &SimExpr,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
    overlay: &BTreeMap<u32, Logic4>,
    current_time: u64,
) -> SimResult<Logic4> {
    if overlay.is_empty() {
        return eval_expr(expr, state, locals, current_time);
    }
    match expr {
        SimExpr::Signal(id) => {
            if let Some(v) = overlay.get(&id.0) {
                Ok(v.clone())
            } else {
                eval_expr(expr, state, locals, current_time)
            }
        }
        SimExpr::Unary { op, arg } => {
            let v = eval_expr_with_overlay(arg, state, locals, overlay, current_time)?;
            eval_expr(
                &SimExpr::Unary {
                    op: *op,
                    arg: Box::new(SimExpr::Const(v)),
                },
                state,
                locals,
                current_time,
            )
        }
        SimExpr::Binary { op, lhs, rhs } => {
            let a = eval_expr_with_overlay(lhs, state, locals, overlay, current_time)?;
            let b = eval_expr_with_overlay(rhs, state, locals, overlay, current_time)?;
            eval_expr(
                &SimExpr::Binary {
                    op: *op,
                    lhs: Box::new(SimExpr::Const(a)),
                    rhs: Box::new(SimExpr::Const(b)),
                },
                state,
                locals,
                current_time,
            )
        }
        SimExpr::Cond {
            cond,
            then_val,
            else_val,
        } => {
            let c = eval_expr_with_overlay(cond, state, locals, overlay, current_time)?;
            let t = eval_expr_with_overlay(then_val, state, locals, overlay, current_time)?;
            let e = eval_expr_with_overlay(else_val, state, locals, overlay, current_time)?;
            eval_expr(
                &SimExpr::Cond {
                    cond: Box::new(SimExpr::Const(c)),
                    then_val: Box::new(SimExpr::Const(t)),
                    else_val: Box::new(SimExpr::Const(e)),
                },
                state,
                locals,
                current_time,
            )
        }
        SimExpr::Concat(parts) => {
            let mut vals = Vec::with_capacity(parts.len());
            for p in parts {
                vals.push(eval_expr_with_overlay(
                    p,
                    state,
                    locals,
                    overlay,
                    current_time,
                )?);
            }
            Ok(Logic4::concat(&vals))
        }
        SimExpr::Replicate { count, expr } => {
            let v = eval_expr_with_overlay(expr, state, locals, overlay, current_time)?;
            Ok(v.replicate(*count))
        }
        SimExpr::Slice { base, lo, width } => {
            let v = eval_expr_with_overlay(base, state, locals, overlay, current_time)?;
            Ok(v.slice(*lo, *width))
        }
        SimExpr::DynSelect {
            base,
            index,
            bounds,
            elem_width,
        } => {
            let b = eval_expr_with_overlay(base, state, locals, overlay, current_time)?;
            let i = eval_expr_with_overlay(index, state, locals, overlay, current_time)?;
            eval_expr(
                &SimExpr::DynSelect {
                    base: Box::new(SimExpr::Const(b)),
                    index: Box::new(SimExpr::Const(i)),
                    bounds: *bounds,
                    elem_width: *elem_width,
                },
                state,
                locals,
                current_time,
            )
        }
        SimExpr::Resize { arg, width, signed } => {
            let v = eval_expr_with_overlay(arg, state, locals, overlay, current_time)?;
            Ok(v.resize(*width, *signed))
        }
        SimExpr::CastSign { arg, signed } => {
            let v = eval_expr_with_overlay(arg, state, locals, overlay, current_time)?;
            Ok(v.with_signed(*signed))
        }
        SimExpr::CastFourState { arg, four_state } => {
            let v = eval_expr_with_overlay(arg, state, locals, overlay, current_time)?;
            Ok(if *four_state { v } else { v.to_two_state() })
        }
        SimExpr::Const(_) | SimExpr::Local(_) | SimExpr::SysTime => {
            eval_expr(expr, state, locals, current_time)
        }
    }
}

fn stage_lhs_write(ctx: &mut DataflowCtx<'_>, lhs: &LhsTarget, rhs: &Logic4) -> SimResult<()> {
    match lhs {
        LhsTarget::Signal(sig) => {
            let lay = ctx
                .state
                .layout(sig.0 as usize)
                .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?;
            let mut v = rhs
                .resize(lay.width, rhs.is_signed())
                .with_signed(lay.signed);
            if !lay.four_state {
                v = v.to_two_state();
            }
            ctx.overlay.insert(sig.0, v.clone());
            let s = ctx.seq;
            ctx.seq += 1;
            ctx.log.writes.push(StagedWrite {
                signal: sig.0,
                process: ctx.proc_id.0,
                seq: s,
                value: v,
            });
            Ok(())
        }
        LhsTarget::SignalSlice { sig, lo, width } => {
            let mut cur = if let Some(v) = ctx.overlay.get(&sig.0) {
                v.clone()
            } else {
                ctx.state
                    .read(sig.0 as usize)
                    .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0)))?
            };
            cur.write_slice(*lo, *width, rhs);
            ctx.overlay.insert(sig.0, cur.clone());
            let s = ctx.seq;
            ctx.seq += 1;
            ctx.log.writes.push(StagedWrite {
                signal: sig.0,
                process: ctx.proc_id.0,
                seq: s,
                value: cur,
            });
            Ok(())
        }
        LhsTarget::Local(slot) => {
            let updated = if let Some(prev) = ctx.locals.get(slot) {
                rhs.resize(prev.width(), rhs.is_signed())
                    .with_signed(prev.is_signed())
            } else {
                rhs.clone()
            };
            ctx.locals.insert(*slot, updated);
            Ok(())
        }
        LhsTarget::Concat(parts) => {
            let mut widths = Vec::with_capacity(parts.len());
            for p in parts {
                widths.push(lhs_width(p, ctx.state, &ctx.locals)?);
            }
            let total: u32 = widths.iter().sum();
            let wide = rhs.resize(total.max(1), false);
            let mut bit_cursor = total;
            for (part, w) in parts.iter().zip(widths) {
                bit_cursor -= w;
                let slice = wide.slice(bit_cursor, w);
                stage_lhs_write(ctx, part, &slice)?;
            }
            Ok(())
        }
    }
}

/// Computes the bit width of an [`LhsTarget`].
pub fn lhs_width(
    lhs: &LhsTarget,
    state: &StateBuffer,
    locals: &BTreeMap<LocalSlot, Logic4>,
) -> SimResult<u32> {
    match lhs {
        LhsTarget::Signal(sig) => state
            .layout(sig.0 as usize)
            .map(|l| l.width)
            .ok_or_else(|| SimError::Runtime(format!("invalid signal id {}", sig.0))),
        LhsTarget::SignalSlice { width, .. } => Ok(*width),
        LhsTarget::Local(slot) => locals
            .get(slot)
            .map(Logic4::width)
            .ok_or_else(|| SimError::Runtime(format!("unknown local slot {}", slot.0))),
        LhsTarget::Concat(parts) => {
            let mut sum = 0u32;
            for p in parts {
                sum += lhs_width(p, state, locals)?;
            }
            Ok(sum)
        }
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
    let mut log = PartitionWriteLog::new(partition.id.0);
    for &pid in &partition.processes {
        if active_procs.binary_search(&pid).is_err() {
            continue;
        }
        let Some(p) = design.process(pid) else {
            continue;
        };
        let mut ctx = DataflowCtx {
            proc_id: pid,
            state,
            current_time,
            locals: BTreeMap::new(),
            overlay: BTreeMap::new(),
            seq: 0,
            log: &mut log,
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
        let mut logs = Vec::with_capacity(level.partitions.len());
        for part in &level.partitions {
            let log = eval_partition(design, part, active_procs, state, current_time)?;
            if !log.writes.is_empty() {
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
            return CpuScalarBackend.eval_dataflow_level(
                design,
                level,
                active_procs,
                state,
                current_time,
            );
        }

        let results: Vec<SimResult<PartitionWriteLog>> = self.pool.install(|| {
            ready_parts
                .into_par_iter()
                .map(|part| eval_partition(design, part, active_procs, state, current_time))
                .collect()
        });

        // `rayon::IndexedParallelIterator::collect` preserves input order, which is
        // already canonical `PartitionId` ascending order.
        let mut logs = Vec::with_capacity(results.len());
        for res in results {
            let log = res?;
            if !log.writes.is_empty() {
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
