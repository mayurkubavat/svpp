//! `svrun-dpi` CLI helper: run SystemVerilog designs with compiled C/C++ DPI-C shared libraries.

#![deny(unsafe_code)]

use std::path::PathBuf;
use std::process::ExitCode;

use svrun::{DebugSession, SimOptions, Simulator};
use svrun_dpi::DpiLibraryDispatcher;

fn print_usage() {
    eprintln!(
        "Usage:\n  svrun-dpi run <sv_files...> --dpi-lib <lib.dylib|lib.so> [--dpi-lib <lib2>] [--top <top>] [--max-time <N>] [--vcd <path>]\n  svrun-dpi include-dir"
    );
}

fn run_cli() -> Result<(), String> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() || matches!(args[0].as_str(), "-h" | "--help") {
        print_usage();
        return Ok(());
    }
    if args[0] == "include-dir" {
        println!("{}", DpiLibraryDispatcher::svdpi_include_dir().display());
        return Ok(());
    }

    let start_idx = usize::from(args[0] == "run");
    let mut sv_files: Vec<PathBuf> = Vec::new();
    let mut dpi_libs: Vec<PathBuf> = Vec::new();
    let mut top: Option<String> = None;
    let mut max_time: u64 = 1_000_000;
    let mut vcd_path: Option<PathBuf> = None;

    let mut i = start_idx;
    while i < args.len() {
        match args[i].as_str() {
            "--dpi-lib" => {
                i += 1;
                let p = args
                    .get(i)
                    .ok_or_else(|| "missing value after --dpi-lib".to_string())?;
                dpi_libs.push(PathBuf::from(p));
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
    if let Some(t) = top {
        opts = opts.with_top(t);
    }

    let mut sim = Simulator::from_options(&opts).map_err(|e| e.to_string())?;
    let dispatcher = DpiLibraryDispatcher::load_for_design(sim.design(), &dpi_libs)
        .map_err(|e| e.to_string())?;
    sim.set_dpi_dispatcher(Some(dispatcher));

    let out = sim.run(max_time).map_err(|e| e.to_string())?;
    print!("{}", out.stdout);
    Ok(())
}

fn main() -> ExitCode {
    match run_cli() {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("svrun-dpi error: {msg}");
            ExitCode::FAILURE
        }
    }
}
