//! Phase 2B (`v0.2.0`) end-to-end language, FST waveform, and parallel parity tests.
//!
//! Covers `wire`/`tri`/`tri0`/`tri1` net resolution, `bufif0`/`bufif1`/`notif0`/`notif1`
//! tri-state gates, hierarchical `inout` port aliasing, combinational `function` and procedural
//! `task` calls, packed `struct` member reads/writes, fixed-size unpacked arrays with
//! `$readmemh`/`$readmemb`, optional `--features fst` round-trip validation via `fst-reader`,
//! and `CpuScalar` vs `CpuParallel` determinism parity.

#[cfg(feature = "fst")]
use std::collections::BTreeMap;
#[cfg(feature = "fst")]
use std::fs::File;
#[cfg(feature = "fst")]
use std::io::BufReader;
use std::path::PathBuf;
use std::process::Command;
use std::sync::atomic::{AtomicUsize, Ordering};

#[cfg(feature = "fst")]
use fst_reader::{FstFilter, FstHierarchyEntry, FstReader, FstSignalValue};
#[cfg(feature = "parallel")]
use svrun::backend::BackendKind;
use svrun::backend::ExecutionConfig;
use svrun::debug::DebugSession;
#[cfg(not(feature = "fst"))]
use svrun::exit_code;
use svrun::frontend::{compile_to_ir, FrontendInputs};
use svrun::trace::MemoryTraceSink;
use svrun::{simulate, simulate_with, Logic4, SimOptions, Simulator, StopReason};

static TEMP_SEQ: AtomicUsize = AtomicUsize::new(0);

fn unique_temp_path(tag: &str, ext: &str) -> PathBuf {
    let seq = TEMP_SEQ.fetch_add(1, Ordering::Relaxed);
    std::env::temp_dir().join(format!(
        "svrun_v02_{tag}_{}_{seq}.{ext}",
        std::process::id()
    ))
}

fn unique_temp_dir(tag: &str) -> PathBuf {
    let seq = TEMP_SEQ.fetch_add(1, Ordering::Relaxed);
    let dir =
        std::env::temp_dir().join(format!("svrun_v02_dir_{tag}_{}_{seq}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    dir
}

fn run_sv_lines(src: &str, max_time: u64) -> Vec<String> {
    let out = simulate(src, max_time).unwrap();
    assert_eq!(out.stop_reason, StopReason::Finished);
    out.stdout.lines().map(str::to_string).collect()
}

#[cfg(feature = "parallel")]
fn assert_scalar_parallel_parity(src: &str, max_time: u64) {
    let scalar_opts =
        SimOptions::from_source("parity.sv", src, max_time).with_execution(ExecutionConfig {
            backend: BackendKind::CpuScalar,
            ..ExecutionConfig::default()
        });
    let par_opts =
        SimOptions::from_source("parity.sv", src, max_time).with_execution(ExecutionConfig {
            backend: BackendKind::CpuParallel { threads: Some(4) },
            parallel_threshold: 1,
            ..ExecutionConfig::default()
        });

    let scalar = simulate_with(&scalar_opts).unwrap();
    let parallel = simulate_with(&par_opts).unwrap();
    assert_eq!(scalar.stdout, parallel.stdout);
    assert_eq!(scalar.end_time, parallel.end_time);
    assert_eq!(scalar.stop_reason, parallel.stop_reason);
    assert_eq!(scalar.backend, "cpu-scalar");
    assert_eq!(parallel.backend, "cpu-parallel");
}

#[cfg(feature = "fst")]
struct FstParsed {
    start_time: u64,
    end_time: u64,
    var_count: u64,
    scopes: Vec<String>,
    vars_by_path: BTreeMap<String, (usize, u32)>,
    changes: BTreeMap<usize, Vec<(u64, String)>>,
}

#[cfg(feature = "fst")]
fn read_fst_summary(fst_path: &std::path::Path) -> FstParsed {
    let file = File::open(fst_path).unwrap();
    let mut reader = FstReader::open(BufReader::new(file)).unwrap();
    let header = reader.get_header();

    let mut scope_stack: Vec<String> = Vec::new();
    let mut scopes: Vec<String> = Vec::new();
    let mut vars_by_path: BTreeMap<String, (usize, u32)> = BTreeMap::new();
    reader
        .read_hierarchy(|entry| match entry {
            FstHierarchyEntry::Scope { name, .. } => {
                scope_stack.push(name);
                scopes.push(scope_stack.join("."));
            }
            FstHierarchyEntry::UpScope => {
                scope_stack.pop();
            }
            FstHierarchyEntry::Var {
                name,
                length,
                handle,
                ..
            } => {
                let full = if scope_stack.is_empty() {
                    name
                } else {
                    format!("{}.{name}", scope_stack.join("."))
                };
                vars_by_path.insert(full, (handle.get_index(), length));
            }
            _ => {}
        })
        .unwrap();

    let mut changes: BTreeMap<usize, Vec<(u64, String)>> = BTreeMap::new();
    reader
        .read_signals(&FstFilter::all(), |time, handle, value| {
            let val_str = match value {
                FstSignalValue::String(bytes) => std::str::from_utf8(bytes)
                    .map_err(|e| e.to_string())?
                    .to_owned(),
                FstSignalValue::Real(r) => format!("{r}"),
            };
            changes
                .entry(handle.get_index())
                .or_default()
                .push((time, val_str));
            Ok::<(), String>(())
        })
        .unwrap();

    FstParsed {
        start_time: header.start_time,
        end_time: header.end_time,
        var_count: header.var_count,
        scopes,
        vars_by_path,
        changes,
    }
}

// ============================================================================
// F1: wire / tri / tri0 / tri1 Net Resolution (Tier 1 & Tier 2)
// ============================================================================

#[test]
fn f1_t1_wire_tri_undriven_is_z() {
    let src = r#"
module f1_t1_1;
  wire w1;
  wire [3:0] w4;
  tri t1;
  tri [3:0] t4;
  initial begin
    #1 $display("w1=%b w4=%b t1=%b t4=%b", w1, w4, t1, t4);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["w1=z w4=zzzz t1=z t4=zzzz"]);
}

#[test]
fn f1_t1_tri0_tri1_undriven_pull() {
    let src = r#"
module f1_t1_2;
  tri0 t0_1;
  tri0 [3:0] t0_4;
  tri1 t1_1;
  tri1 [3:0] t1_4;
  initial begin
    #1 $display("t0_1=%b t0_4=%b t1_1=%b t1_4=%b", t0_1, t0_4, t1_1, t1_4);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["t0_1=0 t0_4=0000 t1_1=1 t1_4=1111"]
    );
}

#[test]
fn f1_t1_single_driver_overrides_z() {
    let src = r#"
module f1_t1_3;
  logic [3:0] d_a = 4'b1010;
  logic [3:0] d_z = 4'bzzzz;
  wire [3:0] w;
  tri [3:0] t;
  tri0 [3:0] t0;
  tri1 [3:0] t1;

  assign w  = d_a;
  assign w  = d_z;
  assign t  = d_a;
  assign t  = d_z;
  assign t0 = d_a;
  assign t0 = d_z;
  assign t1 = d_a;
  assign t1 = d_z;

  initial begin
    #1 $display("w=%b t=%b t0=%b t1=%b", w, t, t0, t1);
    d_a = 4'b010z;
    #1 $display("w=%b t=%b t0=%b t1=%b", w, t, t0, t1);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "w=1010 t=1010 t0=1010 t1=1010",
            "w=010z t=010z t0=0100 t1=0101",
        ]
    );
}

#[test]
fn f1_t1_4x4_resolution_table() {
    // Tests all 16 combinations of (0, 1, z, x) x (0, 1, z, x) across wire, tri, tri0, tri1.
    let src = r#"
module f1_t1_4;
  logic [15:0] drv_a = 16'b0000_1111_zzzz_xxxx;
  logic [15:0] drv_b = 16'b01zx_01zx_01zx_01zx;
  wire [15:0] w_net;
  tri  [15:0] t_net;
  tri0 [15:0] t0_net;
  tri1 [15:0] t1_net;

  assign w_net  = drv_a;
  assign w_net  = drv_b;
  assign t_net  = drv_a;
  assign t_net  = drv_b;
  assign t0_net = drv_a;
  assign t0_net = drv_b;
  assign t1_net = drv_a;
  assign t1_net = drv_b;

  initial begin
    #1 $display("w=%b", w_net);
    $display("t=%b", t_net);
    $display("t0=%b", t0_net);
    $display("t1=%b", t1_net);
    $finish;
  end
endmodule
"#;
    // Pairs MSB->LSB:
    // 0+0=0, 0+1=x, 0+z=0, 0+x=x -> 0x0x
    // 1+0=x, 1+1=1, 1+z=1, 1+x=x -> x11x
    // z+0=0, z+1=1, z+z=z/0/1, z+x=x -> 01zx / 010x / 011x
    // x+0=x, x+1=x, x+z=x, x+x=x -> xxxx
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "w=0x0xx11x01zxxxxx",
            "t=0x0xx11x01zxxxxx",
            "t0=0x0xx11x010xxxxx",
            "t1=0x0xx11x011xxxxx",
        ]
    );
}

#[test]
fn f1_t1_bitwise_mixed_drivers() {
    let src = r#"
module f1_t1_5;
  logic [7:0] a = 8'b01xz_01xz;
  logic [7:0] b = 8'b0zxz_1100;
  wire [7:0] bus;
  assign bus = a;
  assign bus = b;
  initial begin
    #1 $display("bus=%b", bus);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["bus=01xzx1x0"]);
}

#[test]
fn f1_t2_three_way_driver_agreement_and_conflict() {
    let src = r#"
module f1_t2_1;
  logic [3:0] d0 = 4'bzzzz;
  logic [3:0] d1 = 4'bzzzz;
  logic [3:0] d2 = 4'bzzzz;
  tri [3:0] bus;
  assign bus = d0;
  assign bus = d1;
  assign bus = d2;

  initial begin
    #1 $display("s0=%b", bus);
    d1 = 4'b1010;
    #1 $display("s1=%b", bus);
    d2 = 4'b10zz;
    #1 $display("s2=%b", bus);
    d0 = 4'b00zz;
    #1 $display("s3=%b", bus);
    d0 = 4'bzzzz;
    d1 = 4'bzzzz;
    d2 = 4'bzzzz;
    #1 $display("s4=%b", bus);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["s0=zzzz", "s1=1010", "s2=1010", "s3=x010", "s4=zzzz",]
    );
}

#[test]
fn f1_t2_z_release_restores_tri0_tri1_pull() {
    let src = r#"
module f1_t2_2;
  logic [3:0] d0 = 4'b1101;
  logic [3:0] d1 = 4'b0010;
  tri0 [3:0] n0;
  tri1 [3:0] n1;
  assign n0 = d0;
  assign n1 = d1;
  initial begin
    #1 $display("drv n0=%b n1=%b", n0, n1);
    d0 = 4'bz1z0;
    d1 = 4'b0z1z;
    #1 $display("part n0=%b n1=%b", n0, n1);
    d0 = 4'bzzzz;
    d1 = 4'bzzzz;
    #1 $display("rel n0=%b n1=%b", n0, n1);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "drv n0=1101 n1=0010",
            "part n0=0100 n1=0111",
            "rel n0=0000 n1=1111",
        ]
    );
}

#[test]
fn f1_t2_wide_68bit_tri_resolution() {
    let src = r#"
module f1_t2_3;
  logic [67:0] a = {4'b1010, 32'hZZZZ_AAAA, 32'h0000_FFFF};
  logic [67:0] b = {4'b1100, 32'h5555_ZZZZ, 32'h0000_FFFF};
  tri [67:0] w;
  assign w = a;
  assign w = b;
  initial begin
    #1 $display("hi=%b mid=%h lo=%h", w[67:64], w[63:32], w[31:0]);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["hi=1xx0 mid=5555aaaa lo=0000ffff"]
    );
}

#[test]
fn f1_t2_net_bit_slice_independent_drivers() {
    let src = r#"
module f1_t2_4;
  wire [7:0] bus;
  logic [3:0] lo = 4'b1010;
  logic [3:0] hi = 4'b0110;
  logic [3:0] mid = 4'bzzzz;
  assign bus[3:0] = lo;
  assign bus[7:4] = hi;
  assign bus[5:2] = mid;
  initial begin
    #1 $display("b0=%b", bus);
    mid = 4'b1110;
    #1 $display("b1=%b", bus);
    mid = 4'bzzzz;
    #1 $display("b2=%b", bus);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["b0=01101010", "b1=011x1010", "b2=01101010"]
    );
}

#[test]
fn f1_t2_tri_driver_transitions_to_x_and_recovers() {
    let src = r#"
module f1_t2_5;
  logic [3:0] d1 = 4'b0000;
  logic [3:0] d2 = 4'bzzzz;
  tri [3:0] bus;
  assign bus = d1;
  assign bus = d2;
  initial begin
    #1 $display("t0=%b", bus);
    d2 = 4'b1111;
    #1 $display("t1=%b", bus);
    d1 = 4'bzzzz;
    #1 $display("t2=%b", bus);
    d2 = 4'bxxxx;
    #1 $display("t3=%b", bus);
    d2 = 4'b0101;
    #1 $display("t4=%b", bus);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["t0=0000", "t1=xxxx", "t2=1111", "t3=xxxx", "t4=0101",]
    );
}

// ============================================================================
// F2: bufif0 / bufif1 / notif0 / notif1 Tri-State Gates (Tier 1 & Tier 2)
// ============================================================================

#[test]
fn f2_t1_bufif1_truth_table() {
    let src = r#"
module f2_t1_1;
  logic d, e;
  wire o;
  bufif1 (o, d, e);
  logic [3:0] vals = 4'b01zx;
  initial begin
    for (int i = 0; i < 4; i++) begin
      for (int j = 0; j < 4; j++) begin
        d = vals[i];
        e = vals[j];
        #1 $display("d=%b e=%b o=%b", d, e, o);
      end
    end
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 40),
        vec![
            "d=x e=x o=x",
            "d=x e=z o=x",
            "d=x e=1 o=x",
            "d=x e=0 o=z",
            "d=z e=x o=x",
            "d=z e=z o=x",
            "d=z e=1 o=x",
            "d=z e=0 o=z",
            "d=1 e=x o=x",
            "d=1 e=z o=x",
            "d=1 e=1 o=1",
            "d=1 e=0 o=z",
            "d=0 e=x o=x",
            "d=0 e=z o=x",
            "d=0 e=1 o=0",
            "d=0 e=0 o=z",
        ]
    );
}

#[test]
fn f2_t1_bufif0_truth_table() {
    let src = r#"
module f2_t1_2;
  logic d, e;
  wire o;
  bufif0 (o, d, e);
  logic [3:0] vals = 4'b01zx;
  initial begin
    for (int i = 0; i < 4; i++) begin
      for (int j = 0; j < 4; j++) begin
        d = vals[i];
        e = vals[j];
        #1 $display("d=%b e=%b o=%b", d, e, o);
      end
    end
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 40),
        vec![
            "d=x e=x o=x",
            "d=x e=z o=x",
            "d=x e=1 o=z",
            "d=x e=0 o=x",
            "d=z e=x o=x",
            "d=z e=z o=x",
            "d=z e=1 o=z",
            "d=z e=0 o=x",
            "d=1 e=x o=x",
            "d=1 e=z o=x",
            "d=1 e=1 o=z",
            "d=1 e=0 o=1",
            "d=0 e=x o=x",
            "d=0 e=z o=x",
            "d=0 e=1 o=z",
            "d=0 e=0 o=0",
        ]
    );
}

#[test]
fn f2_t1_notif1_truth_table() {
    let src = r#"
module f2_t1_3;
  logic d, e;
  wire o;
  notif1 (o, d, e);
  logic [3:0] vals = 4'b01zx;
  initial begin
    for (int i = 0; i < 4; i++) begin
      for (int j = 0; j < 4; j++) begin
        d = vals[i];
        e = vals[j];
        #1 $display("d=%b e=%b o=%b", d, e, o);
      end
    end
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 40),
        vec![
            "d=x e=x o=x",
            "d=x e=z o=x",
            "d=x e=1 o=x",
            "d=x e=0 o=z",
            "d=z e=x o=x",
            "d=z e=z o=x",
            "d=z e=1 o=x",
            "d=z e=0 o=z",
            "d=1 e=x o=x",
            "d=1 e=z o=x",
            "d=1 e=1 o=0",
            "d=1 e=0 o=z",
            "d=0 e=x o=x",
            "d=0 e=z o=x",
            "d=0 e=1 o=1",
            "d=0 e=0 o=z",
        ]
    );
}

#[test]
fn f2_t1_notif0_truth_table() {
    let src = r#"
module f2_t1_4;
  logic d, e;
  wire o;
  notif0 (o, d, e);
  logic [3:0] vals = 4'b01zx;
  initial begin
    for (int i = 0; i < 4; i++) begin
      for (int j = 0; j < 4; j++) begin
        d = vals[i];
        e = vals[j];
        #1 $display("d=%b e=%b o=%b", d, e, o);
      end
    end
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 40),
        vec![
            "d=x e=x o=x",
            "d=x e=z o=x",
            "d=x e=1 o=z",
            "d=x e=0 o=x",
            "d=z e=x o=x",
            "d=z e=z o=x",
            "d=z e=1 o=z",
            "d=z e=0 o=x",
            "d=1 e=x o=x",
            "d=1 e=z o=x",
            "d=1 e=1 o=z",
            "d=1 e=0 o=0",
            "d=0 e=x o=x",
            "d=0 e=z o=x",
            "d=0 e=1 o=z",
            "d=0 e=0 o=1",
        ]
    );
}

#[test]
fn f2_t1_scalar_enable_gate_array() {
    let src = r#"
module f2_t1_5;
  logic [3:0] d = 4'b1010;
  logic en = 1'b0;
  wire [3:0] w_b1, w_n0;
  bufif1 gb1[3:0] (w_b1, d, en);
  notif0 gn0[3:0] (w_n0, d, en);
  initial begin
    #1 $display("e0 b1=%b n0=%b", w_b1, w_n0);
    en = 1'b1;
    #1 $display("e1 b1=%b n0=%b", w_b1, w_n0);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["e0 b1=zzzz n0=0101", "e1 b1=1010 n0=zzzz"]
    );
}

