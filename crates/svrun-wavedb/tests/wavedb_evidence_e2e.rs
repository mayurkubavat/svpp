//! Opaque-box E2E tests for `svrun-wavedb` covering `TEST_PLAN.md` features `F04`–`F09`
//! and pairwise scenario `T3-PW-07` across VCD, FST (`--features fst`), live `WaveDb`,
//! `serde` (`--features serde`), and all 5 `svrun.evidence/1` Evidence Packet seams.

use std::collections::BTreeMap;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};

#[cfg(feature = "fst")]
use fst_writer::{
    open_fst, FstFileType, FstInfo, FstScopeType, FstSignalType, FstVarDirection, FstVarType,
};
use svrun_wavedb::{
    diff_traces, BranchKind, BranchOutcome, BurstSpec, DriverAttribution, EvidencePacket,
    EvidencePayload, FsmSpec, PortMapping, SourceLoc, StallCondSpec, StaticDriver, TraceMapping,
    WaveBit4, WaveDb, WaveDbError, WaveSignalSpec, WaveValue, WhatIfSignalDiff, WhatIfSummary,
    WindowQueryOptions, XInjectionKind, EVIDENCE_SCHEMA_V1,
};

// ============================================================================
// Self-contained RAII TempWorkspace & Pure-Std JSON / Evidence Packet Verifier
// ============================================================================

struct TempWorkspace {
    root: PathBuf,
}

impl TempWorkspace {
    fn new(tag: &str) -> io::Result<Self> {
        static NEXT_SEQ: AtomicUsize = AtomicUsize::new(0);
        let seq = NEXT_SEQ.fetch_add(1, Ordering::Relaxed);
        let pid = std::process::id();
        let base = PathBuf::from(env!("CARGO_TARGET_TMPDIR"));
        let root = base.join(format!("svrun_v03_wavedb_{tag}_{pid}_{seq}"));
        fs::create_dir_all(&root)?;
        Ok(Self { root })
    }

    fn path(&self, rel: &str) -> PathBuf {
        self.root.join(rel)
    }

    fn write_file(&self, rel: &str, content: &str) -> io::Result<PathBuf> {
        self.write_bytes(rel, content.as_bytes())
    }

    fn write_bytes(&self, rel: &str, bytes: &[u8]) -> io::Result<PathBuf> {
        let p = self.path(rel);
        if let Some(parent) = p.parent() {
            fs::create_dir_all(parent)?;
        }
        fs::write(&p, bytes)?;
        Ok(p)
    }
}

impl AsRef<Path> for TempWorkspace {
    fn as_ref(&self) -> &Path {
        &self.root
    }
}

impl Drop for TempWorkspace {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.root);
    }
}

#[derive(Clone, Debug, PartialEq)]
enum JsonVal {
    Null,
    Bool(bool),
    Num(i128),
    Str(String),
    Arr(Vec<Self>),
    Obj(BTreeMap<String, Self>),
}

impl JsonVal {
    fn get(&self, key: &str) -> Option<&Self> {
        match self {
            Self::Obj(map) => map.get(key),
            _ => None,
        }
    }

    fn as_str(&self) -> Option<&str> {
        match self {
            Self::Str(s) => Some(s.as_str()),
            _ => None,
        }
    }

    fn as_bool(&self) -> Option<bool> {
        match self {
            Self::Bool(b) => Some(*b),
            _ => None,
        }
    }

    fn as_i64(&self) -> Option<i64> {
        match self {
            Self::Num(n) => i64::try_from(*n).ok(),
            _ => None,
        }
    }

    fn as_arr(&self) -> Option<&[Self]> {
        match self {
            Self::Arr(v) => Some(v.as_slice()),
            _ => None,
        }
    }
}

struct JsonParser<'a> {
    bytes: &'a [u8],
    pos: usize,
}

impl<'a> JsonParser<'a> {
    const fn new(src: &'a str) -> Self {
        Self {
            bytes: src.as_bytes(),
            pos: 0,
        }
    }

    fn skip_ws(&mut self) {
        while self.pos < self.bytes.len() && self.bytes[self.pos].is_ascii_whitespace() {
            self.pos += 1;
        }
    }

    fn peek(&mut self) -> Option<u8> {
        self.skip_ws();
        self.bytes.get(self.pos).copied()
    }

    fn parse_value(&mut self) -> Result<JsonVal, String> {
        let Some(ch) = self.peek() else {
            return Err("unexpected EOF".to_string());
        };
        match ch {
            b'n' => {
                if self.bytes[self.pos..].starts_with(b"null") {
                    self.pos += 4;
                    Ok(JsonVal::Null)
                } else {
                    Err("invalid literal starting with 'n'".to_string())
                }
            }
            b't' => {
                if self.bytes[self.pos..].starts_with(b"true") {
                    self.pos += 4;
                    Ok(JsonVal::Bool(true))
                } else {
                    Err("invalid literal starting with 't'".to_string())
                }
            }
            b'f' => {
                if self.bytes[self.pos..].starts_with(b"false") {
                    self.pos += 5;
                    Ok(JsonVal::Bool(false))
                } else {
                    Err("invalid literal starting with 'f'".to_string())
                }
            }
            b'"' => self.parse_string().map(JsonVal::Str),
            b'[' => self.parse_array(),
            b'{' => self.parse_object(),
            b'-' | b'0'..=b'9' => self.parse_number(),
            other => Err(format!("unexpected JSON byte 0x{other:02x}")),
        }
    }

    fn parse_string(&mut self) -> Result<String, String> {
        if self.bytes.get(self.pos) != Some(&b'"') {
            return Err("expected '\"'".to_string());
        }
        self.pos += 1;
        let mut out = String::new();
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            self.pos += 1;
            if b == b'"' {
                return Ok(out);
            }
            if b < 0x20 {
                return Err(format!("unescaped control character 0x{b:02x}"));
            }
            if b == b'\\' {
                if self.pos >= self.bytes.len() {
                    return Err("unterminated escape".to_string());
                }
                let esc = self.bytes[self.pos];
                self.pos += 1;
                match esc {
                    b'"' => out.push('"'),
                    b'\\' => out.push('\\'),
                    b'/' => out.push('/'),
                    b'b' => out.push('\x08'),
                    b'f' => out.push('\x0c'),
                    b'n' => out.push('\n'),
                    b'r' => out.push('\r'),
                    b't' => out.push('\t'),
                    b'u' => {
                        if self.pos + 4 > self.bytes.len() {
                            return Err("short \\u escape".to_string());
                        }
                        let hex = std::str::from_utf8(&self.bytes[self.pos..self.pos + 4])
                            .map_err(|_| "invalid utf8 in \\u".to_string())?;
                        let code = u32::from_str_radix(hex, 16)
                            .map_err(|_| "invalid hex in \\u".to_string())?;
                        let ch = char::from_u32(code).unwrap_or('\u{FFFD}');
                        out.push(ch);
                        self.pos += 4;
                    }
                    other => return Err(format!("invalid escape '\\{}'", other as char)),
                }
            } else if b < 0x80 {
                out.push(b as char);
            } else {
                let start = self.pos - 1;
                while self.pos < self.bytes.len() && (self.bytes[self.pos] & 0xC0) == 0x80 {
                    self.pos += 1;
                }
                let s = std::str::from_utf8(&self.bytes[start..self.pos])
                    .map_err(|_| "invalid utf-8 in JSON string".to_string())?;
                out.push_str(s);
            }
        }
        Err("unterminated JSON string".to_string())
    }

    fn parse_number(&mut self) -> Result<JsonVal, String> {
        let start = self.pos;
        if self.bytes.get(self.pos) == Some(&b'-') {
            self.pos += 1;
        }
        while self.pos < self.bytes.len() && self.bytes[self.pos].is_ascii_digit() {
            self.pos += 1;
        }
        let s = std::str::from_utf8(&self.bytes[start..self.pos])
            .map_err(|_| "invalid number".to_string())?;
        let num = s
            .parse::<i128>()
            .map_err(|e| format!("invalid integer '{s}': {e}"))?;
        Ok(JsonVal::Num(num))
    }

    fn parse_array(&mut self) -> Result<JsonVal, String> {
        self.pos += 1; // '['
        let mut items = Vec::new();
        if self.peek() == Some(b']') {
            self.pos += 1;
            return Ok(JsonVal::Arr(items));
        }
        loop {
            items.push(self.parse_value()?);
            match self.peek() {
                Some(b',') => self.pos += 1,
                Some(b']') => {
                    self.pos += 1;
                    return Ok(JsonVal::Arr(items));
                }
                other => return Err(format!("expected ',' or ']', found {other:?}")),
            }
        }
    }

    fn parse_object(&mut self) -> Result<JsonVal, String> {
        self.pos += 1; // '{'
        let mut map = BTreeMap::new();
        if self.peek() == Some(b'}') {
            self.pos += 1;
            return Ok(JsonVal::Obj(map));
        }
        loop {
            self.skip_ws();
            let key = self.parse_string()?;
            if self.peek() != Some(b':') {
                return Err("expected ':' after object key".to_string());
            }
            self.pos += 1;
            let val = self.parse_value()?;
            map.insert(key, val);
            match self.peek() {
                Some(b',') => self.pos += 1,
                Some(b'}') => {
                    self.pos += 1;
                    return Ok(JsonVal::Obj(map));
                }
                other => return Err(format!("expected ',' or '}}', found {other:?}")),
            }
        }
    }
}

fn parse_json(src: &str) -> Result<JsonVal, String> {
    let mut parser = JsonParser::new(src);
    let val = parser.parse_value()?;
    if parser.peek().is_some() {
        return Err("trailing tokens after JSON value".to_string());
    }
    Ok(val)
}

fn validate_loc_fields(val: &JsonVal) {
    match val {
        JsonVal::Arr(items) => {
            for item in items {
                validate_loc_fields(item);
            }
        }
        JsonVal::Obj(map) => {
            for (k, v) in map {
                if k == "loc" || k == "origin_loc" {
                    if let Some(loc_str) = v.as_str() {
                        let split = loc_str.rsplit_once(':');
                        assert!(
                            split.is_some(),
                            "invalid loc format '{loc_str}' in field '{k}'"
                        );
                        if let Some((file, line_str)) = split {
                            assert!(!file.trim().is_empty(), "empty file in loc '{loc_str}'");
                            let parsed_line = line_str.parse::<u32>();
                            assert!(parsed_line.is_ok(), "non-numeric line in loc '{loc_str}'");
                            if let Ok(line) = parsed_line {
                                assert!(line >= 1, "loc line must be >= 1 in '{loc_str}'");
                            }
                        }
                    }
                }
                validate_loc_fields(v);
            }
        }
        JsonVal::Null | JsonVal::Bool(_) | JsonVal::Num(_) | JsonVal::Str(_) => {}
    }
}

fn assert_evidence_packet_bounds(
    pkt: &EvidencePacket,
    expected_kind: &str,
    min_tokens: Option<usize>,
    max_tokens: usize,
    expect_truncated: Option<bool>,
) -> JsonVal {
    assert_eq!(pkt.schema, EVIDENCE_SCHEMA_V1);
    let json_str = pkt.to_json();
    let parsed_res = parse_json(&json_str);
    assert!(
        parsed_res.is_ok(),
        "EvidencePacket::to_json() produced invalid JSON: {:?}\n{json_str}",
        parsed_res.as_ref().err()
    );
    let parsed = parsed_res.unwrap_or(JsonVal::Null);

    assert_eq!(
        parsed.get("schema").and_then(JsonVal::as_str),
        Some("svrun.evidence/1")
    );
    assert_eq!(
        parsed.get("kind").and_then(JsonVal::as_str),
        Some(expected_kind)
    );
    let expected_est = json_str.len().div_ceil(4);
    assert_eq!(pkt.token_estimate, expected_est);
    assert_eq!(
        parsed.get("token_estimate").and_then(JsonVal::as_i64),
        Some(expected_est as i64)
    );
    let effective_max = max_tokens.max(128);
    assert!(
        pkt.token_estimate <= effective_max,
        "token_estimate {} exceeded effective max_tokens {} for {expected_kind}: {json_str}",
        pkt.token_estimate,
        effective_max
    );
    if let Some(min) = min_tokens {
        assert!(
            pkt.token_estimate >= min,
            "token_estimate {} below min_tokens {min} for {expected_kind}",
            pkt.token_estimate
        );
    }
    if let Some(exp_trunc) = expect_truncated {
        assert_eq!(pkt.truncated, exp_trunc);
        assert_eq!(
            parsed.get("truncated").and_then(JsonVal::as_bool),
            Some(exp_trunc)
        );
    }
    validate_loc_fields(&parsed);

    #[cfg(feature = "serde")]
    {
        let serde_parsed: Result<serde_json::Value, _> = serde_json::from_str(&json_str);
        assert!(
            serde_parsed.is_ok(),
            "serde_json parse of EvidencePacket failed: {:?}",
            serde_parsed.as_ref().err()
        );
        if let Ok(val) = serde_parsed {
            assert_eq!(val, pkt.to_json_value());
        }
    }

    parsed
}

// ============================================================================
// Tier 1 — Feature Coverage (F04..F09)
// ============================================================================

#[test]
fn t1_f04_01_vcd_4state_scalar_and_vector() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$var wire 1 ! s_bit $end
$var logic 4 # vec $end
$upscope $end
$enddefinitions $end
$dumpvars
0!
b10xz #
$end
#10
1!
b1100 #
#20
x!
bzzzz #
#30
z!
b01zx #
";
    let db = WaveDb::from_vcd_str(vcd).expect("valid 4-state VCD must parse");
    assert_eq!(db.timescale_exponent(), -9);
    assert_eq!(db.signal_count(), 2);
    assert_eq!(db.end_time(), 30);

    let s_bit = db.signal_id("top.s_bit").expect("top.s_bit present");
    let vec_id = db.signal_id("top.vec").expect("top.vec present");
    assert_eq!(db.signal_meta(s_bit).unwrap().width, 1);
    assert_eq!(db.signal_meta(vec_id).unwrap().width, 4);

    // t=0: s_bit=0, vec=4'b10xz (MSB=1, [2]=0, [1]=x, LSB=z)
    assert_eq!(db.value_at(s_bit, 0).unwrap().bit(0), WaveBit4::Zero);
    let v0 = db.value_at(vec_id, 0).unwrap();
    assert_eq!(v0.bit(3), WaveBit4::One);
    assert_eq!(v0.bit(2), WaveBit4::Zero);
    assert_eq!(v0.bit(1), WaveBit4::X);
    assert_eq!(v0.bit(0), WaveBit4::Z);

    // t=10: s_bit=1, vec=4'b1100
    assert_eq!(db.value_at(s_bit, 10).unwrap().bit(0), WaveBit4::One);
    let v10 = db.value_at(vec_id, 10).unwrap();
    assert!(v10.is_known());
    assert_eq!(v10.to_u64(), Some(0b1100));

    // t=20: s_bit=x, vec=4'bzzzz
    assert_eq!(db.value_at(s_bit, 20).unwrap().bit(0), WaveBit4::X);
    let v20 = db.value_at(vec_id, 20).unwrap();
    assert!(v20.has_z());
    assert!(!v20.has_x());

    // t=30: s_bit=z, vec=4'b01zx
    assert_eq!(db.value_at(s_bit, 30).unwrap().bit(0), WaveBit4::Z);
    let v30 = db.value_at(vec_id, 30).unwrap();
    assert_eq!(v30.bit(3), WaveBit4::Zero);
    assert_eq!(v30.bit(2), WaveBit4::One);
    assert_eq!(v30.bit(1), WaveBit4::Z);
    assert_eq!(v30.bit(0), WaveBit4::X);
}

