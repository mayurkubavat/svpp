// =============================================================================
// tests/sdk/svpp_sdk_v1_test.cpp
// Contract test for the frozen v1 C++23 public SDK facade (`svpp/sdk.hpp`).
// Intentionally includes ONLY `svpp/sdk.hpp` + `<gtest/gtest.h>` + stdlib to
// guarantee zero internal AST/IR/Kernel header leakage.
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "svpp/sdk.hpp"

namespace {

TEST(SvppSdkV1Test, VersionAndCompileErrorDiagnostics) {
  const auto ver = svpp::v1::GetApiVersion();
  EXPECT_EQ(ver.major, 1u);
  EXPECT_EQ(ver.minor, 0u);
  EXPECT_FALSE(ver.product_version.empty());

  svpp::v1::Session session;
  EXPECT_FALSE(session.HasDesign());

  const auto bad =
      session.CompileString("bad.sv", "module broken(input logic a); assign = ; endmodule\n");
  EXPECT_FALSE(bad.ok);
  EXPECT_GT(bad.error_count, 0u);
  EXPECT_FALSE(bad.first_error.empty());
  EXPECT_NE(bad.diagnostics_json.find("svpp.diagnostics/1"), std::string::npos);
}

TEST(SvppSdkV1Test, CompileRunReadSignalEvidenceAndVcdDiff) {
  constexpr const char* kRtl = R"sv(
`timescale 1ns/1ps
module top;
  logic       clk = 0;
  logic [7:0] stage1;
  logic [7:0] out_q;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    out_q <= stage1;
  end

  initial begin
    #12;
    stage1 = 8'h5a;
    #20;
    $display("SDK_V1_OK out=0x%02h", out_q);
    $finish;
  end
endmodule
)sv";

  svpp::v1::Session session;
  const auto cmp = session.CompileString("sdk_smoke.sv", kRtl);
  ASSERT_TRUE(cmp.ok) << cmp.first_error;
  ASSERT_TRUE(session.HasDesign());

  svpp::v1::RunOptions ropts;
  ropts.max_time = 200'000;
  ropts.record_waves = true;
  const auto run = session.Run(ropts);
  ASSERT_TRUE(run.ok) << run.error_message;
  EXPECT_TRUE(run.finished);
  EXPECT_NE(run.stdout_text.find("SDK_V1_OK out=0x5a"), std::string::npos);

  const auto sig = session.ReadSignal("top.out_q");
  ASSERT_TRUE(sig.has_value());
  EXPECT_EQ(sig->width, 8u);
  EXPECT_EQ(sig->value, "8'h5a");
  EXPECT_FALSE(sig->has_x);

  const std::string state_json = session.InspectStateJson(run.end_time);
  EXPECT_NE(state_json.find("\"schema\":\"svpp.evidence/1\""), std::string::npos);
  EXPECT_NE(state_json.find("top.out_q"), std::string::npos);

  const std::string cone_json = session.ActiveDriverConeJson("top.out_q", run.end_time);
  EXPECT_NE(cone_json.find("\"kind\":\"active_driver_cone\""), std::string::npos);

  const std::string xorig_json = session.FindXOriginJson("top.out_q", 8);
  EXPECT_NE(xorig_json.find("\"kind\":\"find_x_origin\""), std::string::npos);

  const auto tmp_vcd = std::filesystem::temp_directory_path() / "svpp_sdk_v1_test.vcd";
  EXPECT_EQ(session.WriteVcd(tmp_vcd), "");
  const std::string diff_json = svpp::v1::Session::DiffTraceFilesJson(tmp_vcd, tmp_vcd);
  EXPECT_NE(diff_json.find("\"diffs\":[]"), std::string::npos);
  std::filesystem::remove(tmp_vcd);
}

}  // namespace
