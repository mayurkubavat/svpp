//! `svrun-sc` CLI driver for Rung 3 lockstep IEEE 1666 SystemC 3.0 ↔ SystemVerilog co-simulation.

#![forbid(unsafe_code)]

use std::fmt::Write as _;
use std::path::PathBuf;
use std::process::ExitCode;

use svrun::{exit_code, SimError, StopReason};
use svrun_sc::{
    run_lockstep, BindingDirection, LockstepConfig, PortBindingSpec, ScError, ScPortType,
};
use svrun_wavedb::{EvidencePayload, PortMapping};

fn print_help() {
    println!(
        "svrun-sc {} — IEEE 1666 SystemC 3.0 ↔ IEEE 1800-2023 lockstep co-simulator\n\
         \n\
         USAGE:\n\
           svrun-sc [OPTIONS] --sc-module <TYPE> <SV_FILES...>\n\
         \n\
         OPTIONS:\n\
           --sv <PATH>                             Add SystemVerilog source file (repeatable)\n\
           -s, --top <MODULE>                      Explicit top module name\n\
           -f, -F <FILELIST>                       Simulator filelist\n\
           -I <DIR>, +incdir+<DIR>                 Include search directory\n\
           -D <NAME[=VAL]>, +define+<NAME[=VAL]>   Preprocessor macro definition\n\
           -G <NAME=VAL>                           Parameter override\n\
           --single-unit                           Compile all files in one $unit\n\
           --sc-module <TYPE>                      Registered SystemC SC_MODULE type name\n\
           --sc-instance <NAME>                    SystemC top instance name\n\
           --port <SV=SC:DIR:TYPE>                 Bind SV signal to SC port (DIR: sv2sc|sc2sv|inout)\n\
           --compare <REF=DUT[:2state][:ignore_x]> Compare SC reference port against SV DUT signal\n\
           --clock <SIG>                           Clock signal path for posedge comparisons\n\
           --max-time <N>                          Maximum simulation ticks (default: 1000000)\n\
           --strict-time-limit                     Exit with code 5 if max-time is reached\n\
           --stop-on-divergence                    Stop simulation at first Postponed divergence\n\
           --stop-on-x-guard                       Stop simulation at first SV->SC X-guard violation\n\
           --cone-depth <N>                        Backward causal cone depth (default: 4)\n\
           --max-tokens <N>                        Maximum evidence packet tokens (default: 1800)\n\
           --timescale-ps <N>                      Picoseconds per SV tick (default: 1000)\n\
           --quantum-ps <N>                        Optional TLM-2.0 global quantum in ps\n\
           --json                                  Emit `svrun.evidence/1` JSON (or `svrun.error/1`)\n\
           -V, --version                           Print version and exit\n\
           -h, --help                              Print help and exit\n\
         \n\
         EXIT CODES:\n\
           0  Success          1  Runtime/I/O error     2  CLI usage error\n\
           3  Compile error    4  Unsupported/no SystemC 5  Time limit reached",
        env!("CARGO_PKG_VERSION")
    );
}

enum ParsedCli {
    ExitOk,
    Run(Box<CliArgs>),
}

struct CliArgs {
    config: LockstepConfig,
    strict_time_limit: bool,
    json_out: bool,
}

fn split_define(raw: &str) -> (String, Option<String>) {
    match raw.split_once('=') {
        Some((k, v)) => (k.to_string(), Some(v.to_string())),
        None => (raw.to_string(), None),
    }
}

fn parse_direction(raw: &str) -> Result<BindingDirection, String> {
    match raw.trim().to_ascii_lowercase().as_str() {
        "sv2sc" | "sv_to_sc" | "sv-to-sc" | "in" => Ok(BindingDirection::SvToSc),
        "sc2sv" | "sc_to_sv" | "sc-to-sv" | "out" => Ok(BindingDirection::ScToSv),
        "inout" | "bi" => Ok(BindingDirection::InOut),
        other => Err(format!(
            "unknown port direction '{other}' (expected sv2sc|sc2sv|inout)"
        )),
    }
}

