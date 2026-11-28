//! `svl` command-line SystemVerilog simulator driver (human + agent-first CLI).

use std::collections::BTreeMap;
use std::io::ErrorKind;
use std::path::PathBuf;
use std::process::{Command, ExitCode};

use svl::debug::DebugSession;
use svl::svl_wavedb::{
    diff_traces, BurstSpec, EvidencePacket, EvidencePayload, FsmSpec, PortMapping, StallCondSpec,
    TraceMapping, WaveDb, WindowQueryOptions,
};
use svl::{
    exit_code, map_wavedb_error, simulate_with, what_if_to_summary, BackendKind, ExecutionConfig,
    Logic4, SimError, SimOptions, SimResult, Simulator, StopReason,
};

fn print_help() {
    println!(
        "svl {} — IEEE 1800-2023 SystemVerilog simulator (built on svlang)\n\
         \n\
         USAGE:\n\
           svl [OPTIONS] <FILES...>            Run simulation in CLI mode (default)\n\
           svl -gui [FILE|OPTIONS...]          Launch the SVL desktop GUI workbench\n\
           svl mcp                             Start stdio JSON-RPC 2.0 MCP server (requires `--features mcp`)\n\
           svl inspect [OPTIONS] [FILES...]  Inspect 4-state signal values (`svl.evidence/1`)\n\
           svl cone [OPTIONS] [FILES...]     Walk backward active driver cone (`svl.evidence/1`)\n\
           svl x-origin [OPTIONS] [FILES...] Find exact cycle & File:line X origin (`svl.evidence/1`)\n\
           svl wave-window [OPTIONS] [FILES...] Query transitions, stalls, FSMs, bursts (`svl.evidence/1`)\n\
           svl diff-traces [OPTIONS]         Diff reference vs DUT traces (`svl.evidence/1`)\n\
           svl diagnose [ARGS...]            Delegate AI diagnosis to `svl-ai` companion\n\
           svl cosim [ARGS...]               Delegate SystemC lockstep co-simulation\n\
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
           --json                      Emit structured JSON output (`schema: svl.run/1`)\n\
           --stats-json                Emit structured telemetry JSON to stderr (or stdout with --json)\n\
           -gui, --gui                 Open the SVL desktop GUI (forwards remaining args to `SVL.app`)\n\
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

enum WaveOrSvSource {
    Vcd(PathBuf),
    Fst(PathBuf),
    Sv(Box<SimOptions>),
}

struct InspectCmd {
    source: WaveOrSvSource,
    scope_or_glob: String,
    time: Option<u64>,
    max_signals: usize,
    max_tokens: usize,
    json_out: bool,
}

struct ConeCmd {
    source: WaveOrSvSource,
    signal: String,
    time: Option<u64>,
    max_time_explicit: bool,
    max_depth: usize,
    max_tokens: usize,
    what_if: Vec<(String, String)>,
    what_if_ticks: u64,
    json_out: bool,
}

struct XOriginCmd {
    source: WaveOrSvSource,
    signal: String,
    time: Option<u64>,
    max_tokens: usize,
    json_out: bool,
}

struct WaveWindowCmd {
    source: WaveOrSvSource,
    signals: Vec<String>,
    t_start: u64,
    t_end: Option<u64>,
    options: WindowQueryOptions,
    json_out: bool,
}

struct DiffTracesCmd {
    ref_source: WaveOrSvSource,
    dut_source: WaveOrSvSource,
    mapping: TraceMapping,
    json_out: bool,
}

#[allow(dead_code)]
enum McpBridgeMode {
    Auto,
    Disabled,
    ExplicitDir(PathBuf),
}

enum ParsedCli {
    ExitOk,
    ServeMcp(McpBridgeMode),
    Run(Box<CliAction>),
    Inspect(Box<InspectCmd>),
    Cone(Box<ConeCmd>),
    XOrigin(Box<XOriginCmd>),
    WaveWindow(Box<WaveWindowCmd>),
    DiffTraces(Box<DiffTracesCmd>),
    Diagnose(Vec<String>),
    Cosim(Vec<String>),
    Gui(Vec<String>),
}

fn parse_mcp_cli(args: &[String]) -> Result<ParsedCli, String> {
    let mut mode = McpBridgeMode::Auto;
    let mut idx = 0usize;
    while idx < args.len() {
        let arg = args[idx].as_str();
        match arg {
            "-h" | "--help" => {
                println!(
                    "svl mcp — Stdio JSON-RPC 2.0 MCP server with optional live SVL bridge\n\n\
                     USAGE:\n  svl mcp [OPTIONS]\n\n\
                     OPTIONS:\n  \
                       --studio-bridge [DIR]   Attach to live SVL atomic mailbox (default: ~/.svl/live-bridge)\n  \
                       --no-studio-bridge      Run strictly headless (ignore SVL_STUDIO_BRIDGE_DIR and live Studio)\n  \
                       -h, --help              Print this help message"
                );
                return Ok(ParsedCli::ExitOk);
            }
            "--no-studio-bridge" => {
                mode = McpBridgeMode::Disabled;
            }
            "--studio-bridge" => {
                if let Some(next) = args.get(idx + 1) {
                    if !next.starts_with('-') {
                        idx += 1;
                        mode = McpBridgeMode::ExplicitDir(PathBuf::from(next));
                        idx += 1;
                        continue;
                    }
                }
                mode = McpBridgeMode::ExplicitDir(svl::ui::default_studio_bridge_dir());
            }
            other if other.starts_with("--studio-bridge=") => {
                let raw = other.trim_start_matches("--studio-bridge=");
                let dir = if raw.is_empty() {
                    svl::ui::default_studio_bridge_dir()
                } else {
                    PathBuf::from(raw)
                };
                mode = McpBridgeMode::ExplicitDir(dir);
            }
            other => {
                return Err(format!(
                    "unknown option '{other}' for `svl mcp` (try `svl mcp --help`)"
                ));
            }
        }
        idx += 1;
    }
    Ok(ParsedCli::ServeMcp(mode))
}

fn parse_cli(args: &[String]) -> Result<ParsedCli, String> {
    match args.first().map(String::as_str) {
        Some("mcp") => return parse_mcp_cli(&args[1..]),
        Some("inspect") => return parse_inspect(&args[1..]),
        Some("cone") => return parse_cone(&args[1..]),
        Some("x-origin") => return parse_x_origin(&args[1..]),
        Some("wave-window") => return parse_wave_window(&args[1..]),
        Some("diff-traces") => return parse_diff_traces(&args[1..]),
        Some("diagnose") => return Ok(ParsedCli::Diagnose(args[1..].to_vec())),
        Some("cosim") => return Ok(ParsedCli::Cosim(args[1..].to_vec())),
        _ => {}
    }

    if args.iter().any(|a| a == "-gui" || a == "--gui") {
        let forwarded: Vec<String> = args
            .iter()
            .filter(|a| a.as_str() != "-gui" && a.as_str() != "--gui")
            .map(|a| {
                if !a.starts_with('-') {
                    let p = PathBuf::from(a);
                    if p.exists() {
                        if let Ok(abs) = p.canonicalize() {
                            return abs.display().to_string();
                        }
                    }
                }
                a.clone()
            })
            .collect();
        return Ok(ParsedCli::Gui(forwarded));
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
                println!("svl {}", env!("CARGO_PKG_VERSION"));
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
        "{{\"schema\":\"svl.error/1\",\"code\":{},\"exit_code\":{},\"message\":{},\"did_you_mean\":[{}],\"suggested_action\":{}}}",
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
                eprintln!("svl: {err}");
            }
            return ExitCode::from(exit_code::USAGE);
        }
    };

    match parsed {
        ParsedCli::ExitOk => ExitCode::from(exit_code::OK),
        ParsedCli::ServeMcp(bridge_mode) => {
            #[cfg(feature = "mcp")]
            {
                let ui_bridge: Box<dyn svl::UiBridge> = match bridge_mode {
                    McpBridgeMode::Disabled => Box::new(svl::HeadlessUiBridge::new(None)),
                    McpBridgeMode::ExplicitDir(dir) => {
                        let mb = svl::ui::FileMailboxUiBridge::new(dir);
                        let _ = mb.ensure_dirs();
                        Box::new(mb)
                    }
                    McpBridgeMode::Auto => {
                        let env_dir = std::env::var(svl::ui::STUDIO_BRIDGE_ENV_VAR).ok();
                        match env_dir.as_deref().map(str::trim) {
                            Some(raw)
                                if raw.eq_ignore_ascii_case("off")
                                    || raw.eq_ignore_ascii_case("none")
                                    || raw == "0" =>
                            {
                                Box::new(svl::HeadlessUiBridge::new(None))
                            }
                            Some(raw) if !raw.is_empty() => {
                                Box::new(svl::ui::FileMailboxUiBridge::new(PathBuf::from(raw)))
                            }
                            _ => Box::new(svl::ui::FileMailboxUiBridge::new(
                                svl::ui::default_home_studio_bridge_dir(),
                            )),
                        }
                    }
                };
                let mut srv = svl::mcp::McpServer::with_ui_bridge(ui_bridge);
                match srv.serve_stdio() {
                    Ok(()) => ExitCode::from(exit_code::OK),
                    Err(err) => {
                        eprintln!("svl mcp: {err}");
                        ExitCode::from(err.cli_exit_code())
                    }
                }
            }
            #[cfg(not(feature = "mcp"))]
            {
                let _ = bridge_mode;
                eprintln!(
                    "svl: `svl mcp` requires building with `--features mcp` (e.g. `cargo build --features mcp`)"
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
                        "{{\"schema\":\"svl.run/1\",\"exit_code\":{},\"stop_reason\":{},\"end_time\":{},\"delta_count\":{},\"backend\":{},\"wall_us\":{},\"signal_count\":{},\"process_count\":{},\"partition_count\":{},\"under_ai\":{},\"stdout\":{}}}",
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
                            "{{\"schema\":\"svl.stats/1\",\"stop_reason\":{},\"end_time\":{},\"delta_count\":{},\"backend\":{},\"wall_us\":{},\"signal_count\":{},\"process_count\":{},\"partition_count\":{},\"under_ai\":{}}}",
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
                    eprintln!("svl: {err}");
                }
                ExitCode::from(err.cli_exit_code())
            }
        },
        ParsedCli::Inspect(cmd) => run_evidence_cli(cmd.json_out, || exec_inspect(*cmd)),
        ParsedCli::Cone(cmd) => run_evidence_cli(cmd.json_out, || exec_cone(*cmd)),
        ParsedCli::XOrigin(cmd) => run_evidence_cli(cmd.json_out, || exec_x_origin(*cmd)),
        ParsedCli::WaveWindow(cmd) => run_evidence_cli(cmd.json_out, || exec_wave_window(*cmd)),
        ParsedCli::DiffTraces(cmd) => run_evidence_cli(cmd.json_out, || exec_diff_traces(*cmd)),
        ParsedCli::Diagnose(sub_args) => exec_diagnose(&sub_args, wants_json),
        ParsedCli::Cosim(sub_args) => exec_cosim(&sub_args, wants_json),
        ParsedCli::Gui(sub_args) => exec_gui(&sub_args, wants_json),
    }
}

