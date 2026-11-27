//! Milestone 3 (`v0.3.0`) integration tests for `svrun-wavedb`, `Simulator` Evidence seams,
//! `UiBridge`, CLI Evidence subcommands & `svrun diagnose` delegation, and `svrun mcp` Evidence tools.

use std::path::PathBuf;
use std::process::Command;
use std::sync::atomic::{AtomicUsize, Ordering};

use svrun::debug::DebugSession;
#[cfg(feature = "parallel")]
use svrun::svrun_wavedb::WaveDb;
use svrun::svrun_wavedb::{
    EvidenceKind, EvidencePacket, EvidencePayload, PortMapping, TraceMapping, WindowQueryOptions,
};
use svrun::{
    build_live_wavedb, build_wavedb, exit_code, sync_ui_from_evidence, AnnotationSeverity,
    DecisionOption, DecisionStatus, HeadlessUiBridge, Logic4, SimOptions, Simulator, UiBridge,
    UiCommand,
};
#[cfg(feature = "parallel")]
use svrun::{BackendKind, ExecutionConfig};

struct TempWorkspace {
    dir: PathBuf,
}

impl TempWorkspace {
    fn new(tag: &str) -> Self {
        static SEQ: AtomicUsize = AtomicUsize::new(0);
        let id = SEQ.fetch_add(1, Ordering::Relaxed);
        let dir =
            std::env::temp_dir().join(format!("svrun_v03_m3_{tag}_{}_{}", std::process::id(), id));
        std::fs::create_dir_all(&dir).expect("create temp workspace");
        Self { dir }
    }

    fn write(&self, name: &str, content: &str) -> PathBuf {
        let p = self.dir.join(name);
        std::fs::write(&p, content).expect("write temp file");
        p
    }

    fn path(&self, name: &str) -> PathBuf {
        self.dir.join(name)
    }
}

impl Drop for TempWorkspace {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

fn pipe_design_sv() -> &'static str {
    r"module m3_pipe;
  logic clk = 0;
  logic sel = 1'b1;
  logic [3:0] uninit_src;
  logic [3:0] stg1 = 4'd0;
  logic [3:0] stg2 = 4'd0;
  logic [3:0] out_bus;
  logic [3:0] held_sig = 4'd5;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (sel) begin
      stg1 <= uninit_src;
    end else begin
      stg1 <= 4'd2;
    end
    stg2 <= stg1;
  end

  assign out_bus = sel ? stg2 : 4'd9;

  initial begin
    #40 $finish;
  end
endmodule
"
}

fn oob_array_x_sv() -> &'static str {
    r"module m3_oob;
  logic clk = 0;
  logic [3:0] mem [0:3];
  logic [2:0] idx = 3'd5;
  logic [3:0] dout = 4'd0;
  always #5 clk = ~clk;
  initial begin
    mem[0] = 4'hA;
    mem[1] = 4'hB;
    mem[2] = 4'hC;
    mem[3] = 4'hD;
  end
  always_ff @(posedge clk) begin
    dout <= mem[idx];
  end
  initial #20 $finish;
endmodule
"
}

fn verify_packet_budget(pkt: &EvidencePacket, expected_kind: EvidenceKind) {
    assert_eq!(pkt.schema, "svrun.evidence/1");
    assert_eq!(pkt.kind, expected_kind);
    let json = pkt.to_json();
    assert_eq!(pkt.token_estimate, json.len().div_ceil(4));
    assert!(
        pkt.token_estimate <= pkt.max_tokens,
        "token_estimate {} exceeded max_tokens {}",
        pkt.token_estimate,
        pkt.max_tokens
    );
}

