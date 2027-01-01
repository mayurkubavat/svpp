// =============================================================================
// tests/crv_cov/svpp_crv_ext_test.cpp — Extended IEEE 1800-2023 §18 CRV Tests
// =============================================================================
//
// End-to-end CRAVE/Z3 coverage for:
//   1. Dynamic inner-array `foreach` on 1D/2D object-array elements + `.ircache`
//      serialization/deserialization round-trip.
//   2. Live runtime snapshotting of class `static` properties (unqualified,
//      `this.`, `sub.`, `Cfg::`, base-class inherited, and static arrays).
//   3. Guarded `dist` constraints (`if (en) x dist { ... }`, `en -> x dist`,
//      zero-weight exclusions, `if/else` dual `dist`, and `foreach` guarded `dist`).
//   4. Array-member indexing on elements of 1D/2D object arrays (`nodes[i].vals[k]`,
//      `grid[i][j].cfg.vals[k]`) for both `rand` and non-`rand` state arrays
//      (fixed and dynamic) with constant, iterator, and `rand` indices.
// =============================================================================

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "svpp/crave/crave_solver.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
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

TEST(SvppCrvExtTest, DynamicInnerArrayForeachOnObjArrayAndIrCacheRoundTrip) {
  const std::string sv = R"sv(
class SubBuf;
  rand bit [15:0] dyn_arr[];
endclass

class Elem;
  rand SubBuf sub;
  function new(int init_len = 0);
    sub = new();
    if (init_len > 0) begin
      sub.dyn_arr = new[init_len];
    end
  endfunction
endclass

class Holder;
  rand Elem obj_arr[];
  rand Elem grid[2][2];

  constraint c_1d_inner {
    foreach (obj_arr[i]) {
      foreach (obj_arr[i].sub.dyn_arr[k]) {
        obj_arr[i].sub.dyn_arr[k] == 16'((i + 1) * 100 + k);
      }
    }
  }

  constraint c_2d_inner {
    foreach (grid[r, c]) {
      grid[r][c].sub.dyn_arr.size() == (r * 2 + c + 1);
      foreach (grid[r][c].sub.dyn_arr[k]) {
        grid[r][c].sub.dyn_arr[k] == 16'((r * 10 + c) * 10 + k + 5);
      }
    }
  }

  function new();
    obj_arr = new[3];
    obj_arr[0] = new(2);
    obj_arr[1] = new(4);
    obj_arr[2] = new(1);
    for (int r = 0; r < 2; r++) begin
      for (int c = 0; c < 2; c++) begin
        grid[r][c] = new(0);
      end
    end
  endfunction
endclass

module top;
  logic [31:0] ok_1d = 0;
  logic [31:0] ok_2d = 0;

  initial begin
    automatic Holder h = new();
    if (h.randomize()) begin
      automatic int pass1 = 1;
      automatic int pass2 = 1;
      if (h.obj_arr[0].sub.dyn_arr.size() != 2 ||
          h.obj_arr[1].sub.dyn_arr.size() != 4 ||
          h.obj_arr[2].sub.dyn_arr.size() != 1) begin
        pass1 = 0;
      end
      for (int i = 0; i < 3; i++) begin
        for (int k = 0; k < h.obj_arr[i].sub.dyn_arr.size(); k++) begin
          if (h.obj_arr[i].sub.dyn_arr[k] != 16'((i + 1) * 100 + k)) begin
            pass1 = 0;
          end
        end
      end
      for (int r = 0; r < 2; r++) begin
        for (int c = 0; c < 2; c++) begin
          automatic int exp_sz = r * 2 + c + 1;
          if (h.grid[r][c].sub.dyn_arr.size() != exp_sz) begin
            pass2 = 0;
          end
          for (int k = 0; k < exp_sz; k++) begin
            if (h.grid[r][c].sub.dyn_arr[k] != 16'((r * 10 + c) * 10 + k + 5)) begin
              pass2 = 0;
            end
          end
        end
      end
      ok_1d = pass1;
      ok_2d = pass2;
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_ext_dyn_foreach.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_check = [](const svpp::ir::SimDesign& d) {
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 2025});
    Kernel kernel(d);
    kernel.SetConstraintSolver(solver.get());
    auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(ReadSig(d, kernel, "ok_1d"), 1u);
    EXPECT_EQ(ReadSig(d, kernel, "ok_2d"), 1u);
  };

  run_check(*design);

  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const std::filesystem::path cache_path =
      std::filesystem::temp_directory_path() /
      ("svpp_crv_ext_foreach_" + std::to_string(stamp) + ".ircache");
  struct CleanupFile {
    std::filesystem::path p;
    ~CleanupFile() {
      std::error_code ec;
      std::filesystem::remove(p, ec);
    }
  } cleanup{cache_path};

  auto saved = svpp::sim::SaveSimDesignCache(*design, cache_path, "crv_ext_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  EXPECT_EQ(saved->schema_version, svpp::sim::kIrCacheSchemaVersion);
  EXPECT_EQ(saved->layout_fingerprint, svpp::sim::kIrCacheLayoutFingerprint);

  svpp::sim::IrCacheMetadata loaded_meta;
  auto loaded = svpp::sim::LoadSimDesignCache(cache_path, "crv_ext_fp", &loaded_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(loaded_meta.layout_fingerprint, svpp::sim::kIrCacheLayoutFingerprint);

  run_check(*loaded);
}

TEST(SvppCrvExtTest, ClassStaticPropertiesLiveSnapshotInConstraints) {
  const std::string sv = R"sv(
class BaseCfg;
  static int BASE_MIN = 10;
endclass

class Cfg extends BaseCfg;
  static int MAX_VAL = 20;
  static int LUT[4] = '{5, 15, 25, 35};
endclass

class Sub;
  static int SUB_LIMIT = 40;
  rand int y;
  constraint c_sub {
    y == SUB_LIMIT;
  }
endclass

class Pkt extends BaseCfg;
  static int LOCAL_CAP = 30;
  rand Sub sub;
  rand int a;
  rand int b;
  rand int c;
  rand int d;
  rand int e;

  constraint c_static_refs {
    a == BASE_MIN;
    b == this.LOCAL_CAP;
    c == Cfg::MAX_VAL;
    d == sub.SUB_LIMIT;
    e == Cfg::LUT[1];
  }

  function new();
    sub = new();
  endfunction
endclass

module top;
  logic [31:0] phase1_ok = 0;
  logic [31:0] phase2_ok = 0;

  initial begin
    automatic Pkt p = new();
    if (p.randomize()) begin
      if (p.a == 10 && p.b == 30 && p.c == 20 && p.d == 40 && p.e == 15 && p.sub.y == 40) begin
        phase1_ok = 1;
      end
    end

    // Mutate all static properties live and re-randomize the same object instance.
    BaseCfg::BASE_MIN = 111;
    Pkt::LOCAL_CAP = 222;
    Cfg::MAX_VAL = 333;
    Sub::SUB_LIMIT = 444;
    Cfg::LUT[1] = 555;

    if (p.randomize()) begin
      if (p.a == 111 && p.b == 222 && p.c == 333 && p.d == 444 && p.e == 555 && p.sub.y == 444) begin
        phase2_ok = 1;
      end
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_ext_static_fields.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 303});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "phase1_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "phase2_ok"), 1u);
}

