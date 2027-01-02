/// @file svpp_template_bytecode_test.cpp
/// @brief Comprehensive verification and 256-tile scaling benchmark for the
///        template-compiled flat 4-state register bytecode VM and unboxed
///        64-bit `NarrowWrite64` write log.

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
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
  EXPECT_TRUE(plan.has_disjoint_parallel_commit)
      << "256 independent RTL tiles must qualify for disjoint-partition parallel commits";

  // Run all modes and assert 100% bit-exact equivalence across all signals & stdout.
  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, /*force_interp=*/true);
  const RunSnapshot scalar_bc = RunDesign(*design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot parallel_bc = RunDesign(*design, BackendKind::kCpuParallel, 4u, false);
  const RunSnapshot parallel8_bc = RunDesign(*design, BackendKind::kCpuParallel, 8u, false);

  EXPECT_EQ(interp.fastpath_evals, 0u);
  EXPECT_GT(scalar_bc.fastpath_evals, 0u);
  EXPECT_GT(parallel_bc.fastpath_evals, 0u);
  EXPECT_GT(parallel8_bc.fastpath_evals, 0u);
  ExpectSnapshotsMatch(*design, interp, scalar_bc, "256-tile interp vs scalar_bc");
  ExpectSnapshotsMatch(*design, interp, parallel_bc, "256-tile interp vs parallel_4t_bc");
  ExpectSnapshotsMatch(*design, interp, parallel8_bc, "256-tile interp vs parallel_8t_bc");
  EXPECT_EQ(parallel_bc.result.delta_count, scalar_bc.result.delta_count);
  EXPECT_EQ(parallel8_bc.result.delta_count, scalar_bc.result.delta_count);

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
  const double ms_cyc_par8_bc = parallel8_bc.wall_ms / static_cast<double>(kCycles);
  std::cout << fmt::format(
      "[256-tile x {} cyc] templates={} compiled_procs={} | "
      "interp={:.3f} ms/cyc | scalar_bc={:.3f} ms/cyc ({:.2f}x) | "
      "parallel_4t_bc={:.3f} ms/cyc ({:.2f}x) | parallel_8t_bc={:.3f} ms/cyc ({:.2f}x)\n",
      kCycles, bc_rt.CompiledTemplateProgramCount(), bc_rt.CompiledProcessCount(), ms_cyc_interp,
      ms_cyc_scalar_bc, ms_cyc_interp / std::max(ms_cyc_scalar_bc, 1e-6), ms_cyc_par_bc,
      ms_cyc_interp / std::max(ms_cyc_par_bc, 1e-6), ms_cyc_par8_bc,
      ms_cyc_interp / std::max(ms_cyc_par8_bc, 1e-6));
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

// =============================================================================
// 9. Topological Combinational Levelization (8-Level Chain, Diamond DAG, Cycle
//    Exclusion & Intermediate Edge-Waiter Soundness)
// =============================================================================

TEST(SvppTemplateBytecodeTest, TopologicalCombLevelizationChainDiamondAndCycle) {
  constexpr uint32_t kUnlevelized = std::numeric_limits<uint32_t>::max();

  // Part A: 8-level combinational chain + diamond DAG + intermediate edge-waiter + gated cycle.
  const std::string sv = R"(
module top;
  logic [15:0] din = 16'h0001;
  logic        loop_en = 1'b0;

  // 8-level deep combinational chain: s0 (L0) -> s1 (L1) -> ... -> s7 (L7).
  logic [15:0] s0, s1, s2, s3, s4, s5, s6, s7;
  always_comb s0 = din + 16'h0003;
  always_comb s1 = (s0 ^ 16'h1021) + 16'h0005;
  always_comb s2 = {s1[11:0], s1[15:12]} ^ 16'h00AA;
  always_comb s3 = s2 + 16'h0107;
  always_comb s4 = s3 ^ (s3 >> 3);
  always_comb s5 = s4 + 16'h0033;
  always_comb s6 = {s5[7:0], s5[15:8]} + 16'h0011;
  always_comb s7 = s6 ^ 16'h5A5A;

  // Diamond DAG with shortcut edge: d0 (L0) -> d1 (L1), d0 -> d2 (L1), (d0,d1,d2) -> d3 (L2).
  logic [15:0] d0, d1, d2, d3;
  always_comb d0 = din ^ 16'h0F0F;
  always_comb d1 = d0 + 16'h0013;
  always_comb d2 = d0 ^ 16'h0027;
  always_comb d3 = (d1 + d2) ^ d0;

  // Intermediate edge-sensitive observer on s3[0] to prove delta boundary preservation.
  logic [15:0] edge_capture = 16'h0000;
  always_ff @(posedge s3[0]) begin
    edge_capture <= s2 ^ s3;
  end

  // Cyclic combinational pair (both must get comb_level == UINT32_MAX).
  logic cyc_a, cyc_b;
  assign cyc_a = loop_en ? ~cyc_b : 1'b0;
  assign cyc_b = loop_en ? cyc_a  : 1'b1;

  initial begin
    for (int k = 0; k < 24; k++) begin
      #5;
      din = 16'(k * 17 + 5);
      #2;
      $display("K=%0d s7=%04h d3=%04h cap=%04h cyc=%0b%0b", k, s7, d3, edge_capture, cyc_a, cyc_b);
    end
    $finish;
  end
endmodule
)";

  auto design = CompileString("topo_comb_dag_cycle.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  EXPECT_EQ(plan.max_comb_level, 7u) << "8-level chain must produce max_comb_level == 7";

  auto level_of_writer = [&](std::string_view sig_path) -> uint32_t {
    const auto sid = design->FindSignal(sig_path);
    EXPECT_TRUE(sid.has_value()) << sig_path;
    if (!sid.has_value()) return kUnlevelized;
    for (size_t i = 0u; i < design->processes.size(); ++i) {
      const auto& ws = design->processes[i].write_signals;
      if (std::ranges::find(ws, *sid) != ws.end()) {
        return plan.comb_level[i];
      }
    }
    return kUnlevelized;
  };

  for (uint32_t lvl = 0u; lvl < 8u; ++lvl) {
    EXPECT_EQ(level_of_writer(fmt::format("top.s{}", lvl)), lvl) << "stage s" << lvl;
  }
  EXPECT_EQ(level_of_writer("top.d0"), 0u);
  EXPECT_EQ(level_of_writer("top.d1"), 1u);
  EXPECT_EQ(level_of_writer("top.d2"), 1u);
  EXPECT_EQ(level_of_writer("top.d3"), 2u);
  EXPECT_EQ(level_of_writer("top.cyc_a"), kUnlevelized) << "cyclic comb process must be unlevelized";
  EXPECT_EQ(level_of_writer("top.cyc_b"), kUnlevelized) << "cyclic comb process must be unlevelized";

  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, /*force_interp=*/true);
  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot par4 = RunDesign(*design, BackendKind::kCpuParallel, 4u, false);
  const RunSnapshot par8 = RunDesign(*design, BackendKind::kCpuParallel, 8u, false);

  ExpectSnapshotsMatch(*design, interp, scalar, "topo interp vs scalar");
  ExpectSnapshotsMatch(*design, interp, par4, "topo interp vs parallel_4t");
  ExpectSnapshotsMatch(*design, interp, par8, "topo interp vs parallel_8t");
  EXPECT_EQ(par4.result.delta_count, scalar.result.delta_count);
  EXPECT_EQ(par8.result.delta_count, scalar.result.delta_count);

  // Part B: Pure 8-level chain (no intermediate edge waiters) must settle in far fewer deltas
  // than the unlevelized interpreter reference while remaining 100% bit-exact across 4 modes.
  std::string chain_sv = R"(
module top;
  logic [15:0] din = 16'h0001;
)";
  for (int lane = 0; lane < 32; ++lane) {
    chain_sv += fmt::format(
        "  logic [15:0] c{0}_0, c{0}_1, c{0}_2, c{0}_3, c{0}_4, c{0}_5, c{0}_6, c{0}_7;\n"
        "  always_comb c{0}_0 = din + 16'h{1:04x};\n"
        "  always_comb c{0}_1 = (c{0}_0 ^ 16'h1021) + 16'h0003;\n"
        "  always_comb c{0}_2 = (c{0}_1 << 1) ^ 16'h0055;\n"
        "  always_comb c{0}_3 = c{0}_2 + 16'h0011;\n"
        "  always_comb c{0}_4 = c{0}_3 ^ (c{0}_3 >> 2);\n"
        "  always_comb c{0}_5 = c{0}_4 + 16'h0029;\n"
        "  always_comb c{0}_6 = c{0}_5 ^ 16'h0F0F;\n"
        "  always_comb c{0}_7 = c{0}_6 + 16'h0077;\n",
        lane, (lane * 19 + 7) & 0xFFFF);
  }
  chain_sv += R"(
  initial begin
    for (int step = 0; step < 30; step++) begin
      #5;
      din = 16'(step * 23 + 11);
    end
    #5;
    $display("CHAIN c0=%04h c15=%04h c31=%04h", c0_7, c15_7, c31_7);
    $finish;
  end
endmodule
)";

  auto chain_design = CompileString("topo_pure_8level_chain.sv", chain_sv);
  ASSERT_TRUE(chain_design.has_value()) << chain_design.error().Format();
  const PartitionPlan chain_plan = svpp::ir::BuildPartitionPlan(*chain_design, 4u);
  EXPECT_EQ(chain_plan.max_comb_level, 7u);
  EXPECT_TRUE(chain_plan.has_disjoint_parallel_commit);

  const RunSnapshot c_interp = RunDesign(*chain_design, BackendKind::kCpuScalar, 1u, true);
  const RunSnapshot c_scalar = RunDesign(*chain_design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot c_par4 = RunDesign(*chain_design, BackendKind::kCpuParallel, 4u, false);
  const RunSnapshot c_par8 = RunDesign(*chain_design, BackendKind::kCpuParallel, 8u, false);

  ExpectSnapshotsMatch(*chain_design, c_interp, c_scalar, "pure8 interp vs scalar");
  ExpectSnapshotsMatch(*chain_design, c_interp, c_par4, "pure8 interp vs parallel_4t");
  ExpectSnapshotsMatch(*chain_design, c_interp, c_par8, "pure8 interp vs parallel_8t");
  EXPECT_EQ(c_par4.result.delta_count, c_scalar.result.delta_count);
  EXPECT_EQ(c_par8.result.delta_count, c_scalar.result.delta_count);
  EXPECT_LT(c_scalar.result.delta_count, c_interp.result.delta_count)
      << "Topological comb levelization must collapse 8-level chain delta-cycle iterations";
}

