/// @file svpp_template_bytecode_test.cpp
/// @brief Comprehensive verification and 256-tile scaling benchmark for the
///        template-compiled flat 4-state register bytecode VM and unboxed
///        64-bit `NarrowWrite64` write log.

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "kernel_internal.hpp"
#include "kernel_template_bc.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Logic4;
using svpp::SignalId;
using svpp::frontend::CompileString;
using svpp::ir::PartitionPlan;
using svpp::ir::SimDesign;
using svpp::sim::BackendKind;
using svpp::sim::Kernel;
using svpp::sim::LoadSimDesignCache;
using svpp::sim::PhaseHook;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;
using svpp::sim::SaveSimDesignCache;
using svpp::sim::detail::TemplateBytecodeRuntime;

/// Lightweight PhaseHook whose `WantsBranchDecisions() == true` bypasses both
/// Tier 2 fastpaths and Tier 3 bytecode so `kCpuScalar` runs the reference
/// pure/procedural interpreter under standard `XPropMode::kOff` semantics.
class ForceInterpreterHook final : public PhaseHook {
 public:
  [[nodiscard]] bool WantsBranchDecisions() const noexcept override { return true; }
};

struct RunSnapshot {
  RunResult result;
  std::vector<Logic4> signals;
  uint64_t fastpath_evals = 0u;
  double wall_ms = 0.0;
};

