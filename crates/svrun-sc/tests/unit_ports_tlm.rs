//! Unit and module tests for `svrun-sc` planar `StateBuffer` port bindings,
//! TLM-2.0 `b_transport` + `QuantumKeeper`, and automatic SV→SC two-state X-guards.

#![forbid(unsafe_code)]
#![allow(clippy::similar_names)]

use svrun::ir::{ScopeId, SignalDecl, SignalId, SimDesign};
use svrun::value::NetKind;
use svrun::{Bit4, Logic4, StateBuffer};
use svrun_sc::{
    bit4_to_sc_logic_raw, coerce_planar_words_in_place, i64_to_sv_words, inspect_planar_words,
    read_and_guard_signal, read_sv_signal_for_tlm, sc_logic_raw_to_bit4, sc_lv_to_sv_words,
    sv_to_sc_lv_words, sv_words_to_i64, sv_words_to_u64, systemc_available, u64_to_sv_words,
    ScConfig, ScError, ScPortType, ScRuntime, SvrunScModuleBridge, TlmCmd, TlmInitiatorBridge,
    TlmStatus, TlmTxn, XGuardLog,
};
#[cfg(svrun_has_systemc)]
use svrun_sc::{BindingDirection, PortBindingSpec, QuantumKeeper, TlmTargetBridge};

fn make_test_design(specs: &[(&str, u32, bool, bool)]) -> (SimDesign, StateBuffer, Vec<SignalId>) {
    let mut design = SimDesign {
        top: "tb".to_string(),
        ..SimDesign::default()
    };
    let mut buf_specs = Vec::with_capacity(specs.len());
    let mut ids = Vec::with_capacity(specs.len());
    for (idx, &(path, width, signed, four_state)) in specs.iter().enumerate() {
        let id = SignalId(idx as u32);
        let name = path.rsplit('.').next().unwrap_or(path).to_string();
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
            init: if four_state {
                Logic4::all_x(width, signed)
            } else {
                Logic4::zero(width, signed)
            },
        });
        design.signal_by_path.insert(path.to_string(), id);
        let init = if four_state {
            Logic4::all_x(width, signed)
        } else {
            Logic4::zero(width, signed)
        };
        buf_specs.push((width, signed, four_state, init));
        ids.push(id);
    }
    let state = StateBuffer::from_inits(&buf_specs);
    (design, state, ids)
}

#[test]
fn test_port_type_validation_and_width_limits() {
    assert!(ScPortType::Bool.validate().is_ok());
    assert!(ScPortType::ScLogic.validate().is_ok());
    assert!(ScPortType::ScUint(1).validate().is_ok());
    assert!(ScPortType::ScUint(64).validate().is_ok());
    assert!(ScPortType::ScInt(1).validate().is_ok());
    assert!(ScPortType::ScInt(64).validate().is_ok());
    assert!(ScPortType::ScBv(128).validate().is_ok());
    assert!(ScPortType::ScLv(72).validate().is_ok());

    for bad in [
        ScPortType::ScUint(0),
        ScPortType::ScUint(65),
        ScPortType::ScInt(0),
        ScPortType::ScInt(65),
        ScPortType::ScBv(0),
        ScPortType::ScLv(0),
    ] {
        assert!(
            matches!(bad.validate(), Err(ScError::InvalidConfig(_))),
            "expected InvalidConfig for {bad:?}"
        );
    }
}

#[test]
fn test_planar_lv_mapping_and_signed_word_helpers() {
    // Bit 0: 0 (0,0) -> (d=0, c=0)
    // Bit 1: 1 (1,0) -> (d=1, c=0)
    // Bit 2: X (0,1) -> (d=1, c=1)
    // Bit 3: Z (1,1) -> (d=0, c=1)
    let val = [0xFFFF_FFFAu32, 0xCAFE_BABEu32, 0xFFFF_FF55u32];
    let xz = [0x0000_000Cu32, 0x0000_0000u32, 0xFFFF_FF00u32];
    let mut data = Vec::new();
    let mut ctrl = Vec::new();
    sv_to_sc_lv_words(&val, &xz, 72, &mut data, &mut ctrl);

    assert_eq!(data.len(), 3);
    assert_eq!(ctrl.len(), 3);
    assert_eq!(data[0], 0b0110 | (0xFFFF_FFF0u32)); // bit2 X->d=1, bit3 Z->d=0, bit1=1, bit0=0
    assert_eq!(ctrl[0], 0b1100);
    assert_eq!(data[2] & 0xFFFF_FF00, 0);
    assert_eq!(ctrl[2] & 0xFFFF_FF00, 0);

    let mut back_val = Vec::new();
    let mut back_xz = Vec::new();
    sc_lv_to_sv_words(&data, &ctrl, 72, &mut back_val, &mut back_xz);
    assert_eq!(back_val[0], val[0]);
    assert_eq!(back_xz[0], xz[0]);
    assert_eq!(back_val[1], val[1]);
    assert_eq!(back_xz[1], xz[1]);
    assert_eq!(back_val[2], val[2] & 0xFF);
    assert_eq!(back_xz[2], 0);

    assert_eq!(bit4_to_sc_logic_raw(Bit4::Zero), 0);
    assert_eq!(bit4_to_sc_logic_raw(Bit4::One), 1);
    assert_eq!(bit4_to_sc_logic_raw(Bit4::Z), 2);
    assert_eq!(bit4_to_sc_logic_raw(Bit4::X), 3);
    assert_eq!(sc_logic_raw_to_bit4(2), Bit4::Z);
    assert_eq!(sc_logic_raw_to_bit4(3), Bit4::X);

    // 1-bit and 64-bit signed preservation
    let w1_neg = i64_to_sv_words(-1, 1);
    assert_eq!(w1_neg, vec![1]);
    assert_eq!(sv_words_to_i64(&w1_neg, 1), -1);

    let w16_neg = i64_to_sv_words(-4, 16);
    assert_eq!(w16_neg, vec![0xFFFC]);
    assert_eq!(sv_words_to_i64(&w16_neg, 16), -4);

    let w64_min = i64_to_sv_words(i64::MIN, 64);
    assert_eq!(sv_words_to_i64(&w64_min, 64), i64::MIN);
    let w64_max = i64_to_sv_words(i64::MAX, 64);
    assert_eq!(sv_words_to_i64(&w64_max, 64), i64::MAX);

    let u33 = u64_to_sv_words(0x1_DEAD_BEEFu64, 33);
    assert_eq!(sv_words_to_u64(&u33, 33), 0x1_DEAD_BEEFu64);
}