#[test]
fn simulator_wavedb_five_seams_spans_branches_what_if_and_force_overlay() {
    let opts =
        SimOptions::from_source("rtl/m3_pipe.sv", pipe_design_sv(), 50).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(20).expect("run");

    // Force held_sig to its ALREADY existing value 4'd5: StateBuffer::force returns eff_changed=false,
    // so WaveDb snapshot overlay must still surface `forced: true` in `inspect_state`.
    let held_id = sim.resolve_signal("m3_pipe.held_sig").expect("held_sig");
    sim.force_signal(held_id, &Logic4::from_u64(4, false, 5))
        .expect("force unchanged");

    let insp = sim.inspect_state("m3_pipe.*", Some(20), 64);
    verify_packet_budget(&insp, EvidenceKind::InspectState);
    if let EvidencePayload::InspectState(p) = &insp.payload {
        assert_eq!(p.status_check(), 20);
        let held_entry = p
            .signals
            .iter()
            .find(|s| s.path == "m3_pipe.held_sig")
            .expect("held_sig in inspect_state");
        assert!(
            held_entry.forced,
            "forced flag must survive unchanged force"
        );
        assert!(p.forced_count >= 1);
    } else {
        panic!("expected InspectState payload");
    }

    // Release before counterfactual check.
    sim.release_signal(held_id).expect("release");

    // Seam 2: active_driver_cone with svlang file:line spans, evaluated branch predicates, and what_if.
    let pre_time = sim.status().time;
    let uninit_id = sim
        .resolve_signal("m3_pipe.uninit_src")
        .expect("uninit_src");
    let out_id = sim.resolve_signal("m3_pipe.out_bus").expect("out_bus");
    let pre_out = sim.read_signal(out_id).expect("read out_bus");

    let cone_pkt = sim
        .active_driver_cone_with_what_if(
            "m3_pipe.out_bus",
            Some(20),
            6,
            &[(uninit_id, Logic4::from_u64(4, false, 7))],
            15,
        )
        .expect("active_driver_cone_with_what_if");
    verify_packet_budget(&cone_pkt, EvidenceKind::ActiveDriverCone);

    // Baseline state must remain completely untouched after what_if!
    assert_eq!(sim.status().time, pre_time);
    assert_eq!(sim.read_signal(out_id).expect("out_bus"), pre_out);

    if let EvidencePayload::ActiveDriverCone(p) = &cone_pkt.payload {
        assert_eq!(p.target, "m3_pipe.out_bus");
        assert!(
            p.chain.iter().any(|n| n
                .loc
                .as_deref()
                .is_some_and(|l| l.starts_with("rtl/m3_pipe.sv:"))),
            "expected rtl/m3_pipe.sv:line span in cone: {:?}",
            p.chain
        );
        assert!(
            p.chain.iter().any(|n| !n.branches.is_empty()),
            "expected evaluated branch predicates in cone"
        );
        let wi = p.what_if.as_ref().expect("what_if summary attached");
        assert!(wi.under_ai);
        assert!(wi
            .changed_signals
            .iter()
            .any(|d| d.path == "m3_pipe.out_bus" && !d.has_x));
    } else {
        panic!("expected ActiveDriverCone payload");
    }

    // Seam 3: find_x_origin traces out_bus -> stg2 -> stg1 -> uninit_src (Uninit).
    let xo_pkt = sim.find_x_origin("m3_pipe.out_bus", Some(20));
    verify_packet_budget(&xo_pkt, EvidenceKind::FindXOrigin);
    if let EvidencePayload::FindXOrigin(p) = &xo_pkt.payload {
        assert!(p.found);
        assert_eq!(p.origin_signal.as_deref(), Some("m3_pipe.uninit_src"));
        assert_eq!(p.injection_kind.as_deref(), Some("uninit"));
        assert!(p.chain.len() >= 3);
    } else {
        panic!("expected FindXOrigin payload");
    }

    // Seam 3 OOB array read -> XIndex with exact file:line span.
    let oob_opts =
        SimOptions::from_source("rtl/oob.sv", oob_array_x_sv(), 20).with_trace_index(true);
    let mut oob_sim = Simulator::from_options(&oob_opts).expect("compile oob");
    let _ = oob_sim.run_until(10).expect("run oob");
    let oob_xo = oob_sim.find_x_origin("m3_oob.dout", Some(10));
    verify_packet_budget(&oob_xo, EvidenceKind::FindXOrigin);
    if let EvidencePayload::FindXOrigin(p) = &oob_xo.payload {
        assert!(p.found);
        assert_eq!(p.origin_signal.as_deref(), Some("m3_oob.dout"));
        assert_eq!(p.injection_kind.as_deref(), Some("x_index"));
        assert_eq!(p.origin_loc.as_deref(), Some("rtl/oob.sv:14"));
    } else {
        panic!("expected FindXOrigin payload");
    }

    // Seam 4: query_wave_window over [0, 20].
    let win_opts = WindowQueryOptions {
        clock_signal: Some("m3_pipe.clk".to_string()),
        stall_min_cycles: 1,
        ..WindowQueryOptions::default()
    };
    let win_pkt = sim.query_wave_window(
        &["m3_pipe.clk".to_string(), "m3_pipe.stg1".to_string()],
        0,
        Some(20),
        &win_opts,
    );
    verify_packet_budget(&win_pkt, EvidenceKind::QueryWaveWindow);
    if let EvidencePayload::QueryWaveWindow(p) = &win_pkt.payload {
        assert_eq!(p.signals.len(), 2);
        assert!(p
            .signals
            .iter()
            .any(|s| s.path == "m3_pipe.clk" && s.transitions >= 2));
    } else {
        panic!("expected QueryWaveWindow payload");
    }

    // Seam 5: diff_traces catching SV->SC 2-state X-guard violation even when 2-state coerced value is 0!
    let ref_sv = r"module ref_dut;
  bit [3:0] out_bus = 4'd0;
  initial #20 $finish;
endmodule
";
    let ref_opts = SimOptions::from_source("ref.sv", ref_sv, 20).with_trace_index(true);
    let mut ref_sim = Simulator::from_options(&ref_opts).expect("compile ref");
    let _ = ref_sim.run_until(20).expect("run ref");
    let ref_db = ref_sim.wavedb();

    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "ref_dut.out_bus".to_string(),
            dut_signal: "m3_pipe.stg1".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        auto_match_by_name: false,
        t_start: 0,
        t_end: Some(20),
        clock_signal: None,
        cone_depth: 4,
        max_tokens: 1800,
    };
    let diff_pkt = sim.diff_traces(&ref_db, &mapping);
    verify_packet_budget(&diff_pkt, EvidenceKind::DiffTraces);
    if let EvidencePayload::DiffTraces(p) = &diff_pkt.payload {
        assert!(!p.equivalent);
        assert_eq!(p.t_div, Some(5));
        assert_ne!(p.x_guard_violations.len(), 0);
        assert_eq!(p.x_guard_violations[0].dut_signal, "m3_pipe.stg1");
    } else {
        panic!("expected DiffTraces payload");
    }

    // Verify stateless converters `build_wavedb` and `build_live_wavedb`.
    let trace_idx_db = build_wavedb(sim.design(), &[], &[], sim.status().time);
    assert_eq!(trace_idx_db.signal_count(), sim.design().signals.len());
    let live_only =
        Simulator::from_options(&SimOptions::from_source("live.sv", pipe_design_sv(), 20))
            .expect("compile live");
    let live_db = live_only.wavedb();
    assert_eq!(live_db.signal_count(), live_only.design().signals.len());
    let inits: Vec<(u32, bool, bool, Logic4)> = live_only
        .design()
        .signals
        .iter()
        .map(|s| (s.width, s.signed, s.four_state, s.init.clone()))
        .collect();
    let direct_live = build_live_wavedb(
        live_only.design(),
        &svrun::StateBuffer::from_inits(&inits),
        0,
    );
    assert_eq!(direct_live.signal_count(), live_only.design().signals.len());
}

