// =============================================================================
// tests/crv_cov/svpp_cdg_test.cpp — Closed-Loop CDG (`fc4sc_crave.hpp`) + MCP
// =============================================================================
//
// Exercises:
//   1. Closed-loop Coverage-Driven Generation (CDG) via `fc4sc_crave.hpp`
//      (`fc4sc::cross_hole_constraint`, `fc4sc::hole_constraint`,
//      `fc4sc::randomize_with_holes`) driving the real SystemVerilog
//      `tests/fixtures/systemc/rr_arbiter/rtl/rr_arbiter.sv` DUT inside
//      `svpp::sim::Kernel`, proving faster coverage closure vs unconstrained
//      random stimulus!
//   2. End-to-end SV CRV + Functional Coverage running inside `svpp_mcp`'s
//      27-tool JSON-RPC server (`coverage_summary` and `unsat_diagnostics`).
// =============================================================================

#include <gtest/gtest.h>

#include <cstdint>
#include <fc4sc_crave.hpp>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <vector>

// Verify CRAVE-07 fix: CRAVE no longer pollutes consumer TUs with an unprefixed `CHECK` macro.
#ifdef CHECK
#error "CRAVE-07 regression: unprefixed CHECK macro leaked from CRAVE headers"
#endif

#include "svpp/crave/crave_solver.hpp"
#include "svpp/fc4sc/fc4sc_collector.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/mcp/server.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

/// CRAVE transaction driving `rr_arbiter` (`req[3:0]`, `lock`).
/// Non-final subclass verifies CRAVE-06 (`virtual ~crv_object()` / `~crv_sequence_item()`).
class ArbiterTxn : public crave::crv_sequence_item {
 public:
  explicit ArbiterTxn(crave::crv_object_name /*name*/ = "arb_txn")
      : crave::crv_sequence_item(),
        req("req"),
        lock("lock"),
        c_domain("c_domain", req() >= 1 && req() <= 15 && lock() >= 0 && lock() <= 1) {}
  ~ArbiterTxn() override = default;
  crave::crv_variable<int> req;
  crave::crv_variable<int> lock;
  crave::crv_constraint c_domain;
};

/// FC4SC covergroup observing `rr_arbiter` inputs (`req`, `lock`) and output (`gnt`).
class ArbiterCg : public fc4sc::covergroup {
 public:
  int req_v = 0;
  int lock_v = 0;
  int gnt_v = 0;

  CG_CONS(ArbiterCg) {}

  void sample(int r, int l, int g) {
    req_v = r;
    lock_v = l;
    gnt_v = g;
    fc4sc::covergroup::sample();
  }

  // Cover all 15 non-zero request masks and both lock modes (30 cross bins) + all 4 grants.
  COVERPOINT(int, cp_req, req_v) {
    fc4sc::bin_array<int>("req",
                          std::vector<int>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15})
  };
  COVERPOINT(int, cp_lock, lock_v) { fc4sc::bin<int>("unlocked", 0), fc4sc::bin<int>("locked", 1) };
  COVERPOINT(int, cp_gnt, gnt_v) {
    fc4sc::bin<int>("g0", 1),
    fc4sc::bin<int>("g1", 2),
    fc4sc::bin<int>("g2", 4),
    fc4sc::bin<int>("g3", 8)
  };
  fc4sc::cross<int, int> cx_req_lock =
      fc4sc::cross<int, int>(this, "cx_req_lock", &cp_req, &cp_lock);
};

