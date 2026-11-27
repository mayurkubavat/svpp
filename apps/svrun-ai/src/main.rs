//! `svrun-ai` command-line local Ollama companion (`diagnose`, `query`, `triage`, `ui-focus`).

#![forbid(unsafe_code)]

use std::path::PathBuf;
use std::process::ExitCode;

use svrun::{exit_code, BackendKind, ExecutionConfig, SimOptions};
use svrun_ai::{
    cluster_triage_cases, diagnose_with_ui, load_wavedb, nl_query_wavedb_with_ui,
    populate_ui_from_nl, triage_divergence_with_ui, AiCompanion, AiConfig, AiError, AiResult,
    DiagnoseRequest, DiagnoseSource, NlQueryRequest, SourceSpec, TriageCaseInput, TriageRequest,
    UiFocusRequest, MAX_EVIDENCE_TOKENS,
};
use svrun_wavedb::{PortMapping, TraceMapping};

fn print_top_help() {
    println!(
        "svrun-ai {} — Local Ollama companion (Gemma 3 + Qwen) for svrun\n\
         \n\
         USAGE:\n\
           svrun-ai <SUBCOMMAND> [OPTIONS]\n\
         \n\
         SUBCOMMANDS:\n\
           diagnose   Cited root-cause diagnosis over `svrun.evidence/1` (also `svrun diagnose`)\n\
           query      Natural-language querying over WaveDb seams (`svrun.ai_query/1`)\n\
           triage     SystemC-vs-RTL trace divergence triage & clustering (`svrun.ai_triage/1`)\n\
           ui-focus   Auto-populate causal waveforms, zoom & cursors (`svrun.ui_state/1`)\n\
         \n\
         GLOBAL OPTIONS:\n\
           --ollama-url <URL>       Ollama base URL (default: SVRUN_AI_OLLAMA_URL > OLLAMA_HOST > http://localhost:11434)\n\
           --fast-model <TAG>       Override fast model (default chain: gemma3:12b -> gemma3:4b -> installed)\n\
           --coder-model <TAG>      Override coder model (default chain: qwen2.5-coder:7b -> qwen* -> gemma3*)\n\
           --model <TAG>            Override both fast and coder models\n\
           --allow-model-fallback   Allow fallback if explicit --fast-model/--coder-model/--model is missing\n\
           --timeout-ms <N>         HTTP socket read timeout in milliseconds (default: 120000)\n\
           --max-tokens <N>         Evidence Packet token ceiling (128..=2000, default: 1800)\n\
           --ui-out <PATH>          Write resulting `svrun.ui_state/1` JSON snapshot to PATH\n\
           --json                   Emit structured JSON output\n\
           -V, --version            Print version and exit\n\
           -h, --help               Print help and exit\n\
         \n\
         EXIT CODES:\n\
           0  Success   1  Runtime/Ollama/I/O error   2  CLI usage error   3  SV compile error   4  Unsupported SV",
        env!("CARGO_PKG_VERSION")
    );
}

#[derive(Default)]
struct GlobalOpts {
    ollama_url: Option<String>,
    fast_model: Option<String>,
    coder_model: Option<String>,
    shared_model: Option<String>,
    allow_fallback: bool,
    timeout_ms: Option<u64>,
    max_tokens: Option<usize>,
    ui_out: Option<PathBuf>,
    json_out: bool,
}

