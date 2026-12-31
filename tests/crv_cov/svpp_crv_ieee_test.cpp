// =============================================================================
// tests/crv_cov/svpp_crv_ieee_test.cpp — IEEE 1800-2023 §18 CRV Compliance Tests
// =============================================================================

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "svpp/crave/crave_solver.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::crave_adapter::CraveBackend;
using svpp::crave_adapter::CraveOptions;
using svpp::crave_adapter::CreateCraveSolver;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;

CompileOptions CrvOpts() {
  CompileOptions opts;
  opts.features.enable_crv = true;
  opts.features.enable_coverage = false;
  return opts;
}

uint64_t ReadSig(const svpp::ir::SimDesign& design, const Kernel& kernel, std::string_view name) {
  const auto sid = design.FindSignal(std::string("top.") + std::string(name));
  EXPECT_TRUE(sid.has_value()) << name;
  return sid.has_value() ? kernel.State().ReadEffective(*sid)->ToU64().value_or(0) : 0;
}

TEST(SvppCrvIeeeTest, InlineWithLocalCaptureAndClassConstraints) {
  const std::string sv = R"sv(
class Tx;
  rand bit [7:0] addr;
  rand bit [7:0] data;
  constraint c_base {
    addr inside {[8'h10:8'hF0]};
    data inside {[8'h01:8'hFE]};
  }
endclass

class Gen;
  bit [7:0] addr;
  Tx pkt;
  function new();
    addr = 8'h44;
    pkt = new();
  endfunction
  function int run_local_this();
    bit [7:0] data;
    data = 8'h99;
    // `local::this.addr` resolves to Gen::addr (0x44); `local::data` resolves to local var (0x99).
    if (!pkt.randomize() with { addr == local::this.addr; data == local::data; }) begin
      return 0;
    end
    return (pkt.addr == 8'h44 && pkt.data == 8'h99) ? 1 : 0;
  endfunction
endclass

module top;
  logic [31:0] local_shadow_ok = 0;
  logic [31:0] local_this_ok = 0;
  logic [31:0] combined_ok = 0;

  initial begin
    automatic Tx t = new();
    automatic Gen g = new();
    bit [7:0] addr;
    bit [7:0] min_data;
    addr = 8'h7A;
    min_data = 8'h80;

    // `addr` shadows `t.addr`; `local::addr` MUST capture caller's `addr` (0x7A)!
    if (t.randomize() with { addr == local::addr; data >= local::min_data; }) begin
      if (t.addr == 8'h7A && t.data >= 8'h80 && t.data <= 8'hFE) begin
        local_shadow_ok = 1;
      end
    end

    local_this_ok = g.run_local_this();

    // Inline constraint conflicting with class constraint `addr inside {[8'h10:8'hF0]}` must be UNSAT.
    if (!t.randomize() with { addr == 8'h05; }) begin
      combined_ok = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_local_with.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 101});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "local_shadow_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "local_this_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "combined_ok"), 1u);
}

