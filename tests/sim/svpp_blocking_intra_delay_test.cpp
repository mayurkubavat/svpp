/// @file svpp_blocking_intra_delay_test.cpp
/// @brief IEEE 1800-2023 §9.4.5 blocking intra-assignment delay (`lhs = #d rhs`) tests:
///        clock generators (scalar == parallel), pre-delay RHS & LHS index capture, `#0`
///        inactive-region scheduling, whole-array and container snapshots, HVL GC root
///        retention across suspension, `disable` cancellation, and checkpoint round-trip.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;
using namespace svpp::sim;

Result<RunResult> RunSv(std::string_view code, BackendKind backend = BackendKind::kCpuScalar,
                        std::optional<uint64_t> max_time = std::nullopt) {
  auto design = frontend::CompileString("blocking_intra_delay.sv", std::string(code));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions opts;
  opts.backend = backend;
  opts.threads = 4;
  opts.max_time = max_time;
  Kernel kernel(*design, std::move(opts));
  return kernel.Run();
}

TEST(SvppBlockingIntraDelayTest, ClockGeneratorScalarAndParallel) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
module top;
  localparam realtime half_cycle = 0.5;
  logic clk_a;
  logic clk_b = 1'b0;
  int edges_a = 0;
  int edges_b = 0;

  initial begin
    clk_a = #1ps 1'b0;
    forever clk_a = #(half_cycle) ~clk_a;
  end

  always clk_b = #(half_cycle) ~clk_b;

  always @(posedge clk_a or negedge clk_a) begin
    edges_a = edges_a + 1;
    $display("A t=%.3f clk=%b n=%0d", $realtime, clk_a, edges_a);
  end

  always @(posedge clk_b or negedge clk_b) begin
    edges_b = edges_b + 1;
    $display("B t=%.3f clk=%b n=%0d", $realtime, clk_b, edges_b);
  end

  initial begin
    #2.2ns;
    $display("DONE a=%0d b=%0d", edges_a, edges_b);
    $finish;
  end
endmodule
)sv";

  auto scalar = RunSv(kSv, BackendKind::kCpuScalar);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().Format();
  EXPECT_EQ(scalar->stdout_text,
            "A t=0.001 clk=0 n=1\n"
            "B t=0.500 clk=1 n=1\n"
            "A t=0.501 clk=1 n=2\n"
            "B t=1.000 clk=0 n=2\n"
            "A t=1.001 clk=0 n=3\n"
            "B t=1.500 clk=1 n=3\n"
            "A t=1.501 clk=1 n=4\n"
            "B t=2.000 clk=0 n=4\n"
            "A t=2.001 clk=0 n=5\n"
            "DONE a=5 b=4\n");

  auto parallel = RunSv(kSv, BackendKind::kCpuParallel);
  ASSERT_TRUE(parallel.has_value()) << parallel.error().Format();
  EXPECT_EQ(parallel->stdout_text, scalar->stdout_text);
}

TEST(SvppBlockingIntraDelayTest, RhsEvaluatedBeforeDelayAndBlocksSubsequentStmts) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [7:0] a = 8'd0;
  logic [7:0] b = 8'd0;
  logic [7:0] after_t = 8'd0;

  initial begin
    a = 8'd1;
    b = #5 a;
    after_t = $time;
    $display("AFTER t=%0t a=%0d b=%0d", $time, a, b);
  end

  initial begin
    #2;
    a = 8'd2;
    $display("MID t=%0t a=%0d b=%0d", $time, a, b);
    #2;
    $display("PRE t=%0t a=%0d b=%0d", $time, a, b);
    #4;
    $display("END t=%0t a=%0d b=%0d after=%0d", $time, a, b, after_t);
    $finish;
  end
endmodule
)sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "MID t=2 a=2 b=0\n"
            "PRE t=4 a=2 b=0\n"
            "AFTER t=5 a=2 b=1\n"
            "END t=8 a=2 b=1 after=5\n");
}

