//! Feature-gated (`--features serde`) parity tests verifying `to_json()` matches
//! `to_json_value()` across all 5 Evidence Packet seams and compacted outputs.
#![cfg(feature = "serde")]
#![allow(clippy::unwrap_used, clippy::expect_used, clippy::panic)]

use std::collections::BTreeMap;

use serde_json::Value;
use svrun_wavedb::{
    diff_traces, BranchKind, BranchOutcome, BurstSpec, DriverAttribution, EvidencePacket, FsmSpec,
    PortMapping, SourceLoc, StallCondSpec, TraceMapping, WaveDb, WaveSignalSpec, WaveValue,
    WhatIfSignalDiff, WhatIfSummary, WindowQueryOptions, XInjectionKind,
};

fn assert_serde_parity(pkt: &EvidencePacket) {
    let raw = pkt.to_json();
    let parsed: Value = serde_json::from_str(&raw).unwrap();
    let direct = pkt.to_json_value();
    assert_eq!(
        parsed, direct,
        "serde_json parity mismatch for {:?}",
        pkt.kind
    );
    assert_eq!(
        parsed["schema"].as_str(),
        Some("svrun.evidence/1"),
        "schema header mismatch"
    );
    assert_eq!(
        parsed["token_estimate"].as_u64(),
        Some(raw.len().div_ceil(4) as u64)
    );
}

#[test]
fn pure_std_json_matches_serde_json_value_for_all_five_seams() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/test.sv");
    let clk = db.add_signal(WaveSignalSpec::new("top.clk", 1)).unwrap();
    let valid = db.add_signal(WaveSignalSpec::new("top.valid", 1)).unwrap();
    let ready = db.add_signal(WaveSignalSpec::new("top.ready", 1)).unwrap();
    let fsm = db.add_signal(WaveSignalSpec::new("top.fsm", 2)).unwrap();
    let out = db.add_signal(WaveSignalSpec::new("top.out", 8)).unwrap();

    db.record_sample(clk, 0, 0, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(clk, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(valid, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(ready, 10, 0, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(fsm, 0, 0, WaveValue::zero(2, false))
        .unwrap();
    db.record_sample(fsm, 10, 0, WaveValue::from_u64(2, false, 1))
        .unwrap();
    db.record_sample(out, 10, 1, WaveValue::all_x(8, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 1,
        signal: out,
        process: "always_ff_out".to_string(),
        stmt_id: Some(7),
        loc: Some(SourceLoc {
            file: f,
            line: 22,
            column: 4,
            expansion: None,
        }),
        branches: vec![BranchOutcome {
            loc: SourceLoc {
                file: f,
                line: 21,
                column: 4,
                expansion: None,
            },
            kind: BranchKind::If,
            condition: "valid && \"quoted\"".to_string(),
            evaluated: "1'b1".to_string(),
            taken: true,
        }],
        reads: vec![valid],
        x_injection: Some(XInjectionKind::ExplicitXLiteral),
    })
    .unwrap();

    let p1 = db.inspect_state("top.*", 10, 10);
    assert_serde_parity(&p1);

    let wi = WhatIfSummary {
        under_ai: true,
        start_time: 10,
        end_time: 20,
        stop_reason: "done".to_string(),
        stdout_delta: "ok\nline2".to_string(),
        changed_signals: vec![WhatIfSignalDiff {
            path: "top.out".to_string(),
            before: "8'hxx".to_string(),
            after: "8'h00".to_string(),
            has_x: false,
            has_z: false,
        }],
    };
    let p2 = db.active_driver_cone("top.out", 10, 3, Some(&wi));
    assert_serde_parity(&p2);

    let p3 = db.find_x_origin("top.out", 10);
    assert_serde_parity(&p3);

    let mut names = BTreeMap::new();
    names.insert("2'b00".to_string(), "IDLE".to_string());
    names.insert("2'b01".to_string(), "BUSY".to_string());
    let p4 = db.query_wave_window(
        &[],
        0,
        20,
        &WindowQueryOptions {
            clock_signal: Some("top.clk".to_string()),
            stall_conditions: vec![StallCondSpec {
                label: "wait".to_string(),
                terms: vec![("top.ready".to_string(), "1'b0".to_string())],
                min_cycles: 1,
            }],
            fsm_signals: vec![FsmSpec {
                signal: "top.fsm".to_string(),
                state_names: names,
            }],
            protocol_bursts: vec![BurstSpec {
                name: "bus".to_string(),
                valid_signal: "top.valid".to_string(),
                ready_signal: Some("top.ready".to_string()),
                data_signals: vec!["top.out".to_string()],
            }],
            ..WindowQueryOptions::default()
        },
    );
    assert_serde_parity(&p4);

    let mut ref_db = WaveDb::new();
    let r_out = ref_db
        .add_signal(WaveSignalSpec::new("sc.out", 8).with_four_state(false))
        .unwrap();
    ref_db
        .record_sample(r_out, 10, 0, WaveValue::zero(8, false))
        .unwrap();

    let p5 = diff_traces(
        &ref_db,
        &db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "sc.out".to_string(),
                dut_signal: "top.out".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            ..TraceMapping::default()
        },
    );
    assert_serde_parity(&p5);

    // Compacted small-budget packet parity
    let p_compact = db.inspect_state_with_budget("top.*", 10, 10, 220);
    assert_serde_parity(&p_compact);
}

#[test]
fn pure_std_json_matches_serde_json_byte_for_byte_with_control_chars() {
    let mut db = WaveDb::new();
    let out = db.add_signal(WaveSignalSpec::new("top.out", 8)).unwrap();
    db.record_sample(out, 10, 0, WaveValue::all_x(8, false))
        .unwrap();

    // Exercise \x08 (\b), \x0c (\f), \n, \r, \t, \x00, \x1f, quotes, and backslashes in query/stdout_delta.
    let weird_query = "a\x08b\x0cc\nd\re\tf\x00g\x1fh\"i\\j";
    let p_inspect = db.inspect_state(weird_query, 10, 16);
    assert_serde_parity(&p_inspect);
    let raw_inspect = p_inspect.to_json();
    let serde_inspect = serde_json::to_string(&p_inspect.to_json_value()).unwrap();
    assert_eq!(raw_inspect.len(), serde_inspect.len());
    assert_eq!(p_inspect.token_estimate, serde_inspect.len().div_ceil(4));
    assert!(raw_inspect.contains("\\b"));
    assert!(raw_inspect.contains("\\f"));

    let wi = WhatIfSummary {
        under_ai: true,
        start_time: 10,
        end_time: 20,
        stop_reason: "done".to_string(),
        stdout_delta: "bs:\x08 ff:\x0c nl:\n cr:\r tab:\t nul:\x00".to_string(),
        changed_signals: Vec::new(),
    };
    let p_cone = db.active_driver_cone("top.out", 10, 2, Some(&wi));
    assert_serde_parity(&p_cone);
    let raw_cone = p_cone.to_json();
    let serde_cone = serde_json::to_string(&p_cone.to_json_value()).unwrap();
    assert_eq!(raw_cone.len(), serde_cone.len());
    assert_eq!(p_cone.token_estimate, serde_cone.len().div_ceil(4));
}