trait InspectTimeHelper {
    fn status_check(&self) -> u64;
}

impl InspectTimeHelper for svrun::svrun_wavedb::InspectStatePayload {
    fn status_check(&self) -> u64 {
        self.time
    }
}

#[cfg(feature = "parallel")]
#[test]
fn scalar_and_parallel_produce_byte_identical_evidence_packets() {
    let run_with_backend = |backend: BackendKind| -> Vec<String> {
        let mut opts =
            SimOptions::from_source("rtl/par.sv", pipe_design_sv(), 40).with_trace_index(true);
        opts.execution = ExecutionConfig {
            backend,
            ..ExecutionConfig::default()
        };
        let mut sim = Simulator::from_options(&opts).expect("compile");
        let _ = sim.run_until(20).expect("run");

        let p1 = sim.inspect_state("m3_pipe.*", Some(20), 64).to_json();
        let p2 = sim
            .active_driver_cone("m3_pipe.out_bus", Some(20), 6, None)
            .to_json();
        let p3 = sim.find_x_origin("m3_pipe.out_bus", Some(20)).to_json();
        let p4 = sim
            .query_wave_window(
                &["m3_pipe.clk".to_string(), "m3_pipe.stg2".to_string()],
                0,
                Some(20),
                &WindowQueryOptions::default(),
            )
            .to_json();
        let ref_db = WaveDb::from_vcd_str(
            "$timescale 1ns $end\n$scope module m3_pipe $end\n$var reg 4 ! out_bus $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#20\nb0001 !\n",
        )
        .expect("ref vcd");
        let p5 = sim
            .diff_traces(
                &ref_db,
                &TraceMapping {
                    ports: vec![PortMapping {
                        ref_signal: "m3_pipe.out_bus".to_string(),
                        dut_signal: "m3_pipe.out_bus".to_string(),
                        is_two_state_ref: true,
                        ignore_x_on_ref: false,
                    }],
                    ..TraceMapping::default()
                },
            )
            .to_json();
        vec![p1, p2, p3, p4, p5]
    };

    let scalar = run_with_backend(BackendKind::CpuScalar);
    let parallel = run_with_backend(BackendKind::CpuParallel { threads: Some(4) });
    assert_eq!(scalar, parallel);
}

