//! Safe [`svrun::DpiDispatcher`] implementation backed by dynamically loaded C/C++ shared libraries.

use std::path::{Path, PathBuf};
use std::sync::Arc;

use svrun::ir::{DpiExportDecl, DpiImportDecl, SimDesign};
use svrun::{DpiContext, DpiDispatcher, DpiValue, SimError, SimResult};

use crate::error::{DpiError, DpiResult};
use crate::ffi::{self, DynamicLibrary};
use crate::trampoline;

/// Dynamically loaded DPI-C shared library dispatcher implementing [`svrun::DpiDispatcher`].
///
/// Loads optional generated `export "DPI-C"` trampolines (`RTLD_GLOBAL`) first so user
/// C/C++ shared libraries can call exported SystemVerilog functions directly by C symbol name.
pub struct DpiLibraryDispatcher {
    /// Export trampoline shared library (kept alive for the lifetime of the dispatcher).
    export_lib: Option<DynamicLibrary>,
    /// Temporary directory holding the generated export trampoline (cleaned up on drop).
    export_temp_dir: Option<PathBuf>,
    /// User-supplied compiled DPI-C shared libraries searched in registration order.
    libraries: Vec<DynamicLibrary>,
}

impl DpiLibraryDispatcher {
    /// Returns the filesystem directory containing the bundled IEEE 1800-2023 `svdpi.h`.
    #[must_use]
    pub fn svdpi_include_dir() -> PathBuf {
        PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("include")
    }

    /// Loads one or more compiled C/C++ shared libraries (`lib_paths`) for `design`.
    ///
    /// If `design.dpi_exports` is non-empty, automatically compiles and loads the C export
    /// trampoline library first so `dlopen` resolves C→SV exported function symbols seamlessly.
    pub fn load_for_design<P: AsRef<Path>>(
        design: &SimDesign,
        lib_paths: &[P],
    ) -> DpiResult<Arc<Self>> {
        Self::load_with_exports(&design.dpi_exports, lib_paths)
    }

    /// Loads `lib_paths` after synthesizing export trampolines for `exports` (if non-empty).
    pub fn load_with_exports<P: AsRef<Path>>(
        exports: &[DpiExportDecl],
        lib_paths: &[P],
    ) -> DpiResult<Arc<Self>> {
        ffi::retain_svdpi_symbols();
        let (export_lib, export_temp_dir) = if exports.is_empty() {
            (None, None)
        } else {
            let include_dir = Self::svdpi_include_dir();
            let lib_path = trampoline::compile_export_trampoline(exports, &include_dir)?;
            let temp_dir = lib_path.parent().map(Path::to_path_buf);
            let lib = DynamicLibrary::open(&lib_path)?;
            (Some(lib), temp_dir)
        };

        let mut libraries = Vec::with_capacity(lib_paths.len());
        for p in lib_paths {
            libraries.push(DynamicLibrary::open(p.as_ref())?);
        }

        Ok(Arc::new(Self {
            export_lib,
            export_temp_dir,
            libraries,
        }))
    }
}

impl Drop for DpiLibraryDispatcher {
    fn drop(&mut self) {
        self.libraries.clear();
        self.export_lib = None;
        if let Some(dir) = self.export_temp_dir.take() {
            let _ = std::fs::remove_dir_all(dir);
        }
    }
}

impl DpiDispatcher for DpiLibraryDispatcher {
    fn call_import(
        &self,
        decl: &DpiImportDecl,
        args: &mut [DpiValue],
        ctx: &mut DpiContext<'_>,
    ) -> SimResult<DpiValue> {
        let sym = self
            .libraries
            .iter()
            .find_map(|lib| lib.lookup(&decl.c_name))
            .ok_or_else(|| {
                SimError::from(DpiError::SymbolNotFound {
                    symbol: decl.c_name.clone(),
                })
            })?;
        ffi::invoke_dpi_import(sym, decl, args, ctx)
    }
}
