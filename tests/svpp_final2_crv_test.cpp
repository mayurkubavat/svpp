// =============================================================================
// svpp_final2_crv_test.cpp — End-to-End Regressions for Final 2 UVM/CRV Fixes:
//   1. `std::randomize(...)` with dynamic arrays, fixed arrays (including
//      non-zero/descending bounds), queues, packed-struct arrays, nested
//      `foreach`, array query sysfuncs, and pre-solve element snapshots.
//   2. Runtime-bounded `for` loops in pure CRV functions (`ir::CLoopFoldExpr`):
//      early-return quantifiers, template-cache safety on state mutation,
//      first-match `reverse_fold`, single-accumulator reductions, dynamic-array
//      `.size()` loop bounds, non-zero LSB vectors, and step-0 / max-iter guards.
// =============================================================================

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using namespace svpp;

std::string CollectDiags(const frontend::CompileResult& compiled) {
  std::string out;
  for (const auto& d : compiled.diagnostics.Diagnostics()) {
    out += d.message + "\n";
  }
  return out;
}

[[maybe_unused]] std::string RunSv(std::string_view sv, const char* filename,
                                   bool enable_crv = true) {
  frontend::CompileOptions copts;
  copts.features.enable_crv = enable_crv;
  auto compiled = frontend::CompileStringWithDiagnostics(filename, std::string(sv), copts);
  if (compiled.diagnostics.HasErrors()) {
    ADD_FAILURE() << "Compile failed for " << filename << ":\n" << CollectDiags(compiled);
    return {};
  }
  if (!compiled.design.has_value()) {
    ADD_FAILURE() << "Missing design for " << filename;
    return {};
  }
  sim::Kernel kernel(*compiled.design);
#ifdef SVPP_HAS_CRAVE
  std::unique_ptr<sim::ConstraintSolver> solver;
  if (enable_crv) {
    solver = crave_adapter::CreateCraveSolver();
    kernel.SetConstraintSolver(solver.get());
  }
#endif
  auto res = kernel.Run();
  if (!res.has_value()) {
    ADD_FAILURE() << "Sim failed for " << filename << ": " << res.error().message;
    return {};
  }
  return res->stdout_text;
}

[[maybe_unused]] std::string RunSvExpectError(std::string_view sv, const char* filename) {
  frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto compiled = frontend::CompileStringWithDiagnostics(filename, std::string(sv), copts);
  if (compiled.diagnostics.HasErrors() || !compiled.design.has_value()) {
    return "COMPILE_ERR:" + CollectDiags(compiled);
  }
  sim::Kernel kernel(*compiled.design);
#ifdef SVPP_HAS_CRAVE
  auto solver = crave_adapter::CreateCraveSolver();
  kernel.SetConstraintSolver(solver.get());
#endif
  auto res = kernel.Run();
  if (res.has_value()) {
    return "UNEXPECTED_OK:" + res->stdout_text;
  }
  return res.error().message;
}

#ifdef SVPP_HAS_CRAVE

// =============================================================================
// Fix 1: `std::randomize(...)` with Dynamic/Fixed/Queue & Packed-Struct Arrays
// =============================================================================

TEST(Final2CrvTest, StdRandomizePackedStructDynArrayNestedForeach) {
  constexpr std::string_view kSv = R"(
module top;
  typedef struct packed {
    bit [3:0] tag;
    bit [3:0] die_z;
  } node_t;

  initial begin
    automatic node_t nd[];
    automatic bit [3:0] dm;
    automatic int fail = 0;
    for (int iter = 0; iter < 10; iter++) begin
      automatic int ok;
      ok = std::randomize(nd, dm) with {
        dm inside {[4'h1:4'hE]};
        nd.size() inside {[3:8]};
        $size(nd) >= 3;
        $bits(nd) == nd.size() * 8;
        foreach (nd[i]) {
          nd[i].tag == dm;
          foreach (nd[j]) {
            (j >= i) || (nd[i].die_z != nd[j].die_z);
          }
        }
      };
      if (ok != 1) fail++;
      if (nd.size() < 3 || nd.size() > 8) fail++;
      for (int i = 0; i < nd.size(); i++) begin
        if (nd[i].tag != dm) fail++;
        for (int j = 0; j < i; j++) begin
          if (nd[i].die_z == nd[j].die_z) fail++;
        end
      end
    end
    $display("STRUCT_DYN fail=%0d", fail);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "std_rand_struct_dyn.sv"), "STRUCT_DYN fail=0\n");
}

