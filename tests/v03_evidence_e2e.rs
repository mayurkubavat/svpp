//! Comprehensive opaque-box E2E tests (`v0.3.0`) for `svrun` core IR/attribution,
//! CLI Evidence subcommands (`inspect`, `cone`, `x-origin`, `wave-window`, `diff-traces`,
//! `diagnose`), `HeadlessUiBridge`, `CpuScalar` vs `CpuParallel` determinism, and
//! real-world RTL verification workloads.

use std::collections::{BTreeMap, BTreeSet};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};

use svrun::backend::{BackendKind, ExecutionConfig};
use svrun::debug::DebugSession;
use svrun::frontend::{compile_to_ir, FrontendInputs};
use svrun::ir::{BranchKind, ProcessId, SimDesign, SourceLoc, Stmt, StmtId};
use svrun::partition::PartitionPlan;
use svrun::scheduler::Kernel;
#[cfg(all(feature = "parallel", feature = "fst"))]
use svrun::scheduler::StopReason;
#[cfg(all(feature = "parallel", feature = "fst"))]
use svrun::svrun_wavedb::diff_traces;
#[cfg(all(feature = "parallel", not(feature = "fst")))]
use svrun::svrun_wavedb::WaveDb;
use svrun::svrun_wavedb::{EvidenceKind, EvidencePacket, EvidencePayload, WindowQueryOptions};
#[cfg(feature = "fst")]
use svrun::svrun_wavedb::{FsmSpec, WaveDb};
#[cfg(feature = "parallel")]
use svrun::svrun_wavedb::{PortMapping, TraceMapping};
use svrun::trace::{
    MemoryTraceSink, NullSink, SharedMemorySink, TraceEvent, TraceSink, WriteAttribution,
};
use svrun::ui::{
    AnnotationSeverity, DecisionOption, DecisionStatus, HeadlessUiBridge, UiBridge, UiCommand,
};
use svrun::value::Logic4;
use svrun::{exit_code, simulate_with, SimError, SimOptions, Simulator};

// ---------------------------------------------------------------------------
// Self-contained TempWorkspace
// ---------------------------------------------------------------------------

struct TempWorkspace {
    dir: PathBuf,
}

impl TempWorkspace {
    fn new(tag: &str) -> Self {
        static SEQ: AtomicUsize = AtomicUsize::new(0);
        let id = SEQ.fetch_add(1, Ordering::Relaxed);
        let dir =
            std::env::temp_dir().join(format!("svrun_v03_e2e_{tag}_{}_{}", std::process::id(), id));
        std::fs::create_dir_all(&dir).expect("create TempWorkspace dir");
        Self { dir }
    }

    fn write(&self, rel: &str, content: &str) -> PathBuf {
        let p = self.dir.join(rel);
        if let Some(parent) = p.parent() {
            std::fs::create_dir_all(parent).expect("create parent dir");
        }
        std::fs::write(&p, content).expect("write temp file");
        p
    }

    fn path(&self, rel: &str) -> PathBuf {
        self.dir.join(rel)
    }
}

impl Drop for TempWorkspace {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}

// ---------------------------------------------------------------------------
// Minimal dependency-free JSON parser for validating CLI stdout payloads
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq)]
enum JsonVal {
    Null,
    Bool(bool),
    Num(f64),
    Str(String),
    Arr(Vec<JsonVal>),
    Obj(BTreeMap<String, JsonVal>),
}

impl JsonVal {
    fn parse(input: &str) -> Result<Self, String> {
        let mut p = JsonParser {
            bytes: input.as_bytes(),
            pos: 0,
        };
        let val = p.parse_value()?;
        p.skip_ws();
        if p.pos != p.bytes.len() {
            return Err(format!("trailing bytes at offset {}", p.pos));
        }
        Ok(val)
    }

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

    fn as_u64(&self) -> Option<u64> {
        match self {
            Self::Num(n) if *n >= 0.0 && n.fract() == 0.0 => Some(*n as u64),
            _ => None,
        }
    }

    fn as_bool(&self) -> Option<bool> {
        match self {
            Self::Bool(b) => Some(*b),
            _ => None,
        }
    }

    fn as_arr(&self) -> Option<&[Self]> {
        match self {
            Self::Arr(a) => Some(a.as_slice()),
            _ => None,
        }
    }
}

struct JsonParser<'a> {
    bytes: &'a [u8],
    pos: usize,
}