#[test]
fn f2_t2_mixed_multibit_enable_gate_array() {
    // IEEE 1800-2023 §28.3.2: gate instance array with multi-bit enable slices e_vec[i].
    let src = r#"
module f2_t2_1;
  logic [3:0] d = 4'b1010;
  logic [3:0] e_vec = 4'b1010;
  wire [3:0] w_b1, w_b0, w_n1, w_n0;

  bufif1 gb1[3:0] (w_b1, d, e_vec);
  bufif0 gb0[3:0] (w_b0, d, e_vec);
  notif1 gn1[3:0] (w_n1, d, e_vec);
  notif0 gn0[3:0] (w_n0, d, e_vec);

  initial begin
    #1 $display("m1010 b1=%b b0=%b n1=%b n0=%b", w_b1, w_b0, w_n1, w_n0);
    e_vec = 4'b0101;
    #1 $display("m0101 b1=%b b0=%b n1=%b n0=%b", w_b1, w_b0, w_n1, w_n0);
    e_vec = 4'b1x0z;
    #1 $display("m1x0z b1=%b b0=%b n1=%b n0=%b", w_b1, w_b0, w_n1, w_n0);
    $finish;
  end
endmodule
"#;
    // d=1010:
    // e=1010 -> b1=1z1z, b0=z0z0, n1=0z0z, n0=z1z1
    // e=0101 -> b1=z0z0, b0=1z1z, n1=z1z1, n0=0z0z
    // e=1x0z -> b1=1xzx, b0=zx1x, n1=0xzx, n0=zx0x
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "m1010 b1=1z1z b0=z0z0 n1=0z0z n0=z1z1",
            "m0101 b1=z0z0 b0=1z1z n1=z1z1 n0=0z0z",
            "m1x0z b1=1xzx b0=zx1x n1=0xzx n0=zx0x",
        ]
    );
}

#[test]
fn f2_t2_multiple_gates_shared_bus_handover() {
    let src = r#"
module f2_t2_2;
  wire [3:0] bus;
  logic [3:0] d0 = 4'b1010;
  logic [3:0] d1 = 4'b0011;
  logic [3:0] d2 = 4'b0101;
  logic e0 = 0, e1 = 0, e2_n = 1;

  bufif1 g0[3:0] (bus, d0, e0);
  bufif1 g1[3:0] (bus, d1, e1);
  notif0 g2[3:0] (bus, d2, e2_n);

  initial begin
    #1 $display("idle=%b", bus);
    e0 = 1;
    #1 $display("drv0=%b", bus);
    e0 = 0; e1 = 1;
    #1 $display("drv1=%b", bus);
    e1 = 0; e2_n = 0;
    #1 $display("drv2=%b", bus);
    e0 = 1;
    #1 $display("cont=%b", bus);
    $finish;
  end
endmodule
"#;
    // notif0(~d2) when d2=0101 -> 1010, same as d0=1010! Let's check contention with d1 too.
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "idle=zzzz",
            "drv0=1010",
            "drv1=0011",
            "drv2=1010",
            "cont=1010",
        ]
    );
}

#[test]
fn f2_t2_gate_with_tri0_tri1_pull() {
    let src = r#"
module f2_t2_3;
  tri0 [3:0] n0;
  tri1 [3:0] n1;
  logic [3:0] d = 4'b1010;
  logic e = 0;
  bufif1 g0[3:0] (n0, d, e);
  notif1 g1[3:0] (n1, d, e);
  initial begin
    #1 $display("off n0=%b n1=%b", n0, n1);
    e = 1;
    #1 $display("on  n0=%b n1=%b", n0, n1);
    e = 0;
    #1 $display("rel n0=%b n1=%b", n0, n1);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "off n0=0000 n1=1111",
            "on  n0=1010 n1=0101",
            "rel n0=0000 n1=1111",
        ]
    );
}

#[test]
fn f2_t2_chained_tristate_gates() {
    let src = r#"
module f2_t2_4;
  logic d = 1'b0;
  logic e1 = 1'b0;
  logic e2 = 1'b0;
  wire mid, out_w;
  bufif1 u1 (mid, d, e1);
  notif1 u2 (out_w, mid, e2);
  initial begin
    #1 $display("s0 mid=%b out=%b", mid, out_w);
    e2 = 1'b1;
    #1 $display("s1 mid=%b out=%b", mid, out_w);
    e1 = 1'b1;
    #1 $display("s2 mid=%b out=%b", mid, out_w);
    d = 1'b1;
    #1 $display("s3 mid=%b out=%b", mid, out_w);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "s0 mid=z out=z",
            "s1 mid=z out=x",
            "s2 mid=0 out=1",
            "s3 mid=1 out=0",
        ]
    );
}

#[test]
fn f2_t2_gate_dynamic_enable_x_to_valid() {
    let src = r#"
module f2_t2_5;
  logic d = 1'b1;
  logic e = 1'bx;
  wire o;
  bufif1 (o, d, e);
  initial begin
    #1 $display("ex=%b", o);
    e = 1'b1;
    #1 $display("e1=%b", o);
    e = 1'b0;
    #1 $display("e0=%b", o);
    e = 1'bz;
    #1 $display("ez=%b", o);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["ex=x", "e1=1", "e0=z", "ez=x"]);
}

// ============================================================================
// F3: Hierarchical inout Port Aliasing (Tier 1 & Tier 2)
// ============================================================================

#[test]
fn f3_t1_single_level_inout_bidirectional() {
    let src = r#"
module dev_io (
  inout wire [7:0] bus,
  input logic      oe,
  input logic [7:0] tx,
  output logic [7:0] rx
);
  bufif1 drv[7:0] (bus, tx, oe);
  assign rx = bus;
endmodule

module f3_t1_1;
  wire [7:0] bus;
  logic p_oe = 0;
  logic c_oe = 0;
  logic [7:0] p_tx = 8'hA5;
  logic [7:0] c_tx = 8'h3C;
  logic [7:0] c_rx;

  bufif1 pdrv[7:0] (bus, p_tx, p_oe);
  dev_io u_dev (.bus(bus), .oe(c_oe), .tx(c_tx), .rx(c_rx));

  initial begin
    #1 $display("idle bus=%h rx=%h", bus, c_rx);
    p_oe = 1;
    #1 $display("p2c  bus=%h rx=%h", bus, c_rx);
    p_oe = 0; c_oe = 1;
    #1 $display("c2p  bus=%h rx=%h", bus, c_rx);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "idle bus=zz rx=zz",
            "p2c  bus=a5 rx=a5",
            "c2p  bus=3c rx=3c",
        ]
    );
}

#[test]
fn f3_t1_multi_level_inout_hierarchy() {
    let src = r#"
module bot (
  inout wire [3:0] q,
  input logic en,
  input logic [3:0] d,
  output logic [3:0] seen
);
  bufif1 g[3:0] (q, d, en);
  assign seen = q;
endmodule

module mid (
  inout wire [3:0] p,
  input logic en,
  input logic [3:0] d,
  output logic [3:0] bot_seen,
  output logic [3:0] mid_seen
);
  bot u_bot (.q(p), .en(en), .d(d), .seen(bot_seen));
  assign mid_seen = p;
endmodule

module f3_t1_2;
  wire [3:0] top_bus;
  logic top_en = 0, bot_en = 0;
  logic [3:0] top_d = 4'h9, bot_d = 4'h6;
  logic [3:0] bot_seen, mid_seen;

  bufif1 top_g[3:0] (top_bus, top_d, top_en);
  mid u_mid (.p(top_bus), .en(bot_en), .d(bot_d), .bot_seen(bot_seen), .mid_seen(mid_seen));

  initial begin
    #1 bot_en = 1;
    #1 $display("up   top=%h mid=%h bot=%h", top_bus, mid_seen, bot_seen);
    bot_en = 0; top_en = 1;
    #1 $display("down top=%h mid=%h bot=%h", top_bus, mid_seen, bot_seen);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["up   top=6 mid=6 bot=6", "down top=9 mid=9 bot=9"]
    );
}

#[test]
fn f3_t1_dot_name_and_dot_star_inout() {
    let src = r#"
module peer (
  inout wire [3:0] bus,
  input logic oe,
  input logic [3:0] val
);
  bufif1 g[3:0] (bus, val, oe);
endmodule

module f3_t1_3;
  wire [3:0] bus;
  logic oe = 1;
  logic [3:0] val = 4'b1100;
  peer u_dot_name (.bus, .oe, .val);
  peer u_dot_star (.*);
  initial begin
    #1 $display("bus=%b", bus);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["bus=1100"]);
}

#[test]
fn f3_t1_inout_tri0_tri1_port_kind_propagation() {
    let src = r#"
module pull0_mod (inout tri0 [3:0] p);
endmodule

module pull1_mod (inout tri1 [3:0] p);
endmodule

module f3_t1_4;
  wire [3:0] w0;
  wire [3:0] w1;
  pull0_mod u0 (.p(w0));
  pull1_mod u1 (.p(w1));
  initial begin
    #1 $display("w0=%b w1=%b", w0, w1);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["w0=0000 w1=1111"]);
}

#[test]
fn f3_t1_debug_session_read_signal_aliased_child_path() {
    let src = r"
module leaf (inout wire [3:0] q, input logic en, input logic [3:0] d);
  bufif1 g[3:0] (q, d, en);
endmodule

module mid (inout wire [3:0] p, input logic en, input logic [3:0] d);
  leaf u_bot (.q(p), .en(en), .d(d));
endmodule

module top;
  wire [3:0] bus;
  logic en = 0;
  logic [3:0] d = 4'b1010;
  mid u_mid (.p(bus), .en(en), .d(d));
  initial begin
    #5 en = 1;
    #5 d = 4'b0101;
    #5 $finish;
  end
endmodule
";
    let mut inputs = FrontendInputs::default();
    inputs
        .sources
        .push(("alias_dbg.sv".to_string(), src.to_string()));
    let design = compile_to_ir(&inputs).unwrap();

    let mut sim = Simulator::from_design(
        design,
        ExecutionConfig::default(),
        Box::new(MemoryTraceSink::default()),
        false,
    )
    .unwrap();

    // Verify resolve_signal succeeds for parent and aliased child paths.
    let top_id = sim.resolve_signal("top.bus").unwrap();
    let mid_id = sim.resolve_signal("top.u_mid.p").unwrap();
    let bot_id = sim.resolve_signal("top.u_mid.u_bot.q").unwrap();
    assert_eq!(top_id, mid_id);
    assert_eq!(top_id, bot_id);

    // t = 1: en = 0 -> all aliased paths read 4'bzzzz.
    let _ = sim.run_until(1).unwrap();
    let v_idle = Logic4::all_z(4, false);
    assert_eq!(sim.read_signal_by_path("top.bus").unwrap(), v_idle);
    assert_eq!(sim.read_signal_by_path("top.u_mid.p").unwrap(), v_idle);
    assert_eq!(
        sim.read_signal_by_path("top.u_mid.u_bot.q").unwrap(),
        v_idle
    );

    // t = 6: en = 1, d = 4'b1010 -> all aliased paths read 4'b1010.
    let _ = sim.run_until(6).unwrap();
    let v_a = Logic4::parse_sv_literal("4'b1010").unwrap();
    assert_eq!(sim.read_signal_by_path("top.bus").unwrap(), v_a);
    assert_eq!(sim.read_signal_by_path("top.u_mid.p").unwrap(), v_a);
    assert_eq!(sim.read_signal_by_path("top.u_mid.u_bot.q").unwrap(), v_a);

    // t = 11: d = 4'b0101 -> all aliased paths read 4'b0101.
    let _ = sim.run_until(11).unwrap();
    let v_5 = Logic4::parse_sv_literal("4'b0101").unwrap();
    assert_eq!(sim.read_signal_by_path("top.bus").unwrap(), v_5);
    assert_eq!(sim.read_signal_by_path("top.u_mid.p").unwrap(), v_5);
    assert_eq!(sim.read_signal_by_path("top.u_mid.u_bot.q").unwrap(), v_5);
}

#[test]
fn f3_t2_inout_partial_slice_connection() {
    let src = r#"
module nib_drv (inout wire [3:0] p, input logic en, input logic [3:0] d);
  bufif1 g[3:0] (p, d, en);
endmodule

module f3_t2_1;
  wire [7:0] bus;
  logic e_lo = 1, e_hi = 0;
  logic [3:0] d_lo = 4'hA, d_hi = 4'h5;
  nib_drv u_lo (.p(bus[3:0]), .en(e_lo), .d(d_lo));
  nib_drv u_hi (.p(bus[7:4]), .en(e_hi), .d(d_hi));
  initial begin
    #1 $display("p0=%b", bus);
    e_hi = 1;
    #1 $display("p1=%b", bus);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["p0=zzzz1010", "p1=01011010"]);
}

#[test]
fn f3_t2_inout_concat_port_connection() {
    let src = r#"
module nib_drv (inout wire [3:0] p, input logic en, input logic [3:0] d);
  bufif1 g[3:0] (p, d, en);
endmodule

module f3_t2_2;
  wire [3:0] hi, lo;
  logic e_c = 0;
  logic [3:0] d_c = 4'b1100;
  nib_drv u_cat (.p({hi[1:0], lo[1:0]}), .en(e_c), .d(d_c));
  assign hi[3:2] = 2'b10;
  assign lo[3:2] = 2'b01;
  initial begin
    #1 $display("c0 hi=%b lo=%b", hi, lo);
    e_c = 1;
    #1 $display("c1 hi=%b lo=%b", hi, lo);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["c0 hi=10zz lo=01zz", "c1 hi=1011 lo=0100"]
    );
}

#[test]
fn f3_t2_multiple_sibling_children_shared_inout_bus() {
    let src = r#"
module node (inout wire [3:0] io, input logic oe, input logic [3:0] d);
  bufif1 g[3:0] (io, d, oe);
endmodule

module f3_t2_3;
  wire [3:0] shared;
  logic oe0 = 0, oe1 = 0, oe2 = 0;
  logic [3:0] d0 = 4'b1010, d1 = 4'b1001, d2 = 4'b0011;
  node u0 (.io(shared), .oe(oe0), .d(d0));
  node u1 (.io(shared), .oe(oe1), .d(d1));
  node u2 (.io(shared), .oe(oe2), .d(d2));
  initial begin
    #1 $display("idle=%b", shared);
    oe0 = 1;
    #1 $display("n0=%b", shared);
    oe1 = 1;
    #1 $display("n01=%b", shared);
    oe0 = 0; oe1 = 0; oe2 = 1;
    #1 $display("n2=%b", shared);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["idle=zzzz", "n0=1010", "n01=10xx", "n2=0011"]
    );
}

#[test]
fn f3_t2_inout_parameterized_width() {
    let src = r#"
module io_w #(parameter int W = 8) (
  inout wire [W-1:0] io,
  input logic oe,
  input logic [W-1:0] d
);
  bufif1 g[W-1:0] (io, d, oe);
endmodule

module f3_t2_4;
  wire [3:0] w4;
  wire [11:0] w12;
  logic oe = 1;
  io_w #(.W(4)) u4 (.io(w4), .oe(oe), .d(4'hC));
  io_w #(.W(12)) u12 (.io(w12), .oe(oe), .d(12'hA53));
  initial begin
    #1 $display("w4=%h w12=%h", w4, w12);
    oe = 0;
    #1 $display("off w4=%b w12=%b", w4, w12);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["w4=c w12=a53", "off w4=zzzz w12=zzzzzzzzzzzz"]
    );
}

#[test]
fn f3_t2_inout_contention_visible_across_levels() {
    let src = r#"
module grand (
  inout wire [3:0] io,
  input logic oe,
  input logic [3:0] d,
  output logic [3:0] obs
);
  bufif1 g[3:0] (io, d, oe);
  assign obs = io;
endmodule

module child (
  inout wire [3:0] io,
  input logic oe,
  input logic [3:0] d,
  output logic [3:0] obs
);
  grand ug (.io(io), .oe(oe), .d(d), .obs(obs));
endmodule

module f3_t2_5;
  wire [3:0] bus;
  logic p_oe = 1, g_oe = 1;
  logic [3:0] p_d = 4'b1100;
  logic [3:0] g_d = 4'b1010;
  logic [3:0] g_obs;

  bufif1 pg[3:0] (bus, p_d, p_oe);
  child uc (.io(bus), .oe(g_oe), .d(g_d), .obs(g_obs));

  initial begin
    #1 $display("bus=%b obs=%b", bus, g_obs);
    g_oe = 0;
    #1 $display("rec=%b obs=%b", bus, g_obs);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["bus=1xx0 obs=1xx0", "rec=1100 obs=1100"]
    );
}

// ============================================================================
// F4: Combinational function Calls (Tier 1 & Tier 2)
// ============================================================================

#[test]
fn f4_t1_return_expr_and_implicit_name_assign() {
    let src = r#"
module f4_t1_1;
  function automatic int add_ret(int a, int b);
    return a + b;
  endfunction

  function automatic int sub_name(int a, int b);
    sub_name = a - b;
  endfunction

  initial begin
    $display("r=%0d s=%0d", add_ret(17, 25), sub_name(50, 18));
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["r=42 s=32"]);
}

#[test]
fn f4_t1_void_function_with_output_inout_ref() {
    let src = r#"
module f4_t1_2;
  function automatic void mutate(
    input  int in_v,
    output int out_v,
    inout  int io_v,
    ref    int ref_v
  );
    out_v = in_v * 3;
    io_v  = io_v + in_v;
    ref_v = ref_v + 10;
  endfunction

  int a, b, c;
  initial begin
    a = 0;
    b = 4;
    c = 5;
    mutate(7, a, b, c);
    $display("a=%0d b=%0d c=%0d", a, b, c);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["a=21 b=11 c=15"]);
}

#[test]
fn f4_t1_package_and_dollar_unit_functions() {
    let src = r#"
package f4_pkg;
  function automatic int pkg_mul(int x, int y);
    return x * y;
  endfunction
endpackage

function automatic int unit_inc(int x);
  unit_inc = x + 1;
endfunction

module f4_t1_3;
  import f4_pkg::*;
  initial begin
    $display("imp=%0d qual=%0d unit=%0d", pkg_mul(6, 7), f4_pkg::pkg_mul(3, 9), unit_inc(41));
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["imp=42 qual=27 unit=42"]);
}

