//! E2E Test Suite 3: Planar `StateBuffer` Port Bindings (`F6`), Automatic SV→SC
//! Two-State X-Guards (`F8`), and Pairwise (`T3-PW-04`, `T3-PW-05`, `T3-PW-06`, `T3-PW-16`).

#![forbid(unsafe_code)]
#![allow(
    clippy::doc_lazy_continuation,
    clippy::similar_names,
    clippy::unwrap_used,
    clippy::expect_used,
    clippy::panic
)]

use svrun::Bit4;
use svrun_sc::{
    bit4_to_sc_logic_raw, coerce_planar_words_in_place, i64_to_sv_words, inspect_planar_words,
    sc_logic_raw_to_bit4, sc_lv_to_sv_words, sv_to_sc_lv_words, sv_words_to_i64, sv_words_to_u64,
    u64_to_sv_words, ScError, ScPortType,
};

/// [T2-F06-02] Out-of-range widths (`ScUint(0/65)`, `ScInt(0/65)`, `ScBv(0)`, `ScLv(0)`) rejected.
#[test]
fn t2_f06_02_out_of_range_port_widths_rejected() {
    for good in [
        ScPortType::Bool,
        ScPortType::ScLogic,
        ScPortType::ScUint(1),
        ScPortType::ScUint(64),
        ScPortType::ScInt(1),
        ScPortType::ScInt(64),
        ScPortType::ScBv(1),
        ScPortType::ScLv(1),
    ] {
        good.validate().expect("valid port type");
    }

    for bad in [
        ScPortType::ScUint(0),
        ScPortType::ScUint(65),
        ScPortType::ScInt(0),
        ScPortType::ScInt(65),
        ScPortType::ScBv(0),
        ScPortType::ScLv(0),
    ] {
        let err = bad.validate().unwrap_err();
        assert_eq!(err.code(), "E_SC_INVALID_CONFIG");
        assert!(matches!(err, ScError::InvalidConfig(_)));
    }
}

/// Pure-Rust planar word & `(m_data = val ^ xz, m_ctrl = xz)` helper sanity (runs in both modes).
#[test]
fn planar_word_mapping_and_xguard_helpers_smoke() {
    let val = [0b0101_u32];
    let xz = [0b0011_u32];
    let mut data = Vec::new();
    let mut ctrl = Vec::new();
    sv_to_sc_lv_words(&val, &xz, 4, &mut data, &mut ctrl);
    assert_eq!(data, vec![0b0110]);
    assert_eq!(ctrl, vec![0b0011]);

    let mut back_v = Vec::new();
    let mut back_x = Vec::new();
    sc_lv_to_sv_words(&data, &ctrl, 4, &mut back_v, &mut back_x);
    assert_eq!(back_v, vec![0b0101]);
    assert_eq!(back_x, vec![0b0011]);

    assert_eq!(sc_logic_raw_to_bit4(bit4_to_sc_logic_raw(Bit4::Z)), Bit4::Z);
    assert_eq!(sc_logic_raw_to_bit4(bit4_to_sc_logic_raw(Bit4::X)), Bit4::X);
    assert_eq!(sv_words_to_i64(&i64_to_sv_words(-1, 1), 1), -1);
    assert_eq!(sv_words_to_u64(&u64_to_sv_words(42, 8), 8), 42);

    let sum = inspect_planar_words(&val, &xz, 4, 16).unwrap();
    assert!(sum.has_x && sum.has_z);
    assert_eq!(sum.xz_bits, vec![0, 1]);
    let mut cv = val;
    let mut cx = xz;
    coerce_planar_words_in_place(&mut cv, &mut cx, 4);
    assert_eq!(cv, [0b0100]);
    assert_eq!(cx, [0]);
}

