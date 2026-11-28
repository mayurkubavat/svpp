//! 100% safe Rust IEEE 1800-2023 VPI handle arena, property/value engine, callback scheduler,
//! and simulation loop driving [`svrun::Simulator`].

use std::cell::RefCell;
use std::collections::{BTreeMap, VecDeque};
use std::rc::Rc;

use svrun::ir::{ArrayId, ParamDir, ScopeId, SignalId};
use svrun::{Bit4, DebugSession, Logic4, PhaseHook, Simulator, StopReason};

use crate::constants::{
    vpi_type_name, CB_AFTER_DELAY, CB_AT_START_OF_SIM_TIME, CB_END_OF_SIMULATION, CB_NEXT_SIM_TIME,
    CB_READ_ONLY_SYNCH, CB_READ_WRITE_SYNCH, CB_START_OF_SIMULATION, CB_VALUE_CHANGE, VPI_0, VPI_1,
    VPI_ARRAY, VPI_BIT, VPI_CALLBACK, VPI_CONSTANT, VPI_CONST_TYPE, VPI_DEF_FILE, VPI_DEF_LINE_NO,
    VPI_DEF_NAME, VPI_DIRECTION, VPI_FILE, VPI_FINISH, VPI_FORCE_FLAG, VPI_FULL_NAME,
    VPI_INERTIAL_DELAY, VPI_INOUT, VPI_INPUT, VPI_INSTANCE, VPI_INTERNAL_SCOPE, VPI_INT_CONST,
    VPI_IS_MEMORY, VPI_ITERATOR, VPI_LEFT_RANGE, VPI_LINE_NO, VPI_MEMORY, VPI_MEMORY_WORD,
    VPI_MODULE, VPI_NAME, VPI_NET, VPI_NET_BIT, VPI_NO_DELAY, VPI_NO_DIRECTION, VPI_OUTPUT,
    VPI_PACKAGE, VPI_PARENT, VPI_PORT, VPI_PORTS, VPI_PURE_TRANSPORT_DELAY, VPI_RANGE, VPI_REG,
    VPI_REG_ARRAY, VPI_REG_BIT, VPI_RELEASE_FLAG, VPI_RETURN_EVENT, VPI_RIGHT_RANGE, VPI_SCALAR,
    VPI_SCOPE, VPI_SIGNED, VPI_SIZE, VPI_STOP, VPI_TIME_PRECISION, VPI_TIME_UNIT, VPI_TOP_MODULE,
    VPI_TRANSPORT_DELAY, VPI_TYPE, VPI_UNDEFINED, VPI_VARIABLES, VPI_VECTOR, VPI_X, VPI_Z,
};
use crate::error::{VpiError, VpiResult};

/// Non-zero opaque 32-bit VPI handle index (encoded as `NonZero` pointer in `ffi.rs`).
pub type HandleId = u32;

/// Unique callback registration identifier.
pub type CallbackId = u64;

/// Decoded IEEE 1800-2023 `s_vpi_vecval` chunk (safe mirror of C `s_vpi_vecval`).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct VpiVecVal {
    /// Value plane (`0`=0/Z, `1`=1/X).
    pub aval: u32,
    /// Unknown/Z control plane (`0`=0/1, `1`=Z/X).
    pub bval: u32,
}

/// Safe Rust representation of a VPI object referenced by a `vpiHandle`.
#[derive(Clone, Debug)]
pub enum VpiObject {
    /// Elaborated module/instance scope.
    Scope(ScopeId),
    /// Elaborated signal (net or variable).
    Signal(SignalId),
    /// Single bit-select of a vector signal (`sig[bit_idx]`).
    SignalBit {
        /// Underlying signal.
        sig: SignalId,
        /// Zero-based LSB bit offset.
        bit_idx: u32,
        /// Declared HDL index (`right + bit_idx` or `right - bit_idx`).
        hdl_idx: i32,
    },
    /// Module port view wrapping a signal.
    Port {
        /// Backing signal.
        sig: SignalId,
        /// Port direction.
        dir: ParamDir,
    },
    /// Fixed-size unpacked array (`logic [W-1:0] mem [L:R]`).
    Array(ArrayId),
    /// Single element of a 1-D unpacked array (`mem[hdl_idx]`).
    ArrayElem {
        /// Backing array.
        array: ArrayId,
        /// Flattened element index.
        flat_idx: usize,
        /// Declared HDL index.
        hdl_idx: i32,
    },
    /// Range descriptor `(left, right)`.
    Range {
        /// Left bound.
        left: i32,
        /// Right bound.
        right: i32,
    },
    /// Constant integer (returned by `vpi_handle(vpiLeftRange/vpiRightRange, ...)`).
    IntConst(i32),
    /// Active iterator yielding pre-computed child [`VpiObject`]s.
    Iterator {
        /// Queued objects remaining in this iterator.
        items: VecDeque<VpiObject>,
    },
    /// Registered callback handle.
    Callback(CallbackId),
}

/// Metadata stored for one registered VPI callback (opaque C function pointer & `user_data` stored as `usize`).
#[derive(Clone, Debug)]
pub struct CallbackRecord {
    /// Unique ID.
    pub id: CallbackId,
    /// Handle ID returned by `vpi_register_cb`.
    pub handle_id: HandleId,
    /// IEEE 1800 callback reason (`cbValueChange`, `cbAfterDelay`, `cbReadWriteSynch`, etc.).
    pub reason: i32,
    /// Opaque C callback routine pointer (`*const () as usize`).
    pub cb_rtn: usize,
    /// Opaque C `user_data` pointer (`*mut c_void as usize`).
    pub user_data: usize,
    /// Optional target handle (`cbValueChange`).
    pub obj_handle: HandleId,
    /// Target watched signal/bit/array element for `cbValueChange`.
    pub watch_target: Option<WatchTarget>,
    /// Requested `s_vpi_time.type` when delivering callback (0 if `time == NULL`).
    pub time_type: i32,
    /// Requested `s_vpi_value.format` when delivering callback (0 if `value == NULL`).
    pub value_format: i32,
    /// Scheduled firing timestamp (for timed / synch callbacks).
    pub target_time: u64,
    /// Registration timestamp (for `cbNextSimTime`).
    pub registered_time: u64,
    /// Whether this callback is still active.
    pub active: bool,
}

/// Signal target monitored by a `cbValueChange` callback.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum WatchTarget {
    /// Whole signal.
    Signal(SignalId),
    /// Single bit of a signal.
    SignalBit {
        /// Signal ID.
        sig: SignalId,
        /// Zero-based bit index.
        bit_idx: u32,
    },
    /// Element of an unpacked array.
    ArrayElem {
        /// Array ID.
        array: ArrayId,
        /// Flattened element index.
        flat_idx: usize,
    },
}

/// Payload delivered to `ffi.rs` to invoke one C VPI callback routine outside any `RefCell` borrow.
#[derive(Clone, Debug)]
pub struct CallbackInvocation {
    /// Reason constant.
    pub reason: i32,
    /// C callback function pointer.
    pub cb_rtn: usize,
    /// Opaque C `user_data`.
    pub user_data: usize,
    /// Target handle ID (`0` -> `NULL`).
    pub obj_handle: HandleId,
    /// Requested time type (`0` -> `NULL`).
    pub time_type: i32,
    /// Current simulation timestamp.
    pub sim_time: u64,
    /// Requested value format (`0` -> `NULL`).
    pub value_format: i32,
    /// Optional updated signal value (for `cbValueChange`).
    pub value: Option<Logic4>,
}