TEST(Final2CrvTest, StdRandomizeScalarDynFixedQueueAndSnapshot) {
  constexpr std::string_view kSv = R"(
class Holder;
  bit [7:0] carr[];
  function int run_test();
    int ok;
    ok = std::randomize(carr) with {
      carr.size() == 4;
      foreach (carr[i]) carr[i] inside {[8'd30:8'd40]};
    };
    if (ok != 1 || carr.size() != 4) return 1;
    for (int i = 0; i < 4; i++) begin
      if (carr[i] < 8'd30 || carr[i] > 8'd40) return 2;
    end
    return 0;
  endfunction
endclass

module top;
  bit [7:0] mod_fixed[4];
  bit [7:0] mod_asc[1:4];
  bit [7:0] mod_desc[3:0];

  initial begin
    automatic bit [7:0] a[];
    automatic bit [7:0] q[$];
    automatic bit [7:0] loc_fixed[4];
    automatic int fail = 0;
    automatic int ok;

    // 1. Dynamic array with constrained size & elements.
    ok = std::randomize(a) with {
      a.size() inside {[3:5]};
      foreach (a[i]) a[i] inside {[8'd10:8'd20]};
    };
    if (ok != 1 || a.size() < 3 || a.size() > 5) fail++;
    for (int i = 0; i < a.size(); i++) begin
      if (a[i] < 8'd10 || a[i] > 8'd20) fail++;
    end

    // 2. Pre-solve snapshot preserves existing dynamic array length when .size() unconstrained.
    a = new[4];
    ok = std::randomize(a) with {
      foreach (a[i]) a[i] inside {[8'd70:8'd79]};
    };
    if (ok != 1 || a.size() != 4) fail++;
    for (int i = 0; i < 4; i++) begin
      if (a[i] < 8'd70 || a[i] > 8'd79) fail++;
    end

    // 3. Module fixed arrays: 0-based, non-zero ascending, descending + array query sysfuncs.
    ok = std::randomize(mod_fixed) with {
      $size(mod_fixed) == 4;
      foreach (mod_fixed[i]) mod_fixed[i] == i + 1;
    };
    if (ok != 1) fail++;
    for (int i = 0; i < 4; i++) begin
      if (mod_fixed[i] != i + 1) fail++;
    end

    ok = std::randomize(mod_asc) with {
      $low(mod_asc) == 1;
      $high(mod_asc) == 4;
      foreach (mod_asc[i]) mod_asc[i] == i * 10;
    };
    if (ok != 1) fail++;
    for (int i = 1; i <= 4; i++) begin
      if (mod_asc[i] != i * 10) fail++;
    end

    ok = std::randomize(mod_desc) with {
      $left(mod_desc) == 3;
      $right(mod_desc) == 0;
      foreach (mod_desc[i]) mod_desc[i] == i + 20;
    };
    if (ok != 1) fail++;
    for (int i = 0; i < 4; i++) begin
      if (mod_desc[i] != i + 20) fail++;
    end

    // 4. Local fixed array.
    ok = std::randomize(loc_fixed) with {
      foreach (loc_fixed[i]) loc_fixed[i] == 8'd5 + i;
    };
    if (ok != 1) fail++;
    for (int i = 0; i < 4; i++) begin
      if (loc_fixed[i] != 8'd5 + i) fail++;
    end

    // 5. Queue with constrained size & pre-solve snapshot with unconstrained size.
    ok = std::randomize(q) with {
      q.size() == 3;
      foreach (q[i]) q[i] inside {[8'd50:8'd60]};
    };
    if (ok != 1 || q.size() != 3) fail++;
    for (int i = 0; i < 3; i++) begin
      if (q[i] < 8'd50 || q[i] > 8'd60) fail++;
    end

    ok = std::randomize(q) with {
      foreach (q[i]) q[i] inside {[8'd100:8'd110]};
    };
    if (ok != 1 || q.size() != 3) fail++;
    for (int i = 0; i < 3; i++) begin
      if (q[i] < 8'd100 || q[i] > 8'd110) fail++;
    end

    // 6. Class field dynamic array via `std::randomize(carr)`.
    begin
      automatic Holder h = new();
      if (h.run_test() != 0) fail++;
    end

    $display("STD_ARR fail=%0d", fail);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "std_rand_arrays.sv"), "STD_ARR fail=0\n");
}