fn run_evidence_cli(json_out: bool, f: impl FnOnce() -> SimResult<EvidencePacket>) -> ExitCode {
    match f() {
        Ok(pkt) => {
            if json_out {
                println!("{}", pkt.to_json());
            } else {
                print!("{}", format_evidence_human(&pkt));
            }
            ExitCode::from(exit_code::OK)
        }
        Err(err) => {
            if json_out {
                println!("{}", format_error_json(&err));
            } else {
                eprintln!("svl: {err}");
            }
            ExitCode::from(err.cli_exit_code())
        }
    }
}

fn format_evidence_human(pkt: &EvidencePacket) -> String {
    use std::fmt::Write as _;

    let mut out = String::new();
    let _ = writeln!(
        out,
        "[{}] kind={} status={} tokens={}/{} truncated={}",
        pkt.schema,
        pkt.kind.as_str(),
        pkt.status,
        pkt.token_estimate,
        pkt.max_tokens,
        pkt.truncated
    );
    for w in &pkt.warnings {
        let _ = writeln!(out, "  warning: {w}");
    }
    match &pkt.payload {
        EvidencePayload::InspectState(p) => {
            let _ = writeln!(
                out,
                "  time={} query={:?} matched={}/{} x={} z={} forced={}",
                p.time, p.query, p.returned, p.total_matched, p.x_count, p.z_count, p.forced_count
            );
            for s in &p.signals {
                let _ = writeln!(
                    out,
                    "  {} = {}{}{}",
                    s.path,
                    s.value,
                    if s.forced { " [forced]" } else { "" },
                    if s.has_x || s.has_z { " [XZ]" } else { "" }
                );
            }
        }
        EvidencePayload::ActiveDriverCone(p) => {
            let _ = writeln!(
                out,
                "  target={} time={} hash={} roots=[{}]",
                p.target,
                p.query_time,
                p.cone_hash,
                p.root_causes.join(", ")
            );
            for n in &p.chain {
                let _ = writeln!(
                    out,
                    "  [d={}] {} @ t={}:{} = {} ({}, loc={})",
                    n.depth,
                    n.path,
                    n.time,
                    n.delta,
                    n.value,
                    n.source,
                    n.loc.as_deref().unwrap_or("-")
                );
            }
        }
        EvidencePayload::FindXOrigin(p) => {
            let _ = writeln!(
                out,
                "  target={} time={} found={} origin={} @ t={}:{} ({}, loc={})",
                p.target,
                p.query_time,
                p.found,
                p.origin_signal.as_deref().unwrap_or("-"),
                p.origin_time
                    .map_or_else(|| "-".to_string(), |t| t.to_string()),
                p.origin_delta
                    .map_or_else(|| "-".to_string(), |d| d.to_string()),
                p.injection_kind.as_deref().unwrap_or("-"),
                p.origin_loc.as_deref().unwrap_or("-")
            );
        }
        EvidencePayload::QueryWaveWindow(p) => {
            let _ = writeln!(
                out,
                "  window=[{}, {}] signals={} stalls={} fsms={} bursts={}",
                p.t_start,
                p.t_end,
                p.signals.len(),
                p.stall_intervals.len(),
                p.fsm_timelines.len(),
                p.protocol_bursts.len()
            );
            for s in &p.signals {
                let _ = writeln!(
                    out,
                    "  {} transitions={} x_trans={} [{} -> {}]",
                    s.path, s.transitions, s.x_transitions, s.first_value, s.last_value
                );
            }
        }
        EvidencePayload::DiffTraces(p) => {
            let _ = writeln!(
                out,
                "  equivalent={} t_div={} compared={} divergences={} x_guards={}",
                p.equivalent,
                p.t_div.map_or_else(|| "-".to_string(), |t| t.to_string()),
                p.compared_ports,
                p.divergences.len(),
                p.x_guard_violations.len()
            );
        }
    }
    out
}