// =============================================================================
// 10. Disjoint-Partition Parallel Commits & Observer/VCD/Force Fallback Parity
// =============================================================================

TEST(SvppTemplateBytecodeTest, DisjointParallelCommitMultiTileParityAndFallback) {
  constexpr int kTiles = 64;
  std::string sv = R"(
module mix_tile #(parameter int ID = 0) (
  input  logic         clk,
  input  logic [31:0]  din,
  output logic [31:0]  q_narrow,
  output logic [95:0]  q_wide
);
  logic [31:0] stage_a;
  logic [31:0] stage_b;
  logic [95:0] wide_comb;

  always_comb begin
    logic [31:0] acc;
    acc = din ^ 32'(ID * 37 + 13);
    for (int i = 0; i < 8; i++) begin
      acc = {acc[27:0], acc[31:28]} ^ (din + 32'(i * 11 + ID));
    end
    stage_a[31:16] = acc[31:16] + 16'(ID);
    stage_a[15:0]  = acc[15:0] ^ 16'h5A3C;
    stage_b        = stage_a + (din >> 2);
  end

  always @(*) begin
    wide_comb = {stage_b, stage_a ^ 32'hA5A5_5A5A, din + 32'(ID)};
  end

  always_ff @(posedge clk) begin
    q_narrow <= stage_b;
    q_wide   <= wide_comb;
  end
endmodule

module top;
  logic        clk = 0;
  logic [31:0] din = 32'h1020_3040;
  always #5 clk = ~clk;
)";

  for (int i = 0; i < kTiles; ++i) {
    sv += fmt::format(
        "  logic [31:0] qn_{0};\n"
        "  logic [95:0] qw_{0};\n"
        "  mix_tile #({0}) u_{0} (.clk(clk), .din(din), .q_narrow(qn_{0}), .q_wide(qw_{0}));\n",
        i);
  }

  sv += R"(
  initial begin
    for (int c = 0; c < 12; c++) begin
      @(posedge clk);
      din <= din + 32'h0102_0305;
    end
    #1;
    $display("DISJOINT qn0=%08h qw0=%024h qn63=%08h qw63=%024h", qn_0, qw_0, qn_63, qw_63);
    $finish;
  end