/// Runs `rr_arbiter.sv` inside `svpp::sim::Kernel` for up to `max_cycles`, returning
/// the cycle count at which `cx_req_lock` and `cp_gnt` both reach 100% coverage.
int RunArbiterClosure(const svpp::ir::SimDesign& design, bool use_cdg, uint32_t seed,
                      int max_cycles) {
  auto ctx = std::unique_ptr<fc4sc::global>(fc4sc::global::create_new_context());
  ArbiterCg cg("arb_cg", __FILE__, __LINE__, ctx.get());

  // Use per-thread Z3 backend and deterministic per-run PRNG (CRAVE-02/04).
  crave::ScopedSolverBackendGuard backend_guard(crave::Z3);
  std::mt19937 rng(seed);
  crave::ScopedRngGuard rng_guard(&rng);

  ArbiterTxn txn;

  const auto clk_id = design.FindSignal("rr_arbiter.clk");
  const auto rst_id = design.FindSignal("rr_arbiter.rst_n");
  const auto req_id = design.FindSignal("rr_arbiter.req");
  const auto lock_id = design.FindSignal("rr_arbiter.lock");
  const auto gnt_id = design.FindSignal("rr_arbiter.gnt");
  if (!clk_id || !rst_id || !req_id || !lock_id || !gnt_id) {
    return -1;
  }

  svpp::sim::Kernel kernel(
      design, svpp::sim::RunOptions{.max_time = static_cast<uint64_t>(max_cycles * 10 + 40)});
  int closed_cycle = max_cycles + 1;

  // Reset pulse at t=0..10.
  kernel.ScheduleAfterDelay(0, [&]() {
    (void)kernel.ExternalDeposit(*clk_id, svpp::Logic4::Zero(1, false));
    (void)kernel.ExternalDeposit(*rst_id, svpp::Logic4::Zero(1, false));
    (void)kernel.ExternalDeposit(*req_id, svpp::Logic4::Zero(4, false));
    (void)kernel.ExternalDeposit(*lock_id, svpp::Logic4::Zero(1, false));
  });
  kernel.ScheduleAfterDelay(
      5, [&]() { (void)kernel.ExternalDeposit(*clk_id, svpp::Logic4::FromU64(1, 1, false)); });
  kernel.ScheduleAfterDelay(10, [&]() {
    (void)kernel.ExternalDeposit(*clk_id, svpp::Logic4::Zero(1, false));
    (void)kernel.ExternalDeposit(*rst_id, svpp::Logic4::FromU64(1, 1, false));
  });

  // Drive stimulus on each negedge (t = 10 + 10*c), sample DUT gnt on posedge (t = 15 + 10*c).
  for (int c = 0; c < max_cycles; ++c) {
    const uint64_t t_drive = static_cast<uint64_t>(10 + c * 10);
    const uint64_t t_pos = t_drive + 5U;
    const uint64_t t_fall = t_drive + 10U;

    kernel.ScheduleAfterDelay(t_drive, [&, c]() {
      if (closed_cycle <= max_cycles) {
        return;
      }
      bool ok = false;
      if (use_cdg) {
        // Closed-loop CDG via `fc4sc_crave.hpp`: target uncovered `(req, lock)` cross tuples!
        ok = fc4sc::randomize_with_holes(
            txn, fc4sc::cross_hole_constraint(cg.cx_req_lock, txn.req, txn.lock));
      } else {
        ok = txn.randomize();
      }
      if (!ok) {
        return;
      }
      (void)kernel.ExternalDeposit(
          *req_id,
          svpp::Logic4::FromU64(4, static_cast<uint64_t>(static_cast<int>(txn.req)), false));
      (void)kernel.ExternalDeposit(
          *lock_id,
          svpp::Logic4::FromU64(1, static_cast<uint64_t>(static_cast<int>(txn.lock)), false));
      (void)c;
    });

    kernel.ScheduleAfterDelay(t_pos, [&, c]() {
      if (closed_cycle <= max_cycles) {
        return;
      }
      (void)kernel.ExternalDeposit(*clk_id, svpp::Logic4::FromU64(1, 1, false));
      kernel.ScheduleReadOnlySynch([&, c]() {
        const auto gnt_val = kernel.State().ReadEffective(*gnt_id);
        const auto req_val = kernel.State().ReadEffective(*req_id);
        const auto lock_val = kernel.State().ReadEffective(*lock_id);
        if (!gnt_val || !req_val || !lock_val) {
          return;
        }
        const int g = static_cast<int>(gnt_val->ToU64().value_or(0));
        const int r = static_cast<int>(req_val->ToU64().value_or(0));
        const int l = static_cast<int>(lock_val->ToU64().value_or(0));
        cg.sample(r, l, g);
        if (cg.cx_req_lock.get_inst_coverage() >= 100.0 && cg.cp_gnt.get_inst_coverage() >= 100.0) {
          closed_cycle = c + 1;
          kernel.RequestFinish();
        }
      });
    });

    kernel.ScheduleAfterDelay(
        t_fall, [&]() { (void)kernel.ExternalDeposit(*clk_id, svpp::Logic4::Zero(1, false)); });
  }

  auto run = kernel.Run();
  EXPECT_TRUE(run.has_value());

  return closed_cycle;
}

TEST(SvppCdgTest, ClosedLoopCdgClosesArbiterCrossFasterThanUnconstrained) {
  const std::filesystem::path rtl = std::filesystem::path(SVPP_SOURCE_DIR) /
                                    "tests/fixtures/systemc/rr_arbiter/rtl/rr_arbiter.sv";
  ASSERT_TRUE(std::filesystem::exists(rtl)) << rtl;

  auto design = svpp::frontend::CompileFiles({rtl});
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  constexpr int kMaxCycles = 200;
  const int cdg_cycles = RunArbiterClosure(*design, /*use_cdg=*/true, /*seed=*/7, kMaxCycles);
  const int rand_cycles = RunArbiterClosure(*design, /*use_cdg=*/false, /*seed=*/7, kMaxCycles);

  // 30 cross bins: closed-loop CDG must close in ~30 cycles (strictly <= 35),
  // whereas coupon-collector unconstrained random takes ~100+ cycles!
  EXPECT_LE(cdg_cycles, 35) << "CDG closed in " << cdg_cycles << " cycles";
  EXPECT_LT(cdg_cycles, rand_cycles)
      << "CDG (" << cdg_cycles << ") should close strictly faster than random (" << rand_cycles
      << ")";
}