#[test]
fn f4_t1_named_args_and_default_values() {
    let src = r#"
module f4_t1_4;
  function automatic int mac(int a = 2, int b = 3, int c = 10);
    return a * b + c;
  endfunction

  initial begin
    $display("d0=%0d d1=%0d named=%0d", mac(), mac(5), mac(.c(1), .b(4), .a(6)));
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["d0=16 d1=25 named=25"]);
}

#[test]
fn f4_t1_continuous_assign_calling_function() {
    let src = r#"
module f4_t1_5;
  function automatic logic [7:0] mix_byte(logic [3:0] hi, logic [3:0] lo);
    return {hi ^ 4'hF, lo + 4'd1};
  endfunction

  logic [3:0] h = 4'hA;
  logic [3:0] l = 4'h2;
  logic [7:0] y;
  assign y = mix_byte(h, l);

  initial begin
    #1 $display("y0=%h", y);
    h = 4'h0;
    l = 4'h9;
    #1 $display("y1=%h", y);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["y0=53", "y1=fa"]);
}

#[test]
fn f4_t2_automatic_recursion_fact_and_fib() {
    let src = r#"
module f4_t2_1;
  function automatic int fact(int n);
    if (n <= 1) return 1;
    return n * fact(n - 1);
  endfunction

  function automatic int fib(int n);
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
  endfunction

  initial begin
    $display("fact5=%0d fib6=%0d", fact(5), fib(6));
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["fact5=120 fib6=8"]);
}

#[test]
fn f4_t2_static_local_retention_across_calls() {
    let src = r#"
module f4_t2_2;
  function int accum(int delta);
    static int acc = 0;
    acc = acc + delta;
    return acc;
  endfunction

  int v0, v1, v2;
  initial begin
    v0 = accum(2);
    v1 = accum(3);
    v2 = accum(5);
    $display("v=%0d,%0d,%0d", v0, v1, v2);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["v=2,5,10"]);
}

#[test]
fn f4_t2_early_return_inside_branch_and_loop() {
    let src = r#"
module f4_t2_3;
  function automatic int find_first_gt(int limit, int seed);
    for (int i = 0; i < 10; i++) begin
      if (i * seed > limit) begin
        return i;
      end
    end
    return -1;
  endfunction

  initial begin
    $display("f1=%0d f2=%0d", find_first_gt(10, 3), find_first_gt(100, 3));
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["f1=4 f2=-1"]);
}

#[test]
fn f4_t2_nested_function_calls_and_4state_return() {
    let src = r#"
module f4_t2_4;
  function automatic logic [7:0] mask_hi(logic [7:0] x);
    return {4'b10xz, x[3:0]};
  endfunction

  function automatic logic [7:0] wrap(logic [3:0] n);
    return mask_hi({4'b0000, n});
  endfunction

  initial begin
    $display("w=%b", wrap(4'b0110));
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["w=10xz0110"]);
}

#[test]
fn f4_t2_signed_function_return_and_shadowing() {
    let src = r#"
module f4_t2_5;
  int shared = 99;

  function automatic logic signed [7:0] neg_bias(logic signed [7:0] v);
    int shared;
    shared = 5;
    return v - shared[7:0];
  endfunction

  logic signed [7:0] res;
  initial begin
    res = neg_bias(-8'sd7);
    $display("res=%0d shared=%0d", res, shared);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["res=-12 shared=99"]);
}

// ============================================================================
// F5: Procedural task Calls (Tier 1 & Tier 2)
// ============================================================================

#[test]
fn f5_t1_task_with_hash_delay() {
    let src = r#"
module f5_t1_1;
  logic [7:0] sig = 8'd0;
  task automatic pulse(input logic [7:0] a, input logic [7:0] b);
    #5 sig = a;
    #7 sig = b;
  endtask

  initial begin
    pulse(8'hAA, 8'h55);
    $display("t=%0t sig=%h", $time, sig);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 50), vec!["t=12 sig=55"]);
}

#[test]
fn f5_t1_task_with_posedge_clk_handshake() {
    let src = r#"
module f5_t1_2;
  logic clk = 0;
  logic [7:0] bus = 8'd0;
  logic valid = 0;
  always #5 clk = ~clk;

  task automatic send_word(input logic [7:0] data);
    @(posedge clk);
    valid = 1;
    bus   = data;
    @(posedge clk);
    valid = 0;
  endtask

  initial begin
    send_word(8'h42);
    $display("t=%0t bus=%h valid=%b", $time, bus, valid);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 50), vec!["t=15 bus=42 valid=0"]);
}

#[test]
fn f5_t1_task_output_and_inout_writeback() {
    let src = r#"
module f5_t1_3;
  task automatic xfer(input int delta, inout int acc, output int doubled);
    #2 acc = acc + delta;
    doubled = acc * 2;
  endtask

  int a = 10;
  int d = 0;
  initial begin
    xfer(5, a, d);
    $display("t=%0t a=%0d d=%0d", $time, a, d);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["t=2 a=15 d=30"]);
}

#[test]
fn f5_t1_task_ref_argument_update() {
    let src = r#"
module f5_t1_4;
  task automatic bump_ref(ref int target, input int step);
    #3 target = target + step;
    #2 target = target * 2;
  endtask

  int v = 4;
  initial begin
    bump_ref(v, 6);
    $display("t=%0t v=%0d", $time, v);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["t=5 v=20"]);
}

#[test]
fn f5_t1_task_early_return() {
    let src = r#"
module f5_t1_5;
  task automatic maybe_wait(input logic abort_now, output int status);
    status = 99;
    if (abort_now) return;
    #10 status = 42;
  endtask

  int s0, s1;
  initial begin
    maybe_wait(1'b1, s0);
    $display("t0=%0t s0=%0d", $time, s0);
    maybe_wait(1'b0, s1);
    $display("t1=%0t s1=%0d", $time, s1);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 50), vec!["t0=0 s0=99", "t1=10 s1=42"]);
}

#[test]
fn f5_t2_task_calling_nested_task_with_delays() {
    let src = r#"
module f5_t2_1;
  logic clk = 0;
  always #5 clk = ~clk;

  task automatic inner_step(input int x, output int y);
    @(posedge clk);
    y = x + 3;
  endtask

  task automatic outer_seq(input int seed, output int total);
    int t1, t2;
    inner_step(seed, t1);
    inner_step(t1, t2);
    total = t2 * 10;
  endtask

  int res;
  initial begin
    outer_seq(4, res);
    $display("t=%0t res=%0d", $time, res);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 50), vec!["t=15 res=100"]);
}

#[test]
fn f5_t2_two_concurrent_processes_calling_automatic_task() {
    let src = r#"
module f5_t2_2;
  task automatic compute_delayed(input int base, input int dly, output int out_v);
    int local_tmp;
    local_tmp = base * 2;
    #(dly) out_v = local_tmp + 1;
  endtask

  int r1 = 0, r2 = 0;
  logic done1 = 0, done2 = 0;

  initial begin
    compute_delayed(10, 10, r1);
    done1 = 1;
  end

  initial begin
    compute_delayed(30, 4, r2);
    done2 = 1;
  end

  initial begin
    #15 $display("r1=%0d r2=%0d d1=%b d2=%b", r1, r2, done1, done2);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 50), vec!["r1=21 r2=61 d1=1 d2=1"]);
}

#[test]
fn f5_t2_task_static_local_retention() {
    let src = r#"
module f5_t2_3;
  task count_call(output int seq);
    static int calls = 0;
    calls = calls + 1;
    #1 seq = calls;
  endtask

  int c1, c2, c3;
  initial begin
    count_call(c1);
    count_call(c2);
    count_call(c3);
    $display("c=%0d,%0d,%0d t=%0t", c1, c2, c3, $time);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["c=1,2,3 t=3"]);
}

#[test]
fn f5_t2_task_calling_function_and_nba_write() {
    let src = r#"
module f5_t2_4;
  logic clk = 0;
  logic [7:0] reg_q = 8'd0;
  always #5 clk = ~clk;

  function automatic logic [7:0] encode(logic [3:0] n);
    return {n, ~n};
  endfunction

  task automatic load_reg(input logic [3:0] nib);
    @(posedge clk);
    reg_q <= encode(nib);
  endtask

  initial begin
    load_reg(4'hA);
    #1 $display("t=%0t q=%h", $time, reg_q);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 30), vec!["t=6 q=a5"]);
}

#[test]
fn f5_t2_task_default_and_named_args() {
    let src = r#"
module f5_t2_5;
  task automatic calc(input int a = 3, input int b = 7, output int sum);
    #1 sum = a * 10 + b;
  endtask

  int s1, s2;
  initial begin
    calc(.b(9), .sum(s1));
    calc(.sum(s2), .a(5), .b(2));
    $display("s1=%0d s2=%0d", s1, s2);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["s1=39 s2=52"]);
}

// ============================================================================
// F6: Packed struct Member Reads/Writes (Tier 1 & Tier 2)
// ============================================================================

#[test]
fn f6_t1_typedef_struct_packed_msb_first_layout() {
    let src = r#"
module f6_t1_1;
  typedef struct packed {
    logic [3:0] a;
    logic [7:0] b;
    logic [3:0] c;
  } pkt_t;

  pkt_t p;
  initial begin
    p = 16'hA53C;
    $display("a=%h b=%h c=%h", p.a, p.b, p.c);
    p.a = 4'h1;
    p.b = 8'hFE;
    p.c = 4'h9;
    $display("raw=%h", p);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["a=a b=53 c=c", "raw=1fe9"]);
}

#[test]
fn f6_t1_inline_struct_packed_blocking_and_nba() {
    let src = r#"
module f6_t1_2;
  struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } s;

  initial begin
    s.hi = 4'h3;
    s.lo = 4'hC;
    $display("blk=%h", s);
    s.hi <= 4'hD;
    s.lo <= 4'h2;
    $display("pre=%h", s);
    #1 $display("nba=%h", s);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["blk=3c", "pre=3c", "nba=d2"]);
}

#[test]
fn f6_t1_nested_packed_struct_member_rw() {
    let src = r#"
module f6_t1_3;
  typedef struct packed {
    logic [3:0] tag;
    logic [3:0] flags;
  } hdr_t;

  typedef struct packed {
    hdr_t       hdr;
    logic [7:0] payload;
  } frame_t;

  frame_t f;
  initial begin
    f = 16'h0000;
    f.hdr.tag   = 4'hA;
    f.hdr.flags = 4'h5;
    f.payload   = 8'h7E;
    $display("tag=%h flags=%h pay=%h all=%h", f.hdr.tag, f.hdr.flags, f.payload, f);
    f.hdr.flags = 4'h9;
    f.hdr.tag[1:0] = 2'b01;
    $display("mod=%h", f);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 10),
        vec!["tag=a flags=5 pay=7e all=a57e", "mod=997e"]
    );
}

#[test]
fn f6_t1_struct_field_bit_and_part_select_rw() {
    let src = r#"
module f6_t1_4;
  typedef struct packed {
    logic [3:0] hi;
    logic [7:0] mid;
    logic [3:0] lo;
  } word_t;

  word_t s;
  initial begin
    s = 16'h1234;
    s.mid[3:0] = 4'hF;
    $display("p1=%h", s);
    s.mid[7] = 1'b1;
    $display("p2=%h bit=%b", s, s.mid[7]);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["p1=12f4", "p2=1af4 bit=1"]);
}

#[test]
fn f6_t1_assign_patterns_positional_named_default() {
    let src = r#"
module f6_t1_5;
  typedef struct packed {
    logic [3:0] a;
    logic [7:0] b;
    logic [3:0] c;
  } rec_t;

  rec_t r_pos, r_named, r_def;
  initial begin
    r_pos   = '{4'h1, 8'h23, 4'h4};
    r_named = '{c: 4'hF, a: 4'hA, b: 8'h55};
    r_def   = '{a: 4'hA, default: '0};
    $display("pos=%h named=%h def=%h", r_pos, r_named, r_def);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["pos=1234 named=a55f def=a000"]);
}

#[test]
fn f6_t2_one_level_and_two_level_signed_field_signedness() {
    // IEEE 1800-2023 §7.2.1: packed struct signedness applies to whole struct if `signed`,
    // while each field retains its own declared signedness across 1 and 2 levels of nesting.
    let src = r#"
module f6_t2_1;
  typedef struct packed {
    logic signed [3:0] s4;
    logic [3:0]        u4;
  } inner_t;

  typedef struct packed {
    inner_t            inner;
    logic signed [7:0] payload;
  } outer_t;

  typedef struct packed signed {
    logic [3:0] hi;
    logic [3:0] lo;
  } whole_signed_t;

  inner_t s_in;
  outer_t o;
  whole_signed_t ws;

  initial begin
    s_in = '{s4: -4'sd5, u4: 4'd12};
    o.inner = s_in;
    o.payload = -8'sd20;
    ws = 8'hF1;
    $display("l1 s4=%0d u4=%0d lt=%0d", s_in.s4, s_in.u4, (s_in.s4 < 0));
    $display("l2 s4=%0d pay=%0d lt=%0d", o.inner.s4, o.payload, (o.inner.s4 < 0));
    $display("ws=%0d", ws);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 10),
        vec!["l1 s4=-5 u4=12 lt=1", "l2 s4=-5 pay=-20 lt=1", "ws=-15",]
    );
}

#[test]
fn f6_t2_struct_passed_to_and_returned_from_function() {
    let src = r#"
module f6_t2_2;
  typedef struct packed {
    logic [3:0] op;
    logic [7:0] val;
  } cmd_t;

  function automatic cmd_t make_cmd(logic [3:0] op, logic [7:0] val);
    cmd_t c;
    c.op  = op;
    c.val = val + 8'd1;
    return c;
  endfunction

  function automatic logic [7:0] eval_cmd(cmd_t c);
    return (c.op == 4'h1) ? (c.val << 1) : c.val;
  endfunction

  cmd_t cmd;
  initial begin
    cmd = make_cmd(4'h1, 8'd10);
    $display("cmd=%h out=%0d", cmd, eval_cmd(cmd));
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["cmd=10b out=22"]);
}

#[test]
fn f6_t2_continuous_assign_reading_struct_field() {
    let src = r#"
module f6_t2_3;
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } pair_t;

  pair_t p = 16'h0304;
  logic [7:0] sum;
  assign sum = p.a + p.b;

  initial begin
    #1 $display("s0=%0d", sum);
    p.a = 8'd20;
    #1 $display("s1=%0d", sum);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["s0=7", "s1=24"]);
}

#[test]
fn f6_t2_4state_xz_preservation_in_struct_fields() {
    let src = r#"
module f6_t2_4;
  typedef struct packed {
    logic [3:0] a;
    logic [7:0] mid;
    logic [3:0] c;
  } s_t;

  s_t s;
  initial begin
    s = 16'hA005;
    s.mid[3:0] = 4'b10xz;
    $display("a=%b mid=%b c=%b", s.a, s.mid, s.c);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["a=1010 mid=000010xz c=0101"]);
}

#[test]
fn f6_t2_wide_struct_over_64_bits() {
    let src = r#"
module f6_t2_5;
  typedef struct packed {
    logic [15:0] hdr;
    logic [63:0] body;
  } wide_t;

  wide_t w;
  initial begin
    w.hdr  = 16'hBEEF;
    w.body = 64'h0123_4567_89AB_CDEF;
    w.body[31:16] = 16'hCAFE;
    $display("hdr=%h body=%h", w.hdr, w.body);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 10),
        vec!["hdr=beef body=01234567cafecdef"]
    );
}

// ============================================================================
// F7: Fixed-Size Unpacked Arrays (mem[idx]) (Tier 1 & Tier 2)
// ============================================================================

#[test]
fn f7_t1_1d_ascending_and_shorthand_size() {
    let src = r#"
module f7_t1_1;
  logic [7:0] a [0:3];
  logic [7:0] b [4];
  initial begin
    for (int i = 0; i < 4; i++) begin
      a[i] = 8'h10 + i[7:0];
      b[i] = 8'hA0 + i[7:0];
    end
    $display("a=%h,%h,%h,%h b=%h,%h,%h,%h",
             a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["a=10,11,12,13 b=a0,a1,a2,a3"]);
}

#[test]
fn f7_t1_1d_descending_bounds() {
    let src = r#"
module f7_t1_2;
  logic [7:0] d [7:0];
  initial begin
    for (int i = 0; i < 8; i++) begin
      d[i] = 8'h30 + i[7:0];
    end
    $display("d=%h,%h,%h,%h", d[7], d[5], d[2], d[0]);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["d=37,35,32,30"]);
}

#[test]
fn f7_t1_2d_unpacked_array_rw() {
    let src = r#"
module f7_t1_3;
  logic [7:0] m2d [0:1][0:3];
  initial begin
    for (int r = 0; r < 2; r++) begin
      for (int c = 0; c < 4; c++) begin
        m2d[r][c] = {r[3:0], c[3:0]};
      end
    end
    $display("r0=%h,%h,%h,%h r1=%h,%h,%h,%h",
             m2d[0][0], m2d[0][1], m2d[0][2], m2d[0][3],
             m2d[1][0], m2d[1][1], m2d[1][2], m2d[1][3]);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["r0=00,01,02,03 r1=10,11,12,13"]);
}

#[test]
fn f7_t1_unpacked_array_of_packed_structs() {
    let src = r#"
module f7_t1_4;
  typedef struct packed {
    logic [3:0] tag;
    logic [7:0] mid;
    logic [3:0] flags;
  } entry_t;

  entry_t tbl [0:3];
  int idx = 1;
  initial begin
    tbl[0] = 16'h1234;
    tbl[1] = 16'h5678;
    tbl[2] = 16'h9ABC;
    tbl[3] = 16'hDEF0;
    tbl[0].mid[3:0] = 4'hF;
    tbl[idx].tag = 4'hA;
    $display("t0=%h t1=%h t2=%h t3=%h", tbl[0], tbl[1], tbl[2], tbl[3]);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 10),
        vec!["t0=12f4 t1=a678 t2=9abc t3=def0"]
    );
}

