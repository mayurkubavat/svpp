#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/lp/lp_engine.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

// Strict Flow A SV RTL (ZERO low-power macros or UPF pragmas in RTL!).
constexpr const char* kSocRtlSv = R"sv(
module core_unit(
  input  logic       clk,
  input  logic       rst_n,
  input  logic [7:0] din,
  output logic [7:0] reg_normal,
  output logic [7:0] reg_retained,
  output logic [7:0] iso_zero_out,
  output logic [7:0] iso_one_out,
  output logic [7:0] iso_z_out,
  output logic [7:0] iso_latch_out
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      reg_normal   <= 8'h00;
      reg_retained <= 8'h00;
    end else begin
      reg_normal   <= din;
      reg_retained <= din ^ 8'h5A;
    end
  end

  assign iso_zero_out  = reg_normal;
  assign iso_one_out   = reg_normal;
  assign iso_z_out     = reg_normal;
  assign iso_latch_out = reg_normal;
endmodule

module top;
  logic       clk = 0;
  logic       rst_n = 0;
  logic       pwr_en = 1;
  logic       pwr_ack = 0;
  logic       iso_en = 0;
  logic       ret_save = 0;
  logic       ret_restore = 0;
  logic [7:0] din = 8'hA5;
  logic [7:0] reg_normal, reg_retained;
  logic [7:0] iso_zero_out, iso_one_out, iso_z_out, iso_latch_out;

  core_unit u_core(
    .clk(clk),
    .rst_n(rst_n),
    .din(din),
    .reg_normal(reg_normal),
    .reg_retained(reg_retained),
    .iso_zero_out(iso_zero_out),
    .iso_one_out(iso_one_out),
    .iso_z_out(iso_z_out),
    .iso_latch_out(iso_latch_out)
  );

  always #5 clk = ~clk;

  initial begin
    // Phase 1: Power ON, clock in 8'hA5 -> reg_normal=0xA5, reg_retained=0xFF
    #2 rst_n = 1;
    #10; // posedge clk at t=5, t=15
    $display("ON_PRE norm=%h ret=%h iz=%h io=%h izz=%h il=%h ack=%b",
             reg_normal, reg_retained, iso_zero_out, iso_one_out, iso_z_out, iso_latch_out, pwr_ack);

    // Phase 2: Assert isolation & pulse retention save while still powered ON
    #5 iso_en = 1;
    #5 ret_save = 1;
    #5 ret_save = 0;
    #1;
    $display("ISO_ON iz=%h io=%h izz=%h il=%h",
             iso_zero_out, iso_one_out, iso_z_out, iso_latch_out);

    // Phase 3: Collapse PD_CORE via power switch control
    #4 pwr_en = 0;
    #2;
    $display("OFF norm=%h ret=%h iz=%h io=%h izz=%h il=%h ack=%b",
             u_core.reg_normal, u_core.reg_retained, iso_zero_out, iso_one_out, iso_z_out, iso_latch_out, pwr_ack);

    // Phase 4: Power back ON, pulse retention restore, release isolation (before next clk posedge!)
    #2 pwr_en = 1;
    #1 ret_restore = 1;
    #1 ret_restore = 0;
    #1 iso_en = 0;
    #1;
    $display("RESTORED norm=%h ret=%h iz=%h ack=%b",
             u_core.reg_normal, u_core.reg_retained, iso_zero_out, pwr_ack);

    $finish;
  end
endmodule
)sv";

constexpr const char* kSocUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_AO
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_CORE_SW
create_supply_net VSS

connect_supply_net VDD_AO -ports {VDD_AO}
connect_supply_net VSS    -ports {VSS}

add_port_state VDD_AO -state {ON 1.0}
add_port_state VSS    -state {GND 0.0}

create_supply_set SS_AO   -function {power VDD_AO}      -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_CORE_SW} -function {ground VSS}

create_power_domain PD_AO   -include_scope -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_core} -supply {primary SS_CORE}

create_power_switch SW_CORE \
  -domain PD_CORE \
  -input_supply_port  {in VDD_AO} \
  -output_supply_port {out VDD_CORE_SW} \
  -control_port       {ctrl pwr_en} \
  -ack_port           {ack pwr_ack} \
  -on_state           {ON_ST in {ctrl}} \
  -off_state          {OFF_ST {!ctrl}}

