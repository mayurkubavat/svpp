//! Isolated `unsafe` IEEE 1800-2023 VPI C ABI boundary for `svrun-vpi`.
//!
//! All `unsafe` blocks in `crates/svrun-vpi` are confined strictly to this module.
//! Exports all standard IEEE 1800-2023 VPI symbols (`vpi_handle`, `vpi_handle_by_name`,
//! `vpi_handle_by_index`, `vpi_iterate`, `vpi_scan`, `vpi_free_object`, `vpi_release_handle`,
//! `vpi_get`, `vpi_get64`, `vpi_get_str`, `vpi_get_value`, `vpi_put_value`, `vpi_get_time`,
//! `vpi_register_cb`, `vpi_remove_cb`, `vpi_control`, `vpi_get_vlog_info`, `vpi_chk_error`,
//! `vpi_printf`, `vpi_mcd_printf`) so standard VPI plugins and `cocotb 2.1.0` (`libcocotbvpi_*.so`)
//! load and drive `svrun` directly.

use std::cell::RefCell;
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::path::Path;

use svrun::{Logic4, Simulator};

use crate::constants::{
    VPI_BIN_STR_VAL, VPI_DEC_STR_VAL, VPI_ERROR, VPI_HEX_STR_VAL, VPI_INT_VAL, VPI_OBJ_TYPE_VAL,
    VPI_OCT_STR_VAL, VPI_PLI, VPI_REAL_VAL, VPI_SCALAR_VAL, VPI_SCALED_REAL_TIME, VPI_SIM_TIME,
    VPI_STRING_VAL, VPI_SUPPRESS_TIME, VPI_SUPPRESS_VAL, VPI_VECTOR_VAL,
};
use crate::engine::{
    bit4_to_vpi_scalar, drive_vpi_loop, logic4_to_vpi_bin_str, logic4_to_vpi_vecvals,
    vpi_bin_str_to_logic4, vpi_hex_str_to_logic4, vpi_scalar_to_bit4, vpi_vecvals_to_logic4,
    CallbackInvocation, HandleId, VpiEngine, VpiRunConfig, VpiRunOutput, VpiVecVal,
};
use crate::error::{VpiError, VpiResult};

#[cfg(target_os = "macos")]
const RTLD_NOW: c_int = 0x2;
#[cfg(target_os = "macos")]
const RTLD_GLOBAL: c_int = 0x8;
#[cfg(not(target_os = "macos"))]
const RTLD_NOW: c_int = 0x2;
#[cfg(not(target_os = "macos"))]
const RTLD_GLOBAL: c_int = 0x100;

/// Opaque IEEE 1800 `vpiHandle` (`PLI_UINT32 *`).
pub type VpiHandle = *mut u32;

/// IEEE 1800 `s_vpi_time`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SVpiTime {
    /// Time representation (`vpiSimTime`, `vpiScaledRealTime`, `vpiSuppressTime`).
    pub ty: i32,
    /// Upper 32 bits of simulation time.
    pub high: u32,
    /// Lower 32 bits of simulation time.
    pub low: u32,
    /// Scaled real time.
    pub real: f64,
}

/// Union payload inside IEEE 1800 `s_vpi_value`.
#[repr(C)]
#[derive(Clone, Copy)]
pub union SVpiValueUnion {
    /// String value (`vpiBinStrVal`, `vpiHexStrVal`, `vpiDecStrVal`, `vpiStringVal`, etc.).
    pub str_ptr: *mut c_char,
    /// Scalar (`vpiScalarVal`).
    pub scalar: i32,
    /// Integer (`vpiIntVal`).
    pub integer: i32,
    /// Real (`vpiRealVal`).
    pub real: f64,
    /// Time pointer (`vpiTimeVal`).
    pub time: *mut SVpiTime,
    /// Vector pointer (`vpiVectorVal`).
    pub vector: *mut VpiVecVal,
    /// Opaque pointer.
    pub misc: *mut c_void,
}

/// IEEE 1800 `s_vpi_value`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SVpiValue {
    /// Requested or supplied format (`vpiBinStrVal`, `vpiIntVal`, `vpiVectorVal`, ...).
    pub format: i32,
    /// Format-specific value payload.
    pub value: SVpiValueUnion,
}