impl JsonParser<'_> {
    fn skip_ws(&mut self) {
        while self.pos < self.bytes.len() && self.bytes[self.pos].is_ascii_whitespace() {
            self.pos += 1;
        }
    }

    fn peek(&mut self) -> Option<u8> {
        self.skip_ws();
        self.bytes.get(self.pos).copied()
    }

    fn next(&mut self) -> Result<u8, String> {
        if self.pos >= self.bytes.len() {
            return Err("unexpected EOF".to_string());
        }
        let b = self.bytes[self.pos];
        self.pos += 1;
        Ok(b)
    }

    fn parse_value(&mut self) -> Result<JsonVal, String> {
        match self.peek() {
            Some(b'{') => self.parse_obj(),
            Some(b'[') => self.parse_arr(),
            Some(b'"') => self.parse_str().map(JsonVal::Str),
            Some(b't') => {
                self.expect_lit(b"true")?;
                Ok(JsonVal::Bool(true))
            }
            Some(b'f') => {
                self.expect_lit(b"false")?;
                Ok(JsonVal::Bool(false))
            }
            Some(b'n') => {
                self.expect_lit(b"null")?;
                Ok(JsonVal::Null)
            }
            Some(b'-' | b'0'..=b'9') => self.parse_num(),
            Some(ch) => Err(format!("unexpected byte '{}' at {}", ch as char, self.pos)),
            None => Err("unexpected EOF".to_string()),
        }
    }

    fn expect_lit(&mut self, lit: &[u8]) -> Result<(), String> {
        self.skip_ws();
        if self.bytes[self.pos..].starts_with(lit) {
            self.pos += lit.len();
            Ok(())
        } else {
            Err(format!("expected literal at {}", self.pos))
        }
    }

    fn parse_str(&mut self) -> Result<String, String> {
        self.skip_ws();
        if self.next()? != b'"' {
            return Err("expected '\"'".to_string());
        }
        let mut out = String::new();
        loop {
            let b = self.next()?;
            match b {
                b'"' => return Ok(out),
                b'\\' => {
                    let esc = self.next()?;
                    match esc {
                        b'"' => out.push('"'),
                        b'\\' => out.push('\\'),
                        b'/' => out.push('/'),
                        b'b' => out.push('\u{0008}'),
                        b'f' => out.push('\u{000C}'),
                        b'n' => out.push('\n'),
                        b'r' => out.push('\r'),
                        b't' => out.push('\t'),
                        b'u' => {
                            let mut hex = [0u8; 4];
                            for slot in &mut hex {
                                *slot = self.next()?;
                            }
                            let code_str = std::str::from_utf8(&hex).map_err(|e| e.to_string())?;
                            let code =
                                u32::from_str_radix(code_str, 16).map_err(|e| e.to_string())?;
                            let ch = char::from_u32(code).unwrap_or('\u{FFFD}');
                            out.push(ch);
                        }
                        other => return Err(format!("invalid escape '\\{}'", other as char)),
                    }
                }
                other => {
                    if other < 0x80 {
                        out.push(other as char);
                    } else {
                        let start = self.pos - 1;
                        let width = if other & 0xE0 == 0xC0 {
                            2
                        } else if other & 0xF0 == 0xE0 {
                            3
                        } else {
                            4
                        };
                        let end = start + width;
                        if end > self.bytes.len() {
                            return Err("truncated UTF-8".to_string());
                        }
                        let s = std::str::from_utf8(&self.bytes[start..end])
                            .map_err(|e| e.to_string())?;
                        out.push_str(s);
                        self.pos = end;
                    }
                }
            }
        }
    }

    fn parse_num(&mut self) -> Result<JsonVal, String> {
        self.skip_ws();
        let start = self.pos;
        while self.pos < self.bytes.len() {
            let b = self.bytes[self.pos];
            if b.is_ascii_digit() || matches!(b, b'-' | b'+' | b'.' | b'e' | b'E') {
                self.pos += 1;
            } else {
                break;
            }
        }
        let s = std::str::from_utf8(&self.bytes[start..self.pos]).map_err(|e| e.to_string())?;
        let n = s.parse::<f64>().map_err(|e| e.to_string())?;
        Ok(JsonVal::Num(n))
    }

    fn parse_arr(&mut self) -> Result<JsonVal, String> {
        self.skip_ws();
        let _ = self.next()?;
        let mut items = Vec::new();
        if self.peek() == Some(b']') {
            let _ = self.next()?;
            return Ok(JsonVal::Arr(items));
        }
        loop {
            items.push(self.parse_value()?);
            match self.peek() {
                Some(b',') => {
                    let _ = self.next()?;
                }
                Some(b']') => {
                    let _ = self.next()?;
                    return Ok(JsonVal::Arr(items));
                }
                _ => return Err("expected ',' or ']'".to_string()),
            }
        }
    }

    fn parse_obj(&mut self) -> Result<JsonVal, String> {
        self.skip_ws();
        let _ = self.next()?;
        let mut map = BTreeMap::new();
        if self.peek() == Some(b'}') {
            let _ = self.next()?;
            return Ok(JsonVal::Obj(map));
        }
        loop {
            let key = self.parse_str()?;
            if self.peek() != Some(b':') {
                return Err("expected ':'".to_string());
            }
            let _ = self.next()?;
            let val = self.parse_value()?;
            map.insert(key, val);
            match self.peek() {
                Some(b',') => {
                    let _ = self.next()?;
                }
                Some(b'}') => {
                    let _ = self.next()?;
                    return Ok(JsonVal::Obj(map));
                }
                _ => return Err("expected ',' or '}'".to_string()),
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Shared test helpers (used unconditionally across all 5 feature matrices)
// ---------------------------------------------------------------------------

fn compile_single(name: &str, src: &str) -> SimDesign {
    let inputs = FrontendInputs {
        sources: vec![(name.to_string(), src.to_string())],
        ..FrontendInputs::default()
    };
    compile_to_ir(&inputs).expect("compile_to_ir failed")
}

fn assert_evidence_packet_bounds(
    pkt: &EvidencePacket,
    expected_kind: EvidenceKind,
    min_tokens: Option<usize>,
    max_tokens: usize,
    expect_truncated: Option<bool>,
) -> JsonVal {
    assert_eq!(pkt.schema, "svrun.evidence/1");
    assert_eq!(pkt.kind, expected_kind);
    let json_str = pkt.to_json();
    assert_eq!(pkt.token_estimate, json_str.len().div_ceil(4));
    assert!(
        pkt.token_estimate <= max_tokens,
        "token_estimate {} exceeded max_tokens {max_tokens}",
        pkt.token_estimate
    );
    if let Some(min_t) = min_tokens {
        assert!(
            pkt.token_estimate >= min_t,
            "token_estimate {} below min_tokens {min_t}",
            pkt.token_estimate
        );
    }
    if let Some(tr) = expect_truncated {
        assert_eq!(pkt.truncated, tr, "unexpected truncated flag");
    }
    let val = JsonVal::parse(&json_str).expect("valid EvidencePacket JSON");
    assert_eq!(
        val.get("schema").and_then(JsonVal::as_str),
        Some("svrun.evidence/1")
    );
    assert_eq!(
        val.get("kind").and_then(JsonVal::as_str),
        Some(expected_kind.as_str())
    );
    val
}

fn assert_cli_evidence_json(stdout: &str, expected_kind: &str, max_tokens: u64) -> JsonVal {
    let val = JsonVal::parse(stdout.trim()).expect("valid CLI evidence JSON");
    assert_eq!(
        val.get("schema").and_then(JsonVal::as_str),
        Some("svrun.evidence/1")
    );
    assert_eq!(
        val.get("kind").and_then(JsonVal::as_str),
        Some(expected_kind)
    );
    let tok = val
        .get("token_estimate")
        .and_then(JsonVal::as_u64)
        .expect("token_estimate");
    assert!(tok <= max_tokens, "token_estimate {tok} > {max_tokens}");
    val
}

fn assert_cli_error_json(stdout: &str, expected_code: &str, expected_exit: u8) -> JsonVal {
    let val = JsonVal::parse(stdout.trim()).expect("valid CLI error JSON");
    assert_eq!(
        val.get("schema").and_then(JsonVal::as_str),
        Some("svrun.error/1")
    );
    assert_eq!(
        val.get("code").and_then(JsonVal::as_str),
        Some(expected_code)
    );
    assert_eq!(
        val.get("exit_code").and_then(JsonVal::as_u64),
        Some(u64::from(expected_exit))
    );
    val
}

fn run_with_attribution(
    design: SimDesign,
    max_time: u64,
    backend: BackendKind,
) -> Vec<WriteAttribution> {
    let plan = PartitionPlan::build(&design);
    let exec = build_backend_for(backend);
    let mut kernel = Kernel::new(design, plan, exec, true);
    let mut sink = MemoryTraceSink::with_attribution(true);
    kernel.run_until(max_time, &mut sink).expect("run_until");
    sink.attributions
}

fn build_backend_for(backend: BackendKind) -> Box<dyn svrun::backend::ExecutionBackend> {
    svrun::backend::build_backend(&ExecutionConfig {
        backend,
        ..ExecutionConfig::default()
    })
    .expect("build_backend")
}

fn collect_stmt_meta_ids(stmt: &Stmt, out: &mut Vec<StmtId>) {
    match stmt {
        Stmt::Meta { id, inner } => {
            out.push(*id);
            collect_stmt_meta_ids(inner, out);
        }
        Stmt::Block(stmts) => {
            for s in stmts {
                collect_stmt_meta_ids(s, out);
            }
        }
        Stmt::If {
            then_branch,
            else_branch,
            ..
        } => {
            collect_stmt_meta_ids(then_branch, out);
            if let Some(e) = else_branch {
                collect_stmt_meta_ids(e, out);
            }
        }
        Stmt::Case { arms, default, .. } => {
            for (_, body) in arms {
                collect_stmt_meta_ids(body, out);
            }
            if let Some(d) = default {
                collect_stmt_meta_ids(d, out);
            }
        }
        Stmt::EventWait { body, .. }
        | Stmt::Delay { body, .. }
        | Stmt::Repeat { body, .. }
        | Stmt::While { body, .. }
        | Stmt::For { body, .. } => collect_stmt_meta_ids(body, out),
        _ => {}
    }
}

fn is_valid_file_line(loc: &str) -> bool {
    let Some((file, line_str)) = loc.rsplit_once(':') else {
        return false;
    };
    !file.is_empty() && line_str.parse::<u32>().is_ok_and(|l| l >= 1)
}

// ===========================================================================
// TIER 1 — Isolated Feature Coverage (18 tests)
// ===========================================================================

#[test]
fn t1_f01_01_single_file_ir_scopes_signals_processes_carry_valid_locs() {
    let src = r"module leaf(input logic in_a, output logic out_y);
  assign out_y = ~in_a;
endmodule
module top;
  logic clk = 0;
  logic [3:0] q = 4'd0;
  logic w;
  always #5 clk = ~clk;
  leaf u_leaf(.in_a(clk), .out_y(w));
  always_ff @(posedge clk) begin
    q <= q + 4'd1;
  end
endmodule
";
    let design = compile_single("rtl/t1_f01_01.sv", src);
    assert!(design.files.iter().any(|f| f == "rtl/t1_f01_01.sv"));
    assert!(design.scopes.len() >= 2);

    for scope in &design.scopes {
        let loc = design.scope_loc(scope.id);
        assert!(!loc.is_unknown(), "scope {} unknown loc", scope.full_path);
        assert!(loc.file >= 1 && loc.line >= 1);
        assert_eq!(design.file_path(loc.file), Some("rtl/t1_f01_01.sv"));
    }
    for sig in &design.signals {
        let loc = design.signal_loc(sig.id);
        assert!(!loc.is_unknown(), "signal {} unknown loc", sig.full_path);
        assert!(loc.file >= 1 && loc.line >= 1);
        assert_eq!(design.file_path(loc.file), Some("rtl/t1_f01_01.sv"));
    }
    assert_ne!(design.processes.len(), 0);
    for proc in &design.processes {
        let loc = design.process_loc(proc.id);
        assert!(!loc.is_unknown(), "process {} unknown loc", proc.name);
        assert!(loc.file >= 1 && loc.line >= 1);
        assert_eq!(design.file_path(loc.file), Some("rtl/t1_f01_01.sv"));
    }
}

#[test]
fn t1_f01_02_stmt_meta_and_cond_expr_carry_distinct_stmt_ids_and_branch_kinds() {
    let src = r"module branch_ir;
  logic sel = 1'b0;
  logic [1:0] mode = 2'd0;
  logic [3:0] a = 4'hA;
  logic [3:0] b = 4'h5;
  logic [3:0] y_mux;
  logic [3:0] y_proc;
  assign y_mux = sel ? a : b;
  always_comb begin
    if (sel) begin
      y_proc = a;
    end else begin
      case (mode)
        2'd0: y_proc = 4'h1;
        2'd1: y_proc = 4'h2;
        default: y_proc = b;
      endcase
    end
  end
endmodule
";
    let design = compile_single("rtl/branch_ir.sv", src);
    let mut ids = Vec::new();
    for proc in &design.processes {
        collect_stmt_meta_ids(&proc.body, &mut ids);
    }
    assert!(!ids.is_empty(), "expected Stmt::Meta IDs in processes");
    let unique: BTreeSet<StmtId> = ids.iter().copied().collect();
    assert_eq!(unique.len(), ids.len(), "StmtIds must be distinct");

    assert!(
        design.stmt_table.iter().any(|m| m.summary.contains("sel")),
        "expected 'sel' predicate in stmt_table"
    );
    assert!(
        !design.case_arms.is_empty(),
        "expected case arms metadata in SimDesign::case_arms"
    );
    assert!(
        !design.case_default_locs.is_empty(),
        "expected default: loc in SimDesign::case_default_locs"
    );

    // Confirm runtime BranchKind::{If, Case, Ternary} metadata works with the compiled design.
    assert_eq!(BranchKind::from_u8(BranchKind::If.as_u8()), BranchKind::If);
    assert_eq!(
        BranchKind::from_u8(BranchKind::Case.as_u8()),
        BranchKind::Case
    );
    assert_eq!(
        BranchKind::from_u8(BranchKind::Ternary.as_u8()),
        BranchKind::Ternary
    );
}

#[test]
fn t1_f01_03_array_and_subroutine_decls_expose_exact_source_locs() {
    let src = r"module sub_arr;
  logic [7:0] lut [0:3];
  function automatic logic [7:0] add_one(input logic [7:0] x);
    return x + 8'd1;
  endfunction
  task automatic bump(inout logic [7:0] v);
    v = add_one(v);
  endtask
  logic [7:0] out_v = 8'd0;
  initial begin
    lut[0] = 8'd10;
    bump(out_v);
    #1 $finish;
  end
endmodule
";
    let design = compile_single("rtl/sub_arr.sv", src);
    let lut_id = design.array_by_path("sub_arr.lut").expect("sub_arr.lut");
    let lut_loc = design.array_loc(lut_id);
    assert_eq!(design.file_path(lut_loc.file), Some("rtl/sub_arr.sv"));
    assert_eq!(lut_loc.line, 2);

    assert_eq!(design.subroutines.len(), 2);
    let fn_sub = design
        .subroutines
        .iter()
        .find(|s| s.name == "sub_arr.add_one" || s.name == "add_one")
        .expect("add_one");
    let task_sub = design
        .subroutines
        .iter()
        .find(|s| s.name == "sub_arr.bump" || s.name == "bump")
        .expect("bump");
    assert_eq!(design.subroutine_loc(fn_sub.id).line, 3);
    assert_eq!(design.subroutine_loc(task_sub.id).line, 6);
}

#[test]
fn t1_f01_04_recompilation_yields_identical_files_stmt_ids_and_locs() {
    let src = r"module det;
  logic clk = 0;
  logic en = 1;
  logic [3:0] d = 4'd3;
  logic [3:0] q = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (en) q <= d;
    else q <= 4'd0;
  end
endmodule
";
    let d1 = compile_single("rtl/det.sv", src);
    let d2 = compile_single("rtl/det.sv", src);
    assert_eq!(d1.files, d2.files);
    assert_eq!(d1.stmt_table, d2.stmt_table);
    assert_eq!(d1.scope_locs, d2.scope_locs);
    assert_eq!(d1.signal_locs, d2.signal_locs);
    assert_eq!(d1.process_locs, d2.process_locs);
    assert_eq!(d1.case_arms, d2.case_arms);
}

#[test]
fn t1_f01_05_ir_unknown_sentinel_and_zero_svlang_surface() {
    assert_eq!(SourceLoc::UNKNOWN.file, 0);
    assert!(SourceLoc::UNKNOWN.is_unknown());
    assert_eq!(SourceLoc::UNKNOWN.display_with(&[]), "<unknown>");

    let root = Path::new(env!("CARGO_MANIFEST_DIR"));
    let ir_src = std::fs::read_to_string(root.join("src/ir.rs")).expect("read src/ir.rs");
    for (idx, line) in ir_src.lines().enumerate() {
        let trimmed = line.trim_start();
        if trimmed.starts_with("//") {
            continue;
        }
        assert!(
            !trimmed.contains("svlang"),
            "src/ir.rs line {} references svlang: {trimmed}",
            idx + 1
        );
    }
    let cargo_toml = std::fs::read_to_string(root.join("Cargo.toml")).expect("read Cargo.toml");
    assert!(cargo_toml.contains("svrun-wavedb"));
}

#[test]
fn t1_f02_01_multifile_sv_resolves_exact_file_indices_and_lines() {
    let ws = TempWorkspace::new("t1_f02_01");
    let pkg = ws.write(
        "pkg.sv",
        "package my_pkg;\n  localparam logic [7:0] INIT_V = 8'h5A;\nendpackage\n",
    );
    let sub = ws.write(
        "sub.sv",
        "module sub(input logic clk, output logic [7:0] q);\n  always_ff @(posedge clk) q <= my_pkg::INIT_V;\nendmodule\n",
    );
    let top = ws.write(
        "top.sv",
        "module top;\n  logic clk = 0;\n  logic [7:0] out_q;\n  always #5 clk = ~clk;\n  sub u0(.clk(clk), .q(out_q));\n  initial #20 $finish;\nendmodule\n",
    );

    let inputs = FrontendInputs {
        files: vec![pkg, sub, top],
        tops: vec!["top".to_string()],
        ..FrontendInputs::default()
    };
    let design = compile_to_ir(&inputs).expect("compile multi-file");
    assert!(design.files.iter().any(|f| f.ends_with("sub.sv")));
    assert!(design.files.iter().any(|f| f.ends_with("top.sv")));

    let clk_loc = design.signal_loc(design.signal_by_path("top.clk").expect("top.clk"));
    assert!(design
        .file_path(clk_loc.file)
        .is_some_and(|p| p.ends_with("top.sv")));
    assert_eq!(clk_loc.line, 2);

    let sub_q_loc = design.signal_loc(design.signal_by_path("top.u0.q").expect("top.u0.q"));
    assert!(design
        .file_path(sub_q_loc.file)
        .is_some_and(|p| p.ends_with("sub.sv")));
    assert_eq!(sub_q_loc.line, 1);
}

#[test]
fn t1_f02_02_incdir_header_resolves_to_header_file_and_lines() {
    let ws = TempWorkspace::new("t1_f02_02");
    let _hdr = ws.write(
        "inc/defs.svh",
        "// header line 1\nlogic [7:0] hdr_reg = 8'h42;\nalways_comb hdr_out = hdr_reg + 8'd1;\n",
    );
    let mod_a = ws.write(
        "rtl/a.sv",
        "module mod_a(output logic [7:0] a_out);\n  logic [7:0] hdr_out;\n  `include \"defs.svh\"\n  assign a_out = hdr_out;\nendmodule\n",
    );
    let top = ws.write(
        "rtl/top.sv",
        "module top;\n  logic [7:0] hdr_out;\n  logic [7:0] from_a;\n  `include \"defs.svh\"\n  mod_a u_a(.a_out(from_a));\n  initial #10 $finish;\nendmodule\n",
    );

    let inputs = FrontendInputs {
        files: vec![mod_a, top],
        include_dirs: vec![ws.path("inc")],
        tops: vec!["top".to_string()],
        ..FrontendInputs::default()
    };
    let design = compile_to_ir(&inputs).expect("compile with incdir");
    assert!(
        design.files.iter().any(|f| f.ends_with("defs.svh")),
        "expected defs.svh in SimDesign::files: {:?}",
        design.files
    );

    let hdr_sig = design
        .signal_by_path("top.hdr_reg")
        .expect("top.hdr_reg from defs.svh");
    let loc = design.signal_loc(hdr_sig);
    assert!(design
        .file_path(loc.file)
        .is_some_and(|p| p.ends_with("defs.svh")));
    assert_eq!(loc.line, 2);

    let sub_hdr_sig = design
        .signal_by_path("top.u_a.hdr_reg")
        .expect("top.u_a.hdr_reg from defs.svh");
    let sub_loc = design.signal_loc(sub_hdr_sig);
    assert!(design
        .file_path(sub_loc.file)
        .is_some_and(|p| p.ends_with("defs.svh")));
    assert_eq!(sub_loc.line, 2);
}

#[test]
fn t1_f02_03_define_macro_preserves_call_site_expansion_loc() {
    let src = r"`define CAP_IF(en_sig, q_sig, d_sig) if (en_sig) q_sig <= d_sig;
module macro_tb;
  logic clk = 0;
  logic en = 1;
  logic [3:0] d = 4'h9;
  logic [3:0] q = 4'h0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    `CAP_IF(en, q, d)
  end
  initial #15 $finish;
endmodule
";
    let design = compile_single("rtl/macro_tb.sv", src);
    let expanded_stmt = design
        .stmt_table
        .iter()
        .find(|m| m.loc.expansion.is_some())
        .expect("expected StmtMeta with macro expansion");
    let (exp_file, exp_line) = expanded_stmt.loc.expansion.expect("expansion");
    assert_eq!(design.file_path(exp_file), Some("rtl/macro_tb.sv"));
    assert_eq!(exp_line, 9, "macro call site is line 9");
}

#[test]
fn t1_f02_04_nested_if_else_if_case_default_ternary_lower_spans_and_text() {
    let src = r"module nested_pred;
  logic a = 1;
  logic b = 0;
  logic [1:0] sel = 2'd2;
  logic [3:0] y = 4'd0;
  logic [3:0] z;
  assign z = (a && !b) ? 4'hE : 4'h1;
  always_comb begin
    if (a == 1'b1) begin
      if (b == 1'b1) y = 4'h1;
      else if (sel == 2'd2) begin
        case (sel)
          2'd0: y = 4'h2;
          default: y = 4'h7;
        endcase
      end else y = 4'h3;
    end
  end
endmodule
";
    let design = compile_single("rtl/nested_pred.sv", src);
    assert!(design
        .stmt_table
        .iter()
        .any(|m| m.summary.contains("a == 1'b1") && m.loc.line == 9 && m.loc.column >= 1));
    assert!(design
        .stmt_table
        .iter()
        .any(|m| m.summary.contains("sel == 2'd2") && m.loc.line == 11 && m.loc.column >= 1));
    assert!(design
        .stmt_table
        .iter()
        .any(|m| m.summary.contains("a && !b") && m.loc.line == 7));
    assert!(design.case_default_locs.values().any(|l| l.line == 14));
}

#[test]
fn t1_f02_05_continuous_assign_and_always_comb_lower_exact_lines() {
    let src = r"module cont_and_comb;
  logic [3:0] x = 4'd3;
  logic [3:0] c_out;
  logic [3:0] p_out;
  assign c_out = x + 4'd1;
  always_comb begin
    p_out = c_out ^ 4'hF;
  end
  initial #5 $finish;
endmodule
";
    let design = compile_single("rtl/cont_and_comb.sv", src);
    let cont_proc = design
        .processes
        .iter()
        .find(|p| {
            p.writes
                .contains(&design.signal_by_path("cont_and_comb.c_out").expect("c_out"))
        })
        .expect("assign proc");
    assert_eq!(design.process_loc(cont_proc.id).line, 5);

    let comb_proc = design
        .processes
        .iter()
        .find(|p| {
            p.writes
                .contains(&design.signal_by_path("cont_and_comb.p_out").expect("p_out"))
        })
        .expect("always_comb proc");
    assert_eq!(design.process_loc(comb_proc.id).line, 6);
}

#[test]
fn t1_f03_01_always_ff_if_else_write_attribution_records_loc_and_branch() {
    let src = r"module ff_attr;
  logic clk = 0;
  logic sel = 1'b1;
  logic [3:0] a = 4'hA;
  logic [3:0] b = 4'h5;
  logic [3:0] q = 4'h0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (sel) q <= a;
    else q <= b;
  end
  initial #10 $finish;
endmodule
";
    let design = compile_single("rtl/ff_attr.sv", src);
    let q_id = design.signal_by_path("ff_attr.q").expect("q");
    let attrs = run_with_attribution(design, 15, BackendKind::CpuScalar);
    let q_attr = attrs
        .iter()
        .find(|a| a.signal == q_id && a.time == 5)
        .expect("q write attr at t=5");
    assert_eq!(q_attr.delta, 0);
    assert_ne!(q_attr.process, ProcessId(u32::MAX));
    assert!(q_attr.stmt_id.is_some());
    assert_eq!(q_attr.loc.map(|l| l.line), Some(9));
    assert_eq!(q_attr.branches.len(), 1);
    assert_eq!(q_attr.branches[0].kind, BranchKind::If);
    assert_eq!(q_attr.branches[0].condition, "sel");
    assert_eq!(q_attr.branches[0].evaluated, "1'b1");
    assert!(q_attr.branches[0].taken);
}

#[test]
fn t1_f03_02_case_and_ternary_attribution_report_evaluated_and_taken() {
    let src = r"module case_tern_attr;
  logic [1:0] st = 2'd1;
  logic flag = 1'b0;
  logic [3:0] out_case;
  logic [3:0] out_tern;
  assign out_tern = flag ? 4'hC : 4'h3;
  always_comb begin
    case (st)
      2'd0: out_case = 4'h1;
      2'd1: out_case = 4'h7;
      default: out_case = 4'hF;
    endcase
  end
  initial #5 $finish;
endmodule
";
    let design = compile_single("rtl/case_tern.sv", src);
    let oc = design
        .signal_by_path("case_tern_attr.out_case")
        .expect("oc");
    let ot = design
        .signal_by_path("case_tern_attr.out_tern")
        .expect("ot");
    let attrs = run_with_attribution(design, 10, BackendKind::CpuScalar);

    let ca = attrs
        .iter()
        .find(|a| a.signal == oc)
        .expect("out_case attr");
    assert_eq!(ca.branches.len(), 1);
    assert_eq!(ca.branches[0].kind, BranchKind::Case);
    assert_eq!(ca.branches[0].condition, "2'd1");
    assert_eq!(ca.branches[0].evaluated, "2'b01");
    assert!(ca.branches[0].taken);

    let ta = attrs
        .iter()
        .find(|a| a.signal == ot)
        .expect("out_tern attr");
    assert_eq!(ta.branches.len(), 1);
    assert_eq!(ta.branches[0].kind, BranchKind::Ternary);
    assert_eq!(ta.branches[0].evaluated, "1'b0");
    assert!(!ta.branches[0].taken);
}

#[test]
fn t1_f03_03_multi_delta_combinational_chain_increments_delta_monotonically() {
    let src = r"module delta_chain;
  logic clk = 0;
  logic [3:0] src_r = 4'd0;
  logic [3:0] s1;
  logic [3:0] s2;
  logic [3:0] s3;
  always #5 clk = ~clk;
  always_ff @(posedge clk) src_r <= src_r + 4'd1;
  always_comb s1 = src_r + 4'd1;
  always_comb s2 = s1 + 4'd1;
  always_comb s3 = s2 + 4'd1;
  initial #10 $finish;
endmodule
";
    let design = compile_single("rtl/delta_chain.sv", src);
    let src_id = design.signal_by_path("delta_chain.src_r").expect("src_r");
    let s1_id = design.signal_by_path("delta_chain.s1").expect("s1");
    let s2_id = design.signal_by_path("delta_chain.s2").expect("s2");
    let s3_id = design.signal_by_path("delta_chain.s3").expect("s3");
    let attrs = run_with_attribution(design, 15, BackendKind::CpuScalar);

    let t5: Vec<&WriteAttribution> = attrs.iter().filter(|a| a.time == 5).collect();
    let d_src = t5
        .iter()
        .find(|a| a.signal == src_id)
        .expect("src_r t=5")
        .delta;
    let d_s1 = t5.iter().find(|a| a.signal == s1_id).expect("s1 t=5");
    let d_s2 = t5.iter().find(|a| a.signal == s2_id).expect("s2 t=5");
    let d_s3 = t5.iter().find(|a| a.signal == s3_id).expect("s3 t=5");
    assert!(d_src < d_s1.delta);
    assert!(d_s1.delta < d_s2.delta);
    assert!(d_s2.delta < d_s3.delta);
    assert!(d_s1.stmt_id.is_some());
    assert!(d_s2.stmt_id.is_some());
    assert!(d_s3.stmt_id.is_some());
}

#[cfg(feature = "parallel")]
#[test]
fn t1_f03_04_scalar_and_parallel_attribution_stream_parity() {
    let src = r#"module par_attr;
  logic clk = 0;
  logic [7:0] a = 8'd1;
  logic [7:0] b = 8'd2;
  logic [7:0] y0;
  logic [7:0] y1;
  logic [7:0] y2;
  logic [7:0] y3;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    a <= a + 8'd1;
    b <= b + 8'd3;
  end
  assign y0 = (a[0]) ? (a + 8'h10) : (a ^ 8'h0F);
  assign y1 = (b[0]) ? (b + 8'h20) : (b ^ 8'hF0);
  always_comb begin
    if (a > b) y2 = a - b;
    else y2 = b - a;
  end
  always_comb begin
    case (a[1:0])
      2'd0: y3 = 8'hAA;
      2'd1: y3 = 8'hBB;
      default: y3 = 8'hCC;
    endcase
  end
  initial begin
    #40 $display("a=%0d b=%0d y2=%0d", a, b, y2);
    $finish;
  end
endmodule
"#;
    let run_one = |backend: BackendKind| -> (String, u64, Vec<WriteAttribution>) {
        let mut opts = SimOptions::from_source("rtl/par_attr.sv", src, 60).with_trace_index(true);
        opts.execution = ExecutionConfig {
            backend,
            ..ExecutionConfig::default()
        };
        let mut sim = Simulator::from_options(&opts).expect("compile");
        let out = sim.run(60).expect("run");
        let design = compile_single("rtl/par_attr.sv", src);
        let attrs = run_with_attribution(design, 60, backend);
        (out.stdout, out.end_time, attrs)
    };

    let (s_out, s_end, s_attrs) = run_one(BackendKind::CpuScalar);
    let (p_out, p_end, p_attrs) = run_one(BackendKind::CpuParallel { threads: Some(4) });
    assert_eq!(s_out, p_out);
    assert_eq!(s_end, p_end);
    assert_ne!(s_attrs.len(), 0);
    assert_eq!(s_attrs, p_attrs);
}

#[test]
fn t1_f03_05_trace_sink_wants_attribution_false_skips_callback() {
    struct NoAttrCountingSink {
        changes: Arc<Mutex<Vec<TraceEvent>>>,
        attr_calls: Arc<Mutex<usize>>,
        cur_time: u64,
    }
    impl TraceSink for NoAttrCountingSink {
        fn on_header(&mut self, _design: &SimDesign) -> svrun::SimResult<()> {
            Ok(())
        }
        fn on_initial(
            &mut self,
            _values: &[(svrun::ir::SignalId, Logic4)],
        ) -> svrun::SimResult<()> {
            Ok(())
        }
        fn on_time(&mut self, time: u64) -> svrun::SimResult<()> {
            self.cur_time = time;
            Ok(())
        }
        fn on_change(
            &mut self,
            signal: svrun::ir::SignalId,
            value: &Logic4,
        ) -> svrun::SimResult<()> {
            self.changes.lock().expect("lock").push(TraceEvent {
                time: self.cur_time,
                signal,
                value: value.clone(),
            });
            Ok(())
        }
        fn on_finish(&mut self, _end_time: u64) -> svrun::SimResult<()> {
            Ok(())
        }
        fn wants_attribution(&self) -> bool {
            false
        }
        fn on_write_attribution(&mut self, _attr: &WriteAttribution) {
            *self.attr_calls.lock().expect("lock") += 1;
        }
    }

    let src = r"module opt_out;
  logic clk = 0;
  logic [3:0] cnt = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 4'd1;
  initial #20 $finish;
endmodule
";
    let design = compile_single("rtl/opt_out.sv", src);
    let changes = Arc::new(Mutex::new(Vec::new()));
    let attr_calls = Arc::new(Mutex::new(0usize));
    let sink = Box::new(NoAttrCountingSink {
        changes: Arc::clone(&changes),
        attr_calls: Arc::clone(&attr_calls),
        cur_time: 0,
    });
    let mut sim = Simulator::from_design(design, ExecutionConfig::default(), sink, true)
        .expect("from_design");
    let _ = sim.run(20).expect("run");

    assert!(!changes.lock().expect("lock").is_empty());
    assert_eq!(*attr_calls.lock().expect("lock"), 0);
    assert!(!NullSink.wants_attribution());
    assert!(!MemoryTraceSink::default().wants_attribution());
    assert!(!SharedMemorySink::new().wants_attribution());
}

#[test]
fn t1_f06_04_live_simulator_what_if_rst_n_probe_preserves_baseline() {
    let src = r"module rst_probe;
  logic clk = 0;
  logic rst_n = 0;
  logic [7:0] cnt = 8'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (!rst_n) cnt <= 8'd0;
    else cnt <= cnt + 8'd1;
  end
  initial #50 $finish;
endmodule
";
    let opts = SimOptions::from_source("rtl/rst_probe.sv", src, 50).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(20).expect("run");

    let rst_id = sim.resolve_signal("rst_probe.rst_n").expect("rst_n");
    let cnt_id = sim.resolve_signal("rst_probe.cnt").expect("cnt");
    let base_time = sim.status().time;
    let base_cnt = sim.read_signal(cnt_id).expect("cnt");
    let base_under_ai = sim.status().under_ai;
    assert_eq!(base_cnt.to_u64(), Some(0));
    assert!(!base_under_ai);

    let report = sim
        .what_if(&[(rst_id, Logic4::from_u64(1, false, 1))], 20)
        .expect("what_if");
    assert!(report.under_ai);
    assert!(report
        .changed_signals
        .iter()
        .any(|d| d.full_path == "rst_probe.cnt" && d.after.to_u64() == Some(2)));

    // Baseline remains completely untouched.
    assert_eq!(sim.status().time, base_time);
    assert_eq!(sim.read_signal(cnt_id).expect("cnt"), base_cnt);
    assert_eq!(sim.status().under_ai, base_under_ai);
}

#[test]
fn t1_f10_01_cli_all_evidence_subcommands_emit_schema_v1_json() {
    let ws = TempWorkspace::new("t1_f10_01");
    let sv_src = r"module cli_ev;
  logic clk = 0;
  logic [3:0] mem [0:3];
  logic [2:0] idx = 3'd5;
  logic [3:0] stg1 = 4'd0;
  logic [3:0] out_bus;
  always #5 clk = ~clk;
  always_ff @(posedge clk) stg1 <= mem[idx];
  assign out_bus = stg1;
  initial #20 $finish;
endmodule
";
    let sv_path = ws.write("cli_ev.sv", sv_src);
    let vcd_path = ws.path("cli_ev.vcd");
    let ref_vcd = ws.write(
        "ref.vcd",
        "$timescale 1ns $end\n$scope module ref_m $end\n$var reg 4 ! out_bus $end\n$upscope $end\n$enddefinitions $end\n#0\nb0000 !\n#20\nb0000 !\n",
    );
    let bin = env!("CARGO_BIN_EXE_svrun");
    let sv_s = sv_path.to_str().expect("utf8");
    let vcd_s = vcd_path.to_str().expect("utf8");
    let ref_s = ref_vcd.to_str().expect("utf8");

    let run_out = Command::new(bin)
        .args([sv_s, "--vcd", vcd_s, "--json"])
        .output()
        .expect("svrun run");
    assert_eq!(run_out.status.code(), Some(i32::from(exit_code::OK)));
    let run_json = JsonVal::parse(&String::from_utf8(run_out.stdout).expect("utf8")).expect("json");
    assert_eq!(
        run_json.get("schema").and_then(JsonVal::as_str),
        Some("svrun.run/1")
    );

    // 1. inspect
    let insp = Command::new(bin)
        .args([
            "inspect", "--vcd", vcd_s, "--scope", "cli_ev.*", "--time", "20", "--json",
        ])
        .output()
        .expect("inspect");
    assert_eq!(insp.status.code(), Some(i32::from(exit_code::OK)));
    let insp_j = assert_cli_evidence_json(
        &String::from_utf8(insp.stdout).expect("utf8"),
        "inspect_state",
        1800,
    );
    assert_eq!(
        insp_j
            .get("payload")
            .and_then(|p| p.get("time"))
            .and_then(JsonVal::as_u64),
        Some(20)
    );

    // 2. cone with --what-if on live SV
    let cone = Command::new(bin)
        .args([
            "cone",
            sv_s,
            "--signal",
            "cli_ev.out_bus",
            "--time",
            "15",
            "--what-if",
            "cli_ev.stg1=4'd7",
            "--what-if-ticks",
            "5",
            "--json",
        ])
        .output()
        .expect("cone");
    assert_eq!(cone.status.code(), Some(i32::from(exit_code::OK)));
    let cone_j = assert_cli_evidence_json(
        &String::from_utf8(cone.stdout).expect("utf8"),
        "active_driver_cone",
        1800,
    );
    assert_eq!(
        cone_j
            .get("payload")
            .and_then(|p| p.get("what_if"))
            .and_then(|w| w.get("under_ai"))
            .and_then(JsonVal::as_bool),
        Some(true)
    );

    // 3. x-origin
    let xo = Command::new(bin)
        .args([
            "x-origin",
            sv_s,
            "--signal",
            "cli_ev.out_bus",
            "--time",
            "15",
            "--json",
        ])
        .output()
        .expect("x-origin");
    assert_eq!(xo.status.code(), Some(i32::from(exit_code::OK)));
    let xo_j = assert_cli_evidence_json(
        &String::from_utf8(xo.stdout).expect("utf8"),
        "find_x_origin",
        1800,
    );
    assert_eq!(
        xo_j.get("payload")
            .and_then(|p| p.get("found"))
            .and_then(JsonVal::as_bool),
        Some(true)
    );

    // 4. wave-window
    let ww = Command::new(bin)
        .args([
            "wave-window",
            "--vcd",
            vcd_s,
            "--signals",
            "cli_ev.clk,cli_ev.stg1",
            "--t-start",
            "0",
            "--t-end",
            "20",
            "--clock",
            "cli_ev.clk",
            "--json",
        ])
        .output()
        .expect("wave-window");
    assert_eq!(ww.status.code(), Some(i32::from(exit_code::OK)));
    let _ = assert_cli_evidence_json(
        &String::from_utf8(ww.stdout).expect("utf8"),
        "query_wave_window",
        1800,
    );

    // 5. diff-traces
    let dt = Command::new(bin)
        .args([
            "diff-traces",
            "--ref-vcd",
            ref_s,
            "--dut-vcd",
            vcd_s,
            "--port",
            "ref_m.out_bus=cli_ev.out_bus:2state",
            "--no-auto-match",
            "--json",
        ])
        .output()
        .expect("diff-traces");
    assert_eq!(dt.status.code(), Some(i32::from(exit_code::OK)));
    let dt_j = assert_cli_evidence_json(
        &String::from_utf8(dt.stdout).expect("utf8"),
        "diff_traces",
        1800,
    );
    assert_eq!(
        dt_j.get("payload")
            .and_then(|p| p.get("equivalent"))
            .and_then(JsonVal::as_bool),
        Some(false)
    );
}

#[test]
fn t1_f10_04_headless_ui_bridge_commands_update_state_and_revision() {
    let mut ui = HeadlessUiBridge::new(Some("sess_t1".to_string()));
    let r0 = ui.snapshot().revision;

    let s1 = ui.apply(UiCommand::FocusTime {
        t_start: 10,
        t_end: 60,
        cursor_primary: Some(25),
        cursor_secondary: Some(50),
    });
    assert_eq!(s1.viewport.t_start, 10);
    assert_eq!(s1.viewport.t_end, 60);
    assert_eq!(s1.viewport.cursor_primary, Some(25));
    assert_eq!(s1.viewport.cursor_secondary, Some(50));
    assert!(s1.revision > r0);

    let s2 = ui.apply(UiCommand::AddSignals(vec![
        "top.clk".to_string(),
        "top.ready".to_string(),
    ]));
    assert_eq!(s2.watched_signals, vec!["top.clk", "top.ready"]);
    assert!(s2.revision > s1.revision);

    let s3 = ui.apply(UiCommand::HighlightCone(vec![
        "top.ready".to_string(),
        "top.state".to_string(),
    ]));
    assert_eq!(s3.highlighted_cone, vec!["top.ready", "top.state"]);
    assert!(s3.revision > s2.revision);

    let s4 = ui.apply(UiCommand::AddAnnotation {
        time: 25,
        signal_path: Some("top.ready".to_string()),
        label: "stall start".to_string(),
        severity: AnnotationSeverity::Warning,
    });
    assert_eq!(s4.annotations.len(), 1);
    assert_eq!(s4.annotations[0].label, "stall start");
    assert!(s4.revision > s3.revision);

    let json = s4.to_json();
    let parsed = JsonVal::parse(&json).expect("valid ui_state JSON");
    assert_eq!(
        parsed.get("schema").and_then(JsonVal::as_str),
        Some("svrun.ui_state/1")
    );
    assert_eq!(
        parsed.get("revision").and_then(JsonVal::as_u64),
        Some(s4.revision)
    );
}

// ===========================================================================
// TIER 2 — Boundary, Edge & Negative Cases (21 tests)
// ===========================================================================

#[test]
fn t2_f01_01_empty_module_single_nonempty_file_and_empty_stmt_table() {
    let design = compile_single("empty.sv", "module empty;\nendmodule\n");
    assert_eq!(
        design.files.iter().filter(|f| !f.is_empty()).count(),
        1,
        "files[0] == \"\" sentinel plus 1 source file"
    );
    assert_eq!(design.files.first().map(String::as_str), Some(""));
    assert_eq!(design.stmt_table.len(), 0);
    assert_eq!(design.processes.len(), 0);
}

#[test]
fn t2_f01_02_source_loc_unknown_and_file_index_bounds() {
    let src = r"module bounds_m;
  logic [3:0] a = 4'd1;
  logic [3:0] b;
  assign b = a + 4'd2;
  initial #5 $finish;
endmodule
";
    let design = compile_single("bounds.sv", src);
    assert_eq!(SourceLoc::UNKNOWN.display_with(&design.files), "<unknown>");
    let oob = SourceLoc {
        file: 99_999,
        line: 10,
        column: 1,
        expansion: None,
    };
    assert!(oob.display_with(&design.files).starts_with("<unknown>"));
    assert_eq!(design.file_path(0), None);
    assert_eq!(design.file_path(99_999), None);

    for loc in design
        .scope_locs
        .iter()
        .chain(design.signal_locs.iter())
        .chain(design.process_locs.iter())
        .chain(design.stmt_table.iter().map(|m| &m.loc))
    {
        assert!(
            (loc.file as usize) < design.files.len(),
            "loc.file {} out of bounds {}",
            loc.file,
            design.files.len()
        );
    }
}

#[test]
fn t2_f01_03_deeply_nested_if_case_depth_20_preserves_unique_stmt_ids() {
    use std::fmt::Write;
    let mut src = String::from("module deep_nest;\n  logic [23:0] conds = 24'hFFFFFF;\n  logic [7:0] y = 8'd0;\n  always_comb begin\n    y = 8'd0;\n");
    for d in 0..20 {
        let _ = writeln!(src, "    if (conds[{d}]) begin");
    }
    src.push_str("      case (conds[1:0])\n        2'd3: y = 8'hAA;\n        default: y = 8'h55;\n      endcase\n");
    for _ in 0..20 {
        src.push_str("    end\n");
    }
    src.push_str("  end\nendmodule\n");

    let design = compile_single("deep.sv", &src);
    let mut ids = Vec::new();
    for proc in &design.processes {
        collect_stmt_meta_ids(&proc.body, &mut ids);
    }
    assert!(ids.len() >= 21, "expected >= 21 StmtIds, got {}", ids.len());
    let uniq: BTreeSet<StmtId> = ids.iter().copied().collect();
    assert_eq!(uniq.len(), ids.len());
    for id in ids {
        let meta = design.stmt_meta(id).expect("stmt_meta");
        assert!(!meta.loc.is_unknown());
    }
}

#[test]
fn t2_f01_04_large_module_over_500_stmts_dense_monotonic_stmt_ids() {
    use std::fmt::Write;
    let mut src = String::from("module large_stmts;\n  logic clk = 0;\n  logic [7:0] x = 8'd1;\n  logic [7:0] acc = 8'd0;\n  always #5 clk = ~clk;\n  always_ff @(posedge clk) begin\n");
    for i in 0..550 {
        let _ = writeln!(
            src,
            "    if (x[{m}]) acc <= acc + 8'd{v};",
            m = i % 8,
            v = (i % 7) + 1
        );
    }
    src.push_str("  end\nendmodule\n");

    let design = compile_single("large_stmts.sv", &src);
    assert!(
        design.stmt_table.len() > 500,
        "expected > 500 stmt_table entries, got {}",
        design.stmt_table.len()
    );
    for (idx, meta) in design.stmt_table.iter().enumerate() {
        assert_eq!(
            meta.id.0 as usize, idx,
            "StmtId must remain dense & monotonic"
        );
    }
}

#[test]
fn t2_f01_05_dag_boundary_src_ir_depends_only_on_crate_value() {
    let root = Path::new(env!("CARGO_MANIFEST_DIR"));
    let ir_src = std::fs::read_to_string(root.join("src/ir.rs")).expect("read src/ir.rs");
    let forbidden = [
        "svlang",
        "crate::frontend",
        "crate::backend",
        "crate::scheduler",
        "crate::session",
        "crate::trace",
        "crate::debug",
        "crate::query",
        "crate::mcp",
        "svrun_wavedb",
    ];
    for (idx, line) in ir_src.lines().enumerate() {
        let trimmed = line.trim_start();
        if trimmed.starts_with("//") {
            continue;
        }
        for pat in forbidden {
            assert!(
                !trimmed.contains(pat),
                "src/ir.rs:{} violates DAG boundary ({pat}): {trimmed}",
                idx + 1
            );
        }
    }
    assert!(ir_src.contains("use crate::value::"));
}

#[test]
fn t2_f02_01_syntax_error_returns_compile_error_and_cli_exit_3() {
    let bad_sv = "module bad(input logic a; endmodule\n";
    let err = simulate_with(&SimOptions::from_source("bad.sv", bad_sv, 10))
        .expect_err("expected compile error");
    assert!(matches!(err, SimError::Compile(_)));
    assert_eq!(err.code(), "E_COMPILE");
    assert_eq!(err.cli_exit_code(), exit_code::COMPILE);

    let ws = TempWorkspace::new("t2_f02_01");
    let bad_path = ws.write("bad.sv", bad_sv);
    let out = Command::new(env!("CARGO_BIN_EXE_svrun"))
        .args([bad_path.to_str().expect("utf8"), "--json"])
        .output()
        .expect("run bad sv");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::COMPILE)));
    let _ = assert_cli_error_json(
        &String::from_utf8(out.stdout).expect("utf8"),
        "E_COMPILE",
        exit_code::COMPILE,
    );
}

#[test]
fn t2_f02_02_missing_include_file_returns_compile_exit_3() {
    let ws = TempWorkspace::new("t2_f02_02");
    let p = ws.write(
        "miss.sv",
        "module miss;\n  `include \"missing.svh\"\nendmodule\n",
    );
    let opts = SimOptions::default().with_file(&p);
    let err = simulate_with(&opts).expect_err("missing include");
    assert_eq!(err.cli_exit_code(), exit_code::COMPILE);
    assert!(
        matches!(err, SimError::Compile(_)),
        "expected Compile error, got {err:?}"
    );
    assert!(
        err.to_string().contains("missing.svh"),
        "expected missing.svh in error diagnostic, got: {err}"
    );
}

#[test]
fn t2_f02_03_missing_top_module_returns_elaborate_exit_3() {
    let opts = SimOptions::from_source("top.sv", "module real_top; endmodule\n", 10)
        .with_top("missing_top");
    let err = simulate_with(&opts).expect_err("missing top");
    assert!(
        matches!(err, SimError::Elaborate(_) | SimError::Compile(_)),
        "expected Elaborate/Compile error, got {err:?}"
    );
    assert_eq!(err.cli_exit_code(), exit_code::COMPILE);

    let ws = TempWorkspace::new("t2_f02_03");
    let p = ws.write("real_top.sv", "module real_top; endmodule\n");
    let out = Command::new(env!("CARGO_BIN_EXE_svrun"))
        .args([p.to_str().expect("utf8"), "-s", "missing_top", "--json"])
        .output()
        .expect("cli missing top");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::COMPILE)));
    let err_json =
        JsonVal::parse(String::from_utf8(out.stdout).expect("utf8").trim()).expect("json");
    assert_eq!(
        err_json.get("schema").and_then(JsonVal::as_str),
        Some("svrun.error/1")
    );
}