#[test]
fn ui_bridge_commands_json_and_evidence_sync() {
    let mut ui = HeadlessUiBridge::new(Some("s_ui".to_string()));
    let s1 = ui.apply(UiCommand::SetWatchedSignals(vec![
        "top.a".to_string(),
        "top.b".to_string(),
        "top.a".to_string(),
    ]));
    assert_eq!(s1.watched_signals, vec!["top.a", "top.b"]);

    let _ = ui.apply(UiCommand::AddAnnotation {
        time: 5,
        signal_path: Some("top.a".to_string()),
        label: "temp note".to_string(),
        severity: AnnotationSeverity::Info,
    });
    let s2 = ui.apply(UiCommand::ClearAnnotations);
    assert_eq!(s2.annotations.len(), 0);

    let s3 = ui.apply(UiCommand::ProposeDecision {
        title: "Choose fix".to_string(),
        summary: "X origin found".to_string(),
        options: vec![DecisionOption {
            id: "fix".to_string(),
            label: "Apply".to_string(),
            description: "Reset".to_string(),
        }],
    });
    assert_eq!(s3.decisions.len(), 1);
    let s4 = ui.apply(UiCommand::DismissDecision { decision_id: 1 });
    assert_eq!(s4.decisions[0].status, DecisionStatus::Dismissed);
    let json = s4.to_json();
    assert!(json.contains("\"schema\":\"svrun.ui_state/1\""));
    assert!(json.contains("\"state\":\"dismissed\""));

    let opts = SimOptions::from_source("rtl/m3_ui.sv", pipe_design_sv(), 40).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(20).expect("run");

    let xo = sim.find_x_origin("m3_pipe.out_bus", Some(20));
    let synced = sync_ui_from_evidence(&mut ui, &xo);
    assert_eq!(synced.active_panel, "cone");
    assert!(synced
        .highlighted_cone
        .contains(&"m3_pipe.uninit_src".to_string()));
    assert_ne!(synced.annotations.len(), 0);
}

