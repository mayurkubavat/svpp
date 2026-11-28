//! Safe `cocotb 2.1.0` discovery and environment configuration for `svrun-vpi`.

use std::path::{Path, PathBuf};
use std::process::Command;

use crate::error::{VpiError, VpiResult};

/// Discovered `cocotb` installation paths needed to run Python `@cocotb.test()` suites via VPI.
#[derive(Clone, Debug)]
pub struct CocotbEnv {
    /// Python interpreter executable (`PYGPI_PYTHON_BIN`).
    pub python_bin: PathBuf,
    /// Path to `libcocotbvpi_*.so` (defaults to `libcocotbvpi_icarus.so`).
    pub vpi_lib: PathBuf,
    /// Path to `libpython*.dylib` / `libpython*.so`.
    pub libpython: PathBuf,
    /// `pygpi` entry point string (`<simulator.so>,initialize`).
    pub pygpi_entry: String,
    /// `cocotb/libs` directory (appended to `PATH` / `DYLD_LIBRARY_PATH`).
    pub libs_dir: PathBuf,
    /// Python `sys.path` entries joined with OS path separator.
    pub python_sys_path: String,
}

impl CocotbEnv {
    /// Discovers `cocotb` using `python_bin` (or auto-detecting `PYGPI_PYTHON_BIN` / `python3` / conda).
    pub fn discover(python_bin_override: Option<&Path>) -> VpiResult<Self> {
        let python_bin = resolve_python_bin(python_bin_override)?;
        let probe = r#"
import os, sys, cocotb_tools.config as c, find_libpython
print("VPI=" + str(c.lib_name_path("vpi", "icarus")))
print("LIBS=" + str(c.libs_dir))
lp = find_libpython.find_libpython() or ""
print("LIBPYTHON=" + lp)
print("PYGPI=" + str(c.pygpi_entry_point()))
print("SYSPATH=" + os.pathsep.join(sys.path))
"#;
        let output = Command::new(&python_bin)
            .arg("-c")
            .arg(probe)
            .output()
            .map_err(|e| {
                VpiError::CocotbDiscovery(format!(
                    "failed to execute Python '{}': {e}",
                    python_bin.display()
                ))
            })?;
        if !output.status.success() {
            return Err(VpiError::CocotbDiscovery(format!(
                "Python '{}' could not import cocotb: {}",
                python_bin.display(),
                String::from_utf8_lossy(&output.stderr).trim()
            )));
        }

        let stdout = String::from_utf8_lossy(&output.stdout);
        let mut vpi_lib = None;
        let mut libs_dir = None;
        let mut libpython = None;
        let mut pygpi_entry = None;
        let mut python_sys_path = String::new();

        for line in stdout.lines() {
            if let Some(v) = line.strip_prefix("VPI=") {
                vpi_lib = Some(PathBuf::from(v.trim()));
            } else if let Some(v) = line.strip_prefix("LIBS=") {
                libs_dir = Some(PathBuf::from(v.trim()));
            } else if let Some(v) = line.strip_prefix("LIBPYTHON=") {
                if !v.trim().is_empty() {
                    libpython = Some(PathBuf::from(v.trim()));
                }
            } else if let Some(v) = line.strip_prefix("PYGPI=") {
                pygpi_entry = Some(v.trim().to_string());
            } else if let Some(v) = line.strip_prefix("SYSPATH=") {
                python_sys_path = v.trim().to_string();
            }
        }

        let vpi_lib = vpi_lib.filter(|p| p.exists()).ok_or_else(|| {
            VpiError::CocotbDiscovery("libcocotbvpi_icarus.so not found".to_string())
        })?;
        let libs_dir = libs_dir
            .ok_or_else(|| VpiError::CocotbDiscovery("cocotb libs_dir not found".to_string()))?;
        let libpython = libpython.ok_or_else(|| {
            VpiError::CocotbDiscovery(
                "libpython shared library not found via find_libpython".to_string(),
            )
        })?;
        let pygpi_entry = pygpi_entry
            .filter(|s| !s.is_empty())
            .ok_or_else(|| VpiError::CocotbDiscovery("pygpi_entry_point not found".to_string()))?;

        Ok(Self {
            python_bin,
            vpi_lib,
            libpython,
            pygpi_entry,
            libs_dir,
            python_sys_path,
        })
    }

    /// Computes the `GPI_USERS` value expected by `cocotb 2.1.0` `libgpi.so`.
    #[must_use]
    pub fn gpi_users(&self) -> String {
        format!("{};{}", self.libpython.display(), self.pygpi_entry)
    }
}

fn resolve_python_bin(override_path: Option<&Path>) -> VpiResult<PathBuf> {
    if let Some(p) = override_path {
        return Ok(p.to_path_buf());
    }
    if let Ok(env_py) = std::env::var("PYGPI_PYTHON_BIN") {
        let p = PathBuf::from(env_py);
        if p.exists() {
            return Ok(p);
        }
    }
    let candidates = [
        PathBuf::from("/opt/miniconda3/bin/python3"),
        PathBuf::from("python3"),
    ];
    for cand in candidates {
        let ok = Command::new(&cand)
            .args(["-c", "import cocotb"])
            .output()
            .is_ok_and(|o| o.status.success());
        if ok {
            return Ok(cand);
        }
    }
    Err(VpiError::CocotbDiscovery(
        "no Python 3 interpreter with `cocotb` installed was found (set PYGPI_PYTHON_BIN or --python)".to_string(),
    ))
}