#[cfg(not(svrun_has_systemc))]
#[test]
fn planar_ports_stub_mode_returns_unsupported() {
    use svrun_sc::{ScConfig, ScRuntime};
    assert!(!svrun_sc::systemc_available());
    assert!(matches!(
        ScRuntime::new(ScConfig::default()),
        Err(ScError::Unsupported(_))
    ));
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use std::path::PathBuf;
    use std::sync::{Mutex, PoisonError};

    use svrun::ir::{ScopeId, SignalDecl, SignalId, SimDesign};
    use svrun::value::NetKind;
    use svrun::{Logic4, SimOptions, StateBuffer};
    use svrun_sc::{
        run_lockstep, sv_words_to_i64, BindingDirection, LockstepConfig, PortBindingSpec, ScConfig,
        ScError, ScPortType, ScRuntime, ScSeverity, SvrunScModuleBridge,
    };
    use svrun_wavedb::{EvidencePayload, PortMapping};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    fn fixture_path(rel: &str) -> PathBuf {
        PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("tests/fixtures")
            .join(rel)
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

    fn make_design(specs: &[(&str, u32, bool, bool)]) -> (SimDesign, StateBuffer, Vec<SignalId>) {
        let mut design = SimDesign {
            top: "tb".to_string(),
            ..SimDesign::default()
        };
        let mut inits = Vec::with_capacity(specs.len());
        let mut ids = Vec::with_capacity(specs.len());
        for (idx, &(path, width, signed, four_state)) in specs.iter().enumerate() {
            let id = SignalId(idx as u32);
            let name = path.rsplit('.').next().unwrap_or(path).to_string();
            let init = if four_state {
                Logic4::all_x(width, signed)
            } else {
                Logic4::zero(width, signed)
            };
            design.signals.push(SignalDecl {
                id,
                name,
                full_path: path.to_string(),
                scope: ScopeId(0),
                width,
                signed,
                four_state,
                is_net: false,
                net_kind: Some(NetKind::Wire),
                init: init.clone(),
            });
            design.signal_by_path.insert(path.to_string(), id);
            inits.push((width, signed, four_state, init));
            ids.push(id);
        }
        let state = StateBuffer::from_inits(&inits);
        (design, state, ids)
    }

    fn sig_types_lockstep() -> svrun_sc::LockstepResult {
        let mut opts = SimOptions::default().with_top("tb_sig_types");
        opts.max_time = 500;
        opts = opts
            .with_file(fixture_path("sig_types_probe/rtl/sig_types_dut.sv"))
            .with_file(fixture_path("sig_types_probe/tb/tb_sig_types.sv"));
        let cfg = LockstepConfig {
            sim_options: opts,
            sc_module_type: "SigTypesProbe".to_string(),
            sc_instance_name: "probe".to_string(),
            bindings: vec![
                bind_in("tb_sig_types.in_bool", "in_bool", ScPortType::Bool),
                bind_in("tb_sig_types.in_u1", "in_u1", ScPortType::ScUint(1)),
                bind_in("tb_sig_types.in_u32", "in_u32", ScPortType::ScUint(32)),
                bind_in("tb_sig_types.in_u64", "in_u64", ScPortType::ScUint(64)),
                bind_in("tb_sig_types.in_i16", "in_i16", ScPortType::ScInt(16)),
                bind_in("tb_sig_types.in_i64", "in_i64", ScPortType::ScInt(64)),
                bind_in("tb_sig_types.in_bv128", "in_bv128", ScPortType::ScBv(128)),
                bind_in("tb_sig_types.in_lv72", "in_lv72", ScPortType::ScLv(72)),
                bind_in("tb_sig_types.in_l", "in_l", ScPortType::ScLogic),
            ],
            comparisons: vec![
                cmp("probe.out_bool", "tb_sig_types.u_dut.out_bool", true),
                cmp("probe.out_u1", "tb_sig_types.u_dut.out_u1", true),
                cmp("probe.out_u32", "tb_sig_types.u_dut.out_u32", true),
                cmp("probe.out_u64", "tb_sig_types.u_dut.out_u64", true),
                cmp("probe.out_i16", "tb_sig_types.u_dut.out_i16", true),
                cmp("probe.out_i64", "tb_sig_types.u_dut.out_i64", true),
                cmp("probe.out_bv128", "tb_sig_types.u_dut.out_bv128", true),
                cmp("probe.out_lv72", "tb_sig_types.u_dut.out_lv72", false),
                cmp("probe.out_l", "tb_sig_types.u_dut.out_l", false),
            ],
            clock_signal: Some("tb_sig_types.clk".to_string()),
            ..LockstepConfig::default()
        };
        run_lockstep(&cfg).unwrap()
    }

    /// [T1-F06-01] `bool` bidirectional round-trip (`0` and `1`) in lockstep.
    #[test]
    fn t1_f06_01_bool_binding_round_trip() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = sig_types_lockstep();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        let sig = res.ref_wavedb.signal_id("probe.out_bool").unwrap();
        assert_eq!(res.ref_wavedb.value_at(sig, 15).unwrap().to_u64(), Some(0));
        assert_eq!(res.ref_wavedb.value_at(sig, 25).unwrap().to_u64(), Some(1));
    }

    /// [T1-F06-02] `sc_uint<W>` (`W=1, 32, 64`) exact unsigned bindings.
    #[test]
    fn t1_f06_02_sc_uint_1_32_64_bindings() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = sig_types_lockstep();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        let u1 = res.ref_wavedb.signal_id("probe.out_u1").unwrap();
        let u32_id = res.ref_wavedb.signal_id("probe.out_u32").unwrap();
        let u64_id = res.ref_wavedb.signal_id("probe.out_u64").unwrap();
        assert_eq!(res.ref_wavedb.value_at(u1, 15).unwrap().to_u64(), Some(0));
        assert_eq!(res.ref_wavedb.value_at(u1, 25).unwrap().to_u64(), Some(1));
        assert_eq!(
            res.ref_wavedb.value_at(u32_id, 15).unwrap().to_u64(),
            Some(0)
        );
        assert_eq!(
            res.ref_wavedb.value_at(u64_id, 15).unwrap().to_u64(),
            Some(0x8000_0000_0000_0001 ^ 0xA5A5_A5A5_5A5A_5A5A)
        );
    }

    /// [T1-F06-03] `sc_int<W>` (`W=16, 64`) signed bindings preserve sign extension.
    #[test]
    fn t1_f06_03_sc_int_16_64_signed_bindings() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = sig_types_lockstep();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        let i16_id = res.ref_wavedb.signal_id("probe.out_i16").unwrap();
        let i64_id = res.ref_wavedb.signal_id("probe.out_i64").unwrap();
        let v_i16 = res.ref_wavedb.value_at(i16_id, 15).unwrap();
        assert_eq!(sv_words_to_i64(v_i16.val_words(), 16), -7);
        let v_i64 = res.ref_wavedb.value_at(i64_id, 25).unwrap();
        assert_eq!(sv_words_to_i64(v_i64.val_words(), 64), i64::MIN + 7);
    }

    /// [T1-F06-04] `sc_bv<128>` multi-word 2-state bindings match word-for-word.
    #[test]
    fn t1_f06_04_sc_bv_128_multi_word_bindings() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = sig_types_lockstep();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        let bv_ref = res.ref_wavedb.signal_id("probe.out_bv128").unwrap();
        let bv_dut = res
            .dut_wavedb
            .signal_id("tb_sig_types.u_dut.out_bv128")
            .unwrap();
        assert_eq!(
            res.ref_wavedb.value_at(bv_ref, 15).unwrap().val_words(),
            res.dut_wavedb.value_at(bv_dut, 15).unwrap().val_words()
        );
    }

    /// [T1-F06-05] `sc_lv<72>` & `sc_logic` 4-state `(val^xz, xz)` mapping preserves `0`, `1`, `X`, `Z`.
    #[test]
    fn t1_f06_05_sc_lv_72_and_sc_logic_four_state_mapping() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = sig_types_lockstep();
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        let lv_id = res.ref_wavedb.signal_id("probe.out_lv72").unwrap();
        let l_id = res.ref_wavedb.signal_id("probe.out_l").unwrap();
        let v_lv = res.ref_wavedb.value_at(lv_id, 15).unwrap();
        assert_eq!(v_lv.xz_words()[0] & 0b11, 0b11);
        assert_eq!(
            res.ref_wavedb
                .value_at(l_id, 15)
                .unwrap()
                .format_compact_sv(),
            "1'bx"
        );
        assert_eq!(
            res.ref_wavedb
                .value_at(l_id, 25)
                .unwrap()
                .format_compact_sv(),
            "1'bz"
        );
    }

    /// [T1-F08-01] `X` on SV `logic` → SC `bool` triggers `XGuardEvent` and coerces to `false`.
    #[test]
    fn t1_f08_01_x_on_sv_logic_to_sc_bool_triggers_xguard() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic x_in;
    initial begin
        x_in = 1'b0;
        #10;
        x_in = 1'bx;
        #10;
        $finish;
    end
