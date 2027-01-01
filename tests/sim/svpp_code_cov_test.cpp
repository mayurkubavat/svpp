// =============================================================================
// tests/sim/svpp_code_cov_test.cpp — RTL Code Coverage & Unified UCIS Tests
// =============================================================================

#include <gtest/gtest.h>
#include <yyjson.h>

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/ucis_db.hpp"
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace {

[[nodiscard]] std::string ReadFileText(const std::filesystem::path& p) {
  std::ifstream in(p);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

TEST(SvppCodeCovTest, UcisPreservesScaledTicksAndOmitsAmbiguousRoot) {
  svpp::ir::SimDesign design;
  design.timescale.precision_exp = -11;
  design.scopes.emplace_back().module_name = "a&b";
  svpp::sim::CodeCoverageReport report;
  const auto file = std::filesystem::temp_directory_path() / "svpp_scaled_ticks.xml";
  report.SetRunContext(design, UINT64_MAX);
  ASSERT_TRUE(svpp::sim::WriteCodeCoverageUcisXml(report, file.string()).has_value());
  const auto xml = ReadFileText(file);
  EXPECT_TRUE(xml.contains(R"(simtime="184467440737095516150" timeunit="ps")"));
  EXPECT_TRUE(xml.contains(R"(moduleName="a&amp;b")"));

  design.scopes.emplace_back().module_name = "second";
  design.timescale.precision_exp = -10;
  report.SetRunContext(design, 0);
  ASSERT_TRUE(svpp::sim::WriteCodeCoverageUcisXml(report, file.string()).has_value());
  const auto zero = ReadFileText(file);
  EXPECT_TRUE(zero.contains(R"(simtime="0" timeunit="ps")"));
  EXPECT_FALSE(zero.contains("moduleName="));
  std::filesystem::remove(file);
}

TEST(SvppCodeCovTest, DeterministicLineBranchToggleAndEnumFsmCoverage) {
  constexpr const char* kSrc = R"sv(
module fsm_alu_dut (
  input  logic       clk,
  input  logic       rst_n,
  input  logic       go,
  input  logic       pause_req,
  input  logic       finish_req,
  input  logic [1:0] op,
  input  logic [3:0] a,
  output logic [3:0] y,
  output logic       busy
);
  typedef enum logic [1:0] {
    IDLE  = 2'd0,
    RUN   = 2'd1,
    PAUSE = 2'd2,
    DONE  = 2'd3
  } state_e;

  state_e state, next_state;

  // Ternary expression: only true branch will be hit when rst_n=1 & state==RUN, false otherwise.
  assign busy = (state == RUN) ? 1'b1 : 1'b0;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      state <= IDLE;
    end else begin
      state <= next_state;
    end
  end

  always_comb begin
    next_state = state;
    case (state)
      IDLE: begin
        if (go) begin
          next_state = RUN;
        end
      end
      RUN: begin
        if (pause_req) begin
          next_state = PAUSE;
        end else if (finish_req) begin
          next_state = DONE;
        end
      end
      PAUSE: begin
        if (!pause_req) begin
          next_state = RUN;
        end
      end
      DONE: begin
        next_state = IDLE;
      end
    endcase
  end

  // Case block where arm 2'd2 and default are intentionally never exercised.
  always_comb begin
    case (op)
      2'd0: y = a;
      2'd1: y = ~a;
      2'd2: y = 4'hA;
      default: y = 4'h0;
    endcase
  end
endmodule

module top;
  logic       clk = 0;
  logic       rst_n = 0;
  logic       go = 0;
  logic       pause_req = 0;
  logic       finish_req = 0;
  logic [1:0] op = 2'd0;
  logic [3:0] a = 4'b0000;
  logic [3:0] y;
  logic       busy;

  fsm_alu_dut u_dut (
    .clk(clk), .rst_n(rst_n), .go(go), .pause_req(pause_req),
    .finish_req(finish_req), .op(op), .a(a), .y(y), .busy(busy)
  );

  always #5 clk = ~clk;

  initial begin
    // Reset pulse (state -> IDLE). Note: X->0 edges must NOT count as toggle coverage!
    rst_n = 0;
    #12;
    rst_n = 1;
    // Drive a[0] and a[1] through 0->1->0, leave a[2] at 0->1 only, leave a[3] untouched (0).
    a = 4'b0111;
    op = 2'd0;
    go = 1;
    @(posedge clk);  // IDLE -> RUN
    #1;
    go = 0;
    a = 4'b0100;     // a[0], a[1] fall 1->0; a[2] stays 1 (no 1->0); a[3] stays 0 (no 0->1 or 1->0)
    op = 2'd1;
    finish_req = 1;
    @(posedge clk);  // RUN -> DONE (never enters PAUSE!)
    #1;
    finish_req = 0;
    @(posedge clk);  // DONE -> IDLE
    #5;
    $finish;
  end
endmodule
)sv";

  auto design = svpp::frontend::CompileString("cov_dut.sv", kSrc);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::CodeCoverageCollector collector(*design);
  svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.max_time = 200});
  kernel.SetCodeCoverageCollector(&collector);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const svpp::sim::CodeCoverageReport rep = collector.BuildReport();

  // 1. Line coverage: must have both covered and uncovered lines (PAUSE branch & op==2/default).
  EXPECT_GT(rep.line_summary.total, 15u);
  EXPECT_GT(rep.line_summary.covered, 10u);
  EXPECT_LT(rep.line_summary.covered, rep.line_summary.total);
  EXPECT_GT(rep.line_summary.pct, 0.0);
  EXPECT_LT(rep.line_summary.pct, 100.0);

  // 2. Branch coverage: verify ternary, if/else, and case arms are tracked accurately.
  bool found_ternary = false;
  bool found_op_case = false;
  for (const auto& br : rep.branches) {
    if (br.kind == "ternary" && br.scope == "top.u_dut") {
      found_ternary = true;
      ASSERT_EQ(br.arms.size(), 2u);
      EXPECT_GT(br.arms[0].hits, 0u);  // state == RUN
      EXPECT_GT(br.arms[1].hits, 0u);  // state != RUN
    }
    if (br.kind == "case" && br.condition == "op") {
      found_op_case = true;
      ASSERT_EQ(br.arms.size(), 4u);
      EXPECT_GT(br.arms[0].hits, 0u);  // 2'd0
      EXPECT_GT(br.arms[1].hits, 0u);  // 2'd1
      EXPECT_EQ(br.arms[2].hits, 0u);  // 2'd2 uncovered hole!
      EXPECT_EQ(br.arms[3].hits, 0u);  // default uncovered hole!
    }
  }
  EXPECT_TRUE(found_ternary);
  EXPECT_TRUE(found_op_case);

  // 3. Toggle coverage: check exact per-bit 0->1 and 1->0 counts on `top.u_dut.a` (4-bit):
  //    bit 0: 0->1 (1), 1->0 (1) => 2/2
  //    bit 1: 0->1 (1), 1->0 (1) => 2/2
  //    bit 2: 0->1 (1), 1->0 (0) => 1/2
  //    bit 3: 0->1 (0), 1->0 (0) => 0/2
  //    Total = 5 / 8 = 62.5%!
  bool found_a_toggle = false;
  for (const auto& t : rep.toggles) {
    if (t.full_path == "top.u_dut.a") {
      found_a_toggle = true;
      ASSERT_EQ(t.width, 4u);
      ASSERT_EQ(t.bits.size(), 4u);
      EXPECT_EQ(t.bits[0].rise_01, 1u);
      EXPECT_EQ(t.bits[0].fall_10, 1u);
      EXPECT_EQ(t.bits[1].rise_01, 1u);
      EXPECT_EQ(t.bits[1].fall_10, 1u);
      EXPECT_EQ(t.bits[2].rise_01, 1u);
      EXPECT_EQ(t.bits[2].fall_10, 0u);
      EXPECT_EQ(t.bits[3].rise_01, 0u);
      EXPECT_EQ(t.bits[3].fall_10, 0u);
      EXPECT_EQ(t.covered_bins, 5u);
      EXPECT_EQ(t.total_bins, 8u);
      EXPECT_DOUBLE_EQ(t.pct, 62.5);
    }
  }
  EXPECT_TRUE(found_a_toggle);

  // 4. FSM coverage: enum FSM `top.u_dut.state` has 4 states (IDLE, RUN, PAUSE, DONE) and
  //    5 static transitions (IDLE->RUN, RUN->PAUSE, RUN->DONE, PAUSE->RUN, DONE->IDLE).
  //    Test exercised IDLE, RUN, DONE (3/4 = 75%) and IDLE->RUN, RUN->DONE, DONE->IDLE (3/5 = 60%).
  ASSERT_EQ(rep.fsms.size(), 1u);
  const auto& fsm = rep.fsms[0];
  EXPECT_EQ(fsm.full_path, "top.u_dut.state");
  EXPECT_EQ(fsm.covered_states, 3u);
  EXPECT_EQ(fsm.total_states, 4u);
  EXPECT_DOUBLE_EQ(fsm.state_pct, 75.0);
  EXPECT_EQ(fsm.covered_transitions, 3u);
  EXPECT_EQ(fsm.total_transitions, 5u);
  EXPECT_DOUBLE_EQ(fsm.transition_pct, 60.0);

  // Check exact hole: PAUSE state has 0 hits.
  bool found_pause_hole = false;
  for (const auto& s : fsm.states) {
    if (s.name == "PAUSE") {
      found_pause_hole = (s.hits == 0u);
    }
  }
  EXPECT_TRUE(found_pause_hole);

  // 5. Human-readable summary table & JSON schema validation via yyjson.
  const std::string text = svpp::sim::FormatCodeCoverageSummaryText(rep);
  EXPECT_NE(text.find("FSM States"), std::string::npos);
  EXPECT_NE(text.find("PAUSE"), std::string::npos);

  const std::string json = svpp::sim::FormatCodeCoverageJson(rep);
  yyjson_doc* jdoc = yyjson_read(json.data(), json.size(), 0);
  ASSERT_NE(jdoc, nullptr) << "invalid code coverage JSON: " << json;
  yyjson_val* root = yyjson_doc_get_root(jdoc);
  ASSERT_TRUE(yyjson_is_obj(root));
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "schema")), "svpp.code_cov/1");
  yyjson_val* summary = yyjson_obj_get(root, "summary");
  ASSERT_TRUE(yyjson_is_obj(summary));
  EXPECT_DOUBLE_EQ(yyjson_get_real(yyjson_obj_get(yyjson_obj_get(summary, "fsm_state"), "pct")),
                   75.0);
  EXPECT_DOUBLE_EQ(
      yyjson_get_real(yyjson_obj_get(yyjson_obj_get(summary, "fsm_transition"), "pct")), 60.0);
  yyjson_val* holes = yyjson_obj_get(root, "holes");
  ASSERT_TRUE(yyjson_is_obj(holes));
  EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(holes, "fsm_states")), 1u);
  EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(holes, "fsm_transitions")), 2u);
  yyjson_doc_free(jdoc);

  // 6. Standalone UCIS XML generation (works in Sim-Only builds too!).
  const auto ucis_path = std::filesystem::temp_directory_path() / "svpp_code_cov_standalone.xml";
  ASSERT_TRUE(svpp::sim::WriteCodeCoverageUcisXml(rep, ucis_path.string()).has_value());
  const std::string xml = ReadFileText(ucis_path);
  std::filesystem::remove(ucis_path);
  EXPECT_NE(xml.find("<ucis:UCIS"), std::string::npos);
  EXPECT_NE(xml.find("<statementCoverage>"), std::string::npos);
  EXPECT_NE(xml.find("<branchCoverage>"), std::string::npos);
  EXPECT_NE(xml.find("<toggleCoverage>"), std::string::npos);
  EXPECT_NE(xml.find("<fsmCoverage>"), std::string::npos);
  EXPECT_NE(xml.find("fsmState name=\"PAUSE\""), std::string::npos);
  EXPECT_NE(xml.find("</ucis:UCIS>"), std::string::npos);
}