endmodule
)";

  auto design = CompileString("disjoint_commit_tiles.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan4 = svpp::ir::BuildPartitionPlan(*design, 4u);
  EXPECT_TRUE(plan4.has_disjoint_parallel_commit);
  size_t safe_count = 0u;
  for (bool b : plan4.signal_disjoint_commit_safe) {
    if (b) ++safe_count;
  }
  EXPECT_GE(safe_count, static_cast<size_t>(kTiles * 4))
      << "Every tile's disjoint narrow, wide, and FF signals must be disjoint-commit safe";

  // 1. 4-way bit-exact equivalence (`interp == scalar == parallel_4t == parallel_8t`).
  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, true);
  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot par4 = RunDesign(*design, BackendKind::kCpuParallel, 4u, false);
  const RunSnapshot par8 = RunDesign(*design, BackendKind::kCpuParallel, 8u, false);

  ExpectSnapshotsMatch(*design, interp, scalar, "disjoint interp vs scalar");
  ExpectSnapshotsMatch(*design, interp, par4, "disjoint interp vs parallel_4t");
  ExpectSnapshotsMatch(*design, interp, par8, "disjoint interp vs parallel_8t");
  EXPECT_EQ(par4.result.delta_count, scalar.result.delta_count);
  EXPECT_EQ(par8.result.delta_count, scalar.result.delta_count);

  // 2. Fallback parity when a PhaseHook observing OnValueChange is attached.
  class CountingValueHook final : public PhaseHook {
   public:
    uint64_t changes = 0u;
    void OnValueChange(uint64_t, uint32_t, SignalId, const Logic4&, svpp::ProcessId) override {
      ++changes;
    }
  };
  {
    RunOptions s_opts;
    s_opts.backend = BackendKind::kCpuScalar;
    s_opts.threads = 1u;
    Kernel ks(*design, s_opts);
    CountingValueHook sh;
    ks.SetPhaseHook(&sh);
    auto sr = ks.Run();
    ASSERT_TRUE(sr.has_value()) << sr.error().Format();

    RunOptions p_opts;
    p_opts.backend = BackendKind::kCpuParallel;
    p_opts.threads = 4u;
    Kernel kp(*design, p_opts);
    CountingValueHook ph;
    kp.SetPhaseHook(&ph);
    auto pr = kp.Run();
    ASSERT_TRUE(pr.has_value()) << pr.error().Format();

    EXPECT_GT(ph.changes, 0u);
    EXPECT_EQ(ph.changes, sh.changes);
    EXPECT_EQ(pr->stdout_text, sr->stdout_text);
    EXPECT_EQ(kp.State(), ks.State());
  }

  // 3. Fallback parity when VCD recording is enabled.
  {
    const auto base = std::filesystem::temp_directory_path();
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto vcd_s = base / fmt::format("svpp_disjoint_s_{}.vcd", stamp);
    const auto vcd_p = base / fmt::format("svpp_disjoint_p_{}.vcd", stamp);
    RunOptions s_opts;
    s_opts.backend = BackendKind::kCpuScalar;
    s_opts.threads = 1u;
    s_opts.vcd_path = vcd_s;
    Kernel ks(*design, s_opts);
    auto sr = ks.Run();
    ASSERT_TRUE(sr.has_value()) << sr.error().Format();

    RunOptions p_opts;
    p_opts.backend = BackendKind::kCpuParallel;
    p_opts.threads = 4u;
    p_opts.vcd_path = vcd_p;
    Kernel kp(*design, p_opts);
    auto pr = kp.Run();
    ASSERT_TRUE(pr.has_value()) << pr.error().Format();

    EXPECT_EQ(pr->stdout_text, sr->stdout_text);
    EXPECT_EQ(kp.State(), ks.State());
    std::error_code ec;
    std::filesystem::remove(vcd_s, ec);
    std::filesystem::remove(vcd_p, ec);
  }

  // 4. Fallback parity when an external force/release is active mid-simulation.
  {
    const auto sb0 = design->FindSignal("top.u_0.stage_b");
    ASSERT_TRUE(sb0.has_value());
    auto run_forced = [&](BackendKind bk, uint32_t threads) -> RunSnapshot {
      RunOptions opts;
      opts.backend = bk;
      opts.threads = threads;
      Kernel k(*design, opts);
      EXPECT_TRUE(k.RunUntil(22).has_value());
      EXPECT_TRUE(k.ExternalForce(*sb0, Logic4::FromU64(32u, 0xCAFE'BABEu, false)).has_value());
      EXPECT_TRUE(k.RunUntil(52).has_value());
      EXPECT_TRUE(k.ExternalRelease(*sb0).has_value());
      auto r = k.Run();
      EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
      RunSnapshot snap;
      if (r.has_value()) snap.result = std::move(*r);
      for (size_t i = 0u; i < design->signals.size(); ++i) {
        snap.signals.push_back(
            k.State().ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
      }
      return snap;
    };
    const RunSnapshot fs = run_forced(BackendKind::kCpuScalar, 1u);
    const RunSnapshot fp = run_forced(BackendKind::kCpuParallel, 4u);
    ExpectSnapshotsMatch(*design, fs, fp, "forced scalar vs parallel_4t");
  }
}

// =============================================================================
// 11. Adversarial Regression Suite for Comb Levelization, Disjoint WAW,
//     State-Reading Hooks, and EventWait Sensitivity DAG Cycles
// =============================================================================

TEST(SvppTemplateBytecodeTest, LevelizedCombClockDataDeltaBoundaryParityWithAndWithoutVcd) {
  const std::string sv = R"(
module top;
  logic clk = 1'b0;
  logic a;
  logic b;
  logic q = 1'b1;

  assign a = clk;
  assign b = a;

  always_ff @(posedge clk) begin
    q <= b;
  end

  initial begin
    #5 clk = 1'b1;
    #5;
    $display("CLK_DATA q=%0b a=%0b b=%0b", q, a, b);
    $finish;
  end
endmodule
)";

  auto design = CompileString("levelized_clk_data_delta.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto q_sid = design->FindSignal("top.q");
  ASSERT_TRUE(q_sid.has_value());

  const auto base = std::filesystem::temp_directory_path();
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto vcd_path = base / fmt::format("svpp_clk_data_delta_{}.vcd", stamp);

  for (bool enable_vcd : {false, true}) {
    for (const auto& [bk, threads] :
         std::vector<std::pair<BackendKind, uint32_t>>{{BackendKind::kCpuScalar, 1u},
                                                       {BackendKind::kCpuParallel, 4u},
                                                       {BackendKind::kCpuParallel, 8u}}) {
      RunOptions opts;
      opts.backend = bk;
      opts.threads = threads;
      if (enable_vcd) {
        opts.vcd_path = vcd_path;
      }
      Kernel k(*design, opts);
      auto res = k.Run();
      ASSERT_TRUE(res.has_value()) << res.error().Format();
      EXPECT_EQ(k.State().ReadEffective(*q_sid).value().ToU64().value(), 0u)
          << "enable_vcd=" << enable_vcd << " threads=" << threads;
      EXPECT_NE(res->stdout_text.find("CLK_DATA q=0 a=1 b=1"), std::string::npos)
          << res->stdout_text;
    }
  }

  std::error_code ec;
  std::filesystem::remove(vcd_path, ec);
}

TEST(SvppTemplateBytecodeTest, DisjointCommitSliceResizeAndDeferredWawOrderParity) {
  std::string sv = R"(
module top;
  logic [7:0] din = 8'h3A;
  logic [3:0] oob_lsb = 4'd10;
  logic [7:0] s_narrow_slice;
  logic [7:0] s_oob_then_full;

  function automatic logic [7:0] pure_mix(input logic [7:0] v);
    return v ^ 8'h00;
  endfunction

  // Uses pure helper function so EvalPureStmt stages DirectWrite entries into SimWriteLog:
  // (a) narrow 1-bit RHS written to 4-bit slice followed by full-width overwrite, and
  // (b) out-of-bounds slice (deferred to Phase 3) followed by full-width write to same signal.
  always_comb begin
    s_narrow_slice[3:0] = 1'b1;
    s_narrow_slice      = pure_mix(8'hCC);
    s_oob_then_full[oob_lsb +: 4] = 4'hF;
    s_oob_then_full               = pure_mix(8'hCC);
  end
)";

  // Pad independent combinational tiles so parallel workers exceed kParallelCostCutoff and
  // execute Phase-2 disjoint commits concurrently.
  for (int i = 0; i < 96; ++i) {
    sv += fmt::format(
        "  logic [31:0] pad_{0};\n"
        "  always_comb begin\n"
        "    logic [31:0] acc;\n"
        "    acc = {{4{{din}}}} ^ 32'h{1:08x};\n"
        "    for (int k = 0; k < 8; k++) acc = (acc << 1) ^ (acc >> 3) ^ 32'(k + {0});\n"
        "    pad_{0} = acc;\n"
        "  end\n",
        i, static_cast<uint32_t>(0x1020'3040u + static_cast<uint32_t>(i) * 0x0101'0101u));
  }

  sv += R"(
  initial begin
    #5 din = 8'h55;
    #5;
    $display("WAW sn=%02h so=%02h p0=%08h", s_narrow_slice, s_oob_then_full, pad_0);
    $finish;
  end
endmodule
)";

  auto design = CompileString("disjoint_waw_slice_order.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  EXPECT_TRUE(plan.has_disjoint_parallel_commit);

  const auto sn_sid = design->FindSignal("top.s_narrow_slice");
  const auto so_sid = design->FindSignal("top.s_oob_then_full");
  ASSERT_TRUE(sn_sid && so_sid);

  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, true);
  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot par4 = RunDesign(*design, BackendKind::kCpuParallel, 4u, false);
  const RunSnapshot par8 = RunDesign(*design, BackendKind::kCpuParallel, 8u, false);

  EXPECT_EQ(scalar.signals[sn_sid->Index()].ToU64().value(), 0xCCu);
  EXPECT_EQ(scalar.signals[so_sid->Index()].ToU64().value(), 0xCCu);
  ExpectSnapshotsMatch(*design, interp, scalar, "waw interp vs scalar");
  ExpectSnapshotsMatch(*design, interp, par4, "waw interp vs parallel_4t");
  ExpectSnapshotsMatch(*design, interp, par8, "waw interp vs parallel_8t");
}

TEST(SvppTemplateBytecodeTest, DisjointCommitStateReadingIffHookParityAcrossPartitions) {
  std::string sv = R"(
module top;
  logic       in_sig = 1'b0;
  logic       s1;
  logic       s2;
  logic       triggered = 1'b0;

  always_comb s1 = in_sig;
)";

  // Insert enough independent comb tiles between s1 and s2 so s1 and s2 land in different
  // partition buckets and exceed kParallelCostCutoff.
  for (int i = 0; i < 96; ++i) {
    sv += fmt::format(
        "  logic [31:0] mid_{0};\n"
        "  always_comb begin\n"
        "    logic [31:0] acc;\n"
        "    acc = {{32{{in_sig}}}} ^ 32'h{1:08x};\n"
        "    for (int k = 0; k < 8; k++) acc = (acc << 1) ^ (acc >> 2) ^ 32'(k + {0});\n"
        "    mid_{0} = acc;\n"
        "  end\n",
        i, static_cast<uint32_t>(0x0A0B'0C0Du + static_cast<uint32_t>(i) * 0x0001'0003u));
  }

  sv += R"(
  always_comb s2 = in_sig;

  always @(posedge s1 iff s2) begin
    triggered <= 1'b1;
  end

  initial begin
    #5 in_sig = 1'b1;
    #5;
    $display("IFF_HOOK trig=%0b s1=%0b s2=%0b m0=%08h", triggered, s1, s2, mid_0);
    $finish;
  end
endmodule
)";

  auto design = CompileString("disjoint_iff_hook_parity.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  EXPECT_TRUE(plan.has_disjoint_parallel_commit);
  const auto s1_sid = design->FindSignal("top.s1");
  const auto s2_sid = design->FindSignal("top.s2");
  const auto trig_sid = design->FindSignal("top.triggered");
  ASSERT_TRUE(s1_sid && s2_sid && trig_sid);

  // Confirm s1 and s2 reside in different partition buckets under 4 partitions.
  uint32_t b1 = 0u;
  uint32_t b2 = 0u;
  for (size_t i = 0u; i < design->processes.size(); ++i) {
    const auto& ws = design->processes[i].write_signals;
    if (std::ranges::find(ws, *s1_sid) != ws.end()) b1 = plan.process_partition[i];
    if (std::ranges::find(ws, *s2_sid) != ws.end()) b2 = plan.process_partition[i];
  }
  EXPECT_NE(b1, b2) << "s1 and s2 must reside in distinct partition buckets";

  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, true);
  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot par4 = RunDesign(*design, BackendKind::kCpuParallel, 4u, false);
  const RunSnapshot par8 = RunDesign(*design, BackendKind::kCpuParallel, 8u, false);

  EXPECT_EQ(scalar.signals[trig_sid->Index()].ToU64().value(), 0u);
  EXPECT_EQ(par4.signals[trig_sid->Index()].ToU64().value(), 0u);
  EXPECT_EQ(par8.signals[trig_sid->Index()].ToU64().value(), 0u);
  ExpectSnapshotsMatch(*design, interp, scalar, "iff_hook interp vs scalar");
  ExpectSnapshotsMatch(*design, interp, par4, "iff_hook interp vs parallel_4t");
  ExpectSnapshotsMatch(*design, interp, par8, "iff_hook interp vs parallel_8t");
}

TEST(SvppTemplateBytecodeTest, EventWaitSensitivityCycleExcludedFromCombLevels) {
  constexpr uint32_t kUnlevelized = std::numeric_limits<uint32_t>::max();
  const std::string sv = R"(
module top;
  logic a = 1'b0;
  logic b = 1'b0;
  logic c = 1'b0;

  always_comb a = b;
  always @(a) b = c;

  initial begin
    #5 c = 1'b1;
    #5;
    $display("EW_CYC a=%0b b=%0b c=%0b", a, b, c);
    $finish;
  end
endmodule
)";

  auto design = CompileString("event_wait_sens_cycle.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  const auto a_sid = design->FindSignal("top.a");
  const auto b_sid = design->FindSignal("top.b");
  ASSERT_TRUE(a_sid && b_sid);

  int found_a = 0;
  int found_b = 0;
  for (size_t i = 0u; i < design->processes.size(); ++i) {
    const auto& ws = design->processes[i].write_signals;
    if (std::ranges::find(ws, *a_sid) != ws.end()) {
      EXPECT_EQ(plan.comb_level[i], kUnlevelized)
          << "always_comb a = b in cycle with always @(a) b = c must be cyclic (UINT32_MAX)";
      ++found_a;
    }
    if (std::ranges::find(ws, *b_sid) != ws.end()) {
      EXPECT_EQ(plan.comb_level[i], kUnlevelized)
          << "always @(a) b = c in cycle with always_comb a = b must be cyclic (UINT32_MAX)";
      ++found_b;
    }
  }
  EXPECT_EQ(found_a, 1);
  EXPECT_EQ(found_b, 1);

  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, true);
  const RunSnapshot scalar = RunDesign(*design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot par4 = RunDesign(*design, BackendKind::kCpuParallel, 4u, false);
  ExpectSnapshotsMatch(*design, interp, scalar, "ew_cyc interp vs scalar");
  ExpectSnapshotsMatch(*design, interp, par4, "ew_cyc interp vs parallel_4t");
}

// =============================================================================
// 11. TemplateBytecodeRuntime::Build Linear-Time Scale Regression (4,000+ Procs)
// =============================================================================

TEST(SvppTemplateBytecodeTest, TemplateBytecodeBuildScale4096ProcessesLinearTime) {
  const std::string sv = R"(
module wide_tile (
  input  logic [31:0] a,
  input  logic [31:0] b,
  input  logic [31:0] c,
  input  logic [31:0] d,
  input  logic [31:0] e,
  input  logic [31:0] f,
  output logic [31:0] y0,
  output logic [31:0] y1,
  output logic [31:0] y2,
  output logic [31:0] y3
);
  always_comb begin
    y0 = (a + b) ^ (c - d);
    y1 = (b + c) ^ (d - e);
    y2 = (c + d) ^ (e - f);
    y3 = (y0 ^ y1) + (y2 ^ a);
  end
endmodule

module top;
  logic [31:0] a0 = 32'h1, b0 = 32'h2, c0 = 32'h3, d0 = 32'h4, e0 = 32'h5, f0 = 32'h6;
  logic [31:0] a1 = 32'h7, b1 = 32'h8, c1 = 32'h9, d1 = 32'hA, e1 = 32'hB, f1 = 32'hC;
  logic [31:0] y0_0, y1_0, y2_0, y3_0;
  logic [31:0] y0_1, y1_1, y2_1, y3_1;
  wide_tile u0 (.a(a0), .b(b0), .c(c0), .d(d0), .e(e0), .f(f0),
                .y0(y0_0), .y1(y1_0), .y2(y2_0), .y3(y3_0));
  wide_tile u1 (.a(a1), .b(b1), .c(c1), .d(d1), .e(e1), .f(f1),
                .y0(y0_1), .y1(y1_1), .y2(y2_1), .y3(y3_1));
  initial #1 $finish;
endmodule
)";

  auto design = CompileString("bc_scale_4096.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);

  // Locate a template-backed eligible combinational process with 10 signal bindings so
  // replicating it to 4,500+ processes exercises both pre-reserve and 2x geometric growth.
  size_t seed_idx = design->processes.size();
  for (size_t i = 0u; i < design->processes.size(); ++i) {
    const auto& p = design->processes[i];
    const bool elig =
        (i < plan.two_state_cone_eligible.size() && plan.two_state_cone_eligible[i]) ||
        (i < plan.four_state_narrow_cone_eligible.size() &&
         plan.four_state_narrow_cone_eligible[i]);
    if (elig && p.template_id.IsValid()) {
      seed_idx = i;
      break;
    }
  }
  ASSERT_LT(seed_idx, design->processes.size()) << "Expected a template-backed eligible process";

  const svpp::ScopeId seed_scope = design->processes[seed_idx].scope;
  const svpp::ir::TemplateId seed_template_id = design->processes[seed_idx].template_id;
  const svpp::ir::SimProcessKind seed_kind = design->processes[seed_idx].kind;
  const bool seed_is_reactive = design->processes[seed_idx].is_reactive;
  const bool seed_is_var_init = design->processes[seed_idx].is_var_init;
  const std::vector<SignalId> seed_reads = design->processes[seed_idx].read_signals;
  const std::vector<SignalId> seed_writes = design->processes[seed_idx].write_signals;
  const bool seed_elig2 =
      seed_idx < plan.two_state_cone_eligible.size() && plan.two_state_cone_eligible[seed_idx];
  const bool seed_elig4 = seed_idx < plan.four_state_narrow_cone_eligible.size() &&
                          plan.four_state_narrow_cone_eligible[seed_idx];

  constexpr size_t kTargetEligibleProcs = 4500u;
  design->processes.reserve(design->processes.size() + kTargetEligibleProcs);
  plan.two_state_cone_eligible.resize(design->processes.size(), false);
  plan.four_state_narrow_cone_eligible.resize(design->processes.size(), false);
  for (size_t k = 0u; k < kTargetEligibleProcs; ++k) {
    svpp::ir::SimProcess clone;
    clone.id = svpp::ProcessId(static_cast<uint32_t>(design->processes.size()));
    clone.scope = seed_scope;
    clone.template_id = seed_template_id;
    clone.kind = seed_kind;
    clone.is_reactive = seed_is_reactive;
    clone.is_var_init = seed_is_var_init;
    clone.read_signals = seed_reads;
    clone.write_signals = seed_writes;
    design->processes.push_back(std::move(clone));
    plan.two_state_cone_eligible.push_back(seed_elig2);
    plan.four_state_narrow_cone_eligible.push_back(seed_elig4);
  }

  RunOptions probe_opts;
  probe_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, probe_opts);

  TemplateBytecodeRuntime bc_rt;
  const auto t0 = std::chrono::steady_clock::now();
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);
  const auto t1 = std::chrono::steady_clock::now();
  const double build_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

  EXPECT_GE(bc_rt.CompiledProcessCount(), static_cast<uint32_t>(kTargetEligibleProcs));
  EXPECT_EQ(bc_rt.CompiledTemplateProgramCount(), 1u);
  EXPECT_LT(build_ms, 500.0)
      << "TemplateBytecodeRuntime::Build took " << build_ms << " ms for "
      << bc_rt.CompiledProcessCount() << " processes (expected linear-time < 500 ms)";
}

