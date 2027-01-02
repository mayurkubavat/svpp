// =============================================================================
// svpp_separate_compile_ckpt_test.cpp — 3-Step Separate Compile & Partitioned
// Incremental Elaboration Verification (8 Scenarios: Rows 1–2 × 4 Workloads)
// =============================================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "sv/db/svdb.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp_scale_test_helpers.hpp"

namespace {

using namespace svpp;
using namespace svpp::frontend;
using namespace svpp::sim;
using namespace svpp::test_scale;

// =============================================================================
// ROW 1: separate_analyze_lib (4 workloads)
// =============================================================================

TEST(SvppSeparateCompileCkptTest, SeparateAnalyzeLibRtlMultiPartition) {
  ScopedTempDir tmp("sep_rtl");
  const auto lib_dir = tmp.dir / "libs";
  const auto rtl_sv = tmp.dir / "rtl.sv";
  const auto tb_sv = tmp.dir / "tb.sv";
  const auto snap_path = tmp.dir / "soc.svppsnap";
  WriteText(rtl_sv, MultiPartRtlSource());
  WriteText(tb_sv, MultiPartTbSource(8, 5));

  AnalyzeOptions rtl_opts{.work_library = "rtl_lib", .lib_root_dir = lib_dir};
  auto a_rtl = AnalyzeToLibrary({rtl_sv}, rtl_opts);
  ASSERT_TRUE(a_rtl.has_value()) << a_rtl.error().Format();
  EXPECT_EQ(a_rtl->analyzed_units.size(), 3u);

  AnalyzeOptions tb_opts{.work_library = "tb_lib", .lib_root_dir = lib_dir};
  auto a_tb = AnalyzeToLibrary({tb_sv}, tb_opts);
  ASSERT_TRUE(a_tb.has_value()) << a_tb.error().Format();
  EXPECT_EQ(a_tb->analyzed_units.size(), 1u);

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib", "rtl_lib"};
  eopts.top_module = "top";
  eopts.snapshot_out = snap_path;
  auto elab = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  EXPECT_EQ(elab->unit_provenance.at("top"), "tb_lib");
  EXPECT_EQ(elab->unit_provenance.at("alu_lane"), "rtl_lib");
  EXPECT_EQ(elab->unit_provenance.at("mem_bank"), "rtl_lib");
  EXPECT_TRUE(std::filesystem::exists(snap_path));

  auto loaded = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(loaded->design_hash, elab->design_hash);

  Kernel k_snap(loaded->design);
  auto r_snap = k_snap.Run();
  ASSERT_TRUE(r_snap.has_value()) << r_snap.error().Format();

  auto ref_design = CompileFiles({rtl_sv, tb_sv});
  ASSERT_TRUE(ref_design.has_value()) << ref_design.error().Format();
  Kernel k_ref(*ref_design);
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();

  EXPECT_EQ(r_snap->stdout_text, r_ref->stdout_text);
  EXPECT_NE(r_snap->stdout_text.find("RTL y0="), std::string::npos);
  ExpectStateBuffersBitIdentical(*ref_design, k_snap.State(), k_ref.State());

#ifdef SVPP_CLI_BIN_PATH
  const auto cli_libs = tmp.dir / "cli_libs";
  const auto cli_snap = tmp.dir / "cli.svppsnap";
  const auto cli_out = tmp.dir / "cli_sim.out";
  const std::string bin = SVPP_CLI_BIN_PATH;
  const int rc1 = std::system(("\"" + bin + "\" analyze -work rtl_lib --lib-dir \"" +
                               cli_libs.string() + "\" \"" + rtl_sv.string() + "\"")
                                  .c_str());
  ASSERT_EQ(rc1, 0);
  const int rc2 = std::system(("\"" + bin + "\" analyze -work tb_lib --lib-dir \"" +
                               cli_libs.string() + "\" \"" + tb_sv.string() + "\"")
                                  .c_str());
  ASSERT_EQ(rc2, 0);
  const int rc3 =
      std::system(("\"" + bin + "\" elaborate -top top -L tb_lib -L rtl_lib --lib-dir \"" +
                   cli_libs.string() + "\" -o \"" + cli_snap.string() + "\"")
                      .c_str());
  ASSERT_EQ(rc3, 0);
  const int rc4 = std::system(
      ("\"" + bin + "\" simulate \"" + cli_snap.string() + "\" > \"" + cli_out.string() + "\"")
          .c_str());
  ASSERT_EQ(rc4, 0);
  std::ifstream in(cli_out);
  const std::string cli_stdout((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
  EXPECT_EQ(cli_stdout, r_ref->stdout_text);
#endif
}

TEST(SvppSeparateCompileCkptTest, SeparateAnalyzeLibUvmLongRegression) {
  ScopedTempDir tmp("sep_uvm");
  const auto lib_dir = tmp.dir / "libs";
  const auto rtl_sv = tmp.dir / "rtl.sv";
  const auto vip_sv = tmp.dir / "vip.sv";
  const auto tb_sv = tmp.dir / "tb.sv";
  WriteText(rtl_sv, MultiPartRtlSource());
  WriteText(vip_sv, VipPkgSource());
  WriteText(tb_sv, R"(
module tb;
  import vip_pkg::*;
  logic clk = 0;
  logic rst_n = 1;
  logic [7:0] din = 8'd1, dout;
  alu_lane #(8, 5) dut(.clk(clk), .rst_n(rst_n), .din(din), .dout(dout));
  always #5 clk = ~clk;
  initial begin
    Scoreboard sb;
    sb = new();
    for (int i = 0; i < 12; i++) begin
      Txn t;
      @(posedge clk);
      din <= din + 8'd2;
      t = new(i, int'(dout) + i * 3, (i % 2 == 0) ? "even" : "odd");
      sb.record(t);
    end
    $display("UVM_SEP count=%0d chk=%0d even=%0d odd=%0d",
             sb.count, sb.total_chk, sb.hist["even"], sb.hist["odd"]);
    $finish;
  end
endmodule
)");

  ASSERT_TRUE(
      AnalyzeToLibrary({rtl_sv}, {.work_library = "rtl_lib", .lib_root_dir = lib_dir}).has_value());
  ASSERT_TRUE(
      AnalyzeToLibrary({vip_sv}, {.work_library = "vip_lib", .lib_root_dir = lib_dir}).has_value());
  ASSERT_TRUE(
      AnalyzeToLibrary({tb_sv}, {.work_library = "tb_lib", .lib_root_dir = lib_dir}).has_value());

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib", "vip_lib", "rtl_lib"};
  eopts.top_module = "tb";
  eopts.snapshot_out = tmp.dir / "uvm.svppsnap";
  auto elab = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  EXPECT_EQ(elab->unit_provenance.at("vip_pkg"), "vip_lib");
  EXPECT_EQ(elab->unit_provenance.at("alu_lane"), "rtl_lib");

  auto loaded = LoadElaboratedSnapshot(*eopts.snapshot_out);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  Kernel k1(loaded->design);
  auto r1 = k1.Run();
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();

  auto ref_d = CompileFiles({vip_sv, rtl_sv, tb_sv});
  ASSERT_TRUE(ref_d.has_value()) << ref_d.error().Format();
  Kernel k_ref(*ref_d);
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();

  EXPECT_EQ(r1->stdout_text, r_ref->stdout_text);
  EXPECT_NE(r1->stdout_text.find("UVM_SEP count=12"), std::string::npos);
}

TEST(SvppSeparateCompileCkptTest, SeparateAnalyzeLibPostBootFanout) {
  ScopedTempDir tmp("sep_boot");
  const auto lib_dir = tmp.dir / "libs";
  const auto snap_path = tmp.dir / "boot.svppsnap";
  const auto ckpt_path = tmp.dir / "boot.ckpt";

  const std::string boot_rtl = R"(
module boot_ctrl(input logic clk, input logic rst_n, output logic boot_done, output logic [15:0] reg0);
  logic [3:0] cnt = 0;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      cnt <= 0;
      boot_done <= 0;
      reg0 <= 16'h0000;
    end else begin
      cnt <= cnt + 4'd1;
      reg0 <= reg0 + 16'h0101;
      if (cnt == 4'd3) boot_done <= 1'b1;
    end
  end
endmodule
)";
  const std::string boot_tb = R"(
module top;
  logic clk = 0, rst_n = 0;
  logic boot_done;
  logic [15:0] reg0;
  int mode = 0;
  boot_ctrl u_boot(.clk(clk), .rst_n(rst_n), .boot_done(boot_done), .reg0(reg0));
  always #5 clk = ~clk;
  initial begin
    #12 rst_n = 1;
    #50;
    if (!$value$plusargs("MODE=%d", mode)) mode = 1;
    #40;
    $display("BOOT_SEP done=%0b reg0=%0h mode=%0d", boot_done, reg0, mode);
    $finish;
  end
endmodule
)";
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"boot_rtl.sv", boot_rtl}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"boot_tb.sv", boot_tb}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib", "rtl_lib"};
  eopts.top_module = "top";
  eopts.snapshot_out = snap_path;
  ASSERT_TRUE(ElaborateFromLibraries(eopts).has_value());

  auto snap1 = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(snap1.has_value());
  Kernel k_boot(snap1->design);
  ASSERT_TRUE(k_boot.RunUntil(60).has_value());
  ASSERT_TRUE(k_boot.SaveCheckpoint(ckpt_path).has_value());

  auto snap2 = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(snap2.has_value());
  RunOptions ro2;
  ro2.plusargs = {"MODE=7"};
  Kernel k_post(snap2->design, ro2);
  ASSERT_TRUE(k_post.LoadCheckpoint(ckpt_path).has_value());
  auto res = k_post.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("BOOT_SEP done=1"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("mode=7"), std::string::npos);
}

TEST(SvppSeparateCompileCkptTest, SeparateAnalyzeLibIncrementalTbRebuild) {
  ScopedTempDir tmp("sep_incr");
  const auto lib_dir = tmp.dir / "libs";
  const std::string rtl_fast = R"(
module core_unit(input logic [7:0] a, output logic [7:0] y);
  assign y = a + 8'd10;
endmodule
)";
  const std::string rtl_ref = R"(
module core_unit(input logic [7:0] a, output logic [7:0] y);
  assign y = a + 8'd20;
endmodule
)";
  const std::string tb_v1 = R"(