fn parse_port_type(raw: &str) -> Result<ScPortType, String> {
    let norm = raw.trim().to_ascii_lowercase();
    let ty = match norm.as_str() {
        "bool" => ScPortType::Bool,
        "sc_logic" | "logic" => ScPortType::ScLogic,
        _ => {
            let Some(open) = norm.find('<') else {
                return Err(format!(
                    "unknown SystemC port type '{raw}' (expected bool|sc_logic|sc_uint<W>|sc_int<W>|sc_bv<W>|sc_lv<W>)"
                ));
            };
            let Some(close) = norm.strip_suffix('>') else {
                return Err(format!("malformed width in SystemC port type '{raw}'"));
            };
            let kind = &norm[..open];
            let width_str = &close[open + 1..];
            let width = width_str
                .trim()
                .parse::<u32>()
                .map_err(|_| format!("invalid width '{width_str}' in port type '{raw}'"))?;
            match kind {
                "sc_uint" | "uint" | "u" => ScPortType::ScUint(width),
                "sc_int" | "int" | "i" => ScPortType::ScInt(width),
                "sc_bv" | "bv" => ScPortType::ScBv(width),
                "sc_lv" | "lv" => ScPortType::ScLv(width),
                _ => {
                    return Err(format!("unknown SystemC port type '{raw}'"));
                }
            }
        }
    };
    ty.validate().map_err(|e| e.to_string())?;
    Ok(ty)
}

fn parse_port_binding(raw: &str) -> Result<PortBindingSpec, String> {
    let (sv_path, rhs) = raw
        .split_once('=')
        .ok_or_else(|| format!("invalid --port '{raw}': expected SV=SC:DIR:TYPE"))?;
    let mut parts = rhs.splitn(3, ':');
    let sc_port = parts
        .next()
        .ok_or_else(|| format!("invalid --port '{raw}': missing SC port name"))?
        .trim();
    let dir_str = parts
        .next()
        .ok_or_else(|| format!("invalid --port '{raw}': missing direction (sv2sc|sc2sv|inout)"))?;
    let type_str = parts
        .next()
        .ok_or_else(|| format!("invalid --port '{raw}': missing SystemC port type"))?;
    let sv_trimmed = sv_path.trim();
    if sv_trimmed.is_empty() || sc_port.is_empty() {
        return Err(format!(
            "invalid --port '{raw}': SV path and SC port name must be non-empty"
        ));
    }
    Ok(PortBindingSpec {
        sv_path: sv_trimmed.to_string(),
        sc_port: sc_port.to_string(),
        direction: parse_direction(dir_str)?,
        port_type: parse_port_type(type_str)?,
    })
}

fn parse_compare_mapping(raw: &str) -> Result<PortMapping, String> {
    let mut parts = raw.split(':');
    let pair = parts
        .next()
        .ok_or_else(|| format!("invalid --compare '{raw}': expected REF=DUT"))?;
    let (ref_sig, dut_sig) = pair
        .split_once('=')
        .ok_or_else(|| format!("invalid --compare '{raw}': expected REF=DUT"))?;
    let ref_trimmed = ref_sig.trim();
    let dut_trimmed = dut_sig.trim();
    if ref_trimmed.is_empty() || dut_trimmed.is_empty() {
        return Err(format!(
            "invalid --compare '{raw}': both REF and DUT signal names must be non-empty"
        ));
    }
    let mut is_two_state_ref = false;
    let mut ignore_x_on_ref = false;
    for flag in parts {
        match flag {
            "2state" => is_two_state_ref = true,
            "ignore_x" => ignore_x_on_ref = true,
            other => {
                return Err(format!(
                    "unknown --compare modifier '{other}' (expected 2state or ignore_x)"
                ))
            }
        }
    }
    Ok(PortMapping {
        ref_signal: ref_trimmed.to_string(),
        dut_signal: dut_trimmed.to_string(),
        is_two_state_ref,
        ignore_x_on_ref,
    })
}

