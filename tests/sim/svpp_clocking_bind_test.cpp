// =============================================================================
// svpp_clocking_bind_test.cpp — IEEE 1800-2023 Track 1 Structural Testbench Suite
//   §14 Clocking blocks, default clocking, ##N, @(cb), vif.cb, skews
//   §23.11 bind (module-type target, instance target, instance list, SVA/monitor)
//   §25 Modport direction enforcement, interface arrays, parameterized virtual interfaces
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Result;
using svpp::frontend::CompileFiles;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;

Result<RunResult> RunSv(std::string_view src, uint64_t max_time = 200) {
  auto design = CompileString("tb_struct_test.sv", std::string(src));
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions opts;
  opts.max_time = max_time;
  Kernel kernel(*design, opts);
  return kernel.Run();
}

TEST(SvppClockingBindTest, ClockingLatchedSamplingPositiveSkewsAndIntraCycleDrive) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 0;
      logic [7:0] din = 8'h11;
      logic [7:0] din_skew = 8'h01;
      logic [7:0] dout = 8'h00;
      logic [7:0] bidir = 8'h20;

      always #5 clk = ~clk;

      clocking cb @(posedge clk);
        default input #1step output #2;
        input din;
        input #2 din_skew;
        output dout;
        inout #1step #1 bidir;
      endclocking

      initial begin
        // Before posedge clk at t=5:
        #3 din_skew = 8'h22;
        #1 din_skew = 8'h33;
        #2;  // t=6 (mid-cycle): mutate din & din_skew after posedge clk at t=5!
        din = 8'h99;
        din_skew = 8'h88;
      end

      initial begin
        @(cb);  // t=5: cb samples din=0x11 (#1step), din_skew=0x22 (#2 at t=3), bidir=0x20
        cb.dout <= 8'hA5;  // output #2 -> commits at t=7
        cb.bidir <= 8'h44; // inout output #1 -> commits at t=6
        #1;  // t=6: bidir updates in Re-NBA (0x44), dout still 0x00
        $strobe("T6 bidir=%0h dout=%0h", bidir, dout);
        #1;  // t=7: mid-cycle read of cb.din/cb.din_skew must STILL return t=5 latched samples; dout commits in Re-NBA
        $strobe("T7 lat_din=%0h live_din=%0h lat_sk=%0h live_sk=%0h dout=%0h",
                cb.din, din, cb.din_skew, din_skew, dout);
        // Intra-assignment cycle drive: schedule 0xEE two clock edges later (t=25) + output #2 (t=27)
        cb.dout <= ##2 8'hEE;
        @(cb);  // t=15: next clock edge updates cb.din=0x99, cb.din_skew=0x88; dout still 0xA5
        $display("T15 lat_din=%0h lat_sk=%0h dout=%0h", cb.din, cb.din_skew, dout);
        @(cb);  // t=25: second edge triggers output #2 -> commits at t=27
        #1;     // t=26: before output skew
        $display("T26 dout=%0h", dout);
        #2;     // t=28: after output skew
        $display("T28 dout=%0h", dout);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "T6 bidir=44 dout=0\n"
            "T7 lat_din=11 live_din=99 lat_sk=22 live_sk=88 dout=a5\n"
            "T15 lat_din=99 lat_sk=88 dout=a5\n"
            "T26 dout=a5\n"
            "T28 dout=ee\n");
}

TEST(SvppClockingBindTest, DefaultClockingSelectsCorrectClockForCycleDelay) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk_fast = 0;
      logic clk_slow = 0;
      logic [7:0] x = 8'h00;

      always #5  clk_fast = ~clk_fast;  // posedges at 5, 15, 25, 35, 45, 55
      always #10 clk_slow = ~clk_slow;  // posedges at 10, 30, 50, 70

      clocking cb_slow @(posedge clk_slow);
        input x;
      endclocking

      clocking cb_fast @(posedge clk_fast);
        input x;
      endclocking

      default clocking cb_slow;

      initial begin
        automatic int n = 2;
        ##1;
        $display("AFTER1 t=%0t", $time);
        ##(n);
        $display("AFTER3 t=%0t", $time);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "AFTER1 t=10\n"
            "AFTER3 t=50\n");
}

TEST(SvppClockingBindTest, ClockingEventViaVirtualInterfaceAndDynamicSwitch) {
  constexpr std::string_view kSv = R"sv(
    interface link_if(input logic clk);
      logic [7:0] tx;
      logic [7:0] rx;
      clocking cb @(posedge clk);
        default input #1step output #0;
        input rx;
        output tx;
      endclocking
    endinterface

    class LinkDriver;
      virtual link_if vif;
      function new(virtual link_if v);
        this.vif = v;
      endfunction
      task send_and_sample(input logic [7:0] val, output logic [7:0] obs);
        @(vif.cb);
        obs = vif.cb.rx;
        vif.cb.tx <= val;
      endtask
    endclass

    module top;
      logic clk_a = 0;
      logic clk_b = 0;
      always #5  clk_a = ~clk_a;  // posedges: 5, 15, 25
      always #12 clk_b = ~clk_b;  // posedges: 12, 36

      link_if if_a(clk_a);
      link_if if_b(clk_b);
      default clocking if_a.cb;

      always @(posedge clk_a) if_a.rx = if_a.rx + 8'd1;
      always @(posedge clk_b) if_b.rx = if_b.rx + 8'd10;

      initial begin
        LinkDriver drv;
        logic [7:0] obs;
        if_a.rx = 8'd7;
        if_b.rx = 8'd30;
        drv = new(if_a);
        drv.send_and_sample(8'hAA, obs);  // waits @(if_a.cb) at t=5, schedules NBA tx <= 0xAA
        #0;  // Inactive (before NBA): tx not yet committed, rx already updated in Active
        $display("A_PRE_NBA t=%0t obs=%0d tx=%0h live_rx=%0d", $time, obs, if_a.tx, if_a.rx);
        #1;  // t=6 (after NBA): tx == 0xAA
        $display("A_POST_NBA t=%0t tx=%0h", $time, if_a.tx);
        drv.vif = if_b;
        drv.send_and_sample(8'hBB, obs);  // waits @(if_b.cb) at t=12, schedules NBA tx <= 0xBB
        #1;  // t=13 (after NBA): tx == 0xBB
        $display("B t=%0t obs=%0d tx=%0h live_rx=%0d", $time, obs, if_b.tx, if_b.rx);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "A_PRE_NBA t=5 obs=7 tx=xx live_rx=8\n"
            "A_POST_NBA t=6 tx=aa\n"
            "B t=13 obs=30 tx=bb live_rx=40\n");
}

TEST(SvppClockingBindTest, ClockingDirectionViolationsAreRejected) {
  constexpr std::string_view kDriveInput = R"sv(
    module top;
      logic clk = 0;
      logic [7:0] din = 0;
      clocking cb @(posedge clk);
        input din;
      endclocking
      initial begin
        cb.din <= 8'h55;
      end
    endmodule
  )sv";
  const auto r1 = CompileString("bad_cb_write.sv", std::string(kDriveInput));
  ASSERT_FALSE(r1.has_value());
  EXPECT_TRUE(r1.error().message.find("non-output clocking signal") != std::string::npos ||
              r1.error().message.find("clocking input signal") != std::string::npos)
      << r1.error().message;

  constexpr std::string_view kReadOutput = R"sv(
    module top;
      logic clk = 0;
      logic [7:0] dout = 0;
      logic [7:0] y;
      clocking cb @(posedge clk);
        output dout;
      endclocking
      initial begin
        y = cb.dout;
      end
    endmodule
  )sv";
  const auto r2 = CompileString("bad_cb_read.sv", std::string(kReadOutput));
  ASSERT_FALSE(r2.has_value());
  EXPECT_NE(r2.error().message.find("non-input clocking signal"), std::string::npos);
}

