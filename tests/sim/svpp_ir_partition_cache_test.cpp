// =============================================================================
// svpp_ir_partition_cache_test.cpp — End-to-End Per-Module Binary IR Partition
//                                    Cache Differential Oracle & CLI Tests
// =============================================================================

#include <gtest/gtest.h>
#include <yyjson.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#endif

#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/ir_partition.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/ir/codec.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;
using namespace svpp::cache;
using namespace svpp::frontend;
using namespace svpp::ir;
using namespace svpp::sim;

std::atomic<uint64_t> g_tmp_seq{0u};

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(std::string_view tag) {
    const uint64_t id = g_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    dir = std::filesystem::temp_directory_path() /
          ("svpp_ir_part_" + std::string(tag) + "_" + std::to_string(id));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

void WriteTextFile(const std::filesystem::path& path, std::string_view content) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << path.string();
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  ASSERT_TRUE(out.good()) << path.string();
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in.is_open()) << path.string();
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void AnalyzeUnits(const std::filesystem::path& lib_dir,
                  const std::vector<std::pair<std::string, std::string>>& buffers,
                  CompilationUnitMode cu_mode = CompilationUnitMode::kSfcu) {
  AnalyzeOptions aopts;
  aopts.work_library = "work";
  aopts.lib_root_dir = lib_dir;
  aopts.compile_opts.cu_mode = cu_mode;
  auto res = AnalyzeBuffersToLibrary(buffers, aopts);
  ASSERT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
}

ElaboratedSnapshot ElaborateWithMode(const std::filesystem::path& lib_dir,
                                     const std::optional<std::filesystem::path>& cas_dir,
                                     const std::string& top_module, bool enable_ir_partitions,
                                     uint32_t max_jobs = 0u,
                                     CompilationUnitMode cu_mode = CompilationUnitMode::kSfcu) {
  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"work"};
  eopts.top_module = top_module;
  eopts.top_modules = {top_module};
  eopts.compile_opts.cu_mode = cu_mode;
  eopts.enable_ir_partitions = enable_ir_partitions;
  eopts.max_partition_jobs = max_jobs;
  if (cas_dir.has_value()) {
    eopts.cache_dir = *cas_dir;
  }
  auto snap = ElaborateFromLibraries(eopts);
  if (!snap.has_value()) {
    ADD_FAILURE() << snap.error().Format();
    return {};
  }
  snap->design.RebuildPathIndices();
  return std::move(*snap);
}

void AssertDifferentialBitExact(const SimDesign& part_d, const SimDesign& mono_d,
                                std::string* captured_stdout = nullptr) {
  Kernel k_part(part_d);
  auto r_part = k_part.Run();
  ASSERT_TRUE(r_part.has_value()) << r_part.error().Format();

  Kernel k_mono(mono_d);
  auto r_mono = k_mono.Run();
  ASSERT_TRUE(r_mono.has_value()) << r_mono.error().Format();

  EXPECT_EQ(r_part->stdout_text, r_mono->stdout_text);
  if (captured_stdout != nullptr) {
    *captured_stdout = r_part->stdout_text;
  }

  for (const SimSignal& ms : mono_d.signals) {
    if (ms.full_path.empty() || ms.full_path.find("::") != std::string::npos ||
        ms.hvl_kind != HvlKind::kNone) {
      continue;
    }
    const auto pid = part_d.FindSignal(ms.full_path);
    ASSERT_TRUE(pid.has_value()) << "partitioned design missing signal: " << ms.full_path;
    const auto pv = k_part.State().ReadEffective(*pid);
    const auto mv = k_mono.State().ReadEffective(ms.id);
    ASSERT_TRUE(pv.has_value() && mv.has_value()) << ms.full_path;
    EXPECT_EQ(*pv, *mv) << "4-state end-value mismatch on signal " << ms.full_path;
  }

  for (const SimArray& ma : mono_d.arrays) {
    if (ma.full_path.empty() || ma.full_path.find("::") != std::string::npos ||
        ma.hvl_elem_kind != HvlKind::kNone) {
      continue;
    }
    const auto aid = part_d.FindArray(ma.full_path);
    ASSERT_TRUE(aid.has_value()) << "partitioned design missing array: " << ma.full_path;
    ASSERT_EQ(part_d.arrays[aid->Index()].total_elems, ma.total_elems) << ma.full_path;
    for (uint32_t elem = 0u; elem < ma.total_elems; ++elem) {
      const auto pv = k_part.State().ReadArrayElem(*aid, elem);
      const auto mv = k_mono.State().ReadArrayElem(ma.id, elem);
      ASSERT_TRUE(pv.has_value() && mv.has_value()) << ma.full_path << "[" << elem << "]";
      EXPECT_EQ(*pv, *mv) << "4-state end-value mismatch on array " << ma.full_path << "[" << elem
                          << "]";
    }
  }
}

#ifdef SVPP_CLI_BIN_PATH
struct CmdResult {
  int exit_code = -1;
  std::string stdout_text;
  std::string stderr_text;
};

CmdResult RunCliCmd(const std::filesystem::path& scratch_dir, std::string_view tag,
                    const std::string& args) {
  const auto out_p = scratch_dir / (std::string(tag) + ".stdout");
  const auto err_p = scratch_dir / (std::string(tag) + ".stderr");
  const std::string cmd = "\"" + std::string(SVPP_CLI_BIN_PATH) + "\" " + args + " > \"" +
                          out_p.string() + "\" 2> \"" + err_p.string() + "\"";
  const int raw_rc = std::system(cmd.c_str());
  int exit_code = raw_rc;
#ifndef _WIN32
  if (raw_rc != -1 && WIFEXITED(raw_rc)) {
    exit_code = WEXITSTATUS(raw_rc);
  }
#endif
  return CmdResult{
      .exit_code = exit_code,
      .stdout_text = ReadTextFile(out_p),
      .stderr_text = ReadTextFile(err_p),
  };
}
#endif

// =============================================================================
// Scenario 1: SingleModuleEditIsolation
// =============================================================================

