//! E2E Test Suite 5: Lockstep Co-Sim (`F9`), `WaveDb`/`diff_traces` Evidence (`F10`),
//! `svrun-ai` & `UiBridge` (`F11`), Rust API / CLI / MCP (`F12`), Docs/Vault/Hygiene (`F14`),
//! and Pairwise (`T3-PW-09..13`).

#![forbid(unsafe_code)]
#![allow(
    clippy::doc_lazy_continuation,
    clippy::similar_names,
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::panic
)]

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use svrun::{
    logic4_to_wave_value, sync_ui_from_evidence, HeadlessUiBridge, Logic4, SimOptions, Simulator,
};
use svrun_ai::{
    triage_divergence_with_ui, AiCompanion, AiConfig, AiError, BoundedPrompt, TriageRequest,
};
use svrun_wavedb::{
    diff_traces, EvidenceKind, EvidencePacket, EvidencePayload, PortMapping, TraceMapping, WaveDb,
    WaveSignalSpec, EVIDENCE_SCHEMA_V1,
};

fn workspace_root() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../..")
}

fn fixture_path(rel: &str) -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("tests/fixtures")
        .join(rel)
}

fn find_svrun_binary() -> Option<PathBuf> {
    let sc_bin = PathBuf::from(env!("CARGO_BIN_EXE_svrun-sc"));
    let bin_name = if cfg!(windows) { "svrun.exe" } else { "svrun" };
    if let Some(dir) = sc_bin.parent() {
        let sibling = dir.join(bin_name);
        if sibling.is_file() {
            return Some(sibling);
        }
        if let Some(parent) = dir.parent() {
            let up = parent.join(bin_name);
            if up.is_file() {
                return Some(up);
            }
        }
    }
    let debug_bin = workspace_root().join("target/debug").join(bin_name);
    if debug_bin.is_file() {
        return Some(debug_bin);
    }
    if let Ok(path_var) = std::env::var("PATH") {
        for entry in std::env::split_paths(&path_var) {
            let cand = entry.join(bin_name);
            if cand.is_file() {
                return Some(cand);
            }
        }
    }
    None
}

fn extract_markdown_links(md: &str) -> Vec<String> {
    let mut links = Vec::new();
    let bytes = md.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b']' && i + 1 < bytes.len() && bytes[i + 1] == b'(' {
            if let Some(end_rel) = md[i + 2..].find(')') {
                let target = md[i + 2..i + 2 + end_rel].trim();
                if !target.is_empty()
                    && !target.starts_with("http://")
                    && !target.starts_with("https://")
                    && !target.starts_with('#')
                {
                    let clean = target.split('#').next().unwrap_or(target).trim();
                    if !clean.is_empty() {
                        links.push(clean.to_string());
                    }
                }
                i += 2 + end_rel + 1;
                continue;
            }
        }
        i += 1;
    }
    links
}

fn extract_wikilinks(md: &str) -> Vec<String> {
    let mut links = Vec::new();
    let mut rest = md;
    while let Some(start) = rest.find("[[") {
        let after = &rest[start + 2..];
        if let Some(end) = after.find("]]") {
            let raw = after[..end].trim();
            let target = raw.split('|').next().unwrap_or(raw).trim();
            if !target.is_empty() {
                links.push(target.to_string());
            }
            rest = &after[end + 2..];
        } else {
            break;
        }
    }
    links
}

fn parse_frontmatter(md: &str) -> Option<&str> {
    let stripped = md.strip_prefix("---\n")?;
    let end = stripped.find("\n---")?;
    Some(&stripped[..end])
}

/// [T1-F12-04] `svrun` DAG purity rules unaffected by `F12` seams (`src/main.rs` imports zero `svrun_sc`).
#[test]
fn t1_f12_04_svrun_main_dag_purity_unaffected() {
    let main_rs = fs::read_to_string(workspace_root().join("src/main.rs")).unwrap();
    let stripped: String = main_rs
        .lines()
        .filter(|l| !l.trim_start().starts_with("//"))
        .collect::<Vec<_>>()
        .join("\n");
    assert!(!stripped.contains("svrun_sc"));
    assert!(main_rs.contains("exec_cosim"));
}

/// [T1-F12-05] `svrun-sc` CLI usage error returns semantic exit code `2` (`exit_code::USAGE`).
#[test]
fn t1_f12_05_svrun_sc_cli_unknown_flag_exits_2() {
    let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
    let out = Command::new(sc_bin)
        .args(["--json", "--unknown-flag"])
        .output()
        .unwrap();
    assert_eq!(out.status.code(), Some(2));
    let json: serde_json::Value = serde_json::from_slice(&out.stdout).unwrap();
    assert_eq!(json["schema"], "svrun.error/1");
    assert_eq!(json["exit_code"], 2);
}

/// [T2-F12-02] `svrun-sc` CLI malformed `--port` (`--port =bad`, `--port noeq`) exits `2` (`USAGE`).
#[test]
fn t2_f12_02_svrun_sc_cli_malformed_port_exits_2() {
    let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
    let dut = fixture_path("comb_alu/rtl/comb_alu_dut.sv");
    for bad_port in ["=bad", "noeq", "a=b:unknown_dir:bool"] {
        let out = Command::new(sc_bin)
            .args([
                "--sc-module",
                "CombAluRef",
                "--port",
                bad_port,
                dut.to_str().unwrap(),
            ])
            .output()
            .unwrap();
        assert_eq!(out.status.code(), Some(2), "failed for {bad_port}");
    }
}

/// [T2-F12-04] `svrun cosim` handles absent `svrun-sc` binary gracefully with exit `2` (`USAGE`).
#[test]
fn t2_f12_04_svrun_cosim_missing_binary_exits_2_gracefully() {
    let Some(svrun_bin) = find_svrun_binary() else {
        let main_rs = fs::read_to_string(workspace_root().join("src/main.rs")).unwrap();
        assert!(main_rs.contains("ErrorKind::NotFound"));
        assert!(main_rs.contains("exit_code::USAGE"));
        return;
    };
    let out = Command::new(svrun_bin)
        .env("SVRUN_COSIM_BIN", "/nonexistent/svrun-sc")
        .env("PATH", "")
        .args(["cosim", "--help"])
        .output()
        .unwrap();
    assert_eq!(out.status.code(), Some(2));
    let combined = format!(
        "{}{}",
        String::from_utf8_lossy(&out.stdout),
        String::from_utf8_lossy(&out.stderr)
    );
    assert!(combined.contains("svrun cosim"));
}

#[cfg(not(svrun_has_systemc))]
#[test]
fn lockstep_cli_stub_mode_exits_4() {
    let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
    let dut = fixture_path("comb_alu/rtl/comb_alu_dut.sv");
    let tb = fixture_path("comb_alu/tb/tb_comb_alu.sv");
    let out = Command::new(sc_bin)
        .args([
            "--sc-module",
            "CombAluRef",
            "--json",
            dut.to_str().unwrap(),
            tb.to_str().unwrap(),
        ])
        .output()
        .unwrap();
    assert_eq!(out.status.code(), Some(4));
    let json: serde_json::Value = serde_json::from_slice(&out.stdout).unwrap();
    assert_eq!(json["code"], "E_SC_UNSUPPORTED");
    let _ = svrun_sc::LockstepConfig::default();
    let _ = svrun_sc::ScError::Unsupported("stub".to_string());
}

/// [T2-F10-01] Token budget compaction (`max_tokens = 128`) on 64-port divergence produces valid bounded JSON.
#[test]
fn t2_f10_01_token_budget_compaction_128_on_64_port_divergence() {
    let mut ref_db = WaveDb::new();
    let mut dut_db = WaveDb::new();
    let mut ports = Vec::new();
    for i in 0..64 {
        let rname = format!("ref.p{i:02}");
        let dname = format!("dut.p{i:02}");
        let rid = ref_db
            .add_signal(WaveSignalSpec::new(&rname, 32).with_four_state(false))
            .unwrap();
        let did = dut_db
            .add_signal(WaveSignalSpec::new(&dname, 32).with_four_state(false))
            .unwrap();
        ref_db
            .record_sample(
                rid,
                10,
                0,
                logic4_to_wave_value(&Logic4::from_u64(32, false, i as u64), false),
            )
            .unwrap();
        dut_db
            .record_sample(
                did,
                10,
                0,
                logic4_to_wave_value(&Logic4::from_u64(32, false, (i + 100) as u64), false),
            )
            .unwrap();
        ports.push(PortMapping {
            ref_signal: rname,
            dut_signal: dname,
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        });
    }
    ref_db.set_end_time(10);
    dut_db.set_end_time(10);

    let pkt = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports,
            auto_match_by_name: false,
            t_start: 0,
            t_end: None,
            clock_signal: None,
            cone_depth: 4,
            max_tokens: 128,
        },
    );
    assert!(pkt.truncated);
    assert!(pkt.token_estimate <= 128, "est={}", pkt.token_estimate);
    let parsed: serde_json::Value = serde_json::from_str(&pkt.to_json()).unwrap();
    assert_eq!(parsed["schema"], EVIDENCE_SCHEMA_V1);
}