// =============================================================================
// 12. PhaseHook Capability Relaxation (WantsSignalChanges / WantsDeltaEvents / DPI)
// =============================================================================

namespace {

class ConfigurableCapabilityHook final : public PhaseHook {
 public:
  ConfigurableCapabilityHook(bool wants_sig, bool wants_delta)
      : wants_sig_(wants_sig), wants_delta_(wants_delta) {}

  [[nodiscard]] bool WantsSignalChanges() const noexcept override { return wants_sig_; }
  [[nodiscard]] bool WantsDeltaEvents() const noexcept override { return wants_delta_; }

  void OnValueChange(uint64_t /*time*/, uint32_t /*delta*/, SignalId /*sig*/,
                     const Logic4& /*value*/, svpp::ProcessId /*driver*/) override {
    ++value_changes;
  }

  uint64_t value_changes = 0u;

 private:
  bool wants_sig_ = true;
  bool wants_delta_ = true;
};

class IdleDpiDispatcher final : public svpp::sim::DpiDispatcher {
 public:
  svpp::Result<svpp::sim::DpiArgVal> CallImport(const svpp::ir::SimSubprogram& /*sub*/,
                                                std::string_view /*scope_path*/,
                                                std::vector<svpp::sim::DpiArgVal>& /*args*/)
      override {
    return svpp::sim::DpiArgVal{};
  }
};

}  // namespace

