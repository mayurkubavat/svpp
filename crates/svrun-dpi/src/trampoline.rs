//! Pure safe Rust generator & compiler for IEEE 1800-2023 `export "DPI-C"` C trampolines.
//!
//! When a SystemVerilog design declares `export "DPI-C" [c_name =] function ...;`, user C
//! libraries call `c_name(...)` directly as a normal C symbol. This module synthesizes a
//! small C shim defining each exported C symbol and forwarding through
//! `svrun_dpi_dispatch_export`, compiles it with `clang` / `cc` into a temporary shared
//! library, and returns its path for `RTLD_GLOBAL` loading prior to user DPI libraries.

use std::fmt::Write as _;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};

use svrun::ir::{DpiExportDecl, DpiType, ParamDir};

use crate::error::{DpiError, DpiResult};

static TRAMPOLINE_SEQ: AtomicU64 = AtomicU64::new(1);

/// Generates the C source code defining exported C symbols for `exports`.
#[must_use]
pub fn generate_export_trampoline_c(exports: &[DpiExportDecl]) -> String {
    let mut out = String::new();
    let _ = writeln!(out, "#include <stdint.h>");
    let _ = writeln!(out, "#include <stddef.h>");
    let _ = writeln!(out, "#include <string.h>");
    let _ = writeln!(out, "#include \"svdpi.h\"");
    let _ = writeln!(out);
    let _ = writeln!(out, "typedef struct {{");
    let _ = writeln!(out, "    uint64_t scalar;");
    let _ = writeln!(out, "    void *ptr;");
    let _ = writeln!(out, "}} SvrunDpiWireArg;");
    let _ = writeln!(out);
    let _ = writeln!(
        out,
        "extern int svrun_dpi_dispatch_export(const char *c_name, uint32_t argc, SvrunDpiWireArg *args, SvrunDpiWireArg *ret);"
    );
    let _ = writeln!(out);

    for exp in exports {
        let ret_c = c_return_type(exp.ret_ty);
        let _ = write!(out, "{ret_c} {}(", exp.c_name);
        if exp.params.is_empty() {
            let _ = write!(out, "void");
        } else {
            for (i, p) in exp.params.iter().enumerate() {
                if i > 0 {
                    let _ = write!(out, ", ");
                }
                let p_ty = c_param_type(p.ty, p.dir);
                let _ = write!(out, "{p_ty} arg{i}");
            }
        }
        let _ = writeln!(out, ") {{");
        let n = exp.params.len();
        if n > 0 {
            let _ = writeln!(out, "    SvrunDpiWireArg wargs[{n}];");
            let _ = writeln!(out, "    memset(wargs, 0, sizeof(wargs));");
        }
        let _ = writeln!(out, "    SvrunDpiWireArg wret = {{0, NULL}};");

        // Marshal inputs/inouts into wargs.
        for (i, p) in exp.params.iter().enumerate() {
            let is_ptr = matches!(p.dir, ParamDir::Output | ParamDir::Inout | ParamDir::Ref);
            match p.ty {
                DpiType::BitVec { .. } | DpiType::LogicVec { .. } => {
                    let _ = writeln!(out, "    wargs[{i}].ptr = (void *)arg{i};");
                }
                DpiType::String => {
                    if is_ptr {
                        let _ = writeln!(
                            out,
                            "    wargs[{i}].ptr = arg{i} ? (void *)(*arg{i}) : NULL;"
                        );
                    } else {
                        let _ = writeln!(out, "    wargs[{i}].ptr = (void *)arg{i};");
                    }
                }
                DpiType::Real => {
                    if is_ptr {
                        let _ = writeln!(
                            out,
                            "    if (arg{i}) {{ memcpy(&wargs[{i}].scalar, arg{i}, sizeof(double)); }}"
                        );
                    } else {
                        let _ = writeln!(
                            out,
                            "    memcpy(&wargs[{i}].scalar, &arg{i}, sizeof(double));"
                        );
                    }
                }
                DpiType::ShortReal => {
                    if is_ptr {
                        let _ = writeln!(
                            out,
                            "    if (arg{i}) {{ uint32_t tmp = 0; memcpy(&tmp, arg{i}, sizeof(float)); wargs[{i}].scalar = tmp; }}"
                        );
                    } else {
                        let _ = writeln!(
                            out,
                            "    {{ uint32_t tmp = 0; memcpy(&tmp, &arg{i}, sizeof(float)); wargs[{i}].scalar = tmp; }}"
                        );
                    }
                }
                DpiType::Chandle => {
                    if is_ptr {
                        let _ = writeln!(
                            out,
                            "    wargs[{i}].scalar = arg{i} ? (uint64_t)(uintptr_t)(*arg{i}) : 0;"
                        );
                    } else {
                        let _ =
                            writeln!(out, "    wargs[{i}].scalar = (uint64_t)(uintptr_t)arg{i};");
                    }
                }
                DpiType::Void => {}
                DpiType::Byte { .. }
                | DpiType::ShortInt { .. }
                | DpiType::Int { .. }
                | DpiType::LongInt { .. }
                | DpiType::BitScalar
                | DpiType::LogicScalar => {
                    if is_ptr {
                        let _ = writeln!(
                            out,
                            "    if (arg{i}) {{ wargs[{i}].scalar = (uint64_t)(*arg{i}); }}"
                        );
                    } else {
                        let _ = writeln!(out, "    wargs[{i}].scalar = (uint64_t)arg{i};");
                    }
                }
            }
        }

        let wargs_arg = if n > 0 { "wargs" } else { "NULL" };
        let _ = writeln!(
            out,
            "    (void)svrun_dpi_dispatch_export(\"{}\", {n}u, {wargs_arg}, &wret);",
            exp.c_name
        );

        // Unmarshal output / inout scalars & strings back into caller pointers.
        for (i, p) in exp.params.iter().enumerate() {
            if !matches!(p.dir, ParamDir::Output | ParamDir::Inout | ParamDir::Ref) {
                continue;
            }
            match p.ty {
                DpiType::BitVec { .. } | DpiType::LogicVec { .. } | DpiType::Void => {}
                DpiType::String => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (const char *)wargs[{i}].ptr; }}"
                    );
                }
                DpiType::Real => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ memcpy(arg{i}, &wargs[{i}].scalar, sizeof(double)); }}"
                    );
                }
                DpiType::ShortReal => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ uint32_t tmp = (uint32_t)wargs[{i}].scalar; memcpy(arg{i}, &tmp, sizeof(float)); }}"
                    );
                }
                DpiType::Chandle => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (void *)(uintptr_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::Byte { signed: true } => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (int8_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::Byte { signed: false } => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (uint8_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::ShortInt { signed: true } => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (int16_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::ShortInt { signed: false } => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (uint16_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::Int { signed: true } => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (int32_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::Int { signed: false } => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (uint32_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::LongInt { signed: true } => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (int64_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::LongInt { signed: false } => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (uint64_t)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::BitScalar => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (svBit)wargs[{i}].scalar; }}"
                    );
                }
                DpiType::LogicScalar => {
                    let _ = writeln!(
                        out,
                        "    if (arg{i}) {{ *arg{i} = (svLogic)wargs[{i}].scalar; }}"
                    );
                }
            }
        }

        // Return value.
        match exp.ret_ty {
            DpiType::Void => {}
            DpiType::Byte { signed: true } => {
                let _ = writeln!(out, "    return (int8_t)wret.scalar;");
            }
            DpiType::Byte { signed: false } => {
                let _ = writeln!(out, "    return (uint8_t)wret.scalar;");
            }
            DpiType::ShortInt { signed: true } => {
                let _ = writeln!(out, "    return (int16_t)wret.scalar;");
            }
            DpiType::ShortInt { signed: false } => {
                let _ = writeln!(out, "    return (uint16_t)wret.scalar;");
            }
            DpiType::Int { signed: true } | DpiType::LogicVec { .. } => {
                let _ = writeln!(out, "    return (int32_t)wret.scalar;");
            }
            DpiType::Int { signed: false } => {
                let _ = writeln!(out, "    return (uint32_t)wret.scalar;");
            }
            DpiType::LongInt { signed: true } => {
                let _ = writeln!(out, "    return (int64_t)wret.scalar;");
            }
            DpiType::LongInt { signed: false } => {
                let _ = writeln!(out, "    return (uint64_t)wret.scalar;");
            }
            DpiType::Real => {
                let _ = writeln!(
                    out,
                    "    double r = 0.0; memcpy(&r, &wret.scalar, sizeof(double)); return r;"
                );
            }
            DpiType::ShortReal => {
                let _ = writeln!(
                    out,
                    "    uint32_t tmp = (uint32_t)wret.scalar; float r = 0.0f; memcpy(&r, &tmp, sizeof(float)); return r;"
                );
            }
            DpiType::String => {
                let _ = writeln!(out, "    return (const char *)wret.ptr;");
            }
            DpiType::Chandle => {
                let _ = writeln!(out, "    return (void *)(uintptr_t)wret.scalar;");
            }
            DpiType::BitScalar => {
                let _ = writeln!(out, "    return (svBit)wret.scalar;");
            }
            DpiType::LogicScalar => {
                let _ = writeln!(out, "    return (svLogic)wret.scalar;");
            }
            DpiType::BitVec { .. } => {
                let _ = writeln!(out, "    return (svBitVecVal)wret.scalar;");
            }
        }
        let _ = writeln!(out, "}}");
        let _ = writeln!(out);
    }

    out
}