TEST(SvppClockingBindTest, BindModuleTargetAttachesSvaAndMonitorToAllInstances) {
  constexpr std::string_view kSv = R"sv(
    module dut_pipe #(parameter int W = 8) (
      input logic clk,
      input logic req,
      input logic ack,
      input logic [W-1:0] payload
    );
      logic [W-1:0] latched;
      always_ff @(posedge clk) begin
        if (req) latched <= payload;
      end
    endmodule

    module pipe_sva_mon #(parameter int W = 8) (
      input logic clk,
      input logic req,
      input logic ack,
      input logic [W-1:0] payload
    );
      req_ack_p: assert property (@(posedge clk) req |-> ##1 ack);
      always @(posedge clk) begin
        if (req) $display("MON t=%0t payload=%0h", $time, payload);
      end
    endmodule

    bind dut_pipe pipe_sva_mon #(.W(W)) u_sva (.clk(clk), .req(req), .ack(ack), .payload(payload));

    module top;
      logic clk = 0;
      logic req0 = 0, ack0 = 0;
      logic req1 = 0, ack1 = 0;
      logic [7:0] d0 = 8'h11, d1 = 8'h22;

      always #5 clk = ~clk;

      dut_pipe #(.W(8)) u_dut0 (.clk(clk), .req(req0), .ack(ack0), .payload(d0));
      dut_pipe #(.W(8)) u_dut1 (.clk(clk), .req(req1), .ack(ack1), .payload(d1));

      initial begin
        // Cycle 1 (t=5): both u_dut0 and u_dut1 assert req
        #2;
        req0 = 1; req1 = 1;
        #10;  // t=12 (before posedge at t=15): ack0=1 (PASS), ack1=0 (FAIL!)
        req0 = 0; req1 = 0;
        ack0 = 1; ack1 = 0;
        #10;  // t=22
        ack0 = 0;
        #5;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_passed, 1u);
  EXPECT_EQ(res->assertions_failed, 1u);
  EXPECT_NE(res->stdout_text.find("MON t=5 payload=11"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("MON t=5 payload=22"), std::string::npos);
}

TEST(SvppClockingBindTest, BindHierarchicalInstanceTargetAndInstanceList) {
  constexpr std::string_view kSv = R"sv(
    module leaf(input logic clk, input logic [7:0] v);
      logic [7:0] q;
      always_ff @(posedge clk) q <= v;
    endmodule

    module probe_a(input logic clk, input logic [7:0] v);
      always @(posedge clk) $display("PROBE_A v=%0h", v);
    endmodule

    module probe_b(input logic clk, input logic [7:0] v);
      always @(posedge clk) $display("PROBE_B v=%0h", v);
    endmodule

    // Hierarchical instance target: bind ONLY into `top.u_b`
    bind top.u_b probe_b u_pb (.clk(clk), .v(v));
    // Module target with instance list: bind ONLY into `u_a`
    bind leaf : u_a probe_a u_pa (.clk(clk), .v(v));

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      leaf u_a(.clk(clk), .v(8'hAA));
      leaf u_b(.clk(clk), .v(8'hBB));

      initial begin
        #7;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 50);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("PROBE_A v=aa"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("PROBE_B v=bb"), std::string::npos);
  EXPECT_EQ(res->stdout_text.find("PROBE_A v=bb"), std::string::npos);
  EXPECT_EQ(res->stdout_text.find("PROBE_B v=aa"), std::string::npos);

  // Negative check: unmatched bind target emits elaboration error.
  constexpr std::string_view kBadBind = R"sv(
    module leaf(input logic clk); endmodule
    module probe(input logic clk); endmodule
    bind top.does_not_exist probe u_p(.clk(clk));
    module top;
      logic clk = 0;
      leaf u0(.clk(clk));
    endmodule
  )sv";
  const auto bad = CompileString("bad_bind.sv", std::string(kBadBind));
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().message.find("did not match any elaborated instance"), std::string::npos);
}

TEST(SvppClockingBindTest, ModportBidirectionalLegalAndIllegalDriveDiagnostics) {
  constexpr std::string_view kGoodModport = R"sv(
    interface hs_if(input logic clk);
      logic req;
      logic ack;
      logic [7:0] data;
      logic secret;

      modport master(input clk, output req, input ack, inout data);
      modport slave(input clk, input req, output ack, inout data);
    endinterface

    module master_m(hs_if.master bus);
      initial begin
        bus.req = 1'b1;
        bus.data = 8'h5A;
        #10;
        $display("M ack=%0b data=%0h", bus.ack, bus.data);
      end
    endmodule

    module slave_m(hs_if.slave bus);
      initial begin
        #5;
        $display("S req=%0b data=%0h", bus.req, bus.data);
        bus.ack = 1'b1;
        bus.data = 8'hC3;
      end
    endmodule

    module top;
      logic clk = 0;
      hs_if bif(clk);
      master_m u_m(.bus(bif));
      slave_m  u_s(.bus(bif));
      initial #20 $finish;
    endmodule
  )sv";

  const auto ok = RunSv(kGoodModport, 50);
  ASSERT_TRUE(ok.has_value()) << ok.error().Format();
  EXPECT_EQ(ok->stdout_text,
            "S req=1 data=5a\n"
            "M ack=1 data=c3\n");

  // Negative 1: slave modport illegally drives `input req`.
  constexpr std::string_view kBadDrivePort = R"sv(
    interface hs_if(input logic clk);
      logic req;
      logic ack;
      modport slave(input clk, input req, output ack);
    endinterface
    module bad_slave(hs_if.slave bus);
      initial bus.req = 1'b1;
    endmodule
    module top;
      logic clk = 0;
      hs_if bif(clk);
      bad_slave u_s(.bus(bif));
    endmodule
  )sv";
  const auto bad1 = CompileString("bad_mp_drive.sv", std::string(kBadDrivePort));
  ASSERT_FALSE(bad1.has_value());
  EXPECT_NE(bad1.error().message.find("illegal drive of modport input signal"), std::string::npos);

  // Negative 2: connection-site modport `.bus(bif.slave)` illegally drives `input req`.
  constexpr std::string_view kBadConnModport = R"sv(
    interface hs_if(input logic clk);
      logic req;
      logic ack;
      modport slave(input clk, input req, output ack);
    endinterface
    module generic_consumer(hs_if bus);
      initial bus.req <= 1'b1;
    endmodule
    module top;
      logic clk = 0;
      hs_if bif(clk);
      generic_consumer u_c(.bus(bif.slave));
    endmodule
  )sv";
  const auto bad2 = CompileString("bad_mp_conn.sv", std::string(kBadConnModport));
  ASSERT_FALSE(bad2.has_value());
  EXPECT_NE(bad2.error().message.find("illegal drive of modport input signal"), std::string::npos);

  // Negative 3: virtual interface with modport illegally drives `input req`.
  constexpr std::string_view kBadVifModport = R"sv(
    interface hs_if(input logic clk);
      logic req;
      logic ack;
      modport slave(input clk, input req, output ack);
    endinterface
    module top;
      logic clk = 0;
      hs_if bif(clk);
      virtual hs_if.slave vif;
      initial begin
        vif = bif;
        vif.req = 1'b1;
      end
    endmodule
  )sv";
  const auto bad3 = CompileString("bad_vif_mp.sv", std::string(kBadVifModport));
  ASSERT_FALSE(bad3.has_value());
  EXPECT_NE(bad3.error().message.find("illegal drive of modport input signal"), std::string::npos);

  // Negative 4: signal not listed in modport is rejected.
  constexpr std::string_view kBadUnlisted = R"sv(
    interface hs_if(input logic clk);
      logic req;
      logic secret;
      modport slave(input clk, input req);
    endinterface
    module bad_reader(hs_if.slave bus);
      logic x;
      initial x = bus.secret;
    endmodule
    module top;
      logic clk = 0;
      hs_if bif(clk);
      bad_reader u_r(.bus(bif));
    endmodule
  )sv";
  const auto bad4 = CompileString("bad_mp_unlisted.sv", std::string(kBadUnlisted));
  ASSERT_FALSE(bad4.has_value());
  EXPECT_NE(bad4.error().message.find("is not listed in modport"), std::string::npos);
}

TEST(SvppClockingBindTest, InterfaceArraysDynamicIndexingClockingAndPortPassing) {
  constexpr std::string_view kSv = R"sv(
    interface ch_if #(parameter int W = 8) (input logic clk);
      logic [W-1:0] data;
      logic [W-1:0] resp;
      clocking cb @(posedge clk);
        default input #1step output #0;
        input resp;
        output data;
      endclocking
      modport worker(input clk, input data, output resp);
    endinterface

    module worker_m(ch_if.worker ch);
      always_ff @(posedge ch.clk) begin
        ch.resp <= ch.data + 8'd1;
      end
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      ch_if #(.W(8)) ifs[4](clk);
      virtual ch_if #(.W(8)) v;

      genvar g;
      generate
        for (g = 0; g < 4; g = g + 1) begin : gen_w
          worker_m u_w(.ch(ifs[g]));
        end
      endgenerate

      initial begin
        for (int i = 0; i < 4; i++) begin
          ifs[i].data = 8'h10 + i;
        end
        @(ifs[0].cb);  // t=5: workers latch resp = 0x11, 0x12, 0x13, 0x14
        @(ifs[2].cb);  // t=15: cb.resp sampled at t=15 Preponed == 0x11..0x14
        for (int i = 0; i < 4; i++) begin
          v = ifs[i];
          $display("CH%0d cb_resp=%0h v_resp=%0h", i, ifs[i].cb.resp, v.resp);
        end
        // Drive channel 3 via clocking block and verify response on next cycle
        ifs[3].cb.data <= 8'h50;
        @(ifs[3].cb);  // t=25: worker latches resp = 0x51
        #1;
        $display("CH3_NEW resp=%0h", ifs[3].resp);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "CH0 cb_resp=11 v_resp=11\n"
            "CH1 cb_resp=12 v_resp=12\n"
            "CH2 cb_resp=13 v_resp=13\n"
            "CH3 cb_resp=14 v_resp=14\n"
            "CH3_NEW resp=51\n");
}

TEST(SvppClockingBindTest, ParameterizedVirtualInterfacesAndUvmConfigDb) {
  constexpr std::string_view kSv = R"sv(
    import uvm_pkg::*;

    interface param_if #(parameter int DATA_W = 8) (input logic clk);
      logic [DATA_W-1:0] data;
      clocking cb @(posedge clk);
        default input #1step output #0;
        input data;
        output data;
      endclocking
    endinterface

    class ParamDriver #(int W = 32);
      virtual param_if #(.DATA_W(W)) vif;
      function bit bind_vif();
        return uvm_config_db #(virtual param_if #(W))::get(null, "*", "vif", vif);
      endfunction
      task drive_and_check(input logic [W-1:0] val);
        @(vif.cb);
        vif.cb.data <= val;
        @(vif.cb);
        $display("W=%0d sampled=%0h", W, vif.cb.data);
      endtask
    endclass

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      param_if #(.DATA_W(32)) if32(clk);
      param_if #(.DATA_W(16)) if16(clk);

      initial begin
        ParamDriver #(32) drv32;
        ParamDriver #(16) drv16;
        bit ok32, ok16;
        // Register BOTH 32-bit and 16-bit parameterized virtual interfaces under the SAME key "vif"!
        uvm_config_db #(virtual param_if #(.DATA_W(32)))::set(null, "*", "vif", if32);
        uvm_config_db #(virtual param_if #(16))::set(null, "*", "vif", if16);

        drv32 = new();
        drv16 = new();
        ok32 = drv32.bind_vif();
        ok16 = drv16.bind_vif();
        $display("BIND ok32=%0b ok16=%0b", ok32, ok16);
        drv32.drive_and_check(32'hDEAD_BEEF);
        drv16.drive_and_check(16'hCAFE);
        $finish;
      end
    endmodule
  )sv";

  const std::filesystem::path uvm_pkg_path =
      std::filesystem::path(SVPP_SHARE_DIR) / "uvm" / "uvm_pkg.sv";
  const std::filesystem::path tmp_sv =
      std::filesystem::temp_directory_path() / "svpp_param_vif_uvm_test.sv";
  {
    std::ofstream ofs(tmp_sv);
    ASSERT_TRUE(ofs.good());
    ofs << kSv;
  }

  CompileOptions copts;
  copts.features.enable_crv = true;
  copts.include_dirs.push_back(std::filesystem::path(SVPP_SHARE_DIR) / "uvm");
  copts.defines.emplace("UVM_HDL_NO_DPI", "1");
  copts.defines.emplace("UVM_REGEX_NO_DPI", "1");
  auto design = CompileFiles({uvm_pkg_path, tmp_sv}, copts);
  std::error_code ec;
  std::filesystem::remove(tmp_sv, ec);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  RunOptions ropts;
  ropts.max_time = 200;
  ropts.plusargs.push_back("UVM_NO_RELNOTES");
  Kernel kernel(*design, ropts);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "BIND ok32=1 ok16=1\n"
            "W=32 sampled=deadbeef\n"
            "W=16 sampled=cafe\n");

  // Negative check: assigning mismatched parameterized interface width fails cleanly.
  constexpr std::string_view kBadParamVif = R"sv(
    interface param_if #(parameter int DATA_W = 8) (input logic clk);
      logic [DATA_W-1:0] data;
    endinterface
    module top;
      logic clk = 0;
      param_if #(.DATA_W(16)) if16(clk);
      virtual param_if #(.DATA_W(32)) vif32;
      initial vif32 = if16;
    endmodule
  )sv";
  const auto bad = CompileString("bad_param_vif.sv", std::string(kBadParamVif));
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().message.find("incompatible parameterized virtual interface"),
            std::string::npos);
}

TEST(SvppClockingBindTest, ClockingInputZeroSkewObservedAndModuleScopedBind) {
  constexpr std::string_view kSv = R"sv(
    module sub_dut(input logic clk, input logic [7:0] d, output logic [7:0] q);
      always_ff @(posedge clk) q <= d;
    endmodule

    module sub_mon(input logic clk, input logic [7:0] q);
      always @(posedge clk) #1 $display("BOUND_MON t=%0t q=%0h", $time, q);
    endmodule

    module top;
      logic clk = 0;
      logic [7:0] d = 8'h42;
      logic [7:0] q;
      always #5 clk = ~clk;

      sub_dut u_sub(.clk(clk), .d(d), .q(q));
      // Module-scoped relative-path `bind`!
      bind u_sub sub_mon u_m(.clk(clk), .q(q));

      clocking cb_obs @(posedge clk);
        default input #0 output #0;
        input q;
      endclocking

      clocking cb_prep @(posedge clk);
        default input #1step output #0;
        input q;
      endclocking

      initial begin
        @(cb_prep);  // t=5: u_sub latches q <= 0x42 in NBA; Observed captures #0 -> 0x42, #1step -> xx
        #1;          // t=6: mid-cycle read of latched values!
        $display("SAMP prep=%0h obs=%0h", cb_prep.q, cb_obs.q);
        #2;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 50);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const std::string line_samp = "SAMP prep=xx obs=42\n";
  const std::string line_mon = "BOUND_MON t=6 q=42\n";
  EXPECT_NE(res->stdout_text.find(line_samp), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find(line_mon), std::string::npos) << res->stdout_text;
  EXPECT_EQ(res->stdout_text.size(), line_samp.size() + line_mon.size()) << res->stdout_text;
}

