#!/usr/bin/env python3
"""AlphaEvolve-style automated evaluation & differential oracle harness for sv++ (svpp).

Scores the current sv++ build on three objective axes and emits JSON (`schema: svpp.eval/1`):
  1. Conformance parity against an optional local reference simulator (default: ~/Silicon/git/active/insim).
  2. Bit-exact determinism between `--backend scalar` and `--backend parallel`.
  3. Throughput telemetry (`deltas_per_sec`, `wall_us`) on Apple Silicon / host CPU.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path


@dataclass(frozen=True)
class EvalCase:
    """Single simulation evaluation case with optional auxiliary fixture files."""

    name: str
    sv: str
    files: dict[str, str] = field(default_factory=dict)


BUILTIN_CASES: list[EvalCase] = [
    # -------------------------------------------------------------------------
    # Phase 1 / 2A baseline cases (preserved verbatim)
    # -------------------------------------------------------------------------
    EvalCase(
        name="counter_reset",
        sv="""module counter_reset;
  logic clk = 0, rst = 1;
  logic [3:0] count = 0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) count <= rst ? 4'd0 : count + 4'd1;
  initial begin
    #12 rst = 0;
    repeat (5) @(posedge clk);
    #1 $display("t=%0t count=%0d", $time, count);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="nba_regions",
        sv="""module nba_regions;
  logic [7:0] a = 8'd10, b = 8'd20;
  initial begin
    $strobe("post a=%0d b=%0d", a, b);
    a <= b;
    b <= a;
    $display("act a=%0d b=%0d", a, b);
    #0 $display("inact a=%0d b=%0d", a, b);
    #1 $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="wide_cones",
        sv="""module wide_cones;
  logic [7:0] x = 8'd1;
  logic [7:0] c0, c1, c2, c3, c4, c5, c6, c7, total;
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
    for (int i = 0; i < 16; i++) begin
      #5 x = i[7:0] * 8'd3 + 8'd1;
      #1 $display("i=%0d total=%0h", i, total);
    end
    $finish;
  end
endmodule
""",
    ),
    # -------------------------------------------------------------------------
    # Phase 2B (v0.2.0) — R1: wire/tri/tri0/tri1, bufif*/notif*, inout hierarchy
    # -------------------------------------------------------------------------
    EvalCase(
        name="r1_net_resolution",
        sv="""module r1_net_resolution;
  wire [3:0] w_idle;
  tri  [3:0] t_idle;
  tri0 [3:0] t0_idle;
  tri1 [3:0] t1_idle;

  logic [3:0] d_a = 4'bzzzz;
  logic [3:0] d_b = 4'bzzzz;
  wire  [3:0] w_bus;
  tri   [3:0] t_bus;
  tri0  [3:0] t0_bus;
  tri1  [3:0] t1_bus;

  assign w_bus  = d_a;
  assign w_bus  = d_b;
  assign t_bus  = d_a;
  assign t_bus  = d_b;
  assign t0_bus = d_a;
  assign t0_bus = d_b;
  assign t1_bus = d_a;
  assign t1_bus = d_b;

  // Partial slice drivers + overlapping full driver on tri
  logic [1:0] sl_hi = 2'b10;
  logic [1:0] sl_lo = 2'bzz;
  logic [3:0] sl_full = 4'bzzzz;
  tri   [3:0] sl_net;
  assign sl_net[3:2] = sl_hi;
  assign sl_net[1:0] = sl_lo;
  assign sl_net      = sl_full;

  initial begin
    #1 $display("idle w=%b t=%b t0=%b t1=%b", w_idle, t_idle, t0_idle, t1_idle);
    #1 $display("z    w=%b t=%b t0=%b t1=%b", w_bus, t_bus, t0_bus, t1_bus);

    // Single driver + Z
    d_a = 4'b10z0; d_b = 4'bzzzz;
    #1 $display("one  w=%b t=%b t0=%b t1=%b", w_bus, t_bus, t0_bus, t1_bus);

    // Complementary + contention (0+1=x, x+z=x, 1+1=1, 0+0=0)
    d_a = 4'b1010; d_b = 4'b110z;
    #1 $display("mix  w=%b t=%b t0=%b t1=%b", w_bus, t_bus, t0_bus, t1_bus);

    // X propagation
    d_a = 4'bx01z; d_b = 4'b01xz;
    #1 $display("xpr  w=%b t0=%b t1=%b", w_bus, t0_bus, t1_bus);

    // Slice partial drivers + overlap
    #1 $display("sl0  %b", sl_net);
    sl_lo = 2'b01;
    #1 $display("sl1  %b", sl_net);
    sl_full = 4'b1z10; // bit3: 1+1=1, bit2: 0+z=0, bit1: 0+1=x, bit0: 1+0=x
    #1 $display("sl2  %b", sl_net);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="r1_tristate_gates",
        sv="""module r1_tristate_gates;
  logic d = 1'b0, e = 1'b0;
  wire w_b1, w_b0, w_n1, w_n0;
  bufif1 g_b1 (w_b1, d, e);
  bufif0 g_b0 (w_b0, d, e);
  notif1 g_n1 (w_n1, d, e);
  notif0 g_n0 (w_n0, d, e);

  // Per-bit scalar gates for mixed vector enable compatibility
  logic [3:0] vd = 4'b1010;
  logic [3:0] ve = 4'b1100;
  wire  [3:0] v_b1;
  bufif1 vb0 (v_b1[0], vd[0], ve[0]);
  bufif1 vb1 (v_b1[1], vd[1], ve[1]);
  bufif1 vb2 (v_b1[2], vd[2], ve[2]);
  bufif1 vb3 (v_b1[3], vd[3], ve[3]);

  // 1-bit scalar enable broadcast across a 4-bit gate instance array
  logic en1 = 1'b0;
  wire  [3:0] arr_b1;
  bufif1 barr [3:0] (arr_b1, vd, en1);

  // Contention between two gates on tri and tri0 nets
  logic d1 = 1'b1, e1 = 1'b0, d2 = 1'b0, e2 = 1'b0;
  tri  shared_tri;
  tri0 shared_t0;
  bufif1 sh_a (shared_tri, d1, e1);
  notif0 sh_b (shared_tri, d2, e2);
  bufif1 s0_a (shared_t0,  d1, e1);
  bufif1 s0_b (shared_t0,  d2, e2);

  initial begin
    // Exhaustive truth table sweep for bufif1/bufif0/notif1/notif0
    d = 1'b0; e = 1'b0; #1 $display("00: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);
    d = 1'b1; e = 1'b0; #1 $display("10: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);
    d = 1'b0; e = 1'b1; #1 $display("01: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);
    d = 1'b1; e = 1'b1; #1 $display("11: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);
    d = 1'bx; e = 1'b1; #1 $display("x1: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);
    d = 1'bz; e = 1'b1; #1 $display("z1: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);
    d = 1'bz; e = 1'b0; #1 $display("z0: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);
    d = 1'b0; e = 1'bx; #1 $display("0x: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);
    d = 1'b1; e = 1'bz; #1 $display("1z: %b%b%b%b", w_b1, w_b0, w_n1, w_n0);

    #1 $display("vec=%b arr0=%b", v_b1, arr_b1);
    en1 = 1'b1;
    #1 $display("arr1=%b", arr_b1);
    en1 = 1'bx;
    #1 $display("arrx=%b", arr_b1);

    // Shared tri contention: both off (e1=0, e2=1 for notif0) -> z / 0
    e1 = 1'b0; e2 = 1'b1;
    #1 $display("sh_idle=%b,%b", shared_tri, shared_t0);
    // e1=1 drives 1; e2=1 disables notif0 -> 1
    e1 = 1'b1; e2 = 1'b1;
    #1 $display("sh_drv1=%b,%b", shared_tri, shared_t0);
    // e1=1 drives 1; e2=0 enables notif0(0)->1 on shared_tri (agrees 1!), s0_b off -> 1
    e2 = 1'b0;
    #1 $display("sh_agrr=%b,%b", shared_tri, shared_t0);
    // d2=1 -> notif0(1)=0 conflicts with bufif1(1)=1 -> x
    d2 = 1'b1;
    #1 $display("sh_conf=%b,%b", shared_tri, shared_t0);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="r1_inout_hierarchy",
        sv="""module leaf_io (
  inout  wire [3:0] bus,
  input  logic      oe,
  input  logic [3:0] din,
  output logic [3:0] dout
);
  bufif1 drv [3:0] (bus, din, oe);
  assign dout = bus;