TEST(SvppCrvIeeeTest, SoftConstraintsDefaultAndHardOverrides) {
  const std::string sv = R"sv(
class BaseItem;
  rand bit [7:0] x;
  rand bit [7:0] y;
  constraint c_defaults {
    soft x == 8'd0;
    soft y == 8'd42;
  }
endclass

class HardOverrideItem extends BaseItem;
  constraint c_hard_x {
    x == 8'd99;
  }
endclass

module top;
  logic [31:0] default_hits = 0;
  logic [31:0] inline_override_ok = 0;
  logic [31:0] derived_override_ok = 0;

  initial begin
    automatic BaseItem b = new();
    automatic HardOverrideItem d = new();

    for (int i = 0; i < 6; i++) begin
      if (b.randomize() && b.x == 8'd0 && b.y == 8'd42) begin
        default_hits = default_hits + 1;
      end
    end

    // Override `soft x == 0` via inline `with`, keeping non-conflicting `soft y == 42`.
    if (b.randomize() with { x == 8'd17; }) begin
      if (b.x == 8'd17 && b.y == 8'd42) begin
        inline_override_ok = 1;
      end
    end

    // Derived class hard constraint overrides base class soft constraint cleanly.
    if (d.randomize() && d.x == 8'd99 && d.y == 8'd42) begin
      derived_override_ok = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_soft.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 77});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "default_hits"), 6u);
  EXPECT_EQ(ReadSig(*design, kernel, "inline_override_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "derived_override_ok"), 1u);
}

TEST(SvppCrvIeeeTest, DynamicArraySizeForeachAndUniqueRetry) {
  const std::string sv = R"sv(
class Burst;
  rand bit [7:0] payload[];
  rand bit [3:0] len;
  constraint c_burst {
    len inside {[4:8]};
    payload.size() == len;
    foreach (payload[i]) {
      payload[i] inside {[8'd10:8'd50]};
    }
  }
endclass

class NarrowUnique;
  rand bit [1:0] elems[];
  constraint c_nu {
    // Sizes 5 and 6 cannot have unique 2-bit elements; solver must retry and pick size in [2:4].
    elems.size() inside {[2:6]};
    unique { elems };
  }
endclass

class SoftSizeArr;
  rand bit [7:0] data[];
  constraint c_sz {
    soft data.size() == 3;
    foreach (data[i]) {
      data[i] == (i + 1) * 2;
    }
  }
endclass

module top;
  logic [31:0] burst_ok = 0;
  logic [31:0] narrow_ok = 0;
  logic [31:0] soft_sz_ok = 0;
  logic [31:0] inline_sz_ok = 0;

  initial begin
    automatic Burst b = new();
    automatic NarrowUnique nu = new();
    automatic SoftSizeArr sa = new();

    for (int k = 0; k < 6; k++) begin
      if (b.randomize()) begin
        automatic int sz = b.payload.size();
        automatic int all_good = (sz >= 4 && sz <= 8 && sz == b.len) ? 1 : 0;
        for (int i = 0; i < sz; i++) begin
          if (b.payload[i] < 10 || b.payload[i] > 50) begin
            all_good = 0;
          end
        end
        if (all_good == 1) begin
          burst_ok = burst_ok + 1;
        end
      end
    end

    for (int k = 0; k < 4; k++) begin
      if (nu.randomize()) begin
        automatic int sz = nu.elems.size();
        automatic int uok = (sz >= 2 && sz <= 4) ? 1 : 0;
        for (int i = 0; i < sz; i++) begin
          for (int j = i + 1; j < sz; j++) begin
            if (nu.elems[i] == nu.elems[j]) uok = 0;
          end
        end
        if (uok == 1) narrow_ok = narrow_ok + 1;
      end
    end

    if (sa.randomize() && sa.data.size() == 3 && sa.data[0] == 2 && sa.data[2] == 6) begin
      soft_sz_ok = 1;
    end
    if (sa.randomize() with { data.size() == 5; }) begin
      if (sa.data.size() == 5 && sa.data[0] == 2 && sa.data[4] == 10) begin
        inline_sz_ok = 1;
      end
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_dynarray.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 314});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "burst_ok"), 6u);
  EXPECT_EQ(ReadSig(*design, kernel, "narrow_ok"), 4u);
  EXPECT_EQ(ReadSig(*design, kernel, "soft_sz_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "inline_sz_ok"), 1u);
}

TEST(SvppCrvIeeeTest, VirtualHooksUniqueStdRandomizeAndModes) {
  const std::string sv = R"sv(
class BasePkt;
  rand bit [7:0] a;
  rand bit [7:0] b;
  rand bit [7:0] c;
  bit [7:0] max_a;
  bit [7:0] sum_ab;
  int pre_calls;
  int post_calls;

  function new();
    max_a = 8'd50;
    sum_ab = 0;
    pre_calls = 0;
    post_calls = 0;
  endfunction

  function void pre_randomize();
    pre_calls = pre_calls + 1;
  endfunction

  function void post_randomize();
    post_calls = post_calls + 1;
    sum_ab = a + b;
  endfunction

  constraint c_bounds {
    a <= max_a;
    b inside {[1:20]};
    c inside {[1:20]};
    unique { a, b, c };
  }
endclass

class DerivedPkt extends BasePkt;
  int derived_pre;
  int derived_post;

  function new();
    super.new();
    derived_pre = 0;
    derived_post = 0;
  endfunction

  function void pre_randomize();
    derived_pre = derived_pre + 1;
    max_a = 8'd12;
  endfunction

  function void post_randomize();
    derived_post = derived_post + 1;
    sum_ab = a + b + 1;
  endfunction

  function void disable_a_and_bounds();
    a.rand_mode(0);
    c_bounds.constraint_mode(0);
  endfunction
endclass

module top;
  logic [31:0] poly_hook_ok = 0;
  logic [31:0] unsat_hook_ok = 0;
  logic [31:0] obj_rand_mode_ok = 0;
  logic [31:0] bare_mode_ok = 0;
  logic [31:0] std_rand_ok = 0;
  logic [31:0] std_unsat_ok = 0;

  initial begin
    automatic DerivedPkt dp = new();
    automatic BasePkt bp = dp;
    bit [7:0] saved_a, saved_b, saved_c;
    int sx, sy, sz;

    // Virtual dispatch of pre_randomize/post_randomize through BasePkt handle!
    if (bp.randomize()) begin
      if (dp.derived_pre == 1 && dp.derived_post == 1 && bp.a <= 12 &&
          bp.a != bp.b && bp.b != bp.c && bp.a != bp.c &&
          bp.sum_ab == ((bp.a + bp.b + 1) & 8'hFF)) begin
        poly_hook_ok = 1;
      end
    end

    // UNSAT must call pre_randomize (derived_pre -> 2) and SKIP post_randomize (derived_post == 1).
    if (!bp.randomize() with { a == 8'd200; }) begin
      if (dp.derived_pre == 2 && dp.derived_post == 1) begin
        unsat_hook_ok = 1;
      end
    end

    // Object-level rand_mode(0) locks ALL fields; rand_mode(1) re-enables.
    saved_a = dp.a;
    saved_b = dp.b;
    saved_c = dp.c;
    dp.rand_mode(0);
    if (dp.a.rand_mode() == 0 && dp.b.rand_mode() == 0 &&
        dp.randomize() && dp.a == saved_a && dp.b == saved_b && dp.c == saved_c) begin
      dp.rand_mode(1);
      if (dp.a.rand_mode() == 1 && dp.b.rand_mode() == 1) begin
        obj_rand_mode_ok = 1;
      end
    end

    // Class-internal bare field/constraint mode calls (`a.rand_mode(0); c_bounds.constraint_mode(0);`).
    saved_a = dp.a;
    dp.disable_a_and_bounds();
    if (dp.a.rand_mode() == 0 && dp.c_bounds.constraint_mode() == 0 &&
        dp.randomize() with { b == 8'd250; } && dp.a == saved_a && dp.b == 8'd250) begin
      bare_mode_ok = 1;
    end

    // Standalone `std::randomize` with `unique` and arithmetic constraints.
    sx = 0; sy = 0; sz = 0;
    if (std::randomize(sx, sy, sz) with {
          sx inside {[1:5]};
          sy inside {[1:5]};
          sz inside {[1:5]};
          unique { sx, sy, sz };
        }) begin
      if (sx >= 1 && sx <= 5 && sy >= 1 && sy <= 5 && sz >= 1 && sz <= 5 &&
          sx != sy && sy != sz && sx != sz) begin
        std_rand_ok = 1;
      end
    end

    // UNSAT `std::randomize` returns 0 and preserves existing values.
    sx = 77;
    if (!std::randomize(sx) with { sx > 10; sx < 5; }) begin
      if (sx == 77) begin
        std_unsat_ok = 1;
      end
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_hooks_modes_std.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 9001});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "poly_hook_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "unsat_hook_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "obj_rand_mode_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "bare_mode_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "std_rand_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "std_unsat_ok"), 1u);
}

TEST(SvppCrvIeeeTest, DeterministicSeedRepeatabilityWithDynamicArrays) {
  const std::string sv = R"sv(
class Packet;
  rand bit [7:0] hdr;
  rand bit [7:0] body[];
  constraint c {
    body.size() inside {[2:6]};
    foreach (body[i]) body[i] inside {[1:100]};
  }
endclass

module top;
  logic [31:0] digest = 0;
  initial begin
    automatic Packet p = new();
    automatic int acc = 0;
    for (int k = 0; k < 5; k++) begin
      void'(p.randomize());
      acc = acc * 31 + p.hdr + p.body.size();
      for (int i = 0; i < p.body.size(); i++) begin
        acc = acc * 17 + p.body[i];
      end
    end
    digest = acc;
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_seed_det.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_once = [&](uint32_t seed) -> uint64_t {
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = seed});
    Kernel kernel(*design);
    kernel.SetConstraintSolver(solver.get());
    EXPECT_TRUE(kernel.Run().has_value());
    return ReadSig(*design, kernel, "digest");
  };

  const uint64_t d1 = run_once(2026);
  const uint64_t d2 = run_once(2026);
  EXPECT_NE(d1, 0u);
  EXPECT_EQ(d1, d2);
}

TEST(SvppCrvIeeeTest, NestedRandSubObjectsPolymorphicConcreteHooksNullRandModeAndCycles) {
  const std::string sv = R"sv(
package nested_crv_pkg;
  virtual class addr_policy;
    rand bit [7:0] addr;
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

  class aligned_low_policy extends addr_policy;
    constraint c_low { addr < 8'h40; addr[1:0] == 2'b00; }
  endclass

  class high_region_policy extends addr_policy;
    constraint c_high { addr >= 8'hC0; addr[0] == 1'b1; }
  endclass

  class concrete_cfg;
    rand bit [7:0] val;
    constraint c_range { val inside {[8'h10:8'h20]}; }
  endclass

  class bus_item;
    rand addr_policy policy;
    rand concrete_cfg cfg;
    rand bit [7:0] addr;
    rand bit [7:0] tag;
    constraint c_bind {
      addr == policy.addr;
      tag == cfg.val + 8'd1;
    }
    function new(addr_policy p, concrete_cfg c);
      policy = p;
      cfg = c;
    endfunction
  endclass

  class nullable_holder;
    rand concrete_cfg opt;
    rand bit [7:0] x;
    constraint c_x { x inside {[8'd5:8'd15]}; }
    function new();
      opt = null;
    endfunction
  endclass

  class cycle_node;
    rand cycle_node peer;
    rand bit [7:0] v;
    constraint c_v { v inside {[8'd20:8'd30]}; }
  endclass
endpackage

module top;
  import nested_crv_pkg::*;
  logic poly_low_ok = 0;
  logic poly_hi_ok = 0;
  logic concrete_ok = 0;
  logic hooks_ok = 0;
  logic handle_identity_ok = 0;
  logic rand_mode_ok = 0;
  logic null_handle_ok = 0;
  logic cycle_guard_ok = 0;

  initial begin
    automatic aligned_low_policy p_low = new();
    automatic high_region_policy p_hi = new();
    automatic concrete_cfg c = new();
    automatic bus_item it = new(p_low, c);

    // 1. Polymorphic low policy + concrete sub-object cross-constraints & identity.
    poly_low_ok = 1;
    concrete_ok = 1;
    handle_identity_ok = 1;
    for (int i = 0; i < 6; i++) begin
      if (!it.randomize()) poly_low_ok = 0;
      if (!(it.addr < 8'h40 && it.addr[1:0] == 2'b00 && it.addr == p_low.addr)) poly_low_ok = 0;
      if (!(c.val >= 8'h10 && c.val <= 8'h20 && it.tag == c.val + 8'd1)) concrete_ok = 0;
      if (it.policy != p_low || it.cfg != c) handle_identity_ok = 0;
    end

    // 2. Swap polymorphic policy dynamically to high_region_policy.
    it.policy = p_hi;
    poly_hi_ok = 1;
    for (int i = 0; i < 6; i++) begin
      if (!it.randomize()) poly_hi_ok = 0;
      if (!(it.addr >= 8'hC0 && it.addr[0] == 1'b1 && it.addr == p_hi.addr)) poly_hi_ok = 0;
      if (it.policy != p_hi) handle_identity_ok = 0;
    end

    // 3. Nested pre_randomize / post_randomize hooks ran on both active sub-objects (§18.6.1).
    if (p_low.pre_cnt == 6 && p_low.post_cnt == 6 && p_hi.pre_cnt == 6 && p_hi.post_cnt == 6) begin
      hooks_ok = 1;
    end

    // 4. Disabling nested handle rand_mode(0) locks sub-object field as state variable.
    p_hi.addr = 8'h33;
    it.policy.rand_mode(0);
    // Note: lock handle on `it` directly as well:
    it.rand_mode(0);
    it.addr.rand_mode(1);
    it.tag.rand_mode(1);
    c.val = 8'h15;
    if (it.randomize()) begin
      if (p_hi.addr == 8'h33 && it.addr == 8'h33 && c.val == 8'h15 && it.tag == 8'h16 &&
          it.policy == p_hi) begin
        rand_mode_ok = 1;
      end
    end

    // 5. Null nested rand handle guard: outer field randomizes cleanly, handle stays null.
    automatic nullable_holder nh = new();
    if (nh.randomize() && nh.opt == null && nh.x >= 8'd5 && nh.x <= 8'd15) begin
      null_handle_ok = 1;
    end

    // 6. Cyclic rand handles: no infinite recursion, both nodes randomized, handles preserved.
    automatic cycle_node n1 = new();
    automatic cycle_node n2 = new();
    n1.peer = n2;
    n2.peer = n1;
    if (n1.randomize() && n1.peer == n2 && n2.peer == n1 &&
        n1.v >= 8'd20 && n1.v <= 8'd30 && n2.v >= 8'd20 && n2.v <= 8'd30) begin
      cycle_guard_ok = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_nested_rand.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 1337});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "poly_low_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "poly_hi_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "concrete_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "hooks_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "handle_identity_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "rand_mode_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "null_handle_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "cycle_guard_ok"), 1u);
}

TEST(SvppCrvIeeeTest, PackedSliceRangesOobBoolCastsShadowingAndNameCollisions) {
  const std::string sv = R"sv(
package crv_hardening_pkg;
  typedef bit [63:10] addr_hi_t;
  typedef bit [3:0] nib_t;
  typedef struct packed {
    bit [15:8] hi;
    bit [7:0]  lo;
  } pkt_s;

  function automatic bit [7:0] oob_sum_slice(bit [7:0] a, bit [7:0] b);
    return (a + b)[15:8];
  endfunction

  function automatic bit gt_bit0(bit [7:0] a, bit [7:0] b);
    return (a > b)[0];
  endfunction

  class PackedSliceCfg;
    rand addr_hi_t addr;
    rand addr_hi_t arr[4];
    rand pkt_s pkt;
    rand bit [0:15] asc;
    rand bit [3:0][7:0] mat2d;
    rand bit [7:0] dyn_v;
    rand bit [15:0] dyn_s;
    rand bit [7:0] wide_dyn;
    rand bit [3:0] k;
    rand bit [7:0] oob_v;
    rand bit [7:0] neg_p;
    rand bit [7:0] fe_bits;
    constraint c_all {
      addr[63:54] == 10'h123;
      addr[19:10] == 10'h0ab;
      foreach (arr[i]) arr[i][63:54] == 10'(i + 1);
      pkt.hi[15:12] == 4'ha;
      pkt.hi[11:8] == 4'h5;
      pkt.lo == 8'h3c;
      asc[0:7] == 8'h5a;
      asc[8:15] == 8'hc3;
      mat2d[2][3] == 1'b1;
      mat2d[2][7:4] == 4'h9;
      mat2d[2][2:0] == 3'b010;
      k == 4'd4;
      dyn_v[k] == 1'b1;
      dyn_v[3:0] == 4'h0;
      dyn_v[7:5] == 3'h0;
      dyn_s[k +: 4] == 4'hd;
      dyn_s[3:0] == 4'h1;
      wide_dyn == 8'h5a;
      wide_dyn[k +: 12] == 12'h005;
      oob_v[-1] == 1'b0;
      oob_v[11:4] == 8'h05;
      oob_v[3:0] == 4'h7;
      neg_p[-1 +: 4] == 4'b1010;
      foreach (fe_bits[i]) fe_bits[i] == 1'b1;
    }
  endclass

  class BoolCastAndPureCfg;
    rand bit signed b1;
    rand byte w8;
    rand bit [7:0] u1_val;
    rand bit [7:0] x, y;
    rand bit [7:0] arr[4];
    rand bit [35:0] packed_out;
    constraint c_all {
      b1 dist { [-1:0] := 1 };
      b1[0] == 1'b1;
      w8 == 8'(b1);
      u1_val == unsigned'(b1);
      x == 8'h1f;
      y == 8'h05;
      nib_t'(x) == 4'hf;
      (x > y)[0] == 1'b1;
      (x inside {8'h1f, 8'h20})[0] == 1'b1;
      oob_sum_slice(x, y) == 8'h00;
      gt_bit0(x, y) == 1'b1;
      foreach (arr[i]) arr[i] == 8'h10;
      packed_out == {4'ha, arr.sum() with (item > 8'h05)};
    }
  endclass

  class BaseShadow;
    rand bit [7:0] v;
  endclass

  class DerivedShadow extends BaseShadow;
    rand bit [15:0] v;
    constraint c_v { v == 16'h1234; }
    function bit [7:0] get_super_v(); return super.v; endfunction
  endclass

  class CollisionAndOrderCfg;
    rand bit [127:0] wide_a;
    rand bit [7:0] x, y;
    rand bit [7:0] tbl[4];
    rand bit [1:0] idx;
    constraint __var_x { x > 8'd10; }
    constraint __inline_with { x < 8'd20; }
    constraint c_ord {
      wide_a[7:0] == x;
      y == x;
      solve wide_a before x;
      solve x before y;
      solve y before x;
    }
  endclass

  class SoftSub;
    rand bit [7:0] x;
    constraint c_soft { soft x == 8'd10; }
    constraint c_dis { disable soft x; x == 8'd0; }
  endclass

  class SoftTop;
    rand SoftSub s;
    function new(); s = new(); endfunction
  endclass
endpackage

module top;
  import crv_hardening_pkg::*;
  localparam int i = 0;
  localparam int k = 0;
  logic packed_ok = 0;
  logic std_rand_ok = 0;
  logic bool_cast_ok = 0;
  logic shadow_ok = 0;
  logic collision_idx_ok = 0;
  logic disable_soft_ok = 0;

  initial begin
    automatic PackedSliceCfg p = new();
    if (p.randomize() &&
        p.addr[63:54] == 10'h123 && p.addr[19:10] == 10'h0ab &&
        ((p.arr[0] >> 44) & 64'h3ff) == 64'd1 &&
        ((p.arr[3] >> 44) & 64'h3ff) == 64'd4 &&
        p.pkt.hi == 8'ha5 && p.pkt.lo == 8'h3c &&
        p.asc == 16'h5ac3 && p.mat2d[2] == 8'h9a &&
        p.dyn_v == 8'h10 && p.dyn_s[7:4] == 4'hd && p.dyn_s[3:0] == 4'h1 &&
        p.oob_v == 8'h57 && p.neg_p[2:0] == 3'b101 && p.fe_bits == 8'hff) begin
      packed_ok = 1;
    end

    automatic bit [63:10] local_hi;
    if (std::randomize(local_hi) with { local_hi[63:54] == 10'h055; } &&
        local_hi[63:54] == 10'h055) begin
      std_rand_ok = 1;
    end

    automatic BoolCastAndPureCfg bc = new();
    if (bc.randomize() && bc.w8 == -8'sd1 && bc.u1_val == 8'd1 && bc.x == 8'h1f &&
        bc.packed_out == 36'ha00000004) begin
      bool_cast_ok = 1;
    end

    automatic DerivedShadow ds = new();
    if (ds.randomize() && ds.v == 16'h1234 && ds.get_super_v() == 8'h00) begin
      shadow_ok = 1;
    end

    automatic CollisionAndOrderCfg co = new();
    co.idx = 2'd1;
    if (co.randomize() with {
          x == 8'd15;
          tbl[0] == 8'h11; tbl[1] == 8'h22; tbl[2] == 8'h33; tbl[3] == 8'h44;
          idx == 2'd2;
          tbl[idx] == 8'h33;
        } && co.x == 8'd15 && co.y == 8'd15 && co.wide_a[7:0] == 8'd15 &&
        co.idx == 2'd2 && co.tbl[2] == 8'h33) begin
      collision_idx_ok = 1;
    end

    automatic SoftTop st = new();
    if (st.randomize() && st.s.x == 8'd0) begin
      disable_soft_ok = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_hardening.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 2026});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "packed_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "std_rand_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "bool_cast_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "shadow_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "collision_idx_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "disable_soft_ok"), 1u);
}

TEST(SvppCrvIeeeTest, NegativeAndOversizedCastWidthsRejectedAtElaboration) {
  const std::string sv_neg = R"sv(
module top;
  class C; rand bit [7:0] x; endclass
  initial begin automatic C c = new(); void'(c.randomize() with { (0 - 1)'(x) == 0; }); end
endmodule
)sv";
  auto r1 = CompileString("neg_cast.sv", sv_neg, CrvOpts());
  EXPECT_FALSE(r1.has_value());

  const std::string sv_huge = R"sv(
module top;
  class C; rand bit [7:0] x; endclass
  initial begin automatic C c = new(); void'(c.randomize() with { (1000000 + 0)'(x) == 0; }); end
endmodule
)sv";
  auto r2 = CompileString("huge_cast.sv", sv_huge, CrvOpts());
  EXPECT_FALSE(r2.has_value());
}

TEST(SvppCrvIeeeTest, ProceduralNonZeroLsbPackedSlicesOnClassArrays) {
  const std::string sv = R"sv(
module top;
  typedef bit [63:10] hi_addr_t;
  typedef bit [10:63] asc_addr_t;
  typedef bit [3:0][7:0] mat32_t;

  class PackedArrBox;
    rand hi_addr_t arr[4];
    rand asc_addr_t asc_arr[4];
    rand mat32_t mat_arr[2];
    static hi_addr_t sarr[2];

    constraint c_init {
      arr[0][63:54] == 10'h15a;
      arr[1][19:10] == 10'h2bc;
      asc_arr[1][10:19] == 10'h30f;
    }

    function bit check_bare_method();
      bit ok = 1;
      int w_bare = $bits(arr[0][63:54]);
      if (w_bare != 10) ok = 0;
      if (arr[0][63:54] !== 10'h15a) ok = 0;
      arr[2][63:54] = 10'h2d5;
      if (arr[2][63:54] !== 10'h2d5) ok = 0;
      sarr[1][63:54] = 10'h1ef;
      if (sarr[1][63:54] !== 10'h1ef) ok = 0;
      return ok;
    endfunction

    function bit check_local_shadow();
      bit [31:0] arr[2];
      arr[0] = 32'hdead_beef;
      return (arr[0][31:24] === 8'hde);
    endfunction
  endclass

  logic read_ok = 0;
  logic write_ok = 0;
  logic bits_ok = 0;
  logic asc_ok = 0;
  logic method_ok = 0;
  logic shadow_ok = 0;
  logic mat_ok = 0;

  initial begin
    automatic PackedArrBox b = new();
    b.sarr[0] = '0;
    if (b.randomize()) begin
      b.mat_arr[1] = 32'h1234_5678;
      if (b.arr[0][63:54] === 10'h15a && b.arr[1][19:10] === 10'h2bc) begin
        read_ok = 1;
      end
      b.arr[3][63:54] = 10'h3aa;
      b.arr[3][19:10] = 10'h055;
      b.sarr[0][63:54] = 10'h123;
      if (b.arr[3][63:54] === 10'h3aa && b.arr[3][19:10] === 10'h055 &&
          b.sarr[0][63:54] === 10'h123) begin
        write_ok = 1;
      end
      if ($bits(b.arr[0][63:54]) == 10 && $bits(b.asc_arr[1][10:19]) == 10 &&
          $bits(b.mat_arr[1][2][7:4]) == 4) begin
        bits_ok = 1;
      end
      if (b.asc_arr[1][10:19] === 10'h30f) begin
        b.asc_arr[2][10:19] = 10'h246;
        if (b.asc_arr[2][10:19] === 10'h246) begin
          asc_ok = 1;
        end
      end
      if (b.mat_arr[1][2][7:4] === 4'h3) begin
        b.mat_arr[1][2][7:4] = 4'ha;
        if (b.mat_arr[1][2] === 8'ha4) begin
          mat_ok = 1;
        end
      end
      method_ok = b.check_bare_method();
      shadow_ok = b.check_local_shadow();
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("proc_packed_class_arr.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 101});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "read_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "write_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "bits_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "asc_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "method_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "shadow_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "mat_ok"), 1u);
}

TEST(SvppCrvIeeeTest, CravePruningUnreferencedAndUnconstrainedRand) {
  const std::string sv = R"sv(
module top;
  class PrunedCfg;
    bit [31:0] huge_unused_lut[128];
    bit [7:0] used_lut[4];
    rand bit [15:0] free_arr[64];
    rand bit [31:0] free_scalar;
    randc bit [2:0] cyc;
    rand bit [1:0] idx;
    rand bit [7:0] picked;

    constraint c_pick {
      picked == used_lut[idx];
    }

    function new();
      used_lut[0] = 8'h11;
      used_lut[1] = 8'h22;
      used_lut[2] = 8'h33;
      used_lut[3] = 8'h44;
    endfunction
  endclass

  class PureFreeCfg;
    bit [31:0] scratch[64];
    rand bit [15:0] a;
    rand bit [7:0] arr[16];
  endclass

  logic pick_ok = 1;
  logic randc_ok = 0;
  logic free_varied_ok = 0;
  logic pure_free_ok = 0;
  logic [31:0] det_hash = 0;

  initial begin
    automatic PrunedCfg cfg = new();
    automatic bit [7:0] seen_cyc = 8'h00;
    automatic bit [31:0] first_free = 0;
    automatic bit [15:0] first_arr0 = 0;
    for (int k = 0; k < 8; ++k) begin
      if (!cfg.randomize()) pick_ok = 0;
      if (cfg.picked !== cfg.used_lut[cfg.idx]) pick_ok = 0;
      seen_cyc[cfg.cyc] = 1'b1;
      if (k == 0) begin
        first_free = cfg.free_scalar;
        first_arr0 = cfg.free_arr[0];
      end else if (cfg.free_scalar != first_free || cfg.free_arr[0] != first_arr0) begin
        free_varied_ok = 1;
      end
      det_hash ^= cfg.free_scalar ^ {16'h0, cfg.free_arr[k]};
    end
    randc_ok = (seen_cyc == 8'hff);

    automatic PureFreeCfg pf = new();
    automatic bit [15:0] pf0 = 0;
    automatic bit varied = 0;
    for (int k = 0; k < 8; ++k) begin
      if (!pf.randomize()) varied = 0;
      if (k == 0) pf0 = pf.a;
      else if (pf.a != pf0) varied = 1;
      det_hash ^= {16'h0, pf.a} ^ {24'h0, pf.arr[k]};
    end
    pure_free_ok = varied;
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crave_pruning.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_once = [&]() {
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 777});
    Kernel kernel(*design);
    kernel.SetConstraintSolver(solver.get());
    auto run = kernel.Run();
    EXPECT_TRUE(run.has_value()) << (run.has_value() ? "" : run.error().Format());
    EXPECT_EQ(ReadSig(*design, kernel, "pick_ok"), 1u);
    EXPECT_EQ(ReadSig(*design, kernel, "randc_ok"), 1u);
    EXPECT_EQ(ReadSig(*design, kernel, "free_varied_ok"), 1u);
    EXPECT_EQ(ReadSig(*design, kernel, "pure_free_ok"), 1u);
    return ReadSig(*design, kernel, "det_hash");
  };
  const uint64_t h1 = run_once();
  const uint64_t h2 = run_once();
  EXPECT_EQ(h1, h2);
  EXPECT_NE(h1, 0u);
}

TEST(SvppCrvIeeeTest, NestedObjArrayRandModeZeroAndSolveBeforeFallback) {
  const std::string sv = R"sv(
module top;
  class Leaf;
    rand int val;
    int pre_cnt = 0;
    int post_cnt = 0;
    constraint c_range { val inside {[100:110]}; }
    function void pre_randomize(); pre_cnt++; endfunction
    function void post_randomize(); post_cnt++; endfunction
  endclass

  class Parent;
    rand Leaf items[4];
    function new();
      for (int i = 0; i < 4; ++i) items[i] = new();
    endfunction
  endclass

  class RootModeItem;
    rand int addr;
    rand int len;
    constraint c_addr { addr inside {[16:31]}; }
    constraint c_len  { len inside {[1:4]}; }
  endclass

  class SolveBeforeSafe;
    rand bit [7:0] a;
    rand bit [7:0] b;
    randc bit [1:0] cyc;
    constraint c_ord {
      solve a before b;
      a < 8'd100;
      b < 8'd100;
      a + b == 8'd150;
    }
  endclass

  logic disabled_ok = 0;
  logic reenabled_ok = 0;
  logic root_mode_ok = 0;
  logic solve_before_ok = 0;

  initial begin
    automatic Parent p = new();
    p.items[1].val = 999;
    p.items[1].rand_mode(0);
    if (p.items[1].rand_mode() == 0 && p.items[0].rand_mode() == 1 && p.randomize()) begin
      if (p.items[1].val == 999 && p.items[1].pre_cnt == 0 && p.items[1].post_cnt == 0 &&
          p.items[0].val >= 100 && p.items[0].val <= 110 && p.items[0].pre_cnt == 1 &&
          p.items[2].val >= 100 && p.items[2].val <= 110 && p.items[2].post_cnt == 1 &&
          p.items[3].val >= 100 && p.items[3].val <= 110) begin
        disabled_ok = 1;
      end
    end
    p.items[1].rand_mode(1);
    if (p.items[1].rand_mode() == 1 && p.randomize() &&
        p.items[1].val >= 100 && p.items[1].val <= 110 &&
        p.items[1].pre_cnt == 1 && p.items[1].post_cnt == 1) begin
      reenabled_ok = 1;
    end

    automatic RootModeItem rm = new();
    rm.len = 3;
    rm.rand_mode(0);
    rm.addr.rand_mode(1);
    if (rm.randomize() && rm.len == 3 && rm.addr >= 16 && rm.addr <= 31) begin
      root_mode_ok = 1;
    end

    automatic SolveBeforeSafe sb = new();
    automatic bit [3:0] seen = 4'b0;
    automatic bit sb_all = 1;
    for (int k = 0; k < 20; ++k) begin
      if (!sb.randomize() || sb.a >= 8'd100 || sb.b >= 8'd100 || (sb.a + sb.b) != 8'd150) begin
        sb_all = 0;
      end
      if (k < 4) seen[sb.cyc] = 1'b1;
    end
    solve_before_ok = sb_all && (seen == 4'hf);
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("nested_rm_and_sb.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 303});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "disabled_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "reenabled_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "root_mode_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "solve_before_ok"), 1u);
}

TEST(SvppCrvIeeeTest, LocalparamPackedStructArrayIndexedByRandAndInheritedBasePkg) {
  const std::string sv = R"sv(
package base_const_pkg;
  typedef struct packed {
    logic [7:0] tag;
    logic signed [7:0] delta;
  } entry_t;

  localparam int BASE_MAGIC = 42;
  localparam int OOB_DELTA = 7;

  class BaseItem;
    localparam entry_t CLS_TBL[4] = '{
      '{tag: 8'h10, delta: -8'sd4},
      '{tag: 8'h20, delta:  8'sd5},
      '{tag: 8'h30, delta: -8'sd2},
      '{tag: 8'h40, delta:  8'sd9}
    };
    rand bit [1:0] idx;
    rand logic [7:0] tag_out;
    rand logic signed [7:0] delta_out;
    rand int base_val;
    rand int oob_val;

    constraint c_base {
      base_val == BASE_MAGIC;
      tag_out == CLS_TBL[idx].tag;
      delta_out == CLS_TBL[idx].delta;
    }
    extern constraint c_oob;
  endclass

  constraint BaseItem::c_oob {
    oob_val == base_val + OOB_DELTA;
  }
endpackage

package derived_const_pkg;
  import base_const_pkg::BaseItem;
  class DerivedItem extends BaseItem;
    rand int derived_val;
    rand logic [7:0] ext_tag;
    rand logic signed [7:0] ext_delta;
    constraint c_der { derived_val == oob_val + 1; }
  endclass
endpackage

module top;
  import base_const_pkg::entry_t;
  import derived_const_pkg::DerivedItem;

  localparam entry_t ASC_TBL[2:5] = '{
    '{tag: 8'ha1, delta: -8'sd3},
    '{tag: 8'hb2, delta:  8'sd6},
    '{tag: 8'hc3, delta: -8'sd1},
    '{tag: 8'hd4, delta:  8'sd8}
  };
  localparam entry_t DESC_TBL[5:2] = '{
    '{tag: 8'h51, delta:  8'sd1},
    '{tag: 8'h42, delta: -8'sd2},
    '{tag: 8'h33, delta:  8'sd3},
    '{tag: 8'h24, delta: -8'sd4}
  };

  logic cls_and_pkg_ok = 0;
  logic inline_local_ok = 0;
  logic std_rand_ok = 0;

  initial begin
    automatic DerivedItem d = new();
    if (d.randomize() with { idx == 2'd2; } &&
        d.base_val == 42 && d.oob_val == 49 && d.derived_val == 50 &&
        d.tag_out == 8'h30 && d.delta_out == -8'sd2) begin
      cls_and_pkg_ok = 1;
    end

    if (d.randomize() with {
          idx == 2'd1;
          ext_tag == local::ASC_TBL[idx + 2].tag;
          ext_delta == local::DESC_TBL[5 - idx].delta;
        } && d.ext_tag == 8'hb2 && d.ext_delta == -8'sd2 &&
        d.tag_out == 8'h20 && d.delta_out == 8'sd5) begin
      inline_local_ok = 1;
    end

    automatic int r_idx = 0;
    automatic logic [7:0] r_tag = 0;
    automatic logic signed [7:0] r_delta = 0;
    if (std::randomize(r_idx, r_tag, r_delta) with {
          r_idx inside {[2:5]};
          r_idx == 4;
          r_tag == ASC_TBL[r_idx].tag;
          r_delta == ASC_TBL[r_idx].delta;
        } && r_tag == 8'hc3 && r_delta == -8'sd1) begin
      std_rand_ok = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("const_struct_arr_and_pkg.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 404});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "cls_and_pkg_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "inline_local_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "std_rand_ok"), 1u);
}

TEST(SvppCrvIeeeTest, PreservesObjectRandModeDisabledAcrossCheckpointRestore) {
  constexpr const char* kSrc = R"sv(
    class Item;
      rand bit [7:0] val;
      constraint c_range { val inside {[8'hA0:8'hAF]}; }
    endclass

    class Holder;
      rand Item single;
      rand Item children[2];
      function new();
        single = new();
        children[0] = new();
        children[1] = new();
      endfunction
    endclass

    module top;
      initial begin
        automatic Item solo = new();
        automatic Holder h = new();
        solo.val = 8'h22;
        solo.rand_mode(0);
        h.single.val = 8'h33;
        h.single.rand_mode(0);
        h.children[0].val = 8'h44;
        h.children[0].rand_mode(0);
        h.children[1].val = 8'h55;
        #10;
        begin
          automatic int rm_solo = solo.rand_mode();
          automatic int rm_c0 = h.children[0].rand_mode();
          automatic int rm_c1 = h.children[1].rand_mode();
          automatic int rm_s = h.single.rand_mode();
          automatic int ok1 = h.randomize();
          automatic int ok2 = solo.randomize();
          $display("rm=%0d,%0d,%0d,%0d ok=%0d,%0d vals=%h,%h,%h,%0d",
                   rm_solo, rm_c0, rm_c1, rm_s, ok1, ok2,
                   solo.val, h.single.val, h.children[0].val,
                   (h.children[1].val >= 8'hA0 && h.children[1].val <= 8'hAF));
        end
        $finish;
      end
    endmodule
  )sv";

  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_ckpt_rand_mode_disabled_test";
  std::filesystem::create_directories(tmp_dir);
  struct Cleanup {
    std::filesystem::path p;
    ~Cleanup() {
      std::error_code ec;
      std::filesystem::remove_all(p, ec);
    }
  } cleanup{tmp_dir};

  auto design = CompileString("ckpt_rand_mode.sv", kSrc, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto ckpt = tmp_dir / "rand_mode.ckpt";
  svpp::sim::RunOptions opts;
  opts.prng_seed = 0x1234ULL;
  auto solver1 = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 505});
  Kernel k1(*design, opts);
  k1.SetConstraintSolver(solver1.get());
  ASSERT_TRUE(k1.RunUntil(5).has_value());
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());

  auto solver2 = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 505});
  Kernel k2(*design);
  k2.SetConstraintSolver(solver2.get());
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto res = k2.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // `solo.val` stays frozen at 0x22 (`rand_mode(0)`), so `solo.randomize()` checks `c_range`
  // against 0x22 and returns 0 (UNSAT), while `h.randomize()` returns 1 skipping `h.single` and
  // `h.children[0]` and randomizing `h.children[1]` into [0xA0:0xAF].
  EXPECT_EQ(res->stdout_text, "rm=0,0,1,0 ok=1,0 vals=22,33,44,1\n");
}

TEST(SvppCrvIeeeTest, ConstStructArrayWideUnsignedAnd64BitIndicesDoNotAlias) {
  constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [7:0] tag;
    } entry_t;

    class WideIdxItem;
      localparam entry_t NEG_TBL[-2:1] = '{
        '{tag: 8'hA1},
        '{tag: 8'hB2},
        '{tag: 8'hC3},
        '{tag: 8'hD4}
      };
      localparam entry_t ZERO_TBL[0:3] = '{
        '{tag: 8'h11},
        '{tag: 8'h22},
        '{tag: 8'h33},
        '{tag: 8'h44}
      };
      localparam entry_t DESC_TBL[2:-1] = '{
        '{tag: 8'h51},
        '{tag: 8'h62},
        '{tag: 8'h73},
        '{tag: 8'h84}
      };

      rand bit [31:0] u32_idx;
      rand int s32_idx;
      rand longint s64_idx;
      rand bit [63:0] u64_idx;
      rand bit [127:0] u128_idx;
      rand bit [7:0] neg_u32_tag;
      rand bit [7:0] neg_s32_tag;
      rand bit [7:0] zero_s64_tag;
      rand bit [7:0] neg_u64_tag;
      rand bit [7:0] desc_u64_tag;
      rand bit [7:0] zero_u128_tag;
      rand bit [7:0] const_u128_tag;

      constraint c_lookup {
        neg_u32_tag == NEG_TBL[u32_idx].tag;
        neg_s32_tag == NEG_TBL[s32_idx].tag;
        zero_s64_tag == ZERO_TBL[s64_idx].tag;
        neg_u64_tag == NEG_TBL[u64_idx].tag;
        desc_u64_tag == DESC_TBL[u64_idx].tag;
        zero_u128_tag == ZERO_TBL[u128_idx].tag;
        const_u128_tag == ZERO_TBL[128'h0000_0000_0000_0001_0000_0000_0000_0000].tag;
      }
    endclass

    module top;
      logic wide_ok = 0;
      initial begin
        automatic WideIdxItem it = new();
        // `32'hFFFF_FFFF` (unsigned) must NOT alias `-1` (`8'hB2`), must return OOB `8'h00`.
        // `-1` (signed `int`) MUST hit `NEG_TBL[-1].tag == 8'hB2`.
        // `64'h1_0000_0000` (64-bit) must NOT truncate/alias `0` (`8'h11`), must return `8'h00`.
        // `64'hFFFF_FFFF_FFFF_FFFF` (unsigned 64-bit) must NOT wrap to `-1` on `NEG_TBL` or `DESC_TBL`.
        // `128'h1_0000_0000_0000_0001` and constant `128'h1_0000_0000_0000_0000` must return `8'h00`.
        if (it.randomize() with {
              u32_idx == 32'hFFFF_FFFF;
              s32_idx == -1;
              s64_idx == 64'h0000_0001_0000_0000;
              u64_idx == 64'hFFFF_FFFF_FFFF_FFFF;
              u128_idx == 128'h0000_0000_0000_0001_0000_0000_0000_0001;
            } &&
            it.neg_u32_tag == 8'h00 &&
            it.neg_s32_tag == 8'hB2 &&
            it.zero_s64_tag == 8'h00 &&
            it.neg_u64_tag == 8'h00 &&
            it.desc_u64_tag == 8'h00 &&
            it.zero_u128_tag == 8'h00 &&
            it.const_u128_tag == 8'h00) begin
          wide_ok = 1;
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("const_struct_arr_wide_idx.sv", kSrc, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 606});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "wide_ok"), 1u);
}