TEST(SvppClockingBindTest, BindAndInstantiateRegularSignalPortsConnectedToInterfaceSignals) {
  constexpr std::string_view kSv = R"sv(
    interface sig_bus_if(input logic clk);
      logic req;
      logic [7:0] data;
      logic [7:0] resp;
      modport master(input clk, output req, output data, input resp);
    endinterface

    module echo_rtl(
      input logic clk,
      input logic req,
      input logic [7:0] data,
      output logic [7:0] resp
    );
      always_ff @(posedge clk) begin
        if (req) resp <= data + 8'd1;
      end
    endmodule

    module sva_if_probe #(parameter int ID = 0) (
      input logic clk,
      input logic req,
      input logic [7:0] data
    );
      p_nonzero: assert property (@(posedge clk) req |-> (data != 8'h00));
      always @(posedge clk) begin
        if (req) $display("PROBE%0d t=%0t data=%0h", ID, $time, data);
      end
    endmodule

    // Bind regular-signal probe directly to `bus.<sig>` and `ifs[0].<sig>` inside `top`!
    bind top sva_if_probe #(.ID(0)) u_p0 (.clk(bus.clk), .req(bus.req), .data(bus.data));
    bind top sva_if_probe #(.ID(1)) u_p1 (.clk(ifs[0].clk), .req(ifs[0].req), .data(ifs[0].data));

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      sig_bus_if bus(clk);
      sig_bus_if ifs[2](clk);

      // Regular signal ports connected to `bus.<sig>` and `ifs[0].<sig>`!
      echo_rtl u_e0(.clk(bus.clk), .req(bus.req), .data(bus.data), .resp(bus.resp));
      echo_rtl u_e1(.clk(ifs[0].clk), .req(ifs[0].req), .data(ifs[0].data), .resp(ifs[0].resp));

      initial begin
        bus.req = 0; bus.data = 8'h00;
        ifs[0].req = 0; ifs[0].data = 8'h00;
        #2;
        bus.req = 1; bus.data = 8'h40;
        ifs[0].req = 1; ifs[0].data = 8'h70;
        #5;  // t=7 (after posedge at t=5)
        $display("RESP bus=%0h ifs0=%0h", bus.resp, ifs[0].resp);
        bus.req = 0; ifs[0].req = 0;
        #5;
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_passed, 2u);
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_NE(res->stdout_text.find("PROBE0 t=5 data=40"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("PROBE1 t=5 data=70"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("RESP bus=41 ifs0=71"), std::string::npos);
}

TEST(SvppClockingBindTest, SparseSlidingWindowClockingHistoryAndRestore) {
  // Build a SimDesign directly in C++ with 10,000+ signals and 1 positive-skew
  // SimClockingBlock input (max_skew = 10) to verify O(K) sparse tracking,
  // sliding-window pruning, steady-state lookback, and snapshot rewind cleanup.
  svpp::ir::SimDesign design;
  svpp::ir::SimScope root;
  root.id = svpp::ScopeId(0);
  root.name = "top";
  root.full_path = "top";

  constexpr uint32_t kNoiseSignals = 10'000u;
  constexpr uint32_t kTotalSignals = 3u + kNoiseSignals;
  design.signals.reserve(kTotalSignals);
  root.signals.reserve(kTotalSignals);

  auto add_sig = [&](std::string name, uint32_t width, uint64_t init) -> svpp::SignalId {
    const svpp::SignalId id(static_cast<uint32_t>(design.signals.size()));
    svpp::ir::SimSignal sig;
    sig.id = id;
    sig.scope = root.id;
    sig.name = std::move(name);
    sig.full_path = "top." + sig.name;
    sig.width = width;
    sig.four_state = true;
    sig.init_val = svpp::Logic4::FromU64(width, init, false);
    design.signals.push_back(std::move(sig));
    design.InsertSignalPath(id);
    root.signals.push_back(id);
    return id;
  };

  const svpp::SignalId clk_sig = add_sig("clk", 1u, 0u);
  const svpp::SignalId skew_sig = add_sig("skew_in", 32u, 0u);
  const svpp::SignalId sampled_out = add_sig("sampled_out", 32u, 0u);
  for (uint32_t i = 0; i < kNoiseSignals; ++i) {
    (void)add_sig("noise_" + std::to_string(i), 8u, 0u);
  }
  design.scopes.push_back(std::move(root));
  design.InsertScopePath(svpp::ScopeId(0));

  svpp::ir::SimClockingBlock cb;
  cb.name = "cb";
  cb.owner_scope = svpp::ScopeId(0);
  cb.clock_sig = clk_sig;
  cb.clock_edge = svpp::ir::IrEdge::kPosedge;
  cb.input_skew = 0u;
  cb.signals.emplace("skew_in", skew_sig);
  cb.input_skews.emplace("skew_in", 10u);
  design.clockings.push_back(std::move(cb));

  // Process 0: on every posedge clk, capture cb.skew_in into sampled_out.
  {
    svpp::ir::SimProcess p;
    p.id = svpp::ProcessId(0);
    p.scope = svpp::ScopeId(0);
    p.kind = svpp::ir::SimProcessKind::kAlways;

    auto read_cb = std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
        .node =
            svpp::ir::ObjFieldReadIrExpr{
                .obj_expr = std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
                    .node = svpp::ir::ScopeHandleIrExpr{.interface_scope = svpp::ScopeId(0)},
                }),
                .field_name = "skew_in",
                .preponed_sample = true,
                .input_skew = 10u,
                .clocking_name = "cb",
            },
    });
    auto assign_stmt = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{
        .node =
            svpp::ir::AssignIrStmt{
                .non_blocking = false,
                .lhs =
                    svpp::ir::IrLvalue{
                        .target = svpp::ir::SignalLval{.signal = sampled_out},
                        .width = 32u,
                    },
                .rhs = std::move(read_cb),
            },
    });
    svpp::ir::EventWaitIrStmt ew;
    ew.events.push_back(
        svpp::ir::Sensitivity{.signal = clk_sig, .edge = svpp::ir::IrEdge::kPosedge});
    ew.body = std::move(assign_stmt);
    p.body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = std::move(ew)});
    design.processes.push_back(std::move(p));
  }

  // Process 1: keep time wheel active with a 1-tick heartbeat up to t = 220.
  {
    svpp::ir::SimProcess p;
    p.id = svpp::ProcessId(1);
    p.scope = svpp::ScopeId(0);
    p.kind = svpp::ir::SimProcessKind::kInitial;
    svpp::ir::BlockIrStmt blk;
    for (int t = 1; t <= 220; ++t) {
      blk.stmts.push_back(std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{
          .node =
              svpp::ir::DelayIrStmt{
                  .delay = std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
                      .node = svpp::ir::ConstExpr{.value = svpp::Logic4::FromU64(32u, 1u, false)},
                  }),
                  .body = std::make_unique<svpp::ir::IrStmt>(
                      svpp::ir::IrStmt{.node = svpp::ir::NopStmt{}}),
              },
      }));
    }
    p.body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = std::move(blk)});
    design.processes.push_back(std::move(p));
  }

  Kernel kernel(design);
  ASSERT_TRUE(kernel.RunUntil(0u).has_value());
  {
    const auto hs = kernel.HistoryStats();
    EXPECT_TRUE(hs.track_clocking_history);
    EXPECT_EQ(hs.tracked_clocking_signals, 1u);
    EXPECT_EQ(hs.total_clocking_history_entries, 1u);
  }

  std::optional<svpp::sim::KernelSnapshot> snap_60;
  for (uint64_t t = 1u; t <= 200u; ++t) {
    // Toggle skew_in on t=1..150, then hold steady at 150 on t=151..200.
    if (t <= 150u) {
      ASSERT_TRUE(
          kernel.ExternalDeposit(skew_sig, svpp::Logic4::FromU64(32u, t, false)).has_value());
    }
    // Toggle all 10,000 noise signals on a subset of timestamps to exercise full-width churn.
    if (t % 20u == 0u) {
      const svpp::Logic4 nv = svpp::Logic4::FromU64(8u, t & 0xFFu, false);
      for (uint32_t i = 0; i < kNoiseSignals; ++i) {
        ASSERT_TRUE(kernel.ExternalDeposit(svpp::SignalId(3u + i), nv).has_value());
      }
    }
    if (t == 50u || t == 190u) {
      ASSERT_TRUE(
          kernel.ExternalDeposit(clk_sig, svpp::Logic4::FromU64(1u, 1u, false)).has_value());
    } else if (t == 51u || t == 191u) {
      ASSERT_TRUE(
          kernel.ExternalDeposit(clk_sig, svpp::Logic4::FromU64(1u, 0u, false)).has_value());
    }
    ASSERT_TRUE(kernel.RunUntil(t).has_value());

    const auto hs = kernel.HistoryStats();
    EXPECT_EQ(hs.tracked_clocking_signals, 1u);
    // Sliding window keeps at most max_skew + 2 entries (never grows linearly with t!).
    EXPECT_LE(hs.max_clocking_history_entries, 12u) << "at t=" << t;

    if (t == 50u) {
      // Sampled at t=50 with input #10 -> value at t=40 (40).
      const auto out_v = kernel.State().ReadEffective(sampled_out);
      ASSERT_TRUE(out_v.has_value());
      EXPECT_EQ(out_v->ToU64().value_or(0u), 40u);
    } else if (t == 60u) {
      snap_60 = kernel.CaptureSnapshot();
    } else if (t == 190u) {
      // After 40 quiet timestamps (t=151..190), steady-state lookback must still return 150!
      const auto out_v = kernel.State().ReadEffective(sampled_out);
      ASSERT_TRUE(out_v.has_value());
      EXPECT_EQ(out_v->ToU64().value_or(0u), 150u);
      EXPECT_EQ(hs.max_clocking_history_entries, 1u);
    }
  }

  // Rewind to t=60: stale future entries (t > 60) must be dropped cleanly and re-seeded at t=60.
  ASSERT_TRUE(snap_60.has_value());
  kernel.RestoreSnapshot(*snap_60);
  {
    const auto hs = kernel.HistoryStats();
    EXPECT_EQ(hs.tracked_clocking_signals, 1u);
    EXPECT_EQ(hs.total_clocking_history_entries, 1u);
  }
  // Overwrite skew_in at t=60 with 777, then pulse clk at t=70 -> must sample 777 (not stale 60!).
  ASSERT_TRUE(
      kernel.ExternalDeposit(skew_sig, svpp::Logic4::FromU64(32u, 777u, false)).has_value());
  ASSERT_TRUE(kernel.RunUntil(60u).has_value());
  ASSERT_TRUE(kernel.RunUntil(69u).has_value());
  ASSERT_TRUE(kernel.ExternalDeposit(clk_sig, svpp::Logic4::FromU64(1u, 1u, false)).has_value());
  ASSERT_TRUE(kernel.RunUntil(70u).has_value());
  const auto rewind_out = kernel.State().ReadEffective(sampled_out);
  ASSERT_TRUE(rewind_out.has_value());
  EXPECT_EQ(rewind_out->ToU64().value_or(0u), 777u);
}