TEST(SvppIrPartitionCacheTest, SingleModuleEditIsolation) {
  ScopedTempDir tmp("edit_iso");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string block_a_sv = R"(
module block_a (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] state = 8'h10;
  logic [7:0] mem [0:3];
  always_ff @(posedge clk) begin
    state <= state + din;
    mem[din[1:0]] <= state ^ din;
  end
  assign dout = state ^ 8'h0f;
endmodule
)";

  const std::string block_b_v1 = R"(
module block_b (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] acc = 8'h01;
  always_ff @(posedge clk) begin
    acc <= acc + din + 8'h02;
  end
  assign dout = acc;
endmodule
)";

  const std::string block_b_v2 = R"(
module block_b (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] acc = 8'h05;
  always_ff @(posedge clk) begin
    acc <= acc + (din << 1) + 8'h07;
  end
  assign dout = acc ^ 8'h33;
endmodule
)";

  const std::string block_c_sv = R"(
module block_c (
  input  logic [7:0] a,
  input  logic [7:0] b,
  output logic [7:0] y
);
  assign y = (a ^ b) + 8'h11;
endmodule
)";

  const std::string tile_sv = R"(
module tile (
  input  logic       clk,
  input  logic [7:0] x,
  output logic [7:0] y
);
  logic [7:0] q = 8'h00;
  always_ff @(posedge clk) begin
    q <= q + x + 8'h01;
  end
  assign y = q ^ x;
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic clk = 0;
  logic [7:0] seed = 8'h03;
  logic [7:0] oa, ob, oc;
  logic [7:0] ot [0:7];

  block_a u_a(.clk(clk), .din(seed), .dout(oa));
  block_b u_b(.clk(clk), .din(oa), .dout(ob));
  block_c u_c(.a(oa), .b(ob), .y(oc));

  tile u_t0(.clk(clk), .x(seed + 8'd0), .y(ot[0]));
  tile u_t1(.clk(clk), .x(seed + 8'd1), .y(ot[1]));
  tile u_t2(.clk(clk), .x(seed + 8'd2), .y(ot[2]));
  tile u_t3(.clk(clk), .x(seed + 8'd3), .y(ot[3]));
  tile u_t4(.clk(clk), .x(seed + 8'd4), .y(ot[4]));
  tile u_t5(.clk(clk), .x(seed + 8'd5), .y(ot[5]));
  tile u_t6(.clk(clk), .x(seed + 8'd6), .y(ot[6]));
  tile u_t7(.clk(clk), .x(seed + 8'd7), .y(ot[7]));

  always #5 clk = ~clk;

  initial begin
    for (int i = 0; i < 6; i++) begin
      @(posedge clk);
      #1;
      $display("T=%0d a=%02h b=%02h c=%02h t0=%02h t7=%02h", i, oa, ob, oc, ot[0], ot[7]);
      seed <= seed + 8'h05;
    end
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"block_a.sv", block_a_sv},
                         {"block_b.sv", block_b_v1},
                         {"block_c.sv", block_c_sv},
                         {"tile.sv", tile_sv},
                         {"top.sv", top_sv}});

  // Cold fill: 4 distinct specializations (block_a, block_b, block_c, tile).
  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 4u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_fallbacks, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 11u);

  auto cold_mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out_v1;
  AssertDifferentialBitExact(cold_part.design, cold_mono.design, &out_v1);
  EXPECT_NE(out_v1.find("T=5"), std::string::npos);

  // Edit only block_b body -> 3 hits (block_a, block_c, tile), 1 miss (block_b).
  AnalyzeUnits(lib_dir, {{"block_b.sv", block_b_v2}});
  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 3u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_misses, 1u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_fallbacks, 0u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_mounted_instances, 11u);

  auto warm_mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out_v2;
  AssertDifferentialBitExact(warm_part.design, warm_mono.design, &out_v2);
  EXPECT_NE(out_v1, out_v2);
}

// =============================================================================
// Scenario 2: RepeatedTileProcessTemplatesShared
// =============================================================================

TEST(SvppIrPartitionCacheTest, RepeatedTileProcessTemplatesShared) {
  ScopedTempDir tmp("tile_templates");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string tile_sv = R"(
module tile (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] r0 = 8'h00;
  logic [7:0] c0;
  always_comb begin
    c0 = (r0 ^ din) + 8'h03;
  end
  always_ff @(posedge clk) begin
    r0 <= c0;
  end
  assign dout = r0 + din;
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic clk = 0;
  logic [7:0] in_v = 8'h01;
  logic [7:0] out_v [0:15];

  genvar g;
  generate
    for (g = 0; g < 16; g = g + 1) begin : gen_tile
      tile u_tile(.clk(clk), .din(in_v + g[7:0]), .dout(out_v[g]));
    end
  endgenerate

  always #5 clk = ~clk;

  initial begin
    for (int i = 0; i < 5; i++) begin
      @(posedge clk);
      #1;
      $display("CYC=%0d o0=%02h o7=%02h o15=%02h", i, out_v[0], out_v[7], out_v[15]);
      in_v <= in_v + 8'h02;
    end
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"tile.sv", tile_sv}, {"top.sv", top_sv}});

  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 1u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 16u);
  EXPECT_FALSE(cold_part.design.process_templates.empty());
  EXPECT_LE(cold_part.design.process_templates.size(), 4u);

  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 1u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_misses, 0u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_mounted_instances, 16u);
  EXPECT_FALSE(warm_part.design.process_templates.empty());
  EXPECT_LE(warm_part.design.process_templates.size(), 4u);

  auto mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(warm_part.design, mono.design);
}

// =============================================================================
// Scenario 3: MultipleParameterSpecializations
// =============================================================================

TEST(SvppIrPartitionCacheTest, MultipleParameterSpecializations) {
  ScopedTempDir tmp("multi_param_spec");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string tile_sv = R"(
module tile #(
  parameter int W = 8
) (
  input  logic         clk,
  input  logic [W-1:0] din,
  output logic [W-1:0] dout
);
  logic [W-1:0] reg_q = '0;
  always_ff @(posedge clk) begin
    reg_q <= reg_q + din + 1;
  end
  assign dout = reg_q ^ din;
endmodule
)";

  const std::string block_b_v1 = R"(
module block_b (
  input  logic [7:0]  a,
  input  logic [15:0] b,
  output logic [15:0] y
);
  assign y = {8'h00, a} + b;
endmodule
)";

  const std::string block_b_v2 = R"(
module block_b (
  input  logic [7:0]  a,
  input  logic [15:0] b,
  output logic [15:0] y
);
  assign y = ({a, a} ^ b) + 16'h0005;
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic        clk = 0;
  logic [7:0]  d0 = 8'h11, d2 = 8'h22;
  logic [15:0] d1 = 16'h0102;
  logic [7:0]  q0, q2;
  logic [15:0] q1, yb;

  tile #(.W(8))  u0(.clk(clk), .din(d0), .dout(q0));
  tile #(.W(16)) u1(.clk(clk), .din(d1), .dout(q1));
  tile #(.W(8))  u2(.clk(clk), .din(d2), .dout(q2));
  block_b        u_b(.a(q0 ^ q2), .b(q1), .y(yb));

  always #5 clk = ~clk;

  initial begin
    for (int i = 0; i < 5; i++) begin
      @(posedge clk);
      #1;
      $display("I=%0d q0=%02h q1=%04h q2=%02h yb=%04h", i, q0, q1, q2, yb);
      d0 <= d0 + 8'h03;
      d1 <= d1 + 16'h0011;
      d2 <= d2 + 8'h05;
    end
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"tile.sv", tile_sv}, {"block_b.sv", block_b_v1}, {"top.sv", top_sv}});

  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 3u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 4u);

  auto cold_mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(cold_part.design, cold_mono.design);

  // Edit block_b -> BOTH tile(W=8) and tile(W=16) specializations hit CAS.
  AnalyzeUnits(lib_dir, {{"block_b.sv", block_b_v2}});
  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 2u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_misses, 1u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_mounted_instances, 4u);

  auto warm_mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(warm_part.design, warm_mono.design);
}