#[test]
fn cli_evidence_subcommands_vcd_sv_and_diagnose_delegation() {
    let ws = TempWorkspace::new("cli");
    let sv_path = ws.write("pipe.sv", pipe_design_sv());
    let oob_path = ws.write("oob.sv", oob_array_x_sv());
    let vcd_path = ws.path("trace.vcd");
    let bin = env!("CARGO_BIN_EXE_svrun");

    // 1. Backward-compatible `svrun <file> --vcd ... --json`
    let run_out = Command::new(bin)
        .args([
            sv_path.to_str().expect("utf8"),
            "--vcd",
            vcd_path.to_str().expect("utf8"),
            "--json",
        ])
        .output()
        .expect("run svrun");
    assert_eq!(run_out.status.code(), Some(i32::from(exit_code::OK)));
    let run_stdout = String::from_utf8(run_out.stdout).expect("utf8");
    assert!(run_stdout.contains("\"schema\":\"svrun.run/1\""));
    assert!(vcd_path.is_file());

    // 2. `svrun inspect` over VCD
    let insp_out = Command::new(bin)
        .args([
            "inspect",
            "--vcd",
            vcd_path.to_str().expect("utf8"),
            "--scope",
            "m3_pipe.*",
            "--time",
            "20",
            "--json",
        ])
        .output()
        .expect("run inspect");
    assert_eq!(insp_out.status.code(), Some(i32::from(exit_code::OK)));
    let insp_stdout = String::from_utf8(insp_out.stdout).expect("utf8");
    assert!(insp_stdout.contains("\"schema\":\"svrun.evidence/1\""));
    assert!(insp_stdout.contains("\"kind\":\"inspect_state\""));

    // 3. `svrun cone` over live SV with `--what-if`
    let cone_out = Command::new(bin)
        .args([
            "cone",
            sv_path.to_str().expect("utf8"),
            "--signal",
            "m3_pipe.out_bus",
            "--time",
            "20",
            "--what-if",
            "m3_pipe.uninit_src=4'd3",
            "--what-if-ticks",
            "15",
            "--json",
        ])
        .output()
        .expect("run cone");
    assert_eq!(cone_out.status.code(), Some(i32::from(exit_code::OK)));
    let cone_stdout = String::from_utf8(cone_out.stdout).expect("utf8");
    assert!(cone_stdout.contains("\"kind\":\"active_driver_cone\""));
    assert!(cone_stdout.contains("\"under_ai\":true"));

    // 4. `svrun x-origin` over live SV OOB array read
    let xo_out = Command::new(bin)
        .args([
            "x-origin",
            oob_path.to_str().expect("utf8"),
            "--signal",
            "m3_oob.dout",
            "--time",
            "10",
            "--json",
        ])
        .output()
        .expect("run x-origin");
    assert_eq!(xo_out.status.code(), Some(i32::from(exit_code::OK)));
    let xo_stdout = String::from_utf8(xo_out.stdout).expect("utf8");
    assert!(xo_stdout.contains("\"kind\":\"find_x_origin\""));
    assert!(xo_stdout.contains("\"injection_kind\":\"x_index\""));

    // 5. `svrun wave-window`
    let win_out = Command::new(bin)
        .args([
            "wave-window",
            "--vcd",
            vcd_path.to_str().expect("utf8"),
            "--signals",
            "m3_pipe.clk,m3_pipe.stg1",
            "--t-start",
            "0",
            "--t-end",
            "20",
            "--clock",
            "m3_pipe.clk",
            "--json",
        ])
        .output()
        .expect("run wave-window");
    assert_eq!(win_out.status.code(), Some(i32::from(exit_code::OK)));
    let win_stdout = String::from_utf8(win_out.stdout).expect("utf8");
    assert!(win_stdout.contains("\"kind\":\"query_wave_window\""));

    // 6. `svrun diff-traces`
    let ref_vcd = ws.write(
        "ref.vcd",
        "$timescale 1ns $end\n$scope module ref_top $end\n$var reg 4 ! out_bus $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#20\nb0000 !\n",
    );
    let diff_out = Command::new(bin)
        .args([
            "diff-traces",
            "--ref-vcd",
            ref_vcd.to_str().expect("utf8"),
            "--dut-vcd",
            vcd_path.to_str().expect("utf8"),
            "--port",
            "ref_top.out_bus=m3_pipe.stg1:2state",
            "--no-auto-match",
            "--json",
        ])
        .output()
        .expect("run diff-traces");
    assert_eq!(diff_out.status.code(), Some(i32::from(exit_code::OK)));
    let diff_stdout = String::from_utf8(diff_out.stdout).expect("utf8");
    assert!(diff_stdout.contains("\"kind\":\"diff_traces\""));
    assert!(diff_stdout.contains("\"t_div\":5"));
    assert!(diff_stdout.contains("\"x_guard_violated\":true"));

    // 7. `svrun diagnose` missing companion returns exit_code::USAGE (2) and svrun.error/1 with --json
    let diag_missing = Command::new(bin)
        .env("SVRUN_AI_BIN", ws.path("missing-svrun-ai"))
        .args(["diagnose", "--json"])
        .output()
        .expect("run diagnose missing");
    assert_eq!(
        diag_missing.status.code(),
        Some(i32::from(exit_code::USAGE))
    );
    let diag_stdout = String::from_utf8(diag_missing.stdout).expect("utf8");
    assert!(diag_stdout.contains("\"schema\":\"svrun.error/1\""));

    // 8. `svrun diagnose` delegates to SVRUN_AI_BIN and forwards exit code + args
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mock_ai = ws.write("mock-svrun-ai.sh", "#!/bin/sh\necho \"MOCK:$*\"\nexit 7\n");
        let mut perms = std::fs::metadata(&mock_ai).expect("meta").permissions();
        perms.set_mode(0o755);
        std::fs::set_permissions(&mock_ai, perms).expect("chmod");

        let diag_ok = Command::new(bin)
            .env("SVRUN_AI_BIN", &mock_ai)
            .args(["diagnose", "pipe.sv", "--signal", "m3_pipe.out_bus"])
            .output()
            .expect("run diagnose mock");
        assert_eq!(diag_ok.status.code(), Some(7));
        let out_str = String::from_utf8(diag_ok.stdout).expect("utf8");
        assert_eq!(
            out_str.trim(),
            "MOCK:diagnose pipe.sv --signal m3_pipe.out_bus"
        );
    }
}