impl GlobalOpts {
    fn try_consume(&mut self, args: &[String], idx: &mut usize) -> Result<bool, String> {
        match args[*idx].as_str() {
            "--ollama-url" => {
                *idx += 1;
                self.ollama_url = Some(
                    args.get(*idx)
                        .ok_or_else(|| "--ollama-url requires a URL".to_string())?
                        .clone(),
                );
            }
            "--fast-model" => {
                *idx += 1;
                self.fast_model = Some(
                    args.get(*idx)
                        .ok_or_else(|| "--fast-model requires a model tag".to_string())?
                        .clone(),
                );
            }
            "--coder-model" => {
                *idx += 1;
                self.coder_model = Some(
                    args.get(*idx)
                        .ok_or_else(|| "--coder-model requires a model tag".to_string())?
                        .clone(),
                );
            }
            "--model" => {
                *idx += 1;
                self.shared_model = Some(
                    args.get(*idx)
                        .ok_or_else(|| "--model requires a model tag".to_string())?
                        .clone(),
                );
            }
            "--allow-model-fallback" => {
                self.allow_fallback = true;
            }
            "--timeout-ms" => {
                *idx += 1;
                let v = args
                    .get(*idx)
                    .ok_or_else(|| "--timeout-ms requires an integer".to_string())?;
                let parsed = v
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --timeout-ms '{v}'"))?;
                if parsed == 0 {
                    return Err("--timeout-ms must be greater than zero".to_string());
                }
                self.timeout_ms = Some(parsed);
            }
            "--max-tokens" => {
                *idx += 1;
                let v = args
                    .get(*idx)
                    .ok_or_else(|| "--max-tokens requires an integer".to_string())?;
                let parsed = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-tokens '{v}'"))?;
                if !(128..=MAX_EVIDENCE_TOKENS).contains(&parsed) {
                    return Err(format!(
                        "--max-tokens must be between 128 and {MAX_EVIDENCE_TOKENS}, got {parsed}"
                    ));
                }
                self.max_tokens = Some(parsed);
            }
            "--ui-out" => {
                *idx += 1;
                let p = args
                    .get(*idx)
                    .ok_or_else(|| "--ui-out requires a file path".to_string())?;
                self.ui_out = Some(PathBuf::from(p));
            }
            "--json" => {
                self.json_out = true;
            }
            _ => return Ok(false),
        }
        Ok(true)
    }

    fn into_ai_config(self) -> AiConfig {
        let mut cfg = AiConfig::from_env();
        if let Some(url) = self.ollama_url {
            cfg.ollama_url = url;
        }
        if let Some(shared) = self.shared_model {
            cfg.fast_model = Some(shared.clone());
            cfg.coder_model = Some(shared);
        }
        if let Some(fast) = self.fast_model {
            cfg.fast_model = Some(fast);
        }
        if let Some(coder) = self.coder_model {
            cfg.coder_model = Some(coder);
        }
        if self.allow_fallback {
            cfg.allow_fallback = true;
        }
        if let Some(ms) = self.timeout_ms {
            cfg.timeouts.read = std::time::Duration::from_millis(ms);
        }
        if let Some(mt) = self.max_tokens {
            cfg.max_tokens = mt;
        }
        cfg
    }
}

#[derive(Default)]
struct SourceAccum {
    vcd: Option<PathBuf>,
    fst: Option<PathBuf>,
    opts: SimOptions,
    backend_str: Option<String>,
    threads: Option<usize>,
    max_time_explicit: bool,
}