#[derive(Default)]
struct SvSourceAccum {
    vcd: Option<PathBuf>,
    fst: Option<PathBuf>,
    opts: SimOptions,
    backend_str: Option<String>,
    threads: Option<usize>,
    max_time_explicit: bool,
}

impl SvSourceAccum {
    fn try_consume(&mut self, args: &[String], idx: &mut usize) -> Result<bool, String> {
        let arg = args[*idx].as_str();
        match arg {
            "--vcd" => {
                *idx += 1;
                let p = args
                    .get(*idx)
                    .ok_or_else(|| "--vcd requires a file path".to_string())?;
                self.vcd = Some(PathBuf::from(p));
            }
            "--fst" => {
                *idx += 1;
                let p = args
                    .get(*idx)
                    .ok_or_else(|| "--fst requires a file path".to_string())?;
                self.fst = Some(PathBuf::from(p));
            }
            "--single-unit" => self.opts.frontend.single_unit = true,
            "-s" | "--top" | "-top" => {
                *idx += 1;
                let top = args
                    .get(*idx)
                    .ok_or_else(|| format!("{arg} requires a module name"))?;
                self.opts.frontend.tops.push(top.clone());
            }
            "-f" | "-F" => {
                *idx += 1;
                let fl = args
                    .get(*idx)
                    .ok_or_else(|| format!("{arg} requires a filelist path"))?;
                self.opts.frontend.args.push(arg.to_string());
                self.opts.frontend.args.push(fl.clone());
            }
            "-I" => {
                *idx += 1;
                let dir = args
                    .get(*idx)
                    .ok_or_else(|| "-I requires a directory".to_string())?;
                self.opts.frontend.include_dirs.push(PathBuf::from(dir));
            }
            "-D" => {
                *idx += 1;
                let def = args
                    .get(*idx)
                    .ok_or_else(|| "-D requires NAME[=VAL]".to_string())?;
                let (name, val) = split_define(def);
                self.opts.frontend.defines.push((name, val));
            }
            "-G" => {
                *idx += 1;
                let kv = args
                    .get(*idx)
                    .ok_or_else(|| "-G requires NAME=VAL".to_string())?;
                let (name, val) = kv
                    .split_once('=')
                    .ok_or_else(|| format!("expected NAME=VAL for -G, got '{kv}'"))?;
                self.opts
                    .frontend
                    .params
                    .push((name.to_string(), val.to_string()));
            }
            "--max-time" => {
                *idx += 1;
                let val = args
                    .get(*idx)
                    .ok_or_else(|| "--max-time requires a number".to_string())?;
                self.opts.max_time = val
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --max-time value '{val}'"))?;
                self.max_time_explicit = true;
            }
            "--backend" => {
                *idx += 1;
                let b = args
                    .get(*idx)
                    .ok_or_else(|| "--backend requires scalar|parallel|gpu".to_string())?;
                self.backend_str = Some(b.clone());
            }
            "--threads" => {
                *idx += 1;
                let val = args
                    .get(*idx)
                    .ok_or_else(|| "--threads requires a positive integer".to_string())?;
                self.threads = Some(
                    val.parse::<usize>()
                        .map_err(|_| format!("invalid --threads value '{val}'"))?,
                );
            }
            flag if flag.starts_with("+incdir+") => {
                for dir in flag
                    .trim_start_matches("+incdir+")
                    .split('+')
                    .filter(|d| !d.is_empty())
                {
                    self.opts.frontend.include_dirs.push(PathBuf::from(dir));
                }
            }
            flag if flag.starts_with("+define+") => {
                for def in flag
                    .trim_start_matches("+define+")
                    .split('+')
                    .filter(|d| !d.is_empty())
                {
                    let (name, val) = split_define(def);
                    self.opts.frontend.defines.push((name, val));
                }
            }
            _ => return Ok(false),
        }
        Ok(true)
    }