/// Scheduled delayed `vpi_put_value` write.
#[derive(Clone, Debug)]
struct DelayedWrite {
    target_time: u64,
    handle_id: HandleId,
    value: Logic4,
}

/// Lightweight safe [`PhaseHook`] capturing every live signal transition for `cbValueChange`.
struct VpiChangeHook {
    changes: Rc<RefCell<Vec<(SignalId, Logic4)>>>,
}

impl PhaseHook for VpiChangeHook {
    fn on_signal_change(&mut self, _time: u64, signal: SignalId, value: &Logic4) -> bool {
        self.changes.borrow_mut().push((signal, value.clone()));
        false
    }
}

/// Configuration for running a simulation under the `svrun-vpi` host.
#[derive(Clone, Debug)]
pub struct VpiRunConfig {
    /// Maximum simulation timestamp (`u64::MAX` for unbounded runs until `vpiFinish`/`$finish`).
    pub max_time: u64,
    /// Simulator `argv` exposed through `vpi_get_vlog_info` (including `+plusargs`).
    pub vlog_argv: Vec<String>,
}

impl Default for VpiRunConfig {
    fn default() -> Self {
        Self {
            max_time: 1_000_000,
            vlog_argv: vec!["svrun-vpi".to_string()],
        }
    }
}

/// Summary returned after a VPI simulation finishes.
#[derive(Clone, Debug)]
pub struct VpiRunOutput {
    /// Captured SystemVerilog `$display` / `$write` / `$strobe` output.
    pub sv_stdout: String,
    /// Captured `vpi_printf` / `vpi_mcd_printf` output.
    pub vpi_stdout: String,
    /// Final simulation timestamp.
    pub end_time: u64,
    /// Reason simulation ended.
    pub stop_reason: StopReason,
}

/// Safe VPI simulation host owning [`Simulator`], handles, callbacks, and delayed writes.
pub struct VpiEngine {
    /// Underlying SystemVerilog simulator.
    pub sim: Simulator,
    /// Simulator CLI arguments exposed via `vpi_get_vlog_info`.
    pub vlog_argv: Vec<String>,
    /// Captured `vpi_printf` text.
    pub vpi_stdout: String,
    /// Shared change queue populated by `VpiChangeHook`.
    changes: Rc<RefCell<Vec<(SignalId, Logic4)>>>,
    /// Handle table (`HandleId` = 1-based index into `handles`).
    handles: Vec<Option<VpiObject>>,
    /// Active & historical callbacks keyed by `CallbackId`.
    callbacks: BTreeMap<CallbackId, CallbackRecord>,
    /// Next callback ID.
    next_cb_id: CallbackId,
    /// Delayed `vpi_put_value` writes queued for future timestamps.
    delayed_writes: Vec<DelayedWrite>,
    /// True while executing inside `cbReadOnlySynch` (rejects `vpi_put_value` per IEEE 1800).
    pub in_read_only: bool,
    /// True if any external VPI write occurred during the current delta/RW phase.
    pub dirty_writes: bool,
    /// Last VPI error message (returned by `vpi_chk_error`, cleared on each new VPI call).
    pub last_error: Option<String>,
    /// Cached bit values for `SignalBit` change detection.
    prev_bit_values: BTreeMap<(SignalId, u32), Bit4>,
    /// True once `vpi_control(vpiFinish)` or `$finish` was requested.
    pub finish_requested: bool,
    /// True once `vpi_control(vpiStop)` or `$stop` was requested.
    pub stop_requested: bool,
}

impl VpiEngine {
    /// Creates a new [`VpiEngine`] wrapping `sim` and installing the change-capture [`PhaseHook`].
    #[must_use]
    pub fn new(mut sim: Simulator, vlog_argv: Vec<String>) -> Self {
        let changes = Rc::new(RefCell::new(Vec::new()));
        sim.set_phase_hook(Some(Box::new(VpiChangeHook {
            changes: Rc::clone(&changes),
        })));
        Self {
            sim,
            vlog_argv,
            vpi_stdout: String::new(),
            changes,
            handles: Vec::new(),
            callbacks: BTreeMap::new(),
            next_cb_id: 1,
            delayed_writes: Vec::new(),
            in_read_only: false,
            dirty_writes: false,
            last_error: None,
            prev_bit_values: BTreeMap::new(),
            finish_requested: false,
            stop_requested: false,
        }
    }

    /// Clears `last_error` at the start of a VPI API call.
    pub fn clear_error(&mut self) {
        self.last_error = None;
    }

    /// Records a VPI error message returned by subsequent `vpi_chk_error`.
    pub fn set_error(&mut self, msg: impl Into<String>) {
        self.last_error = Some(msg.into());
    }

    /// Allocates a new handle for `obj` and returns its 1-based [`HandleId`].
    pub fn alloc_handle(&mut self, obj: VpiObject) -> HandleId {
        self.handles.push(Some(obj));
        self.handles.len() as HandleId
    }

    /// Frees a handle slot.
    pub fn free_handle(&mut self, id: HandleId) -> bool {
        let Some(idx) = id.checked_sub(1).map(|i| i as usize) else {
            return false;
        };
        if let Some(slot) = self.handles.get_mut(idx) {
            if slot.is_some() {
                *slot = None;
                return true;
            }
        }
        false
    }

    /// Borrows the [`VpiObject`] referenced by `id`.
    #[must_use]
    pub fn get_object(&self, id: HandleId) -> Option<&VpiObject> {
        let idx = id.checked_sub(1)? as usize;
        self.handles.get(idx)?.as_ref()
    }

    /// Resolves `name` relative to `scope_handle` (`0` = global / top-level lookup).
    pub fn handle_by_name(&mut self, name: &str, scope_handle: HandleId) -> HandleId {
        self.clear_error();
        let trimmed = name.trim();
        if trimmed.is_empty() {
            return 0;
        }
        let target_path = if scope_handle == 0 {
            trimmed.to_string()
        } else {
            match self.get_object(scope_handle) {
                Some(VpiObject::Scope(sid)) => {
                    let Some(sc) = self.sim.design().scope(*sid) else {
                        return 0;
                    };
                    format!("{}.{trimmed}", sc.full_path)
                }
                _ => return 0,
            }
        };

        let found = self.lookup_object_by_path(&target_path);
        match found {
            Some(obj) => self.alloc_handle(obj),
            None => 0,
        }
    }

    fn lookup_object_by_path(&self, path: &str) -> Option<VpiObject> {
        let design = self.sim.design();
        if let Some(sid) = design.scope_by_path(path) {
            return Some(VpiObject::Scope(sid));
        }
        if let Some(sig_id) = design.signal_by_path(path) {
            return Some(VpiObject::Signal(sig_id));
        }
        if let Some(arr_id) = design.array_by_path(path) {
            return Some(VpiObject::Array(arr_id));
        }
        // Fallback: bare top-module name if path has no dots.
        if !path.contains('.') {
            if let Some(sc) = design
                .scopes
                .iter()
                .find(|s| s.parent.is_none() && (s.name == path || s.module == path))
            {
                return Some(VpiObject::Scope(sc.id));
            }
        }
        None
    }