fn parse_cli(raw_args: &[String]) -> Result<ParsedCli, String> {
    let args = if raw_args.first().map(String::as_str) == Some("cosim") {
        &raw_args[1..]
    } else {
        raw_args
    };

    let mut config = LockstepConfig::default();
    let mut strict_time_limit = false;
    let mut json_out = false;

    let mut idx = 0usize;
    while idx < args.len() {
        let arg = args[idx].as_str();
        match arg {
            "-h" | "--help" => {
                print_help();
                return Ok(ParsedCli::ExitOk);
            }
            "-V" | "--version" => {
                println!("svrun-sc {}", env!("CARGO_PKG_VERSION"));
                return Ok(ParsedCli::ExitOk);
            }
            "--sv" => {
                idx += 1;
                let path = args
                    .get(idx)
                    .ok_or_else(|| "--sv requires a file path".to_string())?;
                config.sim_options.frontend.files.push(PathBuf::from(path));
            }
            "-s" | "--top" | "-top" => {
                idx += 1;
                let top = args
                    .get(idx)
                    .ok_or_else(|| format!("{arg} requires a module name"))?;
                config.sim_options.frontend.tops.push(top.clone());
            }
            "-f" | "-F" => {
                idx += 1;
                let fl = args
                    .get(idx)
                    .ok_or_else(|| format!("{arg} requires a filelist path"))?;
                config.sim_options.frontend.args.push(arg.to_string());
                config.sim_options.frontend.args.push(fl.clone());
            }
            "-I" => {
                idx += 1;
                let dir = args
                    .get(idx)
                    .ok_or_else(|| "-I requires a directory".to_string())?;
                config
                    .sim_options
                    .frontend
                    .include_dirs
                    .push(PathBuf::from(dir));
            }
            "-D" => {
                idx += 1;
                let def = args
                    .get(idx)
                    .ok_or_else(|| "-D requires NAME[=VAL]".to_string())?;
                let (name, val) = split_define(def);
                config.sim_options.frontend.defines.push((name, val));
            }
            "-G" => {
                idx += 1;
                let kv = args
                    .get(idx)
                    .ok_or_else(|| "-G requires NAME=VAL".to_string())?;
                let (name, val) = kv
                    .split_once('=')
                    .ok_or_else(|| format!("expected NAME=VAL for -G, got '{kv}'"))?;
                config
                    .sim_options
                    .frontend
                    .params
                    .push((name.to_string(), val.to_string()));
            }
            "--single-unit" => config.sim_options.frontend.single_unit = true,
            "--sc-module" => {
                idx += 1;
                config
                    .sc_module_type
                    .clone_from(args.get(idx).ok_or_else(|| {
                        "--sc-module requires a SystemC module type name".to_string()
                    })?);
            }
            "--sc-instance" => {
                idx += 1;
                config.sc_instance_name.clone_from(
                    args.get(idx)
                        .ok_or_else(|| "--sc-instance requires an instance name".to_string())?,
                );
            }
            "--port" => {
                idx += 1;
                let spec = args
                    .get(idx)
                    .ok_or_else(|| "--port requires SV=SC:DIR:TYPE".to_string())?;
                config.bindings.push(parse_port_binding(spec)?);
            }
            "--compare" => {
                idx += 1;
                let cmp = args
                    .get(idx)
                    .ok_or_else(|| "--compare requires REF=DUT[:2state][:ignore_x]".to_string())?;
                config.comparisons.push(parse_compare_mapping(cmp)?);
            }
            "--clock" => {
                idx += 1;
                config.clock_signal = Some(
                    args.get(idx)
                        .ok_or_else(|| "--clock requires a signal path".to_string())?
                        .clone(),
                );
            }
            "--max-time" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-time requires a tick count".to_string())?;
                config.sim_options.max_time = v
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --max-time '{v}'"))?;
            }
            "--strict-time-limit" => strict_time_limit = true,
            "--stop-on-divergence" => config.stop_on_divergence = true,
            "--stop-on-x-guard" => config.stop_on_x_guard = true,
            "--cone-depth" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--cone-depth requires an integer".to_string())?;
                config.cone_depth = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --cone-depth '{v}'"))?;
            }
            "--max-tokens" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-tokens requires an integer".to_string())?;
                config.max_tokens = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-tokens '{v}'"))?;
            }
            "--timescale-ps" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--timescale-ps requires an integer".to_string())?;
                config.sc_config.timescale_ps_per_tick = v
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --timescale-ps '{v}'"))?;
            }
            "--quantum-ps" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--quantum-ps requires an integer".to_string())?;
                config.sc_config.global_quantum_ps = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --quantum-ps '{v}'"))?,
                );
            }
            "--json" => json_out = true,
            flag if flag.starts_with("+incdir+") => {
                for dir in flag
                    .trim_start_matches("+incdir+")
                    .split('+')
                    .filter(|d| !d.is_empty())
                {
                    config
                        .sim_options
                        .frontend
                        .include_dirs
                        .push(PathBuf::from(dir));
                }
            }
            flag if flag.starts_with("+define+") => {
                for def in flag
                    .trim_start_matches("+define+")
                    .split('+')
                    .filter(|d| !d.is_empty())
                {
                    let (name, val) = split_define(def);
                    config.sim_options.frontend.defines.push((name, val));
                }
            }
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' (try --help)"));
            }
            path => {
                config.sim_options.frontend.files.push(PathBuf::from(path));
            }
        }
        idx += 1;
    }

    if config.sc_module_type.trim().is_empty() {
        return Err("missing required --sc-module <TYPE> (try --help)".to_string());
    }
    if config.sim_options.frontend.files.is_empty() && config.sim_options.frontend.args.is_empty() {
        return Err("no SystemVerilog input files provided (try --help)".to_string());
    }

    Ok(ParsedCli::Run(Box::new(CliArgs {
        config,
        strict_time_limit,
        json_out,
    })))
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
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn sc_error_exit_code(err: &ScError) -> u8 {
    match err {
        ScError::Unsupported(_) => exit_code::UNSUPPORTED,
        ScError::InvalidConfig(_) | ScError::InvalidBinding(_) => exit_code::USAGE,
        ScError::Sim(sim_err) => sim_err.cli_exit_code(),
        _ => exit_code::RUNTIME,
    }
}