endmodule
";
        let mut opts = SimOptions::from_source("xg_bool.sv", sv, 50);
        opts.frontend.tops.push("top".to_string());
        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_module_type: "SigTypesProbe".to_string(),
            sc_instance_name: "probe".to_string(),
            bindings: vec![bind_in("top.x_in", "in_bool", ScPortType::Bool)],
            comparisons: vec![cmp("probe.out_bool", "top.x_in", false)],
            ..LockstepConfig::default()
        })
        .unwrap();
        assert_ne!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let ev = &res.x_guard_events[0];
        assert!(ev.has_x);
        assert_eq!(ev.xz_bits, vec![0]);
        assert_eq!(ev.coerced_value.to_u64(), Some(0));
    }

    /// [T1-F08-02] `Z` on SV `tri [7:0]` → SC `sc_uint<8>` triggers `XGuardEvent` (`has_z`, `xz_bit_count == 8`) and coerces to `0`.
    #[test]
    fn t1_f08_02_z_on_sv_tri_to_sc_uint8_triggers_xguard() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic en;
    tri [7:0] bus;
    assign bus = en ? 8'hAA : 8'bzzzz_zzzz;
    initial begin
        en = 1'b1;
        #10;
        en = 1'b0;
        #10;
        $finish;
    end
endmodule
";
        let mut opts = SimOptions::from_source("xg_tri.sv", sv, 50);
        opts.frontend.tops.push("top".to_string());
        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_module_type: "XSinkConsumer".to_string(),
            sc_instance_name: "sink".to_string(),
            bindings: vec![bind_in("top.bus", "bus_in", ScPortType::ScUint(8))],
            ..LockstepConfig::default()
        })
        .unwrap();
        assert_ne!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let ev = &res.x_guard_events[0];
        assert!(ev.has_z);
        assert_eq!(ev.xz_bit_count, 8);
        assert_eq!(ev.coerced_value.to_u64(), Some(0));
    }

    /// [T1-F08-03] Partial `X` bit (`bit 0`) in 64-bit SV vector → `sc_uint<64>` detected via `eff_xz != 0`.
    #[test]
    fn t1_f08_03_partial_x_bit_in_64bit_vector_detected() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic [63:0] u64_bus;
    initial begin
        u64_bus = 64'hFFFF_0000_0000_0000;
        #10;
        u64_bus = {63'h7FFF_8000_0000_0000, 1'bx};
        #10;
        $finish;
    end
