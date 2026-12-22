// =============================================================================
// svpp_separate_compile_ckpt_test.cpp — 3-Step Separate Compile & Partitioned
// Incremental Elaboration Verification (8 Scenarios: Rows 1–2 × 4 Workloads)
// =============================================================================

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/sim/checkpoint.hpp"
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

}  // namespace