#[test]
fn t2_f02_04_chained_macro_inside_macro_records_valid_loc_without_panic() {
    let src = r"`define M_INNER(dst, val) dst <= val;
`define M_OUTER(cond, dst, val) if (cond) begin `M_INNER(dst, val) end
module chained_macro;
  logic clk = 0;
  logic en = 1;
  logic [3:0] q = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    `M_OUTER(en, q, 4'hB)
  end
  initial #15 $finish;
endmodule
";
    let design = compile_single("chained.sv", src);
    let expanded: Vec<_> = design
        .stmt_table
        .iter()
        .filter(|m| m.loc.expansion.is_some())
        .collect();
    assert_ne!(expanded.len(), 0);
    for m in expanded {
        let (ef, el) = m.loc.expansion.expect("expansion");
        assert_eq!(design.file_path(ef), Some("chained.sv"));
        assert_eq!(el, 9);
        assert!(is_valid_file_line(&format!(
            "{}:{}",
            design.file_path(ef).unwrap_or(""),
            el
        )));
    }
}

#[test]
fn t2_f02_05_dag_boundary_svlang_isolated_to_frontend() {
    let root = Path::new(env!("CARGO_MANIFEST_DIR"));
    let src_dir = root.join("src");
    for entry in std::fs::read_dir(&src_dir).expect("read src") {
        let path = entry.expect("entry").path();
        if path.extension().and_then(|s| s.to_str()) != Some("rs") {
            continue;
        }
        let name = path.file_name().and_then(|s| s.to_str()).unwrap_or("");
        if matches!(name, "frontend.rs" | "lib.rs" | "main.rs") {
            continue;
        }
        let text = std::fs::read_to_string(&path).expect("read src file");
        for (idx, line) in text.lines().enumerate() {
            let trimmed = line.trim_start();
            if trimmed.starts_with("//") {
                continue;
            }
            assert!(
                !trimmed.contains("svlang"),
                "{name}:{} unexpectedly references svlang: {trimmed}",
                idx + 1
            );
        }
    }
}

#[test]
fn t2_f03_01_if_x_condition_evaluates_false_to_else_per_ieee_1800() {
    let src = r"module if_x_tb;
  logic cond = 1'bx;
  logic [3:0] y = 4'd0;
  always_comb begin
    if (cond) y = 4'hA;
    else y = 4'h5;
  end
  initial #5 $finish;
endmodule
";
    let design = compile_single("if_x.sv", src);
    let y_id = design.signal_by_path("if_x_tb.y").expect("y");
    let attrs = run_with_attribution(design, 10, BackendKind::CpuScalar);
    let y_attr = attrs.iter().find(|a| a.signal == y_id).expect("y attr");
    assert_eq!(y_attr.branches.len(), 1);
    assert_eq!(y_attr.branches[0].kind, BranchKind::If);
    assert!(!y_attr.branches[0].taken);
    assert!(y_attr.branches[0].evaluated.contains('x'));
}

#[test]
fn t2_f03_02_case_default_and_no_default_miss_attribution() {
    let src = r"module case_edge;
  logic [1:0] sel = 2'd3;
  logic [3:0] with_def = 4'd0;
  logic [3:0] no_def = 4'd2;
  logic [3:0] after_miss = 4'd0;
  always_comb begin
    case (sel)
      2'd0: with_def = 4'h1;
      default: with_def = 4'hE;
    endcase
  end
  initial begin
    #2 case (sel)
      2'd0: no_def = 4'h8;
      2'd1: no_def = 4'h9;
    endcase
    after_miss = 4'h4;
    #2 $finish;
  end
endmodule
";
    let design = compile_single("case_edge.sv", src);
    let wd_id = design.signal_by_path("case_edge.with_def").expect("wd");
    let nd_id = design.signal_by_path("case_edge.no_def").expect("nd");
    let am_id = design.signal_by_path("case_edge.after_miss").expect("am");
    let attrs = run_with_attribution(design, 10, BackendKind::CpuScalar);

    let wd_attr = attrs.iter().find(|a| a.signal == wd_id).expect("wd");
    assert_eq!(wd_attr.branches.len(), 1);
    assert_eq!(wd_attr.branches[0].kind, BranchKind::Case);
    assert_eq!(wd_attr.branches[0].condition, "default");
    assert!(wd_attr.branches[0].taken);

    assert!(
        !attrs.iter().any(|a| a.signal == nd_id),
        "no_def must not be written when all case arms miss without default"
    );
    let am_attr = attrs.iter().find(|a| a.signal == am_id).expect("am");
    assert!(
        am_attr.branches.is_empty(),
        "no spurious case arm may remain active after unmatched case"
    );
}

#[test]
fn t2_f03_03_zero_delay_delta_loop_aborts_cleanly_with_runtime_exit_1() {
    let loop_sv = r"module delta_loop;
  logic a = 1'b0;
  logic b = 1'b0;
  always_comb b = ~a;
  always_comb a = b;
endmodule
";
    let err = simulate_with(&SimOptions::from_source("loop.sv", loop_sv, 10))
        .expect_err("expected delta loop abort");
    assert!(matches!(err, SimError::Runtime(_)));
    assert_eq!(err.code(), "E_RUNTIME");
    assert_eq!(err.cli_exit_code(), exit_code::RUNTIME);
}

#[cfg(feature = "parallel")]
#[test]
fn t2_f03_04_parallel_1_vs_4_threads_vs_scalar_tristate_and_arrays_parity() {
    let src = r"module tri_arr;
  logic clk = 0;
  logic en0 = 0;
  logic en1 = 0;
  wire bus;
  logic [7:0] mem [0:3];
  logic [1:0] idx = 2'd0;
  logic [7:0] dout = 8'd0;
  always #5 clk = ~clk;
  assign bus = en0 ? 1'b0 : 1'bz;
  assign bus = en1 ? 1'b1 : 1'bz;
  initial begin
    mem[0] = 8'h11;
    mem[1] = 8'h22;
    mem[2] = 8'h33;
    mem[3] = 8'h44;
    #3 en0 = 1;
    #5 en1 = 1;
    #5 en0 = 0;
    #10 $finish;
  end
  always_ff @(posedge clk) begin
    idx <= idx + 2'd1;
    dout <= mem[idx];
  end
endmodule
";
    let run_backend = |b: BackendKind| -> (Vec<WriteAttribution>, Logic4, Logic4) {
        let mut opts = SimOptions::from_source("tri_arr.sv", src, 30).with_trace_index(true);
        opts.execution = ExecutionConfig {
            backend: b,
            ..ExecutionConfig::default()
        };
        let mut sim = Simulator::from_options(&opts).expect("compile");
        let _ = sim.run(30).expect("run");
        let bus_val = sim.read_signal_by_path("tri_arr.bus").expect("bus");
        let dout_val = sim.read_signal_by_path("tri_arr.dout").expect("dout");
        let attrs = run_with_attribution(compile_single("tri_arr.sv", src), 30, b);
        (attrs, bus_val, dout_val)
    };

    let s = run_backend(BackendKind::CpuScalar);
    let p1 = run_backend(BackendKind::CpuParallel { threads: Some(1) });
    let p4 = run_backend(BackendKind::CpuParallel { threads: Some(4) });
    assert_eq!(s, p1);
    assert_eq!(s, p4);
}

#[test]
fn t2_f03_05_gpu_backend_returns_unsupported_backend_exit_2() {
    let mut opts = SimOptions::from_source("g.sv", "module g; initial #1 $finish; endmodule\n", 5);
    opts.execution.backend = BackendKind::Gpu {
        device_index: Some(0),
        batch_size: 4,
    };
    let err = simulate_with(&opts).expect_err("gpu unsupported");
    assert!(matches!(err, SimError::UnsupportedBackend(_)));
    assert_eq!(err.code(), "E_UNSUPPORTED_BACKEND");
    assert_eq!(err.cli_exit_code(), exit_code::USAGE);
}

#[cfg(not(feature = "fst"))]
#[test]
fn t2_f04_04_cli_fst_rejected_without_fst_feature_exit_2() {
    let ws = TempWorkspace::new("t2_f04_04");
    let sv_path = ws.write("m.sv", "module m; initial #1 $finish; endmodule\n");
    let fst_path = ws.path("out.fst");
    let bin = env!("CARGO_BIN_EXE_svrun");

    let run_out = Command::new(bin)
        .args([
            sv_path.to_str().expect("utf8"),
            "--fst",
            fst_path.to_str().expect("utf8"),
            "--json",
        ])
        .output()
        .expect("run --fst");
    assert_eq!(run_out.status.code(), Some(i32::from(exit_code::USAGE)));
    let _ = assert_cli_error_json(
        &String::from_utf8(run_out.stdout).expect("utf8"),
        "E_INVALID_OPTION",
        exit_code::USAGE,
    );

    let insp_out = Command::new(bin)
        .args([
            "inspect",
            "--fst",
            fst_path.to_str().expect("utf8"),
            "--json",
        ])
        .output()
        .expect("inspect --fst");
    assert_eq!(insp_out.status.code(), Some(i32::from(exit_code::USAGE)));
    let _ = assert_cli_error_json(
        &String::from_utf8(insp_out.stdout).expect("utf8"),
        "E_INVALID_OPTION",
        exit_code::USAGE,
    );
}

#[test]
fn t2_f06_02_typoed_signal_returns_unknown_signal_with_did_you_mean() {
    let src = "module top;\n  logic [7:0] out_bus = 8'hAA;\n  initial #5 $finish;\nendmodule\n";
    let opts = SimOptions::from_source("typo.sv", src, 10).with_trace_index(true);
    let sim = Simulator::from_options(&opts).expect("compile");
    let err = sim.resolve_signal("top.out_bs").expect_err("typoed signal");
    assert_eq!(err.code(), "E_UNKNOWN_SIGNAL");
    assert_eq!(err.cli_exit_code(), exit_code::RUNTIME);
    assert!(
        err.did_you_mean().iter().any(|s| s == "top.out_bus"),
        "expected did_you_mean to suggest top.out_bus: {:?}",
        err.did_you_mean()
    );

    let ws = TempWorkspace::new("t2_f06_02");
    let sv_path = ws.write("typo.sv", src);
    let out = Command::new(env!("CARGO_BIN_EXE_svrun"))
        .args([
            "cone",
            sv_path.to_str().expect("utf8"),
            "--signal",
            "top.out_bs",
            "--what-if",
            "top.out_bs=8'd1",
            "--json",
        ])
        .output()
        .expect("cli cone typo");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::RUNTIME)));
    let j = assert_cli_error_json(
        &String::from_utf8(out.stdout).expect("utf8"),
        "E_UNKNOWN_SIGNAL",
        exit_code::RUNTIME,
    );
    let hints = j
        .get("did_you_mean")
        .and_then(JsonVal::as_arr)
        .expect("did_you_mean");
    assert!(hints.iter().any(|h| h.as_str() == Some("top.out_bus")));
}

#[test]
fn t2_f06_03_what_if_error_rollback_preserves_baseline_and_cli_vcd_rejects_what_if() {
    let src = r"module wi_err;
  logic clk = 0;
  logic bad_en = 0;
  logic osc = 0;
  logic [3:0] cnt = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 4'd1;
  always_comb begin
    if (bad_en) osc = ~osc;
    else osc = 1'b0;
  end
  initial #30 $finish;
endmodule
";
    let opts = SimOptions::from_source("wi_err.sv", src, 30).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(10).expect("run");

    let cnt_id = sim.resolve_signal("wi_err.cnt").expect("cnt");
    let bad_en_id = sim.resolve_signal("wi_err.bad_en").expect("bad_en");
    let pre_time = sim.status().time;
    let pre_cnt = sim.read_signal(cnt_id).expect("cnt");
    let pre_events = sim
        .trace_index()
        .query_window(&[], 0, u64::MAX, 1024)
        .total_matched;

    // Forcing bad_en=1 triggers a zero-delay combinational loop inside what_if!
    let err = sim
        .what_if(&[(bad_en_id, Logic4::from_u64(1, false, 1))], 10)
        .expect_err("expected delta loop error inside what_if");
    assert!(matches!(err, SimError::Runtime(_)));
    assert_eq!(sim.status().time, pre_time);
    assert_eq!(sim.read_signal(cnt_id).expect("cnt"), pre_cnt);
    assert_eq!(
        sim.trace_index()
            .query_window(&[], 0, u64::MAX, 1024)
            .total_matched,
        pre_events
    );
    assert!(!sim.status().under_ai);

    // CLI `cone --vcd ... --what-if ...` must fail with exit 2 (USAGE).
    let ws = TempWorkspace::new("t2_f06_03");
    let vcd = ws.write(
        "t.vcd",
        "$timescale 1ns $end\n$scope module m $end\n$var wire 1 ! a $end\n$upscope $end\n$enddefinitions $end\n#0\n0!\n",
    );
    let cli_out = Command::new(env!("CARGO_BIN_EXE_svrun"))
        .args([
            "cone",
            "--vcd",
            vcd.to_str().expect("utf8"),
            "--signal",
            "m.a",
            "--what-if",
            "m.a=1'b1",
            "--json",
        ])
        .output()
        .expect("cone vcd what-if");
    assert_eq!(cli_out.status.code(), Some(i32::from(exit_code::USAGE)));
    let _ = assert_cli_error_json(
        &String::from_utf8(cli_out.stdout).expect("utf8"),
        "E_INVALID_OPTION",
        exit_code::USAGE,
    );
}

#[test]
fn t2_f10_01_cli_invalid_flags_and_missing_diagnose_bin_exit_2() {
    let bin = env!("CARGO_BIN_EXE_svrun");
    let ws = TempWorkspace::new("t2_f10_01");

    let bogus = Command::new(bin)
        .args(["--bogus-flag", "--json"])
        .output()
        .expect("bogus");
    assert_eq!(bogus.status.code(), Some(i32::from(exit_code::USAGE)));
    let _ = assert_cli_error_json(
        &String::from_utf8(bogus.stdout).expect("utf8"),
        "E_INVALID_OPTION",
        exit_code::USAGE,
    );

    let no_in = Command::new(bin)
        .args(["--json"])
        .output()
        .expect("no input");
    assert_eq!(no_in.status.code(), Some(i32::from(exit_code::USAGE)));
    let _ = assert_cli_error_json(
        &String::from_utf8(no_in.stdout).expect("utf8"),
        "E_INVALID_OPTION",
        exit_code::USAGE,
    );

    // `svrun diagnose` with bogus SVRUN_AI_BIN -> exit 2, svrun.error/1
    let diag = Command::new(bin)
        .env("SVRUN_AI_BIN", ws.path("nonexistent_svrun_ai"))
        .args(["diagnose", "--json"])
        .output()
        .expect("diagnose missing");
    assert_eq!(diag.status.code(), Some(i32::from(exit_code::USAGE)));
    let _ = assert_cli_error_json(
        &String::from_utf8(diag.stdout).expect("utf8"),
        "E_INVALID_OPTION",
        exit_code::USAGE,
    );
}

#[test]
fn t2_f10_02_cli_strict_time_limit_exits_5() {
    let ws = TempWorkspace::new("t2_f10_02");
    let sv = ws.write(
        "forever_clk.sv",
        "module forever_clk;\n  logic clk = 0;\n  always #5 clk = ~clk;\nendmodule\n",
    );
    let out = Command::new(env!("CARGO_BIN_EXE_svrun"))
        .args([
            sv.to_str().expect("utf8"),
            "--max-time",
            "10",
            "--strict-time-limit",
            "--json",
        ])
        .output()
        .expect("strict time limit");
    assert_eq!(out.status.code(), Some(i32::from(exit_code::TIME_LIMIT)));
    let j = JsonVal::parse(String::from_utf8(out.stdout).expect("utf8").trim()).expect("json");
    assert_eq!(
        j.get("schema").and_then(JsonVal::as_str),
        Some("svrun.run/1")
    );
    assert_eq!(
        j.get("stop_reason").and_then(JsonVal::as_str),
        Some("time_limit")
    );
    assert_eq!(
        j.get("exit_code").and_then(JsonVal::as_u64),
        Some(u64::from(exit_code::TIME_LIMIT))
    );
}

#[test]
fn t2_f10_05_ui_unknown_decision_noop_and_not_mcp_rejection() {
    let mut ui = HeadlessUiBridge::new(Some("s_noop".to_string()));
    let r0 = ui.snapshot().revision;
    let s1 = ui.apply(UiCommand::ResolveDecision {
        decision_id: 999,
        option_id: "opt".to_string(),
        note: Some("ignored".to_string()),
    });
    assert_eq!(s1.decisions.len(), 0);
    assert_eq!(s1.revision, r0 + 1);

    let s2 = ui.apply(UiCommand::ProposeDecision {
        title: "Keep".to_string(),
        summary: "Test".to_string(),
        options: vec![DecisionOption {
            id: "a".to_string(),
            label: "A".to_string(),
            description: "Desc".to_string(),
        }],
    });
    assert_eq!(s2.decisions[0].status, DecisionStatus::Pending);
    let s3 = ui.apply(UiCommand::ResolveDecision {
        decision_id: 42,
        option_id: "a".to_string(),
        note: None,
    });
    assert_eq!(s3.decisions[0].status, DecisionStatus::Pending);
    assert_eq!(s3.revision, s2.revision + 1);

    #[cfg(not(feature = "mcp"))]
    {
        let out = Command::new(env!("CARGO_BIN_EXE_svrun"))
            .arg("mcp")
            .output()
            .expect("svrun mcp without feature");
        assert_eq!(out.status.code(), Some(i32::from(exit_code::USAGE)));
    }
}

// ===========================================================================
// TIER 3 — Cross-Feature Pairwise Combinations (8 tests)
// ===========================================================================

#[test]
fn t3_pw_01_multifile_incdir_macro_locs_preserved_in_sim_design() {
    let ws = TempWorkspace::new("t3_pw_01");
    let _hdr = ws.write(
        "inc/pw_macros.svh",
        "`define PIPE_STEP(cond, dst, src) if (cond) dst <= src;\n",
    );
    let stage = ws.write(
        "rtl/stage.sv",
        "`include \"pw_macros.svh\"\nmodule stage(input logic clk, input logic en, input logic [3:0] d, output logic [3:0] q);\n  always_ff @(posedge clk) begin\n    `PIPE_STEP(en, q, d)\n  end\nendmodule\n",
    );
    let top = ws.write(
        "rtl/top.sv",
        "module top;\n  logic clk = 0;\n  logic en = 1;\n  logic [3:0] d = 4'hA;\n  logic [3:0] q;\n  always #5 clk = ~clk;\n  stage u_stg(.clk(clk), .en(en), .d(d), .q(q));\n  initial #20 $finish;\nendmodule\n",
    );

    let inputs = FrontendInputs {
        files: vec![stage, top],
        include_dirs: vec![ws.path("inc")],
        tops: vec!["top".to_string()],
        ..FrontendInputs::default()
    };
    let design = compile_to_ir(&inputs).expect("compile");
    assert!(design.files.iter().any(|f| f.ends_with("stage.sv")));
    assert!(design.files.iter().any(|f| f.ends_with("top.sv")));
    assert!(design
        .stmt_table
        .iter()
        .any(|m| m.loc.expansion.is_some_and(|(f, l)| {
            design.file_path(f).is_some_and(|p| p.ends_with("stage.sv")) && l == 4
        })));
}