#[test]
fn t1_f04_02_vcd_hierarchical_scopes_and_aliases() {
    let vcd = r"
$timescale 1ps $end
$scope module top $end
$scope module u0 $end
$scope module sub $end
$var wire 1 ! sig $end
$var wire 1 ! sig_alias $end
$var logic 8 @ bus $end
$upscope $end
$upscope $end
$scope module u1 $end
$var wire 8 @ mirror_bus $end
$upscope $end
$upscope $end
$enddefinitions $end
$dumpvars
0!
b00001010 @
$end
#5
1!
b11110000 @
#15
x!
b1010xxxx @
";
    let db = WaveDb::from_vcd_str(vcd).expect("hierarchical VCD parses");
    assert_eq!(db.timescale_exponent(), -12);
    assert_eq!(db.signal_count(), 4);

    let sig = db.signal_id("top.u0.sub.sig").unwrap();
    let alias = db.signal_id("top.u0.sub.sig_alias").unwrap();
    let bus = db.signal_id("top.u0.sub.bus").unwrap();
    let mirror = db.signal_id("top.u1.mirror_bus").unwrap();

    for t in [0, 5, 15] {
        assert_eq!(db.value_at(sig, t), db.value_at(alias, t));
        assert_eq!(db.value_at(bus, t), db.value_at(mirror, t));
    }
    assert_eq!(db.value_at(sig, 5).unwrap().bit(0), WaveBit4::One);
    assert_eq!(db.value_at(sig, 15).unwrap().bit(0), WaveBit4::X);
    assert!(db.value_at(mirror, 15).unwrap().has_x());
}

