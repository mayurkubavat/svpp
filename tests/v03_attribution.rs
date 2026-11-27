//! Milestone 1 (`v0.3.0`) IR source span and runtime write/branch attribution tests.

use svrun::backend::{build_backend, BackendKind, DeterminismMode, ExecutionConfig};
use svrun::frontend::{compile_to_ir, FrontendInputs};
use svrun::ir::{BranchKind, ProcessId, ScopeId, SimDesign, Stmt};
use svrun::partition::PartitionPlan;
use svrun::scheduler::Kernel;
use svrun::trace::{
    MemoryTraceSink, NullSink, SharedMemorySink, TeeSink, TraceSink, VcdSink, WriteAttribution,
};
use svrun::value::{Logic4, PartitionWriteLog};

fn compile_single(name: &str, src: &str) -> SimDesign {
    let inputs = FrontendInputs {
        sources: vec![(name.to_string(), src.to_string())],
        ..FrontendInputs::default()
    };
    compile_to_ir(&inputs).expect("compile_to_ir failed")
}

fn run_with_attr(design: SimDesign, max_time: u64, backend: BackendKind) -> Vec<WriteAttribution> {
    let plan = PartitionPlan::build(&design);
    let exec = build_backend(&ExecutionConfig {
        backend,
        determinism: DeterminismMode::Strict,
        parallel_threshold: 1,
    })
    .expect("backend build failed");
    let mut kernel = Kernel::new(design, plan, exec, true);
    let mut sink = MemoryTraceSink::with_attribution(true);
    kernel
        .run_until(max_time, &mut sink)
        .expect("simulation failed");
    sink.attributions
}

#[test]
fn partition_write_log_layout_and_null_sink_opt_out() {
    assert_eq!(std::mem::align_of::<PartitionWriteLog>(), 128);
    assert!(std::mem::size_of::<PartitionWriteLog>() <= 128);
    assert!(!NullSink.wants_attribution());
    assert!(!MemoryTraceSink::default().wants_attribution());
    assert!(!SharedMemorySink::new().wants_attribution());

    let src = r"
module m;
  logic a = 0;
  logic b;
  assign b = a;
  initial begin
    #5 a = 1;
    #5 $finish;
  end
endmodule
";
    let design = compile_single("opt_out.sv", src);
    let plan = PartitionPlan::build(&design);
    let exec = build_backend(&ExecutionConfig::default()).expect("backend");
    let mut kernel = Kernel::new(design, plan, exec, true);
    let mut default_mem = MemoryTraceSink::default();
    kernel
        .run_until(20, &mut default_mem)
        .expect("run_until failed");
    assert!(!default_mem.events.is_empty(), "expected events");
    assert!(
        default_mem.attributions.is_empty(),
        "default MemoryTraceSink must not allocate or record attributions"
    );
}