endmodule

module mid_io (
  inout  wire [3:0] bus,
  input  logic      oe,
  input  logic [3:0] din,
  output logic [3:0] dout
);
  // Implicit .* connection in 3-level hierarchy
  leaf_io u_leaf (.*);
endmodule

module pull_child (
  inout tri0 [3:0] p0,
  inout tri1 [3:0] p1
);
  logic oe0 = 1'b0;
  logic [3:0] d0 = 4'b1010;
  bufif1 p_drv [3:0] (p0, d0, oe0);
endmodule

module r1_inout_hierarchy;
  wire [7:0] full_bus;
  logic      top_hi_oe = 1'b0;
  logic [3:0] top_hi_d = 4'b0000;
  logic      top_lo_oe = 1'b0;
  logic [3:0] top_lo_d = 4'b0000;

  logic      mid_oe = 1'b0;
  logic [3:0] mid_din = 4'b0000;
  logic [3:0] mid_dout;

  // Slice + concat inout port bindings
  wire [1:0] nib_a, nib_b;
  logic      oe = 1'b0, ext_cat_oe = 1'b0;
  logic [3:0] din = 4'b1100;
  logic [3:0] dout;

  // Pull kind propagation through inout ports
  wire [3:0] w_p0, w_p1;
  pull_child u_pull (.p0(w_p0), .p1(w_p1));

  bufif1 thi [3:0] (full_bus[7:4], top_hi_d, top_hi_oe);
  bufif1 tlo [3:0] (full_bus[3:0], top_lo_d, top_lo_oe);

  // Named slice connection
  mid_io u_mid (
    .bus(full_bus[3:0]),
    .oe(mid_oe),
    .din(mid_din),
    .dout(mid_dout)
  );

  // Concatenation inout connection + .name implicit port syntax
  leaf_io u_concat (
    .bus({nib_a, nib_b}),
    .oe,
    .din,
    .dout
  );

  logic [1:0] ext_b = 2'b11;
  bufif1 pb_cat [1:0] (nib_b, ext_b, ext_cat_oe);

  initial begin
    #1 $display("init full=%b mid=%b pull=%b/%b", full_bus, mid_dout, w_p0, w_p1);

    // Leaf drives lower nibble, top drives upper nibble
    mid_oe = 1'b1; mid_din = 4'b0101;
    top_hi_oe = 1'b1; top_hi_d = 4'b1011;
    #1 $display("turn1 full=%b mid=%b", full_bus, mid_dout);

    // Top takes over lower nibble while leaf releases
    mid_oe = 1'b0;
    top_lo_oe = 1'b1; top_lo_d = 4'b1100;
    #1 $display("turn2 full=%b mid=%b", full_bus, mid_dout);

    // Contention on lower nibble (top=1100, leaf=1010 -> 1xx0)
    mid_oe = 1'b1; mid_din = 4'b1010;
    #1 $display("conf full=%b mid=%b", full_bus, mid_dout);

    // Concat inout turn-taking (child drives {nib_a, nib_b}, then parent drives nib_b)
    oe = 1'b1; din = 4'b1001;
    #1 $display("cat1 a=%b b=%b dout=%b", nib_a, nib_b, dout);
    oe = 1'b0; ext_cat_oe = 1'b1;
    #1 $display("cat2 a=%b b=%b dout=%b", nib_a, nib_b, dout);
    $finish;
  end
endmodule
""",
    ),
    # -------------------------------------------------------------------------
    # Phase 2B (v0.2.0) — R2: combinational functions & procedural tasks
    # -------------------------------------------------------------------------
    EvalCase(
        name="r2_functions_basic_and_calls",
        sv="""package math_pkg;
  function automatic logic [7:0] pkg_alu(
    input logic [1:0] op,
    input logic [7:0] a,
    input logic [7:0] b
  );
    case (op)
      2'd0: return a + b;
      2'd1: return a - b;
      2'd2: return a ^ b;
      default: return (a & b) | 8'h01;
    endcase
  endfunction

  function automatic logic pkg_parity(input logic [7:0] v);
    pkg_parity = ^v; // implicit function-name return assignment
  endfunction
endpackage

