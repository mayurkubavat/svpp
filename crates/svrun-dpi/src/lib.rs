//! Optional IEEE 1800-2023 Clause 35 DPI-C runtime crate for `svrun`.
//!
//! All `unsafe` FFI, POSIX dynamic library loading, and `libffi` ABI calls are isolated
//! strictly inside the private `ffi` module; every other module in this crate is 100% safe
//! Rust (`#![deny(unsafe_code)]`).
//!
//! Ships a standard IEEE 1800-2023 Annex I C header at `crates/svrun-dpi/include/svdpi.h`
//! (discoverable programmatically via [`DpiLibraryDispatcher::svdpi_include_dir`]).

#![deny(unsafe_code)]

pub mod dispatcher;
pub mod error;
#[allow(unsafe_code)]
mod ffi;
pub mod marshal;
pub mod trampoline;

pub use dispatcher::DpiLibraryDispatcher;
pub use error::{DpiError, DpiResult};
pub use marshal::{
    bit4_to_sv_logic, logic4_to_sv_bit_vec, logic4_to_sv_logic_vec, packed_word_count,
    sv_bit_vec_to_logic4, sv_logic_to_bit4, sv_logic_vec_to_logic4, SvLogicVecVal, SV_0, SV_1,
    SV_X, SV_Z,
};