TEST(SvppCodeCovTest, LocalparamFsmAndToggleIgnoresXZEdges) {
  constexpr const char* kSrc = R"sv(
module lp_fsm;
  localparam logic [1:0] S_INIT = 2'd0;
  localparam logic [1:0] S_WORK = 2'd1;
  localparam logic [1:0] S_ERR  = 2'd2;

  logic clk = 0;
  logic [1:0] st;
  logic [1:0] xsig;

  always #5 clk = ~clk;

  always @(posedge clk) begin
    case (st)
      S_INIT: st <= S_WORK;
      S_WORK: st <= S_INIT;
      S_ERR:  st <= S_INIT;
      default: st <= S_INIT;
    endcase
  end

  initial begin
    // xsig starts X, goes X->1, 1->X, X->Z, Z->0: ZERO binary 0->1 or 1->0 toggles!
    #1 xsig = 2'b11;
    #2 xsig = 2'bxx;
    #2 xsig = 2'bzz;
    #2 xsig = 2'b00;
    // Initialize st -> S_INIT and step two clock edges: S_INIT -> S_WORK -> S_INIT.
    st = S_INIT;
    @(posedge clk);
    @(posedge clk);
    #2;
    $finish;
  end
endmodule
)sv";

  auto design = svpp::frontend::CompileString("lp_fsm.sv", kSrc);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::CodeCoverageCollector collector(*design);
  svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.max_time = 100});
  kernel.SetCodeCoverageCollector(&collector);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const svpp::sim::CodeCoverageReport rep = collector.BuildReport();

  // Verify X/Z edges produced 0 toggle hits on `lp_fsm.xsig`.
  bool found_xsig = false;
  for (const auto& t : rep.toggles) {
    if (t.full_path == "lp_fsm.xsig") {
      found_xsig = true;
      EXPECT_EQ(t.covered_bins, 0u);
      EXPECT_DOUBLE_EQ(t.pct, 0.0);
    }
  }
  EXPECT_TRUE(found_xsig);

  // Verify localparam FSM auto-detected with real localparam names (S_INIT, S_WORK, S_ERR).
  ASSERT_EQ(rep.fsms.size(), 1u);
  EXPECT_EQ(rep.fsms[0].full_path, "lp_fsm.st");
  EXPECT_EQ(rep.fsms[0].covered_states, 2u);
  EXPECT_EQ(rep.fsms[0].total_states, 3u);
  EXPECT_EQ(rep.fsms[0].covered_transitions, 2u);
  EXPECT_EQ(rep.fsms[0].total_transitions, 3u);
}