#[test]
fn ir_source_locs_and_macro_expansion_preserved() {
    let src = r"`define DRIVE_OUT(dst, cond, a, b) assign dst = (cond) ? a : b;
module sub(input logic in_a, output logic out_y);
  assign out_y = ~in_a;
endmodule
module top;
  logic clk = 0;
  logic sel = 0;
  logic [3:0] mem [0:3];
  logic w;
  function automatic logic inv(input logic x);
    return ~x;
  endfunction
  sub u_sub(.in_a(clk), .out_y(w));
  `DRIVE_OUT(mem[0][0], sel, 1'b1, inv(clk))
  always_ff @(posedge clk) begin
    if (sel) w <= 1'b0;
  end
endmodule
";
    let design = compile_single("rtl/design.sv", src);
    assert!(design.files.iter().any(|f| f == "rtl/design.sv"));

    // Scopes, signals, arrays, subroutines, processes all have valid 1-based SourceLocs.
    assert!(!design.scope_loc(ScopeId(0)).is_unknown());
    let clk_id = design.signal_by_path("top.clk").expect("top.clk");
    let clk_loc = design.signal_loc(clk_id);
    assert_eq!(design.file_path(clk_loc.file), Some("rtl/design.sv"));
    assert_eq!(clk_loc.line, 6);

    let mem_id = design.array_by_path("top.mem").expect("top.mem");
    assert_eq!(design.array_loc(mem_id).line, 8);

    assert_eq!(design.subroutines.len(), 1);
    assert_eq!(design.subroutine_loc(design.subroutines[0].id).line, 10);

    assert_ne!(design.processes.len(), 0);
    assert!(design
        .processes
        .iter()
        .all(|p| !design.process_loc(p.id).is_unknown()));

    // Check macro expansion site on the `DRIVE_OUT` assign statement (`line 14` expansion).
    let macro_proc = design
        .processes
        .iter()
        .find(|p| design.process_loc(p.id).expansion.is_some());
    assert!(
        macro_proc.is_some(),
        "expected macro expansion SourceLoc on DRIVE_OUT process"
    );
    let mloc = design.process_loc(macro_proc.expect("macro_proc").id);
    assert_eq!(mloc.expansion.map(|(_, l)| l), Some(14));

    // Check Stmt::Meta unwrap_meta and stmt_table summary for `if (sel)`.
    let ff_proc = design
        .processes
        .iter()
        .find(|p| p.name.contains("always_ff"))
        .expect("always_ff");
    assert!(matches!(ff_proc.body.unwrap_meta(), Stmt::EventWait { .. }));
    assert!(design
        .stmt_table
        .iter()
        .any(|m| m.summary == "sel" && m.loc.line == 16));
}

#[test]
fn dataflow_comb_and_ternary_cond_including_xz_attribution() {
    let src = r"
module comb_tb;
  logic sel = 1'b0;
  logic [3:0] a = 4'hA;
  logic [3:0] b = 4'h5;
  logic [3:0] y_mux;
  logic [3:0] y_if;
  logic [1:0] mode = 2'd0;
  logic [3:0] y_case;

  assign y_mux = sel ? a : b;

  always_comb begin
    if (sel == 1'b1) begin
      y_if = a;
    end else begin
      y_if = b;
    end
  end

  always_comb begin
    case (mode)
      2'd0: y_case = 4'h1;
      2'd1: y_case = 4'h2;
      default: y_case = 4'hF;
    endcase
  end

  initial begin
    #5 sel = 1'b1;
    mode = 2'd1;
    #5 sel = 1'bx;
    mode = 2'd3;
    #5 $finish;
  end
endmodule
";
    let design = compile_single("comb.sv", src);
    let y_mux = design.signal_by_path("comb_tb.y_mux").expect("y_mux");
    let y_if = design.signal_by_path("comb_tb.y_if").expect("y_if");
    let y_case = design.signal_by_path("comb_tb.y_case").expect("y_case");

    let attrs = run_with_attr(design.clone(), 50, BackendKind::CpuScalar);

    // At t=0: y_mux takes false branch (`sel == 0`); at t=5: true (`1`); at t=10: X (`taken: false`).
    let mux_attrs: Vec<&WriteAttribution> = attrs.iter().filter(|a| a.signal == y_mux).collect();
    assert_eq!(mux_attrs.len(), 3);
    assert_eq!(mux_attrs[0].time, 0);
    assert_eq!(mux_attrs[0].branches.len(), 1);
    assert_eq!(mux_attrs[0].branches[0].kind, BranchKind::Ternary);
    assert!(!mux_attrs[0].branches[0].taken);
    assert_eq!(mux_attrs[0].branches[0].evaluated, "1'b0");

    assert_eq!(mux_attrs[1].time, 5);
    assert!(mux_attrs[1].branches[0].taken);
    assert_eq!(mux_attrs[1].branches[0].evaluated, "1'b1");

    assert_eq!(mux_attrs[2].time, 10);
    assert!(!mux_attrs[2].branches[0].taken);
    assert_eq!(mux_attrs[2].branches[0].evaluated, "1'bx");

    // always_comb if/else attribution.
    let if_attrs: Vec<&WriteAttribution> = attrs.iter().filter(|a| a.signal == y_if).collect();
    assert_eq!(if_attrs.len(), 3);
    assert_eq!(if_attrs[0].branches[0].kind, BranchKind::If);
    assert_eq!(if_attrs[0].branches[0].condition, "sel == 1'b1");
    assert!(!if_attrs[0].branches[0].taken);
    assert!(if_attrs[1].branches[0].taken);
    assert_eq!(if_attrs[2].branches[0].evaluated, "1'bx");
    assert!(!if_attrs[2].branches[0].taken);

    // always_comb case/default attribution with exact arm patterns.
    let case_attrs: Vec<&WriteAttribution> = attrs.iter().filter(|a| a.signal == y_case).collect();
    assert_eq!(case_attrs.len(), 3);
    assert_eq!(case_attrs[0].branches[0].kind, BranchKind::Case);
    assert_eq!(case_attrs[0].branches[0].condition, "2'd0");
    assert!(case_attrs[0].branches[0].taken);
    assert_eq!(case_attrs[1].branches[0].condition, "2'd1");
    assert_eq!(case_attrs[2].branches[0].condition, "default");
}

#[test]
fn always_ff_nba_attribution_across_deltas_and_times() {
    let src = r"
module ff_tb;
  logic clk = 0;
  logic rst = 1;
  logic [3:0] q = 4'd0;
  logic [3:0] y;
  assign y = q + 4'd1;
  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    if (rst) q <= 4'd1;
    else     q <= q + 4'd2;
  end
  initial begin
    #12 rst = 0;
    #20 $finish;
  end
endmodule
";
    let design = compile_single("ff.sv", src);
    let q_id = design.signal_by_path("ff_tb.q").expect("q");
    let y_id = design.signal_by_path("ff_tb.y").expect("y");
    let attrs = run_with_attr(design.clone(), 40, BackendKind::CpuScalar);

    let q_attrs: Vec<&WriteAttribution> = attrs.iter().filter(|a| a.signal == q_id).collect();
    let y_attrs: Vec<&WriteAttribution> = attrs.iter().filter(|a| a.signal == y_id).collect();
    // t=5: rst=1 -> q <= 1; t=15: rst=0 -> q <= 3; t=25: rst=0 -> q <= 5.
    assert_eq!(q_attrs.len(), 3);
    assert_eq!(q_attrs[0].time, 5);
    assert_eq!(q_attrs[0].delta, 0);
    assert_eq!(q_attrs[0].branches.len(), 1);
    assert_eq!(q_attrs[0].branches[0].kind, BranchKind::If);
    assert_eq!(q_attrs[0].branches[0].condition, "rst");
    assert!(q_attrs[0].branches[0].taken);
    assert_eq!(
        q_attrs[0].loc.map(|l| l.line),
        Some(10),
        "q <= 4'd1 is on line 10"
    );

    // Downstream combinational fanout `y = q + 4'd1` commits in the subsequent delta at t=5.
    let y_t5 = y_attrs
        .iter()
        .find(|a| a.time == 5)
        .expect("y transition at t=5");
    assert!(
        y_t5.delta > q_attrs[0].delta,
        "combinational fanout after NBA must commit in a later delta"
    );

    assert_eq!(q_attrs[1].time, 15);
    assert!(!q_attrs[1].branches[0].taken);
    assert_eq!(
        q_attrs[1].loc.map(|l| l.line),
        Some(11),
        "q <= q + 4'd2 is on line 11"
    );
}