TEST(SvppBlockingIntraDelayTest, ZeroDelaySchedulesInInactiveRegionWithCapturedRhs) {
  constexpr std::string_view kSv = R"sv(
module top;
  int a = 0;
  int b = 0;
  int step_order = 0;

  initial begin
    a = 1;
    b = #0 a;
    step_order = step_order * 10 + 2;
    $display("INACTIVE t=%0t a=%0d b=%0d order=%0d", $time, a, b, step_order);
  end

  initial begin
    // Mutates `a` in Active after the sibling captured `a == 1` and suspended on `#0`.
    a = 2;
    step_order = step_order * 10 + 1;
    $display("ACTIVE t=%0t a=%0d b=%0d order=%0d", $time, a, b, step_order);
    #1;
    $display("FINAL t=%0t a=%0d b=%0d order=%0d", $time, a, b, step_order);
    $finish;
  end
endmodule
)sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "ACTIVE t=0 a=2 b=0 order=1\n"
            "INACTIVE t=0 a=2 b=1 order=12\n"
            "FINAL t=1 a=2 b=1 order=12\n");
}

TEST(SvppBlockingIntraDelayTest, ArrayElementIndexAndWholeArraySnapshotCapturedPreDelay) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [7:0] arr [0:3];
  logic [7:0] src [0:3];
  logic [7:0] dst [0:3];
  int idx;
  logic [7:0] val;

  initial begin
    for (int k = 0; k < 4; k++) begin
      arr[k] = 8'h00;
      src[k] = 8'h10 + k;
      dst[k] = 8'h00;
    end
    idx = 1;
    val = 8'hAA;
    fork
      begin
        arr[idx] = #5 val;
      end
      begin
        dst = #5 src;
      end
      begin
        #2;
        idx = 3;
        val = 8'hFF;
        src[0] = 8'h90;
        src[1] = 8'h91;
        src[2] = 8'h92;
        src[3] = 8'h93;
      end
    join
    $display("ARR=%02x,%02x,%02x,%02x", arr[0], arr[1], arr[2], arr[3]);
    $display("DST=%02x,%02x,%02x,%02x", dst[0], dst[1], dst[2], dst[3]);
    $finish;
  end
endmodule
)sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "ARR=00,aa,00,00\n"
            "DST=10,11,12,13\n");
}

TEST(SvppBlockingIntraDelayTest, LocalVarHvlHandleSurvivesGcAndContainerSnapshot) {
  constexpr std::string_view kSv = R"sv(
class payload_c;
  int v;
  function new(int x);
    v = x;
  endfunction
endclass

module top;
  payload_c dst_obj;
  int q_src[$];
  int q_dst[$];

  task automatic run_test(output int local_out);
    payload_c tmp;
    int loc;
    loc = 10;
    tmp = new(42);
    q_src = '{1, 2, 3};
    fork
      begin
        dst_obj = #5 tmp;
      end
      begin
        q_dst = #5 q_src;
      end
      begin
        loc = #5 loc + 7;
      end
      begin
        #1;
        tmp = null;
        q_src.push_back(99);
      end
    join
    local_out = loc;
  endtask

  initial begin
    int out_v;
    run_test(out_v);
    $display("OBJ=%0d LOC=%0d Q=%0d:%0d,%0d,%0d",
             (dst_obj != null ? dst_obj.v : -1), out_v, q_dst.size(),
             q_dst[0], q_dst[1], q_dst[2]);
    $finish;
  end
endmodule
)sv";

  auto design = frontend::CompileString("intra_delay_gc.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  RunOptions opts;
  opts.enable_hvl_gc = true;
  Kernel kernel(*design, opts);

  // Stop at t=2 while `tmp` is already `null` and `dst_obj = #5 tmp` is suspended,
  // then force a GC cycle to ensure the pending intra-delay payload roots the object.
  ASSERT_TRUE(kernel.RunUntil(2).has_value());
  (void)kernel.CollectGarbage();
  auto fin = kernel.Run();
  ASSERT_TRUE(fin.has_value()) << fin.error().Format();
  EXPECT_EQ(fin->stdout_text, "OBJ=42 LOC=17 Q=3:1,2,3\n");
}

TEST(SvppBlockingIntraDelayTest, DisableCancelsSuspendedBlockingIntraDelay) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [7:0] b = 8'h00;
  bit after_flag = 1'b0;

  initial begin : delayed_blk
    b = #5 8'hBE;
    after_flag = 1'b1;
  end

  initial begin
    #2;
    disable delayed_blk;
    #6;
    $display("RES t=%0t b=%02x after=%0d", $time, b, after_flag);
    $finish;
  end
endmodule
)sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "RES t=8 b=00 after=0\n");
}