#ifdef SVPP_HAS_FC4SC
TEST(SvppCodeCovTest, UnifiedUcisMergesRtlCodeAndFc4scFunctionalCoverage) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk = 0;
  logic [1:0] mode = 2'd0;
  logic out_flag;

  assign out_flag = (mode == 2'd1) ? 1'b1 : 1'b0;

  covergroup cg_mode @(posedge clk);
    cp_mode: coverpoint mode {
      bins m0 = {0};
      bins m1 = {1};
      bins m2 = {2};
    }
  endgroup

  cg_mode cg;
  initial begin
    cg = new();
    mode = 2'd0; #5; clk = 1; #5; clk = 0;
    mode = 2'd1; #5; clk = 1; #5; clk = 0;
    $finish;
  end
endmodule
)sv";

  svpp::frontend::CompileOptions copts;
  copts.features.enable_coverage = true;
  auto design = svpp::frontend::CompileString("unified_ucis.sv", kSrc, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::CodeCoverageCollector code_cov(*design);
  auto fc4sc_cov = svpp::fc4sc_adapter::CreateFc4scCollector();
  ASSERT_NE(fc4sc_cov, nullptr);

  svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.max_time = 100});
  kernel.SetCodeCoverageCollector(&code_cov);
  kernel.SetCoverageCollector(fc4sc_cov.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  auto crep = code_cov.BuildReport();
  crep.SetRunContext(*design, kernel.CurrentTime());
  const auto ucis_path = std::filesystem::temp_directory_path() / "svpp_unified_ucis_test.xml";
  auto st = svpp::fc4sc_adapter::SaveUnifiedUcis(fc4sc_cov.get(), &crep, ucis_path.string());
  ASSERT_TRUE(st.has_value()) << st.error().Format();

  const std::string xml = ReadFileText(ucis_path);
  EXPECT_TRUE(xml.contains(R"(simtime="20" timeunit="ns")"));
  EXPECT_NE(xml.find("<covergroupCoverage>"), std::string::npos);
  EXPECT_NE(xml.find("<statementCoverage>"), std::string::npos);
  EXPECT_NE(xml.find("<branchCoverage>"), std::string::npos);
  EXPECT_NE(xml.find("<toggleCoverage>"), std::string::npos);

  // Verify FC4SC UCIS reader cleanly round-trips the functional covergroup from the Unified XML!
  auto parsed = svpp::fc4sc_adapter::ReadUcisCoverageReport(ucis_path.string());
  std::filesystem::remove(ucis_path);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().Format();
  ASSERT_EQ(parsed->covergroups.size(), 1u);
  EXPECT_NEAR(parsed->covergroups[0].inst_coverage_pct, 200.0 / 3.0, 0.2);

  // Verify nested parent directories are created automatically for UCIS outputs (L9).
  std::error_code ec;
  const auto nested_root = std::filesystem::temp_directory_path(ec) / "svpp_l9_cov_nested";
  std::filesystem::remove_all(nested_root, ec);
  const auto nested_code_xml = nested_root / "code" / "deep" / "code.xml";
  const auto nested_func_xml = nested_root / "func" / "deep" / "func.xml";
  const auto nested_uni_xml = nested_root / "uni" / "deep" / "uni.xml";
  ASSERT_TRUE(svpp::sim::WriteCodeCoverageUcisXml(crep, nested_code_xml.string()).has_value());
  ASSERT_TRUE(fc4sc_cov->SaveUcis(nested_func_xml.string()).has_value());
  ASSERT_TRUE(svpp::fc4sc_adapter::SaveUnifiedUcis(fc4sc_cov.get(), &crep, nested_uni_xml.string())
                  .has_value());
  EXPECT_TRUE(std::filesystem::exists(nested_code_xml));
  EXPECT_TRUE(std::filesystem::exists(nested_func_xml));
  EXPECT_TRUE(std::filesystem::exists(nested_uni_xml));
  std::filesystem::remove_all(nested_root, ec);
}
#endif