#[test]
fn behavioral_delay_suspension_inside_if_case_preserves_and_pops_branches() {
    let src = r"
module delay_branch_tb;
  logic en = 1;
  logic [1:0] sel = 2'd2;
  logic [7:0] out = 8'd0;
  logic [7:0] after_out = 8'd0;

  initial begin
    if (en) begin
      case (sel)
        2'd2: begin
          #10 out = 8'hAA;
        end
        default: out = 8'h55;
      endcase
    end
    #5 after_out = 8'hBB;
    $finish;
  end
endmodule
";
    let design = compile_single("delay_branch.sv", src);
    let out_id = design.signal_by_path("delay_branch_tb.out").expect("out");
    let after_id = design
        .signal_by_path("delay_branch_tb.after_out")
        .expect("after_out");
    let attrs = run_with_attr(design, 50, BackendKind::CpuScalar);

    let out_attr = attrs.iter().find(|a| a.signal == out_id).expect("out attr");
    assert_eq!(out_attr.time, 10);
    assert_eq!(out_attr.branches.len(), 2);
    assert_eq!(out_attr.branches[0].kind, BranchKind::If);
    assert_eq!(out_attr.branches[0].condition, "en");
    assert!(out_attr.branches[0].taken);
    assert_eq!(out_attr.branches[1].kind, BranchKind::Case);
    assert_eq!(out_attr.branches[1].condition, "2'd2");
    assert!(out_attr.branches[1].taken);

    let after_attr = attrs
        .iter()
        .find(|a| a.signal == after_id)
        .expect("after_out attr");
    assert_eq!(after_attr.time, 15);
    assert!(
        after_attr.branches.is_empty(),
        "enclosing if/case branches must pop after suspension completes"
    );
}

#[test]
fn multi_driver_wire_contention_attributes_all_contributing_drivers() {
    let src = r"
module wire_tb;
  logic en0 = 1'b0;
  logic en1 = 1'b0;
  wire bus;
  assign bus = en0 ? 1'b0 : 1'bz;
  assign bus = en1 ? 1'b1 : 1'bz;
  initial begin
    #5 en0 = 1'b1;
    en1 = 1'b1;
    #5 $finish;
  end
endmodule
";
    let design = compile_single("wire_tb.sv", src);
    let bus_id = design.signal_by_path("wire_tb.bus").expect("bus");
    let attrs = run_with_attr(design, 30, BackendKind::CpuScalar);

    let bus_t5: Vec<&WriteAttribution> = attrs
        .iter()
        .filter(|a| a.signal == bus_id && a.time == 5)
        .collect();
    assert_eq!(
        bus_t5.len(),
        2,
        "both contending drivers must be attributed in canonical order"
    );
    assert!(bus_t5[0].process < bus_t5[1].process);
    assert_eq!(bus_t5[0].branches[0].kind, BranchKind::Ternary);
    assert!(bus_t5[0].branches[0].taken);
    assert_eq!(bus_t5[1].branches[0].kind, BranchKind::Ternary);
    assert!(bus_t5[1].branches[0].taken);
}

#[test]
fn function_side_effects_early_return_unwind_and_output_writebacks() {
    let src = r"
module fn_attr_tb;
  logic flag = 1'b1;
  logic [7:0] side_sig = 8'd0;
  logic [7:0] out_arg = 8'd0;
  logic [7:0] ret_dst = 8'd0;
  logic [7:0] post_sig = 8'd0;

  function automatic logic [7:0] helper(input logic f, output logic [7:0] o);
    o = 8'h33;
    if (f) begin
      side_sig = 8'h11;
      return 8'h22;
    end
    side_sig = 8'h44;
    return 8'h55;
  endfunction

  initial begin
    #2 ret_dst = helper(flag, out_arg);
    #2 post_sig = 8'h99;
    $finish;
  end
endmodule
";
    let design = compile_single("fn_attr.sv", src);
    let side_id = design.signal_by_path("fn_attr_tb.side_sig").expect("side");
    let out_id = design.signal_by_path("fn_attr_tb.out_arg").expect("out");
    let ret_id = design.signal_by_path("fn_attr_tb.ret_dst").expect("ret");
    let post_id = design.signal_by_path("fn_attr_tb.post_sig").expect("post");

    let attrs = run_with_attr(design, 20, BackendKind::CpuScalar);

    // Side-effect write inside `if (f)` captures `if (f)` branch.
    let side_attr = attrs.iter().find(|a| a.signal == side_id).expect("side");
    assert_eq!(side_attr.branches.len(), 1);
    assert_eq!(side_attr.branches[0].kind, BranchKind::If);
    assert_eq!(side_attr.branches[0].condition, "f");
    assert!(side_attr.branches[0].taken);

    // Output writeback (`out_arg`) and caller assignment (`ret_dst`) and `post_sig` must NOT leak `if (f)`.
    let out_attr = attrs.iter().find(|a| a.signal == out_id).expect("out");
    assert!(
        out_attr.branches.is_empty(),
        "early return must unwind function branches before output writeback"
    );
    let ret_attr = attrs.iter().find(|a| a.signal == ret_id).expect("ret");
    assert_eq!(ret_attr.branches.len(), 0);
    let post_attr = attrs.iter().find(|a| a.signal == post_id).expect("post");
    assert_eq!(post_attr.branches.len(), 0);
}