/// [T2-F10-02] `cone_depth = 0` vs `cone_depth = 16` on a deep 10-stage combinational RTL cone.
#[test]
fn t2_f10_02_cone_depth_0_vs_16_on_10_stage_rtl_cone() {
    let sv = r"
module top;
    logic [7:0] s0, s1, s2, s3, s4, s5, s6, s7, s8, s9, s10;
    always_comb s1 = s0 + 8'd1;
    always_comb s2 = s1 + 8'd1;
    always_comb s3 = s2 + 8'd1;
    always_comb s4 = s3 + 8'd1;
    always_comb s5 = s4 + 8'd1;
    always_comb s6 = s5 + 8'd1;
    always_comb s7 = s6 + 8'd1;
    always_comb s8 = s7 + 8'd1;
    always_comb s9 = s8 + 8'd1;
    always_comb s10 = s9 + 8'd1;
    initial begin
        s0 = 8'd0;
        #10 s0 = 8'd5;
        #10 $finish;
    end
endmodule
";
    let opts = SimOptions::from_source("deep_cone.sv", sv, 50).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).unwrap();
    sim.run(50).unwrap();
    let dut_db = sim.wavedb();

    let mut ref_db = WaveDb::new();
    let rid = ref_db
        .add_signal(WaveSignalSpec::new("ref.s10", 8))
        .unwrap();
    ref_db
        .record_sample(
            rid,
            10,
            0,
            logic4_to_wave_value(&Logic4::from_u64(8, false, 99), false),
        )
        .unwrap();
    ref_db.set_end_time(20);

    let pkt0 = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "ref.s10".to_string(),
                dut_signal: "top.s10".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            auto_match_by_name: false,
            t_start: 0,
            t_end: None,
            clock_signal: None,
            cone_depth: 0,
            max_tokens: 1_800,
        },
    );
    let pkt16 = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "ref.s10".to_string(),
                dut_signal: "top.s10".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            auto_match_by_name: false,
            t_start: 0,
            t_end: None,
            clock_signal: None,
            cone_depth: 16,
            max_tokens: 1_800,
        },
    );
    let EvidencePayload::DiffTraces(d0) = pkt0.payload else {
        panic!("expected DiffTraces");
    };
    let EvidencePayload::DiffTraces(d16) = pkt16.payload else {
        panic!("expected DiffTraces");
    };
    assert!(d0.local_causal_cone.len() <= 1);
    assert!(d16.local_causal_cone.len() >= 10);
}

/// [T2-F10-03] `ignore_x_on_ref = true` suppresses X on reference `sc_lv` while `false` flags it.
#[test]
fn t2_f10_03_ignore_x_on_ref_suppresses_or_flags() {
    let mut ref_db = WaveDb::new();
    let mut dut_db = WaveDb::new();
    let rid = ref_db
        .add_signal(WaveSignalSpec::new("ref.y", 8).with_four_state(true))
        .unwrap();
    let did = dut_db
        .add_signal(WaveSignalSpec::new("dut.y", 8).with_four_state(true))
        .unwrap();
    ref_db
        .record_sample(
            rid,
            0,
            0,
            logic4_to_wave_value(&Logic4::all_x(8, false), false),
        )
        .unwrap();
    dut_db
        .record_sample(
            did,
            0,
            0,
            logic4_to_wave_value(&Logic4::from_u64(8, false, 0), false),
        )
        .unwrap();
    ref_db.set_end_time(10);
    dut_db.set_end_time(10);

    let suppressed = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "ref.y".to_string(),
                dut_signal: "dut.y".to_string(),
                is_two_state_ref: false,
                ignore_x_on_ref: true,
            }],
            auto_match_by_name: false,
            t_start: 0,
            t_end: None,
            clock_signal: None,
            cone_depth: 4,
            max_tokens: 1_800,
        },
    );
    let flagged = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "ref.y".to_string(),
                dut_signal: "dut.y".to_string(),
                is_two_state_ref: false,
                ignore_x_on_ref: false,
            }],
            auto_match_by_name: false,
            t_start: 0,
            t_end: None,
            clock_signal: None,
            cone_depth: 4,
            max_tokens: 1_800,
        },
    );
    let EvidencePayload::DiffTraces(ds) = suppressed.payload else {
        panic!("expected DiffTraces");
    };
    let EvidencePayload::DiffTraces(df) = flagged.payload else {
        panic!("expected DiffTraces");
    };
    assert!(ds.equivalent);
    assert!(!df.equivalent);
    assert_eq!(df.t_div, Some(0));
}

/// [T2-F10-04] Clock signal with 0 posedges in `[t_start, t_end]` emits `"0 posedges"` warning.
#[test]
fn t2_f10_04_zero_clock_posedges_emits_warning() {
    let mut ref_db = WaveDb::new();
    let mut dut_db = WaveDb::new();
    let rid = ref_db.add_signal(WaveSignalSpec::new("ref.y", 1)).unwrap();
    let did = dut_db.add_signal(WaveSignalSpec::new("dut.y", 1)).unwrap();
    let clk_id = dut_db.add_signal(WaveSignalSpec::new("tb.clk", 1)).unwrap();
    ref_db
        .record_sample(
            rid,
            0,
            0,
            logic4_to_wave_value(&Logic4::from_bool(false), false),
        )
        .unwrap();
    dut_db
        .record_sample(
            did,
            0,
            0,
            logic4_to_wave_value(&Logic4::from_bool(false), false),
        )
        .unwrap();
    dut_db
        .record_sample(
            clk_id,
            0,
            0,
            logic4_to_wave_value(&Logic4::from_bool(false), false),
        )
        .unwrap();
    ref_db.set_end_time(5);
    dut_db.set_end_time(5);

    let pkt = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "ref.y".to_string(),
                dut_signal: "dut.y".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            auto_match_by_name: false,
            t_start: 0,
            t_end: Some(5),
            clock_signal: Some("tb.clk".to_string()),
            cone_depth: 4,
            max_tokens: 1_800,
        },
    );
    assert!(pkt.warnings.iter().any(|w| w.contains("0 posedges")));
}

/// [T2-F10-05] Intentional timescale mismatch between `ref_db` (`-12`) and `dut_db` (`-9`) emits warning.
#[test]
fn t2_f10_05_timescale_mismatch_emits_warning() {
    let mut ref_db = WaveDb::new();
    let mut dut_db = WaveDb::new();
    ref_db.set_timescale_exponent(-12);
    dut_db.set_timescale_exponent(-9);
    let rid = ref_db.add_signal(WaveSignalSpec::new("ref.y", 1)).unwrap();
    let did = dut_db.add_signal(WaveSignalSpec::new("dut.y", 1)).unwrap();
    ref_db
        .record_sample(
            rid,
            0,
            0,
            logic4_to_wave_value(&Logic4::from_bool(false), false),
        )
        .unwrap();
    dut_db
        .record_sample(
            did,
            0,
            0,
            logic4_to_wave_value(&Logic4::from_bool(false), false),
        )
        .unwrap();
    let pkt = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "ref.y".to_string(),
                dut_signal: "dut.y".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            auto_match_by_name: false,
            t_start: 0,
            t_end: None,
            clock_signal: None,
            cone_depth: 4,
            max_tokens: 1_800,
        },
    );
    assert!(pkt
        .warnings
        .iter()
        .any(|w| w.contains("timescale mismatch")));
}

/// [T2-F11-01] `triage_divergence_with_ui` rejects empty `ref_signal` / `dut_signal` with `AiError::InvalidUsage`.
#[test]
fn t2_f11_01_triage_rejects_empty_port_mapping_string() {
    let companion = AiCompanion::from_config(AiConfig::default()).unwrap();
    let ref_db = WaveDb::new();
    let dut_db = WaveDb::new();
    let mut ui = HeadlessUiBridge::new(None);
    let err = triage_divergence_with_ui(
        &companion,
        &ref_db,
        &dut_db,
        &TriageRequest {
            mapping: TraceMapping {
                ports: vec![PortMapping {
                    ref_signal: String::new(),
                    dut_signal: "tb.y".to_string(),
                    is_two_state_ref: true,
                    ignore_x_on_ref: false,
                }],
                ..TraceMapping::default()
            },
        },
        &mut ui,
    )
    .unwrap_err();
    assert!(matches!(err, AiError::InvalidUsage(_)));
}

/// [T2-F11-03] `UiBridge` focus window saturates cleanly near `t_div = 0` (`[0, 20]`).
#[test]
fn t2_f11_03_ui_bridge_focus_saturates_at_t_div_0() {
    let mut ref_db = WaveDb::new();
    let mut dut_db = WaveDb::new();
    let rid = ref_db.add_signal(WaveSignalSpec::new("ref.y", 8)).unwrap();
    let did = dut_db.add_signal(WaveSignalSpec::new("dut.y", 8)).unwrap();
    ref_db
        .record_sample(
            rid,
            0,
            0,
            logic4_to_wave_value(&Logic4::from_u64(8, false, 1), false),
        )
        .unwrap();
    dut_db
        .record_sample(
            did,
            0,
            0,
            logic4_to_wave_value(&Logic4::from_u64(8, false, 2), false),
        )
        .unwrap();
    let pkt = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "ref.y".to_string(),
                dut_signal: "dut.y".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            auto_match_by_name: false,
            t_start: 0,
            t_end: None,
            clock_signal: None,
            cone_depth: 4,
            max_tokens: 1_800,
        },
    );
    let mut ui = HeadlessUiBridge::new(None);
    let state = sync_ui_from_evidence(&mut ui, &pkt);
    assert_eq!(state.viewport.t_start, 0);
    assert_eq!(state.viewport.t_end, 20);
    assert_eq!(state.viewport.cursor_primary, Some(0));
}