#[test]
fn f7_t1_array_element_bit_part_select_and_nba() {
    let src = r#"
module f7_t1_5;
  logic [7:0] mem [0:3];
  int idx = 2;
  initial begin
    mem[0] = 8'h11;
    mem[1] = 8'h22;
    mem[2] = 8'h33;
    mem[3] = 8'h44;
    mem[idx][3:0] <= 4'hA;
    mem[1][7] <= 1'b1;
    #1 $display("m1=%h m2=%h bit=%b", mem[1], mem[2], mem[2][3]);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["m1=a2 m2=3a bit=1"]);
}

#[test]
fn f7_t2_oob_read_4state_x_and_2state_0() {
    let src = r#"
module f7_t2_1;
  logic [7:0] a4 [0:3];
  bit   [7:0] a2 [0:3];
  logic [7:0] m2d [0:1][0:3];
  int neg_idx = -1;
  int hi_idx  = 9;
  initial begin
    a4[0] = 8'hAA;
    a2[0] = 8'hBB;
    m2d[0][0] = 8'hCC;
    $display("o4_hi=%b o4_neg=%b o2_hi=%b o2_neg=%b m2d=%b",
             a4[hi_idx], a4[neg_idx], a2[hi_idx], a2[neg_idx], m2d[2][0]);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 10),
        vec!["o4_hi=xxxxxxxx o4_neg=xxxxxxxx o2_hi=00000000 o2_neg=00000000 m2d=xxxxxxxx"]
    );
}

#[test]
fn f7_t2_xz_index_read_4state_and_2state() {
    let src = r#"
module f7_t2_2;
  logic [3:0] a4 [0:3];
  bit   [3:0] a2 [0:3];
  logic [1:0] ix = 2'b1x;
  logic [1:0] iz = 2'b0z;
  initial begin
    for (int i = 0; i < 4; i++) begin
      a4[i] = i[3:0];
      a2[i] = i[3:0];
    end
    $display("r4x=%b r4z=%b r2x=%b r2z=%b", a4[ix], a4[iz], a2[ix], a2[iz]);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 10),
        vec!["r4x=xxxx r4z=xxxx r2x=0000 r2z=0000"]
    );
}

#[test]
fn f7_t2_oob_and_xz_index_write_silently_ignored() {
    let src = r#"
module f7_t2_3;
  logic [7:0] mem [0:3];
  logic [2:0] ix = 3'b01x;
  int neg = -2;
  int oob = 7;
  initial begin
    mem[0] = 8'h10;
    mem[1] = 8'h20;
    mem[2] = 8'h30;
    mem[3] = 8'h40;
    mem[oob] = 8'hFF;
    mem[neg] = 8'hEE;
    mem[ix]  = 8'hDD;
    $display("all=%h,%h,%h,%h", mem[0], mem[1], mem[2], mem[3]);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 10), vec!["all=10,20,30,40"]);
}

#[test]
fn f7_t2_non_zero_based_bounds_mapping() {
    let src = r#"
module f7_t2_4;
  logic [7:0] asc [2:5];
  logic [7:0] desc [10:7];
  initial begin
    asc[2] = 8'hA2;
    asc[5] = 8'hA5;
    desc[10] = 8'hDA;
    desc[7]  = 8'hD7;
    $display("asc=%h,%h oob=%b desc=%h,%h oob2=%b",
             asc[2], asc[5], asc[0], desc[10], desc[7], desc[6]);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 10),
        vec!["asc=a2,a5 oob=xxxxxxxx desc=da,d7 oob2=xxxxxxxx"]
    );
}

#[test]
fn f7_t2_continuous_assign_fanout_on_array_write() {
    let src = r#"
module f7_t2_5;
  logic [7:0] mem [0:3];
  logic [1:0] idx = 2'd1;
  logic [7:0] out_v;
  assign out_v = mem[idx];
  initial begin
    mem[1] = 8'h5A;
    mem[2] = 8'hC3;
    #1 $display("o0=%h", out_v);
    mem[1] = 8'h99;
    #1 $display("o1=%h", out_v);
    idx = 2'd2;
    #1 $display("o2=%h", out_v);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["o0=5a", "o1=99", "o2=c3"]);
}

// ============================================================================
// F8: $readmemh / $readmemb (Tier 1 & Tier 2)
// ============================================================================

#[test]
fn f8_t1_readmemh_2arg_ascending_and_descending() {
    let hex_path = unique_temp_path("f8_t1_1", "hex");
    std::fs::write(&hex_path, "11 22 33 44\n55 66 77 88\n").unwrap();
    let src = format!(
        r#"
module f8_t1_1;
  logic [7:0] asc [0:7];
  logic [7:0] desc [7:0];
  initial begin
    $readmemh("{p}", asc);
    $readmemh("{p}", desc);
    $display("asc=%h,%h,%h,%h", asc[0], asc[1], asc[6], asc[7]);
    $display("desc=%h,%h,%h,%h", desc[0], desc[1], desc[6], desc[7]);
    $finish;
  end
endmodule
"#,
        p = hex_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&hex_path);
    assert_eq!(lines, vec!["asc=11,22,77,88", "desc=11,22,77,88"]);
}

#[test]
fn f8_t1_readmemb_2arg_binary_with_xz_and_underscores() {
    let bin_path = unique_temp_path("f8_t1_2", "bin");
    std::fs::write(&bin_path, "1010_0101\n01xz_xz10\n1111_0000\n10??_0101\n").unwrap();
    let src = format!(
        r#"
module f8_t1_2;
  logic [7:0] mem [0:3];
  initial begin
    $readmemb("{p}", mem);
    $display("m0=%b m1=%b m2=%b m3=%b", mem[0], mem[1], mem[2], mem[3]);
    $finish;
  end
endmodule
"#,
        p = bin_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&bin_path);
    assert_eq!(
        lines,
        vec!["m0=10100101 m1=01xzxz10 m2=11110000 m3=10zz0101"]
    );
}

#[test]
fn f8_t1_readmem_3arg_start_offset() {
    let hex_path = unique_temp_path("f8_t1_3", "hex");
    std::fs::write(&hex_path, "aa bb cc dd\n").unwrap();
    let src = format!(
        r#"
module f8_t1_3;
  logic [7:0] mem [0:7];
  initial begin
    for (int i = 0; i < 8; i++) mem[i] = 8'h00;
    $readmemh("{p}", mem, 3);
    $display("m=%h,%h,%h,%h,%h,%h,%h,%h",
             mem[0], mem[1], mem[2], mem[3], mem[4], mem[5], mem[6], mem[7]);
    $finish;
  end
endmodule
"#,
        p = hex_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&hex_path);
    assert_eq!(lines, vec!["m=00,00,00,aa,bb,cc,dd,00"]);
}

#[test]
fn f8_t1_readmem_4arg_start_lt_and_gt_finish() {
    let hex_path = unique_temp_path("f8_t1_4", "hex");
    std::fs::write(&hex_path, "11 22 33 44 55 66\n").unwrap();
    let src = format!(
        r#"
module f8_t1_4;
  logic [7:0] m_fwd [0:7];
  logic [7:0] m_rev [0:7];
  initial begin
    for (int i = 0; i < 8; i++) begin
      m_fwd[i] = 8'h00;
      m_rev[i] = 8'h00;
    end
    $readmemh("{p}", m_fwd, 2, 4);
    $readmemh("{p}", m_rev, 6, 2);
    $display("fwd=%h,%h,%h,%h,%h,%h",
             m_fwd[1], m_fwd[2], m_fwd[3], m_fwd[4], m_fwd[5], m_fwd[6]);
    $display("rev=%h,%h,%h,%h,%h,%h,%h",
             m_rev[1], m_rev[2], m_rev[3], m_rev[4], m_rev[5], m_rev[6], m_rev[7]);
    $finish;
  end
endmodule
"#,
        p = hex_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&hex_path);
    assert_eq!(
        lines,
        vec!["fwd=00,11,22,33,00,00", "rev=00,55,44,33,22,11,00",]
    );
}

#[test]
fn f8_t1_readmem_at_addr_and_line_comments() {
    let hex_path = unique_temp_path("f8_t1_5", "hex");
    std::fs::write(
        &hex_path,
        "// header comment\n@2 1a_bc de // inline comment\n@6 z5\n",
    )
    .unwrap();
    let src = format!(
        r#"
module f8_t1_5;
  logic [7:0] mem [0:7];
  initial begin
    for (int i = 0; i < 8; i++) mem[i] = 8'h00;
    $readmemh("{p}", mem);
    $display("m=%h,%h,%h,%h,%h,%h,%h,%h",
             mem[0], mem[1], mem[2], mem[3], mem[4], mem[5], mem[6], mem[7]);
    $finish;
  end
endmodule
"#,
        p = hex_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&hex_path);
    assert_eq!(lines, vec!["m=00,00,bc,de,00,00,z5,00"]);
}

#[test]
fn f8_t2_readmem_block_comments_single_and_multiline() {
    // IEEE 1800-2023 §21.4: both `//` and `/* ... */` (single-line & multiline) are comments.
    let hex_path = unique_temp_path("f8_t2_1_h", "hex");
    let bin_path = unique_temp_path("f8_t2_1_b", "bin");
    std::fs::write(
        &hex_path,
        "/* leading block */ 12 /* mid */ 34\n/* multi\nline comment @0 ff\n*/ @3 ab\n",
    )
    .unwrap();
    std::fs::write(
        &bin_path,
        "/* b0 */ 1010_0001\n/* skip\n0000_0000\n*/ 0101_1110\n",
    )
    .unwrap();
    let src = format!(
        r#"
module f8_t2_1;
  logic [7:0] mh [0:3];
  logic [7:0] mb [0:1];
  initial begin
    for (int i = 0; i < 4; i++) mh[i] = 8'h00;
    $readmemh("{ph}", mh);
    $readmemb("{pb}", mb);
    $display("mh=%h,%h,%h,%h mb=%b,%b",
             mh[0], mh[1], mh[2], mh[3], mb[0], mb[1]);
    $finish;
  end
endmodule
"#,
        ph = hex_path.display(),
        pb = bin_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&hex_path);
    let _ = std::fs::remove_file(&bin_path);
    assert_eq!(lines, vec!["mh=12,34,00,ab mb=10100001,01011110"]);
}

#[test]
fn f8_t2_readmem_2d_unpacked_array() {
    let hex_path = unique_temp_path("f8_t2_2", "hex");
    std::fs::write(&hex_path, "01 02 03 04\n05 06 07 08\n").unwrap();
    let src = format!(
        r#"
module f8_t2_2;
  logic [7:0] m2d [0:1][0:3];
  initial begin
    $readmemh("{p}", m2d);
    $display("r0=%h,%h,%h,%h r1=%h,%h,%h,%h",
             m2d[0][0], m2d[0][1], m2d[0][2], m2d[0][3],
             m2d[1][0], m2d[1][1], m2d[1][2], m2d[1][3]);
    $finish;
  end
endmodule
"#,
        p = hex_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&hex_path);
    assert_eq!(lines, vec!["r0=01,02,03,04 r1=05,06,07,08"]);
}

#[test]
fn f8_t2_readmem_truncation_and_missing_file_sim_error() {
    let hex_path = unique_temp_path("f8_t2_3_ok", "hex");
    std::fs::write(&hex_path, "dead_beef xx\n").unwrap();
    let ok_src = format!(
        r#"
module f8_t2_3_ok;
  logic [7:0] mem [0:1];
  initial begin
    $readmemh("{p}", mem);
    $display("m0=%h m1=%b", mem[0], mem[1]);
    $finish;
  end
endmodule
"#,
        p = hex_path.display()
    );
    let lines = run_sv_lines(&ok_src, 10);
    let _ = std::fs::remove_file(&hex_path);
    assert_eq!(lines, vec!["m0=ef m1=xxxxxxxx"]);

    let missing_path = unique_temp_path("f8_t2_3_missing", "hex");
    let _ = std::fs::remove_file(&missing_path);
    let err_src = format!(
        r#"
module f8_t2_3_err;
  logic [7:0] mem [0:1];
  initial begin
    $readmemh("{p}", mem);
    $finish;
  end
endmodule
"#,
        p = missing_path.display()
    );
    let err = simulate(&err_src, 10).unwrap_err();
    assert_ne!(err.to_string(), "");
}

#[test]
fn f8_t2_readmem_relative_path_via_cli_cwd() {
    let case_dir = unique_temp_dir("f8_t2_4");
    std::fs::write(case_dir.join("fw.hex"), "ca fe ba be\n").unwrap();
    let sv_path = case_dir.join("top.sv");
    std::fs::write(
        &sv_path,
        r#"
module top;
  logic [7:0] mem [0:3];
  initial begin
    $readmemh("fw.hex", mem);
    $display("fw=%h%h%h%h", mem[0], mem[1], mem[2], mem[3]);
    $finish;
  end
endmodule
"#,
    )
    .unwrap();

    let bin = env!("CARGO_BIN_EXE_svrun");
    let out = Command::new(bin)
        .current_dir(&case_dir)
        .args(["top.sv", "--json"])
        .output()
        .unwrap();
    let _ = std::fs::remove_dir_all(&case_dir);

    assert!(out.status.success());
    let stdout = String::from_utf8(out.stdout).unwrap();
    assert!(stdout.contains("\"stdout\":\"fw=cafebabe"));
}

#[test]
fn f8_t2_readmem_at_runtime_nonzero_time_triggers_comb() {
    let hex_path = unique_temp_path("f8_t2_5", "hex");
    std::fs::write(&hex_path, "00 7e\n").unwrap();
    let src = format!(
        r#"
module f8_t2_5;
  logic [7:0] mem [0:1];
  logic [7:0] out_v;
  assign out_v = mem[1];
  initial begin
    mem[0] = 8'h00;
    mem[1] = 8'h11;
    #5 $display("pre=%h", out_v);
    #5 $readmemh("{p}", mem);
    #1 $display("post=%h", out_v);
    $finish;
  end
endmodule
"#,
        p = hex_path.display()
    );
    let lines = run_sv_lines(&src, 30);
    let _ = std::fs::remove_file(&hex_path);
    assert_eq!(lines, vec!["pre=11", "post=7e"]);
}

// ============================================================================
// F9: Optional FST Waveform Sink (Tier 1 & Tier 2 + disabled-feature checks)
// ============================================================================