#[test]
fn t3_pw_02_multifile_branch_write_attribution_resolves_file_line_and_taken() {
    let ws = TempWorkspace::new("t3_pw_02");
    let sub = ws.write(
        "sub.sv",
        "module sub(input logic sel, input logic [1:0] m, input logic [3:0] a, output logic [3:0] y, output logic [3:0] z);\n  assign z = sel ? a : 4'h0;\n  always_comb begin\n    if (sel) begin\n      case (m)\n        2'd1: y = a + 4'd1;\n        default: y = 4'hF;\n      endcase\n    end else begin\n      y = 4'h2;\n    end\n  end\nendmodule\n",
    );
    let top = ws.write(
        "top.sv",
        "module top;\n  logic sel = 1'b1;\n  logic [1:0] m = 2'd1;\n  logic [3:0] a = 4'h5;\n  logic [3:0] y;\n  logic [3:0] z;\n  sub u0(.sel(sel), .m(m), .a(a), .y(y), .z(z));\n  initial #10 $finish;\nendmodule\n",
    );
    let inputs = FrontendInputs {
        files: vec![sub, top],
        tops: vec!["top".to_string()],
        ..FrontendInputs::default()
    };
    let design = compile_to_ir(&inputs).expect("compile");
    let y_id = design.signal_by_path("top.u0.y").expect("y");
    let z_id = design.signal_by_path("top.u0.z").expect("z");
    let attrs = run_with_attribution(design.clone(), 15, BackendKind::CpuScalar);

    let ya = attrs.iter().find(|a| a.signal == y_id).expect("y attr");
    let loc = ya.loc.expect("loc");
    assert!(design
        .file_path(loc.file)
        .is_some_and(|p| p.ends_with("sub.sv")));
    assert_eq!(loc.line, 6);
    assert_eq!(ya.branches.len(), 2);
    assert_eq!(ya.branches[0].kind, BranchKind::If);
    assert!(ya.branches[0].taken);
    assert_eq!(ya.branches[1].kind, BranchKind::Case);
    assert!(ya.branches[1].taken);

    let za = attrs.iter().find(|a| a.signal == z_id).expect("z attr");
    assert_eq!(za.branches[0].kind, BranchKind::Ternary);
    assert!(za.branches[0].taken);
}

