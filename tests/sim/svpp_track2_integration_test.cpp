/// @file svpp_track2_integration_test.cpp
/// @brief Integrated IEEE Track 2 (`v1.2.0`) cross-feature regression test combining:
///   - §4.4 / §24 `program` Reactive TB + Reactive-to-Active loopback + `assert #0` / `assert
///   final`
///   - §16 / §17 `checker` + `bind` with `##[1:$]`, `$past`, async `disable iff`, `$onehot`
///   - §7.3 `union packed` + `union tagged` (`tagged` / `matches`)
///   - §11.4.14 `{<<8{}}` streaming byte-swap pack & `{>>8{}}` unpack
///   - §7.12 array `.find() with (item ...)` / `.sum()` / `.sort()`
///   - §13.5.2 live `ref` / `const ref` task + §10.6 procedural `assign`/`deassign` + `$bits(type)`
///   - §35 DPI-C `export "DPI-C"` + `svSetScope` & IEEE 1666 SystemC TLM-2.0 DMI +
///   `TlmQuantumKeeper`

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sc/tlm_dmi.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

uint32_t CountOutcomes(const svpp::sim::RunResult& res, std::string_view label_substr,
                       svpp::sim::AssertionOutcome outcome) {
  uint32_t count = 0;
  for (const auto& ev : res.assertion_events) {
    if (ev.label.find(label_substr) != std::string::npos && ev.outcome == outcome) {
      ++count;
    }
  }
  return count;
}

