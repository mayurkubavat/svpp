// =============================================================================
// tests/sim/svpp_upf_retention_shifter_test.cpp — IEEE 1801-2018 Dynamic PA-Sim:
//   * Retention Register Balloon-Latch Save/Restore & Conflict Corruption
//   * Runtime Level-Shifter Voltage-Crossing & Supply Corruption
//   * IEEE 1801 §7.4 Built-In `import UPF::*;` Package API & Runtime PST Checking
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
                     svpp::sim::LpCheckerCallback checker_cb = {},
                     std::string_view checker_mod = {}) {
  auto design = svpp::frontend::CompileString(std::string(sv_name), std::string(sv_src));
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }
  svpp::sim::LpOptions opts;
  opts.upf_inline = std::string(upf_src);
  opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  opts.seed = 0x1801u;
  auto lp = svpp::lp::CreateLpEngine(opts);
  EXPECT_NE(lp, nullptr);
  if (checker_cb && !checker_mod.empty()) {
    lp->RegisterBindCheckerHook(checker_mod, std::move(checker_cb));
  }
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
// 5. Retention Register Balloon-Latch Save/Restore (4 Transitions)
// =============================================================================

constexpr const char* kRetRtl = R"sv(
module ret_blk(
  input  logic       clk,
  input  logic       rst_n,
  input  logic [7:0] din,
  output logic [7:0] reg_norm,
  output logic [7:0] reg_ret
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      reg_norm <= 8'h00;
      reg_ret  <= 8'h00;
    end else begin
      reg_norm <= din;
      reg_ret  <= din ^ 8'h5A;
    end
  end
endmodule
)sv";

constexpr const char* kRetBaseUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_AO
create_supply_port VDD_RET
create_supply_port VDD_CORE
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_RET
create_supply_net VDD_CORE
create_supply_net VSS

connect_supply_net VDD_AO   -ports {VDD_AO}
connect_supply_net VDD_RET  -ports {VDD_RET}
connect_supply_net VDD_CORE -ports {VDD_CORE}
connect_supply_net VSS      -ports {VSS}

add_port_state VDD_AO   -state {ON 1.0}
add_port_state VDD_RET  -state {ON 0.9} -state {LOW 0.7} -state {OFF off}
add_port_state VDD_CORE -state {ON 1.0} -state {PARTIAL 0.6} -state {OFF off}
add_port_state VSS      -state {GND 0.0}

create_supply_set SS_AO   -function {power VDD_AO}   -function {ground VSS}
create_supply_set SS_RET  -function {power VDD_RET}  -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_CORE} -function {ground VSS}

create_power_domain PD_AO   -include_scope    -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_dut} -supply {primary SS_CORE}

set_retention RET_CORE -domain PD_CORE -retention_supply_set SS_RET \
  -elements {u_dut.reg_ret}
set_retention_control RET_CORE -domain PD_CORE \
  -save_signal {ret_save posedge} -restore_signal {ret_restore posedge}
)upf";