set_isolation ISO_ZERO -domain PD_CORE -isolation_supply_set SS_AO \
  -clamp_value 0 -elements {u_core.iso_zero_out}
set_isolation_control ISO_ZERO -domain PD_CORE -isolation_signal iso_en -isolation_sense high

set_isolation ISO_ONE -domain PD_CORE -isolation_supply_set SS_AO \
  -clamp_value 1 -elements {u_core.iso_one_out}
set_isolation_control ISO_ONE -domain PD_CORE -isolation_signal iso_en -isolation_sense high

set_isolation ISO_Z -domain PD_CORE -isolation_supply_set SS_AO \
  -clamp_value z -elements {u_core.iso_z_out}
set_isolation_control ISO_Z -domain PD_CORE -isolation_signal iso_en -isolation_sense high

set_isolation ISO_LATCH -domain PD_CORE -isolation_supply_set SS_AO \
  -clamp_value latch -elements {u_core.iso_latch_out}
set_isolation_control ISO_LATCH -domain PD_CORE -isolation_signal iso_en -isolation_sense high

set_retention RET_CORE -domain PD_CORE -retention_supply_set SS_AO \
  -elements {u_core.reg_retained}
set_retention_control RET_CORE -domain PD_CORE \
  -save_signal {ret_save posedge} -restore_signal {ret_restore posedge}

create_pst PST_SOC -supplies {VDD_AO SW_CORE/out}
add_pst_state ALL_ON     -pst PST_SOC -state {ON ON}
add_pst_state CORE_SLEEP -pst PST_SOC -state {ON OFF}
)upf";

}  // namespace