impl SourceAccum {
    fn try_consume(&mut self, args: &[String], idx: &mut usize) -> Result<bool, String> {
        match args[*idx].as_str() {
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
            "--single-unit" => {
                self.opts.frontend.single_unit = true;
            }
            "-s" | "--top" | "-top" => {
                *idx += 1;
                let top = args
                    .get(*idx)
                    .ok_or_else(|| format!("{} requires a module name", args[*idx - 1]))?;
                self.opts.frontend.tops.push(top.clone());
            }
            "-f" | "-F" => {
                let flag = args[*idx].clone();
                *idx += 1;
                let fl = args
                    .get(*idx)
                    .ok_or_else(|| format!("{flag} requires a filelist path"))?;
                self.opts.frontend.args.push(flag);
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

    fn has_sv(&self) -> bool {
        !self.opts.frontend.files.is_empty() || !self.opts.frontend.args.is_empty()
    }

    fn finish(mut self, role_label: &str) -> Result<(SourceSpec, bool), String> {
        let has_sv = self.has_sv();
        let count =
            usize::from(self.vcd.is_some()) + usize::from(self.fst.is_some()) + usize::from(has_sv);
        if count != 1 {
            return Err(format!(
                "provide exactly one {role_label} input source: `--vcd <PATH>`, `--fst <PATH>`, or SystemVerilog `<FILES...>`"
            ));
        }
        if let Some(p) = self.vcd {
            return Ok((SourceSpec::Vcd(p), self.max_time_explicit));
        }
        if let Some(p) = self.fst {
            return Ok((SourceSpec::Fst(p), self.max_time_explicit));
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
        Ok((SourceSpec::Sv(Box::new(self.opts)), self.max_time_explicit))
    }
}

fn split_define(raw: &str) -> (String, Option<String>) {
    match raw.split_once('=') {
        Some((k, v)) => (k.to_string(), Some(v.to_string())),
        None => (raw.to_string(), None),
    }
}

enum ParsedSubcommand {
    ExitOk,
    Diagnose {
        globals: GlobalOpts,
        source: SourceSpec,
        signal: Option<String>,
        time: Option<u64>,
        max_depth: usize,
        what_if: Vec<(String, String)>,
        what_if_ticks: u64,
        max_time_explicit: bool,
    },
    Query {
        globals: GlobalOpts,
        source: SourceSpec,
        question: String,
        max_signals: usize,
        sync_ui: bool,
    },
    UiFocus {
        globals: GlobalOpts,
        source: SourceSpec,
        req: UiFocusRequest,
    },
    Triage {
        globals: GlobalOpts,
        ref_source: SourceSpec,
        dut_source: SourceSpec,
        mapping: TraceMapping,
        cluster_brief: bool,
    },
}

fn parse_cli(args: &[String]) -> Result<ParsedSubcommand, String> {
    let Some(first) = args.first().map(String::as_str) else {
        print_top_help();
        return Ok(ParsedSubcommand::ExitOk);
    };
    match first {
        "-h" | "--help" => {
            print_top_help();
            Ok(ParsedSubcommand::ExitOk)
        }
        "-V" | "--version" => {
            println!("svrun-ai {}", env!("CARGO_PKG_VERSION"));
            Ok(ParsedSubcommand::ExitOk)
        }
        "diagnose" => parse_diagnose(&args[1..]),
        "query" => parse_query(&args[1..]),
        "ui-focus" => parse_ui_focus(&args[1..]),
        "triage" => parse_triage(&args[1..]),
        other => Err(format!(
            "unknown subcommand '{other}' (expected `diagnose`, `query`, `triage`, or `ui-focus`)"
        )),
    }
}

fn parse_diagnose(args: &[String]) -> Result<ParsedSubcommand, String> {
    let mut globals = GlobalOpts::default();
    let mut src = SourceAccum::default();
    let mut signal = None;
    let mut time = None;
    let mut max_depth = 8usize;
    let mut what_if = Vec::new();
    let mut what_if_ticks = 10u64;

    let mut idx = 0usize;
    while idx < args.len() {
        if globals.try_consume(args, &mut idx)? || src.try_consume(args, &mut idx)? {
            idx += 1;
            continue;
        }
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svrun-ai diagnose [--vcd <PATH> | --fst <PATH> | <FILES...>] [--signal <PATH>] [--time <TICKS>] [--max-depth <N>] [--what-if <SIG=LIT>] [--what-if-ticks <N>] [--ui-out <PATH>] [--json]"
                );
                return Ok(ParsedSubcommand::ExitOk);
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
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' for `svrun-ai diagnose`"));
            }
            path => src.opts.frontend.files.push(PathBuf::from(path)),
        }
        idx += 1;
    }

    let (source, max_time_explicit) = src.finish("trace/SV")?;
    if !what_if.is_empty() && !matches!(source, SourceSpec::Sv(_)) {
        return Err("`--what-if` requires live SystemVerilog input files".to_string());
    }

    Ok(ParsedSubcommand::Diagnose {
        globals,
        source,
        signal,
        time,
        max_depth,
        what_if,
        what_if_ticks,
        max_time_explicit,
    })
}

fn parse_query(args: &[String]) -> Result<ParsedSubcommand, String> {
    let mut globals = GlobalOpts::default();
    let mut src = SourceAccum::default();
    let mut ask: Option<String> = None;
    let mut positional: Vec<String> = Vec::new();
    let mut max_signals = 32usize;
    let mut sync_ui = true;

    let mut idx = 0usize;
    while idx < args.len() {
        if globals.try_consume(args, &mut idx)? || src.try_consume(args, &mut idx)? {
            idx += 1;
            continue;
        }
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svrun-ai query [--vcd <PATH> | --fst <PATH> | <FILES...>] --ask <QUESTION> [--max-signals <N>] [--no-ui] [--ui-out <PATH>] [--json]"
                );
                return Ok(ParsedSubcommand::ExitOk);
            }
            "--ask" => {
                idx += 1;
                ask = Some(
                    args.get(idx)
                        .ok_or_else(|| "--ask requires a natural-language question".to_string())?
                        .clone(),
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
            "--no-ui" => sync_ui = false,
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' for `svrun-ai query`"));
            }
            val => positional.push(val.to_string()),
        }
        idx += 1;
    }

    let question = if let Some(q) = ask {
        for p in positional {
            src.opts.frontend.files.push(PathBuf::from(p));
        }
        q
    } else if src.vcd.is_some() || src.fst.is_some() {
        if positional.is_empty() {
            return Err(
                "`svrun-ai query` requires `--ask <QUESTION>` or a question argument".to_string(),
            );
        }
        positional.join(" ")
    } else {
        for p in positional {
            src.opts.frontend.files.push(PathBuf::from(p));
        }
        return Err(
            "`svrun-ai query` requires `--ask <QUESTION>` when passing SystemVerilog files"
                .to_string(),
        );
    };

    let (source, _) = src.finish("trace/SV")?;
    Ok(ParsedSubcommand::Query {
        globals,
        source,
        question,
        max_signals,
        sync_ui,
    })
}