// =============================================================================
// Scenario 4: PackageBodyVsInterfaceEarlyCutoff
// =============================================================================

TEST(SvppIrPartitionCacheTest, PackageBodyVsInterfaceEarlyCutoff) {
  ScopedTempDir tmp("pkg_cutoff");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  // Sub-case A & C: runtime-only package call hits CAS when function body changes,
  // and misses CAS when typedef or localparam changes.
  const std::string pkg_v1 = R"(
package math_pkg;
  typedef logic [7:0] byte_t;
  localparam int BASE = 4;
  function automatic byte_t compute(byte_t x);
    return x + 8'h01;
  endfunction
  function automatic int calc_width(int n);
    return n + 4;
  endfunction
endpackage
)";

  const std::string pkg_rt_body_edit = R"(
package math_pkg;
  typedef logic [7:0] byte_t;
  localparam int BASE = 4;
  function automatic byte_t compute(byte_t x);
    return (x ^ 8'h5a) + 8'h09;
  endfunction
  function automatic int calc_width(int n);
    return n + 4;
  endfunction
endpackage
)";

  const std::string pkg_iface_edit = R"(
package math_pkg;
  typedef logic [7:0] byte_t;
  localparam int BASE = 6;
  function automatic byte_t compute(byte_t x);
    return (x ^ 8'h5a) + 8'h09;
  endfunction
  function automatic int calc_width(int n);
    return n + 4;
  endfunction
endpackage
)";

  const std::string pkg_ce_body_edit = R"(
package math_pkg;
  typedef logic [7:0] byte_t;
  localparam int BASE = 6;
  function automatic byte_t compute(byte_t x);
    return (x ^ 8'h5a) + 8'h09;
  endfunction
  function automatic int calc_width(int n);
    return n + 8;
  endfunction
endpackage
)";

  const std::string block_rt_sv = R"(
module block_rt (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  import math_pkg::*;
  byte_t tmp = 8'h00;
  always_ff @(posedge clk) begin
    tmp <= compute(din);
  end
  assign dout = tmp;
endmodule
)";

  const std::string block_ce_sv = R"(
module block_ce (
  input  logic [15:0] din,
  output logic [15:0] dout
);
  localparam int W = math_pkg::calc_width(4);
  logic [W-1:0] sliced;
  assign sliced = din[W-1:0];
  assign dout = {{(16-W){1'b0}}, sliced};
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic        clk = 0;
  logic [7:0]  a_in = 8'h21;
  logic [7:0]  a_out;
  logic [15:0] ce_in = 16'habcd;
  logic [15:0] ce_out;

  block_rt u_rt(.clk(clk), .din(a_in), .dout(a_out));
  block_ce u_ce(.din(ce_in), .dout(ce_out));

  always #5 clk = ~clk;

  initial begin
    @(posedge clk);
    #1;
    $display("RT=%02h CE=%04h", a_out, ce_out);
    a_in = 8'h42;
    ce_in = 16'h1234;
    @(posedge clk);
    #1;
    $display("RT=%02h CE=%04h", a_out, ce_out);
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"math_pkg.sv", pkg_v1},
                         {"block_rt.sv", block_rt_sv},
                         {"block_ce.sv", block_ce_sv},
                         {"top.sv", top_sv}});

  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 2u);
  auto cold_mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out_v1;
  AssertDifferentialBitExact(cold_part.design, cold_mono.design, &out_v1);

  // Edit runtime-only function body: block_rt HITS CAS, block_ce (const-eval) MISSES,
  // and linked design executes the NEW compute() body!
  AnalyzeUnits(lib_dir, {{"math_pkg.sv", pkg_rt_body_edit}});
  auto rt_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_GE(rt_part.cache_stats.ir_partition_hits, 1u);
  EXPECT_EQ(rt_part.cache_stats.ir_partition_misses, 1u);
  auto rt_mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out_rt;
  AssertDifferentialBitExact(rt_part.design, rt_mono.design, &out_rt);
  EXPECT_NE(out_v1, out_rt);

  // Edit localparam BASE (interface change): BOTH block_rt and block_ce MISS CAS.
  AnalyzeUnits(lib_dir, {{"math_pkg.sv", pkg_iface_edit}});
  auto iface_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(iface_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(iface_part.cache_stats.ir_partition_misses, 2u);
  auto iface_mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(iface_part.design, iface_mono.design);

  // Edit const-eval function calc_width() body: block_ce soundly MISSES CAS (new width 12),
  // while block_rt still HITS CAS!
  AnalyzeUnits(lib_dir, {{"math_pkg.sv", pkg_ce_body_edit}});
  auto ce_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(ce_part.cache_stats.ir_partition_hits, 1u);
  EXPECT_EQ(ce_part.cache_stats.ir_partition_misses, 1u);
  auto ce_mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out_ce;
  AssertDifferentialBitExact(ce_part.design, ce_mono.design, &out_ce);
  EXPECT_NE(out_rt, out_ce);
}

