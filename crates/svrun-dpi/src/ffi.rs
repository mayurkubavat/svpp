//! Isolated `unsafe` FFI boundary for `svrun-dpi`.
//!
//! All `unsafe` blocks in `crates/svrun-dpi` live strictly in this module.
//! Handles dynamic shared-library loading (`dlopen`/`dlsym`/`dlclose`), `libffi` ABI
//! invocation, thread-local active [`svrun::DpiContext`] tracking for `svGetScope`/
//! `svSetScope`/`svGetScopeFromName`/`svGetNameFromScope`, and C→SV `export "DPI-C"`
//! trampoline dispatch.

use std::cell::RefCell;
use std::collections::BTreeMap;
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::path::Path;

use svrun::ir::{DpiImportDecl, DpiType, ParamDir, ScopeId};
use svrun::{DpiContext, DpiValue, SimError, SimResult};

use crate::error::{DpiError, DpiResult};
use crate::marshal::{
    bit4_to_sv_logic, logic4_to_sv_bit_vec, logic4_to_sv_logic_vec, sv_bit_vec_to_logic4,
    sv_logic_to_bit4, sv_logic_vec_to_logic4, SvLogicVecVal,
};

// POSIX dlopen flags (macOS & Linux).
#[cfg(target_os = "macos")]
const RTLD_NOW: c_int = 0x2;
#[cfg(target_os = "macos")]
const RTLD_GLOBAL: c_int = 0x8;
#[cfg(not(target_os = "macos"))]
const RTLD_NOW: c_int = 0x2;
#[cfg(not(target_os = "macos"))]
const RTLD_GLOBAL: c_int = 0x100;

// libffi type tags matching c_src/svdpi_runtime.c.
const FFI_VOID: u8 = 0;
const FFI_SINT8: u8 = 1;
const FFI_UINT8: u8 = 2;
const FFI_SINT16: u8 = 3;
const FFI_UINT16: u8 = 4;
const FFI_SINT32: u8 = 5;
const FFI_UINT32: u8 = 6;
const FFI_SINT64: u8 = 7;
const FFI_UINT64: u8 = 8;
const FFI_FLOAT: u8 = 9;
const FFI_DOUBLE: u8 = 10;
const FFI_POINTER: u8 = 11;

extern "C" {
    fn dlopen(filename: *const c_char, flag: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> c_int;
    fn dlerror() -> *const c_char;

    fn svrun_dpi_ffi_call(
        fn_ptr: *mut c_void,
        ret_tag: u8,
        nargs: u32,
        arg_tags: *const u8,
        arg_ptrs: *mut *mut c_void,
        ret_buf: *mut c_void,
    ) -> c_int;

    // Reference standard svdpi.h C symbols so the linker retains them for dlopen'd libraries.
    fn svDpiVersion() -> *const c_char;
    fn svGetScope() -> *mut c_void;
    fn svSetScope(scope: *mut c_void) -> *mut c_void;
    fn svGetNameFromScope(scope: *mut c_void) -> *const c_char;
    fn svGetScopeFromName(name: *const c_char) -> *mut c_void;
    fn svPutUserData(scope: *mut c_void, key: *mut c_void, data: *mut c_void) -> c_int;
    fn svGetUserData(scope: *mut c_void, key: *mut c_void) -> *mut c_void;
    fn svGetBitselBit(s: *const u32, i: c_int) -> u8;
    fn svGetBitselLogic(s: *const SvLogicVecVal, i: c_int) -> u8;
    fn svPutBitselBit(d: *mut u32, i: c_int, s: u8);
    fn svPutBitselLogic(d: *mut SvLogicVecVal, i: c_int, s: u8);
    fn svGetPartselBit(d: *mut u32, s: *const u32, i: c_int, w: c_int);
    fn svGetPartselLogic(d: *mut SvLogicVecVal, s: *const SvLogicVecVal, i: c_int, w: c_int);
    fn svPutPartselBit(d: *mut u32, s: u32, i: c_int, w: c_int);
    fn svPutPartselLogic(d: *mut SvLogicVecVal, s: SvLogicVecVal, i: c_int, w: c_int);
}

/// Wire-format argument struct matching `SvrunDpiWireArg` in generated export trampolines.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SvrunDpiWireArg {
    /// Scalar / integer / IEEE-754 bit-cast / pointer value.
    pub scalar: u64,
    /// Pointer to string (`const char*`), `svBitVecVal*`, or `svLogicVecVal*`.
    pub ptr: *mut c_void,
}

/// Forces the linker to retain all IEEE 1800-2023 `svdpi.h` symbols in executables and tests.
pub fn retain_svdpi_symbols() {
    let syms: [*const (); 16] = [
        svDpiVersion as *const (),
        svGetScope as *const (),
        svSetScope as *const (),
        svGetNameFromScope as *const (),
        svGetScopeFromName as *const (),
        svPutUserData as *const (),
        svGetUserData as *const (),
        svGetBitselBit as *const (),
        svGetBitselLogic as *const (),
        svPutBitselBit as *const (),
        svPutBitselLogic as *const (),
        svGetPartselBit as *const (),
        svGetPartselLogic as *const (),
        svPutPartselBit as *const (),
        svPutPartselLogic as *const (),
        svrun_dpi_dispatch_export as *const (),
    ];
    std::hint::black_box(syms);
}