#[test]
fn t3_pw_03_simulator_four_state_vcd_loaded_into_wavedb_preserves_xz() {
    let ws = TempWorkspace::new("t3_pw_03");
    let vcd_path = ws.path("four_state.vcd");
    let src = r"module xz_sim;
  logic clk = 0;
  logic [3:0] vec_x = 4'b10x0;
  wire tri_z;
  assign tri_z = clk ? 1'b1 : 1'bz;
  always #5 clk = ~clk;
  initial #15 $finish;
endmodule
";
    let opts = SimOptions::from_source("xz_sim.sv", src, 15)
        .with_vcd(&vcd_path)
        .with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run(15).expect("run");

    let vcd_db = svrun::svrun_wavedb::WaveDb::from_vcd_file(&vcd_path).expect("load vcd");
    let live_db = sim.wavedb();
    for t in [0u64, 5, 10, 15] {
        let v_live = live_db.value_at(live_db.signal_id("xz_sim.tri_z").expect("id"), t);
        let v_vcd = vcd_db.value_at(vcd_db.signal_id("xz_sim.tri_z").expect("id"), t);
        assert_eq!(v_live, v_vcd, "tri_z mismatch at t={t}");

        let x_live = live_db.value_at(live_db.signal_id("xz_sim.vec_x").expect("id"), t);
        let x_vcd = vcd_db.value_at(vcd_db.signal_id("xz_sim.vec_x").expect("id"), t);
        assert_eq!(x_live, x_vcd, "vec_x mismatch at t={t}");
        assert!(x_vcd.expect("val").has_x());
    }
}