    /// Resolves indexed child (`vpi_handle_by_index`) on a vector signal or unpacked array.
    pub fn handle_by_index(&mut self, obj_handle: HandleId, index: i32) -> HandleId {
        self.clear_error();
        let Some(obj) = self.get_object(obj_handle).cloned() else {
            return 0;
        };
        let child = match obj {
            VpiObject::Signal(sig) | VpiObject::Port { sig, .. } => {
                let Some((left, right)) = self.sim.design().signal_range(sig) else {
                    return 0;
                };
                let lo = left.min(right);
                let hi = left.max(right);
                if index < lo || index > hi {
                    return 0;
                }
                let bit_idx = if left >= right {
                    (index - right) as u32
                } else {
                    (right - index) as u32
                };
                VpiObject::SignalBit {
                    sig,
                    bit_idx,
                    hdl_idx: index,
                }
            }
            VpiObject::Array(arr_id) => {
                let Some(decl) = self.sim.design().array(arr_id) else {
                    return 0;
                };
                let Some(flat_idx) = decl.flat_index(&[i128::from(index)]) else {
                    return 0;
                };
                VpiObject::ArrayElem {
                    array: arr_id,
                    flat_idx,
                    hdl_idx: index,
                }
            }
            _ => return 0,
        };
        self.alloc_handle(child)
    }

    /// Evaluates a 1-to-1 relationship (`vpi_handle`).
    pub fn handle_rel(&mut self, rel_type: i32, ref_handle: HandleId) -> HandleId {
        self.clear_error();
        let Some(obj) = self.get_object(ref_handle).cloned() else {
            return 0;
        };
        let target = match (rel_type, obj) {
            (VPI_LEFT_RANGE, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                if self.is_signal_scalar(sig) {
                    return 0;
                }
                let (left, _) = self.sim.design().signal_range(sig).unwrap_or((0, 0));
                VpiObject::IntConst(left)
            }
            (VPI_RIGHT_RANGE, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                if self.is_signal_scalar(sig) {
                    return 0;
                }
                let (_, right) = self.sim.design().signal_range(sig).unwrap_or((0, 0));
                VpiObject::IntConst(right)
            }
            (VPI_LEFT_RANGE, VpiObject::Array(arr)) => {
                let left = self
                    .sim
                    .design()
                    .array(arr)
                    .and_then(|d| d.dims.first())
                    .map_or(0, |&(l, _)| l as i32);
                VpiObject::IntConst(left)
            }
            (VPI_RIGHT_RANGE, VpiObject::Array(arr)) => {
                let right = self
                    .sim
                    .design()
                    .array(arr)
                    .and_then(|d| d.dims.first())
                    .map_or(0, |&(_, r)| r as i32);
                VpiObject::IntConst(right)
            }
            (VPI_LEFT_RANGE, VpiObject::Range { left, .. }) => VpiObject::IntConst(left),
            (VPI_RIGHT_RANGE, VpiObject::Range { right, .. }) => VpiObject::IntConst(right),
            (VPI_SCOPE | VPI_PARENT, VpiObject::Scope(sid)) => {
                let Some(parent) = self.sim.design().scope(sid).and_then(|s| s.parent) else {
                    return 0;
                };
                VpiObject::Scope(parent)
            }
            (VPI_SCOPE | VPI_PARENT, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                let Some(scope) = self.sim.design().signal(sig).map(|d| d.scope) else {
                    return 0;
                };
                VpiObject::Scope(scope)
            }
            (VPI_PARENT, VpiObject::SignalBit { sig, .. }) => VpiObject::Signal(sig),
            (VPI_PARENT, VpiObject::ArrayElem { array, .. }) => VpiObject::Array(array),
            (VPI_SCOPE | VPI_PARENT, VpiObject::Array(arr)) => {
                let Some(scope) = self.sim.design().array(arr).map(|d| d.scope) else {
                    return 0;
                };
                VpiObject::Scope(scope)
            }
            _ => return 0,
        };
        self.alloc_handle(target)
    }

    /// Creates a 1-to-many iterator (`vpi_iterate`). Returns `0` (`NULL`) when empty.
    pub fn iterate(&mut self, rel_type: i32, ref_handle: HandleId) -> HandleId {
        self.clear_error();
        let mut items = VecDeque::new();
        let design = self.sim.design();

        if ref_handle == 0 {
            if matches!(rel_type, VPI_MODULE | VPI_INSTANCE) {
                for sc in &design.scopes {
                    if sc.parent.is_none() {
                        items.push_back(VpiObject::Scope(sc.id));
                    }
                }
            }
            // Note: `VPI_PACKAGE` intentionally leaves `items` empty -> returns NULL per IEEE 1800.
            let _ = VPI_PACKAGE;
        } else if let Some(obj) = self.get_object(ref_handle).cloned() {
            match obj {
                VpiObject::Scope(sid) => {
                    if let Some(sc) = design.scope(sid) {
                        match rel_type {
                            VPI_MODULE | VPI_INTERNAL_SCOPE | VPI_INSTANCE => {
                                for &child in &sc.children {
                                    items.push_back(VpiObject::Scope(child));
                                }
                            }
                            VPI_NET => {
                                for &sig_id in &sc.signals {
                                    if design.signal(sig_id).is_some_and(|d| d.is_net) {
                                        items.push_back(VpiObject::Signal(sig_id));
                                    }
                                }
                            }
                            VPI_REG | VPI_VARIABLES => {
                                for &sig_id in &sc.signals {
                                    if design.signal(sig_id).is_some_and(|d| !d.is_net) {
                                        items.push_back(VpiObject::Signal(sig_id));
                                    }
                                }
                            }
                            VPI_REG_ARRAY | VPI_MEMORY => {
                                for arr in &design.arrays {
                                    if arr.scope == sid {
                                        items.push_back(VpiObject::Array(arr.id));
                                    }
                                }
                            }
                            VPI_PORT | VPI_PORTS => {
                                for &sig_id in &sc.signals {
                                    if let Some(dir) = design.signal_port_dir(sig_id) {
                                        items.push_back(VpiObject::Port { sig: sig_id, dir });
                                    }
                                }
                            }
                            _ => {}
                        }
                    }
                }
                VpiObject::Signal(sig) | VpiObject::Port { sig, .. } => match rel_type {
                    VPI_BIT => {
                        if let Some((left, right)) = design.signal_range(sig) {
                            let step: i32 = if left >= right { -1 } else { 1 };
                            let mut idx = left;
                            loop {
                                let bit_idx = if left >= right {
                                    (idx - right) as u32
                                } else {
                                    (right - idx) as u32
                                };
                                items.push_back(VpiObject::SignalBit {
                                    sig,
                                    bit_idx,
                                    hdl_idx: idx,
                                });
                                if idx == right {
                                    break;
                                }
                                idx += step;
                            }
                        }
                    }
                    VPI_RANGE if !self.is_signal_scalar(sig) => {
                        if let Some((left, right)) = design.signal_range(sig) {
                            items.push_back(VpiObject::Range { left, right });
                        }
                    }
                    _ => {}
                },
                VpiObject::Array(arr_id) => {
                    if let Some(decl) = design.array(arr_id) {
                        match rel_type {
                            VPI_RANGE => {
                                for &(l, r) in &decl.dims {
                                    items.push_back(VpiObject::Range {
                                        left: l as i32,
                                        right: r as i32,
                                    });
                                }
                            }
                            VPI_MEMORY_WORD | VPI_REG => {
                                if let Some(&(l, r)) = decl.dims.first() {
                                    let step: i128 = if l <= r { 1 } else { -1 };
                                    let mut idx = l;
                                    let mut flat = 0usize;
                                    loop {
                                        items.push_back(VpiObject::ArrayElem {
                                            array: arr_id,
                                            flat_idx: flat,
                                            hdl_idx: idx as i32,
                                        });
                                        if idx == r {
                                            break;
                                        }
                                        idx += step;
                                        flat += 1;
                                    }
                                }
                            }
                            _ => {}
                        }
                    }
                }
                _ => {}
            }
        }

        if items.is_empty() {
            0
        } else {
            self.alloc_handle(VpiObject::Iterator { items })
        }
    }