// =============================================================================
// Scenario 5: MultiPartitionSharedInoutBus
// =============================================================================

TEST(SvppIrPartitionCacheTest, MultiPartitionSharedInoutBus) {
  ScopedTempDir tmp("shared_inout");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string drv_a_sv = R"(
module drv_a (
  input  logic       en,
  input  logic [7:0] val,
  inout  wor   [7:0] wor_bus,
  inout  wire  [7:0] tri_bus
);
  assign wor_bus = en ? (val & 8'h0f) : 8'h00;
  assign tri_bus = en ? val : 8'bz;
endmodule
)";

  const std::string drv_b_sv = R"(
module drv_b (
  input  logic       en,
  input  logic [7:0] val,
  inout  wor   [7:0] wor_bus,
  inout  wire  [7:0] tri_bus
);
  assign wor_bus = en ? (val & 8'hf0) : 8'h00;
  assign tri_bus = en ? (val ^ 8'hff) : 8'bz;
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic       en_a = 0, en_b = 0;
  logic [7:0] va = 8'h35, vb = 8'ha2;
  wor   [7:0] shared_wor;
  wire  [7:0] shared_tri;

  drv_a u_a(.en(en_a), .val(va), .wor_bus(shared_wor), .tri_bus(shared_tri));
  drv_b u_b(.en(en_b), .val(vb), .wor_bus(shared_wor), .tri_bus(shared_tri));

  initial begin
    #1; $display("S0 wor=%02h tri=%02h", shared_wor, shared_tri);
    en_a = 1; en_b = 0; #1; $display("S1 wor=%02h tri=%02h", shared_wor, shared_tri);
    en_a = 0; en_b = 1; #1; $display("S2 wor=%02h tri=%02h", shared_wor, shared_tri);
    en_a = 1; en_b = 1; #1; $display("S3 wor=%02h tri=%02h", shared_wor, shared_tri);
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"drv_a.sv", drv_a_sv}, {"drv_b.sv", drv_b_sv}, {"top.sv", top_sv}});

  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 2u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 2u);

  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 2u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_misses, 0u);

  auto mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(warm_part.design, mono.design);
}

// =============================================================================
// Scenario 6: UpwardXmrAndBindFallbackSoundness
// =============================================================================

TEST(SvppIrPartitionCacheTest, UpwardXmrAndBindFallbackSoundness) {
  ScopedTempDir tmp("xmr_bind_fallback");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string block_a_sv = R"(
module block_a (
  input  logic [7:0] din,
  output logic [7:0] dout
);
  assign dout = din + 8'h09;
endmodule
)";

  const std::string block_xmr_sv = R"(
module block_xmr (
  input  logic [7:0] din,
  output logic [7:0] dout
);
  assign dout = din ^ top.cfg_reg;
endmodule
)";

  const std::string block_bound_sv = R"(
module block_bound (
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] internal_val;
  assign internal_val = din + 8'h04;
  assign dout = internal_val ^ 8'h10;
endmodule
)";

  const std::string mon_chk_sv = R"(
module mon_chk (
  input logic [7:0] tap
);
  logic [7:0] latched;
  always_comb latched = tap ^ 8'h01;
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic [7:0] cfg_reg = 8'h55;
  logic [7:0] x = 8'h12;
  logic [7:0] ya, yx, yb;

  block_a     u_a(.din(x), .dout(ya));
  block_xmr   u_xmr(.din(x), .dout(yx));
  block_bound u_bound(.din(x), .dout(yb));

  bind top.u_bound mon_chk u_mon(.tap(internal_val));

  initial begin
    #1; $display("V0 ya=%02h yx=%02h yb=%02h mon=%02h", ya, yx, yb, top.u_bound.u_mon.latched);
    cfg_reg = 8'haa;
    x = 8'h34;
    #1; $display("V1 ya=%02h yx=%02h yb=%02h mon=%02h", ya, yx, yb, top.u_bound.u_mon.latched);
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"block_a.sv", block_a_sv},
                         {"block_xmr.sv", block_xmr_sv},
                         {"block_bound.sv", block_bound_sv},
                         {"mon_chk.sv", mon_chk_sv},
                         {"top.sv", top_sv}});

  // Cold fill: only pure block_a is cached; block_xmr & block_bound stay inline safely.
  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 1u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 1u);

  // Warm rebuild: block_a hits CAS while XMR + bind modules remain bit-exact!
  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 1u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_misses, 0u);

  auto mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(warm_part.design, mono.design);
}

// =============================================================================
// Scenario 7: ParallelDeterminismAndCorruptCasHealing
// =============================================================================