#[test]
fn force_release_and_deposit_emit_external_attributions() {
    let src = r"
module ext_tb;
  logic [7:0] sig = 8'h10;
  initial begin
    #10 $finish;
  end
endmodule
";
    let design = compile_single("ext.sv", src);
    let sig_id = design.signal_by_path("ext_tb.sig").expect("sig");
    let plan = PartitionPlan::build(&design);
    let exec = build_backend(&ExecutionConfig::default()).expect("backend");
    let mut kernel = Kernel::new(design, plan, exec, true);
    let mut sink = MemoryTraceSink::with_attribution(true);
    kernel.initialize(&mut sink).expect("init");

    kernel
        .deposit_signal(sig_id, &Logic4::from_u64(8, false, 0x22), &mut sink)
        .expect("deposit");
    kernel
        .force_signal(sig_id, &Logic4::from_u64(8, false, 0xAA), &mut sink)
        .expect("force");
    kernel.release_signal(sig_id, &mut sink).expect("release");

    assert_eq!(sink.attributions.len(), 3);
    for attr in &sink.attributions {
        assert_eq!(attr.signal, sig_id);
        assert_eq!(attr.process, ProcessId(u32::MAX));
        assert_eq!(attr.stmt_id, None);
        assert_eq!(attr.loc, None);
        assert_eq!(attr.branches.len(), 0);
    }
}