#ifdef SVPP_CLI_BIN_PATH
TEST(SvppCodeCovTest, CliCodeCovFlagsProduceSummaryJsonAndUcis) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_cli_code_cov_test";
  std::filesystem::create_directories(tmp_dir);
  const auto sv_file = tmp_dir / "dut.sv";
  const auto json_file = tmp_dir / "cov.json";
  const auto ucis_file = tmp_dir / "cov.xml";
  const auto out_file = tmp_dir / "stdout.txt";
  {
    std::ofstream f(sv_file);
    f << "`timescale 1ns/100ps\nmodule measured_dut;\n"
      << "  logic [1:0] x = 2'd0;\n"
      << "  logic y;\n"
      << "  assign y = (x == 2'd1) ? 1'b1 : 1'b0;\n"
      << "  initial begin\n"
      << "    #5 x = 2'd1;\n"
      << "    #5 x = 2'd0;\n"
      << "    #5 $finish;\n"
      << "  end\n"
      << "endmodule\n";
  }

  const std::string cmd = std::string("\"") + SVPP_CLI_BIN_PATH +
                          "\" --code-cov --code-cov-json \"" + json_file.string() + "\" --ucis \"" +
                          ucis_file.string() + "\" \"" + sv_file.string() + "\" > \"" +
                          out_file.string() + "\"";
  const int rc = std::system(cmd.c_str());
  EXPECT_EQ(rc, 0);

  const std::string stdout_txt = ReadFileText(out_file);
  EXPECT_NE(stdout_txt.find("RTL Code Coverage Summary"), std::string::npos);

  const std::string json_txt = ReadFileText(json_file);
  yyjson_doc* doc = yyjson_read(json_txt.data(), json_txt.size(), 0);
  ASSERT_NE(doc, nullptr) << json_txt;
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "schema")),
               "svpp.code_cov/1");
  yyjson_doc_free(doc);

  const std::string ucis_txt = ReadFileText(ucis_file);
  EXPECT_NE(ucis_txt.find("<ucis:UCIS"), std::string::npos);
  EXPECT_NE(ucis_txt.find("<toggleCoverage>"), std::string::npos);
  EXPECT_TRUE(ucis_txt.contains(R"(simtime="15000" timeunit="ps")"));
  EXPECT_TRUE(ucis_txt.contains(R"(moduleName="measured_dut")"));

  // Verify `sv++ cov-report` (text + JSON) does NOT drop RTL code coverage even with FC4SC=ON.
  const auto rep_txt_file = tmp_dir / "cov_rep.txt";
  const auto rep_json_file = tmp_dir / "cov_rep.json";
  const std::string rep_txt_cmd = std::string("\"") + SVPP_CLI_BIN_PATH + "\" cov-report \"" +
                                  ucis_file.string() + "\" > \"" + rep_txt_file.string() + "\"";
  EXPECT_EQ(std::system(rep_txt_cmd.c_str()), 0);
  const std::string rep_txt = ReadFileText(rep_txt_file);
  EXPECT_NE(rep_txt.find("RTL Code Coverage Summary"), std::string::npos) << rep_txt;

  const std::string rep_json_cmd = std::string("\"") + SVPP_CLI_BIN_PATH +
                                   "\" cov-report --json \"" + ucis_file.string() + "\" > \"" +
                                   rep_json_file.string() + "\"";
  EXPECT_EQ(std::system(rep_json_cmd.c_str()), 0);
  const std::string rep_json = ReadFileText(rep_json_file);
  yyjson_doc* rdoc = yyjson_read(rep_json.data(), rep_json.size(), 0);
  ASSERT_NE(rdoc, nullptr) << rep_json;
  yyjson_val* rroot = yyjson_doc_get_root(rdoc);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(rroot, "schema")), "svpp.code_cov/1");
  yyjson_val* rsum = yyjson_obj_get(rroot, "summary");
  ASSERT_TRUE(yyjson_is_obj(rsum));
  EXPECT_GT(yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(rsum, "toggle"), "covered")), 0u);
  yyjson_doc_free(rdoc);

  std::filesystem::remove_all(tmp_dir);
}