/// [T2-F11-05] `BoundedPrompt::build` rejects oversized (`>2000`-token / `>32 KB`) payloads within budget.
#[test]
fn t2_f11_05_bounded_prompt_rejects_oversized_packet_and_query() {
    let big_query = "q".repeat(2_000);
    let err_q = BoundedPrompt::build("sys", Some(&big_query), &[], None, 1_800).unwrap_err();
    assert!(matches!(err_q, AiError::PromptBudgetExceeded { .. }));

    let oversized_pkt = EvidencePacket {
        schema: EVIDENCE_SCHEMA_V1,
        kind: EvidenceKind::DiffTraces,
        status: "ok",
        token_estimate: 2_500,
        max_tokens: 2_000,
        truncated: false,
        compaction_notes: Vec::new(),
        warnings: vec!["w".repeat(12_000)],
        payload: EvidencePayload::DiffTraces(svrun_wavedb::DiffTracesPayload {
            compared_ports: 1,
            equivalent: false,
            t_div: Some(0),
            divergences: Vec::new(),
            x_guard_violations: Vec::new(),
            local_causal_cone: Vec::new(),
            x_origin_summary: None,
        }),
    };
    let err_p = BoundedPrompt::build("sys", None, &[oversized_pkt], None, 1_800).unwrap_err();
    assert!(matches!(err_p, AiError::PromptBudgetExceeded { .. }));
}

/// [T1-F14-01] `STATUS.md` exists and (once M5 lands) documents `crates/svrun-sc` & Rung 3 co-sim.
#[test]
fn t1_f14_01_status_md_present_and_m5_checked() {
    let root = workspace_root();
    let status = fs::read_to_string(root.join("STATUS.md")).unwrap();
    assert!(status.contains("svrun"));
    if root
        .join("research/2026-11-27-svrun-sc-rung3-cosim.md")
        .is_file()
    {
        assert!(status.contains("svrun-sc") || status.contains("Rung 3"));
    }
}

/// [T1-F14-02] `docs/architecture.md` exists and (once M5 lands) documents `svrun-sc`, `PhaseHook`, planar XOR mapping, TLM-2.0.
#[test]
fn t1_f14_02_architecture_md_present_and_m5_checked() {
    let root = workspace_root();
    let arch = fs::read_to_string(root.join("docs/architecture.md")).unwrap();
    assert!(arch.contains("PhaseHook"));
    if root
        .join("research/2026-11-27-svrun-sc-rung3-cosim.md")
        .is_file()
    {
        assert!(arch.contains("svrun-sc"));
        assert!(arch.contains("TLM") || arch.contains("tlm"));
    }
}

/// [T1-F14-03] `README.md` exists and (once M5 lands) documents `$SYSTEMC_HOME` & `SVRUN_SC_NO_SYSTEMC=1`.
#[test]
fn t1_f14_03_readme_md_present_and_m5_checked() {
    let root = workspace_root();
    let readme = fs::read_to_string(root.join("README.md")).unwrap();
    assert!(readme.contains("svrun"));
    if root
        .join("research/2026-11-27-svrun-sc-rung3-cosim.md")
        .is_file()
    {
        assert!(readme.contains("SYSTEMC_HOME"));
        assert!(readme.contains("SVRUN_SC_NO_SYSTEMC"));
    }
}

/// [T1-F14-04] `research/README.md` (and `research/2026-11-27-svrun-sc-rung3-cosim.md` when present) have valid Obsidian frontmatter & wikilinks.
#[test]
fn t1_f14_04_research_obsidian_note_and_moc_links() {
    let research = workspace_root().join("research");
    let moc = fs::read_to_string(research.join("README.md")).unwrap();
    let fm = parse_frontmatter(&moc).expect("research/README.md YAML frontmatter");
    assert!(fm.contains("date:"));
    assert!(fm.contains("tags:"));
    assert!(fm.contains("status:"));
    for wl in extract_wikilinks(&moc) {
        let p = research.join(format!("{wl}.md"));
        if wl == "2026-11-27-svrun-sc-rung3-cosim" && !p.is_file() {
            // M5 runs in parallel; only require once M5 writes the note.
            continue;
        }
        assert!(
            p.is_file(),
            "broken wikilink [[{wl}]] in research/README.md"
        );
    }
}

/// [T1-F14-05] Repo hygiene: sibling `svlang` & `active/insim` repos clean and `svrun` stays on `main`.
#[test]
fn t1_f14_05_repo_hygiene_and_sibling_clean() {
    let root = workspace_root();
    assert!(root.join(".git").exists());
    if let Ok(out) = Command::new("git")
        .current_dir(&root)
        .args(["branch", "--show-current"])
        .output()
    {
        if out.status.success() {
            let branch = String::from_utf8_lossy(&out.stdout).trim().to_string();
            if !branch.is_empty() {
                assert_eq!(branch, "main", "svrun must remain on local main branch");
            }
        }
    }
    let svlang_dir = root.join("../svlang");
    if svlang_dir.join(".git").is_dir() {
        if let Ok(out) = Command::new("git")
            .current_dir(&svlang_dir)
            .args(["status", "--porcelain"])
            .output()
        {
            if out.status.success() {
                let txt = String::from_utf8_lossy(&out.stdout);
                assert!(!txt.contains("svrun-sc"), "sibling svlang polluted: {txt}");
            }
        }
    }
    let insim_dir = root.join("../active/insim");
    if insim_dir.join(".git").exists() {
        if let Ok(out) = Command::new("git")
            .current_dir(&insim_dir)
            .args(["status", "--porcelain"])
            .output()
        {
            if out.status.success() {
                let txt = String::from_utf8_lossy(&out.stdout);
                assert!(
                    txt.trim().is_empty(),
                    "sibling active/insim has dirty git status: {txt}"
                );
            }
        }
    }
}

/// [T2-F14-01] `research/2026-11-27-svrun-sc-rung3-cosim.md` YAML frontmatter parses (`date`, `tags`, `status`) when present.
#[test]
fn t2_f14_01_rung3_research_note_frontmatter_parse() {
    let note = workspace_root().join("research/2026-11-27-svrun-sc-rung3-cosim.md");
    if !note.is_file() {
        // M5 note is authored in parallel; validate existing research note frontmatter schema meanwhile.
        let v03 = fs::read_to_string(
            workspace_root().join("research/2026-11-27-v03-wavedb-and-local-ai.md"),
        )
        .unwrap();
        let fm = parse_frontmatter(&v03).unwrap();
        assert!(fm.contains("date:") && fm.contains("tags:") && fm.contains("status:"));
        return;
    }
    let text = fs::read_to_string(&note).unwrap();
    let fm = parse_frontmatter(&text).expect("missing YAML frontmatter");
    assert!(fm.contains("date:"));
    assert!(fm.contains("tags:"));
    assert!(fm.contains("status:"));
    assert!(text.contains("[["));
}

/// [T2-F14-02] No broken relative links in `README.md`, `docs/architecture.md`, or `research/README.md`.
#[test]
fn t2_f14_02_no_broken_relative_markdown_links() {
    let root = workspace_root();
    for rel in ["README.md", "docs/architecture.md", "research/README.md"] {
        let full = root.join(rel);
        let base_dir = full.parent().unwrap_or(&root);
        let text = fs::read_to_string(&full).unwrap();
        for link in extract_markdown_links(&text) {
            let resolved = base_dir.join(&link);
            assert!(
                resolved.exists(),
                "broken relative link `{link}` in {rel} (resolved {})",
                resolved.display()
            );
        }
    }
}

/// [T2-F14-03] `STATUS.md` reports valid verification metrics (and `svrun-sc` counts once M5 lands).
#[test]
fn t2_f14_03_status_md_verification_counts_valid() {
    let root = workspace_root();
    let status = fs::read_to_string(root.join("STATUS.md")).unwrap();
    assert!(status.contains("cargo test") || status.contains("gate.sh"));
    if root
        .join("research/2026-11-27-svrun-sc-rung3-cosim.md")
        .is_file()
    {
        assert!(status.contains("svrun-sc"));
        assert!(status.contains("### Verification Summary"));
        assert!(
            status.contains("226 passed")
                && status.contains("85 passed")
                && status.contains("`51` lib+unit")
                && status.contains("`16` lib+unit"),
            "STATUS.md must report concrete svrun-sc active & stub test counts"
        );
    }
}

/// [T2-F14-04] `docs/architecture.md` documents the zero-unsafe boundary in `svrun` / `svrun-wavedb`.
#[test]
fn t2_f14_04_architecture_md_documents_zero_unsafe_boundary() {
    let arch = fs::read_to_string(workspace_root().join("docs/architecture.md")).unwrap();
    assert!(
        arch.contains("forbid(unsafe_code)") || arch.contains("unsafe_code = \"forbid\""),
        "docs/architecture.md must explicitly state forbid(unsafe_code)"
    );
    assert!(
        arch.contains("crates/svrun-sc/src/ffi.rs"),
        "docs/architecture.md must document strict isolation of unsafe to crates/svrun-sc/src/ffi.rs"
    );
}