TEST(SvppIrPartitionCacheTest, ParallelDeterminismAndCorruptCasHealing) {
  ScopedTempDir tmp("par_det_heal");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_serial = tmp.dir / "cas_serial";
  const auto cas_par = tmp.dir / "cas_par";

  auto make_blk = [](const std::string& name, int k) {
    return "module " + name +
           " (input logic clk, input logic [7:0] d, output logic [7:0] q);\n"
           "  logic [7:0] r = 8'h" +
           std::to_string(k) +
           ";\n"
           "  always_ff @(posedge clk) r <= r + d + 8'd" +
           std::to_string(k) +
           ";\n"
           "  assign q = r ^ d;\n"
           "endmodule\n";
  };

  const std::string top_sv = R"(
module top;
  logic clk = 0;
  logic [7:0] d = 8'h07;
  logic [7:0] q0, q1, q2, q3, t0, t1, t2, t3;

  blk0 u0(.clk(clk), .d(d), .q(q0));
  blk1 u1(.clk(clk), .d(q0), .q(q1));
  blk2 u2(.clk(clk), .d(q1), .q(q2));
  blk3 u3(.clk(clk), .d(q2), .q(q3));
  tile u_t0(.clk(clk), .d(d + 8'd0), .q(t0));
  tile u_t1(.clk(clk), .d(d + 8'd1), .q(t1));
  tile u_t2(.clk(clk), .d(d + 8'd2), .q(t2));
  tile u_t3(.clk(clk), .d(d + 8'd3), .q(t3));

  always #5 clk = ~clk;
  initial begin
    for (int i = 0; i < 4; i++) begin
      @(posedge clk); #1;
      $display("C=%0d q=%02h_%02h_%02h_%02h t=%02h_%02h", i, q0, q1, q2, q3, t0, t3);
      d <= d + 8'h03;
    end
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"blk0.sv", make_blk("blk0", 1)},
                         {"blk1.sv", make_blk("blk1", 2)},
                         {"blk2.sv", make_blk("blk2", 3)},
                         {"blk3.sv", make_blk("blk3", 4)},
                         {"tile.sv", make_blk("tile", 5)},
                         {"top.sv", top_sv}});

  auto ser_snap = ElaborateWithMode(lib_dir, cas_serial, "top", true, 1u);
  auto par_snap = ElaborateWithMode(lib_dir, cas_par, "top", true, 4u);
  EXPECT_EQ(ser_snap.design_hash, par_snap.design_hash);

  auto ser_bytes = SerializeSimDesignToBuffer(ser_snap.design);
  auto par_bytes = SerializeSimDesignToBuffer(par_snap.design);
  ASSERT_TRUE(ser_bytes.has_value() && par_bytes.has_value());
  EXPECT_EQ(*ser_bytes, *par_bytes);

  auto mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(par_snap.design, mono.design);

  // Corrupt one `.fbs` manifest in `cas_par/ir_part` -> heals to 4 hits, 1 miss.
  std::filesystem::path fbs_victim;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(cas_par / "ir_part")) {
    if (entry.is_regular_file() && entry.path().extension() == ".fbs") {
      fbs_victim = entry.path();
      break;
    }
  }
  ASSERT_FALSE(fbs_victim.empty());
  WriteTextFile(fbs_victim, "CORRUPTED_FLATBUFFER_PAYLOAD");

  auto healed_fbs = ElaborateWithMode(lib_dir, cas_par, "top", true, 4u);
  EXPECT_EQ(healed_fbs.cache_stats.ir_partition_hits, 4u);
  EXPECT_EQ(healed_fbs.cache_stats.ir_partition_misses, 1u);
  AssertDifferentialBitExact(healed_fbs.design, mono.design);

  // Corrupt one `.zst` blob in `cas_par/ir_part_blob` -> heals cleanly on load!
  std::filesystem::path zst_victim;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(cas_par / "ir_part_blob")) {
    if (entry.is_regular_file() && entry.path().extension() == ".zst") {
      zst_victim = entry.path();
      break;
    }
  }
  ASSERT_FALSE(zst_victim.empty());
  WriteTextFile(zst_victim, "CORRUPTED_ZSTD_FRAME_BYTES");

  auto healed_zst = ElaborateWithMode(lib_dir, cas_par, "top", true, 4u);
  EXPECT_EQ(healed_zst.cache_stats.ir_partition_hits, 4u);
  EXPECT_EQ(healed_zst.cache_stats.ir_partition_misses, 1u);
  AssertDifferentialBitExact(healed_zst.design, mono.design);

  // Subsequent warm run hits all 5 healed partitions!
  auto after_heal = ElaborateWithMode(lib_dir, cas_par, "top", true, 4u);
  EXPECT_EQ(after_heal.cache_stats.ir_partition_hits, 5u);
  EXPECT_EQ(after_heal.cache_stats.ir_partition_misses, 0u);
}

// =============================================================================
// Scenario 8: CliElaboratePartitionJsonAndFlags
// =============================================================================

#ifdef SVPP_CLI_BIN_PATH
TEST(SvppIrPartitionCacheTest, CliElaboratePartitionJsonAndFlags) {
  ScopedTempDir tmp("cli_elab");
  const auto src_dir = tmp.dir / "src";
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";
  const auto snap_p = tmp.dir / "design.svppsnap";

  const auto ba_p = src_dir / "block_a.sv";
  const auto bb_p = src_dir / "block_b.sv";
  const auto top_p = src_dir / "top.sv";

  WriteTextFile(ba_p, R"(
module block_a (input logic [7:0] x, output logic [7:0] y);
  assign y = x + 8'h05;
endmodule
)");
  WriteTextFile(bb_p, R"(
module block_b (input logic [7:0] x, output logic [7:0] y);
  assign y = x ^ 8'h0a;
endmodule
)");
  WriteTextFile(top_p, R"(
module top;
  logic [7:0] a = 8'h10, ya, yb;
  block_a u_a(.x(a), .y(ya));
  block_b u_b(.x(ya), .y(yb));
  initial begin
    #1;
    $display("CLI_RES ya=%02h yb=%02h", ya, yb);
    $finish;
  end
endmodule
)");

  auto parse_json_u64 = [](const std::string& raw, const char* key) -> std::optional<uint64_t> {
    yyjson_doc* doc = yyjson_read(raw.data(), raw.size(), 0);
    if (doc == nullptr) return std::nullopt;
    yyjson_val* root = yyjson_doc_get_root(doc);
    yyjson_val* v = yyjson_obj_get(root, key);
    std::optional<uint64_t> out;
    if (v != nullptr && yyjson_is_uint(v)) out = yyjson_get_uint(v);
    yyjson_doc_free(doc);
    return out;
  };

  auto ana1 = RunCliCmd(tmp.dir, "ana1",
                        "analyze --lib-dir \"" + lib_dir.string() + "\" -sfcu \"" + ba_p.string() +
                            "\" \"" + bb_p.string() + "\" \"" + top_p.string() + "\"");
  ASSERT_EQ(ana1.exit_code, 0) << ana1.stderr_text;

  // Cold CLI elaborate with --jobs 4 --json.
  auto elab1 = RunCliCmd(tmp.dir, "elab1",
                         "elaborate --lib-dir \"" + lib_dir.string() + "\" --cache-dir \"" +
                             cas_dir.string() + "\" -sfcu --jobs 4 --json -top top -o \"" +
                             snap_p.string() + "\"");
  ASSERT_EQ(elab1.exit_code, 0) << elab1.stderr_text;
  EXPECT_EQ(parse_json_u64(elab1.stdout_text, "ir_partition_hits"), std::optional<uint64_t>(0u));
  EXPECT_EQ(parse_json_u64(elab1.stdout_text, "ir_partition_misses"), std::optional<uint64_t>(2u));
  EXPECT_EQ(parse_json_u64(elab1.stdout_text, "ir_partition_fallbacks"),
            std::optional<uint64_t>(0u));
  EXPECT_EQ(parse_json_u64(elab1.stdout_text, "ir_partition_mounted_instances"),
            std::optional<uint64_t>(2u));
  EXPECT_TRUE(parse_json_u64(elab1.stdout_text, "ir_partition_link_us").has_value());

  auto sim1 = RunCliCmd(tmp.dir, "sim1", "simulate \"" + snap_p.string() + "\"");
  ASSERT_EQ(sim1.exit_code, 0) << sim1.stderr_text;
  EXPECT_NE(sim1.stdout_text.find("CLI_RES ya=15 yb=1f"), std::string::npos);

  // Edit block_b, re-analyze, warm elaborate -> 1 hit, 1 miss.
  WriteTextFile(bb_p, R"(
module block_b (input logic [7:0] x, output logic [7:0] y);
  assign y = x + 8'h20;
endmodule
)");
  auto ana2 = RunCliCmd(tmp.dir, "ana2",
                        "analyze --lib-dir \"" + lib_dir.string() + "\" -sfcu \"" + bb_p.string() +
                            "\"");
  ASSERT_EQ(ana2.exit_code, 0) << ana2.stderr_text;

  auto elab2 = RunCliCmd(tmp.dir, "elab2",
                         "elaborate --lib-dir \"" + lib_dir.string() + "\" --cache-dir \"" +
                             cas_dir.string() + "\" -sfcu --jobs 4 --json -top top -o \"" +
                             snap_p.string() + "\"");
  ASSERT_EQ(elab2.exit_code, 0) << elab2.stderr_text;
  EXPECT_EQ(parse_json_u64(elab2.stdout_text, "ir_partition_hits"), std::optional<uint64_t>(1u));
  EXPECT_EQ(parse_json_u64(elab2.stdout_text, "ir_partition_misses"), std::optional<uint64_t>(1u));
  EXPECT_EQ(parse_json_u64(elab2.stdout_text, "ir_partition_mounted_instances"),
            std::optional<uint64_t>(2u));

  auto sim2 = RunCliCmd(tmp.dir, "sim2", "simulate \"" + snap_p.string() + "\"");
  ASSERT_EQ(sim2.exit_code, 0) << sim2.stderr_text;
  EXPECT_NE(sim2.stdout_text.find("CLI_RES ya=15 yb=35"), std::string::npos);

  // Disable via --no-ir-partitions -> 0 hits, 0 misses, identical simulation output.
  auto elab3 = RunCliCmd(tmp.dir, "elab3",
                         "elaborate --lib-dir \"" + lib_dir.string() + "\" --cache-dir \"" +
                             cas_dir.string() +
                             "\" -sfcu --no-ir-partitions --json -top top -o \"" +
                             snap_p.string() + "\"");
  ASSERT_EQ(elab3.exit_code, 0) << elab3.stderr_text;
  EXPECT_EQ(parse_json_u64(elab3.stdout_text, "ir_partition_hits"), std::optional<uint64_t>(0u));
  EXPECT_EQ(parse_json_u64(elab3.stdout_text, "ir_partition_misses"), std::optional<uint64_t>(0u));
  EXPECT_EQ(parse_json_u64(elab3.stdout_text, "ir_partition_mounted_instances"),
            std::optional<uint64_t>(0u));

  auto sim3 = RunCliCmd(tmp.dir, "sim3", "simulate \"" + snap_p.string() + "\"");
  ASSERT_EQ(sim3.exit_code, 0) << sim3.stderr_text;
  EXPECT_EQ(sim3.stdout_text, sim2.stdout_text);
}
#endif

// =============================================================================
// Scenario 9: UnitAndModuleLocalClassIsolation
// =============================================================================

TEST(SvppIrPartitionCacheTest, UnitAndModuleLocalClassIsolation) {
  ScopedTempDir tmp("unit_mod_cls_iso");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string mod_a_sv = R"(
class Helper;
  static int s_var = 10;
  static function int calc(int x);
    s_var = s_var + 1;
    return x + s_var;
  endfunction
endclass

module mod_a (
  input  logic [7:0] din,
  output logic [7:0] dout
);
  initial begin
    #1;
    dout = Helper::calc(int'(din));
  end
endmodule
)";

  const std::string mod_b_sv = R"(
class Helper;
  static int s_var = 100;
  static function int calc(int x);
    s_var = s_var + 5;
    return x + s_var;
  endfunction
endclass

module mod_b (
  input  logic [7:0] din,
  output logic [7:0] dout
);
  initial begin
    #1;
    dout = Helper::calc(int'(din));
  end
endmodule
)";

  const std::string tile_cls_sv = R"(
module tile_cls #(
  parameter int W = 8
) (
  input  logic [W-1:0] din,
  output logic [W-1:0] dout
);
  class Box;
    static logic [W-1:0] s_bias = W;
    logic [W-1:0] v;
    function new(logic [W-1:0] x);
      v = x + s_bias;
    endfunction
    function logic [W-1:0] get();
      return v;
    endfunction
  endclass

  initial begin
    Box b;
    #1;
    b = new(din);
    dout = b.get();
  end
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic [7:0]  ya, yb, y8;
  logic [15:0] y16;
  mod_a            u_a(.din(8'd3), .dout(ya));
  mod_b            u_b(.din(8'd3), .dout(yb));
  tile_cls #(.W(8))  u_8(.din(8'h10), .dout(y8));
  tile_cls #(.W(16)) u_16(.din(16'h0200), .dout(y16));
  initial begin
    #5;
    $display("CLS ya=%0d yb=%0d y8=%02h y16=%04h", ya, yb, y8, y16);
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"mod_a.sv", mod_a_sv},
                         {"mod_b.sv", mod_b_sv},
                         {"tile_cls.sv", tile_cls_sv},
                         {"top.sv", top_sv}});

  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 4u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_fallbacks, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 4u);

  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 4u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_misses, 0u);

  auto mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out;
  AssertDifferentialBitExact(warm_part.design, mono.design, &out);
  EXPECT_NE(out.find("CLS ya=14 yb=108 y8=18 y16=0210"), std::string::npos);
}

// =============================================================================
// Scenario 10: TransitiveChildBindAndCommaInstXmrSoundness
// =============================================================================

TEST(SvppIrPartitionCacheTest, TransitiveChildBindAndCommaInstXmrSoundness) {
  ScopedTempDir tmp("trans_bind_comma");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string leaf_sv = R"(
module leaf (
  input  logic [7:0] d,
  output logic [7:0] q
);
  logic [7:0] inner;
  assign inner = d + 8'h03;
  assign q = inner ^ 8'h05;
endmodule
)";

  const std::string mid_sv = R"(
module mid (
  input  logic [7:0] din,
  output logic [7:0] dout
);
  leaf u_leaf(.d(din), .q(dout));
endmodule
)";

  const std::string mon_leaf_sv = R"(