#[cfg(feature = "fst")]
#[test]
fn t3_pw_04_fst_inspect_state_and_query_wave_window_match_vcd() {
    let ws = TempWorkspace::new("t3_pw_04");
    let sv_src = r"module fst_pw;
  logic clk = 0;
  logic valid = 0;
  logic ready = 1;
  logic [1:0] fsm = 2'd0;
  logic [3:0] tri_bus = 4'b10xz;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (fsm == 2'd0) begin
      fsm <= 2'd1;
      valid <= 1;
      ready <= 0;
    end else if (fsm == 2'd1) begin
      fsm <= 2'd1;
    end
  end
  initial #60 $finish;
endmodule
";
    let sv_path = ws.write("fst_pw.sv", sv_src);
    let vcd_path = ws.path("pw.vcd");
    let fst_path = ws.path("pw.fst");
    let bin = env!("CARGO_BIN_EXE_svrun");

    let r1 = Command::new(bin)
        .args([
            sv_path.to_str().expect("utf8"),
            "--vcd",
            vcd_path.to_str().expect("utf8"),
        ])
        .output()
        .expect("vcd run");
    assert_eq!(r1.status.code(), Some(i32::from(exit_code::OK)));

    let r2 = Command::new(bin)
        .args([
            sv_path.to_str().expect("utf8"),
            "--fst",
            fst_path.to_str().expect("utf8"),
        ])
        .output()
        .expect("fst run");
    assert_eq!(r2.status.code(), Some(i32::from(exit_code::OK)));

    let vcd_db = WaveDb::from_vcd_file(&vcd_path).expect("load vcd");
    let fst_db = WaveDb::from_fst_file(&fst_path).expect("load fst");

    let vcd_insp = vcd_db.inspect_state("fst_pw.*", 50, 32);
    let fst_insp = fst_db.inspect_state("fst_pw.*", 50, 32);
    let _ = assert_evidence_packet_bounds(
        &fst_insp,
        EvidenceKind::InspectState,
        None,
        1800,
        Some(false),
    );
    assert_eq!(vcd_insp.to_json(), fst_insp.to_json());

    let mut fsm_names = BTreeMap::new();
    fsm_names.insert("2'd0".to_string(), "IDLE".to_string());
    fsm_names.insert("2'd1".to_string(), "STALL".to_string());
    let win_opts = WindowQueryOptions {
        clock_signal: Some("fst_pw.clk".to_string()),
        stall_min_cycles: 3,
        fsm_signals: vec![FsmSpec {
            signal: "fst_pw.fsm".to_string(),
            state_names: fsm_names,
        }],
        ..WindowQueryOptions::default()
    };
    let sigs = vec![
        "fst_pw.clk".to_string(),
        "fst_pw.valid".to_string(),
        "fst_pw.ready".to_string(),
        "fst_pw.fsm".to_string(),
    ];
    let vcd_win = vcd_db.query_wave_window(&sigs, 0, 60, &win_opts);
    let fst_win = fst_db.query_wave_window(&sigs, 0, 60, &win_opts);
    let _ = assert_evidence_packet_bounds(
        &fst_win,
        EvidenceKind::QueryWaveWindow,
        None,
        1800,
        Some(false),
    );
    assert_eq!(vcd_win.to_json(), fst_win.to_json());
}

#[test]
fn t3_pw_05_active_driver_cone_with_what_if_preserves_baseline_and_trace_index() {
    let src = r"module cone_wi;
  logic clk = 0;
  logic gate_en = 0;
  logic [7:0] d = 8'h3C;
  logic [7:0] q = 8'd0;
  logic [7:0] y;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (gate_en) q <= d;
    else q <= 8'd0;
  end
  assign y = q;
  initial #30 $finish;
endmodule
";
    let opts = SimOptions::from_source("rtl/cone_wi.sv", src, 30).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(15).expect("run");

    let gate_id = sim.resolve_signal("cone_wi.gate_en").expect("gate_en");
    let y_id = sim.resolve_signal("cone_wi.y").expect("y");
    let pre_time = sim.status().time;
    let pre_y = sim.read_signal(y_id).expect("y");
    let pre_trace_len = sim
        .trace_index()
        .query_window(&[], 0, u64::MAX, 1024)
        .total_matched;

    let pkt = sim
        .active_driver_cone_with_what_if(
            "cone_wi.y",
            Some(15),
            6,
            &[(gate_id, Logic4::from_u64(1, false, 1))],
            10,
        )
        .expect("cone_with_what_if");
    let _ = assert_evidence_packet_bounds(&pkt, EvidenceKind::ActiveDriverCone, None, 1800, None);

    assert_eq!(sim.status().time, pre_time);
    assert_eq!(sim.read_signal(y_id).expect("y"), pre_y);
    assert_eq!(
        sim.trace_index()
            .query_window(&[], 0, u64::MAX, 1024)
            .total_matched,
        pre_trace_len
    );

    if let EvidencePayload::ActiveDriverCone(p) = &pkt.payload {
        assert!(p.chain.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.starts_with("rtl/cone_wi.sv:"))));
        let wi = p.what_if.as_ref().expect("what_if summary");
        assert!(wi.under_ai);
        assert!(wi
            .changed_signals
            .iter()
            .any(|d| d.path == "cone_wi.y" && d.after == "8'b00111100"));
    } else {
        panic!("expected ActiveDriverCone");
    }
}

#[test]
fn t3_pw_06_macro_incdir_oob_read_find_x_origin_across_3_flops() {
    let ws = TempWorkspace::new("t3_pw_06");
    let _hdr = ws.write(
        "inc/lut_mac.svh",
        "`define READ_LUT(dst, tbl, i) dst <= tbl[i];\n",
    );
    let rtl = ws.write(
        "rtl/oob3.sv",
        "`include \"lut_mac.svh\"\nmodule oob3;\n  logic clk = 0;\n  logic [7:0] lut [0:3];\n  logic [2:0] idx = 3'd1;\n  logic [7:0] s1 = 8'd0;\n  logic [7:0] s2 = 8'd0;\n  logic [7:0] s3 = 8'd0;\n  always #5 clk = ~clk;\n  initial begin\n    lut[0] = 8'h10; lut[1] = 8'h20; lut[2] = 8'h30; lut[3] = 8'h40;\n    #12 idx = 3'd6;\n    #40 $finish;\n  end\n  always_ff @(posedge clk) begin\n    `READ_LUT(s1, lut, idx)\n    s2 <= s1;\n    s3 <= s2;\n  end\nendmodule\n",
    );
    let mut opts = SimOptions::default().with_file(&rtl).with_trace_index(true);
    opts.frontend.include_dirs.push(ws.path("inc"));
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(40).expect("run");

    let pkt = sim.find_x_origin("oob3.s3", Some(40));
    let _ = assert_evidence_packet_bounds(&pkt, EvidenceKind::FindXOrigin, None, 1800, None);
    if let EvidencePayload::FindXOrigin(p) = &pkt.payload {
        assert!(p.found);
        assert_eq!(p.origin_signal.as_deref(), Some("oob3.s1"));
        assert_eq!(p.origin_time, Some(15));
        assert_eq!(p.injection_kind.as_deref(), Some("x_index"));
        assert!(p
            .origin_loc
            .as_deref()
            .is_some_and(|l| l.contains("oob3.sv:") || l.contains("lut_mac.svh:")));
        assert!(p.chain.len() >= 3);
    } else {
        panic!("expected FindXOrigin");
    }
}

#[test]
fn t3_pw_08_query_wave_window_stall_syncs_headless_ui_bridge() {
    let src = r"module ui_stall;
  logic clk = 0;
  logic valid = 0;
  logic ready = 1;
  always #5 clk = ~clk;
  initial begin
    #10 valid = 1; ready = 0;
    #50 ready = 1;
    #10 $finish;
  end
endmodule
";
    let opts = SimOptions::from_source("ui_stall.sv", src, 70).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(70).expect("run");

    let win_opts = WindowQueryOptions {
        clock_signal: Some("ui_stall.clk".to_string()),
        stall_min_cycles: 4,
        ..WindowQueryOptions::default()
    };
    let pkt = sim.query_wave_window(
        &["ui_stall.clk".to_string(), "ui_stall.ready".to_string()],
        0,
        Some(70),
        &win_opts,
    );
    let _ = assert_evidence_packet_bounds(&pkt, EvidenceKind::QueryWaveWindow, None, 1800, None);

    let mut ui = HeadlessUiBridge::new(Some("pw08".to_string()));
    let r0 = ui.snapshot().revision;
    let state = sim.sync_ui_evidence(&mut ui, &pkt);
    assert_eq!(state.active_panel, "waveform");
    assert_eq!(state.viewport.t_start, 0);
    assert_eq!(state.viewport.t_end, 70);
    assert_ne!(state.annotations.len(), 0);
    assert_eq!(state.annotations[0].severity, AnnotationSeverity::Warning);
    assert_eq!(
        state.annotations[0].time,
        state.viewport.cursor_primary.expect("cursor")
    );
    assert!(state.revision > r0);
}