module top;
  logic [7:0] a = 8'd5, y;
  core_unit u_core(.a(a), .y(y));
  initial begin #5; $display("V1 y=%0d", y); $finish; end
endmodule
)";
  const std::string tb_v2 = R"(
module top;
  logic [7:0] a = 8'd9, y;
  core_unit u_core(.a(a), .y(y));
  initial begin #5; $display("V2 y=%0d", y); $finish; end
endmodule
)";
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"fast.sv", rtl_fast}},
                                      {.work_library = "rtl_fast", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"ref.sv", rtl_ref}},
                                      {.work_library = "rtl_ref", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", tb_v1}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());

  ElaborateSnapshotOptions e1;
  e1.lib_root_dir = lib_dir;
  e1.library_search_order = {"tb_lib", "rtl_fast", "rtl_ref"};
  e1.top_module = "top";
  auto s1 = ElaborateFromLibraries(e1);
  ASSERT_TRUE(s1.has_value()) << s1.error().Format();
  EXPECT_EQ(s1->unit_provenance.at("core_unit"), "rtl_fast");
  Kernel k1(s1->design);
  EXPECT_EQ(k1.Run()->stdout_text, "V1 y=15\n");

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", tb_v2}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ElaborateSnapshotOptions e2;
  e2.lib_root_dir = lib_dir;
  e2.library_search_order = {"tb_lib", "rtl_ref"};
  e2.top_module = "top";
  auto s2 = ElaborateFromLibraries(e2);
  ASSERT_TRUE(s2.has_value()) << s2.error().Format();
  EXPECT_EQ(s2->unit_provenance.at("core_unit"), "rtl_ref");
  Kernel k2(s2->design);
  EXPECT_EQ(k2.Run()->stdout_text, "V2 y=29\n");
}

// =============================================================================
// ROW 2: partitioned_incr_elab (4 workloads)
// =============================================================================

TEST(SvppSeparateCompileCkptTest, PartitionedIncrElabRtlMultiPartition) {
  ScopedTempDir tmp("incr_rtl");
  const auto lib_dir = tmp.dir / "libs";
  ElabCache cache(tmp.dir / "cache");

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"rtl.sv", MultiPartRtlSource()}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", MultiPartTbSource(6, 5)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib", "rtl_lib"};
  eopts.top_module = "top";
  eopts.elab_cache = &cache;

  auto cold = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(cold.has_value()) << cold.error().Format();
  EXPECT_EQ(cold->cache_stats.cache_hits, 0u);
  EXPECT_GE(cold->cache_stats.cache_misses, 4u);

  auto warm = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(warm.has_value()) << warm.error().Format();
  EXPECT_EQ(warm->cache_stats.cache_hits, warm->cache_stats.total_partitions);
  EXPECT_EQ(warm->cache_stats.cache_misses, 0u);
  EXPECT_EQ(warm->design_hash, cold->design_hash);
}

TEST(SvppSeparateCompileCkptTest, PartitionedIncrElabUvmLongRegression) {
  ScopedTempDir tmp("incr_uvm");
  const auto lib_dir = tmp.dir / "libs";
  ElabCache cache;

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"rtl.sv", MultiPartRtlSource()}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"vip.sv", VipPkgSource()}},
                                      {.work_library = "vip_lib", .lib_root_dir = lib_dir})
                  .has_value());
  const auto make_tb = [](int n_tx) {
    return "module top;\n"
           "  import vip_pkg::*;\n"
           "  logic clk = 0, rst_n = 1;\n"
           "  logic [7:0] din = 8'd2, y0, y1;\n"
           "  alu_lane #(8, 3) u_lane0(.clk(clk), .rst_n(rst_n), .din(din), .dout(y0));\n"
           "  alu_lane #(8, 7) u_lane1(.clk(clk), .rst_n(rst_n), .din(din), .dout(y1));\n"
           "  always #5 clk = ~clk;\n"
           "  initial begin\n"
           "    Scoreboard sb;\n"
           "    sb = new();\n"
           "    for (int i = 0; i < " +
           std::to_string(n_tx) +
           "; i++) begin\n"
           "      Txn t;\n"
           "      @(posedge clk);\n"
           "      t = new(i, int'(y0 ^ y1), \"run\");\n"
           "      sb.record(t);\n"
           "    end\n"
           "    $display(\"UVM_INCR n=%0d chk=%0d\", sb.count, sb.total_chk);\n"
           "    $finish;\n"
           "  end\n"
           "endmodule\n";
  };

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", make_tb(5)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib", "vip_lib", "rtl_lib"};
  eopts.top_module = "top";
  eopts.elab_cache = &cache;
  ASSERT_TRUE(ElaborateFromLibraries(eopts).has_value());

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", make_tb(9)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  auto incr = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(incr.has_value()) << incr.error().Format();
  EXPECT_GE(incr->cache_stats.cache_hits, 2u);
  EXPECT_EQ(incr->cache_stats.cache_misses, 1u);

  ElaborateSnapshotOptions cold_opts = eopts;
  cold_opts.elab_cache = nullptr;
  auto cold2 = ElaborateFromLibraries(cold_opts);
  ASSERT_TRUE(cold2.has_value());
  Kernel k_incr(incr->design);
  Kernel k_cold(cold2->design);
  EXPECT_EQ(k_incr.Run()->stdout_text, k_cold.Run()->stdout_text);
}