TEST(SvppClockingBindTest, HierarchicalInterfaceArrayAndGenerateBlockVifAndClocking) {
  constexpr std::string_view kSv = R"sv(
    interface lane_if(input logic clk);
      logic [7:0] tx;
      logic [7:0] rx;
      clocking cb @(posedge clk);
        default input #1step output #0;
        input rx;
        output tx;
      endclocking
      modport master(input clk, output tx, input rx, clocking cb);
    endinterface

    class LaneAgent;
      virtual lane_if vif;
      function new(virtual lane_if v);
        this.vif = v;
      endfunction
      task drive_and_read(input logic [7:0] val, output logic [7:0] obs);
        @(vif.cb);
        obs = vif.cb.rx;
        vif.cb.tx <= val;
      endtask
    endclass

    module sub_wrap(input logic clk);
      lane_if if_arr[2](clk);
      for (genvar g = 0; g < 2; g++) begin : sgen
        lane_if if_inst(clk);
      end
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      sub_wrap u_sub(clk);
      for (genvar g = 0; g < 2; g++) begin : gen
        lane_if if_inst(clk);
      end

      initial begin
        virtual lane_if v;
        virtual lane_if.master vm;
        LaneAgent ag_sub, ag_gen;
        logic [7:0] obs0, obs1;

        for (int i = 0; i < 2; i++) begin
          v = u_sub.if_arr[i];
          if (v == null) $display("ERR_SUB_NULL_%0d", i);
          u_sub.if_arr[i].rx = 8'h10 + i[7:0];

          v = gen[i].if_inst;
          if (v == null) $display("ERR_GEN_NULL_%0d", i);
          gen[i].if_inst.rx = 8'h20 + i[7:0];

          v = u_sub.sgen[i].if_inst;
          if (v == null) $display("ERR_SGEN_NULL_%0d", i);
          u_sub.sgen[i].if_inst.rx = 8'h30 + i[7:0];
        end

        vm = u_sub.if_arr[1].master;
        $display("NN vm=%0b rx=%0h,%0h,%0h,%0h",
                 (vm != null),
                 u_sub.if_arr[0].rx, u_sub.if_arr[1].rx,
                 gen[0].if_inst.rx, u_sub.sgen[1].if_inst.rx);

        // Dynamic clocking block drives & reads on hierarchical interface array and generate block.
        for (int i = 0; i < 2; i++) begin
          @(u_sub.if_arr[i].cb);
          u_sub.if_arr[i].cb.tx <= 8'hA0 + i[7:0];
          gen[i].if_inst.cb.tx <= 8'hB0 + i[7:0];
          #1;
          $display("CB%0d sub_tx=%0h sub_rx=%0h gen_tx=%0h gen_rx=%0h",
                   i, u_sub.if_arr[i].tx, u_sub.if_arr[i].cb.rx,
                   gen[i].if_inst.tx, gen[i].if_inst.cb.rx);
        end

        // Class handle vif bound to hierarchical interface-array and generate-block elements.
        ag_sub = new(u_sub.if_arr[1]);
        ag_gen = new(gen[1].if_inst);
        ag_sub.drive_and_read(8'hC5, obs0);
        ag_gen.drive_and_read(8'hD6, obs1);
        #1;
        $display("AG sub_obs=%0h sub_tx=%0h gen_obs=%0h gen_tx=%0h",
                 obs0, u_sub.if_arr[1].tx, obs1, gen[1].if_inst.tx);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 200);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "NN vm=1 rx=10,11,20,31\n"
            "CB0 sub_tx=a0 sub_rx=10 gen_tx=b0 gen_rx=20\n"
            "CB1 sub_tx=a1 sub_rx=11 gen_tx=b1 gen_rx=21\n"
            "AG sub_obs=11 sub_tx=c5 gen_obs=21 gen_tx=d6\n");
}

TEST(SvppClockingBindTest, HierarchicalInterfaceArrayAndGenerateUvmConfigDb) {
  constexpr std::string_view kSv = R"sv(
    import uvm_pkg::*;

    interface cfg_if(input logic clk);
      logic [7:0] data;
      clocking cb @(posedge clk);
        default input #1step output #0;
        input data;
        output data;
      endclocking
    endinterface

    module sub_mod(input logic clk);
      cfg_if if_arr[2](clk);
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      sub_mod u_sub(clk);
      for (genvar g = 0; g < 2; g++) begin : gen
        cfg_if if_inst(clk);
      end

      initial begin
        virtual cfg_if v_sub[2];
        virtual cfg_if v_gen[2];
        bit ok_sub[2];
        bit ok_gen[2];

        for (int i = 0; i < 2; i++) begin
          uvm_config_db #(virtual cfg_if)::set(null, "*", $sformatf("sub_%0d", i), u_sub.if_arr[i]);
          uvm_config_db #(virtual cfg_if)::set(null, "*", $sformatf("gen_%0d", i), gen[i].if_inst);
        end
        for (int i = 0; i < 2; i++) begin
          ok_sub[i] = uvm_config_db #(virtual cfg_if)::get(null, "*", $sformatf("sub_%0d", i), v_sub[i]);
          ok_gen[i] = uvm_config_db #(virtual cfg_if)::get(null, "*", $sformatf("gen_%0d", i), v_gen[i]);
          $display("GET%0d ok=%0b,%0b nn=%0b,%0b",
                   i, ok_sub[i], ok_gen[i], (v_sub[i] != null), (v_gen[i] != null));
        end

        @(v_sub[1].cb);
        v_sub[1].cb.data <= 8'h5A;
        v_gen[0].cb.data <= 8'hA5;
        #1;
        $display("VALS sub1=%0h gen0=%0h", u_sub.if_arr[1].data, gen[0].if_inst.data);
        $finish;
      end
    endmodule
  )sv";

  const std::filesystem::path uvm_pkg_path =
      std::filesystem::path(SVPP_SHARE_DIR) / "uvm" / "uvm_pkg.sv";
  const std::filesystem::path tmp_sv =
      std::filesystem::temp_directory_path() / "svpp_hier_ifarr_uvm_test.sv";
  {
    std::ofstream ofs(tmp_sv);
    ASSERT_TRUE(ofs.good());
    ofs << kSv;
  }

  CompileOptions copts;
  copts.features.enable_crv = true;
  copts.include_dirs.push_back(std::filesystem::path(SVPP_SHARE_DIR) / "uvm");
  copts.defines.emplace("UVM_HDL_NO_DPI", "1");
  copts.defines.emplace("UVM_REGEX_NO_DPI", "1");
  auto design = CompileFiles({uvm_pkg_path, tmp_sv}, copts);
  std::error_code ec;
  std::filesystem::remove(tmp_sv, ec);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  RunOptions ropts;
  ropts.max_time = 200;
  ropts.plusargs.push_back("UVM_NO_RELNOTES");
  Kernel kernel(*design, ropts);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "GET0 ok=1,1 nn=1,1\n"
            "GET1 ok=1,1 nn=1,1\n"
            "VALS sub1=5a gen0=a5\n");

  // Negative check: mismatched parameterized hierarchical interface-array element is rejected.
  constexpr std::string_view kBadHierParamVif = R"sv(
    interface p_if #(parameter int W = 8) (input logic clk);
      logic [W-1:0] data;
    endinterface
    module sub_p(input logic clk);
      p_if #(.W(16)) if_arr[2](clk);
    endmodule
    module top;
      logic clk = 0;
      sub_p u_sub(clk);
      virtual p_if #(.W(32)) v32;
      initial v32 = u_sub.if_arr[1];
    endmodule
  )sv";
  const auto bad = CompileString("bad_hier_param_vif.sv", std::string(kBadHierParamVif));
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().message.find("incompatible parameterized virtual interface"),
            std::string::npos);
}

TEST(SvppClockingBindTest, HierarchicalXmrInterfacePortBindingAndModport) {
  constexpr std::string_view kSv = R"sv(
    interface xmr_bus_if(input logic clk);
      logic [7:0] data;
      logic [7:0] resp;
      modport master(input clk, output data, input resp);
      modport slave(input clk, input data, output resp);
    endinterface

    module wrap_mod(input logic clk, xmr_bus_if u_if_port);
      xmr_bus_if if_arr[2](clk);
    endmodule

    module bus_responder(xmr_bus_if.slave bus);
      always_ff @(posedge bus.clk) begin
        bus.resp <= bus.data + 8'd5;
      end
    endmodule

    module bus_responder_untyped(xmr_bus_if bus);
      always_ff @(posedge bus.clk) begin
        bus.resp <= bus.data + 8'd9;
      end
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      xmr_bus_if root_if(clk);
      wrap_mod u_wrap(.clk(clk), .u_if_port(root_if));
      bus_responder u_sub_arr(.bus(u_wrap.if_arr[1]));
      bus_responder u_sub_port(.bus(u_wrap.u_if_port));
      bus_responder_untyped u_sub_mp(.bus(u_wrap.if_arr[0].slave));

      initial begin
        u_wrap.if_arr[0].data = 8'h10;
        u_wrap.if_arr[1].data = 8'h20;
        u_wrap.u_if_port.data = 8'h30;
        #7;
        $display("XMR_PORT arr0=%0h arr1=%0h root=%0h port=%0h",
                 u_wrap.if_arr[0].resp, u_wrap.if_arr[1].resp,
                 root_if.resp, u_wrap.u_if_port.resp);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "XMR_PORT arr0=19 arr1=25 root=35 port=35\n");

  // Negative check: driving a modport input through a hierarchically bound interface port fails.
  constexpr std::string_view kBadXmrModport = R"sv(
    interface xmr_mp_if(input logic clk);
      logic [7:0] data;
      modport slave(input clk, input data);
    endinterface
    module wrap_mp(input logic clk);
      xmr_mp_if if_arr[2](clk);
    endmodule
    module bad_drv(xmr_mp_if bus);
      always_ff @(posedge bus.clk) bus.data <= 8'hFF;
    endmodule
    module top;
      logic clk = 0;
      wrap_mp u_wrap(.clk(clk));
      bad_drv u_bad(.bus(u_wrap.if_arr[1].slave));
    endmodule
  )sv";
  const auto bad = CompileString("bad_xmr_modport.sv", std::string(kBadXmrModport));
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().message.find("illegal drive of modport input signal"), std::string::npos);
}

TEST(SvppClockingBindTest, VirtualInterfaceNestedSubInterfaceClockingAndWideSignal) {
  constexpr std::string_view kSv = R"sv(
    interface inner_if(input logic clk);
      logic [95:0] wide;
      logic [7:0] tx;
      logic [7:0] rx;
      clocking cb @(posedge clk);
        default input #1step output #0;
        input rx;
        output tx;
      endclocking
    endinterface

    interface outer_if(input logic clk);
      inner_if sub_if(clk);
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      outer_if u_outer(clk);

      initial begin
        virtual outer_if vif;
        vif = u_outer;
        vif.sub_if.wide = 96'hDEAD_BEEF_CAFE_BABE_1234_5678;
        u_outer.sub_if.rx = 8'h42;
        @(vif.sub_if.cb);
        vif.sub_if.cb.tx <= 8'h9A;
        #1;
        $display("SUBIF wide=%024h rx=%0h tx=%0h",
                 u_outer.sub_if.wide, vif.sub_if.cb.rx, u_outer.sub_if.tx);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SUBIF wide=deadbeefcafebabe12345678 rx=42 tx=9a\n");
}