#[cfg(not(feature = "fst"))]
#[test]
fn cli_fst_evidence_subcommand_rejected_without_fst_feature() {
    let ws = TempWorkspace::new("no_fst");
    let dummy_fst = ws.path("dummy.fst");
    let bin = env!("CARGO_BIN_EXE_svrun");
    let out = Command::new(bin)
        .args([
            "inspect",
            "--fst",
            dummy_fst.to_str().expect("utf8"),
            "--json",
        ])
        .output()
        .expect("run inspect --fst");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::USAGE)));
    let stdout = String::from_utf8(out.stdout).expect("utf8");
    assert!(stdout.contains("\"schema\":\"svrun.error/1\""));
}

#[cfg(feature = "fst")]
#[test]
fn cli_fst_evidence_subcommands_round_trip() {
    let ws = TempWorkspace::new("fst");
    let sv_path = ws.write("pipe.sv", pipe_design_sv());
    let fst_path = ws.path("trace.fst");
    let bin = env!("CARGO_BIN_EXE_svrun");

    let run_out = Command::new(bin)
        .args([
            sv_path.to_str().expect("utf8"),
            "--fst",
            fst_path.to_str().expect("utf8"),
            "--json",
        ])
        .output()
        .expect("run svrun --fst");
    assert_eq!(run_out.status.code(), Some(i32::from(exit_code::OK)));
    assert!(fst_path.is_file());

    let insp_out = Command::new(bin)
        .args([
            "inspect",
            "--fst",
            fst_path.to_str().expect("utf8"),
            "--scope",
            "m3_pipe.*",
            "--time",
            "20",
            "--json",
        ])
        .output()
        .expect("inspect --fst");
    assert_eq!(insp_out.status.code(), Some(i32::from(exit_code::OK)));
    let stdout = String::from_utf8(insp_out.stdout).expect("utf8");
    assert!(stdout.contains("\"schema\":\"svrun.evidence/1\""));
    assert!(stdout.contains("m3_pipe.stg1"));
}

