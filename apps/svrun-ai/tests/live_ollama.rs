//! Live local Ollama (`http://localhost:11434`) integration test for `svrun-ai`.
//!
//! Ignored by default so offline CI passes deterministically; run explicitly with:
//! `SVRUN_AI_LIVE_OLLAMA=1 cargo test -p svrun-ai --all-features -- --ignored --nocapture`

#![allow(clippy::unwrap_used, clippy::expect_used, clippy::panic)]

use svrun::{HeadlessUiBridge, SimOptions, Simulator};
use svrun_ai::{
    cluster_triage_cases, diagnose, nl_query_wavedb, populate_ui_from_nl, triage_divergence,
    AiCompanion, AiConfig, DiagnoseRequest, DiagnoseSource, DivergenceClass, NlQueryRequest,
    TriageCaseInput, TriageRequest, UiFocusRequest, MAX_PROMPT_BYTES,
};
use svrun_wavedb::{PortMapping, TraceMapping, WaveDb};

#[ignore = "requires live local Ollama daemon at http://localhost:11434 (set SVRUN_AI_LIVE_OLLAMA=1)"]
#[test]
fn live_local_ollama_end_to_end_workflows() {
    if std::env::var("SVRUN_AI_LIVE_OLLAMA").as_deref() != Ok("1") {
        eprintln!("skipping live Ollama test because SVRUN_AI_LIVE_OLLAMA != 1");
        return;
    }

    let cfg = AiConfig::from_env();
    let companion = AiCompanion::from_config(cfg).unwrap();
    let tags = companion.client().list_tags().unwrap();
    assert!(
        !tags.is_empty(),
        "expected at least one installed Ollama model"
    );
    eprintln!(
        "Live Ollama tags at {}: {:?}",
        companion.client().endpoint().base_url(),
        tags.iter().map(|m| m.name.as_str()).collect::<Vec<_>>()
    );

    let sv_src = "module m3_pipe;\n\
        logic clk = 0;\n\
        logic rst_n = 0;\n\
        logic [3:0] uninit_src;\n\
        logic [3:0] stg1;\n\
        logic [3:0] out_bus;\n\
        always #5 clk = ~clk;\n\
        always_ff @(posedge clk) begin\n\
          if (!rst_n) stg1 <= uninit_src;\n\
          else stg1 <= 4'd2;\n\
          out_bus <= stg1;\n\
        end\n\
        initial #25 $finish;\n\
      endmodule\n";

    let opts = SimOptions::from_source("m3_pipe.sv", sv_src, 30).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).unwrap();
    let _ = sim.run(30).unwrap();
    let db = sim.wavedb();

    // 1. Diagnose
    let mut diag_req = DiagnoseRequest::new(DiagnoseSource::WaveDb(&db));
    diag_req.signal = Some("m3_pipe.out_bus".to_string());
    diag_req.time = Some(20);
    let diag = diagnose(&companion, &diag_req).unwrap();
    assert_ne!(diag.root_cause, "");
    assert!(diag.prompt_bytes <= MAX_PROMPT_BYTES);
    eprintln!(
        "[live diagnose] model={} fallback={} root_cause={}",
        diag.model, diag.fallback_used, diag.root_cause
    );

    // 2. NL-to-WaveDb query
    let query = nl_query_wavedb(
        &companion,
        &db,
        &NlQueryRequest::new("Which signal injected X into m3_pipe.out_bus?"),
    )
    .unwrap();
    assert_ne!(query.answer, "");
    eprintln!(
        "[live query] model={} seam={} answer={}",
        query.model, query.plan.seam, query.answer
    );

    // 3. UI focus
    let mut ui = HeadlessUiBridge::new(Some("live_sess".to_string()));
    let focus = populate_ui_from_nl(
        &companion,
        &db,
        &mut ui,
        &UiFocusRequest {
            question: Some("Focus on m3_pipe.out_bus and its upstream drivers".to_string()),
            signal: Some("m3_pipe.out_bus".to_string()),
            time: Some(20),
            max_signals: 16,
            ..UiFocusRequest::default()
        },
    )
    .unwrap();
    assert_ne!(focus.ui_state.watched_signals, [] as [String; 0]);
    assert!(focus.ui_state.watched_signals.len() <= 20);
    eprintln!(
        "[live ui-focus] panel={} watched={:?}",
        focus.ui_state.active_panel, focus.ui_state.watched_signals
    );

    // 4. Triage + clustering
    let ref_db = WaveDb::from_vcd_str(
        "$timescale 1ns $end\n$scope module sc_ref $end\n$var reg 4 ! out_bus $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#20\nb0000 !\n",
    )
    .unwrap();
    let triage = triage_divergence(
        &companion,
        &ref_db,
        &db,
        &TriageRequest {
            mapping: TraceMapping {
                ports: vec![PortMapping {
                    ref_signal: "sc_ref.out_bus".to_string(),
                    dut_signal: "m3_pipe.out_bus".to_string(),
                    is_two_state_ref: true,
                    ignore_x_on_ref: false,
                }],
                auto_match_by_name: false,
                ..TraceMapping::default()
            },
        },
    )
    .unwrap();
    assert!(!triage.equivalent);
    assert_ne!(triage.classification, DivergenceClass::Equivalent);
    eprintln!(
        "[live triage] model={} class={} t_div={:?} summary={}",
        triage.model,
        triage.classification.as_str(),
        triage.t_div,
        triage.summary
    );

    let clusters = cluster_triage_cases(
        &companion,
        &[TriageCaseInput {
            case_id: "live_case_0".to_string(),
            triage,
        }],
    )
    .unwrap();
    assert_eq!(clusters.len(), 1);
    assert_ne!(clusters[0].brief, "");
    eprintln!("[live cluster] brief={}", clusters[0].brief);
}