TEST(SvppTemplateBytecodeTest, FastEnvAndLevelizationHonorPhaseHookCapabilitiesAndDpi) {
  constexpr int kTiles = 64;
  std::string sv = R"(
module level_tile (
  input  logic        clk,
  input  logic        rst_n,
  input  logic [31:0] seed,
  output logic [31:0] q_out
);
  logic [31:0] s0, s1, s2, s3;
  always_comb begin
    logic [31:0] acc;
    acc = q_out ^ seed;
    for (int k = 0; k < 8; k++) acc = (acc << 1) ^ (acc >> 3) ^ 32'(k * 17 + 5);
    s0 = acc;
  end
  always_comb s1 = (s0 + 32'h1357_9BDF) ^ (s0 >> 5);
  always_comb s2 = (s1 ^ 32'h2468_ACE1) + (s1 << 2);
  always_comb s3 = (s2 + s0) ^ 32'h55AA_33CC;
  always_ff @(posedge clk) begin
    if (!rst_n) q_out <= seed;
    else        q_out <= s3;
  end
endmodule

module top;
  logic clk = 0;
  logic rst_n = 0;
  always #5 clk = ~clk;
)";

  for (int i = 0; i < kTiles; ++i) {
    sv += fmt::format(
        "  logic [31:0] q_{0};\n"
        "  level_tile u_{0} (.clk(clk), .rst_n(rst_n), .seed(32'h{1:08x}), .q_out(q_{0}));\n",
        i, static_cast<uint32_t>(0x1020'3040u + static_cast<uint32_t>(i) * 0x0103'0507u));
  }

  sv += R"(
  initial begin
    #12 rst_n = 1'b1;
    repeat (25) @(posedge clk);
    #1;
    $display("LVL q0=%08h q31=%08h q63=%08h", q_0, q_31, q_63);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_hook_cap_levelize.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  EXPECT_TRUE(plan.has_disjoint_parallel_commit);
  EXPECT_GE(plan.max_comb_level, 3u) << "Expected multi-stage acyclic comb levels";

  auto run_with = [&](BackendKind bk, uint32_t threads, PhaseHook* hook,
                      svpp::sim::DpiDispatcher* dpi) -> RunSnapshot {
    RunOptions opts;
    opts.backend = bk;
    opts.threads = threads;
    Kernel k(*design, opts);
    if (hook != nullptr) k.SetPhaseHook(hook);
    if (dpi != nullptr) k.SetDpiDispatcher(dpi);
    auto res = k.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
    RunSnapshot snap;
    if (res.has_value()) snap.result = std::move(*res);
    snap.fastpath_evals = k.FastPathEvalCount();
    snap.signals.reserve(design->signals.size());
    for (size_t i = 0u; i < design->signals.size(); ++i) {
      snap.signals.push_back(
          k.State().ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
    }
    return snap;
  };

  for (BackendKind bk : {BackendKind::kCpuScalar, BackendKind::kCpuParallel}) {
    const uint32_t threads = (bk == BackendKind::kCpuParallel) ? 4u : 1u;

    const RunSnapshot baseline = run_with(bk, threads, nullptr, nullptr);
    EXPECT_GT(baseline.fastpath_evals, 0u);

    // 1. Non-interfering PhaseHook + attached DpiDispatcher must preserve fast-env & levelization.
    ConfigurableCapabilityHook quiet_hook(/*wants_sig=*/false, /*wants_delta=*/false);
    IdleDpiDispatcher idle_dpi;
    const RunSnapshot quiet_and_dpi = run_with(bk, threads, &quiet_hook, &idle_dpi);
    ExpectSnapshotsMatch(*design, baseline, quiet_and_dpi, "baseline vs quiet_hook+dpi");
    EXPECT_EQ(quiet_and_dpi.result.delta_count, baseline.result.delta_count)
        << "Non-interfering PhaseHook + DpiDispatcher must keep levelized comb absorption active";
    EXPECT_GT(quiet_and_dpi.fastpath_evals, 0u);
    EXPECT_EQ(quiet_hook.value_changes, 0u);

    // 2. Delta-sensitive hook (WantsSignalChanges=false, WantsDeltaEvents=true) disables
    //    levelized absorption while preserving bit-exact results.
    ConfigurableCapabilityHook delta_hook(/*wants_sig=*/false, /*wants_delta=*/true);
    const RunSnapshot delta_run = run_with(bk, threads, &delta_hook, nullptr);
    ExpectSnapshotsMatch(*design, baseline, delta_run, "baseline vs delta_hook");
    EXPECT_GT(delta_run.result.delta_count, baseline.result.delta_count)
        << "WantsDeltaEvents() == true must disable levelized comb delta absorption";

    // 3. Signal-observing hook (WantsSignalChanges=true) disables fast-env & receives callbacks.
    ConfigurableCapabilityHook sig_hook(/*wants_sig=*/true, /*wants_delta=*/false);
    const RunSnapshot sig_run = run_with(bk, threads, &sig_hook, nullptr);
    ExpectSnapshotsMatch(*design, baseline, sig_run, "baseline vs sig_hook");
    EXPECT_GT(sig_run.result.delta_count, baseline.result.delta_count)
        << "WantsSignalChanges() == true must fall back out of no_observer_fast_env";
    EXPECT_GT(sig_hook.value_changes, 0u);
  }
}

// =============================================================================
// 13. Wide (>64b -> <=64b) Signal Slices: Static, Dynamic, OOB, X, Ascending & Force
// =============================================================================

TEST(SvppTemplateBytecodeTest, WideSignalSlicesStaticDynamicOobXAndForceParity) {
  const std::string sv = R"(
module top;
  logic [255:0]      w4    = 256'hFEDC_BA98_7654_3210_1122_3344_5566_7788_AAAA_BBBB_CCCC_DDDD_0123_4567_89AB_CDEF;
  logic [31:158]     w_asc = 128'h1234_5678_9ABC_DEF0_CAFE_BABE_DEAD_BEEF;
  bit   [191:0]      w2    = 192'h0011_2233_4455_6677_8899_AABB_CCDD_EEFF_1357_9BDF_2468_ACE0;
  logic [3:0][31:0]  w2d   = {32'hA0A1_A2A3, 32'hB0B1_B2B3, 32'hC0C1_C2C3, 32'hD0D1_D2D3};
  logic signed [15:0] dyn_idx = 16'sd30;
  logic [7:0]         asc_idx = 8'd35;
  logic [1:0]         lane_sel = 2'd2;

  logic [31:0]  c_straddle;
  logic [63:0]  c_hi64;
  logic [15:0]  d_plus;
  logic [15:0]  d_minus;
  logic [7:0]   d_asc;
  logic [15:0]  d_w2;
  logic [7:0]   d_2d_byte;
  logic         d_bit;

  always_comb begin
    c_straddle = w4[47:16];
    c_hi64     = w4[255:192];
    d_plus     = w4[dyn_idx +: 16];
    d_minus    = w4[dyn_idx -: 16];
    d_asc      = w_asc[asc_idx +: 8];
    d_w2       = w2[dyn_idx +: 16];
    d_2d_byte  = w2d[lane_sel][15:8];
    d_bit      = w4[dyn_idx];
  end

  initial begin
    #2;
    $display("W0 cs=%08h hi=%016h dp=%04h dm=%04h da=%02h w2=%04h b2d=%02h bt=%0b",
             c_straddle, c_hi64, d_plus, d_minus, d_asc, d_w2, d_2d_byte, d_bit);
    // Partial high OOB on 256-bit 4-state and 192-bit 2-state.
    dyn_idx  = 16'sd250;
    asc_idx  = 8'd155;
    lane_sel = 2'd3;
    #2;
    $display("W1 dp=%b dm=%04h da=%b w2=%04h b2d=%02h bt=%0b",
             d_plus, d_minus, d_asc, d_w2, d_2d_byte, d_bit);
    // Negative signed index (partial low OOB for +:, full OOB for -: and bit select).
    dyn_idx = -16'sd4;
    #2;
    $display("W2 dp=%b dm=%b w2=%04h bt=%b", d_plus, d_minus, d_w2, d_bit);
    // Unknown dynamic index: 4-state -> X, 2-state -> 0.
    dyn_idx = 16'h00x4;
    asc_idx = 8'b010z_0000;
    #2;
    $display("W3 dp=%b dm=%b da=%b w2=%04h bt=%b", d_plus, d_minus, d_asc, d_w2, d_bit);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_wide_slices.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  RunOptions probe_opts;
  probe_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, probe_opts);
  TemplateBytecodeRuntime bc_rt;
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);

  bool comb_compiled = false;
  for (const auto& p : design->processes) {
    if (p.kind == svpp::ir::SimProcessKind::kAlwaysComb) {
      EXPECT_TRUE(bc_rt.HasProcessProgram(p.id))
          << "always_comb with >64b -> <=64b slices must compile into bytecode";
      comb_compiled = true;
    }
  }
  EXPECT_TRUE(comb_compiled);

  VerifyFourWayEquivalence(*design, "wide_slices");

  // Also verify external ForceSlice on a wide signal read by bytecode.
  const auto w4_sid = design->FindSignal("top.w4");
  const auto cs_sid = design->FindSignal("top.c_straddle");
  ASSERT_TRUE(w4_sid && cs_sid);
  RunOptions fopts;
  fopts.backend = BackendKind::kCpuScalar;
  fopts.interactive_stop = true;
  Kernel fk(*design, fopts);
  ASSERT_TRUE(fk.RunUntil(1).has_value());
  ASSERT_TRUE(
      fk.ExternalForceSlice(*w4_sid, 24u, 16u, Logic4::FromU64(16u, 0xBEEFu, false)).has_value());
  ASSERT_TRUE(fk.RunUntil(3).has_value());
  const uint64_t cs_val = fk.State().ReadEffective(*cs_sid).value().ToU64().value();
  EXPECT_EQ((cs_val >> 8u) & 0xFFFFu, 0xBEEFu);
}