#[cfg(feature = "parallel")]
#[test]
fn cpu_scalar_and_cpu_parallel_attribution_bit_exact_parity() {
    let src = r"
module parity_tb;
  logic [3:0] sel = 4'd0;
  logic [7:0] a0 = 8'd1, a1 = 8'd2, a2 = 8'd3, a3 = 8'd4;
  logic [7:0] y0, y1, y2, y3;

  assign y0 = sel[0] ? (a0 + 8'd10) : a0;
  assign y1 = sel[1] ? (a1 + 8'd20) : a1;
  always_comb begin
    if (sel[2]) y2 = a2 + 8'd30;
    else        y2 = a2;
  end
  always_comb begin
    case (sel[1:0])
      2'd0: y3 = a3;
      2'd1: y3 = a3 + 8'd1;
      default: y3 = a3 + 8'd2;
    endcase
  end

  initial begin
    #5 sel = 4'b0101;
    #5 sel = 4'b0110;
    #5 sel = 4'b1111;
    #5 $finish;
  end
endmodule
";
    let design = compile_single("parity.sv", src);
    let scalar = run_with_attr(design.clone(), 50, BackendKind::CpuScalar);
    let parallel = run_with_attr(design, 50, BackendKind::CpuParallel { threads: Some(4) });
    assert_ne!(scalar.len(), 0);
    assert_eq!(scalar, parallel);
}

#[test]
fn tee_sink_with_vcd_and_shared_memory_collects_display_side_effect_and_case_default() {
    let src = r#"
module tee_tb;
  logic [1:0] sel = 2'd3;
  logic [7:0] side = 8'd0;
  logic [7:0] out = 8'd0;

  function automatic logic [7:0] bump(input logic [7:0] v);
    side = v + 8'd1;
    return side;
  endfunction

  initial begin
    #3 case (sel)
      2'd0: out = 8'd10;
      default: $display("side=%0d", bump(8'd41));
    endcase
    #2 out = 8'd20;
    $finish;
  end
endmodule
"#;
    let design = compile_single("tee.sv", src);
    let side_id = design.signal_by_path("tee_tb.side").expect("side");
    let out_id = design.signal_by_path("tee_tb.out").expect("out");
    let plan = PartitionPlan::build(&design);
    let exec = build_backend(&ExecutionConfig::default()).expect("backend");
    let mut kernel = Kernel::new(design, plan, exec, true);

    let vcd = VcdSink::new(Vec::<u8>::new());
    assert!(!vcd.wants_attribution());
    let shared = SharedMemorySink::with_attribution(true);
    let mut tee = TeeSink::new(Box::new(vcd), Box::new(shared.clone()));
    assert!(tee.wants_attribution());

    kernel.run_until(20, &mut tee).expect("run_until failed");
    assert_eq!(shared.attribution_count(), 2);
    let attrs = shared.attributions_snapshot();

    // First attribution: `side = v + 8'd1` inside `$display` under `case (sel) -> default`.
    assert_eq!(attrs[0].signal, side_id);
    assert_eq!(attrs[0].time, 3);
    assert_eq!(attrs[0].branches.len(), 1);
    assert_eq!(attrs[0].branches[0].kind, BranchKind::Case);
    assert_eq!(attrs[0].branches[0].condition, "default");
    assert!(attrs[0].branches[0].taken);

    // Second attribution: `out = 8'd20` after `case` popped cleanly.
    assert_eq!(attrs[1].signal, out_id);
    assert_eq!(attrs[1].time, 5);
    assert_eq!(attrs[1].branches.len(), 0);
}

#[test]
fn hierarchical_call_ternary_preserves_real_source_loc_and_macro_expansion() {
    let valid_src = r"`define HMUX(c, x, y) ((c) ? (x) : (y))
module sub;
  function automatic logic [3:0] f(input logic [3:0] x);
    return x + 4'd1;
  endfunction
endmodule
module top;
  logic sel = 1'b0;
  logic s1 = 1'b1;
  logic [3:0] a = 4'h3, b = 4'h7, c = 4'h9;
  logic [3:0] h_out, n_out, arg_out, m_out;
  sub u_sub();
  assign h_out = sel ? u_sub.f(a) : b;
  assign n_out = sel ? (s1 ? u_sub.f(a) : b) : c;
  assign arg_out = u_sub.f(sel ? a : b);
  assign m_out = `HMUX(sel, u_sub.f(a), b);
  initial begin
    #5 sel = 1'b1;
    #5 $finish;
  end
endmodule
";
    let design = compile_single("hier_ternary.sv", valid_src);
    let h_out = design.signal_by_path("top.h_out").expect("h_out");
    let n_out = design.signal_by_path("top.n_out").expect("n_out");
    let arg_out = design.signal_by_path("top.arg_out").expect("arg_out");
    let m_out = design.signal_by_path("top.m_out").expect("m_out");
    let attrs = run_with_attr(design.clone(), 20, BackendKind::CpuScalar);

    // 1. Direct ternary with hierarchical call (`assign h_out = sel ? u_sub.f(a) : b;` on line 13).
    let h_attr = attrs
        .iter()
        .find(|a| a.signal == h_out && a.time == 0)
        .expect("h_out at t=0");
    assert_eq!(h_attr.branches.len(), 1);
    assert_eq!(h_attr.branches[0].kind, BranchKind::Ternary);
    assert_ne!(h_attr.branches[0].loc.file, 0);
    assert_eq!(
        design.file_path(h_attr.branches[0].loc.file),
        Some("hier_ternary.sv")
    );
    assert_eq!(h_attr.branches[0].loc.line, 13);
    assert!(!h_attr.branches[0].taken);

    // 2. Nested ternary with hierarchical call (`line 14`), triggered at t=5 (`sel = 1'b1`).
    let n_attr = attrs
        .iter()
        .find(|a| a.signal == n_out && a.time == 5)
        .expect("n_out at t=5");
    assert_eq!(n_attr.branches.len(), 2);
    for br in &n_attr.branches {
        assert_eq!(br.kind, BranchKind::Ternary);
        assert_ne!(br.loc.file, 0);
        assert_eq!(design.file_path(br.loc.file), Some("hier_ternary.sv"));
        assert_eq!(br.loc.line, 14);
    }

    // 3. Ternary inside hierarchical call argument (`line 15`).
    let arg_attr = attrs
        .iter()
        .find(|a| a.signal == arg_out && a.time == 0)
        .expect("arg_out at t=0");
    assert_eq!(arg_attr.branches.len(), 1);
    assert_eq!(arg_attr.branches[0].kind, BranchKind::Ternary);
    assert_ne!(arg_attr.branches[0].loc.file, 0);
    assert_eq!(arg_attr.branches[0].loc.line, 15);

    // 4. Macro-expanded ternary with hierarchical call (`line 16`, defined on `line 1`).
    let m_attr = attrs
        .iter()
        .find(|a| a.signal == m_out && a.time == 0)
        .expect("m_out at t=0");
    assert_eq!(m_attr.branches.len(), 1);
    assert_eq!(m_attr.branches[0].kind, BranchKind::Ternary);
    assert_ne!(m_attr.branches[0].loc.file, 0);
    assert_eq!(m_attr.branches[0].loc.line, 1);
    assert_eq!(
        m_attr.branches[0].loc.expansion.map(|(_, l)| l),
        Some(16),
        "macro expansion site for HMUX must point to line 16"
    );
}

#[test]
fn concat_slice_lhs_deduplicates_write_attributions_in_same_delta() {
    let src = r"
module concat_tb;
  logic clk = 0;
  logic [7:0] val = 8'h00;
  wire [7:0] w_df;
  logic [7:0] v_df;
  wire [7:0] w_blk;
  logic [7:0] v_blk = 8'h00;
  wire [7:0] w_nba;
  logic [7:0] v_nba = 8'h00;

  assign {w_df[7:4], w_df[3:0]} = val;
  always_comb {v_df[7:4], v_df[3:0]} = val;

  always #5 clk = ~clk;
  always_ff @(posedge clk) begin
    {v_nba[7:4], v_nba[3:0]} <= val;
    {w_nba[7:4], w_nba[3:0]} <= val;
  end

  initial begin
    #2 val = 8'hA5;
    {v_blk[7:4], v_blk[3:0]} = 8'h3C;
    {w_blk[7:4], w_blk[3:0]} = 8'h3C;
    #10 $finish;
  end
endmodule
";
    let design = compile_single("concat.sv", src);
    let w_df = design.signal_by_path("concat_tb.w_df").expect("w_df");
    let v_df = design.signal_by_path("concat_tb.v_df").expect("v_df");
    let w_blk = design.signal_by_path("concat_tb.w_blk").expect("w_blk");
    let v_blk = design.signal_by_path("concat_tb.v_blk").expect("v_blk");
    let w_nba = design.signal_by_path("concat_tb.w_nba").expect("w_nba");
    let v_nba = design.signal_by_path("concat_tb.v_nba").expect("v_nba");

    let attrs = run_with_attr(design, 20, BackendKind::CpuScalar);

    let count_at = |sig, time| {
        attrs
            .iter()
            .filter(|a| a.signal == sig && a.time == time)
            .count()
    };
    assert_eq!(count_at(w_df, 2), 1, "dataflow net concat must emit 1 attr");
    assert_eq!(count_at(v_df, 2), 1, "dataflow var concat must emit 1 attr");
    assert_eq!(
        count_at(v_blk, 2),
        1,
        "blocking var concat must emit 1 attr"
    );
    assert_eq!(
        count_at(w_blk, 2),
        1,
        "blocking net concat must emit 1 attr"
    );
    assert_eq!(count_at(v_nba, 5), 1, "NBA var concat must emit 1 attr");
    assert_eq!(count_at(w_nba, 5), 1, "NBA net concat must emit 1 attr");
}

#[test]
fn readable_node_text_formats_slices_unsized_fills_ternaries_and_case_default_loc() {
    let src = r"
module fmt_tb;
  logic [3:0] vec = 4'b0000;
  logic [3:0] x = 4'd0;
  logic [1:0] mode = 2'd3;
  logic sel = 1'b0;
  logic y_slice, y_fill, y_tern;
  logic [3:0] y_case;

  assign y_tern = sel ? vec[0] : x[0];

  always_comb begin
    if (~|vec[3:0]) y_slice = 1'b1;
    else y_slice = 1'b0;

    if (('1 + x) == 4'd0) y_fill = 1'b1;
    else y_fill = 1'b0;

    case (mode)
      2'd0: y_case = 4'h1;
      default: y_case = 4'hE;
    endcase
  end

  initial begin
    #5 vec = 4'b0101;
    x = 4'd1;
    sel = 1'b1;
    #5 $finish;
  end
endmodule
";
    let design = compile_single("fmt.sv", src);
    assert!(
        design
            .stmt_table
            .iter()
            .any(|m| m.summary.contains("sel ? vec[0] : x[0]")),
        "ternary summary must preserve spaces around `?` and `:`"
    );

    let y_slice = design.signal_by_path("fmt_tb.y_slice").expect("y_slice");
    let y_fill = design.signal_by_path("fmt_tb.y_fill").expect("y_fill");
    let y_case = design.signal_by_path("fmt_tb.y_case").expect("y_case");
    let attrs = run_with_attr(design, 20, BackendKind::CpuScalar);

    let slice_attr = attrs
        .iter()
        .find(|a| a.signal == y_slice && a.time == 0)
        .expect("y_slice at t=0");
    assert_eq!(slice_attr.branches[0].condition, "~|vec[3:0]");

    let fill_attr = attrs
        .iter()
        .find(|a| a.signal == y_fill && a.time == 0)
        .expect("y_fill at t=0");
    assert_eq!(fill_attr.branches[0].condition, "('1 + x) == 4'd0");

    let case_attr = attrs
        .iter()
        .find(|a| a.signal == y_case && a.time == 0)
        .expect("y_case at t=0");
    assert_eq!(case_attr.branches[0].condition, "default");
    assert_eq!(
        case_attr.branches[0].loc.line, 21,
        "case default BranchDecision loc must point to the `default:` line"
    );
}

#[cfg(feature = "fst")]
#[test]
fn fst_sink_opts_out_and_tee_with_shared_memory_collects_attribution() {
    use svrun::trace::FstSink;

    let src = r"
module fst_attr_tb;
  logic en = 1'b0;
  logic [3:0] y = 4'd0;
  initial begin
    #4 if (en) y = 4'd9;
    else y = 4'd3;
    #4 $finish;
  end
endmodule
";
    let design = compile_single("fst_attr.sv", src);
    let y_id = design.signal_by_path("fst_attr_tb.y").expect("y");
    let plan = PartitionPlan::build(&design);
    let exec = build_backend(&ExecutionConfig::default()).expect("backend");
    let mut kernel = Kernel::new(design, plan, exec, true);

    let fst = FstSink::new(std::io::Cursor::new(Vec::<u8>::new()));
    assert!(!fst.wants_attribution());
    let shared = SharedMemorySink::with_attribution(true);
    let mut tee = TeeSink::new(Box::new(fst), Box::new(shared.clone()));
    assert!(tee.wants_attribution());

    kernel.run_until(20, &mut tee).expect("run_until failed");
    let attrs = shared.attributions_snapshot();
    assert_eq!(attrs.len(), 1);
    assert_eq!(attrs[0].signal, y_id);
    assert_eq!(attrs[0].time, 4);
    assert_eq!(attrs[0].branches.len(), 1);
    assert_eq!(attrs[0].branches[0].kind, BranchKind::If);
    assert!(!attrs[0].branches[0].taken);
}

#[test]
fn inout_alias_static_task_delay_return_and_array_elem_attribution() {
    let src = r"
module io_sub(input logic drv_en, inout wire [3:0] io_bus);
  assign io_bus = drv_en ? 4'hA : 4'bz;
endmodule

module combo_attr_tb;
  logic drv_en = 1'b0;
  logic outer_en = 1'b1;
  logic early = 1'b1;
  logic [1:0] sel = 2'd1;
  wire [3:0] bus;
  wire [3:0] bus_alias;
  alias bus = bus_alias;
  io_sub u_io(.drv_en(drv_en), .io_bus(bus));

  logic [7:0] mem [0:3];
  logic [7:0] task_side = 8'd0;
  logic [7:0] task_out = 8'd0;
  logic [7:0] post_task = 8'd0;
  logic [7:0] mem_obs;

  task static st_task(input logic take_early, output logic [7:0] o);
    if (take_early) begin
      #3 task_side = 8'h77;
      o = 8'h42;
      return;
    end
    task_side = 8'h88;
    o = 8'h11;
  endtask

  assign mem_obs = mem[1];

  initial begin
    mem[1] = 8'd0;
    #2 drv_en = 1'b1;
    if (outer_en) begin
      case (sel)
        2'd1: mem[1] = 8'hC5;
        default: mem[1] = 8'h5C;
      endcase
      st_task(early, task_out);
      post_task = 8'hEE;
    end
    #10 $finish;
  end
endmodule
";
    let design = compile_single("combo_attr.sv", src);
    let bus_id = design.signal_by_path("combo_attr_tb.bus").expect("bus");
    let alias_id = design
        .signal_by_path("combo_attr_tb.bus_alias")
        .expect("bus_alias");
    assert_eq!(bus_id, alias_id, "alias must map to canonical net SignalId");

    let task_side = design
        .signal_by_path("combo_attr_tb.task_side")
        .expect("task_side");
    let task_out = design
        .signal_by_path("combo_attr_tb.task_out")
        .expect("task_out");
    let post_task = design
        .signal_by_path("combo_attr_tb.post_task")
        .expect("post_task");
    let mem_obs = design
        .signal_by_path("combo_attr_tb.mem_obs")
        .expect("mem_obs");

    let attrs = run_with_attr(design, 30, BackendKind::CpuScalar);

    // 1. inout/alias net attribution at t=2 (`drv_en = 1'b1` -> `u_io.io_bus` ternary taken).
    let bus_attr = attrs
        .iter()
        .find(|a| a.signal == bus_id && a.time == 2)
        .expect("bus attr at t=2");
    assert_eq!(bus_attr.branches.len(), 1);
    assert_eq!(bus_attr.branches[0].kind, BranchKind::Ternary);
    assert!(bus_attr.branches[0].taken);

    // 2. ArrayElem write inside `if (outer_en) -> case (sel)` triggers dataflow `mem_obs`
    //    and leaves `branch_stack` clean (`[outer_en]` only, no leaked `case (sel)`).
    let obs_attr = attrs
        .iter()
        .find(|a| a.signal == mem_obs && a.time == 2)
        .expect("mem_obs at t=2");
    assert_eq!(obs_attr.branches.len(), 0);

    // 3. Static task `#3` inside `if (take_early)` + early `return` called inside `if (outer_en)`:
    //    `task_side` at t=5 sees `[outer_en, take_early]`.
    let side_attr = attrs
        .iter()
        .find(|a| a.signal == task_side)
        .expect("task_side attr");
    assert_eq!(side_attr.time, 5);
    assert_eq!(side_attr.branches.len(), 2);
    assert_eq!(side_attr.branches[0].condition, "outer_en");
    assert_eq!(side_attr.branches[1].condition, "take_early");

    //    `task_out` writeback and `post_task` at t=5 must unwind `take_early` and see ONLY `[outer_en]`.
    let out_attr = attrs
        .iter()
        .find(|a| a.signal == task_out)
        .expect("task_out attr");
    assert_eq!(out_attr.time, 5);
    assert_eq!(out_attr.branches.len(), 1);
    assert_eq!(out_attr.branches[0].condition, "outer_en");

    let post_attr = attrs
        .iter()
        .find(|a| a.signal == post_task)
        .expect("post_task attr");
    assert_eq!(post_attr.time, 5);
    assert_eq!(post_attr.branches.len(), 1);
    assert_eq!(post_attr.branches[0].condition, "outer_en");
}

#[test]
fn case_arm_pattern_ternary_is_attributed_and_unwound() {
    let src = r"
module case_pat_tb;
  logic pat_sel = 1'b1;
  logic [1:0] mode = 2'd2;
  logic [3:0] out = 4'd0;
  logic [3:0] after = 4'd0;
  initial begin
    #3 case (mode)
      (pat_sel ? 2'd2 : 2'd3): out = 4'hA;
      default: out = 4'h5;
    endcase
    #2 after = 4'hF;
    $finish;
  end
endmodule
";
    let design = compile_single("case_pat.sv", src);
    let out_id = design.signal_by_path("case_pat_tb.out").expect("out");
    let after_id = design.signal_by_path("case_pat_tb.after").expect("after");
    let attrs = run_with_attr(design, 20, BackendKind::CpuScalar);

    let out_attr = attrs.iter().find(|a| a.signal == out_id).expect("out attr");
    assert_eq!(out_attr.time, 3);
    assert_eq!(out_attr.branches.len(), 2);
    assert_eq!(out_attr.branches[0].kind, BranchKind::Ternary);
    assert_eq!(out_attr.branches[0].condition, "pat_sel");
    assert!(out_attr.branches[0].taken);
    assert_eq!(out_attr.branches[1].kind, BranchKind::Case);
    assert!(out_attr.branches[1].taken);

    let after_attr = attrs
        .iter()
        .find(|a| a.signal == after_id)
        .expect("after attr");
    assert_eq!(after_attr.time, 5);
    assert_eq!(after_attr.branches.len(), 0);
}

#[test]
fn case_arm_pattern_ternary_parity_across_behavioral_dataflow_and_function() {
    let src = r#"
module case_pat_domains_tb;
  logic skip_sel = 1'b0;
  logic pat_sel = 1'b1;
  logic write_out = 1'b1;
  logic [1:0] mode = 2'd2;
  logic [3:0] out_df, after_df;
  logic [3:0] out_beh, after_beh;
  logic [3:0] out_fn_mod = 4'd0;
  logic [3:0] fn_out = 4'd0;
  logic [3:0] fn_ret = 4'd0;
  logic [3:0] after_fn = 4'd0;

  function automatic logic [3:0] fn_case_side(
      input logic [1:0] m,
      input logic wr,
      output logic [3:0] o
  );
    o = 4'h9;
    case (m)
      (skip_sel ? 2'd0 : 2'd1): return 4'h1;
      (pat_sel ? 2'd2 : 2'd3): begin
        if (wr) out_fn_mod = {2'b10, m};
        return {2'b10, m};
      end
      default: begin
        out_fn_mod = 4'h5;
        return 4'h5;
      end
    endcase
  endfunction

  // Pure Dataflow always_comb
  always_comb begin
    case (mode)
      (skip_sel ? 2'd0 : 2'd1): out_df = 4'h1;
      (pat_sel ? 2'd2 : 2'd3): out_df = {2'b10, mode};
      default: out_df = 4'h5;
    endcase
    after_df = {2'b00, mode};
  end

  // Behavioral always_comb (`$display` forces ExecDomain::Behavioral)
  always_comb begin
    $display("");
    case (mode)
      (skip_sel ? 2'd0 : 2'd1): out_beh = 4'h1;
      (pat_sel ? 2'd2 : 2'd3): out_beh = {2'b10, mode};
      default: out_beh = 4'h5;
    endcase
    after_beh = {2'b00, mode};
  end

  initial begin
    #2 fn_ret = fn_case_side(mode, write_out, fn_out);
    after_fn = 4'hC;
    #3 pat_sel = 1'b0;
    mode = 2'd3;
    #2 fn_ret = fn_case_side(mode, write_out, fn_out);
    after_fn = 4'hD;
    #3 $finish;
  end
endmodule
"#;
    let design = compile_single("case_pat_domains.sv", src);
    let out_df = design
        .signal_by_path("case_pat_domains_tb.out_df")
        .expect("out_df");
    let after_df = design
        .signal_by_path("case_pat_domains_tb.after_df")
        .expect("after_df");
    let out_beh = design
        .signal_by_path("case_pat_domains_tb.out_beh")
        .expect("out_beh");
    let after_beh = design
        .signal_by_path("case_pat_domains_tb.after_beh")
        .expect("after_beh");
    let out_fn_mod = design
        .signal_by_path("case_pat_domains_tb.out_fn_mod")
        .expect("out_fn_mod");
    let fn_out = design
        .signal_by_path("case_pat_domains_tb.fn_out")
        .expect("fn_out");
    let fn_ret = design
        .signal_by_path("case_pat_domains_tb.fn_ret")
        .expect("fn_ret");
    let after_fn = design
        .signal_by_path("case_pat_domains_tb.after_fn")
        .expect("after_fn");

    let attrs = run_with_attr(design.clone(), 20, BackendKind::CpuScalar);

    let norm_branches = |a: &WriteAttribution| -> Vec<(BranchKind, String, String, bool)> {
        a.branches
            .iter()
            .map(|b| (b.kind, b.condition.clone(), b.evaluated.clone(), b.taken))
            .collect()
    };

    for (t_comb, exp_taken, exp_pat_eval, exp_disc_eval) in [
        (0u64, true, "1'b1", "2'b10"),
        (5u64, false, "1'b0", "2'b11"),
    ] {
        let df_a = attrs
            .iter()
            .find(|a| a.signal == out_df && a.time == t_comb)
            .expect("out_df attr");
        let beh_a = attrs
            .iter()
            .find(|a| a.signal == out_beh && a.time == t_comb)
            .expect("out_beh attr");

        assert_eq!(
            norm_branches(df_a),
            norm_branches(beh_a),
            "Dataflow and Behavioral case arm pattern branches must match at t={t_comb}"
        );
        assert_eq!(df_a.branches.len(), 2);
        assert_eq!(df_a.branches[0].kind, BranchKind::Ternary);
        assert_eq!(df_a.branches[0].condition, "pat_sel");
        assert_eq!(df_a.branches[0].evaluated, exp_pat_eval);
        assert_eq!(df_a.branches[0].taken, exp_taken);
        assert_ne!(df_a.branches[0].loc.file, 0);
        assert_eq!(df_a.branches[1].kind, BranchKind::Case);
        assert_eq!(df_a.branches[1].condition, "(pat_sel ? 2'd2 : 2'd3)");
        assert_eq!(df_a.branches[1].evaluated, exp_disc_eval);
        assert!(df_a.branches[1].taken);
        assert_ne!(df_a.branches[1].loc.file, 0);

        let after_df_a = attrs
            .iter()
            .find(|a| a.signal == after_df && a.time == t_comb)
            .expect("after_df attr");
        assert!(
            after_df_a.branches.is_empty(),
            "Dataflow case must unwind pattern ternary and case branches at t={t_comb}"
        );
        let after_beh_a = attrs
            .iter()
            .find(|a| a.signal == after_beh && a.time == t_comb)
            .expect("after_beh attr");
        assert!(
            after_beh_a.branches.is_empty(),
            "Behavioral case must unwind pattern ternary and case branches at t={t_comb}"
        );
    }

    for (t_fn, exp_taken, exp_pat_eval, exp_disc_eval) in [
        (2u64, true, "1'b1", "2'b10"),
        (7u64, false, "1'b0", "2'b11"),
    ] {
        let fn_mod_a = attrs
            .iter()
            .find(|a| a.signal == out_fn_mod && a.time == t_fn)
            .expect("out_fn_mod attr");
        let df_a = attrs
            .iter()
            .find(|a| a.signal == out_df && a.time == (t_fn - 2))
            .expect("out_df attr for fn parity");
        assert_eq!(fn_mod_a.branches.len(), 3);
        assert_eq!(
            &norm_branches(fn_mod_a)[..2],
            &norm_branches(df_a)[..],
            "function exec_func_case pattern ternary + case branches must match Dataflow/Behavioral at t={t_fn}"
        );
        assert_eq!(fn_mod_a.branches[0].kind, BranchKind::Ternary);
        assert_eq!(fn_mod_a.branches[0].condition, "pat_sel");
        assert_eq!(fn_mod_a.branches[0].evaluated, exp_pat_eval);
        assert_eq!(fn_mod_a.branches[0].taken, exp_taken);
        assert_ne!(fn_mod_a.branches[0].loc.file, 0);
        assert_eq!(fn_mod_a.branches[1].kind, BranchKind::Case);
        assert_eq!(fn_mod_a.branches[1].condition, "(pat_sel ? 2'd2 : 2'd3)");
        assert_eq!(fn_mod_a.branches[1].evaluated, exp_disc_eval);
        assert!(fn_mod_a.branches[1].taken);
        assert_eq!(fn_mod_a.branches[2].kind, BranchKind::If);
        assert_eq!(fn_mod_a.branches[2].condition, "wr");
        assert!(fn_mod_a.branches[2].taken);

        let fn_ret_a = attrs
            .iter()
            .find(|a| a.signal == fn_ret && a.time == t_fn)
            .expect("fn_ret attr");
        assert!(
            fn_ret_a.branches.is_empty(),
            "early return from exec_func_case must unwind branches before return assignment at t={t_fn}"
        );
        let after_fn_a = attrs
            .iter()
            .find(|a| a.signal == after_fn && a.time == t_fn)
            .expect("after_fn attr");
        assert!(
            after_fn_a.branches.is_empty(),
            "early return from exec_func_case must not leak branches to subsequent statements at t={t_fn}"
        );
    }

    let fn_out_a = attrs
        .iter()
        .find(|a| a.signal == fn_out && a.time == 2)
        .expect("fn_out attr at t=2");
    assert!(
        fn_out_a.branches.is_empty(),
        "early return from exec_func_case must unwind branches before output writeback"
    );

    #[cfg(feature = "parallel")]
    {
        let par_attrs = run_with_attr(design, 20, BackendKind::CpuParallel { threads: Some(4) });
        assert_eq!(attrs, par_attrs);
    }
}
