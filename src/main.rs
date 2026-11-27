//! `svrun` command-line SystemVerilog simulator driver (human + agent-first CLI).

use std::path::PathBuf;
use std::process::ExitCode;

use svrun::{
    exit_code, simulate_with, BackendKind, ExecutionConfig, SimError, SimOptions, StopReason,
};

fn print_help() {
    println!(
        "svrun {} — IEEE 1800-2023 SystemVerilog simulator (built on svlang)\n\
         \n\
         USAGE:\n\
           svrun [OPTIONS] <FILES...>\n\
           svrun mcp                   Start stdio JSON-RPC 2.0 MCP server (requires `--features mcp`)\n\
         \n\
         OPTIONS:\n\
           -s, --top <MODULE>          Explicit top module name\n\
           -f, -F <FILELIST>           Simulator filelist\n\
           -I <DIR>, +incdir+<DIR>     Include search directory\n\
           -D <NAME[=VAL]>, +define+   Preprocessor macro definition\n\
           -G <NAME=VAL>               Parameter override\n\
           --single-unit               Compile all files in one $unit\n\
           --max-time <TICKS>          Maximum simulation time (default: 1000000)\n\
           --strict-time-limit         Exit with code 5 if max-time is reached before $finish\n\
           --vcd <PATH>                Write VCD waveform trace to PATH\n\
           --fst <PATH>                Write FST waveform trace to PATH (requires `--features fst`)\n\
           --backend <MODE>            Execution backend: scalar | parallel | gpu (default: scalar)\n\
           --threads <N>               Worker threads for parallel backend\n\
           --json                      Emit structured JSON output (`schema: svrun.run/1`)\n\
           --stats-json                Emit structured telemetry JSON to stderr (or stdout with --json)\n\
           -V, --version               Print version and exit\n\
           -h, --help                  Print help and exit\n\
         \n\
         EXIT CODES:\n\
           0  Success          1  Runtime/I/O error     2  CLI usage error\n\
           3  Compile error    4  Unsupported construct 5  Time limit reached",
        env!("CARGO_PKG_VERSION")
    );
}

struct CliAction {
    opts: SimOptions,
    json_out: bool,
    stats_json: bool,
    strict_time_limit: bool,
}

enum ParsedCli {
    ExitOk,
    ServeMcp,
    Run(Box<CliAction>),
}