RunSnapshot RunDesign(const SimDesign& design, BackendKind backend, uint32_t threads,
                      bool force_interpreter = false) {
  RunOptions opts;
  opts.backend = backend;
  opts.threads = threads;
  Kernel kernel(design, opts);
  ForceInterpreterHook interp_hook;
  if (force_interpreter) {
    kernel.SetPhaseHook(&interp_hook);
  }
  const auto t0 = std::chrono::steady_clock::now();
  auto res = kernel.Run();
  const auto t1 = std::chrono::steady_clock::now();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  RunSnapshot snap;
  if (res.has_value()) {
    snap.result = std::move(*res);
  }
  snap.fastpath_evals = kernel.FastPathEvalCount();
  snap.wall_ms =
      std::chrono::duration<double, std::milli>(t1 - t0).count();
  snap.signals.reserve(design.signals.size());
  for (size_t i = 0u; i < design.signals.size(); ++i) {
    snap.signals.push_back(
        kernel.State().ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
  }
  return snap;
}

void ExpectSnapshotsMatch(const SimDesign& design, const RunSnapshot& a, const RunSnapshot& b,
                          const char* label) {
  EXPECT_EQ(a.result.stdout_text, b.result.stdout_text) << label << " stdout mismatch";
  ASSERT_EQ(a.signals.size(), b.signals.size()) << label << " signal count mismatch";
  for (size_t i = 0u; i < a.signals.size(); ++i) {
    EXPECT_EQ(a.signals[i], b.signals[i])
        << label << " mismatch on signal " << design.signals[i].full_path;
  }
}

std::filesystem::path TempIrCachePath(std::string_view tag) {
  const auto base = std::filesystem::temp_directory_path();
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  return base / fmt::format("svpp_bc_{}_{}.ircache", tag, stamp);
}

void VerifyFourWayEquivalence(const SimDesign& design, std::string_view cache_tag) {
  const RunSnapshot interp = RunDesign(design, BackendKind::kCpuScalar, 1u, /*force_interp=*/true);
  const RunSnapshot scalar_bc = RunDesign(design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot parallel_bc = RunDesign(design, BackendKind::kCpuParallel, 4u, false);

  EXPECT_EQ(interp.fastpath_evals, 0u) << "Reference run must use interpreter";
  EXPECT_GT(scalar_bc.fastpath_evals, 0u) << "Scalar run must execute bytecode/fastpath";
  EXPECT_GT(parallel_bc.fastpath_evals, 0u) << "Parallel run must execute bytecode/fastpath";

  ExpectSnapshotsMatch(design, interp, scalar_bc, "interp vs scalar_bc");
  ExpectSnapshotsMatch(design, interp, parallel_bc, "interp vs parallel_bc");

  const std::filesystem::path cache_path = TempIrCachePath(cache_tag);
  const auto saved = SaveSimDesignCache(design, cache_path, "bc-test-fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  const auto reloaded = LoadSimDesignCache(cache_path, "bc-test-fp");
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);
  ASSERT_TRUE(reloaded.has_value()) << reloaded.error().Format();

  const RunSnapshot reloaded_scalar = RunDesign(*reloaded, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot reloaded_parallel = RunDesign(*reloaded, BackendKind::kCpuParallel, 4u, false);
  EXPECT_GT(reloaded_scalar.fastpath_evals, 0u);
  EXPECT_GT(reloaded_parallel.fastpath_evals, 0u);
  ExpectSnapshotsMatch(*reloaded, interp, reloaded_scalar, "interp vs ircache_scalar_bc");
  ExpectSnapshotsMatch(*reloaded, interp, reloaded_parallel, "interp vs ircache_parallel_bc");
}

// =============================================================================
// 1. 4-State Operators, Slices (Non-Zero LSB), ConcatLval, Replicate & Case
// =============================================================================

TEST(SvppTemplateBytecodeTest, FourStateOpsSlicesConcatReplicateCaseParity) {
  const std::string sv = R"(
module top;
  logic        clk = 0;
  logic [7:0]  a = 8'hA5;
  logic [7:0]  b = 8'h3C;
  logic        cin = 1'b1;
  logic [3:0]  nibble_hi = 4'hC;
  logic [3:0]  nibble_lo = 4'h5;
  logic [1:0]  sel = 2'b01;
  logic signed [7:0] sa = -8'sd14;
  logic signed [7:0] sb = 8'sd6;

  // Constant-slice SignalLval targets including non-zero lsb & ascending range.
  logic [7:0]  sl_zero;
  logic [15:8] sl_nz;
  logic [8:15] sl_asc;

  // ConcatLval + ReplicateIrExpr + case/casez/casex + 4-state ops.
  logic        cout;
  logic [7:0]  sum;
  logic [15:0] rep_out;
  logic [7:0]  case_out;
  logic [7:0]  tern_out;
  logic signed [7:0] ashr_out;
  logic        cmp_lt;
  logic [3:0]  q_hi;
  logic [3:0]  q_lo;
  logic [15:8] q_nz;

  always #5 clk = ~clk;

  always_comb begin
    sl_zero[7:4] = nibble_hi;
    sl_zero[3:0] = nibble_lo;
    sl_nz[15:12] = nibble_hi ^ 4'h3;
    sl_nz[11:8]  = nibble_lo;
    sl_asc[8:11] = nibble_hi;
    sl_asc[12:15] = nibble_lo;

    {cout, sum} = a + b + {7'b0, cin};
    rep_out     = {4{nibble_hi}};
    ashr_out    = sa >>> 2;
    cmp_lt      = (sa < sb);
    tern_out    = sel[0] ? (a & b) : (a | b);

    casez (sel)
      2'b0?:   case_out = 8'h1A;
      2'b10:   case_out = 8'h2B;
      default: case_out = 8'h3C;
    endcase
  end

  always_ff @(posedge clk) begin
    {q_hi, q_lo} <= sl_zero ^ sum;
    q_nz[15:12]  <= nibble_lo;
    q_nz[11:8]   <= nibble_hi;
  end

  initial begin
    #10;
    $display("P1 sl=%02h nz=%02h asc=%02h c=%0b sum=%02h rep=%04h case=%02h ashr=%02h lt=%0b q=%01h%01h qnz=%02h",
             sl_zero, sl_nz, sl_asc, cout, sum, rep_out, case_out, ashr_out, cmp_lt, q_hi, q_lo, q_nz);
    a = 8'b10x1_z010;
    b = 8'b01x0_11z1;
    nibble_hi = 4'b1x0z;
    nibble_lo = 4'b0110;
    sel = 2'b1x;
    sa = 8'sbz010_0100;
    #10;
    $display("P2 sl=%b nz=%b rep=%b tern=%b case=%02h ashr=%b q=%b%b",
             sl_zero, sl_nz, rep_out, tern_out, case_out, ashr_out, q_hi, q_lo);
    sel = 2'b0z;
    a = 8'hFF;
    b = 8'h01;
    cin = 1'b1;
    nibble_hi = 4'h9;
    nibble_lo = 4'h6;
    #10;
    $display("P3 c=%0b sum=%02h case=%02h q=%01h%01h qnz=%02h",
             cout, sum, case_out, q_hi, q_lo, q_nz);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_ops_slices_concat.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  int elig4 = 0;
  for (bool b : plan.four_state_narrow_cone_eligible) {
    if (b) ++elig4;
  }
  EXPECT_GE(elig4, 2) << "Both always_comb and always_ff must be 4-state narrow eligible";

  VerifyFourWayEquivalence(*design, "ops_slices_concat");
}

// =============================================================================
// 2. Bounded ForIrStmt (Bit-Reverse, Popcount, Lane-Wise XOR, Break/Continue)
//    & Intra-Process Read-After-Write / Multi-Assignment Override
// =============================================================================

TEST(SvppTemplateBytecodeTest, BoundedForLoopAndIntraProcessRawParity) {
  const std::string sv = R"(
module top;
  logic        clk = 0;
  logic [31:0] din = 32'hA5C3_0F1E;
  logic [31:0] mask = 32'h1234_5678;
  logic [7:0]  byte_in = 8'b1011_0100;
  logic        en = 1'b1;

  logic [7:0]  bit_rev;
  logic [7:0]  popcnt;
  logic [31:0] lane_xor;
  logic [7:0]  first_set;
  logic [7:0]  raw_y;
  logic [7:0]  raw_q;
  logic [7:0]  raw_slice_y;
  logic [7:0]  raw_slice_z;
  logic [7:0]  big_loop_sum;

  always #5 clk = ~clk;

  // Bounded for loops: bit-reverse, popcount, lane-wise 4-bit XOR, and early break.
  always_comb begin
    logic [7:0] acc;
    logic [7:0] fidx;
    acc = 8'd0;
    fidx = 8'hFF;
    for (int i = 0; i < 8; i++) begin
      bit_rev[i] = byte_in[7 - i];
      acc = acc + {{7{1'b0}}, byte_in[i]};
    end
    popcnt = acc;

    for (int i = 0; i < 8; i++) begin
      lane_xor[i*4 +: 4] = din[i*4 +: 4] ^ mask[i*4 +: 4];
    end

    for (int i = 0; i < 8; i++) begin
      if (byte_in[i] === 1'b0) continue;
      if (byte_in[i] === 1'b1) begin
        fidx = i[7:0];
        break;
      end
    end
    first_set = fidx;
  end

  // Intra-process read-after-write, multi-assignment override, and partial-slice RAW.
  always_comb begin
    logic [7:0] tmp;
    tmp = byte_in + 8'h05;
    raw_y = 8'h11;
    if (en) begin
      raw_y = tmp ^ 8'h22;
    end
    raw_q = byte_in;
    raw_q = raw_q + 8'h01;

    raw_slice_y[7:4] = byte_in[3:0];
    raw_slice_y[3:0] = byte_in[7:4];
    raw_slice_z = raw_slice_y + 8'h01;
  end

  // Unbounded/large trip-count loop (N = 96 > 64) must be excluded from narrow
  // bytecode eligibility and execute identically via fallback.
  always_comb begin
    logic [7:0] s;
    s = 8'd0;
    for (int k = 0; k < 96; k++) begin
      s = s + 8'd1;
    end
    big_loop_sum = s;
  end

  initial begin
    #2;
    $display("T0 rev=%02h pop=%0d lx=%08h fset=%02h ry=%02h rq=%02h rsz=%02h big=%0d",
             bit_rev, popcnt, lane_xor, first_set, raw_y, raw_q, raw_slice_z, big_loop_sum);
    byte_in = 8'b0000_1000;
    din     = 32'hDEAD_BEEF;
    en      = 1'b0;
    #5;
    $display("T1 rev=%02h pop=%0d lx=%08h fset=%02h ry=%02h rq=%02h rsz=%02h",
             bit_rev, popcnt, lane_xor, first_set, raw_y, raw_q, raw_slice_z);
    byte_in = 8'b10x0_0000;
    en      = 1'b1;
    #5;
    $display("T2 rev=%b pop=%b fset=%02h ry=%b rq=%b rsz=%b",
             bit_rev, popcnt, first_set, raw_y, raw_q, raw_slice_z);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_for_raw.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  int elig4 = 0;
  for (bool b : plan.four_state_narrow_cone_eligible) {
    if (b) ++elig4;
  }
  // The 2 bounded-loop / RAW `always_comb` blocks qualify; the N=96 loop is excluded.
  EXPECT_EQ(elig4, 2);

  VerifyFourWayEquivalence(*design, "for_raw");
}

// =============================================================================
// 3. Active Force / Release on Bytecode-Read & Bytecode-Written Signals
// =============================================================================

TEST(SvppTemplateBytecodeTest, ActiveForceReleaseOnBytecodeSignals) {
  const std::string sv = R"(
module top;
  logic [47:0] a = 48'h1122_3344_5566;
  logic [47:0] b = 48'h0000_0001_0001;
  logic [47:0] mid;
  logic [47:0] out;

  always_comb begin
    mid = a + b;
    out = mid ^ 48'h0000_FFFF_0000;
  end

  initial begin
    #5 a = 48'h2233_4455_6677;
    #5 a = 48'h3344_5566_7788;
    #5 a = 48'h4455_6677_8899;
    #5;
  end
endmodule
)";

  auto design = CompileString("bc_force_release.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto a_sid = design->FindSignal("top.a");
  const auto mid_sid = design->FindSignal("top.mid");
  const auto out_sid = design->FindSignal("top.out");
  ASSERT_TRUE(a_sid && mid_sid && out_sid);

  for (BackendKind bk : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = (bk == BackendKind::kCpuParallel) ? 4u : 1u;
    opts.interactive_stop = true;
    Kernel k(*design, opts);

    ASSERT_TRUE(k.RunUntil(2).has_value());
    EXPECT_EQ(k.State().ReadEffective(*out_sid).value().ToU64().value(),
              (0x1122'3344'5566ULL + 0x0000'0001'0001ULL) ^ 0x0000'FFFF'0000ULL);

    // Force bytecode-read input `a` -> must execute bytecode & see forced value immediately!
    ASSERT_TRUE(k.ExternalForce(*a_sid, Logic4::FromU64(48u, 0xAAAA'BBBB'CCCCULL, false)).has_value());
    ASSERT_TRUE(k.RunUntil(3).has_value());
    const uint64_t evals_after_force = k.FastPathEvalCount();
    EXPECT_GT(evals_after_force, 0u);
    EXPECT_EQ(k.State().ReadEffective(*mid_sid).value().ToU64().value(), 0xAAAA'BBBC'CCCDULL);
    EXPECT_EQ(k.State().ReadEffective(*out_sid).value().ToU64().value(),
              0xAAAA'BBBC'CCCDULL ^ 0x0000'FFFF'0000ULL);

    // Also slice-force intermediate `mid[35:28]` straddling the 32-bit word boundary!
    ASSERT_TRUE(
        k.ExternalForceSlice(*mid_sid, 28u, 8u, Logic4::FromU64(8u, 0x5Au, false)).has_value());
    ASSERT_TRUE(k.ExternalRelease(*a_sid).has_value());
    ASSERT_TRUE(k.RunUntil(7).has_value());
    const uint64_t evals_after_slice_force = k.FastPathEvalCount();
    EXPECT_GT(evals_after_slice_force, evals_after_force);
    // At t=5: a = 0x2233_4455_6677 -> driven mid = 0x2233_4456_6678,
    // forced [35:28] = 0x5A -> effective mid = 0x2235_A456_6678.
    EXPECT_EQ(k.State().ReadEffective(*mid_sid).value().ToU64().value(), 0x2235'A456'6678ULL);
    EXPECT_EQ(k.State().ReadEffective(*out_sid).value().ToU64().value(),
              0x2235'A456'6678ULL ^ 0x0000'FFFF'0000ULL);

    // Release slice-force -> driven value re-emerges cleanly!
    ASSERT_TRUE(k.ExternalReleaseSlice(*mid_sid, 28u, 8u).has_value());
    ASSERT_TRUE(k.RunUntil(12).has_value());
    EXPECT_GT(k.FastPathEvalCount(), evals_after_slice_force);
    EXPECT_EQ(k.State().ReadEffective(*mid_sid).value().ToU64().value(),
              0x3344'5566'7788ULL + 0x0000'0001'0001ULL);
  }
}

// =============================================================================
// 4. Mixed Bytecode + Fallback Waves & Aliased Local ConcatLval Regression
// =============================================================================

TEST(SvppTemplateBytecodeTest, MixedBytecodeAndFallbackWaveAndLocalAliasConcatParity) {
  const std::string sv = R"(
module top;
  logic         clk = 0;
  logic [7:0]   din = 8'hA5;
  logic [127:0] wide_in = 128'h0123_4567_89AB_CDEF_FEDC_BA98_7654_3210;

  logic [7:0]   bc_comb_a;
  logic [127:0] wide_comb;
  logic [7:0]   bc_comb_b;
  logic [3:0]   alias_hi;
  logic [3:0]   alias_lo;

  logic [7:0]   bc_ff_a;
  logic [127:0] wide_ff;
  logic [7:0]   bc_ff_b;
  logic [7:0]   sysfunc_comb;

  always #5 clk = ~clk;

  // Bytecode comb #1 -> writes narrow_blocking_writes before fallback process.
  always_comb bc_comb_a = din ^ 8'h3C;

  // Fallback pure comb (128-bit > 64-bit) -> flushes narrow_blocking_writes mid-wave.
  always_comb wide_comb = wide_in ^ {16{din}};

  // Bytecode comb #2 with local-aliased ConcatLval (`{x[3:0], y} = x`).
  always_comb begin
    logic [7:0] x;
    logic [3:0] y;
    x = din + 8'h11;
    y = 4'h0;
    {x[3:0], y} = x;
    alias_hi = x[3:0];
    alias_lo = y;
    bc_comb_b = {alias_hi, alias_lo};
  end

  // Fallback pure comb using pure sysfunc ($countones).
  always_comb sysfunc_comb = $countones(din);

  // Mixed narrow bytecode + wide fallback FF wave sharing `posedge clk`.
  always_ff @(posedge clk) bc_ff_a <= bc_comb_a;
  always_ff @(posedge clk) wide_ff <= wide_comb;
  always_ff @(posedge clk) bc_ff_b <= bc_comb_b ^ sysfunc_comb;

  initial begin
    #10;
    $display("M0 ca=%02h cb=%02h ah=%01h al=%01h sc=%02h fa=%02h fb=%02h wf=%032h",
             bc_comb_a, bc_comb_b, alias_hi, alias_lo, sysfunc_comb, bc_ff_a, bc_ff_b, wide_ff);
    din = 8'h5E;
    wide_in = 128'hAAAA_5555_1111_2222_3333_4444_5555_6666;
    #10;
    $display("M1 ca=%02h cb=%02h ah=%01h al=%01h sc=%02h fa=%02h fb=%02h wf=%032h",
             bc_comb_a, bc_comb_b, alias_hi, alias_lo, sysfunc_comb, bc_ff_a, bc_ff_b, wide_ff);
    #10;
    $display("M2 fa=%02h fb=%02h wf=%032h", bc_ff_a, bc_ff_b, wide_ff);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_mixed_wave_alias.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  VerifyFourWayEquivalence(*design, "mixed_wave_alias");
}

// =============================================================================
// 5. 256-Tile ProcessTemplate Scaling Test & Throughput Benchmark
// =============================================================================

TEST(SvppTemplateBytecodeTest, Scaling256TileProcessTemplateEquivalenceAndBenchmark) {
  constexpr int kTiles = 256;
  constexpr int kCycles = 200;

  std::string sv = R"(
module rtl_tile (
  input  logic        clk,
  input  logic        rst_n,
  input  logic [31:0] seed_in,
  input  logic [7:0]  ctrl,
  output logic [31:0] state_out,
  output logic [15:0] digest_out
);
  logic [31:0] next_state;
  logic [15:0] comb_digest;
  logic [7:0]  rev_byte;
  logic [7:0]  pop_byte;
  logic        carry_bit;
  logic [7:0]  sum_byte;

  always_comb begin
    logic [7:0] pop_acc;
    logic [31:0] lane_mix;
    pop_acc = 8'd0;
    for (int i = 0; i < 8; i++) begin
      rev_byte[i] = state_out[7 - i];
      pop_acc = pop_acc + {{7{1'b0}}, state_out[i]};
    end
    pop_byte = pop_acc;

    for (int i = 0; i < 8; i++) begin
      lane_mix[i*4 +: 4] = state_out[i*4 +: 4] ^ seed_in[i*4 +: 4];
    end

    {carry_bit, sum_byte} = rev_byte + ctrl + {7'b0, state_out[8]};
    comb_digest[15:8] = sum_byte ^ {2{ctrl[3:0]}};
    comb_digest[7:0]  = pop_byte + {7'b0, carry_bit};

    case (ctrl[1:0])
      2'b00:   next_state = lane_mix + {16'h0001, comb_digest};
      2'b01:   next_state = {lane_mix[15:0], lane_mix[31:16]} ^ {4{sum_byte}};
      2'b10:   next_state = (lane_mix << 1) ^ {24'h0, rev_byte};
      default: next_state = lane_mix - {16'h0003, comb_digest};
    endcase
  end

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      state_out  <= seed_in;
      digest_out <= 16'h0000;
    end else begin
      state_out  <= next_state;
      digest_out[15:8] <= comb_digest[15:8];
      digest_out[7:0]  <= comb_digest[7:0];
    end
  end
endmodule

module top;
  logic        clk = 0;
  logic        rst_n = 0;
  logic [7:0]  ctrl = 8'h13;
  logic [31:0] cycle = 32'd0;
  always #5 clk = ~clk;
)";

  for (int i = 0; i < kTiles; ++i) {
    sv += fmt::format(
        "  logic [31:0] seed_{0} = 32'h{1:08x};\n"
        "  logic [31:0] st_{0};\n"
        "  logic [15:0] dg_{0};\n"
        "  rtl_tile u_{0} (.clk(clk), .rst_n(rst_n), .seed_in(seed_{0}), .ctrl(ctrl), "
        ".state_out(st_{0}), .digest_out(dg_{0}));\n",
        i, static_cast<uint32_t>(0x1357'9BDFu ^ (static_cast<uint32_t>(i) * 0x0101'0101u)));
  }

  sv += fmt::format(R"(
  initial begin
    #12 rst_n = 1'b1;
    repeat ({0}) begin
      @(posedge clk);
      cycle <= cycle + 32'd1;
      ctrl  <= ctrl + 8'h07;
    end
    #1;
    $display("DONE st0=%08h dg0=%04h st127=%08h dg127=%04h st255=%08h dg255=%04h",
             st_0, dg_0, st_127, dg_127, st_255, dg_255);
    $finish;
  end
endmodule
)",
                    kCycles);

  auto design = CompileString("bc_256_tile_scale.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Verify O(1) compiled bytecode templates (NOT 256 copies!).
  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  RunOptions init_opts;
  init_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, init_opts);
  TemplateBytecodeRuntime bc_rt;
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);

  EXPECT_GT(design->process_templates.size(), 0u);
  EXPECT_GT(bc_rt.CompiledTemplateProgramCount(), 0u);
  EXPECT_LE(bc_rt.CompiledTemplateProgramCount(), 8u)
      << "256 identical tiles must compile into O(1) bytecode templates, not 256 copies";
  EXPECT_GE(bc_rt.CompiledProcessCount(), static_cast<uint32_t>(kTiles * 2))
      << "All 256 tile comb + FF processes must bind to compiled bytecode";

  // Run all 4 modes and assert 100% bit-exact equivalence across all signals & stdout.
  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, /*force_interp=*/true);
  const RunSnapshot scalar_bc = RunDesign(*design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot parallel_bc = RunDesign(*design, BackendKind::kCpuParallel, 4u, false);

  EXPECT_EQ(interp.fastpath_evals, 0u);
  EXPECT_GT(scalar_bc.fastpath_evals, 0u);
  EXPECT_GT(parallel_bc.fastpath_evals, 0u);
  ExpectSnapshotsMatch(*design, interp, scalar_bc, "256-tile interp vs scalar_bc");
  ExpectSnapshotsMatch(*design, interp, parallel_bc, "256-tile interp vs parallel_bc");

  // Reload from .ircache and verify bit-exact equivalence.
  const std::filesystem::path cache_path = TempIrCachePath("256_tile");
  ASSERT_TRUE(SaveSimDesignCache(*design, cache_path, "256-tile-fp").has_value());
  const auto reloaded = LoadSimDesignCache(cache_path, "256-tile-fp");
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);
  ASSERT_TRUE(reloaded.has_value()) << reloaded.error().Format();

  const RunSnapshot reloaded_par = RunDesign(*reloaded, BackendKind::kCpuParallel, 4u, false);
  EXPECT_GT(reloaded_par.fastpath_evals, 0u);
  ExpectSnapshotsMatch(*reloaded, interp, reloaded_par, "256-tile interp vs ircache_parallel_bc");

  const double ms_cyc_interp = interp.wall_ms / static_cast<double>(kCycles);
  const double ms_cyc_scalar_bc = scalar_bc.wall_ms / static_cast<double>(kCycles);
  const double ms_cyc_par_bc = parallel_bc.wall_ms / static_cast<double>(kCycles);
  std::cout << fmt::format(
      "[256-tile x {} cyc] templates={} compiled_procs={} | "
      "interp={:.3f} ms/cyc | scalar_bc={:.3f} ms/cyc ({:.2f}x) | "
      "parallel_4t_bc={:.3f} ms/cyc ({:.2f}x)\n",
      kCycles, bc_rt.CompiledTemplateProgramCount(), bc_rt.CompiledProcessCount(), ms_cyc_interp,
      ms_cyc_scalar_bc, ms_cyc_interp / std::max(ms_cyc_scalar_bc, 1e-6), ms_cyc_par_bc,
      ms_cyc_interp / std::max(ms_cyc_par_bc, 1e-6));
}

// =============================================================================
// 6. Static Bounded-For IEEE 11.6 Context Width / Shift RHS & Runtime Guard
// =============================================================================

TEST(SvppTemplateBytecodeTest, StaticBoundedForContextWidthAndShiftExclusion) {
  const std::vector<std::pair<const char*, std::string>> infinite_cases = {
      {"cmp_ctx_width",
       R"(
module top;
  logic [7:0] din = 8'h5A;
  logic [7:0] dout;
  always_comb begin
    logic [7:0] acc;
    acc = 8'd0;
    for (logic [3:0] i = 4'd1; (i + 4'd15) != 5'd0; i = i + 4'd1) begin
      acc = acc ^ din;
    end
    dout = acc;
  end
  initial begin
    #2;
    $finish;
  end
endmodule
)"},
      {"shift_rhs_self_det",
       R"(
module top;
  logic [7:0] din = 8'h5A;
  logic [7:0] dout;
  always_comb begin
    logic [7:0] acc;
    acc = 8'd0;
    for (logic [3:0] i = 4'd1; (i << 32'd4) == 4'd0; i = i + 4'd1) begin
      acc = acc ^ din;
    end
    dout = acc;
  end
  initial begin
    #2;
    $finish;
  end
endmodule
)"},
      {"step_ctx_width",
       R"(
module top;
  logic [7:0] din = 8'h5A;
  logic [7:0] dout;
  always_comb begin
    logic [7:0] acc;
    acc = 8'd0;
    for (logic [4:0] i = 5'd0; i == 5'd0; i = (4'd8 + 4'd8) - 5'd16) begin
      acc = acc ^ din;
    end
    dout = acc;
  end
  initial begin
    #2;
    $finish;
  end
endmodule
)"},
  };

  for (const auto& [name, sv] : infinite_cases) {
    auto design = CompileString(std::string(name) + ".sv", sv);
    ASSERT_TRUE(design.has_value()) << name << ": " << design.error().Format();

    const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
    int elig4 = 0;
    for (bool b : plan.four_state_narrow_cone_eligible) {
      if (b) ++elig4;
    }
    EXPECT_EQ(elig4, 0) << name << " must not be statically certified as bounded";

    for (BackendKind bk : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
      RunOptions opts;
      opts.backend = bk;
      opts.threads = (bk == BackendKind::kCpuParallel) ? 4u : 1u;
      opts.max_loop_iters = 128u;
      Kernel kernel(*design, opts);
      auto res = kernel.Run();
      ASSERT_FALSE(res.has_value()) << name << " infinite loop must fail via max_loop_iters";
      EXPECT_EQ(res.error().code, svpp::ErrorCode::kWatchdogTimeout)
          << name << ": " << res.error().Format();
    }
  }

  // Legitimately bounded loops exercising IEEE 11.6 context width, shift RHS self-determination,
  // and assignment context width: must qualify, match interpreter bit-exact, and trip the
  // defensive runtime iteration cap cleanly when `max_loop_iters` is tightened below trip count.
  const std::string bounded_sv = R"(
module top;
  logic [7:0] din = 8'hA5;
  logic [7:0] out_cmp;
  logic [7:0] out_sh;
  logic [7:0] out_init;

  always_comb begin
    logic [7:0] a;
    logic [7:0] b;
    logic [7:0] c;
    a = 8'd0;
    for (logic [3:0] i = 4'd0; (i + 4'd1) < 5'd10; i = i + 4'd1) begin
      a = a + {4'd0, i};
    end
    b = 8'd0;
    for (logic [3:0] j = 4'd1; (j << 32'd1) != 4'd0; j = j << 32'd1) begin
      b = b + {4'd0, j};
    end
    c = 8'd0;
    for (logic [4:0] k = 4'd8 + 4'd8; k < 5'd20; k = k + 5'd1) begin
      c = c + {3'd0, k};
    end
    out_cmp  = a ^ din;
    out_sh   = b ^ din;
    out_init = c ^ din;
  end

  initial begin
    #2;
    $display("BOUNDED cmp=%02h sh=%02h init=%02h", out_cmp, out_sh, out_init);
    din = 8'h3C;
    #2;
    $display("BOUNDED2 cmp=%02h sh=%02h init=%02h", out_cmp, out_sh, out_init);
    $finish;
  end
endmodule
)";

  auto bounded = CompileString("bc_bounded_ctx_w.sv", bounded_sv);
  ASSERT_TRUE(bounded.has_value()) << bounded.error().Format();
  const PartitionPlan bplan = svpp::ir::BuildPartitionPlan(*bounded, 4u);
  int belig4 = 0;
  for (bool b : bplan.four_state_narrow_cone_eligible) {
    if (b) ++belig4;
  }
  EXPECT_GE(belig4, 1);
  VerifyFourWayEquivalence(*bounded, "bounded_ctx_w");

  // Exercise the defensive runtime iteration cap in both bytecode (`warn_two_state = false`)
  // and 4-state fast path (`warn_two_state = true`) by setting `max_loop_iters = 4`.
  for (bool warn_2s : {false, true}) {
    for (BackendKind bk : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
      RunOptions opts;
      opts.backend = bk;
      opts.threads = (bk == BackendKind::kCpuParallel) ? 4u : 1u;
      opts.max_loop_iters = 4u;
      opts.xprop.warn_two_state = warn_2s;
      Kernel kernel(*bounded, opts);
      auto res = kernel.Run();
      ASSERT_FALSE(res.has_value()) << "tight max_loop_iters must trigger watchdog fallback";
      EXPECT_EQ(res.error().code, svpp::ErrorCode::kWatchdogTimeout) << res.error().Format();
    }
  }
}

// =============================================================================
// 7. `warn_two_state = true` Parallel Determinism With Mixed 2-State & 4-State Writers
// =============================================================================

TEST(SvppTemplateBytecodeTest, WarnTwoStateParallelDeterminismMixedWriters) {
  std::string sv = R"(
module top;
  bit   [7:0] src2 = 8'h33;
  logic [7:0] src4 = 8'hC5;
  bit   [7:0] shared_2then4;
  bit   [7:0] shared_4then2;

  // Shared 2-state variable driven by both a 2-state always @(*) (lower ProcessId)
  // and a 4-state always @(*) (higher ProcessId): both run in the parallel comb
  // dispatcher even when `warn_two_state = true`.
  always @(*) shared_2then4 = src2 + 8'h11;
  always @(*) shared_2then4 = src4 ^ 8'h22;

  // Opposite writer order: 4-state always @(*) precedes 2-state always @(*).
  always @(*) shared_4then2 = src4 ^ 8'h44;
  always @(*) shared_4then2 = src2 + 8'h33;
)";

  // Pad with enough 2-state and 4-state continuous assigns to exceed the parallel cost cutoff.
  for (int i = 0; i < 64; ++i) {
    sv += fmt::format(
        "  bit   [7:0] pad2_{0};\n"
        "  logic [7:0] pad4_{0};\n"
        "  assign pad2_{0} = ((src2 ^ 8'h{1:02x}) + 8'h03) ^ (src2 >> 1);\n"
        "  assign pad4_{0} = ((src4 ^ 8'h{2:02x}) + 8'h05) ^ (src4 >> 1);\n",
        i, (i * 7 + 3) & 0xFF, (i * 11 + 5) & 0xFF);
  }

  sv += R"(
  initial begin
    #5;
    $display("M0 s24=%02h s42=%02h p2=%02h p4=%02h",
             shared_2then4, shared_4then2, pad2_0, pad4_0);
    src2 = 8'h7A;
    src4 = 8'h91;
    #5;
    $display("M1 s24=%02h s42=%02h p2=%02h p4=%02h",
             shared_2then4, shared_4then2, pad2_0, pad4_0);
    src2 = 8'h2D;
    src4 = 8'b10x1_0110;
    #5;
    $display("M2 s24=%02h s42=%02h p2=%02h p4=%b",
             shared_2then4, shared_4then2, pad2_0, pad4_0);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_warn2s_mixed_writers.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  int elig2 = 0;
  int elig4 = 0;
  for (bool b : plan.two_state_cone_eligible) {
    if (b) ++elig2;
  }
  for (bool b : plan.four_state_narrow_cone_eligible) {
    if (b) ++elig4;
  }
  EXPECT_GT(elig2, 0);
  EXPECT_GT(elig4, 0);

  auto run_warn2s = [&](BackendKind bk, uint32_t threads, bool force_interp) -> RunSnapshot {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = threads;
    opts.xprop.warn_two_state = true;
    Kernel kernel(*design, opts);
    ForceInterpreterHook hook;
    if (force_interp) {
      kernel.SetPhaseHook(&hook);
    }
    auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    RunSnapshot snap;
    if (res.has_value()) {
      snap.result = std::move(*res);
    }
    snap.fastpath_evals = kernel.FastPathEvalCount();
    snap.signals.reserve(design->signals.size());
    for (size_t i = 0u; i < design->signals.size(); ++i) {
      snap.signals.push_back(
          kernel.State().ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    return snap;
  };

  const RunSnapshot interp = run_warn2s(BackendKind::kCpuScalar, 1u, true);
  const RunSnapshot scalar_fp = run_warn2s(BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot parallel_fp = run_warn2s(BackendKind::kCpuParallel, 4u, false);

  EXPECT_EQ(interp.fastpath_evals, 0u);
  EXPECT_GT(scalar_fp.fastpath_evals, 0u);
  EXPECT_GT(parallel_fp.fastpath_evals, 0u);
  ExpectSnapshotsMatch(*design, interp, scalar_fp, "warn2s interp vs scalar");
  ExpectSnapshotsMatch(*design, interp, parallel_fp, "warn2s interp vs parallel");
}

// =============================================================================
// 8. Mid-Timestep Checkpoint Save & Load With Pending Bytecode Narrow NBAs
// =============================================================================

TEST(SvppTemplateBytecodeTest, MidTimestepCheckpointSaveLoadBytecodeFfNba) {
  const std::string sv = R"(
module top;
  logic       clk = 0;
  logic [7:0] d   = 8'h3A;
  logic [7:0] q0  = 8'h00;
  logic [7:0] q1  = 8'h00;
  logic [7:0] q2  = 8'h00;

  always #5 clk = ~clk;

  always_ff @(posedge clk) q0 <= d;
  always_ff @(posedge clk) q1 <= d ^ 8'hFF;
  always_ff @(posedge clk) q2 <= d + 8'h11;

  initial begin
    @(posedge clk);
    $stop;
    #1;
    $display("POST_NBA q0=%02h q1=%02h q2=%02h", q0, q1, q2);
    d = 8'h5C;
    @(posedge clk);
    #1;
    $display("NEXT_EDGE q0=%02h q1=%02h q2=%02h", q0, q1, q2);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_mid_timestep_ckpt.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto q0_sid = design->FindSignal("top.q0");
  const auto q1_sid = design->FindSignal("top.q1");
  const auto q2_sid = design->FindSignal("top.q2");
  ASSERT_TRUE(q0_sid && q1_sid && q2_sid);

  const auto base_dir = std::filesystem::temp_directory_path();
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto ckpt_early = base_dir / fmt::format("svpp_bc_ckpt_early_{}.ckpt", stamp);
  const auto ckpt_mid = base_dir / fmt::format("svpp_bc_ckpt_mid_{}.ckpt", stamp);

  for (BackendKind bk : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = (bk == BackendKind::kCpuParallel) ? 4u : 1u;
    opts.interactive_stop = true;

    // 1. Save an early checkpoint at t=2 (before first posedge, no pending NBAs).
    {
      Kernel k_early(*design, opts);
      ASSERT_TRUE(k_early.RunUntil(2).has_value());
      ASSERT_TRUE(k_early.SaveCheckpoint(ckpt_early).has_value());
    }

    // 2. Run until `$stop` on posedge clk (t=5 Active region, after bytecode FF NBAs are queued
    //    into `narrow_nba_queue` and before the NBA region commits). Save mid-timestep checkpoint.
    {
      Kernel k_mid(*design, opts);
      auto stop_res = k_mid.Run();
      ASSERT_TRUE(stop_res.has_value()) << stop_res.error().Format();
      EXPECT_GT(k_mid.FastPathEvalCount(), 0u);
      // NBAs have not committed yet at `$stop`.
      EXPECT_EQ(k_mid.State().ReadEffective(*q0_sid).value().ToU64().value(), 0x00u);
      EXPECT_EQ(k_mid.State().ReadEffective(*q1_sid).value().ToU64().value(), 0x00u);
      EXPECT_EQ(k_mid.State().ReadEffective(*q2_sid).value().ToU64().value(), 0x00u);
      ASSERT_TRUE(k_mid.SaveCheckpoint(ckpt_mid).has_value());
    }

    // 3. Load mid-timestep checkpoint into a fresh kernel and resume: queued NBAs must commit.
    {
      Kernel k_restored(*design, opts);
      ASSERT_TRUE(k_restored.LoadCheckpoint(ckpt_mid).has_value());
      auto res = k_restored.Run();
      ASSERT_TRUE(res.has_value()) << res.error().Format();
      EXPECT_NE(res->stdout_text.find("POST_NBA q0=3a q1=c5 q2=4b"), std::string::npos)
          << res->stdout_text;
      EXPECT_NE(res->stdout_text.find("NEXT_EDGE q0=5c q1=a3 q2=6d"), std::string::npos)
          << res->stdout_text;
    }

    // 4. Verify `LoadCheckpoint` clears stale `narrow_nba_queue` entries on an already-stopped
    //    kernel: stop `k_dirty` at t=5 with pending narrow NBAs, then restore `ckpt_early` (t=2)
    //    and advance to t=4 -> q0/q1/q2 must remain 0x00 (no leaked NBAs from t=5!).
    {
      Kernel k_dirty(*design, opts);
      auto stop_res = k_dirty.Run();
      ASSERT_TRUE(stop_res.has_value()) << stop_res.error().Format();
      ASSERT_TRUE(k_dirty.LoadCheckpoint(ckpt_early).has_value());
      ASSERT_TRUE(k_dirty.RunUntil(4).has_value());
      EXPECT_EQ(k_dirty.State().ReadEffective(*q0_sid).value().ToU64().value(), 0x00u);
      EXPECT_EQ(k_dirty.State().ReadEffective(*q1_sid).value().ToU64().value(), 0x00u);
      EXPECT_EQ(k_dirty.State().ReadEffective(*q2_sid).value().ToU64().value(), 0x00u);
    }
  }

  std::error_code ec;
  std::filesystem::remove(ckpt_early, ec);
  std::filesystem::remove(ckpt_mid, ec);
}

}  // namespace