/// Owned POSIX dynamic library handle (`dlopen`/`dlclose`).
pub struct DynamicLibrary {
    handle: *mut c_void,
}

// SAFETY: Dynamic library handles returned by `dlopen` are process-wide immutable descriptors;
// symbol lookups via `dlsym` are thread-safe under POSIX/macOS, and drop closes the handle once.
unsafe impl Send for DynamicLibrary {}
// SAFETY: Shared references only call `dlsym` on the immutable `dlopen` handle.
unsafe impl Sync for DynamicLibrary {}

impl DynamicLibrary {
    /// Opens a shared library at `path` with `RTLD_NOW | RTLD_GLOBAL`.
    pub fn open(path: &Path) -> DpiResult<Self> {
        retain_svdpi_symbols();
        let path_str = path.to_string_lossy().into_owned();
        let c_path = CString::new(path_str.clone()).map_err(|_| DpiError::LibraryLoad {
            path: path_str.clone(),
            reason: "library path contains interior NUL byte".to_string(),
        })?;
        // SAFETY: `c_path` is a valid NUL-terminated C string; `RTLD_NOW | RTLD_GLOBAL` are standard flags.
        let handle = unsafe { dlopen(c_path.as_ptr(), RTLD_NOW | RTLD_GLOBAL) };
        if handle.is_null() {
            // SAFETY: `dlerror()` returns either NULL or a valid static NUL-terminated diagnostic string.
            let err = unsafe {
                let ptr = dlerror();
                if ptr.is_null() {
                    "unknown dlopen error".to_string()
                } else {
                    CStr::from_ptr(ptr).to_string_lossy().into_owned()
                }
            };
            return Err(DpiError::LibraryLoad {
                path: path_str,
                reason: err,
            });
        }
        Ok(Self { handle })
    }

    /// Resolves C symbol `name` inside this library.
    #[must_use]
    pub fn lookup(&self, name: &str) -> Option<*mut c_void> {
        let c_name = CString::new(name).ok()?;
        // SAFETY: `self.handle` is a valid open `dlopen` handle and `c_name` is NUL-terminated.
        let sym = unsafe { dlsym(self.handle, c_name.as_ptr()) };
        if sym.is_null() {
            None
        } else {
            Some(sym)
        }
    }
}

impl Drop for DynamicLibrary {
    fn drop(&mut self) {
        if !self.handle.is_null() {
            // SAFETY: `self.handle` was returned by `dlopen` and is closed exactly once on drop.
            let _ = unsafe { dlclose(self.handle) };
            self.handle = std::ptr::null_mut();
        }
    }
}

/// Active per-thread DPI call state enabling `svGetScope`/`svSetScope` and C→SV `export "DPI-C"`.
struct ActiveDpiFrame {
    /// Raw pointer to the live `&mut DpiContext<'_>` on the Rust call stack.
    ctx_ptr: *mut DpiContext<'static>,
    /// Cached NUL-terminated scope names (`ScopeId.0 -> CString`) so `svGetNameFromScope`
    /// returns stable pointers valid for the duration of the DPI call.
    scope_names: BTreeMap<u32, CString>,
    /// Arena of `CString` values returned from exported SV `string` functions to C callers.
    returned_strings: Vec<CString>,
    /// Per-(scope, userKey) storage for `svPutUserData` / `svGetUserData`.
    user_data: BTreeMap<(u32, usize), usize>,
}

thread_local! {
    static ACTIVE_DPI: RefCell<Vec<ActiveDpiFrame>> = const { RefCell::new(Vec::new()) };
}

struct ActiveFrameGuard;

impl ActiveFrameGuard {
    fn push(ctx: &mut DpiContext<'_>) -> Self {
        // SAFETY: We erase only the Rust borrow lifetime to store the pointer in our thread-local
        // stack for the synchronous duration of this C call. `ActiveFrameGuard::drop` pops the
        // frame unconditionally before `ctx` can ever be dropped or moved.
        let ctx_ptr: *mut DpiContext<'static> =
            std::ptr::from_mut(ctx).cast::<DpiContext<'static>>();
        ACTIVE_DPI.with(|stack| {
            stack.borrow_mut().push(ActiveDpiFrame {
                ctx_ptr,
                scope_names: BTreeMap::new(),
                returned_strings: Vec::new(),
                user_data: BTreeMap::new(),
            });
        });
        Self
    }
}

impl Drop for ActiveFrameGuard {
    fn drop(&mut self) {
        ACTIVE_DPI.with(|stack| {
            let _ = stack.borrow_mut().pop();
        });
    }
}

/// Encodes a [`ScopeId`] as a non-null opaque `svScope` pointer (`(id + 1) as *mut c_void`).
const fn encode_scope(scope: Option<ScopeId>) -> *mut c_void {
    match scope {
        Some(id) => ((id.0 as usize) + 1) as *mut c_void,
        None => std::ptr::null_mut(),
    }
}

