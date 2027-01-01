/// @file svpp_sva_fastpath_test.cpp
/// @brief Verification and scale benchmark for the `<= 64`-bit 4-state SVA
///        fastpath and deterministic parallel Observed SVA dispatch:
///        - Single-cycle `kBool`, `|->`, and `|=>` with 4-state `X`/`Z`,
///          64-bit wide expressions, and signed comparisons
///        - Live-state `disable iff` vs. Preponed-state sampled antecedent and
///          consequent, async disable clearing pending `|=>`, `$assertkill`,
///          `$assertoff`, and `Kernel::ApplyAssertionControl` (`vpi_control`)
///        - Vacuous vs. non-vacuous accounting, `cover property` non-vacuity,
///          pass/fail action blocks, mutating-action dependency ordering, and
///          VPI-style `PhaseHook::OnAssertionEvent` callback determinism
///        - 2,000-SVA x 500-cycle `kCpuScalar` vs. `kCpuParallel (4T)`
///          bit-identity & wall-clock / `sva_eval_ns` benchmark

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::sim::AssertionControlOp;
using svpp::sim::AssertionEvent;
using svpp::sim::AssertionOutcome;
using svpp::sim::AssertionStats;
using svpp::sim::BackendKind;
using svpp::sim::Kernel;
using svpp::sim::PhaseHook;
using svpp::sim::ProfileReport;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;

struct RecordedEvent {
  uint64_t time = 0;
  uint32_t cycle = 0;
  std::string label;
  std::string kind;
  AssertionOutcome outcome = AssertionOutcome::kPass;
  std::string message;

  bool operator==(const RecordedEvent&) const noexcept = default;
};

class AssertionEventRecorder final : public PhaseHook {
 public:
  explicit AssertionEventRecorder(bool want_vacuous) : want_vacuous_(want_vacuous) {}

  [[nodiscard]] bool WantsVacuousAssertionEvents() const noexcept override { return want_vacuous_; }

  void OnAssertionEvent(const AssertionEvent& ev) override {
    events.push_back(RecordedEvent{
        .time = ev.time,
        .cycle = ev.cycle,
        .label = ev.label,
        .kind = ev.kind,
        .outcome = ev.outcome,
        .message = ev.message,
    });
  }

  std::vector<RecordedEvent> events;

 private:
  bool want_vacuous_ = false;
};

svpp::Result<RunResult> CompileAndRun(std::string_view sv, BackendKind backend,
                                      uint32_t threads = 4u, PhaseHook* hook = nullptr,
                                      ProfileReport* out_profile = nullptr) {
  auto design = svpp::frontend::CompileString("sva_fastpath.sv", std::string(sv));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions opts;
  opts.backend = backend;
  opts.threads = threads;
  opts.profile.phase_profile = (out_profile != nullptr);
  Kernel kernel(*design, opts);
  if (hook != nullptr) {
    kernel.SetPhaseHook(hook);
  }
  auto res = kernel.Run();
  if (res.has_value() && out_profile != nullptr) {
    *out_profile = kernel.CaptureProfileReport();
  }
  return res;
}

std::optional<AssertionStats> FindStats(const RunResult& res, std::string_view label_substr) {
  for (const auto& st : res.assertion_stats) {
    if (st.label.find(label_substr) != std::string::npos) {
      return st;
    }
  }
  return std::nullopt;
}

void ExpectResultsBitIdentical(const RunResult& scalar, const RunResult& parallel) {
  EXPECT_EQ(scalar.stdout_text, parallel.stdout_text);
  EXPECT_EQ(scalar.assertions_passed, parallel.assertions_passed);
  EXPECT_EQ(scalar.assertions_failed, parallel.assertions_failed);
  EXPECT_EQ(scalar.assertions_failed_unhandled, parallel.assertions_failed_unhandled);
  EXPECT_EQ(scalar.assertions_vacuous, parallel.assertions_vacuous);
  EXPECT_EQ(scalar.assertions_covered, parallel.assertions_covered);
  EXPECT_EQ(scalar.assertions_disabled, parallel.assertions_disabled);
  EXPECT_EQ(scalar.assertions_killed, parallel.assertions_killed);
  EXPECT_EQ(scalar.error_count, parallel.error_count);
  EXPECT_EQ(scalar.fatal_count, parallel.fatal_count);

  ASSERT_EQ(scalar.assertion_stats.size(), parallel.assertion_stats.size());
  for (size_t i = 0; i < scalar.assertion_stats.size(); ++i) {
    const auto& a = scalar.assertion_stats[i];
    const auto& b = parallel.assertion_stats[i];
    EXPECT_EQ(a.label, b.label) << "stats index " << i;
    EXPECT_EQ(a.kind, b.kind) << "stats index " << i;
    EXPECT_EQ(a.attempts, b.attempts) << "stats " << a.label;
    EXPECT_EQ(a.nonvacuous_pass_count, b.nonvacuous_pass_count) << "stats " << a.label;
    EXPECT_EQ(a.vacuous_pass_count, b.vacuous_pass_count) << "stats " << a.label;
    EXPECT_EQ(a.fail_count, b.fail_count) << "stats " << a.label;
    EXPECT_EQ(a.cover_count, b.cover_count) << "stats " << a.label;
    EXPECT_EQ(a.disabled_count, b.disabled_count) << "stats " << a.label;
    EXPECT_EQ(a.killed_count, b.killed_count) << "stats " << a.label;
    EXPECT_EQ(a.pass_action_count, b.pass_action_count) << "stats " << a.label;
    EXPECT_EQ(a.fail_action_count, b.fail_action_count) << "stats " << a.label;
  }

  ASSERT_EQ(scalar.assertion_events.size(), parallel.assertion_events.size());
  for (size_t i = 0; i < scalar.assertion_events.size(); ++i) {
    const auto& a = scalar.assertion_events[i];
    const auto& b = parallel.assertion_events[i];
    EXPECT_EQ(a.time, b.time) << "event " << i;
    EXPECT_EQ(a.cycle, b.cycle) << "event " << i;
    EXPECT_EQ(a.label, b.label) << "event " << i;
    EXPECT_EQ(a.kind, b.kind) << "event " << i;
    EXPECT_EQ(a.outcome, b.outcome) << "event " << i;
    EXPECT_EQ(a.message, b.message) << "event " << i;
  }
}

