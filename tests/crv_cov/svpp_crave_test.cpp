#include <gtest/gtest.h>

#include <cstdint>
#include <set>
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
using svpp::sim::KernelSnapshot;

CompileOptions CrvCompileOpts() {
  CompileOptions opts;
  opts.features.enable_crv = true;
  opts.features.enable_coverage = false;
  return opts;
}

TEST(SvppCraveTest, EndToEndClassConstraintsHooksModesAndStdRandomize) {
  const std::string sv = R"(
class packet;
  rand bit [7:0] addr;
  rand bit [7:0] data;
  randc bit [2:0] id;
  rand bit [7:0] arr[4];
  bit [7:0] limit;
  int pre_cnt;
  int post_cnt;

  function new();
    limit = 8'h40;
    pre_cnt = 0;
    post_cnt = 0;
  endfunction

  function void pre_randomize();
    pre_cnt = pre_cnt + 1;
  endfunction

  function void post_randomize();
    post_cnt = post_cnt + 1;
  endfunction

  constraint c_main {
    addr inside {[8'h10:8'h7F]};
    addr < limit;
    (id == 3'd0) -> (data == 8'hAA);
    soft data == 8'h55;
    unique { arr };
    foreach (arr[i]) {
      arr[i] inside {[8'd1:8'd10]};
    }
  }
endclass

module top;
  logic [31:0] ok_cnt;
  logic [31:0] pre_seen;
  logic [31:0] post_seen;
  logic [31:0] locked_addr;
  logic [31:0] std_ok;
  logic [31:0] unsat_ret;
  logic [31:0] unsat_preserved;

  initial begin
    automatic packet p = new();
    int a, b;
    int target_min;
    int r;
    ok_cnt = 0;
    target_min = 8'h20;

    for (int k = 0; k < 8; k++) begin
      r = p.randomize();
      if (r == 1 && p.addr >= 8'h10 && p.addr < 8'h40) begin
        if (p.arr[0] != p.arr[1] && p.arr[1] != p.arr[2] && p.arr[2] != p.arr[3] &&
            p.arr[0] != p.arr[2] && p.arr[0] != p.arr[3] && p.arr[1] != p.arr[3]) begin
          ok_cnt = ok_cnt + 1;
        end
      end
    end

    // Inline `with {}` capturing outer local variable `target_min` + overriding soft `data == 8'h55`
    r = p.randomize() with { addr >= target_min; data == 8'h33; id != 3'd0; };
    if (r == 1 && p.addr >= 8'h20 && p.data == 8'h33) begin
      ok_cnt = ok_cnt + 1;
    end

    // Lock `addr` via `rand_mode(0)` and verify it stays unchanged
    locked_addr = p.addr;
    p.addr.rand_mode(0);
    r = p.randomize() with { data == 8'h77; id != 3'd0; };
    if (r == 1 && p.addr == locked_addr && p.data == 8'h77) begin
      ok_cnt = ok_cnt + 1;
    end
    p.addr.rand_mode(1);

    // Disable `c_main` via `constraint_mode(0)` so `addr == 8'hF0` becomes legal
    p.c_main.constraint_mode(0);
    r = p.randomize() with { addr == 8'hF0; };
    if (r == 1 && p.addr == 8'hF0) begin
      ok_cnt = ok_cnt + 1;
    end
    p.c_main.constraint_mode(1);

    // UNSAT must return 0 and preserve previous field values!
    unsat_ret = p.randomize() with { addr == 8'hFF; };
    unsat_preserved = (p.addr == 8'hF0) ? 1 : 0;

    // `std::randomize` with inline constraints
    std_ok = std::randomize(a, b) with { a >= 10; a <= 20; b == a + 5; };
    if (std_ok == 1 && a >= 10 && a <= 20 && b == a + 5) begin
      std_ok = 2;
    end

    pre_seen = p.pre_cnt;
    post_seen = p.post_cnt;
    $finish;
  end
endmodule
)";

  auto design = CompileString("crv_e2e.sv", sv, CrvCompileOpts());
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 42});
  Kernel kernel(*design);
  kernel.SetConstraintSolver(solver.get());
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();

  auto read_u32 = [&](std::string_view name) -> uint64_t {
    const auto sid = design->FindSignal(std::string("top.") + std::string(name));
    EXPECT_TRUE(sid.has_value()) << name;
    return kernel.State().ReadEffective(*sid)->ToU64().value_or(0);
  };

  EXPECT_EQ(read_u32("ok_cnt"), 11u);
  EXPECT_EQ(read_u32("unsat_ret"), 0u);
  EXPECT_EQ(read_u32("unsat_preserved"), 1u);
  EXPECT_EQ(read_u32("std_ok"), 2u);
  EXPECT_EQ(read_u32("pre_seen"), 12u);   // 8 + 1 + 1 + 1 + 1 (UNSAT still calls pre_randomize)
  EXPECT_EQ(read_u32("post_seen"), 11u);  // UNSAT must NOT call post_randomize

  // Verify UNSAT diagnostic captured a non-empty contradiction core!
  ASSERT_FALSE(solver->RecentUnsatDiagnostics().empty());
  EXPECT_FALSE(solver->RecentUnsatDiagnostics().back().unsat_cores.empty());
  EXPECT_FALSE(solver->RecentUnsatDiagnostics().back().diagnostic.empty());
}

TEST(SvppCraveTest, DeterministicSeedingAndSnapshotRestore) {
  auto make_class = []() {
    svpp::ir::ConstraintClassIR cls;
    cls.class_id = svpp::ClassId(0);
    cls.name = "Item";
    cls.fields.push_back(svpp::ir::RandFieldDecl{.name = "x",
                                                 .field_index = 0,
                                                 .width = 8,
                                                 .is_signed = false,
                                                 .qual = svpp::ir::RandQualifier::kRand});
    cls.fields.push_back(svpp::ir::RandFieldDecl{.name = "c",
                                                 .field_index = 1,
                                                 .width = 3,
                                                 .is_signed = false,
                                                 .qual = svpp::ir::RandQualifier::kRandc});
    return cls;
  };

  const auto cls = make_class();
  auto run_seq = [&](uint32_t seed) {
    auto s = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = seed});
    EXPECT_TRUE(s->RegisterClass(cls).has_value());
    std::vector<std::pair<uint64_t, uint64_t>> out;
    svpp::sim::SolveRequest req;
    req.class_id = svpp::ClassId(0);
    req.object_id = svpp::ObjectId(1);
    for (int i = 0; i < 8; ++i) {
      auto r = s->Solve(req);
      EXPECT_TRUE(r.has_value() && r->sat);
      out.emplace_back(r->assignments.at("x").ToU64().value_or(0),
                       r->assignments.at("c").ToU64().value_or(0));
    }
    return out;
  };

  const auto seq_a = run_seq(12345);
  const auto seq_b = run_seq(12345);
  EXPECT_EQ(seq_a, seq_b);

  // Snapshot mid-stream, advance 4 draws, restore, and verify bit-exact replay (including randc)!
  auto s = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 777});
  ASSERT_TRUE(s->RegisterClass(cls).has_value());
  svpp::sim::SolveRequest req;
  req.class_id = svpp::ClassId(0);
  req.object_id = svpp::ObjectId(1);
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(s->Solve(req)->sat);
  }
  const auto snap = s->CaptureSnapshot();
  ASSERT_NE(snap, nullptr);

  std::vector<std::pair<uint64_t, uint64_t>> after1;
  for (int i = 0; i < 5; ++i) {
    auto r = s->Solve(req);
    ASSERT_TRUE(r.has_value() && r->sat);
    after1.emplace_back(r->assignments.at("x").ToU64().value_or(0),
                        r->assignments.at("c").ToU64().value_or(0));
  }

  s->RestoreSnapshot(snap);
  std::vector<std::pair<uint64_t, uint64_t>> after2;
  for (int i = 0; i < 5; ++i) {
    auto r = s->Solve(req);
    ASSERT_TRUE(r.has_value() && r->sat);
    after2.emplace_back(r->assignments.at("x").ToU64().value_or(0),
                        r->assignments.at("c").ToU64().value_or(0));
  }
  EXPECT_EQ(after1, after2);
}