TEST(SvppClockingBindTest, DeferredHierarchicalXmrInterfacePortForwardOrder) {
  constexpr std::string_view kSv = R"sv(
    interface fwd_bus_if(input logic clk);
      logic [7:0] data;
      logic [7:0] resp;
      modport slave(input clk, input data, output resp);
    endinterface

    module bus_responder(fwd_bus_if.slave bus);
      always_ff @(posedge bus.clk) begin
        bus.resp <= bus.data + 8'd5;
      end
    endmodule

    module mid_fwd(fwd_bus_if bus);
    endmodule

    module wrap_mod(input logic clk, fwd_bus_if u_if_port);
      fwd_bus_if if_arr[2](clk);
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      fwd_bus_if root_if(clk);
      // Consumers declared BEFORE `u_mid` and `u_wrap` to exercise deferred fixed-point binding!
      bus_responder u_sub_arr(.bus(u_wrap.if_arr[1]));
      bus_responder u_sub_port(.bus(u_wrap.u_if_port));
      bus_responder u_sub_chain(.bus(u_mid.bus));
      mid_fwd u_mid(.bus(u_wrap.if_arr[0]));
      wrap_mod u_wrap(.clk(clk), .u_if_port(root_if));

      initial begin
        u_wrap.if_arr[0].data = 8'h10;
        u_wrap.if_arr[1].data = 8'h20;
        root_if.data = 8'h30;
        #7;
        $display("DEFERRED arr0=%0h arr1=%0h root=%0h",
                 u_wrap.if_arr[0].resp, u_wrap.if_arr[1].resp, root_if.resp);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "DEFERRED arr0=15 arr1=25 root=35\n");
}

TEST(SvppClockingBindTest, UpwardInterfacePortModportEnforcementAndForwarding) {
  constexpr std::string_view kBadUpwardDrive = R"sv(
    interface up_if(input logic clk);
      logic [7:0] data;
      logic [7:0] resp;
      modport slave(input clk, input data, output resp);
    endinterface

    module leaf;
      initial begin
        s_port.data = 8'hFF;
      end
    endmodule

    module mid(up_if.slave s_port);
      leaf u_leaf();
    endmodule

    module top;
      logic clk = 0;
      up_if u_if(clk);
      mid u_mid(.s_port(u_if));
    endmodule
  )sv";
  const auto r1 = CompileString("bad_upward_modport.sv", std::string(kBadUpwardDrive));
  ASSERT_FALSE(r1.has_value());
  EXPECT_NE(r1.error().message.find("illegal drive of modport input signal"), std::string::npos);

  constexpr std::string_view kBadUpwardFwd = R"sv(
    interface up_if(input logic clk);
      logic [7:0] data;
      modport slave(input clk, input data);
    endinterface

    module fwd_drv(up_if bus);
      initial begin
        bus.data = 8'hFF;
      end
    endmodule

    module container;
      fwd_drv u_drv(.bus(s_port));
    endmodule

    module mid(up_if.slave s_port);
      container u_cont();
    endmodule

    module top;
      logic clk = 0;
      up_if u_if(clk);
      mid u_mid(.s_port(u_if));
    endmodule
  )sv";
  const auto r2 = CompileString("bad_upward_fwd_modport.sv", std::string(kBadUpwardFwd));
  ASSERT_FALSE(r2.has_value());
  EXPECT_NE(r2.error().message.find("illegal drive of modport input signal"), std::string::npos);
}

TEST(SvppClockingBindTest, HierarchicalShadowingByPkgVarAndLocalparamArray) {
  constexpr std::string_view kSv = R"sv(
    package shadow_pkg;
      class Holder;
        int u_if;
        function new();
          u_if = 42;
        endfunction
      endclass
      Holder top;
      function automatic int read_holder();
        return top.u_if;
      endfunction
    endpackage

    interface sh_if(input logic clk);
      logic [7:0] d;
    endinterface

    module top;
      logic clk = 0;
      sh_if u_if(clk);
      sh_if if_arr[2](clk);

      initial begin
        localparam int if_arr[2] = '{11, 22};
        shadow_pkg::top = new();
        $display("SHADOW pkg=%0d lp=%0d,%0d",
                 shadow_pkg::read_holder(), if_arr[0], if_arr[1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SHADOW pkg=42 lp=11,22\n");
}

TEST(SvppClockingBindTest, ExtremeNegativeIndexInterfaceArrayNoUbOobError) {
  constexpr std::string_view kSv = R"sv(
    interface oob_if(input logic clk);
      logic [7:0] data;
    endinterface

    module sub_oob(input logic clk);
      oob_if if_arr[2](clk);
    endmodule

    module top;
      logic clk = 0;
      sub_oob u_sub(clk);
      virtual oob_if v;
      initial begin
        v = u_sub.if_arr[64'sh8000_0000_0000_0000];
      end
    endmodule
  )sv";

  const auto bad = CompileString("oob_extreme_ifarr.sv", std::string(kSv));
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().message.find("out of range"), std::string::npos);
}

TEST(SvppClockingBindTest, DynamicInterfaceArrayRealAndClassHandleLvalues) {
  constexpr std::string_view kSv = R"sv(
    class RichBox;
      int val;
      function new(int v = 0);
        val = v;
      endfunction
    endclass

    interface rich_if;
      real r;
      RichBox b;
    endinterface

    module sub_rich;
      rich_if if_arr[2]();
    endmodule

    module top;
      sub_rich u_sub();

      initial begin
        for (int i = 0; i < 2; i++) begin
          u_sub.if_arr[i].r = 1.5 + i;
          u_sub.if_arr[i].b = new(10 + i);
        end
        $display("RICH r=%.1f,%.1f b=%0d,%0d",
                 u_sub.if_arr[0].r, u_sub.if_arr[1].r,
                 u_sub.if_arr[0].b.val, u_sub.if_arr[1].b.val);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "RICH r=1.5,2.5 b=10,11\n");
}

TEST(SvppClockingBindTest, ParameterizedClassVirtualInterfaceFieldAssignment) {
  constexpr std::string_view kSv = R"sv(
    interface param_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface

    class ext_drv #(int W = 8);
      virtual param_if #(.W(W)) vif;
      function void set_via_this(virtual param_if #(.W(W)) v);
        this.vif = v;
      endfunction
      function void set_via_bare(virtual param_if #(.W(W)) v);
        vif = v;
      endfunction
      function void drive(logic [W-1:0] v);
        vif.data = v;
      endfunction
    endclass

    module top;
      param_if #(.W(16)) u_if16();
      param_if #(.W(16)) u_if16_b();

      class local_drv #(int W = 8);
        virtual param_if #(.W(W)) vif;
        function void bind_this();
          this.vif = u_if16;
        endfunction
        function void bind_bare();
          vif = u_if16_b;
        endfunction
      endclass

      initial begin
        automatic int W = 4;
        automatic ext_drv #(.W(16)) d1 = new();
        automatic ext_drv #(.W(16)) d2 = new();
        automatic local_drv #(.W(16)) ld = new();
        d1.vif = u_if16;
        d1.drive(16'hBEEF);
        d2.set_via_this(d1.vif);
        d2.drive(16'hCAFE);
        ld.bind_this();
        $display("EXT1=%0h LD1=%0h", u_if16.data, ld.vif.data);
        ld.bind_bare();
        d2.set_via_bare(ld.vif);
        d2.drive(16'h1234);
        $display("EXT2=%0h WLOC=%0d", u_if16_b.data, W);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "EXT1=cafe LD1=cafe\nEXT2=1234 WLOC=4\n");

  // Negative 1: external assignment of mismatched param_if#(.W(8)) to drv#(.W(16))::vif.
  constexpr std::string_view kBadExt = R"sv(
    interface param_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface
    class drv #(int W = 8);
      virtual param_if #(.W(W)) vif;
    endclass
    module top;
      param_if #(.W(8)) u_if8();
      initial begin
        automatic drv #(.W(16)) d = new();
        d.vif = u_if8;
      end
    endmodule
  )sv";
  const auto bad_ext = CompileString("bad_param_cls_vif_ext.sv", std::string(kBadExt));
  ASSERT_FALSE(bad_ext.has_value());
  EXPECT_NE(bad_ext.error().message.find("incompatible parameterized virtual interface"),
            std::string::npos);
  EXPECT_NE(bad_ext.error().message.find("param_if#(.W=16)"), std::string::npos);
  EXPECT_NE(bad_ext.error().message.find("param_if#(.W=8)"), std::string::npos);

  // Negative 2: bare field assignment inside parameterized class method with mismatched width.
  constexpr std::string_view kBadBare = R"sv(
    interface param_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface
    module top;
      param_if #(.W(8)) u_if8();
      class drv #(int W = 8);
        virtual param_if #(.W(W)) vif;
        function void bind_bad();
          vif = u_if8;
        endfunction
      endclass
      initial begin
        automatic drv #(.W(16)) d = new();
        d.bind_bad();
      end
    endmodule
  )sv";
  const auto bad_bare = CompileString("bad_param_cls_vif_bare.sv", std::string(kBadBare));
  ASSERT_FALSE(bad_bare.has_value());
  EXPECT_NE(bad_bare.error().message.find("incompatible parameterized virtual interface"),
            std::string::npos);
  EXPECT_NE(bad_bare.error().message.find("param_if#(.W=16)"), std::string::npos);
  EXPECT_NE(bad_bare.error().message.find("param_if#(.W=8)"), std::string::npos);

  // Negative 3: mismatched vif-to-vif assignment across two parameterized class specializations.
  constexpr std::string_view kBadV2V = R"sv(
    interface param_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface
    class drv #(int W = 8);
      virtual param_if #(.W(W)) vif;
    endclass
    module top;
      initial begin
        automatic drv #(.W(16)) d16 = new();
        automatic drv #(.W(8)) d8 = new();
        d16.vif = d8.vif;
      end
    endmodule
  )sv";
  const auto bad_v2v = CompileString("bad_param_cls_vif_v2v.sv", std::string(kBadV2V));
  ASSERT_FALSE(bad_v2v.has_value());
  EXPECT_NE(bad_v2v.error().message.find("incompatible parameterized virtual interface"),
            std::string::npos);
  EXPECT_NE(bad_v2v.error().message.find("param_if#(.W=16)"), std::string::npos);
  EXPECT_NE(bad_v2v.error().message.find("param_if#(.W=8)"), std::string::npos);
}

TEST(SvppClockingBindTest, ParameterizedClassVifLocalImportIsolation) {
  constexpr std::string_view kSv = R"sv(
    package p_cfg;
      parameter int W = 4;
    endpackage

    interface param_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface

    class drv #(int W = 8);
      virtual param_if #(.W(W)) vif;
    endclass

    module top;
      param_if #(.W(16)) u_if16();
      initial begin
        import p_cfg::*;
        automatic drv #(.W(16)) d = new();
        d.vif = u_if16;
        d.vif.data = 16'hABCD;
        $display("IMP_OK data=%0h pkg_w=%0d", u_if16.data, W);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "IMP_OK data=abcd pkg_w=4\n");

  constexpr std::string_view kBadImp = R"sv(
    package p_cfg;
      parameter int W = 4;
    endpackage

    interface param_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface

    class drv #(int W = 8);
      virtual param_if #(.W(W)) vif;
    endclass

    module top;
      param_if #(.W(4)) u_if4();
      initial begin
        import p_cfg::*;
        automatic drv #(.W(16)) d = new();
        d.vif = u_if4;
      end
    endmodule
  )sv";

  const auto bad = CompileString("bad_param_cls_vif_local_imp.sv", std::string(kBadImp));
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().message.find("incompatible parameterized virtual interface"),
            std::string::npos);
  EXPECT_NE(bad.error().message.find("param_if#(.W=16)"), std::string::npos);
  EXPECT_NE(bad.error().message.find("param_if#(.W=4)"), std::string::npos);
}