// =============================================================================
// 1. Single-Cycle kBool, |->, |=> with 4-State X/Z, 64-bit & Signed Semantics
// =============================================================================

TEST(SvppSvaFastpathTest, FourStateXZ64BitAndSignedComparisons) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic [3:0] ante4 = 4'b0000;
      logic conseq1 = 1'b0;
      logic [63:0] u64_a = 64'h0;
      logic [63:0] u64_b = 64'h0;
      logic signed [63:0] s64_a = 64'sd0;
      logic signed [63:0] s64_b = 64'sd0;
      logic signed [7:0] s8_a = -8'sd10;
      logic signed [7:0] s8_b = 8'sd5;

      always #5 clk = ~clk;

      p_bool_xz:   assert property (@(posedge clk) conseq1);
      p_ov_xz:     assert property (@(posedge clk) ante4 |-> conseq1);
      p_nov_xz:    assert property (@(posedge clk) ante4 |=> conseq1);
      p_u64_wide:  assert property (@(posedge clk)
                     ((u64_a + 64'h1) == u64_b) |-> (((u64_a ^ u64_b) & 64'hFFFF_FFFF_FFFF_FFFF) != 64'h0));
      p_signed_lt: assert property (@(posedge clk) (s64_a < s64_b) && (s8_a < s8_b));

      task automatic step();
        @(negedge clk);
      endtask

      initial begin
        // Cycle 1: ante4 = 4'b00zx (no known 1 bit => false => vacuous), conseq1 = 1'bx (fail for kBool).
        ante4 = 4'b00zx;
        conseq1 = 1'bx;
        u64_a = 64'hFFFF_FFFF_FFFF_FFFE;
        u64_b = 64'hFFFF_FFFF_FFFF_FFFF;
        s64_a = -64'sd100;
        s64_b = 64'sd50;
        step();

        // Cycle 2: ante4 = 4'b010x (known 1 bit => true!), conseq1 = 1'bz (fail for kBool and |->).
        // Also spawns pending |=> for cycle 3!
        ante4 = 4'b010x;
        conseq1 = 1'bz;
        u64_a = 64'h8000_0000_0000_0000;
        u64_b = 64'h8000_0000_0000_0001;
        s64_a = 64'sd10;
        s64_b = -64'sd5;  // signed_lt fails!
        step();

        // Cycle 3: ante4 = 4'bxxxx (vacuous for cycle 3), conseq1 = 1'b1 (resolves cycle 2's |=> as PASS!).
        ante4 = 4'bxxxx;
        conseq1 = 1'b1;
        u64_a = 64'h0;
        u64_b = 64'h2;  // u64_wide vacuous!
        s64_a = -64'sd1;
        s64_b = 64'sd0;
        step();

        // Cycle 4: ante4 = 4'b0001, conseq1 = 1'b1 (|-> pass, spawns |=> for cycle 5).
        ante4 = 4'b0001;
        conseq1 = 1'b1;
        step();

        // Cycle 5: ante4 = 4'b0000 (vacuous), conseq1 = 1'bx (cycle 4's |=> FAILS on X consequent!).
        ante4 = 4'b0000;
        conseq1 = 1'bx;
        step();

        $finish;
      end
    endmodule
  )sv";

  auto scalar = CompileAndRun(kSv, BackendKind::kCpuScalar, 1u);
  auto parallel = CompileAndRun(kSv, BackendKind::kCpuParallel, 4u);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().Format();
  ASSERT_TRUE(parallel.has_value()) << parallel.error().Format();
  ExpectResultsBitIdentical(*scalar, *parallel);

  const auto st_bool = FindStats(*scalar, "p_bool_xz");
  ASSERT_TRUE(st_bool.has_value());
  EXPECT_EQ(st_bool->attempts, 5u);
  EXPECT_EQ(st_bool->nonvacuous_pass_count, 2u);  // cycles 3, 4
  EXPECT_EQ(st_bool->fail_count, 3u);             // cycles 1 (x), 2 (z), 5 (x)

  const auto st_ov = FindStats(*scalar, "p_ov_xz");
  ASSERT_TRUE(st_ov.has_value());
  EXPECT_EQ(st_ov->attempts, 5u);
  EXPECT_EQ(st_ov->vacuous_pass_count, 3u);       // cycles 1 (00zx), 3 (xxxx), 5 (0000)
  EXPECT_EQ(st_ov->nonvacuous_pass_count, 1u);    // cycle 4
  EXPECT_EQ(st_ov->fail_count, 1u);               // cycle 2 (ante=010x, conseq=z)

  const auto st_nov = FindStats(*scalar, "p_nov_xz");
  ASSERT_TRUE(st_nov.has_value());
  EXPECT_EQ(st_nov->attempts, 5u);
  EXPECT_EQ(st_nov->vacuous_pass_count, 3u);      // cycles 1, 3, 5
  EXPECT_EQ(st_nov->nonvacuous_pass_count, 1u);   // cycle 2 -> resolved cycle 3 (conseq=1)
  EXPECT_EQ(st_nov->fail_count, 1u);              // cycle 4 -> resolved cycle 5 (conseq=x)

  const auto st_u64 = FindStats(*scalar, "p_u64_wide");
  ASSERT_TRUE(st_u64.has_value());
  EXPECT_EQ(st_u64->nonvacuous_pass_count, 2u);   // cycles 1, 2
  EXPECT_EQ(st_u64->vacuous_pass_count, 3u);      // cycles 3, 4, 5
  EXPECT_EQ(st_u64->fail_count, 0u);

  const auto st_sg = FindStats(*scalar, "p_signed_lt");
  ASSERT_TRUE(st_sg.has_value());
  EXPECT_EQ(st_sg->nonvacuous_pass_count, 4u);
  EXPECT_EQ(st_sg->fail_count, 1u);               // cycle 2
}

// =============================================================================
// 2. Live `disable iff` vs. Preponed Antecedent/Consequent & Pending `|=>` Clear
// =============================================================================