/// Decodes an opaque `svScope` pointer back into an `Option<ScopeId>`.
fn decode_scope(ptr: *mut c_void) -> Option<ScopeId> {
    let raw = ptr as usize;
    raw.checked_sub(1)
        .and_then(|v| u32::try_from(v).ok())
        .map(ScopeId)
}

#[no_mangle]
pub extern "C" fn svrun_dpi_get_scope() -> *mut c_void {
    ACTIVE_DPI.with(|stack| {
        let borrow = stack.borrow();
        let Some(frame) = borrow.last() else {
            return std::ptr::null_mut();
        };
        // SAFETY: `frame.ctx_ptr` points to the active synchronous `DpiContext` on this thread.
        let ctx = unsafe { &*frame.ctx_ptr };
        encode_scope(ctx.current_scope())
    })
}

#[no_mangle]
pub extern "C" fn svrun_dpi_set_scope(scope: *mut c_void) -> *mut c_void {
    ACTIVE_DPI.with(|stack| {
        let borrow = stack.borrow();
        let Some(frame) = borrow.last() else {
            return std::ptr::null_mut();
        };
        // SAFETY: `frame.ctx_ptr` points to the active synchronous `DpiContext` on this thread;
        // no other reference to it exists during this C callback.
        let ctx = unsafe { &mut *frame.ctx_ptr };
        let prev = ctx.set_current_scope(decode_scope(scope));
        encode_scope(prev)
    })
}

#[no_mangle]
pub extern "C" fn svrun_dpi_get_scope_from_name(scope_name: *const c_char) -> *mut c_void {
    if scope_name.is_null() {
        return std::ptr::null_mut();
    }
    // SAFETY: Caller passes a valid NUL-terminated C string per IEEE 1800-2023 `svGetScopeFromName`.
    let Ok(name) = unsafe { CStr::from_ptr(scope_name) }.to_str() else {
        return std::ptr::null_mut();
    };
    ACTIVE_DPI.with(|stack| {
        let borrow = stack.borrow();
        let Some(frame) = borrow.last() else {
            return std::ptr::null_mut();
        };
        // SAFETY: `frame.ctx_ptr` points to the active synchronous `DpiContext` on this thread.
        let ctx = unsafe { &*frame.ctx_ptr };
        encode_scope(ctx.scope_by_path(name))
    })
}

#[no_mangle]
pub extern "C" fn svrun_dpi_get_name_from_scope(scope: *mut c_void) -> *const c_char {
    let Some(sid) = decode_scope(scope) else {
        return std::ptr::null();
    };
    ACTIVE_DPI.with(|stack| {
        let mut borrow = stack.borrow_mut();
        let Some(frame) = borrow.last_mut() else {
            return std::ptr::null();
        };
        if let Some(cached) = frame.scope_names.get(&sid.0) {
            return cached.as_ptr();
        }
        // SAFETY: `frame.ctx_ptr` points to the active synchronous `DpiContext` on this thread.
        let path_owned = unsafe {
            let ctx = &*frame.ctx_ptr;
            ctx.scope_path(sid).map(str::to_string)
        };
        let Some(path) = path_owned else {
            return std::ptr::null();
        };
        let Ok(cstr) = CString::new(path) else {
            return std::ptr::null();
        };
        let ptr = cstr.as_ptr();
        frame.scope_names.insert(sid.0, cstr);
        ptr
    })
}

#[no_mangle]
pub extern "C" fn svrun_dpi_put_user_data(
    scope: *mut c_void,
    user_key: *mut c_void,
    user_data: *mut c_void,
) -> c_int {
    let Some(sid) = decode_scope(scope) else {
        return -1;
    };
    ACTIVE_DPI.with(|stack| {
        let mut borrow = stack.borrow_mut();
        let Some(frame) = borrow.last_mut() else {
            return -1;
        };
        frame
            .user_data
            .insert((sid.0, user_key as usize), user_data as usize);
        0
    })
}

#[no_mangle]
pub extern "C" fn svrun_dpi_get_user_data(
    scope: *mut c_void,
    user_key: *mut c_void,
) -> *mut c_void {
    let Some(sid) = decode_scope(scope) else {
        return std::ptr::null_mut();
    };
    ACTIVE_DPI.with(|stack| {
        let borrow = stack.borrow();
        let Some(frame) = borrow.last() else {
            return std::ptr::null_mut();
        };
        frame
            .user_data
            .get(&(sid.0, user_key as usize))
            .copied()
            .map_or(std::ptr::null_mut(), |v| v as *mut c_void)
    })
}