TEST(SvppClockingBindTest, ParameterizedClassVifDerivedShadowing) {
  constexpr std::string_view kSv = R"sv(
    interface param_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface

    class base_drv;
      virtual param_if #(.W(16)) vif;
    endclass

    class derived_drv extends base_drv;
      typedef virtual param_if #(.W(8)) vif_t;
      vif_t vif;
    endclass

    module top;
      param_if #(.W(8)) u_if8();
      initial begin
        automatic derived_drv d = new();
        d.vif = u_if8;
        d.vif.data = 8'h5A;
        $display("SHAD_OK data=%0h", u_if8.data);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SHAD_OK data=5a\n");

  constexpr std::string_view kBadShadow = R"sv(
    interface param_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface

    class base_drv;
      virtual param_if #(.W(16)) vif;
    endclass

    class derived_drv extends base_drv;
      typedef virtual param_if #(.W(8)) vif_t;
      vif_t vif;
    endclass

    module top;
      param_if #(.W(16)) u_if16();
      initial begin
        automatic derived_drv d = new();
        d.vif = u_if16;
      end
    endmodule
  )sv";

  const auto bad = CompileString("bad_param_cls_vif_derived_shadow.sv", std::string(kBadShadow));
  ASSERT_FALSE(bad.has_value());
  EXPECT_NE(bad.error().message.find("incompatible parameterized virtual interface"),
            std::string::npos);
  EXPECT_NE(bad.error().message.find("param_if#(.W=8)"), std::string::npos);
  EXPECT_NE(bad.error().message.find("param_if#(.W=16)"), std::string::npos);
}

// Regression S-18: Fixed 1D/2D, queue, dynamic, associative, and class-field arrays of virtual
// interfaces (signal R/W, clocking block drive/sample, foreach, and dimension validation).
TEST(SvppClockingBindTest, VirtualInterfaceArraysSignalClockingForeachAndDimCheck) {
  constexpr std::string_view kSv = R"sv(
    interface vif_arr_if (input logic clk);
      logic [7:0] din = 8'h00;
      logic [7:0] dout = 8'h00;
      clocking cb @(posedge clk);
        default input #1step output #0;
        input din;
        output dout;
      endclocking
    endinterface

    class vif_holder;
      virtual vif_arr_if vifs[2];
    endclass

    module top;
      logic clk = 1'b0;
      always #5 clk = ~clk;

      vif_arr_if u_if0(clk);
      vif_arr_if u_if1(clk);

      virtual vif_arr_if v_fixed[2];
      virtual vif_arr_if v_mat[2][2];
      virtual vif_arr_if v_q[$];
      virtual vif_arr_if v_da[];
      virtual vif_arr_if v_aa[string];

      initial begin
        automatic vif_holder h = new();
        int sum_sig;

        v_fixed[0] = u_if0;
        v_fixed[1] = u_if1;
        v_mat[0][0] = u_if0;
        v_mat[0][1] = u_if1;
        v_mat[1][0] = u_if1;
        v_mat[1][1] = u_if0;
        v_q.push_back(u_if0);
        v_q.push_back(u_if1);
        v_da = new[2];
        v_da[0] = u_if0;
        v_da[1] = u_if1;
        v_aa["a"] = u_if0;
        v_aa["b"] = u_if1;
        h.vifs[0] = u_if0;
        h.vifs[1] = u_if1;

        u_if0.din = 8'h11;
        u_if1.din = 8'h22;

        // Clocking drive through indexed virtual interface array & queue.
        @(v_fixed[0].cb);
        v_fixed[0].cb.dout <= 8'hA1;
        v_q[1].cb.dout <= 8'hB2;
        @(v_fixed[0].cb);
        #1;
        $display("CB_OUT %0h %0h CB_IN %0h %0h",
                 u_if0.dout, u_if1.dout, v_da[0].cb.din, v_aa["b"].cb.din);

        // foreach over 1D fixed, 2D fixed, queue, and associative virtual interface arrays.
        sum_sig = 0;
        foreach (v_fixed[i]) begin
          if (v_fixed[i] != null) sum_sig += v_fixed[i].din;
        end
        foreach (v_q[i]) begin
          sum_sig += v_q[i].dout;
        end
        foreach (v_aa[k]) begin
          sum_sig += v_aa[k].din;
        end
        $display("FOREACH_SUM %0h", sum_sig);

        sum_sig = 0;
        foreach (v_mat[r, c]) begin
          sum_sig += v_mat[r][c].din;
        end
        h.vifs[1].dout = 8'hC3;
        $display("MAT_CLS %0h %0h", sum_sig, u_if1.dout);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSv(kSv, 200);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "CB_OUT a1 b2 CB_IN 11 22\n"
            "FOREACH_SUM 1b9\n"
            "MAT_CLS 66 c3\n");

  // Negative check: 1D `virtual vif_arr_if v_fixed[2]` MUST reject 2D `foreach (v_fixed[i, j])`.
  constexpr std::string_view kBadForeach = R"sv(
    interface vif_1d_if;
      logic x;
    endinterface
    module top;
      virtual vif_1d_if vifs[2];
      initial begin
        foreach (vifs[i, j]) begin
          if (vifs[i] != null) $display("%0d", j);
        end
      end
    endmodule
  )sv";
  const auto bad_fe = CompileString("bad_vif_foreach_2d.sv", std::string(kBadForeach));
  ASSERT_FALSE(bad_fe.has_value());
}

// Regression S-18: `virtual interface` containers and struct fields store `ScopeId` values, NOT
// `HvlHeap` handles — GC MUST NOT falsely retain unreachable objects whose ObjectId matches a
// bound interface ScopeId.
TEST(SvppClockingBindTest, VirtualInterfaceArraysAndStructExcludedFromGc) {
  constexpr std::string_view kSv = R"sv(
    interface gc_vif_if;
      logic [7:0] d;
    endinterface

    class temp_obj;
      int id;
      function new(int x);
        id = x;
      endfunction
    endclass

    module top;
      gc_vif_if u0();
      gc_vif_if u1();
      gc_vif_if u2();
      gc_vif_if u3();

      typedef struct {
        virtual gc_vif_if vif;
        int tag;
      } vif_only_s_t;

      virtual gc_vif_if v_fixed[4];
      virtual gc_vif_if v_q[$];
      virtual gc_vif_if v_da[];
      virtual gc_vif_if v_aa[int];
      vif_only_s_t vs;

      initial begin
        v_fixed[0] = u0;
        v_fixed[1] = u1;
        v_fixed[2] = u2;
        v_fixed[3] = u3;
        v_q.push_back(u0);
        v_q.push_back(u1);
        v_q.push_back(u2);
        v_q.push_back(u3);
        v_da = new[4];
        v_da[0] = u0;
        v_da[1] = u1;
        v_da[2] = u2;
        v_da[3] = u3;
        v_aa[0] = u0;
        v_aa[1] = u1;
        v_aa[2] = u2;
        v_aa[3] = u3;
        vs.vif = u2;

        // Allocate 8 short-lived objects whose ObjectIds (1..8) overlap the ScopeIds (1..5).
        for (int i = 0; i < 8; i++) begin
          automatic temp_obj t = new(i);
          if (t.id < 0) $display("NO");
        end
        $display("DONE");
      end
    endmodule
  )sv";

  auto design = CompileString("vif_gc_exclude.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  RunOptions opts;
  opts.max_time = 100;
  opts.hvl_gc_threshold = 0u;  // Run explicit CollectGarbage() after simulation.
  Kernel kernel(*design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "DONE\n");

  const auto stats = kernel.CollectGarbage();
  EXPECT_EQ(stats.live_objects, 0u);
  EXPECT_EQ(stats.reclaimed_objects, 8u);
}

// Regression S-18 (Items #2 & #6): Class-field virtual interface foreach dimension checks and
// package-qualified 2D parameterized virtual interface assignment validation.
TEST(SvppClockingBindTest, VirtualInterfaceClassFieldForeachAndPkg2dValidation) {
  constexpr std::string_view kBadClassArrForeach = R"sv(
    interface vif_cls_if;
      logic x;
    endinterface
    class holder;
      virtual vif_cls_if vifs[2];
    endclass
    module top;
      initial begin
        automatic holder h = new();
        foreach (h.vifs[i, j]) begin
          if (h.vifs[i] != null) $display("%0d", j);
        end
      end
    endmodule
  )sv";
  const auto r1 = CompileString("bad_cls_vif_arr_fe.sv", std::string(kBadClassArrForeach));
  ASSERT_FALSE(r1.has_value());

  constexpr std::string_view kBadClassScalarForeach = R"sv(
    interface vif_cls_if2;
      logic x;
    endinterface
    class holder2;
      virtual vif_cls_if2 vif;
    endclass
    module top;
      initial begin
        automatic holder2 h = new();
        foreach (h.vif[i]) begin
          $display("%0d", i);
        end
      end
    endmodule
  )sv";
  const auto r2 = CompileString("bad_cls_vif_scalar_fe.sv", std::string(kBadClassScalarForeach));
  ASSERT_FALSE(r2.has_value());

  constexpr std::string_view kBadPkg2dParamVif = R"sv(
    interface param_vif2d_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface
    package pkg_vif2d;
      virtual param_vif2d_if #(8) v_mat[2][2];
    endpackage
    module top;
      param_vif2d_if #(16) u16();
      initial begin
        pkg_vif2d::v_mat[0][0] = u16;
      end
    endmodule
  )sv";
  const auto r3 = CompileString("bad_pkg_2d_param_vif.sv", std::string(kBadPkg2dParamVif));
  ASSERT_FALSE(r3.has_value());
  EXPECT_NE(r3.error().message.find("param_vif2d_if#(.W=8)"), std::string::npos);

  // Item #4a: Whole-array copy of shadowing `virtual param_if #(16) v[2], w[2]` when
  // `pkg_v::{v, w}` (`#(8)`) is imported MUST resolve the module's `#(16)` arrays.
  constexpr std::string_view kShadowVifWholeArray = R"sv(
    interface param_vif_sh_if #(parameter int W = 8);
      logic [W-1:0] data;
    endinterface
    package pkg_vif_sh;
      virtual param_vif_sh_if #(8) v[2];
      virtual param_vif_sh_if #(8) w[2];
    endpackage
    module top;
      import pkg_vif_sh::*;
      param_vif_sh_if #(16) u16();
      virtual param_vif_sh_if #(16) v[2];
      virtual param_vif_sh_if #(16) w[2];
      initial begin
        u16.data = 16'h1234;
        w[0] = u16;
        v = w;
        $display("SH_VIF %0h", v[0].data);
      end
    endmodule
  )sv";
  const auto r4 = RunSv(kShadowVifWholeArray, 100);
  ASSERT_TRUE(r4.has_value()) << r4.error().Format();
  EXPECT_EQ(r4->stdout_text, "SH_VIF 1234\n");
}

