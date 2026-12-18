// =============================================================================
// tests/crv_cov/svpp_crv_crv_deep_stability_part2_test.cpp
// IEEE 1800-2023 §18 Array Reduction Constraints, Inline Hooks, randcase/randsequence & UNSAT Core
// =============================================================================

#include <gtest/gtest.h>

#include <string>

#include "svpp_crv_stability_helpers.hpp"

namespace {

using svpp::crv_test::CoreContains;
using svpp::crv_test::RunMatrixSv;
using svpp::crv_test::SimCheckResult;
using svpp::crv_test::VarsContain;
using svpp::sim::BackendKind;
using svpp::sim::SolveOutcome;

// =============================================================================
// F4: IEEE 1800-2023 §18.5.8.2 Array Reduction Methods Inside Constraints
//     Covers corners (4,0), (4,1), (4,2), (4,3)
// =============================================================================

TEST(SvppCrvRngStabilityTest, ArrayReduceConstraintsAllScopes) {
  const std::string sv = R"sv(
class ReduceFixed;
  rand bit [7:0] a[4];
  rand bit [7:0] p[3];
  rand bit [7:0] b[3];
  constraint c_red {
    foreach (a[i]) a[i] inside {[8'd1:8'd30]};
    a.sum() with (int'(item)) == 42;
    a.sum() with (item > 8'd10 ? 1 : 0) == 2;
    foreach (p[i]) p[i] inside {[8'd1:8'd6]};
    p.product() with (int'(item)) == 24;
    b.xor() == 8'h5A;
    b.and() == 8'h00;
    b.or() != 8'h00;
  }
endclass

class ReduceDynBase;
  rand bit [7:0] arr[];
  rand bit [7:0] q[$];
  constraint c_base {
    // Size 1 or 2 with elements in [1..5] cannot sum to 15 -> forces retry to size >= 3!
    arr.size() inside {[1:4]};
    foreach (arr[i]) arr[i] inside {[8'd1:8'd5]};
    arr.sum() with (int'(item)) == 15;
    q.size() == 3;
    foreach (q[i]) q[i] inside {[8'd1:8'd20]};
    q.sum() with (int'(item) * (item.index + 1)) == 30;
  }
endclass

class ReduceDynDerived extends ReduceDynBase;
  constraint c_drv {
    arr.size() == 4;
    q.xor() == 8'h0F;
  }
endclass

class WeightLeaf;
  rand bit [7:0] val;
  constraint c_leaf { val inside {[8'd5:8'd40]}; }
endclass

class ReduceObjArray;
  rand WeightLeaf items[4];
  constraint c_total {
    items.sum() with (int'(item.val)) == 100;
    items.sum() with (item.val >= 8'd25 ? 1 : 0) == 2;
  }
  function new();
    for (int i = 0; i < 4; i++) items[i] = new();
  endfunction
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  task automatic run_all();
    // Scope 0: single_class (fixed + dynamic + queue + inline with reduction)
    begin
      automatic ReduceFixed rf = new();
      automatic ReduceDynBase rd = new();
      int ok = 1;
      if (!rf.randomize()) ok = 0;
      begin
        int s = int'(rf.a[0]) + int'(rf.a[1]) + int'(rf.a[2]) + int'(rf.a[3]);
        int gt10 = (rf.a[0] > 10 ? 1 : 0) + (rf.a[1] > 10 ? 1 : 0) +
                   (rf.a[2] > 10 ? 1 : 0) + (rf.a[3] > 10 ? 1 : 0);
        int prod = int'(rf.p[0]) * int'(rf.p[1]) * int'(rf.p[2]);
        bit [7:0] x_v = rf.b[0] ^ rf.b[1] ^ rf.b[2];
        bit [7:0] a_v = rf.b[0] & rf.b[1] & rf.b[2];
        bit [7:0] o_v = rf.b[0] | rf.b[1] | rf.b[2];
        if (s != 42 || gt10 != 2 || prod != 24 || x_v != 8'h5A || a_v != 8'h00 || o_v == 8'h00)
          ok = 0;
        digest = digest ^ {rf.a[0], rf.a[1], rf.p[0], rf.b[0]};
      end
      if (!rd.randomize()) ok = 0;
      begin
        int ds = 0;
        int wq = 0;
        if (rd.arr.size() < 3 || rd.arr.size() > 4) ok = 0;
        for (int i = 0; i < rd.arr.size(); i++) ds += int'(rd.arr[i]);
        for (int i = 0; i < rd.q.size(); i++) wq += int'(rd.q[i]) * (i + 1);
        if (ds != 15 || wq != 30) ok = 0;
      end
      rf.c_red.constraint_mode(0);
      if (!rf.randomize() with {
            foreach (a[i]) a[i] inside {[8'd1:8'd20]};
            a.sum() with (int'(item)) == 33;
          }) ok = 0;
      if (int'(rf.a[0]) + int'(rf.a[1]) + int'(rf.a[2]) + int'(rf.a[3]) != 33) ok = 0;
      s0_ok = ok;
    end

    // Scope 1: derived_polymorphic
    begin
      automatic ReduceDynDerived drv = new();
      automatic ReduceDynBase bp = drv;
      int ok = 1;
      if (!bp.randomize()) ok = 0;
      begin
        int ds = 0;
        bit [7:0] qx = bp.q[0] ^ bp.q[1] ^ bp.q[2];
        if (bp.arr.size() != 4) ok = 0;
        for (int i = 0; i < bp.arr.size(); i++) ds += int'(bp.arr[i]);
        if (ds != 15 || qx != 8'h0F) ok = 0;
      end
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
          automatic ReduceFixed rf1 = new();
          if (rf1.randomize()) begin
            int s = int'(rf1.a[0]) + int'(rf1.a[1]) + int'(rf1.a[2]) + int'(rf1.a[3]);
            if (s == 42 && (rf1.b[0] ^ rf1.b[1] ^ rf1.b[2]) == 8'h5A) begin
              acc1 = {rf1.a[0], rf1.a[1], rf1.a[2], rf1.a[3]};
              t1 = 1;
            end
          end
        end
        begin
          automatic ReduceDynDerived rd2 = new();
          if (rd2.randomize()) begin
            int s = int'(rd2.arr[0]) + int'(rd2.arr[1]) + int'(rd2.arr[2]) + int'(rd2.arr[3]);
            if (rd2.arr.size() == 4 && s == 15 &&
                (rd2.q[0] ^ rd2.q[1] ^ rd2.q[2]) == 8'h0F) begin
              acc2 = {rd2.arr[0], rd2.arr[1], rd2.q[0], rd2.q[1]};
              t2 = 1;
            end
          end
        end
      join
      if (t1 && t2) begin
        digest = digest ^ acc1 ^ acc2;
        s2_ok = 1;
      end
    end

    // Scope 3: nested_subobject_array — `items.sum() with (int'(item.val)) == 100`
    begin
      automatic ReduceObjArray holder = new();
      int ok = 1;
      if (!holder.randomize()) ok = 0;
      begin
        int tot = int'(holder.items[0].val) + int'(holder.items[1].val) +
                  int'(holder.items[2].val) + int'(holder.items[3].val);
        int ge25 = (holder.items[0].val >= 25 ? 1 : 0) + (holder.items[1].val >= 25 ? 1 : 0) +
                   (holder.items[2].val >= 25 ? 1 : 0) + (holder.items[3].val >= 25 ? 1 : 0);
        if (tot != 100 || ge25 != 2) ok = 0;
        digest = digest ^ {holder.items[0].val, holder.items[1].val,
                           holder.items[2].val, holder.items[3].val};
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
      RunMatrixSv("crv_f4_reduce.sv", sv, 404u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("crv_f4_reduce.sv", sv, 404u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest);
}

// =============================================================================
// F5: IEEE 1800-2023 §18.6.1 / §18.7 / §18.12 Inline `local::`, Hooks & `std::randomize`
//     Covers corners (5,0), (5,1), (5,2), (5,3)
// =============================================================================

TEST(SvppCrvRngStabilityTest, InlineLocalHooksStdAllScopes) {
  const std::string sv = R"sv(
class HookBase;
  rand bit [7:0] addr;
  rand bit [7:0] data;
  int pre_cnt;
  int post_cnt;
  bit [7:0] checksum;

  function new();
    pre_cnt = 0;
    post_cnt = 0;
    checksum = 0;
  endfunction

  function void pre_randomize();
    pre_cnt++;
  endfunction

  function void post_randomize();
    post_cnt++;
    checksum = addr ^ data;
  endfunction

  constraint c_base {
    addr inside {[8'h10:8'hF0]};
    data inside {[8'h01:8'hFE]};
  }
endclass

class HookDerived extends HookBase;
  int drv_pre;
  int drv_post;
  function new();
    super.new();
    drv_pre = 0;
    drv_post = 0;
  endfunction
  function void pre_randomize();
    drv_pre++;
  endfunction
  function void post_randomize();
    drv_post++;
    checksum = addr + data;
  endfunction
endclass

class HookHolder;
  rand HookBase items[3];
  int root_pre;
  int root_post;
  function new();
    root_pre = 0;
    root_post = 0;
    for (int i = 0; i < 3; i++) items[i] = new();
  endfunction
  function void pre_randomize();
    root_pre++;
  endfunction
  function void post_randomize();
    root_post++;
  endfunction
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;
  logic [31:0] digest = 0;

  task automatic run_all();
    // Scope 0: single_class (local:: shadow + hooks + std::randomize)
    begin
      automatic HookBase hb = new();
      bit [7:0] addr = 8'h6C;
      int sa, sb;
      int ok = 1;
      if (!hb.randomize() with { addr == local::addr; data == 8'h33; }) ok = 0;
      if (hb.addr != 8'h6C || hb.data != 8'h33 || hb.pre_cnt != 1 ||
          hb.post_cnt != 1 || hb.checksum != (8'h6C ^ 8'h33)) ok = 0;
      if (!std::randomize(sa, sb) with { sa inside {[10:20]}; sb == sa + 7; }) ok = 0;
      if (sa < 10 || sa > 20 || sb != sa + 7) ok = 0;
      digest = digest ^ {hb.addr, hb.data, 16'(sa)};
      s0_ok = ok;
    end

    // Scope 1: derived_polymorphic
    begin
      automatic HookDerived hd = new();
      automatic HookBase bp = hd;
      bit [7:0] addr = 8'h22;
      if (bp.randomize() with { addr == local::addr; data == 8'h11; }) begin
        if (hd.drv_pre == 1 && hd.drv_post == 1 && bp.checksum == 8'h33) s1_ok = 1;
      end
    end

    // Scope 2: fork_multi_thread
    begin
      int t1 = 0;
      int t2 = 0;
      int v1 = 0;
      int v2 = 0;
      fork
        begin
          automatic HookBase b1 = new();
          automatic bit [7:0] addr = 8'h41;
          int x, y;
          if (b1.randomize() with { addr == local::addr; } &&
              std::randomize(x, y) with { x inside {[1:10]}; y == x * 3; }) begin
            if (b1.addr == 8'h41 && b1.post_cnt == 1 && y == x * 3) begin
              v1 = {b1.addr, b1.data, 16'(y)};
              t1 = 1;
            end
          end
        end
        begin
          automatic HookDerived d2 = new();
          automatic HookBase bp2 = d2;
          automatic bit [7:0] addr = 8'h82;
          int p, q;
          if (bp2.randomize() with { addr == local::addr; } &&
              std::randomize(p, q) with { p inside {[20:30]}; q == p + 5; }) begin
            if (bp2.addr == 8'h82 && d2.drv_post == 1 && q == p + 5) begin
              v2 = {bp2.addr, bp2.data, 16'(q)};
              t2 = 1;
            end
          end
        end
      join
      if (t1 && t2) begin
        digest = digest ^ v1 ^ v2;
        s2_ok = 1;
      end
    end

    // Scope 3: nested_subobject_array — hooks on root + all 3 items + inline local::
    begin
      automatic HookHolder hh = new();
      bit [7:0] target = 8'h55;
      if (hh.randomize() with { items[0].addr == local::target; items[2].data == 8'hAA; }) begin
        if (hh.root_pre == 1 && hh.root_post == 1 &&
            hh.items[0].pre_cnt == 1 && hh.items[0].post_cnt == 1 &&
            hh.items[1].pre_cnt == 1 && hh.items[1].post_cnt == 1 &&
            hh.items[2].pre_cnt == 1 && hh.items[2].post_cnt == 1 &&
            hh.items[0].addr == 8'h55 && hh.items[2].data == 8'hAA &&
            hh.items[0].checksum == (hh.items[0].addr ^ hh.items[0].data)) begin
          s3_ok = 1;
        end
      end
    end
  endtask

  initial begin
    run_all();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult scalar =
      RunMatrixSv("crv_f5_hooks.sv", sv, 505u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("crv_f5_hooks.sv", sv, 505u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest) << "SCALAR:\n"
                                            << scalar.stdout_text << "PARALLEL:\n"
                                            << parallel.stdout_text;
}

// =============================================================================
// F6: IEEE 1800-2023 §18.16 `randcase` & §18.17 `randsequence`
//     Covers corners (6,0), (6,1), (6,2), (6,3)
// =============================================================================

TEST(SvppCrvRngStabilityTest, RandcaseRandseqAllScopes) {
  const std::string sv = R"sv(
class SeqGenBase;
  virtual function int run_rc(int zero_w, int pos_w);
    int res = 0;
    randcase
      zero_w : res = 999;
      pos_w  : res = 17;
    endcase
    return res;
  endfunction

  virtual function int run_rs();
    int acc = 0;
    int sw = 1;
    randsequence(main)
      main : first second third;
      first : hi := 1 | lo := 0;
      hi : { acc = acc + 4; };
      lo : { acc = acc + 999; };
      second : if (sw) add_v(10) else add_v(1);
      third : repeat(3) add_v(2);
      void add_v(int v) : { acc = acc + v; };
    endsequence
    return acc;  // 4 + 10 + 6 = 20
  endfunction
endclass

class SeqGenDerived extends SeqGenBase;
  virtual function int run_rc(int zero_w, int pos_w);
    int res = 0;
    randcase
      zero_w : res = 888;
      pos_w  : res = 29;
    endcase
    return res;
  endfunction

  virtual function int run_rs();
    int acc = 0;
    randsequence(main)
      main : a b c;
      a : { acc = acc + 5; };
      b : rand join (0.5) step_one step_two;
      step_one : { acc = acc + 6; return; acc = acc + 500; };
      step_two : { acc = acc + 7; };
      c : { break; } a;
    endsequence
    return acc;  // 5 + 6 + 7 = 18
  endfunction
endclass

class SeqArrayHolder;
  SeqGenBase gens[3];
  function new();
    SeqGenDerived d = new();
    gens[0] = new();
    gens[1] = d;
    gens[2] = new();
  endfunction
  function int run_all_gens();
    int total = 0;
    for (int i = 0; i < 3; i++) begin
      total = total + gens[i].run_rc(0, 5) + gens[i].run_rs();
    end
    return total;  // (17+20) + (29+18) + (17+20) = 121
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
      automatic SeqGenBase b = new();
      if (b.run_rc(0, 4) == 17 && b.run_rs() == 20) s0_ok = 1;
    end

    // Scope 1: derived_polymorphic
    begin
      automatic SeqGenDerived d = new();
      automatic SeqGenBase bp = d;
      if (bp.run_rc(0, 4) == 29 && bp.run_rs() == 18) s1_ok = 1;
    end

    // Scope 2: fork_multi_thread
    begin
      int r1 = 0;
      int r2 = 0;
      fork
        begin
          automatic SeqGenBase b1 = new();
          r1 = b1.run_rc(0, 3) + b1.run_rs();
        end
        begin
          automatic SeqGenDerived d2 = new();
          r2 = d2.run_rc(0, 3) + d2.run_rs();
        end
      join
      if (r1 == 37 && r2 == 47) begin
        digest = r1 * 1000 + r2;
        s2_ok = 1;
      end
    end

    // Scope 3: nested_subobject_array
    begin
      automatic SeqArrayHolder h = new();
      int tot = h.run_all_gens();
      if (tot == 121) begin
        digest = digest ^ tot;
        s3_ok = 1;
      end
    end
  endtask

  initial begin
    run_all();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult scalar =
      RunMatrixSv("crv_f6_rc_rs.sv", sv, 606u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(scalar.s0_ok, 1u);
  EXPECT_EQ(scalar.s1_ok, 1u);
  EXPECT_EQ(scalar.s2_ok, 1u);
  EXPECT_EQ(scalar.s3_ok, 1u);

  const SimCheckResult parallel =
      RunMatrixSv("crv_f6_rc_rs.sv", sv, 606u, BackendKind::kCpuParallel, 4u);
  EXPECT_EQ(parallel.digest, scalar.digest) << "SCALAR:\n"
                                            << scalar.stdout_text << "PARALLEL:\n"
                                            << parallel.stdout_text;
}

// =============================================================================
// F7: IEEE 1800-2023 §18.6.1 UNSAT Strict Rollback & Minimal Unsat-Core (MUS)
//     Covers corners (7,0), (7,1), (7,2), (7,3)
// =============================================================================

TEST(SvppCrvRngStabilityTest, UnsatCoreRollbackAllScopes) {
  const std::string sv = R"sv(
class UnsatBase;
  rand bit [7:0] x;
  rand bit [7:0] y;
  randc bit [1:0] cyc;
  rand bit [7:0] arr[];
  int pre_cnt;
  int post_cnt;

  function new();
    x = 8'hAA;
    y = 8'h55;
    cyc = 2'd0;
    arr = new[2];
    arr[0] = 8'h11;
    arr[1] = 8'h22;
    pre_cnt = 0;
    post_cnt = 0;
  endfunction

  function void pre_randomize();
    pre_cnt++;
  endfunction

  function void post_randomize();
    post_cnt++;
  endfunction

  constraint c_lo { x >= 8'd80; }
  constraint c_hi { x <= 8'd20; }
  constraint c_unrelated { y inside {[8'd1:8'd10]}; arr.size() == 2; }
endclass

class UnsatPolyBase;
  rand bit [7:0] x;
  rand bit [7:0] y;
  int post_cnt;
  function new();
    x = 8'h77;
    y = 8'h33;
    post_cnt = 0;
  endfunction
  function void post_randomize();
    post_cnt++;
  endfunction
  constraint c_base_lo { x >= 8'd100; }
  constraint c_unrelated { y inside {[8'd1:8'd50]}; }
endclass

class UnsatPolyDerived extends UnsatPolyBase;
  rand bit [7:0] z;
  function new();
    super.new();
    z = 8'h99;
  endfunction
  constraint c_drv_hi { x <= 8'd10; }
endclass

class UnsatLeaf;
  rand bit [7:0] val;
  rand bit [7:0] extra;
  int post_cnt;
  function new();
    val = 8'h44;
    extra = 8'h88;
    post_cnt = 0;
  endfunction
  function void post_randomize();
    post_cnt++;
  endfunction
  constraint c_leaf_lo { val >= 8'd200; }
  constraint c_leaf_unrel { extra inside {[8'd1:8'd50]}; }
endclass

class UnsatHolder;
  rand UnsatLeaf items[3];
  rand bit [7:0] hdr;
  int post_cnt;
  function new();
    hdr = 8'hCC;
    post_cnt = 0;
    for (int i = 0; i < 3; i++) items[i] = new();
  endfunction
  function void post_randomize();
    post_cnt++;
  endfunction
  constraint c_parent_hi { items[1].val <= 8'd10; }
  constraint c_parent_unrel { hdr inside {[8'd1:8'd100]}; }
endclass

module top;
  logic [31:0] s0_ok = 0;
  logic [31:0] s1_ok = 0;
  logic [31:0] s2_ok = 0;
  logic [31:0] s3_ok = 0;

  task automatic run_all();
    // Scope 0: single_class — rollback of scalar + randc + dynarray + no post_randomize
    begin
      automatic UnsatBase u = new();
      int r = u.randomize();
      if (r == 0 && u.x == 8'hAA && u.y == 8'h55 && u.cyc == 2'd0 &&
          u.arr.size() == 2 && u.arr[0] == 8'h11 && u.arr[1] == 8'h22 &&
          u.pre_cnt == 1 && u.post_cnt == 0) begin
        int sx = 123;
        if (!std::randomize(sx) with { sx > 50; sx < 10; } && sx == 123) begin
          s0_ok = 1;
        end
      end
    end

    // Scope 1: derived_polymorphic — base c_base_lo vs derived c_drv_hi
    begin
      automatic UnsatPolyDerived d = new();
      automatic UnsatPolyBase bp = d;
      if (!bp.randomize() && bp.x == 8'h77 && bp.y == 8'h33 && d.z == 8'h99 &&
          d.post_cnt == 0) begin
        s1_ok = 1;
      end
    end

    // Scope 2: fork_multi_thread — thread A UNSAT rollback (inline with) vs thread B SAT
    begin
      int ta_ok = 0;
      int tb_ok = 0;
      fork
        begin
          automatic UnsatPolyBase pa = new();
          if (!pa.randomize() with { x <= 8'd5; } && pa.x == 8'h77 && pa.y == 8'h33 &&
              pa.post_cnt == 0) begin
            ta_ok = 1;
          end
        end
        begin
          automatic UnsatPolyBase pb = new();
          if (pb.randomize() && pb.x >= 8'd100 && pb.y >= 8'd1 && pb.y <= 8'd50 &&
              pb.post_cnt == 1) begin
            tb_ok = 1;
          end
        end
      join
      if (ta_ok && tb_ok) s2_ok = 1;
    end

    // Scope 3: nested_subobject_array — root + all 3 children strictly rolled back, zero post hooks
    begin
      automatic UnsatHolder h = new();
      if (!h.randomize()) begin
        if (h.hdr == 8'hCC && h.post_cnt == 0 &&
            h.items[0].val == 8'h44 && h.items[0].extra == 8'h88 && h.items[0].post_cnt == 0 &&
            h.items[1].val == 8'h44 && h.items[1].extra == 8'h88 && h.items[1].post_cnt == 0 &&
            h.items[2].val == 8'h44 && h.items[2].extra == 8'h88 && h.items[2].post_cnt == 0) begin
          s3_ok = 1;
        end
      end
    end
  endtask

  initial begin
    run_all();
    $finish;
  end
endmodule
)sv";

  const SimCheckResult res = RunMatrixSv("crv_f7_unsat.sv", sv, 707u, BackendKind::kCpuScalar, 1u);
  EXPECT_EQ(res.s0_ok, 1u);
  EXPECT_EQ(res.s1_ok, 1u);
  EXPECT_EQ(res.s2_ok, 1u);
  EXPECT_EQ(res.s3_ok, 1u);

  ASSERT_EQ(res.unsat_history.size(), 5u);

  // [0] Scope 0: {c_lo, c_hi} minimal core, strictly excluding c_unrelated; conflicting var {x}.
  {
    const SolveOutcome& u0 = res.unsat_history[0];
    EXPECT_TRUE(CoreContains(u0, "c_lo")) << u0.diagnostic;
    EXPECT_TRUE(CoreContains(u0, "c_hi")) << u0.diagnostic;
    EXPECT_FALSE(CoreContains(u0, "c_unrelated")) << u0.diagnostic;
    EXPECT_TRUE(VarsContain(u0, "x")) << u0.diagnostic;
    EXPECT_FALSE(VarsContain(u0, "y")) << u0.diagnostic;
    EXPECT_NE(u0.diagnostic.find("c_lo"), std::string::npos);
    EXPECT_NE(u0.diagnostic.find("c_hi"), std::string::npos);
  }

  // [1] Scope 0 std::randomize: {__inline_with} involving {sx}.
  {
    const SolveOutcome& u1 = res.unsat_history[1];
    EXPECT_TRUE(CoreContains(u1, "__inline_with")) << u1.diagnostic;
    EXPECT_TRUE(VarsContain(u1, "sx")) << u1.diagnostic;
  }

  // [2] Scope 1 derived polymorphic: {c_base_lo, c_drv_hi} excluding c_unrelated; var {x}.
  {
    const SolveOutcome& u2 = res.unsat_history[2];
    EXPECT_TRUE(CoreContains(u2, "c_base_lo")) << u2.diagnostic;
    EXPECT_TRUE(CoreContains(u2, "c_drv_hi")) << u2.diagnostic;
    EXPECT_FALSE(CoreContains(u2, "c_unrelated")) << u2.diagnostic;
    EXPECT_TRUE(VarsContain(u2, "x")) << u2.diagnostic;
    EXPECT_FALSE(VarsContain(u2, "y")) << u2.diagnostic;
  }

  // [3] Scope 2 fork thread A: {c_base_lo, __inline_with} excluding c_unrelated; var {x}.
  {
    const SolveOutcome& u3 = res.unsat_history[3];
    EXPECT_TRUE(CoreContains(u3, "c_base_lo")) << u3.diagnostic;
    EXPECT_TRUE(CoreContains(u3, "__inline_with")) << u3.diagnostic;
    EXPECT_FALSE(CoreContains(u3, "c_unrelated")) << u3.diagnostic;
    EXPECT_TRUE(VarsContain(u3, "x")) << u3.diagnostic;
  }

  // [4] Scope 3 nested subobject array: {c_parent_hi, items__elem_1.c_leaf_lo}, excluding
  // unrelated.
  {
    const SolveOutcome& u4 = res.unsat_history[4];
    EXPECT_TRUE(CoreContains(u4, "c_parent_hi")) << u4.diagnostic;
    EXPECT_TRUE(CoreContains(u4, "items__elem_1.c_leaf_lo")) << u4.diagnostic;
    EXPECT_FALSE(CoreContains(u4, "c_parent_unrel")) << u4.diagnostic;
    EXPECT_FALSE(CoreContains(u4, "items__elem_0.c_leaf_lo")) << u4.diagnostic;
    EXPECT_FALSE(CoreContains(u4, "items__elem_1.c_leaf_unrel")) << u4.diagnostic;
    EXPECT_TRUE(VarsContain(u4, "items__elem_1.val")) << u4.diagnostic;
    EXPECT_FALSE(VarsContain(u4, "hdr")) << u4.diagnostic;
  }
}

}  // namespace