TEST(SvppLpTest, PowerSwitchIsolationClamp01ZLatchRetentionAnd4StateXCorruption) {
  auto design = svpp::frontend::CompileString("soc_lp.sv", kSocRtlSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::LpOptions opts;
  opts.upf_inline = kSocUpf;
  opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  opts.seed = 42;
  auto lp = svpp::lp::CreateLpEngine(opts);
  ASSERT_NE(lp, nullptr);

  svpp::sim::Kernel kernel(*design);
  kernel.SetPowerIntentEngine(lp.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // Verify Phase 1 (ON), Phase 2 (ISO clamps 0/1/Z/latch), Phase 3 (4-state X corruption while
  // isolation stays clamped), and Phase 4 (retention restored 0xFF while non-retained stays X!).
  EXPECT_NE(res->stdout_text.find("ON_PRE norm=a5 ret=ff"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("ISO_ON iz=00 io=ff izz=zz il=a5"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("OFF norm=xx ret=xx iz=00 io=ff izz=zz il=a5 ack=0"),
            std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("RESTORED norm=xx ret=ff iz=xx ack=1"), std::string::npos)
      << res->stdout_text;

  // Verify structured power & PST telemetry.
  const auto summary = lp->Summary();
  EXPECT_TRUE(summary.enabled);
  EXPECT_EQ(summary.domains.size(), 2u);
  EXPECT_EQ(summary.psts.size(), 1u);
  EXPECT_EQ(summary.psts[0].active_state, "ALL_ON");
  EXPECT_FALSE(res->power_events.empty());
  EXPECT_GE(res->pst_transitions.size(), 2u);
}

TEST(SvppLpTest, AllTwoStateCorruptionPoliciesFlipScrambleJitterZeroOne) {
  constexpr const char* kSv = R"sv(
module sub(input logic clk, output logic [15:0] q);
  always_ff @(posedge clk) q <= 16'h1234;
endmodule
module top;
  logic clk = 0;
  logic pwr_en = 1;
  logic [15:0] q;
  sub u_sub(.clk(clk), .q(q));
  always #5 clk = ~clk;
  initial begin
    #10;
    pwr_en = 0;
    #2;
    $display("OFF1=%h", u_sub.q);
    #10;
    $display("OFF2=%h", u_sub.q);
    $finish;
  end
endmodule
)sv";
  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD
create_supply_net VDD
create_supply_net VDD_SW
connect_supply_net VDD -ports {VDD}
add_port_state VDD -state {ON 1.0}
create_supply_set SS_AO -function {power VDD}
create_supply_set SS_SW -function {power VDD_SW}
create_power_domain PD_AO -include_scope -supply {primary SS_AO}
create_power_domain PD_SW -elements {u_sub} -supply {primary SS_SW}
create_power_switch SW1 -domain PD_SW -input_supply_port {in VDD} -output_supply_port {out VDD_SW} \
  -control_port {ctrl pwr_en} -on_state {ON in {ctrl}} -off_state {OFF {!ctrl}}
)upf";

  auto design = svpp::frontend::CompileString("corrupt_pol.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_pol = [&](svpp::sim::LpCorruptPolicy pol) -> std::string {
    svpp::sim::LpOptions opts;
    opts.upf_inline = kUpf;
    opts.corrupt_policy = pol;
    opts.seed = 0xCAFE;
    auto lp = svpp::lp::CreateLpEngine(opts);
    svpp::sim::Kernel kernel(*design);
    kernel.SetPowerIntentEngine(lp.get());
    auto r = kernel.Run();
    EXPECT_TRUE(r.has_value());
    return r.has_value() ? r->stdout_text : "";
  };

  EXPECT_NE(run_pol(svpp::sim::LpCorruptPolicy::kX).find("OFF1=xxxx"), std::string::npos);
  EXPECT_NE(run_pol(svpp::sim::LpCorruptPolicy::kZero).find("OFF1=0000"), std::string::npos);
  EXPECT_NE(run_pol(svpp::sim::LpCorruptPolicy::kOne).find("OFF1=ffff"), std::string::npos);
  EXPECT_NE(run_pol(svpp::sim::LpCorruptPolicy::kFlip).find("OFF1=edcb"), std::string::npos);

  const std::string scr = run_pol(svpp::sim::LpCorruptPolicy::kScramble);
  EXPECT_EQ(scr.find("OFF1=1234"), std::string::npos) << scr;
  EXPECT_EQ(scr.find("OFF1=xxxx"), std::string::npos) << scr;

  // Jitter must re-scramble across timesteps while OFF!
  const std::string jit = run_pol(svpp::sim::LpCorruptPolicy::kJitter);
  const auto p1 = jit.find("OFF1=");
  const auto p2 = jit.find("OFF2=");
  ASSERT_NE(p1, std::string::npos);
  ASSERT_NE(p2, std::string::npos);
  EXPECT_NE(jit.substr(p1 + 5, 4), jit.substr(p2 + 5, 4)) << jit;
}

TEST(SvppLpTest, DualRailSramRetentionAndWriteDisturbHazard) {
  constexpr const char* kSv = R"sv(
module sram_wrap(input logic we, input logic [1:0] addr, input logic [7:0] wdata, input logic dump);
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
  always @(posedge dump) begin
    $display("M0=%h M1=%h", mem[0], mem[1]);
  end
endmodule
module top;
  logic periph_en = 1;
  logic we = 0;
  logic dump = 0;
  logic [1:0] addr = 2'd1;
  logic [7:0] wdata = 8'h99;
  sram_wrap u_sram(.we(we), .addr(addr), .wdata(wdata), .dump(dump));
  initial begin
    #5 periph_en = 0; // Periphery OFF, array rail VDD_ARR stays ON -> SRAM retention
    #5 we = 1;        // Illegal write while periphery OFF -> write-disturb hazard!
    #5 we = 0;
    #5 periph_en = 1;
    #2 dump = 1;
    #2 $finish;
  end
endmodule
)sv";
  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_ARR
create_supply_net VDD_ARR
create_supply_net VDD_PERIPH
connect_supply_net VDD_ARR -ports {VDD_ARR}
add_port_state VDD_ARR -state {ON 1.0}
create_supply_set SS_ARR    -function {power VDD_ARR}
create_supply_set SS_PERIPH -function {power VDD_PERIPH}
create_power_domain PD_AO     -include_scope -supply {primary SS_ARR}
create_power_domain PD_PERIPH -elements {u_sram} -supply {primary SS_PERIPH}
create_power_switch SW_P -domain PD_PERIPH -input_supply_port {in VDD_ARR} \
  -output_supply_port {out VDD_PERIPH} -control_port {ctrl periph_en} \
  -on_state {ON in {ctrl}} -off_state {OFF {!ctrl}}
set_retention RET_SRAM -domain PD_PERIPH -retention_supply_set SS_ARR -elements {u_sram.mem}
)upf";

  auto design = svpp::frontend::CompileString("sram_lp.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::LpOptions opts;
  opts.upf_inline = kUpf;
  opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  auto lp = svpp::lp::CreateLpEngine(opts);

  svpp::sim::Kernel kernel(*design);
  kernel.SetPowerIntentEngine(lp.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // Word 0 stayed retained (0x11); disturbed word 1 became XX and emitted kSramDisturb!
  EXPECT_NE(res->stdout_text.find("M0=11 M1=xx"), std::string::npos) << res->stdout_text;
  bool saw_disturb = false;
  for (const auto& ev : res->power_events) {
    if (ev.kind == svpp::sim::LpDomainEventKind::kSramDisturb) {
      saw_disturb = true;
    }
  }
  EXPECT_TRUE(saw_disturb);
}

TEST(SvppLpTest, StaticUpfLintDetectsMissingIsolationAndSelfSupplyAndPromotesToError) {
  constexpr const char* kSv = R"sv(
module core(input logic clk, output logic [7:0] bus_out);
  always_ff @(posedge clk) bus_out <= 8'hAA;
endmodule
module top;
  logic clk = 0;
  logic pwr_en = 1;
  logic [7:0] bus_out;
  logic [7:0] ao_sink;
  core u_core(.clk(clk), .bus_out(bus_out));
  assign ao_sink = bus_out; // Un-isolated boundary crossing PD_CORE -> PD_AO!
  initial #10 $finish;
endmodule
)sv";
  constexpr const char* kBadUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD
create_supply_net VDD
create_supply_net VDD_SW
connect_supply_net VDD -ports {VDD}
add_port_state VDD -state {ON 1.0}
create_supply_set SS_AO -function {power VDD}
create_supply_set SS_SW -function {power VDD_SW}
create_power_domain PD_AO   -include_scope -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_core} -supply {primary SS_SW}
create_power_switch SW1 -domain PD_CORE -input_supply_port {in VDD} -output_supply_port {out VDD_SW} \
  -control_port {ctrl pwr_en} -on_state {ON in {ctrl}} -off_state {OFF {!ctrl}}
set_retention RET_BAD -domain PD_CORE -retention_supply_set SS_SW
)upf";

  auto design = svpp::frontend::CompileString("lint_lp.sv", kSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Warn mode reports findings without aborting.
  svpp::sim::LpOptions warn_opts;
  warn_opts.upf_inline = kBadUpf;
  warn_opts.lint_mode = svpp::sim::LpLintMode::kWarn;
  auto lp_warn = svpp::lp::CreateLpEngine(warn_opts);
  svpp::sim::Kernel k_warn(*design);
  k_warn.SetPowerIntentEngine(lp_warn.get());
  ASSERT_TRUE(k_warn.Run().has_value());
  const auto rep = lp_warn->Summary();
  EXPECT_GE(rep.lint_count, 2u);

  // Error mode aborts elaboration cleanly with ErrorCode::kElaboration.
  svpp::sim::LpOptions err_opts = warn_opts;
  err_opts.lint_mode = svpp::sim::LpLintMode::kError;
  auto lp_err = svpp::lp::CreateLpEngine(err_opts);
  svpp::sim::Kernel k_err(*design);
  k_err.SetPowerIntentEngine(lp_err.get());
  auto er = k_err.Run();
  ASSERT_FALSE(er.has_value());
  EXPECT_EQ(er.error().code, svpp::ErrorCode::kElaboration);
}