endmodule
";
        let mut opts = SimOptions::from_source("xg_u64_bit0.sv", sv, 50);
        opts.frontend.tops.push("top".to_string());
        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_module_type: "SigTypesProbe".to_string(),
            sc_instance_name: "probe".to_string(),
            bindings: vec![bind_in("top.u64_bus", "in_u64", ScPortType::ScUint(64))],
            ..LockstepConfig::default()
        })
        .unwrap();
        assert_eq!(res.x_guard_events.len(), 1);
        assert!(res.x_guard_events[0].has_x);
        assert_eq!(res.x_guard_events[0].xz_bit_count, 1);
        assert_eq!(res.x_guard_events[0].xz_bits, vec![0]);
    }

    /// [T1-F08-04] Clean known 4-state SV `0/1` (`8'hA5`) → `sc_uint<8>` emits zero `XGuardEvent`s.
    #[test]
    fn t1_f08_04_clean_4state_known_to_2state_sc_zero_violations() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let dut_src =
            std::fs::read_to_string(fixture_path("x_leak_guard/rtl/x_pipe_dut.sv")).unwrap();
        let tb_clean = r"
module tb_clean_xpipe;
    logic clk = 1'b0;
    always #5 clk = ~clk;
    logic rst_n = 1'b0;
    logic inject_x = 1'b0;
    logic [7:0] din = 8'hA5;
    logic [7:0] rtl_bus;
    logic [7:0] dout;
    logic parity;
    x_pipe_dut u_dut(.clk(clk), .rst_n(rst_n), .inject_x(inject_x), .din(din), .rtl_bus(rtl_bus), .dout(dout), .parity(parity));
    initial begin
        #10 rst_n = 1'b1;
        #30 $finish;
    end