    fn finish(mut self) -> Result<(WaveOrSvSource, bool), String> {
        let has_sv = !self.opts.frontend.files.is_empty() || !self.opts.frontend.args.is_empty();
        let src_count =
            usize::from(self.vcd.is_some()) + usize::from(self.fst.is_some()) + usize::from(has_sv);
        if src_count != 1 {
            return Err(
                "provide exactly one input source: `--vcd <PATH>`, `--fst <PATH>`, or SystemVerilog `<FILES...>`"
                    .to_string(),
            );
        }
        if let Some(p) = self.vcd {
            return Ok((WaveOrSvSource::Vcd(p), self.max_time_explicit));
        }
        if let Some(p) = self.fst {
            return Ok((WaveOrSvSource::Fst(p), self.max_time_explicit));
        }
        let backend_str = self.backend_str.as_deref().unwrap_or("scalar");
        let backend = match backend_str {
            "scalar" => BackendKind::CpuScalar,
            "parallel" => BackendKind::CpuParallel {
                threads: self.threads,
            },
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
        self.opts.execution = ExecutionConfig {
            backend,
            ..ExecutionConfig::default()
        };
        self.opts.record_trace_index = true;
        self.opts.record_attribution = true;
        Ok((
            WaveOrSvSource::Sv(Box::new(self.opts)),
            self.max_time_explicit,
        ))
    }
}

fn load_wave_source(src: WaveOrSvSource) -> SimResult<WaveDb> {
    match src {
        WaveOrSvSource::Vcd(path) => WaveDb::from_vcd_file(path).map_err(map_wavedb_error),
        WaveOrSvSource::Fst(path) => {
            #[cfg(feature = "fst")]
            {
                WaveDb::from_fst_file(path).map_err(map_wavedb_error)
            }
            #[cfg(not(feature = "fst"))]
            {
                let _ = path;
                Err(SimError::InvalidOption(
                    "FST waveform input (`--fst`) requires building svl with `--features fst`"
                        .to_string(),
                ))
            }
        }
        WaveOrSvSource::Sv(opts) => {
            let mut sim = Simulator::from_options(&opts)?;
            let _ = sim.run(opts.max_time)?;
            Ok(sim.wavedb())
        }
    }
}

fn parse_inspect(args: &[String]) -> Result<ParsedCli, String> {
    let mut src = SvSourceAccum::default();
    let mut scope_or_glob = String::new();
    let mut time = None;
    let mut max_signals = 64usize;
    let mut max_tokens = WaveDb::DEFAULT_MAX_TOKENS;
    let mut json_out = false;

    let mut idx = 0usize;
    while idx < args.len() {
        if src.try_consume(args, &mut idx)? {
            idx += 1;
            continue;
        }
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svl inspect [--vcd <PATH> | --fst <PATH> | <FILES...>] [--scope <PAT>] [--time <TICKS>] [--max-signals <N>] [--max-tokens <N>] [--json]"
                );
                return Ok(ParsedCli::ExitOk);
            }
            "--scope" | "--glob" => {
                idx += 1;
                scope_or_glob.clone_from(
                    args.get(idx)
                        .ok_or_else(|| "--scope/--glob requires a pattern".to_string())?,
                );
            }
            "--time" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--time requires a timestamp".to_string())?;
                time = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --time '{v}'"))?,
                );
            }
            "--max-signals" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-signals requires an integer".to_string())?;
                max_signals = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-signals '{v}'"))?;
            }
            "--max-tokens" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-tokens requires an integer".to_string())?;
                max_tokens = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-tokens '{v}'"))?;
            }
            "--json" => json_out = true,
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' for `svl inspect`"));
            }
            path => src.opts.frontend.files.push(PathBuf::from(path)),
        }
        idx += 1;
    }
    let (source, _) = src.finish()?;
    Ok(ParsedCli::Inspect(Box::new(InspectCmd {
        source,
        scope_or_glob,
        time,
        max_signals,
        max_tokens,
        json_out,
    })))
}

fn exec_inspect(cmd: InspectCmd) -> SimResult<EvidencePacket> {
    let db = load_wave_source(cmd.source)?;
    let time = cmd.time.unwrap_or_else(|| db.end_time());
    Ok(db.inspect_state_with_budget(&cmd.scope_or_glob, time, cmd.max_signals, cmd.max_tokens))
}

