// =============================================================================
// svpp_clocking_struct_drive_test.cpp — IEEE 1800-2023 §14.16 Clocking Block
//   Packed-Struct Member Drives & Reads (`vif.cb.pkt.field <= val`,
//   `cb.pkt.field <= val`, `bus.cb.pkt.field <= val`, `ifs[i].cb.pkt.field <= val`,
//   `vif.cb.pkt.field <= ##N val`, skewed multi-field RMW, aliases)
// =============================================================================

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Result;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;

Result<RunResult> RunSv(std::string_view src, uint64_t max_time = 200) {
  auto design = CompileString("clocking_struct_drive_test.sv", std::string(src));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions opts;
  opts.max_time = max_time;
  Kernel kernel(*design, opts);
  return kernel.Run();
}

TEST(SvppClockingStructDriveTest, VifZeroAndPositiveSkewPreserveSiblingFields) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [7:0] a;
      logic [7:0] b;
      logic [7:0] c;
    } pkt_t;

    interface bus_if(input logic clk);
      pkt_t pkt;

      clocking cb0 @(posedge clk);
        default input #1step output #0;
        output pkt;
      endclocking

      clocking cb2 @(posedge clk);
        default input #1step output #2;
        output pkt;
      endclocking
    endinterface

    class PktDriver;
      virtual bus_if vif;
      function new(virtual bus_if v);
        this.vif = v;
      endfunction

      task drive_zero_skew();
        @(vif.cb0);
        vif.cb0.pkt.b <= 8'hBB;
      endtask

      task drive_pos_skew();
        @(vif.cb2);
        vif.cb2.pkt.a <= 8'hAA;
      endtask
    endclass

    module top;
      logic clk = 0;
      always #5 clk = ~clk;  // posedges: 5, 15, 25

      bus_if bif(clk);

      initial begin
        PktDriver drv;
        bif.pkt = '{a: 8'h11, b: 8'h22, c: 8'h33};
        drv = new(bif);

        // Drive #0 skew field `b` at t=5: NBA commits at t=5, preserving `a` and `c`.
        drv.drive_zero_skew();
        #0;
        $display("T5_PRE a=%0h b=%0h c=%0h", bif.pkt.a, bif.pkt.b, bif.pkt.c);
        #1;  // t=6
        $display("T6_POST a=%0h b=%0h c=%0h", bif.pkt.a, bif.pkt.b, bif.pkt.c);

        // Drive #2 skew field `a` at t=15: commits at t=17, preserving `b` and `c`.
        drv.drive_pos_skew();
        #1;  // t=16 (before skew)
        $display("T16_PRE a=%0h b=%0h c=%0h", bif.pkt.a, bif.pkt.b, bif.pkt.c);
        #2;  // t=18 (after skew)
        $display("T18_POST a=%0h b=%0h c=%0h", bif.pkt.a, bif.pkt.b, bif.pkt.c);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "T5_PRE a=11 b=22 c=33\n"
            "T6_POST a=11 b=bb c=33\n"
            "T16_PRE a=11 b=bb c=33\n"
            "T18_POST a=aa b=bb c=33\n");
}

TEST(SvppClockingStructDriveTest, SameCycleMultiFieldSkewedDrivesDoNotClobber) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [3:0] a;
      logic [3:0] b;
      logic [7:0] c;
    } multi_t;

    interface multi_if(input logic clk);
      multi_t pkt;
      clocking cb @(posedge clk);
        default input #1step output #2;
        output pkt;
      endclocking
    endinterface

    class MultiDriver;
      virtual multi_if vif;
      function new(virtual multi_if v);
        this.vif = v;
      endfunction

      task drive_both();
        @(vif.cb);
        vif.cb.pkt.a <= 4'hA;
        vif.cb.pkt.b <= 4'h5;
      endtask
    endclass

    module top;
      logic clk = 0;
      always #5 clk = ~clk;  // posedges: 5, 15

      multi_if mif(clk);

      initial begin
        // Mutate sibling field `c` mid-skew (at t=6, between schedule t=5 and commit t=7)
        // to prove RMW happens at commit time (t=7) rather than schedule time (t=5).
        #6;
        mif.pkt.c = 8'h7E;
      end

      initial begin
        MultiDriver drv;
        mif.pkt = '{a: 4'h1, b: 4'h2, c: 8'h34};
        drv = new(mif);
        drv.drive_both();  // t=5: schedules `a <= 4'hA` and `b <= 4'h5` at t=7
        #1;  // t=6: before skew commit
        $display("T6 a=%0h b=%0h c=%0h", mif.pkt.a, mif.pkt.b, mif.pkt.c);
        #2;  // t=8: after t=7 commit; must see a=A, b=5, AND mid-skew c=7E!
        $display("T8 a=%0h b=%0h c=%0h", mif.pkt.a, mif.pkt.b, mif.pkt.c);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "T6 a=1 b=2 c=7e\n"
            "T8 a=a b=5 c=7e\n");
}