// =============================================================================
// Fix 2: Runtime-Bounded `for` Loops in Pure CRV Functions (`CLoopFoldExpr`)
// =============================================================================

TEST(Final2CrvTest, RuntimeForLoopQuantifierAndTemplateCacheMutation) {
  constexpr std::string_view kSv = R"(
package crv_loop_pkg;
  function automatic bit run_uniform(bit [7:2] a, int unsigned n);
    for (int unsigned k = 1; k < n; k++) begin
      if (a[2 + k] != a[2]) return 1'b0;
    end
    return 1'b1;
  endfunction
endpackage

module top;
  import crv_loop_pkg::*;

  class Item;
    rand bit [7:2] addr;
    int unsigned n_chk;
    constraint c_u { run_uniform(addr, n_chk) == 1'b1; }
  endclass

  class Plain;
    rand bit [7:2] addr;
  endclass

  initial begin
    automatic int fail = 0;

    // 1. Inline `with` using `local::n_chk` across n_chk = 1 (0 iters), 4, 6.
    begin
      automatic Plain p = new();
      automatic int unsigned n_chk;
      automatic int ok;

      // n_chk = 1 -> loop runs 0 times -> returns 1'b1; force non-uniform bits to prove 0 iters.
      n_chk = 1;
      ok = p.randomize() with {
        run_uniform(addr, local::n_chk) == 1'b1;
        addr == 6'b101010;
      };
      if (ok != 1 || p.addr != 6'b101010) fail++;

      // n_chk = 4 -> bits [5:2] must all match bit [2].
      n_chk = 4;
      for (int t = 0; t < 8; t++) begin
        ok = p.randomize() with { run_uniform(addr, local::n_chk) == 1'b1; };
        if (ok != 1 || !run_uniform(p.addr, 4)) fail++;
      end

      // n_chk = 6 -> all 6 bits [7:2] must match (either 6'b000000 or 6'b111111).
      n_chk = 6;
      for (int t = 0; t < 8; t++) begin
        ok = p.randomize() with { run_uniform(addr, local::n_chk) == 1'b1; };
        if (ok != 1 || (p.addr != 6'b000000 && p.addr != 6'b111111)) fail++;
      end
    end

    // 2. Class state field `this.n_chk` mutating between calls (template cache must not go stale!).
    begin
      automatic Item it = new();
      automatic int ok;
      it.n_chk = 1;
      ok = it.randomize();
      if (ok != 1) fail++;

      // Mutate `n_chk` from 1 -> 6 without inline constraints so template cache path runs.
      it.n_chk = 6;
      for (int t = 0; t < 12; t++) begin
        ok = it.randomize();
        if (ok != 1 || (it.addr != 6'b000000 && it.addr != 6'b111111)) fail++;
      end

      // Mutate `n_chk` from 6 -> 4 and verify all 4 low bits [5:2] match.
      it.n_chk = 4;
      for (int t = 0; t < 12; t++) begin
        ok = it.randomize();
        if (ok != 1 || !run_uniform(it.addr, 4)) fail++;
      end
    end

    $display("LOOP_UNIF fail=%0d", fail);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "loop_fold_uniform.sv"), "LOOP_UNIF fail=0\n");
}

TEST(Final2CrvTest, RuntimeForLoopFirstMatchAndAccumulatorReduction) {
  constexpr std::string_view kSv = R"(
package fold_ops_pkg;
  function automatic int first_match(bit [3:0][7:0] lanes, bit [7:0] key, int n);
    for (int k = 0; k < n; k++) begin
      if (lanes[k] == key) return k;
    end
    return -1;
  endfunction

  function automatic int unsigned sum_seq(bit [7:0] a, int unsigned n);
    int unsigned s = 0;
    for (int unsigned k = 0; k < n; k++) begin
      s = s + (a + k);
    end
    return s;
  endfunction

  function automatic int countdown_sum(bit [7:0] a, int n);
    int s = 0;
    int k;
    for (k = n - 1; k >= 0; k--) begin
      s = s + (a + k);
    end
    return s + k;
  endfunction
endpackage

module top;
  import fold_ops_pkg::*;

  class Box;
    rand bit [3:0][7:0] lanes;
    rand bit [7:0] a;
  endclass

  initial begin
    automatic Box b = new();
    automatic int fail = 0;
    automatic int n_val;
    automatic int unsigned un_val;
    automatic int ok;

    // 1. First-match reverse_fold: first_match == 2 requires lanes[0]!=key, lanes[1]!=key, lanes[2]==key.
    n_val = 4;
    for (int t = 0; t < 6; t++) begin
      ok = b.randomize() with {
        first_match(lanes, 8'hA5, local::n_val) == 2;
      };
      if (ok != 1) fail++;
      if (b.lanes[0] == 8'hA5 || b.lanes[1] == 8'hA5 || b.lanes[2] != 8'hA5) fail++;
    end

    // 2. First-match == -1 when n = 3 -> lanes[0..2] != 8'h5A, lanes[3] unconstrained (force == 8'h5A).
    n_val = 3;
    ok = b.randomize() with {
      first_match(lanes, 8'h5A, local::n_val) == -1;
      lanes[31:24] == 8'h5A;
    };
    if (ok != 1 || b.lanes[0] == 8'h5A || b.lanes[1] == 8'h5A ||
        b.lanes[2] == 8'h5A || b.lanes[3] != 8'h5A) fail++;

    // 3. Single-accumulator sum: sum_{k=0}^{3}(a + k) = 4*a + 6 == 46 -> a == 10.
    un_val = 4;
    ok = b.randomize() with {
      sum_seq(a, local::un_val) == 32'd46;
    };
    if (ok != 1 || b.a != 8'd10) fail++;

    // 4. Zero-iteration accumulator: n = 0 -> sum_seq == 0.
    un_val = 0;
    ok = b.randomize() with {
      sum_seq(a, local::un_val) == 32'd0;
      a == 8'd77;
    };
    if (ok != 1 || b.a != 8'd77) fail++;

    // 5. Countdown loop with surviving loop var `k` (ends at -1):
    //    n = 4 -> (4*a + 6) + (-1) = 4*a + 5 == 25 -> a == 5.
    n_val = 4;
    ok = b.randomize() with {
      countdown_sum(a, local::n_val) == 25;
    };
    if (ok != 1 || b.a != 8'd5) fail++;

    $display("FOLD_OPS fail=%0d", fail);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "loop_fold_ops.sv"), "FOLD_OPS fail=0\n");
}

TEST(Final2CrvTest, RuntimeForLoopDynArraySizeBound) {
  constexpr std::string_view kSv = R"(
package dyn_bound_pkg;
  function automatic bit run_uniform(bit [7:2] a, int unsigned n);
    for (int unsigned k = 1; k < n; k++) begin
      if (a[2 + k] != a[2]) return 1'b0;
    end
    return 1'b1;
  endfunction
endpackage

module top;
  import dyn_bound_pkg::*;

  class DynItem;
    rand bit [3:0] arr[];
    rand bit [7:2] addr;
    constraint c_sz { arr.size() inside {[2:6]}; }
    constraint c_u  { run_uniform(addr, arr.size()) == 1'b1; }
  endclass

  initial begin
    automatic DynItem d = new();
    automatic int fail = 0;
    for (int t = 0; t < 15; t++) begin
      automatic int ok = d.randomize();
      if (ok != 1) fail++;
      if (d.arr.size() < 2 || d.arr.size() > 6) fail++;
      if (!run_uniform(d.addr, d.arr.size())) fail++;
    end
    $display("DYN_BOUND fail=%0d", fail);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "loop_fold_dyn_bound.sv"), "DYN_BOUND fail=0\n");
}

TEST(Final2CrvTest, RuntimeForLoopSafetyGuardsStepZeroAndMaxIters) {
  constexpr std::string_view kStepZeroSv = R"(
package guard_pkg;
  function automatic int bad_step(bit [7:0] a, int n, int s);
    int acc = 0;
    for (int k = 0; k < n; k += s) begin
      acc = acc + a;
    end
    return acc;
  endfunction
endpackage

module top;
  import guard_pkg::*;
  class C;
    rand bit [7:0] a;
  endclass
  initial begin
    automatic C c = new();
    automatic int n = 4;
    automatic int s = 0;
    automatic int ok = c.randomize() with { bad_step(a, local::n, local::s) == 0; };
    $display("ok=%0d", ok);
  end
endmodule
)";
  const std::string err0 = RunSvExpectError(kStepZeroSv, "loop_guard_step0.sv");
  EXPECT_NE(err0.find("step evaluated to 0"), std::string::npos) << "got: " << err0;

  constexpr std::string_view kMaxItersSv = R"(
package guard_max_pkg;
  function automatic int big_loop(bit [7:0] a, int n);
    int acc = 0;
    for (int k = 0; k < n; k++) begin
      acc = acc + a;
    end
    return acc;
  endfunction
endpackage

module top;
  import guard_max_pkg::*;
  class C;
    rand bit [7:0] a;
  endclass
  initial begin
    automatic C c = new();
    automatic int n = 2000;
    automatic int ok = c.randomize() with { big_loop(a, local::n) >= 0; };
    $display("ok=%0d", ok);
  end
endmodule
)";
  const std::string err_max = RunSvExpectError(kMaxItersSv, "loop_guard_max.sv");
  EXPECT_NE(err_max.find("maximum iteration limit"), std::string::npos) << "got: " << err_max;
}

// =============================================================================
// Review Regressions: MUST-FIX #1-#4
// =============================================================================

TEST(Final2CrvTest, MustFix1And4RefArgNullHandleAndUnsupportedArrays) {
  constexpr std::string_view kRefSv = R"(
module top;
  task automatic rand_sized(ref bit [7:0] a[]);
    int ok;
    ok = std::randomize(a) with {
      a.size() == 3;
      foreach (a[i]) a[i] inside {[8'd20:8'd29]};
    };
    if (ok != 1) $display("ERR_SIZED");
  endtask

  task automatic rand_preserve(ref bit [7:0] a[]);
    int ok;
    ok = std::randomize(a) with {
      foreach (a[i]) a[i] inside {[8'd80:8'd89]};
    };
    if (ok != 1) $display("ERR_PRESERVE");
  endtask

  initial begin
    automatic bit [7:0] arr[];
    automatic int fail = 0;

    // 1. Unallocated `ref` dynamic array allocates & writes back to caller.
    rand_sized(arr);
    if (arr.size() != 3) fail++;
    for (int i = 0; i < arr.size(); i++) begin
      if (arr[i] < 8'd20 || arr[i] > 8'd29) fail++;
    end

    // 2. Pre-allocated `ref` dynamic array snapshots existing length & updates caller in place.
    arr = new[4];
    rand_preserve(arr);
    if (arr.size() != 4) fail++;
    for (int i = 0; i < arr.size(); i++) begin
      if (arr[i] < 8'd80 || arr[i] > 8'd89) fail++;
    end

    $display("REF_ARR fail=%0d", fail);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kRefSv, "std_rand_ref_arr.sv"), "REF_ARR fail=0\n");

  // Null object handle in `std::randomize(h.carr)` must report clean runtime error without leaking.
  constexpr std::string_view kNullObjSv = R"(
class NullHolder;
  bit [7:0] carr[];
endclass

module top;
  initial begin
    automatic NullHolder h = null;
    automatic int ok = std::randomize(h.carr);
    $display("ok=%0d", ok);
  end
endmodule
)";
  const std::string null_err = RunSvExpectError(kNullObjSv, "std_rand_null_obj.sv");
  EXPECT_NE(null_err.find("null class handle dereference"), std::string::npos)
      << "got: " << null_err;

  // Non-packable (`real r[4]`) and 2-D local (`bit [7:0] m[2][3]`) arrays must be rejected cleanly.
  constexpr std::string_view kRealArrSv = R"(
module top;
  real r[4];
  initial begin
    automatic int ok = std::randomize(r);
    $display("ok=%0d", ok);
  end
endmodule
)";
  const std::string real_err = RunSvExpectError(kRealArrSv, "std_rand_real_arr.sv");
  EXPECT_NE(real_err.find("unsupported array target"), std::string::npos) << "got: " << real_err;

  constexpr std::string_view kLocal2dSv = R"(