module r2_functions_basic_and_calls;
  import math_pkg::*;

  logic [7:0] x = 8'h12, y = 8'h05;
  logic [1:0] sel = 2'd0;
  wire  [7:0] comb_res;
  wire        comb_par;

  function automatic logic [7:0] mix_val(input logic [7:0] a, input logic [7:0] b);
    logic [7:0] tmp;
    tmp = pkg_alu(sel, a, b);
    return tmp + 8'd3;
  endfunction

  function automatic logic signed [7:0] clamp_s8(input logic signed [11:0] v);
    if (v > 12'sd100) return 8'sd100;
    if (v < -12'sd100) return -8'sd100;
    clamp_s8 = v[7:0];
  endfunction

  function automatic void split_nibbles(
    input  logic [7:0] v,
    output logic [3:0] hi,
    output logic [3:0] lo
  );
    hi = v[7:4];
    lo = v[3:0];
  endfunction

  // Continuous assign calling functions
  assign comb_res = mix_val(x, y);
  assign comb_par = math_pkg::pkg_parity(comb_res);

  logic [3:0] nhi, nlo;
  logic signed [7:0] cs0, cs1, cs2;

  initial begin
    #1 $display("c0=%0h p0=%b", comb_res, comb_par);
    sel = 2'd1; x = 8'h40; y = 8'h15;
    #1 $display("c1=%0h p1=%b", comb_res, comb_par);
    sel = 2'd2;
    #1 $display("c2=%0h p2=%b", comb_res, comb_par);
    sel = 2'd3;
    #1 $display("c3=%0h p3=%b", comb_res, comb_par);

    split_nibbles(8'hA7, nhi, nlo);
    cs0 = clamp_s8(12'sd150);
    cs1 = clamp_s8(-12'sd250);
    cs2 = clamp_s8(-12'sd42);
    $display("split=%0h_%0h clamp=%0d,%0d,%0d", nhi, nlo, cs0, cs1, cs2);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="r2_function_lifetime_and_args",
        sv="""module r2_function_lifetime_and_args;
  // Recursive automatic function
  function automatic int fib(input int n);
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
  endfunction

  // Explicit static local retention across calls
  function int accum(input int delta);
    static int acc = 10;
    acc = acc + delta;
    return acc;
  endfunction

  // output / inout / ref args + early return in loop
  function automatic int scan_and_mutate(
    input  logic [7:0] target,
    output logic [7:0] out_v,
    inout  logic [7:0] io_v,
    ref    logic [7:0] ref_v
  );
    out_v = target ^ 8'h0F;
    io_v  = io_v + 8'd5;
    ref_v = ref_v + 8'd10;
    for (int i = 0; i < 8; i++) begin
      if (target[i]) return i;
    end
    return -1;
  endfunction

  function automatic void early_void(input int x, output int y);
    y = 99;
    if (x < 0) return;
    y = x * 3;
  endfunction

  logic [7:0] o_sig, io_sig, r_sig;
  int idx0, idx1, y0, y1;

  initial begin
    $display("fib=%0d,%0d,%0d,%0d", fib(0), fib(1), fib(5), fib(7));
    $display("acc=%0d,%0d,%0d", accum(5), accum(-3), accum(8));

    io_sig = 8'd20;
    r_sig  = 8'd30;
    idx0 = scan_and_mutate(8'b0010_1000, o_sig, io_sig, r_sig);
    $display("mut0 idx=%0d o=%0h io=%0d r=%0d", idx0, o_sig, io_sig, r_sig);

    idx1 = scan_and_mutate(8'b0000_0000, o_sig, io_sig, r_sig);
    $display("mut1 idx=%0d o=%0h io=%0d r=%0d", idx1, o_sig, io_sig, r_sig);

    early_void(-5, y0);
    early_void(7, y1);
    $display("void=%0d,%0d", y0, y1);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="r2_tasks_timing_and_args",
        sv="""module r2_tasks_timing_and_args;
  logic clk = 0;
  always #5 clk = ~clk;

  logic [7:0] bus_out = 8'h00;

  task automatic pulse_and_sample(
    input  logic [7:0] din,
    output logic [7:0] dout,
    inout  logic [7:0] io_val,
    ref    logic [7:0] ref_val
  );
    @(posedge clk);
    bus_out <= din;
    #2;
    dout    = din + 8'd1;
    io_val  = io_val + din;
    ref_val = ref_val ^ 8'h55;
  endtask

  task count_calls(output int c);
    static int calls = 0;
    calls = calls + 1;
    c = calls;
  endtask

  task automatic maybe_wait(input logic skip, output int tag);
    tag = 11;
    if (skip) return;
    #10;
    tag = 22;
  endtask

  logic [7:0] d_cap, io_sig, ref_sig;
  int c1, c2, t1, t2;

  initial begin
    io_sig  = 8'd10;
    ref_sig = 8'h0F;
    pulse_and_sample(8'h20, d_cap, io_sig, ref_sig);
    $display("t=%0t bus=%0h d=%0h io=%0d ref=%0h", $time, bus_out, d_cap, io_sig, ref_sig);

    pulse_and_sample(8'h05, d_cap, io_sig, ref_sig);
    $display("t=%0t bus=%0h d=%0h io=%0d ref=%0h", $time, bus_out, d_cap, io_sig, ref_sig);

    count_calls(c1);
    count_calls(c2);
    $display("cnt=%0d,%0d", c1, c2);

    maybe_wait(1'b1, t1);
    $display("early t=%0t tag=%0d", $time, t1);
    maybe_wait(1'b0, t2);
    $display("norm  t=%0t tag=%0d", $time, t2);
    $finish;
  end
endmodule
""",
    ),
    # -------------------------------------------------------------------------
    # Phase 2B (v0.2.0) — R3: packed struct member reads/writes
    # -------------------------------------------------------------------------
    EvalCase(
        name="r3_packed_struct_members",
        sv="""module r3_packed_struct_members;
  typedef struct packed {
    logic signed [7:0] s8;
    logic        [7:0] u8;
    logic        [3:0] tag;
  } inner_t;

  typedef struct packed {
    logic   [3:0] flags;
    inner_t       inner;
    logic   [7:0] tail;
  } outer_t;

  inner_t p1, p2, p3;
  outer_t o1, o2;

  initial begin
    // Positional assign pattern
    p1 = '{-8'sd12, 8'h3C, 4'hA};
    // Named assign pattern
    p2 = '{tag: 4'h5, u8: 8'hF0, s8: -8'sd1};
    // Named + default assign pattern
    p3 = '{tag: 4'h9, default: '0};

    $display("p1 s8=%0d u8=%0d tag=%0h raw=%0h", p1.s8, p1.u8, p1.tag, p1);
    $display("p2 s8=%0d u8=%0d tag=%0h raw=%0h", p2.s8, p2.u8, p2.tag, p2);
    $display("p3 s8=%0d u8=%0d tag=%0h raw=%0h", p3.s8, p3.u8, p3.tag, p3);

    // Field bit-select and part-select writes
    p1.u8[3:0] = 4'h7;
    p1.u8[7]   = 1'b1;
    p1.tag[2:1] = 2'b11;
    $display("p1_mod u8=%0h tag=%0h raw=%0h", p1.u8, p1.tag, p1);

    // Nested packed struct (use %0h / %0d on unsigned fields, avoiding 2-level nested signed %0d
    // and 2-level nested field part-select writes which insim 0.1.0 mis-handles; covered in v02_language.rs)
    o1 = '{flags: 4'hC, inner: p1, tail: 8'h5A};
    o2 = o1;
    o2.inner.tag = 4'h3;
    o2.inner.u8 = 8'hBE;
    o2.tail[7:4] = 4'h9;
    $display("o1 fl=%0h tag=%0h u8=%0h tail=%0h raw=%0h",
             o1.flags, o1.inner.tag, o1.inner.u8, o1.tail, o1);
    $display("o2 fl=%0h tag=%0h u8=%0h tail=%0h eq=%0d neq=%0d",
             o2.flags, o2.inner.tag, o2.inner.u8, o2.tail, (o1 == o2), (o1 != o2));
    $finish;
  end
endmodule
""",
    ),
    # -------------------------------------------------------------------------
    # Phase 2B (v0.2.0) — R4: fixed-size unpacked arrays & $readmemh/$readmemb
    # -------------------------------------------------------------------------
    EvalCase(
        name="r4_unpacked_arrays",
        sv="""module r4_unpacked_arrays;
  typedef struct packed {
    logic [3:0] kind;
    logic [7:0] data;
  } elem_t;

  logic [7:0] asc [0:7];
  logic [7:0] desc [7:0];
  logic [15:0] grid [0:1][0:3];
  bit   [7:0] two_st [0:3];
  elem_t      tbl [0:3];

  int oob_hi = 8;
  int oob_neg = -1;
  int dyn = 2;

  initial begin
    for (int i = 0; i < 8; i++) begin
      asc[i]  = i[7:0] * 8'd10 + 8'd1;
      desc[i] = 8'h80 + i[7:0];
    end
    for (int r = 0; r < 2; r++) begin
      for (int c = 0; c < 4; c++) begin
        grid[r][c] = {r[3:0], 4'hA, c[7:0]};
      end
    end
    for (int i = 0; i < 4; i++) begin
      two_st[i] = 8'h20 + i[7:0];
      tbl[i] = '{kind: i[3:0], data: 8'hA0 + i[7:0]};
    end

    // Packed-struct array element field & slice write
    tbl[2].kind = 4'hF;
    tbl[2].data[3:0] = 4'h9;

    // OOB writes must be ignored without corrupting valid elements
    asc[oob_hi] = 8'hFF;
    asc[oob_neg] = 8'hEE;
    grid[2][0] = 16'hDEAD;

    $display("asc=%0h,%0h,%0h desc=%0h,%0h", asc[0], asc[dyn + 1], asc[7], desc[0], desc[7]);
    $display("grid=%0h,%0h,%0h", grid[0][2], grid[1][3], grid[2][0]);
    $display("tbl=%0h:%0h,%0h:%0h", tbl[1].kind, tbl[1].data, tbl[2].kind, tbl[2].data);
    $display("oob4=%0h oob2=%0h neg=%0h", asc[oob_hi], two_st[oob_hi], asc[oob_neg]);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="r4_readmem_hex_bin",
        sv="""module r4_readmem_hex_bin;
  logic [7:0] mem_asc [0:7];
  logic [7:0] mem_desc [7:0];
  logic [7:0] mem_3arg [0:7];
  logic [7:0] mem_4desc [0:7];
  logic [7:0] bin_arr [0:5];
  logic [7:0] grid2d [0:1][0:3];

  initial begin
    for (int i = 0; i < 8; i++) begin
      mem_asc[i]   = 8'h00;
      mem_desc[i]  = 8'h00;
      mem_3arg[i]  = 8'h00;
      mem_4desc[i] = 8'h00;
    end
    for (int i = 0; i < 6; i++) bin_arr[i] = 8'h00;

    $readmemh("prog.hex", mem_asc);
    $readmemh("prog.hex", mem_desc);
    $readmemh("seq.hex", mem_3arg, 3);
    $readmemh("seq.hex", mem_4desc, 6, 2);
    $readmemb("mask.bin", bin_arr);
    $readmemh("grid2d.hex", grid2d);

    $display("asc=%h %h %h %h %h %h %h %h",
             mem_asc[0], mem_asc[1], mem_asc[2], mem_asc[3],
             mem_asc[4], mem_asc[5], mem_asc[6], mem_asc[7]);
    $display("dsc=%h %h %h %h %h %h %h %h",
             mem_desc[7], mem_desc[6], mem_desc[5], mem_desc[4],
             mem_desc[3], mem_desc[2], mem_desc[1], mem_desc[0]);
    $display("a3=%h %h %h %h %h %h %h %h",
             mem_3arg[0], mem_3arg[1], mem_3arg[2], mem_3arg[3],
             mem_3arg[4], mem_3arg[5], mem_3arg[6], mem_3arg[7]);
    $display("a4=%h %h %h %h %h %h %h %h",
             mem_4desc[0], mem_4desc[1], mem_4desc[2], mem_4desc[3],
             mem_4desc[4], mem_4desc[5], mem_4desc[6], mem_4desc[7]);
    $display("bin=%b %b %b %b %b %b",
             bin_arr[0], bin_arr[1], bin_arr[2], bin_arr[3], bin_arr[4], bin_arr[5]);
    $display("g2d=%h %h %h %h | %h %h %h %h",
             grid2d[0][0], grid2d[0][1], grid2d[0][2], grid2d[0][3],
             grid2d[1][0], grid2d[1][1], grid2d[1][2], grid2d[1][3]);
    $finish;
  end
endmodule
""",
        files={
            "prog.hex": """// Hex fixture with @addr, underscores, truncation, and x/z
@02 1a_bc de
@05 xx z5
""",
            "seq.hex": """// Sequential values for 3-arg and 4-arg start>finish tests
11 22 33 44 55 66 77 88
""",
            "mask.bin": """// Binary fixture with underscores, @addr, and 4-state x/z
1010_0101 0011_1100
@04 1111_0000 01xz_xz10
""",
            "grid2d.hex": """// 2x4 row-major hex fixture
01 02 03 04
05 06 07 08
""",
        },
    ),
    # -------------------------------------------------------------------------
    # Tier 3 — Cross-Feature Pairwise
    # -------------------------------------------------------------------------
    EvalCase(
        name="t3_struct_arr_func_task",
        sv="""module t3_struct_arr_func_task;
  typedef struct packed {
    logic       valid;
    logic [2:0] prio;
    logic [7:0] payload;
  } slot_t;

  logic clk = 0;
  always #5 clk = ~clk;

  slot_t slots [0:3];

  function automatic slot_t make_slot(
    input logic       v,
    input logic [2:0] p,
    input logic [7:0] d
  );
    slot_t res;
    res = '{valid: v, prio: p, payload: d ^ 8'h3C};
    res.payload[3:0] = res.payload[3:0] + 4'd1;
    return res;
  endfunction

  task automatic promote_slot(
    inout slot_t s,
    ref   int    ops
  );
    @(posedge clk);
    if (s.valid && s.prio < 3'd7) begin
      s.prio = s.prio + 3'd1;
      s.payload[7:4] = s.payload[7:4] ^ 4'h5;
    end
    ops = ops + 1;
  endtask

  int total_ops = 0;

  initial begin
    for (int i = 0; i < 4; i++) begin
      slots[i] = make_slot(i[0], i[2:0] + 3'd2, 8'h10 * i[7:0] + 8'h04);
    end
    for (int i = 0; i < 4; i++) begin
      promote_slot(slots[i], total_ops);
    end
    for (int i = 0; i < 4; i++) begin
      $display("s%0d v=%b p=%0d d=%0h", i, slots[i].valid, slots[i].prio, slots[i].payload);
    end
    $display("ops=%0d", total_ops);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="t3_inout_gate_func",
        sv="""module io_ep (
  inout  tri1 [3:0] bus,
  input  logic      mode,
  input  logic [3:0] raw,
  output logic [3:0] obs
);
  function automatic logic [3:0] encode_data(input logic m, input logic [3:0] v);
    return m ? (v ^ 4'hA) : ~v;
  endfunction

  function automatic logic calc_oe(input logic m, input logic [3:0] v);
    return m & (|v);
  endfunction

  wire [3:0] enc;
  wire       oe;
  assign enc = encode_data(mode, raw);
  assign oe  = calc_oe(mode, raw);

  bufif1 drv [3:0] (bus, enc, oe);
  assign obs = bus;
endmodule

module t3_inout_gate_func;
  tri1  [3:0] shared_bus;
  logic       m0 = 1'b0, m1 = 1'b0;
  logic [3:0] r0 = 4'h0, r1 = 4'h0;
  logic [3:0] obs0, obs1;

  io_ep u0 (.bus(shared_bus), .mode(m0), .raw(r0), .obs(obs0));
  io_ep u1 (.bus(shared_bus), .mode(m1), .raw(r1), .obs(obs1));

  initial begin
    #1 $display("idle=%b obs=%b,%b", shared_bus, obs0, obs1);
    m0 = 1'b1; r0 = 4'h6;
    #1 $display("u0_on=%b obs=%b,%b", shared_bus, obs0, obs1);
    m0 = 1'b0; m1 = 1'b1; r1 = 4'h3;
    #1 $display("u1_on=%b obs=%b,%b", shared_bus, obs0, obs1);
    m0 = 1'b1; r0 = 4'h6; // u0 drives 6^A=1100, u1 drives 3^A=1001 -> bit2:1/0=x, bit0:0/1=x -> 1x0x
    #1 $display("both=%b obs=%b,%b", shared_bus, obs0, obs1);
    $finish;
  end
endmodule
""",
    ),
    # -------------------------------------------------------------------------
    # Tier 4 — Real-World Application Scenarios
    # -------------------------------------------------------------------------
    EvalCase(
        name="t4_tristate_bus_soc",
        sv="""module bus_master (
  input  logic       gnt,
  input  logic       wr,
  input  logic [7:0] wdata,
  inout  tri   [7:0] dq,
  output logic [7:0] rdata
);
  wire drv_en;
  assign drv_en = gnt & wr;
  bufif1 drv [7:0] (dq, wdata, drv_en);
  assign rdata = dq;
endmodule

module bus_slave #(
  parameter logic [7:0] BASE = 8'hA0
) (
  input  logic       sel,
  input  logic       wr,
  inout  tri   [7:0] dq,
  inout  tri0        ready
);
  logic [7:0] mem_reg = BASE;
  wire rd_en;
  assign rd_en = sel & ~wr;
  bufif1 dq_drv [7:0] (dq, mem_reg, rd_en);
  bufif1 rdy_drv (ready, 1'b1, sel);

  always @(*) begin
    // Combinational latch-free write handled explicitly via sampled strobe below
  end

  task automatic latch_write;
    if (sel && wr) mem_reg = dq;
  endtask
endmodule

module t4_tristate_bus_soc;
  tri  [7:0] dq;
  tri0       ready;

  logic [1:0] req = 2'b00;
  logic       wr0 = 1'b0, wr1 = 1'b0;
  logic [7:0] wd0 = 8'h00, wd1 = 8'h00;
  logic [7:0] rd0, rd1;
  logic       sel0 = 1'b0, sel1 = 1'b0;

  function automatic logic [1:0] arbitrate(input logic [1:0] r);
    if (r[0]) return 2'b01;
    if (r[1]) return 2'b10;
    return 2'b00;
  endfunction

  wire [1:0] gnt;
  assign gnt = arbitrate(req);

  bus_master m0 (.gnt(gnt[0]), .wr(wr0), .wdata(wd0), .dq(dq), .rdata(rd0));
  bus_master m1 (.gnt(gnt[1]), .wr(wr1), .wdata(wd1), .dq(dq), .rdata(rd1));
  bus_slave #(.BASE(8'hA5)) s0 (.sel(sel0), .wr(wr0 | wr1), .dq(dq), .ready(ready));
  bus_slave #(.BASE(8'h5A)) s1 (.sel(sel1), .wr(wr0 | wr1), .dq(dq), .ready(ready));

  initial begin
    #1 $display("idle dq=%b rdy=%b", dq, ready);

    // Master 0 reads Slave 0 default (0xA5)
    req = 2'b11; wr0 = 1'b0; sel0 = 1'b1; sel1 = 1'b0;
    #1 $display("m0_rd_s0=%0h rdy=%b gnt=%b", rd0, ready, gnt);

    // Master 0 writes 0x3C to Slave 1
    req = 2'b01; wr0 = 1'b1; wd0 = 8'h3C; sel0 = 1'b0; sel1 = 1'b1;
    #1 s1.latch_write();
    wr0 = 1'b0; req = 2'b00; sel1 = 1'b0;

    // Master 1 reads Slave 1 back
    req = 2'b10; wr1 = 1'b0; sel1 = 1'b1;
    #1 $display("m1_rd_s1=%0h rdy=%b gnt=%b", rd1, ready, gnt);

    // Intentional bus contention: both slave0 and slave1 read-drive simultaneously
    req = 2'b00; wr0 = 1'b0; wr1 = 1'b0; sel0 = 1'b1; sel1 = 1'b1;
    #1 $display("conf dq=%b", dq);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="t4_rom_fsm_engine",
        sv="""module t4_rom_fsm_engine;
  typedef struct packed {
    logic [3:0] op;
    logic [1:0] rd;
    logic [1:0] rs;
    logic [7:0] imm;
  } instr_t;

  logic clk = 0;
  always #5 clk = ~clk;

  logic [15:0] rom [0:7];
  logic [7:0]  regs [0:3];
  logic [7:0]  dmem [0:3];
  logic [2:0]  pc = 3'd0;
  logic        halted = 1'b0;

  function automatic instr_t decode_instr(input logic [15:0] raw);
    instr_t ins;
    ins.op  = raw[15:12];
    ins.rd  = raw[11:10];
    ins.rs  = raw[9:8];
    ins.imm = raw[7:0];
    return ins;
  endfunction

  task automatic step_cpu;
    instr_t ins;
    @(posedge clk);
    if (halted) return;
    ins = decode_instr(rom[pc]);
    case (ins.op)
      4'h1: regs[ins.rd] = ins.imm;                      // LOADI
      4'h2: regs[ins.rd] = regs[ins.rd] + regs[ins.rs];  // ADD
      4'h3: regs[ins.rd] = regs[ins.rd] - regs[ins.rs];  // SUB
      4'h4: regs[ins.rd] = regs[ins.rd] & ins.imm;       // ANDI
      4'h5: dmem[ins.imm[1:0]] = regs[ins.rd];           // ST
      4'h6: regs[ins.rd] = dmem[ins.imm[1:0]];           // LD
      4'hF: halted = 1'b1;                               // HALT
      default: ;                                         // NOP
    endcase
    if (!halted) pc = pc + 3'd1;
  endtask

  initial begin
    for (int i = 0; i < 4; i++) begin
      regs[i] = 8'h00;
      dmem[i] = 8'h00;
    end
    $readmemh("rom.hex", rom);

    repeat (10) begin
      if (!halted) step_cpu();
    end

    $display("halt=%b pc=%0d r0=%0d r1=%0d r2=%0d r3=%0d m1=%0d",
             halted, pc, regs[0], regs[1], regs[2], regs[3], dmem[1]);
    $finish;
  end
endmodule
""",
        files={
            "rom.hex": """// 16-bit instructions: {op[3:0], rd[1:0], rs[1:0], imm[7:0]}
// 0: LOADI r0, 25 (0x19)
1019
// 1: LOADI r1, 17 (0x11)
1411
// 2: ADD r0, r1 -> r0 = 42
2100
// 3: ST r0, dmem[1]
5001
// 4: SUB r0, r1 -> r0 = 25
3100
// 5: ANDI r0, 0x0F -> r0 = 9
400f
// 6: LD r2, dmem[1] -> r2 = 42
6801
// 7: HALT
f000
""",
        },
    ),
    EvalCase(
        name="t4_gpio_pad_ring",
        sv="""module pad_cell (
  inout  wire  pad,
  input  logic out_val,
  input  logic oe,
  input  logic od_mode,
  output logic in_val
);
  // Push-pull driver when ~od_mode & oe; open-drain active-low when od_mode & oe & ~out_val
  wire pp_en, od_en_n;
  assign pp_en   = oe & ~od_mode;
  assign od_en_n = ~(oe & od_mode & ~out_val);

  bufif1 u_pp (pad, out_val, pp_en);
  notif0 u_od (pad, 1'b1, od_en_n); // active low enable (od_en_n=0) drives ~1 = 0
  assign in_val = pad;
endmodule

module t4_gpio_pad_ring;
  tri0 p0, p1;
  tri1 p2, p3;

  // Connect pad cells directly to tri0/tri1 nets
  logic [3:0] out_v = 4'b0000;
  logic [3:0] oe    = 4'b0000;
  logic [3:0] od    = 4'b0000;
  logic [3:0] in_v;

  pad_cell c0 (.pad(p0), .out_val(out_v[0]), .oe(oe[0]), .od_mode(od[0]), .in_val(in_v[0]));
  pad_cell c1 (.pad(p1), .out_val(out_v[1]), .oe(oe[1]), .od_mode(od[1]), .in_val(in_v[1]));
  pad_cell c2 (.pad(p2), .out_val(out_v[2]), .oe(oe[2]), .od_mode(od[2]), .in_val(in_v[2]));
  pad_cell c3 (.pad(p3), .out_val(out_v[3]), .oe(oe[3]), .od_mode(od[3]), .in_val(in_v[3]));

  logic ext2 = 1'bz;
  assign p2 = ext2;

  initial begin
    // Idle: p0/p1 pull down (0), p2/p3 pull up (1)
    #1 $display("idle=%b", in_v);

    // Push-pull drive p0=1, p1=0, open-drain p2=0 (od=1, out=0), open-drain p3=1 (Hi-Z -> tri1=1)
    oe = 4'b1111; od = 4'b1100; out_v = 4'b1001;
    #1 $display("drv1=%b", in_v);

    // External drives p2=1 while open-drain c2 pulls low -> contention x
    ext2 = 1'b1;
    #1 $display("conf=%b", in_v);

    // Release c2 open-drain (out_v[2]=1) -> ext2=1 agrees with tri1
    out_v[2] = 1'b1;
    #1 $display("rel2=%b", in_v);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="t4_packet_router",
        sv="""module t4_packet_router;
  typedef struct packed {
    logic [1:0] dst;
    logic [1:0] prio;
    logic [7:0] payload;
    logic [3:0] crc;
  } pkt_t;

  logic clk = 0;
  always #5 clk = ~clk;

  pkt_t fifo0 [0:3];
  pkt_t fifo1 [0:3];
  int wr0 = 0, rd0 = 0, cnt0 = 0;
  int wr1 = 0, rd1 = 0, cnt1 = 0;
  int dropped = 0;

  function automatic logic [3:0] calc_crc(
    input logic [1:0] d,
    input logic [1:0] p,
    input logic [7:0] pay
  );
    return {d, p} ^ pay[7:4] ^ pay[3:0];
  endfunction

  task automatic enqueue_pkt(
    input logic [1:0] d,
    input logic [1:0] p,
    input logic [7:0] pay
  );
    pkt_t pkt;
    @(posedge clk);
    pkt = '{dst: d, prio: p, payload: pay, crc: calc_crc(d, p, pay)};
    if (d == 2'd0) begin
      if (cnt0 < 4) begin
        fifo0[wr0] = pkt;
        wr0 = (wr0 + 1) & 3;
        cnt0 = cnt0 + 1;
      end else begin
        dropped = dropped + 1;
      end
    end else begin
      if (cnt1 < 4) begin
        fifo1[wr1] = pkt;
        wr1 = (wr1 + 1) & 3;
        cnt1 = cnt1 + 1;
      end else begin
        dropped = dropped + 1;
      end
    end
  endtask

  task automatic dequeue_pkt(input logic [1:0] port, output pkt_t out_p, output logic ok);
    @(posedge clk);
    out_p = '{default: '0};
    ok = 1'b0;
    if (port == 2'd0 && cnt0 > 0) begin
      out_p = fifo0[rd0];
      rd0 = (rd0 + 1) & 3;
      cnt0 = cnt0 - 1;
      ok = 1'b1;
    end else if (port == 2'd1 && cnt1 > 0) begin
      out_p = fifo1[rd1];
      rd1 = (rd1 + 1) & 3;
      cnt1 = cnt1 - 1;
      ok = 1'b1;
    end
  endtask

  pkt_t rx;
  logic got;

  initial begin
    enqueue_pkt(2'd0, 2'd1, 8'hA1);
    enqueue_pkt(2'd0, 2'd2, 8'hB2);
    enqueue_pkt(2'd1, 2'd3, 8'hC3);
    enqueue_pkt(2'd0, 2'd0, 8'hD4);
    enqueue_pkt(2'd0, 2'd1, 8'hE5);
    enqueue_pkt(2'd0, 2'd2, 8'hF6); // overflows port 0 fifo (depth 4)

    $display("cnt=%0d,%0d drop=%0d", cnt0, cnt1, dropped);

    repeat (4) begin
      dequeue_pkt(2'd0, rx, got);
      $display("p0 ok=%b pr=%0d pay=%0h crc=%0h", got, rx.prio, rx.payload, rx.crc);
    end
    dequeue_pkt(2'd0, rx, got); // empty
    $display("p0_empty ok=%b", got);
    dequeue_pkt(2'd1, rx, got);
    $display("p1 ok=%b pr=%0d pay=%0h crc=%0h", got, rx.prio, rx.payload, rx.crc);
    $finish;
  end
endmodule
""",
    ),
    EvalCase(
        name="t4_dual_bank_mem_ctrl",
        sv="""module mem_bank #(
  parameter string INIT_FILE = "bank0.bin"
) (
  input  logic       cs,
  input  logic       we,
  input  logic [1:0] addr,
  inout  tri   [7:0] dq
);
  logic [7:0] mem [0:3];
  wire        rd_en;
  assign rd_en = cs & ~we;
  bufif1 dq_drv [7:0] (dq, mem[addr], rd_en);

  initial begin
    $readmemb(INIT_FILE, mem);
  end

  task automatic do_write(input logic [1:0] a, input logic [7:0] d);
    mem[a] = d;
  endtask
endmodule

module t4_dual_bank_mem_ctrl;
  typedef struct packed {
    logic       bank;
    logic       we;
    logic [1:0] addr;
    logic [7:0] wdata;
  } mem_desc_t;

  logic clk = 0;
  always #5 clk = ~clk;

  tri   [7:0] dq;
  logic       ctrl_oe = 1'b0;
  logic [7:0] ctrl_wdata = 8'h00;
  bufif1 ctrl_drv [7:0] (dq, ctrl_wdata, ctrl_oe);

  logic       cs0 = 1'b0, cs1 = 1'b0, we = 1'b0;
  logic [1:0] addr = 2'd0;

  mem_bank #(.INIT_FILE("bank0.bin")) u_b0 (.cs(cs0), .we(we), .addr(addr), .dq(dq));
  mem_bank #(.INIT_FILE("bank1.bin")) u_b1 (.cs(cs1), .we(we), .addr(addr), .dq(dq));

  task automatic bus_xfer(
    input  mem_desc_t desc,
    output logic [7:0] rdata,
    output int         xcount
  );
    static int xfers = 0;
    @(posedge clk);
    cs0  = ~desc.bank;
    cs1  =  desc.bank;
    we   =  desc.we;
    addr =  desc.addr;
    ctrl_oe    = desc.we;
    ctrl_wdata = desc.wdata;
    #1;
    xfers = xfers + 1;
    xcount = xfers;
    if (desc.we) begin
      if (desc.bank == 1'b0) u_b0.do_write(desc.addr, dq);
      else                   u_b1.do_write(desc.addr, dq);
      rdata = dq;
    end else begin
      rdata = dq;
    end
    @(posedge clk);
    cs0 = 1'b0; cs1 = 1'b0; we = 1'b0; ctrl_oe = 1'b0;
  endtask

  logic [7:0] rd;
  int xc;

  initial begin
    #1 $display("idle dq=%b", dq);
    bus_xfer('{bank: 1'b0, we: 1'b0, addr: 2'd1, wdata: 8'h00}, rd, xc);
    $display("x%0d b0[1]=%0h", xc, rd);
    bus_xfer('{bank: 1'b1, we: 1'b0, addr: 2'd2, wdata: 8'h00}, rd, xc);
    $display("x%0d b1[2]=%0h", xc, rd);
    bus_xfer('{bank: 1'b0, we: 1'b1, addr: 2'd1, wdata: 8'hE7}, rd, xc);
    $display("x%0d wr0=%0h", xc, rd);
    bus_xfer('{bank: 1'b0, we: 1'b0, addr: 2'd1, wdata: 8'h00}, rd, xc);
    $display("x%0d b0[1]_new=%0h", xc, rd);
    $finish;
  end
endmodule
""",
        files={
            "bank0.bin": """// Bank 0 initial contents
0001_0000
0010_0001
0011_0010
0100_0011
""",
            "bank1.bin": """// Bank 1 initial contents
1010_0000
1010_0001
1010_0010
1010_0011
""",
        },
    ),
]


def run_svpp(bin_path: Path, sv_file: Path, backend: str, threads: int | None) -> dict:
    cmd = [str(bin_path), sv_file.name, "--json", "--backend", backend]
    if threads is not None and backend == "parallel":
        cmd.extend(["--threads", str(threads)])
    proc = subprocess.run(cmd, cwd=sv_file.parent, capture_output=True, text=True, check=False)
    try:
        payload = json.loads(proc.stdout.strip())
    except json.JSONDecodeError:
        payload = {"schema": "svpp.raw/1", "stdout": proc.stdout, "stderr": proc.stderr}
    payload["returncode"] = proc.returncode
    return payload


def run_oracle(oracle_bin: Path, sv_file: Path) -> tuple[str | None, list[str], str | None]:
    proc = subprocess.run(
        [str(oracle_bin), sv_file.name, "--no-cache"],
        cwd=sv_file.parent,
        capture_output=True,
        text=True,
        check=False,
    )
    warnings = [
        ln
        for ln in (proc.stdout.splitlines() + proc.stderr.splitlines())
        if "[insim][warning]" in ln
    ]
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()
        err = f"oracle exited with code {proc.returncode}" + (f": {detail}" if detail else "")
        return None, warnings, err
    # Strip insim startup banner and finish footer lines; preserve any [insim][warning] lines.
    lines = [
        ln
        for ln in proc.stdout.splitlines()
        if not ln.startswith("=== insim ")
        and not ln.startswith("git ")
        and not ln.startswith("Simulation finished at time ")
    ]
    return "\n".join(lines).strip(), warnings, None


def load_cases_dir(cases_dir: Path) -> list[EvalCase]:
    loaded: list[EvalCase] = []
    seen: set[str] = set()

    # 1. Per-case subdirectories: <cases_dir>/<name>/<name>.sv (or sole *.sv)
    for sub in sorted(p for p in cases_dir.iterdir() if p.is_dir()):
        sv_candidate = sub / f"{sub.name}.sv"
        if not sv_candidate.is_file():
            svs = sorted(sub.glob("*.sv"))
            if len(svs) != 1:
                continue
            sv_candidate = svs[0]
        aux: dict[str, str] = {}
        for asset in sorted(sub.rglob("*")):
            if asset.is_file() and asset != sv_candidate and asset.suffix != ".sv":
                aux[str(asset.relative_to(sub))] = asset.read_text(encoding="utf-8")
        loaded.append(
            EvalCase(
                name=sub.name,
                sv=sv_candidate.read_text(encoding="utf-8"),
                files=aux,
            )
        )
        seen.add(sub.name)

    # 2. Top-level *.sv files with sibling non-.sv fixture files
    sibling_aux: dict[str, str] = {
        p.name: p.read_text(encoding="utf-8")
        for p in sorted(cases_dir.iterdir())
        if p.is_file() and p.suffix != ".sv"
    }
    for p in sorted(cases_dir.glob("*.sv")):
        if p.stem not in seen:
            loaded.append(
                EvalCase(
                    name=p.stem,
                    sv=p.read_text(encoding="utf-8"),
                    files=dict(sibling_aux),
                )
            )
    return loaded


def materialize_case(base_dir: Path, case: EvalCase) -> Path:
    base_root = base_dir.resolve()
    if (
        not case.name
        or case.name in {".", ".."}
        or "/" in case.name
        or "\\" in case.name
        or "\0" in case.name
        or Path(case.name).is_absolute()
        or Path(case.name).parts != (case.name,)
    ):
        raise ValueError(f"Unsafe case name: {case.name!r}")
    case_dir = base_root / case.name
    case_root = case_dir.resolve()
    if case_root.parent != base_root:
        raise ValueError(f"Unsafe case directory outside base directory: {case.name!r}")
    case_dir.mkdir(parents=True, exist_ok=True)
    sv_path = (case_root / f"{case.name}.sv").resolve()
    if sv_path.parent != case_root:
        raise ValueError(f"Unsafe SV path outside case directory: {case.name!r}")
    sv_path.write_text(case.sv, encoding="utf-8")
    for rel_path, content in case.files.items():
        if Path(rel_path).is_absolute():
            raise ValueError(f"Unsafe absolute auxiliary path: {rel_path}")
        dest = (case_root / rel_path).resolve()
        if case_root not in dest.parents:
            raise ValueError(f"Unsafe auxiliary path outside case directory: {rel_path}")
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(content, encoding="utf-8")
    return sv_path


def main() -> int:
    parser = argparse.ArgumentParser(description="sv++ automated evaluation & differential harness")
    parser.add_argument(
        "--svpp",
        "--svl",
        dest="svpp",
        type=Path,
        default=Path(__file__).resolve().parent.parent
        / "out"
        / "build"
        / "release"
        / "apps"
        / "svpp"
        / "sv++",
        help="Path to sv++ / svpp binary (default: out/build/release/apps/svpp/sv++)",
    )
    parser.add_argument(
        "--oracle",
        type=Path,
        default=Path.home() / "Silicon" / "git" / "active" / "insim" / "target" / "release" / "insim",
        help="Optional reference simulator binary for differential parity checks",
    )
    parser.add_argument("--threads", type=int, default=4, help="Threads for --backend parallel")
    parser.add_argument(
        "--cases-dir",
        type=Path,
        default=None,
        help="Optional directory of extra .sv cases (top-level or per-case subdirectories with auxiliary files)",
    )
    args = parser.parse_args()

    if not args.svpp.exists():
        print(
            json.dumps(
                {
                    "schema": "svpp.eval/1",
                    "error": f"sv++ binary not found at {args.svpp}; build with `cmake --preset release && cmake --build --preset release`",
                }
            )
        )
        return 2

    use_oracle = args.oracle.exists()
    cases: list[EvalCase] = list(BUILTIN_CASES)
    if args.cases_dir is not None:
        if not args.cases_dir.is_dir():
            print(
                json.dumps(
                    {
                        "schema": "svpp.eval/1",
                        "error": f"--cases-dir does not exist or is not a directory: {args.cases_dir}",
                    }
                )
            )
            return 2
        cases.extend(load_cases_dir(args.cases_dir))

    results = []
    passed = 0
    determinism_ok = 0
    oracle_checked = 0
    oracle_matched = 0
    total_deltas = 0
    total_wall_us = 0

    with tempfile.TemporaryDirectory(prefix="svpp_eval_") as tmp:
        tmp_root = Path(tmp)
        for case in cases:
            sv_path = materialize_case(tmp_root, case)

            scalar = run_svpp(args.svpp, sv_path, "scalar", None)
            parallel = run_svpp(args.svpp, sv_path, "parallel", args.threads)

            ok = scalar.get("returncode") == 0 and parallel.get("returncode") == 0
            det = (
                ok
                and scalar.get("stdout") == parallel.get("stdout")
                and scalar.get("end_time") == parallel.get("end_time")
            )
            if ok:
                passed += 1
            if det:
                determinism_ok += 1

            total_deltas += int(scalar.get("delta_count", 0))
            total_wall_us += int(scalar.get("wall_us", 0))

            oracle_match = None
            oracle_warnings: list[str] = []
            oracle_error: str | None = None
            if use_oracle:
                oracle_out, oracle_warnings, oracle_error = run_oracle(args.oracle, sv_path)
                oracle_checked += 1
                if oracle_error is not None or oracle_out is None:
                    oracle_match = False
                    if oracle_error is None:
                        oracle_error = "oracle returned no output"
                else:
                    oracle_match = (not oracle_warnings) and (
                        scalar.get("stdout", "").strip() == oracle_out
                    )
                    if oracle_match:
                        oracle_matched += 1

            case_entry: dict[str, object] = {
                "case": case.name,
                "ok": ok,
                "determinism_ok": det,
                "oracle_match": oracle_match,
                "end_time": scalar.get("end_time"),
                "delta_count": scalar.get("delta_count"),
                "scalar_wall_us": scalar.get("wall_us"),
                "parallel_wall_us": parallel.get("wall_us"),
            }
            if oracle_warnings:
                case_entry["oracle_warnings"] = oracle_warnings
            if oracle_error is not None:
                case_entry["oracle_error"] = oracle_error
            results.append(case_entry)

    deltas_per_sec = (total_deltas * 1_000_000.0 / total_wall_us) if total_wall_us > 0 else 0.0
    summary = {
        "schema": "svpp.eval/1",
        "total_cases": len(cases),
        "passed": passed,
        "determinism_passed": determinism_ok,
        "oracle_available": use_oracle,
        "oracle_checked": oracle_checked,
        "oracle_matched": oracle_matched,
        "total_deltas": total_deltas,
        "total_wall_us": total_wall_us,
        "deltas_per_sec": round(deltas_per_sec, 2),
        "cases": results,
    }
    print(json.dumps(summary, indent=2))
    all_good = passed == len(cases) and determinism_ok == len(cases) and oracle_matched == oracle_checked
    return 0 if all_good else 1


if __name__ == "__main__":
    sys.exit(main())