TEST(SvppClockingStructDriveTest, NestedAndWidePackedStructsDirectBusAndIfArray) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [7:0] tag;
      logic [7:0] len;
    } hdr_t;

    typedef struct packed {
      hdr_t        hdr;
      logic [63:0] data;
      logic [15:0] crc;
    } wide_pkt_t;

    interface wide_if(input logic clk);
      wide_pkt_t pkt;
      clocking cb @(posedge clk);
        default input #1step output #2;
        output pkt;
      endclocking
    endinterface

    class WideDriver;
      virtual wide_if vif;
      function new(virtual wide_if v);
        this.vif = v;
      endfunction
      task drive_nested();
        @(vif.cb);
        vif.cb.pkt.hdr.tag <= 8'hDE;
        vif.cb.pkt.crc <= 16'hBEEF;
      endtask
    endclass

    module top;
      logic clk = 0;
      always #5 clk = ~clk;  // posedges: 5, 15, 25

      wide_pkt_t local_pkt;
      clocking local_cb @(posedge clk);
        default input #1step output #2;
        output local_pkt;
      endclocking

      wide_if bus(clk);
      wide_if ifs[2](clk);

      initial begin
        WideDriver drv;
        int idx;
        local_pkt = '{hdr: '{tag: 8'h10, len: 8'h20}, data: 64'h0123_4567_89AB_CDEF, crc: 16'h1111};
        bus.pkt   = '{hdr: '{tag: 8'h30, len: 8'h40}, data: 64'hAAAA_BBBB_CCCC_DDDD, crc: 16'h2222};
        ifs[0].pkt = '{hdr: '{tag: 8'h50, len: 8'h60}, data: 64'h1111_2222_3333_4444, crc: 16'h3333};
        ifs[1].pkt = '{hdr: '{tag: 8'h70, len: 8'h80}, data: 64'h5555_6666_7777_8888, crc: 16'h4444};

        drv = new(bus);
        // Same-cycle nested drives via virtual interface, direct module cb, and interface array.
        @(local_cb);  // t=5
        local_cb.local_pkt.hdr.tag <= 8'h99;
        local_cb.local_pkt.hdr.len <= 8'h77;
        bus.cb.pkt.hdr.len <= 8'hFE;
        idx = 1;
        ifs[0].cb.pkt.hdr.tag <= 8'hC1;
        ifs[idx].cb.pkt.hdr.len <= 8'hD2;
        ifs[idx].cb.pkt.crc <= 16'hCAFE;

        #3;  // t=8 (after #2 skew at t=7)
        $display("LOC tag=%0h len=%0h data=%0h crc=%0h",
                 local_pkt.hdr.tag, local_pkt.hdr.len, local_pkt.data, local_pkt.crc);
        $display("BUS tag=%0h len=%0h data=%0h crc=%0h",
                 bus.pkt.hdr.tag, bus.pkt.hdr.len, bus.pkt.data, bus.pkt.crc);
        $display("IF0 tag=%0h len=%0h crc=%0h",
                 ifs[0].pkt.hdr.tag, ifs[0].pkt.hdr.len, ifs[0].pkt.crc);
        $display("IF1 tag=%0h len=%0h crc=%0h",
                 ifs[1].pkt.hdr.tag, ifs[1].pkt.hdr.len, ifs[1].pkt.crc);

        drv.drive_nested();  // t=15 -> commits at t=17
        #3;  // t=18
        $display("VIF tag=%0h len=%0h data=%0h crc=%0h",
                 bus.pkt.hdr.tag, bus.pkt.hdr.len, bus.pkt.data, bus.pkt.crc);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "LOC tag=99 len=77 data=123456789abcdef crc=1111\n"
            "BUS tag=30 len=fe data=aaaabbbbccccdddd crc=2222\n"
            "IF0 tag=c1 len=60 crc=3333\n"
            "IF1 tag=70 len=d2 crc=cafe\n"
            "VIF tag=de len=fe data=aaaabbbbccccdddd crc=beef\n");
}