TEST(SvppCodeCovTest, UnifiedUcisSvaAssertionCoverageAndCovReport) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk = 0;
  logic req = 0;
  logic gnt = 0;
  logic y;

  assign y = req ? gnt : 1'b0;
  always #5 clk = ~clk;

  p_req_gnt: assert property (@(posedge clk) req |-> gnt);
  c_req_gnt: cover property (@(posedge clk) req && gnt);
`ifdef SVPP_TEST_FC4SC
  covergroup cg_req @(posedge clk);
    cp_req: coverpoint req { bins lo = {0}; bins hi = {1}; }
  endgroup
  cg_req cg;
`endif

  initial begin
`ifdef SVPP_TEST_FC4SC
    cg = new();
`endif
    @(negedge clk); req = 1; gnt = 1;
    @(negedge clk); req = 0; gnt = 0;
    @(negedge clk);
    $finish;
  end
endmodule
)sv";

  svpp::frontend::CompileOptions copts;
#ifdef SVPP_HAS_FC4SC
  copts.features.enable_coverage = true;
  copts.defines.emplace("SVPP_TEST_FC4SC", "1");
#endif
  auto design = svpp::frontend::CompileString("sva_ucis.sv", kSrc, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::CodeCoverageCollector code_cov(*design);
  svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.max_time = 200});
  kernel.SetCodeCoverageCollector(&code_cov);
