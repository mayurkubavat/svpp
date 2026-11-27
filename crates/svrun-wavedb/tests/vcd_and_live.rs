//! Integration tests for pure-Rust VCD ingestion, live attribution, all 5 Evidence Packet
//! seams, and deterministic token-budget compaction.

use std::collections::BTreeMap;

use svrun_wavedb::{
    diff_traces, BranchKind, BranchOutcome, BurstSpec, DriverAttribution, EvidenceKind,
    EvidencePayload, FsmSpec, PortMapping, SourceLoc, StallCondSpec, StaticDriver, TraceMapping,
    WaveBit4, WaveDb, WaveSignalSpec, WaveValue, WhatIfSignalDiff, WhatIfSummary,
    WindowQueryOptions, XInjectionKind, EVIDENCE_SCHEMA_V1,
};

fn assert_packet_invariants(pkt: &svrun_wavedb::EvidencePacket) {
    assert_eq!(pkt.schema, EVIDENCE_SCHEMA_V1);
    let json = pkt.to_json();
    assert_eq!(pkt.token_estimate, json.len().div_ceil(4));
    assert!(
        pkt.token_estimate <= pkt.max_tokens.max(128),
        "token_estimate {} exceeded max_tokens {} for {:?}: {}",
        pkt.token_estimate,
        pkt.max_tokens,
        pkt.kind,
        json
    );
}

#[test]
fn seam1_inspect_state_from_vcd_flags_xz_and_forced() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$scope module u_dut $end
$var wire 1 ! clk $end
$var logic 8 # data $end
$var wire 4 $ tri_bus $end
$upscope $end
$upscope $end
$enddefinitions $end
$dumpvars
0!
b0010_xxxx #
bzzzz $
$end
#10
1!
b10100101 #
#20
0!
b00xx1100 #
";
    let clean_vcd = vcd.replace("b0010_xxxx #", "b0010xxxx #");
    let mut db = WaveDb::from_vcd_str(&clean_vcd).unwrap();

    // Mark a forced sample at t=20 on a live signal in the same scope.
    let ovr = db
        .add_signal(WaveSignalSpec::new("top.u_dut.override_sig", 4))
        .unwrap();
    db.record_sample(
        ovr,
        20,
        0,
        WaveValue::from_u64(4, false, 0x9).with_forced(true),
    )
    .unwrap();

    let pkt = db.inspect_state("top.u_dut.*", 20, 16);
    assert_packet_invariants(&pkt);
    assert_eq!(pkt.kind, EvidenceKind::InspectState);
    assert_eq!(pkt.status, "ok");

    let EvidencePayload::InspectState(p) = &pkt.payload else {
        panic!("expected InspectState payload");
    };
    assert_eq!(p.total_matched, 4);
    assert_eq!(p.returned, 4);
    assert_eq!(p.x_count, 1);
    assert_eq!(p.z_count, 1);
    assert_eq!(p.forced_count, 1);

    let data_entry = p
        .signals
        .iter()
        .find(|s| s.path == "top.u_dut.data")
        .unwrap();
    assert!(data_entry.has_x);
    assert!(!data_entry.has_z);
    assert_eq!(data_entry.xz_bit_count, 2);
    assert_eq!(data_entry.xz_bits, vec![4, 5]);

    // Missing query returns not_found with did_you_mean hint.
    let miss = db.inspect_state("top.u_dut.dat", 20, 16);
    assert_packet_invariants(&miss);
    assert_eq!(miss.status, "not_found");
    assert!(miss.warnings[0].contains("top.u_dut.data"));
}

#[test]
fn seam2_active_driver_cone_dynamic_and_static_fallback_plus_what_if() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/pipe.sv");

    let din = db.add_signal(WaveSignalSpec::new("top.din", 8)).unwrap();
    let en = db.add_signal(WaveSignalSpec::new("top.en", 1)).unwrap();
    let mid = db.add_signal(WaveSignalSpec::new("top.mid", 8)).unwrap();
    let q = db.add_signal(WaveSignalSpec::new("top.q", 8)).unwrap();

    db.record_sample(din, 10, 0, WaveValue::all_x(8, false))
        .unwrap();
    db.record_sample(en, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(mid, 10, 1, WaveValue::all_x(8, false))
        .unwrap();
    db.record_sample(q, 20, 0, WaveValue::all_x(8, false))
        .unwrap();

    db.record_attribution(DriverAttribution {
        time: 20,
        delta: 0,
        signal: q,
        process: "always_ff_q".to_string(),
        stmt_id: Some(42),
        loc: Some(SourceLoc {
            file: f,
            line: 88,
            column: 9,
            expansion: None,
        }),
        branches: vec![BranchOutcome {
            loc: SourceLoc {
                file: f,
                line: 87,
                column: 5,
                expansion: None,
            },
            kind: BranchKind::If,
            condition: "en == 1'b1".to_string(),
            evaluated: "1'b1".to_string(),
            taken: true,
        }],
        reads: vec![mid, en],
        x_injection: Some(XInjectionKind::UpstreamX),
    })
    .unwrap();

    // Static fallback on `mid` (simulates VCD/FST + static IR without dynamic write event)
    db.add_static_driver(
        mid,
        StaticDriver {
            process: "assign_mid".to_string(),
            loc: Some(SourceLoc {
                file: f,
                line: 30,
                column: 3,
                expansion: None,
            }),
            reads: vec![din],
            condition_hint: Some("bypass ? din : 8'h00".to_string()),
        },
    )
    .unwrap();

    let what_if = WhatIfSummary {
        under_ai: true,
        start_time: 20,
        end_time: 40,
        stop_reason: "completed".to_string(),
        stdout_delta: "q stabilized to 8'h5a".to_string(),
        changed_signals: vec![WhatIfSignalDiff {
            path: "top.q".to_string(),
            before: "8'hxx".to_string(),
            after: "8'h5a".to_string(),
            has_x: false,
            has_z: false,
        }],
    };

    let pkt = db.active_driver_cone("top.q", 25, 4, Some(&what_if));
    assert_packet_invariants(&pkt);
    assert_eq!(pkt.kind, EvidenceKind::ActiveDriverCone);
    assert_eq!(pkt.status, "ok");

    let EvidencePayload::ActiveDriverCone(p) = &pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert_eq!(p.chain[0].path, "top.q");
    assert_eq!(p.chain[0].source, "dynamic");
    assert_eq!(p.chain[0].loc.as_deref(), Some("rtl/pipe.sv:88"));
    assert_eq!(p.chain[0].branches[0].condition, "en == 1'b1");
    assert!(p.chain[0].branches[0].taken);

    let mid_node = p.chain.iter().find(|n| n.path == "top.mid").unwrap();
    assert_eq!(mid_node.source, "static_fallback");
    assert_eq!(mid_node.loc.as_deref(), Some("rtl/pipe.sv:30"));

    assert!(p.root_causes.contains(&"top.din".to_string()));
    assert!(p.what_if.as_ref().unwrap().under_ai);
}