fn parse_cone(args: &[String]) -> Result<ParsedCli, String> {
    let mut src = SvSourceAccum::default();
    let mut signal: Option<String> = None;
    let mut time = None;
    let mut max_depth = 8usize;
    let mut max_tokens = WaveDb::DEFAULT_MAX_TOKENS;
    let mut what_if = Vec::new();
    let mut what_if_ticks = 10u64;
    let mut json_out = false;

    let mut idx = 0usize;
    while idx < args.len() {
        if src.try_consume(args, &mut idx)? {
            idx += 1;
            continue;
        }
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svl cone [--vcd <PATH> | --fst <PATH> | <FILES...>] --signal <PATH> [--time <TICKS>] [--max-depth <N>] [--max-tokens <N>] [--what-if <SIG=LIT>] [--what-if-ticks <N>] [--json]"
                );
                return Ok(ParsedCli::ExitOk);
            }
            "--signal" | "--path" => {
                idx += 1;
                signal = Some(
                    args.get(idx)
                        .ok_or_else(|| "--signal requires a hierarchical path".to_string())?
                        .clone(),
                );
            }
            "--time" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--time requires a timestamp".to_string())?;
                time = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --time '{v}'"))?,
                );
            }
            "--max-depth" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-depth requires an integer".to_string())?;
                max_depth = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-depth '{v}'"))?;
            }
            "--max-tokens" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-tokens requires an integer".to_string())?;
                max_tokens = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-tokens '{v}'"))?;
            }
            "--what-if" => {
                idx += 1;
                let kv = args
                    .get(idx)
                    .ok_or_else(|| "--what-if requires SIG=LIT".to_string())?;
                let (sig, lit) = kv
                    .split_once('=')
                    .ok_or_else(|| format!("expected SIG=LIT for --what-if, got '{kv}'"))?;
                what_if.push((sig.to_string(), lit.to_string()));
            }
            "--what-if-ticks" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--what-if-ticks requires an integer".to_string())?;
                what_if_ticks = v
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --what-if-ticks '{v}'"))?;
            }
            "--json" => json_out = true,
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' for `svl cone`"));
            }
            path => src.opts.frontend.files.push(PathBuf::from(path)),
        }
        idx += 1;
    }
    let signal = signal.ok_or_else(|| "`svl cone` requires `--signal <PATH>`".to_string())?;
    let (source, max_time_explicit) = src.finish()?;
    if !what_if.is_empty() && !matches!(source, WaveOrSvSource::Sv(_)) {
        return Err("`--what-if` requires live SystemVerilog input files".to_string());
    }
    Ok(ParsedCli::Cone(Box::new(ConeCmd {
        source,
        signal,
        time,
        max_time_explicit,
        max_depth,
        max_tokens,
        what_if,
        what_if_ticks,
        json_out,
    })))
}

fn exec_cone(cmd: ConeCmd) -> SimResult<EvidencePacket> {
    if cmd.what_if.is_empty() {
        let db = load_wave_source(cmd.source)?;
        let time = cmd.time.unwrap_or_else(|| db.end_time());
        return Ok(db.active_driver_cone_with_budget(
            &cmd.signal,
            time,
            cmd.max_depth,
            None,
            cmd.max_tokens,
        ));
    }

    let WaveOrSvSource::Sv(opts) = cmd.source else {
        return Err(SimError::InvalidOption(
            "`--what-if` requires live SystemVerilog input files".to_string(),
        ));
    };
    let mut sim = Simulator::from_options(&opts)?;
    let run_horizon = if cmd.max_time_explicit {
        opts.max_time
    } else {
        cmd.time.unwrap_or(opts.max_time)
    };
    let _ = sim.run(run_horizon)?;

    let mut forces = Vec::with_capacity(cmd.what_if.len());
    for (path, lit) in &cmd.what_if {
        let sig = sim.resolve_signal(path)?;
        let val = Logic4::parse_sv_literal(lit).ok_or_else(|| {
            SimError::InvalidOption(format!("invalid SystemVerilog literal '{lit}'"))
        })?;
        forces.push((sig, val));
    }
    let report = sim.what_if(&forces, cmd.what_if_ticks)?;
    let summary = what_if_to_summary(&report);
    let db = sim.wavedb();
    let time = cmd.time.unwrap_or_else(|| db.end_time());
    Ok(db.active_driver_cone_with_budget(
        &cmd.signal,
        time,
        cmd.max_depth,
        Some(&summary),
        cmd.max_tokens,
    ))
}

fn parse_x_origin(args: &[String]) -> Result<ParsedCli, String> {
    let mut src = SvSourceAccum::default();
    let mut signal: Option<String> = None;
    let mut time = None;
    let mut max_tokens = WaveDb::DEFAULT_MAX_TOKENS;
    let mut json_out = false;

    let mut idx = 0usize;
    while idx < args.len() {
        if src.try_consume(args, &mut idx)? {
            idx += 1;
            continue;
        }
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svl x-origin [--vcd <PATH> | --fst <PATH> | <FILES...>] --signal <PATH> [--time <TICKS>] [--max-tokens <N>] [--json]"
                );
                return Ok(ParsedCli::ExitOk);
            }
            "--signal" | "--path" => {
                idx += 1;
                signal = Some(
                    args.get(idx)
                        .ok_or_else(|| "--signal requires a hierarchical path".to_string())?
                        .clone(),
                );
            }
            "--time" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--time requires a timestamp".to_string())?;
                time = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --time '{v}'"))?,
                );
            }
            "--max-tokens" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-tokens requires an integer".to_string())?;
                max_tokens = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-tokens '{v}'"))?;
            }
            "--json" => json_out = true,
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' for `svl x-origin`"));
            }
            path => src.opts.frontend.files.push(PathBuf::from(path)),
        }
        idx += 1;
    }
    let signal = signal.ok_or_else(|| "`svl x-origin` requires `--signal <PATH>`".to_string())?;
    let (source, _) = src.finish()?;
    Ok(ParsedCli::XOrigin(Box::new(XOriginCmd {
        source,
        signal,
        time,
        max_tokens,
        json_out,
    })))
}

fn exec_x_origin(cmd: XOriginCmd) -> SimResult<EvidencePacket> {
    let db = load_wave_source(cmd.source)?;
    let time = cmd.time.unwrap_or_else(|| db.end_time());
    Ok(db.find_x_origin_with_budget(&cmd.signal, time, cmd.max_tokens))
}