TEST(SvppCrvIeeeTest, InlineWithLocalArrayIndexAndForeach) {
  const std::string sv = R"sv(
module top;
  int mod_tbl [4] = '{100, 200, 300, 400};

  class Item;
    rand int x;
    rand int y;
    rand int z;
    rand int w;
    rand int idx;
    rand int out_arr [4];
  endclass

  logic dyn_ok = 0;
  logic q_ok = 0;
  logic fixed_ok = 0;
  logic mod_ok = 0;
  logic fe_ok = 0;

  initial begin
    automatic Item it = new();
    automatic int dyn_tbl[] = '{10, 20, 30, 40};
    automatic int q_tbl[$] = '{15, 25, 35, 45};
    automatic int auto_tbl [4] = '{11, 22, 33, 44};

    if (it.randomize() with {
          idx inside {[0:3]};
          x == local::dyn_tbl[idx];
          y == local::q_tbl[idx];
          z == local::auto_tbl[idx];
          w == local::mod_tbl[idx];
          foreach (out_arr[i]) out_arr[i] == local::dyn_tbl[i];
        }) begin
      if (it.x == dyn_tbl[it.idx]) dyn_ok = 1;
      if (it.y == q_tbl[it.idx]) q_ok = 1;
      if (it.z == auto_tbl[it.idx]) fixed_ok = 1;
      if (it.w == mod_tbl[it.idx]) mod_ok = 1;
      if (it.out_arr[0] == 10 && it.out_arr[1] == 20 &&
          it.out_arr[2] == 30 && it.out_arr[3] == 40) begin
        fe_ok = 1;
      end
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("p2_3a_local_arr_idx.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 701});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "dyn_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "q_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "fixed_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "mod_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "fe_ok"), 1u);
}

TEST(SvppCrvIeeeTest, InlineWithBareThisMissingMemberRejected) {
  const std::string bad_member_sv = R"sv(
module top;
  class Item;
    rand int x;
  endclass
  class Caller;
    int secret = 42;
    function bit bad_call(Item it);
      return it.randomize() with { x == this.secret; };
    endfunction
  endclass
  initial begin
    automatic Item it = new();
    automatic Caller c = new();
    void'(c.bad_call(it));
    $finish;
  end
endmodule
)sv";
  auto bad_member = CompileString("p2_3a_bare_this_missing.sv", bad_member_sv, CrvOpts());
  EXPECT_FALSE(bad_member.has_value());

  const std::string bad_idx_sv = R"sv(
module top;
  class Item;
    rand int x;
  endclass
  class Caller;
    int tbl [4] = '{1, 2, 3, 4};
    function bit bad_call(Item it);
      return it.randomize() with { x == this.tbl[0]; };
    endfunction
  endclass
  initial begin
    automatic Item it = new();
    automatic Caller c = new();
    void'(c.bad_call(it));
    $finish;
  end
endmodule
)sv";
  auto bad_idx = CompileString("p2_3a_bare_this_idx_missing.sv", bad_idx_sv, CrvOpts());
  EXPECT_FALSE(bad_idx.has_value());

  const std::string good_sv = R"sv(
