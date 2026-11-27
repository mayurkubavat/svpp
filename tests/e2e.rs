//! End-to-end simulation, IEEE 1800 scheduling, VCD, debug session, and parallel parity tests.

use svrun::backend::{BackendKind, ExecutionConfig};
use svrun::debug::DebugSession;
use svrun::frontend::{compile_to_ir, FrontendInputs};
use svrun::trace::MemoryTraceSink;
use svrun::{simulate, simulate_with, Logic4, SimOptions, Simulator, StopReason};

#[test]
fn clocked_counter_and_reset() {
    let src = r#"
module counter_tb;
  logic clk = 0;
  logic rst = 1;
  logic [3:0] count = 0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (rst) count <= 4'd0;
    else     count <= count + 4'd1;
  end
  initial begin
    #12 rst = 0;
    repeat (4) @(posedge clk);
    #1 $display("t=%0t count=%0d", $time, count);
    $finish;
  end
endmodule
"#;
    let out = simulate(src, 200).unwrap();
    assert_eq!(out.stop_reason, StopReason::Finished);
    assert_eq!(out.stdout.trim(), "t=46 count=4");
}

#[test]
fn nba_swap_and_region_ordering() {
    // Verifies IEEE 1800-2023 §4.4: Active (=, $display) -> Inactive (#0) -> NBA (<=) -> Postponed ($strobe).
    let src = r#"
module regions_tb;
  logic [7:0] a = 8'd10;
  logic [7:0] b = 8'd20;
  initial begin
    $strobe("postponed a=%0d b=%0d", a, b);
    a <= b;
    b <= a;
    $display("active a=%0d b=%0d", a, b);
    #0 $display("inactive a=%0d b=%0d", a, b);
    #1 $display("next a=%0d b=%0d", a, b);
    $finish;
  end
endmodule
"#;
    let out = simulate(src, 50).unwrap();
    let lines: Vec<&str> = out.stdout.lines().collect();
    assert_eq!(
        lines,
        vec![
            "active a=10 b=20",
            "inactive a=10 b=20",
            "postponed a=20 b=10",
            "next a=20 b=10",
        ]
    );
}

#[test]
fn combinational_fsm_and_hierarchy() {
    let src = r#"
module adder #(parameter int W = 8) (
  input  logic [W-1:0] a,
  input  logic [W-1:0] b,
  output logic [W-1:0] sum
);
  assign sum = a + b;
endmodule

module top;
  logic [7:0] x = 8'd0;
  logic [7:0] y = 8'd0;
  logic [7:0] s;
  logic [1:0] mode = 2'd0;
  logic [7:0] out;

  adder #(.W(8)) u_add (.a(x), .b(y), .sum(s));

  always_comb begin
    case (mode)
      2'd0: out = s;
      2'd1: out = s << 1;
      default: out = 8'hFF;
    endcase
  end

  initial begin
    x = 8'd12;
    y = 8'd30;
    #5 $display("m0=%0d", out);
    mode = 2'd1;
    #5 $display("m1=%0d", out);
    mode = 2'd3;
    #5 $display("m3=%0h", out);
    $finish;
  end
endmodule
"#;
    let out = simulate(src, 100).unwrap();
    let lines: Vec<&str> = out.stdout.lines().collect();
    assert_eq!(lines, vec!["m0=42", "m1=84", "m3=ff"]);
}