fn format_sc_error_json(err: &ScError) -> String {
    format!(
        "{{\"schema\":\"svrun.error/1\",\"code\":{},\"exit_code\":{},\"message\":{}}}",
        escape_json(err.code()),
        sc_error_exit_code(err),
        escape_json(&err.to_string())
    )
}

fn main() -> ExitCode {
    let raw_args: Vec<String> = std::env::args().skip(1).collect();
    let wants_json = raw_args.iter().any(|a| a == "--json");

    let parsed = match parse_cli(&raw_args) {
        Ok(p) => p,
        Err(msg) => {
            let sim_err = SimError::InvalidOption(msg);
            if wants_json {
                let sc_err = ScError::Sim(sim_err);
                println!("{}", format_sc_error_json(&sc_err));
            } else {
                eprintln!("svrun-sc: {sim_err}");
            }
            return ExitCode::from(exit_code::USAGE);
        }
    };

    let CliArgs {
        config,
        strict_time_limit,
        json_out,
    } = match parsed {
        ParsedCli::ExitOk => return ExitCode::from(exit_code::OK),
        ParsedCli::Run(args) => *args,
    };

    match run_lockstep(&config) {
        Ok(res) => {
            let code = if strict_time_limit && res.sim_output.stop_reason == StopReason::TimeLimit {
                exit_code::TIME_LIMIT
            } else {
                exit_code::OK
            };
            if json_out {
                println!("{}", res.evidence.to_json());
            } else {
                print!("{}", res.sim_output.stdout);
                if let EvidencePayload::DiffTraces(diff) = &res.evidence.payload {
                    println!(
                        "[svrun.evidence/1] equivalent={} t_div={} compared={} divergences={} x_guards={} sc_deltas={} early_stop={}",
                        diff.equivalent,
                        diff.t_div.map_or_else(|| "-".to_string(), |t| t.to_string()),
                        diff.compared_ports,
                        diff.divergences.len(),
                        diff.x_guard_violations.len(),
                        res.sc_deltas,
                        res.early_stop
                    );
                }
            }
            ExitCode::from(code)
        }
        Err(err) => {
            let code = sc_error_exit_code(&err);
            if json_out {
                println!("{}", format_sc_error_json(&err));
            } else {
                eprintln!("svrun-sc: {err}");
            }
            ExitCode::from(code)
        }
    }
}