TEST(SvppClockingStructDriveTest, IntraAssignmentCycleDelayPreservesSiblings) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [7:0] a;
      logic [7:0] b;
    } pair_t;

    interface cyc_if(input logic clk);
      pair_t pkt0;
      pair_t pkt2;

      clocking cb0 @(posedge clk);
        default input #1step output #0;
        output pkt0;
      endclocking

      clocking cb2 @(posedge clk);
        default input #1step output #2;
        output pkt2;
      endclocking
    endinterface

    class CycDriver;
      virtual cyc_if vif;
      function new(virtual cyc_if v);
        this.vif = v;
      endfunction

      task schedule_drives();
        @(vif.cb0);  // t=5
        // Both fields delayed by 2 clock edges -> edges at t=15 (rem=1), t=25 (rem=0).
        vif.cb0.pkt0.a <= ##2 8'hAA;
        vif.cb2.pkt2.a <= ##2 8'h55;
        vif.cb2.pkt2.b <= ##2 8'hCC;
      endtask
    endclass

    module top;
      logic clk = 0;
      always #5 clk = ~clk;  // posedges: 5, 15, 25, 35

      pair_t mod_pkt;
      clocking mcb @(posedge clk);
        default input #1step output #0;
        output mod_pkt;
      endclocking

      cyc_if cif(clk);

      initial begin
        CycDriver drv;
        cif.pkt0 = '{a: 8'h11, b: 8'h22};
        cif.pkt2 = '{a: 8'h33, b: 8'h44};
        mod_pkt  = '{a: 8'h50, b: 8'h60};
        drv = new(cif);

        drv.schedule_drives();  // completes at t=5
        mcb.mod_pkt.b <= ##2 8'h99;

        @(cif.cb0);  // t=15: 1 edge elapsed (not yet committed)
        #1;  // t=16
        $display("T16 p0=%0h_%0h p2=%0h_%0h m=%0h_%0h",
                 cif.pkt0.a, cif.pkt0.b, cif.pkt2.a, cif.pkt2.b, mod_pkt.a, mod_pkt.b);

        @(cif.cb0);  // t=25: 2nd edge -> #0 commits in NBA, #2 schedules at t=27
        #1;  // t=26: #0 committed, #2 not yet committed
        $display("T26 p0=%0h_%0h p2=%0h_%0h m=%0h_%0h",
                 cif.pkt0.a, cif.pkt0.b, cif.pkt2.a, cif.pkt2.b, mod_pkt.a, mod_pkt.b);

        #2;  // t=28: #2 committed
        $display("T28 p0=%0h_%0h p2=%0h_%0h m=%0h_%0h",
                 cif.pkt0.a, cif.pkt0.b, cif.pkt2.a, cif.pkt2.b, mod_pkt.a, mod_pkt.b);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "T16 p0=11_22 p2=33_44 m=50_60\n"
            "T26 p0=aa_22 p2=33_44 m=50_99\n"
            "T28 p0=aa_22 p2=55_cc m=50_99\n");
}