#ifdef SVPP_HAS_FC4SC
  auto fc4sc_cov = svpp::fc4sc_adapter::CreateFc4scCollector();
  ASSERT_NE(fc4sc_cov, nullptr);
  kernel.SetCoverageCollector(fc4sc_cov.get());
#endif
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  ASSERT_FALSE(res->assertion_stats.empty());

  svpp::sim::UnifiedCoverageDb db;
  db.test_name = "sva_unified_test";
  db.code = code_cov.BuildReport();
#ifdef SVPP_HAS_FC4SC
  db.functional = fc4sc_cov->BuildReport();
#endif
  svpp::sim::PopulateAssertionCoverageFromStats(db, res->assertion_stats);
  EXPECT_GE(db.assertions.size(), 2u);
  EXPECT_GT(db.assertion_summary.covered_assertions, 0u);
  EXPECT_GT(db.assertion_summary.pct, 0.0);

  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_sva_ucis_test";
  std::filesystem::create_directories(tmp_dir);
  const auto ucis_file = tmp_dir / "unified_sva.xml";
  ASSERT_TRUE(svpp::sim::WriteUnifiedUcisXml(db, ucis_file.string()).has_value());

  const std::string xml = ReadFileText(ucis_file);
  EXPECT_NE(xml.find("<assertionCoverage>"), std::string::npos) << xml;
  EXPECT_NE(xml.find("p_req_gnt"), std::string::npos) << xml;
  EXPECT_NE(xml.find("c_req_gnt"), std::string::npos) << xml;

  auto rt_db = svpp::sim::ReadUnifiedUcisXml(ucis_file.string());
  ASSERT_TRUE(rt_db.has_value()) << rt_db.error().Format();
  EXPECT_EQ(rt_db->assertions.size(), db.assertions.size());
  EXPECT_EQ(rt_db->assertion_summary.covered_assertions, db.assertion_summary.covered_assertions);
  EXPECT_GT(rt_db->code.lines.size(), 0u);

  const auto rep_txt_file = tmp_dir / "rep.txt";
  const auto rep_json_file = tmp_dir / "rep.json";
  EXPECT_EQ(std::system((std::string("\"") + SVPP_CLI_BIN_PATH + "\" cov-report \"" +
                         ucis_file.string() + "\" > \"" + rep_txt_file.string() + "\"")
                            .c_str()),
            0);
  const std::string rep_txt = ReadFileText(rep_txt_file);
  EXPECT_NE(rep_txt.find("RTL Code Coverage Summary"), std::string::npos) << rep_txt;
  EXPECT_NE(rep_txt.find("SVA Assertion Coverage Summary"), std::string::npos) << rep_txt;
#ifdef SVPP_HAS_FC4SC
  EXPECT_NE(rep_txt.find("Total Coverage:"), std::string::npos) << rep_txt;
#endif

  EXPECT_EQ(std::system((std::string("\"") + SVPP_CLI_BIN_PATH + "\" cov-report --json \"" +
                         ucis_file.string() + "\" > \"" + rep_json_file.string() + "\"")
                            .c_str()),
            0);
  const std::string rep_json = ReadFileText(rep_json_file);
  yyjson_doc* jdoc = yyjson_read(rep_json.data(), rep_json.size(), 0);
  ASSERT_NE(jdoc, nullptr) << rep_json;
  yyjson_val* jroot = yyjson_doc_get_root(jdoc);
  ASSERT_TRUE(yyjson_is_obj(jroot));
#ifdef SVPP_HAS_FC4SC
  EXPECT_NE(yyjson_obj_get(jroot, "total_coverage_pct"), nullptr) << rep_json;
  EXPECT_NE(yyjson_obj_get(jroot, "code_coverage"), nullptr) << rep_json;
#else
  EXPECT_NE(yyjson_obj_get(jroot, "summary"), nullptr) << rep_json;