#[test]
fn four_state_x_propagation_and_case_eq() {
    let src = r#"
module xprop_tb;
  logic [3:0] a;
  logic [3:0] b = 4'b1010;
  logic eq_log, eq_case;
  assign eq_log  = (a == 4'bxxxx);
  assign eq_case = (a === 4'bxxxx);
  initial begin
    #1 $display("a=%b eq=%b ceq=%b mask=%b", a, eq_log, eq_case, a & 4'b0000);
    a = b;
    #1 $display("a=%b ceq=%b", a, eq_case);
    $finish;
  end
endmodule
"#;
    let out = simulate(src, 20).unwrap();
    let lines: Vec<&str> = out.stdout.lines().collect();
    assert_eq!(lines, vec!["a=xxxx eq=x ceq=1 mask=0000", "a=1010 ceq=0"]);
}

#[test]
fn vcd_and_debug_session_stepping() {
    let src = r"
module dbg_tb;
  logic clk = 0;
  logic [3:0] cnt = 0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 4'd1;
  initial begin
    #26 $finish;
  end
endmodule
";
    let mut inputs = FrontendInputs::default();
    inputs.sources.push(("dbg.sv".to_string(), src.to_string()));
    let design = compile_to_ir(&inputs).unwrap();

    // Test interactive DebugSession stepping with MemoryTraceSink.
    let mem_sink = MemoryTraceSink::default();
    let mut sim =
        Simulator::from_design(design, ExecutionConfig::default(), Box::new(mem_sink), true)
            .unwrap();
    assert_eq!(sim.status().signal_count, 2);
    let _ = sim.run_until(16).unwrap();
    let cnt = sim.read_signal_by_path("dbg_tb.cnt").unwrap();
    assert_eq!(cnt.to_u64(), Some(2));
    // Force signal live through DebugSession.
    let cnt_id = sim.design().signal_by_path("dbg_tb.cnt").unwrap();
    sim.force_signal(cnt_id, &Logic4::from_u64(4, false, 9))
        .unwrap();
    assert_eq!(sim.read_signal(cnt_id).unwrap().to_u64(), Some(9));
    assert_eq!(sim.drivers_of(cnt_id).len(), 1);

    // Test file-backed streaming VcdSink via SimOptions::with_vcd.
    let vcd_path = std::env::temp_dir().join(format!("svrun_e2e_{}.vcd", std::process::id()));
    let opts = SimOptions::from_source("dbg.sv", src, 50).with_vcd(&vcd_path);
    let res = simulate_with(&opts).unwrap();
    assert_eq!(res.stop_reason, StopReason::Finished);
    let vcd_text = std::fs::read_to_string(&vcd_path).unwrap();
    let _ = std::fs::remove_file(&vcd_path);
    assert!(vcd_text.contains("$scope module dbg_tb $end"));
    assert!(vcd_text.contains("$var reg 4"));
    assert!(vcd_text.contains("$dumpvars"));
    assert!(vcd_text.contains("#5"));
    assert!(vcd_text.contains("#15"));
}

#[test]
fn gpu_backend_returns_clear_unsupported_error() {
    let opts = SimOptions::from_source("m.sv", "module m; initial $finish; endmodule", 10)
        .with_execution(ExecutionConfig {
            backend: BackendKind::Gpu {
                device_index: None,
                batch_size: 64,
            },
            ..ExecutionConfig::default()
        });
    let err = simulate_with(&opts).unwrap_err();
    assert!(err.to_string().contains("GPU backend"));
}

#[cfg(feature = "parallel")]
#[test]
fn cpu_parallel_matches_cpu_scalar_bit_exact() {
    // 8 independent dataflow cones + fan-in reduction cone across 2 topological levels.
    let src = r#"
module wide_cones;
  logic [7:0] x = 8'd1;
  logic [7:0] c0, c1, c2, c3, c4, c5, c6, c7;
  logic [7:0] total;

  assign c0 = x + 8'd1;
  assign c1 = x + 8'd2;
  assign c2 = x + 8'd3;
  assign c3 = x + 8'd4;
  assign c4 = x + 8'd5;
  assign c5 = x + 8'd6;
  assign c6 = x + 8'd7;
  assign c7 = x + 8'd8;
  assign total = c0 ^ c1 ^ c2 ^ c3 ^ c4 ^ c5 ^ c6 ^ c7;

  initial begin
    for (int i = 0; i < 6; i++) begin
      #5 x = i[7:0] * 8'd3 + 8'd1;
      #1 $display("i=%0d x=%0d total=%0h", i, x, total);
    end
    $finish;
  end
endmodule
"#;
    let scalar_opts =
        SimOptions::from_source("wide.sv", src, 200).with_execution(ExecutionConfig {
            backend: BackendKind::CpuScalar,
            ..ExecutionConfig::default()
        });
    let par_opts = SimOptions::from_source("wide.sv", src, 200).with_execution(ExecutionConfig {
        backend: BackendKind::CpuParallel { threads: Some(4) },
        parallel_threshold: 2,
        ..ExecutionConfig::default()
    });

    let scalar = simulate_with(&scalar_opts).unwrap();
    let parallel = simulate_with(&par_opts).unwrap();
    assert_eq!(scalar.stdout, parallel.stdout);
    assert_eq!(scalar.end_time, parallel.end_time);
    assert_eq!(scalar.backend, "cpu-scalar");
    assert_eq!(parallel.backend, "cpu-parallel");

    // Batch-parallel multi-seed execution preserves exact input ordering.
    let batch = vec![scalar_opts.clone(), par_opts.clone(), scalar_opts];
    let results = svrun::simulate_batch_parallel(&batch);
    assert_eq!(results.len(), 3);
    for r in results {
        let out = r.unwrap();
        assert_eq!(out.stdout, scalar.stdout);
    }

    // Confirm Bit4 export stays clean.
    assert_eq!(svrun::Bit4::One.to_char(), '1');
}
