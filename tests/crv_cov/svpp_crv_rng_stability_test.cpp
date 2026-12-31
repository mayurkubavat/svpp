// =============================================================================
// tests/crv_cov/svpp_crv_crv_deep_stability_test.cpp
// IEEE 1800-2023 §18 RNG Hierarchy Stability, solve..before/dist, soft/disable soft &
// foreach/unique
// =============================================================================

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <string>

#include "svpp_crv_stability_helpers.hpp"

namespace {

using svpp::crv_test::RunMatrixSv;
using svpp::crv_test::SimCheckResult;
using svpp::sim::BackendKind;

// =============================================================================
// F0: IEEE 1800-2023 §18.14 Per-Thread & Per-Object RNG Hierarchy & Stability
//     Covers corners (0,0), (0,1), (0,2), (0,3) + scalar==parallel parity
// =============================================================================

TEST(SvppCrvRngStabilityTest, RngHierarchyStabilityAllScopes) {
  const std::string sv = R"sv(
class BaseItem;
  rand bit [15:0] x;
  rand bit [15:0] y;
  constraint c_base { x inside {[16'd10:16'd50000]}; y inside {[16'd10:16'd50000]}; }
  function string capture_self_state();
    return get_randstate();
  endfunction
  function void restore_self_state(string st);
    set_randstate(st);
  endfunction
  function void reseed_self(int s);
    srandom(s);
  endfunction
endclass

class DerivedItem extends BaseItem;
  rand bit [7:0] tag;
  constraint c_tag { tag inside {[8'd1:8'd200]}; }
endclass

class ChildItem;
  rand bit [7:0] val;
  constraint c_val { val inside {[8'd1:8'd250]}; }
endclass

class ArrayHolder;
  rand ChildItem items[3];
  rand bit [7:0] hdr;
  constraint c_hdr { hdr inside {[8'd1:8'd250]}; }
  function new();
    for (int i = 0; i < 3; i++) items[i] = new();
  endfunction
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  // Scope 0: single_class — srandom, get/set_randstate, sibling isolation, thread std::randomize
  task automatic run_scope0();
    automatic BaseItem a1 = new();
    automatic BaseItem a2 = new();
    automatic BaseItem b1 = new();
    automatic BaseItem b2 = new();
    automatic process self_p = process::self();
    string st_obj, st_proc, st_base;
    int r1, r2, s1a, s1b, s2a, s2b;
    bit [15:0] x1, y1, x2, y2, bx1, by1, bx2, by2;

    // 1. Identical srandom(seed) on two objects yields identical randomize() streams.
    a1.srandom(7777);
    a2.srandom(7777);
    void'(a1.randomize());
    void'(a2.randomize());
    if (a1.x != a2.x || a1.y != a2.y) return;

    // 2. Object get_randstate() / set_randstate() replays exact subsequent stream.
    st_obj = a1.get_randstate();
    void'(a1.randomize());
    x1 = a1.x; y1 = a1.y;
    void'(a1.randomize());
    a1.set_randstate(st_obj);
    void'(a1.randomize());
    x2 = a1.x; y2 = a1.y;
    if (x1 != x2 || y1 != y2) return;

    // 3. Sibling isolation: extra randomize() calls on `a1` do NOT perturb `b1` or parent.
    st_base = self_p.get_randstate();
    a1 = new();
    b1 = new();
    for (int i = 0; i < 12; i++) void'(a1.randomize());
    void'(b1.randomize());
    bx1 = b1.x; by1 = b1.y;
    r1 = $urandom();

    self_p.set_randstate(st_base);
    a2 = new();
    b2 = new();
    void'(b2.randomize());
    bx2 = b2.x; by2 = b2.y;
    r2 = $urandom();
    if (bx1 != bx2 || by1 != by2 || r1 != r2) return;

    // 4. Thread get_randstate() / set_randstate() replays both $urandom and std::randomize.
    st_proc = self_p.get_randstate();
    void'(std::randomize(s1a, s1b) with { s1a inside {[1:5000]}; s1b inside {[1:5000]}; });
    r1 = $urandom();
    self_p.set_randstate(st_proc);
    void'(std::randomize(s2a, s2b) with { s2a inside {[1:5000]}; s2b inside {[1:5000]}; });
    r2 = $urandom();
    if (s1a != s2a || s1b != s2b || r1 != r2) return;

    digest = digest ^ {x1, y1} ^ s1a ^ r1;
    s0_ok = 1;
  endtask

  // Scope 1: derived_polymorphic — base handle srandom / get_randstate / set_randstate & `this`
  task automatic run_scope1();
    automatic DerivedItem d1 = new();
    automatic DerivedItem d2 = new();
    automatic BaseItem bp1 = d1;
    automatic BaseItem bp2 = d2;
    string st;
    bit [15:0] x1, y1;
    bit [7:0] t1;

    bp1.srandom(9001);
    bp2.reseed_self(9001);
    void'(bp1.randomize());
    void'(bp2.randomize());
    if (d1.x != d2.x || d1.y != d2.y || d1.tag != d2.tag) return;

    st = bp1.get_randstate();
    void'(bp1.randomize());
    x1 = d1.x; y1 = d1.y; t1 = d1.tag;
    void'(bp1.randomize());
    d1.restore_self_state(st);
    void'(bp1.randomize());
    if (d1.x != x1 || d1.y != y1 || d1.tag != t1) return;

    digest = digest ^ {x1, 8'd0, t1};
    s1_ok = 1;
  endtask

  // Scope 2: fork_multi_thread — thread A extra draws NEVER perturb thread B; replay across fork
  task automatic run_scope2();
    automatic process p = process::self();
    string st_before_fork;
    int b_u1, b_u2, b_std1, b_std2;
    bit [15:0] b_obj1, b_obj2;

    st_before_fork = p.get_randstate();

    fork
      begin : thread_a_noisy
        automatic BaseItem ta = new();
        int tmp;
        for (int i = 0; i < 15; i++) begin
          void'($urandom());
          void'(std::randomize(tmp) with { tmp inside {[1:1000]}; });
          void'(ta.randomize());
        end
      end
      begin : thread_b_run1
        automatic BaseItem tb = new();
        b_u1 = $urandom();
        void'(std::randomize(b_std1) with { b_std1 inside {[1:10000]}; });
        void'(tb.randomize());
        b_obj1 = tb.x;
      end
    join

    p.set_randstate(st_before_fork);

    fork
      begin : thread_a_silent
      end
      begin : thread_b_run2
        automatic BaseItem tb = new();
        b_u2 = $urandom();
        void'(std::randomize(b_std2) with { b_std2 inside {[1:10000]}; });
        void'(tb.randomize());
        b_obj2 = tb.x;
      end
    join

    if (b_u1 == b_u2 && b_std1 == b_std2 && b_obj1 == b_obj2) begin
      digest = digest ^ b_u1 ^ b_std1 ^ {16'd0, b_obj1};
      s2_ok = 1;
    end
  endtask

  // Scope 3: nested_subobject_array — parent RNG state replays full nested array & isolates sibling
  task automatic run_scope3();
    automatic ArrayHolder h1 = new();
    automatic ArrayHolder h2 = new();
    string st;
    bit [7:0] hdr1, v0, v1, v2;

    h1.srandom(4242);
    st = h1.get_randstate();
    void'(h1.randomize());
    hdr1 = h1.hdr; v0 = h1.items[0].val; v1 = h1.items[1].val; v2 = h1.items[2].val;

    for (int i = 0; i < 8; i++) void'(h2.randomize());

    h1.set_randstate(st);
    void'(h1.randomize());
    if (h1.hdr == hdr1 && h1.items[0].val == v0 &&
        h1.items[1].val == v1 && h1.items[2].val == v2) begin
      digest = digest ^ {hdr1, v0, v1, v2};
      s3_ok = 1;
    end
  endtask

  initial begin
    run_scope0();
    run_scope1();
    run_scope2();
    run_scope3();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult scalar =
      RunMatrixSv("crv_f0_rng.sv", sv, 2026u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);
  EXPECT_NE(scalar.digest, 0u);

  const SimCheckResult parallel =
      RunMatrixSv("crv_f0_rng.sv", sv, 2026u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.s0_ok, 1u);
  EXPECT_EQ(parallel.s1_ok, 1u);
  EXPECT_EQ(parallel.s2_ok, 1u);
  EXPECT_EQ(parallel.s3_ok, 1u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

// =============================================================================
// F1: IEEE 1800-2023 §18.5.10 `solve...before` & §18.5.4 `dist` (`:=` / `:/`)
//     Covers corners (1,0), (1,1), (1,2), (1,3)
// =============================================================================

TEST(SvppCrvRngStabilityTest, SolveBeforeAndDistAllScopes) {
  const std::string sv = R"sv(
class SbBase;
  rand bit sel;
  rand bit [7:0] d;
  rand bit [3:0] w_val;
  constraint c_sb {
    sel -> (d == 8'd0);
    solve sel before d;
    w_val dist { 4'd0 := 10, [4'd1:4'd4] := 10 };
  }
endclass

class SbDerived extends SbBase;
  rand bit [3:0] w_rng;
  constraint c_drv {
    w_rng dist { 4'd0 :/ 10, [4'd1:4'd4] :/ 10 };
  }
endclass

class SbContainer;
  rand SbBase items[3];
  function new();
    for (int i = 0; i < 3; i++) items[i] = new();
  endfunction
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  task automatic run_all();
    // Scope 0: single_class
    begin
      automatic SbBase b = new();
      int ones = 0;
      int valid = 1;
      for (int i = 0; i < 80; i++) begin
        if (!b.randomize()) valid = 0;
        if (b.sel && b.d != 8'd0) valid = 0;
        if (b.w_val > 4'd4) valid = 0;
        if (b.sel) ones++;
        digest = digest * 31 + b.sel + b.d + b.w_val;
      end
      if (valid && ones >= 15 && ones <= 65) s0_ok = 1;
    end

    // Scope 1: derived_polymorphic
    begin
      automatic SbDerived drv = new();
      automatic SbBase bp = drv;
      int ones = 0;
      int valid = 1;
      for (int i = 0; i < 80; i++) begin
        if (!bp.randomize()) valid = 0;
        if (bp.sel && bp.d != 8'd0) valid = 0;
        if (drv.w_rng > 4'd4) valid = 0;
        if (bp.sel) ones++;
        digest = digest * 17 + drv.w_rng;
      end
      if (valid && ones >= 15 && ones <= 65) s1_ok = 1;
    end

    // Scope 2: fork_multi_thread
    begin
      int t1_ok = 0;
      int t2_ok = 0;
      int t1_acc = 0;
      int t2_acc = 0;
      fork
        begin
          automatic SbDerived d1 = new();
          int ones = 0;
          int ok = 1;
          for (int i = 0; i < 40; i++) begin
            if (!d1.randomize()) ok = 0;
            if (d1.sel && d1.d != 8'd0) ok = 0;
            if (d1.w_rng > 4'd4) ok = 0;
            if (d1.sel) ones++;
            t1_acc = t1_acc * 13 + d1.w_val + d1.w_rng;
          end
          if (ok && ones >= 5 && ones <= 35) t1_ok = 1;
        end
        begin
          automatic SbBase b2 = new();
          int ones = 0;
          int ok = 1;
          for (int i = 0; i < 40; i++) begin
            if (!b2.randomize()) ok = 0;
            if (b2.sel && b2.d != 8'd0) ok = 0;
            if (b2.w_val > 4'd4) ok = 0;
            if (b2.sel) ones++;
            t2_acc = t2_acc * 19 + b2.w_val;
          end
          if (ok && ones >= 5 && ones <= 35) t2_ok = 1;
        end
      join
      if (t1_ok && t2_ok) begin
        digest = digest ^ t1_acc ^ t2_acc;
        s2_ok = 1;
      end
    end

    // Scope 3: nested_subobject_array
    begin
      automatic SbContainer c = new();
      int ones_total = 0;
      int ok = 1;
      for (int iter = 0; iter < 30; iter++) begin
        if (!c.randomize()) ok = 0;
        for (int i = 0; i < 3; i++) begin
          if (c.items[i].sel && c.items[i].d != 8'd0) ok = 0;
          if (c.items[i].w_val > 4'd4) ok = 0;
          if (c.items[i].sel) ones_total++;
          digest = digest * 7 + c.items[i].w_val;
        end
      end
      if (ok && ones_total >= 15 && ones_total <= 75) s3_ok = 1;
    end
  endtask

  initial begin
    run_all();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult scalar =
      RunMatrixSv("crv_f1_sb_dist.sv", sv, 101u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("crv_f1_sb_dist.sv", sv, 101u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

// =============================================================================
// F2: IEEE 1800-2023 §18.5.14 Soft Constraints, Overrides & Inheritance
//     Covers corners (2,0), (2,1), (2,2), (2,3)
// =============================================================================

TEST(SvppCrvRngStabilityTest, SoftDisableInheritAllScopes) {
  const std::string sv = R"sv(
class SoftBase;
  rand bit [7:0] x;
  rand bit [7:0] y;
  constraint c_soft_def {
    soft x == 8'd10;
    soft y == 8'd42;
  }
endclass

class SoftDerived extends SoftBase;
  constraint c_hard_x {
    disable soft x;
    x == 8'd99;
  }
endclass

class SoftChild;
  rand bit [7:0] val;
  rand bit [7:0] tag;
  constraint c_defaults {
    soft val == 8'd7;
    soft tag == 8'd3;
  }
endclass

class SoftHolder;
  rand SoftChild items[3];
  constraint c_override_mid {
    items[1].val == 8'd55;
  }
  function new();
    for (int i = 0; i < 3; i++) items[i] = new();
  endfunction
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  task automatic run_all();
    // Scope 0: single_class
    begin
      automatic SoftBase b = new();
      int ok = 1;
      if (!b.randomize() || b.x != 8'd10 || b.y != 8'd42) ok = 0;
      if (!b.randomize() with { x == 8'd25; } || b.x != 8'd25 || b.y != 8'd42) ok = 0;
      s0_ok = ok;
    end

    // Scope 1: derived_polymorphic
    begin
      automatic SoftDerived d = new();
      automatic SoftBase bp = d;
      if (bp.randomize() && bp.x == 8'd99 && bp.y == 8'd42) s1_ok = 1;
    end

    // Scope 2: fork_multi_thread
    begin
      int ta_ok = 0;
      int tb_ok = 0;
      fork
        begin
          automatic SoftBase ba = new();
          if (ba.randomize() with { x == 8'd11; } && ba.x == 8'd11 && ba.y == 8'd42) ta_ok = 1;
        end
        begin
          automatic SoftBase bb = new();
          if (bb.randomize() && bb.x == 8'd10 && bb.y == 8'd42) tb_ok = 1;
        end
      join
      if (ta_ok && tb_ok) s2_ok = 1;
    end

    // Scope 3: nested_subobject_array — parent hard override relaxes ONLY items[1].val soft
    begin
      automatic SoftHolder h = new();
      if (h.randomize()) begin
        if (h.items[0].val == 8'd7 && h.items[1].val == 8'd55 && h.items[2].val == 8'd7 &&
            h.items[0].tag == 8'd3 && h.items[1].tag == 8'd3 && h.items[2].tag == 8'd3) begin
          s3_ok = 1;
        end
      end
      digest = {h.items[0].val, h.items[1].val, h.items[2].val, h.items[0].tag};
    end
  endtask

  initial begin
    run_all();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult scalar =
      RunMatrixSv("crv_f2_soft.sv", sv, 202u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("crv_f2_soft.sv", sv, 202u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

// =============================================================================
// F3: IEEE 1800-2023 §18.5.8 `foreach`, `unique`, Dynamic Array & Queue `.size()`
//     Covers corners (3,0), (3,1), (3,2), (3,3)
// =============================================================================

TEST(SvppCrvRngStabilityTest, ForeachUniqueSizeAllScopes) {
  const std::string sv = R"sv(
class DynBase;
  rand bit [1:0] elems[];
  rand bit [7:0] q[$];
  constraint c_base {
    elems.size() inside {[2:6]};
    unique { elems };
    q.size() inside {[2:4]};
    foreach (q[i]) q[i] inside {[8'd10:8'd40]};
  }
endclass

class DynDerived extends DynBase;
  constraint c_tight {
    q.size() == 3;
    unique { q };
  }
endclass

class ElemNode;
  rand bit [7:0] val;
  rand bit [7:0] buf_arr[];
  constraint c_node {
    buf_arr.size() == 2;
    foreach (buf_arr[j]) buf_arr[j] inside {[8'd1:8'd15]};
  }
endclass

class NodeArrayHolder;
  rand ElemNode nodes[4];
  constraint c_nodes {
    foreach (nodes[i]) {
      nodes[i].val inside {[8'd10:8'd30]};
    }
    unique { nodes[0].val, nodes[1].val, nodes[2].val, nodes[3].val };
  }
  function new();
    for (int i = 0; i < 4; i++) nodes[i] = new();
  endfunction
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  task automatic run_all();
    // Scope 0: single_class (includes Phase-1/2 retry for 2-bit unique + queue writeback)
    begin
      automatic DynBase b = new();
      int ok = 1;
      for (int k = 0; k < 4; k++) begin
        if (!b.randomize()) ok = 0;
        if (b.elems.size() < 2 || b.elems.size() > 4) ok = 0;
        for (int i = 0; i < b.elems.size(); i++)
          for (int j = i + 1; j < b.elems.size(); j++)
            if (b.elems[i] == b.elems[j]) ok = 0;
        if (b.q.size() < 2 || b.q.size() > 4) ok = 0;
        for (int i = 0; i < b.q.size(); i++) begin
          if (b.q[i] < 10 || b.q[i] > 40) ok = 0;
          digest = digest * 31 + b.q[i];
        end
      end
      s0_ok = ok;
    end

    // Scope 1: derived_polymorphic
    begin
      automatic DynDerived d = new();
      automatic DynBase bp = d;
      int ok = 1;
      if (!bp.randomize()) ok = 0;
      if (bp.q.size() != 3) ok = 0;
      if (bp.q[0] == bp.q[1] || bp.q[1] == bp.q[2] || bp.q[0] == bp.q[2]) ok = 0;
      s1_ok = ok;
    end

    // Scope 2: fork_multi_thread
    begin
      int t1 = 0;
      int t2 = 0;
      int acc1 = 0;
      int acc2 = 0;
      fork
        begin
          automatic DynDerived d1 = new();
          if (d1.randomize() && d1.q.size() == 3 &&
              d1.q[0] != d1.q[1] && d1.q[1] != d1.q[2] && d1.q[0] != d1.q[2]) begin
            acc1 = d1.q[0] + d1.q[1] * 16 + d1.q[2] * 256;
            t1 = 1;
          end
        end
        begin
          automatic DynBase b2 = new();
          if (b2.randomize() && b2.elems.size() >= 2 && b2.elems.size() <= 4 &&
              b2.q.size() >= 2 && b2.q.size() <= 4) begin
            acc2 = b2.elems.size() * 100 + b2.q[0];
            t2 = 1;
          end
        end
      join
      if (t1 && t2) begin
        digest = digest ^ acc1 ^ acc2;
        s2_ok = 1;
      end
    end

    // Scope 3: nested_subobject_array
    begin
      automatic NodeArrayHolder h = new();
      int ok = 1;
      if (!h.randomize()) ok = 0;
      for (int i = 0; i < 4; i++) begin
        if (h.nodes[i].val < 10 || h.nodes[i].val > 30) ok = 0;
        if (h.nodes[i].buf_arr.size() != 2) ok = 0;
        if (h.nodes[i].buf_arr[0] < 1 || h.nodes[i].buf_arr[0] > 15) ok = 0;
        if (h.nodes[i].buf_arr[1] < 1 || h.nodes[i].buf_arr[1] > 15) ok = 0;
        for (int j = i + 1; j < 4; j++)
          if (h.nodes[i].val == h.nodes[j].val) ok = 0;
        digest = digest * 13 + h.nodes[i].val + h.nodes[i].buf_arr[0];
      end
      s3_ok = ok;
    end
  endtask

  initial begin
    run_all();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult scalar =
      RunMatrixSv("crv_f3_foreach.sv", sv, 303u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("crv_f3_foreach.sv", sv, 303u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

TEST(SvppCrvRngStabilityTest, DisableSoftSemanticLifting) {
  const std::string sv = R"sv(
module top;
  class BaseSoft;
    rand logic [7:0] x;
    rand logic [7:0] y;
    constraint c_soft {
      soft x == 8'd5;
      soft y == 8'd7;
    }
    constraint c_range {
      x inside {[1:50]};
      y inside {[1:50]};
    }
  endclass

  class DerivedDisable extends BaseSoft;
    constraint c_lift {
      disable soft x;
      x inside {[20:30]};
    }
  endclass

  logic [31:0] s0_ok, s1_ok, s2_ok, s3_ok, digest;

  initial begin
    automatic BaseSoft b = new();
    automatic DerivedDisable d = new();
    automatic int ok0 = 1, ok1 = 1, ok2 = 1;

    // Base keeps both soft defaults: x == 5, y == 7.
    if (!b.randomize() || b.x != 8'd5 || b.y != 8'd7) ok0 = 0;

    // Derived `disable soft x;` lifts x's soft constraint while y keeps soft y == 7.
    if (!d.randomize() || d.x < 8'd20 || d.x > 8'd30 || d.y != 8'd7) ok1 = 0;

    // Inline `with { disable soft x; soft x == 8'd42; }` overrides prior soft default cleanly.
    if (!b.randomize() with { disable soft x; soft x == 8'd42; } || b.x != 8'd42 || b.y != 8'd7)
      ok2 = 0;

    s0_ok = ok0;
    s1_ok = ok1;
    s2_ok = ok2;
    s3_ok = 1;
    digest = b.x * 31 + d.x * 7 + d.y;
    $finish;
  end
endmodule
)sv";

  const SimCheckResult res =
      RunMatrixSv("crv_f2_disable_soft.sv", sv, 209u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(res.s0_ok, 1u);
  EXPECT_EQ(res.s1_ok, 1u);
  EXPECT_EQ(res.s2_ok, 1u);
  EXPECT_EQ(res.s3_ok, 1u);
}

// =============================================================================
// Unconstrained randomize() Fast Bypass: Soundness Matrix & 10,000-Call Benchmark
// =============================================================================

TEST(SvppCrvRngStabilityTest, UnconstrainedRandomizeSoundnessMatrix) {
  const std::string sv = R"sv(
typedef enum logic [7:0] {
  OP_IDLE = 8'd3,
  OP_RD   = 8'd7,
  OP_WR   = 8'd19,
  OP_ERR  = 8'd42
} op_e;

class FreeChild;
  rand bit [7:0] payload;
  rand op_e      child_op;
  int pre_cnt;
  int post_cnt;
  function new();
    pre_cnt = 0;
    post_cnt = 0;
  endfunction
  function void pre_randomize();
    pre_cnt++;
  endfunction
  function void post_randomize();
    post_cnt++;
  endfunction
endclass

class ConstrainedChild;
  rand bit [7:0] val;
  constraint c_small { val inside {[8'd10:8'd15]}; }
endclass

class FreePkt;
  rand  bit          b1;
  rand  bit [6:0]    b7;
  rand  logic [31:0] l32;
  rand  bit [127:0]  w128;
  rand  bit [255:0]  w256;
  rand  op_e         op;
  rand  bit [7:0]    dyn[];
  rand  bit [7:0]    q[$];
  rand  bit [7:0]    arr4[4];
  rand  FreeChild    child;
  int pre_cnt;
  int post_cnt;

  function new();
    l32 = 32'hxxxx_zzzz;
    dyn = new[3];
    q.push_back(8'h01);
    q.push_back(8'h02);
    child = new();
    pre_cnt = 0;
    post_cnt = 0;
  endfunction
  function void pre_randomize();
    pre_cnt++;
  endfunction
  function void post_randomize();
    post_cnt++;
  endfunction
endclass

class UnconstrainedPkt;
  rand  bit          b1;
  rand  bit [6:0]    b7;
  rand  logic [31:0] l32;
  rand  bit [127:0]  w128;
  rand  bit [255:0]  w256;
  rand  op_e         op;
  randc op_e         cyc_op;
  randc bit          cyc1;
  randc bit [2:0]    cyc3;
  randc bit [3:0]    cyc4;
  randc bit [23:0]   cyc24;
  rand  bit [7:0]    dyn[];
  rand  bit [7:0]    q[$];
  rand  bit [7:0]    arr4[4];
  rand  FreeChild    child;
  int pre_cnt;
  int post_cnt;

  function new();
    l32 = 32'hxxxx_zzzz;
    dyn = new[3];
    q.push_back(8'h01);
    q.push_back(8'h02);
    child = new();
    pre_cnt = 0;
    post_cnt = 0;
  endfunction
  function void pre_randomize();
    pre_cnt++;
  endfunction
  function void post_randomize();
    post_cnt++;
  endfunction
endclass

class ToggleConstraintItem;
  rand bit [7:0] x;
  rand bit [7:0] locked;
  constraint c_lim { x inside {[8'd100:8'd105]}; }
endclass

class NestedConstrainedParent;
  rand bit [7:0] hdr;
  rand ConstrainedChild ch;
  function new();
    ch = new();
  endfunction
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  function automatic bit is_valid_op(op_e v);
    return (v === OP_IDLE) || (v === OP_RD) || (v === OP_WR) || (v === OP_ERR);
  endfunction

  function automatic int op_idx(op_e v);
    case (v)
      OP_IDLE: return 0;
      OP_RD:   return 1;
      OP_WR:   return 2;
      OP_ERR:  return 3;
      default: return -1;
    endcase
  endfunction

  task automatic run_all();
    // Scope 0: Pure-`rand` unconstrained fast bypass (`FreePkt`) AND `randc` solver path
    // (`UnconstrainedPkt`: enum + 1/3/4/24-bit cycles, 4-state, wide 128/256, arrays, hooks).
    begin
      automatic FreePkt fp = new();
      automatic UnconstrainedPkt p = new();
      int ok = 1;
      bit [3:0] seen_op = 4'b0;
      bit [1:0] seen_c1 = 2'b0;
      bit [7:0] seen_c3 = 8'b0;
      bit [15:0] seen_c4 = 16'b0;
      bit [23:0] prev_c24[32];
      bit saw_high_w256 = 0;
      bit saw_dyn_change = 0;
      bit saw_q_change = 0;
      bit [7:0] dyn0_init = 8'h00;
      bit [7:0] q0_init = 8'h01;

      for (int i = 0; i < 32; i++) begin
        fp.l32 = 32'hxxxx_zzzz;
        if (!fp.randomize()) ok |= 32'h0002;
        if ((^fp.l32) === 1'bx) ok |= 32'h0004;
        if (!is_valid_op(fp.op) || !is_valid_op(fp.child.child_op)) ok |= 32'h0008;
        if (fp.dyn.size() != 3 || fp.q.size() != 2) ok |= 32'h0080;
        if (fp.w256[255:192] != 64'd0 && fp.w128[127:64] != 64'd0) saw_high_w256 = 1;
        digest = digest ^ fp.l32 ^ fp.w256[255:224] ^ {24'd0, fp.child.payload};

        p.l32 = 32'hxxxx_zzzz;
        if (!p.randomize()) ok |= 32'h0002;
        // 4-state must become clean 2-state (no X/Z).
        if ((^p.l32) === 1'bx) ok |= 32'h0004;
        // Enum domains must ONLY produce declared member values.
        if (!is_valid_op(p.op)) ok |= 32'h0008;
        if (!is_valid_op(p.cyc_op)) ok |= 32'h0010;
        if (!is_valid_op(p.child.child_op)) ok |= 32'h0020;
        for (int a = 0; a < 4; a++) begin
          if ((^p.arr4[a]) === 1'bx) ok |= 32'h0040;
        end
        // Dynamic array & queue preserve existing sizes.
        if (p.dyn.size() != 3 || p.q.size() != 2) ok |= 32'h0080;
        if (i == 0) begin
          dyn0_init = p.dyn[0];
          q0_init = p.q[0];
        end else begin
          if (p.dyn[0] != dyn0_init) saw_dyn_change = 1;
          if (p.q[0] != q0_init) saw_q_change = 1;
        end
        if (p.w256[255:192] != 64'd0 && p.w128[127:64] != 64'd0) saw_high_w256 = 1;

        // randc enum: 4-call non-repeating cycles.
        begin
          int oi = op_idx(p.cyc_op);
          if (oi < 0 || seen_op[oi]) ok |= 32'h0100;
          seen_op[oi] = 1'b1;
          if ((i % 4) == 3) begin
            if (seen_op != 4'hF) ok |= 32'h0200;
            seen_op = 4'b0;
          end
        end
        // randc 1-bit: 2-call cycles.
        if (seen_c1[p.cyc1]) ok |= 32'h0400;
        seen_c1[p.cyc1] = 1'b1;
        if ((i % 2) == 1) begin
          if (seen_c1 != 2'b11) ok |= 32'h0800;
          seen_c1 = 2'b0;
        end
        // randc 3-bit: 8-call cycles.
        if (seen_c3[p.cyc3]) ok |= 32'h1000;
        seen_c3[p.cyc3] = 1'b1;
        if ((i % 8) == 7) begin
          if (seen_c3 != 8'hFF) ok |= 32'h2000;
          seen_c3 = 8'b0;
        end
        // randc 4-bit: 16-call cycles.
        if (seen_c4[p.cyc4]) ok |= 32'h4000;
        seen_c4[p.cyc4] = 1'b1;
        if ((i % 16) == 15) begin
          if (seen_c4 != 16'hFFFF) ok |= 32'h8000;
          seen_c4 = 16'b0;
        end
        // randc 24-bit: all 32 draws distinct.
        prev_c24[i] = p.cyc24;
        for (int j = 0; j < i; j++) begin
          if (prev_c24[j] == p.cyc24) ok |= 32'h10000;
        end

        digest = digest ^ p.l32 ^ p.w256[255:224] ^ {24'd0, p.child.payload};
      end
      if (fp.pre_cnt != 32 || fp.post_cnt != 32) ok |= 32'h20000;
      if (fp.child.pre_cnt != 32 || fp.child.post_cnt != 32) ok |= 32'h40000;
      if (p.pre_cnt != 32 || p.post_cnt != 32) ok |= 32'h20000;
      if (p.child.pre_cnt != 32 || p.child.post_cnt != 32) ok |= 32'h40000;
      if (!saw_high_w256 || !saw_dyn_change || !saw_q_change) ok |= 32'h80000;
      s0_ok = ok;
    end

    // Scope 1: rand_mode(0), constraint_mode(0) -> fast bypass -> constraint_mode(1) -> inline with.
    begin
      automatic ToggleConstraintItem t = new();
      int ok = 1;
      int out_of_range = 0;

      // Active constraint: x in [100..105], locked held via rand_mode(0).
      t.locked = 8'hA7;
      t.locked.rand_mode(0);
      for (int i = 0; i < 16; i++) begin
        if (!t.randomize()) ok = 0;
        if (t.x < 8'd100 || t.x > 8'd105 || t.locked != 8'hA7) ok = 0;
      end

      // Disable constraint -> unconstrained fast bypass (x breaks out of [100..105]).
      t.c_lim.constraint_mode(0);
      for (int i = 0; i < 64; i++) begin
        if (!t.randomize()) ok = 0;
        if (t.locked != 8'hA7) ok = 0;
        if (t.x < 8'd100 || t.x > 8'd105) out_of_range++;
      end
      if (out_of_range == 0) ok = 0;

      // Inline `with` while class constraint disabled -> MUST fall through to solver!
      for (int i = 0; i < 8; i++) begin
        if (!t.randomize() with { x inside {[8'd200:8'd210]}; }) ok = 0;
        if (t.x < 8'd200 || t.x > 8'd210 || t.locked != 8'hA7) ok = 0;
      end

      // Re-enable class constraint & object-level rand_mode(0).
      t.c_lim.constraint_mode(1);
      t.locked.rand_mode(1);
      if (!t.randomize() || t.x < 8'd100 || t.x > 8'd105) ok = 0;
      begin
        bit [7:0] saved_x = t.x;
        bit [7:0] saved_l = t.locked;
        t.rand_mode(0);
        if (!t.randomize() || t.x != saved_x || t.locked != saved_l) ok = 0;
      end
      s1_ok = ok;
    end

    // Scope 2: Nested child WITH active constraint -> MUST NOT bypass; disabling child constraint
    // allows bypass.
    begin
      automatic NestedConstrainedParent np = new();
      int ok = 1;
      int child_broke_out = 0;
      for (int i = 0; i < 16; i++) begin
        if (!np.randomize()) ok = 0;
        if (np.ch.val < 8'd10 || np.ch.val > 8'd15) ok = 0;
      end
      np.ch.c_small.constraint_mode(0);
      for (int i = 0; i < 64; i++) begin
        if (!np.randomize()) ok = 0;
        if (np.ch.val < 8'd10 || np.ch.val > 8'd15) child_broke_out++;
      end
      if (child_broke_out == 0) ok = 0;
      s2_ok = ok;
    end

    // Scope 3: Seed repeatability (srandom + get/set_randstate) & unconstrained std::randomize.
    begin
      automatic FreePkt f1 = new();
      automatic FreePkt f2 = new();
      automatic UnconstrainedPkt p1 = new();
      automatic UnconstrainedPkt p2 = new();
      string st;
      logic [31:0] std_a = 32'hxxxx_xxxx;
      bit [15:0] std_b = 16'd0;
      bit [7:0] std_arr[4];
      int ok = 1;

      f1.srandom(54321);
      f2.srandom(54321);
      p1.srandom(54321);
      p2.srandom(54321);
      for (int i = 0; i < 8; i++) begin
        if (!f1.randomize() || !f2.randomize()) ok |= 32'h0002;
        if (f1.l32 !== f2.l32 || f1.w256 !== f2.w256 || f1.op !== f2.op ||
            f1.child.payload !== f2.child.payload) ok |= 32'h0004;
        if (!p1.randomize() || !p2.randomize()) ok |= 32'h0002;
        if (p1.l32 !== p2.l32 || p1.w256 !== p2.w256 || p1.op !== p2.op ||
            p1.cyc3 !== p2.cyc3 || p1.child.payload !== p2.child.payload) ok |= 32'h0004;
      end

      st = f1.get_randstate();
      if (!f1.randomize()) ok |= 32'h0008;
      begin
        logic [31:0] ref_l = f1.l32;
        bit [255:0] ref_w = f1.w256;
        op_e ref_op = f1.op;
        void'(f1.randomize());
        f1.set_randstate(st);
        if (!f1.randomize()) ok |= 32'h0010;
        if (f1.l32 !== ref_l || f1.w256 !== ref_w || f1.op !== ref_op) ok |= 32'h0020;
      end

      for (int i = 0; i < 16; i++) begin
        std_a = 32'hxxxx_zzzz;
        if (!std::randomize(std_a, std_b, std_arr)) ok |= 32'h0040;
        if ((^std_a) === 1'bx) ok |= 32'h0080;
        digest = digest ^ std_a ^ {16'd0, std_b} ^ {24'd0, std_arr[i % 4]};
      end
      s3_ok = ok;
    end
  endtask

  initial begin
    run_all();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult scalar =
      RunMatrixSv("crv_unconstrained_soundness.sv", sv, 7777u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);
  EXPECT_NE(scalar.digest, 0u);

  const SimCheckResult parallel =
      RunMatrixSv("crv_unconstrained_soundness.sv", sv, 7777u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.s0_ok, 1u);
  EXPECT_EQ(parallel.s1_ok, 1u);
  EXPECT_EQ(parallel.s2_ok, 1u);
  EXPECT_EQ(parallel.s3_ok, 1u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

TEST(SvppCrvRngStabilityTest, BenchUnconstrainedRandomize10K) {
  const std::string sv = R"sv(
typedef enum logic [3:0] {
  E_A = 4'd1,
  E_B = 4'd4,
  E_C = 4'd9,
  E_D = 4'd14
} kind_e;

class FastBenchItem;
  rand  bit [31:0]  addr;
  rand  logic [31:0] data;
  rand  bit [127:0] wide;
  rand  kind_e      kind;
  rand  bit [3:0]   tag;
  rand  bit [7:0]   bytes[4];
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  initial begin
    automatic FastBenchItem item = new();
    automatic bit [31:0] acc = 32'd0;
    automatic int ok = 1;
    automatic bit [31:0] sx = 0;
    automatic bit [15:0] sy = 0;

    for (int i = 0; i < 10000; i++) begin
      if (!item.randomize()) ok = 0;
      if (item.kind != E_A && item.kind != E_B && item.kind != E_C && item.kind != E_D) ok = 0;
      acc = acc ^ item.addr ^ item.data ^ item.wide[127:96] ^ {24'd0, item.bytes[0]} ^
            {28'd0, item.tag};
    end
    for (int i = 0; i < 10000; i++) begin
      if (!std::randomize(sx, sy)) ok = 0;
      acc = acc ^ sx ^ {16'd0, sy};
    end
    digest = acc;
    s0_ok = ok;
    s1_ok = 1;
    s2_ok = 1;
    s3_ok = 1;
    $finish;
  end
endmodule
)sv";

  auto design = svpp::frontend::CompileString("bench_unconstrained_10k.sv", sv,
                                              svpp::crv_test::CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = svpp::crave_adapter::CreateCraveSolver(svpp::crave_adapter::CraveOptions{
      .backend = svpp::crave_adapter::CraveBackend::kZ3, .seed = 2026u});
  svpp::sim::RunOptions ropts;
  ropts.prng_seed = 2026u;
  svpp::sim::Kernel kernel(*design, ropts);
  kernel.SetConstraintSolver(solver.get());

  const auto t0 = std::chrono::steady_clock::now();
  auto run = kernel.Run();
  const auto dt_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(svpp::crv_test::ReadSig(*design, kernel, "s0_ok"), 1u);
  EXPECT_NE(svpp::crv_test::ReadSig(*design, kernel, "digest"), 0u);
  const double dt_ms = static_cast<double>(dt_us) / 1000.0;
  std::printf("[BENCH] UnconstrainedRandomize (10K obj + 10K std): %.2f ms (%.2f us/call)\n",
              dt_ms, static_cast<double>(dt_us) / 20000.0);
}

TEST(SvppCrvRngStabilityTest, RandcCycleCoherenceSnapshotOnlyFieldsAndConstrained) {
  // (a) Interleaved `obj.randomize(b)` / `obj.randomize(a)` (`only_fields`),
  // (c) unconstrained `obj.randomize()` followed by constrained `obj.randomize() with { a < 10; }`,
  // and (d) enum array target in unconstrained `std::randomize`.
  const std::string sv = R"sv(
typedef enum logic [7:0] {
  C_A = 8'd5,
  C_B = 8'd17,
  C_C = 8'd41,
  C_D = 8'd99
} color_e;

class RandcOnlyFieldsItem;
  randc bit [2:0] a;
  rand  bit [7:0] b;
endclass

class RandcTransitionItem;
  randc bit [3:0] a;
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  function automatic bit is_valid_color(color_e c);
    return (c === C_A) || (c === C_B) || (c === C_C) || (c === C_D);
  endfunction

  task automatic run_all();
    // (a) Interleaved `obj.randomize()`, `obj.randomize(b)`, `obj.randomize(a)`, `obj.randomize()`.
    begin
      automatic RandcOnlyFieldsItem item = new();
      bit [7:0] seen = 8'b0;
      bit [2:0] held_a;
      int ok = 1;
      for (int i = 0; i < 3; i++) begin
        if (!item.randomize()) ok = 0;
        if (seen[item.a]) ok = 0;
        seen[item.a] = 1'b1;
      end
      held_a = item.a;
      for (int i = 0; i < 5; i++) begin
        if (!item.randomize(b)) ok = 0;
        if (item.a != held_a) ok = 0;
      end
      for (int i = 0; i < 2; i++) begin
        if (!item.randomize(a)) ok = 0;
        if (seen[item.a]) ok = 0;
        seen[item.a] = 1'b1;
      end
      for (int i = 0; i < 3; i++) begin
        if (!item.randomize()) ok = 0;
        if (seen[item.a]) ok = 0;
        seen[item.a] = 1'b1;
      end
      if (seen != 8'hFF) ok = 0;
      s0_ok = ok;
      digest = digest ^ {24'd0, seen} ^ {24'd0, item.b};
    end

    // (c) Unconstrained `obj.randomize()` <-> constrained `obj.randomize() with { a < 10; }`.
    // 1. 4 unconstrained draws, then an UNSAT `with { a > 15; }` (must NOT disturb active cycle),
    //    then 12 more unconstrained draws -> all 16 values in [0..15] with zero repeats.
    // 2. 10 constrained `with { a < 10; }` draws -> all 10 values in [0..9] with zero repeats.
    // 3. 16 unconstrained draws -> all 16 values in [0..15] with zero repeats.
    begin
      automatic RandcTransitionItem tr = new();
      bit [15:0] seen_uncon = 16'b0;
      bit [15:0] seen_con = 16'b0;
      bit [15:0] seen_after = 16'b0;
      int ok = 1;
      for (int i = 0; i < 4; i++) begin
        if (!tr.randomize()) ok |= 32'h0002;
        if (seen_uncon[tr.a]) ok |= 32'h0004;
        seen_uncon[tr.a] = 1'b1;
      end
      if (tr.randomize() with { a > 4'd15; }) ok |= 32'h0008;
      for (int i = 0; i < 12; i++) begin
        if (!tr.randomize()) ok |= 32'h0010;
        if (seen_uncon[tr.a]) ok |= 32'h0020;
        seen_uncon[tr.a] = 1'b1;
      end
      if (seen_uncon != 16'hFFFF) ok |= 32'h0040;
      for (int i = 0; i < 10; i++) begin
        if (!tr.randomize() with { a < 4'd10; }) ok |= 32'h0080;
        if (tr.a >= 4'd10) ok |= 32'h0100;
        if (seen_con[tr.a]) ok |= 32'h0200;
        seen_con[tr.a] = 1'b1;
      end
      if (seen_con != 16'h03FF) ok |= 32'h0400;
      for (int i = 0; i < 16; i++) begin
        if (!tr.randomize()) ok |= 32'h0800;
        if (seen_after[tr.a]) ok |= 32'h1000;
        seen_after[tr.a] = 1'b1;
      end
      if (seen_after != 16'hFFFF) ok |= 32'h2000;
      s1_ok = ok;
      digest = digest ^ {16'd0, seen_uncon ^ seen_con ^ seen_after};
    end

    // (d) Unconstrained `std::randomize` on an enum array must only produce declared enum values.
    begin
      color_e palette[4];
      int ok = 1;
      for (int iter = 0; iter < 16; iter++) begin
        if (!std::randomize(palette)) ok = 0;
        for (int k = 0; k < 4; k++) begin
          if (!is_valid_color(palette[k])) ok = 0;
        end
      end
      s2_ok = ok;
      s3_ok = 1;
    end
  endtask

  initial begin
    run_all();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult res =
      RunMatrixSv("crv_randc_coherence.sv", sv, 2026u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(res.s0_ok, 1u);
  EXPECT_EQ(res.s1_ok, 1u);
  EXPECT_EQ(res.s2_ok, 1u);
  EXPECT_EQ(res.s3_ok, 1u);

  // (b) `CaptureSnapshot()` / `RestoreSnapshot()` mid-cycle replay on unconstrained `randc`.
  const std::string snap_sv = R"sv(
class RandcSnapItem;
  randc bit [2:0] a;
endclass

module top;
  logic clk = 1'b0;
  logic [31:0] first_half = 0;
  logic [31:0] second_half = 0;
  logic [31:0] cycle_ok = 0;
  RandcSnapItem obj;
  bit [7:0] seen = 8'b0;
  int step = 0;
  int ok = 1;

  initial begin
    obj = new();
    #200 $finish;
  end

  always @(posedge clk) begin
    if (obj != null && step < 8) begin
      if (!obj.randomize()) ok = 0;
      if (seen[obj.a]) ok = 0;
      seen[obj.a] = 1'b1;
      if (step < 4) begin
        first_half = (first_half << 4) | {29'd0, obj.a};
      end else begin
        second_half = (second_half << 4) | {29'd0, obj.a};
      end
      step = step + 1;
      if (step == 8) begin
        if (seen != 8'hFF) ok = 0;
        cycle_ok = ok;
      end
    end
  end
endmodule
)sv";

  auto snap_design =
      svpp::frontend::CompileString("crv_randc_snapshot.sv", snap_sv, svpp::crv_test::CrvOpts());
  ASSERT_TRUE(snap_design.has_value()) << snap_design.error().Format();
  const auto clk_id = snap_design->FindSignal("top.clk");
  ASSERT_TRUE(clk_id.has_value());
  auto solver = svpp::crave_adapter::CreateCraveSolver(svpp::crave_adapter::CraveOptions{
      .backend = svpp::crave_adapter::CraveBackend::kZ3, .seed = 2026u});
  svpp::sim::RunOptions ropts;
  ropts.prng_seed = 2026u;
  svpp::sim::Kernel kernel(*snap_design, ropts);
  kernel.SetConstraintSolver(solver.get());

  auto pulse_clk = [&](uint64_t t_rise) {
    ASSERT_TRUE(kernel.RunUntil(t_rise).has_value());
    ASSERT_TRUE(kernel.ExternalDeposit(*clk_id, svpp::Logic4::FromU64(1u, 1u, false)).has_value());
    ASSERT_TRUE(kernel.RunUntil(t_rise + 5u).has_value());
    ASSERT_TRUE(kernel.ExternalDeposit(*clk_id, svpp::Logic4::FromU64(1u, 0u, false)).has_value());
  };

  ASSERT_TRUE(kernel.RunUntil(5u).has_value());
  for (uint64_t i = 0u; i < 4u; ++i) {
    pulse_clk(10u + i * 10u);
  }
  ASSERT_TRUE(kernel.RunUntil(48u).has_value());
  const svpp::sim::KernelSnapshot mid_snap = kernel.CaptureSnapshot();
  for (uint64_t i = 4u; i < 8u; ++i) {
    pulse_clk(10u + i * 10u);
  }
  ASSERT_TRUE(kernel.RunUntil(90u).has_value());
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "step"), 8u);
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "seen"), 0xFFu);
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "cycle_ok"), 1u);
  const uint32_t first_run1 = svpp::crv_test::ReadSig(*snap_design, kernel, "first_half");
  const uint32_t second_run1 = svpp::crv_test::ReadSig(*snap_design, kernel, "second_half");
  EXPECT_NE(first_run1, 0u);
  EXPECT_NE(second_run1, 0u);

  // Rewind to t=48 (mid-cycle after 4 of 8 draws) and replay ticks 4..7: must produce the exact
  // same remaining 4 `randc` values in the cycle with zero repeats against the first 4!
  kernel.RestoreSnapshot(mid_snap);
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "step"), 4u);
  for (uint64_t i = 4u; i < 8u; ++i) {
    pulse_clk(10u + i * 10u);
  }
  ASSERT_TRUE(kernel.RunUntil(90u).has_value());
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "step"), 8u);
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "seen"), 0xFFu);
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "cycle_ok"), 1u);
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "first_half"), first_run1);
  EXPECT_EQ(svpp::crv_test::ReadSig(*snap_design, kernel, "second_half"), second_run1);

  // Unconstrained `std::randomize(null_obj.x)` must halt & fail cleanly.
  const std::string null_sv = R"sv(
class Box;
  int x;
endclass
module top;
  logic [31:0] rc = 32'hDEAD_BEEF;
  initial begin
    automatic Box b = null;
    rc = std::randomize(b.x);
    $finish;
  end
endmodule
)sv";
  auto null_design =
      svpp::frontend::CompileString("std_rand_null_obj.sv", null_sv, svpp::crv_test::CrvOpts());
  ASSERT_TRUE(null_design.has_value()) << null_design.error().Format();
  auto null_solver = svpp::crave_adapter::CreateCraveSolver(svpp::crave_adapter::CraveOptions{
      .backend = svpp::crave_adapter::CraveBackend::kZ3, .seed = 1u});
  svpp::sim::Kernel null_kernel(*null_design);
  null_kernel.SetConstraintSolver(null_solver.get());
  auto null_run = null_kernel.Run();
  EXPECT_FALSE(null_run.has_value());
  EXPECT_NE(svpp::crv_test::ReadSig(*null_design, null_kernel, "rc"), 1u);
}

}  // namespace