#[cfg(feature = "parallel")]
#[test]
fn t3_pw_12_scalar_vs_parallel_diff_traces_against_sc_ref_byte_identical() {
    let rtl_src = r"module rtl_sc_cmp;
  logic clk = 0;
  logic [7:0] uninit_seed;
  logic [7:0] data_bus = 8'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (clk) data_bus <= uninit_seed;
  end
  initial #20 $finish;
endmodule
";
    let ref_db = WaveDb::from_vcd_str(
        "$timescale 1ns $end\n$scope module sc_ref $end\n$var reg 8 ! data_bus $end\n$upscope $end\n$enddefinitions $end\n#0\nb00000000 !\n#20\nb00000000 !\n",
    )
    .expect("ref vcd");

    let run_diff = |backend: BackendKind| -> String {
        let mut opts = SimOptions::from_source("rtl/cmp.sv", rtl_src, 20).with_trace_index(true);
        opts.execution = ExecutionConfig {
            backend,
            ..ExecutionConfig::default()
        };
        let mut sim = Simulator::from_options(&opts).expect("compile");
        let _ = sim.run_until(20).expect("run");
        let pkt = sim.diff_traces(
            &ref_db,
            &TraceMapping {
                ports: vec![PortMapping {
                    ref_signal: "sc_ref.data_bus".to_string(),
                    dut_signal: "rtl_sc_cmp.data_bus".to_string(),
                    is_two_state_ref: true,
                    ignore_x_on_ref: false,
                }],
                auto_match_by_name: false,
                t_start: 0,
                t_end: Some(20),
                ..TraceMapping::default()
            },
        );
        let _ = assert_evidence_packet_bounds(&pkt, EvidenceKind::DiffTraces, None, 1800, None);
        if let EvidencePayload::DiffTraces(p) = &pkt.payload {
            assert!(!p.equivalent);
            assert_eq!(p.t_div, Some(5));
            assert_ne!(p.x_guard_violations.len(), 0);
        } else {
            panic!("expected DiffTraces");
        }
        pkt.to_json()
    };

    let scalar_json = run_diff(BackendKind::CpuScalar);
    let parallel_json = run_diff(BackendKind::CpuParallel { threads: Some(4) });
    assert_eq!(scalar_json, parallel_json);
}

// ===========================================================================
// TIER 4 — Real-World Application Workloads (3 tests)
// ===========================================================================

#[test]
fn t4_app_01_axi_valid_ready_stall_debug_end_to_end() {
    let src = r"module axi_pipe_stall;
  logic clk = 0;
  logic rst_n = 1;
  logic force_recover = 0;
  logic [1:0] state = 2'd0; // 0:IDLE, 1:ADDR, 2:DATA, 3:WAIT_READY
  logic [2:0] burst_cnt = 3'd0;
  logic valid = 0;
  logic ready = 1;
  logic [7:0] s1 = 8'd0;
  logic [7:0] s2 = 8'd0;
  logic [7:0] s3 = 8'd0;
  logic [7:0] s4 = 8'd0;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    if (!rst_n || force_recover) begin
      state <= 2'd0;
      valid <= 1'b0;
      ready <= 1'b1;
      burst_cnt <= 3'd0;
    end else begin
      case (state)
        2'd0: begin
          state <= 2'd1;
          valid <= 1'b1;
          ready <= 1'b1;
        end
        2'd1: begin
          state <= 2'd2;
          burst_cnt <= burst_cnt + 3'd1;
        end
        2'd2: begin
          if (burst_cnt >= 3'd2) begin
            state <= 2'd3; // Bug: enters WAIT_READY and drops ready with no exit path
            ready <= 1'b0;
          end else begin
            state <= 2'd0;
          end
        end
        2'd3: begin
          state <= 2'd3;
          ready <= 1'b0;
          valid <= 1'b1;
        end
      endcase
    end
    s1 <= s1 + 8'd1;
    s2 <= s1;
    s3 <= s2;
    s4 <= s3;
  end

  initial #150 $finish;
endmodule
";
    let opts = SimOptions::from_source("rtl/axi_pipe.sv", src, 150).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(120).expect("run");

    // 1. query_wave_window detects >= 4-cycle stall on ready == 0.
    let win_opts = WindowQueryOptions {
        clock_signal: Some("axi_pipe_stall.clk".to_string()),
        stall_min_cycles: 4,
        ..WindowQueryOptions::default()
    };
    let win_pkt = sim.query_wave_window(
        &[
            "axi_pipe_stall.clk".to_string(),
            "axi_pipe_stall.valid".to_string(),
            "axi_pipe_stall.ready".to_string(),
            "axi_pipe_stall.state".to_string(),
        ],
        0,
        Some(120),
        &win_opts,
    );
    let _ =
        assert_evidence_packet_bounds(&win_pkt, EvidenceKind::QueryWaveWindow, None, 2000, None);
    if let EvidencePayload::QueryWaveWindow(p) = &win_pkt.payload {
        assert!(
            p.stall_intervals
                .iter()
                .any(|s| s.signal == "axi_pipe_stall.ready" && s.cycles >= 4),
            "expected ready stall >= 4 cycles: {:?}",
            p.stall_intervals
        );
    } else {
        panic!("expected QueryWaveWindow");
    }

    // 2. inspect_state confirms FSM stuck in WAIT_READY (2'd3).
    let insp_pkt = sim.inspect_state("axi_pipe_stall.*", Some(120), 32);
    let _ = assert_evidence_packet_bounds(&insp_pkt, EvidenceKind::InspectState, None, 2000, None);
    if let EvidencePayload::InspectState(p) = &insp_pkt.payload {
        let st = p
            .signals
            .iter()
            .find(|s| s.path == "axi_pipe_stall.state")
            .expect("state");
        assert_eq!(st.value, "2'b11");
    } else {
        panic!("expected InspectState");
    }

    // 3. active_driver_cone + what_if confirms recovery without tainting baseline.
    let rec_id = sim
        .resolve_signal("axi_pipe_stall.force_recover")
        .expect("force_recover");
    let ready_id = sim.resolve_signal("axi_pipe_stall.ready").expect("ready");
    let base_ready = sim.read_signal(ready_id).expect("ready");
    assert_eq!(base_ready.to_u64(), Some(0));

    let cone_pkt = sim
        .active_driver_cone_with_what_if(
            "axi_pipe_stall.ready",
            Some(120),
            6,
            &[(rec_id, Logic4::from_u64(1, false, 1))],
            10,
        )
        .expect("cone_with_what_if");
    let _ =
        assert_evidence_packet_bounds(&cone_pkt, EvidenceKind::ActiveDriverCone, None, 2000, None);
    assert_eq!(sim.read_signal(ready_id).expect("ready"), base_ready);

    if let EvidencePayload::ActiveDriverCone(p) = &cone_pkt.payload {
        assert!(p.chain.iter().any(|n| n
            .loc
            .as_deref()
            .is_some_and(|l| l.starts_with("rtl/axi_pipe.sv:"))));
        let wi = p.what_if.as_ref().expect("what_if");
        assert!(wi
            .changed_signals
            .iter()
            .any(|d| d.path == "axi_pipe_stall.ready" && d.after == "1'b1"));
    } else {
        panic!("expected ActiveDriverCone");
    }

    // 4. UiBridge zooms to stall window.
    let mut ui = HeadlessUiBridge::new(Some("app01".to_string()));
    let ui_state = sim.sync_ui_evidence(&mut ui, &win_pkt);
    assert_eq!(ui_state.active_panel, "waveform");
    assert_ne!(ui_state.annotations.len(), 0);
    assert!(ui_state.viewport.cursor_primary.is_some());
    let _ = JsonVal::parse(&ui_state.to_json()).expect("valid ui_state JSON");
}

#[test]
fn t4_app_02_multicycle_x_origin_across_incdir_macros_and_oob_array() {
    let ws = TempWorkspace::new("t4_app_02");
    let _hdr = ws.write(
        "inc/x_macros.svh",
        "`define LUT_SAMPLE(dst, table_arr, ptr) dst <= table_arr[ptr];\n",
    );
    let rtl = ws.write(
        "rtl/x_pipe.sv",
        "`include \"x_macros.svh\"\nmodule x_pipe;\n  logic clk = 0;\n  logic [7:0] lut [0:3];\n  logic [2:0] cyc = 3'd0;\n  logic [2:0] idx = 3'd0;\n  logic [7:0] stg1 = 8'd0;\n  logic [7:0] stg2 = 8'd0;\n  logic [7:0] out_data = 8'd0;\n  always #5 clk = ~clk;\n  initial begin\n    lut[0] = 8'hA0; lut[1] = 8'hA1; lut[2] = 8'hA2; lut[3] = 8'hA3;\n    #70 $finish;\n  end\n  always_ff @(posedge clk) begin\n    cyc <= cyc + 3'd1;\n    idx <= (cyc >= 3'd3) ? 3'd5 : 3'd1;\n    `LUT_SAMPLE(stg1, lut, idx)\n    stg2 <= stg1;\n    out_data <= stg2;\n  end\nendmodule\n",
    );

    let mut opts = SimOptions::default().with_file(&rtl).with_trace_index(true);
    opts.frontend.include_dirs.push(ws.path("inc"));
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(70).expect("run");

    let pkt = sim.find_x_origin("x_pipe.out_data", Some(70));
    let _ = assert_evidence_packet_bounds(&pkt, EvidenceKind::FindXOrigin, None, 2000, None);
    if let EvidencePayload::FindXOrigin(p) = &pkt.payload {
        assert!(p.found);
        assert_eq!(p.origin_signal.as_deref(), Some("x_pipe.stg1"));
        assert_eq!(p.injection_kind.as_deref(), Some("x_index"));
        assert_eq!(
            p.origin_time,
            Some(45),
            "expected exact origin_time Some(45), got {:?}",
            p.origin_time
        );
        assert!(
            p.origin_loc
                .as_deref()
                .is_some_and(|l| l.ends_with("rtl/x_pipe.sv:18")),
            "expected exact origin_loc ending with rtl/x_pipe.sv:18, got {:?}",
            p.origin_loc
        );
        assert!(
            p.chain.len() >= 3,
            "expected 3-flop X propagation chain, got {}",
            p.chain.len()
        );
        // Verify the call-site macro expansion loc exists in SimDesign stmt_table too.
        assert!(sim
            .design()
            .stmt_table
            .iter()
            .any(|m| m.loc.expansion.is_some_and(|(f, l)| {
                sim.design()
                    .file_path(f)
                    .is_some_and(|path| path.ends_with("x_pipe.sv"))
                    && l == 18
            })));
    } else {
        panic!("expected FindXOrigin");
    }
}

#[cfg(all(feature = "parallel", feature = "fst"))]
#[test]
fn t4_app_05_large_500_plus_signal_fst_parallel_token_budget_parity() {
    use std::fmt::Write;
    let ws = TempWorkspace::new("t4_app_05");
    let mut src = String::from("module big_512;\n  logic clk = 0;\n  always #5 clk = ~clk;\n");
    for i in 0..260 {
        let _ = writeln!(src, "  logic [7:0] r_{i:03} = 8'd{};", i % 251);
        let _ = writeln!(src, "  logic [7:0] w_{i:03};");
        let _ = writeln!(src, "  assign w_{i:03} = r_{i:03} ^ 8'h5A;");
    }
    src.push_str("  always_ff @(posedge clk) begin\n");
    for i in 0..260 {
        let _ = writeln!(src, "    r_{i:03} <= r_{i:03} + 8'd1;");
    }
    src.push_str("  end\n  initial #40 $finish;\nendmodule\n");

    let scalar_fst = ws.path("scalar.fst");
    let parallel_fst = ws.path("parallel.fst");

    let run_fst = |backend: BackendKind, fst_path: &Path| {
        let mut opts = SimOptions::from_source("rtl/big_512.sv", &src, 40).with_fst(fst_path);
        opts.execution = ExecutionConfig {
            backend,
            ..ExecutionConfig::default()
        };
        let out = simulate_with(&opts).expect("simulate big_512");
        assert_eq!(out.stop_reason, StopReason::Finished);
        assert!(out.stats.signal_count > 500);
    };

    run_fst(BackendKind::CpuScalar, &scalar_fst);
    run_fst(BackendKind::CpuParallel { threads: Some(4) }, &parallel_fst);

    let db_s = WaveDb::from_fst_file(&scalar_fst).expect("load scalar fst");
    let db_p = WaveDb::from_fst_file(&parallel_fst).expect("load parallel fst");
    assert!(db_s.signal_count() > 500);
    assert_eq!(db_s.signal_count(), db_p.signal_count());

    let insp_s = db_s.inspect_state("big_512.*", 40, 600);
    let insp_p = db_p.inspect_state("big_512.*", 40, 600);
    assert_eq!(insp_s.to_json(), insp_p.to_json());
    let _ = assert_evidence_packet_bounds(
        &insp_s,
        EvidenceKind::InspectState,
        Some(500),
        2000,
        Some(true),
    );

    let sigs: Vec<String> = db_s
        .signals()
        .iter()
        .take(520)
        .map(|s| s.full_path.clone())
        .collect();
    let win_opts = WindowQueryOptions {
        max_signals: 520,
        max_tokens: 1800,
        clock_signal: Some("big_512.clk".to_string()),
        ..WindowQueryOptions::default()
    };
    let win_s = db_s.query_wave_window(&sigs, 0, 40, &win_opts);
    let win_p = db_p.query_wave_window(&sigs, 0, 40, &win_opts);
    assert_eq!(win_s.to_json(), win_p.to_json());
    let _ = assert_evidence_packet_bounds(
        &win_s,
        EvidenceKind::QueryWaveWindow,
        Some(500),
        2000,
        Some(true),
    );

    // Also verify diff_traces between scalar & parallel FSTs reports exact equivalence!
    let diff = diff_traces(
        &db_s,
        &db_p,
        &TraceMapping {
            auto_match_by_name: true,
            t_start: 0,
            t_end: Some(40),
            ..TraceMapping::default()
        },
    );
    let _ = assert_evidence_packet_bounds(&diff, EvidenceKind::DiffTraces, None, 2000, None);
    if let EvidencePayload::DiffTraces(p) = &diff.payload {
        assert!(p.equivalent);
        assert_eq!(p.t_div, None);
    } else {
        panic!("expected DiffTraces");
    }
}

// ============================================================================
// Tier 5 — Adversarial Corner-Case Regression Tests (Bugs 1, 3, 5)
// ============================================================================

#[test]
fn t5_bug1_same_delta_sequential_overwrite_blames_final_x_stmt() {
    let sv = r"
module double_write;
  logic clk = 0;
  logic [7:0] lut [0:3];
  logic [2:0] idx = 3'd5;
  logic [7:0] q = 8'h00;
  always #5 clk = ~clk;
  initial begin
    lut[0] = 8'hA0; lut[1] = 8'hA1; lut[2] = 8'hA2; lut[3] = 8'hA3;
    #20 $finish;
  end
  always_ff @(posedge clk) begin
    q = 8'h11;
    q = lut[idx];
  end
endmodule
";
    let opts = SimOptions::from_source("double_write.sv", sv, 20).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile double_write");
    let _ = sim.run_until(20).expect("run double_write");

    let pkt = sim.find_x_origin("double_write.q", Some(10));
    let _ = assert_evidence_packet_bounds(&pkt, EvidenceKind::FindXOrigin, None, 2000, None);
    if let EvidencePayload::FindXOrigin(p) = &pkt.payload {
        assert!(p.found);
        assert_eq!(p.origin_signal.as_deref(), Some("double_write.q"));
        assert_eq!(p.origin_time, Some(5));
        assert_eq!(p.origin_delta, Some(0));
        assert_eq!(p.injection_kind.as_deref(), Some("x_index"));
        assert_eq!(
            p.origin_loc.as_deref(),
            Some("double_write.sv:14"),
            "expected final X-injecting line 14, got {:?}",
            p.origin_loc
        );
    } else {
        panic!("expected FindXOrigin");
    }

    // Also verify MemoryTraceSink + build_wavedb path produces identical JSON.
    let design = compile_single("double_write.sv", sv);
    let plan = PartitionPlan::build(&design);
    let exec = build_backend_for(BackendKind::CpuScalar);
    let mut mem_sink = MemoryTraceSink::with_attribution(true);
    let mut kernel = Kernel::new(design.clone(), plan, exec, true);
    let _ = kernel.run_until(20, &mut mem_sink).expect("kernel run");
    let built_db = svrun::query::build_wavedb(
        &design,
        &mem_sink.events,
        &mem_sink.attributions,
        mem_sink.end_time,
    );
    let built_pkt = built_db.find_x_origin("double_write.q", 10);
    assert_eq!(built_pkt.to_json(), pkt.to_json());

    #[cfg(feature = "parallel")]
    {
        let mut par_opts = opts;
        par_opts.execution = ExecutionConfig {
            backend: BackendKind::CpuParallel { threads: Some(4) },
            ..ExecutionConfig::default()
        };
        let mut par_sim = Simulator::from_options(&par_opts).expect("compile parallel");
        let _ = par_sim.run_until(20).expect("run parallel");
        let par_pkt = par_sim.find_x_origin("double_write.q", Some(10));
        assert_eq!(par_pkt.to_json(), pkt.to_json());
    }
}

#[cfg(feature = "fst")]
#[test]
fn t5_bug3_live_vs_fst_byte_signed_parity() {
    let sv = r"
module byte_parity;
  byte signed_b = -8'sd1;
  bit [7:0] unsigned_b = 8'hff;
  initial #10 $finish;
endmodule
";
    let ws = TempWorkspace::new("t5_bug3_fst_parity");
    let rtl = ws.write("byte_parity.sv", sv);
    let fst_path = ws.path("byte_parity.fst");

    let opts = SimOptions::default()
        .with_file(&rtl)
        .with_fst(&fst_path)
        .with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile");
    let _ = sim.run_until(10).expect("run");

    let live_signed = sim
        .design()
        .signals
        .iter()
        .find(|s| s.full_path == "byte_parity.signed_b")
        .expect("live signed_b");
    let live_unsigned = sim
        .design()
        .signals
        .iter()
        .find(|s| s.full_path == "byte_parity.unsigned_b")
        .expect("live unsigned_b");
    assert!(live_signed.signed);
    assert!(!live_signed.four_state);
    assert!(!live_unsigned.signed);
    assert!(!live_unsigned.four_state);

    let fst_db = WaveDb::from_fst_file(&fst_path).expect("load FST");
    let fst_signed = fst_db
        .signal_meta(fst_db.signal_id("byte_parity.signed_b").unwrap())
        .unwrap();
    let fst_unsigned = fst_db
        .signal_meta(fst_db.signal_id("byte_parity.unsigned_b").unwrap())
        .unwrap();
    assert_eq!(fst_signed.signed, live_signed.signed);
    assert_eq!(fst_signed.four_state, live_signed.four_state);
    assert_eq!(fst_unsigned.signed, live_unsigned.signed);
    assert_eq!(fst_unsigned.four_state, live_unsigned.four_state);
}

#[test]
fn t5_bug5_cli_diff_traces_rejects_empty_port_sides() {
    let ws = TempWorkspace::new("t5_bug5_cli_port");
    let vcd = ws.write(
        "a.vcd",
        "$timescale 1ns $end\n$scope module top $end\n$var logic 1 ! a $end\n$upscope $end\n$enddefinitions $end\n#0\n0!\n",
    );
    let vcd_s = vcd.to_str().expect("utf8");

    for bad_port in ["=top.a", "top.a=", " = "] {
        let out = Command::new(env!("CARGO_BIN_EXE_svrun"))
            .args([
                "diff-traces",
                "--ref-vcd",
                vcd_s,
                "--dut-vcd",
                vcd_s,
                "--port",
                bad_port,
                "--json",
            ])
            .output()
            .expect("run svrun diff-traces");
        assert_eq!(
            out.status.code(),
            Some(i32::from(exit_code::USAGE)),
            "expected usage exit code 2 for --port '{bad_port}', stderr={}",
            String::from_utf8_lossy(&out.stderr)
        );
        let stdout = String::from_utf8(out.stdout).expect("utf8 stdout");
        let _ = assert_cli_error_json(&stdout, "E_INVALID_OPTION", exit_code::USAGE);
    }
}

#[test]
fn t5_bug1_nba_loop_with_x_and_trailing_override_preserves_final_value_and_parity() {
    let sv = r"
module nba_loop;
  logic clk = 0;
  logic [7:0] lut [0:1];
  logic [7:0] q = 8'h00;
  always #5 clk = ~clk;
  initial begin
    lut[0] = 8'h11; lut[1] = 8'hxx;
    #20 $finish;
  end
  always_ff @(posedge clk) begin
    for (int i = 0; i < 2; i = i + 1) q <= lut[i];
    q <= 8'h55;
  end
endmodule
";
    let opts = SimOptions::from_source("nba_loop.sv", sv, 20).with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).expect("compile nba_loop");
    let _ = sim.run_until(20).expect("run nba_loop");

    let inspect = sim.inspect_state("nba_loop.q", Some(10), 10);
    let _ = assert_evidence_packet_bounds(&inspect, EvidenceKind::InspectState, None, 2000, None);
    if let EvidencePayload::InspectState(p) = &inspect.payload {
        assert_eq!(p.signals.len(), 1);
        assert_eq!(p.signals[0].value, "8'h55");
        assert!(!p.signals[0].has_x);
        assert!(!p.signals[0].has_z);
    } else {
        panic!("expected InspectState");
    }

    let xorig = sim.find_x_origin("nba_loop.q", Some(10));
    let _ = assert_evidence_packet_bounds(&xorig, EvidenceKind::FindXOrigin, None, 2000, None);
    if let EvidencePayload::FindXOrigin(p) = &xorig.payload {
        assert!(!p.found, "trailing q <= 8'h55 overrides loop X: {p:?}");
    } else {
        panic!("expected FindXOrigin");
    }

    let cone = sim.active_driver_cone("nba_loop.q", Some(10), 4, None);
    let _ = assert_evidence_packet_bounds(&cone, EvidenceKind::ActiveDriverCone, None, 2000, None);
    if let EvidencePayload::ActiveDriverCone(p) = &cone.payload {
        assert_eq!(p.chain.first().map(|n| n.value.as_str()), Some("8'h55"));
        assert_eq!(
            p.chain.first().and_then(|n| n.loc.as_deref()),
            Some("nba_loop.sv:13")
        );
    } else {
        panic!("expected ActiveDriverCone");
    }

    // Verify MemoryTraceSink + build_wavedb AND build_wavedb_with_event_counts match SharedWaveDbSink.
    let design = compile_single("nba_loop.sv", sv);
    let plan = PartitionPlan::build(&design);
    let exec = build_backend_for(BackendKind::CpuScalar);
    let mut mem_sink = MemoryTraceSink::with_attribution(true);
    let mut kernel = Kernel::new(design.clone(), plan, exec, true);
    let _ = kernel.run_until(20, &mut mem_sink).expect("kernel run");

    for built_db in [
        svrun::query::build_wavedb(
            &design,
            &mem_sink.events,
            &mem_sink.attributions,
            mem_sink.end_time,
        ),
        svrun::query::build_wavedb_with_event_counts(
            &design,
            &mem_sink.events,
            &mem_sink.attributions,
            mem_sink.event_attr_counts(),
            mem_sink.end_time,
        ),
    ] {
        assert_eq!(
            built_db.inspect_state("nba_loop.q", 10, 10).to_json(),
            inspect.to_json()
        );
        assert_eq!(
            built_db.find_x_origin("nba_loop.q", 10).to_json(),
            xorig.to_json()
        );
        assert_eq!(
            built_db
                .active_driver_cone("nba_loop.q", 10, 4, None)
                .to_json(),
            cone.to_json()
        );
    }

    #[cfg(feature = "parallel")]
    {
        let mut par_opts = opts;
        par_opts.execution = ExecutionConfig {
            backend: BackendKind::CpuParallel { threads: Some(4) },
            ..ExecutionConfig::default()
        };
        let mut par_sim = Simulator::from_options(&par_opts).expect("compile parallel");
        let _ = par_sim.run_until(20).expect("run parallel");
        assert_eq!(
            par_sim.inspect_state("nba_loop.q", Some(10), 10).to_json(),
            inspect.to_json()
        );
        assert_eq!(
            par_sim.find_x_origin("nba_loop.q", Some(10)).to_json(),
            xorig.to_json()
        );
        assert_eq!(
            par_sim
                .active_driver_cone("nba_loop.q", Some(10), 4, None)
                .to_json(),
            cone.to_json()
        );
    }
}

