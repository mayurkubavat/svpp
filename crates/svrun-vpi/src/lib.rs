//! Optional IEEE 1800-2023 Clauses 36–38 VPI host runtime and `cocotb 2.1.0` runner for `svrun`.
//!
//! All `unsafe` VPI C ABI entry points and `dlopen` loading are confined strictly inside
//! the private `ffi` module; every other module in this crate is 100% safe Rust
//! (`#![deny(unsafe_code)]`).

#![deny(unsafe_code)]

pub mod cocotb;
pub mod constants;
pub mod engine;
pub mod error;
#[allow(unsafe_code)]
mod ffi;

use std::path::{Path, PathBuf};

use svrun::{SimOptions, Simulator};

pub use cocotb::CocotbEnv;
pub use engine::{VpiRunConfig, VpiRunOutput, VpiVecVal};
pub use error::{VpiError, VpiResult};

/// Returns the filesystem directory containing the bundled IEEE 1800-2023 `vpi_user.h`.
#[must_use]
pub fn vpi_include_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("include")
}

/// Runs a SystemVerilog [`Simulator`] driven by one or more compiled VPI shared libraries.
///
/// Set `close_libs_on_exit` to `true` for standalone C VPI plugins; keep `false` when loading
/// `cocotb` (`libcocotbvpi_*.so`), which embeds `CPython` and expects process-lifetime library state.
pub fn run_with_vpi_libs<P: AsRef<Path>>(
    sim: Simulator,
    vpi_libs: &[P],
    config: &VpiRunConfig,
    close_libs_on_exit: bool,
) -> VpiResult<VpiRunOutput> {
    ffi::run_vpi_session(sim, vpi_libs, config, close_libs_on_exit)
}

/// Convenience helper: compiles `options` into a [`Simulator`] and runs it with `vpi_libs`.
pub fn simulate_with_vpi<P: AsRef<Path>>(
    options: &SimOptions,
    vpi_libs: &[P],
    config: &VpiRunConfig,
    close_libs_on_exit: bool,
) -> VpiResult<VpiRunOutput> {
    let sim = Simulator::from_options(options)?;
    run_with_vpi_libs(sim, vpi_libs, config, close_libs_on_exit)
}