module mon_leaf (
  input logic [7:0] tap
);
  logic [7:0] obs;
  always_comb obs = tap + 8'h20;
endmodule
)";

  const std::string tile_comma_sv = R"(
module tile_comma (
  input  logic [7:0] d,
  output logic [7:0] q
);
  logic [7:0] secret;
  assign secret = d + 8'h11;
  assign q = secret ^ 8'h02;
endmodule
)";

  const std::string pure_ok_sv = R"(
module pure_ok (
  input  logic [7:0] d,
  output logic [7:0] q
);
  assign q = d + 8'h07;
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic [7:0] a = 8'h10, b = 8'h22;
  logic [7:0] ym, q0, q1, y_ok;

  mid u_mid(.din(a), .dout(ym));
  tile_comma u0(.d(a), .q(q0)), u1(.d(b), .q(q1));
  pure_ok u_ok(.d(a), .q(y_ok));

  bind leaf mon_leaf u_mon(.tap(inner));

  initial begin
    #1;
    $display("TBC ym=%02h mon=%02h q0=%02h q1=%02h sec=%02h ok=%02h",
             ym, top.u_mid.u_leaf.u_mon.obs, q0, q1, u1.secret, y_ok);
    a = 8'h31;
    b = 8'h44;
    #1;
    $display("TBC ym=%02h mon=%02h q0=%02h q1=%02h sec=%02h ok=%02h",
             ym, top.u_mid.u_leaf.u_mon.obs, q0, q1, u1.secret, y_ok);
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"leaf.sv", leaf_sv},
                         {"mid.sv", mid_sv},
                         {"mon_leaf.sv", mon_leaf_sv},
                         {"tile_comma.sv", tile_comma_sv},
                         {"pure_ok.sv", pure_ok_sv},
                         {"top.sv", top_sv}});

  // Only pure_ok is partitioned; mid/leaf (transitive bind) and tile_comma (comma inst XMR)
  // remain inline and bit-exact.
  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 1u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 1u);

  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 1u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_misses, 0u);

  auto mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(warm_part.design, mono.design);
}

