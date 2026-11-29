/// @file svpp_lp_track2_test.cpp
/// @brief IEEE 1801 UPF 3.1 Extensions Completeness Suite:
///   - `set_level_shifter`, `map_power_switch`, `map_isolation_cell`, `map_retention_cell`
///   - Hierarchical `load_upf <file> -scope <hier_inst>`
///   - PST cross-domain legality checks (`add_power_state`, `create_pst`, `add_pst_state`),
///     runtime illegal voltage/state & missing level-shifter/isolation crossing detection
///   - `bind_checker` power-aware assertion/monitor binding hook

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/lp/lp_engine.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

constexpr const char* kMultiVoltageRtl = R"sv(
module low_block(
  input  logic       clk,
  input  logic       rst_n,
  input  logic [7:0] din,
  output logic [7:0] reg_norm,
  output logic [7:0] reg_ret,
  output logic [7:0] dout
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      reg_norm <= 8'h00;
      reg_ret  <= 8'h00;
    end else begin
      reg_norm <= din;
      reg_ret  <= din ^ 8'h3C;
    end
  end
  assign dout = reg_norm;
endmodule

module high_sink(
  input  logic [7:0] in_bus,
  output logic [7:0] out_bus
);
  always_comb out_bus = in_bus + 8'd1;
endmodule

module top;
  logic       clk = 0;
  logic       rst_n = 0;
  logic       pwr_en = 1;
  logic       pwr_ack = 0;
  logic       iso_en = 0;
  logic       ret_save = 0;
  logic       ret_restore = 0;
  logic [7:0] din = 8'hA0;
  logic [7:0] reg_norm, reg_ret, bus_mid, bus_out;

  low_block u_low(
    .clk(clk), .rst_n(rst_n), .din(din),
    .reg_norm(reg_norm), .reg_ret(reg_ret), .dout(bus_mid)
  );
  high_sink u_high(.in_bus(bus_mid), .out_bus(bus_out));

  always #5 clk = ~clk;

  initial begin
    #2 rst_n = 1;
    #10; // t=12: reg_norm=0xA0, reg_ret=0x9C, bus_out=0xA1
    $display("PRE norm=%h ret=%h out=%h", u_low.reg_norm, u_low.reg_ret, bus_out);
    #3 iso_en = 1;
    #2 ret_save = 1;
    #2 ret_save = 0;
    #3 pwr_en = 0; // t=22: collapse PD_LOW while isolated
    #3;
    $display("OFF norm=%h ret=%h out=%h", u_low.reg_norm, u_low.reg_ret, bus_out);
    #2 pwr_en = 1; // t=27: wake PD_LOW
    #1 ret_restore = 1;
    #1 ret_restore = 0;
    #1 iso_en = 0;
    #1;
    $display("REST norm=%h ret=%h out=%h", u_low.reg_norm, u_low.reg_ret, bus_out);
    $finish;
  end
endmodule
)sv";

