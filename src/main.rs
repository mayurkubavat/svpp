//! `svrun` command-line SystemVerilog simulator driver.

use std::path::PathBuf;
use std::process::ExitCode;

use svrun::{simulate_with, BackendKind, ExecutionConfig, SimOptions};

fn print_help() {
    println!(
        "svrun {} — IEEE 1800-2023 SystemVerilog simulator (built on svlang)\n\
         \n\
         USAGE:\n\
           svrun [OPTIONS] <FILES...>\n\
         \n\
         OPTIONS:\n\
           -s, --top <MODULE>          Explicit top module name\n\
           -f, -F <FILELIST>           Simulator filelist\n\
           -I <DIR>, +incdir+<DIR>     Include search directory\n\
           -D <NAME[=VAL]>, +define+   Preprocessor macro definition\n\
           -G <NAME=VAL>               Parameter override\n\
           --single-unit               Compile all files in one $unit\n\
           --max-time <TICKS>          Maximum simulation time (default: 1000000)\n\
           --vcd <PATH>                Write VCD waveform trace to PATH\n\
           --backend <MODE>            Execution backend: scalar | parallel | gpu (default: scalar)\n\
           --threads <N>               Worker threads for parallel backend\n\
           -V, --version               Print version and exit\n\
           -h, --help                  Print help and exit",
        env!("CARGO_PKG_VERSION")
    );
}

fn parse_cli(args: &[String]) -> Result<Option<SimOptions>, String> {
    let mut opts = SimOptions::default();
    let mut backend_str = String::from("scalar");
    let mut threads: Option<usize> = None;

    let mut idx = 0;
    while idx < args.len() {
        let arg = args[idx].as_str();
        match arg {
            "-h" | "--help" => {
                print_help();
                return Ok(None);
            }
            "-V" | "--version" => {
                println!("svrun {}", env!("CARGO_PKG_VERSION"));
                return Ok(None);
            }
            "--single-unit" => {
                opts.frontend.single_unit = true;
            }
            "-s" | "--top" | "-top" => {
                idx += 1;
                let top = args
                    .get(idx)
                    .ok_or_else(|| format!("{arg} requires a module name"))?;
                opts.frontend.tops.push(top.clone());
            }
            "-f" | "-F" => {
                idx += 1;
                let fl = args
                    .get(idx)
                    .ok_or_else(|| format!("{arg} requires a filelist path"))?;
                opts.frontend.args.push(arg.to_string());
                opts.frontend.args.push(fl.clone());
            }
            "-I" => {
                idx += 1;
                let dir = args
                    .get(idx)
                    .ok_or_else(|| "-I requires a directory".to_string())?;
                opts.frontend.include_dirs.push(PathBuf::from(dir));
            }
            "-D" => {
                idx += 1;
                let def = args
                    .get(idx)
                    .ok_or_else(|| "-D requires NAME[=VAL]".to_string())?;
                let (name, val) = split_define(def);
                opts.frontend.defines.push((name, val));
            }
            "-G" => {
                idx += 1;
                let kv = args
                    .get(idx)
                    .ok_or_else(|| "-G requires NAME=VAL".to_string())?;
                let (name, val) = kv
                    .split_once('=')
                    .ok_or_else(|| format!("expected NAME=VAL for -G, got '{kv}'"))?;
                opts.frontend
                    .params
                    .push((name.to_string(), val.to_string()));
            }
            "--max-time" => {
                idx += 1;
                let val = args
                    .get(idx)
                    .ok_or_else(|| "--max-time requires a number".to_string())?;
                opts.max_time = val
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --max-time value '{val}'"))?;
            }
            "--vcd" => {
                idx += 1;
                let path = args
                    .get(idx)
                    .ok_or_else(|| "--vcd requires a file path".to_string())?;
                opts.vcd_path = Some(PathBuf::from(path));
            }
            "--backend" => {
                idx += 1;
                backend_str.clone_from(
                    args.get(idx)
                        .ok_or_else(|| "--backend requires scalar|parallel|gpu".to_string())?,
                );
            }
            "--threads" => {
                idx += 1;
                let val = args
                    .get(idx)
                    .ok_or_else(|| "--threads requires a positive integer".to_string())?;
                let count = val
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --threads value '{val}'"))?;
                threads = Some(count);
            }
            flag if flag.starts_with("+incdir+") => {
                for dir in flag
                    .trim_start_matches("+incdir+")
                    .split('+')
                    .filter(|d| !d.is_empty())
                {
                    opts.frontend.include_dirs.push(PathBuf::from(dir));
                }
            }
            flag if flag.starts_with("+define+") => {
                for def in flag
                    .trim_start_matches("+define+")
                    .split('+')
                    .filter(|d| !d.is_empty())
                {
                    let (name, val) = split_define(def);
                    opts.frontend.defines.push((name, val));
                }
            }
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' (try --help)"));
            }
            path => {
                opts.frontend.files.push(PathBuf::from(path));
            }
        }
        idx += 1;
    }

    if opts.frontend.files.is_empty() && opts.frontend.args.is_empty() {
        return Err("no SystemVerilog input files provided (try --help)".to_string());
    }

    let backend = match backend_str.as_str() {
        "scalar" => BackendKind::CpuScalar,
        "parallel" => BackendKind::CpuParallel { threads },
        "gpu" => BackendKind::Gpu {
            device_index: None,
            batch_size: 1,
        },
        other => {
            return Err(format!(
                "unknown backend '{other}' (expected scalar|parallel|gpu)"
            ))
        }
    };
    opts.execution = ExecutionConfig {
        backend,
        ..ExecutionConfig::default()
    };

    Ok(Some(opts))
}

fn split_define(raw: &str) -> (String, Option<String>) {
    match raw.split_once('=') {
        Some((k, v)) => (k.to_string(), Some(v.to_string())),
        None => (raw.to_string(), None),
    }
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let opts = match parse_cli(&args) {
        Ok(Some(o)) => o,
        Ok(None) => return ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("svrun: {msg}");
            return ExitCode::FAILURE;
        }
    };

    match simulate_with(&opts) {
        Ok(out) => {
            print!("{}", out.stdout);
            ExitCode::SUCCESS
        }
        Err(err) => {
            eprintln!("svrun: {err}");
            ExitCode::FAILURE
        }
    }
}