// =============================================================================
// Scenario 11: CombinationalPkgFnEditInvalidatesSensitivity
// =============================================================================

TEST(SvppIrPartitionCacheTest, CombinationalPkgFnEditInvalidatesSensitivity) {
  ScopedTempDir tmp("comb_pkg_sens");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string pkg_v1 = R"(
package comb_pkg;
  logic [7:0] bias = 8'h00;
  function automatic logic [7:0] comb_fn(logic [7:0] x);
    return x + 8'h01;
  endfunction
endpackage
)";

  const std::string pkg_v2 = R"(
package comb_pkg;
  logic [7:0] bias = 8'h00;
  function automatic logic [7:0] comb_fn(logic [7:0] x);
    return x + bias;
  endfunction
endpackage
)";

  const std::string comb_blk_sv = R"(
module comb_blk (
  input  logic [7:0] a,
  output logic [7:0] y
);
  assign y = comb_pkg::comb_fn(a);
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic [7:0] a = 8'h10;
  logic [7:0] y;
  comb_blk u_blk(.a(a), .y(y));
  initial begin
    #1;
    $display("S0 y=%02h", y);
    comb_pkg::bias = 8'h25;
    #1;
    $display("S1 y=%02h", y);
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"comb_pkg.sv", pkg_v1}, {"comb_blk.sv", comb_blk_sv}, {"top.sv", top_sv}});

  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 1u);
  auto mono_v1 = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  AssertDifferentialBitExact(cold_part.design, mono_v1.design);

  // Edit comb_pkg::comb_fn to read comb_pkg::bias (interface hash unchanged, body changed):
  // comb_blk MUST invalidate CAS and re-evaluate when comb_pkg::bias changes!
  AnalyzeUnits(lib_dir, {{"comb_pkg.sv", pkg_v2}});
  auto v2_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(v2_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(v2_part.cache_stats.ir_partition_misses, 1u);

  auto mono_v2 = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out_v2;
  AssertDifferentialBitExact(v2_part.design, mono_v2.design, &out_v2);
  EXPECT_NE(out_v2.find("S1 y=35"), std::string::npos);
}