// =============================================================================
// 14. Pure Bit-Vector SysFuncIrExpr Parity ($onehot/$onehot0/$countones/$isunknown/
//     $clog2/$signed/$unsigned)
// =============================================================================

TEST(SvppTemplateBytecodeTest, PureSysFuncBitVectorFourStateParity) {
  const std::string sv = R"(
module top;
  logic [15:0]       vec = 16'h0008;
  logic [63:0]       v64 = 64'h8000_0000_0000_0000;
  logic [7:0]        u8  = 8'hFF;
  logic signed [7:0] s8  = -8'sd1;

  logic        oh;
  logic        oh0;
  logic        is_unk;
  logic [31:0] cnt;
  logic [31:0] cl2;
  logic [31:0] cl2_64;
  logic        sg_lt;
  logic        ug_gt;
  logic [15:0] ext_sg;
  logic [15:0] ext_ug;

  always_comb begin
    oh     = $onehot(vec);
    oh0    = $onehot0(vec);
    cnt    = $countones(vec);
    is_unk = $isunknown(vec);
    cl2    = $clog2(vec);
    cl2_64 = $clog2(v64);
    sg_lt  = ($signed(u8) < $signed(8'h01));
    ug_gt  = ($unsigned(s8) > $unsigned(8'sd1));
    ext_sg = $signed(u8);
    ext_ug = $unsigned(s8);
  end

  initial begin
    #2;
    $display("S0 oh=%0b oh0=%0b unk=%0b cnt=%0d cl2=%0d cl64=%0d slt=%0b ugt=%0b es=%04h eu=%04h",
             oh, oh0, is_unk, cnt, cl2, cl2_64, sg_lt, ug_gt, ext_sg, ext_ug);
    vec = 16'h0000;
    v64 = 64'h0000_0000_0000_0001;
    #2;
    $display("S1 oh=%0b oh0=%0b unk=%0b cnt=%0d cl2=%0d cl64=%0d",
             oh, oh0, is_unk, cnt, cl2, cl2_64);
    vec = 16'b0000_0000_0001_0x0z;
    v64 = 64'hxxxx_xxxx_xxxx_xxxx;
    #2;
    $display("S2 oh=%0b oh0=%0b unk=%0b cnt=%0d cl2=%0d cl64=%0d",
             oh, oh0, is_unk, cnt, cl2, cl2_64);
    vec = 16'b0000_0000_0000_xz00;
    v64 = 64'hFFFF_FFFF_FFFF_FFFF;
    #2;
    $display("S3 oh=%0b oh0=%0b unk=%0b cnt=%0d cl2=%0d cl64=%0d",
             oh, oh0, is_unk, cnt, cl2, cl2_64);
    vec = 16'h0005;
    u8  = 8'h7F;
    s8  = 8'sd2;
    #2;
    $display("S4 oh=%0b oh0=%0b unk=%0b cnt=%0d cl2=%0d slt=%0b ugt=%0b es=%04h eu=%04h",
             oh, oh0, is_unk, cnt, cl2, sg_lt, ug_gt, ext_sg, ext_ug);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_pure_sysfuncs.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  RunOptions probe_opts;
  probe_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, probe_opts);
  TemplateBytecodeRuntime bc_rt;
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);

  bool comb_compiled = false;
  for (const auto& p : design->processes) {
    if (p.kind == svpp::ir::SimProcessKind::kAlwaysComb) {
      EXPECT_TRUE(bc_rt.HasProcessProgram(p.id))
          << "always_comb with pure bit-vector sysfuncs must compile into bytecode";
      comb_compiled = true;
    }
  }
  EXPECT_TRUE(comb_compiled);

  VerifyFourWayEquivalence(*design, "pure_sysfuncs");

  // Also verify warn_two_state = true falls through cleanly without miscomputation.
  RunOptions w2s_opts;
  w2s_opts.backend = BackendKind::kCpuScalar;
  w2s_opts.xprop.warn_two_state = true;
  Kernel wk(*design, w2s_opts);
  auto wres = wk.Run();
  ASSERT_TRUE(wres.has_value()) << wres.error().Format();
  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, true);
  EXPECT_EQ(wres->stdout_text, interp.result.stdout_text);
}

// =============================================================================
// 15. IEEE 1800-2023 §11.4.13 InsideIrExpr (Wildcards, Ranges, X, Signed/Unsigned)
// =============================================================================

TEST(SvppTemplateBytecodeTest, InsideExprWildcardsRangesAndFourStateParity) {
  const std::string sv = R"(
module top;
  logic [7:0]        val   = 8'b1010_0101;
  logic signed [7:0] sval  = -8'sd3;
  logic [7:0]        lo_b  = 8'd10;
  logic [7:0]        hi_b  = 8'd20;

  logic m_wild;
  logic m_x_override;
  logic m_range;
  logic m_inv_range;
  logic m_signed_mix;
  logic m_tol_fallback;

  always_comb begin
    m_wild       = val inside {8'b1010_????, 8'hFF};
    m_x_override = val inside {8'b1010_0101, 8'b10?0_0101};
    m_range      = val inside {8'd3, [lo_b : hi_b], 8'd42};
    m_inv_range  = val inside {[8'd30 : 8'd10]};
    m_signed_mix = sval inside {[-8'sd5 : 8'd5]};
  end

  // Tolerance ranges must be rejected by bytecode compiler and handled identically by fallback.
  always_comb begin
    m_tol_fallback = val inside {[8'd100 +/- 8'd5]};
  end

  initial begin
    #2;
    $display("I0 w=%b xo=%b r=%b inv=%b sm=%b tol=%b",
             m_wild, m_x_override, m_range, m_inv_range, m_signed_mix, m_tol_fallback);
    // LHS X: mismatches non-care -> 0; hits care -> X unless later wildcard matches 1!
    val  = 8'b10x0_0101;
    sval = -8'sd1;
    lo_b = 8'd5;
    hi_b = 8'hxx;
    #2;
    $display("I1 w=%b xo=%b r=%b inv=%b sm=%b tol=%b",
             m_wild, m_x_override, m_range, m_inv_range, m_signed_mix, m_tol_fallback);
    // X upper bound with 0-dominance: val=2 < lo=5 -> 1'b0 (NOT X!).
    val  = 8'd2;
    lo_b = 8'd5;
    hi_b = 8'hxx;
    sval = 8'sd6;
    #2;
    $display("I2 w=%b xo=%b r=%b inv=%b sm=%b tol=%b",
             m_wild, m_x_override, m_range, m_inv_range, m_signed_mix, m_tol_fallback);
    // X lower bound with 0-dominance: val=10 > hi=5 -> 1'b0 (NOT X!); val=4 <= hi=5 -> 1'bx!
    val  = 8'd10;
    lo_b = 8'hxx;
    hi_b = 8'd5;
    #2;
    $display("I3 r=%b", m_range);
    val  = 8'd4;
    #2;
    $display("I4 r=%b", m_range);
    val  = 8'd102;
    #2;
    $display("I5 tol=%b", m_tol_fallback);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_inside_expr.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  RunOptions probe_opts;
  probe_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, probe_opts);
  TemplateBytecodeRuntime bc_rt;
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);

  int compiled_comb = 0;
  int rejected_comb = 0;
  for (const auto& p : design->processes) {
    if (p.kind == svpp::ir::SimProcessKind::kAlwaysComb) {
      if (bc_rt.HasProcessProgram(p.id)) {
        ++compiled_comb;
      } else {
        ++rejected_comb;
      }
    }
  }
  EXPECT_EQ(compiled_comb, 1) << "Scalar/range inside always_comb must compile into bytecode";
  EXPECT_EQ(rejected_comb, 1) << "Tolerance-range inside always_comb must be rejected by bytecode";

  VerifyFourWayEquivalence(*design, "inside_expr");
}

