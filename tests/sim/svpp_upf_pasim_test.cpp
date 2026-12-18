// =============================================================================
// tests/sim/svpp_upf_pasim_test.cpp — IEEE 1801-2018 Dynamic PA-Sim Runtime Suite:
//   * Dynamic Shutoff X-Corruption (Flops, Latches, SRAMs, Combinational Outputs)
//   * Dynamic Isolation Cell Clamping (0, 1, Z, latch, any; high & low sense)
//   * Isolation Enable/Disable Sequencing Protocol Assertions
//   Across all 4 supply transition classes: full_on_to_off, off_to_full_on,
//   partial_on_undetermined, and multi_domain_pst.
// =============================================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/lp/lp_engine.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

struct PasimRunOut {
  svpp::sim::RunResult sim;
  svpp::sim::PowerSummaryReport summary;
};

PasimRunOut RunPasim(std::string_view sv_name, std::string_view sv_src, std::string_view upf_src,
                     svpp::sim::LpCorruptPolicy policy = svpp::sim::LpCorruptPolicy::kX) {
  auto design = svpp::frontend::CompileString(std::string(sv_name), std::string(sv_src));
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }
  svpp::sim::LpOptions opts;
  opts.upf_inline = std::string(upf_src);
  opts.corrupt_policy = policy;
  opts.seed = 0x1801u;
  auto lp = svpp::lp::CreateLpEngine(opts);
  EXPECT_NE(lp, nullptr);
  svpp::sim::Kernel kernel(*design);
  kernel.SetPowerIntentEngine(lp.get());
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  if (!res.has_value()) {
    return {};
  }
  return PasimRunOut{.sim = std::move(*res), .summary = lp->Summary()};
}

size_t CountEvents(const svpp::sim::PowerSummaryReport& summary, svpp::sim::LpDomainEventKind kind,
                   std::string_view domain = {}) {
  return static_cast<size_t>(std::ranges::count_if(summary.events, [&](const auto& ev) {
    return ev.kind == kind && (domain.empty() || ev.domain == domain);
  }));
}

// =============================================================================
// 1. Dynamic Shutoff X-Corruption: Flip-Flops & Latches (4 Transitions)
// =============================================================================

constexpr const char* kFlopLatchRtl = R"sv(
module seq_unit(
  input  logic       clk,
  input  logic       rst_n,
  input  logic       lat_en,
  input  logic [7:0] din,
  output logic [7:0] ff_q,
  output logic [7:0] lat_q
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) ff_q <= 8'h00;
    else        ff_q <= din;
  end

  always_latch begin
    if (lat_en) lat_q <= din ^ 8'h0F;
  end
endmodule
)sv";

constexpr const char* kSingleDomainUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_AO
create_supply_port VDD_CORE
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_CORE
create_supply_net VSS

connect_supply_net VDD_AO   -ports {VDD_AO}
connect_supply_net VDD_CORE -ports {VDD_CORE}
connect_supply_net VSS      -ports {VSS}

add_port_state VDD_AO   -state {ON 1.0}
add_port_state VDD_CORE -state {ON 1.0} -state {PARTIAL 0.6} -state {OFF off}
add_port_state VSS      -state {GND 0.0}

create_supply_set SS_AO   -function {power VDD_AO}   -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_CORE} -function {ground VSS}

create_power_domain PD_AO   -include_scope    -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_dut} -supply {primary SS_CORE}
)upf";

TEST(SvppUpfPasimTest, FlopLatchCorruptFullOnToOff) {
  const std::string sv = std::string(kFlopLatchRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       rst_n = 0;
  logic       lat_en = 0;
  logic [7:0] din = 8'hA5;
  logic [7:0] ff_q, lat_q;
  bit         ok;

  seq_unit u_dut(.clk(clk), .rst_n(rst_n), .lat_en(lat_en), .din(din), .ff_q(ff_q), .lat_q(lat_q));
  always #5 clk = ~clk;

  initial begin
    #2 rst_n = 1;
    lat_en = 1;
    #6 lat_en = 0; // t=8: clk posedge at t=5 -> ff_q=a5, lat_q=aa
    $display("ON ff=%h lat=%h", u_dut.ff_q, u_dut.lat_q);
    #2 ok = supply_off("VDD_CORE");
    #2;
    $display("OFF1 ff=%h lat=%h", u_dut.ff_q, u_dut.lat_q);
    // Drive new input & pulse latch enable while still powered OFF -> must stay X!
    din = 8'h3C;
    lat_en = 1;
    #10;
    $display("OFF2 ff=%h lat=%h", u_dut.ff_q, u_dut.lat_q);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("flop_latch_off.sv", sv, kSingleDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("ON ff=a5 lat=aa"), std::string::npos) << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("OFF1 ff=xx lat=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("OFF2 ff=xx lat=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kEnterCorrupt, "PD_CORE"), 1u);
}