TEST(SvppLpTrack2Test, LevelShifterAndMapCellsCleanVsViolation) {
  const std::string kCleanUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_HIGH
create_supply_port VDD_LOW
create_supply_port VSS
create_supply_net VDD_HIGH
create_supply_net VDD_LOW
create_supply_net VDD_LOW_SW
create_supply_net VSS

connect_supply_net VDD_HIGH -ports {VDD_HIGH}
connect_supply_net VDD_LOW  -ports {VDD_LOW}
connect_supply_net VSS      -ports {VSS}

add_port_state VDD_HIGH -state {ON_1V2 1.2}
add_port_state VDD_LOW  -state {ON_0V8 0.8} -state {OFF off}
add_port_state VSS      -state {GND 0.0}

create_supply_set SS_HIGH -function {power VDD_HIGH}   -function {ground VSS}
create_supply_set SS_LOW  -function {power VDD_LOW_SW} -function {ground VSS}

create_power_domain PD_HIGH -include_scope -supply {primary SS_HIGH}
create_power_domain PD_LOW  -elements {u_low} -supply {primary SS_LOW}

create_power_switch SW_LOW \
  -domain PD_LOW \
  -input_supply_port  {in VDD_LOW} \
  -output_supply_port {out VDD_LOW_SW} \
  -control_port       {ctrl pwr_en} \
  -ack_port           {ack pwr_ack} \
  -on_state           {ON_ST in {ctrl}} \
  -off_state          {OFF_ST {!ctrl}}

set_isolation ISO_LOW -domain PD_LOW -isolation_supply_set SS_HIGH \
  -clamp_value 0 -elements {u_low.dout}
set_isolation_control ISO_LOW -domain PD_LOW -isolation_signal iso_en -isolation_sense high

set_retention RET_LOW -domain PD_LOW -retention_supply_set SS_HIGH \
  -elements {u_low.reg_ret}
set_retention_control RET_LOW -domain PD_LOW \
  -save_signal {ret_save posedge} -restore_signal {ret_restore posedge}

set_level_shifter LS_LOW_TO_HIGH -domain PD_LOW \
  -source SS_LOW -sink SS_HIGH -rule low_to_high -threshold 0.05 \
  -applies_to outputs -elements {u_low.dout u_low.reg_norm u_low.reg_ret}

map_power_switch SW_LOW -domain PD_LOW -lib_cells {HDR_SW_X4 HDR_SW_X8} \
  -port_map {{ctrl NSLEEPIN} {ack NSLEEPOUT}}
map_isolation_cell ISO_LOW -domain PD_LOW -lib_cells {ISO_CLAMP0_X2}
map_retention_cell RET_LOW -domain PD_LOW -lib_cells {RET_DFF_X1} -lib_cell_type DFF_RET
)upf";

  auto design = svpp::frontend::CompileString("mv_clean.sv", kMultiVoltageRtl);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::LpOptions opts;
  opts.upf_inline = kCleanUpf;
  opts.lint_mode = svpp::sim::LpLintMode::kWarn;
  opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  auto lp = svpp::lp::CreateLpEngine(opts);

  svpp::sim::Kernel kernel(*design);
  kernel.SetPowerIntentEngine(lp.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const auto summary = lp->Summary();
  ASSERT_EQ(summary.level_shifters.size(), 1u);
  EXPECT_EQ(summary.level_shifters[0].name, "LS_LOW_TO_HIGH");
  EXPECT_EQ(summary.level_shifters[0].rule, "low_to_high");
  EXPECT_GE(summary.level_shifters[0].bound_signal_count, 1u);

  ASSERT_EQ(summary.cell_mappings.size(), 3u);
  for (const auto& cm : summary.cell_mappings) {
    EXPECT_TRUE(cm.resolved) << "unresolved cell map: " << cm.kind << " " << cm.strategy_name;
    EXPECT_FALSE(cm.lib_cells.empty());
  }

  // Zero level-shifter violations when properly shifted low_to_high!
  const bool has_ls_viol = std::ranges::any_of(summary.events, [](const auto& ev) {
    return ev.kind == svpp::sim::LpDomainEventKind::kLevelShifterViolation;
  });
  EXPECT_FALSE(has_ls_viol);

  // Now test negative case: wrong level shifter rule (-rule high_to_low on 0.8V -> 1.2V)
  // AND unresolved map_power_switch!
  std::string bad_upf = kCleanUpf;
  const size_t pos = bad_upf.find("-rule low_to_high");
  ASSERT_NE(pos, std::string::npos);
  bad_upf.replace(pos, 17, "-rule high_to_low");
  bad_upf += "\nmap_power_switch SW_NONEXISTENT -domain PD_LOW -lib_cells {BAD_SW}\n";

  svpp::sim::LpOptions bad_opts;
  bad_opts.upf_inline = bad_upf;
  bad_opts.lint_mode = svpp::sim::LpLintMode::kWarn;
  auto lp_bad = svpp::lp::CreateLpEngine(bad_opts);

  svpp::sim::Kernel kernel_bad(*design);
  kernel_bad.SetPowerIntentEngine(lp_bad.get());
  auto res_bad = kernel_bad.Run();
  ASSERT_TRUE(res_bad.has_value()) << res_bad.error().Format();

  const auto bad_sum = lp_bad->Summary();
  const bool lint_ls_mismatch = std::ranges::any_of(bad_sum.lint_findings, [](const auto& f) {
    return f.find("LINT_LS_RULE_MISMATCH") != std::string::npos;
  });
  const bool lint_map_unres = std::ranges::any_of(bad_sum.lint_findings, [](const auto& f) {
    return f.find("LINT_MAP_UNRESOLVED") != std::string::npos;
  });
  const bool runtime_ls_viol = std::ranges::any_of(bad_sum.events, [](const auto& ev) {
    return ev.kind == svpp::sim::LpDomainEventKind::kLevelShifterViolation;
  });
  EXPECT_TRUE(lint_ls_mismatch);
  EXPECT_TRUE(lint_map_unres);
  EXPECT_TRUE(runtime_ls_viol);
}

