//! `svrun-vpi` CLI runner: executes SystemVerilog designs under IEEE 1800-2023 VPI plugins
//! or Python `cocotb 2.1.0` `@cocotb.test()` testbenches.

#![deny(unsafe_code)]

use std::path::PathBuf;
use std::process::ExitCode;

use svrun::{DebugSession, SimOptions, Simulator};
use svrun_vpi::{run_with_vpi_libs, vpi_include_dir, CocotbEnv, VpiRunConfig};

fn print_usage() {
    eprintln!(
        "Usage:\n  svrun-vpi <sv_files...> [--vpi-lib <lib>] [--cocotb-module <mod>] [--python <python3>] [--python-path <dir>] [--top <top>] [--max-time <N>] [--vcd <path>] [-- +plusarg...]\n  svrun-vpi include-dir"
    );
}

fn run_cli() -> Result<(), String> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() || matches!(args[0].as_str(), "-h" | "--help") {
        print_usage();
        return Ok(());
    }
    if args[0] == "include-dir" {
        println!("{}", vpi_include_dir().display());
        return Ok(());
    }

    let mut sv_files: Vec<PathBuf> = Vec::new();
    let mut vpi_libs: Vec<PathBuf> = Vec::new();
    let mut cocotb_module: Option<String> = None;
    let mut python_override: Option<PathBuf> = None;
    let mut extra_python_paths: Vec<PathBuf> = Vec::new();
    let mut top: Option<String> = None;
    let mut max_time: u64 = 10_000_000;
    let mut vcd_path: Option<PathBuf> = None;
    let mut vlog_argv: Vec<String> = vec!["svrun-vpi".to_string()];

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--" => {
                for a in &args[i + 1..] {
                    vlog_argv.push(a.clone());
                }
                break;
            }
            "--vpi-lib" => {
                i += 1;
                let p = args
                    .get(i)
                    .ok_or_else(|| "missing value after --vpi-lib".to_string())?;
                vpi_libs.push(PathBuf::from(p));
            }
            "--cocotb-module" => {
                i += 1;
                let m = args
                    .get(i)
                    .ok_or_else(|| "missing value after --cocotb-module".to_string())?;
                cocotb_module = Some(m.clone());
            }
            "--python" => {
                i += 1;
                let p = args
                    .get(i)
                    .ok_or_else(|| "missing value after --python".to_string())?;
                python_override = Some(PathBuf::from(p));
            }
            "--python-path" => {
                i += 1;
                let p = args
                    .get(i)
                    .ok_or_else(|| "missing value after --python-path".to_string())?;
                extra_python_paths.push(PathBuf::from(p));
            }
            "--top" | "-s" => {
                i += 1;
                let t = args
                    .get(i)
                    .ok_or_else(|| "missing value after --top".to_string())?;
                top = Some(t.clone());
            }
            "--max-time" => {
                i += 1;
                let raw = args
                    .get(i)
                    .ok_or_else(|| "missing value after --max-time".to_string())?;
                max_time = raw
                    .parse::<u64>()
                    .map_err(|e| format!("invalid --max-time '{raw}': {e}"))?;
            }
            "--vcd" => {
                i += 1;
                let p = args
                    .get(i)
                    .ok_or_else(|| "missing value after --vcd".to_string())?;
                vcd_path = Some(PathBuf::from(p));
            }
            plus if plus.starts_with('+') => {
                vlog_argv.push(plus.to_string());
            }
            other if other.starts_with('-') => {
                return Err(format!("unknown option '{other}'"));
            }
            path => sv_files.push(PathBuf::from(path)),
        }
        i += 1;
    }

    if sv_files.is_empty() {
        return Err("no SystemVerilog input files provided".to_string());
    }

    let mut opts = SimOptions {
        max_time,
        vcd_path,
        ..SimOptions::default()
    };
    for f in sv_files {
        opts = opts.with_file(f);
    }
    if let Some(t) = &top {
        opts = opts.with_top(t.clone());
    }

    let sim = Simulator::from_options(&opts).map_err(|e| e.to_string())?;
    let resolved_top = top.unwrap_or_else(|| sim.design().top.clone());

    let mut using_cocotb = false;
    if let Some(module_name) = cocotb_module {
        using_cocotb = true;
        let env = CocotbEnv::discover(python_override.as_deref()).map_err(|e| e.to_string())?;
        if vpi_libs.is_empty() {
            vpi_libs.push(env.vpi_lib.clone());
        }

        // Assemble PYTHONPATH (extra_python_paths + existing PYTHONPATH + cocotb sys.path).
        let mut py_paths: Vec<String> = extra_python_paths
            .iter()
            .map(|p| p.to_string_lossy().into_owned())
            .collect();
        if let Ok(existing) = std::env::var("PYTHONPATH") {
            if !existing.is_empty() {
                py_paths.push(existing);
            }
        }
        if !env.python_sys_path.is_empty() {
            py_paths.push(env.python_sys_path.clone());
        }
        let sep = if cfg!(windows) { ";" } else { ":" };
        let combined_pypath = py_paths.join(sep);

        // Set cocotb 2.1.0 GPI environment variables before loading `libcocotbvpi_*.so`.
        // Note: `std::env::set_var` is safe in edition 2021 single-threaded CLI startup before
        // any secondary threads or CPython interpreter are initialized.
        std::env::set_var("PYGPI_PYTHON_BIN", &env.python_bin);
        if std::env::var_os("GPI_USERS").is_none() {
            std::env::set_var("GPI_USERS", env.gpi_users());
        }
        std::env::set_var("PYTHONPATH", combined_pypath);
        std::env::set_var("COCOTB_TEST_MODULES", &module_name);
        std::env::set_var("COCOTB_TOPLEVEL", &resolved_top);
        std::env::set_var("TOPLEVEL_LANG", "verilog");
    }

    if vpi_libs.is_empty() {
        return Err("provide --vpi-lib <lib> or --cocotb-module <mod>".to_string());
    }

    let cfg = VpiRunConfig {
        max_time,
        vlog_argv,
    };
    let out = run_with_vpi_libs(sim, &vpi_libs, &cfg, !using_cocotb).map_err(|e| e.to_string())?;
    if !out.sv_stdout.is_empty() {
        print!("{}", out.sv_stdout);
    }
    if !out.vpi_stdout.is_empty() {
        print!("{}", out.vpi_stdout);
    }
    Ok(())
}

fn main() -> ExitCode {
    match run_cli() {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("svrun-vpi error: {msg}");
            ExitCode::FAILURE
        }
    }
}