#[cfg(feature = "mcp")]
#[test]
fn mcp_evidence_tools_end_to_end_and_error_paths() {
    use serde_json::{json, Value};
    use std::io::Write;
    use std::process::Stdio;

    let ws = TempWorkspace::new("mcp");
    let ref_vcd = ws.write(
        "ref.vcd",
        "$timescale 1ns $end\n$scope module ref_top $end\n$var reg 4 ! out_bus $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#20\nb0000 !\n",
    );

    let bin = env!("CARGO_BIN_EXE_svrun");
    let mut child = Command::new(bin)
        .arg("mcp")
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .expect("spawn svrun mcp");

    let requests = vec![
        json!({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}),
        json!({"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {
            "name": "session_open",
            "arguments": {"source": pipe_design_sv(), "source_name": "rtl/mcp_pipe.sv"}
        }}),
        json!({"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {
            "name": "sim_run",
            "arguments": {"session_id": "s1", "max_time": 20}
        }}),
        json!({"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {
            "name": "inspect_state",
            "arguments": {"session_id": "s1", "scope_or_glob": "m3_pipe.*", "time": 20}
        }}),
        json!({"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {
            "name": "active_driver_cone",
            "arguments": {
                "session_id": "s1",
                "signal": "m3_pipe.out_bus",
                "time": 20,
                "max_depth": 6,
                "what_if": {
                    "ticks": 15,
                    "forces": [{"path": "m3_pipe.uninit_src", "value": "4'd3"}]
                },
                "sync_ui": true
            }
        }}),
        json!({"jsonrpc": "2.0", "id": 6, "method": "tools/call", "params": {
            "name": "ui_snapshot",
            "arguments": {}
        }}),
        json!({"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {
            "name": "find_x_origin",
            "arguments": {"session_id": "s1", "signal": "m3_pipe.out_bus", "time": 20}
        }}),
        json!({"jsonrpc": "2.0", "id": 8, "method": "tools/call", "params": {
            "name": "query_wave_window",
            "arguments": {
                "session_id": "s1",
                "signals": ["m3_pipe.clk", "m3_pipe.stg1"],
                "t_start": 0,
                "t_end": 20,
                "options": {"clock_signal": "m3_pipe.clk", "stall_min_cycles": 1}
            }
        }}),
        json!({"jsonrpc": "2.0", "id": 9, "method": "tools/call", "params": {
            "name": "diff_traces",
            "arguments": {
                "ref_vcd_path": ref_vcd.to_str().expect("utf8"),
                "dut_session_id": "s1",
                "mapping": {
                    "ports": [{
                        "ref_signal": "ref_top.out_bus",
                        "dut_signal": "m3_pipe.stg1",
                        "is_two_state_ref": true
                    }],
                    "auto_match_by_name": false
                }
            }
        }}),
        // Error check: specifying both session_id and vcd_path
        json!({"jsonrpc": "2.0", "id": 10, "method": "tools/call", "params": {
            "name": "inspect_state",
            "arguments": {"session_id": "s1", "vcd_path": ref_vcd.to_str().expect("utf8")}
        }}),
        // Error check: what_if with vcd_path
        json!({"jsonrpc": "2.0", "id": 11, "method": "tools/call", "params": {
            "name": "active_driver_cone",
            "arguments": {
                "vcd_path": ref_vcd.to_str().expect("utf8"),
                "signal": "ref_top.out_bus",
                "what_if": {"forces": [{"path": "ref_top.out_bus", "value": "4'd1"}]}
            }
        }}),
        // Verify baseline session was NOT tainted by what_if!
        json!({"jsonrpc": "2.0", "id": 12, "method": "tools/call", "params": {
            "name": "session_status",
            "arguments": {"session_id": "s1"}
        }}),
    ];

    {
        let stdin = child.stdin.as_mut().expect("stdin");
        for req in &requests {
            writeln!(stdin, "{req}").expect("write req");
        }
    }

    let output = child.wait_with_output().expect("wait mcp");
    assert!(output.status.success());
    let replies: Vec<Value> = String::from_utf8(output.stdout)
        .expect("utf8")
        .lines()
        .map(|l| serde_json::from_str(l).expect("json"))
        .collect();
    assert_eq!(replies.len(), 12);

    for idx in [3usize, 4, 6, 7, 8] {
        let res = &replies[idx]["result"];
        assert_eq!(
            res["isError"], false,
            "unexpected error at reply {idx}: {res}"
        );
        let sc = &res["structuredContent"];
        assert_eq!(sc["schema"], "svrun.evidence/1");
        let text = res["content"][0]["text"].as_str().expect("text");
        let est = sc["token_estimate"].as_u64().expect("token_estimate") as usize;
        assert_eq!(est, text.len().div_ceil(4));
    }

    // active_driver_cone synced UI
    assert_eq!(
        replies[5]["result"]["structuredContent"]["active_panel"],
        "cone"
    );
    assert_ne!(
        replies[5]["result"]["structuredContent"]["highlighted_cone"]
            .as_array()
            .expect("cone")
            .len(),
        0
    );

    // find_x_origin found uninit_src
    assert_eq!(
        replies[6]["result"]["structuredContent"]["payload"]["origin_signal"],
        "m3_pipe.uninit_src"
    );

    // diff_traces caught X-guard violation at T_div=5
    assert_eq!(
        replies[8]["result"]["structuredContent"]["payload"]["t_div"],
        5
    );
    assert_eq!(
        replies[8]["result"]["structuredContent"]["payload"]["x_guard_violations"][0]["dut_signal"],
        "m3_pipe.stg1"
    );

    // Error replies carry svrun.error/1
    assert_eq!(replies[9]["result"]["isError"], true);
    assert_eq!(
        replies[9]["result"]["structuredContent"]["schema"],
        "svrun.error/1"
    );
    assert_eq!(replies[10]["result"]["isError"], true);

    // Baseline session remains untainted (under_ai=false, time=20)
    assert_eq!(
        replies[11]["result"]["structuredContent"]["status"]["under_ai"],
        false
    );
    assert_eq!(
        replies[11]["result"]["structuredContent"]["status"]["time"],
        20
    );
}