TEST(SvppUpfRetentionShifterTest, RetSaveRestoreOkFullOnToOff) {
  const std::string sv = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       rst_n = 1;
  logic       ret_save = 0;
  logic       ret_restore = 0;
  logic [7:0] reg_norm, reg_ret;
  bit         ok;

  ret_blk u_dut(.clk(clk), .rst_n(rst_n), .din(8'hA5), .reg_norm(reg_norm), .reg_ret(reg_ret));

  initial begin
    #2 clk = 1; #2 clk = 0; // norm=a5, ret=ff
    $display("PRE norm=%h ret=%h", u_dut.reg_norm, u_dut.reg_ret);
    #2 ret_save = 1;
    #2 ret_save = 0;
    #2 ok = supply_off("VDD_CORE");
    #2;
    $display("OFF norm=%h ret=%h", u_dut.reg_norm, u_dut.reg_ret);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("ret_ok_off.sv", sv, kRetBaseUpf);
  EXPECT_NE(out.sim.stdout_text.find("PRE norm=a5 ret=ff"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("OFF norm=xx ret=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionSave, "PD_CORE"), 1u);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionHazard), 0u);
  bool found_valid = false;
  for (const auto& d : out.summary.domains) {
    if (d.name == "PD_CORE") {
      found_valid = d.retention_valid;
    }
  }
  EXPECT_TRUE(found_valid);
}

TEST(SvppUpfRetentionShifterTest, RetSaveRestoreOkOffToFullOn) {
  const std::string sv = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       rst_n = 1;
  logic       ret_save = 0;
  logic       ret_restore = 0;
  logic [7:0] reg_norm, reg_ret;
  bit         ok;

  ret_blk u_dut(.clk(clk), .rst_n(rst_n), .din(8'hC6), .reg_norm(reg_norm), .reg_ret(reg_ret));

  initial begin
    #2 clk = 1; #2 clk = 0; // norm=c6, ret=9c
    #2 ret_save = 1; #2 ret_save = 0;
    #2 ok = supply_off("VDD_CORE");
    #2 $display("OFF norm=%h ret=%h", u_dut.reg_norm, u_dut.reg_ret);
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 $display("WAKE_PRE norm=%h ret=%h", u_dut.reg_norm, u_dut.reg_ret);
    #2 ret_restore = 1; #2 ret_restore = 0;
    #2 $display("RESTORED norm=%h ret=%h", u_dut.reg_norm, u_dut.reg_ret);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("ret_ok_wake.sv", sv, kRetBaseUpf);
  EXPECT_NE(out.sim.stdout_text.find("OFF norm=xx ret=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("WAKE_PRE norm=xx ret=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("RESTORED norm=xx ret=9c"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionRestore, "PD_CORE"),
            1u);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionHazard), 0u);
}

TEST(SvppUpfRetentionShifterTest, RetSaveRestoreOkPartialOnAndUndetermined) {
  const std::string sv = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       rst_n = 1;
  logic       ret_save = 0;
  logic       ret_restore = 0;
  logic [7:0] reg_norm, reg_ret;
  bit         ok;

  ret_blk u_dut(.clk(clk), .rst_n(rst_n), .din(8'h39), .reg_norm(reg_norm), .reg_ret(reg_ret));

  initial begin
    #2 clk = 1; #2 clk = 0; // norm=39, ret=63
    #2 ret_save = 1; #2 ret_save = 0;
    #2 ok = supply_partial_on("VDD_CORE", 0.6);
    #2 $display("PARTIAL norm=%h ret=%h", u_dut.reg_norm, u_dut.reg_ret);
    #2 ok = supply_undetermined("VDD_CORE");
    #2 $display("UNDET norm=%h ret=%h", u_dut.reg_norm, u_dut.reg_ret);
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 ret_restore = 1; #2 ret_restore = 0;
    #2 $display("RESTORED norm=%h ret=%h", u_dut.reg_norm, u_dut.reg_ret);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("ret_ok_partial_undet.sv", sv, kRetBaseUpf);
  EXPECT_NE(out.sim.stdout_text.find("PARTIAL norm=xx ret=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("UNDET norm=xx ret=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("RESTORED norm=xx ret=63"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionHazard), 0u);
}

TEST(SvppUpfRetentionShifterTest, RetSaveRestoreOkMultiDomainPst) {
  const std::string sv = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic       clk = 0;
  logic       rst_n = 1;
  logic       save_cpu = 0, rest_cpu = 0;
  logic       save_dsp = 0, rest_dsp = 0;
  logic [7:0] nc, rc, nd, rd;
  bit         ok;

  ret_blk u_cpu(.clk(clk), .rst_n(rst_n), .din(8'h12), .reg_norm(nc), .reg_ret(rc));
  ret_blk u_dsp(.clk(clk), .rst_n(rst_n), .din(8'h34), .reg_norm(nd), .reg_ret(rd));

  initial begin
    #2 clk = 1; #2 clk = 0; // cpu ret=48, dsp ret=6e
    #2 save_cpu = 1; #2 save_cpu = 0;
    #2 ok = supply_off("VDD_CPU");
    #2 save_dsp = 1; #2 save_dsp = 0;
    #2 ok = supply_off("VDD_DSP");
    #2 $display("BOTH_OFF cpu=%h/%h dsp=%h/%h", u_cpu.reg_norm, u_cpu.reg_ret, u_dsp.reg_norm, u_dsp.reg_ret);
    #2 ok = supply_on("VDD_CPU", 1.0);
    #2 rest_cpu = 1; #2 rest_cpu = 0;
    #2 ok = supply_on("VDD_DSP", 1.0);
    #2 rest_dsp = 1; #2 rest_dsp = 0;
    #2 $display("REST cpu=%h/%h dsp=%h/%h", u_cpu.reg_norm, u_cpu.reg_ret, u_dsp.reg_norm, u_dsp.reg_ret);
    $finish;
  end
endmodule
)sv";

  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_AO
create_supply_port VDD_CPU
create_supply_port VDD_DSP
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_CPU
create_supply_net VDD_DSP
create_supply_net VSS
connect_supply_net VDD_AO  -ports {VDD_AO}
connect_supply_net VDD_CPU -ports {VDD_CPU}
connect_supply_net VDD_DSP -ports {VDD_DSP}
connect_supply_net VSS     -ports {VSS}
add_port_state VDD_AO  -state {ON 1.0}
add_port_state VDD_CPU -state {ON 1.0} -state {OFF off}
add_port_state VDD_DSP -state {ON 1.0} -state {OFF off}
add_port_state VSS     -state {GND 0.0}
create_supply_set SS_AO  -function {power VDD_AO}  -function {ground VSS}
create_supply_set SS_CPU -function {power VDD_CPU} -function {ground VSS}
create_supply_set SS_DSP -function {power VDD_DSP} -function {ground VSS}
create_power_domain PD_AO  -include_scope    -supply {primary SS_AO}
create_power_domain PD_CPU -elements {u_cpu} -supply {primary SS_CPU}
create_power_domain PD_DSP -elements {u_dsp} -supply {primary SS_DSP}
set_retention RET_CPU -domain PD_CPU -retention_supply_set SS_AO -elements {u_cpu.reg_ret}
set_retention_control RET_CPU -domain PD_CPU -save_signal {save_cpu posedge} -restore_signal {rest_cpu posedge}
set_retention RET_DSP -domain PD_DSP -retention_supply_set SS_AO -elements {u_dsp.reg_ret}
set_retention_control RET_DSP -domain PD_DSP -save_signal {save_dsp posedge} -restore_signal {rest_dsp posedge}
create_pst PST_RET -supplies {VDD_AO VDD_CPU VDD_DSP}
add_pst_state S_ALL     -pst PST_RET -state {ON ON ON}
add_pst_state S_CPU_OFF -pst PST_RET -state {ON OFF ON}
add_pst_state S_SLEEP   -pst PST_RET -state {ON OFF OFF}
add_pst_state S_DSP_OFF -pst PST_RET -state {ON ON OFF}
)upf";

  const auto out = RunPasim("ret_ok_multi.sv", sv, kUpf);
  EXPECT_NE(out.sim.stdout_text.find("BOTH_OFF cpu=xx/xx dsp=xx/xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("REST cpu=xx/48 dsp=xx/6e"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionHazard), 0u);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation), 0u);
}

// =============================================================================
// 6. Retention Conflict Corruption (4 Transitions)
// =============================================================================

TEST(SvppUpfRetentionShifterTest, RetConflictCorruptFullOnToOff) {
  // Case A: Save while primary is OFF -> kRetentionHazard + corrupted X after wake.
  const std::string sv_save_off = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0, rst_n = 1, ret_save = 0, ret_restore = 0;
  logic [7:0] reg_norm, reg_ret;
  bit ok;
  ret_blk u_dut(.clk(clk), .rst_n(rst_n), .din(8'hA5), .reg_norm(reg_norm), .reg_ret(reg_ret));
  initial begin
    #2 clk = 1; #2 clk = 0;
    #2 ok = supply_off("VDD_CORE");
    #2 ret_save = 1; #2 ret_save = 0; // Illegal save while primary OFF!
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 ret_restore = 1; #2 ret_restore = 0;
    #2 $display("SAVE_OFF ret=%h", u_dut.reg_ret);
    $finish;
  end
endmodule
)sv";
  const auto r1 = RunPasim("ret_conf_save_off.sv", sv_save_off, kRetBaseUpf);
  EXPECT_NE(r1.sim.stdout_text.find("SAVE_OFF ret=xx"), std::string::npos) << r1.sim.stdout_text;
  EXPECT_GE(CountEvents(r1.summary, svpp::sim::LpDomainEventKind::kRetentionHazard, "PD_CORE"), 1u);

  // Case B: Retention supply VDD_RET drops OFF after valid save -> corrupts balloon latch to X!
  const std::string sv_ret_off = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0, rst_n = 1, ret_save = 0, ret_restore = 0;
  logic [7:0] reg_norm, reg_ret;
  bit ok;
  ret_blk u_dut(.clk(clk), .rst_n(rst_n), .din(8'hA5), .reg_norm(reg_norm), .reg_ret(reg_ret));
  initial begin
    #2 clk = 1; #2 clk = 0;
    #2 ret_save = 1; #2 ret_save = 0;
    #2 ok = supply_off("VDD_CORE");
    #2 ok = supply_off("VDD_RET"); // Retention rail drops OFF -> balloon latch corrupted!
    #2 ok = supply_on("VDD_RET", 0.9);
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 ret_restore = 1; #2 ret_restore = 0;
    #2 $display("RET_SUP_OFF ret=%h", u_dut.reg_ret);
    $finish;
  end
endmodule
)sv";
  const auto r2 = RunPasim("ret_conf_sup_off.sv", sv_ret_off, kRetBaseUpf);
  EXPECT_NE(r2.sim.stdout_text.find("RET_SUP_OFF ret=xx"), std::string::npos) << r2.sim.stdout_text;
  EXPECT_GE(CountEvents(r2.summary, svpp::sim::LpDomainEventKind::kRetentionHazard, "PD_CORE"), 1u);
}

TEST(SvppUpfRetentionShifterTest, RetConflictCorruptOffToFullOn) {
  // Case A: Restore triggered while primary supply is still OFF -> kRetentionHazard + X!
  const std::string sv_rest_off = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0, rst_n = 1, ret_save = 0, ret_restore = 0;
  logic [7:0] reg_norm, reg_ret;
  bit ok;
  ret_blk u_dut(.clk(clk), .rst_n(rst_n), .din(8'h55), .reg_norm(reg_norm), .reg_ret(reg_ret));
  initial begin
    #2 clk = 1; #2 clk = 0;
    #2 ret_save = 1; #2 ret_save = 0;
    #2 ok = supply_off("VDD_CORE");
    #2 ret_restore = 1; #2 ret_restore = 0; // Illegal restore while primary still OFF!
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 $display("REST_OFF ret=%h", u_dut.reg_ret);
    $finish;
  end
endmodule
)sv";
  const auto r1 = RunPasim("ret_conf_rest_off.sv", sv_rest_off, kRetBaseUpf);
  EXPECT_NE(r1.sim.stdout_text.find("REST_OFF ret=xx"), std::string::npos) << r1.sim.stdout_text;
  EXPECT_GE(CountEvents(r1.summary, svpp::sim::LpDomainEventKind::kRetentionHazard, "PD_CORE"), 1u);

  // Case B: Simultaneous save + restore conflict after wake -> kRetentionHazard + X!
  const std::string sv_sim_sr = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0, rst_n = 1, ret_save = 0, ret_restore = 0;
  logic [7:0] reg_norm, reg_ret;
  bit ok;
  ret_blk u_dut(.clk(clk), .rst_n(rst_n), .din(8'h55), .reg_norm(reg_norm), .reg_ret(reg_ret));
  initial begin
    #2 clk = 1; #2 clk = 0;
    #2 ret_save = 1; #2 ret_save = 0;
    #2 ok = supply_off("VDD_CORE");
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 ret_save = 1; ret_restore = 1; // Simultaneous save & restore conflict!
    #2 ret_save = 0; ret_restore = 0;
    #2 $display("SIM_SR ret=%h", u_dut.reg_ret);
    $finish;
  end
endmodule
)sv";
  const auto r2 = RunPasim("ret_conf_sim_sr.sv", sv_sim_sr, kRetBaseUpf);
  EXPECT_NE(r2.sim.stdout_text.find("SIM_SR ret=xx"), std::string::npos) << r2.sim.stdout_text;
  EXPECT_GE(CountEvents(r2.summary, svpp::sim::LpDomainEventKind::kRetentionHazard, "PD_CORE"), 1u);
}

TEST(SvppUpfRetentionShifterTest, RetConflictCorruptPartialOnAndUndetermined) {
  // Retention rail brownout (PARTIAL_ON 0.4V < 0.7V floor) and UNDETERMINED corrupt retained state!
  const std::string sv = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0, rst_n = 1, ret_save = 0, ret_restore = 0;
  logic [7:0] reg_norm, reg_ret;
  bit ok;
  ret_blk u_dut(.clk(clk), .rst_n(rst_n), .din(8'h88), .reg_norm(reg_norm), .reg_ret(reg_ret));
  initial begin
    #2 clk = 1; #2 clk = 0;
    #2 ret_save = 1; #2 ret_save = 0;
    #2 ok = supply_partial_on("VDD_CORE", 0.6);
    #2 ok = supply_partial_on("VDD_RET", 0.4); // Brownout below 0.7V floor -> hazard!
    #2 ok = supply_undetermined("VDD_RET");
    #2 ok = supply_on("VDD_RET", 0.9);
    #2 ok = supply_on("VDD_CORE", 1.0);
    #2 ret_restore = 1; #2 ret_restore = 0;
    #2 $display("BROWNOUT ret=%h", u_dut.reg_ret);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("ret_conf_brownout.sv", sv, kRetBaseUpf);
  EXPECT_NE(out.sim.stdout_text.find("BROWNOUT ret=xx"), std::string::npos) << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionHazard, "PD_CORE"),
            1u);
}

TEST(SvppUpfRetentionShifterTest, RetConflictCorruptMultiDomainPst) {
  // Illegal clock & async-reset toggle during active retention/save in PD_CPU while PD_DSP is clean
  const std::string sv = std::string(kRetRtl) + R"sv(
module top;
  import UPF::*;
  logic clk_cpu = 0, rst_cpu_n = 1, save_cpu = 0, rest_cpu = 0;
  logic clk_dsp = 0, rst_dsp_n = 1, save_dsp = 0, rest_dsp = 0;
  logic [7:0] nc, rc, nd, rd;
  bit ok;

  ret_blk u_cpu(.clk(clk_cpu), .rst_n(rst_cpu_n), .din(8'h21), .reg_norm(nc), .reg_ret(rc));
  ret_blk u_dsp(.clk(clk_dsp), .rst_n(rst_dsp_n), .din(8'h43), .reg_norm(nd), .reg_ret(rd));

  initial begin
    #2 clk_cpu = 1; clk_dsp = 1;
    #2 clk_cpu = 0; clk_dsp = 0; // cpu ret=7b, dsp ret=19
    // Save both cleanly while clocks are LOW and rst_n is HIGH.
    #2 save_cpu = 1; save_dsp = 1;
    #2 save_cpu = 0; save_dsp = 0;
    #2 ok = supply_off("VDD_CPU"); ok = supply_off("VDD_DSP");
    // Illegal clock + async-reset glitch on PD_CPU during active retention!
    #2 clk_cpu = 1; rst_cpu_n = 0;
    #2 clk_cpu = 0; rst_cpu_n = 1;
    #2 ok = supply_on("VDD_CPU", 1.0); ok = supply_on("VDD_DSP", 1.0);
    #2 rest_cpu = 1; rest_dsp = 1;
    #2 rest_cpu = 0; rest_dsp = 0;
    #2 $display("MULTI_CONFLICT cpu=%h dsp=%h", u_cpu.reg_ret, u_dsp.reg_ret);
    $finish;
  end
endmodule
)sv";

  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_AO
create_supply_port VDD_CPU
create_supply_port VDD_DSP
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_CPU
create_supply_net VDD_DSP
create_supply_net VSS
connect_supply_net VDD_AO  -ports {VDD_AO}
connect_supply_net VDD_CPU -ports {VDD_CPU}
connect_supply_net VDD_DSP -ports {VDD_DSP}
connect_supply_net VSS     -ports {VSS}
add_port_state VDD_AO  -state {ON 1.0}
add_port_state VDD_CPU -state {ON 1.0} -state {OFF off}
add_port_state VDD_DSP -state {ON 1.0} -state {OFF off}
add_port_state VSS     -state {GND 0.0}
create_supply_set SS_AO  -function {power VDD_AO}  -function {ground VSS}
create_supply_set SS_CPU -function {power VDD_CPU} -function {ground VSS}
create_supply_set SS_DSP -function {power VDD_DSP} -function {ground VSS}
create_power_domain PD_AO  -include_scope    -supply {primary SS_AO}
create_power_domain PD_CPU -elements {u_cpu} -supply {primary SS_CPU}
create_power_domain PD_DSP -elements {u_dsp} -supply {primary SS_DSP}
set_retention RET_CPU -domain PD_CPU -retention_supply_set SS_AO -elements {u_cpu.reg_ret} \
  -save_condition {!clk_cpu && rst_cpu_n} -restore_condition {!clk_cpu && rst_cpu_n} \
  -retention_condition {!clk_cpu && rst_cpu_n}
set_retention_control RET_CPU -domain PD_CPU -save_signal {save_cpu posedge} -restore_signal {rest_cpu posedge}
set_retention RET_DSP -domain PD_DSP -retention_supply_set SS_AO -elements {u_dsp.reg_ret} \
  -save_condition {!clk_dsp && rst_dsp_n} -restore_condition {!clk_dsp && rst_dsp_n} \
  -retention_condition {!clk_dsp && rst_dsp_n}
set_retention_control RET_DSP -domain PD_DSP -save_signal {save_dsp posedge} -restore_signal {rest_dsp posedge}
create_pst PST_CONF -supplies {VDD_AO VDD_CPU VDD_DSP}
add_pst_state S_ON    -pst PST_CONF -state {ON ON ON}
add_pst_state S_SLEEP -pst PST_CONF -state {ON OFF OFF}
)upf";

  const auto out = RunPasim("ret_conf_multi.sv", sv, kUpf);
  EXPECT_NE(out.sim.stdout_text.find("MULTI_CONFLICT cpu=xx dsp=19"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionHazard, "PD_CPU"), 1u);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kRetentionHazard, "PD_DSP"), 0u);
}

// =============================================================================
// 7. Runtime Level-Shifter Voltage-Crossing Corruption (4 Transitions)
// =============================================================================

constexpr const char* kLsRtl = R"sv(
module drv_blk(input logic [7:0] din, output logic [7:0] dout);
  assign dout = din;
endmodule

module sink_blk(input logic [7:0] in_bus, output logic [7:0] out_bus);
  always_comb out_bus = in_bus + 8'd1;
endmodule
)sv";

constexpr const char* kLsTwoDomainUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_HIGH
create_supply_port VDD_LOW
create_supply_port VDD_LS
create_supply_port VSS
create_supply_net VDD_HIGH
create_supply_net VDD_LOW
create_supply_net VDD_LS
create_supply_net VSS

connect_supply_net VDD_HIGH -ports {VDD_HIGH}
connect_supply_net VDD_LOW  -ports {VDD_LOW}
connect_supply_net VDD_LS   -ports {VDD_LS}
connect_supply_net VSS      -ports {VSS}

add_port_state VDD_HIGH -state {ON_1V2 1.2} -state {LOW_0V7 0.7} -state {OFF off}
add_port_state VDD_LOW  -state {ON_0V8 0.8} -state {HI_1V4 1.4} -state {PARTIAL 0.6} -state {OFF off}
add_port_state VDD_LS   -state {ON 1.2} -state {OFF off}
add_port_state VSS      -state {GND 0.0}

create_supply_set SS_HIGH -function {power VDD_HIGH} -function {ground VSS}
create_supply_set SS_LOW  -function {power VDD_LOW}  -function {ground VSS}
create_supply_set SS_LS   -function {power VDD_LS}   -function {ground VSS}

create_power_domain PD_HIGH -include_scope   -supply {primary SS_HIGH}
create_power_domain PD_LOW  -elements {u_lo} -supply {primary SS_LOW}

set_level_shifter LS_UP -domain PD_LOW \
  -source SS_LOW -sink SS_HIGH -internal_supply_set SS_LS \
  -rule low_to_high -threshold 0.05 -applies_to outputs -elements {u_lo.dout}
)upf";

TEST(SvppUpfRetentionShifterTest, LevelShifterCrossFullOnToOff) {
  const std::string sv = std::string(kLsRtl) + R"sv(
module top;
  import UPF::*;
  logic [7:0] mid, sink_out;
  bit ok;
  drv_blk  u_lo(.din(8'h40), .dout(mid));
  sink_blk u_hi(.in_bus(mid), .out_bus(sink_out));
  initial begin
    #2 $display("VALID sink=%h", sink_out);
    // Drop shifter's own supply OFF -> crossing output MUST corrupt to X + emit violation!
    ok = supply_off("VDD_LS");
    #2 $display("LS_OFF mid=%h sink=%h", mid, sink_out);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("ls_off.sv", sv, kLsTwoDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("VALID sink=41"), std::string::npos) << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("LS_OFF mid=xx sink=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kLevelShifterViolation), 1u);
}

TEST(SvppUpfRetentionShifterTest, LevelShifterCrossOffToFullOn) {
  const std::string sv = std::string(kLsRtl) + R"sv(
module top;
  import UPF::*;
  logic [7:0] mid, sink_out;
  bit ok;
  drv_blk  u_lo(.din(8'h50), .dout(mid));
  sink_blk u_hi(.in_bus(mid), .out_bus(sink_out));
  initial begin
    #2 ok = supply_off("VDD_LS");
    #2 $display("OFF sink=%h", sink_out);
    // Restore shifter supply FULL_ON -> crossing recovers cleanly to 0x51!
    ok = supply_on("VDD_LS", 1.2);
    #2 $display("RECOV sink=%h", sink_out);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("ls_wake.sv", sv, kLsTwoDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("OFF sink=xx"), std::string::npos) << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("RECOV sink=51"), std::string::npos) << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kLevelShifterViolation), 1u);
}

TEST(SvppUpfRetentionShifterTest, LevelShifterCrossPartialOnAndUndetermined) {
  const std::string sv = std::string(kLsRtl) + R"sv(
module top;
  import UPF::*;
  logic [7:0] mid, sink_out;
  bit ok;
  drv_blk  u_lo(.din(8'h20), .dout(mid));
  sink_blk u_hi(.in_bus(mid), .out_bus(sink_out));
  initial begin
    #2 $display("INIT sink=%h", sink_out);
    // PARTIAL_ON 1.1V -> 0.7V violates low_to_high rule -> corrupts crossing to X!
    ok = supply_on("VDD_HIGH", 0.7);
    ok = supply_partial_on("VDD_LOW", 1.1);
    #2 $display("RULE_VIOL sink=%h", sink_out);
    // Restore valid voltages -> recovers cleanly, then drop VDD_LS to UNDETERMINED -> X!
    ok = supply_on("VDD_HIGH", 1.2);
    ok = supply_on("VDD_LOW", 0.8);
    #2 $display("CLEAN2 sink=%h", sink_out);
    ok = supply_undetermined("VDD_LS");
    #2 $display("UNDET sink=%h", sink_out);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("ls_partial_undet.sv", sv, kLsTwoDomainUpf);
  EXPECT_NE(out.sim.stdout_text.find("INIT sink=21"), std::string::npos) << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("RULE_VIOL sink=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("CLEAN2 sink=21"), std::string::npos) << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("UNDET sink=xx"), std::string::npos) << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kLevelShifterViolation), 2u);
}

TEST(SvppUpfRetentionShifterTest, LevelShifterCrossMultiDomainPst) {
  const std::string sv = std::string(kLsRtl) + R"sv(
module top;
  import UPF::*;
  logic [7:0] m_up, m_dn, m_bi, s_up, s_dn, s_bi;
  bit ok;
  drv_blk  u_low  (.din(8'h10), .dout(m_up));
  drv_blk  u_high (.din(8'h30), .dout(m_dn));
  drv_blk  u_both (.din(8'h60), .dout(m_bi));
  sink_blk u_s1   (.in_bus(m_up), .out_bus(s_up));
  sink_blk u_s2   (.in_bus(m_dn), .out_bus(s_dn));
  sink_blk u_s3   (.in_bus(m_bi), .out_bus(s_bi));
  initial begin
    #2 $display("NOM up=%h dn=%h bi=%h", s_up, s_dn, s_bi);
    // Raise VDD_LOW to 1.3V (above VDD_MID 1.0V): violates low_to_high (u_low),
    // while high_to_low (u_high 1.2->1.0) and both (u_both 1.3->1.0) remain valid!
    ok = supply_on("VDD_LOW", 1.3);
    #2 $display("DVFS up=%h dn=%h bi=%h", s_up, s_dn, s_bi);
    $finish;
  end
endmodule
)sv";

  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_MID
create_supply_port VDD_LOW
create_supply_port VDD_HIGH
create_supply_port VSS
create_supply_net VDD_MID
create_supply_net VDD_LOW
create_supply_net VDD_HIGH
create_supply_net VSS
connect_supply_net VDD_MID  -ports {VDD_MID}
connect_supply_net VDD_LOW  -ports {VDD_LOW}
connect_supply_net VDD_HIGH -ports {VDD_HIGH}
connect_supply_net VSS      -ports {VSS}
add_port_state VDD_MID  -state {ON_1V0 1.0}
add_port_state VDD_LOW  -state {ON_0V8 0.8} -state {BOOST_1V3 1.3}
add_port_state VDD_HIGH -state {ON_1V2 1.2}
add_port_state VSS      -state {GND 0.0}
create_supply_set SS_MID  -function {power VDD_MID}  -function {ground VSS}
create_supply_set SS_LOW  -function {power VDD_LOW}  -function {ground VSS}
create_supply_set SS_HIGH -function {power VDD_HIGH} -function {ground VSS}
create_power_domain PD_MID  -include_scope           -supply {primary SS_MID}
create_power_domain PD_LOW  -elements {u_low}        -supply {primary SS_LOW}
create_power_domain PD_HIGH -elements {u_high}       -supply {primary SS_HIGH}
create_power_domain PD_BOTH -elements {u_both}       -supply {primary SS_LOW}
set_level_shifter LS_L2H -domain PD_LOW  -source SS_LOW  -sink SS_MID -rule low_to_high -elements {u_low.dout}
set_level_shifter LS_H2L -domain PD_HIGH -source SS_HIGH -sink SS_MID -rule high_to_low -elements {u_high.dout}
set_level_shifter LS_BI  -domain PD_BOTH -source SS_LOW  -sink SS_MID -rule both        -elements {u_both.dout}
create_pst PST_DVFS -supplies {VDD_MID VDD_LOW VDD_HIGH}
add_pst_state S_NOM   -pst PST_DVFS -state {ON_1V0 ON_0V8 ON_1V2}
add_pst_state S_BOOST -pst PST_DVFS -state {ON_1V0 BOOST_1V3 ON_1V2}
)upf";

  const auto out = RunPasim("ls_multi_dvfs.sv", sv, kUpf);
  EXPECT_NE(out.sim.stdout_text.find("NOM up=11 dn=31 bi=61"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("DVFS up=xx dn=31 bi=61"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(
      CountEvents(out.summary, svpp::sim::LpDomainEventKind::kLevelShifterViolation, "PD_LOW"), 1u);
  EXPECT_EQ(
      CountEvents(out.summary, svpp::sim::LpDomainEventKind::kLevelShifterViolation, "PD_HIGH"),
      0u);
  EXPECT_EQ(
      CountEvents(out.summary, svpp::sim::LpDomainEventKind::kLevelShifterViolation, "PD_BOTH"),
      0u);
}

// =============================================================================
// 8. IEEE 1801 §7.4 `import UPF::*;` Package API & Runtime PST Checking (4 Transitions)
// =============================================================================

constexpr const char* kPkgPstRtl = R"sv(
module sub_blk(input logic clk, output logic [7:0] q);
  always_ff @(posedge clk) q <= 8'h7A;
endmodule
)sv";

constexpr const char* kPkgPstUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_AO
create_supply_port VDD_BLK
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_BLK
create_supply_net VSS

connect_supply_net VDD_AO  -ports {VDD_AO}
connect_supply_net VDD_BLK -ports {VDD_BLK}
connect_supply_net VSS     -ports {VSS}

add_port_state VDD_AO  -state {ON 1.0} -state {OFF off}
add_port_state VDD_BLK -state {ON 1.0} -state {PARTIAL 0.6} -state {OFF off}
add_port_state VSS     -state {GND 0.0}

create_supply_set SS_AO  -function {power VDD_AO}  -function {ground VSS}
create_supply_set SS_BLK -function {power VDD_BLK} -function {ground VSS}

create_power_domain PD_AO  -include_scope    -supply {primary SS_AO}
create_power_domain PD_BLK -elements {u_blk} -supply {primary SS_BLK}

create_pst PST_PKG -supplies {VDD_AO VDD_BLK}
add_pst_state ALL_ON  -pst PST_PKG -state {ON ON}
add_pst_state SLEEP   -pst PST_PKG -state {ON OFF}
add_pst_state RET_LOW -pst PST_PKG -state {ON PARTIAL}
)upf";

TEST(SvppUpfRetentionShifterTest, UpfPkgPstRuntimeFullOnToOff) {
  const std::string sv = std::string(kPkgPstRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0;
  logic [7:0] q;
  sub_blk u_blk(.clk(clk), .q(q));

  initial begin
    bit ex1, ex0, ok, ck_ok;
    supply_net_type sv_val;
    real v_now;
    power_state_simstate ds;

    ex1   = supply_exists("VDD_BLK");
    ex0   = supply_exists("VDD_NO_SUCH_RAIL");
    ck_ok = bind_checker("u_dyn_chk", "pa_obs_chk", "PD_BLK");
    #2 clk = 1; #2 clk = 0;
    sv_val = get_supply_value("VDD_BLK");
    v_now  = get_supply_voltage("VDD_BLK");
    ds     = get_domain_simstate("PD_BLK");
    $display("ON ex=%0d/%0d ck=%0d st=%0d uv=%0d v=%0.1f ds=%0d q=%h",
             ex1, ex0, ck_ok, sv_val.st, sv_val.voltage, v_now, ds, u_blk.q);

    #2 ok  = supply_off("VDD_BLK");
    #2;
    sv_val = get_supply_value("VDD_BLK");
    v_now  = get_supply_voltage("VDD_BLK");
    ds     = get_domain_simstate("PD_BLK");
    $display("OFF ok=%0d st=%0d uv=%0d v=%0.1f ds=%0d q=%h",
             ok, sv_val.st, sv_val.voltage, v_now, ds, u_blk.q);
    $finish;
  end
endmodule
)sv";

  size_t dyn_checker_calls = 0;
  const auto out = RunPasim(
      "upf_pkg_off.sv", sv, kPkgPstUpf,
      [&](const svpp::sim::LpCheckerSample&) -> std::optional<std::string> {
        ++dyn_checker_calls;
        return std::nullopt;
      },
      "pa_obs_chk");

  EXPECT_NE(out.sim.stdout_text.find("ON ex=1/0 ck=1 st=3 uv=1000000 v=1.0 ds=0 q=7a"),
            std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("OFF ok=1 st=0 uv=0 v=0.0 ds=1 q=xx"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GT(dyn_checker_calls, 0u);
  ASSERT_EQ(out.summary.psts.size(), 1u);
  EXPECT_EQ(out.summary.psts[0].active_state, "SLEEP");
  EXPECT_TRUE(out.summary.psts[0].is_legal);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation), 0u);
}

TEST(SvppUpfRetentionShifterTest, UpfPkgPstRuntimeOffToFullOn) {
  const std::string sv = std::string(kPkgPstRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0;
  logic [7:0] q;
  sub_blk u_blk(.clk(clk), .q(q));

  task automatic cycle_power();
    bit ok;
    ok = supply_off("VDD_BLK");
    #2;
    ok = supply_on("VDD_BLK", 1.0);
    #2;
  endtask

  initial begin
    supply_net_type sv_val;
    #2 clk = 1; #2 clk = 0;
    cycle_power();
    #2 clk = 1; #2 clk = 0;
    sv_val = get_supply_value("SS_BLK.power");
    $display("WAKE st=%0d v=%0.1f ds=%0d q=%h",
             sv_val.st, get_supply_voltage("SS_BLK.power"), get_domain_simstate("PD_BLK"), u_blk.q);
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("upf_pkg_wake.sv", sv, kPkgPstUpf);
  EXPECT_NE(out.sim.stdout_text.find("WAKE st=3 v=1.0 ds=0 q=7a"), std::string::npos)
      << out.sim.stdout_text;
  ASSERT_EQ(out.summary.psts.size(), 1u);
  EXPECT_EQ(out.summary.psts[0].active_state, "ALL_ON");
  EXPECT_TRUE(out.summary.psts[0].is_legal);
  EXPECT_GE(out.summary.pst_transitions.size(), 3u);
  EXPECT_EQ(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation), 0u);
}

TEST(SvppUpfRetentionShifterTest, UpfPkgPstRuntimePartialOnAndUndetermined) {
  const std::string sv = std::string(kPkgPstRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0;
  logic [7:0] q;
  sub_blk u_blk(.clk(clk), .q(q));

  initial begin
    bit ok;
    supply_net_type sv_val;
    #2 ok = supply_partial_on("VDD_BLK", 0.6);
    #2;
    sv_val = get_supply_value("VDD_BLK");
    $display("PART st=%0d uv=%0d v=%0.1f ds=%0d",
             sv_val.st, sv_val.voltage, get_supply_voltage("VDD_BLK"), get_domain_simstate("PD_BLK"));
    // Transition to UNDETERMINED -> unlisted in PST_PKG -> MUST emit kPstViolation!
    ok = supply_undetermined("VDD_BLK");
    #2;
    sv_val = get_supply_value("VDD_BLK");
    $display("UNDET st=%0d uv=%0d ds=%0d", sv_val.st, sv_val.voltage, get_domain_simstate("PD_BLK"));
    $finish;
  end
endmodule
)sv";

  const auto out = RunPasim("upf_pkg_partial_undet.sv", sv, kPkgPstUpf);
  EXPECT_NE(out.sim.stdout_text.find("PART st=2 uv=600000 v=0.6 ds=3"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_NE(out.sim.stdout_text.find("UNDET st=1 uv=0 ds=1"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation), 1u);
  const bool saw_illegal_tr =
      std::ranges::any_of(out.summary.pst_transitions, [](const auto& tr) { return !tr.is_legal; });
  EXPECT_TRUE(saw_illegal_tr);
  const bool saw_legal_ret = std::ranges::any_of(out.summary.pst_transitions, [](const auto& tr) {
    return tr.is_legal && tr.to_state == "RET_LOW";
  });
  EXPECT_TRUE(saw_legal_ret);
}

TEST(SvppUpfRetentionShifterTest, UpfPkgPstRuntimeMultiDomainPst) {
  const std::string sv = std::string(kPkgPstRtl) + R"sv(
module top;
  import UPF::*;
  logic clk = 0;
  logic [7:0] qa, qb;
  sub_blk u_a(.clk(clk), .q(qa));
  sub_blk u_b(.clk(clk), .q(qb));

  initial begin
    bit ok;
    // Legal: ALL_ON -> A_SLEEP (VDD_A=OFF, VDD_B=ON)
    #2 ok = supply_off("VDD_A");
    #2;
    // Illegal unlisted multi-domain combination: VDD_A=ON, VDD_B=OFF!
    ok = supply_on("VDD_A", 1.0);
    ok = supply_off("VDD_B");
    #2;
    // Also enter explicit `-illegal` supply_set state OVER_V (1.5V on SS_A)!
    ok = supply_on("SS_A.power", 1.5);
    ok = supply_on("VDD_B", 1.0);
    #2 $display("DONE va=%0.1f vb=%0.1f", get_supply_voltage("SS_A"), get_supply_voltage("SS_B"));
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
add_power_state SS_A \
  -state NOM    { -supply_expr {power == {FULL_ON 1.0}} -simstate NORMAL } \
  -state OFF_ST { -supply_expr {power == OFF} -simstate CORRUPT } \
  -state OVER_V { -supply_expr {power == {FULL_ON 1.5}} -illegal }
create_power_domain PD_AO -include_scope  -supply {primary SS_AO}
create_power_domain PD_A  -elements {u_a} -supply {primary SS_A}
create_power_domain PD_B  -elements {u_b} -supply {primary SS_B}
# Only {ON ON ON} and {ON OFF ON} are legal; {ON ON OFF} is unlisted/illegal!
create_pst PST_MULTI -supplies {VDD_AO VDD_A VDD_B}
add_pst_state S_ALL_ON  -pst PST_MULTI -state {ON ON ON}
add_pst_state S_A_SLEEP -pst PST_MULTI -state {ON OFF ON}
)upf";

  const auto out = RunPasim("upf_pkg_multi_pst.sv", sv, kUpf);
  EXPECT_NE(out.sim.stdout_text.find("DONE va=1.5 vb=1.0"), std::string::npos)
      << out.sim.stdout_text;
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation, "PST_MULTI"), 1u);
  EXPECT_GE(CountEvents(out.summary, svpp::sim::LpDomainEventKind::kPstViolation, "SS_A"), 1u);
  const bool saw_illegal_tr = std::ranges::any_of(out.summary.pst_transitions, [](const auto& tr) {
    return !tr.is_legal && tr.to_state == "<ILLEGAL>";
  });
  EXPECT_TRUE(saw_illegal_tr);
}

}  // namespace