endmodule
";
        let combined = format!("{dut_src}\n{tb_clean}\n");
        let mut opts = SimOptions::from_source("clean_xpipe.sv", &combined, 100);
        opts.frontend.tops.push("tb_clean_xpipe".to_string());
        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_module_type: "XSinkConsumer".to_string(),
            sc_instance_name: "sink".to_string(),
            bindings: vec![bind_in(
                "tb_clean_xpipe.u_dut.rtl_bus",
                "bus_in",
                ScPortType::ScUint(8),
            )],
            ..LockstepConfig::default()
        })
        .unwrap();
        assert_eq!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert_eq!(
            diff.x_guard_violations,
            [] as [svrun_wavedb::XGuardViolation; 0]
        );
    }

    /// [T1-F08-05] 4-state SV (`4'b01XZ`) → 4-state `sc_lv<72>` / `sc_logic` emits zero X-guard events.
    #[test]
    fn t1_f08_05_four_state_to_sc_lv_or_sc_logic_no_xguard() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = sig_types_lockstep();
        assert_eq!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert_eq!(
            diff.x_guard_violations,
            [] as [svrun_wavedb::XGuardViolation; 0]
        );
    }

    /// [T2-F06-01] 1-bit `ScUint(1)` (`0`, `1`) and `ScInt(1)` (`0`, `-1`) exact masking and sign preservation.
    #[test]
    fn t2_f06_01_1bit_sc_uint_and_sc_int_boundary_values() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::new();
        let p_u1 = bridge
            .create_standalone_signal(
                &mut rt,
                "u1",
                BindingDirection::InOut,
                ScPortType::ScUint(1),
            )
            .unwrap();
        let p_i1 = bridge
            .create_standalone_signal(&mut rt, "i1", BindingDirection::InOut, ScPortType::ScInt(1))
            .unwrap();

        bridge
            .write_port_logic4(&mut rt, p_u1, &Logic4::from_u64(1, false, 1), 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, p_i1, &Logic4::from_i64(1, true, -1), 0, 0, true)
            .unwrap();
        rt.elaborate().unwrap();
        while rt.step_delta().unwrap() {}

        assert_eq!(
            bridge.read_port_logic4(&rt, p_u1).unwrap().to_u64(),
            Some(1)
        );
        let i1_read = bridge.read_port_logic4(&rt, p_i1).unwrap();
        assert_eq!(sv_words_to_i64(i1_read.val_words(), 1), -1);
    }

    /// [T2-F06-03] Non-word-aligned `sc_lv<72>` and `sc_bv<256>` / `sc_lv<256>` clean top unused bits.
    #[test]
    fn t2_f06_03_wide_72_and_256_clean_tail_zero_garbage_bits() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::new();
        let p_lv72 = bridge
            .create_standalone_signal(
                &mut rt,
                "lv72",
                BindingDirection::InOut,
                ScPortType::ScLv(72),
            )
            .unwrap();
        let p_bv256 = bridge
            .create_standalone_signal(
                &mut rt,
                "bv256",
                BindingDirection::InOut,
                ScPortType::ScBv(256),
            )
            .unwrap();
        let p_lv256 = bridge
            .create_standalone_signal(
                &mut rt,
                "lv256",
                BindingDirection::InOut,
                ScPortType::ScLv(256),
            )
            .unwrap();

        let lv72 = Logic4::from_planes(
            72,
            false,
            vec![0x1111_2222, 0x3333_4444, 0xFFFF_FFAB],
            vec![0, 0, 0xFFFF_FF00],
        );
        let bv256 = Logic4::from_planes(
            256,
            false,
            vec![1, 2, 3, 4, 5, 6, 7, 0x8000_0008],
            vec![0; 8],
        );
        let lv256 = Logic4::from_planes(
            256,
            false,
            vec![1, 2, 3, 4, 5, 6, 7, 0x8000_0008],
            vec![0, 0, 0, 0, 0, 0, 0, 0x8000_0000],
        );

        bridge
            .write_port_logic4(&mut rt, p_lv72, &lv72, 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, p_bv256, &bv256, 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, p_lv256, &lv256, 0, 0, true)
            .unwrap();
        rt.elaborate().unwrap();
        while rt.step_delta().unwrap() {}

        let r72 = bridge.read_port_logic4(&rt, p_lv72).unwrap();
        assert_eq!(r72.val_words()[2], 0xAB);
        assert_eq!(r72.xz_words()[2], 0);
        assert_eq!(bridge.read_port_logic4(&rt, p_bv256).unwrap(), bv256);
        assert_eq!(bridge.read_port_logic4(&rt, p_lv256).unwrap(), lv256);
    }

    /// [T2-F06-04] `sc_int<64>` min/max extremes (`i64::MIN`, `i64::MAX`, `-1`) exact round-trip.
    #[test]
    fn t2_f06_04_sc_int_64_min_max_minus_one_round_trip() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::new();
        let p_i64 = bridge
            .create_standalone_signal(
                &mut rt,
                "i64",
                BindingDirection::InOut,
                ScPortType::ScInt(64),
            )
            .unwrap();
        for (idx, val) in [i64::MIN, i64::MAX, -1].into_iter().enumerate() {
            bridge
                .write_port_logic4(
                    &mut rt,
                    p_i64,
                    &Logic4::from_i64(64, true, val),
                    idx as u64,
                    0,
                    idx == 0,
                )
                .unwrap();
            while rt.step_delta().unwrap() {}
            let got = bridge.read_port_logic4(&rt, p_i64).unwrap();
            assert_eq!(sv_words_to_i64(got.val_words(), 64), val);
        }
    }

    /// [T2-F06-05] Invalid `sv_path`/`sc_port` names and `SC_ONE_WRITER` conflict return `Err(ScError)`.
    #[test]
    fn t2_f06_05_invalid_port_names_and_one_writer_conflict() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let (design, _state, _ids) = make_design(&[("tb.a", 32, false, false)]);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::attach(&mut rt, "CombAluRef", "comb").unwrap();

        let bad_sv = bridge
            .bind_port(
                &mut rt,
                &design,
                bind_in("tb.missing", "a", ScPortType::ScUint(32)),
            )
            .unwrap_err();
        assert!(matches!(bad_sv, ScError::InvalidConfig(_)));

        let bad_sc = bridge
            .bind_port(
                &mut rt,
                &design,
                bind_in("tb.a", "missing_sc_port", ScPortType::ScUint(32)),
            )
            .unwrap_err();
        assert!(matches!(bad_sc, ScError::InvalidConfig(_)));
        drop(bridge);
        drop(rt);

        let mut rt2 = ScRuntime::new(ScConfig::default()).unwrap();
        let _conflict =
            SvrunScModuleBridge::attach(&mut rt2, "OneWriterConflictProbe", "ow").unwrap();
        let err = rt2.elaborate().unwrap_err();
        assert!(matches!(
            err,
            ScError::Report {
                severity: ScSeverity::Error,
                ..
            }
        ));
    }

    /// [T2-F08-01] Single-bit `X` at MSB (bit 63) of `sc_uint<64>` captured in `xz_bits == [63]`.
    #[test]
    fn t2_f08_01_single_bit_x_at_msb_bit_63() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::new();
        let p_u64 = bridge
            .create_standalone_signal(
                &mut rt,
                "u64",
                BindingDirection::SvToSc,
                ScPortType::ScUint(64),
            )
            .unwrap();
        rt.elaborate().unwrap();
        let msb_x = Logic4::from_planes(64, false, vec![0, 0], vec![0, 1u32 << 31]);
        assert!(bridge
            .write_port_logic4(&mut rt, p_u64, &msb_x, 10, 0, false)
            .unwrap());
        assert_eq!(bridge.x_guard_events().len(), 1);
        assert_eq!(bridge.x_guard_events()[0].xz_bits, vec![63]);
        assert!(bridge.x_guard_events()[0].has_x);
    }

    /// [T2-F08-02] Single-bit `Z` at MSB (bit 127) of `sc_bv<128>` flags bit 127 and coerces to `0`.
    #[test]
    fn t2_f08_02_single_bit_z_at_msb_bit_127_of_bv128() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::new();
        let p_bv128 = bridge
            .create_standalone_signal(
                &mut rt,
                "bv128",
                BindingDirection::SvToSc,
                ScPortType::ScBv(128),
            )
            .unwrap();
        rt.elaborate().unwrap();
        let msb_z = Logic4::from_planes(
            128,
            false,
            vec![0, 0, 0, 1u32 << 31],
            vec![0, 0, 0, 1u32 << 31],
        );
        assert!(bridge
            .write_port_logic4(&mut rt, p_bv128, &msb_z, 10, 0, false)
            .unwrap());
        assert_eq!(bridge.x_guard_events()[0].xz_bits, vec![127]);
        assert!(bridge.x_guard_events()[0].has_z);
        assert_eq!(
            bridge.read_port_logic4(&rt, p_bv128).unwrap(),
            Logic4::zero(128, false)
        );
    }

    /// [T2-F08-03] Transient intra-delta `X` cleared before `Postponed` still triggers delta X-guard while `x_origin_summary` stays `None`.
    #[test]
    fn t2_f08_03_transient_intra_delta_x_vs_postponed() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic [31:0] a, b, y;
    logic [2:0]  op;
    logic        zero;
    initial begin
        a = 32'd5; b = 32'd3; op = 3'd0; y = 32'd8; zero = 1'b0;
        #25;
        b = 32'hxxxx_0001;
        #0;
        b = 32'h0000_0001;
        y = 32'd6;
        #10;
        $finish;
    end