#[test]
fn z_to_x_tristate_contention_find_x_origin_regression() {
    let cont_z2x_sv = r"module top;
  logic en_a = 1'b0;
  logic en_b = 1'b0;
  logic [3:0] a_data = 4'hA;
  logic [3:0] b_data = 4'h5;
  wire [3:0] bus;

  assign bus = en_a ? a_data : 4'bz;
  assign bus = en_b ? b_data : 4'bz;

  initial begin
    #10;
    en_a = 1'b1;
    en_b = 1'b1;
    #10 $finish;
  end
endmodule
";
    let opts = SimOptions::from_source("rtl/cont_z2x.sv", cont_z2x_sv, 25).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile cont_z2x");
    let _ = sim.run_until(20).expect("run cont_z2x");

    let xo = sim.find_x_origin("top.bus", Some(15));
    verify_packet_budget(&xo, EvidenceKind::FindXOrigin);
    if let EvidencePayload::FindXOrigin(p) = &xo.payload {
        assert!(p.found);
        assert_eq!(p.origin_signal.as_deref(), Some("top.bus"));
        assert_eq!(p.origin_time, Some(10));
        assert_eq!(p.origin_value.as_deref(), Some("4'bxxxx"));
        assert_eq!(p.injection_kind.as_deref(), Some("tristate_contention"));
        let proc_name = p.origin_process.as_deref().expect("merged origin_process");
        assert!(
            proc_name.contains("top.assign#0") && proc_name.contains("top.assign#1"),
            "expected merged drivers in origin_process, got: {proc_name}"
        );
        assert_eq!(
            p.origin_branches.len(),
            2,
            "expected both ternary branches in origin_branches: {:?}",
            p.origin_branches
        );
    } else {
        panic!("expected FindXOrigin payload");
    }

    // Also verify via CLI `svrun x-origin`.
    let ws = TempWorkspace::new("cont_z2x");
    let sv_path = ws.write("cont_z2x.sv", cont_z2x_sv);
    let bin = env!("CARGO_BIN_EXE_svrun");
    let cli_out = Command::new(bin)
        .args([
            "x-origin",
            sv_path.to_str().expect("utf8"),
            "--signal",
            "top.bus",
            "--time",
            "15",
            "--json",
        ])
        .output()
        .expect("run svrun x-origin");
    assert_eq!(cli_out.status.code(), Some(i32::from(exit_code::OK)));
    let stdout = String::from_utf8(cli_out.stdout).expect("utf8");
    assert!(stdout.contains("\"origin_time\":10"));
    assert!(stdout.contains("\"origin_value\":\"4'bxxxx\""));
    assert!(stdout.contains("\"injection_kind\":\"tristate_contention\""));
}

#[cfg(feature = "mcp")]
#[test]
fn mcp_inspect_state_control_chars_token_estimate_matches_serialized_text() {
    use serde_json::{json, Value};
    use std::io::Write;
    use std::process::Stdio;

    let ws = TempWorkspace::new("mcp_ctrl");
    let vcd_path = ws.write(
        "ctrl.vcd",
        "$timescale 1ns $end\n$scope module top $end\n$var reg 4 ! q $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n",
    );

    let bin = env!("CARGO_BIN_EXE_svrun");
    let mut child = Command::new(bin)
        .arg("mcp")
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .expect("spawn svrun mcp");

    let requests = vec![
        json!({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}}),
        json!({"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {
            "name": "inspect_state",
            "arguments": {
                "vcd_path": vcd_path.to_str().expect("utf8"),
                "scope_or_glob": "a\x08b\x0cc"
            }
        }}),
    ];

    {
        let stdin = child.stdin.as_mut().expect("stdin");
        for req in &requests {
            writeln!(stdin, "{req}").expect("write req");
        }
    }

    let output = child.wait_with_output().expect("wait mcp");
    assert!(output.status.success());
    let replies: Vec<Value> = String::from_utf8(output.stdout)
        .expect("utf8")
        .lines()
        .map(|l| serde_json::from_str(l).expect("json"))
        .collect();
    assert_eq!(replies.len(), 2);

    let res = &replies[1]["result"];
    assert_eq!(res["isError"], false);
    let sc = &res["structuredContent"];
    let text = res["content"][0]["text"].as_str().expect("text");
    let est = sc["token_estimate"].as_u64().expect("token_estimate") as usize;
    assert_eq!(
        est,
        text.len().div_ceil(4),
        "token_estimate ({est}) must match serialized content[0].text len ({}) / 4",
        text.len()
    );
    assert!(text.contains("\\b") && text.contains("\\f"));
}