TEST(SvppLpTest, StandardSvImportUpfPackageDpiEndToEnd) {
  const std::filesystem::path pkg_path = svpp::lp::SystemcLpUpfPkgPath();
  ASSERT_FALSE(pkg_path.empty());
  ASSERT_TRUE(std::filesystem::exists(pkg_path));

  std::ifstream pkg_in(pkg_path);
  ASSERT_TRUE(pkg_in.is_open());
  const std::string pkg_src((std::istreambuf_iterator<char>(pkg_in)),
                            std::istreambuf_iterator<char>());

  const std::string tb_src = pkg_src + R"sv(
module blk(input logic clk, output logic [7:0] q);
  always_ff @(posedge clk) q <= 8'h55;
endmodule

module top;
  import UPF::*;
  logic clk = 0;
  logic [7:0] q;
  blk u_blk(.clk(clk), .q(q));
  always #5 clk = ~clk;

  initial begin
    bit ok;
    supply_net_type sup;
    power_state_simstate ds;

    ok = supply_on("VDD_BLK", 1.1);
    #10;
    sup = query_supply("VDD_BLK");
    ds  = get_domain_simstate("PD_BLK");
    $display("T1 ok=%0d st=%0d uv=%0d ds=%0d q=%h", ok, sup.st, sup.voltage, ds, u_blk.q);

    ok = supply_off("VDD_BLK");
    #2;
    sup = query_supply("VDD_BLK");
    ds  = get_domain_simstate("PD_BLK");
    $display("T2 ok=%0d st=%0d uv=%0d ds=%0d q=%h", ok, sup.st, sup.voltage, ds, u_blk.q);

    ok = supply_partial_on("VDD_BLK", 0.6);
    #2;
    sup = query_supply("VDD_BLK");
    ds  = get_domain_simstate("PD_BLK");
    $display("T3 ok=%0d st=%0d uv=%0d ds=%0d", ok, sup.st, sup.voltage, ds);
    $finish;
  end
endmodule
)sv";

  constexpr const char* kUpf = R"upf(