// Regression S-18 (Items #3, #4, #5): GC safety for static vif struct, collection-literal vif
// struct queue, dynamic vif queue inside struct, class 2D fixed vif array, 2D vif queue, and
// 2D dynamic array of class handles.
TEST(SvppClockingBindTest, VirtualInterfaceNestedAndStructContainersGcSafety) {
  constexpr std::string_view kVifGcSv = R"sv(
    interface gc_vif2_if;
      logic [7:0] d;
    endinterface

    class temp_obj;
      int id;
      function new(int x);
        id = x;
      endfunction
    endclass

    class vif_mat_holder;
      virtual gc_vif2_if v_mat[2][2];
    endclass

    module top;
      gc_vif2_if u0();
      gc_vif2_if u1();
      gc_vif2_if u2();
      gc_vif2_if u3();

      typedef struct {
        virtual gc_vif2_if vif;
        int tag;
      } vif_only_s_t;

      typedef struct {
        virtual gc_vif2_if v_q[$];
        int tag;
      } vif_q_s_t;

      vif_only_s_t s_q[$];
      virtual gc_vif2_if v_qq[$][$];
      virtual gc_vif2_if v_aa_q[int][$];
      vif_mat_holder h_root;

      initial begin
        static vif_only_s_t vs_static;

        vs_static.vif = u0;
        vs_static.tag = 1;
        s_q = '{ '{u2, 1} };
        v_qq = '{ '{u0, u1} };
        v_aa_q[0].push_back(u0);
        v_aa_q[0].push_back(u1);

        h_root = new();
        h_root.v_mat[0][0] = u0;
        h_root.v_mat[0][1] = u1;
        h_root.v_mat[1][0] = u2;
        h_root.v_mat[1][1] = u3;

        for (int i = 0; i < 8; i++) begin
          automatic temp_obj dead = new(i);
          if (dead.id < 0) $display("NO");
        end
        $display("QS %0d %0d", v_qq[0].size(), v_aa_q[0].size());
      end
    endmodule
  )sv";

  auto d1 = CompileString("vif_nested_gc.sv", std::string(kVifGcSv));
  ASSERT_TRUE(d1.has_value()) << d1.error().Format();
  {
    RunOptions opts;
    opts.max_time = 100;
    opts.hvl_gc_threshold = 0u;
    Kernel k(*d1, opts);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stdout_text, "QS 2 2\n");
    const auto stats = k.CollectGarbage();
    EXPECT_EQ(stats.live_objects, 1u);       // Only `h_root` is live.
    EXPECT_EQ(stats.reclaimed_objects, 8u);  // All 8 `temp_obj`s reclaimed; 0 ScopeId leaks.
  }

  // Item #4: Struct holding a dynamic `virtual interface` queue MUST keep the queue alive across
  // active GC cycles while NOT tracing the `ScopeId` elements inside that queue as heap objects.
  constexpr std::string_view kStructVifQueueGcSv = R"sv(
    interface gc_vif3_if;
      logic [7:0] d;
    endinterface
    class temp_obj;
      int id;
      function new(int x);
        id = x;
      endfunction
    endclass
    module top;
      gc_vif3_if u0();
      gc_vif3_if u1();
      gc_vif3_if u2();
      gc_vif3_if u3();
      typedef struct {
        virtual gc_vif3_if v_q[$];
        int tag;
      } vif_q_s_t;
      vif_q_s_t qs;
      temp_obj anchor;

      initial begin
        virtual gc_vif3_if tmp_q[$];
        anchor = new(1);  // ObjectId 1 (same numeric ID as queue #1).
        tmp_q.push_back(u0);
        tmp_q.push_back(u1);
        tmp_q.push_back(u2);
        tmp_q.push_back(u3);
        qs.v_q = tmp_q;
        qs.tag = 7;
        tmp_q = '{};  // Detach `tmp_q` to a fresh empty queue so only `qs.v_q` holds queue #1.
        for (int i = 0; i < 8; i++) begin
          automatic temp_obj dead = new(i + 10);
          if (dead.id < 0) $display("NO");
        end
        $display("SVQ %0d", qs.v_q.size());
      end
    endmodule
  )sv";
  auto d1b = CompileString("struct_vif_q_gc.sv", std::string(kStructVifQueueGcSv));
  ASSERT_TRUE(d1b.has_value()) << d1b.error().Format();
  {
    RunOptions opts;
    opts.max_time = 100;
    opts.hvl_gc_threshold = 2u;  // Active mid-simulation GC cycles.
    Kernel k(*d1b, opts);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stdout_text, "SVQ 4\n");
    const auto stats = k.CollectGarbage();
    EXPECT_EQ(stats.live_objects, 1u);  // Only `anchor` is live; u0..u3 ScopeIds not traced.
  }

  // Verify 2D dynamic array of class handles (`da[0] = new[2]`) keeps live elements alive under GC.
  constexpr std::string_view kClsDyn2dSv = R"sv(
    class item_o;
      int v;
      function new(int x);
        v = x;
      endfunction
    endclass
    module top;
      item_o da[][];
      initial begin
        da = new[2];
        da[0] = new[2];
        da[0][0] = new(77);
        da[0][1] = new(88);
        for (int i = 0; i < 16; i++) begin
          automatic item_o dead = new(i + 1000);
          if (dead.v < 0) $display("NO");
        end
        $display("DA2D %0d %0d", da[0][0].v, da[0][1].v);
      end
    endmodule
  )sv";
  auto d2 = CompileString("cls_dyn2d_gc.sv", std::string(kClsDyn2dSv));
  ASSERT_TRUE(d2.has_value()) << d2.error().Format();
  RunOptions opts2;
  opts2.max_time = 100;
  opts2.hvl_gc_threshold = 2u;
  Kernel k2(*d2, opts2);
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text, "DA2D 77 88\n");

  // Items #1, #2, #3:
  //   - Unqualified class-field `da[0] = new[2]` and 3D module `da3[0][0] = new[2]` under active GC
  //   - 3D lazily allocated containers: module/local `int q3[int][$][$]`, `int aa_q[int][int][$]`,
  //     and `item_o cls_aa_q[int][int][$]` under active GC
  //   - Active automatic local `virtual if v_qq[$][$]` mid-simulation GC reclamation (no pinning)
  constexpr std::string_view kDeepDynAndLazyGcSv = R"sv(
    class item_o;
      int v;
      function new(int x);
        v = x;
      endfunction
    endclass

    class da_owner;
      item_o da[][];
      function void init();
        da = new[2];
        da[0] = new[2];
        da[0][0] = new(31);
        da[0][1] = new(32);
      endfunction
    endclass

    module top;
      da_owner ow;
      item_o da3[][][];
      int q3_mod[int][$][$];
      int aa_q[int][int][$];
      item_o cls_aa_q[int][int][$];

      initial begin
        automatic int q3_loc[int][$][$];
        automatic int iq1[$];
        automatic int iq2[$];
        automatic item_o tmp;

        ow = new();
        ow.init();

        da3 = new[1];
        da3[0] = new[1];
        da3[0][0] = new[2];
        da3[0][0][0] = new(51);
        da3[0][0][1] = new(52);

        iq1 = '{41};
        q3_mod[0].push_back(iq1);
        iq1 = '{};

        iq2 = '{42};
        q3_loc[0].push_back(iq2);
        iq2 = '{};

        aa_q[0][1] = '{43};

        tmp = new(77);
        cls_aa_q[0][1].push_back(tmp);
        tmp = null;

        for (int i = 0; i < 20; i++) begin
          automatic item_o dead = new(i + 2000);
          if (dead.v < 0) $display("NO");
        end

        $display("DEEP %0d %0d %0d %0d %0d %0d %0d %0d",
                 ow.da[0][0].v, ow.da[0][1].v, da3[0][0][0].v, da3[0][0][1].v,
                 q3_mod[0][0][0], q3_loc[0][0][0], aa_q[0][1][0], cls_aa_q[0][1][0].v);
      end
    endmodule
  )sv";
  auto d3 = CompileString("deep_dyn_lazy_gc.sv", std::string(kDeepDynAndLazyGcSv));
  ASSERT_TRUE(d3.has_value()) << d3.error().Format();
  {
    RunOptions opts3;
    opts3.max_time = 100;
    opts3.hvl_gc_threshold = 2u;
    Kernel k3(*d3, opts3);
    auto r3 = k3.Run();
    ASSERT_TRUE(r3.has_value()) << r3.error().Format();
    EXPECT_EQ(r3->stdout_text, "DEEP 31 32 51 52 41 42 43 77\n");
  }

  // Item #3: Active automatic local `virtual if v_qq[$][$]` must not pin unreachable `temp_obj`s
  // during mid-simulation GC while the process frame is still live.
  constexpr std::string_view kMidSimLocalVifQqSv = R"sv(
    interface mid_vif_if;
      logic x;
    endinterface
    class temp_obj;
      int id;
      function new(int x);
        id = x;
      endfunction
    endclass
    module top;
      mid_vif_if u0();
      mid_vif_if u1();
      function automatic void churn();
        for (int i = 0; i < 8; i++) begin
          automatic temp_obj dead = new(i);
          if (dead.id < 0) $display("NO");
        end
      endfunction
      initial begin
        automatic virtual mid_vif_if v_qq[$][$];
        v_qq = '{ '{u0, u1} };
        churn();
        #10;
        $display("MID %0d", v_qq[0].size());
      end
    endmodule
  )sv";
  auto d4 = CompileString("mid_local_vif_qq_gc.sv", std::string(kMidSimLocalVifQqSv));
  ASSERT_TRUE(d4.has_value()) << d4.error().Format();
  {
    RunOptions opts4;
    opts4.max_time = 5;  // Pause while `initial` is suspended at `#10` with live `v_qq` local.
    opts4.hvl_gc_threshold = 0u;
    Kernel k4(*d4, opts4);
    auto r4 = k4.Run();
    ASSERT_TRUE(r4.has_value()) << r4.error().Format();
    const auto stats4 = k4.CollectGarbage();
    EXPECT_EQ(stats4.live_objects, 0u);
    EXPECT_EQ(stats4.reclaimed_objects, 8u);
  }
}