/// C ABI entry point called by generated `export "DPI-C"` trampolines to invoke SV functions.
#[no_mangle]
pub extern "C" fn svrun_dpi_dispatch_export(
    c_name: *const c_char,
    arg_count: u32,
    args: *mut SvrunDpiWireArg,
    ret: *mut SvrunDpiWireArg,
) -> c_int {
    if c_name.is_null() {
        return -1;
    }
    // SAFETY: `c_name` is a static string literal emitted by the trampoline generator.
    let Ok(name_str) = unsafe { CStr::from_ptr(c_name) }.to_str() else {
        return -1;
    };

    // Extract raw ctx_ptr while releasing the RefCell borrow BEFORE invoking SV code
    // (the exported SV function may itself call another DPI-C import re-entrantly!).
    let ctx_ptr_opt = ACTIVE_DPI.with(|stack| stack.borrow().last().map(|f| f.ctx_ptr));
    let Some(ctx_ptr) = ctx_ptr_opt else {
        return -2;
    };

    // SAFETY: `ctx_ptr` is valid for the entire synchronous C call on this thread, and
    // no other Rust reference to it is live while C is executing this callback.
    let export_decl = unsafe {
        let ctx = &*ctx_ptr;
        ctx.find_export(name_str).cloned()
    };
    let Some(decl) = export_decl else {
        return -3;
    };

    // SAFETY: `args` points to an array of `arg_count` `SvrunDpiWireArg` items constructed by the trampoline.
    let wire_slice: &mut [SvrunDpiWireArg] = if arg_count == 0 || args.is_null() {
        &mut []
    } else {
        unsafe { std::slice::from_raw_parts_mut(args, arg_count as usize) }
    };

    let mut dpi_args = Vec::with_capacity(decl.params.len());
    for (i, param) in decl.params.iter().enumerate() {
        let w = wire_slice.get(i).copied().unwrap_or(SvrunDpiWireArg {
            scalar: 0,
            ptr: std::ptr::null_mut(),
        });
        let val = if matches!(param.dir, ParamDir::Output) {
            DpiValue::default_for(&param.ty)
        } else {
            // SAFETY: Wire arguments match `decl.params[i]` as generated by `trampoline.rs`.
            unsafe { decode_wire_arg(w, &param.ty) }
        };
        dpi_args.push(val);
    }

    // SAFETY: `ctx_ptr` is exclusively owned by this thread's active DPI call frame.
    let call_res = unsafe {
        let ctx = &mut *ctx_ptr;
        ctx.call_export(name_str, &mut dpi_args)
    };
    let Ok(ret_val) = call_res else {
        return -4;
    };

    // Write back output / inout parameters into the wire / caller buffers.
    for (i, param) in decl.params.iter().enumerate() {
        if !matches!(
            param.dir,
            ParamDir::Output | ParamDir::Inout | ParamDir::Ref
        ) {
            continue;
        }
        if let (Some(w), Some(val)) = (wire_slice.get_mut(i), dpi_args.get(i)) {
            // SAFETY: Caller output buffers match the declared parameter types.
            unsafe { encode_wire_out(w, val, &param.ty) };
        }
    }

    if !ret.is_null() {
        // SAFETY: `ret` points to a valid `SvrunDpiWireArg` on the trampoline stack.
        unsafe {
            *ret = encode_wire_ret(&ret_val, &decl.ret_ty);
        }
    }
    0
}

unsafe fn decode_wire_arg(w: SvrunDpiWireArg, ty: &DpiType) -> DpiValue {
    match *ty {
        DpiType::Void => DpiValue::Void,
        DpiType::Byte { signed: true } => DpiValue::Byte(w.scalar as i8),
        DpiType::Byte { signed: false } => DpiValue::UByte(w.scalar as u8),
        DpiType::ShortInt { signed: true } => DpiValue::ShortInt(w.scalar as i16),
        DpiType::ShortInt { signed: false } => DpiValue::UShortInt(w.scalar as u16),
        DpiType::Int { signed: true } => DpiValue::Int(w.scalar as i32),
        DpiType::Int { signed: false } => DpiValue::UInt(w.scalar as u32),
        DpiType::LongInt { signed: true } => DpiValue::LongInt(w.scalar as i64),
        DpiType::LongInt { signed: false } => DpiValue::ULongInt(w.scalar),
        DpiType::Real => DpiValue::Real(w.scalar),
        DpiType::ShortReal => DpiValue::ShortReal(w.scalar as u32),
        DpiType::Chandle => DpiValue::Chandle(w.scalar),
        DpiType::BitScalar => DpiValue::Bit((w.scalar & 1) != 0),
        DpiType::LogicScalar => DpiValue::Logic(sv_logic_to_bit4(w.scalar as u8)),
        DpiType::String => {
            if w.ptr.is_null() {
                DpiValue::String(String::new())
            } else {
                // SAFETY: Caller passes a valid NUL-terminated C string pointer.
                let s = unsafe { CStr::from_ptr(w.ptr.cast::<c_char>()) }
                    .to_string_lossy()
                    .into_owned();
                DpiValue::String(s)
            }
        }
        DpiType::BitVec { width, signed } => {
            if w.ptr.is_null() {
                DpiValue::BitVec(svrun::Logic4::zero(width, signed))
            } else {
                let nwords = crate::marshal::packed_word_count(width);
                // SAFETY: Caller passes a `svBitVecVal` buffer of at least `nwords` words.
                let words = unsafe { std::slice::from_raw_parts(w.ptr.cast::<u32>(), nwords) };
                DpiValue::BitVec(sv_bit_vec_to_logic4(words, width, signed))
            }
        }
        DpiType::LogicVec { width, signed } => {
            if w.ptr.is_null() {
                DpiValue::LogicVec(svrun::Logic4::all_x(width, signed))
            } else {
                let nwords = crate::marshal::packed_word_count(width);
                // SAFETY: Caller passes a `svLogicVecVal` buffer of at least `nwords` chunks.
                let chunks =
                    unsafe { std::slice::from_raw_parts(w.ptr.cast::<SvLogicVecVal>(), nwords) };
                DpiValue::LogicVec(sv_logic_vec_to_logic4(chunks, width, signed))
            }
        }
    }
}