module top;
  initial begin
    automatic bit [7:0] m[2][3];
    automatic int ok = std::randomize(m);
    $display("ok=%0d", ok);
  end
endmodule
)";
  const std::string err_2d = RunSvExpectError(kLocal2dSv, "std_rand_local_2d.sv");
  EXPECT_NE(err_2d.find("unsupported array target"), std::string::npos) << "got: " << err_2d;

  // Fixed-size `ref bit [7:0] a[4]` (`kFixedArrayRef`) passed a module fixed array writes back.
  constexpr std::string_view kRefFixedSv = R"(
module top;
  bit [7:0] mfix[4];
  task automatic rand_fixed(ref bit [7:0] a[4]);
    int ok;
    ok = std::randomize(a) with {
      foreach (a[i]) a[i] == 8'd50 + i;
    };
    if (ok != 1) $display("ERR_RFIX");
  endtask
  initial begin
    rand_fixed(mfix);
    $display("RFIX %0d,%0d,%0d,%0d", mfix[0], mfix[1], mfix[2], mfix[3]);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kRefFixedSv, "std_rand_ref_fixed.sv"), "RFIX 50,51,52,53\n");

  // Associative array target is randomized in-place (IEEE 1800-2023 §18.4).
  constexpr std::string_view kAssocSv = R"(
