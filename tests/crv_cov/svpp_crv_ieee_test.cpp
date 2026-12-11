// =============================================================================
// tests/crv_cov/svpp_crv_ieee_test.cpp — IEEE 1800-2023 §18 CRV Compliance Tests
// =============================================================================

#include <gtest/gtest.h>

#include <cstdint>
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

}  // namespace