unsafe fn encode_wire_out(w: &mut SvrunDpiWireArg, val: &DpiValue, ty: &DpiType) {
    match *ty {
        DpiType::BitVec { width, .. } => {
            if !w.ptr.is_null() {
                let words = match val {
                    DpiValue::BitVec(l) | DpiValue::LogicVec(l) => logic4_to_sv_bit_vec(l, width),
                    _ => vec![0u32; crate::marshal::packed_word_count(width)],
                };
                // SAFETY: Caller passed a writable `svBitVecVal` buffer of `words.len()` elements.
                let dst =
                    unsafe { std::slice::from_raw_parts_mut(w.ptr.cast::<u32>(), words.len()) };
                dst.copy_from_slice(&words);
            }
        }
        DpiType::LogicVec { width, .. } => {
            if !w.ptr.is_null() {
                let chunks = match val {
                    DpiValue::LogicVec(l) | DpiValue::BitVec(l) => logic4_to_sv_logic_vec(l, width),
                    _ => vec![SvLogicVecVal::default(); crate::marshal::packed_word_count(width)],
                };
                // SAFETY: Caller passed a writable `svLogicVecVal` buffer of `chunks.len()` elements.
                let dst = unsafe {
                    std::slice::from_raw_parts_mut(w.ptr.cast::<SvLogicVecVal>(), chunks.len())
                };
                dst.copy_from_slice(&chunks);
            }
        }
        _ => {
            *w = encode_wire_ret(val, ty);
        }
    }
}

fn stash_returned_cstring(s: &str) -> *mut c_void {
    let Ok(cstr) = CString::new(s) else {
        return std::ptr::null_mut();
    };
    let ptr = cstr.as_ptr().cast_mut().cast::<c_void>();
    ACTIVE_DPI.with(|stack| {
        if let Some(frame) = stack.borrow_mut().last_mut() {
            frame.returned_strings.push(cstr);
        }
    });
    ptr
}

fn encode_wire_ret(val: &DpiValue, ty: &DpiType) -> SvrunDpiWireArg {
    let scalar = match val {
        DpiValue::Void => 0,
        DpiValue::Bit(b) => u64::from(*b),
        DpiValue::Logic(b) => u64::from(bit4_to_sv_logic(*b)),
        DpiValue::Byte(v) => i64::from(*v) as u64,
        DpiValue::UByte(v) => u64::from(*v),
        DpiValue::ShortInt(v) => i64::from(*v) as u64,
        DpiValue::UShortInt(v) => u64::from(*v),
        DpiValue::Int(v) => i64::from(*v) as u64,
        DpiValue::UInt(v) | DpiValue::ShortReal(v) => u64::from(*v),
        DpiValue::LongInt(v) => *v as u64,
        DpiValue::ULongInt(v) | DpiValue::Real(v) | DpiValue::Chandle(v) => *v,
        DpiValue::String(s) => {
            return SvrunDpiWireArg {
                scalar: 0,
                ptr: stash_returned_cstring(s),
            };
        }
        DpiValue::BitVec(l) | DpiValue::LogicVec(l) => l.to_two_state().to_u64().unwrap_or(0),
    };
    let _ = ty;
    SvrunDpiWireArg {
        scalar,
        ptr: std::ptr::null_mut(),
    }
}

/// Storage backing one marshaled argument during a `libffi` call.
enum ArgStorage {
    I8(i8),
    U8(u8),
    I16(i16),
    U16(u16),
    I32(i32),
    U32(u32),
    I64(i64),
    U64(u64),
    F32(f32),
    F64(f64),
    Ptr(*mut c_void),
    StrIn {
        _owned: CString,
        ptr: *const c_char,
    },
    StrOut {
        _owned: Option<CString>,
        ptr: *const c_char,
    },
    BitVec(Vec<u32>),
    LogicVec(Vec<SvLogicVecVal>),
}