/// [T2-F14-05] No stray `target/` or temporary artifacts inside `crates/svrun-sc/` or tracked in git.
#[test]
fn t2_f14_05_clean_git_no_stray_target_or_temp_files() {
    let root = workspace_root();
    assert!(!Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("target")
        .exists());
    if let Ok(out) = Command::new("git")
        .current_dir(&root)
        .args(["ls-files", "target/", "*.tmp", "*.bak"])
        .output()
    {
        if out.status.success() {
            assert!(
                String::from_utf8_lossy(&out.stdout).trim().is_empty(),
                "tracked build/temp files in git"
            );
        }
    }
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::io::{Read, Write};
    use std::net::{SocketAddr, TcpListener, TcpStream};
    use std::process::Command;
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::{Arc, Mutex, PoisonError};
    use std::thread;
    use std::time::Duration;

    use serde_json::{json, Value};
    use svrun::backend::{BackendKind, ExecutionConfig};
    use svrun::{
        sync_ui_from_evidence, AnnotationSeverity, HeadlessUiBridge, SimError, SimOptions,
        StopReason, UiBridge,
    };
    use svrun_ai::{
        cluster_triage_cases, triage_divergence_with_ui, AiCompanion, AiConfig, AiError,
        DivergenceClass, HttpTimeouts, TriageCaseInput, TriageRequest,
    };
    use svrun_sc::{
        run_lockstep, test_probes, BindingDirection, LockstepConfig, PortBindingSpec, ScConfig,
        ScError, ScPortType, ScRuntime, ScSeverity,
    };
    use svrun_wavedb::{EvidencePayload, PortMapping, TraceMapping};

    use super::{find_svrun_binary, fixture_path, workspace_root};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    #[derive(Clone, Debug)]
    #[allow(dead_code)]
    struct CapturedReq {
        method: String,
        target: String,
        body: String,
    }

    struct MockOllamaServer {
        addr: SocketAddr,
        captured: Arc<Mutex<Vec<CapturedReq>>>,
        shutdown: Arc<AtomicBool>,
        handle: Option<thread::JoinHandle<()>>,
    }

    impl MockOllamaServer {
        fn start<F>(handler: F) -> Self
        where
            F: Fn(usize, &CapturedReq) -> (u16, String) + Send + Sync + 'static,
        {
            let listener = TcpListener::bind("127.0.0.1:0").unwrap();
            let addr = listener.local_addr().unwrap();
            let captured = Arc::new(Mutex::new(Vec::new()));
            let captured_clone = Arc::clone(&captured);
            let shutdown = Arc::new(AtomicBool::new(false));
            let shutdown_clone = Arc::clone(&shutdown);
            let handler = Arc::new(handler);

            let handle = thread::spawn(move || {
                let mut idx = 0usize;
                while !shutdown_clone.load(Ordering::SeqCst) {
                    let Ok((mut stream, _)) = listener.accept() else {
                        break;
                    };
                    if shutdown_clone.load(Ordering::SeqCst) {
                        break;
                    }
                    let req = read_http_req(&mut stream);
                    captured_clone.lock().unwrap().push(req.clone());
                    let (status, body) = handler(idx, &req);
                    let status_text = if status == 200 {
                        "OK"
                    } else {
                        "Internal Server Error"
                    };
                    let resp = format!(
                        "HTTP/1.1 {status} {status_text}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = stream.write_all(resp.as_bytes());
                    let _ = stream.flush();
                    idx += 1;
                }
            });

            Self {
                addr,
                captured,
                shutdown,
                handle: Some(handle),
            }
        }

        fn url(&self) -> String {
            format!("http://{}", self.addr)
        }

        fn captured(&self) -> Vec<CapturedReq> {
            self.captured.lock().unwrap().clone()
        }
    }

    impl Drop for MockOllamaServer {
        fn drop(&mut self) {
            self.shutdown.store(true, Ordering::SeqCst);
            let _ = TcpStream::connect_timeout(&self.addr, Duration::from_millis(100));
            if let Some(h) = self.handle.take() {
                let _ = h.join();
            }
        }
    }

    fn read_http_req(stream: &mut TcpStream) -> CapturedReq {
        let mut raw = Vec::new();
        let mut buf = [0u8; 4096];
        let header_end = loop {
            if let Some(pos) = raw.windows(4).position(|w| w == b"\r\n\r\n") {
                break pos;
            }
            let n = stream.read(&mut buf).unwrap();
            if n == 0 {
                break raw.len();
            }
            raw.extend_from_slice(&buf[..n]);
        };
        let header_str = String::from_utf8_lossy(&raw[..header_end]);
        let mut lines = header_str.lines();
        let req_line = lines.next().unwrap_or("");
        let mut parts = req_line.split_whitespace();
        let method = parts.next().unwrap_or("GET").to_string();
        let target = parts.next().unwrap_or("/").to_string();
        let content_len = lines
            .find_map(|l| {
                let (k, v) = l.split_once(':')?;
                if k.trim().eq_ignore_ascii_case("content-length") {
                    v.trim().parse::<usize>().ok()
                } else {
                    None
                }
            })
            .unwrap_or(0);
        let body_start = (header_end + 4).min(raw.len());
        while raw.len() < body_start + content_len {
            let n = stream.read(&mut buf).unwrap();
            if n == 0 {
                break;
            }
            raw.extend_from_slice(&buf[..n]);
        }
        let body =
            String::from_utf8_lossy(&raw[body_start..raw.len().min(body_start + content_len)])
                .into_owned();
        CapturedReq {
            method,
            target,
            body,
        }
    }

    fn sv_opts(top: &str, files: &[&str], max_time: u64) -> SimOptions {
        let mut opts = SimOptions::default().with_top(top);
        opts.max_time = max_time;
        for f in files {
            opts = opts.with_file(fixture_path(f));
        }
        opts
    }

    fn bind_in(sv_path: &str, sc_port: &str, port_type: ScPortType) -> PortBindingSpec {
        PortBindingSpec {
            sv_path: sv_path.to_string(),
            sc_port: sc_port.to_string(),
            direction: BindingDirection::SvToSc,
            port_type,
        }
    }

    fn cmp(ref_signal: &str, dut_signal: &str, is_two_state_ref: bool) -> PortMapping {
        PortMapping {
            ref_signal: ref_signal.to_string(),
            dut_signal: dut_signal.to_string(),
            is_two_state_ref,
            ignore_x_on_ref: false,
        }
    }

    fn comb_alu_cfg(bug: bool, stop_on_div: bool, max_time: u64) -> LockstepConfig {
        let rtl = if bug {
            "comb_alu/rtl/comb_alu_dut_bug.sv"
        } else {
            "comb_alu/rtl/comb_alu_dut.sv"
        };
        LockstepConfig {
            sim_options: sv_opts(
                "tb_comb_alu",
                &[rtl, "comb_alu/tb/tb_comb_alu.sv"],
                max_time,
            ),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb_alu_ref".to_string(),
            bindings: vec![
                bind_in("tb_comb_alu.a", "a", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.b", "b", ScPortType::ScUint(32)),
                bind_in("tb_comb_alu.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![
                cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true),
                cmp("comb_alu_ref.zero", "tb_comb_alu.u_dut.zero", true),
            ],
            clock_signal: Some("tb_comb_alu.clk".to_string()),
            stop_on_divergence: stop_on_div,
            ..LockstepConfig::default()
        }
    }

    /// [T1-F09-01] Clean lockstep combinational dual-DUT equivalence (`comb_alu`).
    #[test]
    fn t1_f09_01_clean_comb_alu_lockstep_equivalence() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(false, false, 1_000)).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        assert_eq!(diff.t_div, None);
        assert_eq!(diff.divergences, [] as [svrun_wavedb::DivergenceEntry; 0]);
    }

    /// [T1-F09-02] Clean lockstep sequential clocked dual-DUT equivalence (`sync_fifo`).
    #[test]
    fn t1_f09_02_clean_sync_fifo_lockstep_equivalence() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_sync_fifo",
                &["sync_fifo/rtl/sync_fifo.sv", "sync_fifo/tb/tb_sync_fifo.sv"],
                2_000,
            ),
            sc_module_type: "SyncFifoRef".to_string(),
            sc_instance_name: "sync_fifo_ref".to_string(),
            bindings: vec![
                bind_in("tb_sync_fifo.clk", "clk", ScPortType::Bool),
                bind_in("tb_sync_fifo.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_sync_fifo.wr_en", "wr_en", ScPortType::Bool),
                bind_in("tb_sync_fifo.rd_en", "rd_en", ScPortType::Bool),
                bind_in("tb_sync_fifo.din", "din", ScPortType::ScUint(32)),
            ],
            comparisons: vec![
                cmp("sync_fifo_ref.dout", "tb_sync_fifo.u_dut.dout", true),
                cmp("sync_fifo_ref.full", "tb_sync_fifo.u_dut.full", true),
                cmp("sync_fifo_ref.empty", "tb_sync_fifo.u_dut.empty", true),
                cmp("sync_fifo_ref.count", "tb_sync_fifo.u_dut.count", true),
            ],
            clock_signal: Some("tb_sync_fifo.clk".to_string()),
            ..LockstepConfig::default()
        };
        let res = run_lockstep(&cfg).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        assert_eq!(diff.compared_ports, 4);
    }

    /// [T1-F09-03] Dual-DUT divergence detected at exact `T_div = 55` on `comb_alu_dut_bug.sv`.
    #[test]
    fn t1_f09_03_comb_alu_bug_detected_at_exact_t_div_55() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, false, 1_000)).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(55));
        assert!(diff
            .divergences
            .iter()
            .any(|d| d.dut_signal == "tb_comb_alu.u_dut.y"));
    }

    /// [T1-F09-04] `stop_on_divergence = true` halts simulation immediately at `T_div = 55`.
    #[test]
    fn t1_f09_04_stop_on_divergence_halts_at_55() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, true, 500)).unwrap();
        assert!(res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Stopped);
        assert_eq!(res.sim_output.end_time, 55);
    }

    /// [T1-F09-05] `stop_on_x_guard = true` halts simulation at first SV→SC X-leak (`x_leak_guard`).
    #[test]
    fn t1_f09_05_stop_on_x_guard_halts_on_first_x_leak() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_x_pipe",
                &[
                    "x_leak_guard/rtl/x_pipe_dut.sv",
                    "x_leak_guard/tb/tb_x_pipe.sv",
                ],
                500,
            ),
            sc_module_type: "XSinkConsumer".to_string(),
            sc_instance_name: "sink".to_string(),
            bindings: vec![bind_in(
                "tb_x_pipe.u_dut.rtl_bus",
                "bus_in",
                ScPortType::ScUint(8),
            )],
            stop_on_x_guard: true,
            ..LockstepConfig::default()
        };
        let res = run_lockstep(&cfg).unwrap();
        assert!(res.early_stop);
        assert_eq!(res.sim_output.stop_reason, StopReason::Stopped);
        assert_ne!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        assert_eq!(res.sim_output.end_time, res.x_guard_events[0].time);
    }

    /// [T2-F09-01] Divergence at `t = 0` caught cleanly (`t_div == Some(0)`).
    #[test]
    fn t2_f09_01_divergence_at_t_0_caught() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic [31:0] a = 32'd0, b = 32'd0, y = 32'd1;
    logic [2:0] op = 3'd0;
    logic zero = 1'b0;
    initial #10 $finish;