TEST(SvppCraveTest, SimOnlyStillRejectsCrvConstructs) {
  CompileOptions sim_only;
  sim_only.features.enable_crv = false;
  auto res =
      CompileString("reject.sv", "class p; rand int x; endclass module m; endmodule", sim_only);
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, svpp::ErrorCode::kUnsupportedConstruct);
  EXPECT_EQ(res.error().CliExitCode(), svpp::ExitCode::kUnsupported);
}

TEST(SvppCraveTest, DirectIrOutOfBoundsAndInvalidSliceAndCastGuards) {
  using namespace svpp::ir;
  using svpp::sim::SolveRequest;
  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 77});

  auto mk = [](ConstraintExprVariant v) {
    return std::make_shared<ConstraintExpr>(
        ConstraintExpr{.node = std::move(v), .loc = svpp::SourceLoc::Unknown()});
  };

  // 1. Partial OOB slice (`x[11:4] == 8'h05` on 8-bit `x`) zero-extends cleanly instead of
  // throwing `z3::exception("invalid extract application")`.
  {
    SolveRequest req;
    req.adhoc_fields.push_back(
        RandFieldDecl{.name = "x", .width = 8, .is_signed = false, .qual = RandQualifier::kRand});
    ConstraintBlockIR blk;
    blk.name = "oob_slice";
    auto sl = mk(CSliceExpr{.base = mk(CVarRefExpr{"x", 8, false}), .msb = 11, .lsb = 4});
    auto eq = mk(CBinaryExpr{CBinaryOp::kEq, sl, mk(CConstExpr{svpp::Logic4::FromU64(8, 0x05)})});
    blk.items.push_back(ConstraintItem{.node = ConstraintExprItem{.expr = eq}});
    req.inline_constraints.push_back(std::move(blk));
    auto res = solver->Solve(req);
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    ASSERT_TRUE(res->sat);
    EXPECT_EQ((res->assignments.at("x").ToU64().value_or(0) >> 4u) & 0xFu, 0x5u);
  }

  // 2. Inverted slice (`msb < lsb`) returns clean runtime error instead of crashing Z3.
  {
    SolveRequest req;
    req.adhoc_fields.push_back(
        RandFieldDecl{.name = "x", .width = 8, .is_signed = false, .qual = RandQualifier::kRand});
    ConstraintBlockIR blk;
    blk.name = "bad_slice";
    auto sl = mk(CSliceExpr{.base = mk(CVarRefExpr{"x", 8, false}), .msb = 2, .lsb = 5});
    auto eq = mk(CBinaryExpr{CBinaryOp::kEq, sl, mk(CConstExpr{svpp::Logic4::FromU64(4, 0)})});
    blk.items.push_back(ConstraintItem{.node = ConstraintExprItem{.expr = eq}});
    req.inline_constraints.push_back(std::move(blk));
    auto res = solver->Solve(req);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, svpp::ErrorCode::kRuntime);
  }

  // 3. Oversized cast width (`target_width > 4096`) returns clean runtime error instead of
  // triggering Z3 vector overflow / SIGBUS.
  {
    SolveRequest req;
    req.adhoc_fields.push_back(
        RandFieldDecl{.name = "x", .width = 8, .is_signed = false, .qual = RandQualifier::kRand});
    ConstraintBlockIR blk;
    blk.name = "bad_cast";
    auto cs = mk(CCastExpr{.target_width = 1'000'000u,
                           .target_signed = false,
                           .operand = mk(CVarRefExpr{"x", 8, false})});
    auto eq = mk(CBinaryExpr{CBinaryOp::kEq, cs, mk(CConstExpr{svpp::Logic4::FromU64(32, 0)})});
    blk.items.push_back(ConstraintItem{.node = ConstraintExprItem{.expr = eq}});
    req.inline_constraints.push_back(std::move(blk));
    auto res = solver->Solve(req);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, svpp::ErrorCode::kRuntime);
  }
}

}  // namespace