TEST(SvppCrvExtTest, GuardedDistWeightsZeroWeightAndForeach) {
  const std::string sv = R"sv(
class GuardedDistItem;
  rand bit en;
  rand bit [7:0] x;
  rand bit [7:0] y;
  rand bit [7:0] z;

  constraint c_if_dist {
    if (en) x dist { 8'd10 := 95, 8'd20 := 5 };
  }
  constraint c_imp_dist {
    en -> y dist { 8'd30 := 90, 8'd40 := 10 };
  }
  constraint c_zero_weight {
    if (en) z dist { 8'd0 := 0, 8'd5 := 85, 8'd6 := 15 };
  }
endclass

class AllZeroGuarded;
  rand bit en;
  rand bit [7:0] w;
  constraint c_zero_only {
    if (en) w dist { 8'd1 := 0, 8'd2 := 0 };
  }
endclass

class ForeachGuardedDist;
  rand bit en_arr[4];
  rand bit [7:0] arr[4];
  constraint c_fe_dist {
    foreach (arr[i]) {
      if (en_arr[i]) arr[i] dist { 8'd1 := 90, 8'd2 := 10 };
      else           arr[i] dist { 8'd100 := 90, 8'd200 := 10 };
    }
  }
endclass

module top;
  logic [31:0] inactive_sat_ok = 0;
  logic [31:0] inactive_unbiased_ok = 0;
  logic [31:0] active_weighted_ok = 0;
  logic [31:0] rand_guard_ok = 0;
  logic [31:0] all_zero_ok = 0;
  logic [31:0] foreach_dist_ok = 0;

  initial begin
    automatic GuardedDistItem it = new();
    automatic AllZeroGuarded az = new();
    automatic ForeachGuardedDist fg = new();

    // 1. When en == 0, values outside dist ranges (including zero-weight value 0) MUST be SAT.
    if (it.randomize() with { en == 0; x == 8'd99; y == 8'd77; z == 8'd0; }) begin
      if (it.x == 8'd99 && it.y == 8'd77 && it.z == 8'd0) begin
        inactive_sat_ok = 1;
      end
    end

    // 2. When en == 0 and x is unconstrained, x must take values outside {10, 20} (unbiased).
    begin
      automatic int outside_cnt = 0;
      automatic int nonzero_cnt = 0;
      for (int t = 0; t < 120; t++) begin
        if (it.randomize() with { en == 0; }) begin
          if (it.x != 8'd10 && it.x != 8'd20) outside_cnt++;
          if (it.x != 8'd0) nonzero_cnt++;
        end
      end
      if (outside_cnt >= 90 && nonzero_cnt >= 90) begin
        inactive_unbiased_ok = 1;
      end
    end

    // 3. When en == 1, ranges, zero-weight exclusion, and weights must hold.
    begin
      automatic int x10 = 0, x20 = 0, y30 = 0, y40 = 0, z5 = 0, z6 = 0;
      automatic int range_err = 0;
      for (int t = 0; t < 200; t++) begin
        if (!it.randomize() with { en == 1; }) begin
          range_err++;
        end else begin
          if (it.x == 8'd10) x10++; else if (it.x == 8'd20) x20++; else range_err++;
          if (it.y == 8'd30) y30++; else if (it.y == 8'd40) y40++; else range_err++;
          if (it.z == 8'd5) z5++; else if (it.z == 8'd6) z6++; else range_err++;
        end
      end
      if (range_err == 0 && x10 > x20 && x10 >= 150 && y30 > y40 && y30 >= 135 &&
          z5 > z6 && z5 >= 130) begin
        active_weighted_ok = 1;
      end
    end

    // 4. Unconstrained rand guard `en` must visit both 0 and 1, biasing x only when en == 1.
    begin
      automatic int en0_outside = 0, en1_x10 = 0, en1_total = 0, en0_total = 0, bad = 0;
      for (int t = 0; t < 200; t++) begin
        if (!it.randomize()) begin
          bad++;
        end else if (it.en == 1'b1) begin
          en1_total++;
          if (it.x == 8'd10) en1_x10++;
          else if (it.x != 8'd20) bad++;
          if (it.z == 8'd0) bad++;
        end else begin
          en0_total++;
          if (it.x != 8'd10 && it.x != 8'd20) en0_outside++;
        end
      end
      if (bad == 0 && en0_total >= 40 && en1_total >= 40 &&
          en0_outside * 2 > en0_total && en1_x10 * 10 > en1_total * 7) begin
        rand_guard_ok = 1;
      end
    end

    // 5. All-zero-weight guarded dist: SAT when en == 0, UNSAT when en == 1.
    begin
      automatic int sat0 = az.randomize() with { en == 0; w == 8'd42; };
      automatic int sat1 = az.randomize() with { en == 1; };
      if (sat0 == 1 && az.w == 8'd42 && sat1 == 0) begin
        all_zero_ok = 1;
      end
    end

    // 6. Foreach if/else dual guarded dist.
    begin
      automatic int hit1 = 0, hit2 = 0, hit100 = 0, hit200 = 0, bad = 0;
      for (int t = 0; t < 160; t++) begin
        if (!fg.randomize() with {
              en_arr[0] == 1; en_arr[1] == 0; en_arr[2] == 1; en_arr[3] == 0;
            }) begin
          bad++;
        end else begin
          if (fg.arr[0] == 8'd1) hit1++; else if (fg.arr[0] == 8'd2) hit2++; else bad++;
          if (fg.arr[2] == 8'd1) hit1++; else if (fg.arr[2] == 8'd2) hit2++; else bad++;
          if (fg.arr[1] == 8'd100) hit100++; else if (fg.arr[1] == 8'd200) hit200++; else bad++;
          if (fg.arr[3] == 8'd100) hit100++; else if (fg.arr[3] == 8'd200) hit200++; else bad++;
        end
      end
      if (bad == 0 && hit1 > hit2 && hit1 >= 230 && hit100 > hit200 && hit100 >= 230) begin
        foreach_dist_ok = 1;
      end
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_ext_guarded_dist.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 777});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "inactive_sat_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "inactive_unbiased_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "active_weighted_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "rand_guard_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "all_zero_ok"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "foreach_dist_ok"), 1u);
}

TEST(SvppCrvExtTest, ObjectArray1D2DArrayMemberIndexingRandAndState) {
  const std::string sv = R"sv(
class Node;
  rand bit [15:0] vals[4];
  bit [15:0] lut[4];
  function new(int base_v);
    for (int k = 0; k < 4; k++) begin
      lut[k] = 16'(base_v + k * 3);
    end
  endfunction
endclass

class Cfg;
  rand bit [15:0] vals[3];
  rand bit [15:0] dyn_vals[];
  bit [15:0] state_vals[3];
  bit [15:0] state_dyn[];
  function new(int base_v, int dyn_n);
    dyn_vals = new[dyn_n];
    state_dyn = new[dyn_n];
    for (int k = 0; k < 3; k++) begin
      state_vals[k] = 16'(base_v + k * 7);
    end
    for (int k = 0; k < dyn_n; k++) begin
      state_dyn[k] = 16'(base_v + 1000 + k * 11);
    end
  endfunction
endclass

class Cell;
  rand Cfg cfg;
  function new(int base_v, int dyn_n);
    cfg = new(base_v, dyn_n);
  endfunction
endclass

class StateCell;
  Cfg cfg;
  function new(int base_v, int dyn_n);
    cfg = new(base_v, dyn_n);
  endfunction
endclass

class Fabric;
  rand Node nodes[3];
  rand Cell grid[2][3];
  StateCell ref_grid[2][3];

  rand bit [1:0] sel_r;
  rand bit [1:0] sel_c;
  rand bit [1:0] sel_k;
  rand bit [15:0] picked_state;

  constraint c_1d_nodes {
    foreach (nodes[i]) {
      foreach (nodes[i].vals[k]) {
        nodes[i].vals[k] == nodes[i].lut[k] + 16'(i * 10 + k);
      }
    }
  }

  constraint c_2d_fixed_and_dyn {
    foreach (grid[r, c]) {
      foreach (grid[r][c].cfg.vals[k]) {
        grid[r][c].cfg.vals[k] == grid[r][c].cfg.state_vals[k] + 16'(r * 100 + c * 10 + k);
      }
      foreach (grid[r][c].cfg.dyn_vals[k]) {
        grid[r][c].cfg.dyn_vals[k] == grid[r][c].cfg.state_dyn[k] + 16'd5;
      }
    }
  }

  constraint c_dyn_idx_on_nonrand_2d {
    sel_r inside {[0:1]};
    sel_c inside {[0:2]};
    sel_k inside {[0:2]};
    picked_state == ref_grid[sel_r][sel_c].cfg.state_vals[sel_k];
  }

  function new();
    for (int i = 0; i < 3; i++) begin
      nodes[i] = new(100 * (i + 1));
    end
    for (int r = 0; r < 2; r++) begin
      for (int c = 0; c < 3; c++) begin
        grid[r][c] = new(r * 300 + c * 40 + 10, r + c + 1);
        ref_grid[r][c] = new(r * 500 + c * 60 + 20, 2);
      end
    end
  endfunction
endclass

module top;
  logic [31:0] ok_1d = 0;
  logic [31:0] ok_2d_fixed = 0;
  logic [31:0] ok_2d_dyn = 0;
  logic [31:0] ok_state_mux = 0;

  initial begin
    automatic Fabric f = new();
    if (f.randomize()) begin
      automatic int p1 = 1, p2 = 1, p3 = 1, p4 = 1;
      for (int i = 0; i < 3; i++) begin
        for (int k = 0; k < 4; k++) begin
          if (f.nodes[i].vals[k] != f.nodes[i].lut[k] + 16'(i * 10 + k)) p1 = 0;
        end
      end
      for (int r = 0; r < 2; r++) begin
        for (int c = 0; c < 3; c++) begin
          for (int k = 0; k < 3; k++) begin
            if (f.grid[r][c].cfg.vals[k] !=
                f.grid[r][c].cfg.state_vals[k] + 16'(r * 100 + c * 10 + k)) p2 = 0;
          end
          for (int k = 0; k < f.grid[r][c].cfg.dyn_vals.size(); k++) begin
            if (f.grid[r][c].cfg.dyn_vals[k] != f.grid[r][c].cfg.state_dyn[k] + 16'd5) p3 = 0;
          end
        end
      end
      if (f.picked_state != f.ref_grid[f.sel_r][f.sel_c].cfg.state_vals[f.sel_k]) p4 = 0;
      ok_1d = p1;
      ok_2d_fixed = p2;
      ok_2d_dyn = p3;
      ok_state_mux = p4;
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_ext_obj_arr_member_idx.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 909});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "ok_1d"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_2d_fixed"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_2d_dyn"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_state_mux"), 1u);
}

TEST(SvppCrvExtTest, CrvProfileEnvEmitsUnsatDiagnosticSummary) {
  const std::string sv = R"sv(
class Contradiction;
  rand bit [7:0] x;
  rand bit [7:0] y;
  constraint c_lo { x > 8'd200; }
  constraint c_hi { x < 8'd100; }
  constraint c_y  { y == x + 8'd1; }
endclass

module top;
  logic [31:0] ok_unsat = 0;
  initial begin
    automatic Contradiction c = new();
    if (!c.randomize()) ok_unsat = 1;
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_profile_unsat.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const char* prev_env = std::getenv("SVPP_CRV_PROFILE");
  std::optional<std::string> saved_env;
  if (prev_env != nullptr) {
    saved_env = std::string(prev_env);
  }
  ::setenv("SVPP_CRV_PROFILE", "1", 1);

  std::string err_text;
  {
    testing::internal::CaptureStderr();
    auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 77});
    Kernel kernel(*design);
    kernel.SetConstraintSolver(solver.get());
    auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    EXPECT_EQ(ReadSig(*design, kernel, "ok_unsat"), 1u);
    solver.reset();
    err_text = testing::internal::GetCapturedStderr();
  }

  if (saved_env.has_value()) {
    ::setenv("SVPP_CRV_PROFILE", saved_env->c_str(), 1);
  } else {
    ::unsetenv("SVPP_CRV_PROFILE");
  }

  EXPECT_NE(err_text.find("[svpp crv unsat]"), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("vars="), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("constraint_blocks="), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("constraint_items="), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("solve="), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("c_lo"), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("c_hi"), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("conflicting_vars={x}"), std::string::npos) << err_text;
}

TEST(SvppCrvExtTest, FastUniqueSubObjectArrayDisqualifiedByOuterHopConstraint) {
  const std::string sv = R"sv(
class Item;
  rand bit [15:0] vals[32];
  constraint c_u { unique { vals }; }
endclass

class TopElemPin;
  rand Item items[2];
  constraint c_pin { items[0].vals[0] == 16'hBEEF; }
  function new();
    items[0] = new();
    items[1] = new();
  endfunction
endclass

class TopForeachBound;
  rand Item items[2];
  constraint c_bound {
    foreach (items[i]) {
      foreach (items[i].vals[k]) {
        items[i].vals[k] < 16'd100;
      }
    }
  }
  function new();
    items[0] = new();
    items[1] = new();
  endfunction
endclass

class SizeItem;
  rand bit [7:0] dyn[];
  function new(int n);
    dyn = new[n];
  endfunction
endclass

class TopSizeHopIdx;
  rand bit [15:0] big_uniq[32];
  SizeItem items[2];
  constraint c_u { unique { big_uniq }; }
  constraint c_hop_sz {
    big_uniq[0] < 16'd2;
    items[big_uniq[0]].dyn.size() == 2;
  }
  function new();
    items[0] = new(1);
    items[1] = new(2);
  endfunction
endclass

module top;
  logic [31:0] ok_pin = 0;
  logic [31:0] ok_foreach = 0;
  logic [31:0] ok_size_hop = 0;

  function automatic int check_unique32(bit [15:0] arr[32]);
    for (int a = 0; a < 32; a++) begin
      for (int b = a + 1; b < 32; b++) begin
        if (arr[a] == arr[b]) return 0;
      end
    end
    return 1;
  endfunction

  initial begin
    automatic TopElemPin t_pin = new();
    if (t_pin.randomize()) begin
      if (t_pin.items[0].vals[0] == 16'hBEEF &&
          check_unique32(t_pin.items[0].vals) &&
          check_unique32(t_pin.items[1].vals)) begin
        ok_pin = 1;
      end
    end

    automatic TopForeachBound t_fe = new();
    if (t_fe.randomize()) begin
      automatic int ok = check_unique32(t_fe.items[0].vals) &&
                         check_unique32(t_fe.items[1].vals);
      for (int i = 0; i < 2; i++) begin
        for (int k = 0; k < 32; k++) begin
          if (t_fe.items[i].vals[k] >= 16'd100) ok = 0;
        end
      end
      ok_foreach = ok;
    end

    automatic TopSizeHopIdx t_sz = new();
    if (t_sz.randomize()) begin
      if (t_sz.big_uniq[0] == 16'd1 && check_unique32(t_sz.big_uniq)) begin
        ok_size_hop = 1;
      end
    end
    $finish;
  end
endmodule
)sv";

  auto design = CompileString("crv_ext_fast_unique_outer_hops.sv", sv, CrvOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 1234});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  EXPECT_EQ(ReadSig(*design, kernel, "ok_pin"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_foreach"), 1u);
  EXPECT_EQ(ReadSig(*design, kernel, "ok_size_hop"), 1u);
}

}  // namespace