TEST(SvppBlockingIntraDelayTest, CheckpointSaveRestoreWhileSuspended) {
  constexpr std::string_view kSv = R"sv(
class item_c;
  int tag;
  function new(int t);
    tag = t;
  endfunction
endclass

module top;
  logic [7:0] a = 8'h11;
  logic [7:0] b = 8'h00;
  logic [7:0] arr [0:3];
  int idx = 2;
  logic [7:0] v = 8'h5A;
  item_c src_obj;
  item_c dst_obj;

  initial begin
    for (int k = 0; k < 4; k++) arr[k] = 8'h00;
    src_obj = new(77);
    fork
      begin
        b = #5 a;
      end
      begin
        arr[idx] = #5 v;
      end
      begin
        dst_obj = #5 src_obj;
      end
      begin
        #1;
        a = 8'h99;
        idx = 0;
        v = 8'hFF;
        src_obj = null;
      end
    join
    $display("DONE t=%0t b=%02x arr=%02x,%02x,%02x,%02x obj=%0d",
             $time, b, arr[0], arr[1], arr[2], arr[3],
             (dst_obj != null ? dst_obj.tag : -1));
    $finish;
  end
endmodule
)sv";

  const auto ckpt_dir =
      std::filesystem::temp_directory_path() / "svpp_intra_delay_ckpt_suspended";
  std::filesystem::remove_all(ckpt_dir);
  std::filesystem::create_directories(ckpt_dir);
  const auto ckpt_path = ckpt_dir / "suspended.ckpt";

  auto design1 = frontend::CompileString("intra_ckpt.sv", std::string(kSv));
  ASSERT_TRUE(design1.has_value()) << design1.error().Format();

  std::string ref_stdout;
  {
    Kernel ref(*design1);
    auto r = ref.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    ref_stdout = r->stdout_text;
  }
  EXPECT_EQ(ref_stdout, "DONE t=5 b=11 arr=00,00,5a,00 obj=77\n");

  // Save checkpoint at t=2 (after mutations at t=1, while all 3 blocking intra-delays are active).
  {
    Kernel k1(*design1);
    ASSERT_TRUE(k1.RunUntil(2).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }

  // Restore into a completely fresh SimDesign + Kernel and run to completion.
  auto design2 = frontend::CompileString("intra_ckpt.sv", std::string(kSv));
  ASSERT_TRUE(design2.has_value()) << design2.error().Format();
  Kernel k2(*design2);
  auto load_st = k2.LoadCheckpoint(ckpt_path);
  ASSERT_TRUE(load_st.has_value()) << load_st.error().Format();
  EXPECT_EQ(k2.CurrentTime(), 2u);
  auto res2 = k2.Run();
  ASSERT_TRUE(res2.has_value()) << res2.error().Format();
  EXPECT_EQ(res2->stdout_text, ref_stdout);

  std::error_code ec;
  std::filesystem::remove_all(ckpt_dir, ec);
}

TEST(SvppBlockingIntraDelayTest, UnallocatedAssocArraySideEffectIndexEvaluatedOnce) {
  constexpr std::string_view kSv = R"sv(
module top;
  int aa [int];
  int idx = 0;

  initial begin
    aa[idx++] = #5 42;
    $display("IDX=%0d NUM=%0d VAL=%0d", idx, aa.num(), aa[0]);
    $finish;
  end
endmodule
)sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "IDX=1 NUM=1 VAL=42\n");
}

TEST(SvppBlockingIntraDelayTest, StreamToCollectionCapturesPreDelayObjectTarget) {
  constexpr std::string_view kSv = R"sv(
class holder_c;
  byte q[$];
endclass

module top;
  holder_c first_h;
  holder_c second_h;
  holder_c cur;
  logic [15:0] packed_val = 16'hA53C;

  initial begin
    first_h = new();
    second_h = new();
    cur = first_h;
    fork
      begin
        cur.q = #5 {>>{packed_val}};
      end
      begin
        #2;
        cur = second_h;
        packed_val = 16'h1122;
      end
    join
    $display("FIRST=%0d:%02x,%02x SECOND=%0d",
             first_h.q.size(), first_h.q[0], first_h.q[1], second_h.q.size());
    $finish;
  end
endmodule
)sv";

  auto res = RunSv(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "FIRST=2:a5,3c SECOND=0\n");
}

}  // namespace