#[cfg(feature = "fst")]
#[test]
fn f9_t1_sim_options_with_fst_header_and_hierarchy() {
    let src = r"
module top;
  logic clk = 0;
  logic [3:0] cnt = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 4'd1;
  initial begin
    #25 $finish;
  end
endmodule
";
    let fst_path = unique_temp_path("f9_t1_1", "fst");
    let opts = SimOptions::from_source("fst_basic.sv", src, 50).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);
    assert_eq!(res.end_time, 25);

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);

    assert_eq!(parsed.start_time, 0);
    assert_eq!(parsed.end_time, 25);
    assert!(parsed.var_count >= 2);
    assert!(parsed.scopes.iter().any(|s| s == "top"));
    assert_eq!(parsed.vars_by_path.get("top.clk").map(|v| v.1), Some(1));
    assert_eq!(parsed.vars_by_path.get("top.cnt").map(|v| v.1), Some(4));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t1_fst_initial_and_timed_transitions() {
    let src = r"
module top;
  logic clk = 0;
  logic [3:0] cnt = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 4'd1;
  initial begin
    #26 $finish;
  end
endmodule
";
    let fst_path = unique_temp_path("f9_t1_2", "fst");
    let opts = SimOptions::from_source("fst_time.sv", src, 50).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);

    let clk_idx = parsed.vars_by_path["top.clk"].0;
    let cnt_idx = parsed.vars_by_path["top.cnt"].0;
    let clk_events = &parsed.changes[&clk_idx];
    let cnt_events = &parsed.changes[&cnt_idx];

    assert!(clk_events.contains(&(0, "0".to_string())));
    assert!(clk_events.contains(&(5, "1".to_string())));
    assert!(clk_events.contains(&(10, "0".to_string())));
    assert!(clk_events.contains(&(15, "1".to_string())));
    assert!(cnt_events.contains(&(0, "0000".to_string())));
    assert!(cnt_events.contains(&(5, "0001".to_string())));
    assert!(cnt_events.contains(&(15, "0010".to_string())));
    assert!(cnt_events.contains(&(25, "0011".to_string())));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t1_fst_four_state_x_and_z_values() {
    let src = r"
module top;
  logic [3:0] d = 4'bzzzz;
  logic en = 0;
  wire [3:0] bus;
  bufif1 g[3:0] (bus, d, en);
  initial begin
    #5 en = 1; d = 4'b10xz;
    #5 d = 4'b0101;
    #5 en = 0;
    #5 $finish;
  end
endmodule
";
    let fst_path = unique_temp_path("f9_t1_3", "fst");
    let opts = SimOptions::from_source("fst_4state.sv", src, 50).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);

    let d_idx = parsed.vars_by_path["top.d"].0;
    let bus_idx = parsed.vars_by_path["top.bus"].0;
    let d_events = &parsed.changes[&d_idx];
    let bus_events = &parsed.changes[&bus_idx];
    assert!(d_events.contains(&(0, "zzzz".to_string())));
    assert!(d_events.contains(&(5, "10xz".to_string())));
    assert!(bus_events.contains(&(0, "zzzz".to_string())));
    assert!(bus_events.contains(&(5, "10xx".to_string())));
    assert!(bus_events.contains(&(10, "0101".to_string())));
    assert!(bus_events.contains(&(15, "zzzz".to_string())));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t1_fst_inout_submodule_scopes_and_vars() {
    let src = r"
module io_child (
  inout wire [3:0] p,
  input logic oe,
  input logic [3:0] d
);
  bufif1 g[3:0] (p, d, oe);
endmodule

module top;
  wire [3:0] bus;
  logic oe = 0;
  logic [3:0] d = 4'b1101;
  io_child u_sub (.p(bus), .oe(oe), .d(d));
  initial begin
    #5 oe = 1;
    #5 d = 4'b0010;
    #5 $finish;
  end
endmodule
";
    let fst_path = unique_temp_path("f9_t1_4", "fst");
    let opts = SimOptions::from_source("fst_hier.sv", src, 50).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);

    assert!(parsed.scopes.iter().any(|s| s == "top"));
    assert!(parsed.scopes.iter().any(|s| s == "top.u_sub"));
    assert_eq!(parsed.vars_by_path.get("top.bus").map(|v| v.1), Some(4));
    assert!(parsed.vars_by_path.contains_key("top.u_sub.oe"));

    let bus_idx = parsed.vars_by_path["top.bus"].0;
    let bus_events = &parsed.changes[&bus_idx];
    assert!(bus_events.contains(&(0, "zzzz".to_string())));
    assert!(bus_events.contains(&(5, "1101".to_string())));
    assert!(bus_events.contains(&(10, "0010".to_string())));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t1_cli_fst_flag_produces_valid_fst() {
    let sv_path = unique_temp_path("f9_t1_5", "sv");
    let fst_path = unique_temp_path("f9_t1_5", "fst");
    std::fs::write(
        &sv_path,
        r#"
module cli_fst_tb;
  logic clk = 0;
  logic [3:0] val = 4'hA;
  always #5 clk = ~clk;
  always_ff @(posedge clk) val <= ~val;
  initial begin
    #16 $display("val=%h", val);
    $finish;
  end
endmodule
"#,
    )
    .unwrap();

    let bin = env!("CARGO_BIN_EXE_svrun");
    let out = Command::new(bin)
        .args([
            sv_path.to_str().unwrap(),
            "--fst",
            fst_path.to_str().unwrap(),
            "--json",
        ])
        .output()
        .unwrap();
    let _ = std::fs::remove_file(&sv_path);

    assert!(out.status.success());
    let stdout = String::from_utf8(out.stdout).unwrap();
    assert!(stdout.contains("\"schema\":\"svrun.run/1\""));

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);
    assert_eq!(parsed.end_time, 16);
    let val_idx = parsed.vars_by_path["cli_fst_tb.val"].0;
    assert!(parsed.changes[&val_idx].contains(&(0, "1010".to_string())));
    assert!(parsed.changes[&val_idx].contains(&(5, "0101".to_string())));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t2_fst_t0_only_simulation() {
    let src = r#"
module top;
  logic [3:0] a = 4'b10xz;
  initial begin
    $display("a=%b", a);
    $finish;
  end
endmodule
"#;
    let fst_path = unique_temp_path("f9_t2_1", "fst");
    let opts = SimOptions::from_source("fst_t0.sv", src, 10).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.end_time, 0);

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);
    assert_eq!(parsed.start_time, 0);
    assert_eq!(parsed.end_time, 0);
    let a_idx = parsed.vars_by_path["top.a"].0;
    assert!(parsed.changes[&a_idx].contains(&(0, "10xz".to_string())));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t2_fst_packed_struct_and_wide_signal() {
    let src = r"
module top;
  typedef struct packed {
    logic [7:0]  tag;
    logic [63:0] data;
  } frame_t;
  frame_t pkt = 72'hA5_0000_0000_0000_0001;
  initial begin
    #5 pkt.tag = 8'h3C;
    pkt.data[7:0] = 8'hFF;
    #5 $finish;
  end
endmodule
";
    let fst_path = unique_temp_path("f9_t2_2", "fst");
    let opts = SimOptions::from_source("fst_wide.sv", src, 20).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);

    let (pkt_idx, pkt_len) = parsed.vars_by_path["top.pkt"];
    assert_eq!(pkt_len, 72);
    let events = &parsed.changes[&pkt_idx];
    assert_eq!(events[0].0, 0);
    assert_eq!(events[0].1.len(), 72);
    assert!(events
        .iter()
        .any(|(t, v)| *t == 5 && v.starts_with("00111100")));
    assert!(events
        .iter()
        .any(|(t, v)| *t == 5 && v.ends_with("11111111")));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t2_fst_and_vcd_simultaneous_tee() {
    let src = r"
module top;
  logic clk = 0;
  logic [3:0] q = 4'd0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) q <= q + 4'd2;
  initial #16 $finish;
endmodule
";
    let fst_path = unique_temp_path("f9_t2_3", "fst");
    let vcd_path = unique_temp_path("f9_t2_3", "vcd");
    let opts = SimOptions::from_source("fst_vcd.sv", src, 30)
        .with_fst(&fst_path)
        .with_vcd(&vcd_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);

    let vcd_text = std::fs::read_to_string(&vcd_path).unwrap();
    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&vcd_path);
    let _ = std::fs::remove_file(&fst_path);

    assert!(vcd_text.contains("$scope module top $end"));
    let q_idx = parsed.vars_by_path["top.q"].0;
    assert!(parsed.changes[&q_idx].contains(&(5, "0010".to_string())));
    assert!(parsed.changes[&q_idx].contains(&(15, "0100".to_string())));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t2_fst_with_trace_index_enabled() {
    let src = r"
module top;
  logic [3:0] a = 4'd1;
  logic [3:0] b;
  assign b = a + 4'd3;
  initial begin
    #10 a = 4'd5;
    #5 $finish;
  end
endmodule
";
    let fst_path = unique_temp_path("f9_t2_4", "fst");
    let opts = SimOptions::from_source("fst_idx.sv", src, 30)
        .with_fst(&fst_path)
        .with_trace_index(true);
    let mut sim = Simulator::from_options(&opts).unwrap();
    let out = sim.run(30).unwrap();
    assert_eq!(out.stop_reason, StopReason::Finished);

    let b_id = sim.resolve_signal("top.b").unwrap();
    let report = sim.why_changed(b_id, 10, 4);
    assert!(report.root_causes.iter().any(|r| r == "top.a"));

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);
    let b_idx = parsed.vars_by_path["top.b"].0;
    assert!(parsed.changes[&b_idx].contains(&(0, "0100".to_string())));
    assert!(parsed.changes[&b_idx].contains(&(10, "1000".to_string())));
}

#[cfg(feature = "fst")]
#[test]
fn f9_t2_fst_unwritable_path_returns_error() {
    let bad_path = PathBuf::from("/nonexistent_svrun_fst_dir_xyz/nested/out.fst");
    let opts = SimOptions::from_source("m.sv", "module m; initial $finish; endmodule", 10)
        .with_fst(&bad_path);
    let err = simulate_with(&opts).unwrap_err();
    assert_ne!(err.to_string(), "");
}

#[cfg(not(feature = "fst"))]
#[test]
fn f9_disabled_sim_options_with_fst_returns_error() {
    let fst_path = unique_temp_path("f9_disabled", "fst");
    let opts = SimOptions::from_source("m.sv", "module m; initial $finish; endmodule", 10)
        .with_fst(&fst_path);
    let err = simulate_with(&opts).unwrap_err();
    let msg = err.to_string().to_ascii_lowercase();
    assert!(msg.contains("fst"));
    let _ = std::fs::remove_file(&fst_path);
}

#[cfg(not(feature = "fst"))]
#[test]
fn f9_disabled_cli_fst_exits_with_usage() {
    let sv_path = unique_temp_path("f9_disabled_cli", "sv");
    let fst_path = unique_temp_path("f9_disabled_cli", "fst");
    std::fs::write(&sv_path, "module m; initial $finish; endmodule\n").unwrap();

    let bin = env!("CARGO_BIN_EXE_svrun");
    let out = Command::new(bin)
        .args([
            sv_path.to_str().unwrap(),
            "--fst",
            fst_path.to_str().unwrap(),
        ])
        .output()
        .unwrap();
    let _ = std::fs::remove_file(&sv_path);
    let _ = std::fs::remove_file(&fst_path);

    assert_eq!(out.status.code(), Some(i32::from(exit_code::USAGE)));
}

#[cfg(not(feature = "fst"))]
#[test]
fn f9_disabled_cli_fst_json_emits_error_schema() {
    let sv_path = unique_temp_path("f9_disabled_json", "sv");
    let fst_path = unique_temp_path("f9_disabled_json", "fst");
    std::fs::write(&sv_path, "module m; initial $finish; endmodule\n").unwrap();

    let bin = env!("CARGO_BIN_EXE_svrun");
    let out = Command::new(bin)
        .args([
            sv_path.to_str().unwrap(),
            "--fst",
            fst_path.to_str().unwrap(),
            "--json",
        ])
        .output()
        .unwrap();
    let _ = std::fs::remove_file(&sv_path);
    let _ = std::fs::remove_file(&fst_path);

    assert_eq!(out.status.code(), Some(i32::from(exit_code::USAGE)));
    let stdout = String::from_utf8(out.stdout).unwrap();
    assert!(stdout.contains("\"schema\":\"svrun.error/1\""));
}

// ============================================================================
// Tier 3: Cross-Feature Pairwise Combinations (>= 9 tests)
// ============================================================================

#[test]
fn tier3_f1_f2_tristate_gates_on_tri0_tri1_nets() {
    let src = r#"
module tier3_1;
  tri0 [3:0] n0;
  tri1 [3:0] n1;
  logic [3:0] d_a = 4'b1010;
  logic [3:0] d_b = 4'b0011;
  logic ea = 0, eb = 0;

  bufif1 ga[3:0] (n0, d_a, ea);
  notif0 gb[3:0] (n0, d_b, eb);
  bufif0 gc[3:0] (n1, d_a, ea);
  notif1 gd[3:0] (n1, d_b, eb);

  initial begin
    #1 $display("p0 n0=%b n1=%b", n0, n1);
    ea = 1;
    #1 $display("p1 n0=%b n1=%b", n0, n1);
    eb = 1;
    #1 $display("p2 n0=%b n1=%b", n0, n1);
    $finish;
  end
endmodule
"#;
    // ea=0,eb=0: n0=0000 (notif0 active with d_b=0011 -> ~0011=1100), wait eb=0 activates notif0!
    // Let's trace carefully:
    // ea=0, eb=0:
    //   n0: ga off (z), gb active (notif0, ~0011 = 1100) -> n0=1100
    //   n1: gc active (bufif0, d_a=1010), gd off (z) -> n1=1010
    // ea=1, eb=0:
    //   n0: ga active (1010), gb active (1100) -> 1xx0
    //   n1: gc off (z), gd off (z) -> tri1 -> 1111
    // ea=1, eb=1:
    //   n0: ga active (1010), gb off (z) -> 1010
    //   n1: gc off (z), gd active (~0011 = 1100) -> 1100
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "p0 n0=1100 n1=1010",
            "p1 n0=1xx0 n1=1111",
            "p2 n0=1010 n1=1100",
        ]
    );
}

