// =============================================================================
// svpp_clocking_events_fmt_ieee_test.cpp — IEEE 1800-2023 Clocking, Preponed,
//   Event Waiters, and Display Formatting Conformance Tests
// =============================================================================

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Result;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;
using svpp::sim::BackendKind;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;

Result<RunResult> RunSv(std::string_view src, uint64_t max_time = 500,
                        BackendKind backend = BackendKind::kCpuScalar,
                        CompileOptions copts = {}) {
  auto design = CompileString("clocking_events_fmt_test.sv", std::string(src), copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions opts;
  opts.backend = backend;
  opts.threads = 4;
  opts.max_time = max_time;
  Kernel kernel(*design, opts);
  return kernel.Run();
}

void ExpectScalarParallelParity(std::string_view src, std::string_view expected_substr,
                                uint64_t max_time = 500) {
  const auto scalar = RunSv(src, max_time, BackendKind::kCpuScalar);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().message;
  EXPECT_NE(scalar->stdout_text.find(expected_substr), std::string::npos)
      << "scalar output:\n"
      << scalar->stdout_text;

  const auto parallel = RunSv(src, max_time, BackendKind::kCpuParallel);
  ASSERT_TRUE(parallel.has_value()) << parallel.error().message;
  EXPECT_EQ(parallel->stdout_text, scalar->stdout_text)
      << "scalar:\n"
      << scalar->stdout_text << "\nparallel:\n"
      << parallel->stdout_text;
}

// =============================================================================
// 1. Virtual Interface & Clocking Unpacked Arrays (Element & Whole-Array R/W)
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, VifAndClockingUnpackedArraysElementAndWhole) {
  constexpr std::string_view kSv = R"sv(
    interface arr_if(input logic clk);
      logic [7:0] in_arr[4];
      logic [7:0] out_arr[4];
      logic [7:0] live_arr[4];

      clocking cb @(posedge clk);
        default input #1step output #2;
        input in_arr;
        output out_arr;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      arr_if u_if(clk);
      virtual arr_if vif;

      logic [7:0] snap_arr[4];
      logic [7:0] src_arr[4];
      logic [7:0] live_copy[4];

      initial begin
        u_if.in_arr[0] = 8'h10;
        u_if.in_arr[1] = 8'h20;
        u_if.in_arr[2] = 8'h30;
        u_if.in_arr[3] = 8'h40;
        for (int i = 0; i < 4; i++) begin
          u_if.out_arr[i] = 8'h00;
          u_if.live_arr[i] = 8'h00;
          src_arr[i] = 8'hA0 + i[7:0];
        end
        // Mutate in_arr right at posedge clk (t=5) Active: #1step clocking input
        // must still observe Preponed values (10,20,30,40)!
        @(posedge clk);
        u_if.in_arr[0] = 8'h91;
        u_if.in_arr[1] = 8'h92;
        u_if.in_arr[2] = 8'h93;
        u_if.in_arr[3] = 8'h94;
      end

      initial begin
        vif = u_if;
        @(vif.cb);  // t=5
        // Element reads + whole-array read through vif.cb
        snap_arr = vif.cb.in_arr;
        $display("IN_ELEM=%02h,%02h,%02h,%02h",
                 vif.cb.in_arr[0], vif.cb.in_arr[1], vif.cb.in_arr[2], vif.cb.in_arr[3]);
        $display("IN_WHOLE=%02h,%02h,%02h,%02h",
                 snap_arr[0], snap_arr[1], snap_arr[2], snap_arr[3]);

        // Indexed output drive through vif.cb (output #2 -> commits at t=7 Re-NBA)
        vif.cb.out_arr[1] <= 8'h55;
        vif.cb.out_arr[3] <= 8'h77;
        #1;  // t=6: before skew
        $display("T6_OUT=%02h,%02h", u_if.out_arr[1], u_if.out_arr[3]);
        #2;  // t=8: after skew
        $display("T8_OUT=%02h,%02h", u_if.out_arr[1], u_if.out_arr[3]);

        // Whole-array clocking output drive through vif.cb
        @(vif.cb);  // t=15: now samples updated in_arr (91,92,93,94)
        $display("IN2_ELEM=%02h,%02h", vif.cb.in_arr[0], vif.cb.in_arr[3]);
        vif.cb.out_arr <= src_arr;
        #3;  // t=18: after output #2 skew
        $display("OUT_WHOLE=%02h,%02h,%02h,%02h",
                 u_if.out_arr[0], u_if.out_arr[1], u_if.out_arr[2], u_if.out_arr[3]);

        // Direct vif unpacked array element & whole-array R/W
        vif.live_arr = src_arr;
        vif.live_arr[2] = 8'hCC;
        live_copy = vif.live_arr;
        $display("LIVE=%02h,%02h,%02h,%02h",
                 live_copy[0], live_copy[1], vif.live_arr[2], live_copy[3]);
        $finish;
      end
    endmodule
  )sv";

  const auto scalar = RunSv(kSv, 200, BackendKind::kCpuScalar);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().message;
  EXPECT_NE(scalar->stdout_text.find("IN_ELEM=10,20,30,40"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("IN_WHOLE=10,20,30,40"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("T6_OUT=00,00"), std::string::npos) << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("T8_OUT=55,77"), std::string::npos) << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("IN2_ELEM=91,94"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("OUT_WHOLE=a0,a1,a2,a3"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("LIVE=a0,a1,cc,a3"), std::string::npos)
      << scalar->stdout_text;

  const auto parallel = RunSv(kSv, 200, BackendKind::kCpuParallel);
  ASSERT_TRUE(parallel.has_value()) << parallel.error().message;
  EXPECT_EQ(parallel->stdout_text, scalar->stdout_text);
}

TEST(SvppClockingEventsFmtIeeeTest, ClockingUnpackedArray2DAndDirectionCheck) {
  constexpr std::string_view kSv = R"sv(
    interface mat_if(input logic clk);
      logic [7:0] mat_in[2][2];
      logic [7:0] mat_out[2][2];
      clocking cb @(posedge clk);
        default input #1step output #0;
        input mat_in;
        output mat_out;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;
      mat_if u_if(clk);
      virtual mat_if vif;
      logic [7:0] src[2][2];

      initial begin
        u_if.mat_in[0][0] = 8'h11; u_if.mat_in[0][1] = 8'h12;
        u_if.mat_in[1][0] = 8'h21; u_if.mat_in[1][1] = 8'h22;
        src[0][0] = 8'h31; src[0][1] = 8'h32;
        src[1][0] = 8'h41; src[1][1] = 8'h42;
        vif = u_if;
        @(vif.cb);
        $display("M_IN=%02h,%02h", vif.cb.mat_in[0][1], vif.cb.mat_in[1][0]);
        vif.cb.mat_out <= src;
        @(vif.cb);
        vif.cb.mat_out[1][1] <= 8'hFE;
        #1;
        $display("M_OUT=%02h,%02h,%02h,%02h",
                 u_if.mat_out[0][0], u_if.mat_out[0][1], u_if.mat_out[1][0], u_if.mat_out[1][1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 200);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("M_IN=12,21"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("M_OUT=31,32,41,fe"), std::string::npos) << res->stdout_text;

  // Direction enforcement: driving an input clocking unpacked array must be rejected.
  constexpr std::string_view kBadDrive = R"sv(
    interface bad_if(input logic clk);
      logic [7:0] arr[2];
      clocking cb @(posedge clk);
        input arr;
      endclocking
    endinterface
    module top;
      logic clk = 0;
      bad_if u(clk);
      virtual bad_if vif;
      initial begin vif = u; vif.cb.arr[0] <= 8'h01; end
    endmodule
  )sv";
  const auto bad_res = CompileString("bad_cb_arr.sv", std::string(kBadDrive));
  EXPECT_FALSE(bad_res.has_value());
}

// =============================================================================
// 2. Narrowed Preponed Container Snapshotting (No False Flags; SVA Preserved)
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, PreponedContainerSnapshotsPreserveGenuineSvaReads) {
  constexpr std::string_view kSv = R"sv(
    interface bus_if(input logic clk);
      logic [7:0] data;
      clocking cb @(posedge clk);
        default input #1step;
        input data;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      bus_if b0(clk);
      bus_if b1(clk);
      virtual bus_if vifs[$];
      logic [7:0] q[$];
      logic [7:0] da[];
      string tag = "ok";
      int dis = 0;

      // Genuine SVA sampled container read: must see Preponed value even when q/da
      // mutate in Active at posedge clk.
      assert property (@(posedge clk) disable iff (dis != 0) (q.size() == 0 || q[0] == 8'hAA))
        else $display("SVA_FAIL");

      initial begin
        b0.data = 8'h33;
        b1.data = 8'h44;
        vifs.push_back(b0);
        vifs.push_back(b1);
        q.push_back(8'hAA);
        da = new[2];
        da[0] = 8'h11;
        da[1] = 8'h22;

        @(posedge clk);  // t=5: Active mutates q[0], da[1], b1.data
        q[0] = 8'h55;
        da[1] = 8'h66;
        b1.data = 8'h99;
        $display("SAMPLED q0=%02h da1=%02h live_q0=%02h vif1=%02h tag=%0d",
                 $sampled(q[0]), $sampled(da[1]), q[0], vifs[1].cb.data, tag.len());
        #1;
        dis = 1;
        @(posedge clk);
        $display("DONE");
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 200);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text.find("SVA_FAIL"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("SAMPLED q0=aa da1=22 live_q0=55 vif1=44 tag=2"),
            std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("DONE"), std::string::npos) << res->stdout_text;
}

// =============================================================================
// 3. Clocking Input-Wire Port Collapse Guard
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, ClockingInputWireIsGuardedAgainstPortCollapse) {
  constexpr std::string_view kSv = R"sv(
    module child(input wire clk, input wire [7:0] din, output logic [7:0] sampled_out);
      clocking cb @(posedge clk);
        default input #1step;
        input din;
      endclocking
      initial begin
        sampled_out = 8'h00;
        @(cb);
        sampled_out = cb.din;
        @(cb);
        sampled_out = cb.din;
      end
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;
      wire [7:0] bus_d;
      logic [7:0] drv = 8'h2A;
      assign bus_d = drv;
      logic [7:0] out_q;

      child u_child(.clk(clk), .din(bus_d), .sampled_out(out_q));

      initial begin
        @(posedge clk);  // t=5: change drv in Active; child cb.din must sample 2A
        drv = 8'h7F;
        #1;
        $display("C1=%02h", out_q);
        @(posedge clk);  // t=15: child cb.din must sample 7F
        #1;
        $display("C2=%02h", out_q);
        $finish;
      end
    endmodule
  )sv";

  CompileOptions default_opts;
  default_opts.preserve_port_signals = false;
  auto design = CompileString("collapse_cb_guard.sv", std::string(kSv), default_opts);
  ASSERT_TRUE(design.has_value()) << design.error().message;
  EXPECT_FALSE(design->FindSignalAlias("top.u_child.din").has_value())
      << "child input wire referenced by clocking block must not be port-collapsed";

  const auto run_default = RunSv(kSv, 200, BackendKind::kCpuScalar, default_opts);
  ASSERT_TRUE(run_default.has_value()) << run_default.error().message;
  EXPECT_NE(run_default->stdout_text.find("C1=2a"), std::string::npos)
      << run_default->stdout_text;
  EXPECT_NE(run_default->stdout_text.find("C2=7f"), std::string::npos)
      << run_default->stdout_text;

  CompileOptions preserve_opts;
  preserve_opts.preserve_port_signals = true;
  const auto run_preserved = RunSv(kSv, 200, BackendKind::kCpuScalar, preserve_opts);
  ASSERT_TRUE(run_preserved.has_value()) << run_preserved.error().message;
  EXPECT_EQ(run_default->stdout_text, run_preserved->stdout_text);
}