fn parse_ui_focus(args: &[String]) -> Result<ParsedSubcommand, String> {
    let mut globals = GlobalOpts::default();
    let mut src = SourceAccum::default();
    let mut req = UiFocusRequest::default();
    let mut positional: Vec<String> = Vec::new();

    let mut idx = 0usize;
    while idx < args.len() {
        if globals.try_consume(args, &mut idx)? || src.try_consume(args, &mut idx)? {
            idx += 1;
            continue;
        }
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svrun-ai ui-focus [--vcd <PATH> | --fst <PATH> | <FILES...>] [--ask <TEXT>] [--signal <PATH>] [--time <TICKS>] [--t-start <TICKS>] [--t-end <TICKS>] [--max-signals <N>] [--ui-out <PATH>] [--json]"
                );
                return Ok(ParsedSubcommand::ExitOk);
            }
            "--ask" => {
                idx += 1;
                req.question = Some(
                    args.get(idx)
                        .ok_or_else(|| "--ask requires focus text".to_string())?
                        .clone(),
                );
            }
            "--signal" | "--path" => {
                idx += 1;
                req.signal = Some(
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
                req.time = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --time '{v}'"))?,
                );
            }
            "--t-start" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--t-start requires a timestamp".to_string())?;
                req.t_start = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --t-start '{v}'"))?,
                );
            }
            "--t-end" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--t-end requires a timestamp".to_string())?;
                req.t_end = Some(
                    v.parse::<u64>()
                        .map_err(|_| format!("invalid --t-end '{v}'"))?,
                );
            }
            "--max-signals" => {
                idx += 1;
                let v = args
                    .get(idx)
                    .ok_or_else(|| "--max-signals requires an integer (1..=20)".to_string())?;
                req.max_signals = v
                    .parse::<usize>()
                    .map_err(|_| format!("invalid --max-signals '{v}'"))?
                    .clamp(1, 20);
            }
            flag if flag.starts_with('-') => {
                return Err(format!("unknown option '{flag}' for `svrun-ai ui-focus`"));
            }
            val => positional.push(val.to_string()),
        }
        idx += 1;
    }

    if req.question.is_none() && (src.vcd.is_some() || src.fst.is_some()) && !positional.is_empty()
    {
        req.question = Some(positional.join(" "));
    } else {
        for p in positional {
            src.opts.frontend.files.push(PathBuf::from(p));
        }
    }

    let (source, _) = src.finish("trace/SV")?;
    Ok(ParsedSubcommand::UiFocus {
        globals,
        source,
        req,
    })
}