module top;
  class Item;
    rand int x;
  endclass
  class Caller;
    int secret = 42;
    function bit good_call(Item it);
      return it.randomize() with { x == local::this.secret; };
    endfunction
  endclass
  logic ok = 0;
  initial begin
    automatic Item it = new();
    automatic Caller c = new();
    if (c.good_call(it) && it.x == 42) ok = 1;
    $finish;
  end
endmodule
)sv";
  auto good = CompileString("p2_3a_local_this_ok.sv", good_sv, CrvOpts());
  ASSERT_TRUE(good.has_value()) << good.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 702});
  Kernel kernel(*good);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*good, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, SubObjectModeControlAndEnumDomainPreserved) {
  const std::string sv = R"sv(
module top;
  typedef enum logic [1:0] { E_A = 2'd0, E_B = 2'd1, E_C = 2'd2 } tri_e;
  class Sub;
    rand int x;
    constraint c_sub { x == 5; }
  endclass
  class Base;
    rand int a;
    rand tri_e e;
    rand Sub sub;
    constraint c1 { a == 1; }
    function new(); sub = new(); endfunction
  endclass
  class Derived extends Base;
    constraint c1 { a == 2; }
  endclass

  logic sub_cm_all_ok = 0;
  logic sub_cm_named_ok = 0;
  logic sub_rm_ok = 0;
  logic enum_domain_ok = 0;

  initial begin
    automatic Derived d = new();
    automatic Base b = d;
    automatic int bad_enum = 0;

    d.sub.constraint_mode(0);
    if (d.sub.randomize() with { x == 99; } && d.sub.x == 99) begin
      d.sub.constraint_mode(1);
      if (d.sub.randomize() && d.sub.x == 5) begin
        sub_cm_all_ok = 1;
      end
    end

    d.sub.c_sub.constraint_mode(0);
    if (d.sub.c_sub.constraint_mode() == 0 &&
        d.sub.randomize() with { x == 77; } && d.sub.x == 77) begin
      sub_cm_named_ok = 1;
    end

    d.sub.x = 42;
    d.sub.rand_mode(0);
    if (d.sub.x.rand_mode() == 0 && d.randomize() && d.sub.x == 42) begin
      d.sub.rand_mode(1);
      if (d.sub.x.rand_mode() == 1) begin
        sub_rm_ok = 1;
      end
    end

    b.constraint_mode(0);
    repeat (64) begin
      void'(b.randomize());
      if (int'(b.e) == 3) bad_enum++;
    end
    if (bad_enum == 0) enum_domain_ok = 1;
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("p2_3b_subobj_modes_enum.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 703});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "sub_cm_all_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "sub_cm_named_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "sub_rm_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "enum_domain_ok"), 1u);
}

TEST(SvppCrvIeeeTest, StdRandomizeMemberTargetsAndConstRefFixedArray) {
  const std::string sv = R"sv(
module top;
  int mod_allowed [4] = '{51, 62, 73, 84};

  class Box;
    int val = 0;
    int limit = 10;
    function bit run_this_rand();
      return std::randomize(this.val) with { this.val inside {[limit:limit+5]}; };
    endfunction
  endclass

  function automatic bit pick_from_cref(const ref int allowed [4], output int v);
    return std::randomize(v) with { v inside { allowed }; };
  endfunction

  logic this_val_ok = 0;
  logic obj_val_ok = 0;
  logic elem_ok = 0;
  logic cref_auto_ok = 0;
  logic cref_mod_ok = 0;

  initial begin
    automatic Box b = new();
    automatic int allowed [4] = '{11, 22, 33, 44};
    automatic int arr [3] = '{0, 0, 0};
    automatic int v1 = 0;
    automatic int v2 = 0;

    if (b.run_this_rand() && b.val >= 10 && b.val <= 15) begin
      this_val_ok = 1;
    end
    b.val = 0;
    if (std::randomize(b.val) with { b.val inside {[20:25]}; } && b.val >= 20 && b.val <= 25) begin
      obj_val_ok = 1;
    end
    if (std::randomize(arr[1]) with { arr[1] inside {[30:35]}; } &&
        arr[1] >= 30 && arr[1] <= 35 && arr[0] == 0 && arr[2] == 0) begin
      elem_ok = 1;
    end
    if (pick_from_cref(allowed, v1) && (v1 inside {11, 22, 33, 44})) begin
      cref_auto_ok = 1;
    end
    if (pick_from_cref(mod_allowed, v2) && (v2 inside {51, 62, 73, 84})) begin
      cref_mod_ok = 1;
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("p2_3c_std_rand_member_cref.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 704});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "this_val_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "obj_val_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "elem_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "cref_auto_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "cref_mod_ok"), 1u);
}

TEST(SvppCrvIeeeTest, TargetThisNestedStructStaticVecAcceptedAndEnclosingSecretRejected) {
  const std::string sv_ok = R"sv(
module top;
  typedef struct packed { bit [7:0] addr; } hdr_t;
  class Target;
    rand hdr_t hdr;
    rand bit [7:0] x;
    static bit [7:0] static_vec = 8'hA5;
  endclass
  class Driver;
    Target t;
    logic ok = 0;
    function void run();
      t = new();
      if (t.randomize() with { this.hdr.addr[0] == 1'b1 && this.x == {7'd0, this.static_vec[0]}; } &&
          t.hdr.addr[0] == 1'b1 && t.x == 8'd1) begin
        ok = 1;
      end
    endfunction
  endclass
  logic ok = 0;
  initial begin
    automatic Driver d = new();
    d.run();
    ok = d.ok;
    $finish;
  end
endmodule
)sv";
  auto d_ok = CompileString("mf6_valid_this.sv", sv_ok, CrvOpts());
  ASSERT_TRUE(d_ok.has_value()) << d_ok.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 705});
  Kernel k(*d_ok);
  k.SetConstraintSolver(solver.get());
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*d_ok, k, "ok"), 1u);

  const std::string sv_bad_size = R"sv(