endmodule
";
        let res = run_lockstep(&LockstepConfig {
            sim_options: SimOptions::from_source("delta_glitch_xg.sv", sv, 100),
            sc_module_type: "CombAluRef".to_string(),
            sc_instance_name: "comb".to_string(),
            bindings: vec![
                bind_in("top.a", "a", ScPortType::ScUint(32)),
                bind_in("top.b", "b", ScPortType::ScUint(32)),
                bind_in("top.op", "op", ScPortType::ScUint(3)),
            ],
            comparisons: vec![
                cmp("comb.y", "top.y", true),
                cmp("comb.zero", "top.zero", true),
            ],
            ..LockstepConfig::default()
        })
        .unwrap();
        assert!(res
            .x_guard_events
            .iter()
            .any(|v| v.time == 25 && v.signal_path == "top.b" && v.has_x));
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert_eq!(diff.t_div, Some(25));
        assert!(diff
            .x_guard_violations
            .iter()
            .any(|v| v.time == 25 && v.dut_signal == "top.b" && v.has_x));
        assert_eq!(diff.x_origin_summary, None);
    }

    /// [T2-F08-04] `force sig = 8'hXX` trips X-guard and `release` clears it cleanly.
    #[test]
    fn t2_f08_04_force_x_triggers_and_release_clears_xguard() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let (design, mut state, ids) = make_design(&[
            ("tb.bus_in", 8, false, true),
            ("tb.bus_out", 8, false, false),
        ]);
        state.write(ids[0].0 as usize, &Logic4::from_u64(8, false, 0x11));

        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::attach(&mut rt, "XSinkConsumer", "xsink").unwrap();
        bridge
            .bind_port_with_init(
                &mut rt,
                &design,
                Some(&state),
                bind_in("tb.bus_in", "bus_in", ScPortType::ScUint(8)),
            )
            .unwrap();
        let p_out = bridge
            .bind_port(
                &mut rt,
                &design,
                PortBindingSpec {
                    sv_path: "tb.bus_out".to_string(),
                    sc_port: "bus_out".to_string(),
                    direction: BindingDirection::ScToSv,
                    port_type: ScPortType::ScUint(8),
                },
            )
            .unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(bridge.x_guard_events(), []);

        state.force(ids[0].0 as usize, &Logic4::all_x(8, false));
        assert!(bridge.sync_sv_to_sc(&mut rt, &state, 20, 0).unwrap());
        while rt.step_delta().unwrap() {}
        assert_eq!(bridge.x_guard_events().len(), 1);
        assert_eq!(
            bridge.read_port_logic4(&rt, p_out).unwrap().to_u64(),
            Some(0x55)
        );

        state.release(ids[0].0 as usize);
        assert!(!bridge.sync_sv_to_sc(&mut rt, &state, 40, 0).unwrap());
        while rt.step_delta().unwrap() {}
        assert_eq!(bridge.x_guard_events().len(), 1);
        assert_eq!(
            bridge.read_port_logic4(&rt, p_out).unwrap().to_u64(),
            Some(0x11 ^ 0x55)
        );
    }

    /// [T2-F08-05] Mixed `X` and `Z` in same word (`4'b01XZ` → `sc_bv<4>`) captures both `has_x` & `has_z` and `[0, 1]`.
    #[test]
    fn t2_f08_05_mixed_x_and_z_in_4bit_bv() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::new();
        let p_bv4 = bridge
            .create_standalone_signal(
                &mut rt,
                "bv4",
                BindingDirection::SvToSc,
                ScPortType::ScBv(4),
            )
            .unwrap();
        rt.elaborate().unwrap();
        let val = Logic4::from_planes(4, false, vec![0b0101], vec![0b0011]);
        assert!(bridge
            .write_port_logic4(&mut rt, p_bv4, &val, 5, 0, false)
            .unwrap());
        while rt.step_delta().unwrap() {}
        let ev = &bridge.x_guard_events()[0];
        assert!(ev.has_x && ev.has_z);
        assert_eq!(ev.xz_bit_count, 2);
        assert_eq!(ev.xz_bits, vec![0, 1]);
        assert_eq!(
            bridge.read_port_logic4(&rt, p_bv4).unwrap().to_u64(),
            Some(0b0100)
        );
    }

    /// [T3-PW-04] Pairwise (`F4+F8`): `StateBuffer::effective_word` + `force` trips X-guard even when driven is `8'h00`.
    #[test]
    fn t3_pw_04_effective_word_force_blending_with_xguard() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let (design, mut state, ids) = make_design(&[("tb.bus_in", 8, false, true)]);
        state.write(ids[0].0 as usize, &Logic4::from_u64(8, false, 0));
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::attach(&mut rt, "XSinkConsumer", "xsink").unwrap();
        bridge
            .bind_port_with_init(
                &mut rt,
                &design,
                Some(&state),
                bind_in("tb.bus_in", "bus_in", ScPortType::ScUint(8)),
            )
            .unwrap();
        while rt.step_delta().unwrap() {}
        state.force(ids[0].0 as usize, &Logic4::all_x(8, false));
        let layout = state.layout(ids[0].0 as usize).unwrap();
        assert_eq!(state.effective_word(layout.offset), Some((0, 0xFF)));
        assert!(bridge.sync_sv_to_sc(&mut rt, &state, 10, 0).unwrap());
        assert_eq!(bridge.x_guard_events().len(), 1);
    }

    /// [T3-PW-05] Pairwise (`F6+F8`): Wide `sc_lv<128>` propagates `X` alongside `sc_bv<128>` tripping X-guard on `Z`.
    #[test]
    fn t3_pw_05_wide_sc_lv128_and_sc_bv128_mixed_xguard() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic         clk = 1'b0;
    logic         rst_n = 1'b1;
    logic         valid_in = 1'b1;
    logic [127:0] data_in;
    logic [127:0] key_in;
    initial begin
        data_in = 128'h0;
        key_in  = 128'h0;
        #10;
        data_in = {127'h0, 1'bx};
        key_in  = {1'bz, 127'h0};
        #10;
        $finish;
    end