fn parse_wave_window(args: &[String]) -> Result<ParsedCli, String> {
    let mut src = SvSourceAccum::default();
    let mut signals = Vec::new();
    let mut t_start = 0u64;
    let mut t_end = None;
    let mut options = WindowQueryOptions::default();
    let mut json_out = false;

    let mut idx = 0usize;
    while idx < args.len() {
        if src.try_consume(args, &mut idx)? {
            idx += 1;
            continue;
        }
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svl wave-window [--vcd <PATH> | --fst <PATH> | <FILES...>] [--signal <PAT>] [--signals <CSV>] [--t-start <N>] [--t-end <N>] [--clock <SIG>] [--cycle-period <N>] [--stall-min-cycles <N>] [--stall-cond <LABEL:SIG=LIT[,...]:MIN>] [--fsm <SIG>] [--no-auto-fsm] [--burst <NAME:VALID[,READY][,DATA...]>] [--max-signals <N>] [--max-tokens <N>] [--json]"
                );
                return Ok(ParsedCli::ExitOk);
            }
            "--signal" => {
                idx += 1;
                let s = args
                    .get(idx)
                    .ok_or_else(|| "--signal requires a signal pattern".to_string())?;
                signals.push(s.clone());
            }
            "--signals" => {
                idx += 1;
                let csv = args
                    .get(idx)
                    .ok_or_else(|| "--signals requires a comma-separated list".to_string())?;
                for s in csv.split(',').map(str::trim).filter(|s| !s.is_empty()) {
                    signals.push(s.to_string());
                }
            }
            "--t-start" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--t-start requires a timestamp".to_string())?;
                t_start = v
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --t-start '{v}'"))?;
            }
            "--t-end" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--t-end requires a timestamp".to_string())?;
                t_end = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --t-end '{v}'"))?,
                );
            }
            "--clock" => {
                idx += 1;
                options.clock_signal = Some(
                    args.get(idx)
                        .ok_or_else(|| "--clock requires a signal path".to_string())?
                        .clone(),
                );
            }
            "--cycle-period" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--cycle-period requires an integer".to_string())?;
                options.cycle_period = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --cycle-period '{v}'"))?,
                );
            }
            "--stall-min-cycles" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--stall-min-cycles requires an integer".to_string())?;
                options.stall_min_cycles = v
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --stall-min-cycles '{v}'"))?;
            }
            "--stall-cond" => {
                idx += 1;
                let raw = args
                    .get(idx)
                    .ok_or_else(|| "--stall-cond requires LABEL:SIG=LIT[,...]:MIN".to_string())?;
                options.stall_conditions.push(parse_stall_cond_flag(raw)?);
            }
            "--fsm" => {
                idx += 1;
                let sig = args
                    .get(idx)
                    .ok_or_else(|| "--fsm requires a signal path".to_string())?;
                options.fsm_signals.push(FsmSpec {
                    signal: sig.clone(),
                    state_names: BTreeMap::new(),
                });
            }
            "--no-auto-fsm" => options.auto_detect_fsm = false,
            "--burst" => {
                idx += 1;
                let raw = args
                    .get(idx)
                    .ok_or_else(|| "--burst requires NAME:VALID[,READY][,DATA...]".to_string())?;
                options.protocol_bursts.push(parse_burst_flag(raw)?);
            }
            "--max-signals" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-signals requires an integer".to_string())?;
                options.max_signals = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-signals '{v}'"))?;
            }
            "--max-tokens" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-tokens requires an integer".to_string())?;
                options.max_tokens = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-tokens '{v}'"))?;
            }
            "--json" => json_out = true,
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' for `svl wave-window`"));
            }
            path => src.opts.frontend.files.push(PathBuf::from(path)),
        }
        idx += 1;
    }
    let (source, _) = src.finish()?;
    Ok(ParsedCli::WaveWindow(Box::new(WaveWindowCmd {
        source,
        signals,
        t_start,
        t_end,
        options,
        json_out,
    })))
}

fn parse_stall_cond_flag(raw: &str) -> Result<StallCondSpec, String> {
    let mut parts = raw.splitn(3, ':');
    let label = parts
        .next()
        .filter(|s| !s.is_empty())
        .ok_or_else(|| format!("invalid --stall-cond '{raw}': expected LABEL:SIG=LIT:MIN"))?;
    let terms_raw = parts
        .next()
        .filter(|s| !s.is_empty())
        .ok_or_else(|| format!("invalid --stall-cond '{raw}': missing SIG=LIT terms"))?;
    let min_str = parts
        .next()
        .ok_or_else(|| format!("invalid --stall-cond '{raw}': missing MIN_CYCLES"))?;
    let min_cycles = min_str
        .parse::<u64>()
        .map_err(|_| format!("invalid min_cycles '{min_str}' in --stall-cond"))?;
    let mut terms = Vec::new();
    for term in terms_raw.split(',').filter(|t| !t.is_empty()) {
        let (sig, lit) = term
            .split_once('=')
            .ok_or_else(|| format!("invalid term '{term}' in --stall-cond (expected SIG=LIT)"))?;
        terms.push((sig.trim().to_string(), lit.trim().to_string()));
    }
    if terms.is_empty() {
        return Err(format!("--stall-cond '{raw}' has no SIG=LIT terms"));
    }
    Ok(StallCondSpec {
        label: label.to_string(),
        terms,
        min_cycles,
    })
}

fn parse_burst_flag(raw: &str) -> Result<BurstSpec, String> {
    let (name, rest) = raw
        .split_once(':')
        .ok_or_else(|| format!("invalid --burst '{raw}': expected NAME:VALID[,READY][,DATA...]"))?;
    let fields: Vec<&str> = rest
        .split(',')
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .collect();
    let Some(&valid) = fields.first() else {
        return Err(format!("invalid --burst '{raw}': missing VALID signal"));
    };
    let ready_signal = fields.get(1).map(|&s| s.to_string());
    let data_signals = fields.iter().skip(2).map(|&s| s.to_string()).collect();
    Ok(BurstSpec {
        name: name.to_string(),
        valid_signal: valid.to_string(),
        ready_signal,
        data_signals,
    })
}

fn exec_wave_window(cmd: WaveWindowCmd) -> SimResult<EvidencePacket> {
    let db = load_wave_source(cmd.source)?;
    let t_end = cmd.t_end.unwrap_or_else(|| db.end_time());
    Ok(db.query_wave_window(&cmd.signals, cmd.t_start, t_end, &cmd.options))
}