/// Compiles `exports` into a temporary shared library exporting each C symbol and returns its path.
pub fn compile_export_trampoline(
    exports: &[DpiExportDecl],
    include_dir: &Path,
) -> DpiResult<PathBuf> {
    let seq = TRAMPOLINE_SEQ.fetch_add(1, Ordering::Relaxed);
    let pid = std::process::id();
    let dir = std::env::temp_dir().join(format!("svrun_dpi_exports_{pid}_{seq}"));
    std::fs::create_dir_all(&dir)?;

    let c_path = dir.join("exports.c");
    let lib_ext = if cfg!(target_os = "macos") {
        "dylib"
    } else {
        "so"
    };
    let lib_path = dir.join(format!("libsvrun_dpi_exports.{lib_ext}"));

    let c_src = generate_export_trampoline_c(exports);
    std::fs::write(&c_path, c_src)?;

    let compiler = std::env::var("CC").unwrap_or_else(|_| "clang".to_string());
    let mut cmd = Command::new(&compiler);
    cmd.arg("-shared")
        .arg("-fPIC")
        .arg("-std=c11")
        .arg("-I")
        .arg(include_dir)
        .arg(&c_path)
        .arg("-o")
        .arg(&lib_path);

    if cfg!(target_os = "macos") {
        cmd.arg("-undefined").arg("dynamic_lookup");
    }

    let output = cmd.output().map_err(|e| {
        DpiError::ExportTrampoline(format!("failed to invoke C compiler '{compiler}': {e}"))
    })?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        return Err(DpiError::ExportTrampoline(format!(
            "failed to compile export trampoline: {stderr}"
        )));
    }
    Ok(lib_path)
}

