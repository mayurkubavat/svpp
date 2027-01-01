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

// =============================================================================
// 5. Differential Oracle Tests for Expanded SVA Fastpath Constructs
//    (General Evaluator == Scalar Fastpath == Parallel 4T Fastpath)
// =============================================================================

struct OracleTripleResult {
  RunResult general;
  RunResult scalar;
  RunResult parallel;
  std::vector<RecordedEvent> ev_general;
  std::vector<RecordedEvent> ev_scalar;
  std::vector<RecordedEvent> ev_parallel;
  std::vector<bool> fast_eligible;
};

OracleTripleResult RunOracleTriple(const svpp::ir::SimDesign& design, bool want_vacuous = true,
                                   RunOptions base_opts = {}) {
  OracleTripleResult out;
  auto run_one = [&](BackendKind backend, uint32_t threads, bool force_general,
                     bool record_elig) -> std::pair<RunResult, std::vector<RecordedEvent>> {
    RunOptions opts = base_opts;
    opts.backend = backend;
    opts.threads = threads;
    Kernel kernel(design, opts);
    AssertionEventRecorder rec(want_vacuous);
    kernel.SetPhaseHook(&rec);
    svpp::sim::CodeCoverageCollector cov;
    if (force_general) {
      kernel.SetCodeCoverageCollector(&cov);
    }
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    if (record_elig) {
      out.fast_eligible.resize(design.assertions.size(), false);
      for (uint32_t i = 0u; i < design.assertions.size(); ++i) {
        out.fast_eligible[i] = kernel.IsSvaFastEligible(i);
      }
    }
    return {res.value_or(RunResult{}), std::move(rec.events)};
  };

  std::tie(out.general, out.ev_general) = run_one(BackendKind::kCpuScalar, 1u, true, false);
  std::tie(out.scalar, out.ev_scalar) = run_one(BackendKind::kCpuScalar, 1u, false, true);
  std::tie(out.parallel, out.ev_parallel) = run_one(BackendKind::kCpuParallel, 4u, false, false);

  ExpectResultsBitIdentical(out.general, out.scalar);
  ExpectResultsBitIdentical(out.general, out.parallel);
  EXPECT_EQ(out.ev_general, out.ev_scalar);
  EXPECT_EQ(out.ev_general, out.ev_parallel);
  return out;
}