fn parse_triage(args: &[String]) -> Result<ParsedSubcommand, String> {
    let mut globals = GlobalOpts::default();
    let mut ref_vcd: Option<PathBuf> = None;
    let mut ref_fst: Option<PathBuf> = None;
    let mut ref_opts = SimOptions::default();
    let mut dut_vcd: Option<PathBuf> = None;
    let mut dut_fst: Option<PathBuf> = None;
    let mut dut_opts = SimOptions::default();
    let mut mapping = TraceMapping::default();
    let mut cluster_brief = false;

    let mut idx = 0usize;
    while idx < args.len() {
        if globals.try_consume(args, &mut idx)? {
            idx += 1;
            continue;
        }
        match args[idx].as_str() {
            "-h" | "--help" => {
                println!(
                    "USAGE: svrun-ai triage (--ref-vcd <PATH> | --ref-fst <PATH> | --ref-sv <PATH>) (--dut-vcd <PATH> | --dut-fst <PATH> | --dut-sv <PATH>) [--max-time <N>] [--port <REF=DUT[:2state][:ignore_x]>] [--no-auto-match] [--t-start <T>] [--t-end <T>] [--clock <SIG>] [--cone-depth <N>] [--cluster-brief] [--ui-out <PATH>] [--json]"
                );
                return Ok(ParsedSubcommand::ExitOk);
            }
            "--ref-vcd" => {
                idx += 1;
                ref_vcd =
                    Some(PathBuf::from(args.get(idx).ok_or_else(|| {
                        "--ref-vcd requires a file path".to_string()
                    })?));
            }
            "--ref-fst" => {
                idx += 1;
                ref_fst =
                    Some(PathBuf::from(args.get(idx).ok_or_else(|| {
                        "--ref-fst requires a file path".to_string()
                    })?));
            }
            "--ref-sv" => {
                idx += 1;
                ref_opts.frontend.files.push(PathBuf::from(
                    args.get(idx)
                        .ok_or_else(|| "--ref-sv requires a file path".to_string())?,
                ));
            }
            "--ref-top" => {
                idx += 1;
                ref_opts.frontend.tops.push(
                    args.get(idx)
                        .ok_or_else(|| "--ref-top requires a module name".to_string())?
                        .clone(),
                );
            }
            "--dut-vcd" => {
                idx += 1;
                dut_vcd =
                    Some(PathBuf::from(args.get(idx).ok_or_else(|| {
                        "--dut-vcd requires a file path".to_string()
                    })?));
            }
            "--dut-fst" => {
                idx += 1;
                dut_fst =
                    Some(PathBuf::from(args.get(idx).ok_or_else(|| {
                        "--dut-fst requires a file path".to_string()
                    })?));
            }
            "--dut-sv" => {
                idx += 1;
                dut_opts.frontend.files.push(PathBuf::from(
                    args.get(idx)
                        .ok_or_else(|| "--dut-sv requires a file path".to_string())?,
                ));
            }
            "--dut-top" => {
                idx += 1;
                dut_opts.frontend.tops.push(
                    args.get(idx)
                        .ok_or_else(|| "--dut-top requires a module name".to_string())?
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
                let spec = args
                    .get(idx)
                    .ok_or_else(|| "--port requires REF=DUT[:2state][:ignore_x]".to_string())?;
                mapping.ports.push(parse_port_mapping_flag(spec)?);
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
            "--cluster-brief" => cluster_brief = true,
            other => {
                return Err(format!("unknown argument '{other}' for `svrun-ai triage`"));
            }
        }
        idx += 1;
    }

    let ref_source = pick_triage_source(ref_vcd, ref_fst, ref_opts, "reference (--ref-*)")?;
    let dut_source = pick_triage_source(dut_vcd, dut_fst, dut_opts, "DUT (--dut-*)")?;

    Ok(ParsedSubcommand::Triage {
        globals,
        ref_source,
        dut_source,
        mapping,
        cluster_brief,
    })
}

fn pick_triage_source(
    vcd: Option<PathBuf>,
    fst: Option<PathBuf>,
    mut opts: SimOptions,
    role: &str,
) -> Result<SourceSpec, String> {
    let has_sv = !opts.frontend.files.is_empty();
    let count = usize::from(vcd.is_some()) + usize::from(fst.is_some()) + usize::from(has_sv);
    if count != 1 {
        return Err(format!("provide exactly one {role} trace input"));
    }
    if let Some(p) = vcd {
        return Ok(SourceSpec::Vcd(p));
    }
    if let Some(p) = fst {
        return Ok(SourceSpec::Fst(p));
    }
    opts.record_trace_index = true;
    opts.record_attribution = true;
    Ok(SourceSpec::Sv(Box::new(opts)))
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

fn write_ui_out(path: Option<&PathBuf>, ui_json: &str) -> AiResult<()> {
    if let Some(p) = path {
        std::fs::write(p, ui_json)?;
    }
    Ok(())
}

fn run_command(cmd: ParsedSubcommand) -> AiResult<()> {
    match cmd {
        ParsedSubcommand::ExitOk => Ok(()),
        ParsedSubcommand::Diagnose {
            mut globals,
            source,
            signal,
            time,
            max_depth,
            what_if,
            what_if_ticks,
            max_time_explicit,
        } => {
            let ui_out = globals.ui_out.take();
            let json_out = globals.json_out;
            let companion = AiCompanion::from_config(globals.into_ai_config())?;
            let mut ui = svrun::HeadlessUiBridge::new(None);
            let req = DiagnoseRequest {
                source: DiagnoseSource::Spec(source),
                signal,
                time,
                max_depth,
                what_if,
                what_if_ticks,
                max_time_explicit,
            };
            let res = diagnose_with_ui(&companion, &req, &mut ui)?;
            write_ui_out(ui_out.as_ref(), &res.ui_state.to_json())?;
            if json_out {
                println!("{}", res.to_json());
            } else {
                println!(
                    "[svrun-ai diagnose] model={} target={} t={} confidence={} what_if_verified={}",
                    res.model, res.target, res.time, res.confidence, res.what_if_verified
                );
                println!("Root cause: {}", res.root_cause);
                println!("Explanation: {}", res.explanation);
                println!("Fix: {}", res.recommended_fix);
                println!("Verified citations: {}", res.citations.verified.join(", "));
            }
            Ok(())
        }
        ParsedSubcommand::Query {
            mut globals,
            source,
            question,
            max_signals,
            sync_ui,
        } => {
            let ui_out = globals.ui_out.take();
            let json_out = globals.json_out;
            let companion = AiCompanion::from_config(globals.into_ai_config())?;
            let db = load_wavedb(&source)?;
            let mut ui = svrun::HeadlessUiBridge::new(None);
            let req = NlQueryRequest {
                question,
                max_signals,
                sync_ui,
            };
            let res = nl_query_wavedb_with_ui(&companion, &db, &mut ui, &req)?;
            write_ui_out(ui_out.as_ref(), &res.ui_state.to_json())?;
            if json_out {
                println!("{}", res.to_json());
            } else {
                println!(
                    "[svrun-ai query] model={} seam={}",
                    res.model, res.plan.seam
                );
                println!("Answer: {}", res.answer);
                if !res.citations.verified.is_empty() {
                    println!("Verified citations: {}", res.citations.verified.join(", "));
                }
            }
            Ok(())
        }
        ParsedSubcommand::UiFocus {
            mut globals,
            source,
            req,
        } => {
            let ui_out = globals.ui_out.take();
            let json_out = globals.json_out;
            let companion = AiCompanion::from_config(globals.into_ai_config())?;
            let db = load_wavedb(&source)?;
            let mut ui = svrun::HeadlessUiBridge::new(None);
            let res = populate_ui_from_nl(&companion, &db, &mut ui, &req)?;
            let ui_json = res.ui_state.to_json();
            write_ui_out(ui_out.as_ref(), &ui_json)?;
            if json_out {
                println!("{ui_json}");
            } else {
                println!(
                    "[svrun-ai ui-focus] model={} panel={} window={}..{} watched={}",
                    res.model,
                    res.ui_state.active_panel,
                    res.ui_state.viewport.t_start,
                    res.ui_state.viewport.t_end,
                    res.ui_state.watched_signals.join(", ")
                );
            }
            Ok(())
        }
        ParsedSubcommand::Triage {
            mut globals,
            ref_source,
            dut_source,
            mapping,
            cluster_brief,
        } => {
            let ui_out = globals.ui_out.take();
            let json_out = globals.json_out;
            let companion = AiCompanion::from_config(globals.into_ai_config())?;
            let ref_db = load_wavedb(&ref_source)?;
            let dut_db = load_wavedb(&dut_source)?;
            let mut ui = svrun::HeadlessUiBridge::new(None);
            let req = TriageRequest { mapping };
            let res = triage_divergence_with_ui(&companion, &ref_db, &dut_db, &req, &mut ui)?;
            write_ui_out(ui_out.as_ref(), &res.ui_state.to_json())?;

            let brief = if cluster_brief && !res.equivalent {
                let cases = vec![TriageCaseInput {
                    case_id: "case_0".to_string(),
                    triage: res.clone(),
                }];
                cluster_triage_cases(&companion, &cases)?.into_iter().next()
            } else {
                None
            };

            if json_out {
                if let Some(b) = &brief {
                    let mut val: serde_json::Value =
                        serde_json::from_str(&res.to_json()).unwrap_or(serde_json::Value::Null);
                    if let Some(obj) = val.as_object_mut() {
                        obj.insert("cluster_brief".to_string(), b.to_json_value());
                    }
                    println!("{val}");
                } else {
                    println!("{}", res.to_json());
                }
            } else {
                println!(
                    "[svrun-ai triage] model={} equivalent={} t_div={:?} class={} cluster={}",
                    res.model,
                    res.equivalent,
                    res.t_div,
                    res.classification.as_str(),
                    res.cluster.cluster_key
                );
                println!("Summary: {}", res.summary);
                println!("Action: {}", res.recommended_action);
                if let Some(b) = &brief {
                    println!("Cluster brief: {}", b.brief);
                }
            }
            Ok(())
        }
    }
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let wants_json = args.iter().any(|a| a == "--json");

    let cmd = match parse_cli(&args) {
        Ok(c) => c,
        Err(msg) => {
            let err = AiError::InvalidUsage(msg);
            if wants_json {
                println!("{}", err.to_error_json());
            } else {
                eprintln!("svrun-ai: {err}");
            }
            return ExitCode::from(exit_code::USAGE);
        }
    };

    match run_command(cmd) {
        Ok(()) => ExitCode::from(exit_code::OK),
        Err(err) => {
            if wants_json {
                println!("{}", err.to_error_json());
            } else {
                eprintln!("svrun-ai: {err}");
            }
            ExitCode::from(err.cli_exit_code())
        }
    }
}