fn c_return_type(ty: DpiType) -> &'static str {
    match ty {
        DpiType::Void => "void",
        DpiType::Byte { signed: true } => "int8_t",
        DpiType::Byte { signed: false } => "uint8_t",
        DpiType::ShortInt { signed: true } => "int16_t",
        DpiType::ShortInt { signed: false } => "uint16_t",
        DpiType::Int { signed: true } | DpiType::LogicVec { .. } => "int32_t",
        DpiType::Int { signed: false } => "uint32_t",
        DpiType::LongInt { signed: true } => "int64_t",
        DpiType::LongInt { signed: false } => "uint64_t",
        DpiType::Real => "double",
        DpiType::ShortReal => "float",
        DpiType::String => "const char *",
        DpiType::Chandle => "void *",
        DpiType::BitScalar => "svBit",
        DpiType::LogicScalar => "svLogic",
        DpiType::BitVec { .. } => "svBitVecVal",
    }
}

fn c_param_type(ty: DpiType, dir: ParamDir) -> &'static str {
    let is_out = matches!(dir, ParamDir::Output | ParamDir::Inout | ParamDir::Ref);
    match ty {
        DpiType::Void => "void",
        DpiType::Byte { signed: true } => {
            if is_out {
                "int8_t *"
            } else {
                "int8_t"
            }
        }
        DpiType::Byte { signed: false } => {
            if is_out {
                "uint8_t *"
            } else {
                "uint8_t"
            }
        }
        DpiType::ShortInt { signed: true } => {
            if is_out {
                "int16_t *"
            } else {
                "int16_t"
            }
        }
        DpiType::ShortInt { signed: false } => {
            if is_out {
                "uint16_t *"
            } else {
                "uint16_t"
            }
        }
        DpiType::Int { signed: true } => {
            if is_out {
                "int32_t *"
            } else {
                "int32_t"
            }
        }
        DpiType::Int { signed: false } => {
            if is_out {
                "uint32_t *"
            } else {
                "uint32_t"
            }
        }
        DpiType::LongInt { signed: true } => {
            if is_out {
                "int64_t *"
            } else {
                "int64_t"
            }
        }
        DpiType::LongInt { signed: false } => {
            if is_out {
                "uint64_t *"
            } else {
                "uint64_t"
            }
        }
        DpiType::Real => {
            if is_out {
                "double *"
            } else {
                "double"
            }
        }
        DpiType::ShortReal => {
            if is_out {
                "float *"
            } else {
                "float"
            }
        }
        DpiType::String => {
            if is_out {
                "const char **"
            } else {
                "const char *"
            }
        }
        DpiType::Chandle => {
            if is_out {
                "void **"
            } else {
                "void *"
            }
        }
        DpiType::BitScalar => {
            if is_out {
                "svBit *"
            } else {
                "svBit"
            }
        }
        DpiType::LogicScalar => {
            if is_out {
                "svLogic *"
            } else {
                "svLogic"
            }
        }
        DpiType::BitVec { .. } => {
            if is_out {
                "svBitVecVal *"
            } else {
                "const svBitVecVal *"
            }
        }
        DpiType::LogicVec { .. } => {
            if is_out {
                "svLogicVecVal *"
            } else {
                "const svLogicVecVal *"
            }
        }
    }
}