TEST(SvppSvaFastpathTest, LiveDisableIffVsPreponedSamplingAndAsyncAbort) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      int cyc = 0;

      always #5 clk = ~clk;

      // NBA updates on posedge clk: Preponed sees OLD values, live state sees NEW values!
      always @(posedge clk) begin
        cyc <= cyc + 1;
        case (cyc)
          0: begin
            // Preponed at cyc 0: req=0, ack=0 => vacuous.
            // Schedule req=1, ack=0 for Preponed at cyc 1.
            req <= 1'b1;
            ack <= 1'b0;
          end
          1: begin
            // Preponed at cyc 1: req=1, ack=0 => p_ov MUST see req=1, ack=0 (or disabled if rst=1 live).
            // Here rst stays 0, so p_nov spawns pending |=> for cyc 2!
            // Schedule ack=0 for cyc 2 (would fail unless async disabled between cyc 1 and 2!).
            req <= 1'b0;
            ack <= 1'b0;
          end
          2: begin
            // Preponed at cyc 2: req=0, ack=0 (pending |=> was async-aborted before cyc 2!).
            // Schedule req=1, ack=0 for cyc 3.
            req <= 1'b1;
            ack <= 1'b0;
          end
          3: begin
            // At cyc 3 posedge, Preponed has rst=0, req=1, ack=0.
            // NBA sets rst <= 1'b1 in SAME timestep -> live state has rst=1 in Observed!
            // IEEE 1800 §16.12.1: `disable iff (rst)` reads LIVE state => MUST disable at cyc 3!
            rst <= 1'b1;
            req <= 1'b0;
            ack <= 1'b0;
          end
          4: begin
            // Release rst for cyc 4, drive req=1, ack=1.
            rst <= 1'b0;
            req <= 1'b1;
            ack <= 1'b1;
          end
          5: begin
            // Preponed at cyc 5: req=1, ack=1 => p_ov PASSES, p_nov spawns pending |=> for cyc 6.
            // NBA flips ack <= 1'b0 in SAME timestep; p_ov MUST still pass on Preponed ack=1!
            req <= 1'b0;
            ack <= 1'b0;
          end
          6: begin
            // Preponed at cyc 6: ack=0 => pending |=> from cyc 5 FAILS!
            // (Unless $assertoff was active? No, $assertoff is tested separately below.)
          end
          default: ;
        endcase
      end

      // Pulse async reset between cyc 1 (t=15) and cyc 2 (t=25) to abort pending |=>!
      initial begin
        #18 rst = 1'b1;
        #2  rst = 1'b0;
        #65 $finish;
      end

      p_ov_live_dis:  assert property (@(posedge clk) disable iff (rst) req |-> ack);
      p_nov_live_dis: assert property (@(posedge clk) disable iff (rst) req |=> ack);
    endmodule
  )sv";

  auto scalar = CompileAndRun(kSv, BackendKind::kCpuScalar, 1u);
  auto parallel = CompileAndRun(kSv, BackendKind::kCpuParallel, 4u);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().Format();
  ASSERT_TRUE(parallel.has_value()) << parallel.error().Format();
  ExpectResultsBitIdentical(*scalar, *parallel);

  const auto st_ov = FindStats(*scalar, "p_ov_live_dis");
  ASSERT_TRUE(st_ov.has_value());
  // cyc 0: vacuous; cyc 1: fail (req=1, ack=0); cyc 2: vacuous; cyc 3: disabled via live rst=1;
  // cyc 4: disabled? No, at cyc 4 NBA sets rst<=0 so live rst=0, Preponed req=0 => vacuous;
  // cyc 5: pass (Preponed req=1, ack=1 despite NBA ack<=0); cyc 6+: vacuous.
  EXPECT_EQ(st_ov->nonvacuous_pass_count, 1u);
  EXPECT_EQ(st_ov->fail_count, 1u);

  const auto st_nov = FindStats(*scalar, "p_nov_live_dis");
  ASSERT_TRUE(st_nov.has_value());
  // cyc 1 spawns pending |=> -> asynchronously aborted at t=18 (disabled_count == 1, no fail at cyc 2!).
  // cyc 3 disabled via live rst=1 -> does NOT spawn pending |=>!
  // cyc 5 spawns pending |=> -> fails at cyc 6 (Preponed ack=0).
  EXPECT_EQ(st_nov->disabled_count, 1u);
  EXPECT_EQ(st_nov->fail_count, 1u);
  EXPECT_EQ(st_nov->nonvacuous_pass_count, 0u);
}

TEST(SvppSvaFastpathTest, AssertKillOffAndVpiControlClearPendingNonOverlap) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;

      always #5 clk = ~clk;

      p_nov_ctl: assert property (@(posedge clk) req |=> ack);

      initial begin
        // Tick 1 (t=5): req=1 -> spawns pending |=>.
        req = 1'b1; ack = 1'b0;
        @(posedge clk);
        // Kill mid-flight before Tick 2 via $assertkill (also disables new attempts).
        #1 $assertkill;
        req = 1'b0; ack = 1'b0;
        @(posedge clk);  // Tick 2 (t=15): pending was killed -> ZERO fail!

        // Re-enable, spawn pending |=> at Tick 3, then $assertoff before Tick 4:
        // IEEE 1800 §20.11: $assertoff blocks NEW attempts, existing pending |=> MUST resolve!
        #1 $asserton;
        req = 1'b1; ack = 1'b0;
        @(posedge clk);  // Tick 3 (t=25): spawns pending |=>.
        #1 $assertoff;
        req = 1'b1; ack = 1'b1;
        @(posedge clk);  // Tick 4 (t=35): pending resolves PASS (ack=1), no new attempt spawned!
        req = 1'b0; ack = 1'b0;
        @(posedge clk);  // Tick 5 (t=45): no pending -> ZERO fail!

        // Re-enable and spawn pending |=> at Tick 6 (t=55); host calls vpi_control kKill at t=57!
        #1 $asserton;
        req = 1'b1; ack = 1'b0;
        @(posedge clk);  // Tick 6 (t=55): spawns pending |=>.
        #2;              // t=57: host kills via ApplyAssertionControl(kKill)
        req = 1'b0; ack = 1'b0;
        @(posedge clk);  // Tick 7 (t=65): pending killed by vpi_control -> ZERO fail!
        #1 $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_nov_ctl.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  for (auto backend : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = 4u;
    Kernel kernel(*design, opts);
    ASSERT_TRUE(kernel.RunUntil(57u).has_value());
    EXPECT_TRUE(kernel.ApplyAssertionControl(AssertionControlOp::kKill, 0u));
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 0u);
    EXPECT_EQ(res->assertions_passed, 1u);
    EXPECT_EQ(res->assertions_killed, 2u);
    const auto st = FindStats(*res, "p_nov_ctl");
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->killed_count, 2u);
    EXPECT_EQ(st->nonvacuous_pass_count, 1u);
    EXPECT_EQ(st->fail_count, 0u);
  }
}