/// Invokes a resolved C DPI-C function pointer using `libffi`, with full IEEE 1800-2023
/// marshaling and active `DpiContext` binding for `svGetScope` / `export "DPI-C"` callbacks.
pub fn invoke_dpi_import(
    fn_ptr: *mut c_void,
    decl: &DpiImportDecl,
    args: &mut [DpiValue],
    ctx: &mut DpiContext<'_>,
) -> SimResult<DpiValue> {
    if decl.params.len() != args.len() {
        return Err(SimError::Runtime(format!(
            "DPI-C '{}' expected {} argument(s), got {}",
            decl.c_name,
            decl.params.len(),
            args.len()
        )));
    }

    let mut storages: Vec<ArgStorage> = Vec::with_capacity(decl.params.len());
    let mut arg_tags: Vec<u8> = Vec::with_capacity(decl.params.len());
    let mut is_indirect: Vec<bool> = Vec::with_capacity(decl.params.len());

    for (param, val) in decl.params.iter().zip(args.iter()) {
        let out_ptr = matches!(
            param.dir,
            ParamDir::Output | ParamDir::Inout | ParamDir::Ref
        );
        match param.ty {
            DpiType::BitVec { width, .. } => {
                let words = match val {
                    DpiValue::BitVec(l) | DpiValue::LogicVec(l) => logic4_to_sv_bit_vec(l, width),
                    _ => vec![0u32; crate::marshal::packed_word_count(width)],
                };
                storages.push(ArgStorage::BitVec(words));
                arg_tags.push(FFI_POINTER);
                is_indirect.push(true);
            }
            DpiType::LogicVec { width, .. } => {
                let chunks = match val {
                    DpiValue::LogicVec(l) | DpiValue::BitVec(l) => logic4_to_sv_logic_vec(l, width),
                    _ => vec![SvLogicVecVal::default(); crate::marshal::packed_word_count(width)],
                };
                storages.push(ArgStorage::LogicVec(chunks));
                arg_tags.push(FFI_POINTER);
                is_indirect.push(true);
            }
            DpiType::String => {
                let s = match val {
                    DpiValue::String(s) => s.as_str(),
                    _ => "",
                };
                let cstr = CString::new(s).map_err(|_| {
                    SimError::Runtime(format!(
                        "DPI-C string argument '{}' contains interior NUL byte",
                        param.name
                    ))
                })?;
                let ptr = cstr.as_ptr();
                if out_ptr {
                    storages.push(ArgStorage::StrOut {
                        _owned: Some(cstr),
                        ptr,
                    });
                    arg_tags.push(FFI_POINTER);
                    is_indirect.push(true);
                } else {
                    storages.push(ArgStorage::StrIn { _owned: cstr, ptr });
                    arg_tags.push(FFI_POINTER);
                    is_indirect.push(false);
                }
            }
            DpiType::Byte { signed: true } => {
                let v = match *val {
                    DpiValue::Byte(x) => x,
                    _ => 0,
                };
                storages.push(ArgStorage::I8(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_SINT8 });
                is_indirect.push(out_ptr);
            }
            DpiType::Byte { signed: false } => {
                let v = match *val {
                    DpiValue::UByte(x) => x,
                    _ => 0,
                };
                storages.push(ArgStorage::U8(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_UINT8 });
                is_indirect.push(out_ptr);
            }
            DpiType::ShortInt { signed: true } => {
                let v = match *val {
                    DpiValue::ShortInt(x) => x,
                    _ => 0,
                };
                storages.push(ArgStorage::I16(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_SINT16 });
                is_indirect.push(out_ptr);
            }
            DpiType::ShortInt { signed: false } => {
                let v = match *val {
                    DpiValue::UShortInt(x) => x,
                    _ => 0,
                };
                storages.push(ArgStorage::U16(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_UINT16 });
                is_indirect.push(out_ptr);
            }
            DpiType::Int { signed: true } => {
                let v = match *val {
                    DpiValue::Int(x) => x,
                    _ => 0,
                };
                storages.push(ArgStorage::I32(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_SINT32 });
                is_indirect.push(out_ptr);
            }
            DpiType::Int { signed: false } => {
                let v = match *val {
                    DpiValue::UInt(x) => x,
                    _ => 0,
                };
                storages.push(ArgStorage::U32(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_UINT32 });
                is_indirect.push(out_ptr);
            }
            DpiType::LongInt { signed: true } => {
                let v = match *val {
                    DpiValue::LongInt(x) => x,
                    _ => 0,
                };
                storages.push(ArgStorage::I64(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_SINT64 });
                is_indirect.push(out_ptr);
            }
            DpiType::LongInt { signed: false } => {
                let v = match *val {
                    DpiValue::ULongInt(x) => x,
                    _ => 0,
                };
                storages.push(ArgStorage::U64(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_UINT64 });
                is_indirect.push(out_ptr);
            }
            DpiType::Real => {
                let v = val.as_f64().unwrap_or(0.0);
                storages.push(ArgStorage::F64(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_DOUBLE });
                is_indirect.push(out_ptr);
            }
            DpiType::ShortReal => {
                let v = val.as_f64().unwrap_or(0.0) as f32;
                storages.push(ArgStorage::F32(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_FLOAT });
                is_indirect.push(out_ptr);
            }
            DpiType::Chandle => {
                let p = match *val {
                    DpiValue::Chandle(addr) => addr as *mut c_void,
                    _ => std::ptr::null_mut(),
                };
                storages.push(ArgStorage::Ptr(p));
                arg_tags.push(FFI_POINTER);
                is_indirect.push(out_ptr);
            }
            DpiType::BitScalar => {
                let v = match *val {
                    DpiValue::Bit(b) => u8::from(b),
                    _ => 0,
                };
                storages.push(ArgStorage::U8(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_UINT8 });
                is_indirect.push(out_ptr);
            }
            DpiType::LogicScalar => {
                let v = match *val {
                    DpiValue::Logic(b) => bit4_to_sv_logic(b),
                    _ => crate::marshal::SV_X,
                };
                storages.push(ArgStorage::U8(v));
                arg_tags.push(if out_ptr { FFI_POINTER } else { FFI_UINT8 });
                is_indirect.push(out_ptr);
            }
            DpiType::Void => {
                storages.push(ArgStorage::U8(0));
                arg_tags.push(FFI_UINT8);
                is_indirect.push(false);
            }
        }
    }

    // Build pointer-indirection slots for pointer parameters (`output`/`inout`/packed vectors).
    let mut ptr_slots: Vec<*mut c_void> = vec![std::ptr::null_mut(); storages.len()];
    let mut ffi_arg_ptrs: Vec<*mut c_void> = Vec::with_capacity(storages.len());

    for i in 0..storages.len() {
        let data_ptr: *mut c_void = match &mut storages[i] {
            ArgStorage::I8(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::U8(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::I16(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::U16(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::I32(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::U32(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::I64(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::U64(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::F32(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::F64(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::Ptr(v) => std::ptr::from_mut(v).cast(),
            ArgStorage::StrIn { ptr, .. } | ArgStorage::StrOut { ptr, .. } => {
                std::ptr::from_mut(ptr).cast()
            }
            ArgStorage::BitVec(vec) => vec.as_mut_ptr().cast(),
            ArgStorage::LogicVec(vec) => vec.as_mut_ptr().cast(),
        };
        if is_indirect[i] {
            ptr_slots[i] = data_ptr;
            ffi_arg_ptrs.push(std::ptr::from_mut(&mut ptr_slots[i]).cast());
        } else {
            ffi_arg_ptrs.push(data_ptr);
        }
    }

    let ret_tag = match decl.ret_ty {
        DpiType::Void => FFI_VOID,
        DpiType::Byte { signed: true } => FFI_SINT8,
        DpiType::Byte { signed: false } | DpiType::BitScalar | DpiType::LogicScalar => FFI_UINT8,
        DpiType::ShortInt { signed: true } => FFI_SINT16,
        DpiType::ShortInt { signed: false } => FFI_UINT16,
        DpiType::Int { signed: true } => FFI_SINT32,
        DpiType::Int { signed: false } | DpiType::BitVec { .. } => FFI_UINT32,
        DpiType::LongInt { signed: true } => FFI_SINT64,
        DpiType::LongInt { signed: false } => FFI_UINT64,
        DpiType::Real => FFI_DOUBLE,
        DpiType::ShortReal => FFI_FLOAT,
        DpiType::String | DpiType::Chandle => FFI_POINTER,
        DpiType::LogicVec { .. } => {
            return Err(SimError::UnsupportedConstruct(format!(
                "DPI-C import '{}': packed 4-state logic vector return values must use an `output` parameter",
                decl.sv_name
            )));
        }
    };

    // libffi requires return storage of at least `sizeof(ffi_arg)` (8 bytes on 64-bit).
    let mut ret_buf: [u64; 2] = [0; 2];

    // Keep the active DPI frame alive until AFTER output `const char**` and return `const char*`
    // values have been copied into owned Rust `String`s, because C callees may return pointers
    // owned by `ActiveDpiFrame` (e.g., `svGetNameFromScope()` or exported `string` returns).
    let _guard = ActiveFrameGuard::push(ctx);
    // SAFETY: `fn_ptr` was resolved via `dlsym`; `arg_tags` and `ffi_arg_ptrs` have identical
    // lengths matching `decl.params`, every storage element outlives this call, and `ret_buf`
    // is 16-byte aligned storage large enough for any scalar/float/pointer `ffi_arg`.
    let rc = unsafe {
        svrun_dpi_ffi_call(
            fn_ptr,
            ret_tag,
            ffi_arg_ptrs.len() as u32,
            arg_tags.as_ptr(),
            if ffi_arg_ptrs.is_empty() {
                std::ptr::null_mut()
            } else {
                ffi_arg_ptrs.as_mut_ptr()
            },
            ret_buf.as_mut_ptr().cast(),
        )
    };

    if rc != 0 {
        return Err(SimError::Runtime(format!(
            "libffi invocation of DPI-C function '{}' failed with code {rc}",
            decl.c_name
        )));
    }

    // Unmarshal `output` / `inout` values back into `args`.
    for (i, param) in decl.params.iter().enumerate() {
        if !matches!(
            param.dir,
            ParamDir::Output | ParamDir::Inout | ParamDir::Ref
        ) {
            continue;
        }
        let updated = match (&storages[i], param.ty) {
            (ArgStorage::I8(v), DpiType::Byte { signed: true }) => DpiValue::Byte(*v),
            (ArgStorage::U8(v), DpiType::Byte { signed: false }) => DpiValue::UByte(*v),
            (ArgStorage::I16(v), DpiType::ShortInt { signed: true }) => DpiValue::ShortInt(*v),
            (ArgStorage::U16(v), DpiType::ShortInt { signed: false }) => DpiValue::UShortInt(*v),
            (ArgStorage::I32(v), DpiType::Int { signed: true }) => DpiValue::Int(*v),
            (ArgStorage::U32(v), DpiType::Int { signed: false }) => DpiValue::UInt(*v),
            (ArgStorage::I64(v), DpiType::LongInt { signed: true }) => DpiValue::LongInt(*v),
            (ArgStorage::U64(v), DpiType::LongInt { signed: false }) => DpiValue::ULongInt(*v),
            (ArgStorage::F64(v), DpiType::Real) => DpiValue::from_f64(*v),
            (ArgStorage::F32(v), DpiType::ShortReal) => DpiValue::from_f32(*v),
            (ArgStorage::Ptr(p), DpiType::Chandle) => DpiValue::Chandle(*p as usize as u64),
            (ArgStorage::U8(v), DpiType::BitScalar) => DpiValue::Bit((*v & 1) != 0),
            (ArgStorage::U8(v), DpiType::LogicScalar) => DpiValue::Logic(sv_logic_to_bit4(*v)),
            (ArgStorage::StrOut { ptr, .. }, DpiType::String) => {
                if ptr.is_null() {
                    DpiValue::String(String::new())
                } else {
                    // SAFETY: C callee wrote a valid NUL-terminated string pointer into `*ptr`.
                    let s = unsafe { CStr::from_ptr(*ptr) }
                        .to_string_lossy()
                        .into_owned();
                    DpiValue::String(s)
                }
            }
            (ArgStorage::BitVec(words), DpiType::BitVec { width, signed }) => {
                DpiValue::BitVec(sv_bit_vec_to_logic4(words, width, signed))
            }
            (ArgStorage::LogicVec(chunks), DpiType::LogicVec { width, signed }) => {
                DpiValue::LogicVec(sv_logic_vec_to_logic4(chunks, width, signed))
            }
            _ => continue,
        };
        args[i] = updated;
    }

    // Decode return value from `ret_buf`.
    // Note: libffi zero/sign-extends integer types smaller than `ffi_arg` (64-bit) into `ret_buf[0]`,
    // whereas `float` and `double` are stored directly at `&ret_buf[0]`.
    let ret_val = match decl.ret_ty {
        DpiType::Void => DpiValue::Void,
        DpiType::Byte { signed: true } => DpiValue::Byte(ret_buf[0] as i8),
        DpiType::Byte { signed: false } => DpiValue::UByte(ret_buf[0] as u8),
        DpiType::ShortInt { signed: true } => DpiValue::ShortInt(ret_buf[0] as i16),
        DpiType::ShortInt { signed: false } => DpiValue::UShortInt(ret_buf[0] as u16),
        DpiType::Int { signed: true } => DpiValue::Int(ret_buf[0] as i32),
        DpiType::Int { signed: false } => DpiValue::UInt(ret_buf[0] as u32),
        DpiType::LongInt { signed: true } => DpiValue::LongInt(ret_buf[0] as i64),
        DpiType::LongInt { signed: false } => DpiValue::ULongInt(ret_buf[0]),
        DpiType::Real => DpiValue::Real(ret_buf[0]),
        DpiType::ShortReal => {
            // SAFETY: `ret_buf` holds a `float` written by libffi at byte offset 0.
            let f = unsafe { *ret_buf.as_ptr().cast::<f32>() };
            DpiValue::from_f32(f)
        }
        DpiType::Chandle => {
            // SAFETY: `ret_buf` holds a `void*` written by libffi at byte offset 0.
            let p = unsafe { *ret_buf.as_ptr().cast::<*mut c_void>() };
            DpiValue::Chandle(p as usize as u64)
        }
        DpiType::String => {
            // SAFETY: `ret_buf` holds a `const char*` written by libffi at byte offset 0.
            let p = unsafe { *ret_buf.as_ptr().cast::<*const c_char>() };
            if p.is_null() {
                DpiValue::String(String::new())
            } else {
                // SAFETY: C callee returned a valid NUL-terminated string pointer.
                let s = unsafe { CStr::from_ptr(p) }.to_string_lossy().into_owned();
                DpiValue::String(s)
            }
        }
        DpiType::BitScalar => DpiValue::Bit((ret_buf[0] & 1) != 0),
        DpiType::LogicScalar => DpiValue::Logic(sv_logic_to_bit4(ret_buf[0] as u8)),
        DpiType::BitVec { width, signed } => {
            let w0 = ret_buf[0] as u32;
            DpiValue::BitVec(sv_bit_vec_to_logic4(&[w0], width, signed))
        }
        DpiType::LogicVec { width, signed } => {
            DpiValue::LogicVec(svrun::Logic4::all_x(width, signed))
        }
    };

    Ok(ret_val)
}
