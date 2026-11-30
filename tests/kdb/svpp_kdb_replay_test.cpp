// =============================================================================
// tests/kdb/svpp_kdb_replay_test.cpp — `.svkdb` v1, `sv::ir_power` & CEX Replay
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "sv/base/diagnostic.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/kdb/kdb.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"
#ifdef SVPP_HAS_LP
#include "svpp/lp/lp_engine.hpp"
#endif

namespace {

TEST(SvppKdbReplayTest, SvkdbRoundTripAndClosedLoopBtor2WitnessReplay) {
  const std::string dut_sv = R"(
module bad_cnt (
  input  logic       clk,
  input  logic       rst,
  input  logic       en,
  output logic [3:0] cnt
);
  always_ff @(posedge clk) begin
    if (rst)
      cnt <= 4'd0;
    else if (en)
      cnt <= cnt + 4'd1;
  end
  always_comb begin
    assert (cnt != 4'd3);
  end
endmodule
)";

  // 1. Compile through shared svlang/c++ spine -> Netlist -> .svkdb v1.
  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("bad_cnt.sv", dut_sv);
  sv::DiagnosticBag diags;
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sm, pp_opts);
  auto toks = pp.PreprocessFiles({fid});
  ASSERT_TRUE(toks.has_value());
  auto unit = sv::syntax::ParseTokens(*toks, {}, &sm, &diags);
  ASSERT_TRUE(unit.has_value());
  sv::sema::ElaborateOptions eopts;
  eopts.sources = &sm;
  eopts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, eopts);
  ASSERT_TRUE(elab.has_value());
  auto nl = sv::ir_rtl::LowerToNetlist(*elab, {}, &diags);
  ASSERT_TRUE(nl.has_value());

  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_kdb_replay_gtest";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);

  sv::kdb::KdbSnapshot snap;
  snap.netlist = *nl;
  const auto kdb_path = tmp_dir / "bad_cnt.svkdb";
  ASSERT_TRUE(sv::kdb::SaveKdbFile(snap, kdb_path).has_value());

  auto loaded = sv::kdb::LoadKdbFile(kdb_path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->netlist.top_name, "bad_cnt");
  EXPECT_EQ(loaded->netlist.states.size(), nl->states.size());

  // 2. Emit zero-FFI informal compiled bundle.
  const auto bundle_dir = tmp_dir / "bundle";
  auto bundle = sv::kdb::EmitInformalBundle(*loaded, bundle_dir);
  ASSERT_TRUE(bundle.has_value());
  EXPECT_TRUE(std::filesystem::exists(bundle->btor2_path));
  EXPECT_TRUE(std::filesystem::exists(bundle->manifest_path));

  // 3. Parse a BTOR2 CEX witness driving rst=1 then en=1 for 3 cycles to hit cnt==3.
  const std::string witness =
      "sat\n"
      "b0\n"
      "#0\n"
      "0 0000 bad_cnt.cnt#0\n"
      "@0\n"
      "0 0 clk@0\n"
      "1 1 rst@0\n"
      "2 0 en@0\n"
      "@1\n"
      "0 0 clk@1\n"
      "1 0 rst@1\n"
      "2 1 en@1\n"
      "@2\n"
      "0 0 clk@2\n"
      "1 0 rst@2\n"
      "2 1 en@2\n"
      "@3\n"
      "0 0 clk@3\n"
      "1 0 rst@3\n"
      "2 1 en@3\n"
      ".\n";

  auto trace = sv::kdb::ParseBtor2Witness(witness, loaded->netlist);
  ASSERT_TRUE(trace.has_value());
  EXPECT_EQ(trace->property_tag, "b0");
  ASSERT_EQ(trace->frames.size(), 4u);

  auto tb_sv = sv::kdb::EmitReplayTestbench(*trace, loaded->netlist);
  ASSERT_TRUE(tb_sv.has_value());

  // 4. Simulate DUT + generated replay testbench live inside sv++ Kernel and verify assertion
  // fires.
  const auto dut_file = tmp_dir / "bad_cnt.sv";
  const auto tb_file = tmp_dir / "tb_replay.sv";
  {
    std::ofstream f1(dut_file);
    f1 << dut_sv;
    std::ofstream f2(tb_file);
    f2 << *tb_sv;
  }

  svpp::frontend::CompileOptions copts;
  copts.top_module = "tb_replay_bad_cnt";
  auto sim_design = svpp::frontend::CompileFiles({dut_file, tb_file}, copts);
  ASSERT_TRUE(sim_design.has_value()) << sim_design.error().Format();

  svpp::sim::Kernel kernel(*sim_design);
  svpp::wavedb::WaveDb wdb;
  svpp::wavedb::WaveDbRecorder rec(wdb, *sim_design);
  rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&rec);

  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_GT(run->assertions_failed, 0u);

  const auto vcd_path = tmp_dir / "cex.vcd";
  EXPECT_TRUE(wdb.WriteVcd(vcd_path).has_value());
  EXPECT_TRUE(std::filesystem::exists(vcd_path));

  std::filesystem::remove_all(tmp_dir);
}

#ifdef SVPP_HAS_LP
TEST(SvppKdbReplayTest, IrPowerStaticUpfBridgeMatchesSystemcLp) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_ir_power_gtest";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  const auto upf_file = tmp_dir / "soc.upf";
  {
    std::ofstream ofs(upf_file);
    ofs << "upf_version 3.1\n"
           "create_power_domain PD_TOP -include_scope\n"
           "create_power_domain PD_ACCEL -elements {u_accel}\n"
           "create_supply_net VDD -domain PD_TOP\n"
           "create_supply_net VDD_SW -domain PD_ACCEL\n"
           "create_supply_net VSS -domain PD_TOP\n"
           "create_power_switch SW_ACCEL -domain PD_ACCEL "
           "-input_supply_port {in VDD} -output_supply_port {out VDD_SW} "
           "-control_port {ctrl pmu_en}\n";
  }

  auto json = svpp::lp::ExportStaticUpfIntentJson(upf_file);
  ASSERT_TRUE(json.has_value()) << json.error().Format();
  EXPECT_NE(json->find("PD_ACCEL"), std::string::npos);

  auto violations = svpp::lp::StaticLintUpfFile(upf_file);
  ASSERT_TRUE(violations.has_value()) << violations.error().Format();
  // Switchable domain PD_ACCEL has no isolation rule -> LP-ISO-001 should fire!
  bool saw_iso = false;
  for (const auto& v : *violations) {
    if (v.find("LP-ISO-001") != std::string::npos) {
      saw_iso = true;
    }
  }
  EXPECT_TRUE(saw_iso);

  std::filesystem::remove_all(tmp_dir);
}
#endif

}  // namespace