// =============================================================================
// 3. Vacuity, Cover Property, Action Blocks, Mutating Action Order & VPI Hook
// =============================================================================

TEST(SvppSvaFastpathTest, CoverVacuityActionsHookOrderAndMutatingActionDependency) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      logic trip_disable = 1'b0;
      int pass_hits = 0;
      int fail_hits = 0;
      int cov_hits = 0;

      always #5 clk = ~clk;

      // 40 assertions so kCpuParallel (>= 32 ticks) engages parallel evaluation!
      // Assertion 0 mutates `trip_disable` in its fail action block; later assertions
      // check `disable iff (trip_disable)` and MUST observe the mutation deterministically!
      p_mutator: assert property (@(posedge clk) req |-> ack)
        pass_hits = pass_hits + 1;
        else begin
          fail_hits = fail_hits + 1;
          trip_disable = 1'b1;
        end

      genvar i;
      generate
        for (i = 0; i < 20; i = i + 1) begin : g_ov
          p_ov: assert property (@(posedge clk) disable iff (trip_disable) req |-> ack);
        end
        for (i = 0; i < 15; i = i + 1) begin : g_nov
          p_nov: assert property (@(posedge clk) disable iff (trip_disable) req |=> ack);
        end
        for (i = 0; i < 5; i = i + 1) begin : g_cov
          c_ov: cover property (@(posedge clk) req |-> ack)
            cov_hits = cov_hits + 1;
        end
      endgenerate

      initial begin
        $assertvacuousoff;
        // Cycle 1: vacuous (req=0) -> cover must NOT hit, pass_hits must stay 0!
        req = 1'b0; ack = 1'b0;
        @(negedge clk);
        // Cycle 2: req=1, ack=1 -> non-vacuous pass & cover hit, spawns 15 pending |=>!
        req = 1'b1; ack = 1'b1;
        @(negedge clk);
        // Cycle 3: req=1, ack=0 -> p_mutator FAILS and sets trip_disable=1!
        // All 20 g_ov and 15 g_nov MUST see live trip_disable=1 (aborted pending |=>, zero fail!).
        req = 1'b1; ack = 1'b0;
        @(negedge clk);
        // Cycle 4: clear trip_disable, req=0, ack=0 -> vacuous.
        trip_disable = 1'b0;
        req = 1'b0; ack = 1'b0;
        @(negedge clk);
        $display("ACTS p=%0d f=%0d c=%0d", pass_hits, fail_hits, cov_hits);
        $finish;
      end
    endmodule
  )sv";

  AssertionEventRecorder rec_scalar(/*want_vacuous=*/true);
  AssertionEventRecorder rec_parallel(/*want_vacuous=*/true);

  auto scalar = CompileAndRun(kSv, BackendKind::kCpuScalar, 1u, &rec_scalar);
  auto parallel = CompileAndRun(kSv, BackendKind::kCpuParallel, 4u, &rec_parallel);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().Format();
  ASSERT_TRUE(parallel.has_value()) << parallel.error().Format();

  ExpectResultsBitIdentical(*scalar, *parallel);
  EXPECT_EQ(rec_scalar.events, rec_parallel.events);
  EXPECT_NE(scalar->stdout_text.find("ACTS p=1 f=1 c=5"), std::string::npos)
      << scalar->stdout_text;
  // Only p_mutator failed at cycle 3; all 20 g_ov + 15 g_nov saw live trip_disable=1!
  EXPECT_EQ(scalar->assertions_failed, 1u);
  EXPECT_EQ(scalar->assertions_disabled, 15u);
  EXPECT_EQ(scalar->assertions_covered, 5u);
  // Hook received vacuous events as well because WantsVacuousAssertionEvents() == true.
  EXPECT_GT(rec_scalar.events.size(), scalar->assertion_events.size());
}

// =============================================================================
// 3b. PhaseHook::OnAssertionEvent Same-Tick Control & State Mutation Soundness
// =============================================================================

class MutatingAssertionHook final : public PhaseHook {
 public:
  MutatingAssertionHook(Kernel* kernel, std::vector<uint32_t> disable_aids)
      : kernel_(kernel), disable_aids_(std::move(disable_aids)) {}

  void OnAssertionEvent(const AssertionEvent& ev) override {
    events.push_back(RecordedEvent{
        .time = ev.time,
        .cycle = ev.cycle,
        .label = ev.label,
        .kind = ev.kind,
        .outcome = ev.outcome,
        .message = ev.message,
    });
    if (kernel_ != nullptr && !triggered_ && ev.outcome == AssertionOutcome::kFail &&
        ev.label.find("p_trigger") != std::string::npos) {
      triggered_ = true;
      // Disable monitors 1..20 (|->, no disable iff) via vpi_control before they commit.
      for (uint32_t aid : disable_aids_) {
        EXPECT_TRUE(kernel_->ApplyAssertionControl(AssertionControlOp::kDisable, aid));
      }
      // Mutate live `rst` so monitors 21..39 (|=> with `disable iff (rst)`) abort cleanly.
      const auto dep = kernel_->DepositSignal("top.rst", svpp::Logic4::FromU64(1u, 1u));
      EXPECT_TRUE(dep.has_value()) << (dep.has_value() ? "" : dep.error().Format());
    }
  }

  std::vector<RecordedEvent> events;

 private:
  Kernel* kernel_ = nullptr;
  std::vector<uint32_t> disable_aids_;
  bool triggered_ = false;
};