TEST(SvppLpTrack2Test, HierarchicalLoadUpfWithScope) {
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path() / "svpp_lp_track2_hier";
  std::filesystem::create_directories(tmp_dir);

  const std::filesystem::path sub_upf_path = tmp_dir / "sub_low.upf";
  {
    std::ofstream ofs(sub_upf_path);
    ofs << R"upf(
upf_version 3.1
create_power_domain PD_SUB -include_scope -supply {primary SS_LOW}

create_power_switch SW_SUB \
  -domain PD_SUB \
  -input_supply_port  {in VDD_LOW} \
  -output_supply_port {out VDD_LOW_SW} \
  -control_port       {ctrl ../pwr_en} \
  -ack_port           {ack ../pwr_ack} \
  -on_state           {ON_ST in {ctrl}} \
  -off_state          {OFF_ST {!ctrl}}

set_isolation ISO_SUB -domain PD_SUB -isolation_supply_set SS_HIGH \
  -clamp_value 0 -elements {dout}
set_isolation_control ISO_SUB -domain PD_SUB -isolation_signal ../iso_en -isolation_sense high

set_retention RET_SUB -domain PD_SUB -retention_supply_set SS_HIGH \
  -elements {reg_ret}
set_retention_control RET_SUB -domain PD_SUB \
  -save_signal {../ret_save posedge} -restore_signal {../ret_restore posedge}

set_level_shifter LS_SUB -domain PD_SUB \
  -source SS_LOW -sink SS_HIGH -rule low_to_high -threshold 0.05 \
  -elements {dout reg_norm reg_ret}

map_power_switch SW_SUB -domain PD_SUB -lib_cells {SUB_HDR_X4}
map_isolation_cell ISO_SUB -domain PD_SUB -lib_cells {SUB_ISO_X2}
map_retention_cell RET_SUB -domain PD_SUB -lib_cells {SUB_RET_DFF}
)upf";
  }

  const std::filesystem::path top_upf_path = tmp_dir / "top.upf";
  {
    std::ofstream ofs(top_upf_path);
    ofs << R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_HIGH
create_supply_port VDD_LOW
create_supply_port VSS
create_supply_net VDD_HIGH
create_supply_net VDD_LOW
create_supply_net VDD_LOW_SW
create_supply_net VSS

connect_supply_net VDD_HIGH -ports {VDD_HIGH}
connect_supply_net VDD_LOW  -ports {VDD_LOW}
connect_supply_net VSS      -ports {VSS}

add_port_state VDD_HIGH -state {ON_1V2 1.2}
add_port_state VDD_LOW  -state {ON_0V8 0.8} -state {OFF off}
add_port_state VSS      -state {GND 0.0}

create_supply_set SS_HIGH -function {power VDD_HIGH}   -function {ground VSS}
create_supply_set SS_LOW  -function {power VDD_LOW_SW} -function {ground VSS}

create_power_domain PD_TOP -include_scope -supply {primary SS_HIGH}

load_upf sub_low.upf -scope u_low
)upf";
  }

  auto design = svpp::frontend::CompileString("mv_hier.sv", kMultiVoltageRtl);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::LpOptions opts;
  opts.upf_path = top_upf_path;
  opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  auto lp = svpp::lp::CreateLpEngine(opts);

  svpp::sim::Kernel kernel(*design);
  kernel.SetPowerIntentEngine(lp.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(lp->DomainForSignal("top.u_low.reg_norm"), std::optional<std::string>("PD_SUB"));
  EXPECT_EQ(lp->DomainForSignal("top.u_high.out_bus"), std::optional<std::string>("PD_TOP"));
  // Verify collapse corrupted reg_norm -> xx, isolation clamped dout -> 00 (bus_out = 01),
  // and retention restored reg_ret -> 9c!
  EXPECT_NE(res->stdout_text.find("OFF norm=xx ret=xx out=01"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("REST norm=xx ret=9c"), std::string::npos) << res->stdout_text;

  const auto summary = lp->Summary();
  ASSERT_EQ(summary.cell_mappings.size(), 3u);
  for (const auto& cm : summary.cell_mappings) {
    EXPECT_TRUE(cm.resolved);
  }
  ASSERT_EQ(summary.level_shifters.size(), 1u);
  EXPECT_GE(summary.level_shifters[0].bound_signal_count, 1u);

  std::filesystem::remove_all(tmp_dir);
}

TEST(SvppLpTrack2Test, PstCrossDomainViolationsMissingIsoAndBindCheckerHook) {
  constexpr const char* kViolationRtl = R"sv(
module sub_core(
  input  logic [7:0] din,
  output logic [7:0] dout
);
  assign dout = din;
endmodule

module top;
  logic pwr_en = 1;
  logic iso_en = 0;
  logic [7:0] din = 8'h55;
  logic [7:0] mid, sink_y;

  sub_core u_core(.din(din), .dout(mid));
  always_comb sink_y = mid ^ 8'hFF;

  initial begin
    #5;
    // Collapse PD_CORE WITHOUT asserting iso_en -> un-isolated crossing + checker violation!
    pwr_en = 0;
    #5;
    // Pause window at t=10..15..20 so external SupplyOn/Deposit settles on a live timestep.
    #5;
    din = 8'hAA;
    #5;
    $finish;
  end
endmodule
)sv";

  constexpr const char* kViolationUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_AO
create_supply_port VDD_CORE
create_supply_port VSS
create_supply_net VDD_AO
create_supply_net VDD_CORE
create_supply_net VDD_CORE_SW
create_supply_net VSS

connect_supply_net VDD_AO   -ports {VDD_AO}
connect_supply_net VDD_CORE -ports {VDD_CORE}
connect_supply_net VSS      -ports {VSS}

add_port_state VDD_AO   -state {ON 1.0} -state {OFF off}
add_port_state VDD_CORE -state {ON 0.9} -state {OVER 1.3} -state {OFF off}
add_port_state VSS      -state {GND 0.0}

create_supply_set SS_AO   -function {power VDD_AO}      -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_CORE_SW} -function {ground VSS}