fn parse_cli(args: &[String]) -> Result<ParsedCli, String> {
    if args.first().map(String::as_str) == Some("mcp") {
        return Ok(ParsedCli::ServeMcp);
    }

    let mut opts = SimOptions::default();
    let mut backend_str = String::from("scalar");
    let mut threads: Option<usize> = None;
    let mut json_out = false;
    let mut stats_json = false;
    let mut strict_time_limit = false;

    let mut idx = 0;
    while idx < args.len() {
        let arg = args[idx].as_str();
        match arg {
            "-h" | "--help" => {
                print_help();
                return Ok(ParsedCli::ExitOk);
            }
            "-V" | "--version" => {
                println!("svrun {}", env!("CARGO_PKG_VERSION"));
                return Ok(ParsedCli::ExitOk);
            }
            "--single-unit" => {
                opts.frontend.single_unit = true;
            }
            "--json" => {
                json_out = true;
            }
            "--stats-json" => {
                stats_json = true;
            }
            "--strict-time-limit" => {
                strict_time_limit = true;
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
            "--fst" => {
                idx += 1;
                let path = args
                    .get(idx)
                    .ok_or_else(|| "--fst requires a file path".to_string())?;
                opts.fst_path = Some(PathBuf::from(path));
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

    Ok(ParsedCli::Run(Box::new(CliAction {
        opts,
        json_out,
        stats_json,
        strict_time_limit,
    })))
}

fn split_define(raw: &str) -> (String, Option<String>) {
    match raw.split_once('=') {
        Some((k, v)) => (k.to_string(), Some(v.to_string())),
        None => (raw.to_string(), None),
    }
}

fn escape_json(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = std::fmt::Write::write_fmt(&mut out, format_args!("\\u{:04x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn stop_reason_name(r: StopReason) -> &'static str {
    match r {
        StopReason::Finished => "finished",
        StopReason::Stopped => "stopped",
        StopReason::NoEvents => "no_events",
        StopReason::TimeLimit => "time_limit",
        StopReason::StepComplete => "step_complete",
        _ => "unknown",
    }
}

fn format_error_json(err: &SimError) -> String {
    let hints = err
        .did_you_mean()
        .iter()
        .map(|s| escape_json(s))
        .collect::<Vec<_>>()
        .join(",");
    format!(
        "{{\"schema\":\"svrun.error/1\",\"code\":{},\"exit_code\":{},\"message\":{},\"did_you_mean\":[{}],\"suggested_action\":{}}}",
        escape_json(err.code()),
        err.cli_exit_code(),
        escape_json(&err.to_string()),
        hints,
        escape_json(err.suggested_action())
    )
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let wants_json = args.iter().any(|a| a == "--json");

    let parsed = match parse_cli(&args) {
        Ok(p) => p,
        Err(msg) => {
            let err = SimError::InvalidOption(msg);
            if wants_json {
                println!("{}", format_error_json(&err));
            } else {
                eprintln!("svrun: {err}");
            }
            return ExitCode::from(exit_code::USAGE);
        }
    };

    match parsed {
        ParsedCli::ExitOk => ExitCode::from(exit_code::OK),
        ParsedCli::ServeMcp => {
            #[cfg(feature = "mcp")]
            {
                let mut srv = svrun::mcp::McpServer::new();
                match srv.serve_stdio() {
                    Ok(()) => ExitCode::from(exit_code::OK),
                    Err(err) => {
                        eprintln!("svrun mcp: {err}");
                        ExitCode::from(err.cli_exit_code())
                    }
                }
            }
            #[cfg(not(feature = "mcp"))]
            {
                eprintln!(
                    "svrun: `svrun mcp` requires building with `--features mcp` (e.g. `cargo build --features mcp`)"
                );
                ExitCode::from(exit_code::USAGE)
            }
        }
        ParsedCli::Run(action) => match simulate_with(&action.opts) {
            Ok(out) => {
                let code = if action.strict_time_limit && out.stop_reason == StopReason::TimeLimit {
                    exit_code::TIME_LIMIT
                } else {
                    exit_code::OK
                };
                if action.json_out {
                    println!(
                        "{{\"schema\":\"svrun.run/1\",\"exit_code\":{},\"stop_reason\":{},\"end_time\":{},\"delta_count\":{},\"backend\":{},\"wall_us\":{},\"signal_count\":{},\"process_count\":{},\"partition_count\":{},\"under_ai\":{},\"stdout\":{}}}",
                        code,
                        escape_json(stop_reason_name(out.stop_reason)),
                        out.end_time,
                        out.delta_count,
                        escape_json(out.backend),
                        out.stats.wall_us,
                        out.stats.signal_count,
                        out.stats.process_count,
                        out.stats.partition_count,
                        out.stats.under_ai,
                        escape_json(&out.stdout),
                    );
                } else {
                    print!("{}", out.stdout);
                    if action.stats_json {
                        eprintln!(
                            "{{\"schema\":\"svrun.stats/1\",\"stop_reason\":{},\"end_time\":{},\"delta_count\":{},\"backend\":{},\"wall_us\":{},\"signal_count\":{},\"process_count\":{},\"partition_count\":{},\"under_ai\":{}}}",
                            escape_json(stop_reason_name(out.stop_reason)),
                            out.end_time,
                            out.delta_count,
                            escape_json(out.backend),
                            out.stats.wall_us,
                            out.stats.signal_count,
                            out.stats.process_count,
                            out.stats.partition_count,
                            out.stats.under_ai,
                        );
                    }
                }
                ExitCode::from(code)
            }
            Err(err) => {
                if action.json_out {
                    println!("{}", format_error_json(&err));
                } else {
                    eprintln!("svrun: {err}");
                }
                ExitCode::from(err.cli_exit_code())
            }
        },
    }
}