TEST(SvppSvaFastpathTest, WideSlicesAnd256BitTierDifferentialOracle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0;
      logic [127:0] bus128 = 128'h0;
      logic [127:0] bus128_b = 128'h0;
      logic [255:0] bus256 = 256'h0;
      logic [255:0] mask256 = 256'hFFFF_0000_FFFF_0000_FFFF_0000_FFFF_0000_FFFF_0000_FFFF_0000_FFFF_0000_FFFF_0000;
      logic [0:127] asc128 = 128'h0;
      bit   [127:0] bit128 = 128'h0;
      logic [7:0] dyn_idx = 8'd0;
      logic [15:0] exp16 = 16'h0;

      always #5 clk = ~clk;

      p_slice_cross:  assert property (@(posedge clk) disable iff (rst)
                        req |-> (bus128[79:64] == exp16));
      p_slice_u64:    assert property (@(posedge clk) disable iff (rst)
                        req |-> (bus256[191:128] != 64'h0));
      p_slice_unalign:assert property (@(posedge clk) disable iff (rst)
                        req |-> (bus256[130:67] == bus128[66:3]));
      p_slice_nested: assert property (@(posedge clk) disable iff (rst)
                        req |-> (bus256[199:64][31:0] != 32'h0));
      p_slice_dyn_4s: assert property (@(posedge clk) disable iff (rst)
                        req |-> (bus128[dyn_idx +: 16] === exp16));
      p_slice_dyn_2s: assert property (@(posedge clk) disable iff (rst)
                        req |-> (bit128[dyn_idx +: 8] == 8'h00));
      p_slice_asc:    assert property (@(posedge clk) disable iff (rst)
                        req |-> (asc128[64:79] == exp16));
      p_wide_eq:      assert property (@(posedge clk) disable iff (rst)
                        req |-> (bus128 == bus128_b));
      p_wide_red:     assert property (@(posedge clk) disable iff (rst)
                        req |-> (|bus256 && ((bus256 & mask256) != 256'd0)));
      p_wide_cmp:     assert property (@(posedge clk) disable iff (rst)
                        (bus128 != '0) |=> (bus256 > 256'd100));

      genvar i;
      generate
        for (i = 0; i < 32; i = i + 1) begin : g_wide
          p_w: assert property (@(posedge clk) disable iff (rst)
                 req |-> (bus256[i * 4 +: 8] != 8'hFF));
        end
      endgenerate

      initial begin
        // Cycle 1: known values across word boundaries.
        req = 1'b1;
        bus128 = 128'hAAAA_BBBB_CCCC_DDDD_1234_5678_9ABC_DEF0;
        bus128_b = bus128;
        bus256 = {64'h1111_2222_3333_4444, 64'h5555_6666_7777_8888, bus128};
        asc128 = 128'h0;
        asc128[64:79] = 16'hDDDD;
        bit128 = 128'h0;
        dyn_idx = 8'd64;
        exp16 = 16'hDDDD;
        @(negedge clk);

        // Cycle 2: force high slice of bus128 to 16'hBEEF.
        force bus128[79:64] = 16'hBEEF;
        exp16 = 16'hBEEF;
        @(negedge clk);
        release bus128[79:64];

        // Cycle 3: partially OOB dynamic index (120 +: 16) on 4-state vs 2-state.
        dyn_idx = 8'd120;
        bit128 = 128'h0;
        exp16 = 16'hxxxx;
        @(negedge clk);

        // Cycle 4: unknown dynamic index (8'hxx) -> X on 4-state, 0 on 2-state.
        dyn_idx = 8'hxx;
        exp16 = 16'hxxxx;
        @(negedge clk);

        // Cycle 5: X bits inside bus128 / bus256 comparisons.
        dyn_idx = 8'd64;
        bus128[71:64] = 8'hxx;
        bus128_b = bus128;
        bus256 = 256'h0;
        exp16 = 16'hDDxx;
        @(negedge clk);

        // Cycle 6: reset active.
        rst = 1'b1;
        @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_wide_oracle.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 42u);

  const OracleTripleResult r = RunOracleTriple(*design);
  for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
    EXPECT_TRUE(r.fast_eligible[i]) << "assertion " << i << " (" << design->assertions[i].label
                                    << ") should be fast-eligible";
  }
  const auto st_cross = FindStats(r.scalar, "p_slice_cross");
  ASSERT_TRUE(st_cross.has_value());
  EXPECT_GE(st_cross->nonvacuous_pass_count, 2u);
  const auto st_dyn2 = FindStats(r.scalar, "p_slice_dyn_2s");
  ASSERT_TRUE(st_dyn2.has_value());
  EXPECT_EQ(st_dyn2->nonvacuous_pass_count, 5u);
  EXPECT_EQ(st_dyn2->fail_count, 0u);
}

TEST(SvppSvaFastpathTest, FixedArrayReadDifferentialOracle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic [15:0] mem [0:7];
      logic [7:0]  grid [0:3][0:3];
      logic [31:0] lazy_4s [0:2047];
      bit   [31:0] lazy_2s [0:2047];
      logic        dis_arr [0:3];
      logic [3:0]  idx = 4'd0;
      logic [15:0] exp_mem = 16'h0;

      always #5 clk = ~clk;

      p_mem_read:   assert property (@(posedge clk) disable iff (dis_arr[0])
                      req |-> (mem[idx] === exp_mem));
      p_grid_2d:    assert property (@(posedge clk) disable iff (dis_arr[0])
                      req |-> (grid[idx[1:0]][2'd1] == 8'h5A));
      p_lazy_4s:    assert property (@(posedge clk)
                      req |-> (lazy_4s[1024] === 32'hxxxx_xxxx || lazy_4s[1024] == 32'hDEAD_BEEF));
      p_lazy_2s:    assert property (@(posedge clk)
                      req |-> (lazy_2s[1500] == 32'd0 || lazy_2s[1500] == 32'h1234_5678));
      p_oob_2s:     assert property (@(posedge clk)
                      req |-> (lazy_2s[idx + 2045] == 32'd0));
      p_sampled_ar: assert property (@(posedge clk) disable iff ($sampled(dis_arr[1]))
                      req |=> (mem[2] === exp_mem));

      genvar i;
      generate
        for (i = 0; i < 32; i = i + 1) begin : g_arr
          p_a: assert property (@(posedge clk) disable iff (dis_arr[0])
                 req |-> (mem[i % 8] !== 16'hDEAD));
        end
      endgenerate

      initial begin
        for (int k = 0; k < 8; k = k + 1) mem[k] = 16'h1000 + k[15:0];
        for (int r = 0; r < 4; r = r + 1)
          for (int c = 0; c < 4; c = c + 1) grid[r][c] = 8'h5A;
        dis_arr[0] = 1'b0;
        dis_arr[1] = 1'b0;
        dis_arr[2] = 1'b0;
        dis_arr[3] = 1'b0;

        // Cycle 1 (posedge t=5, negedge t=10): unallocated lazy arrays (default elem_init) + normal read.
        req = 1'b1; idx = 4'd2; exp_mem = 16'h1002;
        @(negedge clk);

        // Cycle 2 (posedge t=15, negedge t=20): external force overrides mem[2] to 16'hCAFE,
        // and allocate lazy arrays via writes.
        lazy_4s[1024] = 32'hDEAD_BEEF;
        lazy_2s[1500] = 32'h1234_5678;
        idx = 4'd2; exp_mem = 16'hCAFE;
        @(negedge clk);

        // Cycle 3 (posedge t=25, negedge t=30): OOB index (idx = 4'd10 > 7) -> 4-state AllX, 2-state 0.
        idx = 4'd10; exp_mem = 16'hxxxx;
        @(negedge clk);

        // Cycle 4 (posedge t=35, negedge t=40): X index -> 4-state AllX, 2-state 0.
        idx = 4'bx010; exp_mem = 16'hxxxx;
        @(negedge clk);

        // Cycle 5 (posedge t=45, negedge t=50): live disable via dis_arr[0] = 1.
        dis_arr[0] = 1'b1;
        idx = 4'd0; exp_mem = 16'h1000;
        @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_array_oracle.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 38u);

  svpp::ArrayId mem_arr_id = svpp::ArrayId::Invalid();
  for (const auto& arr : design->arrays) {
    if (arr.name == "mem") {
      mem_arr_id = arr.id;
      break;
    }
  }
  ASSERT_TRUE(mem_arr_id.IsValid());

  std::vector<bool> fast_eligible;
  auto run_forced = [&](BackendKind backend, uint32_t threads, bool force_general,
                        bool record_elig) -> std::pair<RunResult, std::vector<RecordedEvent>> {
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
    EXPECT_TRUE(kernel.RunUntil(12u).has_value());
    EXPECT_TRUE(
        kernel.ExternalForceArrayElem(mem_arr_id, 2u, svpp::Logic4::FromU64(16u, 0xCAFEu, false))
            .has_value());
    EXPECT_TRUE(kernel.RunUntil(22u).has_value());
    EXPECT_TRUE(kernel.ExternalReleaseArrayElem(mem_arr_id, 2u).has_value());
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    if (record_elig) {
      fast_eligible.resize(design->assertions.size(), false);
      for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
        fast_eligible[i] = kernel.IsSvaFastEligible(i);
      }
    }
    return {res.value_or(RunResult{}), std::move(rec.events)};
  };

  const auto [res_general, ev_general] = run_forced(BackendKind::kCpuScalar, 1u, true, false);
  const auto [res_scalar, ev_scalar] = run_forced(BackendKind::kCpuScalar, 1u, false, true);
  const auto [res_parallel, ev_parallel] = run_forced(BackendKind::kCpuParallel, 4u, false, false);

  ExpectResultsBitIdentical(res_general, res_scalar);
  ExpectResultsBitIdentical(res_general, res_parallel);
  EXPECT_EQ(ev_general, ev_scalar);
  EXPECT_EQ(ev_general, ev_parallel);

  for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
    EXPECT_TRUE(fast_eligible[i]) << "assertion " << i << " (" << design->assertions[i].label
                                  << ") should be fast-eligible";
  }
  const auto st_mem = FindStats(res_scalar, "p_mem_read");
  ASSERT_TRUE(st_mem.has_value());
  EXPECT_EQ(st_mem->nonvacuous_pass_count, 4u);
  EXPECT_EQ(st_mem->fail_count, 0u);

  const auto st_l4 = FindStats(res_scalar, "p_lazy_4s");
  ASSERT_TRUE(st_l4.has_value());
  EXPECT_EQ(st_l4->nonvacuous_pass_count, 5u);
  EXPECT_EQ(st_l4->fail_count, 0u);
}

TEST(SvppSvaFastpathTest, InsideExprDifferentialOracle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic [3:0] v4 = 4'b0000;
      logic [7:0] v8 = 8'd0;
      logic [63:0] u64 = 64'd0;

      always #5 clk = ~clk;

      p_wild:       assert property (@(posedge clk) req |-> (v4 inside {4'b10??, 4'b01z0}));
      p_range:      assert property (@(posedge clk) req |-> (v8 inside {[8'd10:8'd20], [8'd50:8'd60]}));
      p_x_dom:      assert property (@(posedge clk) req |-> (v4 inside {4'b1000, 4'b1?00}));
      p_empty_rng:  assert property (@(posedge clk) req |-> !(v8 inside {[8'd20:8'd10]}));
      p_mix_u64:    assert property (@(posedge clk) req |-> (u64 inside {[-5:10]}));

      genvar i;
      generate
        for (i = 0; i < 32; i = i + 1) begin : g_in
          p_i: assert property (@(posedge clk)
                 req |-> (v8 inside {[8'd0:8'd25], 8'h5?, [8'd50:8'd60]}));
        end
      endgenerate

      initial begin
        // Cycle 1: wildcard match (4'b101x matches 4'b10??), range boundary 10, u64=5 matches [-5:10].
        req = 1'b1; v4 = 4'b101x; v8 = 8'd10; u64 = 64'd5;
        @(negedge clk);

        // Cycle 2: X on LHS care bit with 1-dominance: 4'b1x00 inside {4'b1000 (X), 4'b1?00 (1)} => 1!
        // u64 = 64'hFFFF_FFFF_FFFF_FFFF (unsigned max) MUST NOT match [-5:10]!
        v4 = 4'b1x00; v8 = 8'd20; u64 = 64'hFFFF_FFFF_FFFF_FFFF;
        @(negedge clk);

        // Cycle 3: v8 = 8'hxx -> p_empty_rng MUST STILL PASS (lo > hi is always 1'b0, !0 == 1)!
        v4 = 4'b0110; v8 = 8'hxx; u64 = 64'd0;
        @(negedge clk);

        // Cycle 4: non-matching values.
        v4 = 4'b0000; v8 = 8'd30; u64 = 64'd11;
        @(negedge clk);

        // Cycle 5: Z wildcard item 4'b01z0 matches 4'b0100 and 4'b0110.
        v4 = 4'b0100; v8 = 8'd55; u64 = 64'd10;
        @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_inside_oracle.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 37u);

  const OracleTripleResult r = RunOracleTriple(*design);
  for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
    EXPECT_TRUE(r.fast_eligible[i]) << "assertion " << i << " (" << design->assertions[i].label
                                    << ") should be fast-eligible";
  }
  const auto st_empty = FindStats(r.scalar, "p_empty_rng");
  ASSERT_TRUE(st_empty.has_value());
  EXPECT_EQ(st_empty->nonvacuous_pass_count, 5u);
  EXPECT_EQ(st_empty->fail_count, 0u);

  const auto st_xdom = FindStats(r.scalar, "p_x_dom");
  ASSERT_TRUE(st_xdom.has_value());
  EXPECT_EQ(st_xdom->nonvacuous_pass_count, 1u);  // cycle 2: 4'b1x00 matches 4'b1?00

  const auto st_u64 = FindStats(r.scalar, "p_mix_u64");
  ASSERT_TRUE(st_u64.has_value());
  EXPECT_EQ(st_u64->nonvacuous_pass_count, 3u);   // cycles 1 (5), 3 (0), 5 (10)
  EXPECT_EQ(st_u64->fail_count, 2u);              // cycles 2 (UINT64_MAX), 4 (11)
}

TEST(SvppSvaFastpathTest, PureSysFuncDifferentialOracle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic [7:0]  v8 = 8'h00;
      logic [7:0]  u8 = 8'h00;
      logic signed [7:0] s8 = 8'sd0;
      logic [127:0] w128 = 128'h0;

      always #5 clk = ~clk;

      p_onehot:     assert property (@(posedge clk) req |-> $onehot(v8));
      p_onehot0:    assert property (@(posedge clk) req |-> $onehot0(v8));
      p_cntones:    assert property (@(posedge clk) req |-> ($countones(v8) == 32'd2));
      p_cntbits_xz: assert property (@(posedge clk) req |-> ($countbits(v8, 1'bx, 1'bz) == 32'd2));
      p_isunk:      assert property (@(posedge clk) req |-> $isunknown(v8));
      p_clog2:      assert property (@(posedge clk) req |-> ($clog2(v8) == 32'd3));
      p_signed:     assert property (@(posedge clk) req |-> ($signed(u8) < 0));
      p_unsigned:   assert property (@(posedge clk) req |-> ($unsigned(s8) > 8'd200));
      p_bits:       assert property (@(posedge clk) req |-> ($bits(v8) == 8 && $bits(w128) == 128));
      p_wide_oh:    assert property (@(posedge clk) req |-> ($onehot(w128) && !$isunknown(w128)));
      p_wide_cl2:   assert property (@(posedge clk) req |-> ($clog2(w128) == 32'd70));

      genvar i;
      generate
        for (i = 0; i < 32; i = i + 1) begin : g_sf
          p_sf: assert property (@(posedge clk)
                  req |-> ($onehot0(v8) || ($countones(v8) >= 2)));
        end
      endgenerate

      initial begin
        req = 1'b1;
        // Cycle 1: 8'b0000_010x -> 1 known '1', 1 'x' -> $onehot=1, $onehot0=1, $isunknown=1, $clog2=2.
        v8 = 8'b0000_010x; u8 = 8'hFF; s8 = -8'sd10; w128 = 128'd1 << 70;
        @(negedge clk);

        // Cycle 2: 8'b0000_00xz -> 0 known '1', 2 X/Z -> $onehot=0, $onehot0=1, $clog2=0.
        v8 = 8'b0000_00xz; u8 = 8'h7F; s8 = 8'sd10; w128 = (128'd1 << 70) | 128'd1;
        @(negedge clk);

        // Cycle 3: 8'b0000_0101 (5) -> 2 known '1', $clog2(5)==3, known!
        v8 = 8'b0000_0101; u8 = 8'h80; s8 = -8'sd1; w128 = 128'h0;
        @(negedge clk);

        // Cycle 4: 8'b0000_1000 (8) -> 1 known '1', $clog2(8)==3, known!
        v8 = 8'b0000_1000; u8 = 8'h01; s8 = 8'sd5; w128 = 128'd1 << 70;
        @(negedge clk);

        // Cycle 5: 8'b11zx_0000 -> 2 known '1', 2 X/Z ($countbits(x,z)==2).
        v8 = 8'b11zx_0000; u8 = 8'hFE; s8 = -8'sd5; w128 = 128'hxxxx;
        @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_sysfunc_oracle.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 43u);

  const OracleTripleResult r = RunOracleTriple(*design);
  for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
    EXPECT_TRUE(r.fast_eligible[i]) << "assertion " << i << " (" << design->assertions[i].label
                                    << ") should be fast-eligible";
  }
  const auto st_oh = FindStats(r.scalar, "p_onehot");
  ASSERT_TRUE(st_oh.has_value());
  EXPECT_EQ(st_oh->nonvacuous_pass_count, 2u);  // cycles 1 (010x), 4 (1000)

  const auto st_oh0 = FindStats(r.scalar, "p_onehot0");
  ASSERT_TRUE(st_oh0.has_value());
  EXPECT_EQ(st_oh0->nonvacuous_pass_count, 3u);  // cycles 1, 2 (00xz), 4

  const auto st_cl2 = FindStats(r.scalar, "p_clog2");
  ASSERT_TRUE(st_cl2.has_value());
  EXPECT_EQ(st_cl2->nonvacuous_pass_count, 2u);  // cycles 3 (5->3), 4 (8->3)

  const auto st_bits = FindStats(r.scalar, "p_bits");
  ASSERT_TRUE(st_bits.has_value());
  EXPECT_EQ(st_bits->nonvacuous_pass_count, 5u);
}

TEST(SvppSvaFastpathTest, SampledDisableIffAndHistoryFuncsDifferentialOracle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b0;
      logic ack = 1'b0;
      logic sig = 1'bx;
      logic [7:0] bus = 8'b1010_xz01;
      logic [7:0] cnt = 8'd0;
      logic [127:0] wide128 = 128'h0;
      logic [7:0] arr [0:3];
      int step_idx = 0;

      always #5 clk = ~clk;

      // Live vs Preponed `$sampled()` divergence inside `disable iff`!
      p_dis_live:    assert property (@(posedge clk) disable iff (rst) req |-> ack);
      p_dis_sampled: assert property (@(posedge clk) disable iff ($sampled(rst)) req |-> ack);

      // 1-cycle sampled-value functions across cycle 0, X->1, 0->X, Z->0, multi-bit ===.
      p_rose:        assert property (@(posedge clk) $rose(sig));
      p_fell:        assert property (@(posedge clk) $fell(sig));
      p_stable:      assert property (@(posedge clk) $stable(bus));
      p_changed:     assert property (@(posedge clk) $changed(bus));
      p_past_expr:   assert property (@(posedge clk) (cnt > 8'd0) |-> (($past(cnt, 1) + 8'd1) == cnt));
      p_past_wide:   assert property (@(posedge clk) $rose(wide128[70]) |-> ($past(wide128[79:64], 1) == 16'h0000));
      p_past_arr:    assert property (@(posedge clk) (cnt > 8'd1) |-> ($past(arr[1], 1) == (cnt - 8'd1)));
      p_nonov_hist:  assert property (@(posedge clk) $rose(sig) |=> $stable(bus));

      // Negative eligibility check: depth 2 `$past` safely falls back to general evaluator.
      p_past_depth2: assert property (@(posedge clk) (cnt > 8'd2) |-> ($past(cnt, 2) == (cnt - 8'd2)));

      genvar i;
      generate
        for (i = 0; i < 32; i = i + 1) begin : g_hist
          p_h: assert property (@(posedge clk) disable iff ($sampled(rst))
                 $rose(sig) |-> ($past(cnt, 1) <= cnt));
        end
      endgenerate

      always @(posedge clk) begin
        step_idx <= step_idx + 1;
        case (step_idx)
          0: begin
            // Cycle 0 Preponed: rst=0, req=0, sig=x, bus=1010_xz01 (matches initial snapshot -> $stable=1!).
            // NBA sets req<=1, ack<=0, sig<=1'b1 (X->1 for Cycle 1!), cnt<=1, arr[1]<=1, wide128[70]<=1.
            req <= 1'b1; ack <= 1'b0; sig <= 1'b1; cnt <= 8'd1; arr[1] <= 8'd1;
            wide128 <= (128'd1 << 70);
          end
          1: begin
            // Cycle 1 Preponed: rst=0, req=1, ack=0, sig=1 (X->1 => $rose=1!), bus=1010_xz01 ($stable=1).
            // NBA sets rst <= 1'b1 in SAME timestep:
            //   p_dis_live sees live rst=1 -> DISABLED!
            //   p_dis_sampled sees preponed $sampled(rst)=0 -> FAILS (req=1, ack=0)!
            rst <= 1'b1;
            sig <= 1'b0;  // 1->0 ($fell=1 for Cycle 2)
            bus <= 8'b1010_xx01;  // xz->xx ($changed=1, $stable=0 for Cycle 2!)
            cnt <= 8'd2; arr[1] <= 8'd2;
          end
          2: begin
            // Cycle 2 Preponed: rst=1, req=1, ack=0.
            // NBA sets rst <= 1'b0 in SAME timestep:
            //   p_dis_live sees live rst=0 -> FAILS (req=1, ack=0)!
            //   p_dis_sampled sees preponed $sampled(rst)=1 -> DISABLED!
            rst <= 1'b0;
            sig <= 1'bx;  // 0->X ($rose=0, $fell=0 for Cycle 3!)
            bus <= 8'b1010_xx01;  // xx->xx ($stable=1 for Cycle 3!)
            cnt <= 8'd3; arr[1] <= 8'd3;
          end
          3: begin
            // Cycle 3 Preponed: sig=x (0->X). Drive sig<=z for Cycle 4.
            req <= 1'b0; ack <= 1'b1;
            sig <= 1'bz;
            cnt <= 8'd4; arr[1] <= 8'd4;
          end
          4: begin
            // Cycle 4 Preponed: sig=z (X->Z). Drive sig<=0 (Z->0 => $fell=1 for Cycle 5!).
            sig <= 1'b0;
            cnt <= 8'd5; arr[1] <= 8'd5;
          end
          5: begin
            // Cycle 5 Preponed: sig=0 (Z->0 => $fell=1!). Drive sig<=z then 1.
            sig <= 1'bz;
            cnt <= 8'd6; arr[1] <= 8'd6;
          end
          6: begin
            // Cycle 6 Preponed: sig=z. Drive sig<=1 (Z->1 => $rose=1 for Cycle 7!).
            sig <= 1'b1;
            cnt <= 8'd7; arr[1] <= 8'd7;
          end
          default: ;
        endcase
      end

      initial begin
        arr[0] = 8'd0; arr[1] = 8'd0; arr[2] = 8'd0; arr[3] = 8'd0;
        repeat (8) @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_sampled_hist_oracle.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 43u);

  const OracleTripleResult r = RunOracleTriple(*design);
  for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
    const bool is_depth2 =
        (design->assertions[i].label.find("p_past_depth2") != std::string::npos);
    if (is_depth2) {
      EXPECT_FALSE(r.fast_eligible[i]) << "depth-2 $past should fall back to general evaluator";
    } else {
      EXPECT_TRUE(r.fast_eligible[i]) << "assertion " << i << " (" << design->assertions[i].label
                                      << ") should be fast-eligible";
    }
  }

  // Verify live vs preponed $sampled() divergence in disable iff!
  const auto st_live = FindStats(r.scalar, "p_dis_live");
  const auto st_samp = FindStats(r.scalar, "p_dis_sampled");
  ASSERT_TRUE(st_live.has_value());
  ASSERT_TRUE(st_samp.has_value());
  // Cycle 1: live disabled, sampled fails. Cycle 2: live fails, sampled disabled.
  // Cycle 3: both active and fail (req=1, ack=0).
  EXPECT_EQ(st_live->fail_count, 2u);
  EXPECT_EQ(st_samp->fail_count, 2u);
  // Specifically check that their failure cycles differ (cycle 2 vs cycle 3 for live, cycle 2 vs 4 etc.)
  std::vector<uint32_t> live_fail_cycles, samp_fail_cycles;
  for (const auto& ev : r.scalar.assertion_events) {
    if (ev.outcome == AssertionOutcome::kFail) {
      if (ev.label.find("p_dis_live") != std::string::npos) live_fail_cycles.push_back(ev.cycle);
      if (ev.label.find("p_dis_sampled") != std::string::npos) samp_fail_cycles.push_back(ev.cycle);
    }
  }
  ASSERT_EQ(live_fail_cycles.size(), 2u);
  ASSERT_EQ(samp_fail_cycles.size(), 2u);
  EXPECT_NE(live_fail_cycles[0], samp_fail_cycles[0]);

  const auto st_rose = FindStats(r.scalar, "p_rose");
  ASSERT_TRUE(st_rose.has_value());
  EXPECT_EQ(st_rose->nonvacuous_pass_count, 2u);  // X->1 (cyc 1), Z->1 (cyc 7)

  const auto st_fell = FindStats(r.scalar, "p_fell");
  ASSERT_TRUE(st_fell.has_value());
  EXPECT_EQ(st_fell->nonvacuous_pass_count, 2u);  // 1->0 (cyc 2), Z->0 (cyc 5)

  const auto st_past_e = FindStats(r.scalar, "p_past_expr");
  ASSERT_TRUE(st_past_e.has_value());
  EXPECT_EQ(st_past_e->fail_count, 0u);
  EXPECT_GE(st_past_e->nonvacuous_pass_count, 6u);

  const auto st_past_w = FindStats(r.scalar, "p_past_wide");
  ASSERT_TRUE(st_past_w.has_value());
  EXPECT_EQ(st_past_w->nonvacuous_pass_count, 1u);
  EXPECT_EQ(st_past_w->fail_count, 0u);

  const auto st_past_a = FindStats(r.scalar, "p_past_arr");
  ASSERT_TRUE(st_past_a.has_value());
  EXPECT_EQ(st_past_a->fail_count, 0u);
  EXPECT_GE(st_past_a->nonvacuous_pass_count, 5u);
}

TEST(SvppSvaFastpathTest, NestedWideSliceNegativeClipHiAndMixedFourStateParity) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b0;
      logic [127:0] bus128 = 128'hAAAA_BBBB_CCCC_DDDD_1234_5678_9ABC_DEF0;
      int signed inner_idx = 0;
      int signed outer_idx = 0;
      logic [7:0] exp8 = 8'h00;

      always #5 clk = ~clk;

      p_nested_dyn: assert property (@(posedge clk)
                      req |-> (bus128[inner_idx +: 16][outer_idx +: 8] === exp8));
      p_nested_w96: assert property (@(posedge clk)
                      req |-> (bus128[inner_idx +: 96][outer_idx +: 8] === exp8));

      genvar i;
      generate
        for (i = 0; i < 32; i = i + 1) begin : g_nest
          p_n: assert property (@(posedge clk)
                 req |-> (bus128[inner_idx +: 16][outer_idx +: 8] === exp8));
        end
      endgenerate

      initial begin
        req = 1'b1;
        // Cycle 1: inner [-32..-16) has clip_hi < 0 while outer_idx=40 lands at cur_off=+8 in [0,128).
        // Must yield 8'hxx (zero UB / heap over-read, never reading bus128[15:8]).
        inner_idx = -32; outer_idx = 40; exp8 = 8'hxx;
        @(negedge clk);

        // Cycle 2: inner [-32..-16) with outer_idx=200 landing well past 128 -> 8'hxx.
        inner_idx = -32; outer_idx = 200; exp8 = 8'hxx;
        @(negedge clk);

        // Cycle 3: partial inner OOB [-8..8) with outer [4..12) -> [-4..4): low 4b X, high 4b bus128[3:0]=0.
        inner_idx = -8; outer_idx = 4; exp8 = 8'h0x;
        @(negedge clk);

        // Cycle 4: in-bounds nested slice: inner [64..80) = 16'hDDDD, outer [8..16) = 8'hDD.
        inner_idx = 64; outer_idx = 8; exp8 = 8'hDD;
        @(negedge clk);

        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_nested_neg_clip.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 34u);

  const OracleTripleResult r = RunOracleTriple(*design);
  for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
    EXPECT_TRUE(r.fast_eligible[i]) << "assertion " << i << " should be fast-eligible";
  }
  const auto st_dyn = FindStats(r.scalar, "p_nested_dyn");
  ASSERT_TRUE(st_dyn.has_value());
  EXPECT_EQ(st_dyn->nonvacuous_pass_count, 4u);
  EXPECT_EQ(st_dyn->fail_count, 0u);

  // Mixed four_state nested slice (<= 256b): inner four_state=false (OOB -> 0), outer four_state=true (OOB -> X).
  constexpr std::string_view kMixedSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b1;
      logic [127:0] bus128 = 128'hFFFF_FFFF_FFFF_FFFF_FFFF_FFFF_FFFF_FFFF;
      int signed inner_idx = -8;
      int signed outer_idx = -2;

      always #5 clk = ~clk;

      p_mix_4s: assert property (@(posedge clk)
                  req |-> (bus128[inner_idx +: 80][outer_idx +: 8] === 8'h00));

      initial begin
        // Cycle 1: inner [-8..72) OOB bits are 0 (four_state=false), outer [-2..6) has 2 OOB X bits + 6 inner 0 bits.
        inner_idx = -8; outer_idx = -2;
        @(negedge clk);
        // Cycle 2: inner [-8..72), outer [0..8) -> all 8 bits from inner's OOB region (0 when inner is 2-state).
        inner_idx = -8; outer_idx = 0;
        @(negedge clk);
        // Cycle 3: inner [120..200), outer [4..12) -> low 4b from bus128[127:124]=F, high 4b from inner OOB=0.
        inner_idx = 120; outer_idx = 4;
        @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto mix_design = svpp::frontend::CompileString("sva_nested_mixed_4s.sv", std::string(kMixedSv));
  ASSERT_TRUE(mix_design.has_value()) << mix_design.error().Format();
  ASSERT_EQ(mix_design->assertions.size(), 1u);
  // Force inner SliceIrExpr to four_state=false while outer remains four_state=true
  // to directly exercise mixed-four_state fallback to EvalFast4WideExpr.
  auto* rhs_prop = mix_design->assertions[0].root_prop->rhs.get();
  ASSERT_NE(rhs_prop, nullptr);
  ASSERT_NE(rhs_prop->seq, nullptr);
  auto* eq_bin = std::get_if<svpp::ir::BinaryIrExpr>(&rhs_prop->seq->expr->node);
  ASSERT_NE(eq_bin, nullptr);
  auto* outer_sl = std::get_if<svpp::ir::SliceIrExpr>(&eq_bin->lhs->node);
  ASSERT_NE(outer_sl, nullptr);
  auto* inner_sl = std::get_if<svpp::ir::SliceIrExpr>(&outer_sl->base->node);
  ASSERT_NE(inner_sl, nullptr);
  inner_sl->four_state = false;
  outer_sl->four_state = true;

  const OracleTripleResult rm = RunOracleTriple(*mix_design);
  EXPECT_TRUE(rm.fast_eligible[0]);
  const auto st_mix = FindStats(rm.scalar, "p_mix_4s");
  ASSERT_TRUE(st_mix.has_value());
  EXPECT_EQ(st_mix->nonvacuous_pass_count, 1u);  // cycle 2 (8'h00)
  EXPECT_EQ(st_mix->fail_count, 2u);             // cycles 1 (6'b0 + 2'bxx), 3 (8'h0F)
}

TEST(SvppSvaFastpathTest, LazyArrayInitRegModesDifferentialOracle) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic req = 1'b1;
      logic [7:0] mem [0:2047];

      always #5 clk = ~clk;

      p_zero: assert property (@(posedge clk) req |-> (mem[500] === 8'h00));
      p_ones: assert property (@(posedge clk) req |-> (mem[500] === 8'hFF));
      p_unk:  assert property (@(posedge clk) req |-> (mem[500] === 8'hxx));

      genvar i;
      generate
        for (i = 0; i < 32; i = i + 1) begin : g_lazy
          p_lz: assert property (@(posedge clk) req |-> (mem[100 + i] === mem[500]));
        end
      endgenerate

      initial begin
        repeat (3) @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_lazy_initreg.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 35u);

  {
    RunOptions opts;
    opts.initreg.mode = svpp::sim::InitRegMode::kZero;
    opts.initreg.mode_explicit = true;
    const OracleTripleResult r0 = RunOracleTriple(*design, true, opts);
    for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
      EXPECT_TRUE(r0.fast_eligible[i]) << "assertion " << i << " should be fast-eligible";
    }
    const auto st_z = FindStats(r0.scalar, "p_zero");
    const auto st_o = FindStats(r0.scalar, "p_ones");
    const auto st_x = FindStats(r0.scalar, "p_unk");
    ASSERT_TRUE(st_z.has_value() && st_o.has_value() && st_x.has_value());
    EXPECT_EQ(st_z->nonvacuous_pass_count, 3u);
    EXPECT_EQ(st_z->fail_count, 0u);
    EXPECT_EQ(st_o->fail_count, 3u);
    EXPECT_EQ(st_x->fail_count, 3u);
  }
  {
    RunOptions opts;
    opts.initreg.mode = svpp::sim::InitRegMode::kOne;
    opts.initreg.mode_explicit = true;
    const OracleTripleResult r1 = RunOracleTriple(*design, true, opts);
    for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
      EXPECT_TRUE(r1.fast_eligible[i]) << "assertion " << i << " should be fast-eligible";
    }
    const auto st_z = FindStats(r1.scalar, "p_zero");
    const auto st_o = FindStats(r1.scalar, "p_ones");
    const auto st_x = FindStats(r1.scalar, "p_unk");
    ASSERT_TRUE(st_z.has_value() && st_o.has_value() && st_x.has_value());
    EXPECT_EQ(st_o->nonvacuous_pass_count, 3u);
    EXPECT_EQ(st_o->fail_count, 0u);
    EXPECT_EQ(st_z->fail_count, 3u);
    EXPECT_EQ(st_x->fail_count, 3u);
  }
}

TEST(SvppSvaFastpathTest, HistoryFuncInDisableIffFallsBackWithTick0Parity) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 1'b0;
      logic rst = 1'b0;
      logic req = 1'b1;
      logic ack = 1'b0;
      int cyc = 0;

      always #5 clk = ~clk;

      // History functions directly inside `disable iff` must fall back to general evaluator.
      p_dis_rose: assert property (@(posedge clk) disable iff ($rose(rst)) req |-> ack);
      p_dis_past: assert property (@(posedge clk) disable iff ($past(rst, 1)) req |-> ack);

      genvar i;
      generate
        for (i = 0; i < 32; i = i + 1) begin : g_ok
          p_fast: assert property (@(posedge clk) disable iff (rst) req |-> ack);
        end
      endgenerate

      always @(posedge clk) begin
        cyc <= cyc + 1;
        case (cyc)
          0: begin
            // Tick 0: Preponed rst=0, NBA sets live rst<=1 -> tests tick-0 live vs preponed $rose(rst).
            rst <= 1'b1;
          end
          1: begin
            // Tick 1: Preponed rst=1, NBA clears live rst<=0.
            rst <= 1'b0;
          end
          2: begin
            // Tick 2: Preponed rst=0, ack<=1.
            ack <= 1'b1;
          end
          default: ;
        endcase
      end

      initial begin
        repeat (5) @(negedge clk);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sva_dis_hist_fallback.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_EQ(design->assertions.size(), 34u);

  const OracleTripleResult r = RunOracleTriple(*design);
  for (uint32_t i = 0u; i < design->assertions.size(); ++i) {
    const bool is_dis_hist =
        (design->assertions[i].label.find("p_dis_rose") != std::string::npos) ||
        (design->assertions[i].label.find("p_dis_past") != std::string::npos);
    if (is_dis_hist) {
      EXPECT_FALSE(r.fast_eligible[i])
          << "history func in disable iff (" << design->assertions[i].label
          << ") must fall back to general evaluator";
    } else {
      EXPECT_TRUE(r.fast_eligible[i]) << "assertion " << i << " should be fast-eligible";
    }
  }
}

}  // namespace