fn parse_diff_traces(args: &[String]) -> Result<ParsedCli, String> {
    let mut ref_vcd: Option<PathBuf> = None;
    let mut ref_fst: Option<PathBuf> = None;
    let mut ref_opts = SimOptions::default();
    let mut dut_vcd: Option<PathBuf> = None;
    let mut dut_fst: Option<PathBuf> = None;
    let mut dut_opts = SimOptions::default();
    let mut mapping = TraceMapping::default();
    let mut json_out = false;

    let mut idx = 0usize;
    while idx < args.len() {
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svl diff-traces (--ref-vcd <P> | --ref-fst <P> | --ref-sv <P>) (--dut-vcd <P> | --dut-fst <P> | --dut-sv <P>) [--port <REF=DUT[:2state][:ignore_x]>] [--no-auto-match] [--t-start <N>] [--t-end <N>] [--clock <SIG>] [--cone-depth <N>] [--max-tokens <N>] [--json]"
                );
                return Ok(ParsedCli::ExitOk);
            }
            "--ref-vcd" => {
                idx += 1;
                ref_vcd = Some(PathBuf::from(
                    args.get(idx)
                        .ok_or_else(|| "--ref-vcd requires a path".to_string())?,
                ));
            }
            "--ref-fst" => {
                idx += 1;
                ref_fst = Some(PathBuf::from(
                    args.get(idx)
                        .ok_or_else(|| "--ref-fst requires a path".to_string())?,
                ));
            }
            "--ref-sv" => {
                idx += 1;
                ref_opts.frontend.files.push(PathBuf::from(
                    args.get(idx)
                        .ok_or_else(|| "--ref-sv requires a path".to_string())?,
                ));
            }
            "--ref-top" => {
                idx += 1;
                ref_opts.frontend.tops.push(
                    args.get(idx)
                        .ok_or_else(|| "--ref-top requires a module".to_string())?
                        .clone(),
                );
            }
            "--dut-vcd" => {
                idx += 1;
                dut_vcd = Some(PathBuf::from(
                    args.get(idx)
                        .ok_or_else(|| "--dut-vcd requires a path".to_string())?,
                ));
            }
            "--dut-fst" => {
                idx += 1;
                dut_fst = Some(PathBuf::from(
                    args.get(idx)
                        .ok_or_else(|| "--dut-fst requires a path".to_string())?,
                ));
            }
            "--dut-sv" => {
                idx += 1;
                dut_opts.frontend.files.push(PathBuf::from(
                    args.get(idx)
                        .ok_or_else(|| "--dut-sv requires a path".to_string())?,
                ));
            }
            "--dut-top" => {
                idx += 1;
                dut_opts.frontend.tops.push(
                    args.get(idx)
                        .ok_or_else(|| "--dut-top requires a module".to_string())?
                        .clone(),
                );
            }
            "--max-time" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-time requires a number".to_string())?;
                let mt = v
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --max-time '{v}'"))?;
                ref_opts.max_time = mt;
                dut_opts.max_time = mt;
            }
            "--port" => {
                idx += 1;
                let raw = args
                    .get(idx)
                    .ok_or_else(|| "--port requires REF=DUT[:2state][:ignore_x]".to_string())?;
                mapping.ports.push(parse_port_mapping_flag(raw)?);
            }
            "--no-auto-match" => mapping.auto_match_by_name = false,
            "--t-start" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--t-start requires a timestamp".to_string())?;
                mapping.t_start = v
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --t-start '{v}'"))?;
            }
            "--t-end" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--t-end requires a timestamp".to_string())?;
                mapping.t_end = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --t-end '{v}'"))?,
                );
            }
            "--clock" => {
                idx += 1;
                mapping.clock_signal = Some(
                    args.get(idx)
                        .ok_or_else(|| "--clock requires a signal path".to_string())?
                        .clone(),
                );
            }
            "--cone-depth" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--cone-depth requires an integer".to_string())?;
                mapping.cone_depth = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --cone-depth '{v}'"))?;
            }
            "--max-tokens" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-tokens requires an integer".to_string())?;
                mapping.max_tokens = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-tokens '{v}'"))?;
            }
            "--json" => json_out = true,
            other => {
                return Err(format!("unknown argument '{other}' for `svl diff-traces`"));
            }
        }
        idx += 1;
    }

    let ref_source = pick_wave_or_sv(ref_vcd, ref_fst, ref_opts, "reference (--ref-*)")?;
    let dut_source = pick_wave_or_sv(dut_vcd, dut_fst, dut_opts, "DUT (--dut-*)")?;
    Ok(ParsedCli::DiffTraces(Box::new(DiffTracesCmd {
        ref_source,
        dut_source,
        mapping,
        json_out,
    })))
}

fn pick_wave_or_sv(
    vcd: Option<PathBuf>,
    fst: Option<PathBuf>,
    mut opts: SimOptions,
    role: &str,
) -> Result<WaveOrSvSource, String> {
    let has_sv = !opts.frontend.files.is_empty();
    let count = usize::from(vcd.is_some()) + usize::from(fst.is_some()) + usize::from(has_sv);
    if count != 1 {
        return Err(format!("provide exactly one {role} trace input"));
    }
    if let Some(p) = vcd {
        return Ok(WaveOrSvSource::Vcd(p));
    }
    if let Some(p) = fst {
        return Ok(WaveOrSvSource::Fst(p));
    }
    opts.record_trace_index = true;
    opts.record_attribution = true;
    Ok(WaveOrSvSource::Sv(Box::new(opts)))
}