#[test]
fn test_xguard_inspection_coercion_force_and_tlm_readback() {
    // 4'b01XZ -> bit0=Z(v=1,x=1), bit1=X(v=0,x=1), bit2=1(v=1,x=0), bit3=0(v=0,x=0)
    let mut val = [0b0101u32 | 0xFFFF_FFF0];
    let mut xz = [0b0011u32 | 0xFFFF_FFF0];
    let summary = inspect_planar_words(&val, &xz, 4, 32).expect("expected X/Z summary");
    assert!(summary.has_x);
    assert!(summary.has_z);
    assert_eq!(summary.xz_bit_count, 2);
    assert_eq!(summary.xz_bits, vec![0, 1]);

    coerce_planar_words_in_place(&mut val, &mut xz, 4);
    assert_eq!(val[0], 0b0100);
    assert_eq!(xz[0], 0);
    assert!(inspect_planar_words(&val, &xz, 4, 32).is_none());

    // MSB bit 63 X and bit 127 Z detection
    let sum64 = inspect_planar_words(&[0, 0], &[0, 1u32 << 31], 64, 32).unwrap();
    assert!(sum64.has_x);
    assert!(!sum64.has_z);
    assert_eq!(sum64.xz_bits, vec![63]);

    let sum128 =
        inspect_planar_words(&[0, 0, 0, 1u32 << 31], &[0, 0, 0, 1u32 << 31], 128, 32).unwrap();
    assert!(!sum128.has_x);
    assert!(sum128.has_z);
    assert_eq!(sum128.xz_bits, vec![127]);

    // StateBuffer force + SV->TLM readback X-guard
    let (_design, mut state, ids) = make_test_design(&[("tb.bus", 8, false, true)]);
    state.write(ids[0].0 as usize, &Logic4::from_u64(8, false, 0xA5));

    let mut log = XGuardLog::new();
    let bytes_clean = read_sv_signal_for_tlm(
        &state,
        ids[0],
        "tb.bus",
        "regbank.target_socket",
        10,
        0,
        4,
        &mut log,
    )
    .unwrap();
    assert_eq!(bytes_clean, vec![0xA5, 0, 0, 0]);
    assert!(log.is_empty());

    // Force bit 0=Z, bit 1=X while keeping upper bits known 0xA4
    let forced = Logic4::from_planes(8, false, vec![0xA5], vec![0b0011]);
    state.force(ids[0].0 as usize, &forced);

    let bytes_coerced = read_sv_signal_for_tlm(
        &state,
        ids[0],
        "tb.bus",
        "regbank.target_socket",
        20,
        1,
        4,
        &mut log,
    )
    .unwrap();
    assert_eq!(bytes_coerced, vec![0xA4, 0, 0, 0]);
    assert_eq!(log.len(), 1);
    let ev = &log.events()[0];
    assert_eq!(ev.time, 20);
    assert_eq!(ev.delta, 1);
    assert!(ev.has_x && ev.has_z);
    assert_eq!(ev.xz_bit_count, 2);
    assert_eq!(ev.xz_bits, vec![0, 1]);
    assert_eq!(ev.format_xz_bits(), "0,1");

    let wv = ev.to_wavedb_violation("ref.bus");
    assert_eq!(wv.time, 20);
    assert_eq!(wv.dut_signal, "tb.bus");
    assert_eq!(wv.ref_signal, "ref.bus");
    assert_eq!(wv.xz_bits, vec![0, 1]);

    // Also verify read_and_guard_signal with enforce_two_state = false passes 4-state untouched
    let mut ov = Vec::new();
    let mut ox = Vec::new();
    let (tripped, ev_opt) = read_and_guard_signal(
        &state,
        ids[0],
        "tb.bus",
        "lv_port",
        Some(ScPortType::ScLv(8)),
        30,
        0,
        false,
        &mut ov,
        &mut ox,
    )
    .unwrap();
    assert!(!tripped);
    assert!(ev_opt.is_none());
    assert_eq!(ov, vec![0xA5]);
    assert_eq!(ox, vec![0b0011]);
}

#[cfg(not(svrun_has_systemc))]
#[test]
fn test_stub_mode_m3_apis_return_unsupported() {
    assert!(!systemc_available());
    assert!(matches!(
        ScRuntime::new(ScConfig::default()),
        Err(ScError::Unsupported(_))
    ));
    let mut bridge = SvrunScModuleBridge::new();
    assert_eq!(bridge.x_guard_events(), []);
    assert_eq!(bridge.drain_x_guard_events(), []);
    let txn = TlmTxn::write(0x10, vec![1, 2, 3, 4])
        .with_byte_enable(vec![0xFF; 4])
        .with_delay_ps(100)
        .with_streaming_width(4);
    assert_eq!(txn.cmd, TlmCmd::Write);
    assert!(!txn.status.is_ok());
    assert_eq!(txn.status, TlmStatus::Incomplete);
    assert!(Option::<TlmInitiatorBridge>::None.is_none());
}

#[cfg(svrun_has_systemc)]
mod systemc_active {
    use super::*;
    use std::cell::RefCell;
    use std::collections::BTreeMap;
    use std::rc::Rc;
    use std::sync::{Mutex, PoisonError};

    static RETIRE_OBSERVATION_LOCK: Mutex<()> = Mutex::new(());

    #[test]
    fn test_standalone_all_six_port_types_and_wide_clean_tail() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        assert!(systemc_available());
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::new();