upf_version 3.1
set_design_top top
create_supply_port VDD_AO
create_supply_port VDD_BLK
create_supply_net VDD_AO
create_supply_net VDD_BLK
connect_supply_net VDD_AO  -ports {VDD_AO}
connect_supply_net VDD_BLK -ports {VDD_BLK}
add_port_state VDD_AO  -state {ON 1.0}
add_port_state VDD_BLK -state {ON 1.1} -state {PARTIAL 0.6} -state {OFF off}
create_supply_set SS_AO  -function {power VDD_AO}
create_supply_set SS_BLK -function {power VDD_BLK}
create_power_domain PD_AO  -include_scope -supply {primary SS_AO}
create_power_domain PD_BLK -elements {u_blk} -supply {primary SS_BLK}
)upf";

  auto design = svpp::frontend::CompileString("upf_dpi_tb.sv", tb_src);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::LpOptions opts;
  opts.upf_inline = kUpf;
  opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  auto lp = svpp::lp::CreateLpEngine(opts);

  svpp::sim::Kernel kernel(*design);
  kernel.SetPowerIntentEngine(lp.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // FULL_ON=3, OFF=0, PARTIAL_ON=2; NORMAL=0, CORRUPT=1, CORRUPT_STATE_ON_CHANGE=3.
  EXPECT_NE(res->stdout_text.find("T1 ok=1 st=3 uv=1100000 ds=0 q=55"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T2 ok=1 st=0 uv=0 ds=1 q=xx"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T3 ok=1 st=2 uv=600000 ds=3"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppLpTest, MultiThreadTsanAndAsanConcurrentLpRuns) {
  auto design = svpp::frontend::CompileString("soc_mt.sv", kSocRtlSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  std::vector<std::thread> workers;
  std::vector<uint8_t> ok(4, 0u);
  for (size_t t = 0; t < 4u; ++t) {
    workers.emplace_back([&, t]() {
      svpp::sim::LpOptions opts;
      opts.upf_inline = kSocUpf;
      opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
      opts.seed = 100u + t;
      auto lp = svpp::lp::CreateLpEngine(opts);
      svpp::sim::Kernel kernel(*design);
      kernel.SetPowerIntentEngine(lp.get());
      auto res = kernel.Run();
      ok[t] = (res.has_value() &&
               res->stdout_text.find("RESTORED norm=xx ret=ff iz=xx ack=1") != std::string::npos)
                  ? 1u
                  : 0u;
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  for (uint8_t b : ok) {
    EXPECT_EQ(b, 1u);
  }
}