endmodule
";
        let mut opts = SimOptions::from_source("pw05.sv", sv, 50);
        opts.frontend.tops.push("top".to_string());
        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_module_type: "WideCryptoCrcRef".to_string(),
            sc_instance_name: "wide".to_string(),
            bindings: vec![
                bind_in("top.clk", "clk", ScPortType::Bool),
                bind_in("top.rst_n", "rst_n", ScPortType::Bool),
                bind_in("top.valid_in", "valid_in", ScPortType::Bool),
                bind_in("top.data_in", "data_in", ScPortType::ScLv(128)),
                bind_in("top.key_in", "key_in", ScPortType::ScBv(128)),
            ],
            ..LockstepConfig::default()
        })
        .unwrap();
        // Only key_in (ScBv(128)) trips X-guard on bit 127 Z; data_in (ScLv(128)) does not!
        assert_ne!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        assert!(res
            .x_guard_events
            .iter()
            .all(|e| e.signal_path == "top.key_in" && e.has_z && e.xz_bits == vec![127]));
    }

    /// [T3-PW-06] Pairwise (`F5+F6`): Closed-loop `sc_lv<72>` bidirectional handshake (`SvToSc` + `ScToSv`) converges before `Postponed`.
    #[test]
    fn t3_pw_06_sc_lv72_closed_loop_delta_convergence() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let sv = r"