TEST(SvppSvaFastpathTest, HookOnAssertionEventMutatesControlAndStateDeterministically) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;

      always #5 clk = ~clk;

      // 40 fast-certified assertions (>= kMinParallelSvaTicks=32) with NO action blocks
      // so ONLY PhaseHook::OnAssertionEvent can mutate control / live state mid-tick!
      p_trigger: assert property (@(posedge clk) req |-> ack);

      genvar i;
      generate
        // Monitors 1..20 have no `disable iff` so ONLY ApplyAssertionControl(kDisable) suppresses them.
        for (i = 0; i < 20; i = i + 1) begin : g_ov
          p_ov: assert property (@(posedge clk) req |-> ack);
        end
        // Monitors 21..39 depend on live `rst` so ONLY DepositSignal("top.rst", 1) aborts them.
        for (i = 0; i < 19; i = i + 1) begin : g_nov
          p_nov: assert property (@(posedge clk) disable iff (rst) req |=> ack);
        end
      endgenerate

      initial begin
        // Cycle 1: req=1, ack=1 -> p_trigger + 20 g_ov pass, 19 g_nov spawn pending |=>.
        req = 1'b1; ack = 1'b1;
        @(negedge clk);
        // Cycle 2: req=1, ack=0 -> p_trigger fails; OnAssertionEvent disables g_ov[0..19]
        // and deposits rst=1 to abort all 19 pending g_nov before they commit!
        req = 1'b1; ack = 1'b0;
        @(negedge clk);
        // Cycle 3: rst remains 1 -> no further failures.
        req = 1'b1; ack = 1'b0;
        @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_hook_mut.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 40u);
  ASSERT_NE(design->assertions[0].label.find("p_trigger"), std::string::npos);
  std::vector<uint32_t> ov_aids;
  for (uint32_t aid = 0u; aid < design->assertions.size(); ++aid) {
    if (design->assertions[aid].label.find("p_ov") != std::string::npos) {
      ov_aids.push_back(aid);
    }
  }
  ASSERT_EQ(ov_aids.size(), 20u);

  auto run_with_hook = [&](BackendKind backend,
                           uint32_t threads) -> std::pair<RunResult, std::vector<RecordedEvent>> {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = threads;
    Kernel kernel(*design, opts);
    MutatingAssertionHook hook(&kernel, ov_aids);
    kernel.SetPhaseHook(&hook);
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    return {res.value_or(RunResult{}), std::move(hook.events)};
  };

  const auto [res_scalar, ev_scalar] = run_with_hook(BackendKind::kCpuScalar, 1u);
  const auto [res_parallel, ev_parallel] = run_with_hook(BackendKind::kCpuParallel, 4u);

  ExpectResultsBitIdentical(res_scalar, res_parallel);
  EXPECT_EQ(ev_scalar, ev_parallel);
  // Cycle 1: 21 passes (p_trigger + 20 g_ov). Cycle 2: only p_trigger fails; 20 g_ov disabled
  // by ApplyAssertionControl(kDisable) and 19 pending g_nov aborted by live rst=1!
  // Cycle 3: p_trigger fails again (rst only disables g_ov/g_nov).
  EXPECT_EQ(res_scalar.assertions_passed, 21u);
  EXPECT_EQ(res_scalar.assertions_failed, 2u);
  EXPECT_EQ(res_scalar.assertions_disabled, 19u);
}

TEST(SvppSvaFastpathTest, CodeCoverageCollectorPreservesScalarParallelIdentity) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic sel = 1'b0;
      logic rst_a = 1'b0;
      logic rst_b = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      logic mux_out = 1'b0;

      always #5 clk = ~clk;
      assign mux_out = sel ? ack : req;

      genvar i;
      generate
        for (i = 0; i < 40; i = i + 1) begin : g_cov_guard
          p_tern: assert property (@(posedge clk) disable iff (sel ? rst_a : rst_b)
                    req |-> (sel ? ack : 1'b1));
        end
      endgenerate

      initial begin
        sel = 1'b0; req = 1'b1; ack = 1'b0; rst_a = 1'b0; rst_b = 1'b0;
        @(negedge clk);
        sel = 1'b1; req = 1'b1; ack = 1'b1; rst_a = 1'b0; rst_b = 1'b0;
        @(negedge clk);
        sel = 1'b1; req = 1'b1; ack = 1'b0; rst_a = 1'b1; rst_b = 1'b0;
        @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_cov_guard.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_with_cov = [&](BackendKind backend, uint32_t threads) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = threads;
    svpp::sim::CodeCoverageCollector cov(*design);
    Kernel kernel(*design, opts);
    kernel.SetCodeCoverageCollector(&cov);
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    return std::pair{res.value_or(RunResult{}), cov.BuildReport()};
  };

  const auto [res_scalar, cov_scalar] = run_with_cov(BackendKind::kCpuScalar, 1u);
  const auto [res_parallel, cov_parallel] = run_with_cov(BackendKind::kCpuParallel, 4u);

  ExpectResultsBitIdentical(res_scalar, res_parallel);
  EXPECT_EQ(res_scalar.assertions_passed, 80u);
  EXPECT_EQ(res_scalar.assertions_failed, 0u);
  EXPECT_EQ(cov_scalar.branch_summary.covered, cov_parallel.branch_summary.covered);
  EXPECT_EQ(cov_scalar.condition_summary.covered, cov_parallel.condition_summary.covered);
}

// =============================================================================
// 4. Scale Benchmark & Scalar == Parallel Bit-Identity (2,000 SVAs x 500 Cycles)
// =============================================================================