#[test]
fn t5_bug1_build_wavedb_multi_attr_delta0_then_multi_event_delta1_aligns_final_stmt() {
    let mut design = compile_single(
        "m.sv",
        "module m;\n  logic [7:0] q = 8'h00;\n  always_comb q = 8'h00;\nendmodule\n",
    );
    let q_sig = design.signal_by_path("m.q").expect("m.q");
    let proc_id = ProcessId(0);
    let file_id = 1u32;
    let loc_for = |line| SourceLoc {
        file: file_id,
        line,
        column: 1,
        expansion: None,
    };
    design.stmt_table.clear();
    for (idx, line) in [(0u32, 9u32), (1, 10), (2, 11), (3, 20), (4, 21)] {
        design.stmt_table.push(svrun::ir::StmtMeta {
            id: StmtId(idx),
            loc: loc_for(line),
            summary: format!("stmt_{idx}"),
        });
    }

    let events = vec![
        TraceEvent {
            time: 5,
            signal: q_sig,
            value: Logic4::from_u64(8, false, 0x01),
        },
        TraceEvent {
            time: 5,
            signal: q_sig,
            value: Logic4::from_u64(8, false, 0x11),
        },
        TraceEvent {
            time: 5,
            signal: q_sig,
            value: Logic4::all_x(8, false),
        },
    ];
    let attributions = vec![
        WriteAttribution {
            time: 5,
            delta: 0,
            signal: q_sig,
            process: proc_id,
            stmt_id: Some(StmtId(1)),
            loc: Some(loc_for(10)),
            branches: Vec::new(),
        },
        WriteAttribution {
            time: 5,
            delta: 0,
            signal: q_sig,
            process: proc_id,
            stmt_id: Some(StmtId(2)),
            loc: Some(loc_for(11)),
            branches: Vec::new(),
        },
        WriteAttribution {
            time: 5,
            delta: 1,
            signal: q_sig,
            process: proc_id,
            stmt_id: Some(StmtId(3)),
            loc: Some(loc_for(20)),
            branches: Vec::new(),
        },
        WriteAttribution {
            time: 5,
            delta: 1,
            signal: q_sig,
            process: proc_id,
            stmt_id: Some(StmtId(4)),
            loc: Some(loc_for(21)),
            branches: Vec::new(),
        },
    ];

    let db = svrun::query::build_wavedb(&design, &events, &attributions, 10);
    let pkt = db.find_x_origin("m.q", 10);
    let _ = assert_evidence_packet_bounds(&pkt, EvidenceKind::FindXOrigin, None, 2000, None);
    if let EvidencePayload::FindXOrigin(p) = &pkt.payload {
        assert!(p.found);
        assert_eq!(p.origin_time, Some(5));
        assert_eq!(p.origin_delta, Some(1));
        assert_eq!(p.origin_stmt_id, Some(4));
        assert_eq!(p.origin_loc.as_deref(), Some("m.sv:21"));
    } else {
        panic!("expected FindXOrigin");
    }

    // Also guard SharedWaveDbSink against chronological inversion when an unattributed
    // change precedes an attributed change at the same (signal, time).
    let mut live_sink = svrun::query::SharedWaveDbSink::with_attribution(true);
    live_sink.on_header(&design).expect("header");
    live_sink
        .on_initial(&[(q_sig, Logic4::zero(8, false))])
        .expect("init");
    live_sink.on_time(5).expect("time 5");
    live_sink
        .on_change(q_sig, &Logic4::all_x(8, false))
        .expect("unattr X");
    live_sink
        .on_change(q_sig, &Logic4::from_u64(8, false, 0x55))
        .expect("attr 0x55");
    live_sink.on_write_attribution(&WriteAttribution {
        time: 5,
        delta: 0,
        signal: q_sig,
        process: proc_id,
        stmt_id: Some(StmtId(4)),
        loc: Some(loc_for(21)),
        branches: Vec::new(),
    });
    live_sink.on_finish(10).expect("finish");

    let state = svrun::value::StateBuffer::from_inits(&[(8, false, true, Logic4::zero(8, false))]);
    let live_db = live_sink.snapshot_with_live_state(10, &state);
    let live_inspect = live_db.inspect_state("m.q", 10, 10);
    if let EvidencePayload::InspectState(p) = &live_inspect.payload {
        assert_eq!(p.signals[0].value, "8'h55");
        assert!(!p.signals[0].has_x);
    } else {
        panic!("expected InspectState");
    }
    let live_xorig = live_db.find_x_origin("m.q", 10);
    if let EvidencePayload::FindXOrigin(p) = &live_xorig.payload {
        assert!(!p.found);
    } else {
        panic!("expected FindXOrigin");
    }
}