// =============================================================================
// 4. IEEE §14.16.2 Re-NBA Clocking Output Skew Scheduling (#0 and Positive Skew)
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, ClockingOutputDrivesCommitInReNbaRegion) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 0;
      logic [7:0] sig0 = 8'h10;
      logic [7:0] sig2 = 8'h20;
      always #5 clk = ~clk;

      clocking cb @(posedge clk);
        output #0 sig0;
        output #2 sig2;
      endclocking

      // Active-region observers woken via Re-NBA -> Active loopback (IEEE §4.4 / §14.16.2).
      always @(sig0) $display("WAKE0 t=%0t v=%02h", $time, sig0);
      always @(sig2) $display("WAKE2 t=%0t v=%02h", $time, sig2);

      initial begin
        @(cb);  // t=5
        cb.sig0 <= 8'hA5;  // #0 skew -> commits in Re-NBA at t=5
        cb.sig2 <= 8'h5A;  // #2 skew -> commits in Re-NBA at t=7
        $display("T5_PRE t=%0t sig0=%02h", $time, sig0);
        $strobe("T5_STROBE t=%0t sig0=%02h sig2=%02h", $time, sig0, sig2);

        #2;  // t=7 Active (BEFORE Re-NBA at t=7)
        $display("T7_ACT t=%0t sig2=%02h", $time, sig2);
        $strobe("T7_STROBE t=%0t sig2=%02h", $time, sig2);

        #1;  // t=8 Active (AFTER Re-NBA at t=7)
        $display("T8_ACT t=%0t sig2=%02h", $time, sig2);
        $finish;
      end
    endmodule
  )sv";

  const auto scalar = RunSv(kSv, 200, BackendKind::kCpuScalar);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().message;
  EXPECT_NE(scalar->stdout_text.find("T5_PRE t=5 sig0=10"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("WAKE0 t=5 v=a5"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("T5_STROBE t=5 sig0=a5 sig2=20"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("T7_ACT t=7 sig2=20"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("WAKE2 t=7 v=5a"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("T7_STROBE t=7 sig2=5a"), std::string::npos)
      << scalar->stdout_text;
  EXPECT_NE(scalar->stdout_text.find("T8_ACT t=8 sig2=5a"), std::string::npos)
      << scalar->stdout_text;

  const auto parallel = RunSv(kSv, 200, BackendKind::kCpuParallel);
  ASSERT_TRUE(parallel.has_value()) << parallel.error().message;
  EXPECT_EQ(parallel->stdout_text, scalar->stdout_text);
}

// =============================================================================
// 5. Clocking Block Enclosing-Scope Timescale
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, ClockingBlockUnitlessSkewsUseEnclosingScopeTimescale) {
  constexpr std::string_view kSv = R"sv(
    `timescale 10ns/1ns
    interface slow_if(input logic clk);
      logic [7:0] din;
      logic [7:0] dout;
      // Unitless #1 input skew = 10ns, unitless #2 output skew = 20ns (NOT 1ns/2ns!).
      clocking cb @(posedge clk);
        default input #1 output #2;
        input din;
        output dout;
      endclocking
    endinterface

    `timescale 1ns/1ps
    module top;
      logic clk = 0;
      slow_if u_if(clk);
      virtual slow_if vif;

      initial begin
        u_if.din = 8'h11;
        u_if.dout = 8'h00;
        #35; u_if.din = 8'h22;  // t=35ns (15ns before posedge at 50ns)
        #10; u_if.din = 8'h33;  // t=45ns (5ns before posedge at 50ns -> AFTER 10ns skew point!)
        #5;  clk = 1'b1;        // t=50ns: posedge clk; #1 input skew samples at 40ns -> 0x22!
      end

      initial begin
        vif = u_if;
        @(vif.cb);  // t=50ns
        $display("SAMP=%02h", vif.cb.din);
        vif.cb.dout <= 8'hBE;  // #2 output skew in slow_if (10ns unit) -> commits at t=70ns
        #15;  // t=65ns (would already be updated if 1ns unit were wrongly used!)
        $display("T65=%02h", u_if.dout);
        #10;  // t=75ns (after 70ns Re-NBA commit)
        $display("T75=%02h", u_if.dout);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 500'000);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("SAMP=22"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T65=00"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T75=be"), std::string::npos) << res->stdout_text;
}

// =============================================================================
// 6. IEEE §21.2.1 %o / %O, %u / %U, %z / %Z Display Formatting
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, OctalAndUnformattedBinaryFormatting) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0]  v_oct  = 8'o37;
      logic [7:0]  v_allx = 8'bxx_000_111;
      logic [7:0]  v_mix  = 8'b0x_00z_zzz;
      logic [5:0]  v_xz   = 6'b0xz_111;
      logic [31:0] v_u32  = 32'h1234_5678;
      logic [31:0] v_uxz  = 32'h12xx_zz78;
      logic [39:0] v_u40  = 40'hAB_1234_5678;
      // bit0=0, bit1=1, bit2=1, bit3=0, bit4=z, bit5=x, bit6=0, bit7=1
      // aval = 8'b10_10_01_10 = 0xA6, bval = 8'b00_11_00_00 = 0x30
      logic [7:0]  v_z8   = 8'b10xz_0110;
      logic [39:0] v_z40  = {8'b0000_z1x0, 32'h0000_0005};
      string su, suxz, su40, sz8, sz40;

      initial begin
        $display("OCT_FULL=%o OCT_TRIM=%0o OCT_W4=%4o OCT_LEFT=[%-4o] OCT_UP=%0O",
                 v_oct, v_oct, v_oct, v_oct, v_oct);
        $display("OCT_4S=%o,%o,%o,%0o", v_allx, v_mix, v_xz, 8'b00_000_xxx);

        su = $sformatf("%u", v_u32);
        $display("U32 len=%0d b=%02x,%02x,%02x,%02x",
                 su.len(), su.getc(0), su.getc(1), su.getc(2), su.getc(3));

        suxz = $sformatf("%U", v_uxz);
        $display("UXZ len=%0d b=%02x,%02x,%02x,%02x",
                 suxz.len(), suxz.getc(0), suxz.getc(1), suxz.getc(2), suxz.getc(3));

        su40 = $sformatf("%u", v_u40);
        $display("U40 len=%0d b=%02x,%02x,%02x,%02x,%02x,%02x",
                 su40.len(), su40.getc(0), su40.getc(1), su40.getc(2), su40.getc(3),
                 su40.getc(4), su40.getc(5));

        sz8 = $sformatf("%z", v_z8);
        $display("Z8 len=%0d a=%02x,%02x,%02x,%02x b=%02x,%02x,%02x,%02x",
                 sz8.len(),
                 sz8.getc(0), sz8.getc(1), sz8.getc(2), sz8.getc(3),
                 sz8.getc(4), sz8.getc(5), sz8.getc(6), sz8.getc(7));

        // Word 0: aval=0x05, bval=0x00; Word 1 (8'b0000_z1x0): aval=0x06, bval=0x0A
        sz40 = $sformatf("%Z", v_z40);
        $display("Z40 len=%0d w0=%02x,%02x w1=%02x,%02x",
                 sz40.len(), sz40.getc(0), sz40.getc(4), sz40.getc(8), sz40.getc(12));
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("OCT_FULL=037 OCT_TRIM=37 OCT_W4=0037 OCT_LEFT=[37  ] OCT_UP=37"),
            std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("OCT_4S=x07,XZz,X7,x"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("U32 len=4 b=78,56,34,12"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("UXZ len=4 b=78,00,00,12"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("U40 len=8 b=78,56,34,12,ab,00"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("Z8 len=8 a=a6,00,00,00 b=30,00,00,00"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("Z40 len=16 w0=05,00 w1=06,0a"), std::string::npos)
      << res->stdout_text;
}

// =============================================================================
// 7. Bit-Select & General Expression Event Waiters (IEEE §9.4.2)
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, BitSelectAndGeneralExprEventWaiters) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [3:0] bus = 4'b0000;
      logic a = 0, b = 0, en = 0, clk = 0;
      logic [7:0] arr[4];
      int idx = 1;

      int hit_bit2 = 0;
      int hit_pos1 = 0;
      int hit_neg1 = 0;
      int hit_and  = 0;
      int hit_gate = 0;
      int hit_arr  = 0;

      always @(bus[2])             hit_bit2++;
      always @(posedge bus[1])     hit_pos1++;
      always @(negedge bus[1])     hit_neg1++;
      always @(a & b)              hit_and++;
      always @(posedge (en && clk)) hit_gate++;
      always @(arr[idx])           hit_arr++;

      initial begin
        arr[0] = 8'h10; arr[1] = 8'h20; arr[2] = 8'h20; arr[3] = 8'h30;
        #1;
        hit_arr = 0;
        // Toggle bus[0] and bus[3]: MUST NOT wake bus[2], posedge bus[1], or negedge bus[1]
        bus[0] = 1'b1; #1;
        bus[3] = 1'b1; #1;
        bus[0] = 1'b0; #1;
        $display("P1 bit2=%0d pos1=%0d neg1=%0d", hit_bit2, hit_pos1, hit_neg1);

        // Toggle bus[2] twice -> hit_bit2 = 2; pulse bus[1] -> pos1 = 1, neg1 = 1
        bus[2] = 1'b1; #1;
        bus[2] = 1'b0; #1;
        bus[1] = 1'b1; #1;
        bus[1] = 1'b0; #1;
        $display("P2 bit2=%0d pos1=%0d neg1=%0d", hit_bit2, hit_pos1, hit_neg1);

        // @(a & b): toggling a while b==0 must NOT wake!
        a = 1'b1; #1;
        a = 1'b0; #1;
        a = 1'b1; #1;
        $display("AND_PRE=%0d", hit_and);
        b = 1'b1; #1;  // a&b: 0 -> 1 (wake 1)
        b = 1'b0; #1;  // a&b: 1 -> 0 (wake 2)
        $display("AND_POST=%0d", hit_and);

        // @(posedge (en && clk)): clk pulses while en==0 must NOT wake!
        clk = 1'b1; #1; clk = 1'b0; #1;
        en = 1'b1; #1;
        clk = 1'b1; #1;  // en&&clk: 0 -> 1 (wake 1)
        clk = 1'b0; #1;  // en&&clk: 1 -> 0 (not posedge)
        clk = 1'b1; #1;  // en&&clk: 0 -> 1 (wake 2)
        $display("GATE=%0d", hit_gate);

        // @(arr[idx]) with idx=1 (arr[1]=0x20):
        // Mutating arr[0] must NOT wake; switching idx to 2 (arr[2]==0x20) must NOT wake;
        // mutating arr[2] to 0x25 wakes (1); switching idx to 3 (arr[3]==0x30) wakes (2)!
        arr[0] = 8'hFF; #1;
        idx = 2; #1;
        $display("ARR_PRE=%0d", hit_arr);
        arr[2] = 8'h25; #1;
        idx = 3; #1;
        $display("ARR_POST=%0d", hit_arr);
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv, "P1 bit2=0 pos1=0 neg1=0");
  const auto res = RunSv(kSv, 200);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("P2 bit2=2 pos1=1 neg1=1"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("AND_PRE=0"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("AND_POST=2"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("GATE=2"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("ARR_PRE=0"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("ARR_POST=2"), std::string::npos) << res->stdout_text;
}

// =============================================================================
// 8. Clocking Signal/Array Event Waiters (`@(cb.sig)`, `@(vif.cb.sig)`, `@(cb.arr[i])`)
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, ClockingSignalAndArrayEventWaitersWakeOnPreClockChanges) {
  constexpr std::string_view kSv = R"sv(
    interface ev_if(input logic clk);
      logic [7:0] d = 8'h10;
      logic [7:0] arr[2];
      clocking cb1 @(posedge clk);
        default input #1step;
        input d;
        input arr;
      endclocking
      clocking cb0 @(posedge clk);
        default input #0;
        input d;
        input arr;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      ev_if u_if(clk);
      virtual ev_if vif;
      logic [7:0] ld = 8'h10;
      logic [7:0] larr[2];

      clocking lcb @(posedge clk);
        default input #1step;
        input ld;
        input larr;
      endclocking

      initial begin
        u_if.arr[0] = 8'h20; u_if.arr[1] = 8'h21;
        larr[0] = 8'h30; larr[1] = 8'h31;
        vif = u_if;
        // Pre-clock DUT changes at t=2: waiters MUST NOT wake until posedge clk at t=5!
        #2;
        ld = 8'h41;
        larr[0] = 8'h42;
        u_if.d = 8'h43;
        u_if.arr[0] = 8'h44;
        // NBA update at posedge clk (t=15): #0 input skew waiter wakes in Observed at t=15!
        @(posedge clk);  // t=5
        @(posedge clk);  // t=15
        u_if.d <= 8'h99;
        #10;
        $finish;
      end

      initial begin
        #1;
        @(lcb.ld);
        $display("W_CB_SIG t=%0t v=%02h", $time, lcb.ld);
      end
      initial begin
        #1;
        @(vif.cb1.d);
        $display("W_VIF1_SIG t=%0t v=%02h", $time, vif.cb1.d);
      end
      initial begin
        #1;
        @(lcb.larr[0]);
        $display("W_CB_ARR t=%0t v=%02h", $time, lcb.larr[0]);
      end
      initial begin
        #1;
        @(vif.cb0.d);
        $display("W_VIF0_SIG t=%0t v=%02h", $time, vif.cb0.d);
        @(vif.cb0.d);
        $display("W_VIF0_NBA t=%0t v=%02h", $time, vif.cb0.d);
      end
      initial begin
        #1;
        @(vif.cb0.arr[0]);
        $display("W_VIF0_ARR t=%0t v=%02h", $time, vif.cb0.arr[0]);
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv, "W_CB_SIG t=5 v=41");
  const auto res = RunSv(kSv, 200);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("W_VIF1_SIG t=5 v=43"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("W_CB_ARR t=5 v=42"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("W_VIF0_SIG t=5 v=43"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("W_VIF0_ARR t=5 v=44"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("W_VIF0_NBA t=15 v=99"), std::string::npos) << res->stdout_text;
}

// =============================================================================
// 9. Checkpoint Save & Restore for Active ExprEventWaiters (`@(sig[2])`, `@(a & b)`)
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, CheckpointRestorePreservesActiveExprEventWaiters) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [3:0] sig = 4'b0000;
      logic a = 0, b = 0;
      int w_bit = 0;
      int w_and = 0;

      always @(sig[2]) w_bit++;
      always @(a & b)  w_and++;

      initial begin
        #10;
        sig[0] = 1'b1; #1;  // unrelated bit: must NOT wake w_bit
        sig[2] = 1'b1; #1;  // wake 1
        sig[2] = 1'b0; #1;  // wake 2
        a = 1'b1; #1;       // b==0: must NOT wake w_and
        b = 1'b1; #1;       // a&b: 0->1 (wake 1)
        b = 1'b0; #1;       // a&b: 1->0 (wake 2)
        $display("CKPT_EW bit=%0d and=%0d", w_bit, w_and);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("ckpt_expr_waiters.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / "svpp_clocking_events_ckpt_ew_test";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir, ec);
  const auto ckpt_path = tmp_dir / "ew.ckpt";

  {
    Kernel k1(*design);
    const auto mid = k1.RunUntil(5);
    ASSERT_TRUE(mid.has_value()) << mid.error().message;
    const auto saved = k1.SaveCheckpoint(ckpt_path);
    ASSERT_TRUE(saved.has_value()) << saved.error().message;
  }

  const auto meta = svpp::sim::InspectCheckpoint(ckpt_path);
  ASSERT_TRUE(meta.has_value()) << meta.error().message;
  EXPECT_GE(meta->version, 8u);

  {
    Kernel k2(*design);
    const auto loaded = k2.LoadCheckpoint(ckpt_path);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    const auto res = k2.Run();
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_NE(res->stdout_text.find("CKPT_EW bit=2 and=2"), std::string::npos)
        << res->stdout_text;
  }
  std::filesystem::remove_all(tmp_dir, ec);
}

// =============================================================================
// 10. Sampled Container Reads with Colliding Class Method Name (`size()`)
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, SampledContainerReadsWithCollidingClassMethodName) {
  constexpr std::string_view kSv = R"sv(
    class Unrelated;
      function int size();
        return 99;
      endfunction
    endclass

    class Holder;
      logic [7:0] q[$];
    endclass

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      Holder h;
      Unrelated u;
      logic [7:0] q[$];
      logic [7:0] q1[$];
      logic [7:0] q2[$];
      logic [7:0] x = 8'h22;
      int dis = 0;

      assert property (@(posedge clk) disable iff (dis != 0)
          (h == null || (h.q.size() == 2 && (x inside {q}) && (q1 == q2))))
        else $display("SVA_CONT_FAIL");

      initial begin
        h = new;
        u = new;
        h.q.push_back(8'h01);
        h.q.push_back(8'h02);
        q.push_back(8'h11);
        q.push_back(8'h22);
        q1.push_back(8'hAA);
        q1.push_back(8'hBB);
        q2.push_back(8'hAA);
        q2.push_back(8'hBB);

        @(posedge clk);  // t=5 Active: mutate all containers; sampled reads must see Preponed!
        h.q.push_back(8'h03);
        q.delete();
        q2[1] = 8'hCC;
        $display("SAMP_CONT sz=%0d ins=%0d eq=%0d live_sz=%0d u=%0d",
                 $sampled(h.q.size()), $sampled(x inside {q}), $sampled(q1 == q2),
                 h.q.size(), u.size());
        #1;
        dis = 1;
        @(posedge clk);
        $display("CONT_DONE");
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 200);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text.find("SVA_CONT_FAIL"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("SAMP_CONT sz=2 ins=1 eq=1 live_sz=3 u=99"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CONT_DONE"), std::string::npos) << res->stdout_text;
}

// =============================================================================
// 11. Clocking/VIF Array Drive: Queue RHS, Bit-Select Preservation, and 2D Row Write
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, VifAndClockingArrayDriveQueueBitSliceAnd2DRow) {
  constexpr std::string_view kSv = R"sv(
    interface drv_if(input logic clk);
      logic [7:0] arr[4];
      logic [7:0] bslice_arr[2];
      logic [7:0] mat[2][4];
      clocking cb @(posedge clk);
        default input #1step output #0;
        output arr;
        output bslice_arr;
        output mat;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      drv_if u_if(clk);
      virtual drv_if vif;
      logic [7:0] decoy_da[];
      logic [7:0] q[$];

      initial begin
        vif = u_if;
        // Allocate decoy dynamic array before queue so queue/dynarray share numeric handle 1.
        decoy_da = new[4];
        decoy_da[0] = 8'hFF; decoy_da[1] = 8'hFF; decoy_da[2] = 8'hFF; decoy_da[3] = 8'hFF;
        q.push_back(8'h11); q.push_back(8'h22); q.push_back(8'h33); q.push_back(8'h44);
        u_if.bslice_arr[0] = 8'hA5;  // 8'b1010_0101 -> setting bit [3] gives 8'hAD
        u_if.bslice_arr[1] = 8'h5A;
        for (int r = 0; r < 2; r++)
          for (int c = 0; c < 4; c++)
            u_if.mat[r][c] = 8'h00;

        @(vif.cb);  // t=5
        // 1) Intra-cycle whole-array drive from a queue RHS (snapshot before mutating q).
        vif.cb.arr <= ##2 q;
        q[0] = 8'hEE;
        // 2) Intra-cycle bit-select drive preserving sibling bits.
        vif.cb.bslice_arr[0][3] <= ##2 1'b1;
        // 3) Direct 2D partial-row write & clocking NBA 2D partial-row write.
        vif.mat[0] = '{8'h10, 8'h20, 8'h30, 8'h40};
        vif.cb.mat[1] <= '{8'h50, 8'h60, 8'h70, 8'h80};

        @(vif.cb);  // t=15 (1 cycle elapsed -> ##2 not committed yet)
        #1;
        $display("PRE_CYC a0=%02h bs0=%02h m0=%02h,%02h m1=%02h,%02h",
                 u_if.arr[0], u_if.bslice_arr[0],
                 u_if.mat[0][0], u_if.mat[0][3], u_if.mat[1][0], u_if.mat[1][3]);

        @(vif.cb);  // t=25 (2 cycles elapsed -> commits in Re-NBA at t=25)
        #1;
        $display("POST_CYC arr=%02h,%02h,%02h,%02h bs=%02h,%02h",
                 u_if.arr[0], u_if.arr[1], u_if.arr[2], u_if.arr[3],
                 u_if.bslice_arr[0], u_if.bslice_arr[1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 200);
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("PRE_CYC a0=xx bs0=a5 m0=10,40 m1=50,80"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("POST_CYC arr=11,22,33,44 bs=ad,5a"), std::string::npos)
      << res->stdout_text;
}

// =============================================================================
// 12. Aliased & Hierarchical Clocking Array Targets + `.ircache` Round-Trip
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, AliasedAndHierarchicalClockingArrayTargetsAndIrCacheRoundTrip) {
  constexpr std::string_view kSv = R"sv(
    interface sub_arr_if;
      logic [7:0] arr[2];
    endinterface

    interface alias_arr_if(input logic clk);
      logic [7:0] in_backing[2];
      sub_arr_if sub();

      clocking cb @(posedge clk);
        default input #1step output #2;
        input my_arr = in_backing;
        output out_alias = sub.arr;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      alias_arr_if u_if(clk);
      virtual alias_arr_if vif;
      logic [7:0] src[2];

      initial begin
        u_if.in_backing[0] = 8'h31;
        u_if.in_backing[1] = 8'h32;
        u_if.sub.arr[0] = 8'h00;
        u_if.sub.arr[1] = 8'h00;
        src[0] = 8'hC1;
        src[1] = 8'hC2;
        // Mutate in_backing right at posedge clk (t=5 Active): #1step must observe 31,32!
        @(posedge clk);
        u_if.in_backing[0] = 8'h91;
        u_if.in_backing[1] = 8'h92;
      end

      initial begin
        vif = u_if;
        @(vif.cb);  // t=5
        $display("ALIAS_IN=%02h,%02h DIRECT_IN=%02h,%02h",
                 vif.cb.my_arr[0], vif.cb.my_arr[1], u_if.cb.my_arr[0], u_if.cb.my_arr[1]);
        vif.cb.out_alias <= src;
        #1;  // t=6: before #2 output skew
        $display("ALIAS_PRE=%02h,%02h", u_if.sub.arr[0], u_if.sub.arr[1]);
        #2;  // t=8: after #2 output skew
        $display("ALIAS_POST=%02h,%02h", u_if.sub.arr[0], u_if.sub.arr[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("alias_cb_arr.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;
  ASSERT_FALSE(design->clockings.empty());
  EXPECT_TRUE(design->clockings[0].arrays.contains("my_arr"));
  EXPECT_TRUE(design->clockings[0].arrays.contains("out_alias"));

  RunOptions ro;
  ro.max_time = 200;
  std::string orig_out;
  {
    Kernel k1(*design, ro);
    const auto r1 = k1.Run();
    ASSERT_TRUE(r1.has_value()) << r1.error().message;
    orig_out = r1->stdout_text;
  }
  EXPECT_NE(orig_out.find("ALIAS_IN=31,32 DIRECT_IN=31,32"), std::string::npos) << orig_out;
  EXPECT_NE(orig_out.find("ALIAS_PRE=00,00"), std::string::npos) << orig_out;
  EXPECT_NE(orig_out.find("ALIAS_POST=c1,c2"), std::string::npos) << orig_out;

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / "svpp_clocking_events_ircache_alias_test";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir, ec);
  const auto cache_path = tmp_dir / "alias_cb_arr.ircache";

  const auto saved = svpp::sim::SaveSimDesignCache(*design, cache_path, "alias_cb_arr_v17");
  ASSERT_TRUE(saved.has_value()) << saved.error().message;
  EXPECT_EQ(saved->schema_version, svpp::sim::kIrCacheSchemaVersion);

  svpp::sim::IrCacheMetadata loaded_meta;
  auto loaded = svpp::sim::LoadSimDesignCache(cache_path, "alias_cb_arr_v17", &loaded_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  ASSERT_FALSE(loaded->clockings.empty());
  EXPECT_TRUE(loaded->clockings[0].arrays.contains("my_arr"));
  EXPECT_TRUE(loaded->clockings[0].arrays.contains("out_alias"));

  {
    Kernel k2(*loaded, ro);
    const auto r2 = k2.Run();
    ASSERT_TRUE(r2.has_value()) << r2.error().message;
    EXPECT_EQ(r2->stdout_text, orig_out);
  }
  std::filesystem::remove_all(tmp_dir, ec);
}

// =============================================================================
// 12. Push-Based `@(obj.field)` & `uvm_event::wait_on()` Event Waiters
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, ObjFieldEventWaiterIntraDeltaGlitchAndUvmEventWaitOn) {
  constexpr std::string_view kSv = R"sv(
    class mini_event;
      bit is_on;
      int val;
      function new();
        is_on = 0;
        val = 0;
      endfunction
      task wait_on();
        if (is_on) return;
        @(is_on);
      endtask
      function void pulse_glitch(int v);
        val = v;
        is_on = 1;
        is_on = 0;  // Intra-delta 0 -> 1 -> 0 toggle!
      endfunction
    endclass

    module top;
      mini_event ev;
      int woke_wait_on = 0;
      int woke_direct = 0;
      int woke_posedge = 0;
      int observed_val = 0;

      initial begin
        ev = new();
        fork
          begin
            ev.wait_on();
            woke_wait_on = 1;
            observed_val = ev.val;
          end
          begin
            @(ev.is_on);
            woke_direct = 1;
          end
          begin
            @(posedge ev.is_on);
            woke_posedge = 1;
          end
        join_none

        #5;
        ev.pulse_glitch(77);
        #5;
        $display("WOKE=%0d,%0d,%0d VAL=%0d FINAL_IS_ON=%0d",
                 woke_wait_on, woke_direct, woke_posedge, observed_val, ev.is_on);
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv, "WOKE=1,1,1 VAL=77 FINAL_IS_ON=0\n");
}

TEST(SvppClockingEventsFmtIeeeTest, ObjFieldEventWaiterManyWaitersZeroAlwaysPollAndDisableFork) {
  constexpr std::string_view kSv = R"sv(
    class ev_box;
      bit is_on;
      function new();
        is_on = 0;
      endfunction
      task wait_on();
        if (is_on) return;
        @(is_on);
      endtask
    endclass

    module top;
      ev_box ev;
      int cnt = 0;
      int delta_tick = 0;

      initial begin
        ev = new();
        for (int i = 0; i < 64; i++) begin
          fork
            begin
              ev.wait_on();
              cnt++;
            end
          join_none
        end

        // Advance across 200 deltas while all 64 waiters remain blocked.
        for (int d = 0; d < 200; d++) begin
          #1;
          delta_tick++;
        end

        // At t=200 all 64 waiters are still blocked; trigger at t=210.
        #10;
        ev.is_on = 1;
        #1;
        $display("AFTER_WAKE cnt=%0d ticks=%0d", cnt, delta_tick);

        // Spawn 16 more waiters and kill them via `disable fork`.
        ev.is_on = 0;
        fork
          begin
            for (int j = 0; j < 16; j++) begin
              fork
                ev.wait_on();
              join_none
            end
            #5;
            disable fork;
          end
        join
        #5;
        $display("DONE cnt=%0d", cnt);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("obj_field_64_waiters.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  RunOptions opts;
  opts.max_time = 500;
  Kernel kernel(*design, opts);

  // Run to t=100: all 64 waiters are blocked on `ev.is_on`.
  ASSERT_TRUE(kernel.RunUntil(100).has_value());
  {
    const auto stats = kernel.HistoryStats();
    EXPECT_EQ(stats.expr_event_always_poll_entries, 0u);
    EXPECT_EQ(stats.obj_field_event_waiter_entries, 64u);
  }

  // Run to t=215: all 64 waiters woke up and unregistered cleanly, and 16 new waiters are blocked.
  ASSERT_TRUE(kernel.RunUntil(215).has_value());
  {
    const auto stats = kernel.HistoryStats();
    EXPECT_EQ(stats.expr_event_always_poll_entries, 0u);
    EXPECT_EQ(stats.obj_field_event_waiter_entries, 16u);
  }

  // Run to completion: `disable fork` cleaned up all 16 remaining waiters.
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("AFTER_WAKE cnt=64 ticks=200\n"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("DONE cnt=64\n"), std::string::npos) << res->stdout_text;
  {
    const auto stats = kernel.HistoryStats();
    EXPECT_EQ(stats.expr_event_always_poll_entries, 0u);
    EXPECT_EQ(stats.obj_field_event_waiter_entries, 0u);
  }
}

TEST(SvppClockingEventsFmtIeeeTest, ObjFieldEventWaiterHandleRebindAndNestedChain) {
  constexpr std::string_view kSv = R"sv(
    class leaf_c;
      int flag;
      function new(int v);
        flag = v;
      endfunction
    endclass

    class holder_c;
      leaf_c b;
    endclass

    module top;
      leaf_c obj;
      leaf_c obj2;
      holder_c a;
      leaf_c b2;
      int w_sig_rebind = 0;
      int w_nested_rebind = 0;
      int w_local_rebind = 0;

      initial begin
        obj = new(0);
        obj2 = new(0);
        a = new();
        a.b = new(0);
        b2 = new(0);

        begin
          automatic leaf_c loc_ev = new(0);
          automatic leaf_c loc_ev2 = new(0);
          fork
            begin
              @(obj.flag);
              w_sig_rebind = obj.flag;
            end
            begin
              @(a.b.flag);
              w_nested_rebind = a.b.flag;
            end
            begin
              @(loc_ev.flag);
              w_local_rebind = loc_ev.flag;
            end
            begin
              #5;
              // Rebind with identical flag value (0 == 0): must NOT wake yet, must re-index!
              obj = obj2;
              a.b = b2;
              loc_ev = loc_ev2;
              #5;
              if (w_sig_rebind != 0 || w_nested_rebind != 0 || w_local_rebind != 0)
                $display("SPURIOUS_WAKE");
              // Now mutate the NEW objects' fields: must wake all three!
              obj2.flag = 11;
              b2.flag = 22;
              loc_ev2.flag = 33;
            end
          join
        end
        $display("REBIND=%0d,%0d,%0d", w_sig_rebind, w_nested_rebind, w_local_rebind);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("obj_field_rebind.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;
  RunOptions opts;
  opts.max_time = 200;
  Kernel kernel(*design, opts);
  ASSERT_TRUE(kernel.RunUntil(7).has_value());
  EXPECT_EQ(kernel.HistoryStats().expr_event_always_poll_entries, 0u);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "REBIND=11,22,33\n");
  EXPECT_EQ(kernel.HistoryStats().obj_field_event_waiter_entries, 0u);
}

TEST(SvppClockingEventsFmtIeeeTest, ObjFieldEventWaiterCheckpointSaveAndLoad) {
  constexpr std::string_view kSv = R"sv(
    class ckpt_ev;
      bit is_on;
      int code;
      function new();
        is_on = 0;
        code = 0;
      endfunction
      task wait_on();
        if (is_on) return;
        @(is_on);
      endtask
    endclass

    module top;
      ckpt_ev ev;
      int woke = 0;

      initial begin
        ev = new();
        fork
          begin
            ev.wait_on();
            woke = ev.code;
          end
          begin
            #20;
            ev.code = 99;
            ev.is_on = 1;
            ev.is_on = 0;  // Intra-delta toggle after checkpoint restore!
          end
        join
        $display("CKPT_WOKE=%0d", woke);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("obj_field_ckpt.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / "svpp_obj_field_event_ckpt_test";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir, ec);
  const auto ckpt_path = tmp_dir / "blocked.svckpt";

  RunOptions opts;
  opts.max_time = 200;
  {
    Kernel k1(*design, opts);
    ASSERT_TRUE(k1.RunUntil(10).has_value());
    EXPECT_EQ(k1.HistoryStats().expr_event_always_poll_entries, 0u);
    EXPECT_EQ(k1.HistoryStats().obj_field_event_waiter_entries, 1u);
    const auto saved = k1.SaveCheckpoint(ckpt_path);
    ASSERT_TRUE(saved.has_value()) << saved.error().message;
  }

  {
    Kernel k2(*design, opts);
    const auto loaded = k2.LoadCheckpoint(ckpt_path);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    EXPECT_EQ(k2.HistoryStats().expr_event_always_poll_entries, 0u);
    EXPECT_EQ(k2.HistoryStats().obj_field_event_waiter_entries, 1u);
    const auto res = k2.Run();
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_EQ(res->stdout_text, "CKPT_WOKE=99\n");
    EXPECT_EQ(k2.HistoryStats().obj_field_event_waiter_entries, 0u);
  }
  std::filesystem::remove_all(tmp_dir, ec);
}

TEST(SvppClockingEventsFmtIeeeTest, ObjFieldEventWaiterQueueRebindNoFalseWakeAndSharedStringChar) {
  constexpr std::string_view kSv = R"sv(
    class item_c;
      int flag;
      function new(int v);
        flag = v;
      endfunction
    endclass

    module top;
      item_c q[$];
      item_c objA;
      item_c objB;
      int woke_q = 0;
      int woke_q_time = -1;
      int woke_str = 0;
      string observed_str = "";

      initial begin
        objA = new(0);
        objB = new(0);
        q.push_back(objA);

        begin
          automatic string s = "abc";
          fork
            begin
              @(q[0].flag);
              woke_q = q[0].flag;
              woke_q_time = $time;
            end
            begin
              @(s);
              woke_str = 1;
              observed_str = s;
            end
            begin
              #5;
              // Rebind q[0] from objA to objB (both have flag==0), then mutate OLD objA.flag.
              // Must NOT falsely wake `@(q[0].flag)`!
              q[0] = objB;
              objA.flag = 1;
              #5;
              if (woke_q != 0)
                $display("FALSE_WAKE_Q time=%0d val=%0d", woke_q_time, woke_q);
              // Mutate NEW objB.flag -> must wake at t=10!
              objB.flag = 42;
              // Mutate shared forked local string element `s[0]` -> must wake `@(s)`!
              s[0] = "z";
            end
          join
        end
        $display("Q=%0d@%0d STR=%0d:%s", woke_q, woke_q_time, woke_str, observed_str);
        $finish;
      end
    endmodule
  )sv";

  ExpectScalarParallelParity(kSv, "Q=42@10 STR=1:zbc\n");
}

// =============================================================================
// 13. IEEE §14.16.2 Off-Clock-Edge Synchronous Clocking Drive Deferral + Ckpt
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, OffClockEdgeSynchronousClockingDriveDeferral) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } pair_t;

    interface off_if(input logic clk);
      logic [7:0] v_d;
      logic [7:0] v_arr[2];
      pair_t      pkt;
      clocking cb @(posedge clk);
        default input #1step output #1;
        output v_d;
        output #0 v_arr;
        output #2 pkt;
      endclocking
    endinterface

    module top;
      logic clk = 1'b0;
      logic [7:0] d0 = 8'h00;
      logic [7:0] d2 = 8'h00;
      always #5 clk = ~clk;  // posedges: 5, 15, 25

      clocking cb @(posedge clk);
        output #0 d0;
        output #2 d2;
      endclocking

      off_if u_if(clk);
      virtual off_if vif;

      initial begin
        vif = u_if;
        u_if.v_d = 8'h00;
        u_if.v_arr[0] = 8'h10;
        u_if.v_arr[1] = 8'h20;
        u_if.pkt = '{hi: 8'h11, lo: 8'h22};

        // t=2 (off-edge, before first posedge at t=5): must defer to t=5 + skew!
        #2;
        cb.d0 <= 8'hA5;           // #0 -> commits at t=5 Re-NBA
        cb.d2 <= 8'h3C;           // #2 -> commits at t=7 Re-NBA
        vif.cb.v_d <= 8'hB1;      // #1 -> commits at t=6 Re-NBA
        vif.cb.pkt.hi <= 8'hDE;   // slice, #2 -> commits at t=7 Re-NBA
        vif.cb.v_arr[1] <= 8'h77; // array elem, #0 -> commits at t=5 Re-NBA

        #2;  // t=4: none of the off-edge drives may have taken effect yet
        $display("T4 d0=%02h d2=%02h vd=%02h pkt=%02h_%02h a1=%02h",
                 d0, d2, u_if.v_d, u_if.pkt.hi, u_if.pkt.lo, u_if.v_arr[1]);

        #2;  // t=6 Active (after t=5 Re-NBA, before t=6/t=7 Re-NBA)
        $display("T6 d0=%02h d2=%02h vd=%02h pkt=%02h_%02h a1=%02h",
                 d0, d2, u_if.v_d, u_if.pkt.hi, u_if.pkt.lo, u_if.v_arr[1]);

        #1;  // t=7 Active (after t=6 Re-NBA, before t=7 Re-NBA)
        $display("T7_PRE d0=%02h d2=%02h vd=%02h pkt=%02h_%02h",
                 d0, d2, u_if.v_d, u_if.pkt.hi, u_if.pkt.lo);

        // Off-edge drives at t=7 (between posedges t=5 and t=15):
        cb.d0 <= 8'h11;            // overwritten by t=9 drive (last-write-wins at t=15)
        cb.d2 <= ##0 8'h99;        // explicit ##0 off-edge -> t=15 + #2 = t=17
        vif.cb.v_arr[1] <= 8'h88;  // array elem off-edge -> t=15

        #1;  // t=8: t=7 Re-NBA committed; t=7 off-edge drives still deferred
        $display("T8 d0=%02h d2=%02h pkt=%02h_%02h a1=%02h",
                 d0, d2, u_if.pkt.hi, u_if.pkt.lo, u_if.v_arr[1]);

        #1;  // t=9: second off-edge drive to cb.d0 before t=15 edge
        cb.d0 <= 8'h22;

        #5;  // t=14: still before posedge at t=15
        $display("T14 d0=%02h d2=%02h a1=%02h", d0, d2, u_if.v_arr[1]);

        #2;  // t=16: t=15 #0 drives committed; d2 (#2) still 3c until t=17
        $display("T16 d0=%02h d2=%02h a1=%02h", d0, d2, u_if.v_arr[1]);

        #2;  // t=18: t=17 #2 drive committed
        $display("T18 d0=%02h d2=%02h a1=%02h", d0, d2, u_if.v_arr[1]);

        // On-edge drives at t=25: still commit at now + skew (t=25 / t=27)
        @(cb);
        cb.d0 <= 8'h5A;
        cb.d2 <= 8'h6B;
        $strobe("T25_ST d0=%02h d2=%02h", d0, d2);
        #1;  // t=26
        $display("T26 d0=%02h d2=%02h", d0, d2);
        #2;  // t=28
        $display("T28 d0=%02h d2=%02h", d0, d2);
        $finish;
      end
    endmodule
  )sv";

  const std::string expected =
      "T4 d0=00 d2=00 vd=00 pkt=11_22 a1=20\n"
      "T6 d0=a5 d2=00 vd=00 pkt=11_22 a1=77\n"
      "T7_PRE d0=a5 d2=00 vd=b1 pkt=11_22\n"
      "T8 d0=a5 d2=3c pkt=de_22 a1=77\n"
      "T14 d0=a5 d2=3c a1=77\n"
      "T16 d0=22 d2=3c a1=88\n"
      "T18 d0=22 d2=99 a1=88\n"
      "T25_ST d0=5a d2=99\n"
      "T26 d0=5a d2=99\n"
      "T28 d0=5a d2=6b\n";

  const auto scalar = RunSv(kSv, 200, BackendKind::kCpuScalar);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().message;
  EXPECT_EQ(scalar->stdout_text, expected);

  const auto parallel = RunSv(kSv, 200, BackendKind::kCpuParallel);
  ASSERT_TRUE(parallel.has_value()) << parallel.error().message;
  EXPECT_EQ(parallel->stdout_text, expected);

  // Verify deferred off-edge clocking drives survive checkpoint save/load at t=3.
  auto design = CompileString("off_edge_cb_ckpt.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().message;
  const auto tmp_dir =
      std::filesystem::temp_directory_path() / "svpp_off_edge_cb_drive_ckpt_test";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir, ec);
  const auto ckpt_path = tmp_dir / "off_edge.svckpt";
  RunOptions opts;
  opts.max_time = 200;
  {
    Kernel k1(*design, opts);
    ASSERT_TRUE(k1.RunUntil(3).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }
  {
    Kernel k2(*design, opts);
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
    const auto res = k2.Run();
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_EQ(res->stdout_text, expected);
  }
  std::filesystem::remove_all(tmp_dir, ec);
}

// =============================================================================
// 14. IEEE §15.5.5 Distinct `event[]` Handles on `new[N]` and `new[M](old)`
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, DynamicEventArrayNewAllocatesDistinctHandles) {
  constexpr std::string_view kSv = R"sv(
    module top;
      event evs[];
      int w[6];

      initial begin
        for (int i = 0; i < 6; i++) w[i] = 0;
        evs = new[4];
        fork
          begin @(evs[0]); w[0] = 1; end
          begin @(evs[1]); w[1] = 1; end
          begin @(evs[2]); w[2] = 1; end
          begin @(evs[3]); w[3] = 1; end
        join_none

        #5;
        -> evs[1];
        #1;
        $display("AFTER1=%0d,%0d,%0d,%0d", w[0], w[1], w[2], w[3]);

        -> evs[2];
        #1;
        $display("AFTER2=%0d,%0d,%0d,%0d", w[0], w[1], w[2], w[3]);

        // Copy-init resize preserves evs[0..3] handles and allocates distinct evs[4..5].
        evs = new[6](evs);
        fork
          begin @(evs[4]); w[4] = 1; end
          begin @(evs[5]); w[5] = 1; end
        join_none

        #1;
        -> evs[0];
        #1;
        $display("AFTER0=%0d,%0d,%0d,%0d,%0d,%0d", w[0], w[1], w[2], w[3], w[4], w[5]);

        -> evs[4];
        #1;
        $display("AFTER4=%0d,%0d,%0d,%0d,%0d,%0d", w[0], w[1], w[2], w[3], w[4], w[5]);

        -> evs[3];
        -> evs[5];
        #1;
        $display("AFTER35=%0d,%0d,%0d,%0d,%0d,%0d", w[0], w[1], w[2], w[3], w[4], w[5]);
        $finish;
      end
    endmodule
  )sv";

  const std::string expected =
      "AFTER1=0,1,0,0\n"
      "AFTER2=0,1,1,0\n"
      "AFTER0=1,1,1,0,0,0\n"
      "AFTER4=1,1,1,0,1,0\n"
      "AFTER35=1,1,1,1,1,1\n";
  ExpectScalarParallelParity(kSv, expected);
}

// =============================================================================
// 15. Multi-Dim `vif` / Clocking / `ref` `kFixedArrayRef` Direct Reads
// =============================================================================

TEST(SvppClockingEventsFmtIeeeTest, MultiDimVifClockingAndRefFixedArrayReads) {
  constexpr std::string_view kSv = R"sv(
    interface md_if(input logic clk);
      logic [7:0] mat_asc[0:1][0:2];
      logic [7:0] mat_desc[3:2][1:3];

      clocking cb @(posedge clk);
        default input #1step;
        input mat_asc;
        input mat_desc;
      endclocking
    endinterface

    module top;
      logic clk = 1'b0;
      always #5 clk = ~clk;

      md_if u_if(clk);
      virtual md_if vif;
      logic [7:0] ref_vec[3:1];
      logic [7:0] row_copy[1:3];
      logic [7:0] cb_row_copy[1:3];

      function automatic logic [15:0] read_ref_vec(ref logic [7:0] a[3:1]);
        return {a[3], a[1]};
      endfunction

      initial begin
        u_if.mat_asc[0][0] = 8'h10; u_if.mat_asc[0][1] = 8'h11; u_if.mat_asc[0][2] = 8'h12;
        u_if.mat_asc[1][0] = 8'h20; u_if.mat_asc[1][1] = 8'h21; u_if.mat_asc[1][2] = 8'h22;

        u_if.mat_desc[3][1] = 8'hA1; u_if.mat_desc[3][2] = 8'hA2; u_if.mat_desc[3][3] = 8'hA3;
        u_if.mat_desc[2][1] = 8'hB1; u_if.mat_desc[2][2] = 8'hB2; u_if.mat_desc[2][3] = 8'hB3;

        ref_vec[3] = 8'hC3; ref_vec[2] = 8'hC2; ref_vec[1] = 8'hC1;

        // Mutate mat_desc[3][1] in Active at posedge clk (t=5): #1step must observe A1!
        @(posedge clk);
        u_if.mat_desc[3][1] = 8'hFF;
      end

      initial begin
        int r, c;
        vif = u_if;
        #1;
        r = 3; c = 2;
        row_copy = vif.mat_desc[3];
        $display("VIF_ASC=%02h,%02h VIF_DESC=%02h,%02h,%02h ROW=%02h,%02h,%02h",
                 vif.mat_asc[0][2], vif.mat_asc[1][1],
                 vif.mat_desc[3][1], vif.mat_desc[r][c], vif.mat_desc[2][3],
                 row_copy[1], row_copy[2], row_copy[3]);
        $display("REF_VEC=%04h", read_ref_vec(ref_vec));

        @(vif.cb);
        cb_row_copy = vif.cb.mat_desc[2];
        $display("CB_ASC=%02h,%02h CB_DESC=%02h,%02h LIVE_DESC=%02h CB_ROW=%02h,%02h,%02h",
                 vif.cb.mat_asc[0][2], u_if.cb.mat_asc[1][1],
                 vif.cb.mat_desc[3][1], u_if.cb.mat_desc[2][3],
                 vif.mat_desc[3][1],
                 cb_row_copy[1], cb_row_copy[2], cb_row_copy[3]);
        $finish;
      end
    endmodule
  )sv";

  const std::string expected =
      "VIF_ASC=12,21 VIF_DESC=a1,a2,b3 ROW=a1,a2,a3\n"
      "REF_VEC=c3c1\n"
      "CB_ASC=12,21 CB_DESC=a1,b3 LIVE_DESC=ff CB_ROW=b1,b2,b3\n";
  ExpectScalarParallelParity(kSv, expected);
}

TEST(SvppClockingEventsFmtIeeeTest, ClockingAndVifPortCollapsedAliasSignals) {
  static constexpr const char* kSv = R"sv(
    interface leaf_if(input logic clk, input logic [7:0] din, output logic [7:0] dout);
      clocking cb @(posedge clk);
        default input #1step output #0;
        input din;
        output dout;
      endclocking
    endinterface

    module wrap(input logic clk, input logic [7:0] din, output logic [7:0] dout);
      leaf_if u_leaf(.clk(clk), .din(din), .dout(dout));
    endmodule

    module top;
      logic clk = 1'b0;
      logic [7:0] top_in = 8'h3A;
      logic [7:0] top_out = 8'h00;

      always #5 clk = ~clk;

      leaf_if u_direct(.clk(clk), .din(top_in), .dout(top_out));
      wrap u_wrap(.clk(clk), .din(top_in), .dout());

      virtual leaf_if v_direct;
      virtual leaf_if v_nested;

      initial begin
        v_direct = u_direct;
        v_nested = u_wrap.u_leaf;
        #1;
        $display("INIT direct=%02h nested=%02h", v_direct.din, v_nested.din);

        @(posedge clk);
        // Active-region update at posedge clk: #1step clocking sample must still see 3a.
        top_in = 8'h7C;
        #1;
        $display("EDGE1 cb_d=%02h cb_n=%02h live_d=%02h live_n=%02h",
                 v_direct.cb.din, v_nested.cb.din, v_direct.din, v_nested.din);

        @(v_direct.cb);
        v_direct.cb.dout <= 8'hE5;
        #1;
        $display("EDGE2 cb_d=%02h cb_n=%02h top_out=%02h vif_out=%02h",
                 v_direct.cb.din, v_nested.cb.din, top_out, v_direct.dout);

        v_direct.dout = 8'h5B;
        #1;
        $display("DIRECT_WR top_out=%02h vif_out=%02h", top_out, v_direct.dout);
        $finish;
      end
    endmodule
  )sv";

  const std::string expected =
      "INIT direct=3a nested=3a\n"
      "EDGE1 cb_d=3a cb_n=3a live_d=7c live_n=7c\n"
      "EDGE2 cb_d=7c cb_n=7c top_out=e5 vif_out=e5\n"
      "DIRECT_WR top_out=5b vif_out=5b\n";
  ExpectScalarParallelParity(kSv, expected);
}

TEST(SvppClockingEventsFmtIeeeTest, ArrayLvalContainerIntraCycleDelayWholeAndSubArray) {
  static constexpr const char* kSv = R"sv(
    module top;
      logic clk = 1'b0;
      always #5 clk = ~clk;

      default clocking cb @(posedge clk);
      endclocking

      int arr[0:2];
      int mat[0:1][0:2];

      initial begin
        int q[$];
        int row_q[$];
        int idx;

        arr[0] = 1; arr[1] = 2; arr[2] = 3;
        mat[0][0] = 10; mat[0][1] = 11; mat[0][2] = 12;
        mat[1][0] = 20; mat[1][1] = 21; mat[1][2] = 22;

        // 1. Non-blocking whole-array and sub-array `<= ##2` with immediate mutation of q/idx.
        q = '{100, 200, 300};
        row_q = '{40, 50, 60};
        idx = 1;
        arr <= ##2 q;
        mat[idx] <= ##2 row_q;
        q[0] = 999;
        row_q[0] = 888;
        idx = 0;

        // Before 2nd posedge clk (t=5 -> edge 1, t=15 -> edge 2): must still hold old values!
        @(posedge clk);
        #1;
        $display("E1 arr=%0d,%0d,%0d mat1=%0d,%0d,%0d",
                 arr[0], arr[1], arr[2], mat[1][0], mat[1][1], mat[1][2]);

        @(posedge clk);
        #1;
        $display("E2 arr=%0d,%0d,%0d mat0=%0d,%0d,%0d mat1=%0d,%0d,%0d",
                 arr[0], arr[1], arr[2],
                 mat[0][0], mat[0][1], mat[0][2],
                 mat[1][0], mat[1][1], mat[1][2]);

        // 2. Blocking sub-array `= ##2` snapshots idx and row_q before suspending.
        row_q = '{71, 72, 73};
        idx = 0;
        fork
          begin
            mat[idx] = ##2 row_q;
          end
          begin
            @(posedge clk);
            idx = 1;
            row_q[0] = 777;
            #1;
            $display("BLK_MID mat0=%0d,%0d,%0d", mat[0][0], mat[0][1], mat[0][2]);
          end
        join
        $display("BLK_DONE mat0=%0d,%0d,%0d mat1=%0d,%0d,%0d",
                 mat[0][0], mat[0][1], mat[0][2],
                 mat[1][0], mat[1][1], mat[1][2]);
        $finish;
      end
    endmodule
  )sv";

  const std::string expected =
      "E1 arr=1,2,3 mat1=20,21,22\n"
      "E2 arr=100,200,300 mat0=10,11,12 mat1=40,50,60\n"
      "BLK_MID mat0=10,11,12\n"
      "BLK_DONE mat0=71,72,73 mat1=40,50,60\n";
  ExpectScalarParallelParity(kSv, expected);
}

}  // namespace