fn parse_port_mapping_flag(raw: &str) -> Result<PortMapping, String> {
    let mut parts = raw.split(':');
    let pair = parts
        .next()
        .ok_or_else(|| format!("invalid --port '{raw}': expected REF=DUT"))?;
    let (ref_sig, dut_sig) = pair
        .split_once('=')
        .ok_or_else(|| format!("invalid --port '{raw}': expected REF=DUT"))?;
    let ref_trimmed = ref_sig.trim();
    let dut_trimmed = dut_sig.trim();
    if ref_trimmed.is_empty() || dut_trimmed.is_empty() {
        return Err(format!(
            "invalid --port '{raw}': both REF and DUT signal names must be non-empty"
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
                    "unknown --port modifier '{other}' (expected 2state or ignore_x)"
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

fn exec_diff_traces(cmd: DiffTracesCmd) -> SimResult<EvidencePacket> {
    let ref_db = load_wave_source(cmd.ref_source)?;
    let dut_db = load_wave_source(cmd.dut_source)?;
    Ok(diff_traces(&ref_db, &dut_db, &cmd.mapping))
}

fn find_svl_ai_bin() -> PathBuf {
    if let Some(val) = std::env::var_os("SVL_AI_BIN") {
        if !val.is_empty() {
            return PathBuf::from(val);
        }
    }
    let bin_name = if cfg!(windows) {
        "svl-ai.exe"
    } else {
        "svl-ai"
    };
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let sibling = dir.join(bin_name);
            if sibling.is_file() {
                return sibling;
            }
        }
    }
    PathBuf::from(bin_name)
}

fn exec_diagnose(sub_args: &[String], wants_json: bool) -> ExitCode {
    let bin = find_svl_ai_bin();
    match Command::new(&bin).arg("diagnose").args(sub_args).status() {
        Ok(status) => ExitCode::from(status.code().unwrap_or(1) as u8),
        Err(err) if err.kind() == ErrorKind::NotFound => {
            let sim_err = SimError::InvalidOption(
                "`svl diagnose` requires the `svl-ai` companion binary (checked `SVL_AI_BIN`, sibling binary, and `PATH`). Build it with `cargo build -p svl-ai` or place it on `PATH`.".to_string(),
            );
            if wants_json {
                println!("{}", format_error_json(&sim_err));
            } else {
                eprintln!("svl: {sim_err}");
            }
            ExitCode::from(exit_code::USAGE)
        }
        Err(err) => {
            let sim_err = SimError::Io(err);
            if wants_json {
                println!("{}", format_error_json(&sim_err));
            } else {
                eprintln!("svl: {sim_err}");
            }
            ExitCode::from(sim_err.cli_exit_code())
        }
    }
}

fn find_cosim_bin() -> PathBuf {
    if let Some(val) = std::env::var_os("SVL_COSIM_BIN") {
        if !val.is_empty() {
            return PathBuf::from(val);
        }
    }
    let bin_name = if cfg!(windows) {
        concat!("svl-", "sc.exe")
    } else {
        concat!("svl-", "sc")
    };
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let sibling = dir.join(bin_name);
            if sibling.is_file() {
                return sibling;
            }
        }
    }
    PathBuf::from(bin_name)
}

fn exec_cosim(sub_args: &[String], wants_json: bool) -> ExitCode {
    let bin = find_cosim_bin();
    match Command::new(&bin).args(sub_args).status() {
        Ok(status) => ExitCode::from(status.code().unwrap_or(1) as u8),
        Err(err) if err.kind() == ErrorKind::NotFound => {
            let sim_err = SimError::InvalidOption(
                "`svl cosim` requires the SystemC co-simulation companion binary (checked `SVL_COSIM_BIN`, sibling binary, and `PATH`).".to_string(),
            );
            if wants_json {
                println!("{}", format_error_json(&sim_err));
            } else {
                eprintln!("svl: {sim_err}");
            }
            ExitCode::from(exit_code::USAGE)
        }
        Err(err) => {
            let sim_err = SimError::Io(err);
            if wants_json {
                println!("{}", format_error_json(&sim_err));
            } else {
                eprintln!("svl: {sim_err}");
            }
            ExitCode::from(sim_err.cli_exit_code())
        }
    }
}

fn find_gui_bin() -> Option<PathBuf> {
    if let Some(val) = std::env::var_os("SVL_GUI_BIN") {
        if !val.is_empty() {
            return Some(PathBuf::from(val));
        }
    }
    let bin_name = if cfg!(windows) {
        "svl-studio.exe"
    } else {
        "svl-studio"
    };
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let sibling = dir.join(bin_name);
            if sibling.is_file() {
                return Some(sibling);
            }
        }
    }
    let app_bin = PathBuf::from("/Applications/SVL.app/Contents/MacOS/svl-studio");
    if app_bin.is_file() {
        return Some(app_bin);
    }
    None
}

fn exec_gui(sub_args: &[String], wants_json: bool) -> ExitCode {
    // Explicit override always takes precedence (useful for dev builds and tests).
    if let Some(val) = std::env::var_os("SVL_GUI_BIN") {
        if !val.is_empty() {
            let bin = PathBuf::from(val);
            return run_gui_binary(&bin, sub_args, wants_json);
        }
    }

    #[cfg(target_os = "macos")]
    {
        let app_bundle = PathBuf::from("/Applications/SVL.app");
        if app_bundle.is_dir() {
            let mut cmd = Command::new("open");
            cmd.arg("-a").arg(&app_bundle);
            if !sub_args.is_empty() {
                cmd.arg("--args").args(sub_args);
            }
            return match cmd.status() {
                Ok(status) => ExitCode::from(status.code().unwrap_or(1) as u8),
                Err(err) => {
                    let sim_err = SimError::Io(err);
                    if wants_json {
                        println!("{}", format_error_json(&sim_err));
                    } else {
                        eprintln!("svl: {sim_err}");
                    }
                    ExitCode::from(sim_err.cli_exit_code())
                }
            };
        }
    }

    let bin = find_gui_bin().unwrap_or_else(|| PathBuf::from("svl-studio"));
    run_gui_binary(&bin, sub_args, wants_json)
}

fn run_gui_binary(bin: &PathBuf, sub_args: &[String], wants_json: bool) -> ExitCode {
    match Command::new(bin).args(sub_args).spawn() {
        Ok(_) => ExitCode::from(exit_code::OK),
        Err(err) if err.kind() == ErrorKind::NotFound => {
            let sim_err = SimError::InvalidOption(
                "`svl -gui` requires the `SVL.app` desktop bundle or `svl-studio` binary (checked `SVL_GUI_BIN`, `/Applications/SVL.app`, sibling binary, and `PATH`). Install it with `./scripts/install_macos_app.sh`.".to_string(),
            );
            if wants_json {
                println!("{}", format_error_json(&sim_err));
            } else {
                eprintln!("svl: {sim_err}");
            }
            ExitCode::from(exit_code::USAGE)
        }
        Err(err) => {
            let sim_err = SimError::Io(err);
            if wants_json {
                println!("{}", format_error_json(&sim_err));
            } else {
                eprintln!("svl: {sim_err}");
            }
            ExitCode::from(sim_err.cli_exit_code())
        }
    }
}