module top;
  initial begin
    automatic int aa[string];
    automatic int ok = std::randomize(aa);
    $display("ok=%0d", ok);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kAssocSv, "std_rand_assoc.sv"), "ok=1\n");
}

TEST(Final2CrvTest, MustFix2UnsignedLoopConditionZeroExtension) {
  constexpr std::string_view kSv = R"(
package mf2_pkg;
  // Unsigned `k` vs narrow signed `byte lim = -1`: IEEE §11.8.2 zero-extends `lim` -> 255 iters.
  function automatic int count_to_byte(bit [7:0] a, byte lim);
    int s = 0;
    for (int unsigned k = 0; k < lim; k++) begin
      s = s + 1;
    end
    return s + a;
  endfunction

  // Narrow signed `byte k = -3` vs `int unsigned n = 255`: zero-extends `k` -> 253, 254 (2 iters).
  function automatic int count_from_neg_byte(bit [7:0] a, int unsigned n);
    int s = 0;
    for (byte k = -3; k < n; k++) begin
      s = s + 1;
    end
    return s + a;
  endfunction
endpackage

module top;
  import mf2_pkg::*;

  class Box;
    rand bit [7:0] a;
  endclass

  initial begin
    automatic Box b = new();
    automatic byte lim = -1;
    automatic int unsigned n = 255;
    automatic int fail = 0;
    automatic int ok;

    ok = b.randomize() with { count_to_byte(a, local::lim) == 260; };
    if (ok != 1 || b.a != 8'd5) fail++;

    ok = b.randomize() with { count_from_neg_byte(a, local::n) == 12; };
    if (ok != 1 || b.a != 8'd10) fail++;

    $display("MF2 fail=%0d", fail);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "mf2_unsigned_zext.sv"), "MF2 fail=0\n");
}

