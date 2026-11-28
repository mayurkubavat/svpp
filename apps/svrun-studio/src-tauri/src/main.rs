//! CLI entrypoint for `SVRun Studio` (`svrun-studio`).

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]
#![forbid(unsafe_code)]

use std::path::PathBuf;
use std::process::ExitCode;
use std::sync::{Arc, Mutex};

use svrun_ai::DEFAULT_OLLAMA_URL;
use svrun_studio::{
    default_bridge_dir, run_tauri_studio, DemoKind, DriverServer, MailboxBridge, StudioController,
    DEFAULT_DRIVER_PORT,
};

struct CliArgs {
    input: Option<PathBuf>,
    demo: DemoKind,
    max_time: u64,
    driver_port: Option<u16>,
    bridge_dir: Option<PathBuf>,
    ollama_url: String,
    show_help: bool,
}

fn parse_args() -> Result<CliArgs, String> {
    let mut input = None;
    let mut demo = DemoKind::XOriginPipeline;
    let mut max_time = 200u64;
    let mut driver_port = Some(DEFAULT_DRIVER_PORT);
    let mut bridge_dir = Some(default_bridge_dir());
    let mut ollama_url = std::env::var("SVRUN_AI_OLLAMA_URL")
        .or_else(|_| std::env::var("OLLAMA_HOST"))
        .unwrap_or_else(|_| DEFAULT_OLLAMA_URL.to_string());
    let mut show_help = false;

    let mut iter = std::env::args().skip(1);
    while let Some(arg) = iter.next() {
        match arg.as_str() {
            "-h" | "--help" => show_help = true,
            "--no-driver" => driver_port = None,
            "--no-bridge" => bridge_dir = None,
            "--bridge-dir" => {
                let raw = iter
                    .next()
                    .ok_or_else(|| "--bridge-dir expects a directory path".to_string())?;
                bridge_dir = Some(PathBuf::from(raw));
            }
            "--driver" => {
                let raw = iter
                    .next()
                    .ok_or_else(|| "--driver expects a TCP port number".to_string())?;
                let p = raw
                    .parse::<u16>()
                    .map_err(|_| format!("invalid --driver port '{raw}'"))?;
                driver_port = Some(p);
            }
            "--max-time" => {
                let raw = iter
                    .next()
                    .ok_or_else(|| "--max-time expects an integer tick limit".to_string())?;
                max_time = raw
                    .parse::<u64>()
                    .map_err(|_| format!("invalid --max-time '{raw}'"))?;
            }
            "--ollama-url" => {
                ollama_url = iter
                    .next()
                    .ok_or_else(|| "--ollama-url expects a base URL".to_string())?;
            }
            "--demo" => {
                let raw = iter
                    .next()
                    .ok_or_else(|| "--demo expects x-origin | counter | tristate".to_string())?;
                demo = DemoKind::from_key(&raw)?;
            }
            other if other.starts_with('-') => {
                // macOS LaunchServices sometimes passes `-psn_0_...` when opening a .app bundle.
                if other.starts_with("-psn_") {
                    continue;
                }
                return Err(format!("unknown option '{other}'"));
            }
            file_arg => {
                input = Some(PathBuf::from(file_arg));
            }
        }
    }

    Ok(CliArgs {
        input,
        demo,
        max_time,
        driver_port,
        bridge_dir,
        ollama_url,
        show_help,
    })
}

fn print_help() {
    println!(
        "SVRun Studio — Tauri 2 Waveform, Causal Schematic & AI Verification Workbench\n\n\
         USAGE:\n  svrun-studio [FILE.sv|FILE.vcd|FILE.fst] [OPTIONS]\n\n\
         OPTIONS:\n  \
           --demo <x-origin|counter|tristate>   Built-in live SV demo (default: x-origin)\n  \
           --max-time <TICKS>                   Simulation end time for .sv inputs (default: 200)\n  \
           --driver <PORT>                      Loopback AI UI driver port (default: {DEFAULT_DRIVER_PORT})\n  \
           --no-driver                          Disable the loopback AI UI driver server\n  \
           --bridge-dir <DIR>                   Atomic MCP mailbox bridge directory (default: ~/.svrun/live-bridge)\n  \
           --no-bridge                          Disable the live MCP mailbox bridge watcher\n  \
           --ollama-url <URL>                   Local Ollama URL (default: {DEFAULT_OLLAMA_URL})\n  \
           -h, --help                           Print this help message"
    );
}

fn main() -> ExitCode {
    let args = match parse_args() {
        Ok(a) => a,
        Err(msg) => {
            eprintln!("error: {msg}");
            return ExitCode::from(2);
        }
    };
    if args.show_help {
        print_help();
        return ExitCode::SUCCESS;
    }

    let ctrl = match &args.input {
        Some(path) => StudioController::from_file(path, args.max_time, args.ollama_url),
        None => StudioController::from_demo(args.demo, args.ollama_url),
    };
    let controller = match ctrl {
        Ok(c) => Arc::new(Mutex::new(c)),
        Err(e) => {
            eprintln!("error: failed to load workspace: {e}");
            return ExitCode::from(1);
        }
    };

    let _driver = args.driver_port.and_then(|port| {
        match DriverServer::start(port, Arc::clone(&controller)) {
            Ok(srv) => Some(srv),
            Err(e) => {
                if port == DEFAULT_DRIVER_PORT {
                    DriverServer::start(0, Arc::clone(&controller)).ok()
                } else {
                    eprintln!("warning: {e}");
                    None
                }
            }
        }
    });

    let _bridge =
        args.bridge_dir.and_then(
            |dir| match MailboxBridge::start(dir, Arc::clone(&controller)) {
                Ok(b) => Some(b),
                Err(e) => {
                    eprintln!("warning: failed to start MCP mailbox bridge: {e}");
                    None
                }
            },
        );

    if let Err(e) = run_tauri_studio(controller, args.max_time) {
        eprintln!("error: {e}");
        return ExitCode::from(1);
    }
    ExitCode::SUCCESS
}