#endif
  yyjson_val* sva_obj = yyjson_obj_get(jroot, "assertion_coverage");
  ASSERT_TRUE(yyjson_is_obj(sva_obj)) << rep_json;
  EXPECT_GT(yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(sva_obj, "summary"), "covered")), 0u);
  yyjson_doc_free(jdoc);

  // Verify MergeUnifiedUcis merges SVA assertions and sums counts across seeds.
  const std::array<svpp::sim::UnifiedCoverageDb, 2> pair{*rt_db, *rt_db};
  auto merged_db = svpp::sim::MergeUnifiedUcis(pair);
  ASSERT_TRUE(merged_db.has_value()) << merged_db.error().Format();
  ASSERT_EQ(merged_db->assertions.size(), rt_db->assertions.size());
  EXPECT_EQ(merged_db->assertion_summary.total_attempts,
            2u * rt_db->assertion_summary.total_attempts);
  EXPECT_EQ(merged_db->assertion_summary.total_passes, 2u * rt_db->assertion_summary.total_passes);

  // Verify live CLI `sv++ --ucis` emits `<assertionCoverage>` directly without manual wiring.
  const auto cli_sv = tmp_dir / "live_sva.sv";
  const auto cli_ucis = tmp_dir / "live_sva.xml";
  {
    std::ofstream f(cli_sv);
    f << "module top;\n"
      << "  logic clk = 0, req = 0, gnt = 0;\n"
      << "  always #5 clk = ~clk;\n"
      << "  p_live: assert property (@(posedge clk) req |-> gnt);\n"
      << "  c_live: cover property (@(posedge clk) req && gnt);\n"
      << "  initial begin\n"
      << "    @(negedge clk); req = 1; gnt = 1;\n"
      << "    @(negedge clk); req = 0; gnt = 0;\n"
      << "    @(negedge clk); $finish;\n"
      << "  end\n"
      << "endmodule\n";
  }
  EXPECT_EQ(std::system((std::string("\"") + SVPP_CLI_BIN_PATH + "\" --ucis \"" +
                         cli_ucis.string() + "\" \"" + cli_sv.string() + "\"")
                            .c_str()),
            0);
  const std::string live_xml = ReadFileText(cli_ucis);
  EXPECT_NE(live_xml.find("<assertionCoverage>"), std::string::npos) << live_xml;
  EXPECT_NE(live_xml.find("p_live"), std::string::npos) << live_xml;
  EXPECT_NE(live_xml.find("c_live"), std::string::npos) << live_xml;

  std::filesystem::remove_all(tmp_dir);
}

TEST(SvppCodeCovTest, CliCovMergePreservesCodeFunctionalAndSvaCoverage) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_cli_cov_merge_unified_test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  const auto sv_file = tmp_dir / "dut.sv";
  const auto xml_a = tmp_dir / "run_a.xml";
  const auto xml_b = tmp_dir / "run_b.xml";
  const auto xml_merged = tmp_dir / "merged.xml";

  {
    std::ofstream f(sv_file);
    f << R"sv(
module top;
  logic clk = 0;
  logic [1:0] mode = 2'd0;
  logic req = 0, gnt = 0, out_flag = 0;
  always #5 clk = ~clk;

  always_comb begin
    if (mode == 2'd1) out_flag = 1'b1;
    else out_flag = 1'b0;
  end

  p_ack: assert property (@(posedge clk) req |-> gnt);
  c_ack: cover property (@(posedge clk) req && gnt);

  covergroup cg_mode @(posedge clk);
    cp_mode: coverpoint mode {
      bins m0 = {0};
      bins m1 = {1};
      bins m2 = {2};
    }
  endgroup
  cg_mode cg;

  initial begin
    cg = new();
    if ($test$plusargs("RUN_B")) begin
      @(negedge clk); mode = 2'd1; req = 1; gnt = 1;
      @(negedge clk); mode = 2'd2; req = 0; gnt = 0;
    end else begin
      @(negedge clk); mode = 2'd0; req = 1; gnt = 1;
      @(negedge clk); mode = 2'd0; req = 0; gnt = 0;
    end
    @(negedge clk);
    $finish;
  end
endmodule
)sv";
  }

  ASSERT_EQ(std::system((std::string("\"") + SVPP_CLI_BIN_PATH + "\" --ucis \"" + xml_a.string() +
                         "\" \"" + sv_file.string() + "\"")
                            .c_str()),
            0);
  ASSERT_EQ(std::system((std::string("\"") + SVPP_CLI_BIN_PATH + "\" --ucis \"" + xml_b.string() +
                         "\" +RUN_B \"" + sv_file.string() + "\"")
                            .c_str()),
            0);
  ASSERT_EQ(std::system((std::string("\"") + SVPP_CLI_BIN_PATH + "\" cov-merge \"" +
                         xml_a.string() + "\" \"" + xml_b.string() + "\" -o \"" +
                         xml_merged.string() + "\"")
                            .c_str()),
            0);

  auto db_a = svpp::sim::ReadUnifiedUcisXml(xml_a.string());
  auto db_b = svpp::sim::ReadUnifiedUcisXml(xml_b.string());
  auto db_m = svpp::sim::ReadUnifiedUcisXml(xml_merged.string());
  ASSERT_TRUE(db_a.has_value()) << db_a.error().Format();
  ASSERT_TRUE(db_b.has_value()) << db_b.error().Format();
  ASSERT_TRUE(db_m.has_value()) << db_m.error().Format();

  EXPECT_FALSE(db_m->code.lines.empty());
  EXPECT_FALSE(db_m->code.branches.empty());
  EXPECT_GE(db_m->code.branch_summary.covered, db_a->code.branch_summary.covered);
  EXPECT_GE(db_m->code.branch_summary.covered, db_b->code.branch_summary.covered);
  ASSERT_FALSE(db_m->assertions.empty());
  EXPECT_EQ(db_m->assertion_summary.total_attempts,
            db_a->assertion_summary.total_attempts + db_b->assertion_summary.total_attempts);
  EXPECT_EQ(db_m->assertion_summary.total_passes,
            db_a->assertion_summary.total_passes + db_b->assertion_summary.total_passes);