module top;
  class Target; rand int x; endclass
  class Driver;
    int secret_q[$];
    Target t;
    function void run();
      t = new();
      secret_q.push_back(1);
      void'(t.randomize() with { x == this.secret_q.size(); });
    endfunction
  endclass
  initial begin automatic Driver d = new(); d.run(); end
endmodule
)sv";
  EXPECT_FALSE(CompileString("mf6_bad_size.sv", sv_bad_size, CrvOpts()).has_value());

  const std::string sv_bad_slice = R"sv(
module top;
  class Target; rand bit [3:0] x; endclass
  class Driver;
    bit [15:0] secret_vec = 16'hBEEF;
    Target t;
    function void run();
      int k = 4;
      t = new();
      void'(t.randomize() with { x == this.secret_vec[k +: 4]; });
    endfunction
  endclass
  initial begin automatic Driver d = new(); d.run(); end
endmodule
)sv";
  EXPECT_FALSE(CompileString("mf6_bad_slice.sv", sv_bad_slice, CrvOpts()).has_value());
}

TEST(SvppCrvIeeeTest, StdRandomizeThisMemberWithShadowedLocalVarAndForeach) {
  const std::string sv = R"sv(
module top;
  class Box;
    int val = 0;
    int arr[2] = '{0, 0};
    function bit test_shadow_eq();
      int val = 37;
      return std::randomize(this.val) with { this.val == val; } && (this.val == 37) && (val == 37);
    endfunction
    function bit test_shadow_both();
      int val = 0;
      return std::randomize(this.val, val) with { this.val == 10; val == 20; } &&
             (this.val == 10) && (val == 20);
    endfunction
    function bit test_shadow_foreach();
      int arr[2] = '{41, 42};
      return std::randomize(this.arr) with {
        foreach (this.arr[i]) this.arr[i] == arr[i];
      } && (this.arr[0] == 41) && (this.arr[1] == 42) && (arr[0] == 41) && (arr[1] == 42);
    endfunction
  endclass
  logic eq_ok = 0, both_ok = 0, fe_ok = 0;
  initial begin
    automatic Box b = new();
    eq_ok = b.test_shadow_eq();
    both_ok = b.test_shadow_both();
    fe_ok = b.test_shadow_foreach();
    $finish;
  end
endmodule
)sv";
  auto design = CompileString("mf7_shadow_std_rand.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 706});
  Kernel k(*design);
  k.SetConstraintSolver(solver.get());
  auto run = k.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, k, "eq_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, k, "both_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, k, "fe_ok"), 1u);
}