    /// Advances an iterator handle (`vpi_scan`), freeing the iterator when exhausted.
    pub fn scan(&mut self, iter_handle: HandleId) -> HandleId {
        self.clear_error();
        let Some(idx) = iter_handle.checked_sub(1).map(|i| i as usize) else {
            return 0;
        };
        let next_obj = match self.handles.get_mut(idx) {
            Some(Some(VpiObject::Iterator { items })) => items.pop_front(),
            _ => return 0,
        };
        if let Some(obj) = next_obj {
            self.alloc_handle(obj)
        } else {
            let _ = self.free_handle(iter_handle);
            0
        }
    }

    fn is_signal_scalar(&self, sig: SignalId) -> bool {
        let design = self.sim.design();
        let Some(decl) = design.signal(sig) else {
            return true;
        };
        decl.width == 1 && !design.signal_ranges.contains_key(&sig)
    }

    fn signal_vpi_type(&self, sig: SignalId) -> i32 {
        let Some(decl) = self.sim.design().signal(sig) else {
            return VPI_REG;
        };
        if decl.is_net {
            VPI_NET
        } else {
            // Note: IEEE 1800 defines `vpiLogicVar == vpiReg == 48`.
            // cocotb's VPI backend maps `vpiReg` seamlessly to GPI_LOGIC (scalar) / GPI_LOGIC_ARRAY (vector).
            VPI_REG
        }
    }