TEST(SvppCdgTest, McpToolsReportCoverageSummaryAndUnsatDiagnostics) {
  svpp::mcp::SessionFactories factories;
  factories.create_solver = [](uint32_t seed, std::string_view solver_name) {
    svpp::crave_adapter::CraveOptions opts;
    opts.seed = seed;
    opts.backend = svpp::crave_adapter::ParseCraveBackend(solver_name)
                       .value_or(svpp::crave_adapter::CraveBackend::kZ3);
    return svpp::crave_adapter::CreateCraveSolver(opts);
  };
  factories.create_coverage = []() { return svpp::fc4sc_adapter::CreateFc4scCollector(); };

  svpp::mcp::McpServer server(std::nullopt, std::move(factories));

  // Verify tools/list exposes both new tools (27 total).
  auto r_list = server.HandleLine(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
  ASSERT_TRUE(r_list.has_value());
  EXPECT_NE(r_list->find("coverage_summary"), std::string::npos);
  EXPECT_NE(r_list->find("unsat_diagnostics"), std::string::npos);

  // Open an inline SV session that hits coverage + illegal_bins + an UNSAT randomize().
  const std::string open_req =
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"session_open","arguments":{"seed":11,"solver":"z3","source":"class P; rand bit [3:0] x; constraint c_lo { x < 4; } constraint c_hi { x > 10; } endclass module top; covergroup cg with function sample(int v); cp: coverpoint v { bins ok = {1}; illegal_bins bad = {9}; } endgroup P p; cg c; int ok; initial begin p = new(); c = new(); c.sample(1); c.sample(9); ok = p.randomize(); end endmodule"}}})";
  auto r_open = server.HandleLine(open_req);
  ASSERT_TRUE(r_open.has_value());
  EXPECT_NE(r_open->find("sess-1"), std::string::npos) << *r_open;

  auto r_run = server.HandleLine(
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sim_run","arguments":{"session_id":"sess-1","max_time":20}}})");
  ASSERT_TRUE(r_run.has_value());

  auto r_cov = server.HandleLine(
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"coverage_summary","arguments":{"session_id":"sess-1"}}})");
  ASSERT_TRUE(r_cov.has_value());
  EXPECT_NE(r_cov->find("100.0"), std::string::npos) << *r_cov;
  EXPECT_NE(r_cov->find("illegal_hits"), std::string::npos) << *r_cov;
  EXPECT_NE(r_cov->find("bad"), std::string::npos) << *r_cov;

  auto r_unsat = server.HandleLine(
      R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"unsat_diagnostics","arguments":{"session_id":"sess-1"}}})");
  ASSERT_TRUE(r_unsat.has_value());
  EXPECT_NE(r_unsat->find("crave:Z3"), std::string::npos) << *r_unsat;
  EXPECT_NE(r_unsat->find("c_lo"), std::string::npos) << *r_unsat;
  EXPECT_NE(r_unsat->find("c_hi"), std::string::npos) << *r_unsat;
}

TEST(SvppCdgTest, ForkFixesRandvBridgeAndDuplicateScopeException) {
  // FC4SC-08: duplicate instance name in same context must throw catchable std::invalid_argument
  // (instead of executing bare `throw;` -> `std::terminate()`).
  {
    auto ctx = std::unique_ptr<fc4sc::global>(fc4sc::global::create_new_context());
    ArbiterCg cg1("dup_cg", __FILE__, __LINE__, ctx.get());
    EXPECT_THROW(ArbiterCg("dup_cg", __FILE__, __LINE__, ctx.get()), std::invalid_argument);
  }

  // FC4SC-12: `fc4sc::hole_constraint` and `fc4sc::cross_hole_constraint` must unwrap
  // `crave::randv<int>` cleanly via `as_crave_term()`.
  {
    auto ctx = std::unique_ptr<fc4sc::global>(fc4sc::global::create_new_context());
    ArbiterCg cg("randv_cg", __FILE__, __LINE__, ctx.get());
    crave::ScopedSolverBackendGuard backend_guard(crave::Z3);
    std::mt19937 rng(42);
    crave::ScopedRngGuard rng_guard(&rng);

    crave::rand_obj obj;
    crave::randv<int> req(&obj);
    crave::randv<int> lock(&obj);
    auto hole_expr = fc4sc::hole_constraint(req, cg.cp_req);
    auto cross_expr = fc4sc::cross_hole_constraint(cg.cx_req_lock, req, lock);
    crave::Generator gen;
    gen(hole_expr)(cross_expr);
    ASSERT_TRUE(gen.next());
    const int r = static_cast<int>(req);
    const int l = static_cast<int>(lock);
    EXPECT_GE(r, 1);
    EXPECT_LE(r, 15);
    EXPECT_GE(l, 0);
    EXPECT_LE(l, 1);
  }
}

}  // namespace