#[test]
fn tier3_f1_f3_hierarchical_inout_with_tri0_tri1() {
    let src = r#"
module io_pull0 (inout tri0 [3:0] p, input logic oe, input logic [3:0] d);
  bufif1 g[3:0] (p, d, oe);
endmodule

module io_pull1 (inout tri1 [3:0] p, input logic oe, input logic [3:0] d);
  bufif1 g[3:0] (p, d, oe);
endmodule

module tier3_2;
  wire [3:0] b0, b1;
  logic oe0 = 0, oe1 = 0;
  io_pull0 u0 (.p(b0), .oe(oe0), .d(4'b1100));
  io_pull1 u1 (.p(b1), .oe(oe1), .d(4'b0011));
  initial begin
    #1 $display("idle b0=%b b1=%b", b0, b1);
    oe0 = 1; oe1 = 1;
    #1 $display("drv  b0=%b b1=%b", b0, b1);
    oe0 = 0; oe1 = 0;
    #1 $display("rel  b0=%b b1=%b", b0, b1);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec![
            "idle b0=0000 b1=1111",
            "drv  b0=1100 b1=0011",
            "rel  b0=0000 b1=1111",
        ]
    );
}

#[test]
fn tier3_f2_f3_hierarchical_inout_driven_by_gate_arrays() {
    let src = r#"
module xcvr (
  inout wire [3:0] bus,
  input logic [3:0] mask,
  input logic [3:0] tx,
  output logic [3:0] rx
);
  bufif1 drv[3:0] (bus, tx, mask);
  assign rx = bus;
endmodule

module tier3_3;
  wire [3:0] bus;
  logic [3:0] m0 = 4'b1100, m1 = 4'b0011;
  logic [3:0] rx0, rx1;
  xcvr u0 (.bus(bus), .mask(m0), .tx(4'b1010), .rx(rx0));
  xcvr u1 (.bus(bus), .mask(m1), .tx(4'b0101), .rx(rx1));
  initial begin
    #1 $display("split bus=%b rx0=%b rx1=%b", bus, rx0, rx1);
    m1 = 4'b1111;
    #1 $display("clash bus=%b", bus);
    $finish;
  end
endmodule
"#;
    assert_eq!(
        run_sv_lines(src, 20),
        vec!["split bus=1001 rx0=1001 rx1=1001", "clash bus=xx01"]
    );
}

#[test]
fn tier3_f4_f6_function_producing_and_consuming_packed_struct() {
    let src = r#"
module tier3_4;
  typedef struct packed {
    logic [3:0] op;
    logic [7:0] val;
  } pkt_t;

  function automatic pkt_t transform(pkt_t in_p, logic [3:0] new_op);
    pkt_t out_p;
    out_p.op  = new_op;
    out_p.val = (in_p.op == 4'h1) ? (in_p.val + 8'd10) : (in_p.val ^ 8'hFF);
    return out_p;
  endfunction

  pkt_t src_p = '{op: 4'h1, val: 8'd15};
  pkt_t dst_p;
  assign dst_p = transform(src_p, 4'h9);

  initial begin
    #1 $display("op=%h val=%0d", dst_p.op, dst_p.val);
    src_p.op = 4'h2;
    #1 $display("op=%h val=%h", dst_p.op, dst_p.val);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["op=9 val=25", "op=9 val=f0"]);
}

#[test]
fn tier3_f4_f7_function_reducing_unpacked_array() {
    let src = r#"
module tier3_5;
  logic [7:0] buf_mem [0:7];

  function automatic logic [7:0] xor_checksum(input int count);
    logic [7:0] acc;
    acc = 8'h00;
    for (int i = 0; i < count; i++) begin
      acc = acc ^ buf_mem[i];
    end
    return acc;
  endfunction

  initial begin
    for (int i = 0; i < 8; i++) begin
      buf_mem[i] = 8'h10 + i[7:0];
    end
    $display("csum=%h", xor_checksum(8));
    $finish;
  end
endmodule
"#;
    // 10^11^12^13^14^15^16^17 = 00
    assert_eq!(run_sv_lines(src, 10), vec!["csum=00"]);
}

#[test]
fn tier3_f5_f6_task_mutating_packed_struct_via_inout_ref() {
    let src = r#"
module tier3_6;
  typedef struct packed {
    logic [3:0] tag;
    logic [7:0] data;
  } msg_t;

  logic clk = 0;
  always #5 clk = ~clk;

  task automatic update_msg(inout msg_t m, ref logic [7:0] mirror, input logic [3:0] tag);
    @(posedge clk);
    m.tag = tag;
    m.data[3:0] = 4'hF;
    mirror = m.data;
  endtask

  msg_t m = '{tag: 4'h1, data: 8'h20};
  logic [7:0] mir = 8'h00;
  initial begin
    update_msg(m, mir, 4'hC);
    $display("tag=%h data=%h mir=%h", m.tag, m.data, mir);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 30), vec!["tag=c data=2f mir=2f"]);
}

#[test]
fn tier3_f5_f7_task_filling_and_draining_unpacked_array() {
    let src = r#"
module tier3_7;
  logic clk = 0;
  logic [7:0] mem [0:3];
  always #5 clk = ~clk;

  task automatic write_seq(input int n, output int written);
    written = 0;
    for (int i = 0; i < n; i++) begin
      if (i >= 4) return;
      @(posedge clk);
      mem[i] = 8'h40 + i[7:0];
      written = written + 1;
    end
  endtask

  int cnt;
  initial begin
    write_seq(6, cnt);
    $display("cnt=%0d m=%h,%h,%h,%h", cnt, mem[0], mem[1], mem[2], mem[3]);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 100), vec!["cnt=4 m=40,41,42,43"]);
}

#[test]
fn tier3_f6_f8_readmemh_into_array_of_packed_structs() {
    let hex_path = unique_temp_path("tier3_8", "hex");
    std::fs::write(&hex_path, "a510 3c21 ff09 00fe\n").unwrap();
    let src = format!(
        r#"
module tier3_8;
  typedef struct packed {{
    logic [7:0]        op;
    logic signed [7:0] imm;
  }} instr_t;

  instr_t rom [0:3];
  initial begin
    $readmemh("{p}", rom);
    $display("op0=%h imm0=%0d op2=%h imm2=%0d imm3=%0d",
             rom[0].op, rom[0].imm, rom[2].op, rom[2].imm, rom[3].imm);
    $finish;
  end
endmodule
"#,
        p = hex_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&hex_path);
    assert_eq!(lines, vec!["op0=a5 imm0=16 op2=ff imm2=9 imm3=-2"]);
}

#[test]
fn tier3_f7_f8_readmem_2d_and_oob_after_load() {
    let hex_path = unique_temp_path("tier3_9_h", "hex");
    let bin_path = unique_temp_path("tier3_9_b", "bin");
    std::fs::write(&hex_path, "@2 1a 2b 3c 4d\n").unwrap();
    std::fs::write(&bin_path, "1010_0001 0011_1100\n").unwrap();
    let src = format!(
        r#"
module tier3_9;
  logic [7:0] m2d [0:1][0:3];
  logic [7:0] flags [0:3];
  initial begin
    for (int r = 0; r < 2; r++)
      for (int c = 0; c < 4; c++)
        m2d[r][c] = 8'h00;
    for (int i = 0; i < 4; i++) flags[i] = 8'hFF;
    $readmemh("{ph}", m2d);
    $readmemb("{pb}", flags, 1, 2);
    $display("m2d=%h,%h,%h,%h|%h,%h oob=%b flg=%h,%b,%b,%h",
             m2d[0][0], m2d[0][2], m2d[0][3], m2d[1][0], m2d[1][1], m2d[1][2],
             m2d[2][0], flags[0], flags[1], flags[2], flags[3]);
    $finish;
  end
endmodule
"#,
        ph = hex_path.display(),
        pb = bin_path.display()
    );
    let lines = run_sv_lines(&src, 10);
    let _ = std::fs::remove_file(&hex_path);
    let _ = std::fs::remove_file(&bin_path);
    assert_eq!(
        lines,
        vec!["m2d=00,1a,2b,3c|4d,00 oob=xxxxxxxx flg=ff,10100001,00111100,ff"]
    );
}

#[test]
fn tier3_f3_f4_inout_bus_controlled_by_function() {
    let src = r#"
module master_port (
  inout wire [7:0] bus,
  input logic oe,
  input logic [7:0] data
);
  bufif1 g[7:0] (bus, data, oe);
endmodule

module tier3_10;
  function automatic logic [1:0] decode_oe(logic [1:0] sel);
    case (sel)
      2'd1: return 2'b01;
      2'd2: return 2'b10;
      default: return 2'b00;
    endcase
  endfunction

  wire [7:0] bus;
  logic [1:0] sel = 2'd0;
  logic [1:0] oes;
  assign oes = decode_oe(sel);

  master_port m0 (.bus(bus), .oe(oes[0]), .data(8'hA1));
  master_port m1 (.bus(bus), .oe(oes[1]), .data(8'hB2));

  initial begin
    #1 $display("s0=%b", bus);
    sel = 2'd1;
    #1 $display("s1=%h", bus);
    sel = 2'd2;
    #1 $display("s2=%h", bus);
    $finish;
  end
endmodule
"#;
    assert_eq!(run_sv_lines(src, 20), vec!["s0=zzzzzzzz", "s1=a1", "s2=b2"]);
}

#[cfg(feature = "fst")]
#[test]
fn tier3_f3_f6_f9_fst_inout_and_packed_struct() {
    let src = r"
module io_ep (
  inout wire [7:0] bus,
  input logic oe,
  input logic [7:0] d
);
  bufif1 g[7:0] (bus, d, oe);
endmodule

module top;
  typedef struct packed {
    logic       oe;
    logic [7:0] val;
  } drive_t;

  wire [7:0] bus;
  drive_t cfg = '{oe: 1'b0, val: 8'hA5};
  io_ep u_ep (.bus(bus), .oe(cfg.oe), .d(cfg.val));
  initial begin
    #5 cfg.oe = 1'b1;
    #5 cfg.val = 8'h5A;
    #5 $finish;
  end
endmodule
";
    let fst_path = unique_temp_path("tier3_11", "fst");
    let opts = SimOptions::from_source("tier3_fst.sv", src, 30).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);

    let bus_idx = parsed.vars_by_path["top.bus"].0;
    let cfg_idx = parsed.vars_by_path["top.cfg"].0;
    assert!(parsed.changes[&bus_idx].contains(&(0, "zzzzzzzz".to_string())));
    assert!(parsed.changes[&bus_idx].contains(&(5, "10100101".to_string())));
    assert!(parsed.changes[&bus_idx].contains(&(10, "01011010".to_string())));
    assert!(parsed.changes[&cfg_idx].contains(&(5, "110100101".to_string())));
}

// ============================================================================
// Tier 4: Real-World Application Scenarios (6 Scenarios)
// ============================================================================

const TIER4_S1_BUS_SV: &str = r#"
package bus_arb_pkg;
  function automatic logic [1:0] priority_grant(logic [1:0] req);
    if (req[0]) return 2'b01;
    if (req[1]) return 2'b10;
    return 2'b00;
  endfunction
endpackage

module bus_master (
  inout wire [7:0] data_bus,
  input logic      grant,
  input logic [7:0] tx_data,
  output logic [7:0] rx_data
);
  bufif1 drv[7:0] (data_bus, tx_data, grant);
  assign rx_data = data_bus;
endmodule

module tier4_s1_top;
  import bus_arb_pkg::*;
  tri1 [7:0] data_bus;
  logic [1:0] req = 2'b00;
  logic [1:0] grant;
  logic [7:0] rx0, rx1;

  assign grant = priority_grant(req);

  bus_master m0 (.data_bus(data_bus), .grant(grant[0]), .tx_data(8'hA1), .rx_data(rx0));
  bus_master m1 (.data_bus(data_bus), .grant(grant[1]), .tx_data(8'h5E), .rx_data(rx1));

  initial begin
    #1 $display("idle bus=%h rx0=%h rx1=%h", data_bus, rx0, rx1);
    req = 2'b11;
    #1 $display("m0   bus=%h rx0=%h rx1=%h", data_bus, rx0, rx1);
    req = 2'b10;
    #1 $display("m1   bus=%h rx0=%h rx1=%h", data_bus, rx0, rx1);
    req = 2'b00;
    #1 $display("rel  bus=%h", data_bus);
    $finish;
  end
endmodule
"#;

#[test]
fn tier4_s1_multi_master_tristate_shared_bus() {
    assert_eq!(
        run_sv_lines(TIER4_S1_BUS_SV, 30),
        vec![
            "idle bus=ff rx0=ff rx1=ff",
            "m0   bus=a1 rx0=a1 rx1=a1",
            "m1   bus=5e rx0=5e rx1=5e",
            "rel  bus=ff",
        ]
    );
}

#[test]
fn tier4_s2_rom_backed_instruction_fsm() {
    let rom_path = unique_temp_path("tier4_s2", "hex");
    // 16-bit instructions: [15:12]=op (1=LOAD,2=ADD,3=SUB,F=HALT), [11:8]=rd, [7:0]=imm
    std::fs::write(&rom_path, "100a 2005 3003 f000\n").unwrap();
    let src = format!(
        r#"
module tier4_s2_top;
  typedef struct packed {{
    logic [3:0] op;
    logic [3:0] rd;
    logic [7:0] imm;
  }} instr_t;

  function automatic logic [7:0] alu_exec(logic [3:0] op, logic [7:0] acc, logic [7:0] imm);
    case (op)
      4'h1: return imm;
      4'h2: return acc + imm;
      4'h3: return acc - imm;
      default: return acc;
    endcase
  endfunction

  logic clk = 0;
  always #5 clk = ~clk;

  instr_t rom [0:3];
  logic [1:0] pc = 2'd0;
  logic [7:0] acc = 8'd0;
  logic       halted = 1'b0;
  instr_t     cur_ir;

  assign cur_ir = rom[pc];

  always_ff @(posedge clk) begin
    if (!halted) begin
      if (cur_ir.op == 4'hF) begin
        halted <= 1'b1;
      end else begin
        acc <= alu_exec(cur_ir.op, acc, cur_ir.imm);
        pc  <= pc + 2'd1;
      end
    end
  end

  initial begin
    $readmemh("{p}", rom);
    while (!halted) @(posedge clk);
    #1 $display("pc=%0d acc=%0d halted=%b", pc, acc, halted);
    $finish;
  end
endmodule
"#,
        p = rom_path.display()
    );
    let lines = run_sv_lines(&src, 100);
    let _ = std::fs::remove_file(&rom_path);
    assert_eq!(lines, vec!["pc=3 acc=12 halted=1"]);
}

const TIER4_S3_GPIO_SV: &str = r#"
module gpio_pad (
  inout wire  pad,
  input logic out_val,
  input logic oe_n,
  output logic in_val
);
  notif0 drv_n (pad, ~out_val, oe_n);
  assign in_val = pad;
endmodule

module tier4_s3_top;
  tri0 [1:0] pd_pads;
  tri1 [1:0] pu_pads;
  logic [1:0] out_v = 2'b00;
  logic [1:0] oe_n  = 2'b11;
  logic [1:0] in_pd, in_pu;

  gpio_pad u_pd0 (.pad(pd_pads[0]), .out_val(out_v[0]), .oe_n(oe_n[0]), .in_val(in_pd[0]));
  gpio_pad u_pd1 (.pad(pd_pads[1]), .out_val(out_v[1]), .oe_n(oe_n[1]), .in_val(in_pd[1]));
  gpio_pad u_pu0 (.pad(pu_pads[0]), .out_val(out_v[0]), .oe_n(oe_n[0]), .in_val(in_pu[0]));
  gpio_pad u_pu1 (.pad(pu_pads[1]), .out_val(out_v[1]), .oe_n(oe_n[1]), .in_val(in_pu[1]));

  // External drive on pd_pads[1] via bufif1.
  logic ext_en = 0;
  bufif1 ext_drv (pd_pads[1], 1'b1, ext_en);

  initial begin
    #5 $display("idle pd=%b pu=%b", in_pd, in_pu);
    oe_n = 2'b10; out_v = 2'b01;
    #5 $display("drv0 pd=%b pu=%b", in_pd, in_pu);
    oe_n = 2'b01; out_v = 2'b00; ext_en = 1;
    #5 $display("cont pd=%b pu=%b", in_pd, in_pu);
    $finish;
  end
endmodule
"#;

#[test]
fn tier4_s3_gpio_pad_ring() {
    assert_eq!(
        run_sv_lines(TIER4_S3_GPIO_SV, 50),
        vec!["idle pd=00 pu=11", "drv0 pd=01 pu=11", "cont pd=x0 pu=01",]
    );
}

#[cfg(feature = "fst")]
#[test]
fn tier4_s3_gpio_pad_ring_fst_roundtrip() {
    let fst_path = unique_temp_path("tier4_s3_fst", "fst");
    let opts = SimOptions::from_source("gpio.sv", TIER4_S3_GPIO_SV, 50).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);

    assert!(parsed.scopes.iter().any(|s| s == "tier4_s3_top"));
    assert!(parsed.scopes.iter().any(|s| s == "tier4_s3_top.u_pd0"));
    let pulldown_idx = parsed.vars_by_path["tier4_s3_top.pd_pads"].0;
    let pullup_idx = parsed.vars_by_path["tier4_s3_top.pu_pads"].0;
    assert!(parsed.changes[&pulldown_idx].contains(&(0, "00".to_string())));
    assert!(parsed.changes[&pulldown_idx].contains(&(5, "01".to_string())));
    assert!(parsed.changes[&pulldown_idx].contains(&(10, "x0".to_string())));
    assert!(parsed.changes[&pullup_idx].contains(&(0, "11".to_string())));
    assert!(parsed.changes[&pullup_idx].contains(&(10, "01".to_string())));
}

#[test]
fn tier4_s4_packet_router_fifo() {
    let src = r#"
module tier4_s4_top;
  typedef struct packed {
    logic [3:0] dst;
    logic [3:0] len;
    logic [7:0] payload;
  } pkt_t;

  function automatic logic parity8(logic [7:0] d);
    return ^d;
  endfunction

  logic clk = 0;
  always #5 clk = ~clk;

  pkt_t fifo [0:7];
  int wr_ptr = 0, rd_ptr = 0, count = 0;

  task automatic enqueue(input pkt_t p, output logic ok);
    @(posedge clk);
    if (count >= 8) begin
      ok = 1'b0;
      return;
    end
    fifo[wr_ptr] = p;
    wr_ptr = (wr_ptr + 1) % 8;
    count = count + 1;
    ok = 1'b1;
  endtask

  task automatic dequeue(output pkt_t p, output logic ok);
    @(posedge clk);
    if (count == 0) begin
      ok = 1'b0;
      p = '0;
      return;
    end
    p = fifo[rd_ptr];
    rd_ptr = (rd_ptr + 1) % 8;
    count = count - 1;
    ok = 1'b1;
  endtask

  pkt_t out_p;
  logic ok1, ok2, ok3, ok_empty;
  initial begin
    dequeue(out_p, ok_empty);
    enqueue('{dst: 4'h2, len: 4'd4, payload: 8'hA3}, ok1);
    enqueue('{dst: 4'h5, len: 4'd8, payload: 8'h7F}, ok2);
    dequeue(out_p, ok3);
    $display("empty=%b ok=%b,%b,%b dst=%h pay=%h par=%b cnt=%0d",
             ok_empty, ok1, ok2, ok3, out_p.dst, out_p.payload, parity8(out_p.payload), count);
    $finish;
  end
endmodule
"#;
    // 8'hA3 = 1010_0011 -> parity = 0.
    assert_eq!(
        run_sv_lines(src, 100),
        vec!["empty=0 ok=1,1,1 dst=2 pay=a3 par=0 cnt=1"]
    );
}

#[test]
fn tier4_s5_dual_bank_memory_controller() {
    let b0_path = unique_temp_path("tier4_s5_b0", "bin");
    let b1_path = unique_temp_path("tier4_s5_b1", "hex");
    std::fs::write(&b0_path, "1010_0001 1011_0010 1100_0011 1101_0100\n").unwrap();
    std::fs::write(&b1_path, "e1 e2 e3 e4\n").unwrap();

    let src = format!(
        r#"
module mem_bank_bin (
  inout wire [7:0] dq,
  input logic      cs,
  input logic      we,
  input logic [1:0] addr
);
  logic [7:0] ram [0:3];
  logic [7:0] rdata;
  bufif1 drv[7:0] (dq, rdata, cs & ~we);
  assign rdata = ram[addr];

  initial begin
    $readmemb("{p0}", ram);
  end

  always @(*) begin
    if (cs && we) ram[addr] = dq;
  end
endmodule

module mem_bank_hex (
  inout wire [7:0] dq,
  input logic      cs,
  input logic      we,
  input logic [1:0] addr
);
  logic [7:0] ram [0:3];
  logic [7:0] rdata;
  bufif1 drv[7:0] (dq, rdata, cs & ~we);
  assign rdata = ram[addr];

  initial begin
    $readmemh("{p1}", ram);
  end

  always @(*) begin
    if (cs && we) ram[addr] = dq;
  end
endmodule

module tier4_s5_top;
  typedef struct packed {{
    logic       bank;
    logic [1:0] addr;
    logic [7:0] data;
  }} desc_t;

  wire [7:0] dq;
  logic cs0 = 0, cs1 = 0, we = 0;
  logic [1:0] addr = 2'd0;
  logic host_oe = 0;
  logic [7:0] host_d = 8'h00;

  bufif1 hdrv[7:0] (dq, host_d, host_oe);
  mem_bank_bin u_b0 (.dq(dq), .cs(cs0), .we(we), .addr(addr));
  mem_bank_hex u_b1 (.dq(dq), .cs(cs1), .we(we), .addr(addr));

  task automatic issue_write(input desc_t d, output int tx_id);
    static int seq = 0;
    seq = seq + 1;
    tx_id = seq;
    addr = d.addr;
    host_d = d.data;
    host_oe = 1;
    we = 1;
    cs0 = ~d.bank;
    cs1 = d.bank;
    #2;
    cs0 = 0; cs1 = 0; we = 0; host_oe = 0;
    #1;
  endtask

  task automatic issue_read(input logic bank, input logic [1:0] a, output logic [7:0] val);
    addr = a;
    we = 0;
    cs0 = ~bank;
    cs1 = bank;
    #2 val = dq;
    cs0 = 0; cs1 = 0;
    #1;
  endtask

  int id1;
  logic [7:0] r0, r1, r2;
  initial begin
    #1;
    issue_read(1'b0, 2'd2, r0);
    issue_read(1'b1, 2'd3, r1);
    issue_write('{{bank: 1'b1, addr: 2'd1, data: 8'h5A}}, id1);
    issue_read(1'b1, 2'd1, r2);
    $display("r0=%h r1=%h r2=%h id=%0d", r0, r1, r2, id1);
    $finish;
  end
endmodule
"#,
        p0 = b0_path.display(),
        p1 = b1_path.display()
    );
    let lines = run_sv_lines(&src, 100);
    let _ = std::fs::remove_file(&b0_path);
    let _ = std::fs::remove_file(&b1_path);
    assert_eq!(lines, vec!["r0=c3 r1=e4 r2=5a id=1"]);
}

fn build_tier4_s6_soc_sv(fw_path: &std::path::Path) -> String {
    format!(
        r#"
package soc_pkg;
  typedef struct packed {{
    logic       write;
    logic [3:0] addr;
    logic [7:0] data;
  }} bus_txn_t;

  function automatic logic [1:0] decode_slave(logic [3:0] addr);
    if (addr < 4'h8) return 2'b01;
    return 2'b10;
  endfunction
endpackage

module rom_slave (
  inout wire [7:0] dq,
  input logic      sel,
  input logic      we,
  input logic [2:0] addr
);
  logic [7:0] rom [0:7];
  logic [7:0] rdata;
  assign rdata = rom[addr];
  bufif1 drv[7:0] (dq, rdata, sel & ~we);
  initial begin
    $readmemh("{p}", rom);
  end
endmodule

module gpio_slave (
  inout wire [7:0] dq,
  input logic      sel,
  input logic      we,
  output logic [7:0] reg_out
);
  logic [7:0] latch_q = 8'h00;
  bufif1 drv[7:0] (dq, latch_q, sel & ~we);
  assign reg_out = latch_q;
  always @(*) begin
    if (sel && we) latch_q = dq;
  end
endmodule

module tier4_s6_top;
  import soc_pkg::*;
  logic clk = 0;
  always #5 clk = ~clk;

  tri0 [7:0] data_bus;
  logic [3:0] addr = 4'h0;
  logic we = 0;
  logic host_oe = 0;
  logic [7:0] host_d = 8'h00;
  logic [1:0] sel;
  logic [7:0] gpio_q;

  assign sel = decode_slave(addr);
  bufif1 host_drv[7:0] (data_bus, host_d, host_oe);

  rom_slave  u_rom  (.dq(data_bus), .sel(sel[0]), .we(we), .addr(addr[2:0]));
  gpio_slave u_gpio (.dq(data_bus), .sel(sel[1]), .we(we), .reg_out(gpio_q));

  task automatic run_txn(input bus_txn_t t, output logic [7:0] rd_val);
    @(posedge clk);
    addr = t.addr;
    we   = t.write;
    if (t.write) begin
      host_d  = t.data;
      host_oe = 1'b1;
    end else begin
      host_oe = 1'b0;
    end
    #1 rd_val = data_bus;
    @(posedge clk);
    host_oe = 1'b0;
    we      = 1'b0;
  endtask

  logic [7:0] v0, v1, v2;
  initial begin
    run_txn('{{write: 1'b0, addr: 4'h2, data: 8'h00}}, v0);
    run_txn('{{write: 1'b1, addr: 4'h8, data: v0 ^ 8'hFF}}, v1);
    run_txn('{{write: 1'b0, addr: 4'h8, data: 8'h00}}, v2);
    $display("rom2=%h gpio=%h rd_gpio=%h", v0, gpio_q, v2);
    $finish;
  end
endmodule
"#,
        p = fw_path.display()
    )
}

#[test]
fn tier4_s6_soc_peripheral_bus_all_features() {
    let fw_path = unique_temp_path("tier4_s6", "hex");
    std::fs::write(&fw_path, "10 20 5a 40 50 60 70 80\n").unwrap();
    let src = build_tier4_s6_soc_sv(&fw_path);
    let lines = run_sv_lines(&src, 200);
    let _ = std::fs::remove_file(&fw_path);
    assert_eq!(lines, vec!["rom2=5a gpio=a5 rd_gpio=a5"]);
}

#[cfg(feature = "fst")]
#[test]
fn tier4_s6_soc_peripheral_bus_fst_roundtrip() {
    let fw_path = unique_temp_path("tier4_s6_fst", "hex");
    let fst_path = unique_temp_path("tier4_s6_fst", "fst");
    std::fs::write(&fw_path, "10 20 5a 40 50 60 70 80\n").unwrap();
    let src = build_tier4_s6_soc_sv(&fw_path);

    let opts = SimOptions::from_source("soc_fst.sv", src, 200).with_fst(&fst_path);
    let res = simulate_with(&opts).unwrap();
    let _ = std::fs::remove_file(&fw_path);

    assert_eq!(res.stop_reason, StopReason::Finished);
    assert_eq!(res.stdout.trim(), "rom2=5a gpio=a5 rd_gpio=a5");

    let parsed = read_fst_summary(&fst_path);
    let _ = std::fs::remove_file(&fst_path);

    assert!(parsed.scopes.iter().any(|s| s == "tier4_s6_top"));
    assert!(parsed.scopes.iter().any(|s| s == "tier4_s6_top.u_rom"));
    assert!(parsed.scopes.iter().any(|s| s == "tier4_s6_top.u_gpio"));
    let bus_idx = parsed.vars_by_path["tier4_s6_top.data_bus"].0;
    let gpio_idx = parsed.vars_by_path["tier4_s6_top.gpio_q"].0;
    assert!(parsed.changes[&bus_idx]
        .iter()
        .any(|(_, v)| v == "01011010"));
    assert!(parsed.changes[&gpio_idx]
        .iter()
        .any(|(_, v)| v == "10100101"));
}

// ============================================================================
// Determinism: CpuScalar vs CpuParallel Bit-Exact Parity (#[cfg(feature = "parallel")])
// ============================================================================

#[cfg(feature = "parallel")]
#[test]
fn parallel_parity_r1_tristate_and_hierarchical_inout() {
    let src = r#"
module io_drv (inout wire [7:0] bus, input logic oe, input logic [7:0] d);
  bufif1 g[7:0] (bus, d, oe);
endmodule

module par_r1;
  tri [7:0] bus;
  tri0 [3:0] t0;
  tri1 [3:0] t1;
  logic oe0 = 0, oe1 = 0;
  logic [7:0] d0 = 8'hAA, d1 = 8'h55;
  logic [3:0] p0 = 4'bzzzz, p1 = 4'bzzzz;
  assign t0 = p0;
  assign t1 = p1;

  io_drv u0 (.bus(bus), .oe(oe0), .d(d0));
  io_drv u1 (.bus(bus), .oe(oe1), .d(d1));

  initial begin
    #1 $display("s0=%b t0=%b t1=%b", bus, t0, t1);
    oe0 = 1; p0 = 4'b1010;
    #1 $display("s1=%b t0=%b t1=%b", bus, t0, t1);
    oe1 = 1; p1 = 4'b0101;
    #1 $display("s2=%b t0=%b t1=%b", bus, t0, t1);
    oe0 = 0;
    #1 $display("s3=%b", bus);
    $finish;
  end
endmodule
"#;
    assert_scalar_parallel_parity(src, 30);
}

#[cfg(feature = "parallel")]
#[test]
fn parallel_parity_r2_functions_and_concurrent_tasks() {
    let src = r#"
module par_r2;
  logic clk = 0;
  always #5 clk = ~clk;

  function automatic int fact(int n);
    if (n <= 1) return 1;
    return n * fact(n - 1);
  endfunction

  function int acc(int x);
    static int s = 0;
    s = s + x;
    return s;
  endfunction

  task automatic wait_add(input int a, input int b, output int res);
    @(posedge clk);
    res = a + b;
  endtask

  int r1 = 0, r2 = 0;
  initial begin
    wait_add(fact(5), acc(3), r1);
  end
  initial begin
    wait_add(fact(4), acc(7), r2);
  end
  initial begin
    #20 $display("r1=%0d r2=%0d", r1, r2);
    $finish;
  end
endmodule
"#;
    assert_scalar_parallel_parity(src, 40);
}

#[cfg(feature = "parallel")]
#[test]
fn parallel_parity_r3_packed_structs_and_patterns() {
    let src = r#"
module par_r3;
  typedef struct packed {
    logic signed [3:0] s4;
    logic [3:0]        u4;
  } sub_t;

  typedef struct packed {
    sub_t       sub;
    logic [7:0] pay;
  } full_t;

  full_t a, b;
  logic [7:0] csum;
  assign csum = a.pay + b.pay;

  initial begin
    a = '{sub: '{s4: -4'sd5, u4: 4'hA}, pay: 8'h12};
    b = '{default: '0};
    b.pay[3:0] = 4'hF;
    #1 $display("a=%h s4=%0d b=%h csum=%h", a, a.sub.s4, b, csum);
    $finish;
  end
endmodule
"#;
    assert_scalar_parallel_parity(src, 20);
}

#[cfg(feature = "parallel")]
#[test]
fn parallel_parity_r4_unpacked_arrays_and_readmem() {
    let hex_path = unique_temp_path("par_r4_h", "hex");
    let bin_path = unique_temp_path("par_r4_b", "bin");
    std::fs::write(&hex_path, "11 22 33 44\n").unwrap();
    std::fs::write(&bin_path, "1010_0101 0101_1010\n").unwrap();

    let src = format!(
        r#"
module par_r4;
  logic [7:0] m_h [0:3];
  logic [7:0] m_b [0:1];
  logic [7:0] out_h;
  logic [1:0] idx = 2'd0;
  assign out_h = m_h[idx];

  initial begin
    $readmemh("{ph}", m_h);
    $readmemb("{pb}", m_b);
    for (int i = 0; i < 4; i++) begin
      idx = i[1:0];
      #1 $display("i=%0d h=%h", i, out_h);
    end
    $display("b=%b,%b", m_b[0], m_b[1]);
    $finish;
  end
endmodule
"#,
        ph = hex_path.display(),
        pb = bin_path.display()
    );
    assert_scalar_parallel_parity(&src, 30);
    let _ = std::fs::remove_file(&hex_path);
    let _ = std::fs::remove_file(&bin_path);
}

#[cfg(feature = "parallel")]
#[test]
fn parallel_parity_tier4_soc_bus() {
    let fw_path = unique_temp_path("par_t4_s6", "hex");
    std::fs::write(&fw_path, "10 20 5a 40 50 60 70 80\n").unwrap();
    let src = build_tier4_s6_soc_sv(&fw_path);
    assert_scalar_parallel_parity(&src, 200);
    let _ = std::fs::remove_file(&fw_path);
}

// ============================================================================
// Tier 5: White-Box Adversarial Hardening
// ============================================================================

#[cfg(all(feature = "parallel", feature = "fst"))]
#[test]
fn tier5_parallel_fst_content_roundtrip_parity() -> svrun::SimResult<()> {
    let src = r"
module top;
  logic [15:0] a = 16'h0001;
  logic [15:0] b = 16'h0002;
  logic [127:0] big;
  tri0 [3:0] pd;
  logic en = 0;

  assign big[31:0]   = {a, b};
  assign big[63:32]  = {~a, ~b};
  assign big[95:64]  = {b, a};
  assign big[127:96] = {32{en}};
  bufif1 g[3:0] (pd, 4'b1010, en);

  initial begin
    #5 a = 16'h1234; b = 16'h5678; en = 1;
    #5 a = 16'hABCD; en = 0;
    #5 $finish;
  end
endmodule
";
    let fst_s = unique_temp_path("tier5_par_fst_s", "fst");
    let fst_p = unique_temp_path("tier5_par_fst_p", "fst");

    let scalar_opts = SimOptions::from_source("par_fst.sv", src, 50)
        .with_execution(ExecutionConfig {
            backend: BackendKind::CpuScalar,
            ..ExecutionConfig::default()
        })
        .with_fst(&fst_s);
    let par_opts = SimOptions::from_source("par_fst.sv", src, 50)
        .with_execution(ExecutionConfig {
            backend: BackendKind::CpuParallel { threads: Some(4) },
            parallel_threshold: 1,
            ..ExecutionConfig::default()
        })
        .with_fst(&fst_p);

    let rs = simulate_with(&scalar_opts)?;
    let rp = simulate_with(&par_opts)?;
    assert_eq!(rs.stop_reason, StopReason::Finished);
    assert_eq!(rp.stop_reason, StopReason::Finished);
    assert_eq!(rs.end_time, 15);
    assert_eq!(rp.end_time, 15);

    let parsed_s = read_fst_summary(&fst_s);
    let parsed_p = read_fst_summary(&fst_p);
    let _ = std::fs::remove_file(&fst_s);
    let _ = std::fs::remove_file(&fst_p);

    assert_eq!(parsed_s.start_time, 0);
    assert_eq!(parsed_s.end_time, 15);
    assert_eq!(parsed_s.scopes, parsed_p.scopes);
    assert_eq!(parsed_s.vars_by_path, parsed_p.vars_by_path);
    assert_eq!(parsed_s.changes, parsed_p.changes);

    let pd_idx = parsed_p.vars_by_path["top.pd"].0;
    assert!(parsed_p.changes[&pd_idx].contains(&(0, "0000".to_string())));
    assert!(parsed_p.changes[&pd_idx].contains(&(5, "1010".to_string())));
    assert!(parsed_p.changes[&pd_idx].contains(&(10, "0000".to_string())));
    Ok(())
}

#[test]
fn tier5_kernel_snapshot_and_what_if_rollback_completeness() -> svrun::SimResult<()> {
    use svrun::backend::CpuScalarBackend;
    use svrun::partition::PartitionPlan;
    use svrun::scheduler::Kernel;

    let src = r#"
module top;
  logic clk = 0;
  always #5 clk = ~clk;

  logic [7:0] mem [0:3];
  tri0  [3:0] w;
  logic [3:0] d0 = 4'hA;
  logic       en0 = 1'b1;
  bufif1 g0[3:0] (w, d0, en0);

  function automatic int stat_fn(input int x);
    static int acc = 0;
    acc = acc + x;
    return acc;
  endfunction

  task automatic delayed_bump(inout logic [7:0] v, output logic [7:0] res);
    static int calls = 0;
    calls = calls + 1;
    @(posedge clk);
    v = v + 8'd10;
    @(posedge clk);
    res = v + calls[7:0];
  endtask

  logic [7:0] v = 8'd1;
  logic [7:0] r = 8'd0;
  int fn_out = 0;

  initial begin
    mem[0] = 8'h11;
    mem[1] = 8'h22;
    fn_out = stat_fn(5);
    delayed_bump(v, r);
    $display("done v=%0d r=%0d mem0=%h w=%h fn=%0d", v, r, mem[0], w, stat_fn(3));
    $finish;
  end
endmodule
"#;
    let clean_out = simulate(src, 50)?;
    assert_eq!(clean_out.stop_reason, StopReason::Finished);

    let mut sim = Simulator::from_options(&SimOptions::from_source("snap.sv", src, 50))?;
    // Stop at t=6: inside `delayed_bump` after first posedge (t=5), before second posedge (t=15).
    assert_eq!(sim.run_until(6)?, StopReason::TimeLimit);
    let snap = sim.snapshot();
    let d0_id = sim.resolve_signal("top.d0")?;
    let w_id = sim.resolve_signal("top.w")?;
    let pre_mem0 = sim.read_array_elem_by_path("top.mem", 0);
    let pre_w = sim.read_signal(w_id);

    let wi = sim.what_if(&[(d0_id, Logic4::from_u64(4, false, 0x7))], 30)?;
    assert_eq!(wi.stop_reason, StopReason::Finished);
    assert_eq!(sim.read_array_elem_by_path("top.mem", 0), pre_mem0);
    assert_eq!(sim.read_signal(w_id), pre_w);

    sim.restore(&snap);
    let resumed = sim.run(50)?;
    assert_eq!(resumed.stdout, clean_out.stdout);

    // Verify `$dumpvars` inside snapshot/restore does not leak `trace_enabled = true` (Bug 5).
    let dv_src = r"
module top;
  logic [3:0] x = 4'd0;
  initial begin
    #5 x = 4'd1;
    $dumpvars;
    #5 x = 4'd2;
    $finish;
  end
endmodule
";
    let mut inputs = FrontendInputs::default();
    inputs
        .sources
        .push(("dv_snap.sv".to_string(), dv_src.to_string()));
    let design = compile_to_ir(&inputs)?;
    let plan = PartitionPlan::build(&design);
    let mut k = Kernel::new(design, plan, Box::new(CpuScalarBackend), false);
    let mut sink_probe = MemoryTraceSink::default();
    let k_snap = k.snapshot();
    let _ = k.run_until(20, &mut sink_probe)?;
    k.restore(&k_snap);

    let mut sink_clean = MemoryTraceSink::default();
    let _ = k.run_until(2, &mut sink_clean)?;
    assert!(
        sink_clean.events.is_empty(),
        "trace_enabled must be restored to false on Kernel::restore"
    );
    Ok(())
}

#[test]
fn tier5_force_release_preserves_unforced_driven_slices() -> svrun::SimResult<()> {
    let src = r"
module top;
  logic [3:0] a = 4'h1;
  logic [3:0] b = 4'h2;
  logic [7:0] v_df;
  logic [7:0] v_blk = 8'h21;
  logic [7:0] v_nba = 8'h21;
  logic trig = 0;

  assign v_df[3:0] = a;
  assign v_df[7:4] = b;

  always @(posedge trig) begin
    v_blk[3:0] = 4'h5;
    v_nba[3:0] <= 4'h5;
  end

  initial #20 $finish;
endmodule
";
    let mut sim = Simulator::from_options(&SimOptions::from_source("force_slice.sv", src, 30))?;
    assert_eq!(sim.run_until(2)?, StopReason::TimeLimit);

    let a_id = sim.resolve_signal("top.a")?;
    let trig_id = sim.resolve_signal("top.trig")?;
    let v_df = sim.resolve_signal("top.v_df")?;
    let v_blk = sim.resolve_signal("top.v_blk")?;
    let v_nba = sim.resolve_signal("top.v_nba")?;
    assert_eq!(sim.read_signal(v_df).and_then(|v| v.to_u64()), Some(0x21));

    let ff = Logic4::from_u64(8, false, 0xFF);
    sim.force_signal(v_df, &ff)?;
    sim.force_signal(v_blk, &ff)?;
    sim.force_signal(v_nba, &ff)?;

    sim.deposit_signal(a_id, &Logic4::from_u64(4, false, 5))?;
    sim.deposit_signal(trig_id, &Logic4::from_bool(true))?;
    assert_eq!(sim.run_until(5)?, StopReason::TimeLimit);

    assert_eq!(sim.read_signal(v_df).and_then(|v| v.to_u64()), Some(0xFF));
    sim.release_signal(v_df)?;
    sim.release_signal(v_blk)?;
    sim.release_signal(v_nba)?;

    assert_eq!(sim.read_signal(v_df).and_then(|v| v.to_u64()), Some(0x25));
    assert_eq!(sim.read_signal(v_blk).and_then(|v| v.to_u64()), Some(0x25));
    assert_eq!(sim.read_signal(v_nba).and_then(|v| v.to_u64()), Some(0x25));
    Ok(())
}

#[test]
fn tier5_task_slice_writebacks_and_two_state_local_coercion() -> svrun::SimResult<()> {
    let src = r#"
module top;
  typedef struct packed {
    logic [3:0] tag;
    logic [3:0] val;
  } item_t;

  logic clk = 0;
  always #5 clk = ~clk;

  logic [15:0] vec = 16'hABCD;
  item_t arr [0:3];
  logic [7:0] mem [0:3];

  task automatic tweak_slice(inout logic [3:0] s, output logic [3:0] o);
    @(posedge clk);
    s = s ^ 4'hF;
    o = 4'h9;
  endtask

  task automatic tweak_arr_slice(inout logic [3:0] s, output logic [3:0] o);
    #3;
    s = s + 4'd2;
    o = 4'h5;
  endtask

  task automatic set_4state(output logic [3:0] o);
    o = 4'b10xz;
  endtask

  function automatic logic [3:0] fn_4state(output logic [3:0] o);
    o = 4'b10xz;
    return o;
  endfunction

  task automatic check_2state_local();
    bit [7:0] b = 8'hFF;
    bit [7:0] b2 = 8'hFF;
    bit [3:0] b_whole = 4'hF;
    logic [3:0] fn_ret;
    set_4state(b[3:0]);
    set_4state(b_whole);
    fn_ret = fn_4state(b2[3:0]);
    $display("b=%b b2=%b bw=%b ret=%b", b, b2, b_whole, fn_ret);
  endtask

  initial begin
    arr[1] = '{tag: 4'h3, val: 4'h4};
    mem[1] = 8'h20;
    tweak_slice(vec[7:4], vec[15:12]);
    tweak_arr_slice(arr[1].val, mem[1][3:0]);
    check_2state_local();
    $display("vec=%h arr1=%h:%h mem1=%h", vec, arr[1].tag, arr[1].val, mem[1]);
    $finish;
  end
endmodule
"#;
    let out = simulate(src, 50)?;
    assert_eq!(out.stop_reason, StopReason::Finished);
    let lines: Vec<&str> = out.stdout.lines().collect();
    assert_eq!(
        lines,
        vec![
            "b=11111000 b2=11111000 bw=1000 ret=10xz",
            "vec=9b3d arr1=3:6 mem1=25",
        ]
    );
    Ok(())
}

#[test]
fn tier5_static_fn_without_local_vars_retains_state_in_comb_and_assign() -> svrun::SimResult<()> {
    let src = r#"
module top;
  logic [7:0] a = 8'd5;
  logic [7:0] y_comb;
  wire  [7:0] y_wire;
  logic [7:0] c_const = 8'h00;

  always @* c_const = 8'hA5;

  function logic [7:0] hold_fn(input logic [7:0] x);
    if (x != 8'd0) hold_fn = x + 8'd1;
  endfunction

  always_comb y_comb = hold_fn(a);
  assign y_wire = hold_fn(a);

  initial begin
    #1 $display("t1 c=%h comb=%b wire=%b", c_const, y_comb, y_wire);
    a = 8'd0;
    #1 $display("t2 c=%h comb=%b wire=%b", c_const, y_comb, y_wire);
    $finish;
  end
endmodule
"#;
    let out = simulate(src, 20)?;
    assert_eq!(out.stop_reason, StopReason::Finished);
    let lines: Vec<&str> = out.stdout.lines().collect();
    // IEEE 1800-2023 §9.4.2.2: `always @*` with constant-only RHS has empty sensitivity and stays 00.
    // IEEE 1800-2023 §13.4.2: static function `hold_fn` retains its implicit return slot `00000110`.
    assert_eq!(
        lines,
        vec![
            "t1 c=00 comb=00000110 wire=00000110",
            "t2 c=00 comb=00000110 wire=00000110",
        ]
    );
    Ok(())
}

#[test]
fn tier5_nested_packed_struct_arrays_and_inout_slice_tri_gates() -> svrun::SimResult<()> {
    let src = r#"
module pad_cell (
  inout wire [1:0] p,
  input logic [1:0] d,
  input logic [1:0] en
);
  bufif1 g0 (p[0], d[0], en[0]);
  notif0 g1 (p[1], ~d[1], ~en[1]);
endmodule

module top;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } leaf_t;

  typedef struct packed {
    leaf_t [1:0] lanes;
    logic  [7:0] hdr;
  } pkt_t;

  pkt_t p;
  pkt_t [1:0] p_vec;

  tri0 [3:0] bus0;
  tri1 [3:0] bus1;
  logic [1:0] d0 = 2'b11, en0 = 2'b00;
  logic [1:0] d1 = 2'b00, en1 = 2'b00;

  pad_cell u0 (.p(bus0[2:1]), .d(d0), .en(en0));
  pad_cell u1 (.p(bus1[3:2]), .d(d1), .en(en1));

  logic [7:0] mem_neg [-2:1];
  logic [7:0] mem_desc [3:0];

  initial begin
    p = '{lanes: '{'{hi: 4'hA, lo: 4'hB}, '{hi: 4'hC, lo: 4'hD}}, hdr: 8'hE1};
    p.lanes[1].lo = 4'h5;
    p_vec[0] = p;
    p_vec[1].lanes[0].hi = 4'h9;
    mem_neg[-2] = 8'hA0;
    mem_neg[1]  = 8'hA3;
    mem_desc[3] = 8'hD3;
    mem_desc[0] = 8'hD0;
    #1 $display("p=%h pv1=%h b0=%b b1=%b", p, p_vec[1].lanes[0].hi, bus0, bus1);
    en0 = 2'b11; en1 = 2'b11;
    #1 $display("s1 b0=%b b1=%b", bus0, bus1);
    $finish;
  end
endmodule
"#;
    let mut sim = Simulator::from_options(&SimOptions::from_source("nested.sv", src, 20))?;
    let out = sim.run(20)?;
    assert_eq!(out.stop_reason, StopReason::Finished);
    let lines: Vec<&str> = out.stdout.lines().collect();
    assert_eq!(
        lines,
        vec!["p=a5cde1 pv1=9 b0=0000 b1=1111", "s1 b0=0110 b1=0011",]
    );
    assert_eq!(
        sim.read_array_elem_by_path("top.mem_neg", 0)
            .and_then(|v| v.to_u64()),
        Some(0xA0)
    );
    assert_eq!(
        sim.read_array_elem_by_path("top.mem_neg", 3)
            .and_then(|v| v.to_u64()),
        Some(0xA3)
    );
    assert_eq!(
        sim.read_array_elem_by_path("top.mem_desc", 0)
            .and_then(|v| v.to_u64()),
        Some(0xD3)
    );
    assert_eq!(
        sim.read_array_elem_by_path("top.mem_desc", 3)
            .and_then(|v| v.to_u64()),
        Some(0xD0)
    );
    Ok(())
}

#[cfg(feature = "fst")]
#[test]
fn tier5_fst_timelimit_resumption_returns_error() -> svrun::SimResult<()> {
    let fst_path = unique_temp_path("tier5_fst_tl", "fst");
    let src = "module top; logic clk = 0; always #5 clk = ~clk; initial #20 $finish; endmodule";
    let opts = SimOptions::from_source("tl.sv", src, 5).with_fst(&fst_path);
    let mut sim = Simulator::from_options(&opts)?;
    assert_eq!(sim.run_until(5)?, StopReason::TimeLimit);
    let res = sim.run_until(15);
    let _ = std::fs::remove_file(&fst_path);
    assert!(matches!(res, Err(svrun::SimError::Runtime(_))));
    Ok(())
}

#[cfg(all(feature = "mcp", feature = "fst"))]
#[test]
fn tier5_mcp_session_open_unwritable_fst_path_errors() -> svrun::SimResult<()> {
    use serde_json::json;
    use svrun::mcp::McpServer;

    let mut srv = McpServer::new();
    let req = json!({
        "jsonrpc": "2.0",
        "id": 1,
        "method": "tools/call",
        "params": {
            "name": "session_open",
            "arguments": {
                "source": "module top; initial $finish; endmodule",
                "fst_path": "/nonexistent_svrun_mcp_dir_xyz/nested/out.fst"
            }
        }
    });
    let resp = srv
        .handle_message(&req)
        .ok_or_else(|| svrun::SimError::Runtime("expected MCP response".to_string()))?;
    assert_eq!(resp["result"]["isError"], true);
    assert_eq!(resp["result"]["structuredContent"]["code"], "E_IO");
    Ok(())
}

#[test]
fn tier5_force_signal_overlay_raw_and_concat_local_widths() -> svrun::SimResult<()> {
    let overlay_src = r"
module top;
  logic [7:0] a = 8'h21;
  logic [7:0] v_comb = 8'h21;
  logic [7:0] obs_comb;
  logic [7:0] v_comb_s = 8'h21;
  logic [7:0] obs_comb_s;
  logic [7:0] v_fn = 8'h21;
  logic [7:0] fn_obs = 8'h00;
  logic [7:0] v_io = 8'h21;
  logic [3:0] io_hi_obs = 4'h0;
  logic [7:0] io_whole_obs = 8'h00;
  logic       trig = 1'b0;

  always_comb begin
    v_comb = a;
    obs_comb = v_comb;
  end

  always_comb begin
    v_comb_s[3:0] = a[3:0];
    obs_comb_s = v_comb_s;
  end

  function automatic logic [3:0] peek_nibble_inout(inout logic [3:0] s);
    return s;
  endfunction

  function automatic logic [7:0] peek_whole_inout(inout logic [7:0] s);
    return s;
  endfunction

  function automatic logic [7:0] wr_fn_and_peek(input logic [3:0] nibble);
    v_fn[3:0] = nibble;
    v_io[3:0] = nibble;
    io_hi_obs = peek_nibble_inout(v_io[7:4]);
    io_whole_obs = peek_whole_inout(v_io);
    return v_fn;
  endfunction

  always @(posedge trig) begin
    fn_obs = wr_fn_and_peek(4'h6);
  end

  initial #20 $finish;
endmodule
";
    let backends = [
        svrun::backend::BackendKind::CpuScalar,
        #[cfg(feature = "parallel")]
        svrun::backend::BackendKind::CpuParallel { threads: Some(2) },
    ];

    for backend in backends {
        let opts = SimOptions::from_source("force_overlay_raw.sv", overlay_src, 30).with_execution(
            ExecutionConfig {
                backend,
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            },
        );
        let mut sim = Simulator::from_options(&opts)?;
        assert_eq!(sim.run_until(2)?, StopReason::TimeLimit);

        let a_id = sim.resolve_signal("top.a")?;
        let trig_id = sim.resolve_signal("top.trig")?;
        let v_comb = sim.resolve_signal("top.v_comb")?;
        let obs_comb = sim.resolve_signal("top.obs_comb")?;
        let v_comb_s = sim.resolve_signal("top.v_comb_s")?;
        let obs_comb_s = sim.resolve_signal("top.obs_comb_s")?;
        let v_fn = sim.resolve_signal("top.v_fn")?;
        let fn_obs = sim.resolve_signal("top.fn_obs")?;
        let v_io = sim.resolve_signal("top.v_io")?;
        let io_hi_obs = sim.resolve_signal("top.io_hi_obs")?;
        let io_whole_obs = sim.resolve_signal("top.io_whole_obs")?;

        assert_eq!(
            sim.read_signal(obs_comb).and_then(|v| v.to_u64()),
            Some(0x21)
        );
        assert_eq!(
            sim.read_signal(obs_comb_s).and_then(|v| v.to_u64()),
            Some(0x21)
        );

        let ff = Logic4::from_u64(8, false, 0xFF);
        sim.force_signal(v_comb, &ff)?;
        sim.force_signal(v_comb_s, &ff)?;
        sim.force_signal(v_fn, &ff)?;
        sim.force_signal(v_io, &ff)?;

        sim.deposit_signal(a_id, &Logic4::from_u64(8, false, 0x25))?;
        sim.deposit_signal(trig_id, &Logic4::from_bool(true))?;
        assert_eq!(sim.run_until(5)?, StopReason::TimeLimit);

        assert_eq!(sim.read_signal(v_comb).and_then(|v| v.to_u64()), Some(0xFF));
        assert_eq!(
            sim.read_signal(obs_comb).and_then(|v| v.to_u64()),
            Some(0xFF)
        );
        assert_eq!(
            sim.read_signal(v_comb_s).and_then(|v| v.to_u64()),
            Some(0xFF)
        );
        assert_eq!(
            sim.read_signal(obs_comb_s).and_then(|v| v.to_u64()),
            Some(0xFF)
        );
        assert_eq!(sim.read_signal(v_fn).and_then(|v| v.to_u64()), Some(0xFF));
        assert_eq!(sim.read_signal(fn_obs).and_then(|v| v.to_u64()), Some(0xFF));
        assert_eq!(
            sim.read_signal(io_hi_obs).and_then(|v| v.to_u64()),
            Some(0xF)
        );
        assert_eq!(
            sim.read_signal(io_whole_obs).and_then(|v| v.to_u64()),
            Some(0xFF)
        );

        sim.release_signal(v_comb)?;
        sim.release_signal(v_comb_s)?;
        sim.release_signal(v_fn)?;
        sim.release_signal(v_io)?;

        assert_eq!(sim.read_signal(v_comb).and_then(|v| v.to_u64()), Some(0x25));
        assert_eq!(
            sim.read_signal(v_comb_s).and_then(|v| v.to_u64()),
            Some(0x25)
        );
        assert_eq!(sim.read_signal(v_fn).and_then(|v| v.to_u64()), Some(0x26));

        assert_eq!(sim.run_until(8)?, StopReason::TimeLimit);
        assert_eq!(
            sim.read_signal(obs_comb).and_then(|v| v.to_u64()),
            Some(0x25)
        );
        assert_eq!(
            sim.read_signal(obs_comb_s).and_then(|v| v.to_u64()),
            Some(0x25)
        );
    }

    let concat_src = r#"
module top;
  function automatic void check_formal_concat(inout bit [3:0] hi, inout bit [3:0] lo);
    {hi, lo}[7:4] = 4'hA;
  endfunction

  initial begin
    bit [7:0] a = 8'h11, b = 8'h22;
    bit [3:0] c = 4'h1, d = 4'h2;
    bit [3:0] f_hi = 4'h1, f_lo = 4'h2;
    {a, b}[11:4] = 8'hAA;
    {c, d}[7:4] = 4'hA;
    check_formal_concat(f_hi, f_lo);
    $display("a=%h b=%h c=%h d=%h f=%h:%h", a, b, c, d, f_hi, f_lo);
    $finish;
  end
endmodule
"#;
    let out = simulate(concat_src, 20)?;
    assert_eq!(out.stop_reason, StopReason::Finished);
    assert_eq!(out.stdout.trim(), "a=1a b=a2 c=a d=2 f=a:2");
    Ok(())
}

#[test]
fn tier5_vcd_four_state_and_tristate_compaction() -> svrun::SimResult<()> {
    use std::collections::BTreeMap;
    use svrun::backend::CpuScalarBackend;
    use svrun::partition::PartitionPlan;
    use svrun::scheduler::Kernel;
    use svrun::trace::VcdSink;
    use svrun::SimError;

    let src = r"
module top;
  wire [3:0] w;
  assign w[1:0] = 2'b10;
  logic [3:0] v_x101 = 4'bx101;
  logic [3:0] v_z010 = 4'bz010;
  logic [3:0] v_0x10 = 4'b0x10;
  logic [7:0] v_xz10 = 8'bxz10_xz10;
  logic [3:0] v_0010 = 4'b0010;
  logic [3:0] v_0000 = 4'b0000;
  logic [3:0] v_zzzz = 4'bzzzz;
  logic [3:0] v_xxxx = 4'bxxxx;
  initial begin
    #1;
    v_x101 = 4'b0001;
    v_z010 = 4'bzz10;
    v_0x10 = 4'b0zz1;
    #4 $finish;
  end
endmodule
";

    let assert_vcd_compaction = |vcd: &str| -> svrun::SimResult<()> {
        let mut ids = BTreeMap::<String, String>::new();
        for line in vcd.lines() {
            let parts: Vec<&str> = line.split_whitespace().collect();
            if parts.len() >= 6 && parts[0] == "$var" && parts[5] == "$end" {
                ids.insert(parts[4].to_string(), parts[3].to_string());
            }
        }
        let has_line = |name: &str, token: &str| -> svrun::SimResult<()> {
            let id = ids
                .get(name)
                .ok_or_else(|| SimError::Runtime(format!("missing $var for {name}")))?;
            let expected = format!("{token} {id}");
            assert!(
                vcd.lines().any(|l| l == expected),
                "expected `{expected}` for `{name}` in VCD:\n{vcd}"
            );
            Ok(())
        };
        has_line("w", "bz10")?;
        has_line("v_x101", "bx101")?;
        has_line("v_x101", "b1")?;
        has_line("v_z010", "bz010")?;
        has_line("v_z010", "bz10")?;
        has_line("v_0x10", "b0x10")?;
        has_line("v_0x10", "b0zz1")?;
        has_line("v_xz10", "bxz10xz10")?;
        has_line("v_0010", "b10")?;
        has_line("v_0000", "b0")?;
        has_line("v_zzzz", "bz")?;
        has_line("v_xxxx", "bx")?;
        Ok(())
    };

    // 1. Direct VcdSink via Kernel.
    let mut inputs = FrontendInputs::default();
    inputs
        .sources
        .push(("vcd_compaction.sv".to_string(), src.to_string()));
    let design = compile_to_ir(&inputs)?;
    let plan = PartitionPlan::build(&design);
    let mut vcd_buf = Vec::new();
    {
        let mut sink = VcdSink::new(&mut vcd_buf);
        let mut kernel = Kernel::new(design, plan, Box::new(CpuScalarBackend), true);
        let stop = kernel.run_until(10, &mut sink)?;
        assert_eq!(stop, StopReason::Finished);
    }
    let sink_vcd = String::from_utf8(vcd_buf)
        .map_err(|e| SimError::Runtime(format!("invalid UTF-8 in VCD buffer: {e}")))?;
    assert_vcd_compaction(&sink_vcd)?;

    // 2. SimOptions::with_vcd across CpuScalar and (when enabled) CpuParallel.
    let backends = [
        svrun::backend::BackendKind::CpuScalar,
        #[cfg(feature = "parallel")]
        svrun::backend::BackendKind::CpuParallel { threads: Some(2) },
    ];
    for (idx, backend) in backends.into_iter().enumerate() {
        let vcd_path = unique_temp_path(&format!("tier5_vcd_comp_{idx}"), "vcd");
        let opts = SimOptions::from_source("vcd_compaction.sv", src, 10)
            .with_execution(ExecutionConfig {
                backend,
                parallel_threshold: 1,
                ..ExecutionConfig::default()
            })
            .with_vcd(&vcd_path);
        let sim_res = simulate_with(&opts);
        let vcd_res = std::fs::read_to_string(&vcd_path);
        let _ = std::fs::remove_file(&vcd_path);
        let out = sim_res?;
        assert_eq!(out.stop_reason, StopReason::Finished);
        let vcd_str = vcd_res?;
        assert_vcd_compaction(&vcd_str)?;
    }

    // 3. CLI `--vcd` end-to-end check.
    let sv_path = unique_temp_path("tier5_vcd_cli", "sv");
    let cli_vcd_path = unique_temp_path("tier5_vcd_cli", "vcd");
    std::fs::write(&sv_path, src)?;
    let sv_str = sv_path
        .to_str()
        .ok_or_else(|| SimError::Runtime("non-UTF-8 sv path".to_string()))?;
    let cli_vcd_str = cli_vcd_path
        .to_str()
        .ok_or_else(|| SimError::Runtime("non-UTF-8 vcd path".to_string()))?;
    let bin = env!("CARGO_BIN_EXE_svrun");
    let cli_out = Command::new(bin)
        .args([sv_str, "--vcd", cli_vcd_str])
        .output();
    let vcd_res = std::fs::read_to_string(&cli_vcd_path);
    let _ = std::fs::remove_file(&sv_path);
    let _ = std::fs::remove_file(&cli_vcd_path);
    let cli_out = cli_out?;
    assert!(
        cli_out.status.success(),
        "svrun --vcd failed: {}",
        String::from_utf8_lossy(&cli_out.stderr)
    );
    let cli_vcd = vcd_res?;
    assert_vcd_compaction(&cli_vcd)?;

    Ok(())
}