TEST(SvppUpfPasimTest, FlopLatchCorruptOffToFullOn) {
  const std::string sv = std::string(kFlopLatchRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       rst_n = 1;
  logic       lat_en = 0;
  logic [7:0] din = 8'h5A;
  logic [7:0] ff_q, lat_q;
  bit         ok;

  seq_unit u_dut(.clk(clk), .rst_n(rst_n), .lat_en(lat_en), .din(din), .ff_q(ff_q), .lat_q(lat_q));
  always #5 clk = ~clk;

  initial begin
    lat_en = 1;
    #6 lat_en = 0; // ff_q=5a, lat_q=55
    #1 ok = supply_off("VDD_CORE");
    #2;
    $display("OFF ff=%h lat=%h", u_dut.ff_q, u_dut.lat_q);
    // Power back ON between clock edges (t=10..14): state stays X until reset/clock/latch!
    #1 ok = supply_on("VDD_CORE", 1.0);
    #1;
    $display("WAKE_PRE ff=%h lat=%h", u_dut.ff_q, u_dut.lat_q);
    // Explicitly reset flop and re-open latch after FULL_ON.
    rst_n = 0;
    #1 rst_n = 1;
    din = 8'hC3;
    lat_en = 1;
    #8 lat_en = 0;
    $display("RECOV ff=%h lat=%h", u_dut.ff_q, u_dut.lat_q);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("flop_latch_wake.sv", sv, kSingleDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("OFF ff=xx lat=xx"), std::string::npos) << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("WAKE_PRE ff=xx lat=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("RECOV ff=c3 lat=cc"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kExitCorrupt, "PD_CORE"), 1u);
}

TEST(SvppUpfPasimTest, FlopLatchCorruptPartialOnAndUndetermined) {
  const std::string sv = std::string(kFlopLatchRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       rst_n = 1;
  logic       lat_en = 1;
  logic [7:0] din = 8'h77;
  logic [7:0] ff_q, lat_q;
  bit         ok;

  seq_unit u_dut(.clk(clk), .rst_n(rst_n), .lat_en(lat_en), .din(din), .ff_q(ff_q), .lat_q(lat_q));
  always #5 clk = ~clk;

  initial begin
    #6 lat_en = 0;
    $display("ON ff=%h lat=%h", u_dut.ff_q, u_dut.lat_q);
    ok = supply_partial_on("VDD_CORE", 0.6);
    #2;
    $display("PARTIAL ff=%h lat=%h st=%0d", u_dut.ff_q, u_dut.lat_q, get_domain_simstate("PD_CORE"));
    ok = supply_undetermined("VDD_CORE");
    #2;
    $display("UNDET ff=%h lat=%h st=%0d", u_dut.ff_q, u_dut.lat_q, get_domain_simstate("PD_CORE"));
    ok = supply_on("VDD_CORE", 1.0);
    din = 8'h91;
    lat_en = 1;
    #8 lat_en = 0;
    $display("RECOV ff=%h lat=%h", u_dut.ff_q, u_dut.lat_q);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("flop_latch_partial_undet.sv", sv, kSingleDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("ON ff=77 lat=78"), std::string::npos) << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("PARTIAL ff=xx lat=xx st=3"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("UNDET ff=xx lat=xx st=1"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("RECOV ff=91 lat=9e"), std::string::npos)
      << out.sim.stdout_text;
}

TEST(SvppUpfPasimTest, FlopLatchCorruptMultiDomainPst) {
  const std::string sv = std::string(kFlopLatchRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       rst_n = 1;
  logic       lat_en = 1;
  logic [7:0] din_a = 8'hA1;
  logic [7:0] din_b = 8'hB2;
  logic [7:0] ffa, lata, ffb, latb;
  bit         ok;

  seq_unit u_cpu(.clk(clk), .rst_n(rst_n), .lat_en(lat_en), .din(din_a), .ff_q(ffa), .lat_q(lata));
  seq_unit u_gpu(.clk(clk), .rst_n(rst_n), .lat_en(lat_en), .din(din_b), .ff_q(ffb), .lat_q(latb));
  always #5 clk = ~clk;

  initial begin
    #6 lat_en = 0;
    $display("ALL_ON cpu=%h/%h gpu=%h/%h", u_cpu.ff_q, u_cpu.lat_q, u_gpu.ff_q, u_gpu.lat_q);
    ok = supply_off("VDD_CPU");
    #2;
    $display("CPU_OFF cpu=%h/%h gpu=%h/%h", u_cpu.ff_q, u_cpu.lat_q, u_gpu.ff_q, u_gpu.lat_q);
    ok = supply_on("VDD_CPU", 1.0);
    lat_en = 1;
    #8 lat_en = 0;
    ok = supply_off("VDD_GPU");
    #2;
    $display("GPU_OFF cpu=%h/%h gpu=%h/%h", u_cpu.ff_q, u_cpu.lat_q, u_gpu.ff_q, u_gpu.lat_q);
    $finish;
  end
endmodule
)sv";

  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_AO
create_supply_port VDD_CPU
create_supply_port VDD_GPU
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_CPU
create_supply_net VDD_GPU
create_supply_net VSS
connect_supply_net VDD_AO  -ports {VDD_AO}
connect_supply_net VDD_CPU -ports {VDD_CPU}
connect_supply_net VDD_GPU -ports {VDD_GPU}
connect_supply_net VSS     -ports {VSS}
add_port_state VDD_AO  -state {ON 1.0}
add_port_state VDD_CPU -state {ON 1.0} -state {OFF off}
add_port_state VDD_GPU -state {ON 1.0} -state {OFF off}
add_port_state VSS     -state {GND 0.0}
create_supply_set SS_AO  -function {power VDD_AO}  -function {ground VSS}
create_supply_set SS_CPU -function {power VDD_CPU} -function {ground VSS}
create_supply_set SS_GPU -function {power VDD_GPU} -function {ground VSS}
create_power_domain PD_AO  -include_scope    -supply {primary SS_AO}
create_power_domain PD_CPU -elements {u_cpu} -supply {primary SS_CPU}
create_power_domain PD_GPU -elements {u_gpu} -supply {primary SS_GPU}
create_pst PST_MULTI -supplies {VDD_AO VDD_CPU VDD_GPU}
add_pst_state S_ALL_ON  -pst PST_MULTI -state {ON ON ON}
add_pst_state S_CPU_OFF -pst PST_MULTI -state {ON OFF ON}
add_pst_state S_GPU_OFF -pst PST_MULTI -state {ON ON OFF}
)upf";

  const auto out = RunPasim("flop_latch_multi.sv", sv, kUpf);
  EXPECT_NE(out.sim.stdout_text.find("ALL_ON cpu=a1/ae gpu=b2/bd"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("CPU_OFF cpu=xx/xx gpu=b2/bd"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("GPU_OFF cpu=a1/ae gpu=xx/xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation), 0u);
}

// =============================================================================
// 2. Dynamic Shutoff X-Corruption: SRAM Arrays & Combinational Logic (4 Transitions)
// =============================================================================

constexpr const char* kSramCombRtl = R"sv(
module sram_comb_unit(
  input  logic       we,
  input  logic [1:0] addr,
  input  logic [7:0] wdata,
  input  logic [7:0] comb_in,
  output logic [7:0] rdata,
  output logic [7:0] comb_out,
  output logic [7:0] m0_obs,
  output logic [7:0] m1_obs,
  output logic [7:0] m2_obs
);
  logic [7:0] mem [0:3];
  initial begin
    mem[0] = 8'h11;
    mem[1] = 8'h22;
    mem[2] = 8'h33;
    mem[3] = 8'h44;
  end
  always @(posedge we) begin
    mem[addr] <= wdata;
  end
  assign rdata  = mem[addr];
  assign m0_obs = mem[0];
  assign m1_obs = mem[1];
  assign m2_obs = mem[2];
  always_comb comb_out = comb_in ^ 8'h55;
endmodule
)sv";

TEST(SvppUpfPasimTest, SramCombCorruptFullOnToOff) {
  const std::string sv = std::string(kSramCombRtl) + R"sv(
module top;
  import UPF::*;
  logic       we = 0;
  logic [1:0] addr = 2'd1;
  logic [7:0] wdata = 8'h99;
  logic [7:0] comb_in = 8'hAA;
  logic [7:0] rdata, comb_out, m0, m1, m2;
  bit         ok;

  sram_comb_unit u_dut(.we(we), .addr(addr), .wdata(wdata), .comb_in(comb_in),
                       .rdata(rdata), .comb_out(comb_out),
                       .m0_obs(m0), .m1_obs(m1), .m2_obs(m2));

  initial begin
    #2;
    $display("ON m1=%h rd=%h comb=%h", m1, rdata, comb_out);
    ok = supply_off("VDD_CORE");
    #2;
    $display("OFF1 m0=%h m1=%h rd=%h comb=%h", m0, m1, rdata, comb_out);
    // Attempt SRAM write & comb input change while powered OFF -> must remain corrupted!
    we = 1;
    comb_in = 8'h0F;
    #2 we = 0;
    #2;
    $display("OFF2 m1=%h rd=%h comb=%h", m1, rdata, comb_out);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("sram_comb_off.sv", sv, kSingleDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("ON m1=22 rd=22 comb=ff"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("OFF1 m0=xx m1=xx rd=xx comb=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("OFF2 m1=xx rd=xx comb=xx"), std::string::npos)
      << out.sim.stdout_text;
}

TEST(SvppUpfPasimTest, SramCombCorruptOffToFullOn) {
  const std::string sv = std::string(kSramCombRtl) + R"sv(
module top;
  import UPF::*;
  logic       we = 0;
  logic [1:0] addr = 2'd2;
  logic [7:0] wdata = 8'h7E;
  logic [7:0] comb_in = 8'h12;
  logic [7:0] rdata, comb_out, m0, m1, m2;
  bit         ok;

  sram_comb_unit u_dut(.we(we), .addr(addr), .wdata(wdata), .comb_in(comb_in),
                       .rdata(rdata), .comb_out(comb_out),
                       .m0_obs(m0), .m1_obs(m1), .m2_obs(m2));

  initial begin
    #2 ok = supply_off("VDD_CORE");
    #2;
    $display("OFF m2=%h comb=%h", m2, comb_out);
    ok = supply_on("VDD_CORE", 1.0);
    #2;
    $display("WAKE_PRE m2=%h", m2);
    // Re-write SRAM and update combinational input after FULL_ON.
    we = 1;
    comb_in = 8'hF0;
    #2 we = 0;
    #2;
    $display("RECOV m2=%h rd=%h comb=%h", m2, rdata, comb_out);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("sram_comb_wake.sv", sv, kSingleDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("OFF m2=xx comb=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("WAKE_PRE m2=xx"), std::string::npos) << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("RECOV m2=7e rd=7e comb=a5"), std::string::npos)
      << out.sim.stdout_text;
}

TEST(SvppUpfPasimTest, SramCombCorruptPartialOnAndUndetermined) {
  const std::string sv = std::string(kSramCombRtl) + R"sv(
module top;
  import UPF::*;
  logic       we = 0;
  logic [1:0] addr = 2'd0;
  logic [7:0] wdata = 8'h66;
  logic [7:0] comb_in = 8'h33;
  logic [7:0] rdata, comb_out, m0, m1, m2;
  bit         ok;

  sram_comb_unit u_dut(.we(we), .addr(addr), .wdata(wdata), .comb_in(comb_in),
                       .rdata(rdata), .comb_out(comb_out),
                       .m0_obs(m0), .m1_obs(m1), .m2_obs(m2));

  initial begin
    #2;
    $display("ON m0=%h rd=%h comb=%h", m0, rdata, comb_out);
    ok = supply_partial_on("VDD_CORE", 0.6);
    #2;
    $display("PARTIAL m0=%h rd=%h", m0, rdata);
    ok = supply_undetermined("VDD_CORE");
    #2;
    $display("UNDET m0=%h rd=%h comb=%h", m0, rdata, comb_out);
    ok = supply_on("VDD_CORE", 1.0);
    we = 1;
    comb_in = 8'hCC;
    #2 we = 0;
    #2;
    $display("RECOV m0=%h rd=%h comb=%h", m0, rdata, comb_out);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("sram_comb_partial_undet.sv", sv, kSingleDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("ON m0=11 rd=11 comb=66"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("PARTIAL m0=xx rd=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("UNDET m0=xx rd=xx comb=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("RECOV m0=66 rd=66 comb=99"), std::string::npos)
      << out.sim.stdout_text;
}

TEST(SvppUpfPasimTest, SramCombCorruptMultiDomainPst) {
  const std::string sv = std::string(kSramCombRtl) + R"sv(
module top;
  import UPF::*;
  logic       we = 0;
  logic [1:0] addr = 2'd0;
  logic [7:0] wdata = 8'h88;
  logic [7:0] cin = 8'hAA;
  logic [7:0] rd_dma, comb_dma, dma_m0, dma_m1, dma_m2;
  logic [7:0] rd_ao, comb_ao, ao_m0, ao_m1, ao_m2;
  bit         ok;

  sram_comb_unit u_dma(.we(we), .addr(addr), .wdata(wdata), .comb_in(cin),
                       .rdata(rd_dma), .comb_out(comb_dma),
                       .m0_obs(dma_m0), .m1_obs(dma_m1), .m2_obs(dma_m2));
  sram_comb_unit u_ao(.we(we), .addr(addr), .wdata(wdata), .comb_in(cin),
                      .rdata(rd_ao), .comb_out(comb_ao),
                      .m0_obs(ao_m0), .m1_obs(ao_m1), .m2_obs(ao_m2));

  initial begin
    #2;
    $display("ON dma=%h/%h ao=%h/%h", dma_m0, comb_dma, ao_m0, comb_ao);
    ok = supply_off("VDD_DMA");
    #2;
    $display("DMA_OFF dma=%h/%h ao=%h/%h", dma_m0, comb_dma, ao_m0, comb_ao);
    $finish;
  end
endmodule
)sv";

  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_AO
create_supply_port VDD_DMA
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_DMA
create_supply_net VSS
connect_supply_net VDD_AO  -ports {VDD_AO}
connect_supply_net VDD_DMA -ports {VDD_DMA}
connect_supply_net VSS     -ports {VSS}
add_port_state VDD_AO  -state {ON 1.0}
add_port_state VDD_DMA -state {ON 1.0} -state {OFF off}
add_port_state VSS     -state {GND 0.0}
create_supply_set SS_AO  -function {power VDD_AO}  -function {ground VSS}
create_supply_set SS_DMA -function {power VDD_DMA} -function {ground VSS}
create_power_domain PD_AO  -include_scope    -supply {primary SS_AO}
create_power_domain PD_DMA -elements {u_dma} -supply {primary SS_DMA}
create_pst PST_DMA -supplies {VDD_AO VDD_DMA}
add_pst_state S_RUN     -pst PST_DMA -state {ON ON}
add_pst_state S_DMA_OFF -pst PST_DMA -state {ON OFF}
)upf";

  const auto out = RunPasim("sram_comb_multi.sv", sv, kUpf);
  EXPECT_NE(out.sim.stdout_text.find("ON dma=11/ff ao=11/ff"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("DMA_OFF dma=xx/xx ao=11/ff"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation), 0u);
}

// =============================================================================
// 3. Dynamic Isolation Cell Clamping: 0, 1, Z, latch, any & high/low sense (4 Transitions)
// =============================================================================

constexpr const char* kIsoAllModesRtl = R"sv(
module iso_blk(
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] out_zero,
  output logic [7:0] out_one,
  output logic [7:0] out_z,
  output logic [7:0] out_latch,
  output logic [7:0] out_any,
  output logic [7:0] out_low_sense
);
  logic [7:0] r;
  always_ff @(posedge clk) r <= din;
  assign out_zero      = r;
  assign out_one       = r;
  assign out_z         = r;
  assign out_latch     = r;
  assign out_any       = r;
  assign out_low_sense = r;
endmodule
)sv";

constexpr const char* kIsoAllModesUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_AO
create_supply_port VDD_CORE
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_CORE
create_supply_net VSS

connect_supply_net VDD_AO   -ports {VDD_AO}
connect_supply_net VDD_CORE -ports {VDD_CORE}
connect_supply_net VSS      -ports {VSS}

add_port_state VDD_AO   -state {ON 1.0} -state {OFF off}
add_port_state VDD_CORE -state {ON 1.0} -state {PARTIAL 0.6} -state {OFF off}
add_port_state VSS      -state {GND 0.0}

create_supply_set SS_AO   -function {power VDD_AO}   -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_CORE} -function {ground VSS}

create_power_domain PD_AO   -include_scope    -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_dut} -supply {primary SS_CORE}

set_isolation ISO_0 -domain PD_CORE -isolation_supply_set SS_AO -clamp_value 0 -elements {u_dut.out_zero}
set_isolation_control ISO_0 -domain PD_CORE -isolation_signal iso_hi -isolation_sense high

set_isolation ISO_1 -domain PD_CORE -isolation_supply_set SS_AO -clamp_value 1 -elements {u_dut.out_one}
set_isolation_control ISO_1 -domain PD_CORE -isolation_signal iso_hi -isolation_sense high

set_isolation ISO_Z -domain PD_CORE -isolation_supply_set SS_AO -clamp_value z -elements {u_dut.out_z}
set_isolation_control ISO_Z -domain PD_CORE -isolation_signal iso_hi -isolation_sense high

set_isolation ISO_L -domain PD_CORE -isolation_supply_set SS_AO -clamp_value latch -elements {u_dut.out_latch}
set_isolation_control ISO_L -domain PD_CORE -isolation_signal iso_hi -isolation_sense high

set_isolation ISO_A -domain PD_CORE -isolation_supply_set SS_AO -clamp_value any -elements {u_dut.out_any}
set_isolation_control ISO_A -domain PD_CORE -isolation_signal iso_hi -isolation_sense high

set_isolation ISO_LO -domain PD_CORE -isolation_supply_set SS_AO -clamp_value 1 -elements {u_dut.out_low_sense}
set_isolation_control ISO_LO -domain PD_CORE -isolation_signal iso_lo_n -isolation_sense low
)upf";

TEST(SvppUpfPasimTest, IsoClampAllModesFullOnToOff) {
  const std::string sv = std::string(kIsoAllModesRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       iso_hi = 0;
  logic       iso_lo_n = 1;
  logic [7:0] din = 8'hA5;
  logic [7:0] o0, o1, oz, ol, oa, olo;
  bit         ok;

  iso_blk u_dut(.clk(clk), .din(din), .out_zero(o0), .out_one(o1), .out_z(oz),
                .out_latch(ol), .out_any(oa), .out_low_sense(olo));
  always #5 clk = ~clk;

  initial begin
    #7; // clk posedge at t=5 -> r=a5
    $display("PRE o0=%h o1=%h oz=%h ol=%h oa=%h olo=%h", o0, o1, oz, ol, oa, olo);
    iso_hi = 1;
    iso_lo_n = 0;
    #2;
    ok = supply_off("VDD_CORE");
    #2;
    $display("OFF r=%h o0=%h o1=%h oz=%h ol=%h oa=%h olo=%h", u_dut.r, o0, o1, oz, ol, oa, olo);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("iso_clamp_off.sv", sv, kIsoAllModesUpf);
  EXPECT_NE(out.sim.stdout_text.find("PRE o0=a5 o1=a5 oz=a5 ol=a5 oa=a5 olo=a5"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("OFF r=xx o0=00 o1=ff oz=zz ol=a5 oa=00 olo=ff"),
            std::string::npos)
      << out.sim.stdout_text;
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation), 0u);
}

TEST(SvppUpfPasimTest, IsoClampAllModesOffToFullOn) {
  const std::string sv = std::string(kIsoAllModesRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       iso_hi = 0;
  logic       iso_lo_n = 1;
  logic [7:0] din = 8'h3C;
  logic [7:0] o0, o1, oz, ol, oa, olo;
  bit         ok;

  iso_blk u_dut(.clk(clk), .din(din), .out_zero(o0), .out_one(o1), .out_z(oz),
                .out_latch(ol), .out_any(oa), .out_low_sense(olo));
  always #5 clk = ~clk;

  initial begin
    #7;
    iso_hi = 1;
    iso_lo_n = 0;
    #2 ok = supply_off("VDD_CORE");
    #2 ok = supply_on("VDD_CORE", 1.0);
    #1;
    // Still clamped while iso_hi=1 / iso_lo_n=0 after FULL_ON.
    $display("HELD o0=%h o1=%h oz=%h ol=%h olo=%h", o0, o1, oz, ol, olo);
    din = 8'h5E;
    #6; // clk posedge re-loads r=5e while still isolated
    iso_hi = 0;
    iso_lo_n = 1;
    #2;
    $display("REL o0=%h o1=%h oz=%h ol=%h oa=%h olo=%h", o0, o1, oz, ol, oa, olo);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("iso_clamp_wake.sv", sv, kIsoAllModesUpf);
  EXPECT_NE(out.sim.stdout_text.find("HELD o0=00 o1=ff oz=zz ol=3c olo=ff"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("REL o0=5e o1=5e oz=5e ol=5e oa=5e olo=5e"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation), 0u);
}

TEST(SvppUpfPasimTest, IsoClampAllModesPartialOnAndUndetermined) {
  const std::string sv = std::string(kIsoAllModesRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       iso_hi = 0;
  logic       iso_lo_n = 1;
  logic [7:0] din = 8'hC9;
  logic [7:0] o0, o1, oz, ol, oa, olo;
  bit         ok;

  iso_blk u_dut(.clk(clk), .din(din), .out_zero(o0), .out_one(o1), .out_z(oz),
                .out_latch(ol), .out_any(oa), .out_low_sense(olo));
  always #5 clk = ~clk;

  initial begin
    #7;
    iso_hi = 1;
    iso_lo_n = 0;
    #2 ok = supply_partial_on("VDD_CORE", 0.6);
    #2;
    $display("PARTIAL r=%h o0=%h o1=%h oz=%h ol=%h olo=%h", u_dut.r, o0, o1, oz, ol, olo);
    ok = supply_undetermined("VDD_CORE");
    #2;
    $display("UNDET r=%h o0=%h o1=%h oz=%h ol=%h olo=%h", u_dut.r, o0, o1, oz, ol, olo);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("iso_clamp_partial_undet.sv", sv, kIsoAllModesUpf);
  EXPECT_NE(out.sim.stdout_text.find("PARTIAL r=xx o0=00 o1=ff oz=zz ol=c9 olo=ff"),
            std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("UNDET r=xx o0=00 o1=ff oz=zz ol=c9 olo=ff"),
            std::string::npos)
      << out.sim.stdout_text;
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation), 0u);
}

TEST(SvppUpfPasimTest, IsoClampAllModesMultiDomainPst) {
  constexpr const char* kSv = R"sv(
module blk(input logic clk, input logic [7:0] din, output logic [7:0] y0, output logic [7:0] y1);
  logic [7:0] r;
  always_ff @(posedge clk) r <= din;
  assign y0 = r;
  assign y1 = r;
endmodule

module top;
  import UPF::*;
  logic       clk = 0;
  logic       iso_a = 0;
  logic       iso_b_n = 1;
  logic [7:0] ya0, ya1, yb0, yb1;
  bit         ok;

  blk u_a(.clk(clk), .din(8'h42), .y0(ya0), .y1(ya1));
  blk u_b(.clk(clk), .din(8'h9E), .y0(yb0), .y1(yb1));
  always #5 clk = ~clk;

  initial begin
    #7;
    iso_a = 1;
    #2 ok = supply_off("VDD_A");
    #2;
    $display("A_OFF a=%h/%h b=%h/%h", ya0, ya1, yb0, yb1);
    iso_b_n = 0;
    #2 ok = supply_off("VDD_B");
    #2;
    $display("BOTH_OFF a=%h/%h b=%h/%h", ya0, ya1, yb0, yb1);
    $finish;
  end
endmodule
)sv";

  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_AO
create_supply_port VDD_A
create_supply_port VDD_B
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_A
create_supply_net VDD_B
create_supply_net VSS
connect_supply_net VDD_AO -ports {VDD_AO}
connect_supply_net VDD_A  -ports {VDD_A}
connect_supply_net VDD_B  -ports {VDD_B}
connect_supply_net VSS    -ports {VSS}
add_port_state VDD_AO -state {ON 1.0}
add_port_state VDD_A  -state {ON 1.0} -state {OFF off}
add_port_state VDD_B  -state {ON 1.0} -state {OFF off}
add_port_state VSS    -state {GND 0.0}
create_supply_set SS_AO -function {power VDD_AO} -function {ground VSS}
create_supply_set SS_A  -function {power VDD_A}  -function {ground VSS}
create_supply_set SS_B  -function {power VDD_B}  -function {ground VSS}
create_power_domain PD_AO -include_scope  -supply {primary SS_AO}
create_power_domain PD_A  -elements {u_a} -supply {primary SS_A}
create_power_domain PD_B  -elements {u_b} -supply {primary SS_B}
set_isolation ISO_A0 -domain PD_A -isolation_supply_set SS_AO -clamp_value 0 -elements {u_a.y0}
set_isolation_control ISO_A0 -domain PD_A -isolation_signal iso_a -isolation_sense high
set_isolation ISO_AL -domain PD_A -isolation_supply_set SS_AO -clamp_value latch -elements {u_a.y1}
set_isolation_control ISO_AL -domain PD_A -isolation_signal iso_a -isolation_sense high
set_isolation ISO_B1 -domain PD_B -isolation_supply_set SS_AO -clamp_value 1 -elements {u_b.y0}
set_isolation_control ISO_B1 -domain PD_B -isolation_signal iso_b_n -isolation_sense low
set_isolation ISO_BZ -domain PD_B -isolation_supply_set SS_AO -clamp_value z -elements {u_b.y1}
set_isolation_control ISO_BZ -domain PD_B -isolation_signal iso_b_n -isolation_sense low
create_pst PST_AB -supplies {VDD_AO VDD_A VDD_B}
add_pst_state S_ALL   -pst PST_AB -state {ON ON ON}
add_pst_state S_A_OFF -pst PST_AB -state {ON OFF ON}
add_pst_state S_SLEEP -pst PST_AB -state {ON OFF OFF}
)upf";

  const auto out = RunPasim("iso_clamp_multi.sv", kSv, kUpf);
  EXPECT_NE(out.sim.stdout_text.find("A_OFF a=00/42 b=9e/9e"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("BOTH_OFF a=00/42 b=ff/zz"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation), 0u);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation), 0u);
}

// =============================================================================
// 4. Isolation Enable/Disable Sequencing Protocol Assertions (4 Transitions)
// =============================================================================

constexpr const char* kIsoSeqUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_AO
create_supply_port VDD_CORE
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_CORE
create_supply_net VSS
connect_supply_net VDD_AO   -ports {VDD_AO}
connect_supply_net VDD_CORE -ports {VDD_CORE}
connect_supply_net VSS      -ports {VSS}
add_port_state VDD_AO   -state {ON 1.0}
add_port_state VDD_CORE -state {ON 1.0} -state {PARTIAL 0.6} -state {OFF off}
add_port_state VSS      -state {GND 0.0}
create_supply_set SS_AO   -function {power VDD_AO}   -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_CORE} -function {ground VSS}
create_power_domain PD_AO   -include_scope    -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_dut} -supply {primary SS_CORE}
set_isolation ISO_OUT -domain PD_CORE -isolation_supply_set SS_AO -clamp_value 0 -elements {u_dut.dout}
set_isolation_control ISO_OUT -domain PD_CORE -isolation_signal iso_en -isolation_sense high
)upf";

constexpr const char* kIsoSeqDut = R"sv(
module core_out(input logic [7:0] din, output logic [7:0] dout);
  assign dout = din;
endmodule
)sv";

TEST(SvppUpfPasimTest, IsoEnableSequenceFullOnToOff) {
  // Clean sequence: assert iso_en BEFORE shutoff -> 0 violations.
  const std::string clean_sv = std::string(kIsoSeqDut) + R"sv(
module top;
  import UPF::*;
  logic iso_en = 0;
  logic [7:0] dout, sink;
  bit ok;
  core_out u_dut(.din(8'hA5), .dout(dout));
  always_comb sink = dout;
  initial begin
    #2 iso_en = 1;
    #2 ok = supply_off("VDD_CORE");
    #2 $display("CLEAN sink=%h", sink);
    $finish;
  end
endmodule
)sv";
  const auto clean = RunPasim("iso_seq_off_clean.sv", clean_sv, kIsoSeqUpf);
  EXPECT_NE(clean.sim.stdout_text.find("CLEAN sink=00"), std::string::npos);
  EXPECT_EQ(CountEvents(clean.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation), 0u);

  // Illegal sequence: shut off PD_CORE while iso_en == 0 -> violation emitted!
  const std::string bad_sv = std::string(kIsoSeqDut) + R"sv(
module top;
  import UPF::*;
  logic iso_en = 0;
  logic [7:0] dout, sink;
  bit ok;
  core_out u_dut(.din(8'hA5), .dout(dout));
  always_comb sink = dout;
  initial begin
    #2 ok = supply_off("VDD_CORE");
    #2 $display("BAD sink=%h", sink);
    $finish;
  end
endmodule
)sv";
  const auto bad = RunPasim("iso_seq_off_bad.sv", bad_sv, kIsoSeqUpf);
  EXPECT_NE(bad.sim.stdout_text.find("BAD sink=xx"), std::string::npos);
  EXPECT_GE(
      CountEvents(bad.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation, "PD_CORE"), 1u);
}

TEST(SvppUpfPasimTest, IsoEnableSequenceOffToFullOn) {
  // Clean wake: power FULL_ON first, THEN deassert iso_en -> 0 violations.
  const std::string clean_sv = std::string(kIsoSeqDut) + R"sv(
module top;
  import UPF::*;
  logic iso_en = 0;
  logic [7:0] dout, sink;
  bit ok;
  core_out u_dut(.din(8'h5A), .dout(dout));
  always_comb sink = dout;
  initial begin
    #2 iso_en = 1;
    #2 ok = supply_off("VDD_CORE");
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 iso_en = 0;
    #2 $finish;
  end
endmodule
)sv";
  const auto clean = RunPasim("iso_seq_wake_clean.sv", clean_sv, kIsoSeqUpf);
  EXPECT_EQ(CountEvents(clean.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation), 0u);

  // Illegal wake: deassert iso_en BEFORE PD_CORE returns FULL_ON -> violation emitted!
  const std::string bad_sv = std::string(kIsoSeqDut) + R"sv(
module top;
  import UPF::*;
  logic iso_en = 0;
  logic [7:0] dout, sink;
  bit ok;
  core_out u_dut(.din(8'h5A), .dout(dout));
  always_comb sink = dout;
  initial begin
    #2 iso_en = 1;
    #2 ok = supply_off("VDD_CORE");
    #2 iso_en = 0; // Illegal early deassertion while PD_CORE is still OFF!
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 $finish;
  end
endmodule
)sv";
  const auto bad = RunPasim("iso_seq_wake_bad.sv", bad_sv, kIsoSeqUpf);
  EXPECT_GE(
      CountEvents(bad.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation, "PD_CORE"), 1u);
}

TEST(SvppUpfPasimTest, IsoEnableSequencePartialOnAndUndetermined) {
  // Clean sequence across PARTIAL_ON -> UNDETERMINED -> FULL_ON -> iso_en=0.
  const std::string clean_sv = std::string(kIsoSeqDut) + R"sv(
module top;
  import UPF::*;
  logic iso_en = 0;
  logic [7:0] dout, sink;
  bit ok;
  core_out u_dut(.din(8'h77), .dout(dout));
  always_comb sink = dout;
  initial begin
    #2 iso_en = 1;
    #2 ok = supply_partial_on("VDD_CORE", 0.6);
    #2 ok = supply_undetermined("VDD_CORE");
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 iso_en = 0;
    #2 $finish;
  end
endmodule
)sv";
  const auto clean = RunPasim("iso_seq_pu_clean.sv", clean_sv, kIsoSeqUpf);
  EXPECT_EQ(CountEvents(clean.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation), 0u);

  // Illegal: release iso_en while domain is still PARTIAL_ON!
  const std::string bad_sv = std::string(kIsoSeqDut) + R"sv(
module top;
  import UPF::*;
  logic iso_en = 0;
  logic [7:0] dout, sink;
  bit ok;
  core_out u_dut(.din(8'h77), .dout(dout));
  always_comb sink = dout;
  initial begin
    #2 iso_en = 1;
    #2 ok = supply_partial_on("VDD_CORE", 0.6);
    #2 iso_en = 0; // Early deassertion while still PARTIAL_ON!
    #2 ok = supply_undetermined("VDD_CORE");
    #2 $finish;
  end
endmodule
)sv";
  const auto bad = RunPasim("iso_seq_pu_bad.sv", bad_sv, kIsoSeqUpf);
  EXPECT_GE(
      CountEvents(bad.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation, "PD_CORE"), 1u);
}

TEST(SvppUpfPasimTest, IsoEnableSequenceMultiDomainPst) {
  const std::string sv = std::string(kIsoSeqDut) + R"sv(
module top;
  import UPF::*;
  logic iso_a = 0;
  logic iso_b = 0;
  logic [7:0] da, db, sa, sb;
  bit ok;
  core_out u_a(.din(8'h11), .dout(da));
  core_out u_b(.din(8'h22), .dout(db));
  always_comb sa = da;
  always_comb sb = db;
  initial begin
    // PD_A properly sequenced: iso_a=1 before VDD_A off, iso_a=0 after VDD_A on.
    #2 iso_a = 1;
    #2 ok = supply_off("VDD_A");
    // PD_B violates sequencing: VDD_B off while iso_b==0!
    #2 ok = supply_off("VDD_B");
    #2 ok = supply_on("VDD_A", 1.0);
    #2 iso_a = 0;
    #2 ok = supply_on("VDD_B", 1.0);
    #2 $finish;
  end
endmodule
)sv";

  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_AO
create_supply_port VDD_A
create_supply_port VDD_B
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_A
create_supply_net VDD_B
create_supply_net VSS
connect_supply_net VDD_AO -ports {VDD_AO}
connect_supply_net VDD_A  -ports {VDD_A}
connect_supply_net VDD_B  -ports {VDD_B}
connect_supply_net VSS    -ports {VSS}
add_port_state VDD_AO -state {ON 1.0}
add_port_state VDD_A  -state {ON 1.0} -state {OFF off}
add_port_state VDD_B  -state {ON 1.0} -state {OFF off}
add_port_state VSS    -state {GND 0.0}
create_supply_set SS_AO -function {power VDD_AO} -function {ground VSS}
create_supply_set SS_A  -function {power VDD_A}  -function {ground VSS}
create_supply_set SS_B  -function {power VDD_B}  -function {ground VSS}
create_power_domain PD_AO -include_scope  -supply {primary SS_AO}
create_power_domain PD_A  -elements {u_a} -supply {primary SS_A}
create_power_domain PD_B  -elements {u_b} -supply {primary SS_B}
set_isolation ISO_A -domain PD_A -isolation_supply_set SS_AO -clamp_value 0 -elements {u_a.dout}
set_isolation_control ISO_A -domain PD_A -isolation_signal iso_a -isolation_sense high
set_isolation ISO_B -domain PD_B -isolation_supply_set SS_AO -clamp_value 0 -elements {u_b.dout}
set_isolation_control ISO_B -domain PD_B -isolation_signal iso_b -isolation_sense high
create_pst PST_SEQ -supplies {VDD_AO VDD_A VDD_B}
add_pst_state S_ALL   -pst PST_SEQ -state {ON ON ON}
add_pst_state S_A_OFF -pst PST_SEQ -state {ON OFF ON}
add_pst_state S_BOTH  -pst PST_SEQ -state {ON OFF OFF}
add_pst_state S_B_OFF -pst PST_SEQ -state {ON ON OFF}
)upf";

  const auto out = RunPasim("iso_seq_multi.sv", sv, kUpf);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation, "PD_A"),
            0u);
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kCrossDomainViolation, "PD_B"),
            1u);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation), 0u);
}

}  // namespace