// =============================================================================
// Scenario 12: SignedNon32BitParameterSpecializationIsolation
// =============================================================================

TEST(SvppIrPartitionCacheTest, SignedNon32BitParameterSpecializationIsolation) {
  ScopedTempDir tmp("signed_param_spec");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string tile_sv = R"(
module signed_tile #(
  parameter P = 8'h00
) (
  input  logic [7:0]  a,
  output logic [15:0] y
);
  assign y = (P < 0) ? (16'h1000 + {8'h00, a}) : (16'h2000 + {8'h00, a});
endmodule
)";

  const std::string top_sv = R"(
module top;
  logic [7:0]  a = 8'h05;
  logic [15:0] ys, yu;

  signed_tile #(.P(8'shfd)) u_signed(.a(a), .y(ys));
  signed_tile #(.P(8'hfd))  u_unsigned(.a(a), .y(yu));

  initial begin
    #1;
    $display("SP ys=%04h yu=%04h", ys, yu);
    a = 8'h12;
    #1;
    $display("SP ys=%04h yu=%04h", ys, yu);
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"signed_tile.sv", tile_sv}, {"top.sv", top_sv}});

  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_hits, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_misses, 2u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_fallbacks, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 2u);

  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 2u);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_misses, 0u);

  auto mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out;
  AssertDifferentialBitExact(warm_part.design, mono.design, &out);
  EXPECT_NE(out.find("SP ys=1005 yu=2005"), std::string::npos);
  EXPECT_NE(out.find("SP ys=1012 yu=2012"), std::string::npos);
}

// =============================================================================
// Scenario 13: ParameterizedPkgAndUnitClassSpecializationIsolation
// =============================================================================

TEST(SvppIrPartitionCacheTest, ParameterizedPkgAndUnitClassSpecializationIsolation) {
  ScopedTempDir tmp("param_pkg_unit_cls");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";

  const std::string pkg_sv = R"(
package pbox_pkg;
  typedef logic [7:0] item_t;
  class PkgBox #(int W = 4);
    static int s_cnt = W;
    static function int bump(int delta);
      s_cnt = s_cnt + delta;
      return s_cnt;
    endfunction
  endclass
endpackage
)";

  // Both mod_a and mod_b share non-default `pbox_pkg::PkgBox#(16)` AND default `PkgBox#(4)`
  // (which `top` never instantiates, testing exact canonical package-key selection!) plus distinct
  // `$unit` parameterized classes `UnitBox#(8)` and `TypedBox#(pbox_pkg::item_t)`!
  const std::string mod_a_sv = R"(
class UnitBox #(int N = 4);
  static int tag = N + 100;
  static function int get(); return tag; endfunction
endclass
class TypedBox #(type T = logic);
  static int id = 11;
  static function int get(); return id; endfunction
endclass
module mod_a(input logic go, output logic [31:0] ya, output logic [31:0] da,
             output logic [31:0] ua, output logic [31:0] ta);
  import pbox_pkg::*;
  always @(posedge go) begin
    ya <= PkgBox#(16)::bump(1);
    da <= PkgBox#(4)::bump(2);
    ua <= UnitBox#(8)::get();
    ta <= TypedBox#(pbox_pkg::item_t)::get();
  end
endmodule
)";

  const std::string mod_b_sv = R"(
class UnitBox #(int N = 4);
  static int tag = N + 200;
  static function int get(); return tag; endfunction
endclass
class TypedBox #(type T = logic);
  static int id = 22;
  static function int get(); return id; endfunction
endclass
module mod_b(input logic go, output logic [31:0] yb, output logic [31:0] db,
             output logic [31:0] ub, output logic [31:0] tb);
  import pbox_pkg::*;
  always @(posedge go) begin
    yb <= PkgBox#(16)::bump(10);
    db <= PkgBox#(4)::bump(3);
    ub <= UnitBox#(8)::get();
    tb <= TypedBox#(pbox_pkg::item_t)::get();
  end
endmodule
)";

  const std::string top_sv = R"(
module top;
  import pbox_pkg::*;
  logic go_a = 0, go_b = 0;
  logic [31:0] ya, da, ua, ta, yb, db, ub, tb;
  mod_a u_a(.go(go_a), .ya(ya), .da(da), .ua(ua), .ta(ta));
  mod_b u_b(.go(go_b), .yb(yb), .db(db), .ub(ub), .tb(tb));
  initial begin
    #1 go_a = 1;
    #2 go_b = 1;
    #2;
    $display("PBOX ya=%0d yb=%0d top_s=%0d da=%0d db=%0d ua=%0d ub=%0d ta=%0d tb=%0d",
             ya, yb, PkgBox#(16)::s_cnt, da, db, ua, ub, ta, tb);
    $finish;
  end
endmodule
)";

  AnalyzeUnits(lib_dir, {{"pbox_pkg.sv", pkg_sv},
                         {"mod_a.sv", mod_a_sv},
                         {"mod_b.sv", mod_b_sv},
                         {"top.sv", top_sv}});

  auto cold_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_fallbacks, 0u);
  EXPECT_EQ(cold_part.cache_stats.ir_partition_mounted_instances, 2u);

  auto warm_part = ElaborateWithMode(lib_dir, cas_dir, "top", true);
  EXPECT_EQ(warm_part.cache_stats.ir_partition_hits, 2u);

  auto mono = ElaborateWithMode(lib_dir, std::nullopt, "top", false);
  std::string out;
  AssertDifferentialBitExact(warm_part.design, mono.design, &out);
  EXPECT_NE(out.find("PBOX ya=17 yb=27 top_s=27 da=6 db=9 ua=108 ub=208 ta=11 tb=22"),
            std::string::npos)
      << out;
}

}  // namespace