/// IEEE 1800 `s_cb_data`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SCbData {
    /// Callback reason (`cbValueChange`, `cbAfterDelay`, ...).
    pub reason: i32,
    /// C callback function pointer.
    pub cb_rtn: Option<extern "C" fn(*mut SCbData) -> i32>,
    /// Target object handle.
    pub obj: VpiHandle,
    /// Optional time struct pointer.
    pub time: *mut SVpiTime,
    /// Optional value struct pointer.
    pub value: *mut SVpiValue,
    /// Index (for memory words).
    pub index: i32,
    /// User-supplied opaque pointer.
    pub user_data: *mut c_char,
}

/// IEEE 1800 `s_vpi_vlog_info`.
#[repr(C)]
pub struct SVpiVlogInfo {
    /// Argument count.
    pub argc: i32,
    /// Argument vector.
    pub argv: *mut *mut c_char,
    /// Simulator product name.
    pub product: *mut c_char,
    /// Simulator version string.
    pub version: *mut c_char,
}

/// IEEE 1800 `s_vpi_error_info`.
#[repr(C)]
pub struct SVpiErrorInfo {
    /// State (`vpiCompile`, `vpiPLI`, `vpiRun`).
    pub state: i32,
    /// Severity level (`vpiNotice`, `vpiWarning`, `vpiError`, ...).
    pub level: i32,
    /// Human-readable error message.
    pub message: *mut c_char,
    /// Simulator product string.
    pub product: *mut c_char,
    /// Error code string.
    pub code: *mut c_char,
    /// File name.
    pub file: *mut c_char,
    /// Line number.
    pub line: i32,
}