endmodule
";
        let res = run_lockstep(&LockstepConfig {
            sim_options: SimOptions::from_source("div_t0.sv", sv, 50),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![cmp("comb.y", "top.y", true)],
            ..LockstepConfig::default()
        })
        .unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(0));
    }

    /// [T2-F09-02] Divergence on exact last tick (`t == max_time == 100`) caught inclusively.
    #[test]
    fn t2_f09_02_divergence_at_exact_max_time_100_caught() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic [31:0] a = 32'd1, b = 32'd2, y = 32'd3;
    logic [2:0] op = 3'd0;
    initial #100 y = 32'd999;
endmodule
";
        let res = run_lockstep(&LockstepConfig {
            sim_options: SimOptions::from_source("div_tmax.sv", sv, 100),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![cmp("comb.y", "top.y", true)],
            ..LockstepConfig::default()
        })
        .unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(!diff.equivalent);
        assert_eq!(diff.t_div, Some(100));
    }

    /// [T2-F09-03] Empty `comparisons` list returns `status: "empty"`, `compared_ports == 0`, `equivalent == true`.
    #[test]
    fn t2_f09_03_empty_comparisons_returns_empty_status() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut cfg = comb_alu_cfg(false, false, 200);
        cfg.comparisons.clear();
        let res = run_lockstep(&cfg).unwrap();
        assert_eq!(res.evidence.status, "empty");
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert_eq!(diff.compared_ports, 0);
        assert!(diff.equivalent);

        let manual = svrun_wavedb::diff_traces(
            &res.ref_wavedb,
            &res.dut_wavedb,
            &TraceMapping {
                ports: Vec::new(),
                auto_match_by_name: false,
                t_start: 0,
                t_end: None,
                clock_signal: None,
                cone_depth: 4,
                max_tokens: 1_800,
            },
        );
        assert_eq!(manual.status, "empty");
        let EvidencePayload::DiffTraces(mdiff) = &manual.payload else {
            panic!("expected DiffTraces");
        };
        assert_eq!(mdiff.compared_ports, 0);
        assert!(mdiff.equivalent);
    }

    /// [T2-F09-04] Mismatched `PortMapping` signal path returns `InvalidBinding` in `run_lockstep` and warning in `diff_traces`.
    #[test]
    fn t2_f09_04_mismatched_port_mapping_signal_path_handled_cleanly() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut cfg = comb_alu_cfg(false, false, 100);
        cfg.comparisons = vec![cmp("comb_alu_ref.y", "top.does_not_exist", true)];
        let err = run_lockstep(&cfg).unwrap_err();
        assert_eq!(err.code(), "E_SC_INVALID_BINDING");

        let clean = run_lockstep(&comb_alu_cfg(false, false, 100)).unwrap();
        let pkt = svrun_wavedb::diff_traces(
            &clean.ref_wavedb,
            &clean.dut_wavedb,
            &TraceMapping {
                ports: vec![cmp("comb_alu_ref.y", "top.does_not_exist", true)],
                auto_match_by_name: false,
                t_start: 0,
                t_end: None,
                clock_signal: None,
                cone_depth: 4,
                max_tokens: 1_800,
            },
        );
        assert_ne!(pkt.warnings, [] as [String; 0]);
    }

    /// [T2-F09-05] `max_time = 0` co-sim run executes `t=0` initialization and Postponed cleanly.
    #[test]
    fn t2_f09_05_max_time_zero_cosim_run() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(false, false, 0)).unwrap();
        assert_eq!(res.sim_output.end_time, 0);
    }

    /// [T1-F10-01] `ref_wavedb` & `dut_wavedb` share identical `timescale_exponent == -9` with zero mismatch warnings.
    #[test]
    fn t1_f10_01_shared_timescale_exponent_minus_9() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(false, false, 200)).unwrap();
        assert_eq!(res.ref_wavedb.timescale_exponent(), -9);
        assert_eq!(res.dut_wavedb.timescale_exponent(), -9);
        assert_eq!(res.evidence.warnings, [] as [String; 0]);
    }

    /// [T1-F10-02] `diff_traces` emits valid `schema: "svrun.evidence/1"` JSON packet within `max_tokens`.
    #[test]
    fn t1_f10_02_evidence_packet_schema_v1_valid_json() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, false, 500)).unwrap();
        let json_str = res.evidence.to_json();
        let val: Value = serde_json::from_str(&json_str).unwrap();
        assert_eq!(val["schema"], "svrun.evidence/1");
        assert_eq!(val["kind"], "diff_traces");
        assert!(res.evidence.token_estimate <= res.evidence.max_tokens);
    }

    /// [T1-F10-03] `local_causal_cone` populated at `T_div` tracing to `comb_alu_dut_bug.sv:14`.
    #[test]
    fn t1_f10_03_local_causal_cone_populated_at_t_div() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, false, 500)).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("comb_alu_dut_bug.sv:14"))));
    }

    /// [T1-F10-04] `x_origin_summary` populated when `dut_has_x` at `T_div` (`x_pipe_dut.sv`).
    #[test]
    fn t1_f10_04_x_origin_summary_populated_on_x_leak() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_x_pipe",
                &[
                    "x_leak_guard/rtl/x_pipe_dut.sv",
                    "x_leak_guard/tb/tb_x_pipe.sv",
                ],
                500,
            ),
            sc_module_type: "XSinkConsumer".to_string(),
            sc_instance_name: "sink".to_string(),
            bindings: vec![bind_in(
                "tb_x_pipe.u_dut.rtl_bus",
                "bus_in",
                ScPortType::ScUint(8),
            )],
            stop_on_x_guard: true,
            ..LockstepConfig::default()
        };
        let res = run_lockstep(&cfg).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        let xo = diff.x_origin_summary.as_ref().expect("x_origin_summary");
        assert!(xo
            .origin_loc
            .as_deref()
            .is_some_and(|l| l.contains("x_pipe_dut.sv")));
    }

    /// [T1-F10-05] Clock-posedge sampling (`clock_signal: Some("tb.clk")`) ignores intra-cycle combinational glitch.
    #[test]
    fn t1_f10_05_clock_posedge_sampling_ignores_intra_cycle_glitch() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module tb;
    logic clk = 1'b0;
    always #5 clk = ~clk;
    logic [31:0] a = 32'd4, b = 32'd5, y = 32'd9;
    logic [2:0] op = 3'd0;
    initial begin
        #1;
        y = 32'hBAD0_0000; // intra-cycle glitch before posedge at t=5
        #2;
        y = 32'd9;
        #10;
        $finish;
    end