TEST(SvppTrack2IntegrationTest, ProgramCheckerSvaStreamingUnionArrayMethodsAndRefTogether) {
  constexpr std::string_view kSv = R"sv(
    typedef union packed {
      logic [31:0] word;
      logic [3:0][7:0] bytes;
    } word_u;

    typedef union tagged {
      void         Empty;
      logic [15:0] Valid;
    } opt16_t;

    checker req_ack_chk(clk, rst, req, ack, untyped wdata, untyped rdata);
      // Unbounded `##[1:$]` + `$past` + async `disable iff` inside a bound `checker`!
      p_req_ack: assert property (@(posedge clk) disable iff (rst)
        req |-> ##[1:$] (ack && (rdata == $past(wdata, 1))));
      c_ack: cover property (@(posedge clk) disable iff (rst) ack);
    endchecker

    module dut(
      input  logic        clk,
      input  logic        rst,
      input  logic        req,
      input  logic [31:0] wdata,
      output logic        ack,
      output logic [31:0] rdata
    );
      logic [31:0] latched;
      always_ff @(posedge clk or posedge rst) begin
        if (rst) begin
          ack <= 1'b0;
          latched <= 32'd0;
          rdata <= 32'd0;
        end else begin
          ack <= req;
          if (req) begin
            latched <= wdata;
            rdata <= wdata;
          end
        end
      end
    endmodule

    program tb_prog(
      input  logic        clk,
      input  logic        ack,
      input  logic [31:0] rdata,
      output logic        rst,
      output logic        req,
      output logic [31:0] wdata,
      output logic [7:0]  summary_out
    );
      task automatic push_scaled(ref int q[$], const ref int base);
        q.push_back(base * 2);
      endtask

      initial begin
        word_u u;
        opt16_t opt;
        logic [31:0] swapped;
        logic [7:0] b0, b1, b2, b3;
        int vals[$];
        int hi_vals[$];
        int total;
        int seed_val;

        rst = 1'b1;
        req = 1'b0;
        wdata = 32'd0;
        summary_out = 8'd0;

        @(posedge clk);
        rst = 1'b0;

        // 1. Packed union + `{<<8{}}` byte-swap + `{>>8{}}` unpack.
        u.word = 32'h1122_3344;
        swapped = {<<8{u.word}};
        {>>8{b0, b1, b2, b3}} = swapped;

        // 2. Drive DUT in Reactive region (triggers Reactive -> Active loopback).
        wdata = swapped;  // 32'h4433_2211
        req = 1'b1;
        @(posedge clk);
        req = 1'b0;
        @(posedge clk);
        // Reactive region sees post-NBA `ack == 1` and `rdata == 32'h4433_2211` race-free!

        // 3. Tagged union construction & pattern match.
        opt = tagged Valid (rdata[15:0]);
        if (opt matches tagged Valid .v &&& (v == 16'h2211)) begin
          vals = '{5, 25, 10, 40};
          seed_val = 15;
          push_scaled(vals, seed_val);  // appends 30 via live `ref`!
          vals.sort();
          hi_vals = vals.find() with (item >= 25);
          total = hi_vals.sum();  // 25 + 30 + 40 = 95
          summary_out = total[7:0];
          $display("T2_OK sw=%h b=%h,%h,%h,%h rdata=%h bits=%0d oh=%0d hi=%0d sum=%0d",
                   swapped, b0, b1, b2, b3, rdata, $bits(word_u), $onehot(4'b0100),
                   hi_vals.size(), total);
        end

        // 4. Async `disable iff` pulse between clock edges cancels an unsatisfied `req`!
        wdata = 32'hDEAD_BEEF;
        req = 1'b1;
        @(posedge clk);
        req = 1'b0;
        #2;
        rst = 1'b1;
        #1;
        rst = 1'b0;
        @(posedge clk);
        $finish;
      end
    endprogram

    module top;
      logic clk = 1'b0;
      logic rst, req, ack;
      logic [31:0] wdata, rdata;
      logic [7:0] summary_out;
      logic [7:0] mirror_a = 8'd0;
      logic [7:0] mirror_b = 8'd0;
      logic [7:0] proc_sig = 8'd0;

      always #5 clk = ~clk;

      dut u_dut(.clk(clk), .rst(rst), .req(req), .wdata(wdata), .ack(ack), .rdata(rdata));
      bind dut req_ack_chk u_chk(.clk(clk), .rst(rst), .req(req), .ack(ack),
                                 .wdata(wdata), .rdata(rdata));
      tb_prog u_tb(.clk(clk), .ack(ack), .rdata(rdata), .rst(rst), .req(req),
                   .wdata(wdata), .summary_out(summary_out));

      // Zero-time glitch check for `assert #0` and `assert final`!
      assign mirror_b = mirror_a;
      always_comb begin
        def0_mirror: assert #0 (mirror_a == mirror_b);
        deff_mirror: assert final (mirror_a == mirror_b);
      end

      initial begin
        #3;
        mirror_a = 8'h5A;
        assign proc_sig = summary_out;
        #35;
        $display("PROC_ASSIGNED=%0d", proc_sig);
        deassign proc_sig;
        proc_sig = 8'd77;
        $display("PROC_DEASSIGNED=%0d", proc_sig);
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("track2_integrated.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_NE(res->stdout_text.find("T2_OK sw=44332211 b=44,33,22,11 rdata=44332211 bits=32 oh=1 "
                                  "hi=3 sum=95"),
            std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("PROC_ASSIGNED=95"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("PROC_DEASSIGNED=77"), std::string::npos) << res->stdout_text;

  // Bound checker SVA: passed once, async-disabled once, ZERO failures!
  EXPECT_GE(CountOutcomes(*res, "u_chk.p_req_ack", svpp::sim::AssertionOutcome::kPass), 1u);
  EXPECT_GE(CountOutcomes(*res, "u_chk.p_req_ack", svpp::sim::AssertionOutcome::kDisabled), 1u);
  EXPECT_EQ(CountOutcomes(*res, "u_chk.p_req_ack", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_GE(CountOutcomes(*res, "u_chk.c_ack", svpp::sim::AssertionOutcome::kCover), 1u);

  // Deferred assertions glitch-flushed with ZERO failures!
  EXPECT_EQ(CountOutcomes(*res, "def0_mirror", svpp::sim::AssertionOutcome::kFail), 0u);
  EXPECT_EQ(CountOutcomes(*res, "deff_mirror", svpp::sim::AssertionOutcome::kFail), 0u);
}

TEST(SvppTrack2IntegrationTest, DpiExportAndSystemCTlmDmiWithProgramReactiveKernel) {
  constexpr std::string_view kSv = R"sv(
    module acc_unit #(parameter int BASE = 0);
      int reg_val = BASE;
      export "DPI-C" c_bump = function bump;
      function int bump(input int delta);
        reg_val = reg_val + delta;
        return reg_val;
      endfunction
    endmodule

    module top;
      logic clk = 1'b0;
      always #5 clk = ~clk;

      acc_unit #(10) u0();
      acc_unit #(50) u1();

      initial begin
        #100;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("track2_dpi_sc.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  dpi.Attach(*design, kernel);

  // Bridge SystemC TLM-2.0 DMI + QuantumKeeper directly to live `Kernel` time!
  svpp::sc::TlmMemoryTarget target(/*base_address=*/0x2000, /*size_bytes=*/256,
                                   /*read_latency=*/2, /*write_latency=*/3);
  svpp::sc::TlmInitiatorDmiCache cache;
  cache.AttachToTarget(target);
  svpp::sc::TlmQuantumKeeper qk(/*global_quantum=*/10, /*initial_sim_time=*/0);
  qk.AttachSimSync(0, [&](uint64_t target_t) {
    auto r = kernel.RunUntil(target_t);
    ASSERT_TRUE(r.has_value()) << r.error().Format();
  });

  // Drive DMI burst (1 miss -> DMI fast-path hits -> quantum sync advances SV kernel time).
  for (uint32_t i = 0; i < 6u; ++i) {
    const uint32_t w = 0x100u + i;
    ASSERT_EQ(
        cache.Write(target, 0x2000 + i * 4u, reinterpret_cast<const uint8_t*>(&w), sizeof(w), qk),
        svpp::sc::TlmResponseStatus::kOk);
  }
  EXPECT_EQ(target.BTransportCount(), 1u);
  EXPECT_EQ(cache.DmiHitCount(), 5u);
  EXPECT_GE(kernel.CurrentTime(), 10u);

  // Switch DPI scope across `top.u0` and `top.u1` and invoke exported SV functions mid-simulation!
  svScope s0 = svGetScopeFromName("top.u0");
  svScope s1 = svGetScopeFromName("top.u1");
  ASSERT_NE(s0, nullptr);
  ASSERT_NE(s1, nullptr);

  svSetScope(s0);
  EXPECT_EQ(svpp_dpi_invoke_export("c_bump", 7), 17);
  svSetScope(s1);
  EXPECT_EQ(svpp_dpi_invoke_export("c_bump", 9), 59);

  // Invalidate DMI range and verify fallback to BTransport.
  target.SetDmiEnabled(false);
  target.InvalidateDirectMemPtr(0x2000, 0x20FF);
  EXPECT_EQ(cache.CachedRegionCount(), 0u);
  uint32_t rb = 0;
  ASSERT_EQ(cache.Read(target, 0x2000, reinterpret_cast<uint8_t*>(&rb), sizeof(rb), qk),
            svpp::sc::TlmResponseStatus::kOk);
  EXPECT_EQ(rb, 0x100u);
  EXPECT_EQ(target.BTransportCount(), 2u);

  auto fin = kernel.Run();
  ASSERT_TRUE(fin.has_value()) << fin.error().Format();
}

}  // namespace