create_power_domain PD_AO   -include_scope -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_core} -supply {primary SS_CORE}

add_power_state PD_CORE \
  -state RUN     { -supply_expr {power == {FULL_ON 0.9}} -simstate NORMAL } \
  -state SLEEP   { -supply_expr {power == OFF} -simstate CORRUPT } \
  -state ILLEGAL_OV { -supply_expr {power == {FULL_ON 1.3}} -illegal }

create_power_switch SW_CORE \
  -domain PD_CORE \
  -input_supply_port  {in VDD_CORE} \
  -output_supply_port {out VDD_CORE_SW} \
  -control_port       {ctrl pwr_en} \
  -on_state           {ON_ST in {ctrl}} \
  -off_state          {OFF_ST {!ctrl}}

# Legal PST only allows {VDD_AO=ON, VDD_CORE=ON}; {VDD_AO=ON, VDD_CORE=OVER} is ILLEGAL!
create_pst PST_SOC -supplies {VDD_AO VDD_CORE}
add_pst_state S_NOMINAL -pst PST_SOC -state {ON ON}

bind_checker u_lp_chk -module lp_iso_guard -bind_to u_core -ports {{en pwr_en} {iso iso_en}}
)upf";

  auto design = svpp::frontend::CompileString("pst_chk.sv", kViolationRtl);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::LpOptions opts;
  opts.upf_inline = kViolationUpf;
  opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  auto lp = svpp::lp::CreateLpEngine(opts);

  size_t hook_calls = 0;
  lp->RegisterBindCheckerHook(
      "lp_iso_guard", [&](const svpp::sim::LpCheckerSample& s) -> std::optional<std::string> {
        ++hook_calls;
        bool en_val = true;
        bool iso_val = false;
        for (const auto& [pname, lv] : s.port_values) {
          if (pname == "en") {
            en_val = lv.IsTrue();
          } else if (pname == "iso") {
            iso_val = lv.IsTrue();
          }
        }
        if (!en_val && !iso_val) {
          return std::string("lp_iso_guard: power switch disabled without isolation");
        }
        return std::nullopt;
      });

  svpp::sim::Kernel kernel(*design);
  kernel.SetPowerIntentEngine(lp.get());

  // Step to t=10 (after un-isolated collapse at t=5).
  auto r1 = kernel.RunUntil(10);
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();

  // Drive VDD_CORE to 1.3V (OVER) + turn pwr_en back on -> illegal PST state AND illegal
  // add_power_state `ILLEGAL_OV`!
  ASSERT_TRUE(lp->SupplyOn("VDD_CORE", 1.3));
  ASSERT_TRUE(kernel.DepositSignal("top.pwr_en", svpp::Logic4::FromU64(1, 1, false)).has_value());

  auto r2 = kernel.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();

  const auto summary = lp->Summary();
  EXPECT_GT(hook_calls, 0u);
  ASSERT_EQ(summary.bound_checkers.size(), 1u);
  EXPECT_EQ(summary.bound_checkers[0].instance_name, "u_lp_chk");
  EXPECT_EQ(summary.bound_checkers[0].checker_module, "lp_iso_guard");
  EXPECT_GT(summary.bound_checkers[0].eval_count, 0u);
  EXPECT_GE(summary.bound_checkers[0].violation_count, 1u);

  const bool has_xdom_iso = std::ranges::any_of(summary.events, [](const auto& ev) {
    return ev.kind == svpp::sim::LpDomainEventKind::kCrossDomainViolation;
  });
  const bool has_ls_viol = std::ranges::any_of(summary.events, [](const auto& ev) {
    return ev.kind == svpp::sim::LpDomainEventKind::kLevelShifterViolation;
  });
  const bool has_pst_viol = std::ranges::any_of(summary.events, [](const auto& ev) {
    return ev.kind == svpp::sim::LpDomainEventKind::kPstViolation;
  });
  const bool has_chk_viol = std::ranges::any_of(summary.events, [](const auto& ev) {
    return ev.kind == svpp::sim::LpDomainEventKind::kCheckerViolation;
  });
  const bool has_illegal_pst_tr =
      std::ranges::any_of(summary.pst_transitions, [](const auto& tr) { return !tr.is_legal; });

  EXPECT_TRUE(has_xdom_iso);
  EXPECT_TRUE(has_ls_viol);
  EXPECT_TRUE(has_pst_viol);
  EXPECT_TRUE(has_chk_viol);
  EXPECT_TRUE(has_illegal_pst_tr);
}

}  // namespace