endmodule
";
        let mut opts = SimOptions::from_source("glitch_clk.sv", sv, 50);
        opts.frontend.tops.push("tb".to_string());
        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb".to_string(),
            bindings: vec![
                bind_in("tb.a", "a", ScPortType::ScUint(32)),
                bind_in("tb.b", "b", ScPortType::ScUint(32)),
                bind_in("tb.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![cmp("comb.y", "tb.y", true)],
            clock_signal: Some("tb.clk".to_string()),
            ..LockstepConfig::default()
        })
        .unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
    }

    /// [T1-F11-01] `triage_divergence_with_ui` on clean lockstep returns `Equivalent`, `model == "none"`, 0 HTTP calls.
    #[test]
    fn t1_f11_01_triage_clean_lockstep_zero_llm_calls() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let server = MockOllamaServer::start(|_, _| (200, "{}".to_string()));
        let res = run_lockstep(&comb_alu_cfg(false, false, 500)).unwrap();
        let companion = AiCompanion::from_config(AiConfig {
            ollama_url: server.url(),
            ..AiConfig::default()
        })
        .unwrap();
        let mut ui = HeadlessUiBridge::new(None);
        let triage = triage_divergence_with_ui(
            &companion,
            &res.ref_wavedb,
            &res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: vec![cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true)],
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: Some("tb_comb_alu.clk".to_string()),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui,
        )
        .unwrap();
        assert!(triage.equivalent);
        assert_eq!(triage.classification, DivergenceClass::Equivalent);
        assert_eq!(triage.model, "none");
        assert!(server.captured().is_empty());
    }

    /// [T1-F11-02] `triage_divergence_with_ui` on RTL bug (`T_div = 55`) produces verified citations.
    #[test]
    fn t1_f11_02_triage_rtl_bug_grounded_citations() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, true, 500)).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        let loc = diff.local_causal_cone[0].loc.clone().unwrap();
        let loc_srv = loc.clone();
        let server = MockOllamaServer::start(move |_, req| {
            if req.target == "/api/tags" {
                return (
                    200,
                    json!({"models": [{"name": "qwen2.5-coder:7b"}]}).to_string(),
                );
            }
            let inner = json!({
                "classification": "rtl_bug",
                "summary": format!("XOR mismatch on tb_comb_alu.u_dut.y at {loc_srv}"),
                "recommended_action": "Remove ^ 1.",
                "cited_locs": [loc_srv],
                "cited_signals": ["tb_comb_alu.u_dut.y"]
            });
            (
                200,
                json!({"model": "qwen2.5-coder:7b", "message": {"role": "assistant", "content": inner.to_string()}, "done": true}).to_string(),
            )
        });
        let companion = AiCompanion::from_config(AiConfig {
            ollama_url: server.url(),
            coder_model: Some("qwen2.5-coder:7b".to_string()),
            ..AiConfig::default()
        })
        .unwrap();
        let mut ui = HeadlessUiBridge::new(None);
        let triage = triage_divergence_with_ui(
            &companion,
            &res.ref_wavedb,
            &res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: vec![cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true)],
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: Some("tb_comb_alu.clk".to_string()),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui,
        )
        .unwrap();
        assert!(!triage.equivalent);
        assert_eq!(triage.t_div, Some(55));
        assert_eq!(triage.citations.unverified, [] as [String; 0]);
    }

    /// [T1-F11-03] `triage_divergence_with_ui` on X-leakage (`XSinkRef`) classifies X-propagation and annotates `UiState`.
    #[test]
    fn t1_f11_03_triage_x_leak_classifies_and_annotates_ui() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let cfg = LockstepConfig {
            sim_options: sv_opts(
                "tb_x_pipe",
                &[
                    "x_leak_guard/rtl/x_pipe_dut.sv",
                    "x_leak_guard/tb/tb_x_pipe.sv",
                ],
                500,
            ),
            sc_module_type: "XSinkRef".to_string(),
            sc_instance_name: "xsink".to_string(),
            bindings: vec![
                bind_in("tb_x_pipe.clk", "clk", ScPortType::Bool),
                bind_in("tb_x_pipe.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_x_pipe.inject_x", "inject_x", ScPortType::Bool),
                bind_in("tb_x_pipe.din", "din", ScPortType::ScUint(8)),
            ],
            comparisons: vec![
                cmp("xsink.rtl_bus", "tb_x_pipe.u_dut.rtl_bus", true),
                cmp("xsink.dout", "tb_x_pipe.u_dut.dout", true),
            ],
            clock_signal: Some("tb_x_pipe.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        };
        let res = run_lockstep(&cfg).unwrap();
        let server = MockOllamaServer::start(|_, req| {
            if req.target == "/api/tags" {
                return (
                    200,
                    json!({"models": [{"name": "qwen2.5-coder:7b"}]}).to_string(),
                );
            }
            let inner = json!({
                "classification": "two_state_x_coercion_leak",
                "summary": "tb_x_pipe.u_dut.rtl_bus leaked X from uninit_reg.",
                "recommended_action": "Initialize uninit_reg.",
                "cited_locs": [],
                "cited_signals": ["tb_x_pipe.u_dut.rtl_bus"]
            });
            (
                200,
                json!({"model": "qwen2.5-coder:7b", "message": {"role": "assistant", "content": inner.to_string()}, "done": true}).to_string(),
            )
        });
        let companion = AiCompanion::from_config(AiConfig {
            ollama_url: server.url(),
            coder_model: Some("qwen2.5-coder:7b".to_string()),
            ..AiConfig::default()
        })
        .unwrap();
        let mut ui = HeadlessUiBridge::new(None);
        let triage = triage_divergence_with_ui(
            &companion,
            &res.ref_wavedb,
            &res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: cfg.comparisons,
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: cfg.clock_signal,
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui,
        )
        .unwrap();
        assert_eq!(
            triage.classification,
            DivergenceClass::TwoStateXCoercionLeak
        );
        assert!(ui
            .snapshot()
            .annotations
            .iter()
            .any(|a| a.severity == AnnotationSeverity::Error));
    }

    /// [T1-F11-04] `sync_ui_from_evidence` updates `HeadlessUiBridge` (`waveform`, cursor, cone, annotations).
    #[test]
    fn t1_f11_04_sync_ui_from_evidence_populates_headless_bridge() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, true, 500)).unwrap();
        let mut ui = HeadlessUiBridge::new(None);
        let snap = sync_ui_from_evidence(&mut ui, &res.evidence);
        assert_eq!(snap.active_panel, "waveform");
        assert_eq!(snap.viewport.cursor_primary, Some(55));
        assert_ne!(snap.highlighted_cone, [] as [String; 0]);
        assert_ne!(snap.annotations, [] as [svrun::UiAnnotation; 0]);
    }

    /// [T1-F11-05] `cluster_triage_cases` deterministically groups 2 matching seeds + 1 distinct into 2 clusters.
    #[test]
    fn t1_f11_05_cluster_triage_cases_deterministic_grouping() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let comb_res = run_lockstep(&comb_alu_cfg(true, true, 500)).unwrap();
        let rr_res = run_lockstep(&LockstepConfig {
            sim_options: sv_opts(
                "tb_rr_arbiter",
                &[
                    "rr_arbiter/rtl/rr_arbiter_bug.sv",
                    "rr_arbiter/tb/tb_rr_arbiter.sv",
                ],
                2_000,
            ),
            sc_module_type: "RrArbiterRef".to_string(),
            sc_instance_name: "rr".to_string(),
            bindings: vec![
                bind_in("tb_rr_arbiter.clk", "clk", ScPortType::Bool),
                bind_in("tb_rr_arbiter.rst_n", "rst_n", ScPortType::Bool),
                bind_in("tb_rr_arbiter.req", "req", ScPortType::ScUint(4)),
                bind_in("tb_rr_arbiter.lock", "lock", ScPortType::Bool),
            ],
            comparisons: vec![cmp("rr.gnt", "tb_rr_arbiter.u_dut.gnt", true)],
            clock_signal: Some("tb_rr_arbiter.clk".to_string()),
            stop_on_divergence: true,
            ..LockstepConfig::default()
        })
        .unwrap();

        let server = MockOllamaServer::start(|_, req| {
            if req.target == "/api/tags" {
                return (
                    200,
                    json!({"models": [{"name": "gemma3:latest"}, {"name": "qwen2.5-coder:7b"}]})
                        .to_string(),
                );
            }
            let inner = json!({
                "classification": "rtl_bug",
                "summary": "Divergence detected.",
                "recommended_action": "Fix RTL.",
                "brief": "Cluster summary.",
                "cited_locs": [],
                "cited_signals": []
            });
            (
                200,
                json!({"model": "gemma3:latest", "message": {"role": "assistant", "content": inner.to_string()}, "done": true}).to_string(),
            )
        });
        let companion = AiCompanion::from_config(AiConfig {
            ollama_url: server.url(),
            fast_model: Some("gemma3:latest".to_string()),
            coder_model: Some("qwen2.5-coder:7b".to_string()),
            ..AiConfig::default()
        })
        .unwrap();

        let mut ui1 = HeadlessUiBridge::new(None);
        let t1 = triage_divergence_with_ui(
            &companion,
            &comb_res.ref_wavedb,
            &comb_res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: vec![cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true)],
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: Some("tb_comb_alu.clk".to_string()),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui1,
        )
        .unwrap();
        let mut ui2 = HeadlessUiBridge::new(None);
        let t2 = triage_divergence_with_ui(
            &companion,
            &rr_res.ref_wavedb,
            &rr_res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: vec![cmp("rr.gnt", "tb_rr_arbiter.u_dut.gnt", true)],
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: Some("tb_rr_arbiter.clk".to_string()),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui2,
        )
        .unwrap();

        let clusters = cluster_triage_cases(
            &companion,
            &[
                TriageCaseInput {
                    case_id: "s1".to_string(),
                    triage: t1.clone(),
                },
                TriageCaseInput {
                    case_id: "s2".to_string(),
                    triage: t1,
                },
                TriageCaseInput {
                    case_id: "s3".to_string(),
                    triage: t2,
                },
            ],
        )
        .unwrap();
        assert_eq!(clusters.len(), 2);
        assert!(clusters.iter().any(|c| c.count == 2));
        assert!(clusters.iter().any(|c| c.count == 1));
    }

    /// [T2-F11-02] When `MockOllama` returns HTTP 500 or malformed JSON, `triage_divergence_with_ui` returns `AiError::HttpStatus`/`AiError::Protocol` while `UiBridge` already focused `T_div`.
    #[test]
    fn t2_f11_02_ollama_http_500_preserves_ui_focus_at_t_div() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, true, 500)).unwrap();
        let req = TriageRequest {
            mapping: TraceMapping {
                ports: vec![cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true)],
                auto_match_by_name: false,
                t_start: 0,
                t_end: None,
                clock_signal: Some("tb_comb_alu.clk".to_string()),
                cone_depth: 4,
                max_tokens: 1_800,
            },
        };

        // 1. HTTP 500 -> AiError::HttpStatus while UiBridge stays focused at T_div = 55.
        {
            let server = MockOllamaServer::start(|_, req| {
                if req.target == "/api/tags" {
                    (
                        200,
                        json!({"models": [{"name": "qwen2.5-coder:7b"}]}).to_string(),
                    )
                } else {
                    (500, json!({"error": "synthetic 500"}).to_string())
                }
            });
            let companion = AiCompanion::from_config(AiConfig {
                ollama_url: server.url(),
                coder_model: Some("qwen2.5-coder:7b".to_string()),
                ..AiConfig::default()
            })
            .unwrap();
            let mut ui = HeadlessUiBridge::new(None);
            let err = triage_divergence_with_ui(
                &companion,
                &res.ref_wavedb,
                &res.dut_wavedb,
                &req,
                &mut ui,
            )
            .unwrap_err();
            assert!(matches!(err, AiError::HttpStatus { status: 500, .. }));
            assert_eq!(ui.snapshot().viewport.cursor_primary, Some(55));
        }

        // 2a. HTTP 200 with invalid JSON body -> AiError::Protocol while UiBridge stays focused at T_div = 55.
        {
            let server = MockOllamaServer::start(|_, req| {
                if req.target == "/api/tags" {
                    (
                        200,
                        json!({"models": [{"name": "qwen2.5-coder:7b"}]}).to_string(),
                    )
                } else {
                    (200, "{not_valid_json".to_string())
                }
            });
            let companion = AiCompanion::from_config(AiConfig {
                ollama_url: server.url(),
                coder_model: Some("qwen2.5-coder:7b".to_string()),
                ..AiConfig::default()
            })
            .unwrap();
            let mut ui = HeadlessUiBridge::new(None);
            let err = triage_divergence_with_ui(
                &companion,
                &res.ref_wavedb,
                &res.dut_wavedb,
                &req,
                &mut ui,
            )
            .unwrap_err();
            assert!(matches!(err, AiError::Protocol(_)));
            assert_eq!(ui.snapshot().viewport.cursor_primary, Some(55));
        }

        // 2b. HTTP 200 with valid Ollama envelope containing non-JSON message.content -> AiError::Protocol while UiBridge stays focused at T_div = 55.
        {
            let server = MockOllamaServer::start(|_, req| {
                if req.target == "/api/tags" {
                    (
                        200,
                        json!({"models": [{"name": "qwen2.5-coder:7b"}]}).to_string(),
                    )
                } else {
                    (
                        200,
                        json!({
                            "model": "qwen2.5-coder:7b",
                            "message": {"role": "assistant", "content": "plain text not json"},
                            "done": true
                        })
                        .to_string(),
                    )
                }
            });
            let companion = AiCompanion::from_config(AiConfig {
                ollama_url: server.url(),
                coder_model: Some("qwen2.5-coder:7b".to_string()),
                ..AiConfig::default()
            })
            .unwrap();
            let mut ui = HeadlessUiBridge::new(None);
            let err = triage_divergence_with_ui(
                &companion,
                &res.ref_wavedb,
                &res.dut_wavedb,
                &req,
                &mut ui,
            )
            .unwrap_err();
            assert!(matches!(err, AiError::Protocol(_)));
            assert_eq!(ui.snapshot().viewport.cursor_primary, Some(55));
        }
    }

    /// [T2-F11-04] `verify_citations` catches hallucinated `"tb.fake_sig"` and `"fake.sv:999"`.
    #[test]
    fn t2_f11_04_verify_citations_catches_hallucinated_signal_and_loc() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, true, 500)).unwrap();
        let server = MockOllamaServer::start(|_, req| {
            if req.target == "/api/tags" {
                return (
                    200,
                    json!({"models": [{"name": "qwen2.5-coder:7b"}]}).to_string(),
                );
            }
            let inner = json!({
                "classification": "rtl_bug",
                "summary": "Bug in tb.fake_sig at fake.sv:999.",
                "recommended_action": "Fix fake.sv:999.",
                "cited_locs": ["fake.sv:999"],
                "cited_signals": ["tb.fake_sig"]
            });
            (
                200,
                json!({"model": "qwen2.5-coder:7b", "message": {"role": "assistant", "content": inner.to_string()}, "done": true}).to_string(),
            )
        });
        let companion = AiCompanion::from_config(AiConfig {
            ollama_url: server.url(),
            coder_model: Some("qwen2.5-coder:7b".to_string()),
            ..AiConfig::default()
        })
        .unwrap();
        let mut ui = HeadlessUiBridge::new(None);
        let triage = triage_divergence_with_ui(
            &companion,
            &res.ref_wavedb,
            &res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: vec![cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true)],
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: Some("tb_comb_alu.clk".to_string()),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui,
        )
        .unwrap();
        assert!(triage
            .citations
            .unverified
            .iter()
            .any(|c| c == "tb.fake_sig"));
        assert!(triage
            .citations
            .unverified
            .iter()
            .any(|c| c == "fake.sv:999"));
    }

    /// [T1-F12-01] Safe Rust API ergonomic lockstep invocation returns `Ok(LockstepResult)` with zero `unsafe`.
    #[test]
    fn t1_f12_01_safe_rust_api_run_lockstep() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(false, false, 200)).unwrap();
        assert!(res.sim_output.stdout.contains("PASS tb_comb_alu"));
    }

    /// [T1-F12-02] `svrun-sc` CLI smoke run with `--json` exits `0` and emits valid `svrun.evidence/1`.
    #[test]
    fn t1_f12_02_svrun_sc_cli_json_smoke_run() {
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        let dut = fixture_path("comb_alu/rtl/comb_alu_dut.sv");
        let tb = fixture_path("comb_alu/tb/tb_comb_alu.sv");
        let out = Command::new(sc_bin)
            .args([
                "--sc-module",
                "CombAluRef",
                "--sc-instance",
                "comb_alu_ref",
                "--top",
                "tb_comb_alu",
                "--port",
                "tb_comb_alu.a=a:sv2sc:sc_uint<32>",
                "--port",
                "tb_comb_alu.b=b:sv2sc:sc_uint<32>",
                "--port",
                "tb_comb_alu.op=op:sv2sc:sc_uint<3>",
                "--compare",
                "comb_alu_ref.y=tb_comb_alu.u_dut.y:2state",
                "--clock",
                "tb_comb_alu.clk",
                "--json",
                dut.to_str().unwrap(),
                tb.to_str().unwrap(),
            ])
            .output()
            .unwrap();
        assert!(out.status.success());
        let pkt: Value = serde_json::from_slice(&out.stdout).unwrap();
        assert_eq!(pkt["schema"], "svrun.evidence/1");
        assert_eq!(pkt["payload"]["equivalent"], true);
    }

    /// [T1-F12-03] `svrun cosim --help` delegates to `svrun-sc` and `svrun` exposes `diff_traces` MCP tool.
    #[test]
    fn t1_f12_03_svrun_cosim_help_and_mcp_diff_traces_seam() {
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        if let Some(svrun_bin) = find_svrun_binary() {
            let help = Command::new(&svrun_bin)
                .env("SVRUN_COSIM_BIN", sc_bin)
                .args(["cosim", "--help"])
                .output()
                .unwrap();
            assert!(help.status.success());
            assert!(String::from_utf8_lossy(&help.stdout).contains("svrun-sc"));
        }
        let mcp_rs = std::fs::read_to_string(workspace_root().join("src/mcp.rs")).unwrap();
        assert!(mcp_rs.contains("diff_traces"));
    }

    /// [T2-F12-01] `svrun-sc` CLI missing SV input file exits non-zero (`1` runtime/I/O) with structured error.
    #[test]
    fn t2_f12_01_svrun_sc_cli_missing_input_file_exits_nonzero() {
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        let out = Command::new(sc_bin)
            .args([
                "--sc-module",
                "CombAluRef",
                "--json",
                "/no/such/file_12345.sv",
            ])
            .output()
            .unwrap();
        assert!(
            matches!(out.status.code(), Some(1 | 3)),
            "expected exit 1 or 3, got {:?}",
            out.status.code()
        );
        let err_json: Value = serde_json::from_slice(&out.stdout).unwrap();
        assert_eq!(err_json["schema"], "svrun.error/1");
    }

    /// [T2-F12-03] `svrun-sc` CLI `--strict-time-limit` exits `5` (`exit_code::TIME_LIMIT`) when `max_time` reached.
    #[test]
    fn t2_f12_03_svrun_sc_cli_strict_time_limit_exits_5() {
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        let tmp_dir = std::env::temp_dir().join(format!("svrun_sc_tlimit_{}", std::process::id()));
        std::fs::create_dir_all(&tmp_dir).unwrap();
        let sv_file = tmp_dir.join("never_finish.sv");
        std::fs::write(
            &sv_file,
            "module top; logic clk = 0; always #5 clk = ~clk; endmodule",
        )
        .unwrap();
        let out = Command::new(sc_bin)
            .args([
                "--sc-module",
                "CombAluRef",
                "--max-time",
                "20",
                "--strict-time-limit",
                "--json",
                sv_file.to_str().unwrap(),
            ])
            .output()
            .unwrap();
        let _ = std::fs::remove_dir_all(&tmp_dir);
        assert_eq!(out.status.code(), Some(5));
    }

    /// [T2-F12-05] `svrun-sc` CLI `--top MissingTop` exits `3` (`exit_code::COMPILE`).
    #[test]
    fn t2_f12_05_svrun_sc_cli_missing_top_exits_3() {
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        let dut = fixture_path("comb_alu/rtl/comb_alu_dut.sv");
        let out = Command::new(sc_bin)
            .args([
                "--sc-module",
                "CombAluRef",
                "--top",
                "MissingTop",
                "--json",
                dut.to_str().unwrap(),
            ])
            .output()
            .unwrap();
        assert_eq!(out.status.code(), Some(3));
        let err_json: Value = serde_json::from_slice(&out.stdout).unwrap();
        assert_eq!(err_json["exit_code"], 3);
    }

    /// [T3-PW-09] Pairwise (`F9+F10`): Lockstep dual-DUT co-sim feeds `WaveDb` + `diff_traces` clock-posedge & `local_causal_cone`.
    #[test]
    fn t3_pw_09_lockstep_wavedb_diff_traces_causal_cone() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, true, 1_000)).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert_eq!(diff.t_div, Some(55));
        assert!(diff
            .divergences
            .iter()
            .any(|d| d.dut_signal == "tb_comb_alu.u_dut.y"));
        assert!(diff.local_causal_cone.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.contains("comb_alu_dut_bug.sv:14"))));
    }

    /// [T3-PW-10] Pairwise (`F8+F9+F10`): RTL X-injection → 2-state SC port → `diff_traces` `x_guard_violations` + `x_origin_summary`.
    #[test]
    fn t3_pw_10_x_injection_2state_xguard_and_x_origin_summary() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&LockstepConfig {
            sim_options: sv_opts(
                "tb_x_pipe",
                &[
                    "x_leak_guard/rtl/x_pipe_dut.sv",
                    "x_leak_guard/tb/tb_x_pipe.sv",
                ],
                500,
            ),
            sc_module_type: "XSinkConsumer".to_string(),
            sc_instance_name: "sink".to_string(),
            bindings: vec![bind_in(
                "tb_x_pipe.u_dut.rtl_bus",
                "bus_in",
                ScPortType::ScUint(8),
            )],
            stop_on_x_guard: true,
            ..LockstepConfig::default()
        })
        .unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert_ne!(
            diff.x_guard_violations,
            [] as [svrun_wavedb::XGuardViolation; 0]
        );
        let xo = diff.x_origin_summary.as_ref().unwrap();
        assert!(
            xo.origin_loc
                .as_deref()
                .is_some_and(|l| l.contains("x_pipe_dut.sv")),
            "unexpected x_origin_summary: {xo:?}"
        );
    }

    /// [T3-PW-11] Pairwise (`F9+F10+F11`): End-to-end Rung 3 bug → `diff_traces` → `triage_divergence_with_ui` → `HeadlessUiBridge`.
    #[test]
    fn t3_pw_11_end_to_end_bug_to_ai_triage_and_ui_bridge() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = run_lockstep(&comb_alu_cfg(true, true, 500)).unwrap();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        let loc = diff.local_causal_cone[0].loc.clone().unwrap();
        let loc_srv = loc.clone();
        let server = MockOllamaServer::start(move |_, req| {
            if req.target == "/api/tags" {
                return (
                    200,
                    json!({"models": [{"name": "qwen2.5-coder:7b"}]}).to_string(),
                );
            }
            let inner = json!({
                "classification": "rtl_bug",
                "summary": format!("XOR mismatch at {loc_srv} on tb_comb_alu.u_dut.y"),
                "recommended_action": "Remove ^ 1.",
                "cited_locs": [loc_srv],
                "cited_signals": ["tb_comb_alu.u_dut.y"]
            });
            (
                200,
                json!({"model": "qwen2.5-coder:7b", "message": {"role": "assistant", "content": inner.to_string()}, "done": true}).to_string(),
            )
        });
        let companion = AiCompanion::from_config(AiConfig {
            ollama_url: server.url(),
            coder_model: Some("qwen2.5-coder:7b".to_string()),
            timeouts: HttpTimeouts::default(),
            ..AiConfig::default()
        })
        .unwrap();
        let mut ui = HeadlessUiBridge::new(None);
        let triage = triage_divergence_with_ui(
            &companion,
            &res.ref_wavedb,
            &res.dut_wavedb,
            &TriageRequest {
                mapping: TraceMapping {
                    ports: vec![cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true)],
                    auto_match_by_name: false,
                    t_start: 0,
                    t_end: None,
                    clock_signal: Some("tb_comb_alu.clk".to_string()),
                    cone_depth: 4,
                    max_tokens: 1_800,
                },
            },
            &mut ui,
        )
        .unwrap();
        assert_eq!(triage.citations.unverified, [] as [String; 0]);
        let snap = ui.snapshot();
        assert_eq!(snap.viewport.t_start, 35);
        assert_eq!(snap.viewport.t_end, 75);
        assert_eq!(snap.viewport.cursor_primary, Some(55));
        assert_ne!(snap.highlighted_cone, [] as [String; 0]);
        assert!(snap
            .annotations
            .iter()
            .any(|a| a.severity == AnnotationSeverity::Error));
    }

    /// [T3-PW-12] Pairwise (`F10+F11+F13`): `CpuScalar` vs `CpuParallel` co-sim produce identical `ClusterKey`.
    #[test]
    fn t3_pw_12_cpu_scalar_vs_parallel_identical_cluster_key() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mk_cfg = |backend: BackendKind| {
            let mut cfg = comb_alu_cfg(true, true, 500);
            cfg.sim_options = cfg.sim_options.with_execution(ExecutionConfig {
                backend,
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            });
            cfg
        };
        let scalar = run_lockstep(&mk_cfg(BackendKind::CpuScalar)).unwrap();
        let par = match run_lockstep(&mk_cfg(BackendKind::CpuParallel { threads: Some(4) })) {
            Ok(r) => r,
            Err(ScError::Sim(SimError::UnsupportedBackend(_))) => return,
            Err(e) => panic!("unexpected parallel error: {e:?}"),
        };

        let server = MockOllamaServer::start(|_, req| {
            if req.target == "/api/tags" {
                return (
                    200,
                    json!({"models": [{"name": "gemma3:latest"}, {"name": "qwen2.5-coder:7b"}]})
                        .to_string(),
                );
            }
            let inner = json!({
                "classification": "rtl_bug",
                "summary": "Divergence.",
                "recommended_action": "Fix.",
                "brief": "One cluster.",
                "cited_locs": [],
                "cited_signals": []
            });
            (
                200,
                json!({"model": "qwen2.5-coder:7b", "message": {"role": "assistant", "content": inner.to_string()}, "done": true}).to_string(),
            )
        });
        let companion = AiCompanion::from_config(AiConfig {
            ollama_url: server.url(),
            fast_model: Some("gemma3:latest".to_string()),
            coder_model: Some("qwen2.5-coder:7b".to_string()),
            ..AiConfig::default()
        })
        .unwrap();
        let req = TriageRequest {
            mapping: TraceMapping {
                ports: vec![cmp("comb_alu_ref.y", "tb_comb_alu.u_dut.y", true)],
                auto_match_by_name: false,
                t_start: 0,
                t_end: None,
                clock_signal: Some("tb_comb_alu.clk".to_string()),
                cone_depth: 4,
                max_tokens: 1_800,
            },
        };
        let mut u1 = HeadlessUiBridge::new(None);
        let t_s = triage_divergence_with_ui(
            &companion,
            &scalar.ref_wavedb,
            &scalar.dut_wavedb,
            &req,
            &mut u1,
        )
        .unwrap();
        let mut u2 = HeadlessUiBridge::new(None);
        let t_p =
            triage_divergence_with_ui(&companion, &par.ref_wavedb, &par.dut_wavedb, &req, &mut u2)
                .unwrap();
        assert_eq!(t_s.cluster, t_p.cluster);
        let clusters = cluster_triage_cases(
            &companion,
            &[
                TriageCaseInput {
                    case_id: "scalar".to_string(),
                    triage: t_s,
                },
                TriageCaseInput {
                    case_id: "parallel".to_string(),
                    triage: t_p,
                },
            ],
        )
        .unwrap();
        assert_eq!(clusters.len(), 1);
        assert_eq!(clusters[0].count, 2);
    }

    /// [T3-PW-13] Pairwise (`F3+F7+F12`): `svrun-sc` CLI on `AxiLiteRegBankRef` (`TLM_ADDRESS_ERROR_RESPONSE`) + `sc_report` recovery.
    #[test]
    fn t3_pw_13_cli_tlm_error_response_and_sc_report_recovery() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sc_bin = env!("CARGO_BIN_EXE_svrun-sc");
        let dut = fixture_path("axi_lite_regbank/rtl/axi_lite_regbank.sv");
        let tb = fixture_path("axi_lite_regbank/tb/tb_axi_lite_regbank.sv");
        let out = Command::new(sc_bin)
            .args([
                "--sc-module",
                "AxiLiteRegBankRef",
                "--sc-instance",
                "axil_ref",
                "--top",
                "tb_axi_lite_regbank",
                "--port",
                "tb_axi_lite_regbank.clk=clk:sv2sc:bool",
                "--port",
                "tb_axi_lite_regbank.rst_n=rst_n:sv2sc:bool",
                "--port",
                "tb_axi_lite_regbank.awvalid=awvalid:sv2sc:bool",
                "--port",
                "tb_axi_lite_regbank.awaddr=awaddr:sv2sc:sc_uint<32>",
                "--port",
                "tb_axi_lite_regbank.wvalid=wvalid:sv2sc:bool",
                "--port",
                "tb_axi_lite_regbank.wdata=wdata:sv2sc:sc_uint<32>",
                "--port",
                "tb_axi_lite_regbank.wstrb=wstrb:sv2sc:sc_uint<4>",
                "--port",
                "tb_axi_lite_regbank.bready=bready:sv2sc:bool",
                "--port",
                "tb_axi_lite_regbank.arvalid=arvalid:sv2sc:bool",
                "--port",
                "tb_axi_lite_regbank.araddr=araddr:sv2sc:sc_uint<32>",
                "--port",
                "tb_axi_lite_regbank.rready=rready:sv2sc:bool",
                "--compare",
                "axil_ref.rresp=tb_axi_lite_regbank.u_dut.rresp:2state",
                "--compare",
                "axil_ref.rdata=tb_axi_lite_regbank.u_dut.rdata:2state",
                "--clock",
                "tb_axi_lite_regbank.clk",
                "--json",
                dut.to_str().unwrap(),
                tb.to_str().unwrap(),
            ])
            .output()
            .unwrap();
        assert!(out.status.success());
        let pkt: Value = serde_json::from_slice(&out.stdout).unwrap();
        assert_eq!(pkt["payload"]["equivalent"], true);

        // Followed by SC_REPORT_FATAL containment + clean recovery.
        {
            let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
            let _probe = test_probes::attach_fatal_report(&mut rt, true, true).unwrap();
            let err = rt.advance_to(2_000).unwrap_err();
            assert!(matches!(
                err,
                ScError::Report {
                    severity: ScSeverity::Fatal,
                    ..
                }
            ));
        }
        let mut rt2 = ScRuntime::new(ScConfig::default()).unwrap();
        rt2.advance_to(1_000).unwrap();
        assert_eq!(rt2.time_ps(), 1_000);
    }
}