// Regression Round 4 (Items #1, #2, #3):
//   - 3D lazy push_back preserving signed `int`, narrow `byte`, `string` empty `pop_front()`,
//     and class-field `s_t aa_q[int][$]` embedded handle offsets under active GC
//   - Typedef 3D `row_t da3[][]` and package 3D `int p_da3[][][]` under active GC
//   - `item_o::size()` static method MUST NOT hijack `da[0].size()` on `item_o da[][]`
//   - Delayed (`<= #5`) and reactive `program` NBA whole-array `SimArray` copies
TEST(SvppClockingBindTest, LazyLeafMetaTypedefPkg3dDimCheckAndWholeArrayNba) {
  constexpr std::string_view kLazyMetaAnd3dSv = R"sv(
    package pkg_da3;
      int p_da3[][][];
    endpackage

    class item_sz;
      int v;
      function new(int x);
        v = x;
      endfunction
      static function int size();
        return 99;
      endfunction
    endclass

    typedef struct {
      item_sz h;
      int tag;
    } wrap_s_t;

    class struct_aa_holder;
      wrap_s_t aa_q[int][$];
    endclass

    module top;
      typedef int row_t[];
      row_t td_da3[][];
      int s_aa[int][int][$];
      byte b_aa[int][int][$];
      string str_aa[int][int][$];
      item_sz da2[][];
      struct_aa_holder sh;

      initial begin
        automatic wrap_s_t ws;
        automatic string s1, s2;

        s_aa[0][1].push_back(-5);
        b_aa[0][1].push_back(257);
        str_aa[0][1].push_back("hi");
        s1 = str_aa[0][1].pop_front();
        s2 = str_aa[0][1].pop_front();

        sh = new();
        ws.h = new(88);
        ws.tag = 3;
        sh.aa_q[7].push_back(ws);
        ws.h = null;

        td_da3 = new[1];
        td_da3[0] = new[1];
        td_da3[0][0] = new[2];
        td_da3[0][0][0] = 61;
        td_da3[0][0][1] = 62;

        pkg_da3::p_da3 = new[1];
        pkg_da3::p_da3[0] = new[1];
        pkg_da3::p_da3[0][0] = new[2];
        pkg_da3::p_da3[0][0][0] = 71;
        pkg_da3::p_da3[0][0][1] = 72;

        da2 = new[1];
        da2[0] = new[3];

        for (int i = 0; i < 20; i++) begin
          automatic item_sz dead = new(i + 500);
          if (dead.v < 0) $display("NO");
        end

        $display("META %0d %0d %s %0d %0d %0d %0d %0d",
                 s_aa[0][1][0], b_aa[0][1][0], s1, s2.len(),
                 sh.aa_q[7][0].h.v, td_da3[0][0][1], pkg_da3::p_da3[0][0][1], da2[0].size());
      end
    endmodule
  )sv";
  auto dm = CompileString("lazy_meta_3d_gc.sv", std::string(kLazyMetaAnd3dSv));
  ASSERT_TRUE(dm.has_value()) << dm.error().Format();
  {
    RunOptions opts;
    opts.max_time = 100;
    opts.hvl_gc_threshold = 2u;
    Kernel km(*dm, opts);
    auto rm = km.Run();
    ASSERT_TRUE(rm.has_value()) << rm.error().Format();
    EXPECT_EQ(rm->stdout_text, "META -5 1 hi 0 88 62 72 3\n");
  }

  // Item #3: Delayed (`<= #5`) and reactive `program` NBA whole-array `SimArray` copy
  // using a 2D package `SimArray` source so it exercises `kernel_stmt_exec.cpp`'s direct path.
  constexpr std::string_view kWholeArrayNbaSv = R"sv(
    package pkg_wa_nba;
      int src[2][2];
    endpackage

    program p_react;
      int re_dst[2][2];
      initial begin
        #1;
        re_dst <= pkg_wa_nba::src;
        #1;
        $display("RE_NBA %0d %0d", re_dst[0][1], re_dst[1][0]);
      end
    endprogram

    module top;
      int dst[2][2];
      p_react u_pr();

      initial begin
        pkg_wa_nba::src[0][0] = 10;
        pkg_wa_nba::src[0][1] = 20;
        pkg_wa_nba::src[1][0] = 30;
        pkg_wa_nba::src[1][1] = 40;
        dst[0][1] = 0;
        dst[1][0] = 0;
        dst <= #5 pkg_wa_nba::src;
        #2;
        $display("EARLY %0d %0d", dst[0][1], dst[1][0]);
        #4;
        $display("LATE %0d %0d", dst[0][1], dst[1][0]);
      end
    endmodule
  )sv";
  auto dn = RunSv(kWholeArrayNbaSv, 100);
  ASSERT_TRUE(dn.has_value()) << dn.error().Format();
  EXPECT_NE(dn->stdout_text.find("EARLY 0 0\n"), std::string::npos) << dn->stdout_text;
  EXPECT_NE(dn->stdout_text.find("RE_NBA 20 30\n"), std::string::npos) << dn->stdout_text;
  EXPECT_NE(dn->stdout_text.find("LATE 20 30\n"), std::string::npos) << dn->stdout_text;

  // Round 5 (Items #1 & #2):
  //   - `SimArray` of class handles (`holder hs[2]`) doing `hs[0].aa_q[0].push_back(tmp)` under GC
  //   - Bounded inner queue `item_bq aa_bq[int][$:1]` preserving `elem_max_bound == 2` on indexed
  //     writes (`aa_bq[0][0] = new(1); aa_bq[0][1] = new(2); aa_bq[0][2] = new(3);`) under GC
  constexpr std::string_view kSimArrHolderAndBoundedQSv = R"sv(
    class item_bq;
      int v;
      function new(int x);
        v = x;
      endfunction
    endclass
    class bq_holder;
      item_bq aa_q[int][$];
    endclass
    module top;
      bq_holder hs[2];
      item_bq aa_bq[int][$:1];
      initial begin
        automatic item_bq tmp = new(44);
        hs[0] = new();
        hs[0].aa_q[0].push_back(tmp);
        tmp = null;

        aa_bq[0][0] = new(1);
        aa_bq[0][1] = new(2);
        aa_bq[0][2] = new(3);

        for (int i = 0; i < 20; i++) begin
          automatic item_bq dead = new(i + 700);
          if (dead.v < 0) $display("NO");
        end
        $display("R5 %0d %0d %0d %0d",
                 hs[0].aa_q[0][0].v, aa_bq[0].size(), aa_bq[0][0].v, aa_bq[0][1].v);
      end
    endmodule
  )sv";
  auto dr5 = CompileString("r5_simarr_bq_gc.sv", std::string(kSimArrHolderAndBoundedQSv));
  ASSERT_TRUE(dr5.has_value()) << dr5.error().Format();
  RunOptions opts5;
  opts5.max_time = 100;
  opts5.hvl_gc_threshold = 2u;
  Kernel kr5(*dr5, opts5);
  auto rr5 = kr5.Run();
  ASSERT_TRUE(rr5.has_value()) << rr5.error().Format();
  EXPECT_NE(rr5->stdout_text.find("R5 44 2 1 2\n"), std::string::npos) << rr5->stdout_text;
}

TEST(SvppClockingBindTest, ClockingBlockStructNbaPreservesSiblingFields) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [7:0] a;
      logic [7:0] b;
    } pkt_s13_t;

    typedef struct packed {
      pkt_s13_t sub;
      logic [7:0] tag;
    } frame_s13_t;

    interface cb_struct_if(input logic clk);
      pkt_s13_t s;
      frame_s13_t f;

      clocking cb0 @(posedge clk);
        default input #1step output #0;
        inout s;
        output f;
      endclocking

      clocking cb2 @(posedge clk);
        default input #1step output #2;
        inout s;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      cb_struct_if u_if(clk);
      pkt_s13_t mod_s;
      clocking mcb @(posedge clk);
        default input #1step output #2;
        inout mod_s;
      endclocking

      initial begin
        virtual cb_struct_if vif;
        vif = u_if;
        mod_s = 16'h0000;
        u_if.s = 16'h0000;
        u_if.f = 24'h000000;

        // 1. Direct module clocking block with positive output skew #2
        @(mcb);
        mcb.mod_s.a <= 8'hAA;
        mcb.mod_s.b <= 8'h55;

        // 2. Interface clocking block with #0 output skew (nested struct too)
        u_if.cb0.f.sub.a <= 8'h12;
        u_if.cb0.f.sub.b <= 8'h34;
        u_if.cb0.f.tag <= 8'h56;

        // 3. Virtual interface clocking block with #0 skew
        vif.cb0.s.a <= 8'hBE;
        vif.cb0.s.b <= 8'hEF;

        #1;
        $display("T1 vif_s=%0h/%0h f=%0h/%0h/%0h mod_s=%0h/%0h",
                 u_if.s.a, u_if.s.b,
                 u_if.f.sub.a, u_if.f.sub.b, u_if.f.tag,
                 mod_s.a, mod_s.b);

        #2;
        $display("T3 mod_s=%0h/%0h", mod_s.a, mod_s.b);

        // 4. Virtual interface clocking block with positive output skew #2
        @(vif.cb2);
        vif.cb2.s.a <= 8'hCA;
        vif.cb2.s.b <= 8'hFE;
        #1;
        $display("T4_PRE vif_s=%0h/%0h", u_if.s.a, u_if.s.b);
        #2;
        $display("T4_POST vif_s=%0h/%0h", u_if.s.a, u_if.s.b);
        $finish;
      end
    endmodule
  )sv";

  auto res = RunSv(kSv, 100);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("T1 vif_s=be/ef f=12/34/56 mod_s=0/0\n"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T3 mod_s=aa/55\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T4_PRE vif_s=be/ef\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T4_POST vif_s=ca/fe\n"), std::string::npos) << res->stdout_text;
}

TEST(SvppClockingBindTest, ClockingBlockStructIntraCycleDriveAndSiblingForceRelease) {
  constexpr std::string_view kSv = R"sv(
    typedef struct packed {
      logic [7:0] a;
      logic [7:0] b;
    } pkt_cy_t;

    interface cb_cy_if(input logic clk);
      pkt_cy_t s;
      clocking cb2 @(posedge clk);
        default input #1step output #2;
        inout s;
      endclocking
    endinterface

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      cb_cy_if u_if(clk);
      pkt_cy_t mod_s;
      clocking mcb @(posedge clk);
        default input #1step output #2;
        inout mod_s;
      endclocking

      initial begin
        virtual cb_cy_if vif;
        vif = u_if;
        mod_s = 16'h0000;
        u_if.s = 16'h0000;

        // t=5: schedule `<= ##1` intra-cycle sibling-field drives (effective at t=15 + #2 = t=17)
        @(mcb);
        mcb.mod_s.a <= ##1 8'hA1;
        mcb.mod_s.b <= ##1 8'hB2;
        vif.cb2.s.a <= ##1 8'hC3;
        vif.cb2.s.b <= ##1 8'hD4;

        #9;  // t=14 (before 1-cycle-later posedge)
        $display("CY_PRE1 mod=%0h/%0h vif=%0h/%0h", mod_s.a, mod_s.b, u_if.s.a, u_if.s.b);
        #2;  // t=16 (after posedge t=15, before output skew #2 at t=17)
        $display("CY_PRE2 mod=%0h/%0h vif=%0h/%0h", mod_s.a, mod_s.b, u_if.s.a, u_if.s.b);
        #2;  // t=18 (after skew commit at t=17)
        $display("CY_POST mod=%0h/%0h vif=%0h/%0h", mod_s.a, mod_s.b, u_if.s.a, u_if.s.b);

        // t=18: prepare sibling force/release check on mod_s
        mod_s = 16'h1122;
        @(mcb);  // t=25 (while top.mod_s.a [15:8] is externally forced to 8'hFF at t=20)
        mcb.mod_s.b <= 8'h77;  // commits at t=27 via positive output skew #2
        #5;  // t=30 (after ExternalReleaseSlice at t=28)
        $display("FORCE_REL mod=%0h/%0h", mod_s.a, mod_s.b);
        $finish;
      end
    endmodule
  )sv";

  auto design = CompileString("cb_struct_intra_force.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto mod_s_sid = design->FindSignal("top.mod_s");
  ASSERT_TRUE(mod_s_sid.has_value());

  RunOptions opts;
  opts.max_time = 100;
  Kernel kernel(*design, opts);

  auto r1 = kernel.RunUntil(20);
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_NE(r1->stdout_text.find("CY_PRE1 mod=0/0 vif=0/0\n"), std::string::npos)
      << r1->stdout_text;
  EXPECT_NE(r1->stdout_text.find("CY_PRE2 mod=0/0 vif=0/0\n"), std::string::npos)
      << r1->stdout_text;
  EXPECT_NE(r1->stdout_text.find("CY_POST mod=a1/b2 vif=c3/d4\n"), std::string::npos)
      << r1->stdout_text;

  // Force sibling field mod_s.a (bits [15:8]) to 8'hFF while mcb.mod_s.b <= 8'h77 commits at t=27.
  ASSERT_TRUE(
      kernel.ExternalForceSlice(*mod_s_sid, 8u, 8u, svpp::Logic4::FromU64(8u, 0xFFu, false))
          .has_value());
  auto r2 = kernel.RunUntil(28);
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  const auto eff_forced = kernel.State().ReadEffective(*mod_s_sid);
  const auto drv_forced = kernel.State().ReadDriven(*mod_s_sid);
  ASSERT_TRUE(eff_forced.has_value() && drv_forced.has_value());
  EXPECT_EQ(eff_forced->ToU64().value_or(0), 0xFF77u);
  EXPECT_EQ(drv_forced->ToU64().value_or(0), 0x1177u);

  // Release sibling force: mod_s.a restores to driven 8'h11 while mod_s.b stays 8'h77.
  ASSERT_TRUE(kernel.ExternalReleaseSlice(*mod_s_sid, 8u, 8u).has_value());
  auto r3 = kernel.Run();
  ASSERT_TRUE(r3.has_value()) << r3.error().Format();
  EXPECT_NE(r3->stdout_text.find("FORCE_REL mod=11/77\n"), std::string::npos) << r3->stdout_text;
}

}  // namespace