extern "C" {
    fn dlopen(filename: *const c_char, flag: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> c_int;
    fn dlerror() -> *const c_char;

    // Variadic C shims compiled in c_src/vpi_varargs.c.
    fn vpi_printf(fmt: *const c_char, ...) -> i32;
    fn vpi_mcd_printf(mcd: u32, fmt: *const c_char, ...) -> i32;
}

/// Keeps all exported VPI symbols referenced so the linker never strips them from binaries/tests.
pub fn retain_vpi_symbols() {
    let syms: [*const (); 20] = [
        vpi_handle as *const (),
        vpi_handle_by_name as *const (),
        vpi_handle_by_index as *const (),
        vpi_iterate as *const (),
        vpi_scan as *const (),
        vpi_free_object as *const (),
        vpi_release_handle as *const (),
        vpi_get as *const (),
        vpi_get64 as *const (),
        vpi_get_str as *const (),
        vpi_get_value as *const (),
        vpi_put_value as *const (),
        vpi_get_time as *const (),
        vpi_register_cb as *const (),
        vpi_remove_cb as *const (),
        vpi_control as *const (),
        vpi_get_vlog_info as *const (),
        vpi_chk_error as *const (),
        vpi_printf as *const (),
        vpi_mcd_printf as *const (),
    ];
    std::hint::black_box(syms);
}

struct ActiveVpiHost {
    engine: *const RefCell<VpiEngine>,
    /// Ring buffer of temporary `CString`s returned by `vpi_get_str` / `vpi_get_value` / `vpi_chk_error`.
    /// Rolling capacity (4096) ensures multiple consecutive VPI queries never clobber each other.
    str_ring: Vec<CString>,
    str_cursor: usize,
    /// Ring buffer of temporary `Vec<VpiVecVal>` buffers returned by `vpi_get_value(vpiVectorVal)`.
    vec_ring: Vec<Vec<VpiVecVal>>,
    vec_cursor: usize,
    /// Persistent strings for `vpi_get_vlog_info` (`product`, `version`, `argv`).
    product_cstr: CString,
    version_cstr: CString,
    err_code_cstr: CString,
    empty_cstr: CString,
    argv_cstrs: Vec<CString>,
    argv_ptrs: Vec<*mut c_char>,
}

const RING_CAP: usize = 4096;

impl ActiveVpiHost {
    fn new(engine: &RefCell<VpiEngine>, vlog_argv: &[String]) -> Self {
        let mut argv_cstrs = Vec::with_capacity(vlog_argv.len());
        let mut argv_ptrs = Vec::with_capacity(vlog_argv.len() + 1);
        for arg in vlog_argv {
            let cs = CString::new(arg.as_str()).unwrap_or_else(|_| CString::default());
            argv_ptrs.push(cs.as_ptr().cast_mut());
            argv_cstrs.push(cs);
        }
        argv_ptrs.push(std::ptr::null_mut());

        Self {
            engine: std::ptr::from_ref(engine),
            str_ring: Vec::new(),
            str_cursor: 0,
            vec_ring: Vec::new(),
            vec_cursor: 0,
            product_cstr: CString::new("svrun").unwrap_or_default(),
            version_cstr: CString::new(env!("CARGO_PKG_VERSION")).unwrap_or_default(),
            err_code_cstr: CString::new("SVRUN_VPI").unwrap_or_default(),
            empty_cstr: CString::default(),
            argv_cstrs,
            argv_ptrs,
        }
    }

    fn stash_str(&mut self, s: &str) -> *mut c_char {
        let cs = CString::new(s).unwrap_or_default();
        if self.str_ring.len() < RING_CAP {
            self.str_ring.push(cs);
            self.str_ring
                .last()
                .map_or(std::ptr::null_mut(), |c| c.as_ptr().cast_mut())
        } else {
            let idx = self.str_cursor;
            self.str_cursor = (self.str_cursor + 1) % RING_CAP;
            self.str_ring[idx] = cs;
            self.str_ring[idx].as_ptr().cast_mut()
        }
    }

    fn stash_vec(&mut self, v: Vec<VpiVecVal>) -> *mut VpiVecVal {
        if self.vec_ring.len() < RING_CAP {
            self.vec_ring.push(v);
            self.vec_ring
                .last_mut()
                .map_or(std::ptr::null_mut(), Vec::as_mut_ptr)
        } else {
            let idx = self.vec_cursor;
            self.vec_cursor = (self.vec_cursor + 1) % RING_CAP;
            self.vec_ring[idx] = v;
            self.vec_ring[idx].as_mut_ptr()
        }
    }
}

thread_local! {
    static ACTIVE_HOST: RefCell<Option<ActiveVpiHost>> = const { RefCell::new(None) };
}

fn with_engine<R>(f: impl FnOnce(&mut VpiEngine, &mut ActiveVpiHost) -> R) -> Option<R> {
    ACTIVE_HOST.with(|cell| {
        let mut opt = cell.borrow_mut();
        let host = opt.as_mut()?;
        // SAFETY: `host.engine` points to the live `RefCell<VpiEngine>` on the `run_vpi_session`
        // stack frame; all VPI calls happen synchronously on the same thread while the host guard
        // is active, and `drive_vpi_loop` drops its borrow before invoking any C callback.
        let eng_cell = unsafe { &*host.engine };
        let mut eng = eng_cell.borrow_mut();
        Some(f(&mut eng, host))
    })
}

const fn encode_handle(id: HandleId) -> VpiHandle {
    (id as usize) as VpiHandle
}

fn decode_handle(h: VpiHandle) -> HandleId {
    (h as usize) as HandleId
}

struct HostGuard;

impl Drop for HostGuard {
    fn drop(&mut self) {
        ACTIVE_HOST.with(|cell| {
            *cell.borrow_mut() = None;
        });
    }
}

/// Loads one or more VPI shared libraries (and invokes their `vlog_startup_routines`), then drives
/// `sim` through the IEEE 1800-2023 VPI simulation lifecycle.
pub fn run_vpi_session<P: AsRef<Path>>(
    sim: Simulator,
    vpi_libs: &[P],
    config: &VpiRunConfig,
    close_libs_on_exit: bool,
) -> VpiResult<VpiRunOutput> {
    retain_vpi_symbols();

    let engine = RefCell::new(VpiEngine::new(sim, config.vlog_argv.clone()));
    let host = ActiveVpiHost::new(&engine, &config.vlog_argv);
    ACTIVE_HOST.with(|cell| {
        *cell.borrow_mut() = Some(host);
    });
    let _guard = HostGuard;

    let mut loaded_handles: Vec<*mut c_void> = Vec::with_capacity(vpi_libs.len());

    for lib_path in vpi_libs {
        let path_str = lib_path.as_ref().to_string_lossy().into_owned();
        let c_path = CString::new(path_str.clone()).map_err(|_| VpiError::LibraryLoad {
            path: path_str.clone(),
            reason: "VPI library path contains interior NUL byte".to_string(),
        })?;
        // SAFETY: `c_path` is a valid NUL-terminated path string; `RTLD_NOW | RTLD_GLOBAL` loads
        // the VPI shared library and makes its symbols visible to secondary plugins (e.g. libgpi).
        let handle = unsafe { dlopen(c_path.as_ptr(), RTLD_NOW | RTLD_GLOBAL) };
        if handle.is_null() {
            // SAFETY: `dlerror()` returns either NULL or a valid C error string.
            let reason = unsafe {
                let ptr = dlerror();
                if ptr.is_null() {
                    "unknown dlopen error".to_string()
                } else {
                    CStr::from_ptr(ptr).to_string_lossy().into_owned()
                }
            };
            return Err(VpiError::LibraryLoad {
                path: path_str,
                reason,
            });
        }
        loaded_handles.push(handle);

        let sym_name = CString::new("vlog_startup_routines").unwrap_or_default();
        // SAFETY: `handle` was returned by `dlopen` and `sym_name` is NUL-terminated.
        let routines_ptr = unsafe { dlsym(handle, sym_name.as_ptr()) };
        if routines_ptr.is_null() {
            return Err(VpiError::MissingStartupRoutines(path_str));
        }

        // Invoke every function pointer in the NULL-terminated `vlog_startup_routines[]` table.
        let mut cursor = routines_ptr.cast::<Option<extern "C" fn()>>();
        loop {
            // SAFETY: IEEE 1800-2023 §36.9.2 mandates `vlog_startup_routines` is a NULL-terminated
            // static array of `void (*)(void)` startup function pointers.
            let entry = unsafe { *cursor };
            let Some(startup_fn) = entry else {
                break;
            };
            startup_fn();
            // SAFETY: Advance to next slot in the NULL-terminated array.
            cursor = unsafe { cursor.add(1) };
        }
    }

    let result = drive_vpi_loop(&engine, config.max_time, invoke_c_callback);

    if close_libs_on_exit {
        for handle in loaded_handles {
            if !handle.is_null() {
                // SAFETY: Each `handle` was opened via `dlopen` in this call.
                let _ = unsafe { dlclose(handle) };
            }
        }
    }

    result
}

fn invoke_c_callback(inv: &CallbackInvocation) {
    if inv.cb_rtn == 0 {
        return;
    }
    #[allow(clippy::cast_precision_loss)]
    let sim_time_real = inv.sim_time as f64;
    let mut time_struct = SVpiTime {
        ty: inv.time_type,
        high: (inv.sim_time >> 32) as u32,
        low: (inv.sim_time & 0xFFFF_FFFF) as u32,
        real: sim_time_real,
    };
    let mut val_struct = SVpiValue {
        format: inv.value_format,
        value: SVpiValueUnion { integer: 0 },
    };

    let time_ptr = if inv.time_type != 0 && inv.time_type != VPI_SUPPRESS_TIME {
        std::ptr::from_mut(&mut time_struct)
    } else {
        std::ptr::null_mut()
    };

    let val_ptr = if let Some(val) = &inv.value {
        if inv.value_format != 0 && inv.value_format != VPI_SUPPRESS_VAL {
            ACTIVE_HOST.with(|cell| {
                if let Some(host) = cell.borrow_mut().as_mut() {
                    fill_s_vpi_value(&mut val_struct, val, host);
                }
            });
            std::ptr::from_mut(&mut val_struct)
        } else {
            std::ptr::null_mut()
        }
    } else {
        std::ptr::null_mut()
    };

    // SAFETY: `inv.cb_rtn` was originally passed as `Option<extern "C" fn(*mut SCbData) -> i32>`
    // to `vpi_register_cb` and cast to `usize`.
    let cb_fn: extern "C" fn(*mut SCbData) -> i32 = unsafe { std::mem::transmute(inv.cb_rtn) };

    let mut cb_data = SCbData {
        reason: inv.reason,
        cb_rtn: Some(cb_fn),
        obj: encode_handle(inv.obj_handle),
        time: time_ptr,
        value: val_ptr,
        index: 0,
        user_data: inv.user_data as *mut c_char,
    };

    let _ = cb_fn(std::ptr::from_mut(&mut cb_data));
}

fn fill_s_vpi_value(out: &mut SVpiValue, val: &Logic4, host: &mut ActiveVpiHost) {
    let fmt = if out.format == VPI_OBJ_TYPE_VAL {
        if val.width() == 1 {
            VPI_SCALAR_VAL
        } else {
            VPI_VECTOR_VAL
        }
    } else {
        out.format
    };
    out.format = fmt;
    match fmt {
        VPI_BIN_STR_VAL => {
            let s = logic4_to_vpi_bin_str(val);
            out.value.str_ptr = host.stash_str(&s);
        }
        VPI_HEX_STR_VAL => {
            let s = val.format_hex();
            out.value.str_ptr = host.stash_str(&s);
        }
        VPI_DEC_STR_VAL => {
            let s = val.format_dec();
            out.value.str_ptr = host.stash_str(&s);
        }
        VPI_OCT_STR_VAL => {
            let s = if val.is_known() {
                format!("{:o}", val.to_u64().unwrap_or(0))
            } else {
                "x".to_string()
            };
            out.value.str_ptr = host.stash_str(&s);
        }
        VPI_STRING_VAL => {
            let s = svrun::value::SimValue::logic_to_sv_string(val);
            out.value.str_ptr = host.stash_str(&s);
        }
        VPI_SCALAR_VAL => {
            out.value.scalar = bit4_to_vpi_scalar(val.bit(0));
        }
        VPI_INT_VAL => {
            let raw = val.to_two_state().to_u64().unwrap_or(0) as i32;
            out.value.integer = raw;
        }
        VPI_REAL_VAL => {
            #[allow(clippy::cast_precision_loss)]
            let f = val.to_i128().map_or(0.0, |n| n as f64);
            out.value.real = f;
        }
        VPI_VECTOR_VAL => {
            let chunks = logic4_to_vpi_vecvals(val);
            out.value.vector = host.stash_vec(chunks);
        }
        _ => {
            out.value.integer = 0;
        }
    }
}

unsafe fn decode_s_vpi_value(
    value_p: *const SVpiValue,
    width: u32,
    signed: bool,
) -> Option<Logic4> {
    if value_p.is_null() {
        return None;
    }
    // SAFETY: Caller guarantees `value_p` points to a readable `SVpiValue`.
    let v = unsafe { &*value_p };
    match v.format {
        VPI_BIN_STR_VAL => {
            // SAFETY: Format is `vpiBinStrVal`, so `value.str_ptr` is active.
            let ptr = unsafe { v.value.str_ptr };
            if ptr.is_null() {
                return None;
            }
            // SAFETY: Caller passes a valid NUL-terminated binary string.
            let s = unsafe { CStr::from_ptr(ptr) }.to_string_lossy();
            Some(vpi_bin_str_to_logic4(&s, width, signed))
        }
        VPI_HEX_STR_VAL => {
            // SAFETY: Format is `vpiHexStrVal`, so `value.str_ptr` is active.
            let ptr = unsafe { v.value.str_ptr };
            if ptr.is_null() {
                return None;
            }
            // SAFETY: Caller passes a valid NUL-terminated hex string.
            let s = unsafe { CStr::from_ptr(ptr) }.to_string_lossy();
            Some(vpi_hex_str_to_logic4(&s, width, signed))
        }
        VPI_DEC_STR_VAL => {
            // SAFETY: Format is `vpiDecStrVal`, so `value.str_ptr` is active.
            let ptr = unsafe { v.value.str_ptr };
            if ptr.is_null() {
                return None;
            }
            // SAFETY: Caller passes a valid NUL-terminated decimal string.
            let s = unsafe { CStr::from_ptr(ptr) }.to_string_lossy();
            let n = s.trim().parse::<i128>().unwrap_or(0);
            Some(Logic4::from_i64(width.max(1), signed, n as i64))
        }
        VPI_STRING_VAL => {
            // SAFETY: Format is `vpiStringVal`, so `value.str_ptr` is active.
            let ptr = unsafe { v.value.str_ptr };
            if ptr.is_null() {
                return Some(Logic4::zero(width.max(1), signed));
            }
            // SAFETY: Caller passes a valid NUL-terminated C string.
            let s = unsafe { CStr::from_ptr(ptr) }.to_string_lossy();
            Some(
                svrun::value::SimValue::sv_string_to_logic(&s)
                    .resize(width.max(1), false)
                    .with_signed(signed),
            )
        }
        VPI_SCALAR_VAL => {
            // SAFETY: Format is `vpiScalarVal`, so `value.scalar` is active.
            let sc = unsafe { v.value.scalar };
            let b = vpi_scalar_to_bit4(sc);
            let mut l = Logic4::zero(width.max(1), signed);
            l.set_bit(0, b);
            Some(l)
        }
        VPI_INT_VAL => {
            // SAFETY: Format is `vpiIntVal`, so `value.integer` is active.
            let n = unsafe { v.value.integer };
            Some(Logic4::from_i64(width.max(1), signed, i64::from(n)))
        }
        VPI_REAL_VAL => {
            // SAFETY: Format is `vpiRealVal`, so `value.real` is active.
            let r = unsafe { v.value.real };
            let n = if r.is_finite() { r.round() as i64 } else { 0 };
            Some(Logic4::from_i64(width.max(1), signed, n))
        }
        VPI_VECTOR_VAL => {
            // SAFETY: Format is `vpiVectorVal`, so `value.vector` is active.
            let ptr = unsafe { v.value.vector };
            if ptr.is_null() {
                return None;
            }
            let nwords = width.max(1).div_ceil(32) as usize;
            // SAFETY: Caller passes an array of `ceil(width / 32)` `s_vpi_vecval` entries.
            let slice = unsafe { std::slice::from_raw_parts(ptr, nwords) };
            Some(vpi_vecvals_to_logic4(slice, width, signed))
        }
        _ => None,
    }
}

// ============================================================================
// Exported IEEE 1800-2023 VPI C ABI Entry Points
// ============================================================================

/// Callback invoked by `c_src/vpi_varargs.c` for `vpi_printf` / `vpi_mcd_printf`.
#[no_mangle]
pub extern "C" fn svrun_vpi_log_bytes(_mcd: u32, data: *const c_char, len: usize) -> i32 {
    if data.is_null() {
        return 0;
    }
    // SAFETY: `vpi_varargs.c` passes a valid UTF-8/ASCII buffer of length `len`.
    let bytes = unsafe { std::slice::from_raw_parts(data.cast::<u8>(), len) };
    let text = String::from_utf8_lossy(bytes);
    let _ = with_engine(|eng, _| {
        eng.vpi_stdout.push_str(&text);
    });
    len as i32
}

/// IEEE 1800-2023 `vpi_handle_by_name`.
#[no_mangle]
pub extern "C" fn vpi_handle_by_name(name: *const c_char, scope: VpiHandle) -> VpiHandle {
    if name.is_null() {
        return std::ptr::null_mut();
    }
    // SAFETY: Caller passes a valid NUL-terminated identifier or path.
    let Ok(name_str) = unsafe { CStr::from_ptr(name) }.to_str() else {
        return std::ptr::null_mut();
    };
    with_engine(|eng, _| encode_handle(eng.handle_by_name(name_str, decode_handle(scope))))
        .unwrap_or(std::ptr::null_mut())
}

/// IEEE 1800-2023 `vpi_handle_by_index`.
#[no_mangle]
pub extern "C" fn vpi_handle_by_index(object: VpiHandle, indx: i32) -> VpiHandle {
    with_engine(|eng, _| encode_handle(eng.handle_by_index(decode_handle(object), indx)))
        .unwrap_or(std::ptr::null_mut())
}

/// IEEE 1800-2023 `vpi_handle`.
#[no_mangle]
pub extern "C" fn vpi_handle(rel_type: i32, ref_handle: VpiHandle) -> VpiHandle {
    with_engine(|eng, _| encode_handle(eng.handle_rel(rel_type, decode_handle(ref_handle))))
        .unwrap_or(std::ptr::null_mut())
}

/// IEEE 1800-2023 `vpi_iterate`.
#[no_mangle]
pub extern "C" fn vpi_iterate(rel_type: i32, ref_handle: VpiHandle) -> VpiHandle {
    with_engine(|eng, _| encode_handle(eng.iterate(rel_type, decode_handle(ref_handle))))
        .unwrap_or(std::ptr::null_mut())
}

/// IEEE 1800-2023 `vpi_scan`.
#[no_mangle]
pub extern "C" fn vpi_scan(iterator: VpiHandle) -> VpiHandle {
    with_engine(|eng, _| encode_handle(eng.scan(decode_handle(iterator))))
        .unwrap_or(std::ptr::null_mut())
}

/// IEEE 1800-2023 `vpi_free_object`.
#[no_mangle]
pub extern "C" fn vpi_free_object(object: VpiHandle) -> i32 {
    with_engine(|eng, _| i32::from(eng.free_handle(decode_handle(object)))).unwrap_or(0)
}

/// IEEE 1800-2023 `vpi_release_handle` (modern alias for `vpi_free_object`).
#[no_mangle]
pub extern "C" fn vpi_release_handle(object: VpiHandle) -> i32 {
    vpi_free_object(object)
}

/// IEEE 1800-2023 `vpi_get`.
#[no_mangle]
pub extern "C" fn vpi_get(property: i32, object: VpiHandle) -> i32 {
    with_engine(|eng, _| eng.get_prop(property, decode_handle(object)) as i32)
        .unwrap_or(crate::constants::VPI_UNDEFINED)
}

/// IEEE 1800-2023 `vpi_get64`.
#[no_mangle]
pub extern "C" fn vpi_get64(property: i32, object: VpiHandle) -> i64 {
    with_engine(|eng, _| eng.get_prop(property, decode_handle(object)))
        .unwrap_or(i64::from(crate::constants::VPI_UNDEFINED))
}

/// IEEE 1800-2023 `vpi_get_str`.
#[no_mangle]
pub extern "C" fn vpi_get_str(property: i32, object: VpiHandle) -> *mut c_char {
    with_engine(|eng, host| {
        eng.get_str_prop(property, decode_handle(object))
            .map_or(std::ptr::null_mut(), |s| host.stash_str(&s))
    })
    .unwrap_or(std::ptr::null_mut())
}

/// IEEE 1800-2023 `vpi_get_value`.
#[no_mangle]
pub extern "C" fn vpi_get_value(expr: VpiHandle, value_p: *mut SVpiValue) {
    if value_p.is_null() {
        return;
    }
    let _ = with_engine(|eng, host| {
        if let Some(val) = eng.read_handle_value(decode_handle(expr)) {
            // SAFETY: `value_p` is non-null and writable per VPI contract.
            let out = unsafe { &mut *value_p };
            fill_s_vpi_value(out, &val, host);
        }
    });
}

/// IEEE 1800-2023 `vpi_put_value`.
#[no_mangle]
pub extern "C" fn vpi_put_value(
    object: VpiHandle,
    value_p: *mut SVpiValue,
    time_p: *mut SVpiTime,
    flags: i32,
) -> VpiHandle {
    let hid = decode_handle(object);
    let _ = with_engine(|eng, _| {
        let width = (eng.get_prop(crate::constants::VPI_SIZE, hid) as u32).max(1);
        let signed = eng.get_prop(crate::constants::VPI_SIGNED, hid) != 0;
        let base_flag = flags & !crate::constants::VPI_RETURN_EVENT;
        let val = if base_flag == crate::constants::VPI_RELEASE_FLAG {
            Logic4::zero(width, signed)
        } else {
            // SAFETY: `value_p` is inspected for null inside `decode_s_vpi_value`.
            let decoded = unsafe { decode_s_vpi_value(value_p, width, signed) };
            let Some(v) = decoded else {
                eng.set_error("invalid or unsupported s_vpi_value passed to vpi_put_value");
                return;
            };
            v
        };
        let delay = if time_p.is_null() {
            None
        } else {
            // SAFETY: `time_p` is non-null and points to a valid `SVpiTime`.
            let t = unsafe { &*time_p };
            match t.ty {
                VPI_SIM_TIME => Some((u64::from(t.high) << 32) | u64::from(t.low)),
                VPI_SCALED_REAL_TIME => Some(if t.real > 0.0 {
                    t.real.round() as u64
                } else {
                    0
                }),
                _ => None,
            }
        };
        let _ = eng.put_handle_value(hid, &val, delay, flags);
    });
    std::ptr::null_mut()
}

/// IEEE 1800-2023 `vpi_get_time`.
#[no_mangle]
pub extern "C" fn vpi_get_time(_object: VpiHandle, time_p: *mut SVpiTime) {
    if time_p.is_null() {
        return;
    }
    let _ = with_engine(|eng, _| {
        let t = eng.sim.current_time();
        // SAFETY: `time_p` is non-null and writable per VPI contract.
        let out = unsafe { &mut *time_p };
        if out.ty == VPI_SCALED_REAL_TIME {
            #[allow(clippy::cast_precision_loss)]
            {
                out.real = t as f64;
            }
        } else {
            out.ty = VPI_SIM_TIME;
            out.high = (t >> 32) as u32;
            out.low = (t & 0xFFFF_FFFF) as u32;
        }
    });
}

/// IEEE 1800-2023 `vpi_register_cb`.
#[no_mangle]
pub extern "C" fn vpi_register_cb(cb_data_p: *mut SCbData) -> VpiHandle {
    if cb_data_p.is_null() {
        return std::ptr::null_mut();
    }
    // SAFETY: `cb_data_p` is non-null and points to a valid `SCbData`.
    let cb = unsafe { &*cb_data_p };
    let cb_rtn = cb.cb_rtn.map_or(0, |f| f as usize);
    let user_data = cb.user_data as usize;
    let obj_handle = decode_handle(cb.obj);
    let (time_type, time_val) = if cb.time.is_null() {
        (0, 0)
    } else {
        // SAFETY: `cb.time` is non-null and points to a valid `SVpiTime`.
        let t = unsafe { &*cb.time };
        let val = match t.ty {
            VPI_SIM_TIME => (u64::from(t.high) << 32) | u64::from(t.low),
            VPI_SCALED_REAL_TIME if t.real > 0.0 => t.real.round() as u64,
            _ => 0,
        };
        (t.ty, val)
    };
    let value_format = if cb.value.is_null() {
        0
    } else {
        // SAFETY: `cb.value` is non-null and points to a valid `SVpiValue`.
        unsafe { (*cb.value).format }
    };

    with_engine(|eng, _| {
        let hid = eng.register_cb(
            cb.reason,
            cb_rtn,
            user_data,
            obj_handle,
            time_type,
            time_val,
            value_format,
        );
        encode_handle(hid)
    })
    .unwrap_or(std::ptr::null_mut())
}

/// IEEE 1800-2023 `vpi_remove_cb`.
#[no_mangle]
pub extern "C" fn vpi_remove_cb(cb_obj: VpiHandle) -> i32 {
    with_engine(|eng, _| i32::from(eng.remove_cb(decode_handle(cb_obj)))).unwrap_or(0)
}

/// IEEE 1800-2023 `vpi_control`.
#[no_mangle]
pub extern "C" fn vpi_control(operation: i32) -> i32 {
    with_engine(|eng, _| i32::from(eng.control(operation))).unwrap_or(0)
}

/// IEEE 1800-2023 `vpi_get_vlog_info`.
#[no_mangle]
pub extern "C" fn vpi_get_vlog_info(vlog_info_p: *mut SVpiVlogInfo) -> i32 {
    if vlog_info_p.is_null() {
        return 0;
    }
    with_engine(|_, host| {
        // SAFETY: `vlog_info_p` is non-null and writable per VPI contract.
        let info = unsafe { &mut *vlog_info_p };
        info.argc = host.argv_cstrs.len() as i32;
        info.argv = host.argv_ptrs.as_mut_ptr();
        info.product = host.product_cstr.as_ptr().cast_mut();
        info.version = host.version_cstr.as_ptr().cast_mut();
        1
    })
    .unwrap_or(0)
}

/// IEEE 1800-2023 `vpi_chk_error`.
#[no_mangle]
pub extern "C" fn vpi_chk_error(error_info_p: *mut SVpiErrorInfo) -> i32 {
    with_engine(|eng, host| {
        let Some(msg) = eng.last_error.clone() else {
            return 0;
        };
        if !error_info_p.is_null() {
            let msg_ptr = host.stash_str(&msg);
            // SAFETY: `error_info_p` is non-null and writable per VPI contract.
            let info = unsafe { &mut *error_info_p };
            info.state = VPI_PLI;
            info.level = VPI_ERROR;
            info.message = msg_ptr;
            info.product = host.product_cstr.as_ptr().cast_mut();
            info.code = host.err_code_cstr.as_ptr().cast_mut();
            info.file = host.empty_cstr.as_ptr().cast_mut();
            info.line = 0;
        }
        VPI_ERROR
    })
    .unwrap_or(0)
}
