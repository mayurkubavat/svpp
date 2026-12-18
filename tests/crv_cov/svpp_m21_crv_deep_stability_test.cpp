// =============================================================================
// tests/crv_cov/svpp_m21_crv_deep_stability_test.cpp
// Wave 1 Matrix M21 (`CrvDeepStability`): Features F0..F3 x Scopes S0..S3
// =============================================================================

#include <gtest/gtest.h>

#include <string>

#include "svpp_m21_test_helpers.hpp"

namespace {

using svpp::m21_test::RunMatrixSv;
using svpp::m21_test::SimCheckResult;
using svpp::sim::BackendKind;

// =============================================================================
// F0: IEEE 1800-2023 §18.14 Per-Thread & Per-Object RNG Hierarchy & Stability
//     Covers corners (0,0), (0,1), (0,2), (0,3) + scalar==parallel parity
// =============================================================================

TEST(SvppM21CrvDeepStabilityTest, F0_RngHierarchyStabilityAllScopes) {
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
      RunMatrixSv("m21_f0_rng.sv", sv, 2026u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);
  EXPECT_NE(scalar.digest, 0u);

  const SimCheckResult parallel =
      RunMatrixSv("m21_f0_rng.sv", sv, 2026u, BackendKind::kCpuParallel, 4u);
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

TEST(SvppM21CrvDeepStabilityTest, F1_SolveBeforeAndDistAllScopes) {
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
      RunMatrixSv("m21_f1_sb_dist.sv", sv, 101u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("m21_f1_sb_dist.sv", sv, 101u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

// =============================================================================
// F2: IEEE 1800-2023 §18.5.14 Soft Constraints, Overrides & Inheritance
//     Covers corners (2,0), (2,1), (2,2), (2,3)
// =============================================================================

TEST(SvppM21CrvDeepStabilityTest, F2_SoftDisableInheritAllScopes) {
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
      RunMatrixSv("m21_f2_soft.sv", sv, 202u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("m21_f2_soft.sv", sv, 202u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

// =============================================================================
// F3: IEEE 1800-2023 §18.5.8 `foreach`, `unique`, Dynamic Array & Queue `.size()`
//     Covers corners (3,0), (3,1), (3,2), (3,3)
// =============================================================================

TEST(SvppM21CrvDeepStabilityTest, F3_ForeachUniqueSizeAllScopes) {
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
      RunMatrixSv("m21_f3_foreach.sv", sv, 303u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("m21_f3_foreach.sv", sv, 303u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

TEST(SvppM21CrvDeepStabilityTest, F2_DisableSoftSemanticLifting) {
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
      RunMatrixSv("m21_f2_disable_soft.sv", sv, 209u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(res.s0_ok, 1u);
  EXPECT_EQ(res.s1_ok, 1u);
  EXPECT_EQ(res.s2_ok, 1u);
  EXPECT_EQ(res.s3_ok, 1u);
}

}  // namespace