// =============================================================================
// 16. Fixed ArrayReadExpr (1D/2D, Ascending/Descending/Non-Zero, OOB/X,
//     Lazy Unallocated `--initreg=0`/`1`, and External Force)
// =============================================================================

TEST(SvppTemplateBytecodeTest, FixedArrayReadMultiDimInitRegForceOobXParity) {
  const std::string sv = R"(
module top;
  logic [15:0] arr_asc [0:7];
  logic [15:0] arr_desc [7:0];
  logic [15:0] arr_nz [4:11];
  logic [15:0] arr_2d [0:3][3:0];
  bit   [15:0] arr_2s [0:7];
  logic [63:0] arr_64 [0:3];
  logic [15:0] lazy_mem [0:2047];

  logic signed [7:0] idx = 8'sd2;
  logic [3:0]        nz_idx = 4'd6;
  logic [2:0]        row = 3'd1;
  logic [2:0]        col = 3'd2;
  logic [11:0]       lazy_idx = 12'd512;

  logic [15:0] o_const;
  logic [15:0] o_asc;
  logic [15:0] o_desc;
  logic [15:0] o_nz;
  logic [15:0] o_2d;
  logic [15:0] o_2s;
  logic [63:0] o_64;
  logic [15:0] o_lazy;

  always_comb begin
    o_const = arr_asc[3];
    o_asc   = arr_asc[idx];
    o_desc  = arr_desc[idx];
    o_nz    = arr_nz[nz_idx];
    o_2d    = arr_2d[row][col];
    o_2s    = arr_2s[idx];
    o_64    = arr_64[idx[1:0]];
    o_lazy  = lazy_mem[lazy_idx];
  end

  initial begin
    for (int k = 0; k < 8; k++) begin
      arr_asc[k]    = 16'h1000 + 16'(k);
      arr_desc[k]   = 16'h2000 + 16'(k);
      arr_nz[k + 4] = 16'h3000 + 16'(k);
      arr_2s[k]     = 16'h4000 + 16'(k);
    end
    for (int r = 0; r < 4; r++) begin
      arr_64[r] = 64'hABCD_0000_0000_0000 + 64'(r * 64'h0001_0000_0000_0001);
      for (int c = 0; c < 4; c++) begin
        arr_2d[r][c] = 16'h5000 + 16'(r * 16 + c);
      end
    end
    #2;
    $display("A0 c=%04h a=%04h d=%04h nz=%04h td=%04h s2=%04h w64=%016h lz=%04h",
             o_const, o_asc, o_desc, o_nz, o_2d, o_2s, o_64, o_lazy);
    // Out-of-bounds positive & negative indices.
    idx    = -8'sd1;
    nz_idx = 4'd2;
    row    = 3'd5;
    #2;
    $display("A1 a=%b d=%b nz=%b td=%b s2=%04h", o_asc, o_desc, o_nz, o_2d, o_2s);
    // Unknown index: 4-state -> X, 2-state -> 0.
    idx = 8'b0000_0x01;
    row = 3'b0x1;
    #2;
    $display("A2 a=%b td=%b s2=%04h", o_asc, o_2d, o_2s);
    idx = 8'sd3;
    row = 3'd2;
    col = 3'd1;
    #2;
    $display("A3 a=%04h d=%04h td=%04h w64=%016h", o_asc, o_desc, o_2d, o_64);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_fixed_array_read.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  RunOptions probe_opts;
  probe_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, probe_opts);
  TemplateBytecodeRuntime bc_rt;
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);

  bool comb_compiled = false;
  for (const auto& p : design->processes) {
    if (p.kind == svpp::ir::SimProcessKind::kAlwaysComb) {
      EXPECT_TRUE(bc_rt.HasProcessProgram(p.id))
          << "always_comb with fixed ArrayReadExpr must compile into bytecode";
      comb_compiled = true;
    }
  }
  EXPECT_TRUE(comb_compiled);

  VerifyFourWayEquivalence(*design, "fixed_array_read");

  // Verify lazy unallocated `lazy_mem` honors `--initreg=0` and `--initreg=1` bit-exact.
  const auto o_lazy_sid = design->FindSignal("top.o_lazy");
  ASSERT_TRUE(o_lazy_sid.has_value());
  for (const auto& [mode, expected_val] :
       std::vector<std::pair<svpp::sim::InitRegMode, uint64_t>>{
           {svpp::sim::InitRegMode::kZero, 0x0000u},
           {svpp::sim::InitRegMode::kOne, 0xFFFFu}}) {
    RunOptions opts_i;
    opts_i.backend = BackendKind::kCpuScalar;
    opts_i.initreg.mode = mode;
    Kernel ki(*design, opts_i);
    ForceInterpreterHook hook;
    ki.SetPhaseHook(&hook);
    auto ri = ki.Run();
    ASSERT_TRUE(ri.has_value()) << ri.error().Format();

    RunOptions opts_b;
    opts_b.backend = BackendKind::kCpuScalar;
    opts_b.initreg.mode = mode;
    Kernel kb(*design, opts_b);
    auto rb = kb.Run();
    ASSERT_TRUE(rb.has_value()) << rb.error().Format();

    EXPECT_GT(kb.FastPathEvalCount(), 0u);
    EXPECT_EQ(rb->stdout_text, ri->stdout_text);
    EXPECT_EQ(kb.State().ReadEffective(*o_lazy_sid).value().ToU64().value(), expected_val);
  }

  // Verify external force on an unpacked array element read by bytecode.
  const auto arr_asc_id = design->FindArray("top.arr_asc");
  const auto o_const_sid = design->FindSignal("top.o_const");
  ASSERT_TRUE(arr_asc_id && o_const_sid);
  RunOptions fopts;
  fopts.backend = BackendKind::kCpuScalar;
  fopts.interactive_stop = true;
  Kernel fk(*design, fopts);
  ASSERT_TRUE(fk.RunUntil(1).has_value());
  ASSERT_TRUE(
      fk.ExternalForceArrayElem(*arr_asc_id, 3u, Logic4::FromU64(16u, 0xCAFEu, false)).has_value());
  ASSERT_TRUE(fk.RunUntil(3).has_value());
  EXPECT_EQ(fk.State().ReadEffective(*o_const_sid).value().ToU64().value(), 0xCAFEu);
  ASSERT_TRUE(fk.ExternalReleaseArrayElem(*arr_asc_id, 3u).has_value());
  ASSERT_TRUE(fk.RunUntil(5).has_value());
  EXPECT_EQ(fk.State().ReadEffective(*o_const_sid).value().ToU64().value(), 0x1003u);
}

// =============================================================================
// 17. Standalone BcProgram Fallback When BindProgramToProcess Rejects Instance
// =============================================================================