TEST(SvppCrvIeeeTest, ClassMemberAssocArrayConstraints) {
  constexpr std::string_view kSrc = R"sv(
    class AssocPkt;
      rand int aa[int];
      rand bit [7:0] saa[string];
      constraint c_aa {
        aa.size() == 3;
        foreach (aa[k]) aa[k] inside {[1:10]};
        aa[20] == 7;
      }
      constraint c_saa {
        saa.size() == 2;
        foreach (saa[s]) saa[s] inside {[8'h10:8'h20]};
      }
    endclass

    class KeyRelPkt;
      rand int m[int];
      constraint c_key {
        foreach (m[k]) m[k] == k + 5;
      }
    endclass

    module top;
      logic ok = 0;
      initial begin
        automatic AssocPkt p = new();
        automatic KeyRelPkt kp = new();
        p.aa[10] = 0;
        p.aa[20] = 0;
        p.aa[30] = 0;
        p.saa["alpha"] = 8'h00;
        p.saa["beta"]  = 8'h00;
        kp.m[10] = 0;
        kp.m[20] = 0;
        kp.m[30] = 0;
        if (p.randomize() && kp.randomize()) begin
          if (p.aa.size() == 3 &&
              p.aa[10] >= 1 && p.aa[10] <= 10 &&
              p.aa[20] == 7 &&
              p.aa[30] >= 1 && p.aa[30] <= 10 &&
              p.saa.size() == 2 &&
              p.saa["alpha"] >= 8'h10 && p.saa["alpha"] <= 8'h20 &&
              p.saa["beta"]  >= 8'h10 && p.saa["beta"]  <= 8'h20 &&
              kp.m[10] == 15 && kp.m[20] == 25 && kp.m[30] == 35) begin
            ok = 1;
          end
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("class_member_assoc_crv.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 701});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, StdRandomizeForLoopIteratorCaptures) {
  constexpr std::string_view kSrc = R"sv(
    module top;
      int arr[4] = '{11, 22, 33, 44};
      int x;
      int sum_arr = 0;
      int sum_iter = 0;
      logic ok = 0;
      initial begin
        for (int i = 0; i < 4; i++) begin
          assert(std::randomize(x) with { x == arr[i]; });
          sum_arr = sum_arr + x;
        end
        for (int i = 0; i < 4; i++) begin
          assert(std::randomize(x) with { x == i * 10 + 3; });
          sum_iter = sum_iter + x;
        end
        if (sum_arr == 110 && sum_iter == 72) begin
          ok = 1;
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("std_rand_for_loop_capture.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 702});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, MultiDimPackedArrayCrvIndexing) {
  constexpr std::string_view kSrc = R"sv(
    class PackedNd;
      rand logic [1:0][1:0][7:0] p;
      rand bit [1:0][1:0][1:0][3:0] q;
      constraint c3d {
        p[1][0] == 8'hA5;
        p[0][1] == 8'h3C;
        p[1][1][7:4] == 4'hD;
      }
      constraint c4d {
        q[1][0][1] == 4'h9;
        q[0][1][0][2] == 1'b1;
      }
    endclass

    module top;
      logic ok = 0;
      initial begin
        automatic PackedNd obj = new();
        if (obj.randomize()) begin
          if (obj.p[1][0] == 8'hA5 &&
              obj.p[0][1] == 8'h3C &&
              obj.p[1][1][7:4] == 4'hD &&
              obj.q[1][0][1] == 4'h9 &&
              obj.q[0][1][0][2] == 1'b1) begin
            ok = 1;
          end
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("multidim_packed_crv.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 703});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, PreRandomizeUpdatesArraySizeAndCapturedState) {
  constexpr std::string_view kSrc = R"sv(
    module top;
      int ext_limit = 1;
      logic ok = 0;

      class DynPreRand;
        rand int q[$];
        int bound = 1;
        function void pre_randomize();
          q.delete();
          for (int k = 0; k < 4; k++) q.push_back(0);
          bound = 10;
          ext_limit = 8;
        endfunction
        constraint c_vals {
          foreach (q[i]) q[i] inside {[1:bound]};
        }
      endclass

      initial begin
        automatic DynPreRand obj = new();
        if (obj.randomize() with { foreach (q[i]) q[i] <= ext_limit; }) begin
          if (obj.q.size() == 4 &&
              obj.q[0] >= 1 && obj.q[0] <= 8 &&
              obj.q[1] >= 1 && obj.q[1] <= 8 &&
              obj.q[2] >= 1 && obj.q[2] <= 8 &&
              obj.q[3] >= 1 && obj.q[3] <= 8) begin
            ok = 1;
          end
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("pre_rand_resize_and_capture.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 704});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, PreRandomizeFinishHaltsBeforeSolverAndPostRandomize) {
  constexpr std::string_view kSrc = R"sv(
    module top;
      logic pre_ran = 0;
      logic post_ran = 0;
      logic after_rand = 0;

      class HaltingPkt;
        rand int x;
        function void pre_randomize();
          pre_ran = 1;
          $finish;
        endfunction
        function void post_randomize();
          post_ran = 1;
        endfunction
        constraint c_x { x inside {[1:10]}; }
      endclass

      initial begin
        automatic HaltingPkt obj = new();
        void'(obj.randomize());
        after_rand = 1;
      end
    endmodule
  )sv";

  auto design = CompileString("pre_rand_finish_halt.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 705});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "pre_ran"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "post_ran"), 0u);
  EXPECT_EQ(ReadSig(*design, kernel, "after_rand"), 0u);
}

TEST(SvppCrvIeeeTest, AssocArrayWideUnsignedAnd64BitForeachKeys) {
  constexpr std::string_view kSrc = R"sv(
    class WideKeyPkt;
      rand longint uaa[int unsigned];
      rand longint laa[longint];
      constraint c_u {
        foreach (uaa[k]) uaa[k] == k;
      }
      constraint c_l {
        foreach (laa[k]) laa[k] == k + 64'sd1;
      }
    endclass

    module top;
      logic ok = 0;
      initial begin
        automatic WideKeyPkt p = new();
        p.uaa[32'h8000_0000] = 0;
        p.uaa[32'hFFFF_FFFE] = 0;
        p.laa[64'h0000_0002_0000_0001] = 0;
        p.laa[-64'sd5000000000] = 0;
        if (p.randomize()) begin
          if (p.uaa[32'h8000_0000] == 64'h0000_0000_8000_0000 &&
              p.uaa[32'hFFFF_FFFE] == 64'h0000_0000_FFFF_FFFE &&
              p.laa[64'h0000_0002_0000_0001] == 64'h0000_0002_0000_0002 &&
              p.laa[-64'sd5000000000] == -64'sd4999999999) begin
            ok = 1;
          end
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("assoc_wide_64bit_keys.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 706});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, AssocArrayNegativeKeyDoesNotAliasUnsignedDynamicIndex) {
  constexpr std::string_view kSrc = R"sv(
    class NegKeyPkt;
      rand int aa[int];
      rand int s_idx;
      rand int unsigned u_idx;
      rand int got_s;
      rand int got_u;
      constraint c_vals {
        aa[-1] == 42;
        aa[5] == 99;
      }
      constraint c_idx {
        s_idx == -1;
        u_idx == 32'hFFFF_FFFF;
        got_s == aa[s_idx];
        got_u == aa[u_idx];
      }
    endclass

    module top;
      logic ok = 0;
      initial begin
        automatic NegKeyPkt p = new();
        p.aa[-1] = 0;
        p.aa[5] = 0;
        if (p.randomize()) begin
          if (p.aa[-1] == 42 && p.aa[5] == 99 && p.got_s == 42 && p.got_u == 0) begin
            ok = 1;
          end
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("assoc_neg_key_no_unsigned_alias.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 707});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, AssocArraySparseReduceWithIndex) {
  constexpr std::string_view kSrc = R"sv(
    class ReduceKeyPkt;
      rand int aa[int];
      rand int idx_sum;
      rand int sel_val;
      constraint c_vals {
        aa[10] == 3;
        aa[20] == 7;
        aa[30] == 11;
      }
      constraint c_red {
        idx_sum == aa.sum(x) with (x.index);
        sel_val == aa.sum(x) with (x.index == 20 ? x : 0);
      }
    endclass

    module top;
      logic ok = 0;
      initial begin
        automatic ReduceKeyPkt p = new();
        p.aa[10] = 0;
        p.aa[20] = 0;
        p.aa[30] = 0;
        if (p.randomize()) begin
          if (p.idx_sum == 60 && p.sel_val == 7) begin
            ok = 1;
          end
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("assoc_sparse_reduce_with_index.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 708});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, WideRandc24And96BitNoDuplicateInCycle) {
  constexpr std::string_view kSrc = R"sv(
    class WideRandcPkt;
      randc bit [23:0] w24;
      randc bit [95:0] w96;
      randc bit [23:0] small24;
      randc bit [95:0] small96;

      constraint c_small24 {
        small24 inside {24'h100001, 24'h100002, 24'h100003};
      }
      constraint c_small96 {
        small96 inside {
          96'hAAAA_BBBB_CCCC_DDDD_EEEE_0001,
          96'hAAAA_BBBB_CCCC_DDDD_EEEE_0002,
          96'hAAAA_BBBB_CCCC_DDDD_EEEE_0003
        };
      }
    endclass

    module top;
      logic [31:0] w24_distinct_ok = 0;
      logic [31:0] w96_distinct_ok = 0;
      logic [31:0] small24_cycles_ok = 0;
      logic [31:0] small96_cycles_ok = 0;

      initial begin
        automatic WideRandcPkt p = new();
        bit [23:0] seen24[6];
        bit [95:0] seen96[6];
        automatic bit [2:0] s24_c1 = 3'b000;
        automatic bit [2:0] s24_c2 = 3'b000;
        automatic bit [2:0] s96_c1 = 3'b000;
        automatic bit [2:0] s96_c2 = 3'b000;
        automatic bit all_ok = 1'b1;

        for (int i = 0; i < 6; i++) begin
          if (!p.randomize()) begin
            all_ok = 1'b0;
          end else begin
            seen24[i] = p.w24;
            seen96[i] = p.w96;
            if (i < 3) begin
              if (p.small24 == 24'h100001) s24_c1[0] = 1'b1;
              else if (p.small24 == 24'h100002) s24_c1[1] = 1'b1;
              else if (p.small24 == 24'h100003) s24_c1[2] = 1'b1;
              if (p.small96 == 96'hAAAA_BBBB_CCCC_DDDD_EEEE_0001) s96_c1[0] = 1'b1;
              else if (p.small96 == 96'hAAAA_BBBB_CCCC_DDDD_EEEE_0002) s96_c1[1] = 1'b1;
              else if (p.small96 == 96'hAAAA_BBBB_CCCC_DDDD_EEEE_0003) s96_c1[2] = 1'b1;
            end else begin
              if (p.small24 == 24'h100001) s24_c2[0] = 1'b1;
              else if (p.small24 == 24'h100002) s24_c2[1] = 1'b1;
              else if (p.small24 == 24'h100003) s24_c2[2] = 1'b1;
              if (p.small96 == 96'hAAAA_BBBB_CCCC_DDDD_EEEE_0001) s96_c2[0] = 1'b1;
              else if (p.small96 == 96'hAAAA_BBBB_CCCC_DDDD_EEEE_0002) s96_c2[1] = 1'b1;
              else if (p.small96 == 96'hAAAA_BBBB_CCCC_DDDD_EEEE_0003) s96_c2[2] = 1'b1;
            end
          end
        end

        if (all_ok) begin
          automatic bit d24 = 1'b1;
          automatic bit d96 = 1'b1;
          for (int i = 0; i < 6; i++) begin
            for (int j = i + 1; j < 6; j++) begin
              if (seen24[i] == seen24[j]) d24 = 1'b0;
              if (seen96[i] == seen96[j]) d96 = 1'b0;
            end
          end
          w24_distinct_ok = d24 ? 1 : 0;
          w96_distinct_ok = d96 ? 1 : 0;
          small24_cycles_ok = (s24_c1 == 3'b111 && s24_c2 == 3'b111) ? 1 : 0;
          small96_cycles_ok = (s96_c1 == 3'b111 && s96_c2 == 3'b111) ? 1 : 0;
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("wide_randc_24_96.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 901});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "w24_distinct_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "w96_distinct_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "small24_cycles_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "small96_cycles_ok"), 1u);
}

TEST(SvppCrvIeeeTest, LargeAndVariableSizeUniqueFastSolve) {
  constexpr std::string_view kSrc = R"sv(
    class BigUniqueFixed;
      rand bit [15:0] arr[2048];
      constraint c_u { unique { arr }; }
    endclass

    class VarSizeUnique;
      rand bit [15:0] d[];
      constraint c_sz { d.size() inside {[4:16]}; }
      constraint c_u { unique { d }; }
    endclass

    class NarrowDynUnique;
      rand bit [2:0] nd[];
      constraint c_sz { nd.size() inside {[4:16]}; }
      constraint c_u { unique { nd }; }
    endclass

    module top;
      logic [31:0] fixed_ok = 0;
      logic [31:0] dyn_ok = 0;
      logic [31:0] narrow_dyn_ok = 0;

      initial begin
        automatic BigUniqueFixed bf = new();
        automatic VarSizeUnique vu = new();
        automatic NarrowDynUnique nu = new();
        bit seen[int];
        automatic bit ok_f = 1'b1;
        automatic bit ok_d = 1'b1;
        automatic bit ok_n = 1'b1;

        if (!bf.randomize()) begin
          ok_f = 1'b0;
        end else begin
          for (int i = 0; i < 2048; i++) begin
            automatic int v = bf.arr[i];
            if (seen.exists(v)) begin
              ok_f = 1'b0;
            end
            seen[v] = 1'b1;
          end
        end

        for (int iter = 0; iter < 6; iter++) begin
          if (!vu.randomize() || vu.d.size() < 4 || vu.d.size() > 16) begin
            ok_d = 1'b0;
          end else begin
            for (int i = 0; i < vu.d.size(); i++) begin
              for (int j = i + 1; j < vu.d.size(); j++) begin
                if (vu.d[i] == vu.d[j]) ok_d = 1'b0;
              end
            end
          end
        end

        for (int iter = 0; iter < 4; iter++) begin
          if (!nu.randomize() || nu.nd.size() < 4 || nu.nd.size() > 8) begin
            ok_n = 1'b0;
          end else begin
            for (int i = 0; i < nu.nd.size(); i++) begin
              for (int j = i + 1; j < nu.nd.size(); j++) begin
                if (nu.nd[i] == nu.nd[j]) ok_n = 1'b0;
              end
            end
          end
        end

        fixed_ok = ok_f ? 1 : 0;
        dyn_ok = ok_d ? 1 : 0;
        narrow_dyn_ok = ok_n ? 1 : 0;
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("large_and_var_unique.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 902});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  const auto t0 = std::chrono::steady_clock::now();
  auto run = kernel.Run();
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "fixed_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "dyn_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "narrow_dyn_ok"), 1u);
  EXPECT_LT(elapsed_ms, 2000);
}

TEST(SvppCrvIeeeTest, LargeConfigConstFoldAndScopedDynArrayCap) {
  constexpr std::string_view kSrc = R"sv(
    class LargeCfg;
      rand bit [31:0] addr;
      rand bit [15:0] f0, f1, f2, f3, f4, f5, f6, f7, f8, f9;
      rand bit [15:0] f10, f11, f12, f13, f14, f15, f16, f17, f18, f19;
      rand bit [7:0] d[];

      localparam bit [31:0] kBase = 32'h0001_0000;
      localparam bit [31:0] kLimit = 32'h1000_0000;
      localparam bit [15:0] kTag = 16'h0100;
      localparam bit [31:0] kPattern = 32'h1234_5678;

      constraint c_addr {
        addr >= (kBase + 32'h0000_0100);
        addr < kLimit;
      }
      constraint c_fold {
        f0 == (kTag + 16'h0010);
        f1 == (kTag + 16'h0020);
        f2 == (1'b1 ? (16'h0030 + 16'h0003) : 16'hFFFF);
        f3 == (1'b0 ? 16'hFFFF : (16'h0040 | 16'h0004));
        f4 == 16'(kPattern[15:0]);
        f5 == 16'(32'h0000_00AA);
        f6 inside {[16'h0010 : (16'h0010 + 16'h00F0)]};
        f7 inside {[16'h0020 : (16'h0020 * 16'h0004)]};
        f8 >= (16'h0100 >> 2);
        f9 <= (16'h0001 << 8);
        f10 < 16'h1000;
        f11 < 16'h1000;
        f12 < 16'h1000;
        f13 < 16'h1000;
        f14 < 16'h1000;
        f15 < 16'h1000;
        f16 < 16'h1000;
        f17 < 16'h1000;
        f18 < 16'h1000;
        f19 < 16'h1000;
      }
      constraint c_dyn {
        d.size() inside {[1:8]};
        foreach (d[i]) d[i] inside {[8'd10 : 8'd200]};
      }
    endclass

    module top;
      logic [31:0] ok = 0;

      initial begin
        automatic LargeCfg cfg = new();
        automatic bit all_ok = 1'b1;
        for (int iter = 0; iter < 10; iter++) begin
          if (!cfg.randomize()) begin
            all_ok = 1'b0;
          end else begin
            if (cfg.addr < 32'h0001_0100 || cfg.addr >= 32'h1000_0000) all_ok = 1'b0;
            if (cfg.f0 != 16'h0110 || cfg.f1 != 16'h0120) all_ok = 1'b0;
            if (cfg.f2 != 16'h0033 || cfg.f3 != 16'h0044) all_ok = 1'b0;
            if (cfg.f4 != 16'h5678 || cfg.f5 != 16'h00AA) all_ok = 1'b0;
            if (cfg.f6 < 16'h0010 || cfg.f6 > 16'h0100) all_ok = 1'b0;
            if (cfg.f7 < 16'h0020 || cfg.f7 > 16'h0080) all_ok = 1'b0;
            if (cfg.f8 < 16'h0040 || cfg.f9 > 16'h0100) all_ok = 1'b0;
            if (cfg.d.size() < 1 || cfg.d.size() > 8) all_ok = 1'b0;
            for (int i = 0; i < cfg.d.size(); i++) begin
              if (cfg.d[i] < 8'd10 || cfg.d[i] > 8'd200) all_ok = 1'b0;
            end
          end
        end
        ok = all_ok ? 1 : 0;
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("large_cfg_const_fold.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 903});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  const auto t0 = std::chrono::steady_clock::now();
  auto run = kernel.Run();
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
  EXPECT_LT(elapsed_ms, 500);
}

TEST(SvppCrvIeeeTest, Unsigned64BitDistBounds) {
  constexpr std::string_view kSrc = R"sv(
    class U64DistPkt;
      rand bit [63:0] x;
      constraint c_dist {
        x dist {
          [64'h8000_0000_0000_0000 : 64'h8000_0000_0000_000F] :/ 1,
          64'hFFFF_FFFF_FFFF_FFFF := 1
        };
      }
    endclass

    module top;
      logic [31:0] bounds_ok = 0;
      logic [31:0] both_buckets_hit = 0;

      initial begin
        automatic U64DistPkt p = new();
        automatic bit all_ok = 1'b1;
        automatic int range_hits = 0;
        automatic int max_hits = 0;

        for (int i = 0; i < 64; i++) begin
          if (!p.randomize()) begin
            all_ok = 1'b0;
          end else if (p.x >= 64'h8000_0000_0000_0000 && p.x <= 64'h8000_0000_0000_000F) begin
            range_hits = range_hits + 1;
          end else if (p.x == 64'hFFFF_FFFF_FFFF_FFFF) begin
            max_hits = max_hits + 1;
          end else begin
            all_ok = 1'b0;
          end
        end

        bounds_ok = all_ok ? 1 : 0;
        both_buckets_hit = (range_hits > 0 && max_hits > 0) ? 1 : 0;
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("u64_dist_bounds.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 904});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "bounds_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "both_buckets_hit"), 1u);
}

TEST(SvppCrvIeeeTest, FastUniqueMixedSignShadowIterAndReversedRange) {
  constexpr std::string_view kSrc = R"sv(
    class MixedSignUnique;
      rand byte signed arr[64];
      constraint c_u { unique { arr }; }
      constraint c_b { foreach (arr[i]) arr[i] < 8'd10; }
    endclass

    class MixedSignUniqueSat;
      rand byte signed arr[32];
      constraint c_u { unique { arr }; }
      constraint c_b { foreach (arr[i]) arr[i] >= 8'd200; }
    endclass

    class ShadowIterUnique;
      int i;
      rand bit [15:0] arr[32];
      function new();
        i = 65530;
      endfunction
      constraint c_u { unique { arr }; }
      constraint c_b { foreach (arr[i]) arr[i] > i; }
    endclass

    class ReversedRangeUnique;
      rand bit [15:0] arr[64];
      constraint c_u { unique { arr }; }
      constraint c_b { foreach (arr[i]) arr[i] inside {[200:10]}; }
    endclass

    module top;
      logic [31:0] mixed_unsat_ok = 0;
      logic [31:0] mixed_sat_ok = 0;
      logic [31:0] shadow_iter_ok = 0;
      logic [31:0] reversed_unsat_ok = 0;

      initial begin
        automatic MixedSignUnique ms = new();
        automatic MixedSignUniqueSat mss = new();
        automatic ShadowIterUnique si = new();
        automatic ReversedRangeUnique rr = new();

        if (!ms.randomize()) begin
          mixed_unsat_ok = 1;
        end

        if (mss.randomize()) begin
          automatic bit ok = 1'b1;
          for (int k = 0; k < 32; k++) begin
            // Signed byte values with unsigned 8-bit representation >= 200 are [-56 .. -1].
            if (mss.arr[k] > -1 || mss.arr[k] < -56) ok = 1'b0;
            for (int j = k + 1; j < 32; j++) begin
              if (mss.arr[k] == mss.arr[j]) ok = 1'b0;
            end
          end
          mixed_sat_ok = ok ? 1 : 0;
        end

        if (si.randomize()) begin
          automatic bit ok = 1'b1;
          for (int k = 0; k < 32; k++) begin
            if (si.arr[k] <= k) ok = 1'b0;
            for (int j = k + 1; j < 32; j++) begin
              if (si.arr[k] == si.arr[j]) ok = 1'b0;
            end
          end
          shadow_iter_ok = ok ? 1 : 0;
        end

        if (!rr.randomize()) begin
          reversed_unsat_ok = 1;
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("fast_unique_soundness.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 911});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "mixed_unsat_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "mixed_sat_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "shadow_iter_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "reversed_unsat_ok"), 1u);
}

TEST(SvppCrvIeeeTest, ScopedDynArrayCapTransitiveSizeCoupling) {
  constexpr std::string_view kSrc = R"sv(
    class CoupledDynSizes;
      rand bit [7:0] a[];
      rand bit [7:0] b[];
      rand bit [31:0] addr;
      constraint c_sz {
        a.size() == b.size();
        b.size() == 300;
      }
      constraint c_addr {
        addr < 32'h1000_0000;
      }
    endclass

    module top;
      logic [31:0] ok = 0;

      initial begin
        automatic CoupledDynSizes p = new();
        if (p.randomize() && p.a.size() == 300 && p.b.size() == 300 &&
            p.addr < 32'h1000_0000) begin
          ok = 1;
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("scoped_dyn_cap_transitive.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 912});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, Unsigned64BitDistHighWeightAndNegSignedStateBound) {
  constexpr std::string_view kSrc = R"sv(
    class HighWeightDistPkt;
      rand bit [63:0] x;
      constraint c_w {
        x dist {
          [64'h8000_0000_0000_0000 : 64'h8000_0000_0000_0003] :/ 64'h8000_0000_0000_0000,
          64'hFFFF_FFFF_FFFF_FFFF := 64'h8000_0000_0000_0000
        };
      }
    endclass

    class NegSignedBoundU64Pkt;
      byte signed neg8;
      rand bit [63:0] u64;
      function new();
        neg8 = -5;
      endfunction
      constraint c_u64 {
        u64 dist { neg8 := 1 };
      }
    endclass

    class NegSignedRangeU8Unsat;
      int neg32;
      rand bit [7:0] u8;
      function new();
        neg32 = -5;
      endfunction
      constraint c_u8 {
        u8 dist { [neg32 : 10] := 1 };
      }
    endclass

    class NegSignedPointSkipU8;
      int neg32;
      rand bit [7:0] u8;
      function new();
        neg32 = -5;
      endfunction
      constraint c_u8 {
        u8 dist { neg32 := 1, 8'd7 := 1 };
      }
    endclass

    module top;
      logic [31:0] high_weight_ok = 0;
      logic [31:0] neg8_zext_ok = 0;
      logic [31:0] neg32_unsat_ok = 0;
      logic [31:0] neg32_skip_ok = 0;

      initial begin
        automatic HighWeightDistPkt hw = new();
        automatic NegSignedBoundU64Pkt n8 = new();
        automatic NegSignedRangeU8Unsat nu = new();
        automatic NegSignedPointSkipU8 ns = new();
        automatic bit ok_w = 1'b1;
        automatic int r_hits = 0;
        automatic int m_hits = 0;

        for (int i = 0; i < 32; i++) begin
          if (!hw.randomize()) begin
            ok_w = 1'b0;
          end else if (hw.x >= 64'h8000_0000_0000_0000 && hw.x <= 64'h8000_0000_0000_0003) begin
            r_hits = r_hits + 1;
          end else if (hw.x == 64'hFFFF_FFFF_FFFF_FFFF) begin
            m_hits = m_hits + 1;
          end else begin
            ok_w = 1'b0;
          end
        end
        high_weight_ok = (ok_w && r_hits > 0 && m_hits > 0) ? 1 : 0;

        if (n8.randomize() && n8.u64 == 64'd251) begin
          neg8_zext_ok = 1;
        end
        if (!nu.randomize()) begin
          neg32_unsat_ok = 1;
        end
        if (ns.randomize() && ns.u8 == 8'd7) begin
          neg32_skip_ok = 1;
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("u64_dist_high_weight_neg_state.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 913});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "high_weight_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "neg8_zext_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "neg32_unsat_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "neg32_skip_ok"), 1u);
}

TEST(SvppCrvIeeeTest, WideRandcMultiFieldStaggeredCycles223) {
  constexpr std::string_view kSrc = R"sv(
    class StaggeredWideRandc;
      randc bit [23:0] a;
      randc bit [23:0] b;
      randc bit [23:0] c;
      randc bit [1:0] n2;

      constraint c_dom {
        a inside {24'h100001, 24'h100002};
        b inside {24'h200001, 24'h200002};
        c inside {24'h300001, 24'h300002, 24'h300003};
        n2 inside {2'd1, 2'd2};
      }
    endclass

    module top;
      logic [31:0] ab_cycles_ok = 0;
      logic [31:0] c_cycles_ok = 0;
      logic [31:0] n2_cycles_ok = 0;

      initial begin
        automatic StaggeredWideRandc p = new();
        automatic bit [1:0] a_c1 = 2'b00;
        automatic bit [1:0] a_c2 = 2'b00;
        automatic bit [1:0] b_c1 = 2'b00;
        automatic bit [1:0] b_c2 = 2'b00;
        automatic bit [2:0] c_c1 = 3'b000;
        automatic bit [2:0] c_c2 = 3'b000;
        automatic bit [1:0] n_c1 = 2'b00;
        automatic bit [1:0] n_c2 = 2'b00;
        automatic bit all_ok = 1'b1;

        for (int i = 0; i < 6; i++) begin
          if (!p.randomize()) begin
            all_ok = 1'b0;
          end else begin
            if (i < 2) begin
              if (p.a == 24'h100001) a_c1[0] = 1'b1;
              else if (p.a == 24'h100002) a_c1[1] = 1'b1;
              if (p.b == 24'h200001) b_c1[0] = 1'b1;
              else if (p.b == 24'h200002) b_c1[1] = 1'b1;
              if (p.n2 == 2'd1) n_c1[0] = 1'b1;
              else if (p.n2 == 2'd2) n_c1[1] = 1'b1;
            end else if (i < 4) begin
              if (p.a == 24'h100001) a_c2[0] = 1'b1;
              else if (p.a == 24'h100002) a_c2[1] = 1'b1;
              if (p.b == 24'h200001) b_c2[0] = 1'b1;
              else if (p.b == 24'h200002) b_c2[1] = 1'b1;
              if (p.n2 == 2'd1) n_c2[0] = 1'b1;
              else if (p.n2 == 2'd2) n_c2[1] = 1'b1;
            end
            if (i < 3) begin
              if (p.c == 24'h300001) c_c1[0] = 1'b1;
              else if (p.c == 24'h300002) c_c1[1] = 1'b1;
              else if (p.c == 24'h300003) c_c1[2] = 1'b1;
            end else begin
              if (p.c == 24'h300001) c_c2[0] = 1'b1;
              else if (p.c == 24'h300002) c_c2[1] = 1'b1;
              else if (p.c == 24'h300003) c_c2[2] = 1'b1;
            end
          end
        end

        ab_cycles_ok = (all_ok && a_c1 == 2'b11 && a_c2 == 2'b11 &&
                        b_c1 == 2'b11 && b_c2 == 2'b11) ? 1 : 0;
        c_cycles_ok = (all_ok && c_c1 == 3'b111 && c_c2 == 3'b111) ? 1 : 0;
        n2_cycles_ok = (all_ok && n_c1 == 2'b11 && n_c2 == 2'b11) ? 1 : 0;
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("wide_randc_staggered_223.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 914});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "ab_cycles_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "c_cycles_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "n2_cycles_ok"), 1u);
}

TEST(SvppCrvIeeeTest, UnsignedDistSignedRelationalTernaryAndWideningCast) {
  constexpr std::string_view kSrc = R"sv(
    class SignedSubexprInUnsignedDist;
      byte signed neg8;
      rand bit [63:0] u_tern_lt;
      rand bit [15:0] u_tern_eq;
      rand bit [63:0] u_cast;
      rand bit [63:0] u_wt;

      function new();
        neg8 = -5;
      endfunction

      constraint c_dist {
        u_tern_lt dist { ((neg8 < 0) ? 64'h8000_0000_0000_0000 : 64'd0) := 1 };
        u_tern_eq dist { ((neg8 == -5) ? 16'd100 : 16'd200) := 1 };
        u_cast dist { 16'(neg8) := 1 };
        u_wt dist {
          64'h8000_0000_0000_0001 := ((neg8 < 0) ? 64'h8000_0000_0000_0000 : 64'd0),
          64'd42 := ((neg8 == -5) ? 64'd0 : 64'd1)
        };
      }
    endclass

    module top;
      logic [31:0] ok = 0;

      initial begin
        automatic SignedSubexprInUnsignedDist p = new();
        if (p.randomize() &&
            p.u_tern_lt == 64'h8000_0000_0000_0000 &&
            p.u_tern_eq == 16'd100 &&
            p.u_cast == 64'h0000_0000_0000_FFFB &&
            p.u_wt == 64'h8000_0000_0000_0001) begin
          ok = 1;
        end
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("u64_dist_signed_subexpr_cast.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 915});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "ok"), 1u);
}

TEST(SvppCrvIeeeTest, NonRandStringComparisonInRandomizeWith) {
  constexpr std::string_view kSrc = R"sv(
class Cfg;
  string tag;
  function new(string t); tag = t; endfunction
endclass

class InstrItem;
  localparam string K_CONST = "vfr";
  string mode;
  rand bit [7:0] x;
  rand bit [7:0] y;
  rand bit [7:0] z;
  rand bit [7:0] w;
  constraint c_const_str {
    (K_CONST == "vfr") -> w == 8'd77;
  }
endclass

module top;
  logic [31:0] ok_match = 0;
  logic [31:0] ok_nomatch = 0;
  logic [31:0] ok_two_vars = 0;
  logic [31:0] ok_target_and_member = 0;

  string mod_names[2];

  initial begin
    automatic InstrItem it = new();
    automatic Cfg cfg = new("vfr");
    automatic string k = "vfr";
    automatic string s1 = $sformatf("%s_%0d", "vfr", 1);
    automatic string s2 = {"vfr", "_1"};
    automatic string s3 = "other_1";
    automatic int idx = 0;

    mod_names[0] = "vfr";
    mod_names[1] = "off";

    // 1. Implication, if/else, ternary, !=, ===, !== when k == "vfr"
    if (it.randomize() with {
          (k == "vfr") -> x inside {[10:20]};
          !(k == "vfr") -> x inside {[50:60]};
          if (k == "vfr") y == 8'd5; else y == 8'd9;
          z == ((k == "vfr") ? 8'd1 : 8'd2);
          (k != "off") -> w == 8'd77;
        }) begin
      if (it.x >= 10 && it.x <= 20 && it.y == 5 && it.z == 1 && it.w == 77) begin
        ok_match = 1;
      end
    end

    // 2. Same constraints when k == "off"
    k = "off";
    if (it.randomize() with {
          (k == "vfr") -> x inside {[10:20]};
          (k != "vfr") -> x inside {[50:60]};
          if (k === "vfr") y == 8'd5; else y == 8'd9;
          z == ((k !== "off") ? 8'd1 : 8'd2);
        }) begin
      if (it.x >= 50 && it.x <= 60 && it.y == 9 && it.z == 2) begin
        ok_nomatch = 1;
      end
    end

    // 3. Comparing two distinct heap string variables by value (s1 == s2, s1 != s3)
    if (it.randomize() with {
          (s1 == s2) -> x == 8'd33;
          (s1 != s3) -> y == 8'd44;
          if (s1 == s3) z == 8'd99; else z == 8'd55;
        }) begin
      if (it.x == 33 && it.y == 44 && it.z == 55) begin
        ok_two_vars = 1;
      end
    end

    // 4. Target non-rand string field, local:: prefix, class member string, indexed string array
    it.mode = "vfr";
    k = "vfr";
    if (it.randomize() with {
          (mode == "vfr") -> x == 8'd17;
          (local::k == "vfr") -> y == 8'd18;
          (cfg.tag == "vfr" && mod_names[idx] == "vfr") -> z == 8'd19;
        }) begin
      if (it.x == 17 && it.y == 18 && it.z == 19) begin
        ok_target_and_member = 1;
      end
    end

    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_nonrand_str_cmp.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 921});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "ok_match"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_nomatch"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_two_vars"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_target_and_member"), 1u);
}

TEST(SvppCrvIeeeTest, NonRandStringComparisonRejectsRandAndSideEffects) {
  // 1. Rand-indexed string comparison must NOT be unsafely captured as a constant at entry.
  constexpr std::string_view kRandIdxSrc = R"sv(
class Tx;
  rand bit [1:0] ridx;
  rand bit [7:0] x;
endclass
module top;
  string names[4];
  initial begin
    automatic Tx t = new();
    void'(t.randomize() with { (names[ridx] == "vfr") -> x == 8'd5; });
  end
endmodule
)sv";
  auto bad_rand = CompileString("crv_str_cmp_rand_idx.sv", std::string(kRandIdxSrc), CrvOpts());
  EXPECT_FALSE(bad_rand.has_value());

  // 2. Side-effectful call inside string comparison must NOT be captured as side-effect-free.
  constexpr std::string_view kSideEffSrc = R"sv(
class Tx;
  rand bit [7:0] x;
endclass
module top;
  int calls = 0;
  function string bump_and_get();
    calls++;
    return "vfr";
  endfunction
  initial begin
    automatic Tx t = new();
    void'(t.randomize() with { (bump_and_get() == "vfr") -> x == 8'd5; });
  end
endmodule
)sv";
  auto bad_call = CompileString("crv_str_cmp_side_effect.sv", std::string(kSideEffSrc), CrvOpts());
  EXPECT_FALSE(bad_call.has_value());

  // 3. local::names[rand_idx] == "b" must NOT bypass non-rand check via HasLocalRootExpr.
  constexpr std::string_view kLocalBaseRandIdxSrc = R"sv(
class Tx;
  rand bit [1:0] rand_idx;
  rand bit [7:0] x;
endclass
module top;
  string names[4];
  initial begin
    automatic Tx t = new();
    names[0] = "a"; names[1] = "b";
    void'(t.randomize() with { (local::names[rand_idx] == "b") -> x == 8'd5; });
  end
endmodule
)sv";
  auto bad_local_rand =
      CompileString("crv_str_cmp_local_rand_idx.sv", std::string(kLocalBaseRandIdxSrc), CrvOpts());
  EXPECT_FALSE(bad_local_rand.has_value());

  // 4. Class user method `obj.name()` with side effects must NOT be treated as pure enum `.name()`.
  constexpr std::string_view kUserNameMethodSrc = R"sv(
class BadObj;
  int side_effect = 0;
  function string name();
    side_effect++;
    return "ok";
  endfunction
endclass
class Tx;
  rand bit [7:0] x;
endclass
module top;
  initial begin
    automatic BadObj obj = new();
    automatic Tx t = new();
    void'(t.randomize() with { (obj.name() == "ok") -> x == 8'd1; });
  end
endmodule
)sv";
  auto bad_user_name =
      CompileString("crv_str_cmp_user_name.sv", std::string(kUserNameMethodSrc), CrvOpts());
  EXPECT_FALSE(bad_user_name.has_value());

  // 5. Same negative check when compared against a string variable (not just a string literal).
  constexpr std::string_view kUserNameVarCmpSrc = R"sv(
class BadObj;
  int side_effect = 0;
  function string name();
    side_effect++;
    return "ok";
  endfunction
endclass
class Tx;
  rand bit [7:0] x;
endclass
module top;
  initial begin
    automatic BadObj obj = new();
    automatic Tx t = new();
    automatic string expected = "ok";
    void'(t.randomize() with { (obj.name() == expected) -> x == 8'd1; });
  end
endmodule
)sv";
  auto bad_user_name_var =
      CompileString("crv_str_cmp_user_name_var.sv", std::string(kUserNameVarCmpSrc), CrvOpts());
  EXPECT_FALSE(bad_user_name_var.has_value());
}

TEST(SvppCrvIeeeTest, NonRandStringComparisonTargetRewriteAndScoping) {
  constexpr std::string_view kSrc = R"sv(
typedef enum logic [1:0] { ST_IDLE = 0, ST_RUN = 1 } state_e;

class Entry;
  string tag;
  function new(string t);
    tag = t;
  endfunction
endclass

class C;
  string mode;
  static string s_mode = "fast";
  int sel;
  state_e st = ST_RUN;
  rand bit [7:0] x;
  rand bit [7:0] y;

  function bit check_same_class_other(C other);
    this.mode = "slow";
    other.mode = "fast";
    if (!other.randomize() with {
          (mode == "fast") -> x == 8'd41;
          (mode == "slow") -> x == 8'd99;
          (this.mode == "fast") -> y == 8'd42;
        }) return 0;
    return (other.x == 8'd41 && other.y == 8'd42);
  endfunction

  function bit check_local_shadow();
    automatic string mode = "slow";
    automatic string s_mode = "other";
    this.mode = "fast";
    if (!this.randomize() with {
          (mode == local::mode) -> x == 8'd99;
          (mode != local::mode) -> x == 8'd51;
          (s_mode != local::s_mode) -> y == 8'd52;
        }) return 0;
    if (this.x != 8'd51 || this.y != 8'd52) return 0;
    // Also verify bare randomize() with local shadowing.
    if (!randomize() with {
          (mode != local::mode) -> x == 8'd61;
          (st.name() == "ST_RUN") -> y == 8'd62;
        }) return 0;
    return (this.x == 8'd61 && this.y == 8'd62);
  endfunction
endclass

module top;
  logic ok_other = 0;
  logic ok_shadow = 0;
  logic ok_static = 0;
  logic ok_local_idx = 0;
  string names[3];
  Entry entries[2];

  initial begin
    automatic C a = new();
    automatic C b = new();
    ok_other = a.check_same_class_other(b);
    ok_shadow = a.check_local_shadow();

    // Bare target-class static string field from outside the class.
    if (a.randomize() with { (s_mode == "fast") -> x == 8'd73; }) begin
      if (a.x == 8'd73) ok_static = 1;
    end

    // local::names[non_rand_target_field] and local::entries[non_rand_target_field].tag
    names[0] = "a";
    names[1] = "b";
    names[2] = "c";
    entries[0] = new("zero");
    entries[1] = new("one");
    a.sel = 1;
    if (a.randomize() with {
          (local::names[sel] == "b") -> x == 8'd84;
          (local::entries[sel].tag == "one") -> y == 8'd85;
        }) begin
      if (a.x == 8'd84 && a.y == 8'd85) ok_local_idx = 1;
    end

    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_str_cmp_scoping.sv", std::string(kSrc), CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 922});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "ok_other"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_shadow"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_static"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_local_idx"), 1u);
}

}  // namespace