TEST(SvppSvaFastpathTest, BenchParallelSva2000AndSoundness) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst_n = 1'b0;
      logic en = 1'b0;
      logic [15:0] req_vec = 16'h0;
      logic [15:0] ack_vec = 16'h0;
      logic [15:0] ack_d1_vec = 16'h0;
      logic [15:0] ack_d2_vec = 16'h0;
      logic [63:0] bus64 = 64'h1;
      logic [63:0] mask64 = 64'h00FF_00FF_00FF_00FF;
      logic signed [63:0] s64_a = -64'sd10;
      logic signed [63:0] s64_b = 64'sd100;

      always #5 clk = ~clk;

      // 150 kBool + 800 |-> + 800 |=> + 150 cover + 50 ##2 + 50 $past = 2,000 SVAs!
      genvar i;
      generate
        for (i = 0; i < 150; i = i + 1) begin : g_bool
          p_bool: assert property (@(posedge clk) disable iff (!rst_n)
                    (((bus64 ^ 64'hA5A5_5A5A_0000_0000) & mask64) != 64'h0) || !en);
        end
        for (i = 0; i < 800; i = i + 1) begin : g_ov
          p_ov: assert property (@(posedge clk) disable iff (!rst_n)
                  req_vec[i % 16] |-> (ack_vec[i % 16] && (s64_a < s64_b)));
        end
        for (i = 0; i < 800; i = i + 1) begin : g_nov
          p_nov: assert property (@(posedge clk) disable iff (!rst_n)
                   req_vec[i % 16] |=> (ack_d1_vec[i % 16] && ((bus64 + 64'h1) != 64'h0)));
        end
        for (i = 0; i < 150; i = i + 1) begin : g_cov
          c_ov: cover property (@(posedge clk) disable iff (!rst_n)
                  req_vec[i % 16] |-> ack_vec[i % 16]);
        end
        for (i = 0; i < 50; i = i + 1) begin : g_multi
          p_d2: assert property (@(posedge clk) disable iff (!rst_n)
                  req_vec[i % 16] |-> ##2 ack_d2_vec[i % 16]);
        end
        for (i = 0; i < 50; i = i + 1) begin : g_past
          p_past: assert property (@(posedge clk) disable iff (!rst_n)
                    req_vec[i % 16] |-> ($past(en) || en));
        end
      endgenerate

      initial begin
        rst_n = 1'b0;
        en = 1'b0;
        req_vec = 16'h0;
        ack_vec = 16'h0;
        ack_d1_vec = 16'h0;
        ack_d2_vec = 16'h0;
        @(negedge clk);
        @(negedge clk);
        rst_n = 1'b1;

        for (int c = 0; c < 498; c = c + 1) begin
          @(negedge clk);
          // Mid-run reset pulse at c == 250 to exercise async/sync disable of pending |=> and ##2.
          if (c == 250) begin
            rst_n = 1'b0;
          end else if (c == 252) begin
            rst_n = 1'b1;
          end
          en = ((c & 3) != 0);
          bus64 = bus64 + 64'h0001_0001_0001_0001;
          // Shift ack pipelines cleanly; inject 1 deliberate mismatch at c == 120.
          ack_d2_vec = ack_d1_vec;
          ack_d1_vec = req_vec;
          if ((c % 25) == 0) begin
            req_vec = 16'h000F;
            ack_vec = (c == 125) ? 16'h0007 : 16'h000F;
          end else begin
            req_vec = 16'h0000;
            ack_vec = 16'h0000;
          end
        end
        @(negedge clk);
        $display("BENCH_DONE bus64=%016h", bus64);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("bench_sva_2000.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 2000u);

  auto run_once = [&](BackendKind backend, uint32_t threads) -> std::pair<RunResult, ProfileReport> {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = threads;
    opts.profile.phase_profile = true;
    Kernel kernel(*design, opts);
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    return {res.value_or(RunResult{}), kernel.CaptureProfileReport()};
  };

  const auto [res_scalar, prof_scalar] = run_once(BackendKind::kCpuScalar, 1u);
  const auto [res_parallel, prof_parallel] = run_once(BackendKind::kCpuParallel, 4u);

  ExpectResultsBitIdentical(res_scalar, res_parallel);

  EXPECT_GT(res_scalar.assertions_passed, 50000u);
  EXPECT_GT(res_scalar.assertions_vacuous, 500000u);
  EXPECT_GT(res_scalar.assertions_covered, 500u);
  EXPECT_GT(res_scalar.assertions_failed, 0u);
  EXPECT_GT(prof_scalar.phase_stats.sva_eval_ns, 0u);
  EXPECT_GT(prof_parallel.phase_stats.sva_eval_ns, 0u);

  const double scalar_wall_ms = static_cast<double>(res_scalar.wall_us) / 1000.0;
  const double parallel_wall_ms = static_cast<double>(res_parallel.wall_us) / 1000.0;
  const double scalar_sva_ms = static_cast<double>(prof_scalar.phase_stats.sva_eval_ns) / 1e6;
  const double parallel_sva_ms = static_cast<double>(prof_parallel.phase_stats.sva_eval_ns) / 1e6;
  const double sva_speedup = (parallel_sva_ms > 0.0) ? (scalar_sva_ms / parallel_sva_ms) : 0.0;

  std::fprintf(stderr,
               "[SVA 2000x500 Bench] scalar: wall=%.2f ms sva_eval=%.2f ms | "
               "parallel(4T): wall=%.2f ms sva_eval=%.2f ms (sva_speedup=%.2fx) | "
               "pass=%llu vac=%llu cov=%llu fail=%llu dis=%llu\n",
               scalar_wall_ms, scalar_sva_ms, parallel_wall_ms, parallel_sva_ms, sva_speedup,
               static_cast<unsigned long long>(res_scalar.assertions_passed),
               static_cast<unsigned long long>(res_scalar.assertions_vacuous),
               static_cast<unsigned long long>(res_scalar.assertions_covered),
               static_cast<unsigned long long>(res_scalar.assertions_failed),
               static_cast<unsigned long long>(res_scalar.assertions_disabled));
}

// =============================================================================
// Batch Reset `disable iff` Pre-Filter Soundness & Parity
// =============================================================================

TEST(SvppSvaFastpathTest, BatchResetDisablePrefilterActiveHighLowAndXZ) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b1;
      logic rst_n = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;

      always #5 clk = ~clk;

      p_hi_bool:  assert property (@(posedge clk) disable iff (rst) ack);
      p_lo_not:   assert property (@(posedge clk) disable iff (!rst_n) req |-> ack);
      p_lo_bnot:  assert property (@(posedge clk) disable iff (~rst_n) req |=> ack);
      p_hi_eq:    assert property (@(posedge clk) disable iff (rst == 1'b1) req |-> ack);
      p_lo_eq:    assert property (@(posedge clk) disable iff (rst_n == 1'b0) req |=> ack);

      initial begin
        // Cycle 1: active reset (rst=1, rst_n=0) -> all disabled, no pending attempts.
        rst = 1'b1; rst_n = 1'b0; req = 1'b1; ack = 1'b0;
        @(negedge clk);

        // Cycle 2: release reset, req=1, ack=1 -> pass bool & |->, spawn pending |=>.
        rst = 1'b0; rst_n = 1'b1; req = 1'b1; ack = 1'b1;
        @(negedge clk);

        // Cycle 3: X on reset MUST NOT disable (IEEE 1800-2023 §16.12.1)!
        // Pending |=> resolves with ack=0 (FAIL), fresh |-> fails, bool fails, spawns new |=>.
        rst = 1'bx; rst_n = 1'bx; req = 1'b1; ack = 1'b0;
        @(negedge clk);

        // Cycle 4: Z on reset MUST NOT disable!
        // Pending |=> resolves with ack=1 (PASS), fresh |-> vacuous (req=0), bool passes.
        rst = 1'bz; rst_n = 1'bz; req = 1'b0; ack = 1'b1;
        @(negedge clk);

        // Cycle 5: release reset, spawn pending |=>.
        rst = 1'b0; rst_n = 1'b1; req = 1'b1; ack = 1'b1;
        @(negedge clk);

        // Cycle 6: assert reset synchronously before posedge -> aborts pending |=>!
        rst = 1'b1; rst_n = 1'b0; req = 1'b0; ack = 1'b0;
        @(negedge clk);

        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_reset_prefilter_xz.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_with = [&](BackendKind backend, uint32_t threads, bool force_general) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = threads;
    Kernel kernel(*design, opts);
    AssertionEventRecorder rec(/*want_vacuous=*/true);
    kernel.SetPhaseHook(&rec);
    svpp::sim::CodeCoverageCollector cov;
    if (force_general) {
      kernel.SetCodeCoverageCollector(&cov);
    }
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    return std::make_pair(res.value_or(RunResult{}), std::move(rec.events));
  };

  const auto [res_general, ev_general] = run_with(BackendKind::kCpuScalar, 1u, true);
  const auto [res_scalar, ev_scalar] = run_with(BackendKind::kCpuScalar, 1u, false);
  const auto [res_parallel, ev_parallel] = run_with(BackendKind::kCpuParallel, 4u, false);

  ExpectResultsBitIdentical(res_general, res_scalar);
  ExpectResultsBitIdentical(res_general, res_parallel);
  EXPECT_EQ(ev_general, ev_scalar);
  EXPECT_EQ(ev_general, ev_parallel);

  // Verify exact counts under X/Z non-disable and reset abort.
  const auto st_hi_bool = FindStats(res_scalar, "p_hi_bool");
  ASSERT_TRUE(st_hi_bool.has_value());
  EXPECT_EQ(st_hi_bool->attempts, 4u);              // cycles 2, 3(X), 4(Z), 5
  EXPECT_EQ(st_hi_bool->nonvacuous_pass_count, 3u); // cycles 2, 4, 5
  EXPECT_EQ(st_hi_bool->fail_count, 1u);            // cycle 3

  const auto st_lo_bnot = FindStats(res_scalar, "p_lo_bnot");
  ASSERT_TRUE(st_lo_bnot.has_value());
  EXPECT_EQ(st_lo_bnot->attempts, 4u);
  EXPECT_EQ(st_lo_bnot->nonvacuous_pass_count, 1u); // cycle 3 -> resolved cycle 4
  EXPECT_EQ(st_lo_bnot->fail_count, 1u);            // cycle 2 -> resolved cycle 3
  EXPECT_EQ(st_lo_bnot->vacuous_pass_count, 1u);    // cycle 4 (req=0)
  EXPECT_EQ(st_lo_bnot->disabled_count, 1u);        // cycle 5 pending aborted on cycle 6
}

TEST(SvppSvaFastpathTest, BatchResetDisablePrefilterScale240AndMidTickMutation) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b1;
      logic rst_n = 1'b0;
      logic trigger_rst = 1'b0;
      logic [7:0] req_v = 8'h00;
      logic [7:0] ack_v = 8'h00;
      logic [7:0] ack_d1 = 8'h00;

      always #5 clk = ~clk;

      // Mutating pass action sets `rst = 1'b1` mid-tick to verify cache invalidation.
      p_mut: assert property (@(posedge clk) trigger_rst) begin
        rst = 1'b1;
      end

      genvar i;
      generate
        for (i = 0; i < 80; i = i + 1) begin : g_hi
          p_bool_hi: assert property (@(posedge clk) disable iff (rst) ack_v[i % 8]);
        end
        for (i = 0; i < 80; i = i + 1) begin : g_lo_ov
          p_ov_lo: assert property (@(posedge clk) disable iff (!rst_n)
                     req_v[i % 8] |-> ack_v[i % 8]);
        end
        for (i = 0; i < 80; i = i + 1) begin : g_lo_nov
          p_nov_lo: assert property (@(posedge clk) disable iff (~rst_n)
                      req_v[i % 8] |=> ack_d1[i % 8]);
        end
      endgenerate

      initial begin
        // 3 cycles in full reset (all 240 shared-reset assertions skipped in batch).
        rst = 1'b1; rst_n = 1'b0; trigger_rst = 1'b0;
        req_v = 8'hFF; ack_v = 8'h00; ack_d1 = 8'h00;
        repeat (3) @(negedge clk);

        // 4 active cycles with mixed pass/vacuous/fail.
        rst = 1'b0; rst_n = 1'b1;
        for (int c = 0; c < 4; c = c + 1) begin
          ack_d1 = (c == 2) ? 8'h0F : req_v;
          req_v = ((c & 1) == 0) ? 8'hFF : 8'h0F;
          ack_v = (c == 1) ? 8'hF0 : 8'hFF;
          @(negedge clk);
        end

        // X/Z cycle on rst_n (must NOT disable).
        rst = 1'b0; rst_n = 1'bx; ack_d1 = 8'hFF; req_v = 8'h00; ack_v = 8'hFF;
        @(negedge clk);
        rst_n = 1'bz; req_v = 8'hFF; ack_v = 8'hFF;
        @(negedge clk);

        // Trigger mid-tick live reset mutation via p_mut while ack_v=0.
        rst = 1'b0; rst_n = 1'b1; trigger_rst = 1'b1;
        ack_d1 = 8'hFF; req_v = 8'h00; ack_v = 8'h00;
        @(negedge clk);
        trigger_rst = 1'b0;

        // Re-assert rst_n=0 after spawning pending |=> to verify batch disable counts.
        rst = 1'b0; rst_n = 1'b1; req_v = 8'hFF; ack_v = 8'hFF; ack_d1 = 8'hFF;
        @(negedge clk);
        rst_n = 1'b0;
        @(negedge clk);

        // Exercise $assertoff / $asserton / $assertkill alongside reset pre-filter.
        rst_n = 1'b1; req_v = 8'hFF; ack_v = 8'hFF; ack_d1 = 8'hFF;
        $assertoff(0, top);
        @(negedge clk);
        $asserton(0, top);
        @(negedge clk);
        $assertkill(0, top);
        @(negedge clk);

        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_reset_prefilter_240.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 241u);

  auto run_with = [&](BackendKind backend, uint32_t threads, bool force_general) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = threads;
    Kernel kernel(*design, opts);
    AssertionEventRecorder rec(/*want_vacuous=*/false);
    kernel.SetPhaseHook(&rec);
    svpp::sim::CodeCoverageCollector cov;
    if (force_general) {
      kernel.SetCodeCoverageCollector(&cov);
    }
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    return std::make_pair(res.value_or(RunResult{}), std::move(rec.events));
  };

  const auto [res_general, ev_general] = run_with(BackendKind::kCpuScalar, 1u, true);
  const auto [res_scalar, ev_scalar] = run_with(BackendKind::kCpuScalar, 1u, false);
  const auto [res_parallel, ev_parallel] = run_with(BackendKind::kCpuParallel, 4u, false);

  ExpectResultsBitIdentical(res_general, res_scalar);
  ExpectResultsBitIdentical(res_general, res_parallel);
  EXPECT_EQ(ev_general, ev_scalar);
  EXPECT_EQ(ev_general, ev_parallel);

  EXPECT_GT(res_scalar.assertions_passed, 500u);
  EXPECT_GT(res_scalar.assertions_failed, 0u);
  EXPECT_GE(res_scalar.assertions_disabled, 80u);
}

TEST(SvppSvaFastpathTest, BatchResetDisablePrefilterPreservesSignedCastSemantics) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b1;
      logic ok  = 1'b1;

      always #5 clk = ~clk;

      // Per IEEE 1800-2023 §11.8.2, `signed'(1'b1)` sign-extends to -1 in 32-bit comparison:
      //   `signed'(1'b1) == 1` is FALSE (must NOT disable when rst=1!)
      //   `signed'(1'b1) != 1` is TRUE  (MUST disable when rst=1!)
      p_signed_eq1:  assert property (@(posedge clk) disable iff (signed'(rst) == 1) ok);
      p_signed_neq1: assert property (@(posedge clk) disable iff (signed'(rst) != 1) ok);

      initial begin
        // Cycle 1: rst=1'b1, ok=1'b0 -> p_signed_eq1 stays ACTIVE (FAILS), p_signed_neq1 DISABLED.
        rst = 1'b1; ok = 1'b0;
        @(negedge clk);

        // Cycle 2: rst=1'b1, ok=1'b1 -> p_signed_eq1 stays ACTIVE (PASSES), p_signed_neq1 DISABLED.
        rst = 1'b1; ok = 1'b1;
        @(negedge clk);

        // Cycle 3: rst=1'b0, ok=1'b1 -> signed'(1'b0) == 0 != 1 -> p_signed_eq1 ACTIVE (PASSES),
        // p_signed_neq1 DISABLED.
        rst = 1'b0; ok = 1'b1;
        @(negedge clk);

        // Cycle 4: rst=1'bx, ok=1'b0 -> X comparison produces X -> BOTH ACTIVE (BOTH FAIL).
        rst = 1'bx; ok = 1'b0;
        @(negedge clk);

        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_reset_signed_cast.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_with = [&](BackendKind backend, uint32_t threads, bool force_general) {
    RunOptions opts;
    opts.backend = backend;
    opts.threads = threads;
    Kernel kernel(*design, opts);
    AssertionEventRecorder rec(/*want_vacuous=*/true);
    kernel.SetPhaseHook(&rec);
    svpp::sim::CodeCoverageCollector cov;
    if (force_general) {
      kernel.SetCodeCoverageCollector(&cov);
    }
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    return std::make_pair(res.value_or(RunResult{}), std::move(rec.events));
  };

  const auto [res_general, ev_general] = run_with(BackendKind::kCpuScalar, 1u, true);
  const auto [res_scalar, ev_scalar] = run_with(BackendKind::kCpuScalar, 1u, false);
  const auto [res_parallel, ev_parallel] = run_with(BackendKind::kCpuParallel, 4u, false);

  ExpectResultsBitIdentical(res_general, res_scalar);
  ExpectResultsBitIdentical(res_general, res_parallel);
  EXPECT_EQ(ev_general, ev_scalar);
  EXPECT_EQ(ev_general, ev_parallel);

  const auto st_eq1 = FindStats(res_scalar, "p_signed_eq1");
  ASSERT_TRUE(st_eq1.has_value());
  EXPECT_EQ(st_eq1->attempts, 4u);
  EXPECT_EQ(st_eq1->nonvacuous_pass_count, 2u);  // cycles 2, 3
  EXPECT_EQ(st_eq1->fail_count, 2u);              // cycles 1, 4

  const auto st_neq1 = FindStats(res_scalar, "p_signed_neq1");
  ASSERT_TRUE(st_neq1.has_value());
  EXPECT_EQ(st_neq1->attempts, 1u);               // cycle 4 (X) only; cycles 1-3 disabled
  EXPECT_EQ(st_neq1->fail_count, 1u);
}

}  // namespace