#[test]
fn seam3_find_x_origin_tracks_birth_after_known_reset() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/alu.sv");

    let div_zero = db
        .add_signal(WaveSignalSpec::new("top.alu.div0", 1))
        .unwrap();
    let alu_out = db
        .add_signal(WaveSignalSpec::new("top.alu.res", 16))
        .unwrap();
    let wb_reg = db
        .add_signal(WaveSignalSpec::new("top.wb.reg_q", 16))
        .unwrap();

    // Reset to known 0 at t=10
    db.record_sample(div_zero, 10, 0, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(alu_out, 10, 0, WaveValue::from_u64(16, false, 0x1234))
        .unwrap();
    db.record_sample(wb_reg, 10, 0, WaveValue::from_u64(16, false, 0x1234))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 0,
        signal: alu_out,
        process: "always_comb_alu".to_string(),
        stmt_id: Some(10),
        loc: Some(SourceLoc {
            file: f,
            line: 20,
            column: 1,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: Vec::new(),
        x_injection: None,
    })
    .unwrap();

    // Known at t=15
    let known_pkt = db.find_x_origin("top.wb.reg_q", 15);
    assert_packet_invariants(&known_pkt);
    assert_eq!(known_pkt.status, "known_at_time");

    // At t=30, delta=1: div0 triggers ArithmeticOrShiftX on alu_out, which propagates to wb_reg at delta=2.
    db.record_sample(div_zero, 30, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(alu_out, 30, 1, WaveValue::all_x(16, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 30,
        delta: 1,
        signal: alu_out,
        process: "always_comb_alu".to_string(),
        stmt_id: Some(77),
        loc: Some(SourceLoc {
            file: f,
            line: 55,
            column: 13,
            expansion: None,
        }),
        branches: vec![BranchOutcome {
            loc: SourceLoc {
                file: f,
                line: 54,
                column: 9,
                expansion: None,
            },
            kind: BranchKind::Case,
            condition: "op == OP_DIV".to_string(),
            evaluated: "1'b1".to_string(),
            taken: true,
        }],
        reads: vec![div_zero],
        x_injection: Some(XInjectionKind::ArithmeticOrShiftX),
    })
    .unwrap();

    db.record_sample(wb_reg, 30, 2, WaveValue::all_x(16, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 30,
        delta: 2,
        signal: wb_reg,
        process: "always_ff_wb".to_string(),
        stmt_id: Some(90),
        loc: Some(SourceLoc {
            file: f,
            line: 92,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![alu_out],
        x_injection: Some(XInjectionKind::UpstreamX),
    })
    .unwrap();

    // Even queried much later at t=80, find_x_origin must trace back to t=30 delta=1 on alu_out.
    let pkt = db.find_x_origin("top.wb.reg_q", 80);
    assert_packet_invariants(&pkt);
    assert_eq!(pkt.status, "ok");

    let EvidencePayload::FindXOrigin(p) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(p.found);
    assert_eq!(p.origin_signal.as_deref(), Some("top.alu.res"));
    assert_eq!(p.origin_time, Some(30));
    assert_eq!(p.origin_delta, Some(1));
    assert_eq!(p.injection_kind.as_deref(), Some("arithmetic_or_shift_x"));
    assert_eq!(p.origin_loc.as_deref(), Some("rtl/alu.sv:55"));
    assert_eq!(p.origin_stmt_id, Some(77));
    assert_eq!(p.origin_branches.len(), 1);
    assert_eq!(p.chain.len(), 2);
}

#[test]
fn seam4_query_wave_window_stalls_fsm_and_bursts() {
    let mut db = WaveDb::new();
    let clk = db.add_signal(WaveSignalSpec::new("top.clk", 1)).unwrap();
    let valid = db.add_signal(WaveSignalSpec::new("top.valid", 1)).unwrap();
    let ready = db.add_signal(WaveSignalSpec::new("top.ready", 1)).unwrap();
    let data = db.add_signal(WaveSignalSpec::new("top.data", 8)).unwrap();
    let fsm = db
        .add_signal(WaveSignalSpec::new("top.ctrl_state", 2))
        .unwrap();

    // Clock with period 10 (posedges at 10, 20, 30, 40, 50, 60, 70, 80)
    for step in 0..=8 {
        let t = step * 10;
        if step > 0 {
            db.record_sample(clk, t - 5, 0, WaveValue::zero(1, false))
                .unwrap();
        } else {
            db.record_sample(clk, 0, 0, WaveValue::zero(1, false))
                .unwrap();
        }
        if step > 0 {
            db.record_sample(clk, t, 0, WaveValue::from_u64(1, false, 1))
                .unwrap();
        }
    }

    // FSM: IDLE(0) [0..20], RUN(1) [20..50], WAIT(2) [50..80]
    db.record_sample(fsm, 0, 0, WaveValue::from_u64(2, false, 0))
        .unwrap();
    db.record_sample(fsm, 20, 0, WaveValue::from_u64(2, false, 1))
        .unwrap();
    db.record_sample(fsm, 50, 0, WaveValue::from_u64(2, false, 2))
        .unwrap();

    // Valid=1 across [10..60], Ready=0 across [20..60) -> 4 cycles stall (`valid && !ready`), Ready=1 at 60
    db.record_sample(valid, 0, 0, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(valid, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(valid, 70, 0, WaveValue::zero(1, false))
        .unwrap();

    db.record_sample(ready, 0, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(ready, 20, 0, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(ready, 60, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();

    db.record_sample(data, 0, 0, WaveValue::from_u64(8, false, 0x00))
        .unwrap();
    db.record_sample(data, 10, 0, WaveValue::from_u64(8, false, 0xaa))
        .unwrap();
    db.record_sample(data, 60, 0, WaveValue::from_u64(8, false, 0xbb))
        .unwrap();

    let mut state_names = BTreeMap::new();
    state_names.insert("2'b00".to_string(), "IDLE".to_string());
    state_names.insert("2'b01".to_string(), "RUN".to_string());
    state_names.insert("2'b10".to_string(), "WAIT".to_string());

    let opts = WindowQueryOptions {
        clock_signal: Some("top.clk".to_string()),
        stall_min_cycles: 3,
        stall_conditions: vec![StallCondSpec {
            label: "backpressure".to_string(),
            terms: vec![
                ("top.valid".to_string(), "1'b1".to_string()),
                ("top.ready".to_string(), "1'b0".to_string()),
            ],
            min_cycles: 3,
        }],
        fsm_signals: vec![FsmSpec {
            signal: "top.ctrl_state".to_string(),
            state_names,
        }],
        protocol_bursts: vec![BurstSpec {
            name: "stream".to_string(),
            valid_signal: "top.valid".to_string(),
            ready_signal: Some("top.ready".to_string()),
            data_signals: vec!["top.data".to_string()],
        }],
        ..WindowQueryOptions::default()
    };

    let pkt = db.query_wave_window(&[], 0, 80, &opts);
    assert_packet_invariants(&pkt);
    assert_eq!(pkt.status, "ok");

    let EvidencePayload::QueryWaveWindow(p) = &pkt.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert!(p
        .stall_intervals
        .iter()
        .any(|s| s.kind == "condition_stall" && s.label == "backpressure" && s.cycles == 4));
    assert!(p.stall_intervals.iter().any(|s| s.kind == "stuck_at"));

    assert_eq!(p.fsm_timelines.len(), 1);
    let fsm_tl = &p.fsm_timelines[0];
    assert_eq!(fsm_tl.transitions.len(), 2);
    assert_eq!(fsm_tl.transitions[0].from_state, "IDLE");
    assert_eq!(fsm_tl.transitions[0].to_state, "RUN");
    assert_eq!(fsm_tl.transitions[1].to_state, "WAIT");

    assert_eq!(p.protocol_bursts.len(), 1);
    let b = &p.protocol_bursts[0];
    assert_eq!(b.beats, 2); // t=10 and t=60
    assert_eq!(b.stalled_beats, 4); // t=20, 30, 40, 50
    assert_eq!(b.sample_values, vec!["8'haa", "8'hbb"]);
}

#[test]
fn seam5_diff_traces_pinpoints_t_div_and_x_guard_violation() {
    let mut ref_db = WaveDb::new();
    let mut dut_db = WaveDb::new();
    let f = dut_db.add_file("rtl/bridge.sv");

    let ref_out = ref_db
        .add_signal(WaveSignalSpec::new("sc_top.out_data", 8).with_four_state(false))
        .unwrap();
    let dut_in = dut_db
        .add_signal(WaveSignalSpec::new("sv_top.in_bus", 8))
        .unwrap();
    let dut_out = dut_db
        .add_signal(WaveSignalSpec::new("sv_top.out_data", 8))
        .unwrap();

    // Equivalent at t=0 and t=10
    for &t in &[0u64, 10] {
        let v = WaveValue::from_u64(8, false, t + 1);
        ref_db.record_sample(ref_out, t, 0, v.clone()).unwrap();
        dut_db.record_sample(dut_in, t, 0, v.clone()).unwrap();
        dut_db.record_sample(dut_out, t, 0, v).unwrap();
    }

    // At t=25: SC ref is 0x00, SV DUT drives 8'hxx (triggers both divergence AND SV->SC X-guard!)
    ref_db
        .record_sample(ref_out, 25, 0, WaveValue::zero(8, false))
        .unwrap();
    dut_db
        .record_sample(dut_in, 25, 0, WaveValue::all_x(8, false))
        .unwrap();
    dut_db
        .record_sample(dut_out, 25, 1, WaveValue::all_x(8, false))
        .unwrap();
    dut_db
        .record_attribution(DriverAttribution {
            time: 25,
            delta: 1,
            signal: dut_out,
            process: "always_ff_out".to_string(),
            stmt_id: Some(12),
            loc: Some(SourceLoc {
                file: f,
                line: 64,
                column: 5,
                expansion: None,
            }),
            branches: Vec::new(),
            reads: vec![dut_in],
            x_injection: Some(XInjectionKind::UpstreamX),
        })
        .unwrap();

    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc_top.out_data".to_string(),
            dut_signal: "sv_top.out_data".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        ..TraceMapping::default()
    };

    let pkt = diff_traces(&ref_db, &dut_db, &mapping);
    assert_packet_invariants(&pkt);
    assert_eq!(pkt.kind, EvidenceKind::DiffTraces);
    assert_eq!(pkt.status, "ok");

    let EvidencePayload::DiffTraces(p) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert!(!p.equivalent);
    assert_eq!(p.t_div, Some(25));
    assert_eq!(p.x_guard_violations.len(), 1);
    assert_eq!(p.x_guard_violations[0].xz_bit_count, 8);
    assert!(p.divergences[0].x_guard_violated);
    assert_ne!(p.local_causal_cone.len(), 0);
    assert_eq!(
        p.x_origin_summary
            .as_ref()
            .unwrap()
            .origin_signal
            .as_deref(),
        Some("sv_top.in_bus")
    );
}

#[test]
fn edge_cases_sv_literals_files_slot_x_kinds_auto_fsm_and_extreme_budget() {
    use svrun_wavedb::{closest_matches, WaveVarKind};

    // SV literal parsing edge cases
    assert_eq!(
        WaveValue::parse_sv_literal("8'hAx").unwrap().format_bin(),
        "1010xxxx"
    );
    assert_eq!(
        WaveValue::parse_sv_literal("8'hx5").unwrap().format_bin(),
        "xxxx0101"
    );
    assert!(WaveValue::parse_sv_literal("4'sb1010").unwrap().is_signed());
    assert!(WaveValue::parse_sv_literal("'z").unwrap().has_z());
    assert!(WaveValue::parse_sv_literal("not_a_literal").is_none());

    // set_files_with_unknown_slot + resolve_loc
    let mut db = WaveDb::new();
    db.set_files_with_unknown_slot(vec![
        "<unknown>".to_string(),
        "rtl/top.sv".to_string(),
        "rtl/sub.sv".to_string(),
    ]);
    assert_eq!(
        db.resolve_loc(SourceLoc {
            file: 1,
            line: 12,
            column: 1,
            expansion: None
        })
        .as_deref(),
        Some("rtl/top.sv:12")
    );
    assert_eq!(db.resolve_loc(SourceLoc::UNKNOWN), None);

    // Undriven Z net (was known 0, then released to Z at t=5), ForceX, and t=0 Uninit
    let net_z = db
        .add_signal(
            WaveSignalSpec::new("top.tri_net", 4)
                .with_is_net(true)
                .with_init(WaveValue::zero(4, false)),
        )
        .unwrap();
    db.record_sample(net_z, 5, 0, WaveValue::all_z(4, false))
        .unwrap();
    let xo_z = db.find_x_origin("top.tri_net", 5);
    assert_packet_invariants(&xo_z);
    if let EvidencePayload::FindXOrigin(p) = &xo_z.payload {
        assert_eq!(p.injection_kind.as_deref(), Some("undriven_z"));
        assert_eq!(p.origin_time, Some(5));
    }

    let forced_sig = db
        .add_signal(
            WaveSignalSpec::new("top.forced_bus", 4)
                .with_kind(WaveVarKind::Logic)
                .with_init(WaveValue::zero(4, false)),
        )
        .unwrap();
    db.record_sample(
        forced_sig,
        12,
        0,
        WaveValue::all_x(4, false).with_forced(true),
    )
    .unwrap();
    let xo_f = db.find_x_origin("top.forced_bus", 12);
    assert_packet_invariants(&xo_f);
    if let EvidencePayload::FindXOrigin(p) = &xo_f.payload {
        assert_eq!(p.injection_kind.as_deref(), Some("force_x"));
    }

    let _uninit_sig = db
        .add_signal(WaveSignalSpec::new("top.uninit_r", 4))
        .unwrap();
    let xo_u = db.find_x_origin("top.uninit_r", 0);
    assert_packet_invariants(&xo_u);
    if let EvidencePayload::FindXOrigin(p) = &xo_u.payload {
        assert_eq!(p.injection_kind.as_deref(), Some("uninit"));
    }

    // Auto-detect FSM (`*fsm*` <= 16b, >= 2 transitions)
    let auto_fsm = db
        .add_signal(WaveSignalSpec::new("top.u0.rx_fsm", 3))
        .unwrap();
    db.record_sample(auto_fsm, 0, 0, WaveValue::from_u64(3, false, 0))
        .unwrap();
    db.record_sample(auto_fsm, 10, 0, WaveValue::from_u64(3, false, 1))
        .unwrap();
    db.record_sample(auto_fsm, 20, 0, WaveValue::from_u64(3, false, 2))
        .unwrap();
    let win = db.query_wave_window(
        &["top.u0.*".to_string()],
        0,
        30,
        &WindowQueryOptions::default(),
    );
    assert_packet_invariants(&win);
    if let EvidencePayload::QueryWaveWindow(p) = &win.payload {
        assert_eq!(p.fsm_timelines.len(), 1);
    }

    // Tight 200-token compaction across query_wave_window and inspect_state
    let win_tight = db.query_wave_window(
        &["top.u0.*".to_string()],
        0,
        30,
        &WindowQueryOptions {
            max_tokens: 200,
            ..WindowQueryOptions::default()
        },
    );
    assert_packet_invariants(&win_tight);
    assert!(win_tight.truncated);

    let tight = db.inspect_state_with_budget("top.*", 15, 50, 200);
    assert_packet_invariants(&tight);
    assert!(tight.truncated);

    // Closest match helper (suffix match and hierarchical typo)
    let suffix_matches = closest_matches("rx_fsm", ["top.u0.rx_fsm", "top.tri_net"], 2);
    assert_eq!(suffix_matches[0], "top.u0.rx_fsm");
    let typo_matches = closest_matches("top.u0.rx_fs", ["top.u0.rx_fsm", "top.tri_net"], 2);
    assert_eq!(typo_matches[0], "top.u0.rx_fsm");
}

#[test]
fn token_budgeter_compacts_500_signal_burst_deterministically() {
    let mut db = WaveDb::new().with_max_tokens(500);
    for i in 0..500 {
        let sig = db
            .add_signal(WaveSignalSpec::new(format!("top.big.sig_{i:03}"), 64))
            .unwrap();
        let val = if i == 420 {
            WaveValue::filled(64, false, WaveBit4::X)
        } else {
            WaveValue::from_u64(64, false, i as u64)
        };
        db.record_sample(sig, 10, 0, val).unwrap();
    }

    let pkt1 = db.inspect_state("top.big.*", 10, 500);
    let pkt2 = db.inspect_state("top.big.*", 10, 500);
    assert_packet_invariants(&pkt1);
    assert!(pkt1.truncated);
    assert_eq!(pkt1.to_json(), pkt2.to_json());

    let EvidencePayload::InspectState(p) = &pkt1.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(p.total_matched, 500);
    // Stage 2 compaction prioritizes X-carrying signals so sig_420 survives!
    assert!(p.signals.iter().any(|s| s.path == "top.big.sig_420"));
}

#[test]
fn regression_issue1_find_x_origin_same_timestamp_delta_causality() {
    // Case A: a@(20,0)=X, b@(20,1)=X (reads a), a@(20,2)=0 -> origin MUST be top.a
    let mut db_a = WaveDb::new();
    let a = db_a.add_signal(WaveSignalSpec::new("top.a", 4)).unwrap();
    let b = db_a.add_signal(WaveSignalSpec::new("top.b", 4)).unwrap();
    db_a.record_sample(a, 10, 0, WaveValue::zero(4, false))
        .unwrap();
    db_a.record_sample(b, 10, 0, WaveValue::zero(4, false))
        .unwrap();
    db_a.record_sample(a, 20, 0, WaveValue::all_x(4, false))
        .unwrap();
    db_a.record_attribution(DriverAttribution {
        time: 20,
        delta: 0,
        signal: a,
        process: "proc_a".to_string(),
        stmt_id: Some(1),
        loc: None,
        branches: Vec::new(),
        reads: Vec::new(),
        x_injection: Some(XInjectionKind::ExplicitXLiteral),
    })
    .unwrap();
    db_a.record_sample(b, 20, 1, WaveValue::all_x(4, false))
        .unwrap();
    db_a.record_attribution(DriverAttribution {
        time: 20,
        delta: 1,
        signal: b,
        process: "proc_b".to_string(),
        stmt_id: Some(2),
        loc: None,
        branches: Vec::new(),
        reads: vec![a],
        x_injection: Some(XInjectionKind::UpstreamX),
    })
    .unwrap();
    db_a.record_sample(a, 20, 2, WaveValue::zero(4, false))
        .unwrap();

    let pkt_a = db_a.find_x_origin("top.b", 20);
    assert_packet_invariants(&pkt_a);
    let EvidencePayload::FindXOrigin(pa) = &pkt_a.payload else {
        panic!("expected FindXOrigin");
    };
    assert_eq!(pa.origin_signal.as_deref(), Some("top.a"));
    assert_eq!(pa.origin_time, Some(20));
    assert_eq!(pa.origin_delta, Some(0));

    // Case B: b@(20,0)=X (reads a while a is still 0), a@(20,1)=X -> origin MUST be top.b
    let mut db_b = WaveDb::new();
    let a2 = db_b.add_signal(WaveSignalSpec::new("top.a", 4)).unwrap();
    let b2 = db_b.add_signal(WaveSignalSpec::new("top.b", 4)).unwrap();
    db_b.record_sample(a2, 10, 0, WaveValue::zero(4, false))
        .unwrap();
    db_b.record_sample(b2, 10, 0, WaveValue::zero(4, false))
        .unwrap();
    db_b.record_sample(b2, 20, 0, WaveValue::all_x(4, false))
        .unwrap();
    db_b.record_attribution(DriverAttribution {
        time: 20,
        delta: 0,
        signal: b2,
        process: "proc_b".to_string(),
        stmt_id: Some(3),
        loc: None,
        branches: Vec::new(),
        reads: vec![a2],
        x_injection: Some(XInjectionKind::ExplicitXLiteral),
    })
    .unwrap();
    db_b.record_sample(a2, 20, 1, WaveValue::all_x(4, false))
        .unwrap();
    db_b.record_attribution(DriverAttribution {
        time: 20,
        delta: 1,
        signal: a2,
        process: "proc_a".to_string(),
        stmt_id: Some(4),
        loc: None,
        branches: Vec::new(),
        reads: Vec::new(),
        x_injection: Some(XInjectionKind::ExplicitXLiteral),
    })
    .unwrap();

    let pkt_b = db_b.find_x_origin("top.b", 20);
    assert_packet_invariants(&pkt_b);
    let EvidencePayload::FindXOrigin(pb) = &pkt_b.payload else {
        panic!("expected FindXOrigin");
    };
    assert_eq!(pb.origin_signal.as_deref(), Some("top.b"));
    assert_eq!(pb.origin_time, Some(20));
    assert_eq!(pb.origin_delta, Some(0));
}

#[test]
fn regression_issue3_string_and_event_signals_in_window_and_diff() {
    use svrun_wavedb::WaveVarKind;

    let mut db = WaveDb::new();
    let msg = db
        .add_signal(WaveSignalSpec::new("top.msg", 1).with_kind(WaveVarKind::String))
        .unwrap();
    let ev = db
        .add_signal(WaveSignalSpec::new("top.ev", 1).with_kind(WaveVarKind::Event))
        .unwrap();

    db.record_string_sample(msg, 0, 0, "IDLE".to_string())
        .unwrap();
    db.record_string_sample(msg, 2, 0, "RUN".to_string())
        .unwrap();
    db.record_string_sample(msg, 4, 0, "ERR".to_string())
        .unwrap();

    db.record_sample(ev, 1, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(ev, 3, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(ev, 5, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();

    let win = db.query_wave_window(
        &["top.*".to_string()],
        0,
        5,
        &WindowQueryOptions {
            stall_min_cycles: 3,
            ..WindowQueryOptions::default()
        },
    );
    assert_packet_invariants(&win);
    let EvidencePayload::QueryWaveWindow(wp) = &win.payload else {
        panic!("expected QueryWaveWindow");
    };
    let msg_sum = wp.signals.iter().find(|s| s.path == "top.msg").unwrap();
    assert_eq!(msg_sum.transitions, 2);
    assert_eq!(msg_sum.distinct_values, 3);
    assert_eq!(msg_sum.first_value, "IDLE");
    assert_eq!(msg_sum.last_value, "ERR");
    assert!(!msg_sum.has_x);
    assert_eq!(wp.stall_intervals.len(), 0);

    let ev_sum = wp.signals.iter().find(|s| s.path == "top.ev").unwrap();
    assert_eq!(ev_sum.transitions, 3);

    // diff_traces must compare String payloads
    let mut ref_db = WaveDb::new();
    let ref_s = ref_db
        .add_signal(WaveSignalSpec::new("top.s", 1).with_kind(WaveVarKind::String))
        .unwrap();
    ref_db
        .record_string_sample(ref_s, 0, 0, "OK".to_string())
        .unwrap();
    ref_db
        .record_string_sample(ref_s, 10, 0, "OK".to_string())
        .unwrap();

    let mut dut_db = WaveDb::new();
    let dut_s = dut_db
        .add_signal(WaveSignalSpec::new("top.s", 1).with_kind(WaveVarKind::String))
        .unwrap();
    dut_db
        .record_string_sample(dut_s, 0, 0, "OK".to_string())
        .unwrap();
    dut_db
        .record_string_sample(dut_s, 10, 0, "ERR".to_string())
        .unwrap();

    let diff = diff_traces(&ref_db, &dut_db, &TraceMapping::default());
    assert_packet_invariants(&diff);
    let EvidencePayload::DiffTraces(dp) = &diff.payload else {
        panic!("expected DiffTraces");
    };
    assert!(!dp.equivalent);
    assert_eq!(dp.t_div, Some(10));
    assert_eq!(dp.divergences.len(), 1);
    assert_eq!(dp.divergences[0].ref_value, "OK");
    assert_eq!(dp.divergences[0].dut_value, "ERR");
}

#[test]
fn regression_issue4_cyclic_root_causes_and_no_stale_attribution() {
    // Cyclic a <-> b with max_depth = 5 must yield non-empty root_causes
    let mut db = WaveDb::new();
    let a = db.add_signal(WaveSignalSpec::new("top.a", 4)).unwrap();
    let b = db.add_signal(WaveSignalSpec::new("top.b", 4)).unwrap();
    db.record_sample(a, 5, 0, WaveValue::from_u64(4, false, 1))
        .unwrap();
    db.record_sample(b, 5, 0, WaveValue::from_u64(4, false, 2))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 5,
        delta: 0,
        signal: a,
        process: "comb_a".to_string(),
        stmt_id: None,
        loc: None,
        branches: Vec::new(),
        reads: vec![b],
        x_injection: None,
    })
    .unwrap();
    db.record_attribution(DriverAttribution {
        time: 5,
        delta: 0,
        signal: b,
        process: "comb_b".to_string(),
        stmt_id: None,
        loc: None,
        branches: Vec::new(),
        reads: vec![a],
        x_injection: None,
    })
    .unwrap();

    let cyc = db.active_driver_cone("top.a", 5, 5, None);
    assert_packet_invariants(&cyc);
    let EvidencePayload::ActiveDriverCone(cp) = &cyc.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert_eq!(cp.chain.len(), 2);
    assert_eq!(cp.root_causes, vec!["top.b".to_string()]);

    // Acyclic diamond DAG preserves exact leaf root_cause
    let mut dag = WaveDb::new();
    let q = dag.add_signal(WaveSignalSpec::new("top.q", 4)).unwrap();
    let d_l = dag.add_signal(WaveSignalSpec::new("top.l", 4)).unwrap();
    let d_r = dag.add_signal(WaveSignalSpec::new("top.r", 4)).unwrap();
    let leaf = dag.add_signal(WaveSignalSpec::new("top.leaf", 4)).unwrap();
    for s in [q, d_l, d_r, leaf] {
        dag.record_sample(s, 1, 0, WaveValue::zero(4, false))
            .unwrap();
    }
    dag.record_attribution(DriverAttribution {
        time: 1,
        delta: 0,
        signal: q,
        process: "p_q".to_string(),
        stmt_id: None,
        loc: None,
        branches: Vec::new(),
        reads: vec![d_l, d_r],
        x_injection: None,
    })
    .unwrap();
    dag.record_attribution(DriverAttribution {
        time: 1,
        delta: 0,
        signal: d_l,
        process: "p_l".to_string(),
        stmt_id: None,
        loc: None,
        branches: Vec::new(),
        reads: vec![leaf],
        x_injection: None,
    })
    .unwrap();
    dag.record_attribution(DriverAttribution {
        time: 1,
        delta: 0,
        signal: d_r,
        process: "p_r".to_string(),
        stmt_id: None,
        loc: None,
        branches: Vec::new(),
        reads: vec![leaf],
        x_injection: None,
    })
    .unwrap();
    let dag_pkt = dag.active_driver_cone("top.q", 1, 5, None);
    let EvidencePayload::ActiveDriverCone(dp) = &dag_pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert_eq!(dp.root_causes, vec!["top.leaf".to_string()]);

    // Stale attribution at t=2 must NOT attach to unattributed forced sample at t=5
    let mut stale_db = WaveDb::new();
    let s = stale_db
        .add_signal(WaveSignalSpec::new("top.s", 4))
        .unwrap();
    stale_db
        .record_sample(s, 2, 0, WaveValue::from_u64(4, false, 3))
        .unwrap();
    stale_db
        .record_attribution(DriverAttribution {
            time: 2,
            delta: 0,
            signal: s,
            process: "old_proc".to_string(),
            stmt_id: Some(10),
            loc: None,
            branches: Vec::new(),
            reads: Vec::new(),
            x_injection: None,
        })
        .unwrap();
    stale_db
        .record_sample(s, 5, 0, WaveValue::from_u64(4, false, 7).with_forced(true))
        .unwrap();
    let stale_pkt = stale_db.active_driver_cone("top.s", 10, 4, None);
    assert_packet_invariants(&stale_pkt);
    let EvidencePayload::ActiveDriverCone(sp) = &stale_pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert_eq!(sp.chain[0].time, 5);
    assert_ne!(sp.chain[0].source, "dynamic");
}

#[test]
fn regression_issue7_stage3_bounds_oversized_caller_query_and_target_strings() {
    let mut db = WaveDb::new();
    let sig = db.add_signal(WaveSignalSpec::new("top.sig", 8)).unwrap();
    db.record_sample(sig, 10, 0, WaveValue::all_x(8, false))
        .unwrap();

    let huge = format!("top.{}", "a".repeat(1000));
    for budget in [200usize, 128usize] {
        let p1 = db.inspect_state_with_budget(&huge, 10, 10, budget);
        assert_packet_invariants(&p1);
        assert!(p1.truncated);

        let p2 = db.active_driver_cone_with_budget(&huge, 10, 4, None, budget);
        assert_packet_invariants(&p2);
        assert!(p2.truncated);

        let p3 = db.find_x_origin_with_budget(&huge, 10, budget);
        assert_packet_invariants(&p3);
        assert!(p3.truncated);
    }

    // Oversized signal name & wide value in diff_traces at budget=128 and 200
    let mut ref_db = WaveDb::new();
    let mut dut_db = WaveDb::new();
    let long_name = format!("top.{}", "x".repeat(400));
    let r = ref_db
        .add_signal(WaveSignalSpec::new(&long_name, 512))
        .unwrap();
    let d = dut_db
        .add_signal(WaveSignalSpec::new(&long_name, 512))
        .unwrap();
    ref_db
        .record_sample(r, 10, 0, WaveValue::zero(512, false))
        .unwrap();
    dut_db
        .record_sample(d, 10, 0, WaveValue::all_x(512, false))
        .unwrap();

    for budget in [200usize, 128usize] {
        let p5 = diff_traces(
            &ref_db,
            &dut_db,
            &TraceMapping {
                max_tokens: budget,
                ..TraceMapping::default()
            },
        );
        assert_packet_invariants(&p5);
        assert!(p5.truncated);
    }
}

#[test]
fn regression_issue_b_diff_traces_event_signals_instantaneous_occurrences() {
    use svrun_wavedb::WaveVarKind;

    // (i) ref fires at t=5, 10 vs dut fires at t=5 only -> equivalent == false, t_div == Some(10)
    let mut ref_db = WaveDb::new();
    let ref_ev = ref_db
        .add_signal(WaveSignalSpec::new("top.ev", 1).with_kind(WaveVarKind::Event))
        .unwrap();
    ref_db
        .record_sample(ref_ev, 5, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    ref_db
        .record_sample(ref_ev, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();

    let mut dut_miss_db = WaveDb::new();
    let dut_miss_ev = dut_miss_db
        .add_signal(WaveSignalSpec::new("top.ev", 1).with_kind(WaveVarKind::Event))
        .unwrap();
    dut_miss_db
        .record_sample(dut_miss_ev, 5, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();

    let pkt_miss = diff_traces(&ref_db, &dut_miss_db, &TraceMapping::default());
    assert_packet_invariants(&pkt_miss);
    let EvidencePayload::DiffTraces(dm) = &pkt_miss.payload else {
        panic!("expected DiffTraces");
    };
    assert!(!dm.equivalent);
    assert_eq!(dm.t_div, Some(10));
    assert_eq!(dm.divergences.len(), 1);
    assert_eq!(dm.divergences[0].ref_value, "event(count=1)");
    assert_eq!(dm.divergences[0].dut_value, "event(count=0)");

    // (ii) ref and dut both fire identically at t=5, 10 -> equivalent == true, t_div == None
    let mut dut_match_db = WaveDb::new();
    let dut_match_ev = dut_match_db
        .add_signal(WaveSignalSpec::new("top.ev", 1).with_kind(WaveVarKind::Event))
        .unwrap();
    dut_match_db
        .record_sample(dut_match_ev, 5, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    dut_match_db
        .record_sample(dut_match_ev, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();

    let pkt_match = diff_traces(&ref_db, &dut_match_db, &TraceMapping::default());
    assert_packet_invariants(&pkt_match);
    let EvidencePayload::DiffTraces(de) = &pkt_match.payload else {
        panic!("expected DiffTraces");
    };
    assert!(de.equivalent);
    assert_eq!(de.t_div, None);
    assert_eq!(de.divergences.len(), 0);

    // (iii) Same-timestamp multi-delta firing mismatch: ref fires twice at t=5 vs dut once at t=5
    ref_db
        .record_sample(ref_ev, 5, 1, WaveValue::from_u64(1, false, 1))
        .unwrap();
    let pkt_delta = diff_traces(&ref_db, &dut_match_db, &TraceMapping::default());
    assert_packet_invariants(&pkt_delta);
    let EvidencePayload::DiffTraces(dd) = &pkt_delta.payload else {
        panic!("expected DiffTraces");
    };
    assert!(!dd.equivalent);
    assert_eq!(dd.t_div, Some(5));
    assert_eq!(dd.divergences[0].ref_value, "event(count=2)");
    assert_eq!(dd.divergences[0].dut_value, "event(count=1)");

    // (iv) Event vs incompatible Logic signal (X on DUT) diverges and flags X
    let mut logic_dut = WaveDb::new();
    let logic_sig = logic_dut
        .add_signal(WaveSignalSpec::new("top.ev", 1).with_kind(WaveVarKind::Logic))
        .unwrap();
    logic_dut
        .record_sample(logic_sig, 5, 0, WaveValue::all_x(1, false))
        .unwrap();
    let pkt_mixed = diff_traces(
        &ref_db,
        &logic_dut,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "top.ev".to_string(),
                dut_signal: "top.ev".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            ..TraceMapping::default()
        },
    );
    assert_packet_invariants(&pkt_mixed);
    let EvidencePayload::DiffTraces(dmix) = &pkt_mixed.payload else {
        panic!("expected DiffTraces");
    };
    assert!(!dmix.equivalent);
    assert_eq!(dmix.t_div, Some(0));
    assert!(dmix.divergences[0].dut_has_x);
    assert!(dmix.divergences[0].x_guard_violated);
}

#[test]
fn regression_r4_vcd_extreme_var_width_and_cumulative_init_rejected_fast() {
    use std::fmt::Write as _;
    use std::time::Instant;
    use svrun_wavedb::{WaveDbError, MAX_SIGNAL_WIDTH};

    // Case A: Single $var with u32::MAX width must return VcdParse in < 10ms without OOM.
    let extreme_vcd = "\
$timescale 1ns $end
$scope module top $end
$var wire 4294967295 ! x $end
$upscope $end
$enddefinitions $end
#0
0!
";
    let start = Instant::now();
    let err = WaveDb::from_vcd_str(extreme_vcd).unwrap_err();
    let elapsed = start.elapsed();
    assert!(
        matches!(err, WaveDbError::VcdParse { line: 3, ref message } if message.contains("exceeds maximum supported width")),
        "expected VcdParse max width error, got {err:?}"
    );
    assert!(
        elapsed.as_secs_f64() < 0.01,
        "VCD extreme width rejection took too long: {elapsed:?}"
    );

    // Case B: Cumulative $var initial-state allocation (> 256 MiB across 65x 16M-bit signals).
    let mut cum_vcd = String::from("$timescale 1ns $end\n$scope module top $end\n");
    for i in 0..65 {
        let _ = writeln!(cum_vcd, "$var wire {MAX_SIGNAL_WIDTH} id{i} s{i} $end");
    }
    cum_vcd.push_str("$upscope $end\n$enddefinitions $end\n");
    let start_cum = Instant::now();
    let err_cum = WaveDb::from_vcd_str(&cum_vcd).unwrap_err();
    let elapsed_cum = start_cum.elapsed();
    assert!(
        matches!(err_cum, WaveDbError::VcdParse { ref message, .. } if message.contains("cumulative VCD signal initial-state allocation exceeds")),
        "expected VcdParse cumulative init error, got {err_cum:?}"
    );
    assert!(
        elapsed_cum.as_secs_f64() < 2.0,
        "VCD cumulative rejection took too long: {elapsed_cum:?}"
    );

    // Case C: Direct WaveDb::add_signal width guard rejects > MAX_SIGNAL_WIDTH without resizing.
    let mut db = WaveDb::new();
    let mut bad_spec = WaveSignalSpec::new("top.too_wide", 1);
    bad_spec.width = MAX_SIGNAL_WIDTH + 1;
    let err_api = db.add_signal(bad_spec).unwrap_err();
    assert!(matches!(err_api, WaveDbError::InvalidWidth { .. }));
}

#[test]
fn regression_r6_vcd_sample_alias_string_and_live_budget_bounds() {
    use std::fmt::Write as _;
    use std::time::Instant;
    use svrun_wavedb::{
        sample_bytes_for, WaveDbError, WaveDbLimits, WaveVarKind, MAX_SIGNAL_WIDTH,
        MAX_TOTAL_SAMPLE_BYTES,
    };

    // 1. Vector A: 16_777_216-bit signal x 512 `bx !`/`bz !` value changes must fail fast with
    //    VcdParse and never materialize 2 GiB of WaveSamples.
    let mut vector_a = String::from(
        "$timescale 1ns $end\n$scope module top $end\n$var wire 16777216 ! big $end\n$upscope $end\n$enddefinitions $end\n",
    );
    for t in 0..512u64 {
        let bit = if t % 2 == 0 { 'x' } else { 'z' };
        let _ = writeln!(vector_a, "#{t}\nb{bit} !");
    }
    let start_a = Instant::now();
    let err_a = WaveDb::from_vcd_str(&vector_a).unwrap_err();
    let elapsed_a = start_a.elapsed();
    assert!(
        matches!(err_a, WaveDbError::VcdParse { ref message, .. } if message.contains("sample storage")),
        "expected VcdParse sample budget error for Vector A, got {err_a:?}"
    );
    assert!(
        elapsed_a.as_secs_f64() < 5.0,
        "Vector A rejection took too long: {elapsed_a:?}"
    );

    // 2. VCD $var alias amplification: 1,024 x 65,536-bit vars sharing id_code `!` x 32 changes
    //    would exceed 256 MiB sample budget (1024 * 32 * 8 KiB = 256 MiB + headers).
    let mut alias_vcd = String::from("$timescale 1ns $end\n$scope module top $end\n");
    for i in 0..1024 {
        let _ = writeln!(alias_vcd, "$var wire 65536 ! a{i} $end");
    }
    alias_vcd.push_str("$upscope $end\n$enddefinitions $end\n");
    for t in 0..32u64 {
        let _ = writeln!(alias_vcd, "#{t}\nb1 !");
    }
    let err_alias = WaveDb::from_vcd_str(&alias_vcd).unwrap_err();
    assert!(
        matches!(err_alias, WaveDbError::VcdParse { ref message, .. } if message.contains("sample storage")),
        "expected VcdParse sample budget error for VCD alias amplification, got {err_alias:?}"
    );

    // 3. Large VCD `s` string samples bounded by max_sample_bytes via from_vcd_str_with_limits.
    let mut str_vcd = String::from(
        "$timescale 1ns $end\n$scope module top $end\n$var string 1 % msg $end\n$upscope $end\n$enddefinitions $end\n",
    );
    let payload = "A".repeat(1024);
    for t in 0..16u64 {
        let _ = writeln!(str_vcd, "#{t}\ns{payload} %");
    }
    let tight_limits = WaveDbLimits {
        max_sample_bytes: 4096,
        ..WaveDbLimits::default()
    };
    let err_str = WaveDb::from_vcd_str_with_limits(&str_vcd, tight_limits).unwrap_err();
    assert!(
        matches!(err_str, WaveDbError::VcdParse { ref message, .. } if message.contains("sample storage")),
        "expected VcdParse sample budget error for string samples, got {err_str:?}"
    );
    // Raising limits lets the same string VCD load cleanly.
    let raised_limits = WaveDbLimits {
        max_sample_bytes: 64 * 1024,
        ..WaveDbLimits::default()
    };
    let ok_str = WaveDb::from_vcd_str_with_limits(&str_vcd, raised_limits).unwrap();
    assert!(ok_str.total_sample_bytes() <= 64 * 1024);

    // 4. VCD 1-bit $var metadata cap via custom tight max_init_bytes.
    let mut many_1bit = String::from("$timescale 1ns $end\n$scope module top $end\n");
    for i in 0..100 {
        let _ = writeln!(many_1bit, "$var wire 1 id{i} w{i} $end");
    }
    many_1bit.push_str("$upscope $end\n$enddefinitions $end\n");
    let tight_init_limits = WaveDbLimits {
        max_init_bytes: 2048,
        ..WaveDbLimits::default()
    };
    let err_meta = WaveDb::from_vcd_str_with_limits(&many_1bit, tight_init_limits).unwrap_err();
    assert!(
        matches!(err_meta, WaveDbError::VcdParse { ref message, .. } if message.contains("metadata allocation")),
        "expected VcdParse metadata budget error, got {err_meta:?}"
    );

    // 5. Live WaveDb API: with_max_sample_bytes, same-(time, delta) overwrite, add_signal
    //    meta/init caps, record_attribution cap, and set_max_sample_bytes configurability.
    let two_samples = sample_bytes_for(8, 0) * 2;
    let mut live = WaveDb::new().with_max_sample_bytes(two_samples);
    assert_eq!(live.max_sample_bytes(), two_samples);
    assert_eq!(WaveDb::new().max_sample_bytes(), MAX_TOTAL_SAMPLE_BYTES);

    let sig = live.add_signal(WaveSignalSpec::new("top.bus", 8)).unwrap();
    live.record_sample(sig, 10, 0, WaveValue::from_u64(8, false, 0x11))
        .unwrap();
    live.record_sample(sig, 20, 0, WaveValue::from_u64(8, false, 0x22))
        .unwrap();
    assert_eq!(live.total_sample_bytes(), two_samples);

    // Same-(time, delta) overwrite does not double-charge!
    live.record_sample(sig, 20, 0, WaveValue::from_u64(8, false, 0x33))
        .unwrap();
    assert_eq!(live.total_sample_bytes(), two_samples);
    assert_eq!(
        live.value_at(sig, 20).unwrap(),
        WaveValue::from_u64(8, false, 0x33)
    );

    // Adding a 3rd distinct sample exceeds `two_samples` budget.
    let err_live = live
        .record_sample(sig, 30, 0, WaveValue::from_u64(8, false, 0x44))
        .unwrap_err();
    assert_eq!(err_live.code(), "E_WAVEDB_MEMORY_BUDGET");
    assert!(matches!(err_live, WaveDbError::MemoryBudgetExceeded { .. }));

    // Raising budget via set_max_sample_bytes permits further samples & string samples.
    live.set_max_sample_bytes(two_samples + sample_bytes_for(1, 32) * 2);
    live.record_sample(sig, 30, 0, WaveValue::from_u64(8, false, 0x44))
        .unwrap();
    let str_sig = live
        .add_signal(WaveSignalSpec::new("top.str", 1).with_kind(WaveVarKind::String))
        .unwrap();
    live.record_string_sample(str_sig, 0, 0, "hello".to_string())
        .unwrap();
    let err_big_str = live
        .record_string_sample(str_sig, 1, 0, "X".repeat(512))
        .unwrap_err();
    assert_eq!(err_big_str.code(), "E_WAVEDB_MEMORY_BUDGET");

    // Direct add_signal init/meta budget + record_attribution budget.
    let mut capped = WaveDb::new().with_limits(WaveDbLimits {
        max_signal_width: MAX_SIGNAL_WIDTH,
        max_init_bytes: 1024,
        max_sample_bytes: 4096,
        max_attribution_bytes: 512,
    });
    let s0 = capped.add_signal(WaveSignalSpec::new("top.s0", 1)).unwrap();
    assert!(capped.total_init_bytes() > 0);
    // Adding many 1-bit signals eventually triggers MemoryBudgetExceeded on metadata.
    let mut hit_meta_cap = false;
    for i in 1..20 {
        if let Err(e) = capped.add_signal(WaveSignalSpec::new(format!("top.s{i}"), 1)) {
            assert_eq!(e.code(), "E_WAVEDB_MEMORY_BUDGET");
            hit_meta_cap = true;
            break;
        }
    }
    assert!(hit_meta_cap, "expected add_signal metadata cap to trigger");

    // Attribution budget + same-(time, delta) overwrite.
    let attr = DriverAttribution {
        time: 10,
        delta: 0,
        signal: s0,
        process: "proc_0".to_string(),
        stmt_id: Some(1),
        loc: None,
        branches: Vec::new(),
        reads: Vec::new(),
        x_injection: None,
    };
    capped.record_attribution(attr.clone()).unwrap();
    let bytes_after_one = capped.total_attribution_bytes();
    assert!(bytes_after_one > 0);
    // Overwrite at (10, 0) keeps attribution bytes identical.
    capped.record_attribution(attr).unwrap();
    assert_eq!(capped.total_attribution_bytes(), bytes_after_one);

    let mut hit_attr_cap = false;
    for t in 1..32u64 {
        let res = capped.record_attribution(DriverAttribution {
            time: t * 10,
            delta: 0,
            signal: s0,
            process: format!("proc_{t}_{}", "x".repeat(64)),
            stmt_id: Some(t as u32),
            loc: None,
            branches: Vec::new(),
            reads: Vec::new(),
            x_injection: None,
        });
        if let Err(e) = res {
            assert_eq!(e.code(), "E_WAVEDB_MEMORY_BUDGET");
            hit_attr_cap = true;
            break;
        }
    }
    assert!(hit_attr_cap, "expected record_attribution cap to trigger");
}

#[test]
fn regression_m3_find_x_origin_z_to_x_tristate_contention_stops_at_x_birth() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/cont_z2x.sv");
    let en_a = db.add_signal(WaveSignalSpec::new("top.en_a", 1)).unwrap();
    let en_b = db.add_signal(WaveSignalSpec::new("top.en_b", 1)).unwrap();
    let bus = db
        .add_signal(
            WaveSignalSpec::new("top.bus", 4)
                .with_is_net(true)
                .with_init(WaveValue::all_z(4, false)),
        )
        .unwrap();

    // t=0: bus is undriven high-Z (4'bzzzz)
    db.record_sample(en_a, 0, 0, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(en_b, 0, 0, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(bus, 0, 0, WaveValue::all_z(4, false))
        .unwrap();

    // t=10: both drivers enable -> Z -> X contention (4'bxxxx)
    db.record_sample(en_a, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(en_b, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(bus, 10, 1, WaveValue::all_x(4, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 1,
        signal: bus,
        process: "top.assign#0, top.assign#1".to_string(),
        stmt_id: Some(1),
        loc: Some(SourceLoc {
            file: f,
            line: 7,
            column: 3,
            expansion: None,
        }),
        branches: vec![
            BranchOutcome {
                loc: SourceLoc {
                    file: f,
                    line: 7,
                    column: 3,
                    expansion: None,
                },
                kind: BranchKind::Ternary,
                condition: "en_a".to_string(),
                evaluated: "1'b1".to_string(),
                taken: true,
            },
            BranchOutcome {
                loc: SourceLoc {
                    file: f,
                    line: 8,
                    column: 3,
                    expansion: None,
                },
                kind: BranchKind::Ternary,
                condition: "en_b".to_string(),
                evaluated: "1'b1".to_string(),
                taken: true,
            },
        ],
        reads: vec![en_a, en_b],
        x_injection: Some(XInjectionKind::TristateContention),
    })
    .unwrap();

    let pkt = db.find_x_origin("top.bus", 15);
    assert_packet_invariants(&pkt);
    let EvidencePayload::FindXOrigin(p) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(p.found);
    assert_eq!(p.origin_signal.as_deref(), Some("top.bus"));
    assert_eq!(p.origin_time, Some(10));
    assert_eq!(p.origin_delta, Some(1));
    assert_eq!(p.origin_value.as_deref(), Some("4'bxxxx"));
    assert_eq!(p.injection_kind.as_deref(), Some("tristate_contention"));
    assert_eq!(
        p.origin_process.as_deref(),
        Some("top.assign#0, top.assign#1")
    );
    assert_eq!(p.origin_branches.len(), 2);

    // Also verify init=Z with NO explicit t=0 sample stops at t=10 X-birth.
    let mut db_no_t0 = WaveDb::new();
    let bus2 = db_no_t0
        .add_signal(
            WaveSignalSpec::new("top.bus2", 4)
                .with_is_net(true)
                .with_init(WaveValue::all_z(4, false)),
        )
        .unwrap();
    db_no_t0
        .record_sample(bus2, 10, 0, WaveValue::all_x(4, false))
        .unwrap();
    let pkt2 = db_no_t0.find_x_origin("top.bus2", 15);
    assert_packet_invariants(&pkt2);
    let EvidencePayload::FindXOrigin(p2) = &pkt2.payload else {
        panic!("expected FindXOrigin");
    };
    assert_eq!(p2.origin_time, Some(10));
    assert_eq!(p2.origin_value.as_deref(), Some("4'bxxxx"));
    assert_eq!(p2.injection_kind.as_deref(), Some("tristate_contention"));

    // And X -> Z at t=20 reports undriven_z at t=20 (not the earlier X).
    db.record_sample(bus, 20, 0, WaveValue::all_z(4, false))
        .unwrap();
    let pkt_z = db.find_x_origin("top.bus", 25);
    assert_packet_invariants(&pkt_z);
    let EvidencePayload::FindXOrigin(pz) = &pkt_z.payload else {
        panic!("expected FindXOrigin");
    };
    assert_eq!(pz.origin_time, Some(20));
    assert_eq!(pz.origin_value.as_deref(), Some("4'bzzzz"));
    assert_eq!(pz.injection_kind.as_deref(), Some("undriven_z"));
}