TEST(Final2CrvTest, MustFix3TryEvalConstWidthAndSignednessBounds) {
  constexpr std::string_view kSv = R"(
package mf3_pkg;
  function automatic int count_not4(bit [7:0] a, bit [3:0] mask);
    int s = 0;
    for (int k = 0; k < (~mask); k++) begin
      s = s + 1;
    end
    return s + a;
  endfunction

  function automatic int count_clog2(bit [7:0] a, int x);
    int s = 0;
    for (int k = 0; k < $clog2(x); k++) begin
      s = s + 1;
    end
    return s + a;
  endfunction

  function automatic int count_shr_byte(bit [7:0] a, byte x);
    int s = 0;
    for (int k = 0; k < (x >> 4); k++) begin
      s = s + 1;
    end
    return s + a;
  endfunction

  function automatic int count_udiv_byte(bit [7:0] a, byte x);
    int s = 0;
    for (int k = 0; k < (x / 32'd2); k++) begin
      s = s + 1;
    end
    return s + a;
  endfunction
endpackage

module top;
  import mf3_pkg::*;

  class Box;
    rand bit [7:0] a;
  endclass

  initial begin
    automatic Box b = new();
    automatic bit [3:0] mask = 4'd10;
    automatic int neg1 = -1;
    automatic byte bneg1 = -1;
    automatic byte bneg2 = -2;
    automatic int fail = 0;
    automatic int ok;

    // ~4'd10 == 4'd5 -> 5 + a == 12 -> a == 7.
    ok = b.randomize() with { count_not4(a, local::mask) == 12; };
    if (ok != 1 || b.a != 8'd7) fail++;

    // $clog2(32'(-1)) == 32 -> 32 + a == 40 -> a == 8.
    ok = b.randomize() with { count_clog2(a, local::neg1) == 40; };
    if (ok != 1 || b.a != 8'd8) fail++;

    // byte(-1) >> 4 == 15 -> 15 + a == 24 -> a == 9.
    ok = b.randomize() with { count_shr_byte(a, local::bneg1) == 24; };
    if (ok != 1 || b.a != 8'd9) fail++;

    // byte(-2) / 32'd2 == 254 / 2 == 127 -> 127 + a == 130 -> a == 3.
    ok = b.randomize() with { count_udiv_byte(a, local::bneg2) == 130; };
    if (ok != 1 || b.a != 8'd3) fail++;

    $display("MF3 fail=%0d", fail);
  end
endmodule
)";
  EXPECT_EQ(RunSv(kSv, "mf3_const_fold.sv"), "MF3 fail=0\n");
}

TEST(Final2CrvTest, LargeUniquePartition32ElemsSolvesFast) {
  constexpr std::string_view kSv = R"(
module top;
  class Unique32;
    rand bit [7:0] arr[32];
    constraint c_u { unique { arr }; }
  endclass

  initial begin
    automatic Unique32 u = new();
    automatic int fail = 0;
    for (int iter = 0; iter < 3; iter++) begin
      automatic int ok = u.randomize();
      if (ok != 1) fail++;
      for (int i = 0; i < 32; i++) begin
        for (int j = i + 1; j < 32; j++) begin
          if (u.arr[i] == u.arr[j]) fail++;
        end
      end
    end
    $display("UNIQUE32 fail=%0d", fail);
  end
endmodule
)";
  const auto t0 = std::chrono::steady_clock::now();
  const std::string out = RunSv(kSv, "large_unique32.sv");
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  EXPECT_EQ(out, "UNIQUE32 fail=0\n");
  EXPECT_LT(elapsed_ms, 5000) << "32-element unique solve took " << elapsed_ms << " ms";
}

#endif  // SVPP_HAS_CRAVE

}  // namespace