TEST(SvppSeparateCompileCkptTest, PartitionedIncrElabPostBootFanout) {
  ScopedTempDir tmp("incr_boot");
  const auto lib_dir = tmp.dir / "libs";
  const auto cache_dir = tmp.dir / "disk_cache";

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"rtl.sv", MultiPartRtlSource()}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", MultiPartTbSource(6, 5)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());

  ElaborateSnapshotOptions e1;
  e1.lib_root_dir = lib_dir;
  e1.library_search_order = {"tb_lib", "rtl_lib"};
  e1.top_module = "top";
  e1.cache_dir = cache_dir;
  auto s1 = ElaborateFromLibraries(e1);
  ASSERT_TRUE(s1.has_value());
  EXPECT_EQ(s1->cache_stats.cache_hits, 0u);
  EXPECT_TRUE(std::filesystem::exists(cache_dir / "elab_cache.json"));

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", MultiPartTbSource(10, 9)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  auto s2 = ElaborateFromLibraries(e1);
  ASSERT_TRUE(s2.has_value());
  EXPECT_GE(s2->cache_stats.cache_hits, 3u);
  EXPECT_EQ(s2->cache_stats.cache_misses, 1u);
}

TEST(SvppSeparateCompileCkptTest, PartitionedIncrElabIncrementalTbRebuild) {
  ScopedTempDir tmp("incr_sound");
  const auto lib_dir = tmp.dir / "libs";
  ElabCache cache;

  const auto make_if = [](int w) {
    return "interface link_if;\n  logic [" + std::to_string(w - 1) +
           ":0] bus_data;\nendinterface\n";
  };
  const auto make_rtl = [](int w) {
    return "module leaf_a #(parameter int W = " + std::to_string(w) +
           ") (input logic [W-1:0] x, output logic [W-1:0] y);\n"
           "  assign y = x + W'(1);\n"
           "endmodule\n"
           "module leaf_b #(parameter int W = 8) (input logic [W-1:0] x, output logic [W-1:0] y);\n"
           "  assign y = x ^ 8'h5A;\n"
           "endmodule\n";
  };
  const auto make_tb = [](int w, int init_x) {
    return "module top;\n"
           "  link_if u_if();\n"
           "  logic [" +
           std::to_string(w - 1) + ":0] xa = " + std::to_string(w) + "'d" + std::to_string(init_x) +
           ", ya;\n"
           "  logic [7:0] xb = 8'd3, yb;\n"
           "  leaf_a #(" +
           std::to_string(w) +
           ") u_a(.x(xa), .y(ya));\n"
           "  leaf_b #(8) u_b(.x(xb), .y(yb));\n"
           "  always_comb u_if.bus_data = ya;\n"
           "  initial begin #5; $display(\"W=%0d ya=%0d yb=%0h\", $bits(ya), ya, yb); $finish; "
           "end\n"
           "endmodule\n";
  };

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"if.sv", make_if(8)}, {"rtl.sv", make_rtl(8)}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", make_tb(8, 10)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib", "rtl_lib"};
  eopts.top_module = "top";
  eopts.elab_cache = &cache;

  auto s0 = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(s0.has_value());
  EXPECT_EQ(Kernel(s0->design).Run()->stdout_text, "W=8 ya=11 yb=59\n");

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", make_tb(8, 25)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  auto s1 = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(s1.has_value());
  EXPECT_EQ(s1->cache_stats.cache_hits, 3u);
  EXPECT_EQ(s1->cache_stats.cache_misses, 1u);
  EXPECT_EQ(Kernel(s1->design).Run()->stdout_text, "W=8 ya=26 yb=59\n");

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"if.sv", make_if(16)}, {"rtl.sv", make_rtl(16)}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", make_tb(16, 300)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  auto s2 = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(s2.has_value());
  EXPECT_GE(s2->cache_stats.cache_misses, 3u);
  EXPECT_GE(s2->cache_stats.invalidated_partitions.size(), 3u);
  EXPECT_EQ(Kernel(s2->design).Run()->stdout_text, "W=16 ya=301 yb=59\n");
}

TEST(SvppSeparateCompileCkptTest, ElaborateFromLibrariesPreservesPerFilePathsAndSfcu) {
  ScopedTempDir tmp("elab_vpaths_sfcu");
  const auto lib_dir = tmp.dir / "libs";
  const auto snap_path = tmp.dir / "sfcu.snap.json";

  constexpr const char* kUnitA =
      "localparam int TAG = 101;\n"
      "module mod_a;\n"
      "  initial $display(\"A file=%s line=%0d tag=%0d\", `__FILE__, `__LINE__, TAG);\n"
      "endmodule\n";
  constexpr const char* kUnitB =
      "localparam int TAG = 202;\n"
      "module top;\n"
      "  mod_a u_a();\n"
      "  initial begin\n"
      "    #1;\n"
      "    $display(\"B file=%s line=%0d tag=%0d\", `__FILE__, `__LINE__, TAG);\n"
      "    $finish;\n"
      "  end\n"
      "endmodule\n";

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"alpha/unit_a.sv", kUnitA}},
                                      {.work_library = "lib_a", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"beta/unit_b.sv", kUnitB}},
                                      {.work_library = "lib_b", .lib_root_dir = lib_dir})
                  .has_value());

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"lib_b", "lib_a"};
  eopts.top_module = "top";
  eopts.compile_opts.cu_mode = CompilationUnitMode::kSfcu;
  eopts.snapshot_out = snap_path;

  auto snap = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(snap.has_value()) << snap.error().Format();
  auto run1 = Kernel(snap->design).Run();
  ASSERT_TRUE(run1.has_value()) << run1.error().Format();
  EXPECT_EQ(run1->stdout_text,
            "A file=alpha/unit_a.sv line=3 tag=101\n"
            "B file=beta/unit_b.sv line=6 tag=202\n");

  auto reloaded = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(reloaded.has_value()) << reloaded.error().Format();
  auto run2 = Kernel(reloaded->design).Run();
  ASSERT_TRUE(run2.has_value()) << run2.error().Format();
  EXPECT_EQ(run2->stdout_text, run1->stdout_text);
}