#ifdef SVPP_HAS_FC4SC
  ASSERT_EQ(db_m->functional.covergroups.size(), 1u);
  EXPECT_NEAR(db_m->functional.covergroups[0].inst_coverage_pct, 100.0, 0.5);
#endif

  std::filesystem::remove_all(tmp_dir);
}
#endif

#ifdef SVPP_HAS_FC4SC
TEST(SvppCodeCovTest, SaveUnifiedUcisWritesSvaAssertionCoverage) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk = 0;
  logic [1:0] mode = 2'd0;
  logic req = 0, gnt = 0;
  always #5 clk = ~clk;

  p_req: assert property (@(posedge clk) req |-> gnt);
  c_req: cover property (@(posedge clk) req && gnt);

  covergroup cg_m @(posedge clk);
    cp_m: coverpoint mode { bins a = {0}; bins b = {1}; }
  endgroup
  cg_m cg;

  initial begin
    cg = new();
    @(negedge clk); mode = 2'd0; req = 1; gnt = 1;
    @(negedge clk); mode = 2'd1; req = 0; gnt = 0;
    @(negedge clk); $finish;
  end
endmodule
)sv";

  svpp::frontend::CompileOptions copts;
  copts.features.enable_coverage = true;
  auto design = svpp::frontend::CompileString("unified_sva_ucis.sv", kSrc, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::CodeCoverageCollector code_cov(*design);
  auto fc4sc_cov = svpp::fc4sc_adapter::CreateFc4scCollector();
  ASSERT_NE(fc4sc_cov, nullptr);

  svpp::sim::Kernel kernel(*design, svpp::sim::RunOptions{.max_time = 200});
  kernel.SetCodeCoverageCollector(&code_cov);
  kernel.SetCoverageCollector(fc4sc_cov.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  auto crep = code_cov.BuildReport();
  crep.SetRunContext(*design, kernel.CurrentTime());
  svpp::sim::UnifiedCoverageDb tmp_sva;
  svpp::sim::PopulateAssertionCoverageFromStats(tmp_sva, kernel.GetAssertionStats());
  ASSERT_GE(tmp_sva.assertions.size(), 2u);

  const auto ucis_path = std::filesystem::temp_directory_path() / "svpp_save_unified_sva_test.xml";
  auto st = svpp::fc4sc_adapter::SaveUnifiedUcis(fc4sc_cov.get(), &crep, ucis_path.string(),
                                                 tmp_sva.assertions);
  ASSERT_TRUE(st.has_value()) << st.error().Format();

  auto loaded = svpp::sim::ReadUnifiedUcisXml(ucis_path.string());
  std::filesystem::remove(ucis_path);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_FALSE(loaded->code.lines.empty());
  ASSERT_EQ(loaded->functional.covergroups.size(), 1u);
  EXPECT_NEAR(loaded->functional.covergroups[0].inst_coverage_pct, 100.0, 0.5);
  ASSERT_EQ(loaded->assertions.size(), tmp_sva.assertions.size());
  EXPECT_GT(loaded->assertion_summary.total_passes, 0u);
  EXPECT_GT(loaded->assertion_summary.total_covers, 0u);
}
#endif

}  // namespace