#[cfg(feature = "fst")]
#[test]
fn t1_f04_03_fst_4state_roundtrip() {
    let ws = TempWorkspace::new("t1_f04_03").expect("temp workspace");
    let fst_path = ws.path("wave.fst");

    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-e2e".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };

    {
        let mut hdr = open_fst(&fst_path, &info).expect("open_fst");
        hdr.scope("top", "top", FstScopeType::Module).unwrap();
        hdr.scope("u0", "u0", FstScopeType::Module).unwrap();
        let clk_h = hdr
            .var(
                "clk",
                FstSignalType::bit_vec(1),
                FstVarType::Wire,
                FstVarDirection::Input,
                None,
            )
            .unwrap();
        let data_h = hdr
            .var(
                "data",
                FstSignalType::bit_vec(8),
                FstVarType::Logic,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        let tri_h = hdr
            .var(
                "tri_bus",
                FstSignalType::bit_vec(4),
                FstVarType::Wire,
                FstVarDirection::InOut,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        hdr.up_scope().unwrap();

        let mut writer = hdr.finish().unwrap();
        writer.time_change(0).unwrap();
        writer.signal_change(clk_h, b"0").unwrap();
        writer.signal_change(data_h, b"00001111").unwrap();
        writer.signal_change(tri_h, b"zzzz").unwrap();

        writer.time_change(10).unwrap();
        writer.signal_change(clk_h, b"1").unwrap();
        writer.signal_change(data_h, b"1010xz01").unwrap();
        writer.signal_change(tri_h, b"1x0z").unwrap();

        writer.time_change(20).unwrap();
        writer.signal_change(clk_h, b"0").unwrap();
        writer.signal_change(data_h, b"11110000").unwrap();
        writer.finish().unwrap();
    }

    let vcd = r"
$timescale 1ns $end
$scope module top $end
$scope module u0 $end
$var wire 1 ! clk $end
$var logic 8 # data $end
$var wire 4 $ tri_bus $end
$upscope $end
$upscope $end
$enddefinitions $end
$dumpvars
0!
b00001111 #
bzzzz $
$end
#10
1!
b1010xz01 #
b1x0z $
#20
0!
b11110000 #
";
    let fst_db = WaveDb::from_fst_file(&fst_path).expect("from_fst_file");
    let vcd_db = WaveDb::from_vcd_str(vcd).expect("from_vcd_str");

    assert_eq!(fst_db.timescale_exponent(), vcd_db.timescale_exponent());
    assert_eq!(fst_db.end_time(), vcd_db.end_time());
    assert_eq!(fst_db.signal_count(), vcd_db.signal_count());

    for t in [0, 10, 20] {
        let p_fst = fst_db.inspect_state("top.u0.*", t, 16);
        let p_vcd = vcd_db.inspect_state("top.u0.*", t, 16);
        assert_eq!(p_fst.to_json(), p_vcd.to_json(), "FST != VCD at t={t}");
    }
}

#[test]
fn t1_f04_04_live_wavedb_builder_transitions_and_attribution() {
    let mut db = WaveDb::new();
    db.set_timescale_exponent(-9);
    let f1 = db.add_file("rtl/pipe.sv");

    let en = db
        .add_signal(WaveSignalSpec::new("top.en", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let d = db
        .add_signal(WaveSignalSpec::new("top.d", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    let q = db
        .add_signal(
            WaveSignalSpec::new("top.q", 8)
                .with_decl_loc(Some(SourceLoc {
                    file: f1,
                    line: 4,
                    column: 3,
                    expansion: None,
                }))
                .with_init(WaveValue::zero(8, false)),
        )
        .unwrap();

    db.record_sample(en, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(d, 10, 0, WaveValue::all_x(8, false))
        .unwrap();
    db.record_sample(q, 20, 0, WaveValue::all_x(8, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 20,
        delta: 0,
        signal: q,
        process: "always_ff_pipe".to_string(),
        stmt_id: Some(11),
        loc: Some(SourceLoc {
            file: f1,
            line: 14,
            column: 5,
            expansion: None,
        }),
        branches: vec![BranchOutcome {
            loc: SourceLoc {
                file: f1,
                line: 13,
                column: 5,
                expansion: None,
            },
            kind: BranchKind::If,
            condition: "en".to_string(),
            evaluated: "1'b1".to_string(),
            taken: true,
        }],
        reads: vec![en, d],
        x_injection: Some(XInjectionKind::UpstreamX),
    })
    .unwrap();

    let inspect = db.inspect_state("top.*", 20, 16);
    assert_evidence_packet_bounds(&inspect, "inspect_state", None, 1800, Some(false));

    let cone = db.active_driver_cone("top.q", 20, 4, None);
    let cone_json =
        assert_evidence_packet_bounds(&cone, "active_driver_cone", None, 1800, Some(false));
    let chain = cone_json
        .get("payload")
        .and_then(|p| p.get("chain"))
        .and_then(JsonVal::as_arr)
        .unwrap();
    assert_eq!(
        chain[0].get("loc").and_then(JsonVal::as_str),
        Some("rtl/pipe.sv:14")
    );

    let x_pkt = db.find_x_origin("top.q", 20);
    let x_json = assert_evidence_packet_bounds(&x_pkt, "find_x_origin", None, 1800, Some(false));
    assert_eq!(
        x_json
            .get("payload")
            .and_then(|p| p.get("origin_signal"))
            .and_then(JsonVal::as_str),
        Some("top.d")
    );
}

#[test]
fn t1_f04_05_wavedb_manifest_zero_forbidden_dependencies() {
    let manifest_path = Path::new(env!("CARGO_MANIFEST_DIR")).join("Cargo.toml");
    let manifest = fs::read_to_string(&manifest_path).expect("read crates/svrun-wavedb/Cargo.toml");

    // Extract `[dependencies]` block (excluding `[dev-dependencies]` and `[features]`).
    let mut in_deps = false;
    let mut deps_lines = Vec::new();
    for line in manifest.lines() {
        let trimmed = line.trim();
        if trimmed.starts_with('[') {
            in_deps = trimmed == "[dependencies]";
            continue;
        }
        if in_deps && !trimmed.is_empty() && !trimmed.starts_with('#') {
            deps_lines.push(trimmed);
        }
    }

    let forbidden = [
        "svrun",
        "svlang",
        "reqwest",
        "ureq",
        "hyper",
        "surf",
        "isahc",
        "tokio",
        "ollama",
        "openai",
        "anthropic",
    ];
    for line in &deps_lines {
        let dep_name = line.split('=').next().unwrap_or("").trim();
        for bad in forbidden {
            assert_ne!(
                dep_name, bad,
                "forbidden dependency '{bad}' found in svrun-wavedb [dependencies]: {line}"
            );
        }
    }

    // Verify optional gating & default = []
    assert!(manifest.contains("default = []"));
    assert!(deps_lines
        .iter()
        .any(|l| l.starts_with("fst-reader") && l.contains("optional = true")));
    assert!(deps_lines
        .iter()
        .any(|l| l.starts_with("serde_json") && l.contains("optional = true")));
}

#[test]
fn t1_f05_01_inspect_state_scope_glob_at_t20() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$scope module u0 $end
$var wire 1 ! clk $end
$var logic 8 # data $end
$upscope $end
$scope module u1 $end
$var logic 8 $ other $end
$upscope $end
$upscope $end
$enddefinitions $end
$dumpvars
0!
b00000000 #
b11111111 $
$end
#10
1!
b00010010 #
#20
0!
b10100101 #
#30
1!
b11110000 #
";
    let db = WaveDb::from_vcd_str(vcd).unwrap();
    let pkt = db.inspect_state("top.u0.*", 20, 32);
    let json = assert_evidence_packet_bounds(&pkt, "inspect_state", None, 1800, Some(false));

    assert_eq!(pkt.status, "ok");
    let EvidencePayload::InspectState(p) = &pkt.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(p.time, 20);
    assert_eq!(p.total_matched, 2);
    assert_eq!(p.returned, 2);
    assert!(p.signals.iter().all(|s| s.path.starts_with("top.u0.")));
    let clk = p.signals.iter().find(|s| s.path == "top.u0.clk").unwrap();
    let data = p.signals.iter().find(|s| s.path == "top.u0.data").unwrap();
    assert_eq!(clk.value, "1'b0");
    assert_eq!(data.hex.as_deref(), Some("a5"));
    assert_eq!(
        json.get("payload")
            .and_then(|pl| pl.get("time"))
            .and_then(JsonVal::as_i64),
        Some(20)
    );
}

#[test]
fn t1_f05_02_inspect_state_explicit_4state_xz_flags() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$var logic 1 ! bit_x $end
$var logic 4 # vec_x $end
$var wire 1 $ bit_z $end
$var logic 4 % known $end
$upscope $end
$enddefinitions $end
$dumpvars
x!
b10x0 #
z$
b1010 %
$end
";
    let db = WaveDb::from_vcd_str(vcd).unwrap();
    let pkt = db.inspect_state("top.*", 0, 16);
    assert_evidence_packet_bounds(&pkt, "inspect_state", None, 1800, Some(false));

    let EvidencePayload::InspectState(p) = &pkt.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(p.x_count, 2);
    assert_eq!(p.z_count, 1);

    let bit_x = p.signals.iter().find(|s| s.path == "top.bit_x").unwrap();
    assert!(bit_x.has_x && !bit_x.has_z);
    assert_eq!(bit_x.value, "1'bx");
    assert_eq!(bit_x.xz_bit_count, 1);
    assert_eq!(bit_x.xz_bits, vec![0]);

    let vec_x = p.signals.iter().find(|s| s.path == "top.vec_x").unwrap();
    assert!(vec_x.has_x && !vec_x.has_z);
    assert_eq!(vec_x.value, "4'b10x0");
    assert_eq!(vec_x.xz_bit_count, 1);
    assert_eq!(vec_x.xz_bits, vec![1]);

    let bit_z = p.signals.iter().find(|s| s.path == "top.bit_z").unwrap();
    assert!(!bit_z.has_x && bit_z.has_z);
    assert_eq!(bit_z.value, "1'bz");

    let known = p.signals.iter().find(|s| s.path == "top.known").unwrap();
    assert!(!known.has_x && !known.has_z);
    assert_eq!(known.xz_bit_count, 0);
}

#[test]
fn t1_f05_03_inspect_state_forced_signal_flag() {
    let mut db = WaveDb::new();
    let a = db.add_signal(WaveSignalSpec::new("top.u0.a", 4)).unwrap();
    let b = db.add_signal(WaveSignalSpec::new("top.u0.b", 4)).unwrap();
    db.record_sample(a, 10, 0, WaveValue::from_u64(4, false, 9).with_forced(true))
        .unwrap();
    db.record_sample(b, 10, 0, WaveValue::from_u64(4, false, 3))
        .unwrap();

    let pkt = db.inspect_state("top.u0.*", 10, 16);
    assert_evidence_packet_bounds(&pkt, "inspect_state", None, 1800, Some(false));
    let EvidencePayload::InspectState(p) = &pkt.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(p.forced_count, 1);
    let sig_a = p.signals.iter().find(|s| s.path == "top.u0.a").unwrap();
    let sig_b = p.signals.iter().find(|s| s.path == "top.u0.b").unwrap();
    assert!(sig_a.forced);
    assert!(!sig_b.forced);
}

#[test]
fn t1_f05_04_inspect_state_exact_scope_vs_wildcards() {
    let mut db = WaveDb::new();
    for path in ["top.u0.a", "top.u0.b", "top.u0.sub.c", "top.u1.a"] {
        let id = db
            .add_signal(WaveSignalSpec::new(path, 1).with_init(WaveValue::zero(1, false)))
            .unwrap();
        db.record_sample(id, 5, 0, WaveValue::from_u64(1, false, 1))
            .unwrap();
    }

    // Exact scope prefix "top.u0" matches everything under top.u0.*
    let p_scope = db.inspect_state("top.u0", 5, 16);
    assert_evidence_packet_bounds(&p_scope, "inspect_state", None, 1800, Some(false));
    let EvidencePayload::InspectState(s_scope) = &p_scope.payload else {
        panic!("expected InspectState");
    };
    let scope_paths: Vec<&str> = s_scope.signals.iter().map(|s| s.path.as_str()).collect();
    assert_eq!(scope_paths, vec!["top.u0.a", "top.u0.b", "top.u0.sub.c"]);

    // Question-mark single-char wildcard "top.u?.a" matches top.u0.a and top.u1.a only
    let p_q = db.inspect_state("top.u?.a", 5, 16);
    assert_evidence_packet_bounds(&p_q, "inspect_state", None, 1800, Some(false));
    let EvidencePayload::InspectState(s_q) = &p_q.payload else {
        panic!("expected InspectState");
    };
    let q_paths: Vec<&str> = s_q.signals.iter().map(|s| s.path.as_str()).collect();
    assert_eq!(q_paths, vec!["top.u0.a", "top.u1.a"]);

    // Exact single signal path
    let p_exact = db.inspect_state("top.u0.sub.c", 5, 16);
    let EvidencePayload::InspectState(s_exact) = &p_exact.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(s_exact.signals.len(), 1);
    assert_eq!(s_exact.signals[0].path, "top.u0.sub.c");
}

#[cfg(feature = "serde")]
#[test]
fn t1_f05_05_inspect_state_serde_json_parity() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$scope module u0 $end
$var logic 8 ! alpha $end
$var logic 4 # beta $end
$upscope $end
$upscope $end
$enddefinitions $end
$dumpvars
b01011010 !
b10x1 #
$end
";
    let db = WaveDb::from_vcd_str(vcd).unwrap();
    let pkt = db.inspect_state("top.u0.*", 0, 16);
    assert_evidence_packet_bounds(&pkt, "inspect_state", None, 1800, Some(false));

    let raw = pkt.to_json();
    let reparsed: serde_json::Value = serde_json::from_str(&raw).unwrap();
    let direct = pkt.to_json_value();
    assert_eq!(reparsed, direct);
    assert_eq!(direct["truncated"].as_bool(), Some(false));
    assert!(direct["token_estimate"].as_u64().unwrap() <= direct["max_tokens"].as_u64().unwrap());
}

#[test]
fn t1_f06_01_active_driver_cone_3stage_with_locs() {
    let mut db = WaveDb::new();
    let f1 = db.add_file("rtl/stage1.sv");
    let f2 = db.add_file("rtl/stage2.sv");
    let f3 = db.add_file("rtl/out.sv");

    let in0 = db
        .add_signal(
            WaveSignalSpec::new("top.in0", 8)
                .with_decl_loc(Some(SourceLoc {
                    file: f1,
                    line: 3,
                    column: 1,
                    expansion: None,
                }))
                .with_init(WaveValue::from_u64(8, false, 0x11)),
        )
        .unwrap();
    let s1 = db.add_signal(WaveSignalSpec::new("top.s1", 8)).unwrap();
    let s2 = db.add_signal(WaveSignalSpec::new("top.s2", 8)).unwrap();
    let y = db.add_signal(WaveSignalSpec::new("top.y", 8)).unwrap();

    db.record_sample(in0, 10, 0, WaveValue::from_u64(8, false, 0x22))
        .unwrap();
    db.record_sample(s1, 10, 1, WaveValue::from_u64(8, false, 0x23))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 1,
        signal: s1,
        process: "p_stage1".to_string(),
        stmt_id: Some(10),
        loc: Some(SourceLoc {
            file: f1,
            line: 12,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![in0],
        x_injection: None,
    })
    .unwrap();

    db.record_sample(s2, 20, 0, WaveValue::from_u64(8, false, 0x24))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 20,
        delta: 0,
        signal: s2,
        process: "p_stage2".to_string(),
        stmt_id: Some(20),
        loc: Some(SourceLoc {
            file: f2,
            line: 25,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![s1],
        x_injection: None,
    })
    .unwrap();

    db.record_sample(y, 30, 0, WaveValue::from_u64(8, false, 0x25))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 30,
        delta: 0,
        signal: y,
        process: "p_out".to_string(),
        stmt_id: Some(30),
        loc: Some(SourceLoc {
            file: f3,
            line: 38,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![s2],
        x_injection: None,
    })
    .unwrap();

    let pkt = db.active_driver_cone("top.y", 30, 8, None);
    assert_evidence_packet_bounds(&pkt, "active_driver_cone", None, 1800, Some(false));
    let EvidencePayload::ActiveDriverCone(cone) = &pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert_eq!(cone.chain.len(), 4);
    assert_eq!(cone.chain[0].path, "top.y");
    assert_eq!(cone.chain[0].loc.as_deref(), Some("rtl/out.sv:38"));
    assert_eq!(cone.chain[1].path, "top.s2");
    assert_eq!(cone.chain[1].loc.as_deref(), Some("rtl/stage2.sv:25"));
    assert_eq!(cone.chain[2].path, "top.s1");
    assert_eq!(cone.chain[2].loc.as_deref(), Some("rtl/stage1.sv:12"));
    assert_eq!(cone.chain[3].path, "top.in0");
    assert_eq!(cone.chain[3].loc.as_deref(), Some("rtl/stage1.sv:3"));
    assert_eq!(cone.root_causes, vec!["top.in0".to_string()]);
}

#[test]
fn t1_f06_02_active_driver_cone_mux_active_branch_only() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/mux.sv");
    let sel = db
        .add_signal(WaveSignalSpec::new("top.sel", 1).with_init(WaveValue::from_u64(1, false, 1)))
        .unwrap();
    let a = db
        .add_signal(WaveSignalSpec::new("top.a", 8).with_init(WaveValue::from_u64(8, false, 0xaa)))
        .unwrap();
    let b = db
        .add_signal(WaveSignalSpec::new("top.b", 8).with_init(WaveValue::from_u64(8, false, 0xbb)))
        .unwrap();
    let y = db.add_signal(WaveSignalSpec::new("top.y", 8)).unwrap();

    // Even if static driver mentions both `a` and `b`, dynamic attribution records only active `a`.
    db.add_static_driver(
        y,
        StaticDriver {
            process: "always_comb_mux".to_string(),
            loc: Some(SourceLoc {
                file: f,
                line: 10,
                column: 3,
                expansion: None,
            }),
            reads: vec![sel, a, b],
            condition_hint: Some("if (sel)".to_string()),
        },
    )
    .unwrap();

    db.record_sample(sel, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(a, 10, 0, WaveValue::from_u64(8, false, 0x55))
        .unwrap();
    db.record_sample(b, 10, 0, WaveValue::from_u64(8, false, 0x99))
        .unwrap();
    db.record_sample(y, 10, 1, WaveValue::from_u64(8, false, 0x55))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 1,
        signal: y,
        process: "always_comb_mux".to_string(),
        stmt_id: Some(5),
        loc: Some(SourceLoc {
            file: f,
            line: 11,
            column: 7,
            expansion: None,
        }),
        branches: vec![BranchOutcome {
            loc: SourceLoc {
                file: f,
                line: 10,
                column: 5,
                expansion: None,
            },
            kind: BranchKind::If,
            condition: "sel == 1".to_string(),
            evaluated: "1'b1".to_string(),
            taken: true,
        }],
        reads: vec![sel, a],
        x_injection: None,
    })
    .unwrap();

    let pkt = db.active_driver_cone("top.y", 10, 4, None);
    assert_evidence_packet_bounds(&pkt, "active_driver_cone", None, 1800, Some(false));
    let EvidencePayload::ActiveDriverCone(cone) = &pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    let paths: Vec<&str> = cone.chain.iter().map(|n| n.path.as_str()).collect();
    assert!(paths.contains(&"top.a"));
    assert!(paths.contains(&"top.sel"));
    assert!(
        !paths.contains(&"top.b"),
        "inactive mux input top.b must not appear in active driver cone: {paths:?}"
    );
    assert_eq!(cone.chain[0].branches.len(), 1);
    assert_eq!(cone.chain[0].branches[0].condition, "sel == 1");
    assert_eq!(cone.chain[0].branches[0].evaluated, "1'b1");
    assert!(cone.chain[0].branches[0].taken);
}

#[test]
fn t1_f06_03_active_driver_cone_with_what_if_summary() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/ctrl.sv");
    let rst_n = db
        .add_signal(WaveSignalSpec::new("top.rst_n", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let y = db.add_signal(WaveSignalSpec::new("top.y", 4)).unwrap();

    db.record_sample(y, 20, 0, WaveValue::zero(4, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 20,
        delta: 0,
        signal: y,
        process: "ctrl_ff".to_string(),
        stmt_id: Some(3),
        loc: Some(SourceLoc {
            file: f,
            line: 18,
            column: 5,
            expansion: None,
        }),
        branches: vec![BranchOutcome {
            loc: SourceLoc {
                file: f,
                line: 17,
                column: 5,
                expansion: None,
            },
            kind: BranchKind::If,
            condition: "!rst_n".to_string(),
            evaluated: "1'b1".to_string(),
            taken: true,
        }],
        reads: vec![rst_n],
        x_injection: None,
    })
    .unwrap();

    let wi = WhatIfSummary {
        under_ai: true,
        start_time: 20,
        end_time: 40,
        stop_reason: "completed".to_string(),
        stdout_delta: "recovered".to_string(),
        changed_signals: vec![WhatIfSignalDiff {
            path: "top.y".to_string(),
            before: "4'h0".to_string(),
            after: "4'h5".to_string(),
            has_x: false,
            has_z: false,
        }],
    };

    let pkt = db.active_driver_cone("top.y", 25, 4, Some(&wi));
    let json = assert_evidence_packet_bounds(&pkt, "active_driver_cone", None, 1800, Some(false));
    let wi_json = json.get("payload").and_then(|p| p.get("what_if")).unwrap();
    assert_eq!(
        wi_json.get("under_ai").and_then(JsonVal::as_bool),
        Some(true)
    );
    assert_eq!(
        wi_json.get("stop_reason").and_then(JsonVal::as_str),
        Some("completed")
    );
    let diffs = wi_json
        .get("changed_signals")
        .and_then(JsonVal::as_arr)
        .unwrap();
    assert_eq!(diffs.len(), 1);
    assert_eq!(
        diffs[0].get("after").and_then(JsonVal::as_str),
        Some("4'h5")
    );
}

#[test]
fn t1_f06_05_active_driver_cone_deterministic_byte_identical() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/det.sv");
    let a = db
        .add_signal(WaveSignalSpec::new("top.a", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    let b = db
        .add_signal(WaveSignalSpec::new("top.b", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    let y = db.add_signal(WaveSignalSpec::new("top.y", 8)).unwrap();

    db.add_static_driver(
        y,
        StaticDriver {
            process: "comb_y".to_string(),
            loc: Some(SourceLoc {
                file: f,
                line: 22,
                column: 3,
                expansion: None,
            }),
            reads: vec![a, b],
            condition_hint: Some("a + b".to_string()),
        },
    )
    .unwrap();
    db.record_sample(y, 15, 0, WaveValue::from_u64(8, false, 0x33))
        .unwrap();

    let pkt1 = db.active_driver_cone("top.y", 15, 4, None);
    let pkt2 = db.active_driver_cone("top.y", 15, 4, None);
    assert_evidence_packet_bounds(&pkt1, "active_driver_cone", None, 1800, Some(false));
    assert_eq!(pkt1.to_json(), pkt2.to_json());
}

#[test]
fn t1_f07_01_find_x_origin_uninit_reg_3_flops() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/regs.sv");

    let r = db
        .add_signal(
            WaveSignalSpec::new("top.r", 8).with_decl_loc(Some(SourceLoc {
                file: f,
                line: 5,
                column: 3,
                expansion: None,
            })),
        )
        .unwrap();
    let q0 = db
        .add_signal(WaveSignalSpec::new("top.q0", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    let q1 = db
        .add_signal(WaveSignalSpec::new("top.q1", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    let q2 = db
        .add_signal(WaveSignalSpec::new("top.q2", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();

    // q0 samples r at t=10, q1 samples q0 at t=20, q2 samples q1 at t=30
    for (time, sig, src, line) in [(10, q0, r, 10), (20, q1, q0, 14), (30, q2, q1, 18)] {
        db.record_sample(sig, time, 0, WaveValue::all_x(8, false))
            .unwrap();
        db.record_attribution(DriverAttribution {
            time,
            delta: 0,
            signal: sig,
            process: format!("ff_{line}"),
            stmt_id: Some(line),
            loc: Some(SourceLoc {
                file: f,
                line,
                column: 5,
                expansion: None,
            }),
            branches: Vec::new(),
            reads: vec![src],
            x_injection: Some(XInjectionKind::UpstreamX),
        })
        .unwrap();
    }

    let pkt = db.find_x_origin("top.q2", 50);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.origin_signal.as_deref(), Some("top.r"));
    assert_eq!(xp.origin_time, Some(0));
    assert_eq!(xp.injection_kind.as_deref(), Some("uninit"));
    assert_eq!(xp.origin_loc.as_deref(), Some("rtl/regs.sv:5"));
    assert_eq!(xp.chain.len(), 4);
    assert_eq!(xp.chain[0].signal, "top.q2");
    assert_eq!(xp.chain[3].signal, "top.r");
}

#[test]
fn t1_f07_02_find_x_origin_mid_sim_mux_delta() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/mux.sv");
    let sel = db
        .add_signal(WaveSignalSpec::new("top.sel", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let y = db
        .add_signal(WaveSignalSpec::new("top.y", 4).with_init(WaveValue::from_u64(4, false, 0xa)))
        .unwrap();

    db.record_sample(y, 10, 0, WaveValue::from_u64(4, false, 0xb))
        .unwrap();
    db.record_sample(sel, 30, 1, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(y, 30, 2, WaveValue::all_x(4, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 30,
        delta: 2,
        signal: y,
        process: "comb_mux".to_string(),
        stmt_id: Some(42),
        loc: Some(SourceLoc {
            file: f,
            line: 19,
            column: 5,
            expansion: None,
        }),
        branches: vec![BranchOutcome {
            loc: SourceLoc {
                file: f,
                line: 18,
                column: 5,
                expansion: None,
            },
            kind: BranchKind::If,
            condition: "sel == 1'b1".to_string(),
            evaluated: "1'bx".to_string(),
            taken: false,
        }],
        reads: vec![sel],
        x_injection: Some(XInjectionKind::ExplicitXLiteral),
    })
    .unwrap();

    let pkt = db.find_x_origin("top.y", 40);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.origin_signal.as_deref(), Some("top.y"));
    assert_eq!(xp.origin_time, Some(30));
    assert_eq!(xp.origin_delta, Some(2));
    assert_eq!(xp.origin_process.as_deref(), Some("comb_mux"));
    assert_eq!(xp.origin_stmt_id, Some(42));
    assert_eq!(xp.origin_loc.as_deref(), Some("rtl/mux.sv:19"));
    assert_eq!(xp.origin_branches.len(), 1);
    assert_eq!(xp.origin_branches[0].evaluated, "1'bx");
}

#[test]
fn t1_f07_03_find_x_origin_tristate_contention() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/tristate.sv");
    let drv_a = db
        .add_signal(WaveSignalSpec::new("top.drv_a", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let drv_b = db
        .add_signal(WaveSignalSpec::new("top.drv_b", 1).with_init(WaveValue::all_z(1, false)))
        .unwrap();
    let bus = db
        .add_signal(
            WaveSignalSpec::new("top.bus", 1)
                .with_is_net(true)
                .with_init(WaveValue::zero(1, false)),
        )
        .unwrap();

    db.record_sample(drv_b, 25, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(bus, 25, 1, WaveValue::all_x(1, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 25,
        delta: 1,
        signal: bus,
        process: "resolve_net_bus".to_string(),
        stmt_id: Some(77),
        loc: Some(SourceLoc {
            file: f,
            line: 27,
            column: 3,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![drv_a, drv_b],
        x_injection: Some(XInjectionKind::TristateContention),
    })
    .unwrap();

    let pkt = db.find_x_origin("top.bus", 30);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.origin_signal.as_deref(), Some("top.bus"));
    assert_eq!(xp.origin_time, Some(25));
    assert_eq!(xp.origin_delta, Some(1));
    assert_eq!(xp.injection_kind.as_deref(), Some("tristate_contention"));
    assert_eq!(xp.origin_process.as_deref(), Some("resolve_net_bus"));
    assert_eq!(xp.origin_loc.as_deref(), Some("rtl/tristate.sv:27"));
}

#[test]
fn t1_f07_04_find_x_origin_oob_array_read() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/mem.sv");
    let idx = db
        .add_signal(WaveSignalSpec::new("top.idx", 4).with_init(WaveValue::from_u64(4, false, 15)))
        .unwrap();
    let rdata = db
        .add_signal(WaveSignalSpec::new("top.rdata", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    let q = db
        .add_signal(WaveSignalSpec::new("top.q", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();

    db.record_sample(rdata, 15, 0, WaveValue::all_x(8, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 15,
        delta: 0,
        signal: rdata,
        process: "comb_mem_read".to_string(),
        stmt_id: Some(31),
        loc: Some(SourceLoc {
            file: f,
            line: 44,
            column: 9,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![idx],
        x_injection: Some(XInjectionKind::XIndex),
    })
    .unwrap();

    db.record_sample(q, 20, 0, WaveValue::all_x(8, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 20,
        delta: 0,
        signal: q,
        process: "ff_q".to_string(),
        stmt_id: Some(32),
        loc: Some(SourceLoc {
            file: f,
            line: 50,
            column: 9,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![rdata],
        x_injection: Some(XInjectionKind::UpstreamX),
    })
    .unwrap();

    let pkt = db.find_x_origin("top.q", 40);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.origin_signal.as_deref(), Some("top.rdata"));
    assert_eq!(xp.origin_time, Some(15));
    assert_eq!(xp.injection_kind.as_deref(), Some("x_index"));
    assert_eq!(xp.origin_loc.as_deref(), Some("rtl/mem.sv:44"));
}

#[test]
fn t1_f07_05_find_x_origin_partial_bit_x_8bit() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/partial.sv");
    let data = db
        .add_signal(WaveSignalSpec::new("top.data", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    let out = db
        .add_signal(WaveSignalSpec::new("top.out", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();

    // Only bit [3] is X (val=0, xz=0x08); other bits are known 8'b1010_0101 (0xa5)
    let partial_x = WaveValue::from_planes(8, false, vec![0xa5], vec![0x08], false);
    assert!(partial_x.has_x());
    assert_eq!(partial_x.xz_bit_count(), 1);
    assert_eq!(partial_x.xz_bits(8), vec![3]);

    db.record_sample(data, 10, 0, partial_x.clone()).unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 0,
        signal: data,
        process: "gen_data".to_string(),
        stmt_id: Some(8),
        loc: Some(SourceLoc {
            file: f,
            line: 16,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: Vec::new(),
        x_injection: Some(XInjectionKind::ArithmeticOrShiftX),
    })
    .unwrap();

    db.record_sample(out, 20, 0, partial_x).unwrap();
    db.record_attribution(DriverAttribution {
        time: 20,
        delta: 0,
        signal: out,
        process: "ff_out".to_string(),
        stmt_id: Some(9),
        loc: Some(SourceLoc {
            file: f,
            line: 24,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![data],
        x_injection: Some(XInjectionKind::UpstreamX),
    })
    .unwrap();

    let pkt = db.find_x_origin("top.out", 30);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.origin_signal.as_deref(), Some("top.data"));
    assert_eq!(xp.origin_time, Some(10));
    assert_eq!(xp.injection_kind.as_deref(), Some("arithmetic_or_shift_x"));
    assert_eq!(xp.origin_loc.as_deref(), Some("rtl/partial.sv:16"));
}

#[test]
fn t1_f08_01_query_wave_window_transition_counts() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$var wire 1 ! clk $end
$var logic 4 # data $end
$upscope $end
$enddefinitions $end
$dumpvars
0!
b0000 #
$end
#10
1!
b0001 #
#20
0!
#30
1!
b0010 #
#40
0!
#50
1!
bxxxx #
#60
0!
#70
1!
b0011 #
#80
0!
#90
1!
#100
0!
#110
1!
b1111 #
";
    let db = WaveDb::from_vcd_str(vcd).unwrap();
    let opts = WindowQueryOptions {
        clock_signal: Some("top.clk".to_string()),
        stall_min_cycles: 0,
        auto_detect_fsm: false,
        ..WindowQueryOptions::default()
    };
    let pkt = db.query_wave_window(&["top.*".to_string()], 0, 100, &opts);
    assert_evidence_packet_bounds(&pkt, "query_wave_window", None, 1800, Some(false));
    let EvidencePayload::QueryWaveWindow(w) = &pkt.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert_eq!(w.t_start, 0);
    assert_eq!(w.t_end, 100);

    let clk = w.signals.iter().find(|s| s.path == "top.clk").unwrap();
    assert_eq!(clk.transitions, 10);
    assert_eq!(clk.x_transitions, 0);
    assert_eq!(clk.first_value, "1'b0");
    assert_eq!(clk.last_value, "1'b0");
    assert_eq!(clk.distinct_values, 2);

    let data = w.signals.iter().find(|s| s.path == "top.data").unwrap();
    // Changes inside (0..=100]: #10, #30, #50, #70 -> 4 transitions; #110 excluded
    assert_eq!(data.transitions, 4);
    assert_eq!(data.x_transitions, 1);
    assert_eq!(data.first_value, "4'b0000");
    assert_eq!(data.last_value, "4'b0011");
    assert!(data.has_x);
}

#[test]
fn t1_f08_02_query_wave_window_stall_interval_detection() {
    let mut db = WaveDb::new();
    let clk = db
        .add_signal(WaveSignalSpec::new("top.clk", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let valid = db
        .add_signal(WaveSignalSpec::new("top.valid", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let ready = db
        .add_signal(WaveSignalSpec::new("top.ready", 1).with_init(WaveValue::from_u64(1, false, 1)))
        .unwrap();

    // Clock posedges at 10, 20, ..., 100 (period 10)
    for t in (5..=105).step_by(5) {
        let v = u64::from((t / 5) % 2 == 0);
        db.record_sample(clk, t, 0, WaveValue::from_u64(1, false, v))
            .unwrap();
    }
    // valid=1, ready=0 from t=20 to t=80 (posedge count in (20..=80] = 30,40,50,60,70,80 -> 6 cycles)
    db.record_sample(valid, 20, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(ready, 20, 0, WaveValue::zero(1, false))
        .unwrap();
    db.record_sample(ready, 80, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(valid, 90, 0, WaveValue::zero(1, false))
        .unwrap();

    let opts = WindowQueryOptions {
        clock_signal: Some("top.clk".to_string()),
        stall_min_cycles: 4,
        stall_conditions: vec![StallCondSpec {
            label: "axi_backpressure".to_string(),
            terms: vec![
                ("top.valid".to_string(), "1'b1".to_string()),
                ("top.ready".to_string(), "1'b0".to_string()),
            ],
            min_cycles: 4,
        }],
        ..WindowQueryOptions::default()
    };

    let pkt = db.query_wave_window(&["top.*".to_string()], 0, 100, &opts);
    assert_evidence_packet_bounds(&pkt, "query_wave_window", None, 1800, Some(false));
    let EvidencePayload::QueryWaveWindow(w) = &pkt.payload else {
        panic!("expected QueryWaveWindow");
    };
    let cond = w
        .stall_intervals
        .iter()
        .find(|s| s.kind == "condition_stall" && s.label == "axi_backpressure")
        .expect("condition_stall detected");
    assert_eq!(cond.t_start, 20);
    assert_eq!(cond.t_end, 80);
    assert_eq!(cond.cycles, 6);

    assert!(w
        .stall_intervals
        .iter()
        .any(|s| s.kind == "stuck_at" && s.signal == "top.valid" && s.cycles >= 4));
}

#[test]
fn t1_f08_03_query_wave_window_fsm_timeline() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/fsm.sv");
    let clk = db
        .add_signal(WaveSignalSpec::new("top.clk", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let state = db
        .add_signal(WaveSignalSpec::new("top.ctrl_state", 2).with_init(WaveValue::zero(2, false)))
        .unwrap();

    for t in (5..=100).step_by(5) {
        let v = u64::from((t / 5) % 2 == 0);
        db.record_sample(clk, t, 0, WaveValue::from_u64(1, false, v))
            .unwrap();
    }

    for (t, val, line) in [(20, 1, 15), (40, 2, 22), (60, 3, 29), (80, 0, 35)] {
        db.record_sample(state, t, 0, WaveValue::from_u64(2, false, val))
            .unwrap();
        db.record_attribution(DriverAttribution {
            time: t,
            delta: 0,
            signal: state,
            process: "fsm_next".to_string(),
            stmt_id: Some(line),
            loc: Some(SourceLoc {
                file: f,
                line,
                column: 5,
                expansion: None,
            }),
            branches: Vec::new(),
            reads: Vec::new(),
            x_injection: None,
        })
        .unwrap();
    }

    let mut names = BTreeMap::new();
    names.insert("0".to_string(), "IDLE".to_string());
    names.insert("1".to_string(), "REQ".to_string());
    names.insert("2".to_string(), "DATA".to_string());
    names.insert("3".to_string(), "DONE".to_string());

    let opts = WindowQueryOptions {
        clock_signal: Some("top.clk".to_string()),
        stall_min_cycles: 0,
        fsm_signals: vec![FsmSpec {
            signal: "top.ctrl_state".to_string(),
            state_names: names,
        }],
        ..WindowQueryOptions::default()
    };

    let pkt = db.query_wave_window(&["top.ctrl_state".to_string()], 0, 100, &opts);
    assert_evidence_packet_bounds(&pkt, "query_wave_window", None, 1800, Some(false));
    let EvidencePayload::QueryWaveWindow(w) = &pkt.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert_eq!(w.fsm_timelines.len(), 1);
    let tl = &w.fsm_timelines[0];
    assert_eq!(tl.signal, "top.ctrl_state");
    assert_eq!(tl.transitions.len(), 4);
    assert_eq!(
        (
            tl.transitions[0].time,
            tl.transitions[0].from_state.as_str(),
            tl.transitions[0].to_state.as_str(),
            tl.transitions[0].loc.as_deref(),
        ),
        (20, "IDLE", "REQ", Some("rtl/fsm.sv:15"))
    );
    assert_eq!(tl.transitions[1].to_state, "DATA");
    assert_eq!(tl.transitions[2].to_state, "DONE");
    assert_eq!(tl.transitions[3].to_state, "IDLE");

    let idle_dwell = tl.dwell.iter().find(|d| d.state == "IDLE").unwrap();
    assert_eq!(idle_dwell.visits, 2);
    assert_eq!(idle_dwell.total_ticks, 40);
    assert_eq!(idle_dwell.total_cycles, 4);
}

#[test]
fn t1_f08_04_query_wave_window_protocol_bursts() {
    let mut db = WaveDb::new();
    let clk = db
        .add_signal(WaveSignalSpec::new("top.clk", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let valid = db
        .add_signal(WaveSignalSpec::new("top.valid", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    let _ready = db
        .add_signal(WaveSignalSpec::new("top.ready", 1).with_init(WaveValue::from_u64(1, false, 1)))
        .unwrap();
    let data = db
        .add_signal(WaveSignalSpec::new("top.data", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();

    // Posedges at 10, 20, ..., 130
    for t in (5..=135).step_by(5) {
        let v = u64::from((t / 5) % 2 == 0);
        db.record_sample(clk, t, 0, WaveValue::from_u64(1, false, v))
            .unwrap();
    }

    // Burst 1: valid=1, ready=1 at posedges 20, 30, 40, 50 (4 beats)
    for (idx, t) in [20u64, 30, 40, 50].iter().enumerate() {
        db.record_sample(valid, *t, 0, WaveValue::from_u64(1, false, 1))
            .unwrap();
        db.record_sample(
            data,
            *t,
            0,
            WaveValue::from_u64(8, false, 0xa0 + idx as u64),
        )
        .unwrap();
    }
    db.record_sample(valid, 60, 0, WaveValue::zero(1, false))
        .unwrap();

    // Idle gap at 60, 70, 80
    // Burst 2: valid=1, ready=1 at posedges 90, 100, 110, 120 (4 beats)
    for (idx, t) in [90u64, 100, 110, 120].iter().enumerate() {
        db.record_sample(valid, *t, 0, WaveValue::from_u64(1, false, 1))
            .unwrap();
        db.record_sample(
            data,
            *t,
            0,
            WaveValue::from_u64(8, false, 0xb0 + idx as u64),
        )
        .unwrap();
    }
    db.record_sample(valid, 130, 0, WaveValue::zero(1, false))
        .unwrap();

    let opts = WindowQueryOptions {
        clock_signal: Some("top.clk".to_string()),
        stall_min_cycles: 0,
        auto_detect_fsm: false,
        protocol_bursts: vec![BurstSpec {
            name: "axi_stream".to_string(),
            valid_signal: "top.valid".to_string(),
            ready_signal: Some("top.ready".to_string()),
            data_signals: vec!["top.data".to_string()],
        }],
        ..WindowQueryOptions::default()
    };

    let pkt = db.query_wave_window(
        &["top.valid".to_string(), "top.data".to_string()],
        0,
        130,
        &opts,
    );
    assert_evidence_packet_bounds(&pkt, "query_wave_window", None, 1800, Some(false));
    let EvidencePayload::QueryWaveWindow(w) = &pkt.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert_eq!(w.protocol_bursts.len(), 2);
    assert_eq!(w.protocol_bursts[0].t_start, 20);
    assert_eq!(w.protocol_bursts[0].t_end, 50);
    assert_eq!(w.protocol_bursts[0].beats, 4);
    assert_eq!(w.protocol_bursts[0].stalled_beats, 0);
    assert_eq!(
        w.protocol_bursts[0].sample_values,
        vec!["8'ha0", "8'ha1", "8'ha2", "8'ha3"]
    );
    assert_eq!(w.protocol_bursts[1].t_start, 90);
    assert_eq!(w.protocol_bursts[1].t_end, 120);
    assert_eq!(w.protocol_bursts[1].beats, 4);
}

#[cfg(feature = "fst")]
#[test]
fn t1_f08_05_query_wave_window_fst_parity() {
    let ws = TempWorkspace::new("t1_f08_05").expect("temp workspace");
    let fst_path = ws.path("window.fst");

    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-e2e".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };

    {
        let mut hdr = open_fst(&fst_path, &info).unwrap();
        hdr.scope("top", "top", FstScopeType::Module).unwrap();
        let clk_h = hdr
            .var(
                "clk",
                FstSignalType::bit_vec(1),
                FstVarType::Wire,
                FstVarDirection::Input,
                None,
            )
            .unwrap();
        let valid_h = hdr
            .var(
                "valid",
                FstSignalType::bit_vec(1),
                FstVarType::Logic,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        let fsm_h = hdr
            .var(
                "fsm_state",
                FstSignalType::bit_vec(2),
                FstVarType::Logic,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();

        let mut w = hdr.finish().unwrap();
        w.time_change(0).unwrap();
        w.signal_change(clk_h, b"0").unwrap();
        w.signal_change(valid_h, b"0").unwrap();
        w.signal_change(fsm_h, b"00").unwrap();

        for t in (5u64..=100).step_by(5) {
            w.time_change(t).unwrap();
            let clk_b = if (t / 5) % 2 == 0 { b"1" } else { b"0" };
            w.signal_change(clk_h, clk_b).unwrap();
            match t {
                20 => {
                    w.signal_change(valid_h, b"1").unwrap();
                    w.signal_change(fsm_h, b"01").unwrap();
                }
                40 => w.signal_change(fsm_h, b"10").unwrap(),
                70 => {
                    w.signal_change(valid_h, b"0").unwrap();
                    w.signal_change(fsm_h, b"00").unwrap();
                }
                _ => {}
            }
        }
        w.finish().unwrap();
    }

    let mut vcd = String::from(
        "$timescale 1ns $end\n$scope module top $end\n\
         $var wire 1 ! clk $end\n$var logic 1 # valid $end\n$var logic 2 $ fsm_state $end\n\
         $upscope $end\n$enddefinitions $end\n$dumpvars\n0!\n0#\nb00 $\n$end\n",
    );
    for t in (5u64..=100).step_by(5) {
        use std::fmt::Write as _;
        let _ = writeln!(vcd, "#{t}");
        let clk_b = u8::from((t / 5) % 2 == 0);
        let _ = writeln!(vcd, "{clk_b}!");
        match t {
            20 => vcd.push_str("1#\nb01 $\n"),
            40 => vcd.push_str("b10 $\n"),
            70 => vcd.push_str("0#\nb00 $\n"),
            _ => {}
        }
    }

    let fst_db = WaveDb::from_fst_file(&fst_path).unwrap();
    let vcd_db = WaveDb::from_vcd_str(&vcd).unwrap();
    let opts = WindowQueryOptions {
        clock_signal: Some("top.clk".to_string()),
        stall_min_cycles: 4,
        auto_detect_fsm: true,
        ..WindowQueryOptions::default()
    };

    let p_fst = fst_db.query_wave_window(&["top.*".to_string()], 10, 90, &opts);
    let p_vcd = vcd_db.query_wave_window(&["top.*".to_string()], 10, 90, &opts);
    assert_evidence_packet_bounds(&p_fst, "query_wave_window", None, 1800, Some(false));
    assert_eq!(p_fst.to_json(), p_vcd.to_json());
}

#[test]
fn t1_f09_01_diff_traces_first_divergence_t45() {
    let ref_vcd = r"
$timescale 1ns $end
$scope module top $end
$var logic 8 ! dout $end
$upscope $end
$enddefinitions $end
$dumpvars
b00000000 !
$end
#10
b00000001 !
#20
b00000010 !
#45
b00010010 !
";
    let dut_vcd = r"
$timescale 1ns $end
$scope module top $end
$var logic 8 ! dout $end
$upscope $end
$enddefinitions $end
$dumpvars
b00000000 !
$end
#10
b00000001 !
#20
b00000010 !
#45
b00110100 !
";
    let ref_db = WaveDb::from_vcd_str(ref_vcd).unwrap();
    let dut_db = WaveDb::from_vcd_str(dut_vcd).unwrap();

    let pkt = diff_traces(&ref_db, &dut_db, &TraceMapping::default());
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(d) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert!(!d.equivalent);
    assert_eq!(d.t_div, Some(45));
    assert_eq!(d.compared_ports, 1);
    assert_eq!(d.divergences.len(), 1);
    assert_eq!(d.divergences[0].ref_signal, "top.dout");
    assert_eq!(d.divergences[0].ref_value, "8'h12");
    assert_eq!(d.divergences[0].dut_value, "8'h34");
}

#[test]
fn t1_f09_02_diff_traces_renamed_port_mapping() {
    let mut ref_db = WaveDb::new();
    let r_bus = ref_db
        .add_signal(
            WaveSignalSpec::new("sc_top.sc_bus", 16)
                .with_four_state(false)
                .with_init(WaveValue::zero(16, false)),
        )
        .unwrap();
    ref_db
        .record_sample(r_bus, 10, 0, WaveValue::from_u64(16, false, 0x1234))
        .unwrap();
    ref_db
        .record_sample(r_bus, 30, 0, WaveValue::from_u64(16, false, 0x5678))
        .unwrap();

    let mut dut_db = WaveDb::new();
    let d_bus = dut_db
        .add_signal(
            WaveSignalSpec::new("rtl_top.rtl_bus", 16).with_init(WaveValue::zero(16, false)),
        )
        .unwrap();
    dut_db
        .record_sample(d_bus, 10, 0, WaveValue::from_u64(16, false, 0x1234))
        .unwrap();
    dut_db
        .record_sample(d_bus, 30, 0, WaveValue::from_u64(16, false, 0x5679))
        .unwrap();

    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc_top.sc_bus".to_string(),
            dut_signal: "rtl_top.rtl_bus".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        auto_match_by_name: false,
        ..TraceMapping::default()
    };

    let pkt = WaveDb::diff_traces(&ref_db, &dut_db, &mapping);
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(d) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert_eq!(d.compared_ports, 1);
    assert_eq!(d.t_div, Some(30));
    assert_eq!(d.divergences[0].ref_signal, "sc_top.sc_bus");
    assert_eq!(d.divergences[0].dut_signal, "rtl_top.rtl_bus");
}

#[test]
fn t1_f09_03_diff_traces_sv_to_sc_x_guard_violation() {
    let mut ref_db = WaveDb::new();
    let r_sig = ref_db
        .add_signal(
            WaveSignalSpec::new("sc_top.out_bit", 1)
                .with_four_state(false)
                .with_init(WaveValue::zero(1, false)),
        )
        .unwrap();
    ref_db
        .record_sample(r_sig, 30, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();

    let mut dut_db = WaveDb::new();
    let d_sig = dut_db
        .add_signal(WaveSignalSpec::new("sv_top.out_bit", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    dut_db
        .record_sample(d_sig, 30, 0, WaveValue::all_x(1, false))
        .unwrap();

    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc_top.out_bit".to_string(),
            dut_signal: "sv_top.out_bit".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        ..TraceMapping::default()
    };

    let pkt = diff_traces(&ref_db, &dut_db, &mapping);
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(d) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert_eq!(d.t_div, Some(30));
    assert!(d.divergences[0].x_guard_violated);
    assert_eq!(d.x_guard_violations.len(), 1);
    let xg = &d.x_guard_violations[0];
    assert_eq!(xg.time, 30);
    assert!(xg.has_x);
    assert!(!xg.has_z);
    assert_eq!(xg.xz_bit_count, 1);
    assert_eq!(xg.xz_bits, vec![0]);
}

#[test]
fn t1_f09_04_diff_traces_embeds_local_causal_cone() {
    let mut ref_db = WaveDb::new();
    let r_out = ref_db
        .add_signal(
            WaveSignalSpec::new("top.out", 8)
                .with_four_state(false)
                .with_init(WaveValue::zero(8, false)),
        )
        .unwrap();
    ref_db
        .record_sample(r_out, 40, 0, WaveValue::from_u64(8, false, 0x0a))
        .unwrap();

    let mut dut_db = WaveDb::new();
    let f = dut_db.add_file("rtl/alu.sv");
    let mode = dut_db
        .add_signal(WaveSignalSpec::new("top.mode", 1).with_init(WaveValue::from_u64(1, false, 1)))
        .unwrap();
    let d_out = dut_db
        .add_signal(WaveSignalSpec::new("top.out", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    dut_db
        .record_sample(d_out, 40, 0, WaveValue::from_u64(8, false, 0x0b))
        .unwrap();
    dut_db
        .record_attribution(DriverAttribution {
            time: 40,
            delta: 0,
            signal: d_out,
            process: "comb_alu".to_string(),
            stmt_id: Some(15),
            loc: Some(SourceLoc {
                file: f,
                line: 63,
                column: 7,
                expansion: None,
            }),
            branches: vec![BranchOutcome {
                loc: SourceLoc {
                    file: f,
                    line: 62,
                    column: 7,
                    expansion: None,
                },
                kind: BranchKind::If,
                condition: "mode".to_string(),
                evaluated: "1'b1".to_string(),
                taken: true,
            }],
            reads: vec![mode],
            x_injection: None,
        })
        .unwrap();

    let pkt = diff_traces(&ref_db, &dut_db, &TraceMapping::default());
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(d) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert_eq!(d.t_div, Some(40));
    assert_ne!(d.local_causal_cone, []);
    assert_eq!(d.local_causal_cone[0].path, "top.out");
    assert_eq!(d.local_causal_cone[0].loc.as_deref(), Some("rtl/alu.sv:63"));
    assert_eq!(d.local_causal_cone[0].branches.len(), 1);
    assert_eq!(d.local_causal_cone[0].branches[0].condition, "mode");
}

#[test]
fn t1_f09_05_diff_traces_earliest_t_div_among_multiple_signals() {
    let ref_vcd = r"
$timescale 1ns $end
$scope module top $end
$var logic 8 ! sig_a $end
$var logic 8 # sig_b $end
$var logic 8 $ sig_c $end
$upscope $end
$enddefinitions $end
$dumpvars
b00000000 !
b00000000 #
b00000000 $
$end
#20
b00000001 !
b00000010 $
#40
b00000011 #
";
    let dut_vcd = r"
$timescale 1ns $end
$scope module top $end
$var logic 8 ! sig_a $end
$var logic 8 # sig_b $end
$var logic 8 $ sig_c $end
$upscope $end
$enddefinitions $end
$dumpvars
b00000000 !
b00000000 #
b00000000 $
$end
#20
b11111111 !
b11111110 $
#40
b11111100 #
";
    let ref_db = WaveDb::from_vcd_str(ref_vcd).unwrap();
    let dut_db = WaveDb::from_vcd_str(dut_vcd).unwrap();

    let pkt = diff_traces(&ref_db, &dut_db, &TraceMapping::default());
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(d) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert_eq!(d.t_div, Some(20));
    let div_sigs: Vec<&str> = d
        .divergences
        .iter()
        .map(|e| e.dut_signal.as_str())
        .collect();
    assert_eq!(div_sigs, vec!["top.sig_a", "top.sig_c"]);
}

// ============================================================================
// Tier 2 — Boundary, Edge & Negative Cases (F04..F09)
// ============================================================================

#[test]
fn t2_f04_01_vcd_empty_and_missing_file_errors() {
    let empty_err = WaveDb::from_vcd_str("").unwrap_err();
    assert!(matches!(empty_err, WaveDbError::VcdParse { .. }));
    assert_eq!(empty_err.code(), "E_WAVEDB_VCD_PARSE");

    let ws = TempWorkspace::new("t2_f04_01").expect("temp workspace");
    let empty_file = ws.write_file("empty.vcd", "").unwrap();
    let file_err = WaveDb::from_vcd_file(&empty_file).unwrap_err();
    assert!(matches!(file_err, WaveDbError::VcdParse { .. }));

    let invalid_utf8_file = ws
        .write_bytes("binary.vcd", &[0xff, 0xfe, 0x00, 0x80])
        .unwrap();
    let bin_err = WaveDb::from_vcd_file(&invalid_utf8_file).unwrap_err();
    assert!(matches!(bin_err, WaveDbError::Io(_)));

    let missing_err = WaveDb::from_vcd_file(ws.path("does_not_exist.vcd")).unwrap_err();
    assert!(matches!(missing_err, WaveDbError::Io(_)));
    assert_eq!(missing_err.code(), "E_WAVEDB_IO");
}

#[test]
fn t2_f04_02_vcd_truncated_header_and_invalid_bit_char() {
    let no_enddef = r"
$timescale 1ns $end
$scope module top $end
$var wire 1 ! clk $end
$upscope $end
";
    let err1 = WaveDb::from_vcd_str(no_enddef).unwrap_err();
    assert!(matches!(err1, WaveDbError::VcdParse { .. }));

    let bad_scalar = r"
$timescale 1ns $end
$scope module top $end
$var wire 1 ! clk $end
$upscope $end
$enddefinitions $end
#10
q!
";
    let err2 = WaveDb::from_vcd_str(bad_scalar).unwrap_err();
    assert!(matches!(err2, WaveDbError::VcdParse { .. }));

    let bad_vec = r"
$timescale 1ns $end
$scope module top $end
$var logic 4 # bus $end
$upscope $end
$enddefinitions $end
#10
b10q0 #
";
    let err3 = WaveDb::from_vcd_str(bad_vec).unwrap_err();
    assert!(matches!(err3, WaveDbError::VcdParse { .. }));
}

#[cfg(feature = "fst")]
#[test]
fn t2_f04_03_fst_corrupt_and_empty_file_errors() {
    let ws = TempWorkspace::new("t2_f04_03").expect("temp workspace");

    let empty_fst = ws.write_bytes("empty.fst", &[]).unwrap();
    let err_empty = WaveDb::from_fst_file(&empty_fst).unwrap_err();
    assert!(matches!(err_empty, WaveDbError::FstParse(_)));
    assert_eq!(err_empty.code(), "E_WAVEDB_FST_PARSE");

    let garbage_fst = ws
        .write_bytes("garbage.fst", b"NOT_AN_FST_HEADER\x00\xff\x01\x02\x03")
        .unwrap();
    let err_garbage = WaveDb::from_fst_file(&garbage_fst).unwrap_err();
    assert!(matches!(err_garbage, WaveDbError::FstParse(_)));
    assert_eq!(err_garbage.code(), "E_WAVEDB_FST_PARSE");
}

#[test]
fn t2_f04_05_vcd_long_hierarchy_path_and_1025bit_vector() {
    let mut vcd = String::from("$timescale 1ns $end\n");
    let mut expected_scope = String::new();
    for i in 0..32 {
        use std::fmt::Write as _;
        let seg = format!("sub_hierarchy_segment_{i:02}");
        let _ = writeln!(vcd, "$scope module {seg} $end");
        if !expected_scope.is_empty() {
            expected_scope.push('.');
        }
        expected_scope.push_str(&seg);
    }
    vcd.push_str("$var logic 1025 ! mega_bus $end\n");
    for _ in 0..32 {
        vcd.push_str("$upscope $end\n");
    }
    vcd.push_str("$enddefinitions $end\n#0\nb");
    // 1025-bit vector: MSB [1024] = '1', middle [512] = 'z', LSB [0] = '1'
    let mut bits = vec!['0'; 1025];
    bits[0] = '1'; // MSB -> bit index 1024
    bits[512] = 'z'; // bit index 512
    bits[1024] = '1'; // LSB -> bit index 0
    for ch in bits {
        vcd.push(ch);
    }
    vcd.push_str(" !\n");

    let full_path = format!("{expected_scope}.mega_bus");
    assert!(full_path.len() > 512, "path len={}", full_path.len());

    let db = WaveDb::from_vcd_str(&vcd).expect("long path & 1025-bit vector VCD parses");
    let id = db.signal_id(&full_path).expect("long path resolves");
    let meta = db.signal_meta(id).unwrap();
    assert_eq!(meta.width, 1025);

    let val = db.value_at(id, 0).unwrap();
    assert_eq!(val.bit(1024), WaveBit4::One);
    assert_eq!(val.bit(512), WaveBit4::Z);
    assert_eq!(val.bit(0), WaveBit4::One);
    assert!(val.has_z());
    assert!(!val.has_x());
    assert_eq!(val.xz_bit_count(), 1);
    assert_eq!(val.xz_bits(4), vec![512]);
}

#[test]
fn t2_f05_01_inspect_state_nonmatching_glob_returns_not_found() {
    let empty_db = WaveDb::new();
    let empty_pkt = empty_db.inspect_state("nonexistent.*", 10, 32);
    assert_evidence_packet_bounds(&empty_pkt, "inspect_state", None, 1800, Some(false));
    assert_eq!(empty_pkt.status, "empty");

    let mut db = WaveDb::new();
    db.add_signal(WaveSignalSpec::new("top.clk", 1)).unwrap();
    db.add_signal(WaveSignalSpec::new("top.data", 8)).unwrap();

    let pkt = db.inspect_state("nonexistent.*", 10, 32);
    assert_evidence_packet_bounds(&pkt, "inspect_state", None, 1800, Some(false));
    assert_eq!(pkt.status, "not_found");
    let EvidencePayload::InspectState(p) = &pkt.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(p.total_matched, 0);
    assert_eq!(p.signals, []);

    // Typoed exact query produces did_you_mean hint
    let hint_pkt = db.inspect_state("top.clkk", 10, 32);
    assert_eq!(hint_pkt.status, "not_found");
    assert!(
        hint_pkt.warnings.iter().any(|w| w.contains("top.clk")),
        "expected did_you_mean hint in {:?}",
        hint_pkt.warnings
    );
}

#[test]
fn t2_f05_02_inspect_state_time_zero_and_u64_max() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$var logic 8 ! bus $end
$upscope $end
$enddefinitions $end
$dumpvars
b00001111 !
$end
#25
b10100101 !
";
    let db = WaveDb::from_vcd_str(vcd).unwrap();

    let p0 = db.inspect_state("top.bus", 0, 8);
    assert_evidence_packet_bounds(&p0, "inspect_state", None, 1800, Some(false));
    let EvidencePayload::InspectState(s0) = &p0.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(s0.signals[0].hex.as_deref(), Some("0f"));
    assert_eq!(s0.signals[0].sample_time, 0);

    let p_max = db.inspect_state("top.bus", u64::MAX, 8);
    assert_evidence_packet_bounds(&p_max, "inspect_state", None, 1800, Some(false));
    let EvidencePayload::InspectState(s_max) = &p_max.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(s_max.signals[0].hex.as_deref(), Some("a5"));
    assert_eq!(s_max.signals[0].sample_time, 25);
}

#[test]
fn t2_f05_03_inspect_state_max_signals_zero_and_one() {
    let mut db = WaveDb::new();
    for i in 0..50 {
        let id = db
            .add_signal(WaveSignalSpec::new(format!("top.s_{i:02}"), 8))
            .unwrap();
        db.record_sample(id, 10, 0, WaveValue::from_u64(8, false, i))
            .unwrap();
    }

    let p0 = db.inspect_state("top.*", 10, 0);
    assert_evidence_packet_bounds(&p0, "inspect_state", None, 1800, Some(true));
    let EvidencePayload::InspectState(s0) = &p0.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(s0.total_matched, 50);
    assert_eq!(s0.returned, 0);
    assert_eq!(s0.signals, []);

    let p1 = db.inspect_state("top.*", 10, 1);
    assert_evidence_packet_bounds(&p1, "inspect_state", None, 1800, Some(true));
    let EvidencePayload::InspectState(s1) = &p1.payload else {
        panic!("expected InspectState");
    };
    assert_eq!(s1.total_matched, 50);
    assert_eq!(s1.returned, 1);
    assert_eq!(s1.signals.len(), 1);
}

#[test]
fn t2_f05_04_inspect_state_tight_token_budget_500() {
    let mut db = WaveDb::new();
    for i in 0..200 {
        let id = db
            .add_signal(WaveSignalSpec::new(format!("top.bank.sig_{i:03}"), 16))
            .unwrap();
        let val = if i == 42 {
            WaveValue::all_x(16, false)
        } else {
            WaveValue::from_u64(16, false, i)
        };
        db.record_sample(id, 10, 0, val).unwrap();
    }

    let p1 = db.inspect_state_with_budget("top.*", 10, 200, 500);
    let p2 = db.inspect_state_with_budget("top.*", 10, 200, 500);
    assert_evidence_packet_bounds(&p1, "inspect_state", None, 500, Some(true));
    assert_eq!(p1.to_json(), p2.to_json());
    let EvidencePayload::InspectState(s) = &p1.payload else {
        panic!("expected InspectState");
    };
    assert!(s
        .signals
        .iter()
        .any(|entry| entry.path == "top.bank.sig_042"));
}

#[test]
fn t2_f05_05_inspect_state_escaped_sv_identifiers_json_escaping() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$var wire 8 ! \bus[0] $end
$upscope $end
$enddefinitions $end
$dumpvars
b10100101 !
$end
";
    let mut db = WaveDb::from_vcd_str(vcd).unwrap();
    let weird = db
        .add_signal(
            WaveSignalSpec::new("top.\\esc\"quote\\tab\t", 4)
                .with_init(WaveValue::from_u64(4, false, 7)),
        )
        .unwrap();
    db.record_sample(weird, 5, 0, WaveValue::from_u64(4, false, 0x9))
        .unwrap();

    let pkt = db.inspect_state("top.*", 5, 16);
    let json = assert_evidence_packet_bounds(&pkt, "inspect_state", None, 1800, Some(false));
    let sigs = json
        .get("payload")
        .and_then(|p| p.get("signals"))
        .and_then(JsonVal::as_arr)
        .unwrap();
    assert!(sigs
        .iter()
        .any(|s| s.get("path").and_then(JsonVal::as_str) == Some("top.\\bus[0]")));
    assert!(sigs
        .iter()
        .any(|s| s.get("path").and_then(JsonVal::as_str) == Some("top.\\esc\"quote\\tab\t")));
}

#[test]
fn t2_f06_01_active_driver_cone_max_depth_zero() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/depth.sv");
    let a = db
        .add_signal(WaveSignalSpec::new("top.a", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    let y = db.add_signal(WaveSignalSpec::new("top.y", 8)).unwrap();
    db.record_sample(y, 10, 0, WaveValue::from_u64(8, false, 1))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 0,
        signal: y,
        process: "p_y".to_string(),
        stmt_id: Some(1),
        loc: Some(SourceLoc {
            file: f,
            line: 7,
            column: 3,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![a],
        x_injection: None,
    })
    .unwrap();

    let pkt = db.active_driver_cone("top.y", 10, 0, None);
    assert_evidence_packet_bounds(&pkt, "active_driver_cone", None, 1800, Some(false));
    let EvidencePayload::ActiveDriverCone(cone) = &pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert_eq!(cone.chain.len(), 1);
    assert_eq!(cone.chain[0].depth, 0);
    assert_eq!(cone.chain[0].path, "top.y");
    assert_eq!(cone.root_causes, vec!["top.y".to_string()]);
}

#[test]
fn t2_f06_04_active_driver_cone_depth_30_compacted_to_1800() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/deep_comb_pipeline_stage_module_path.sv");

    let mut prev = db
        .add_signal(
            WaveSignalSpec::new("top.stage_00_input_seed", 32)
                .with_init(WaveValue::from_u64(32, false, 1)),
        )
        .unwrap();
    for i in 1..=30u32 {
        let cur = db
            .add_signal(WaveSignalSpec::new(
                format!("top.deep_combinational_stage_node_{i:02}_wire"),
                32,
            ))
            .unwrap();
        db.record_sample(cur, 10, i, WaveValue::from_u64(32, false, u64::from(i)))
            .unwrap();
        db.record_attribution(DriverAttribution {
            time: 10,
            delta: i,
            signal: cur,
            process: format!("always_comb_deep_stage_handler_{i:02}"),
            stmt_id: Some(i),
            loc: Some(SourceLoc {
                file: f,
                line: 10 + i,
                column: 4,
                expansion: None,
            }),
            branches: vec![BranchOutcome {
                loc: SourceLoc {
                    file: f,
                    line: 9 + i,
                    column: 4,
                    expansion: None,
                },
                kind: BranchKind::If,
                condition: format!("enable_stage_{i:02} && valid_stage_{i:02}"),
                evaluated: "1'b1".to_string(),
                taken: true,
            }],
            reads: vec![prev],
            x_injection: None,
        })
        .unwrap();
        prev = cur;
    }

    let pkt = db.active_driver_cone("top.deep_combinational_stage_node_30_wire", 10, 30, None);
    assert_evidence_packet_bounds(&pkt, "active_driver_cone", None, 1800, Some(true));
    let EvidencePayload::ActiveDriverCone(cone) = &pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert!(
        !cone.chain.is_empty() && cone.chain.len() < 31,
        "expected compacted chain length in 1..31, got {}",
        cone.chain.len()
    );
}

#[test]
fn t2_f06_05_active_driver_cone_constant_primary_input() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/top.sv");
    let pin = db
        .add_signal(
            WaveSignalSpec::new("top.mode_pin", 4)
                .with_decl_loc(Some(SourceLoc {
                    file: f,
                    line: 2,
                    column: 10,
                    expansion: None,
                }))
                .with_init(WaveValue::from_u64(4, false, 0b0101)),
        )
        .unwrap();
    let _ = pin;

    let pkt = db.active_driver_cone("top.mode_pin", 100, 4, None);
    assert_evidence_packet_bounds(&pkt, "active_driver_cone", None, 1800, Some(false));
    assert_eq!(pkt.status, "ok");
    let EvidencePayload::ActiveDriverCone(cone) = &pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert_eq!(cone.chain.len(), 1);
    assert_eq!(cone.chain[0].source, "primary_or_unattributed");
    assert_eq!(cone.chain[0].value, "4'b0101");
    assert_eq!(cone.chain[0].loc.as_deref(), Some("rtl/top.sv:2"));
    assert_eq!(cone.root_causes, vec!["top.mode_pin".to_string()]);
}

#[test]
fn t2_f07_01_find_x_origin_strictly_known_signal() {
    let mut db = WaveDb::new();
    let clean = db
        .add_signal(WaveSignalSpec::new("top.clean", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    db.record_sample(clean, 10, 0, WaveValue::from_u64(8, false, 0x5a))
        .unwrap();

    let pkt = db.find_x_origin("top.clean", 20);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    assert_eq!(pkt.status, "known_at_time");
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(!xp.found);
    assert_eq!(xp.chain, []);
    assert_eq!(xp.target_value, "8'h5a");
}

#[test]
fn t2_f07_02_find_x_origin_floating_z_net() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/float.sv");
    let _net = db
        .add_signal(
            WaveSignalSpec::new("top.float_bus", 1)
                .with_is_net(true)
                .with_decl_loc(Some(SourceLoc {
                    file: f,
                    line: 9,
                    column: 8,
                    expansion: None,
                }))
                .with_init(WaveValue::all_z(1, false)),
        )
        .unwrap();

    let pkt = db.find_x_origin("top.float_bus", 25);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    assert_eq!(pkt.status, "ok");
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.injection_kind.as_deref(), Some("undriven_z"));
    assert_eq!(xp.origin_loc.as_deref(), Some("rtl/float.sv:9"));
    assert_eq!(xp.chain.len(), 1);
    assert!(xp.chain[0].has_z);
    assert!(!xp.chain[0].has_x);
}

#[test]
fn t2_f07_03_find_x_origin_multiple_x_episodes_picks_latest() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/episodes.sv");
    let sig = db
        .add_signal(WaveSignalSpec::new("top.sig", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();

    // Episode 1: turns X at t=10
    db.record_sample(sig, 10, 0, WaveValue::all_x(8, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 0,
        signal: sig,
        process: "stale_writer".to_string(),
        stmt_id: Some(1),
        loc: Some(SourceLoc {
            file: f,
            line: 10,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: Vec::new(),
        x_injection: Some(XInjectionKind::ExplicitXLiteral),
    })
    .unwrap();

    // Clears to 0 at t=20
    db.record_sample(sig, 20, 0, WaveValue::zero(8, false))
        .unwrap();

    // Episode 2: turns X again at t=40
    db.record_sample(sig, 40, 0, WaveValue::all_x(8, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 40,
        delta: 0,
        signal: sig,
        process: "active_writer".to_string(),
        stmt_id: Some(2),
        loc: Some(SourceLoc {
            file: f,
            line: 40,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: Vec::new(),
        x_injection: Some(XInjectionKind::ForceX),
    })
    .unwrap();

    let pkt = db.find_x_origin("top.sig", 50);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.origin_time, Some(40));
    assert_eq!(xp.origin_process.as_deref(), Some("active_writer"));
    assert_eq!(xp.origin_loc.as_deref(), Some("rtl/episodes.sv:40"));
}

#[test]
fn t2_f07_04_find_x_origin_unknown_signal_did_you_mean() {
    let mut db = WaveDb::new();
    db.add_signal(WaveSignalSpec::new("top.out_bus", 8))
        .unwrap();

    let pkt = db.find_x_origin("top.out_bs", 20);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    assert_eq!(pkt.status, "not_found");
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(!xp.found);
    assert!(
        pkt.warnings.iter().any(|w| w.contains("top.out_bus")),
        "expected did_you_mean for top.out_bus in {:?}",
        pkt.warnings
    );
}

#[test]
fn t2_f07_05_find_x_origin_64bit_upper_word_bit63_x() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/wide64.sv");
    let src = db
        .add_signal(WaveSignalSpec::new("top.src64", 64).with_init(WaveValue::zero(64, false)))
        .unwrap();
    let dst = db
        .add_signal(WaveSignalSpec::new("top.dst64", 64).with_init(WaveValue::zero(64, false)))
        .unwrap();

    // Only bit [63] (upper word bit 31) is X with val_words == [0, 0], xz_words[0] == 0
    let bit63_x = WaveValue::from_planes(64, false, vec![0, 0], vec![0, 1u32 << 31], false);
    assert_eq!(bit63_x.val_words(), &[0, 0]);
    assert_eq!(bit63_x.xz_words(), &[0, 1u32 << 31]);
    assert!(bit63_x.has_x());

    db.record_sample(src, 15, 0, bit63_x.clone()).unwrap();
    db.record_attribution(DriverAttribution {
        time: 15,
        delta: 0,
        signal: src,
        process: "msb_x_src".to_string(),
        stmt_id: Some(7),
        loc: Some(SourceLoc {
            file: f,
            line: 21,
            column: 3,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: Vec::new(),
        x_injection: Some(XInjectionKind::ExplicitXLiteral),
    })
    .unwrap();

    db.record_sample(dst, 25, 0, bit63_x).unwrap();
    db.record_attribution(DriverAttribution {
        time: 25,
        delta: 0,
        signal: dst,
        process: "msb_x_dst".to_string(),
        stmt_id: Some(8),
        loc: Some(SourceLoc {
            file: f,
            line: 25,
            column: 3,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![src],
        x_injection: Some(XInjectionKind::UpstreamX),
    })
    .unwrap();

    let pkt = db.find_x_origin("top.dst64", 30);
    assert_evidence_packet_bounds(&pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xp) = &pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.origin_signal.as_deref(), Some("top.src64"));
    assert_eq!(xp.origin_time, Some(15));
    assert_eq!(xp.origin_loc.as_deref(), Some("rtl/wide64.sv:21"));
}

#[test]
fn t2_f08_01_query_wave_window_inverted_range() {
    let db = WaveDb::new();
    let pkt = db.query_wave_window(&[], 50, 10, &WindowQueryOptions::default());
    assert_evidence_packet_bounds(&pkt, "query_wave_window", None, 1800, Some(false));
    assert_eq!(pkt.status, "invalid_query");
    assert!(pkt.warnings.iter().any(|w| w.contains("t_end < t_start")));
}

#[test]
fn t2_f08_02_query_wave_window_empty_signals_and_past_end_time() {
    let empty_db = WaveDb::new();
    let empty_pkt = empty_db.query_wave_window(&[], 0, 100, &WindowQueryOptions::default());
    assert_evidence_packet_bounds(&empty_pkt, "query_wave_window", None, 1800, Some(false));
    assert_eq!(empty_pkt.status, "empty");

    let mut db = WaveDb::new();
    let s = db
        .add_signal(WaveSignalSpec::new("top.sig", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();
    db.record_sample(s, 100, 0, WaveValue::from_u64(8, false, 0x77))
        .unwrap();

    let opts = WindowQueryOptions {
        stall_min_cycles: 0,
        ..WindowQueryOptions::default()
    };
    let pkt = db.query_wave_window(&[], 500, 1000, &opts);
    assert_evidence_packet_bounds(&pkt, "query_wave_window", None, 1800, Some(false));
    assert_eq!(pkt.status, "ok");
    let EvidencePayload::QueryWaveWindow(w) = &pkt.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert_eq!(w.signals.len(), 1);
    assert_eq!(w.signals[0].transitions, 0);
    assert_eq!(w.signals[0].first_value, "8'h77");
    assert_eq!(w.signals[0].last_value, "8'h77");
}

#[test]
fn t2_f08_03_query_wave_window_flat_signal_stuck_at_full_window() {
    let mut db = WaveDb::new();
    db.add_signal(WaveSignalSpec::new("top.flat", 4).with_init(WaveValue::from_u64(4, false, 0xa)))
        .unwrap();
    db.set_end_time(1000);

    let opts = WindowQueryOptions {
        cycle_period: Some(10),
        stall_min_cycles: 4,
        ..WindowQueryOptions::default()
    };
    let pkt = db.query_wave_window(&["top.flat".to_string()], 0, 1000, &opts);
    assert_evidence_packet_bounds(&pkt, "query_wave_window", None, 1800, Some(false));
    let EvidencePayload::QueryWaveWindow(w) = &pkt.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert_eq!(w.signals[0].transitions, 0);
    assert_eq!(w.signals[0].distinct_values, 1);
    assert_eq!(w.stall_intervals.len(), 1);
    assert_eq!(w.stall_intervals[0].kind, "stuck_at");
    assert_eq!(w.stall_intervals[0].t_start, 0);
    assert_eq!(w.stall_intervals[0].t_end, 1000);
    assert_eq!(w.stall_intervals[0].cycles, 100);
}

#[test]
fn t2_f08_04_query_wave_window_stall_threshold_boundary() {
    let mut db = WaveDb::new();
    let s = db
        .add_signal(WaveSignalSpec::new("top.sig", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    // Stalls at 1 from t=10 to t=60 (50 ticks = 5 cycles @ period 10)
    db.record_sample(s, 10, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    db.record_sample(s, 60, 0, WaveValue::zero(1, false))
        .unwrap();

    let opts_5 = WindowQueryOptions {
        cycle_period: Some(10),
        stall_min_cycles: 5,
        ..WindowQueryOptions::default()
    };
    let p5 = db.query_wave_window(&["top.sig".to_string()], 0, 70, &opts_5);
    let EvidencePayload::QueryWaveWindow(w5) = &p5.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert_eq!(w5.stall_intervals.len(), 1);
    assert_eq!(w5.stall_intervals[0].cycles, 5);

    for threshold in [6, 100] {
        let opts_hi = WindowQueryOptions {
            cycle_period: Some(10),
            stall_min_cycles: threshold,
            ..WindowQueryOptions::default()
        };
        let p_hi = db.query_wave_window(&["top.sig".to_string()], 0, 70, &opts_hi);
        let EvidencePayload::QueryWaveWindow(w_hi) = &p_hi.payload else {
            panic!("expected QueryWaveWindow");
        };
        assert!(
            w_hi.stall_intervals.is_empty(),
            "expected no stalls for min_cycles={threshold}, got {:?}",
            w_hi.stall_intervals
        );
    }
}

#[test]
fn t2_f08_05_query_wave_window_10000_cycles_bounded() {
    let mut db = WaveDb::new();
    let fsm = db
        .add_signal(WaveSignalSpec::new("top.fsm_state", 4).with_init(WaveValue::zero(4, false)))
        .unwrap();
    let cnt = db
        .add_signal(WaveSignalSpec::new("top.cnt", 16).with_init(WaveValue::zero(16, false)))
        .unwrap();

    for cyc in 1..=10_000u64 {
        db.record_sample(fsm, cyc, 0, WaveValue::from_u64(4, false, cyc % 8))
            .unwrap();
        db.record_sample(cnt, cyc, 0, WaveValue::from_u64(16, false, cyc))
            .unwrap();
    }

    let opts = WindowQueryOptions {
        max_tokens: 1800,
        stall_min_cycles: 0,
        auto_detect_fsm: true,
        ..WindowQueryOptions::default()
    };
    let pkt = db.query_wave_window(&[], 0, 10_000, &opts);
    assert_evidence_packet_bounds(&pkt, "query_wave_window", None, 1800, Some(true));
    let EvidencePayload::QueryWaveWindow(win) = &pkt.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert!(
        !win.fsm_timelines.is_empty(),
        "expected compacted FSM timeline to remain present"
    );
    assert!(
        win.fsm_timelines[0].transitions.len() < 10_000,
        "expected FSM transitions compacted below 10,000, got {}",
        win.fsm_timelines[0].transitions.len()
    );
}

#[test]
fn t2_f09_01_diff_traces_identical_traces_equivalent() {
    let vcd = r"
$timescale 1ns $end
$scope module top $end
$var wire 1 ! clk $end
$var logic 8 # data $end
$upscope $end
$enddefinitions $end
$dumpvars
0!
b00000000 #
$end
#10
1!
b10100101 #
#20
0!
b01011010 #
";
    let db1 = WaveDb::from_vcd_str(vcd).unwrap();
    let db2 = WaveDb::from_vcd_str(vcd).unwrap();

    let pkt = diff_traces(&db1, &db2, &TraceMapping::default());
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(d) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert!(d.equivalent);
    assert_eq!(d.t_div, None);
    assert_eq!(d.compared_ports, 2);
    assert_eq!(d.divergences, []);
    assert_eq!(d.x_guard_violations, []);
}

#[test]
fn t2_f09_02_diff_traces_sv_x_coerced_to_zero_x_guard() {
    let mut ref_db = WaveDb::new();
    let r = ref_db
        .add_signal(
            WaveSignalSpec::new("sc.port", 1)
                .with_four_state(false)
                .with_init(WaveValue::zero(1, false)),
        )
        .unwrap();
    // 2-state SC value is 0 (val_words=[0], xz_words=[0])
    ref_db
        .record_sample(r, 25, 0, WaveValue::zero(1, false))
        .unwrap();

    let mut dut_db = WaveDb::new();
    let d_sig = dut_db
        .add_signal(WaveSignalSpec::new("sv.port", 1).with_init(WaveValue::zero(1, false)))
        .unwrap();
    // 4-state SV 1'bx also has val_words=[0] when coerced to 2-state, but xz_words=[1]!
    let sv_x = WaveValue::all_x(1, false);
    assert_eq!(sv_x.val_words(), &[0]);
    assert_eq!(sv_x.xz_words(), &[1]);
    dut_db.record_sample(d_sig, 25, 0, sv_x).unwrap();

    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc.port".to_string(),
            dut_signal: "sv.port".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        ..TraceMapping::default()
    };

    let pkt = diff_traces(&ref_db, &dut_db, &mapping);
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(d) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert!(!d.equivalent);
    assert_eq!(d.t_div, Some(25));
    assert!(d.divergences[0].x_guard_violated);
    assert_eq!(d.x_guard_violations.len(), 1);
    assert_eq!(d.x_guard_violations[0].time, 25);
    assert!(d.x_guard_violations[0].has_x);
}

#[test]
fn t2_f09_03_diff_traces_divergence_at_time_zero() {
    let mut ref_db = WaveDb::new();
    ref_db
        .add_signal(
            WaveSignalSpec::new("top.rst_n", 1)
                .with_four_state(false)
                .with_init(WaveValue::zero(1, false)),
        )
        .unwrap();

    let mut dut_db = WaveDb::new();
    dut_db
        .add_signal(WaveSignalSpec::new("top.rst_n", 1).with_init(WaveValue::from_u64(1, false, 1)))
        .unwrap();

    let pkt = diff_traces(&ref_db, &dut_db, &TraceMapping::default());
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(d) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert!(!d.equivalent);
    assert_eq!(d.t_div, Some(0));
    assert_eq!(d.divergences[0].time, 0);
}

#[test]
fn t2_f09_04_diff_traces_missing_dut_signal_warning() {
    let mut ref_db = WaveDb::new();
    ref_db
        .add_signal(WaveSignalSpec::new("sc.missing_port", 8).with_four_state(false))
        .unwrap();

    let dut_db = WaveDb::new();
    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc.missing_port".to_string(),
            dut_signal: "rtl.missing_port".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        auto_match_by_name: false,
        ..TraceMapping::default()
    };

    let pkt = diff_traces(&ref_db, &dut_db, &mapping);
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    assert_eq!(pkt.status, "empty");
    assert!(
        pkt.warnings.iter().any(|w| w.contains("rtl.missing_port")),
        "expected missing dut signal warning in {:?}",
        pkt.warnings
    );
}

#[test]
fn t2_f09_05_diff_traces_100_diverging_signals_token_budget() {
    let mut ref_db = WaveDb::new();
    let mut dut_db = WaveDb::new();

    for i in 0..100 {
        let name = format!("top.bus_{i:03}");
        let r = ref_db
            .add_signal(
                WaveSignalSpec::new(&name, 8)
                    .with_four_state(false)
                    .with_init(WaveValue::zero(8, false)),
            )
            .unwrap();
        let d = dut_db
            .add_signal(WaveSignalSpec::new(&name, 8).with_init(WaveValue::zero(8, false)))
            .unwrap();
        ref_db
            .record_sample(r, 10, 0, WaveValue::from_u64(8, false, i))
            .unwrap();
        dut_db
            .record_sample(d, 10, 0, WaveValue::from_u64(8, false, i ^ 0xff))
            .unwrap();
    }

    let pkt1 = diff_traces(&ref_db, &dut_db, &TraceMapping::default());
    let pkt2 = diff_traces(&ref_db, &dut_db, &TraceMapping::default());
    assert_evidence_packet_bounds(&pkt1, "diff_traces", None, 1800, Some(true));
    assert_eq!(pkt1.to_json(), pkt2.to_json());
    let EvidencePayload::DiffTraces(diff) = &pkt1.payload else {
        panic!("expected DiffTraces");
    };
    assert_eq!(diff.compared_ports, 100);
    assert!(
        !diff.divergences.is_empty() && diff.divergences.len() < 100,
        "expected divergences compacted below 100, got {}",
        diff.divergences.len()
    );
}

// ============================================================================
// Tier 3 — Cross-Feature Pairwise Combination (T3-PW-07: F7 + F9)
// ============================================================================

#[test]
fn t3_pw_07_diff_traces_x_guard_paired_with_find_x_origin() {
    // Reference trace: 2-state SystemC model where out_port stays 8'h00 at t=30.
    let mut ref_db = WaveDb::new();
    let sc_port = ref_db
        .add_signal(
            WaveSignalSpec::new("sc_top.out_port", 8)
                .with_four_state(false)
                .with_init(WaveValue::zero(8, false)),
        )
        .unwrap();
    ref_db
        .record_sample(sc_port, 10, 0, WaveValue::from_u64(8, false, 0x10))
        .unwrap();
    ref_db
        .record_sample(sc_port, 20, 0, WaveValue::from_u64(8, false, 0x10))
        .unwrap();
    ref_db
        .record_sample(sc_port, 30, 0, WaveValue::zero(8, false))
        .unwrap();

    // DUT trace: 4-state SV RTL where OOB read injects X at t=20 into top.src_x,
    // propagates through top.pipe_q at t=25, and reaches top.out_port at t=30 (with bit val=0, xz!=0).
    let mut dut_db = WaveDb::new();
    let f = dut_db.add_file("rtl/dut_bridge.sv");
    let idx = dut_db
        .add_signal(WaveSignalSpec::new("top.idx", 4).with_init(WaveValue::from_u64(4, false, 12)))
        .unwrap();
    let src_x = dut_db
        .add_signal(
            WaveSignalSpec::new("top.src_x", 8).with_init(WaveValue::from_u64(8, false, 0x10)),
        )
        .unwrap();
    let pipe_q = dut_db
        .add_signal(
            WaveSignalSpec::new("top.pipe_q", 8).with_init(WaveValue::from_u64(8, false, 0x10)),
        )
        .unwrap();
    let out_port = dut_db
        .add_signal(WaveSignalSpec::new("top.out_port", 8).with_init(WaveValue::zero(8, false)))
        .unwrap();

    dut_db
        .record_sample(out_port, 10, 0, WaveValue::from_u64(8, false, 0x10))
        .unwrap();
    dut_db
        .record_sample(out_port, 20, 0, WaveValue::from_u64(8, false, 0x10))
        .unwrap();

    dut_db
        .record_sample(src_x, 20, 0, WaveValue::all_x(8, false))
        .unwrap();
    dut_db
        .record_attribution(DriverAttribution {
            time: 20,
            delta: 0,
            signal: src_x,
            process: "lut_read".to_string(),
            stmt_id: Some(101),
            loc: Some(SourceLoc {
                file: f,
                line: 34,
                column: 7,
                expansion: None,
            }),
            branches: Vec::new(),
            reads: vec![idx],
            x_injection: Some(XInjectionKind::XIndex),
        })
        .unwrap();

    dut_db
        .record_sample(pipe_q, 25, 0, WaveValue::all_x(8, false))
        .unwrap();
    dut_db
        .record_attribution(DriverAttribution {
            time: 25,
            delta: 0,
            signal: pipe_q,
            process: "pipe_ff".to_string(),
            stmt_id: Some(102),
            loc: Some(SourceLoc {
                file: f,
                line: 42,
                column: 7,
                expansion: None,
            }),
            branches: Vec::new(),
            reads: vec![src_x],
            x_injection: Some(XInjectionKind::UpstreamX),
        })
        .unwrap();

    // Even when val_words == 0 (like 2-state SC 8'h00), xz_words == 0xff triggers X-guard
    dut_db
        .record_sample(out_port, 30, 0, WaveValue::all_x(8, false))
        .unwrap();
    dut_db
        .record_attribution(DriverAttribution {
            time: 30,
            delta: 0,
            signal: out_port,
            process: "out_ff".to_string(),
            stmt_id: Some(103),
            loc: Some(SourceLoc {
                file: f,
                line: 51,
                column: 7,
                expansion: None,
            }),
            branches: Vec::new(),
            reads: vec![pipe_q],
            x_injection: Some(XInjectionKind::UpstreamX),
        })
        .unwrap();

    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc_top.out_port".to_string(),
            dut_signal: "top.out_port".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        auto_match_by_name: false,
        cone_depth: 4,
        ..TraceMapping::default()
    };

    let diff_pkt = diff_traces(&ref_db, &dut_db, &mapping);
    assert_evidence_packet_bounds(&diff_pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(dp) = &diff_pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert_eq!(dp.t_div, Some(30));
    assert_eq!(dp.x_guard_violations.len(), 1);
    assert!(dp.divergences[0].x_guard_violated);
    assert_ne!(dp.local_causal_cone, []);

    let xo_sum = dp
        .x_origin_summary
        .as_ref()
        .expect("diff_traces should embed x_origin_summary on X-guard divergence");
    assert_eq!(xo_sum.origin_signal.as_deref(), Some("top.src_x"));
    assert_eq!(xo_sum.origin_time, Some(20));
    assert_eq!(xo_sum.injection_kind.as_deref(), Some("x_index"));
    assert_eq!(xo_sum.origin_loc.as_deref(), Some("rtl/dut_bridge.sv:34"));

    // Pair directly with standalone find_x_origin(dut_signal, T_div) and verify exact agreement
    let x_pkt = dut_db.find_x_origin("top.out_port", 30);
    assert_evidence_packet_bounds(&x_pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xp) = &x_pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert_eq!(xp.origin_signal, xo_sum.origin_signal);
    assert_eq!(xp.origin_time, xo_sum.origin_time);
    assert_eq!(xp.origin_loc, xo_sum.origin_loc);
    assert_eq!(xp.injection_kind, xo_sum.injection_kind);
    assert_eq!(xp.chain.len(), 3);
}

// ============================================================================
// Tier 5 — Adversarial Corner-Case Regression Tests (Bugs 2, 3, 4)
// ============================================================================

#[test]
fn t5_bug2_multi_delta_attribution_mismatch_not_blamed() {
    let mut db = WaveDb::new();
    let f = db.add_file("rtl/test.sv");
    let rst = db.add_signal(WaveSignalSpec::new("top.rst", 1)).unwrap();
    let q = db.add_signal(WaveSignalSpec::new("top.q", 8)).unwrap();

    db.record_sample(rst, 10, 0, WaveValue::zero(1, false))
        .unwrap();
    // Delta 0 writes known 8'h00 with attribution to good_reset_proc at line 10.
    db.record_sample(q, 10, 0, WaveValue::zero(8, false))
        .unwrap();
    db.record_attribution(DriverAttribution {
        time: 10,
        delta: 0,
        signal: q,
        process: "good_reset_proc".to_string(),
        stmt_id: Some(1),
        loc: Some(SourceLoc {
            file: f,
            line: 10,
            column: 5,
            expansion: None,
        }),
        branches: Vec::new(),
        reads: vec![rst],
        x_injection: None,
    })
    .unwrap();
    // Delta 1 at the same timestamp injects X WITHOUT dynamic attribution.
    db.record_sample(q, 10, 1, WaveValue::all_x(8, false))
        .unwrap();

    let xo_pkt = db.find_x_origin("top.q", 10);
    assert_evidence_packet_bounds(&xo_pkt, "find_x_origin", None, 1800, Some(false));
    let EvidencePayload::FindXOrigin(xo) = &xo_pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xo.found);
    assert_eq!(xo.origin_time, Some(10));
    assert_eq!(xo.origin_delta, Some(1));
    assert_eq!(xo.origin_process, None);
    assert_eq!(xo.origin_stmt_id, None);
    assert_eq!(xo.origin_loc, None);

    let cone_pkt = db.active_driver_cone("top.q", 10, 2, None);
    assert_evidence_packet_bounds(&cone_pkt, "active_driver_cone", None, 1800, Some(false));
    let EvidencePayload::ActiveDriverCone(cone) = &cone_pkt.payload else {
        panic!("expected ActiveDriverCone");
    };
    assert_eq!(cone.chain.len(), 1);
    assert_eq!(cone.chain[0].delta, 1);
    assert_eq!(cone.chain[0].source, "primary_or_unattributed");
    assert_eq!(cone.chain[0].process, None);
    assert_eq!(cone.chain[0].loc, None);
}

#[test]
fn t5_bug3_vcd_byte_signed_and_diff_traces_int_equiv() {
    let ref_vcd = "\
$timescale 1ns $end
$scope module sc $end
$var byte 8 ! val $end
$upscope $end
$enddefinitions $end
#0
b11111111 !
#10
b11111110 !
";
    let dut_vcd = "\
$timescale 1ns $end
$scope module dut $end
$var int 32 @ val $end
$upscope $end
$enddefinitions $end
#0
b11111111111111111111111111111111 @
#10
b11111111111111111111111111111111 @
";
    let ref_db = WaveDb::from_vcd_str(ref_vcd).expect("parse byte VCD");
    let dut_db = WaveDb::from_vcd_str(dut_vcd).expect("parse int VCD");

    let byte_meta = ref_db
        .signal_meta(ref_db.signal_id("sc.val").unwrap())
        .unwrap();
    assert!(byte_meta.signed, "IEEE 1800 byte must be signed");
    assert!(!byte_meta.four_state, "IEEE 1800 byte must be 2-state");

    let int_meta = dut_db
        .signal_meta(dut_db.signal_id("dut.val").unwrap())
        .unwrap();
    assert!(int_meta.signed);
    assert!(!int_meta.four_state);

    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc.val".to_string(),
            dut_signal: "dut.val".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        auto_match_by_name: false,
        t_start: 0,
        t_end: Some(10),
        ..TraceMapping::default()
    };
    let pkt = diff_traces(&ref_db, &dut_db, &mapping);
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(dp) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    // At t=0 both are -1 (8'shff == 32'shffffffff); divergence occurs at t=10 (-2 != -1).
    assert!(!dp.equivalent);
    assert_eq!(dp.t_div, Some(10));
    assert_eq!(dp.divergences.len(), 1);
    assert_eq!(dp.divergences[0].time, 10);
}

#[test]
fn t5_bug4_diff_traces_timescale_mismatch_and_zero_posedge_warnings() {
    let ref_vcd = "\
$timescale 1ns $end
$scope module top $end
$var wire 1 ! clk $end
$var logic 8 # a $end
$upscope $end
$enddefinitions $end
#0
0!
b00000001 #
#10
b00000010 #
";
    let dut_vcd = "\
$timescale 1ps $end
$scope module top $end
$var wire 1 ! clk $end
$var logic 8 # a $end
$upscope $end
$enddefinitions $end
#0
0!
b00000001 #
#10
b00000011 #
";
    let ref_db = WaveDb::from_vcd_str(ref_vcd).expect("parse 1ns VCD");
    let dut_db = WaveDb::from_vcd_str(dut_vcd).expect("parse 1ps VCD");

    // 1. Timescale mismatch warning (-9 vs -12) when comparing raw ticks.
    let ts_pkt = diff_traces(&ref_db, &dut_db, &TraceMapping::default());
    assert_evidence_packet_bounds(&ts_pkt, "diff_traces", None, 1800, Some(false));
    assert!(
        ts_pkt
            .warnings
            .iter()
            .any(|w| w.contains("timescale mismatch") && w.contains("-9") && w.contains("-12")),
        "expected timescale mismatch warning in {:?}",
        ts_pkt.warnings
    );

    // 2. Clock signal resolving with 0 posedges emits an explicit warning (never silent).
    let clk_mapping = TraceMapping {
        clock_signal: Some("top.clk".to_string()),
        ..TraceMapping::default()
    };
    let clk_pkt = diff_traces(&ref_db, &dut_db, &clk_mapping);
    assert_evidence_packet_bounds(&clk_pkt, "diff_traces", None, 1800, Some(false));
    assert!(
        clk_pkt
            .warnings
            .iter()
            .any(|w| w.contains("top.clk") && w.contains("0 posedges")),
        "expected 0-posedge clock warning in {:?}",
        clk_pkt.warnings
    );
}

#[test]
fn t5_g3_diff_traces_ignores_zero_delay_clock_glitch() {
    let mut ref_db = WaveDb::new();
    let ref_y = ref_db
        .add_signal(WaveSignalSpec::new("sc_ref.y", 32).with_four_state(false))
        .unwrap();
    ref_db
        .record_sample(ref_y, 0, 0, WaveValue::from_u64(32, false, 5))
        .unwrap();
    ref_db.set_end_time(30);

    let mut dut_db = WaveDb::new();
    let dut_clk = dut_db
        .add_signal(WaveSignalSpec::new("top.clk", 1).with_four_state(false))
        .unwrap();
    let dut_y = dut_db
        .add_signal(WaveSignalSpec::new("top.y", 32).with_four_state(false))
        .unwrap();

    // t=0 settled clk=0, y=5
    dut_db
        .record_sample(dut_clk, 0, 0, WaveValue::from_u64(1, false, 0))
        .unwrap();
    dut_db
        .record_sample(dut_y, 0, 0, WaveValue::from_u64(32, false, 5))
        .unwrap();

    // t=15: 0-delay clock glitch (0 -> 1 -> 0) while y=999; settled Postponed clk == 0.
    dut_db
        .record_sample(dut_clk, 15, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    dut_db
        .record_sample(dut_clk, 15, 1, WaveValue::from_u64(1, false, 0))
        .unwrap();
    dut_db
        .record_sample(dut_y, 15, 0, WaveValue::from_u64(32, false, 999))
        .unwrap();

    // t=25: real posedge (0 -> 1) and y=5 matching sc_ref.y.
    dut_db
        .record_sample(dut_clk, 25, 0, WaveValue::from_u64(1, false, 1))
        .unwrap();
    dut_db
        .record_sample(dut_y, 25, 0, WaveValue::from_u64(32, false, 5))
        .unwrap();
    dut_db.set_end_time(30);

    let pkt = diff_traces(
        &ref_db,
        &dut_db,
        &TraceMapping {
            ports: vec![PortMapping {
                ref_signal: "sc_ref.y".to_string(),
                dut_signal: "top.y".to_string(),
                is_two_state_ref: true,
                ignore_x_on_ref: false,
            }],
            auto_match_by_name: false,
            t_start: 0,
            t_end: Some(30),
            clock_signal: Some("top.clk".to_string()),
            cone_depth: 4,
            max_tokens: 1800,
        },
    );
    assert_evidence_packet_bounds(&pkt, "diff_traces", None, 1800, Some(false));
    let EvidencePayload::DiffTraces(diff) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert!(
        diff.equivalent,
        "0-delay clock glitch at t=15 must not trigger posedge divergence: {diff:?}"
    );
    assert_eq!(diff.t_div, None);
    assert_eq!(diff.divergences, [] as [svrun_wavedb::DivergenceEntry; 0]);

    // Also verify query_wave_window counts only 1 real posedge cycle (t=25) in [0, 30].
    let win = dut_db.query_wave_window(
        &["top.clk".to_string()],
        0,
        30,
        &WindowQueryOptions {
            clock_signal: Some("top.clk".to_string()),
            stall_min_cycles: 2,
            ..WindowQueryOptions::default()
        },
    );
    let EvidencePayload::QueryWaveWindow(w) = &win.payload else {
        panic!("expected QueryWaveWindow");
    };
    assert!(
        w.stall_intervals.is_empty(),
        "only 1 real posedge exists in [0,30], so stall_min_cycles=2 must not fire: {:?}",
        w.stall_intervals
    );
}