TEST(SvppClockingStructDriveTest, AliasOutputAndInputStructReadsWithDirectionChecks) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } word_t;

    interface alias_if(input logic clk);
      word_t dut_pkt;

      clocking cb_drv @(posedge clk);
        default input #1step output #2;
        output pkt = dut_pkt;
      endclocking

      clocking cb_mon @(posedge clk);
        default input #1step output #0;
        input pkt = dut_pkt;
      endclocking
    endinterface

    class AliasAgent;
      virtual alias_if vif;
      function new(virtual alias_if v);
        this.vif = v;
      endfunction

      task run_check();
        @(vif.cb_mon);  // t=5: samples dut_pkt == {8'h12, 8'h34}
        // Drive only `hi` through aliased clocking output `pkt` -> commits at t=7.
        vif.cb_drv.pkt.hi <= 8'hAB;
        #1;  // t=6: mutate dut_pkt.lo mid-cycle; latched cb_mon.pkt must stay {12, 34}!
        $display("T6 mon_hi=%0h mon_lo=%0h", vif.cb_mon.pkt.hi, vif.cb_mon.pkt.lo);
        #2;  // t=8: after t=7 skew commit; dut_pkt.hi==AB, dut_pkt.lo preserved!
        $display("T8 live_hi=%0h live_lo=%0h mon_hi=%0h",
                 vif.dut_pkt.hi, vif.dut_pkt.lo, vif.cb_mon.pkt.hi);
        @(vif.cb_mon);  // t=15: next sample sees {AB, 34}
        $display("T15 mon_hi=%0h mon_lo=%0h", vif.cb_mon.pkt.hi, vif.cb_mon.pkt.lo);
      endtask
    endclass

    module top;
      logic clk = 0;
      always #5 clk = ~clk;  // posedges: 5, 15

      alias_if aif(clk);

      initial begin
        AliasAgent ag;
        aif.dut_pkt = '{hi: 8'h12, lo: 8'h34};
        ag = new(aif);
        ag.run_check();
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "T6 mon_hi=12 mon_lo=34\n"
            "T8 live_hi=ab live_lo=34 mon_hi=12\n"
            "T15 mon_hi=ab mon_lo=34\n");

  // Negative 1: driving a struct field of an input-only clocking signal via `vif` must fail.
  constexpr std::string_view kBadVifDrive = R"sv(
    typedef struct packed { logic [7:0] a; logic [7:0] b; } p_t;
    interface bad_if(input logic clk);
      p_t pkt;
      clocking cb_in @(posedge clk);
        input pkt;
      endclocking
    endinterface
    module top;
      logic clk = 0;
      bad_if bif(clk);
      virtual bad_if vif;
      initial begin
        vif = bif;
        vif.cb_in.pkt.a <= 8'hFF;
      end
    endmodule
  )sv";
  const auto r1 = CompileString("bad_vif_cb_struct_drive.sv", std::string(kBadVifDrive));
  ASSERT_FALSE(r1.has_value());
  EXPECT_NE(r1.error().message.find("non-output clocking signal"), std::string::npos)
      << r1.error().message;

  // Negative 2: reading a struct field of an output-only clocking signal via `vif` must fail.
  constexpr std::string_view kBadVifRead = R"sv(
    typedef struct packed { logic [7:0] a; logic [7:0] b; } p_t;
    interface bad_if(input logic clk);
      p_t pkt;
      clocking cb_out @(posedge clk);
        output pkt;
      endclocking
    endinterface
    module top;
      logic clk = 0;
      logic [7:0] x;
      bad_if bif(clk);
      virtual bad_if vif;
      initial begin
        vif = bif;
        x = vif.cb_out.pkt.a;
      end
    endmodule
  )sv";
  const auto r2 = CompileString("bad_vif_cb_struct_read.sv", std::string(kBadVifRead));
  ASSERT_FALSE(r2.has_value());
  EXPECT_NE(r2.error().message.find("non-input clocking signal"), std::string::npos)
      << r2.error().message;
}

TEST(SvppClockingStructDriveTest, DynamicPackedIndexInsideClockingStructAndUnknownIndexSafety) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [3:0][7:0] lanes;
      logic [7:0]      ctrl;
    } lane_pkt_t;

    interface lane_if(input logic clk);
      lane_pkt_t pkt;
      clocking cb @(posedge clk);
        default input #1step output #2;
        output pkt;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;  // posedges: 5, 15

      lane_if lif(clk);
      virtual lane_if vif;

      initial begin
        logic [2:0] dyn_idx;
        vif = lif;
        lif.pkt = '{lanes: {8'h30, 8'h20, 8'h10, 8'h00}, ctrl: 8'h5A};
        @(vif.cb);  // t=5
        dyn_idx = 3'd2;
        vif.cb.pkt.lanes[dyn_idx] <= 8'hF2;
        dyn_idx = 3'dx;
        vif.cb.pkt.lanes[dyn_idx] <= 8'hEE;  // X index must be safely ignored without clobber!
        #3;  // t=8
        $display("LANES l3=%0h l2=%0h l1=%0h l0=%0h ctrl=%0h",
                 lif.pkt.lanes[3], lif.pkt.lanes[2], lif.pkt.lanes[1], lif.pkt.lanes[0],
                 lif.pkt.ctrl);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "LANES l3=30 l2=f2 l1=10 l0=0 ctrl=5a\n");
}

}  // namespace