        let p_bool = bridge
            .create_standalone_signal(&mut rt, "s_bool", BindingDirection::InOut, ScPortType::Bool)
            .unwrap();
        let p_u1 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_u1",
                BindingDirection::InOut,
                ScPortType::ScUint(1),
            )
            .unwrap();
        let p_u64 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_u64",
                BindingDirection::InOut,
                ScPortType::ScUint(64),
            )
            .unwrap();
        let p_i1 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_i1",
                BindingDirection::InOut,
                ScPortType::ScInt(1),
            )
            .unwrap();
        let p_i64 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_i64",
                BindingDirection::InOut,
                ScPortType::ScInt(64),
            )
            .unwrap();
        let p_bv128 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_bv128",
                BindingDirection::InOut,
                ScPortType::ScBv(128),
            )
            .unwrap();
        let p_lv72 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_lv72",
                BindingDirection::InOut,
                ScPortType::ScLv(72),
            )
            .unwrap();
        let p_lv256 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_lv256",
                BindingDirection::InOut,
                ScPortType::ScLv(256),
            )
            .unwrap();
        let p_logic = bridge
            .create_standalone_signal(
                &mut rt,
                "s_logic",
                BindingDirection::InOut,
                ScPortType::ScLogic,
            )
            .unwrap();

        bridge
            .write_port_logic4(&mut rt, p_bool, &Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, p_u1, &Logic4::from_u64(1, false, 1), 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(
                &mut rt,
                p_u64,
                &Logic4::from_u64(64, false, 0x8000_0000_0000_0001),
                0,
                0,
                true,
            )
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, p_i1, &Logic4::from_i64(1, true, -1), 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(
                &mut rt,
                p_i64,
                &Logic4::from_i64(64, true, i64::MIN),
                0,
                0,
                true,
            )
            .unwrap();
        let bv128_val = Logic4::from_planes(
            128,
            false,
            vec![0x1122_3344, 0x5566_7788, 0x99AA_BBCC, 0xDDEE_FF00],
            vec![0; 4],
        );
        bridge
            .write_port_logic4(&mut rt, p_bv128, &bv128_val, 0, 0, true)
            .unwrap();

        // 72-bit 4-state pattern with intentional dirty upper bits -> masked by clean_tail
        let lv72_val = Logic4::from_planes(
            72,
            false,
            vec![0x0000_000D, 0xCAFE_BABE, 0xFFFF_FF5A],
            vec![0x0000_000C, 0x0000_0000, 0xFFFF_FF0F],
        );
        bridge
            .write_port_logic4(&mut rt, p_lv72, &lv72_val, 0, 0, true)
            .unwrap();

        let lv256_val = Logic4::from_planes(
            256,
            false,
            vec![1, 2, 3, 4, 5, 6, 7, 0x8000_0008],
            vec![0, 0, 0, 0, 0, 0, 0, 0x8000_0000],
        );
        bridge
            .write_port_logic4(&mut rt, p_lv256, &lv256_val, 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, p_logic, &Logic4::all_z(1, false), 0, 0, true)
            .unwrap();

        rt.elaborate().unwrap();
        assert!(!rt.step_delta().unwrap());

        assert_eq!(
            bridge.read_port_logic4(&rt, p_bool).unwrap().to_u64(),
            Some(1)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_u1).unwrap().to_u64(),
            Some(1)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_u64).unwrap().to_u64(),
            Some(0x8000_0000_0000_0001)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_i1).unwrap().val_words(),
            &[1]
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_i64).unwrap().to_u64(),
            Some(i64::MIN as u64)
        );
        assert_eq!(bridge.read_port_logic4(&rt, p_bv128).unwrap(), bv128_val);
        assert_eq!(bridge.read_port_logic4(&rt, p_lv72).unwrap(), lv72_val);
        assert_eq!(bridge.read_port_logic4(&rt, p_lv256).unwrap(), lv256_val);
        assert_eq!(
            bridge.read_port_logic4(&rt, p_logic).unwrap().bit(0),
            Bit4::Z
        );

        // Delta update: write SC_LOGIC_X and i64::MAX
        bridge
            .write_port_logic4(&mut rt, p_logic, &Logic4::all_x(1, false), 1, 0, false)
            .unwrap();
        bridge
            .write_port_logic4(
                &mut rt,
                p_i64,
                &Logic4::from_i64(64, true, i64::MAX),
                1,
                0,
                false,
            )
            .unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(
            bridge.read_port_logic4(&rt, p_logic).unwrap().bit(0),
            Bit4::X
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_i64).unwrap().to_u64(),
            Some(i64::MAX as u64)
        );
        assert_eq!(bridge.x_guard_events(), []);
        drop(rt);
        assert!(!ScRuntime::last_teardown_retired());
    }

    #[test]
    fn test_sig_types_probe_full_nine_port_round_trip() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::attach(&mut rt, "SigTypesProbe", "probe").unwrap();
        assert_eq!(bridge.module_port_count(&rt).unwrap(), 18);

        let in_bool = bridge
            .bind_sc_port(
                &mut rt,
                "in_bool",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let out_bool = bridge
            .bind_sc_port(
                &mut rt,
                "out_bool",
                BindingDirection::ScToSv,
                ScPortType::Bool,
            )
            .unwrap();
        let in_u1 = bridge
            .bind_sc_port(
                &mut rt,
                "in_u1",
                BindingDirection::SvToSc,
                ScPortType::ScUint(1),
            )
            .unwrap();
        let out_u1 = bridge
            .bind_sc_port(
                &mut rt,
                "out_u1",
                BindingDirection::ScToSv,
                ScPortType::ScUint(1),
            )
            .unwrap();
        let in_u32 = bridge
            .bind_sc_port(
                &mut rt,
                "in_u32",
                BindingDirection::SvToSc,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let out_u32 = bridge
            .bind_sc_port(
                &mut rt,
                "out_u32",
                BindingDirection::ScToSv,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let in_u64 = bridge
            .bind_sc_port(
                &mut rt,
                "in_u64",
                BindingDirection::SvToSc,
                ScPortType::ScUint(64),
            )
            .unwrap();
        let out_u64 = bridge
            .bind_sc_port(
                &mut rt,
                "out_u64",
                BindingDirection::ScToSv,
                ScPortType::ScUint(64),
            )
            .unwrap();
        let in_i16 = bridge
            .bind_sc_port(
                &mut rt,
                "in_i16",
                BindingDirection::SvToSc,
                ScPortType::ScInt(16),
            )
            .unwrap();
        let out_i16 = bridge
            .bind_sc_port(
                &mut rt,
                "out_i16",
                BindingDirection::ScToSv,
                ScPortType::ScInt(16),
            )
            .unwrap();
        let in_i64 = bridge
            .bind_sc_port(
                &mut rt,
                "in_i64",
                BindingDirection::SvToSc,
                ScPortType::ScInt(64),
            )
            .unwrap();
        let out_i64 = bridge
            .bind_sc_port(
                &mut rt,
                "out_i64",
                BindingDirection::ScToSv,
                ScPortType::ScInt(64),
            )
            .unwrap();
        let in_bv128 = bridge
            .bind_sc_port(
                &mut rt,
                "in_bv128",
                BindingDirection::SvToSc,
                ScPortType::ScBv(128),
            )
            .unwrap();
        let out_bv128 = bridge
            .bind_sc_port(
                &mut rt,
                "out_bv128",
                BindingDirection::ScToSv,
                ScPortType::ScBv(128),
            )
            .unwrap();
        let in_lv72 = bridge
            .bind_sc_port(
                &mut rt,
                "in_lv72",
                BindingDirection::SvToSc,
                ScPortType::ScLv(72),
            )
            .unwrap();
        let out_lv72 = bridge
            .bind_sc_port(
                &mut rt,
                "out_lv72",
                BindingDirection::ScToSv,
                ScPortType::ScLv(72),
            )
            .unwrap();
        let in_l = bridge
            .bind_sc_port(
                &mut rt,
                "in_l",
                BindingDirection::SvToSc,
                ScPortType::ScLogic,
            )
            .unwrap();
        let out_l = bridge
            .bind_sc_port(
                &mut rt,
                "out_l",
                BindingDirection::ScToSv,
                ScPortType::ScLogic,
            )
            .unwrap();

        bridge
            .write_port_logic4(&mut rt, in_bool, &Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, in_u1, &Logic4::from_u64(1, false, 1), 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(
                &mut rt,
                in_u32,
                &Logic4::from_u64(32, false, u64::from(u32::MAX)),
                0,
                0,
                true,
            )
            .unwrap();
        bridge
            .write_port_logic4(
                &mut rt,
                in_u64,
                &Logic4::from_u64(64, false, 0x8000_0000_0000_0001),
                0,
                0,
                true,
            )
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, in_i16, &Logic4::from_i64(16, true, -4), 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, in_i64, &Logic4::from_i64(64, true, -7), 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(
                &mut rt,
                in_bv128,
                &Logic4::from_planes(
                    128,
                    false,
                    vec![0x1122_3344, 0x5566_7788, 0x99AA_BBCC, 0xDDEE_FF00],
                    vec![0; 4],
                ),
                0,
                0,
                true,
            )
            .unwrap();
        let lv72 = Logic4::from_planes(
            72,
            false,
            vec![0b1010, 0xDEAD_BEEF, 0x5A],
            vec![0b1100, 0, 0xA5],
        );
        bridge
            .write_port_logic4(&mut rt, in_lv72, &lv72, 0, 0, true)
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, in_l, &Logic4::all_x(1, false), 0, 0, true)
            .unwrap();

        while rt.step_delta().unwrap() {}

        assert_eq!(
            bridge.read_port_logic4(&rt, out_bool).unwrap().to_u64(),
            Some(0)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, out_u1).unwrap().to_u64(),
            Some(0)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, out_u32).unwrap().to_u64(),
            Some(0)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, out_u64).unwrap().to_u64(),
            Some(0x8000_0000_0000_0001 ^ 0xA5A5_A5A5_5A5A_5A5A)
        );
        assert_eq!(
            sv_words_to_i64(
                bridge.read_port_logic4(&rt, out_i16).unwrap().val_words(),
                16
            ),
            -7
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, out_i64).unwrap().to_u64(),
            Some(0)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, out_bv128).unwrap().val_words(),
            &[
                !0x1122_3344u32,
                !0x5566_7788u32,
                !0x99AA_BBCCu32,
                !0xDDEE_FF00u32
            ]
        );
        assert_eq!(bridge.read_port_logic4(&rt, out_lv72).unwrap(), lv72);
        assert_eq!(bridge.read_port_logic4(&rt, out_l).unwrap().bit(0), Bit4::X);

        // Second vector: i64::MIN and SC_LOGIC_Z
        bridge
            .write_port_logic4(
                &mut rt,
                in_i64,
                &Logic4::from_i64(64, true, i64::MIN),
                1,
                0,
                false,
            )
            .unwrap();
        bridge
            .write_port_logic4(&mut rt, in_l, &Logic4::all_z(1, false), 1, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}

        assert_eq!(
            sv_words_to_i64(
                bridge.read_port_logic4(&rt, out_i64).unwrap().val_words(),
                64
            ),
            i64::MIN + 7
        );
        assert_eq!(bridge.read_port_logic4(&rt, out_l).unwrap().bit(0), Bit4::Z);
        assert_eq!(bridge.x_guard_events(), []);
    }

    #[test]
    fn test_t0_clk_one_init_no_spurious_posedge_and_pre_initial_xguard() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let (design, mut state, ids) = make_test_design(&[
            ("tb.clk", 1, false, true),
            ("tb.posedge_count", 32, false, false),
            ("tb.saw_t0_posedge", 1, false, false),
            ("tb.uninit_bus", 4, false, true),
        ]);
        // Set clk = 1 at t=0 before elaboration; uninit_bus remains 4'bXXXX.
        state.write(ids[0].0 as usize, &Logic4::from_bool(true));

        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge =
            SvrunScModuleBridge::attach(&mut rt, "ClockEdgeProbe", "clk_probe").unwrap();

        let p_clk = bridge
            .bind_port_with_init(
                &mut rt,
                &design,
                Some(&state),
                PortBindingSpec {
                    sv_path: "tb.clk".to_string(),
                    sc_port: "clk".to_string(),
                    direction: BindingDirection::SvToSc,
                    port_type: ScPortType::Bool,
                },
            )
            .unwrap();
        let p_cnt = bridge
            .bind_port(
                &mut rt,
                &design,
                PortBindingSpec {
                    sv_path: "tb.posedge_count".to_string(),
                    sc_port: "posedge_count".to_string(),
                    direction: BindingDirection::ScToSv,
                    port_type: ScPortType::ScUint(32),
                },
            )
            .unwrap();
        let p_saw = bridge
            .bind_port(
                &mut rt,
                &design,
                PortBindingSpec {
                    sv_path: "tb.saw_t0_posedge".to_string(),
                    sc_port: "saw_t0_posedge".to_string(),
                    direction: BindingDirection::ScToSv,
                    port_type: ScPortType::Bool,
                },
            )
            .unwrap();

        // Pre-seeding an uninitialized 4'bXXXX signal onto a 2-state standalone port must NOT
        // record a spurious pre-initial XGuardEvent, and coerces to 0 cleanly.
        let p_uninit = bridge
            .create_standalone_signal(
                &mut rt,
                "uninit_u4",
                BindingDirection::SvToSc,
                ScPortType::ScUint(4),
            )
            .unwrap();
        assert!(!bridge
            .write_port_logic4(&mut rt, p_uninit, &Logic4::all_x(4, false), 0, 0, true)
            .unwrap());
        assert_eq!(bridge.x_guard_events(), []);

        rt.elaborate().unwrap();
        while rt.step_delta().unwrap() {}

        assert_eq!(
            bridge.read_port_logic4(&rt, p_cnt).unwrap().to_u64(),
            Some(0)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_saw).unwrap().to_u64(),
            Some(0)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_clk).unwrap().to_u64(),
            Some(1)
        );

        // Falling edge 1->0 does not trigger posedge
        state.write(ids[0].0 as usize, &Logic4::from_bool(false));
        bridge.sync_sv_to_sc(&mut rt, &state, 5, 0).unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(
            bridge.read_port_logic4(&rt, p_cnt).unwrap().to_u64(),
            Some(0)
        );

        // Rising edge 0->1 triggers exactly 1 posedge
        state.write(ids[0].0 as usize, &Logic4::from_bool(true));
        bridge.sync_sv_to_sc(&mut rt, &state, 10, 0).unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(
            bridge.read_port_logic4(&rt, p_cnt).unwrap().to_u64(),
            Some(1)
        );

        let mut writes = Vec::new();
        bridge.sync_sc_to_sv(&rt, &mut writes).unwrap();
        assert!(writes
            .iter()
            .any(|(id, v)| *id == ids[1] && v.to_u64() == Some(1)));
        drop(bridge);
        drop(rt);

        // Pre-initial StateBuffer 8'hXX bound via bind_port_with_init on XSinkConsumer
        let (x_design, x_state, _x_ids) = make_test_design(&[
            ("tb.bus_in", 8, false, true),
            ("tb.bus_out", 8, false, false),
        ]);
        let mut rt_init = ScRuntime::new(ScConfig::default()).unwrap();
        let mut x_bridge =
            SvrunScModuleBridge::attach(&mut rt_init, "XSinkConsumer", "xsink_init").unwrap();
        x_bridge
            .bind_port_with_init(
                &mut rt_init,
                &x_design,
                Some(&x_state),
                PortBindingSpec {
                    sv_path: "tb.bus_in".to_string(),
                    sc_port: "bus_in".to_string(),
                    direction: BindingDirection::SvToSc,
                    port_type: ScPortType::ScUint(8),
                },
            )
            .unwrap();
        let x_out = x_bridge
            .bind_port(
                &mut rt_init,
                &x_design,
                PortBindingSpec {
                    sv_path: "tb.bus_out".to_string(),
                    sc_port: "bus_out".to_string(),
                    direction: BindingDirection::ScToSv,
                    port_type: ScPortType::ScUint(8),
                },
            )
            .unwrap();
        assert_eq!(x_bridge.x_guard_events(), []);
        while rt_init.step_delta().unwrap() {}
        assert_eq!(
            x_bridge.read_port_logic4(&rt_init, x_out).unwrap().to_u64(),
            Some(0x55)
        );
        // Subsequent delta crossing with 8'hXX DOES record an XGuardEvent.
        assert!(x_bridge
            .sync_sv_to_sc(&mut rt_init, &x_state, 0, 1)
            .unwrap());
        assert_eq!(x_bridge.x_guard_events().len(), 1);
    }

    #[test]
    fn test_x_sink_consumer_sv_to_sc_xguard_and_force_blending() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let (design, mut state, ids) = make_test_design(&[
            ("tb.bus_in", 8, false, true),
            ("tb.bus_out", 8, false, false),
            ("tb.nonzero", 1, false, false),
        ]);
        state.write(ids[0].0 as usize, &Logic4::from_u64(8, false, 0x2A));

        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::attach(&mut rt, "XSinkConsumer", "xsink").unwrap();

        bridge
            .bind_port_with_init(
                &mut rt,
                &design,
                Some(&state),
                PortBindingSpec {
                    sv_path: "tb.bus_in".to_string(),
                    sc_port: "bus_in".to_string(),
                    direction: BindingDirection::SvToSc,
                    port_type: ScPortType::ScUint(8),
                },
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
        let p_nz = bridge
            .bind_port(
                &mut rt,
                &design,
                PortBindingSpec {
                    sv_path: "tb.nonzero".to_string(),
                    sc_port: "nonzero".to_string(),
                    direction: BindingDirection::ScToSv,
                    port_type: ScPortType::Bool,
                },
            )
            .unwrap();

        while rt.step_delta().unwrap() {}
        assert_eq!(bridge.x_guard_events(), []);
        assert_eq!(
            bridge.read_port_logic4(&rt, p_out).unwrap().to_u64(),
            Some(0x2A ^ 0x55)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_nz).unwrap().to_u64(),
            Some(1)
        );

        // Drive mixed 8'b0000_00XZ
        state.write(
            ids[0].0 as usize,
            &Logic4::from_planes(8, false, vec![0b01], vec![0b11]),
        );
        assert!(bridge.sync_sv_to_sc(&mut rt, &state, 10, 0).unwrap());
        while rt.step_delta().unwrap() {}
        assert_eq!(
            bridge.read_port_logic4(&rt, p_out).unwrap().to_u64(),
            Some(0x55)
        );
        assert_eq!(
            bridge.read_port_logic4(&rt, p_nz).unwrap().to_u64(),
            Some(0)
        );
        assert_eq!(bridge.x_guard_events().len(), 1);
        assert_eq!(bridge.x_guard_events()[0].xz_bits, vec![0, 1]);

        // Force X over known driven 0x11, then release
        state.write(ids[0].0 as usize, &Logic4::from_u64(8, false, 0x11));
        state.force(ids[0].0 as usize, &Logic4::all_x(8, false));
        assert!(bridge.sync_sv_to_sc(&mut rt, &state, 20, 0).unwrap());
        while rt.step_delta().unwrap() {}
        assert_eq!(
            bridge.read_port_logic4(&rt, p_out).unwrap().to_u64(),
            Some(0x55)
        );
        assert_eq!(bridge.x_guard_events().len(), 2);
        assert_eq!(bridge.x_guard_events()[1].xz_bit_count, 8);

        state.release(ids[0].0 as usize);
        assert!(!bridge.sync_sv_to_sc(&mut rt, &state, 30, 0).unwrap());
        while rt.step_delta().unwrap() {}
        assert_eq!(
            bridge.read_port_logic4(&rt, p_out).unwrap().to_u64(),
            Some(0x11 ^ 0x55)
        );
        assert_eq!(bridge.drain_x_guard_events().len(), 2);
        assert_eq!(bridge.x_guard_events(), []);
    }

    #[test]
    fn test_tlm_regbank_target_initiator_byte_enable_and_errors() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let _regbank = SvrunScModuleBridge::attach(&mut rt, "TlmRegBankTarget", "regbank").unwrap();
        let mut init = TlmInitiatorBridge::attach_to_target(&mut rt, "target_socket").unwrap();

        // Full 4-byte write to DATA0 (0x08)
        let mut wr = TlmTxn::write(0x08, vec![0xDD, 0xCC, 0xBB, 0xAA]);
        assert_eq!(init.b_transport(&mut rt, &mut wr).unwrap(), TlmStatus::Ok);

        // Partial byte-enable write (bytes 0 and 2 enabled)
        let mut wr_be = TlmTxn::write(0x08, vec![0x44, 0x33, 0x22, 0x11])
            .with_byte_enable(vec![0xFF, 0x00, 0xFF, 0x00]);
        assert_eq!(
            init.b_transport(&mut rt, &mut wr_be).unwrap(),
            TlmStatus::Ok
        );

        // Readback DATA0 -> 0xAA22CC44
        let mut rd = TlmTxn::read(0x08, 4);
        assert_eq!(init.b_transport(&mut rt, &mut rd).unwrap(), TlmStatus::Ok);
        assert_eq!(rd.data, vec![0x44, 0xCC, 0x22, 0xAA]);

        // Address error at 0x20
        let mut bad_addr = TlmTxn::read(0x20, 4);
        assert_eq!(
            init.b_transport(&mut rt, &mut bad_addr).unwrap(),
            TlmStatus::AddressError
        );
        assert_eq!(bad_addr.data, vec![0xD0, 0xBA, 0xAD, 0xDE]);

        // Zero-length & oversized payload -> BurstError cleanly without crash
        let mut zero_len = TlmTxn::read(0x08, 0);
        assert_eq!(
            init.b_transport(&mut rt, &mut zero_len).unwrap(),
            TlmStatus::BurstError
        );
        let mut big = TlmTxn::write(0x08, vec![0u8; 4096]);
        assert_eq!(
            init.b_transport(&mut rt, &mut big).unwrap(),
            TlmStatus::BurstError
        );

        // TLM_IGNORE_COMMAND -> CommandError
        let mut ign = TlmTxn::ignore(0x08);
        ign.data = vec![0; 4];
        assert_eq!(
            init.b_transport(&mut rt, &mut ign).unwrap(),
            TlmStatus::CommandError
        );

        drop(rt);
        assert!(!ScRuntime::last_teardown_retired());
    }

    #[test]
    fn test_axilite_pin_to_tlm_target_bridge_panic_containment_and_drop_order() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut axil =
            SvrunScModuleBridge::attach(&mut rt, "AxiLitePinToTlmBridge", "axilite").unwrap();

        let (_sv_d, mut sv_state, sv_ids) = make_test_design(&[("tb.tlm_x_reg", 32, false, true)]);
        sv_state.write(
            sv_ids[0].0 as usize,
            &Logic4::from_planes(32, false, vec![0xABCD_0000], vec![0x0000_00FF]),
        );
        let sv_state = Rc::new(sv_state);
        let sv_sig_id = sv_ids[0];
        let xguard_log = Rc::new(RefCell::new(XGuardLog::new()));
        let xguard_cb = Rc::clone(&xguard_log);

        let regs: Rc<RefCell<BTreeMap<u64, u32>>> = Rc::new(RefCell::new(BTreeMap::new()));
        let regs_cb = Rc::clone(&regs);
        let target =
            TlmTargetBridge::bind_to_initiator(&mut rt, "axilite.init_socket", move |txn| {
                assert_ne!(txn.addr, 0xDEAD, "synthetic Rust TLM target panic");
                match txn.cmd {
                    TlmCmd::Write if txn.data.len() == 4 => {
                        let word = u32::from_le_bytes([
                            txn.data[0],
                            txn.data[1],
                            txn.data[2],
                            txn.data[3],
                        ]);
                        regs_cb.borrow_mut().insert(txn.addr, word);
                        txn.status = TlmStatus::Ok;
                    }
                    TlmCmd::Read if txn.data.len() == 4 => {
                        if txn.addr == 0x0C {
                            let mut log = xguard_cb.borrow_mut();
                            if let Ok(bytes) = read_sv_signal_for_tlm(
                                &sv_state,
                                sv_sig_id,
                                "tb.tlm_x_reg",
                                "axilite.init_socket",
                                3,
                                0,
                                4,
                                &mut log,
                            ) {
                                txn.data.copy_from_slice(&bytes);
                                txn.status = TlmStatus::Ok;
                            } else {
                                txn.status = TlmStatus::GenericError;
                            }
                        } else {
                            let word = regs_cb
                                .borrow()
                                .get(&txn.addr)
                                .copied()
                                .unwrap_or(0xCAFE_0000);
                            txn.data.copy_from_slice(&word.to_le_bytes());
                            txn.status = TlmStatus::Ok;
                        }
                    }
                    _ => {
                        txn.status = TlmStatus::CommandError;
                    }
                }
            })
            .unwrap();

        let clk = axil
            .bind_sc_port(&mut rt, "clk", BindingDirection::SvToSc, ScPortType::Bool)
            .unwrap();
        let rst_n = axil
            .bind_sc_port(&mut rt, "rst_n", BindingDirection::SvToSc, ScPortType::Bool)
            .unwrap();
        let awvalid = axil
            .bind_sc_port(
                &mut rt,
                "awvalid",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let awaddr = axil
            .bind_sc_port(
                &mut rt,
                "awaddr",
                BindingDirection::SvToSc,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let wvalid = axil
            .bind_sc_port(
                &mut rt,
                "wvalid",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let wdata = axil
            .bind_sc_port(
                &mut rt,
                "wdata",
                BindingDirection::SvToSc,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let wstrb = axil
            .bind_sc_port(
                &mut rt,
                "wstrb",
                BindingDirection::SvToSc,
                ScPortType::ScUint(4),
            )
            .unwrap();
        let bvalid = axil
            .bind_sc_port(
                &mut rt,
                "bvalid",
                BindingDirection::ScToSv,
                ScPortType::Bool,
            )
            .unwrap();
        let bready = axil
            .bind_sc_port(
                &mut rt,
                "bready",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let bresp = axil
            .bind_sc_port(
                &mut rt,
                "bresp",
                BindingDirection::ScToSv,
                ScPortType::ScUint(2),
            )
            .unwrap();
        let arvalid = axil
            .bind_sc_port(
                &mut rt,
                "arvalid",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let araddr = axil
            .bind_sc_port(
                &mut rt,
                "araddr",
                BindingDirection::SvToSc,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let rvalid = axil
            .bind_sc_port(
                &mut rt,
                "rvalid",
                BindingDirection::ScToSv,
                ScPortType::Bool,
            )
            .unwrap();
        let rready = axil
            .bind_sc_port(
                &mut rt,
                "rready",
                BindingDirection::SvToSc,
                ScPortType::Bool,
            )
            .unwrap();
        let rdata = axil
            .bind_sc_port(
                &mut rt,
                "rdata",
                BindingDirection::ScToSv,
                ScPortType::ScUint(32),
            )
            .unwrap();
        let rresp = axil
            .bind_sc_port(
                &mut rt,
                "rresp",
                BindingDirection::ScToSv,
                ScPortType::ScUint(2),
            )
            .unwrap();

        // Pre-seed reset state without posedge
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, rst_n, &Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, bready, &Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        axil.write_port_logic4(&mut rt, rready, &Logic4::from_bool(true), 0, 0, true)
            .unwrap();
        while rt.step_delta().unwrap() {}

        // Issue AXI4-Lite write: addr=0x08, data=0x1234_5678, wstrb=0xF
        axil.write_port_logic4(&mut rt, awvalid, &Logic4::from_bool(true), 1, 0, false)
            .unwrap();
        axil.write_port_logic4(&mut rt, wvalid, &Logic4::from_bool(true), 1, 0, false)
            .unwrap();
        axil.write_port_logic4(
            &mut rt,
            awaddr,
            &Logic4::from_u64(32, false, 0x08),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(
            &mut rt,
            wdata,
            &Logic4::from_u64(32, false, 0x1234_5678),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(
            &mut rt,
            wstrb,
            &Logic4::from_u64(4, false, 0xF),
            1,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 1, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}

        assert_eq!(
            axil.read_port_logic4(&rt, bvalid).unwrap().to_u64(),
            Some(1)
        );
        assert_eq!(axil.read_port_logic4(&rt, bresp).unwrap().to_u64(), Some(0));
        assert_eq!(regs.borrow().get(&0x08).copied(), Some(0x1234_5678));

        // Clear write handshake, read back 0x08 on next posedge
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 2, 0, false)
            .unwrap();
        axil.write_port_logic4(&mut rt, awvalid, &Logic4::from_bool(false), 2, 0, false)
            .unwrap();
        axil.write_port_logic4(&mut rt, wvalid, &Logic4::from_bool(false), 2, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}

        axil.write_port_logic4(&mut rt, arvalid, &Logic4::from_bool(true), 3, 0, false)
            .unwrap();
        axil.write_port_logic4(
            &mut rt,
            araddr,
            &Logic4::from_u64(32, false, 0x08),
            3,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 3, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}

        assert_eq!(
            axil.read_port_logic4(&rt, rvalid).unwrap().to_u64(),
            Some(1)
        );
        assert_eq!(axil.read_port_logic4(&rt, rresp).unwrap().to_u64(), Some(0));
        assert_eq!(
            axil.read_port_logic4(&rt, rdata).unwrap().to_u64(),
            Some(0x1234_5678)
        );

        // Clear rvalid, then read 0x0C which exercises SV->TLM X-guard coercion
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 4, 0, false)
            .unwrap();
        axil.write_port_logic4(&mut rt, arvalid, &Logic4::from_bool(false), 4, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 4, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}

        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 4, 1, false)
            .unwrap();
        while rt.step_delta().unwrap() {}
        axil.write_port_logic4(&mut rt, arvalid, &Logic4::from_bool(true), 4, 1, false)
            .unwrap();
        axil.write_port_logic4(
            &mut rt,
            araddr,
            &Logic4::from_u64(32, false, 0x0C),
            4,
            1,
            false,
        )
        .unwrap();
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 4, 1, false)
            .unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(
            axil.read_port_logic4(&rt, rvalid).unwrap().to_u64(),
            Some(1)
        );
        assert_eq!(
            axil.read_port_logic4(&rt, rdata).unwrap().to_u64(),
            Some(0xABCD_0000)
        );
        assert_eq!(xguard_log.borrow().len(), 1);
        assert_eq!(xguard_log.borrow().events()[0].xz_bit_count, 8);

        // Clear read handshake (1 clock cycle so seq_fsm deasserts rvalid), then trigger panic at 0xDEAD
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 4, 0, false)
            .unwrap();
        axil.write_port_logic4(&mut rt, arvalid, &Logic4::from_bool(false), 4, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 4, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(
            axil.read_port_logic4(&rt, rvalid).unwrap().to_u64(),
            Some(0)
        );

        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(false), 5, 0, false)
            .unwrap();
        while rt.step_delta().unwrap() {}
        axil.write_port_logic4(&mut rt, arvalid, &Logic4::from_bool(true), 5, 0, false)
            .unwrap();
        axil.write_port_logic4(
            &mut rt,
            araddr,
            &Logic4::from_u64(32, false, 0xDEAD),
            5,
            0,
            false,
        )
        .unwrap();
        axil.write_port_logic4(&mut rt, clk, &Logic4::from_bool(true), 5, 0, false)
            .unwrap();
        let mut panic_err = None;
        for _ in 0..8 {
            match rt.step_delta() {
                Ok(true) => {}
                Ok(false) => break,
                Err(e) => {
                    panic_err = Some(e);
                    break;
                }
            }
        }
        let err = panic_err.expect("expected SVRUN_RUST_PANIC ScError::Report");
        assert!(matches!(err, ScError::Report { id, .. } if id == "SVRUN_RUST_PANIC"));

        let cb_err = target
            .take_callback_error(&rt)
            .unwrap()
            .expect("expected captured panic error");
        assert!(cb_err
            .to_string()
            .contains("synthetic Rust TLM target panic"));

        // Reverse drop order: drop `rt` BEFORE `target` (must be completely safe)
        drop(rt);
        drop(target);
    }

    #[test]
    fn test_quantum_keeper_deferral_sync_and_schedule_sync() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: Some(20_000),
        })
        .unwrap();
        let mut qk = QuantumKeeper::new(&mut rt).unwrap();
        assert_eq!(qk.global_quantum_ps(&rt).unwrap(), 20_000);
        assert_eq!(qk.local_time_ps(&rt).unwrap(), 0);
        assert!(!qk.need_sync(&rt).unwrap());

        for _ in 0..3 {
            qk.inc(&mut rt, 5_000).unwrap();
        }
        assert_eq!(qk.local_time_ps(&rt).unwrap(), 15_000);
        assert_eq!(qk.current_time_ps(&rt).unwrap(), 15_000);
        assert!(!qk.need_sync(&rt).unwrap());
        assert_eq!(rt.time_ps(), 0);

        qk.inc(&mut rt, 5_000).unwrap();
        assert_eq!(qk.local_time_ps(&rt).unwrap(), 20_000);
        assert!(qk.need_sync(&rt).unwrap());

        let new_time = qk.sync(&mut rt).unwrap();
        assert_eq!(new_time, 20_000);
        assert_eq!(rt.time_ps(), 20_000);
        assert_eq!(qk.local_time_ps(&rt).unwrap(), 0);
        assert!(!qk.need_sync(&rt).unwrap());

        // Zero quantum triggers need_sync immediately
        qk.set_global_quantum(&mut rt, 0).unwrap();
        assert!(qk.need_sync(&rt).unwrap());

        // schedule_sync notifies sc_event at target_ps so next_pending_ps() surfaces it
        qk.set_global_quantum(&mut rt, 50_000).unwrap();
        qk.set(&mut rt, 12_000).unwrap();
        let scheduled = qk.schedule_sync(&mut rt).unwrap();
        assert_eq!(scheduled, Some(32_000));
        assert_eq!(qk.local_time_ps(&rt).unwrap(), 0);
        assert_eq!(rt.next_pending_ps(), Some(32_000));
        rt.advance_to(32_000).unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(rt.time_ps(), 32_000);
        assert_eq!(rt.next_pending_ps(), None);
        drop(rt);
        assert!(!ScRuntime::last_teardown_retired());
    }

    #[test]
    fn test_quantum_keeper_schedule_sync_overflow_and_repeated_calls() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig {
            timescale_ps_per_tick: 1_000,
            global_quantum_ps: Some(20_000),
        })
        .unwrap();
        let mut qk = QuantumKeeper::new(&mut rt).unwrap();

        // Repeated schedule_sync calls before advancing time must preserve ALL events.
        qk.set(&mut rt, 5_000).unwrap();
        assert_eq!(qk.schedule_sync(&mut rt).unwrap(), Some(5_000));
        qk.set(&mut rt, 20_000).unwrap();
        assert_eq!(qk.schedule_sync(&mut rt).unwrap(), Some(20_000));
        assert_eq!(rt.next_pending_ps(), Some(5_000));

        rt.advance_to(5_000).unwrap();
        assert_eq!(rt.time_ps(), 5_000);
        assert_eq!(rt.next_pending_ps(), Some(20_000));
        while rt.step_delta().unwrap() {}
        assert_eq!(rt.next_pending_ps(), Some(20_000));

        // Out-of-order scheduling: earlier (12_000 = 5_000 + 7_000) before existing 20_000
        qk.set(&mut rt, 7_000).unwrap();
        assert_eq!(qk.schedule_sync(&mut rt).unwrap(), Some(12_000));
        assert_eq!(rt.next_pending_ps(), Some(12_000));

        rt.advance_to(12_000).unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(rt.next_pending_ps(), Some(20_000));

        rt.advance_to(20_000).unwrap();
        while rt.step_delta().unwrap() {}
        assert_eq!(rt.time_ps(), 20_000);
        assert_eq!(rt.next_pending_ps(), None);

        // u64::MAX overflow at t > 0 must return InvalidTime without wrapping or scheduling.
        qk.set(&mut rt, u64::MAX).unwrap();
        let err = qk.schedule_sync(&mut rt).unwrap_err();
        assert!(
            matches!(
                err,
                ScError::InvalidTime {
                    current_ps: 20_000,
                    target_ps: u64::MAX
                }
            ),
            "unexpected overflow error: {err:?}"
        );
        assert_eq!(rt.next_pending_ps(), None);
        assert_eq!(qk.local_time_ps(&rt).unwrap(), u64::MAX);

        drop(rt);
        assert!(!ScRuntime::last_teardown_retired());
    }

    #[test]
    fn test_arbitrary_wide_65_and_137_bit_standalone_bv_lv_and_width_validation() {
        let _obs = RETIRE_OBSERVATION_LOCK
            .lock()
            .unwrap_or_else(PoisonError::into_inner);
        let mut rt = ScRuntime::new(ScConfig::default()).unwrap();
        let mut bridge = SvrunScModuleBridge::new();

        let p_bv65 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_bv65",
                BindingDirection::SvToSc,
                ScPortType::ScBv(65),
            )
            .unwrap();
        let p_lv65 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_lv65",
                BindingDirection::InOut,
                ScPortType::ScLv(65),
            )
            .unwrap();
        let p_bv137 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_bv137",
                BindingDirection::SvToSc,
                ScPortType::ScBv(137),
            )
            .unwrap();
        let p_lv137 = bridge
            .create_standalone_signal(
                &mut rt,
                "s_lv137",
                BindingDirection::InOut,
                ScPortType::ScLv(137),
            )
            .unwrap();

        // Write 65-bit and 137-bit patterns with dirty upper bits -> clean_tail() masks to bit 64 / 136.
        let bv65_in = Logic4::from_planes(
            65,
            false,
            vec![0xDEAD_BEEF, 0xCAFE_BABE, 0xFFFF_FFFF],
            vec![0; 3],
        );
        bridge
            .write_port_logic4(&mut rt, p_bv65, &bv65_in, 0, 0, true)
            .unwrap();

        // 65-bit 4-state with X at bit 0 and Z at bit 64
        let lv65_in = Logic4::from_planes(
            65,
            false,
            vec![0x1234_5678, 0x9ABC_DEF0, 0xFFFF_FFFF],
            vec![0x0000_0001, 0x0000_0000, 0xFFFF_FFFF],
        );
        bridge
            .write_port_logic4(&mut rt, p_lv65, &lv65_in, 0, 0, true)
            .unwrap();

        let bv137_in = Logic4::from_planes(
            137,
            false,
            vec![
                0x1111_2222,
                0x3333_4444,
                0x5555_6666,
                0x7777_8888,
                0xFFFF_FF5A,
            ],
            vec![0; 5],
        );
        bridge
            .write_port_logic4(&mut rt, p_bv137, &bv137_in, 0, 0, true)
            .unwrap();

        let lv137_in = Logic4::from_planes(
            137,
            false,
            vec![
                0xAAAA_BBBB,
                0xCCCC_DDDD,
                0xEEEE_FFFF,
                0x0123_4567,
                0xFFFF_FF89,
            ],
            vec![
                0x0000_000F,
                0x0000_0000,
                0x8000_0000,
                0x0000_0000,
                0xFFFF_FF81,
            ],
        );
        bridge
            .write_port_logic4(&mut rt, p_lv137, &lv137_in, 0, 0, true)
            .unwrap();

        rt.elaborate().unwrap();
        while rt.step_delta().unwrap() {}

        assert_eq!(bridge.read_port_logic4(&rt, p_bv65).unwrap(), bv65_in);
        assert_eq!(bridge.read_port_logic4(&rt, p_lv65).unwrap(), lv65_in);
        assert_eq!(bridge.read_port_logic4(&rt, p_bv137).unwrap(), bv137_in);
        assert_eq!(bridge.read_port_logic4(&rt, p_lv137).unwrap(), lv137_in);
        assert_eq!(bridge.x_guard_events(), []);

        // Delta write on ScBv(65) with X on bit 64 triggers XGuardEvent and coerces bit 64 -> 0
        let bv65_x = Logic4::from_planes(
            65,
            false,
            vec![0xDEAD_BEEF, 0xCAFE_BABE, 0x1],
            vec![0x0000_0000, 0x0000_0000, 0x1],
        );
        assert!(bridge
            .write_port_logic4(&mut rt, p_bv65, &bv65_x, 10, 0, false)
            .unwrap());
        while rt.step_delta().unwrap() {}

        let read_coerced = bridge.read_port_logic4(&rt, p_bv65).unwrap();
        assert_eq!(
            read_coerced,
            Logic4::from_planes(65, false, vec![0xDEAD_BEEF, 0xCAFE_BABE, 0], vec![0; 3])
        );
        assert_eq!(bridge.x_guard_events().len(), 1);
        assert_eq!(bridge.x_guard_events()[0].xz_bits, vec![64]);

        // Mismatched Logic4 width in write_port_logic4 must return InvalidConfig
        let bad_width = Logic4::from_u64(64, false, 0);
        let err = bridge
            .write_port_logic4(&mut rt, p_bv65, &bad_width, 10, 1, false)
            .unwrap_err();
        assert!(
            matches!(err, ScError::InvalidConfig(_)),
            "expected InvalidConfig for width mismatch, got {err:?}"
        );

        drop(rt);
        assert!(!ScRuntime::last_teardown_retired());
    }
}