TEST(SvppSeparateCompileCkptTest, IrCacheAllHvlKindsRoundTripAndBounds) {
  ScopedTempDir tmp("ircache_hvl_kinds");
  const auto cache_path = tmp.dir / "all_hvl_kinds.ircache";

  constexpr std::array<ir::HvlKind, 13> kAllHvlKinds = {
      ir::HvlKind::kNone,          ir::HvlKind::kEvent,
      ir::HvlKind::kSemaphore,     ir::HvlKind::kMailbox,
      ir::HvlKind::kQueue,         ir::HvlKind::kDynArray,
      ir::HvlKind::kAssocArray,    ir::HvlKind::kString,
      ir::HvlKind::kClassObject,   ir::HvlKind::kVirtualInterface,
      ir::HvlKind::kProcess,       ir::HvlKind::kCovergroup,
      ir::HvlKind::kFixedArrayRef,
  };
  static_assert(static_cast<uint8_t>(ir::HvlKind::kFixedArrayRef) == 12u);

  ir::SimDesign design;
  ir::SimScope root;
  root.id = ScopeId(0u);
  root.name = "top";
  root.full_path = "top";
  root.module_name = "top";

  ir::SimClassDef cls;
  cls.id = ClassId(0u);
  cls.name = "AllHvlCls";

  ir::SimSubprogram sub;
  sub.id = 0u;
  sub.full_path = "top.fn_hvl";
  sub.owner_scope = ScopeId(0u);

  for (size_t i = 0; i < kAllHvlKinds.size(); ++i) {
    const ir::HvlKind kind = kAllHvlKinds[i];
    const auto idx = static_cast<uint32_t>(i);

    ir::SimSignal sig;
    sig.id = SignalId(idx);
    sig.scope = ScopeId(0u);
    sig.name = "s" + std::to_string(i);
    sig.full_path = "top.s" + std::to_string(i);
    sig.width = 64u;
    sig.hvl_kind = kind;
    sig.hvl_elem_kind = kind;
    sig.hvl_elem_width = 64u;
    sig.init_val = Logic4::Zero(64u);
    sig.embedded_handle_offsets = {0u};
    sig.embedded_handle_kinds = {kind};
    design.signals.push_back(std::move(sig));
    root.signals.push_back(SignalId(idx));

    ir::SimArray arr;
    arr.id = ArrayId(idx);
    arr.scope = ScopeId(0u);
    arr.name = "a" + std::to_string(i);
    arr.full_path = "top.a" + std::to_string(i);
    arr.elem_width = 64u;
    arr.hvl_elem_kind = kind;
    arr.dims.push_back(ir::ArrayDimInfo{.left = 0, .right = 1, .count = 2u});
    arr.total_elems = 2u;
    arr.elem_init = Logic4::Zero(64u);
    design.arrays.push_back(std::move(arr));
    root.arrays.push_back(ArrayId(idx));

    ir::ClassFieldMeta fld;
    fld.name = "f" + std::to_string(i);
    fld.field_index = idx;
    fld.width = 64u;
    fld.hvl_kind = kind;
    fld.hvl_elem_kind = kind;
    fld.init_val = Logic4::Zero(64u);
    fld.embedded_handle_offsets = {0u};
    fld.embedded_handle_kinds = {kind};
    ir::ClassFieldDim cdim;
    cdim.kind = kind;
    fld.unpacked_dims.push_back(cdim);
    cls.fields.push_back(std::move(fld));

    ir::LocalSlotMeta lm;
    lm.name = "l" + std::to_string(i);
    lm.width = 64u;
    lm.hvl_kind = kind;
    lm.hvl_elem_kind = kind;
    lm.init_val = Logic4::Zero(64u);
    lm.embedded_handle_offsets = {0u};
    lm.embedded_handle_kinds = {kind};
    sub.locals.push_back(std::move(lm));
  }

  design.scopes.push_back(std::move(root));
  design.classes.push_back(std::move(cls));
  design.class_by_name.emplace("AllHvlCls", ClassId(0u));
  design.subprograms.push_back(std::move(sub));
  design.RebuildPathIndices();

  const std::string src_fp = ComputeSha256Hex("all_hvl_kinds_roundtrip");
  auto saved = SaveSimDesignCache(design, cache_path, src_fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  EXPECT_EQ(saved->schema_version, kIrCacheSchemaVersion);
  EXPECT_EQ(saved->layout_fingerprint, kIrCacheLayoutFingerprint);

  for (const auto& entry : std::filesystem::directory_iterator(tmp.dir)) {
    EXPECT_EQ(entry.path().filename().string().find(".tmp."), std::string::npos);
  }

  IrCacheMetadata loaded_meta;
  auto loaded = LoadSimDesignCache(cache_path, src_fp, &loaded_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(loaded_meta.schema_version, kIrCacheSchemaVersion);
  EXPECT_EQ(loaded_meta.layout_fingerprint, kIrCacheLayoutFingerprint);
  EXPECT_EQ(loaded_meta.content_sha256, saved->content_sha256);

  ASSERT_EQ(loaded->signals.size(), kAllHvlKinds.size());
  ASSERT_EQ(loaded->arrays.size(), kAllHvlKinds.size());
  ASSERT_EQ(loaded->classes.size(), 1u);
  ASSERT_EQ(loaded->classes[0].fields.size(), kAllHvlKinds.size());
  ASSERT_EQ(loaded->subprograms.size(), 1u);
  ASSERT_EQ(loaded->subprograms[0].locals.size(), kAllHvlKinds.size());

  for (size_t i = 0; i < kAllHvlKinds.size(); ++i) {
    const ir::HvlKind expected = kAllHvlKinds[i];
    EXPECT_EQ(loaded->signals[i].hvl_kind, expected);
    EXPECT_EQ(loaded->signals[i].hvl_elem_kind, expected);
    ASSERT_EQ(loaded->signals[i].embedded_handle_kinds.size(), 1u);
    EXPECT_EQ(loaded->signals[i].embedded_handle_kinds[0], expected);
    EXPECT_EQ(loaded->arrays[i].hvl_elem_kind, expected);
    EXPECT_EQ(loaded->classes[0].fields[i].hvl_kind, expected);
    EXPECT_EQ(loaded->classes[0].fields[i].hvl_elem_kind, expected);
    ASSERT_EQ(loaded->classes[0].fields[i].embedded_handle_kinds.size(), 1u);
    EXPECT_EQ(loaded->classes[0].fields[i].embedded_handle_kinds[0], expected);
    ASSERT_EQ(loaded->classes[0].fields[i].unpacked_dims.size(), 1u);
    EXPECT_EQ(loaded->classes[0].fields[i].unpacked_dims[0].kind, expected);
    EXPECT_EQ(loaded->subprograms[0].locals[i].hvl_kind, expected);
    EXPECT_EQ(loaded->subprograms[0].locals[i].hvl_elem_kind, expected);
    ASSERT_EQ(loaded->subprograms[0].locals[i].embedded_handle_kinds.size(), 1u);
    EXPECT_EQ(loaded->subprograms[0].locals[i].embedded_handle_kinds[0], expected);
  }

  // Negative check: an out-of-range HvlKind value is rejected cleanly during deserialization.
  ir::SimDesign bad_design;
  ir::SimScope bad_root;
  bad_root.id = ScopeId(0u);
  bad_root.name = "top";
  bad_root.full_path = "top";
  bad_root.module_name = "top";
  ir::SimSignal bad_sig;
  bad_sig.id = SignalId(0u);
  bad_sig.scope = ScopeId(0u);
  bad_sig.name = "bad";
  bad_sig.full_path = "top.bad";
  bad_sig.width = 64u;
  bad_sig.hvl_kind =
      static_cast<ir::HvlKind>(static_cast<uint8_t>(ir::HvlKind::kFixedArrayRef) + 1u);
  bad_sig.init_val = Logic4::Zero(64u);
  bad_design.signals.push_back(std::move(bad_sig));
  bad_root.signals.push_back(SignalId(0u));
  bad_design.scopes.push_back(std::move(bad_root));
  const auto bad_path = tmp.dir / "bad_hvl_kind.ircache";
  ASSERT_TRUE(SaveSimDesignCache(bad_design, bad_path, "bad_hvl_fp").has_value());
  auto bad_loaded = LoadSimDesignCache(bad_path, "bad_hvl_fp");
  ASSERT_FALSE(bad_loaded.has_value());
  EXPECT_EQ(bad_loaded.error().code, ErrorCode::kIo);
}

TEST(SvppSeparateCompileCkptTest, IrCacheStructuralFingerprintMismatchHardEvicts) {
  ScopedTempDir tmp("ircache_layout_fp");
  const auto cache_path = tmp.dir / "design.ircache";
  const auto stale_path = tmp.dir / "stale_layout.ircache";
  const std::string src_fp = ComputeSha256Hex("layout_fp_test_src");

  auto design = CompileString("layout_fp.sv", MultiPartRtlSource() + MultiPartTbSource(4, 5));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto saved = SaveSimDesignCache(*design, cache_path, src_fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  ASSERT_TRUE(LoadSimDesignCache(cache_path, src_fp).has_value());

  std::ifstream ifs(cache_path, std::ios::binary);
  ASSERT_TRUE(ifs.is_open());
  std::vector<uint8_t> raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  ifs.close();

  const size_t payload_off = 8u + 4u + 8u + 32u + 4u + src_fp.size();
  ASSERT_GT(raw.size(), payload_off);
  EXPECT_EQ(raw[0], static_cast<uint8_t>('S'));
  EXPECT_EQ(raw[1], static_cast<uint8_t>('V'));
  EXPECT_EQ(raw[2], static_cast<uint8_t>('I'));
  EXPECT_EQ(raw[3], static_cast<uint8_t>('R'));
  EXPECT_EQ(raw[4], 0x02u);

  // Recompute a valid SHA-256 digest using a different structural layout fingerprint to simulate
  // a cache artifact produced by a binary with changed IR struct/enum layout.
  auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
    for (uint32_t i = 0; i < 4u; ++i) {
      b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i) {
      b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  std::vector<uint8_t> digest_in;
  push_u32(digest_in, kIrCacheSchemaVersion);
  push_u64(digest_in, kIrCacheLayoutFingerprint ^ 0xA5A5A5A5A5A5A5A5ULL);
  push_u32(digest_in, static_cast<uint32_t>(src_fp.size()));
  digest_in.insert(digest_in.end(), src_fp.begin(), src_fp.end());
  digest_in.insert(digest_in.end(), raw.begin() + static_cast<std::ptrdiff_t>(payload_off),
                   raw.end());
  const std::string stale_hex = ComputeSha256Hex(digest_in);
  ASSERT_EQ(stale_hex.size(), 64u);
  auto nibble = [](char c) -> uint8_t {
    return (c >= '0' && c <= '9') ? static_cast<uint8_t>(c - '0')
                                  : static_cast<uint8_t>(10 + (c - 'a'));
  };
  std::vector<uint8_t> stale_raw = raw;
  for (size_t i = 0; i < 32u; ++i) {
    stale_raw[20u + i] =
        static_cast<uint8_t>((nibble(stale_hex[i * 2u]) << 4u) | nibble(stale_hex[i * 2u + 1u]));
  }
  {
    std::ofstream ofs(stale_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(stale_raw.data()),
              static_cast<std::streamsize>(stale_raw.size()));
    ASSERT_TRUE(ofs.good());
  }

  auto evicted = LoadSimDesignCache(stale_path, src_fp);
  ASSERT_FALSE(evicted.has_value());
  EXPECT_EQ(evicted.error().code, ErrorCode::kIo);

  // Forged legacy v1 magic (`0x01`) omitting `kIrCacheLayoutFingerprint` must also be rejected.
  std::vector<uint8_t> legacy_digest_in;
  push_u32(legacy_digest_in, kIrCacheSchemaVersion);
  push_u32(legacy_digest_in, static_cast<uint32_t>(src_fp.size()));
  legacy_digest_in.insert(legacy_digest_in.end(), src_fp.begin(), src_fp.end());
  legacy_digest_in.insert(legacy_digest_in.end(),
                          raw.begin() + static_cast<std::ptrdiff_t>(payload_off), raw.end());
  const std::string legacy_hex = ComputeSha256Hex(legacy_digest_in);
  ASSERT_EQ(legacy_hex.size(), 64u);
  std::vector<uint8_t> legacy_raw = raw;
  legacy_raw[4] = 0x01u;
  for (size_t i = 0; i < 32u; ++i) {
    legacy_raw[20u + i] =
        static_cast<uint8_t>((nibble(legacy_hex[i * 2u]) << 4u) | nibble(legacy_hex[i * 2u + 1u]));
  }
  const auto legacy_path = tmp.dir / "legacy_v1.ircache";
  {
    std::ofstream ofs(legacy_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(legacy_raw.data()),
              static_cast<std::streamsize>(legacy_raw.size()));
    ASSERT_TRUE(ofs.good());
  }
  auto legacy_rejected = LoadSimDesignCache(legacy_path, src_fp);
  ASSERT_FALSE(legacy_rejected.has_value());
  EXPECT_EQ(legacy_rejected.error().code, ErrorCode::kIo);

  // Atomic replacement overwrites stale file cleanly and restores loadability with no temp files.
  auto resaved = SaveSimDesignCache(*design, stale_path, src_fp);
  ASSERT_TRUE(resaved.has_value()) << resaved.error().Format();
  EXPECT_TRUE(LoadSimDesignCache(stale_path, src_fp).has_value());
  for (const auto& entry : std::filesystem::directory_iterator(tmp.dir)) {
    EXPECT_EQ(entry.path().filename().string().find(".tmp."), std::string::npos);
  }
}

TEST(SvppSeparateCompileCkptTest, AnalyzeWritesSvdbV3AndElaborateHydratesWithCasHits) {
  ScopedTempDir tmp("svdb_v3_sep");
  const auto lib_dir = tmp.dir / "libs";
  const auto inc_dir = tmp.dir / "inc";
  std::filesystem::create_directories(inc_dir);
  const auto hdr_svh = inc_dir / "lane_cfg.svh";
  const auto rtl_sv = tmp.dir / "rtl.sv";
  const auto tb_sv = tmp.dir / "tb.sv";

  WriteText(hdr_svh, "localparam int LANE_ADD = 7;\n");
  WriteText(rtl_sv, R"(
module lane_core(input logic [7:0] a, output logic [7:0] y);
  `include "lane_cfg.svh"
  assign y = a + 8'(LANE_ADD);
endmodule
)");
  WriteText(tb_sv, R"(
module top;
  logic [7:0] a = 8'd10, y;
  lane_core u_lane(.a(a), .y(y));
  initial begin
    #5;
    $display("SVDB_V3 y=%0d", y);
    $finish;
  end
endmodule
)");

  AnalyzeOptions rtl_opts{.work_library = "rtl_lib", .lib_root_dir = lib_dir};
  rtl_opts.compile_opts.include_dirs = {inc_dir};
  auto a_rtl = AnalyzeToLibrary({rtl_sv}, rtl_opts);
  ASSERT_TRUE(a_rtl.has_value()) << a_rtl.error().Format();
  ASSERT_EQ(a_rtl->analyzed_units.size(), 1u);
  const auto& rtl_rec = a_rtl->analyzed_units[0];
  EXPECT_FALSE(rtl_rec.cached_svdb_relpath.empty());
  EXPECT_FALSE(rtl_rec.included_files.empty());

  const auto rtl_svdb = lib_dir / "rtl_lib" / rtl_rec.cached_svdb_relpath;
  ASSERT_TRUE(std::filesystem::is_regular_file(rtl_svdb));
  auto svdb_view = sv::db::MappedSvdbView::Open(rtl_svdb);
  ASSERT_TRUE(svdb_view.has_value()) << svdb_view.error().Format();
  EXPECT_EQ(svdb_view->Header().format_version, sv::db::kSvdbFormatVersion);

  // Verify LogicalLibrary persists cached_svdb_relpath and included_files across disk reload.
  auto reloaded_lib = LoadLogicalLibrary(lib_dir, "rtl_lib");
  ASSERT_TRUE(reloaded_lib.has_value()) << reloaded_lib.error().Format();
  const auto* reloaded_unit = reloaded_lib->FindUnit("lane_core");
  ASSERT_NE(reloaded_unit, nullptr);
  EXPECT_EQ(reloaded_unit->cached_svdb_relpath, rtl_rec.cached_svdb_relpath);
  EXPECT_EQ(reloaded_unit->included_files, rtl_rec.included_files);

  AnalyzeOptions tb_opts{.work_library = "tb_lib", .lib_root_dir = lib_dir};
  auto a_tb = AnalyzeToLibrary({tb_sv}, tb_opts);
  ASSERT_TRUE(a_tb.has_value()) << a_tb.error().Format();
  ASSERT_EQ(a_tb->analyzed_units.size(), 1u);
  ASSERT_TRUE(
      std::filesystem::is_regular_file(lib_dir / "tb_lib" / a_tb->analyzed_units[0].cached_svdb_relpath));

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib", "rtl_lib"};
  eopts.top_module = "top";
  eopts.compile_opts.cu_mode = CompilationUnitMode::kSfcu;
  auto elab = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  EXPECT_GT(elab->cache_stats.unit_cas_hits, 0u);

  Kernel k_elab(elab->design);
  auto r_elab = k_elab.Run();
  ASSERT_TRUE(r_elab.has_value()) << r_elab.error().Format();

  CompileOptions ref_opts;
  ref_opts.include_dirs = {inc_dir};
  ref_opts.cu_mode = CompilationUnitMode::kSfcu;
  auto ref_design = CompileFiles({rtl_sv, tb_sv}, ref_opts);
  ASSERT_TRUE(ref_design.has_value()) << ref_design.error().Format();
  Kernel k_ref(*ref_design);
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();

  EXPECT_EQ(r_elab->stdout_text, "SVDB_V3 y=17\n");
  EXPECT_EQ(r_elab->stdout_text, r_ref->stdout_text);
  ExpectStateBuffersBitIdentical(*ref_design, k_elab.State(), k_ref.State());
}

TEST(SvppSeparateCompileCkptTest, ReducedInterfaceSummary128BitEarlyCutoff) {
  ScopedTempDir tmp("svbmi_128");
  const auto lib_dir = tmp.dir / "libs";

  const std::string base_src = R"(
package cfg_pkg;
  typedef logic [7:0] word_t;
endpackage
module calc #(parameter int W = 8) (
  input logic [W-1:0] a,
  output logic [W-1:0] y
);
  assign y = a + W'(1);
endmodule
)";
  const std::string comment_and_body_edit = R"(
// Extra comment shifting line numbers cleanly.

package cfg_pkg;
  typedef logic [7:0] word_t;
endpackage

module calc #(parameter int W = 8) (
  input logic [W-1:0] a,
  output logic [W-1:0] y
);
  // Internal implementation changed; public interface unchanged.
  logic [W-1:0] tmp_val;
  always_comb tmp_val = a + W'(2);
  assign y = tmp_val;
endmodule
)";
  const std::string port_and_param_edit = R"(
package cfg_pkg;
  typedef logic [15:0] word_t;
endpackage
module calc #(parameter int W = 16) (
  input logic [W-1:0] a,
  output logic [W-1:0] y
);
  assign y = a + W'(1);
endmodule
)";

  const AnalyzeOptions opts{.work_library = "work", .lib_root_dir = lib_dir};
  auto a1 = AnalyzeBuffersToLibrary({{"calc.sv", base_src}}, opts);
  ASSERT_TRUE(a1.has_value()) << a1.error().Format();
  ASSERT_GE(a1->analyzed_units.size(), 2u);
  const uint64_t h1_lo = a1->analyzed_units[0].interface_sig_hash;
  const uint64_t h1_hi = a1->analyzed_units[0].interface_sig_hash_hi;
  EXPECT_TRUE(h1_lo != 0u || h1_hi != 0u);

  auto a2 = AnalyzeBuffersToLibrary({{"calc.sv", comment_and_body_edit}}, opts);
  ASSERT_TRUE(a2.has_value()) << a2.error().Format();
  EXPECT_EQ(a2->analyzed_units[0].interface_sig_hash, h1_lo);
  EXPECT_EQ(a2->analyzed_units[0].interface_sig_hash_hi, h1_hi);

  auto a3 = AnalyzeBuffersToLibrary({{"calc.sv", port_and_param_edit}}, opts);
  ASSERT_TRUE(a3.has_value()) << a3.error().Format();
  EXPECT_TRUE(a3->analyzed_units[0].interface_sig_hash != h1_lo ||
              a3->analyzed_units[0].interface_sig_hash_hi != h1_hi);
}

TEST(SvppSeparateCompileCkptTest, UnitCasPersistentTwoTierDepManifestAndInvalidation) {
  ScopedTempDir tmp("unit_cas_dep");
  const auto inc_dir = tmp.dir / "inc";
  const auto cas_dir = tmp.dir / "cas";
  std::filesystem::create_directories(inc_dir);

  const auto hdr_svh = inc_dir / "pkg_vals.svh";
  const auto pkg_sv = tmp.dir / "my_pkg.sv";
  const auto tb_sv = tmp.dir / "tb.sv";

  WriteText(hdr_svh, "localparam int MAGIC_VAL = 42;\n");
  WriteText(pkg_sv, R"(
`define HDR_PATH "pkg_vals.svh"
package my_pkg;
  `include `HDR_PATH
  function automatic int compute(int x);
    return x + MAGIC_VAL;
  endfunction
endpackage
)");
  WriteText(tb_sv, R"(
module top;
  import my_pkg::*;
  initial begin
    $display("CAS_VAL=%0d", compute(10));
    $finish;
  end
endmodule
)");

  CompileOptions opts;
  opts.include_dirs = {inc_dir};
  opts.cu_mode = CompilationUnitMode::kSfcu;
  opts.unit_cache_dir = cas_dir;

  // 1. Cold run: 2 misses, 0 hits, resolved_dep_files captures macro-expanded include header.
  CompileResult cold = CompileFilesWithDiagnostics({pkg_sv, tb_sv}, opts);
  ASSERT_TRUE(cold.Ok()) << cold.diagnostics.FirstError().Format();
  EXPECT_EQ(cold.unit_cas_misses, 2u);
  EXPECT_EQ(cold.unit_cas_hits, 0u);
  const std::string canon_hdr = std::filesystem::weakly_canonical(hdr_svh).string();
  EXPECT_NE(std::ranges::find(cold.resolved_dep_files, canon_hdr), cold.resolved_dep_files.end());

  Kernel k_cold(*cold.design);
  auto r_cold = k_cold.Run();
  ASSERT_TRUE(r_cold.has_value()) << r_cold.error().Format();
  EXPECT_EQ(r_cold->stdout_text, "CAS_VAL=52\n");

  // 2. Warm run: 2 hits, 0 misses, resolved_dep_files still includes hdr_svh, bit-identical sim.
  CompileResult warm = CompileFilesWithDiagnostics({pkg_sv, tb_sv}, opts);
  ASSERT_TRUE(warm.Ok()) << warm.diagnostics.FirstError().Format();
  EXPECT_EQ(warm.unit_cas_hits, 2u);
  EXPECT_EQ(warm.unit_cas_misses, 0u);
  EXPECT_NE(std::ranges::find(warm.resolved_dep_files, canon_hdr), warm.resolved_dep_files.end());

  Kernel k_warm(*warm.design);
  auto r_warm = k_warm.Run();
  ASSERT_TRUE(r_warm.has_value()) << r_warm.error().Format();
  EXPECT_EQ(r_warm->stdout_text, r_cold->stdout_text);
  ExpectStateBuffersBitIdentical(*cold.design, k_warm.State(), k_cold.State());

  // 3. Edit ONLY included header -> my_pkg.sv invalidates cleanly (1 miss), tb.sv still hits!
  WriteText(hdr_svh, "localparam int MAGIC_VAL = 100;\n");
  CompileResult inv = CompileFilesWithDiagnostics({pkg_sv, tb_sv}, opts);
  ASSERT_TRUE(inv.Ok()) << inv.diagnostics.FirstError().Format();
  EXPECT_EQ(inv.unit_cas_misses, 1u);
  EXPECT_EQ(inv.unit_cas_hits, 1u);

  Kernel k_inv(*inv.design);
  auto r_inv = k_inv.Run();
  ASSERT_TRUE(r_inv.has_value()) << r_inv.error().Format();
  EXPECT_EQ(r_inv->stdout_text, "CAS_VAL=110\n");

  // 4. Subsequent warm run hits both units again with the updated header digest.
  CompileResult warm2 = CompileFilesWithDiagnostics({pkg_sv, tb_sv}, opts);
  ASSERT_TRUE(warm2.Ok()) << warm2.diagnostics.FirstError().Format();
  EXPECT_EQ(warm2.unit_cas_hits, 2u);
  EXPECT_EQ(warm2.unit_cas_misses, 0u);
}

TEST(SvppSeparateCompileCkptTest, ResolveLibMapClosureFollowsNestedIncludesAndGlobs) {
  ScopedTempDir tmp("libmap_closure");
  const auto sub_dir = tmp.dir / "sub";
  const auto inc_a = tmp.dir / "inc_a";
  const auto inc_b = sub_dir / "inc_b";
  std::filesystem::create_directories(inc_a);
  std::filesystem::create_directories(inc_b);

  const auto cell_a = sub_dir / "cell_a.sv";
  const auto cell_b = sub_dir / "cell_b.sv";
  const auto top_cell = tmp.dir / "top_cell.sv";
  const auto child_map = sub_dir / "child.map";
  const auto top_map = tmp.dir / "top.map";

  WriteText(cell_a, "module cell_a; endmodule\n");
  WriteText(cell_b, "module cell_b; endmodule\n");
  WriteText(top_cell, "module top_cell; endmodule\n");
  WriteText(child_map, "library cell_lib cell_*.sv -incdir inc_b;\n");
  WriteText(top_map, "include sub/child.map;\nlibrary work_lib top_cell.sv -incdir inc_a;\n");

  const std::vector<std::filesystem::path> inputs = {top_map};
  auto closure = ResolveLibMapClosure(inputs);
  ASSERT_TRUE(closure.has_value()) << closure.error().Format();

  const std::string canon_top = std::filesystem::weakly_canonical(top_map).string();
  const std::string canon_child = std::filesystem::weakly_canonical(child_map).string();
  ASSERT_EQ(closure->map_files.size(), 2u);
  EXPECT_EQ(closure->map_files[0], canon_top);
  EXPECT_EQ(closure->map_files[1], canon_child);

  ASSERT_EQ(closure->entries.size(), 2u);
  EXPECT_EQ(closure->entries[0].name, "cell_lib");
  ASSERT_EQ(closure->entries[0].files.size(), 2u);
  EXPECT_EQ(closure->entries[0].files[0], std::filesystem::weakly_canonical(cell_a).string());
  EXPECT_EQ(closure->entries[0].files[1], std::filesystem::weakly_canonical(cell_b).string());
  ASSERT_EQ(closure->entries[0].incdirs.size(), 1u);
  EXPECT_EQ(closure->entries[0].incdirs[0], std::filesystem::weakly_canonical(inc_b).string());

  EXPECT_EQ(closure->entries[1].name, "work_lib");
  ASSERT_EQ(closure->entries[1].files.size(), 1u);
  EXPECT_EQ(closure->entries[1].files[0], std::filesystem::weakly_canonical(top_cell).string());
  ASSERT_EQ(closure->entries[1].incdirs.size(), 1u);
  EXPECT_EQ(closure->entries[1].incdirs[0], std::filesystem::weakly_canonical(inc_a).string());

  // Missing lib.map returns kIo cleanly.
  const std::vector<std::filesystem::path> missing_inputs = {tmp.dir / "missing.map"};
  auto bad = ResolveLibMapClosure(missing_inputs);
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().code, ErrorCode::kIo);
}

TEST(SvppSeparateCompileCkptTest, UnitCasIncludeShadowingInvalidatesOnEarlierIncdirAndRootDir) {
  ScopedTempDir tmp("unit_cas_shadow");
  const auto inc1 = tmp.dir / "inc1";
  const auto inc2 = tmp.dir / "inc2";
  const auto root_dir = tmp.dir / "src";
  const auto cas_dir = tmp.dir / "cas";
  std::filesystem::create_directories(inc1);
  std::filesystem::create_directories(inc2);
  std::filesystem::create_directories(root_dir);

  WriteText(inc2 / "cfg.svh", "localparam int SH_VAL = 11;\n");
  const auto top_sv = root_dir / "top.sv";
  WriteText(top_sv, R"(
module top;
  `include "cfg.svh"
  initial begin
    $display("SH_VAL=%0d", SH_VAL);
    $finish;
  end
endmodule
)");

  CompileOptions opts;
  opts.include_dirs = {inc1, inc2};
  opts.unit_cache_dir = cas_dir;

  auto run_once = [&](size_t exp_hits, size_t exp_misses, std::string_view exp_out) {
    CompileResult r = CompileFilesWithDiagnostics({top_sv}, opts);
    ASSERT_TRUE(r.Ok()) << r.diagnostics.FirstError().Format();
    EXPECT_EQ(r.unit_cas_hits, exp_hits);
    EXPECT_EQ(r.unit_cas_misses, exp_misses);
    Kernel k(*r.design);
    auto sim = k.Run();
    ASSERT_TRUE(sim.has_value()) << sim.error().Format();
    EXPECT_EQ(sim->stdout_text, exp_out);
  };

  // Cold miss + warm hit resolving inc2/cfg.svh.
  run_once(0u, 1u, "SH_VAL=11\n");
  run_once(1u, 0u, "SH_VAL=11\n");

  // Adding higher-priority inc1/cfg.svh MUST invalidate Unit CAS via directory listing snapshot.
  WriteText(inc1 / "cfg.svh", "localparam int SH_VAL = 22;\n");
  run_once(0u, 1u, "SH_VAL=22\n");
  run_once(1u, 0u, "SH_VAL=22\n");

  // Adding root_dir/cfg.svh (including file's own directory) MUST also invalidate Unit CAS.
  WriteText(root_dir / "cfg.svh", "localparam int SH_VAL = 33;\n");
  run_once(0u, 1u, "SH_VAL=33\n");
  run_once(1u, 0u, "SH_VAL=33\n");
}

TEST(SvppSeparateCompileCkptTest, ResolveLibMapClosureHandlesSlashStarGlobsAndIncludes) {
  ScopedTempDir tmp("libmap_globs");
  const auto rtl_dir = tmp.dir / "rtl";
  const auto maps_dir = tmp.dir / "maps";
  std::filesystem::create_directories(rtl_dir);
  std::filesystem::create_directories(maps_dir);

  const auto a_sv = rtl_dir / "a.sv";
  const auto b_sv = rtl_dir / "b.sv";
  const auto c_sv = rtl_dir / "c.sv";
  WriteText(a_sv, "module a; endmodule\n");
  WriteText(b_sv, "module b; endmodule\n");
  WriteText(c_sv, "module c; endmodule\n");

  const auto extra_map = tmp.dir / "extra.map";
  const auto m1_map = maps_dir / "m1.map";
  const auto m2_map = maps_dir / "m2.map";
  const auto top_map = tmp.dir / "top.map";

  WriteText(extra_map, "library extra_lib ./rtl/a.sv;\n");
  WriteText(m1_map, "library map1_lib ../rtl/b.sv;\n");
  WriteText(m2_map, "library map2_lib ../rtl/c.sv;\n");
  WriteText(top_map,
            "library rtl ./rtl/*.sv;\n"
            "include ./extra.map;\n"
            "include ./maps/*.map;\n");

  const std::vector<std::filesystem::path> inputs = {top_map};
  auto closure = ResolveLibMapClosure(inputs);
  ASSERT_TRUE(closure.has_value()) << closure.error().Format();

  ASSERT_EQ(closure->map_files.size(), 4u);
  EXPECT_EQ(closure->map_files[0], std::filesystem::weakly_canonical(top_map).string());
  EXPECT_EQ(closure->map_files[1], std::filesystem::weakly_canonical(extra_map).string());
  EXPECT_EQ(closure->map_files[2], std::filesystem::weakly_canonical(m1_map).string());
  EXPECT_EQ(closure->map_files[3], std::filesystem::weakly_canonical(m2_map).string());

  ASSERT_EQ(closure->entries.size(), 4u);
  EXPECT_EQ(closure->entries[0].name, "rtl");
  EXPECT_EQ(closure->entries[0].files.size(), 3u);
  EXPECT_EQ(closure->entries[1].name, "extra_lib");
  EXPECT_EQ(closure->entries[2].name, "map1_lib");
  EXPECT_EQ(closure->entries[3].name, "map2_lib");
}

TEST(SvppSeparateCompileCkptTest, UnitCasConflictingTimeunitWithIncludeFailsColdAndWarm) {
  ScopedTempDir tmp("unit_cas_bad_ts");
  const auto inc_dir = tmp.dir / "inc";
  const auto cas_dir = tmp.dir / "cas";
  std::filesystem::create_directories(inc_dir);

  WriteText(inc_dir / "ts_hdr.svh", "localparam int K = 1;\n");
  const auto bad_sv = tmp.dir / "bad_ts.sv";
  WriteText(bad_sv, R"(
module bad_ts;
  timeunit 1ns;
  timeunit 10ns;
  `include "ts_hdr.svh"
endmodule
)");

  CompileOptions opts;
  opts.include_dirs = {inc_dir};
  opts.unit_cache_dir = cas_dir;

  CompileResult cold = CompileFilesWithDiagnostics({bad_sv}, opts);
  EXPECT_FALSE(cold.Ok());
  EXPECT_TRUE(cold.diagnostics.HasErrors());

  CompileResult warm = CompileFilesWithDiagnostics({bad_sv}, opts);
  EXPECT_FALSE(warm.Ok());
  EXPECT_TRUE(warm.diagnostics.HasErrors());
  EXPECT_EQ(warm.unit_cas_hits, 0u);
}

TEST(SvppSeparateCompileCkptTest, InlineWaiverInIncludedHeaderPreservedAcrossCasAndAnalyze) {
  ScopedTempDir tmp("waiver_inc_cas");
  const auto inc_dir = tmp.dir / "inc";
  const auto cas_dir = tmp.dir / "cas";
  const auto lib_dir = tmp.dir / "libs";
  std::filesystem::create_directories(inc_dir);

  WriteText(inc_dir / "waived_hdr.svh",
            "`define INC_VAL 1\n"
            "`define INC_VAL 2 // svlang:waive W1501\n");
  const auto top_sv = tmp.dir / "top.sv";
  WriteText(top_sv, R"(
`include "waived_hdr.svh"
module top;
  initial begin
    $display("V=%0d", `INC_VAL);
    $finish;
  end
endmodule
)");

  // 1. Unit CAS: --no-inline-waivers run followed by default inline-waivers-enabled run.
  CompileOptions no_waive_opts;
  no_waive_opts.include_dirs = {inc_dir};
  no_waive_opts.unit_cache_dir = cas_dir;
  no_waive_opts.enable_inline_waivers = false;
  CompileResult r_nowaive = CompileFilesWithDiagnostics({top_sv}, no_waive_opts);
  ASSERT_TRUE(r_nowaive.Ok()) << r_nowaive.diagnostics.FirstError().Format();
  EXPECT_GE(r_nowaive.diagnostics.WarningCount(), 1u);
  EXPECT_EQ(r_nowaive.diagnostics.WaivedCount(), 0u);

  CompileOptions waive_opts = no_waive_opts;
  waive_opts.enable_inline_waivers = true;
  CompileResult r_waive = CompileFilesWithDiagnostics({top_sv}, waive_opts);
  ASSERT_TRUE(r_waive.Ok()) << r_waive.diagnostics.FirstError().Format();
  EXPECT_EQ(r_waive.diagnostics.WarningCount(), 0u);
  EXPECT_GE(r_waive.diagnostics.WaivedCount(), 1u);

  // 2. Analyze (--no-inline-waivers) -> Elaborate (inline waivers enabled) preserves waiver.
  AnalyzeOptions aopts{.work_library = "work", .lib_root_dir = lib_dir};
  aopts.compile_opts.include_dirs = {inc_dir};
  aopts.compile_opts.enable_inline_waivers = false;
  auto ares = AnalyzeToLibrary({top_sv}, aopts);
  ASSERT_TRUE(ares.has_value()) << ares.error().Format();

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"work"};
  eopts.top_module = "top";
  eopts.compile_opts.enable_inline_waivers = true;
  auto elab = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  EXPECT_EQ(elab->diagnostics.WarningCount(), 0u);
  EXPECT_GE(elab->diagnostics.WaivedCount(), 1u);
  EXPECT_GT(elab->cache_stats.unit_cas_hits, 0u);
}

TEST(SvppSeparateCompileCkptTest, AnalyzeSvdbInvalidatesOnTimescaleAndOptionMismatch) {
  ScopedTempDir tmp("svdb_ts_opts");
  const auto lib_dir = tmp.dir / "libs";
  const auto dut_sv = tmp.dir / "dut.sv";

  WriteText(dut_sv,
            "`timescale 1ns/1ps\n"
            "module top;\n"
            "  initial begin #1; $display(\"TS_OK\"); $finish; end\n"
            "endmodule\n");

  AnalyzeOptions aopts{.work_library = "work", .lib_root_dir = lib_dir};
  auto a1 = AnalyzeToLibrary({dut_sv}, aopts);
  ASSERT_TRUE(a1.has_value()) << a1.error().Format();
  ASSERT_EQ(a1->analyzed_units.size(), 1u);
  const std::string svdb1 = a1->analyzed_units[0].cached_svdb_relpath;

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"work"};
  eopts.top_module = "top";
  auto e1 = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(e1.has_value()) << e1.error().Format();
  EXPECT_GT(e1->cache_stats.unit_cas_hits, 0u);
  EXPECT_EQ(e1->design.timescale.unit_exp, -9);
  EXPECT_EQ(e1->design.timescale.precision_exp, -12);

  // Edit ONLY `timescale (identical tokens!) -> re-analyze -> elaborate picks up new timescale.
  WriteText(dut_sv,
            "`timescale 1us/1ns\n"
            "module top;\n"
            "  initial begin #1; $display(\"TS_OK\"); $finish; end\n"
            "endmodule\n");
  auto a2 = AnalyzeToLibrary({dut_sv}, aopts);
  ASSERT_TRUE(a2.has_value()) << a2.error().Format();
  ASSERT_EQ(a2->analyzed_units.size(), 1u);
  EXPECT_NE(a2->analyzed_units[0].cached_svdb_relpath, svdb1);

  auto e2 = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(e2.has_value()) << e2.error().Format();
  EXPECT_GT(e2->cache_stats.unit_cas_hits, 0u);
  EXPECT_EQ(e2->design.timescale.unit_exp, -6);
  EXPECT_EQ(e2->design.timescale.precision_exp, -9);

  // Elaborating with mismatched edition or vcs_compat_ops cleanly rejects stale .svdb hydration.
  ElaborateSnapshotOptions e_ed = eopts;
  e_ed.compile_opts.lrm_edition = lang::LrmEdition::kSv2012;
  auto res_ed = ElaborateFromLibraries(e_ed);
  ASSERT_TRUE(res_ed.has_value()) << res_ed.error().Format();
  EXPECT_EQ(res_ed->cache_stats.unit_cas_hits, 0u);

  ElaborateSnapshotOptions e_vcs = eopts;
  e_vcs.compile_opts.vcs_compat_ops = true;
  auto res_vcs = ElaborateFromLibraries(e_vcs);
  ASSERT_TRUE(res_vcs.has_value()) << res_vcs.error().Format();
  EXPECT_EQ(res_vcs->cache_stats.unit_cas_hits, 0u);
}

}  // namespace
