// =============================================================================
// svpp_config_bind_test.cpp — IEEE 1800-2023 Config, Libmap, Cell Search & Generate Bind
//   Features 0..3 × Contexts 0..3 = 16 corners:
//     F0: config_libmap_view   (SV-33.4-CONFIG-LIBMAP)
//     F1: lib_cell_search      (SV-33.7-LIB-CELL-SEARCH)
//     F2: bind_module_inst     (SV-23.11-BIND-TARGETS)
//     F3: bind_in_generate     (SV-23.11-BIND-GENERATE)
// =============================================================================

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Result;
using svpp::frontend::CompileFiles;
using svpp::frontend::CompileOptions;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;

struct ScopedTempDir {
  std::filesystem::path path;

  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t id = counter.fetch_add(1u);
    path = std::filesystem::temp_directory_path() /
           ("svpp_hier_" + std::string(tag) + "_" + std::to_string(id));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  std::filesystem::path WriteFile(const std::filesystem::path& rel, std::string_view text) const {
    const std::filesystem::path full = path / rel;
    std::error_code ec;
    std::filesystem::create_directories(full.parent_path(), ec);
    std::ofstream ofs(full);
    EXPECT_TRUE(ofs.good()) << full.string();
    ofs << text;
    return full;
  }
};

Result<RunResult> RunSvString(std::string_view src, const CompileOptions& copts = {},
                              uint64_t max_time = 200) {
  auto design = CompileString("config_bind_test.sv", std::string(src), copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions ropts;
  ropts.max_time = max_time;
  Kernel kernel(*design, ropts);
  return kernel.Run();
}

Result<RunResult> RunSvFiles(const std::vector<std::filesystem::path>& files,
                             const CompileOptions& copts = {}, uint64_t max_time = 200) {
  auto design = CompileFiles(files, copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  RunOptions ropts;
  ropts.max_time = max_time;
  Kernel kernel(*design, ropts);
  return kernel.Run();
}

std::pair<int, std::string> RunCliCommand(const std::string& args) {
  const std::string cmd = std::string("\"") + SVPP_CLI_BIN_PATH + "\" " + args + " 2>&1";
  FILE* pipe = popen(cmd.c_str(), "r");
  if (pipe == nullptr) {
    return {-1, ""};
  }
  std::string out;
  char buf[512];
  while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
    out += buf;
  }
  const int raw_rc = pclose(pipe);
  return {raw_rc, out};
}

class SvppConfigBindTest : public ::testing::Test {};

// =============================================================================
// Feature 0: config_libmap_view (SV-33.4-CONFIG-LIBMAP)
// =============================================================================

TEST_F(SvppConfigBindTest, ConfigLibmapView_FlatRtl) {
  ScopedTempDir tmp("f0c0");
  tmp.WriteFile("rtl/alu.sv", R"sv(
    module alu(input logic [7:0] a, input logic [7:0] b, output logic [7:0] y);
      assign y = a + b;
    endmodule
  )sv");
  tmp.WriteFile("behav/alu.sv", R"sv(
    module alu(input logic [7:0] a, input logic [7:0] b, output logic [7:0] y);
      assign y = a ^ b;
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      logic [7:0] a = 8'h15;
      logic [7:0] b = 8'h03;
      logic [7:0] y0, y1;
      alu u0(.a(a), .b(b), .y(y0));
      alu u1(.a(a), .b(b), .y(y1));
      initial begin
        #1;
        $display("F0C0 y0=%0h y1=%0h", y0, y1);
        $finish;
      end
    endmodule

    config cfg_flat;
      design top;
      default liblist rtl_lib;
      instance top.u1 use behav_lib.alu;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library rtl_lib rtl/*.sv;
    library behav_lib behav/*.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.top_module = "cfg_flat";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F0C0 y0=18 y1=16\n");

  // Also verify via real `sv++` CLI with `-libmap` and `-top`.
  const auto [rc, cli_out] = RunCliCommand("-libmap \"" + libmap.string() + "\" -top cfg_flat \"" +
                                           top_sv.string() + "\"");
  EXPECT_EQ(rc, 0) << cli_out;
  EXPECT_NE(cli_out.find("F0C0 y0=18 y1=16"), std::string::npos) << cli_out;
}

TEST_F(SvppConfigBindTest, ConfigLibmapView_NestedGenerate) {
  ScopedTempDir tmp("f0c1");
  tmp.WriteFile("fast/op.sv", R"sv(
    module op_unit(input logic [7:0] x, output logic [7:0] y);
      assign y = x + 8'd10;
    endmodule
  )sv");
  tmp.WriteFile("slow/op.sv", R"sv(
    module op_unit(input logic [7:0] x, output logic [7:0] y);
      assign y = x + 8'd50;
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      logic [7:0] out0, out1;
      for (genvar g = 0; g < 2; g = g + 1) begin : lane
        if (g == 0) begin : hi
          op_unit u_op(.x(8'd5), .y(out0));
        end else begin : lo
          op_unit u_op(.x(8'd5), .y(out1));
        end
      end
      initial begin
        #1;
        $display("F0C1 out0=%0d out1=%0d", out0, out1);
        $finish;
      end
    endmodule

    config cfg_gen;
      design top;
      default liblist fast_lib;
      instance top.lane[1] liblist slow_lib;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library fast_lib fast/op.sv;
    library slow_lib slow/op.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.config_name = "cfg_gen";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F0C1 out0=15 out1=55\n");
}

TEST_F(SvppConfigBindTest, ConfigLibmapView_MultiLibrary) {
  ScopedTempDir tmp("f0c2");
  tmp.WriteFile("rtl/leaf.sv", R"sv(
    module leaf(input logic [7:0] d, output logic [7:0] q);
      assign q = d + 8'd1;
    endmodule
  )sv");
  tmp.WriteFile("rtl/wrap.sv", R"sv(
    module wrap(input logic [7:0] d, output logic [7:0] q);
      leaf u_leaf(.d(d), .q(q));
    endmodule
  )sv");
  tmp.WriteFile("behav/leaf.sv", R"sv(
    module leaf(input logic [7:0] d, output logic [7:0] q);
      assign q = d + 8'd100;
    endmodule
  )sv");
  tmp.WriteFile("top_lib/top.sv", R"sv(
    module top;
      logic [7:0] qa, qb;
      wrap u_a(.d(8'd7), .q(qa));
      wrap u_b(.d(8'd7), .q(qb));
      initial begin
        #1;
        $display("F0C2 qa=%0d qb=%0d", qa, qb);
        $finish;
      end
    endmodule

    config cfg_multi;
      design top_lib.top;
      default liblist rtl_lib;
      instance top.u_b liblist behav_lib rtl_lib;
    endconfig
  )sv");
  tmp.WriteFile("sub.map", R"lm(
    library rtl_lib rtl/*.sv;
    library behav_lib behav/*.sv;
  )lm");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    include sub.map;
    library top_lib top_lib/top.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.top_module = "cfg_multi";
  const auto res = RunSvFiles({}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F0C2 qa=8 qb=107\n");
}

TEST_F(SvppConfigBindTest, ConfigLibmapView_ParameterizedHierarchy) {
  ScopedTempDir tmp("f0c3");
  tmp.WriteFile("add_lib/calc.sv", R"sv(
    module calc #(parameter int W = 8) (
      input logic [W-1:0] a,
      input logic [W-1:0] b,
      output logic [W-1:0] y
    );
      assign y = a + b;
    endmodule
  )sv");
  tmp.WriteFile("sub_lib/calc.sv", R"sv(
    module calc #(parameter int W = 8) (
      input logic [W-1:0] a,
      input logic [W-1:0] b,
      output logic [W-1:0] y
    );
      assign y = a - b;
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top #(parameter int BIG_W = 16);
      logic [7:0] y8;
      logic [BIG_W-1:0] y16;
      calc #(.W(8))     u_add (.a(8'h20), .b(8'h05), .y(y8));
      calc #(.W(BIG_W)) u_sub (.a(16'h0200), .b(16'h0005), .y(y16));
      initial begin
        #1;
        $display("F0C3 y8=%0h y16=%0h", y8, y16);
        $finish;
      end
    endmodule

    config cfg_param;
      design top;
      default liblist add_lib;
      instance top.u_sub use sub_lib.calc;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library add_lib add_lib/calc.sv;
    library sub_lib sub_lib/calc.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.top_module = "cfg_param";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F0C3 y8=25 y16=1fb\n");
}

// =============================================================================
// Feature 1: lib_cell_search (SV-33.7-LIB-CELL-SEARCH)
// =============================================================================

TEST_F(SvppConfigBindTest, LibCellSearch_FlatRtl) {
  ScopedTempDir tmp("f1c0");
  const auto v_file = tmp.WriteFile("cells.v", R"sv(
    `celldefine
    module cell_inv(input logic a, output logic y);
      assign y = ~a;
    endmodule
    module cell_unused_should_not_be_top(input logic a, output logic y);
      assign y = a;
    endmodule
    // Duplicate of primary module `prim_override` must NOT override primary!
    module prim_override(output logic [7:0] tag);
      assign tag = 8'hFF;
    endmodule
    `endcelldefine
  )sv");
  tmp.WriteFile("ydir/cell_inc.sv", R"sv(
    `celldefine
    module cell_inc(input logic [7:0] a, output logic [7:0] y);
      assign y = a + 8'd1;
    endmodule
    `endcelldefine
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    `celldefine
    module inline_unused_cell(input logic a, output logic y);
      assign y = ~a;
    endmodule
    `endcelldefine

    module prim_override(output logic [7:0] tag);
      assign tag = 8'h42;
    endmodule

    module top;
      logic inv_y;
      logic [7:0] inc_y, tag;
      cell_inv      u_inv(.a(1'b0), .y(inv_y));
      cell_inc      u_inc(.a(8'h10), .y(inc_y));
      prim_override u_ovr(.tag(tag));
      initial begin
        #1;
        $display("F1C0 inv=%0b inc=%0h tag=%0h", inv_y, inc_y, tag);
        $finish;
      end
    endmodule
  )sv");

  CompileOptions copts;
  copts.lib_files.push_back(v_file);
  copts.lib_dirs.push_back(tmp.path / "ydir");
  copts.lib_exts = {".sv", ".v"};
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F1C0 inv=1 inc=11 tag=42\n");

  // Also verify via real `sv++` CLI with `-v`, `-y`, `+libext+`.
  const auto [rc, cli_out] =
      RunCliCommand("-v \"" + v_file.string() + "\" -y \"" + (tmp.path / "ydir").string() +
                    "\" +libext+.sv+.v \"" + top_sv.string() + "\"");
  EXPECT_EQ(rc, 0) << cli_out;
  EXPECT_NE(cli_out.find("F1C0 inv=1 inc=11 tag=42"), std::string::npos) << cli_out;
}

TEST_F(SvppConfigBindTest, LibCellSearch_NestedGenerate) {
  ScopedTempDir tmp("f1c1");
  // Transitive cell dependency: `cell_stage` in `-y` instantiates `cell_leaf` in `-v`!
  const auto v_file = tmp.WriteFile("leaf_lib.sv", R"sv(
    `celldefine
    module cell_leaf(input logic [7:0] a, output logic [7:0] y);
      assign y = a + 8'd3;
    endmodule
    `endcelldefine
  )sv");
  tmp.WriteFile("ydir/cell_stage.sv", R"sv(
    module cell_stage(input logic [7:0] a, output logic [7:0] y);
      logic [7:0] mid;
      cell_leaf u_l(.a(a), .y(mid));
      assign y = mid << 1;
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      logic [7:0] res0, res1;
      for (genvar i = 0; i < 2; i = i + 1) begin : grp
        if (i == 0) begin : use_stage
          cell_stage u_s(.a(8'd4), .y(res0));
        end else begin : use_leaf
          cell_leaf  u_l(.a(8'd4), .y(res1));
        end
      end
      initial begin
        #1;
        $display("F1C1 res0=%0d res1=%0d", res0, res1);
        $finish;
      end
    endmodule
  )sv");

  CompileOptions copts;
  copts.lib_files.push_back(v_file);
  copts.lib_dirs.push_back(tmp.path / "ydir");
  copts.lib_exts = {".sv"};
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F1C1 res0=14 res1=7\n");
}

TEST_F(SvppConfigBindTest, LibCellSearch_MultiLibrary) {
  ScopedTempDir tmp("f1c2");
  tmp.WriteFile("stdcells/std_xor.sv", R"sv(
    `celldefine
    module std_xor(input logic [7:0] a, input logic [7:0] b, output logic [7:0] y);
      assign y = a ^ b;
    endmodule
    `endcelldefine
  )sv");
  tmp.WriteFile("lib_a/unit.sv", R"sv(
    module unit(input logic [7:0] d, output logic [7:0] q);
      std_xor u_x(.a(d), .b(8'h0F), .y(q));
    endmodule
  )sv");
  tmp.WriteFile("lib_b/unit.sv", R"sv(
    module unit(input logic [7:0] d, output logic [7:0] q);
      std_xor u_x(.a(d), .b(8'hF0), .y(q));
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      logic [7:0] qa, qb;
      unit u_a(.d(8'hAA), .q(qa));
      unit u_b(.d(8'hAA), .q(qb));
      initial begin
        #1;
        $display("F1C2 qa=%0h qb=%0h", qa, qb);
        $finish;
      end
    endmodule

    config cfg_cell_ml;
      design top;
      default liblist lib_a;
      instance top.u_b use lib_b.unit;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library lib_a lib_a/unit.sv;
    library lib_b lib_b/unit.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.lib_dirs.push_back(tmp.path / "stdcells");
  copts.lib_exts = {".sv"};
  copts.config_name = "cfg_cell_ml";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F1C2 qa=a5 qb=5a\n");
}

TEST_F(SvppConfigBindTest, LibCellSearch_ParameterizedHierarchy) {
  ScopedTempDir tmp("f1c3");
  tmp.WriteFile("ydir/cell_scale.sv", R"sv(
    `celldefine
    module cell_scale #(parameter int W = 8, parameter int K = 1) (
      input logic [W-1:0] a,
      output logic [W-1:0] y
    );
      assign y = a * K;
    endmodule
    `endcelldefine
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      logic [7:0]  y8;
      logic [15:0] y16;
      cell_scale #(.W(8),  .K(3)) u8 (.a(8'd7),   .y(y8));
      cell_scale #(.W(16), .K(5)) u16(.a(16'd100), .y(y16));
      initial begin
        #1;
        $display("F1C3 y8=%0d y16=%0d", y8, y16);
        $finish;
      end
    endmodule
  )sv");

  CompileOptions copts;
  copts.lib_dirs.push_back(tmp.path / "ydir");
  copts.lib_exts = {".sv"};
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F1C3 y8=21 y16=500\n");
}

// =============================================================================
// Feature 2: bind_module_inst (SV-23.11-BIND-TARGETS)
// =============================================================================

TEST_F(SvppConfigBindTest, BindModuleInst_FlatRtl) {
  constexpr std::string_view kSv = R"sv(
    module leaf(input logic clk, input logic vld, input logic [7:0] d);
      logic [7:0] q;
      always_ff @(posedge clk) if (vld) q <= d;
    endmodule

    module mon(input logic clk, input logic vld, input logic [7:0] d);
      p_nz: assert property (@(posedge clk) vld |-> (d != 8'h00));
      always @(posedge clk) if (vld) $display("MON d=%0h", d);
    endmodule

    bind leaf : u_a mon u_m(.clk(clk), .vld(vld), .d(d));
    bind top.u_b    mon u_m(.clk(clk), .vld(vld), .d(d));

    module top;
      logic clk = 0;
      logic vld = 0;
      always #5 clk = ~clk;
      leaf u_a(.clk(clk), .vld(vld), .d(8'h33));
      leaf u_b(.clk(clk), .vld(vld), .d(8'h44));
      leaf u_c(.clk(clk), .vld(vld), .d(8'h00));
      initial begin
        #2 vld = 1;
        #6 vld = 0;
        #5 $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_passed, 2u);
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_NE(res->stdout_text.find("MON d=33"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("MON d=44"), std::string::npos);
  EXPECT_EQ(res->stdout_text.find("MON d=0"), std::string::npos);
}

TEST_F(SvppConfigBindTest, BindModuleInst_NestedGenerate) {
  constexpr std::string_view kSv = R"sv(
    module node(input logic clk, input logic [7:0] tag);
      logic [7:0] r;
      always_ff @(posedge clk) r <= tag;
    endmodule

    module probe #(parameter int KIND = 0) (input logic clk, input logic [7:0] tag);
      always @(posedge clk) $display("P%0d tag=%0h", KIND, tag);
    endmodule

    // Bind targeting named nested generate AND unnamed `genblk1[1].u_u`!
    bind top.gen_row[1].gen_col.u_n probe #(.KIND(1)) u_p1(.clk(clk), .tag(tag));
    bind top.genblk2[0].u_u         probe #(.KIND(2)) u_p2(.clk(clk), .tag(tag));

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      // Construct 1: named generate for + nested named generate if
      for (genvar r = 0; r < 2; r = r + 1) begin : gen_row
        if (1) begin : gen_col
          node u_n(.clk(clk), .tag(8'h10 + r[7:0]));
        end
      end

      // Construct 2: unnamed generate for -> IEEE §27.6 `genblk2[0]`
      for (genvar u = 0; u < 1; u = u + 1) begin
        node u_u(.clk(clk), .tag(8'h77));
      end

      initial begin
        #7 $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("P1 tag=11"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("P2 tag=77"), std::string::npos);
  EXPECT_EQ(res->stdout_text.find("P1 tag=10"), std::string::npos);
}

TEST_F(SvppConfigBindTest, BindModuleInst_MultiLibrary) {
  ScopedTempDir tmp("f2c2");
  tmp.WriteFile("rtl/alu.sv", R"sv(
    module alu(input logic clk, input logic [7:0] a, output logic [7:0] y);
      assign y = a + 8'd1;
    endmodule
  )sv");
  tmp.WriteFile("behav/alu.sv", R"sv(
    module alu(input logic clk, input logic [7:0] a, output logic [7:0] y);
      assign y = a + 8'd20;
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module alu_mon(input logic clk, input logic [7:0] y);
      p_ok: assert property (@(posedge clk) y > 8'd0);
      always @(posedge clk) $display("MON y=%0d", y);
    endmodule

    // Bind by logical module name `alu` -> attaches to BOTH `rtl_lib.alu` AND `behav_lib.alu`!
    bind alu alu_mon u_mon(.clk(clk), .y(y));

    module top;
      logic clk = 0;
      logic [7:0] y0, y1;
      always #5 clk = ~clk;
      alu u0(.clk(clk), .a(8'd5), .y(y0));
      alu u1(.clk(clk), .a(8'd5), .y(y1));
      initial #7 $finish;
    endmodule

    config cfg_bind_ml;
      design top;
      default liblist rtl_lib;
      instance top.u1 use behav_lib.alu;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library rtl_lib rtl/alu.sv;
    library behav_lib behav/alu.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.config_name = "cfg_bind_ml";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_passed, 2u);
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_NE(res->stdout_text.find("MON y=6"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("MON y=25"), std::string::npos);
}

TEST_F(SvppConfigBindTest, BindModuleInst_ParameterizedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module pipe #(parameter int W = 8) (
      input logic clk,
      input logic [W-1:0] din
    );
      logic [W-1:0] q;
      always_ff @(posedge clk) q <= din;
    endmodule

    module pipe_mon #(parameter int W = 8) (
      input logic clk,
      input logic [W-1:0] din
    );
      always @(posedge clk) $display("F2C3 W=%0d din=%0h", W, din);
    endmodule

    bind pipe pipe_mon #(.W(W)) u_pm(.clk(clk), .din(din));

    module top;
      logic clk = 0;
      always #5 clk = ~clk;
      pipe #(.W(8))  u8 (.clk(clk), .din(8'hA5));
      pipe #(.W(16)) u16(.clk(clk), .din(16'hBEEF));
      initial #7 $finish;
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("F2C3 W=8 din=a5"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("F2C3 W=16 din=beef"), std::string::npos);
}

// =============================================================================
// Feature 3: bind_in_generate (SV-23.11-BIND-GENERATE)
// =============================================================================

TEST_F(SvppConfigBindTest, BindInGenerate_FlatRtl) {
  constexpr std::string_view kSv = R"sv(
    module dut(input logic clk, input logic [7:0] d);
      logic [7:0] q;
      always_ff @(posedge clk) q <= d;
    endmodule

    module chk #(parameter int MODE = 0) (input logic clk, input logic [7:0] d);
      p_chk: assert property (@(posedge clk) d == 8'h5A);
      always @(posedge clk) $display("F3C0 MODE=%0d d=%0h", MODE, d);
    endmodule

    module top #(parameter int SEL = 2);
      logic clk = 0;
      always #5 clk = ~clk;
      dut u_dut(.clk(clk), .d(8'h5A));

      if (SEL == 1) begin : g_one
        bind u_dut chk #(.MODE(1)) u_c(.clk(clk), .d(d));
      end else if (SEL == 2) begin : g_two
        bind u_dut chk #(.MODE(2)) u_c(.clk(clk), .d(d));
      end

      initial #7 $finish;
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_passed, 1u);
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_NE(res->stdout_text.find("F3C0 MODE=2 d=5a"), std::string::npos);
  EXPECT_EQ(res->stdout_text.find("F3C0 MODE=1"), std::string::npos);
}

TEST_F(SvppConfigBindTest, BindInGenerate_NestedGenerate) {
  constexpr std::string_view kSv = R"sv(
    module cell_dut(input logic clk, input logic [7:0] val);
      logic [7:0] r;
      always_ff @(posedge clk) r <= val;
    endmodule

    module cell_mon #(parameter int ID = 0) (input logic clk, input logic [7:0] val);
      p_match: assert property (@(posedge clk) val == (8'h20 + ID[7:0]));
      always @(posedge clk) $display("F3C1 ID=%0d val=%0h", ID, val);
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      for (genvar i = 0; i < 3; i = i + 1) begin : lane
        if (i != 1) begin : active
          cell_dut u_d(.clk(clk), .val(8'h20 + i[7:0]));
          bind u_d cell_mon #(.ID(i)) u_m(.clk(clk), .val(val));
        end
      end

      initial #7 $finish;
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_passed, 2u);
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_NE(res->stdout_text.find("F3C1 ID=0 val=20"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("F3C1 ID=2 val=22"), std::string::npos);
  EXPECT_EQ(res->stdout_text.find("F3C1 ID=1"), std::string::npos);
}

TEST_F(SvppConfigBindTest, BindInGenerate_MultiLibrary) {
  ScopedTempDir tmp("f3c2");
  tmp.WriteFile("lib0/worker.sv", R"sv(
    module worker(input logic clk, input logic [7:0] a, output logic [7:0] y);
      assign y = a + 8'd10;
    endmodule
  )sv");
  tmp.WriteFile("lib1/worker.sv", R"sv(
    module worker(input logic clk, input logic [7:0] a, output logic [7:0] y);
      assign y = a + 8'd40;
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module w_mon #(parameter int LANE = 0) (input logic clk, input logic [7:0] y);
      always @(posedge clk) $display("F3C2 LANE=%0d y=%0d", LANE, y);
    endmodule

    module top;
      logic clk = 0;
      logic [7:0] ys[2];
      always #5 clk = ~clk;

      for (genvar i = 0; i < 2; i = i + 1) begin : lane
        worker u_w(.clk(clk), .a(8'd5), .y(ys[i]));
        bind u_w w_mon #(.LANE(i)) u_m(.clk(clk), .y(y));
      end

      initial #7 $finish;
    endmodule

    config cfg_bg_ml;
      design top;
      default liblist lib0;
      instance top.lane[1].u_w use lib1.worker;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library lib0 lib0/worker.sv;
    library lib1 lib1/worker.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.config_name = "cfg_bg_ml";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("F3C2 LANE=0 y=15"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("F3C2 LANE=1 y=45"), std::string::npos);
}

TEST_F(SvppConfigBindTest, BindInGenerate_ParameterizedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module stage #(parameter int W = 8) (
      input logic clk,
      input logic [W-1:0] d
    );
      logic [W-1:0] q;
      always_ff @(posedge clk) q <= d;
    endmodule

    module stage_mon #(parameter int TAG = 0, parameter int W = 8) (
      input logic clk,
      input logic [W-1:0] d
    );
      always @(posedge clk) $display("F3C3 TAG=%0d W=%0d d=%0h", TAG, W, d);
    endmodule

    module cluster #(parameter int LANES = 2, parameter int BASE = 10, parameter int W = 8) (
      input logic clk
    );
      for (genvar i = 0; i < LANES; i = i + 1) begin : g
        stage #(.W(W)) u_st(.clk(clk), .d(W'(BASE + i)));
        bind u_st stage_mon #(.TAG(BASE + i), .W(W)) u_mon(.clk(clk), .d(d));
      end
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;
      cluster #(.LANES(2), .BASE(10), .W(8))  u_c0(.clk(clk));
      cluster #(.LANES(1), .BASE(30), .W(12)) u_c1(.clk(clk));
      initial #7 $finish;
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("F3C3 TAG=10 W=8 d=a"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("F3C3 TAG=11 W=8 d=b"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("F3C3 TAG=30 W=12 d=1e"), std::string::npos);
}

TEST_F(SvppConfigBindTest, LibFilesFullPipelineTimescaleCelldefineInterfacePortAndWorkLib) {
  ScopedTempDir tmp("lib_full_pipeline_work");
  // `-y` library directory with an interface referenced ONLY via an interface port and a
  // `celldefine` cell with its own `timescale` instantiated inside a `generate case`.
  tmp.WriteFile("ydir/bus_if.sv", R"sv(
    interface bus_if;
      logic [7:0] data;
    endinterface
  )sv");
  tmp.WriteFile("ydir/leaf_cell.sv", R"sv(
    `timescale 10ns/1ps
    `celldefine
    module leaf_cell(bus_if b, output logic [7:0] y);
      assign y = b.data + 8'd1;
    endmodule
    `endcelldefine
  )sv");
  const auto vlib = tmp.WriteFile("vcells.v", R"sv(
    `timescale 100ns/1ns
    `celldefine
    module unused_cell(output logic z);
      assign z = 1'b0;
    endmodule
    module used_cell(input logic [7:0] a, output logic [7:0] y);
      assign y = a + 8'd2;
    endmodule
    `endcelldefine
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    `timescale 1ns/1ns
    module top #(parameter int SEL = 1);
      bus_if u_bus();
      logic [7:0] y_leaf;
      logic [7:0] y_used;
      case (SEL)
        1: begin : g_sel
          leaf_cell u_leaf(.b(u_bus), .y(y_leaf));
        end
        default: begin : g_other
          assign y_leaf = 8'd0;
        end
      endcase
      used_cell u_used(.a(y_leaf), .y(y_used));
      initial begin
        u_bus.data = 8'd40;
        #1;
        $display("LIB_PIPE leaf=%0d used=%0d", y_leaf, y_used);
        $finish;
      end
    endmodule

    config cfg_custom_work;
      design my_work.top;
      default liblist my_work;
    endconfig
  )sv");

  CompileOptions copts;
  copts.lib_dirs.push_back(tmp.path / "ydir");
  copts.lib_files.push_back(vlib);
  copts.default_work_lib = "my_work";
  copts.config_name = "cfg_custom_work";

  auto cr = svpp::frontend::CompileFilesWithDiagnostics({top_sv}, copts);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value());
  // Global finest precision must reflect `leaf_cell`'s `10ns/1ps` (-12).
  EXPECT_EQ(cr.design->timescale.precision_exp, -12);
  bool saw_leaf = false;
  bool saw_used = false;
  for (const auto& sc : cr.design->scopes) {
    if (sc.module_name == "leaf_cell") {
      saw_leaf = true;
      EXPECT_EQ(sc.timescale.unit_exp, -8);
      EXPECT_EQ(sc.timescale.precision_exp, -12);
    } else if (sc.module_name == "used_cell") {
      saw_used = true;
      EXPECT_EQ(sc.timescale.unit_exp, -7);
      EXPECT_EQ(sc.timescale.precision_exp, -9);
    }
  }
  EXPECT_TRUE(saw_leaf);
  EXPECT_TRUE(saw_used);

  svpp::sim::Kernel kernel(*cr.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "LIB_PIPE leaf=41 used=43\n");
}

TEST_F(SvppConfigBindTest, GenerateNestedBindResolvesLocalparamsAndEnclosingParams) {
  ScopedTempDir tmp("gen_bind_lp");
  const auto sv_for = tmp.WriteFile("for_bind_lp.sv", R"sv(
    module leaf; endmodule
    module chk #(parameter int P = 0) (input int v);
      initial $display("CHK %m P=%0d v=%0d", P, v);
    endmodule
    module top;
      parameter int BASE = 100;
      for (genvar i = 0; i < 2; i++) begin : g
        localparam int LP = BASE + i;
        leaf u_leaf();
        bind u_leaf chk #(.P(LP)) u_chk(.v(LP));
      end
    endmodule
  )sv");
  const auto r1 = RunSvFiles({sv_for});
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(r1->stdout_text,
            "CHK top.g[0].u_leaf.u_chk P=100 v=100\n"
            "CHK top.g[1].u_leaf.u_chk P=101 v=101\n");

  const auto sv_nested = tmp.WriteFile("nested_bind_lp.sv", R"sv(
    module leaf #(parameter int SH = 77) (input int sig);
    endmodule
    module chk #(parameter int P = 0, parameter int S = 0) (input int v, input int sig_in);
      initial begin
        #1;
        $display("CHK %m P=%0d S=%0d v=%0d sig=%0d", P, S, v, sig_in);
      end
    endmodule
    module top;
      parameter int BASE = 16;
      parameter int SH = 999;
      parameter int sig = 888;
      localparam int OFF = 5;
      for (genvar i = 0; i < 2; i++) begin : g
        localparam int LP1 = BASE + i;
        if (LP1 > 16) begin : hi
          localparam int W = $clog2(BASE);
          localparam int LP2 = LP1 + W + OFF;
          leaf u_leaf(.sig(42));
          bind u_leaf chk #(.P(LP2), .S(SH)) u_chk(.v(LP1 - BASE), .sig_in(sig));
        end
      end
    endmodule
  )sv");
  const auto r2 = RunSvFiles({sv_nested});
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text, "CHK top.g[1].hi.u_leaf.u_chk P=26 S=77 v=1 sig=42\n");

  // IEEE 1800-2023 §23.11: target-scope params, enum constants, and ports take precedence
  // even when their names collide with enclosing `genvar` or generate-block `localparam`.
  const auto sv_shadow = tmp.WriteFile("bind_target_precedence.sv", R"sv(
    module leaf #(parameter int LP = 55) (input int i);
      typedef enum int { EV = 88 } e_t;
    endmodule
    module chk #(parameter int P1 = 0, parameter int P2 = 0) (input int v1, input int v2);
      initial begin
        #1;
        $display("SHAD %m P1=%0d P2=%0d v1=%0d v2=%0d", P1, P2, v1, v2);
      end
    endmodule
    module top;
      parameter int EV = 999;
      for (genvar i = 0; i < 1; i++) begin : g
        localparam int LP = 111;
        leaf u_leaf(.i(777));
        bind u_leaf chk #(.P1(LP), .P2(EV)) u_chk(.v1(i), .v2(LP));
      end
    endmodule
  )sv");
  const auto r3 = RunSvFiles({sv_shadow});
  ASSERT_TRUE(r3.has_value()) << r3.error().Format();
  EXPECT_EQ(r3->stdout_text, "SHAD top.g[0].u_leaf.u_chk P1=55 P2=88 v1=777 v2=55\n");
}

}  // namespace