    /// Queries an integer VPI property (`vpi_get` / `vpi_get64`).
    #[allow(clippy::match_same_arms)]
    pub fn get_prop(&mut self, prop: i32, obj_handle: HandleId) -> i64 {
        self.clear_error();
        let design = self.sim.design();

        // Global properties allowed with NULL handle.
        if obj_handle == 0 {
            return match prop {
                VPI_TIME_PRECISION => i64::from(design.time_precision()),
                VPI_TIME_UNIT => i64::from(design.time_unit()),
                _ => i64::from(VPI_UNDEFINED),
            };
        }

        let Some(obj) = self.get_object(obj_handle).cloned() else {
            return i64::from(VPI_UNDEFINED);
        };

        match (prop, obj) {
            (VPI_TIME_PRECISION, _) => i64::from(design.time_precision()),
            (VPI_TIME_UNIT, _) => i64::from(design.time_unit()),

            (VPI_TYPE, VpiObject::Scope(_)) => i64::from(VPI_MODULE),
            (VPI_TYPE, VpiObject::Signal(sig)) => i64::from(self.signal_vpi_type(sig)),
            (VPI_TYPE, VpiObject::SignalBit { sig, .. }) => {
                if design.signal(sig).is_some_and(|d| d.is_net) {
                    i64::from(VPI_NET_BIT)
                } else {
                    i64::from(VPI_REG_BIT)
                }
            }
            (VPI_TYPE, VpiObject::Port { .. }) => i64::from(VPI_PORT),
            (VPI_TYPE, VpiObject::Array(_)) => i64::from(VPI_REG_ARRAY),
            (VPI_TYPE, VpiObject::ArrayElem { .. }) => i64::from(VPI_REG),
            (VPI_TYPE, VpiObject::Range { .. }) => i64::from(VPI_RANGE),
            (VPI_TYPE, VpiObject::IntConst(_)) => i64::from(VPI_CONSTANT),
            (VPI_TYPE, VpiObject::Iterator { .. }) => i64::from(VPI_ITERATOR),
            (VPI_TYPE, VpiObject::Callback(_)) => i64::from(VPI_CALLBACK),

            (VPI_TOP_MODULE, VpiObject::Scope(sid)) => {
                i64::from(design.scope(sid).is_some_and(|s| s.parent.is_none()))
            }

            (VPI_SIZE, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                design.signal(sig).map_or(0, |d| i64::from(d.width))
            }
            (VPI_SIZE, VpiObject::SignalBit { .. }) => 1,
            (VPI_SIZE, VpiObject::Array(arr)) => {
                design.array(arr).map_or(0, |d| d.elem_count() as i64)
            }
            (VPI_SIZE, VpiObject::ArrayElem { array, .. }) => {
                design.array(array).map_or(0, |d| i64::from(d.elem_width))
            }
            (VPI_SIZE, VpiObject::IntConst(_)) => 32,

            (VPI_SCALAR, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                i64::from(self.is_signal_scalar(sig))
            }
            (VPI_SCALAR, VpiObject::SignalBit { .. }) => 1,
            (VPI_SCALAR, VpiObject::ArrayElem { array, .. }) => {
                i64::from(design.array(array).is_some_and(|d| d.elem_width == 1))
            }
            (VPI_VECTOR, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                i64::from(!self.is_signal_scalar(sig))
            }
            (VPI_VECTOR, VpiObject::SignalBit { .. }) => 0,
            (VPI_VECTOR, VpiObject::ArrayElem { array, .. }) => {
                i64::from(design.array(array).is_some_and(|d| d.elem_width > 1))
            }

            (VPI_SIGNED, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                i64::from(design.signal(sig).is_some_and(|d| d.signed))
            }
            (VPI_SIGNED, VpiObject::Array(arr) | VpiObject::ArrayElem { array: arr, .. }) => {
                i64::from(design.array(arr).is_some_and(|d| d.signed))
            }
            (VPI_SIGNED, VpiObject::SignalBit { .. }) => 0,

            (VPI_DIRECTION, VpiObject::Port { dir, .. }) => i64::from(param_dir_to_vpi(dir)),
            (VPI_DIRECTION, VpiObject::Signal(sig)) => i64::from(
                design
                    .signal_port_dir(sig)
                    .map_or(VPI_NO_DIRECTION, param_dir_to_vpi),
            ),

            (VPI_ARRAY | VPI_IS_MEMORY, VpiObject::Array(_)) => 1,
            (VPI_ARRAY | VPI_IS_MEMORY, _) => 0,
            (VPI_CONST_TYPE, VpiObject::IntConst(_)) => i64::from(VPI_INT_CONST),

            (VPI_LINE_NO | VPI_DEF_LINE_NO, VpiObject::Scope(sid)) => design
                .scope_locs
                .get(sid.0 as usize)
                .map_or(0, |l| i64::from(l.line)),
            (VPI_LINE_NO, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => design
                .signal_locs
                .get(sig.0 as usize)
                .map_or(0, |l| i64::from(l.line)),

            _ => i64::from(VPI_UNDEFINED),
        }
    }

    /// Queries a string VPI property (`vpi_get_str`).
    pub fn get_str_prop(&mut self, prop: i32, obj_handle: HandleId) -> Option<String> {
        self.clear_error();
        let design = self.sim.design();
        let obj = self.get_object(obj_handle)?.clone();

        match (prop, obj) {
            (VPI_NAME, VpiObject::Scope(sid)) => design.scope(sid).map(|s| s.name.clone()),
            (VPI_FULL_NAME, VpiObject::Scope(sid)) => {
                design.scope(sid).map(|s| s.full_path.clone())
            }
            (VPI_DEF_NAME, VpiObject::Scope(sid)) => design.scope(sid).map(|s| s.module.clone()),
            (VPI_FILE | VPI_DEF_FILE, VpiObject::Scope(sid)) => design
                .scope_locs
                .get(sid.0 as usize)
                .and_then(|l| design.file_path(l.file))
                .map(str::to_string),

            (VPI_NAME, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                design.signal(sig).map(|d| d.name.clone())
            }
            (VPI_FULL_NAME, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                design.signal(sig).map(|d| d.full_path.clone())
            }
            (VPI_FILE, VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => design
                .signal_locs
                .get(sig.0 as usize)
                .and_then(|l| design.file_path(l.file))
                .map(str::to_string),

            (VPI_NAME, VpiObject::SignalBit { sig, hdl_idx, .. }) => {
                design.signal(sig).map(|d| format!("{}[{hdl_idx}]", d.name))
            }
            (VPI_FULL_NAME, VpiObject::SignalBit { sig, hdl_idx, .. }) => design
                .signal(sig)
                .map(|d| format!("{}[{hdl_idx}]", d.full_path)),

            (VPI_NAME, VpiObject::Array(arr)) => design.array(arr).map(|d| d.name.clone()),
            (VPI_FULL_NAME, VpiObject::Array(arr)) => {
                design.array(arr).map(|d| d.full_path.clone())
            }

            (VPI_NAME, VpiObject::ArrayElem { array, hdl_idx, .. }) => design
                .array(array)
                .map(|d| format!("{}[{hdl_idx}]", d.name)),
            (VPI_FULL_NAME, VpiObject::ArrayElem { array, hdl_idx, .. }) => design
                .array(array)
                .map(|d| format!("{}[{hdl_idx}]", d.full_path)),

            (VPI_TYPE, _) => {
                let ty = self.get_prop(VPI_TYPE, obj_handle) as i32;
                Some(vpi_type_name(ty).to_string())
            }
            _ => None,
        }
    }

    /// Reads the live 4-state [`Logic4`] value of a signal, bit, array element, or constant handle.
    pub fn read_handle_value(&mut self, obj_handle: HandleId) -> Option<Logic4> {
        self.clear_error();
        let obj = self.get_object(obj_handle)?.clone();
        match obj {
            VpiObject::Signal(sig) | VpiObject::Port { sig, .. } => self.sim.read_signal(sig),
            VpiObject::SignalBit { sig, bit_idx, .. } => {
                let v = self.sim.read_signal(sig)?;
                Some(Logic4::filled(1, false, v.bit(bit_idx)))
            }
            VpiObject::ArrayElem {
                array, flat_idx, ..
            } => self.sim.read_array_elem(array, flat_idx),
            VpiObject::IntConst(n) => Some(Logic4::from_i64(32, true, i64::from(n))),
            _ => None,
        }
    }

    /// Writes `value` to `obj_handle` respecting VPI delay & force/release flags.
    pub fn put_handle_value(
        &mut self,
        obj_handle: HandleId,
        value: &Logic4,
        delay_ticks: Option<u64>,
        flags: i32,
    ) -> bool {
        self.clear_error();
        if self.in_read_only {
            self.set_error("vpi_put_value is illegal during cbReadOnlySynch");
            return false;
        }
        let base_flag = flags & !VPI_RETURN_EVENT;
        let Some(obj) = self.get_object(obj_handle).cloned() else {
            self.set_error("invalid handle passed to vpi_put_value");
            return false;
        };

        if base_flag == VPI_RELEASE_FLAG {
            return match obj {
                VpiObject::Signal(sig) | VpiObject::Port { sig, .. } => {
                    match self.sim.release_signal_external(sig) {
                        Ok(()) => {
                            self.dirty_writes = true;
                            true
                        }
                        Err(e) => {
                            self.set_error(e.to_string());
                            false
                        }
                    }
                }
                _ => {
                    self.set_error("vpiReleaseFlag requires a signal handle");
                    false
                }
            };
        }

        if base_flag == VPI_FORCE_FLAG {
            return match obj {
                VpiObject::Signal(sig) | VpiObject::Port { sig, .. } => {
                    let coerced = self.coerce_for_signal(sig, value);
                    match self.sim.force_signal_external(sig, &coerced) {
                        Ok(()) => {
                            self.dirty_writes = true;
                            true
                        }
                        Err(e) => {
                            self.set_error(e.to_string());
                            false
                        }
                    }
                }
                _ => {
                    self.set_error("vpiForceFlag requires a signal handle");
                    false
                }
            };
        }

        // Delayed inertial / transport writes with delay > 0.
        if matches!(
            base_flag,
            VPI_INERTIAL_DELAY | VPI_TRANSPORT_DELAY | VPI_PURE_TRANSPORT_DELAY
        ) {
            if let Some(d) = delay_ticks.filter(|&dt| dt > 0) {
                let target_time = self.sim.current_time().saturating_add(d);
                if base_flag == VPI_INERTIAL_DELAY {
                    self.delayed_writes
                        .retain(|w| w.handle_id != obj_handle || w.target_time < target_time);
                }
                self.delayed_writes.push(DelayedWrite {
                    target_time,
                    handle_id: obj_handle,
                    value: value.clone(),
                });
                return true;
            }
        }

        // Immediate deposit (`vpiNoDelay` or zero-delay inertial/transport write).
        let _ = VPI_NO_DELAY;
        self.apply_immediate_write(&obj, value)
    }

    fn coerce_for_signal(&self, sig: SignalId, value: &Logic4) -> Logic4 {
        let Some(decl) = self.sim.design().signal(sig) else {
            return value.clone();
        };
        let resized = value
            .resize(decl.width, value.is_signed())
            .with_signed(decl.signed);
        if decl.four_state {
            resized
        } else {
            resized.to_two_state()
        }
    }

    fn apply_immediate_write(&mut self, obj: &VpiObject, value: &Logic4) -> bool {
        match *obj {
            VpiObject::Signal(sig) | VpiObject::Port { sig, .. } => {
                let coerced = self.coerce_for_signal(sig, value);
                match self.sim.write_signal_external(sig, &coerced) {
                    Ok(changed) => {
                        if changed {
                            self.dirty_writes = true;
                        }
                        true
                    }
                    Err(e) => {
                        self.set_error(e.to_string());
                        false
                    }
                }
            }
            VpiObject::SignalBit { sig, bit_idx, .. } => {
                let Some(mut cur) = self.sim.read_signal(sig) else {
                    self.set_error("unable to read parent signal for bit write");
                    return false;
                };
                cur.set_bit(bit_idx, value.bit(0));
                match self.sim.write_signal_external(sig, &cur) {
                    Ok(changed) => {
                        if changed {
                            self.dirty_writes = true;
                        }
                        true
                    }
                    Err(e) => {
                        self.set_error(e.to_string());
                        false
                    }
                }
            }
            VpiObject::ArrayElem {
                array, flat_idx, ..
            } => match self.sim.write_array_elem_external(array, flat_idx, value) {
                Ok(changed) => {
                    if changed {
                        self.dirty_writes = true;
                    }
                    true
                }
                Err(e) => {
                    self.set_error(e.to_string());
                    false
                }
            },
            _ => {
                self.set_error("target object is not writable via vpi_put_value");
                false
            }
        }
    }

    /// Registers a VPI callback and returns its newly allocated [`HandleId`].
    #[allow(clippy::too_many_arguments)]
    pub fn register_cb(
        &mut self,
        reason: i32,
        cb_rtn: usize,
        user_data: usize,
        obj_handle: HandleId,
        time_type: i32,
        time_val: u64,
        value_format: i32,
    ) -> HandleId {
        self.clear_error();
        if cb_rtn == 0 {
            self.set_error("null callback function pointer");
            return 0;
        }
        let now = self.sim.current_time();
        let watch_target = if reason == CB_VALUE_CHANGE {
            match self.get_object(obj_handle).cloned() {
                Some(VpiObject::Signal(sig) | VpiObject::Port { sig, .. }) => {
                    Some(WatchTarget::Signal(sig))
                }
                Some(VpiObject::SignalBit { sig, bit_idx, .. }) => {
                    if let Some(cur) = self.sim.read_signal(sig) {
                        self.prev_bit_values
                            .insert((sig, bit_idx), cur.bit(bit_idx));
                    }
                    Some(WatchTarget::SignalBit { sig, bit_idx })
                }
                Some(VpiObject::ArrayElem {
                    array, flat_idx, ..
                }) => Some(WatchTarget::ArrayElem { array, flat_idx }),
                _ => {
                    self.set_error("cbValueChange requires a valid signal handle");
                    return 0;
                }
            }
        } else {
            None
        };

        let target_time = match reason {
            CB_AFTER_DELAY | CB_READ_WRITE_SYNCH | CB_READ_ONLY_SYNCH => {
                now.saturating_add(time_val)
            }
            CB_AT_START_OF_SIM_TIME => time_val,
            _ => now,
        };

        let cb_id = self.next_cb_id;
        self.next_cb_id += 1;
        let handle_id = self.alloc_handle(VpiObject::Callback(cb_id));
        self.callbacks.insert(
            cb_id,
            CallbackRecord {
                id: cb_id,
                handle_id,
                reason,
                cb_rtn,
                user_data,
                obj_handle,
                watch_target,
                time_type,
                value_format,
                target_time,
                registered_time: now,
                active: true,
            },
        );
        handle_id
    }

    /// Removes a previously registered callback (`vpi_remove_cb`).
    pub fn remove_cb(&mut self, cb_handle: HandleId) -> bool {
        self.clear_error();
        let Some(VpiObject::Callback(cb_id)) = self.get_object(cb_handle).cloned() else {
            return false;
        };
        let removed = self.callbacks.remove(&cb_id).is_some();
        let _ = self.free_handle(cb_handle);
        removed
    }

    /// Handles `vpi_control(vpiFinish | vpiStop | vpiReset)`.
    pub fn control(&mut self, op: i32) -> bool {
        self.clear_error();
        match op {
            VPI_FINISH => {
                self.finish_requested = true;
                self.sim.request_finish();
                true
            }
            VPI_STOP => {
                self.stop_requested = true;
                self.sim.request_stop();
                true
            }
            _ => false,
        }
    }

    /// Pops one-shot callbacks matching `reason` and optional `target_time` (in FIFO registration order).
    pub fn pop_callbacks(
        &mut self,
        reason: i32,
        target_time: Option<u64>,
    ) -> Vec<CallbackInvocation> {
        let now = self.sim.current_time();
        let matching_ids: Vec<CallbackId> = self
            .callbacks
            .iter()
            .filter_map(|(&id, cb)| {
                if !cb.active || cb.reason != reason {
                    return None;
                }
                if let Some(t) = target_time {
                    if cb.target_time != t {
                        return None;
                    }
                }
                if reason == CB_NEXT_SIM_TIME && now <= cb.registered_time {
                    return None;
                }
                Some(id)
            })
            .collect();

        let mut out = Vec::with_capacity(matching_ids.len());
        for id in matching_ids {
            if let Some(cb) = self.callbacks.remove(&id) {
                let _ = self.free_handle(cb.handle_id);
                out.push(CallbackInvocation {
                    reason: cb.reason,
                    cb_rtn: cb.cb_rtn,
                    user_data: cb.user_data,
                    obj_handle: cb.obj_handle,
                    time_type: cb.time_type,
                    sim_time: now,
                    value_format: cb.value_format,
                    value: None,
                });
            }
        }
        out
    }

    /// Drains all signal changes recorded by `VpiChangeHook` and returns matching `cbValueChange`
    /// callback invocations (keeping persistent `cbValueChange` registrations active).
    pub fn drain_value_change_callbacks(&mut self) -> Vec<CallbackInvocation> {
        let raw_changes: Vec<(SignalId, Logic4)> = std::mem::take(&mut *self.changes.borrow_mut());
        if raw_changes.is_empty() {
            return Vec::new();
        }
        // Deduplicate per signal within one delta keeping the latest settled value.
        let mut latest: BTreeMap<SignalId, Logic4> = BTreeMap::new();
        for (sig, val) in raw_changes {
            latest.insert(sig, val);
        }

        let now = self.sim.current_time();
        let mut out = Vec::new();
        let cb_snapshot: Vec<CallbackRecord> = self
            .callbacks
            .values()
            .filter(|cb| cb.active && cb.reason == CB_VALUE_CHANGE)
            .cloned()
            .collect();

        for cb in cb_snapshot {
            match cb.watch_target {
                Some(WatchTarget::Signal(sig)) => {
                    if let Some(val) = latest.get(&sig) {
                        out.push(CallbackInvocation {
                            reason: cb.reason,
                            cb_rtn: cb.cb_rtn,
                            user_data: cb.user_data,
                            obj_handle: cb.obj_handle,
                            time_type: cb.time_type,
                            sim_time: now,
                            value_format: cb.value_format,
                            value: Some(val.clone()),
                        });
                    }
                }
                Some(WatchTarget::SignalBit { sig, bit_idx }) => {
                    if let Some(val) = latest.get(&sig) {
                        let new_bit = val.bit(bit_idx);
                        let prev = self.prev_bit_values.insert((sig, bit_idx), new_bit);
                        if prev != Some(new_bit) {
                            out.push(CallbackInvocation {
                                reason: cb.reason,
                                cb_rtn: cb.cb_rtn,
                                user_data: cb.user_data,
                                obj_handle: cb.obj_handle,
                                time_type: cb.time_type,
                                sim_time: now,
                                value_format: cb.value_format,
                                value: Some(Logic4::filled(1, false, new_bit)),
                            });
                        }
                    }
                }
                _ => {}
            }
        }
        out
    }

    /// Commits any delayed `vpi_put_value` writes scheduled for `time`.
    pub fn apply_delayed_writes_at(&mut self, time: u64) {
        let mut due = Vec::new();
        let mut remaining = Vec::new();
        for w in std::mem::take(&mut self.delayed_writes) {
            if w.target_time <= time {
                due.push(w);
            } else {
                remaining.push(w);
            }
        }
        self.delayed_writes = remaining;
        for w in due {
            if let Some(obj) = self.get_object(w.handle_id).cloned() {
                let _ = self.apply_immediate_write(&obj, &w.value);
            }
        }
    }

    /// Returns `true` if there are any zero-delay callbacks due at `time`.
    #[must_use]
    pub fn has_rw_or_delay_at(&self, time: u64) -> bool {
        self.callbacks.values().any(|cb| {
            cb.active
                && matches!(cb.reason, CB_AFTER_DELAY | CB_READ_WRITE_SYNCH)
                && cb.target_time == time
        })
    }

    /// Returns `true` if there are any `cbReadOnlySynch` callbacks due at `time`.
    #[must_use]
    pub fn has_readonly_at(&self, time: u64) -> bool {
        self.callbacks
            .values()
            .any(|cb| cb.active && cb.reason == CB_READ_ONLY_SYNCH && cb.target_time == time)
    }

    /// Computes the earliest future timestamp (`>= min_time`) with any SV event, VPI timer/synch
    /// callback, or delayed VPI write.
    #[must_use]
    pub fn next_scheduled_time(&self, current_time: u64, allow_current: bool) -> Option<u64> {
        let mut best: Option<u64> = None;
        let mut consider = |t: u64| {
            if !allow_current && t <= current_time {
                return;
            }
            best = Some(best.map_or(t, |b| b.min(t)));
        };

        if let Some(sv_t) = self.sim.next_event_time() {
            consider(sv_t);
        }
        for w in &self.delayed_writes {
            consider(w.target_time);
        }
        for cb in self.callbacks.values() {
            if !cb.active {
                continue;
            }
            match cb.reason {
                CB_AFTER_DELAY
                | CB_READ_WRITE_SYNCH
                | CB_READ_ONLY_SYNCH
                | CB_AT_START_OF_SIM_TIME => {
                    consider(cb.target_time);
                }
                _ => {}
            }
        }
        best
    }
}

/// Converts a [`Logic4`] to an exact MSB-first VPI binary string (`'0'`, `'1'`, `'x'`, `'z'`).
#[must_use]
pub fn logic4_to_vpi_bin_str(val: &Logic4) -> String {
    let w = val.width().max(1);
    let mut s = String::with_capacity(w as usize);
    for bit in (0..w).rev() {
        let ch = match val.bit(bit) {
            Bit4::Zero => '0',
            Bit4::One => '1',
            Bit4::X => 'x',
            Bit4::Z => 'z',
        };
        s.push(ch);
    }
    s
}

/// Parses an MSB-first VPI binary string (`"01xz"`) into a [`Logic4`] of `width` bits.
#[must_use]
pub fn vpi_bin_str_to_logic4(s: &str, width: u32, signed: bool) -> Logic4 {
    let w = width.max(1);
    let mut out = Logic4::zero(w, signed);
    let chars: Vec<char> = s
        .chars()
        .filter(|&c| c != '_' && !c.is_whitespace())
        .collect();
    for (idx_from_lsb, &ch) in chars.iter().rev().enumerate() {
        if idx_from_lsb >= w as usize {
            break;
        }
        let b = match ch {
            '0' => Bit4::Zero,
            '1' => Bit4::One,
            'z' | 'Z' | '?' => Bit4::Z,
            _ => Bit4::X,
        };
        out.set_bit(idx_from_lsb as u32, b);
    }
    out
}

/// Parses an MSB-first VPI hex string into a [`Logic4`] of `width` bits.
#[must_use]
pub fn vpi_hex_str_to_logic4(s: &str, width: u32, signed: bool) -> Logic4 {
    let w = width.max(1);
    let mut out = Logic4::zero(w, signed);
    let chars: Vec<char> = s
        .chars()
        .filter(|&c| c != '_' && !c.is_whitespace())
        .collect();
    for (nib_idx, &ch) in chars.iter().rev().enumerate() {
        let base = (nib_idx as u32).saturating_mul(4);
        if base >= w {
            break;
        }
        match ch {
            'x' | 'X' => {
                for b in 0..4u32 {
                    if base + b < w {
                        out.set_bit(base + b, Bit4::X);
                    }
                }
            }
            'z' | 'Z' | '?' => {
                for b in 0..4u32 {
                    if base + b < w {
                        out.set_bit(base + b, Bit4::Z);
                    }
                }
            }
            _ => {
                let d = ch.to_digit(16).unwrap_or(0);
                for b in 0..4u32 {
                    if base + b < w {
                        out.set_bit(
                            base + b,
                            if (d >> b) & 1 != 0 {
                                Bit4::One
                            } else {
                                Bit4::Zero
                            },
                        );
                    }
                }
            }
        }
    }
    out
}

/// Converts a [`Logic4`] into IEEE 1800 `s_vpi_vecval` chunks (`aval = val ^ xz, bval = xz`).
#[must_use]
pub fn logic4_to_vpi_vecvals(val: &Logic4) -> Vec<VpiVecVal> {
    let nwords = val.width().max(1).div_ceil(32) as usize;
    let v_words = val.val_words();
    let xz_words = val.xz_words();
    let mut out = Vec::with_capacity(nwords);
    for i in 0..nwords {
        let v = v_words.get(i).copied().unwrap_or(0);
        let xz = xz_words.get(i).copied().unwrap_or(0);
        out.push(VpiVecVal {
            aval: v ^ xz,
            bval: xz,
        });
    }
    out
}

/// Converts IEEE 1800 `s_vpi_vecval` chunks back into [`Logic4`] (`val = aval ^ bval, xz = bval`).
#[must_use]
pub fn vpi_vecvals_to_logic4(chunks: &[VpiVecVal], width: u32, signed: bool) -> Logic4 {
    let w = width.max(1);
    let nwords = w.div_ceil(32) as usize;
    let mut val = vec![0u32; nwords];
    let mut xz = vec![0u32; nwords];
    for i in 0..nwords {
        let c = chunks.get(i).copied().unwrap_or_default();
        val[i] = c.aval ^ c.bval;
        xz[i] = c.bval;
    }
    let rem = w % 32;
    if rem != 0 {
        let mask = (1u32 << rem) - 1;
        if let Some(last) = val.last_mut() {
            *last &= mask;
        }
        if let Some(last) = xz.last_mut() {
            *last &= mask;
        }
    }
    Logic4::from_planes(w, signed, val, xz)
}

/// Converts a [`Bit4`] to IEEE 1800 scalar constant (`vpi0`/`vpi1`/`vpiZ`/`vpiX`).
#[must_use]
pub const fn bit4_to_vpi_scalar(b: Bit4) -> i32 {
    match b {
        Bit4::Zero => VPI_0,
        Bit4::One => VPI_1,
        Bit4::Z => VPI_Z,
        Bit4::X => VPI_X,
    }
}

/// Converts an IEEE 1800 scalar constant into [`Bit4`].
#[must_use]
pub const fn vpi_scalar_to_bit4(s: i32) -> Bit4 {
    match s {
        VPI_0 => Bit4::Zero,
        VPI_1 => Bit4::One,
        VPI_Z => Bit4::Z,
        _ => Bit4::X,
    }
}

const fn param_dir_to_vpi(dir: ParamDir) -> i32 {
    match dir {
        ParamDir::Input => VPI_INPUT,
        ParamDir::Output => VPI_OUTPUT,
        ParamDir::Inout | ParamDir::Ref => VPI_INOUT,
    }
}

/// Drives the full IEEE 1800-2023 VPI simulation loop using a safe callback-invoker closure
/// (implemented by `ffi.rs` so `engine.rs` stays 100% `unsafe`-free!).
pub fn drive_vpi_loop<F>(
    engine: &RefCell<VpiEngine>,
    max_time: u64,
    mut invoke_cb: F,
) -> VpiResult<VpiRunOutput>
where
    F: FnMut(&CallbackInvocation),
{
    const MAX_DELTAS_PER_TIME: u32 = 100_000;

    // 1. Initialize time-0 state and initial processes.
    engine.borrow_mut().sim.initialize()?;

    // 2. Fire cbStartOfSimulation callbacks at time 0.
    loop {
        let start_cbs = engine
            .borrow_mut()
            .pop_callbacks(CB_START_OF_SIMULATION, None);
        if start_cbs.is_empty() {
            break;
        }
        for cb in &start_cbs {
            invoke_cb(cb);
        }
    }

    // 3. Main timestamp loop.
    let final_reason;
    let mut is_first_slot = true;

    loop {
        {
            let eng = engine.borrow();
            if eng.finish_requested || eng.sim.is_finished() {
                final_reason = StopReason::Finished;
                break;
            }
            if eng.stop_requested {
                final_reason = StopReason::Stopped;
                break;
            }
        }

        let (cur_time, next_t_opt) = {
            let eng = engine.borrow();
            let ct = eng.sim.current_time();
            let nt = if is_first_slot {
                is_first_slot = false;
                eng.next_scheduled_time(0, true)
            } else {
                eng.next_scheduled_time(ct, false)
            };
            (ct, nt)
        };

        let Some(next_t) = next_t_opt else {
            final_reason = StopReason::NoEvents;
            break;
        };
        if next_t > max_time {
            final_reason = StopReason::TimeLimit;
            break;
        }

        // Advance time if moving forward.
        if next_t > cur_time {
            engine.borrow_mut().sim.advance_time_to(next_t)?;

            // Fire cbNextSimTime and cbAtStartOfSimTime at `next_t`.
            let next_sim_cbs = engine.borrow_mut().pop_callbacks(CB_NEXT_SIM_TIME, None);
            for cb in &next_sim_cbs {
                invoke_cb(cb);
            }
            let start_t_cbs = engine
                .borrow_mut()
                .pop_callbacks(CB_AT_START_OF_SIM_TIME, Some(next_t));
            for cb in &start_t_cbs {
                invoke_cb(cb);
            }
        }

        // Apply any delayed vpi_put_value writes scheduled for `next_t`.
        engine.borrow_mut().apply_delayed_writes_at(next_t);

        // Delta + ReadWriteSynch convergence loop at timestamp `next_t`.
        let mut deltas = 0u32;
        loop {
            deltas += 1;
            if deltas > MAX_DELTAS_PER_TIME {
                return Err(VpiError::Runtime(format!(
                    "VPI zero-delay loop exceeded {MAX_DELTAS_PER_TIME} iterations at time {next_t}"
                )));
            }

            // Fire any cbAfterDelay scheduled for `next_t`.
            let delay_cbs = engine
                .borrow_mut()
                .pop_callbacks(CB_AFTER_DELAY, Some(next_t));
            for cb in &delay_cbs {
                invoke_cb(cb);
                if engine.borrow().finish_requested || engine.borrow().stop_requested {
                    break;
                }
            }
            if engine.borrow().finish_requested || engine.borrow().stop_requested {
                break;
            }

            // Drain all SV Active/Inactive/NBA deltas at `next_t`, firing cbValueChange after each delta.
            loop {
                let has_sv = engine.borrow().sim.has_events_at_current_time();
                if has_sv {
                    let step_res = engine
                        .borrow_mut()
                        .sim
                        .step_single_delta_at_current_time()?;
                    if step_res == StopReason::Finished {
                        engine.borrow_mut().finish_requested = true;
                        break;
                    }
                    if step_res == StopReason::Stopped {
                        engine.borrow_mut().stop_requested = true;
                        break;
                    }
                }

                // Fire cbValueChange callbacks for signals changed in this delta (or by VPI puts).
                let vc_cbs = engine.borrow_mut().drain_value_change_callbacks();
                let had_vc = !vc_cbs.is_empty();
                for cb in &vc_cbs {
                    invoke_cb(cb);
                    if engine.borrow().finish_requested || engine.borrow().stop_requested {
                        break;
                    }
                }
                if engine.borrow().finish_requested || engine.borrow().stop_requested {
                    break;
                }

                let more_sv = engine.borrow().sim.has_events_at_current_time();
                if !more_sv && !had_vc {
                    break;
                }
            }

            if engine.borrow().finish_requested || engine.borrow().stop_requested {
                break;
            }

            // Fire cbReadWriteSynch callbacks scheduled for `next_t`.
            let rw_cbs = engine
                .borrow_mut()
                .pop_callbacks(CB_READ_WRITE_SYNCH, Some(next_t));
            if !rw_cbs.is_empty() {
                engine.borrow_mut().dirty_writes = false;
                for cb in &rw_cbs {
                    invoke_cb(cb);
                    if engine.borrow().finish_requested || engine.borrow().stop_requested {
                        break;
                    }
                }
                if engine.borrow().finish_requested || engine.borrow().stop_requested {
                    break;
                }
                // Re-enter delta loop to settle any SV effects / cbValueChange / further RW cbs.
                continue;
            }

            let still_active = {
                let eng = engine.borrow();
                eng.sim.has_events_at_current_time()
                    || eng.has_rw_or_delay_at(next_t)
                    || !eng.changes.borrow().is_empty()
            };
            if !still_active {
                break;
            }
        }

        if engine.borrow().finish_requested || engine.borrow().stop_requested {
            continue;
        }

        // Postponed / cbReadOnlySynch region at `next_t`.
        {
            let mut eng = engine.borrow_mut();
            let _ = eng.sim.run_postponed_at_current_time()?;
            eng.in_read_only = true;
        }
        loop {
            let ro_cbs = engine
                .borrow_mut()
                .pop_callbacks(CB_READ_ONLY_SYNCH, Some(next_t));
            if ro_cbs.is_empty() {
                break;
            }
            for cb in &ro_cbs {
                invoke_cb(cb);
                if engine.borrow().finish_requested || engine.borrow().stop_requested {
                    break;
                }
            }
            if engine.borrow().finish_requested || engine.borrow().stop_requested {
                break;
            }
        }
        engine.borrow_mut().in_read_only = false;
    }

    // 4. Fire cbEndOfSimulation callbacks.
    let end_cbs = engine
        .borrow_mut()
        .pop_callbacks(CB_END_OF_SIMULATION, None);
    for cb in &end_cbs {
        invoke_cb(cb);
    }

    // 5. Finalize waveform trace sink and collect output summary.
    let mut eng = engine.borrow_mut();
    eng.sim.finish_trace()?;
    Ok(VpiRunOutput {
        sv_stdout: eng.sim.stdout().to_string(),
        vpi_stdout: eng.vpi_stdout.clone(),
        end_time: eng.sim.current_time(),
        stop_reason: final_reason,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn vpi_bin_str_and_vecval_four_state_roundtrip() {
        let l = vpi_bin_str_to_logic4("10xz01XZ", 8, false);
        assert_eq!(logic4_to_vpi_bin_str(&l), "10xz01xz");

        let vecs = logic4_to_vpi_vecvals(&l);
        let back = vpi_vecvals_to_logic4(&vecs, 8, false);
        assert_eq!(back, l);
    }
}