module top;
    logic [71:0] req;
    logic [71:0] ack;
    initial begin
        req = 72'd0;
        #10;
        req = {8'h5A, 32'hCAFE_BABE, 30'd0, 2'bxz};
        #10;
        $finish;
    end
endmodule
";
        let mut opts = SimOptions::from_source("pw06_lv72_loop.sv", sv, 50);
        opts.frontend.tops.push("top".to_string());
        let res = run_lockstep(&LockstepConfig {
            sim_options: opts,
            sc_module_type: "SigTypesProbe".to_string(),
            sc_instance_name: "probe".to_string(),
            bindings: vec![
                bind_in("top.req", "in_lv72", ScPortType::ScLv(72)),
                PortBindingSpec {
                    sv_path: "top.ack".to_string(),
                    sc_port: "out_lv72".to_string(),
                    direction: BindingDirection::ScToSv,
                    port_type: ScPortType::ScLv(72),
                },
            ],
            ..LockstepConfig::default()
        })
        .unwrap();
        assert_eq!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let ack_id = res.dut_wavedb.signal_id("top.ack").unwrap();
        let val = res.dut_wavedb.value_at(ack_id, 10).unwrap();
        assert_eq!(val.bit(0), svrun::svrun_wavedb::WaveBit4::Z);
        assert_eq!(val.bit(1), svrun::svrun_wavedb::WaveBit4::X);
        assert_eq!(val.val_words()[1], 0xCAFE_BABE);
    }

    /// [T3-PW-16] Pairwise (`F6+F9+F10`): Full `sig_types_probe` 9-port mixed-width/sign suite compares cleanly (`compared_ports == 9`).
    #[test]
    fn t3_pw_16_sig_types_probe_full_9port_lockstep_equivalence() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let res = sig_types_lockstep();
        assert!(!res.sc_retired);
        assert!(res.sim_output.stdout.contains("PASS tb_sig_types"));
        assert_eq!(res.x_guard_events, [] as [svrun_sc::XGuardEvent; 0]);
        let EvidencePayload::DiffTraces(diff) = &res.evidence.payload else {
            panic!("expected DiffTraces");
        };
        assert!(diff.equivalent);
        assert_eq!(diff.compared_ports, 9);
        assert_eq!(diff.divergences, [] as [svrun_wavedb::DivergenceEntry; 0]);
    }
}