TEST(SvppTemplateBytecodeTest, StandaloneProgramFallbackOnTemplateInstanceMismatch) {
  const std::string sv = R"(
module add_tile (
  input  logic [7:0] a,
  input  logic [7:0] b,
  output logic [7:0] y
);
  always_comb y = (a + b) ^ 8'h5A;
endmodule

module top;
  logic [7:0] a0 = 8'h12, b0 = 8'h34, y0;
  logic [7:0] a1 = 8'h56, b1 = 8'h78, y1;
  add_tile u0 (.a(a0), .b(b0), .y(y0));
  add_tile u1 (.a(a1), .b(b1), .y(y1));
  initial begin
    #5;
    $display("FB0 y0=%02h y1=%02h", y0, y1);
    a0 = 8'h23; b0 = 8'h45;
    a1 = 8'h67; b1 = 8'h89;
    #5;
    $display("FB1 y0=%02h y1=%02h", y0, y1);
    a0 = 8'b10x1_0100;
    a1 = 8'hA5; b1 = 8'h11;
    #5;
    $display("FB2 y0=%b y1=%02h", y0, y1);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_standalone_fallback.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Locate the two templated always_comb processes sharing the same TemplateId.
  std::vector<size_t> tmpl_procs;
  for (size_t i = 0u; i < design->processes.size(); ++i) {
    const auto& p = design->processes[i];
    if (p.kind == svpp::ir::SimProcessKind::kAlwaysComb && p.template_id.IsValid()) {
      tmpl_procs.push_back(i);
    }
  }
  ASSERT_EQ(tmpl_procs.size(), 2u) << "Expected two instances sharing one ProcessTemplate";
  ASSERT_EQ(design->processes[tmpl_procs[0]].template_id,
            design->processes[tmpl_procs[1]].template_id);

  // Mutate the second instance's bound signals to 2-state (`four_state = false`) so
  // BindProgramToProcess rejects instance 1 against instance 0's 4-state template BcProgram.
  const auto u1_sig_table = design->ProcessSigTable(design->processes[tmpl_procs[1]]);
  ASSERT_FALSE(u1_sig_table.empty());
  for (SignalId sid : u1_sig_table) {
    if (sid.IsValid() && sid.Index() < design->signals.size()) {
      design->signals[sid.Index()].four_state = false;
    }
  }

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  RunOptions probe_opts;
  probe_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, probe_opts);
  TemplateBytecodeRuntime bc_rt;
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);

  const svpp::ProcessId p0 = design->processes[tmpl_procs[0]].id;
  const svpp::ProcessId p1 = design->processes[tmpl_procs[1]].id;
  EXPECT_TRUE(bc_rt.HasProcessProgram(p0));
  EXPECT_TRUE(bc_rt.HasProcessProgram(p1))
      << "Instance rejected by BindProgramToProcess must fall back to standalone BcProgram";
  ASSERT_NE(bc_rt.ProgramForProcess(p0), nullptr);
  ASSERT_NE(bc_rt.ProgramForProcess(p1), nullptr);
  EXPECT_TRUE(bc_rt.ProgramForProcess(p0)->from_template);
  EXPECT_FALSE(bc_rt.ProgramForProcess(p1)->from_template);
  EXPECT_GE(bc_rt.CompiledTemplateProgramCount(), 1u);
  EXPECT_GE(bc_rt.CompiledStandaloneFallbackCount(), 1u);

  const RunSnapshot interp = RunDesign(*design, BackendKind::kCpuScalar, 1u, true);
  const RunSnapshot scalar_bc = RunDesign(*design, BackendKind::kCpuScalar, 1u, false);
  const RunSnapshot parallel_bc = RunDesign(*design, BackendKind::kCpuParallel, 4u, false);
  EXPECT_GT(scalar_bc.fastpath_evals, 0u);
  EXPECT_GT(parallel_bc.fastpath_evals, 0u);
  ExpectSnapshotsMatch(*design, interp, scalar_bc, "standalone_fallback interp vs scalar");
  ExpectSnapshotsMatch(*design, interp, parallel_bc, "standalone_fallback interp vs parallel");
}

// =============================================================================
// 18. Written-Local Bitmask Preserves Read-Only Locals & Commits Written Locals
// =============================================================================

TEST(SvppTemplateBytecodeTest, WrittenLocalBitmaskTracksOnlyModifiedLocals) {
  const std::string sv = R"(
module top;
  logic       clk = 0;
  logic       en  = 1'b1;
  logic [7:0] din = 8'h15;
  logic [7:0] q_out = 8'h00;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    bit   [7:0] ro_zero;
    logic [7:0] acc;
    bit   [7:0] ro_other;
    if (en) begin
      acc = (din ^ ro_zero) + 8'h3C;
    end
    q_out <= acc ^ ro_other;
  end

  initial begin
    @(posedge clk);
    #1;
    $display("WL0 q=%02h", q_out);
    din = 8'h42;
    en  = 1'b0;
    @(posedge clk);
    #1;
    $display("WL1 q=%02h", q_out);
    en = 1'b1;
    @(posedge clk);
    #1;
    $display("WL2 q=%02h", q_out);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_written_local_mask.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  RunOptions probe_opts;
  probe_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, probe_opts);
  TemplateBytecodeRuntime bc_rt;
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);

  bool checked_ff = false;
  for (const auto& p : design->processes) {
    if (p.kind == svpp::ir::SimProcessKind::kAlwaysFf) {
      ASSERT_TRUE(bc_rt.HasProcessProgram(p.id));
      const auto* prog = bc_rt.ProgramForProcess(p.id);
      ASSERT_NE(prog, nullptr);
      EXPECT_GE(prog->num_locals, 3u);
      EXPECT_FALSE(prog->repack_all_locals);
      // Only `acc` is written; the two read-only locals must have 0 bits in written_local_mask.
      EXPECT_EQ(std::popcount(prog->written_local_mask), 1)
          << "Expected exactly 1 written local bit set in written_local_mask";
      checked_ff = true;
    }
  }
  EXPECT_TRUE(checked_ff);

  VerifyFourWayEquivalence(*design, "written_local_mask");
}

// =============================================================================
// 19. 4-State Short-Circuit `&&`, `||`, and `? :` (Including X Conditions &
//     Linear-Size Nested Priority Mux)
// =============================================================================

TEST(SvppTemplateBytecodeTest, ShortCircuitFourStateLogAndLogOrAndTernaryParity) {
  const std::string sv = R"(
module top;
  logic [3:0] a = 4'b0000;
  logic [3:0] b = 4'b0000;
  logic [3:0] cond_v = 4'b0000;
  logic [7:0] t_val = 8'b1010_01xz;
  logic [7:0] f_val = 8'b1001_00xz;
  logic [3:0] sel = 4'd0;

  logic       and_res;
  logic       or_res;
  logic [7:0] tern_res;
  logic [7:0] mux_res;

  always_comb begin
    and_res  = a && b;
    or_res   = a || b;
    tern_res = cond_v ? t_val : f_val;
    mux_res  = (sel == 4'd0)  ? 8'h10 :
               (sel == 4'd1)  ? 8'h21 :
               (sel == 4'd2)  ? 8'h32 :
               (sel == 4'd3)  ? 8'h43 :
               (sel == 4'd4)  ? 8'h54 :
               (sel == 4'd5)  ? 8'h65 :
               (sel == 4'd6)  ? 8'h76 :
               (sel == 4'd7)  ? 8'h87 :
               (sel == 4'd8)  ? 8'h98 :
               (sel == 4'd9)  ? 8'hA9 :
               (sel == 4'd10) ? 8'hBA :
               (sel == 4'd11) ? 8'hCB : 8'hDC;
  end

  initial begin
    // Exhaustive 4-state combinations for a && b and a || b (0, 1, x, z, multi-bit true/X).
    logic [3:0] vals [0:5];
    vals[0] = 4'b0000;  // F
    vals[1] = 4'b0001;  // T
    vals[2] = 4'b010x;  // T (has known 1 bit despite X)
    vals[3] = 4'b000x;  // X (no known 1 bit, has X)
    vals[4] = 4'b00z0;  // X (no known 1 bit, has Z)
    vals[5] = 4'bxxxx;  // X

    for (int i = 0; i < 6; i++) begin
      for (int j = 0; j < 6; j++) begin
        a = vals[i];
        b = vals[j];
        cond_v = vals[i];
        sel = 4'(i + j);
        #1;
        $display("SC[%0d,%0d] and=%b or=%b tern=%b mux=%02h", i, j, and_res, or_res, tern_res, mux_res);
      end
    end
    // X on nested priority mux selector must bit-merge cleanly.
    sel = 4'b00x1;
    #1;
    $display("SC_MUX_X mux=%b", mux_res);
    $finish;
  end
endmodule
)";

  auto design = CompileString("bc_short_circuit_4s.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const PartitionPlan plan = svpp::ir::BuildPartitionPlan(*design, 4u);
  RunOptions probe_opts;
  probe_opts.backend = BackendKind::kCpuScalar;
  Kernel probe_kernel(*design, probe_opts);
  TemplateBytecodeRuntime bc_rt;
  bc_rt.Build(*design, probe_kernel.State(), probe_kernel.LayoutCertificate(), plan);

  bool checked_sc = false;
  for (const auto& p : design->processes) {
    if (p.kind == svpp::ir::SimProcessKind::kAlwaysComb) {
      ASSERT_TRUE(bc_rt.HasProcessProgram(p.id));
      const auto* prog = bc_rt.ProgramForProcess(p.id);
      ASSERT_NE(prog, nullptr);
      bool saw_j_kf = false;
      bool saw_j_t = false;
      for (const auto& inst : prog->code) {
        if (inst.op == svpp::sim::detail::BcOp::kJumpIfKnownFalse) saw_j_kf = true;
        if (inst.op == svpp::sim::detail::BcOp::kJumpIfTrue) saw_j_t = true;
      }
      EXPECT_TRUE(saw_j_kf) << "Short-circuit && and ?: must emit kJumpIfKnownFalse";
      EXPECT_TRUE(saw_j_t) << "Short-circuit || and ?: must emit kJumpIfTrue";
      EXPECT_LT(prog->code.size(), 256u)
          << "12-level nested ternary chain must emit O(N) bytecode, not exponential";
      checked_sc = true;
    }
  }
  EXPECT_TRUE(checked_sc);

  VerifyFourWayEquivalence(*design, "short_circuit_4s");
}

}  // namespace
