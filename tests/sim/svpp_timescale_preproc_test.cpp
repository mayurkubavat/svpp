// =============================================================================
// tests/sim/svpp_timescale_preproc_test.cpp — Mixed Timescales, Timeunit,
// -mfcu/-sfcu Compilation Units, `resetall, and Preprocessor Macro Corners
// =============================================================================
// Verifies 16 golden-value scenarios (4 topics x 4 corner modes):
//   - Mixed `timescale delay rounding & cross-boundary $time/$stime/$realtime/$printtimescale
//   - IEEE §3.14.2 timeunit/timeprecision declarations & validation
//   - IEEE §3.12.1 -mfcu vs. -sfcu compilation-unit isolation & §22.3 `resetall
//   - IEEE §22.5.1 / §22.12 macro token pasting, stringification, defaults, empty actuals, `line
// =============================================================================

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

struct ScopedTempDir {
  std::filesystem::path path;
  explicit ScopedTempDir(const std::string& tag) {
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           ("svpp_ts_pp_" + tag + "_" + std::to_string(ticks));
    std::filesystem::create_directories(path);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  std::filesystem::path WriteFile(const std::string& rel, const std::string& content) const {
    const auto p = path / rel;
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
    return p;
  }
};

svpp::Result<svpp::sim::RunResult> CompileAndRunString(
    const std::string& src, const svpp::frontend::CompileOptions& copts = {},
    svpp::sim::RunOptions ropts = {}) {
  auto design = svpp::frontend::CompileString("timescale_preproc.sv", src, copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(ropts));
  return kernel.Run();
}

svpp::Result<svpp::sim::RunResult> CompileAndRunFiles(
    const std::vector<std::filesystem::path>& files,
    const svpp::frontend::CompileOptions& copts = {}, svpp::sim::RunOptions ropts = {}) {
  auto design = svpp::frontend::CompileFiles(files, copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(ropts));
  return kernel.Run();
}

#ifdef SVPP_CLI_BIN_PATH
struct CliResult {
  int exit_code = -1;
  std::string output;
};

CliResult RunSvppCli(const std::vector<std::string>& args, const std::filesystem::path& tmp_dir) {
  const auto out_file = tmp_dir / "cli_out.txt";
  std::ostringstream cmd;
  cmd << "\"" << SVPP_CLI_BIN_PATH << "\"";
  for (const auto& a : args) {
    cmd << " \"" << a << "\"";
  }
  cmd << " > \"" << out_file.string() << "\" 2>&1";
  const int raw = std::system(cmd.str().c_str());
  const int code = WIFEXITED(raw) ? WEXITSTATUS(raw) : -1;
  std::ifstream in(out_file);
  std::ostringstream ss;
  ss << in.rdbuf();
  return CliResult{.exit_code = code, .output = ss.str()};
}
#endif

// =============================================================================
// Topic 1: Mixed `timescale Delay Rounding & Cross-Boundary Time Queries (§22.7)
// =============================================================================

TEST(TimescalePreprocTest, MixedTimescaleRoundingBasicScalar) {
  constexpr const char* kSrc = R"sv(
    `timescale 1ns / 100ps
    module top;
      initial begin
        $printtimescale;
        #1.26;
        $display("A rt=%.3f t=%0d st=%0d", $realtime, $time, $stime);
        #1.24;
        $display("B rt=%.3f t=%0d st=%0d", $realtime, $time, $stime);
        #1.25;
        $display("C rt=%.3f t=%0d st=%0d", $realtime, $time, $stime);
        #1step;
        $display("D rt=%.3f t=%0d", $realtime, $time);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRunString(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // 1.26 -> 1.3ns, +1.24 (1.2ns) -> 2.5ns, +1.25 (1.3ns) -> 3.8ns, +1step (0.1ns) -> 3.9ns.
  EXPECT_EQ(res->end_time, 39u);
  EXPECT_EQ(res->stdout_text,
            "Time scale of (top) is 1ns / 100ps\n"
            "A rt=1.300 t=1 st=1\n"
            "B rt=2.500 t=3 st=3\n"
            "C rt=3.800 t=4 st=4\n"
            "D rt=3.900 t=4\n");
}

TEST(TimescalePreprocTest, MixedTimescaleRoundingMultiFileIpMix) {
  ScopedTempDir tmp("mixed_ts_multi");
  const auto f_a = tmp.WriteFile("mod_a.sv", R"sv(
    `timescale 1ns / 1ps
    module mod_a(output logic trig_a);
      initial begin
        trig_a = 1'b0;
        #1.25;
        trig_a = 1'b1;
        $display("A rt=%.3f t=%0d", $realtime, $time);
      end
    endmodule
  )sv");
  const auto f_b = tmp.WriteFile("mod_b.sv", R"sv(
    `timescale 100ps / 10ps
    module mod_b(input logic trig_a, output logic trig_b);
      initial trig_b = 1'b0;
      always @(posedge trig_a) begin
        $display("B_RX rt=%.2f t=%0d", $realtime, $time);
        #2.54;
        trig_b = 1'b1;
        $display("B_TX rt=%.2f t=%0d", $realtime, $time);
      end
    endmodule
  )sv");
  const auto f_c = tmp.WriteFile("mod_c.sv", R"sv(
    `timescale 10ns / 1ns
    module mod_c(input logic trig_b);
      always @(posedge trig_b) begin
        $display("C_RX rt=%.4f t=%0d", $realtime, $time);
        #0.56;
        $display("C_DONE rt=%.4f t=%0d", $realtime, $time);
        $finish;
      end
    endmodule
  )sv");
  const auto f_top = tmp.WriteFile("top.sv", R"sv(
    `timescale 1ns / 1ps
    module top;
      logic w_ab;
      logic w_bc;
      mod_a u_a(.trig_a(w_ab));
      mod_b u_b(.trig_a(w_ab), .trig_b(w_bc));
      mod_c u_c(.trig_b(w_bc));
      initial begin
        $printtimescale(u_a);
        $printtimescale(u_b);
        $printtimescale(u_c);
      end
    endmodule
  )sv");

  const auto res = CompileAndRunFiles({f_a, f_b, f_c, f_top});
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // Global precision = 1ps (from mod_a/top).
  // A drives at 1.25ns = 1250ps -> B sees 12.50 (100ps units), $time=13.
  // B delays #2.54 (100ps/10ps) -> rounds to 2.5 * 100ps = 250ps -> t = 1500ps.
  // B_TX: rt=15.00, t=15. C_RX (10ns/1ns): 1500ps / 10000ps = 0.1500, t=0.
  // C delays #0.56 (10ns/1ns) -> rounds to 0.6 * 10ns = 6ns = 6000ps -> t = 7500ps.
  // C_DONE: 7500ps / 10000ps = 0.7500, t=1.
  EXPECT_EQ(res->end_time, 7500u);
  EXPECT_EQ(res->stdout_text,
            "Time scale of (top.u_a) is 1ns / 1ps\n"
            "Time scale of (top.u_b) is 100ps / 10ps\n"
            "Time scale of (top.u_c) is 10ns / 1ns\n"
            "A rt=1.250 t=1\n"
            "B_RX rt=12.50 t=13\n"
            "B_TX rt=15.00 t=15\n"
            "C_RX rt=0.1500 t=0\n"
            "C_DONE rt=0.7500 t=1\n");
}

TEST(TimescalePreprocTest, MixedTimescaleRoundingFourStateEdge) {
  constexpr const char* kSrc = R"sv(
    `timescale 1ns / 100ps
    module drv(output logic [3:0] bus);
      initial begin
        bus = 4'bxxxx;
        #1.24 bus = 4'b10xz;
        #1.26 bus = 4'bzzzz;
        #0.50 bus = 4'b0101;
      end
    endmodule

    `timescale 100ps / 10ps
    module top;
      logic [3:0] bus;
      drv u_drv(.bus(bus));
      initial begin
        #11.5; // 1150ps: before drv's 1200ps update
        $display("T1 rt=%.1f bus=%b", $realtime, bus);
        #1.0;  // 1250ps: after drv's 1200ps update (4'b10xz)
        $display("T2 rt=%.1f bus=%b", $realtime, bus);
        #13.0; // 2550ps: after drv's 2500ps update (4'bzzzz)
        $display("T3 rt=%.1f bus=%b", $realtime, bus);
        #5.0;  // 3050ps: after drv's 3000ps update (4'b0101)
        $display("T4 rt=%.1f bus=%b", $realtime, bus);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRunString(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "T1 rt=11.5 bus=xxxx\n"
            "T2 rt=12.5 bus=10xz\n"
            "T3 rt=25.5 bus=zzzz\n"
            "T4 rt=30.5 bus=0101\n");
}

TEST(TimescalePreprocTest, MixedTimescaleRoundingBoundaryOverflowDiag) {
  // 1. Precision coarser than time unit must be rejected.
  const auto bad = svpp::frontend::CompileStringWithDiagnostics(
      "bad_ts.sv", "`timescale 1ps / 1ns\nmodule top; endmodule\n");
  EXPECT_FALSE(bad.Ok());

  // 2. Zero/negative real delays do not crash or underflow; 64-bit $time vs 32-bit $stime wrap.
  constexpr const char* kSrc = R"sv(
    `timescale 1ns / 1ns
    module top;
      real neg_d;
      initial begin
        neg_d = -2.5;
        #0;
        #(neg_d);
        #(64'd5000000000);
        $display("t=%0d st=%0d", $time, $stime);
        $finish;
      end
    endmodule
  )sv";
  const auto res = CompileAndRunString(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // 5,000,000,000 mod 2^32 = 705,032,704
  EXPECT_EQ(res->stdout_text, "t=5000000000 st=705032704\n");
}

// =============================================================================
// Topic 2: IEEE §3.14.2 `timeunit` & `timeprecision` Declarations
// =============================================================================

TEST(TimescalePreprocTest, TimeunitPrecisionBasicScalar) {
  constexpr const char* kSrc = R"sv(
    module sub_combined;
      timeunit 100ps / 1ps;
      initial begin
        #2.5;
        $display("SUB rt=%.3f t=%0d", $realtime, $time);
      end
    endmodule

    module top;
      timeunit 1ns;
      timeprecision 10ps;
      sub_combined u_sub();
      initial begin
        $printtimescale;
        $printtimescale(u_sub);
        #1.25;
        $display("TOP rt=%.3f t=%0d", $realtime, $time);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRunString(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // Global precision = 1ps (from sub_combined).
  // SUB runs at 2.5 * 100ps = 250ps -> rt=2.500, t=3.
  // TOP runs at 1.25 * 1ns = 1250ps -> rt=1.250, t=1.
  EXPECT_EQ(res->end_time, 1250u);
  EXPECT_EQ(res->stdout_text,
            "Time scale of (top) is 1ns / 10ps\n"
            "Time scale of (top.u_sub) is 100ps / 1ps\n"
            "SUB rt=2.500 t=3\n"
            "TOP rt=1.250 t=1\n");
}

TEST(TimescalePreprocTest, TimeunitPrecisionMultiFileIpMix) {
  ScopedTempDir tmp("timeunit_multi");
  const auto f_pkg = tmp.WriteFile("timing_pkg.sv", R"sv(
    package timing_pkg;
      timeunit 100ps / 10ps;
      task automatic wait_two_units();
        #2;
        $display("PKG rt=%.2f t=%0d", $realtime, $time);
      endtask
    endpackage
  )sv");
  const auto f_unit = tmp.WriteFile("unit_default.sv", R"sv(
    timeunit 10ns;
    timeprecision 1ns;

    module inherited_mod;
      initial begin
        #1;
        $display("INH rt=%.2f t=%0d", $realtime, $time);
      end
    endmodule

    module override_mod;
      timeunit 1ns / 1ps;
      initial begin
        $printtimescale;
        timing_pkg::wait_two_units();
        $display("OVR_AFTER_PKG rt=%.3f t=%0d", $realtime, $time);
        #15;
        $finish;
      end
    endmodule
  )sv");
  const auto f_top = tmp.WriteFile("top.sv", R"sv(
    module top;
      timeunit 1ns / 1ps;
      inherited_mod u_inh();
      override_mod u_ovr();
    endmodule
  )sv");

  const auto res = CompileAndRunFiles({f_pkg, f_unit, f_top});
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // timing_pkg::wait_two_units delays #2 in 100ps units = 200ps -> PKG rt=2.00 t=2.
  // Back in override_mod (1ns/1ps): 200ps = 0.200ns, t=0.
  // inherited_mod (10ns/1ns) delays #1 = 10ns = 10000ps -> INH rt=1.00 t=1.
  EXPECT_EQ(res->stdout_text,
            "Time scale of (top.u_ovr) is 1ns / 1ps\n"
            "PKG rt=2.00 t=2\n"
            "OVR_AFTER_PKG rt=0.200 t=0\n"
            "INH rt=1.00 t=1\n");
}

TEST(TimescalePreprocTest, TimeunitPrecisionFourStateEdge) {
  constexpr const char* kSrc = R"sv(
    interface bus_if;
      timeunit 100ps / 10ps;
      logic [7:0] data;
      initial begin
        data = 8'hZZ;
        #5;     // 500ps
        data = 8'h5X;
        #5;     // 1000ps
        data = 8'hA5;
      end
    endinterface

    module top;
      timeunit 1ns / 1ps;
      bus_if u_if();
      initial begin
        #250ps;
        $display("S0 rt=%.3f data=%h", $realtime, u_if.data);
        #500ps;
        $display("S1 rt=%.3f data=%h", $realtime, u_if.data);
        #500ps;
        $display("S2 rt=%.3f data=%h", $realtime, u_if.data);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRunString(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "S0 rt=0.250 data=zz\n"
            "S1 rt=0.750 data=5x\n"
            "S2 rt=1.250 data=a5\n");
}

TEST(TimescalePreprocTest, TimeunitPrecisionBoundaryOverflowDiag) {
  // Precision coarser than timeunit in separate declarations.
  const auto bad1 = svpp::frontend::CompileStringWithDiagnostics("bad_tu1.sv", R"sv(
    module top;
      timeunit 1ps;
      timeprecision 1ns;
    endmodule
  )sv");
  EXPECT_FALSE(bad1.Ok());

  // Precision coarser than timeunit in combined form.
  const auto bad2 = svpp::frontend::CompileStringWithDiagnostics("bad_tu2.sv", R"sv(
    module top;
      timeunit 1ns / 10ns;
    endmodule
  )sv");
  EXPECT_FALSE(bad2.Ok());

  // Conflicting duplicate timeunit in the same module.
  const auto bad3 = svpp::frontend::CompileStringWithDiagnostics("bad_tu3.sv", R"sv(
    module top;
      timeunit 1ns;
      timeunit 10ns;
    endmodule
  )sv");
  EXPECT_FALSE(bad3.Ok());
}

// =============================================================================
// Topic 3: `-mfcu` vs. `-sfcu` Compilation-Unit Isolation & `` `resetall ``
// =============================================================================

TEST(TimescalePreprocTest, MfcuSfcuResetallBasicScalar) {
  constexpr const char* kSrc = R"sv(
    `timescale 10ns / 1ns
    `default_nettype none
    module m_strict(input wire a, output wire y);
      assign y = a;
      initial begin
        $printtimescale;
        #1;
        $display("STRICT rt=%.1f t=%0d", $realtime, $time);
      end
    endmodule

    `resetall
    module top;
      logic drv = 1'b1;
      // Implicit wire `w_imp` is legal again after `resetall restores `default_nettype wire.
      m_strict u_s(.a(drv), .y(w_imp));
      initial begin
        $printtimescale;
        #2;
        $display("TOP rt=%.1f t=%0d imp=%0b", $realtime, $time, w_imp);
        #10;
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRunString(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // m_strict has 10ns/1ns; after `resetall, top defaults to 1ns/1ns.
  // top #2 = 2ns; m_strict #1 = 10ns.
  EXPECT_EQ(res->stdout_text,
            "Time scale of (top) is 1ns / 1ns\n"
            "Time scale of (top.u_s) is 10ns / 1ns\n"
            "TOP rt=2.0 t=2 imp=1\n"
            "STRICT rt=1.0 t=1\n");
}

TEST(TimescalePreprocTest, MfcuSfcuResetallMultiFileIpMix) {
  ScopedTempDir tmp("mfcu_sfcu_mix");

  // 1. MFCU shares $unit typedef, localparam, function, and macro across files.
  const auto mf_a = tmp.WriteFile("mfcu_a.sv", R"sv(
    `define SHARED_BIAS 7
    typedef logic [7:0] unit_byte_t;
    localparam int UNIT_BASE = 30;
    function automatic int unit_add(int v);
      return v + UNIT_BASE;
    endfunction
  )sv");
  const auto mf_b = tmp.WriteFile("mfcu_b.sv", R"sv(
    module top;
      unit_byte_t val;
      initial begin
        val = unit_add(`SHARED_BIAS);
        $display("MFCU val=%0d", val);
        $finish;
      end
    endmodule
  )sv");
  svpp::frontend::CompileOptions mfcu_opts;
  mfcu_opts.cu_mode = svpp::frontend::CompilationUnitMode::kMfcu;
  const auto mfcu_res = CompileAndRunFiles({mf_a, mf_b}, mfcu_opts);
  ASSERT_TRUE(mfcu_res.has_value()) << mfcu_res.error().Format();
  EXPECT_EQ(mfcu_res->stdout_text, "MFCU val=37\n");

  // 2. SFCU isolates colliding $unit params/macros per file while sharing `package`s!
  const auto sf_pkg = tmp.WriteFile("shared_pkg.sv", R"sv(
    package shared_pkg;
      localparam int COMMON_K = 100;
      typedef logic [15:0] common_word_t;
    endpackage
  )sv");
  const auto sf_a = tmp.WriteFile("sfcu_a.sv", R"sv(
    `define LOCAL_TAG "FILE_A"
    localparam int UNIT_ID = 11;
    typedef logic [7:0] local_t;
    module ip_a(output shared_pkg::common_word_t out_a);
      local_t raw;
      initial begin
        raw = UNIT_ID;
        out_a = shared_pkg::COMMON_K + raw;
        $display("A tag=%s id=%0d out=%0d", `LOCAL_TAG, UNIT_ID, out_a);
      end
    endmodule
  )sv");
  const auto sf_b = tmp.WriteFile("sfcu_b.sv", R"sv(
    `define LOCAL_TAG "FILE_B"
    localparam int UNIT_ID = 22;
    typedef logic [15:0] local_t;
    module top;
      import shared_pkg::*;
      common_word_t wa;
      local_t own;
      ip_a u_a(.out_a(wa));
      initial begin
        own = UNIT_ID;
        #1;
        $display("B tag=%s id=%0d wa=%0d own=%0d", `LOCAL_TAG, UNIT_ID, wa, own);
        $finish;
      end
    endmodule
  )sv");
  svpp::frontend::CompileOptions sfcu_opts;
  sfcu_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
  const auto sfcu_res = CompileAndRunFiles({sf_pkg, sf_a, sf_b}, sfcu_opts);
  ASSERT_TRUE(sfcu_res.has_value()) << sfcu_res.error().Format();
  EXPECT_EQ(sfcu_res->stdout_text,
            "A tag=FILE_A id=11 out=111\n"
            "B tag=FILE_B id=22 wa=111 own=22\n");

#ifdef SVPP_CLI_BIN_PATH
  const auto cli_sfcu =
      RunSvppCli({"-sfcu", sf_pkg.string(), sf_a.string(), sf_b.string()}, tmp.path);
  EXPECT_EQ(cli_sfcu.exit_code, 0) << cli_sfcu.output;
  EXPECT_NE(cli_sfcu.output.find("B tag=FILE_B id=22 wa=111 own=22"), std::string::npos)
      << cli_sfcu.output;
#endif
}

TEST(TimescalePreprocTest, MfcuSfcuResetallFourStateEdge) {
  ScopedTempDir tmp("sfcu_4state");
  // File A sets `timescale 10ns/1ns, then `resetall resets it before helper_mod.
  // File B has no timescale directive; under -sfcu it MUST stay at default 1ns/1ns!
  const auto fa = tmp.WriteFile("file_a.sv", R"sv(
    `timescale 10ns / 1ns
    module slow_src(output logic [3:0] q);
      initial begin
        q = 4'bxxxx;
        #1; // 10ns
        q = 4'b10xz;
      end
    endmodule
    `resetall
    module reset_probe;
      initial $printtimescale;
    endmodule
  )sv");
  const auto fb = tmp.WriteFile("file_b.sv", R"sv(
    module top;
      logic [3:0] q;
      slow_src u_src(.q(q));
      reset_probe u_rst();
      initial begin
        $printtimescale;
        #5;  // 5ns (before slow_src's 10ns edge)
        $display("PRE t=%0d q=%b", $time, q);
        #6;  // 11ns (after slow_src's 10ns edge)
        $display("POST t=%0d q=%b", $time, q);
        $finish;
      end
    endmodule
  )sv");

  svpp::frontend::CompileOptions sfcu_opts;
  sfcu_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
  const auto res = CompileAndRunFiles({fa, fb}, sfcu_opts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "Time scale of (top) is 1ns / 1ns\n"
            "Time scale of (top.u_rst) is 1ns / 1ns\n"
            "PRE t=5 q=xxxx\n"
            "POST t=11 q=10xz\n");
}

TEST(TimescalePreprocTest, MfcuSfcuResetallBoundaryOverflowDiag) {
  ScopedTempDir tmp("sfcu_diag");

  // 1. `resetall inside a module is illegal (IEEE §22.3).
  const auto bad_rst = svpp::frontend::CompileStringWithDiagnostics("bad_rst.sv", R"sv(
    module top;
      `resetall
    endmodule
  )sv");
  EXPECT_FALSE(bad_rst.Ok());

  // 2. Under -sfcu, File A's $unit typedef MUST NOT leak into File B.
  const auto f_td_a = tmp.WriteFile("td_a.sv", "typedef logic [7:0] secret_t;\n");
  const auto f_td_b = tmp.WriteFile("td_b.sv", "module top; secret_t x; endmodule\n");
  svpp::frontend::CompileOptions sfcu_opts;
  sfcu_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
  const auto bad_td = svpp::frontend::CompileFilesWithDiagnostics({f_td_a, f_td_b}, sfcu_opts);
  EXPECT_FALSE(bad_td.Ok());

  // 3. Under -sfcu, File A's $unit localparam MUST NOT leak into File B.
  const auto f_lp_a = tmp.WriteFile("lp_a.sv", "localparam int SECRET_P = 9;\n");
  const auto f_lp_b =
      tmp.WriteFile("lp_b.sv", "module top; initial $display(\"%0d\", SECRET_P); endmodule\n");
  const auto bad_lp = svpp::frontend::CompileFilesWithDiagnostics({f_lp_a, f_lp_b}, sfcu_opts);
  EXPECT_FALSE(bad_lp.Ok());

  // 4. Under -sfcu, File A's macro MUST NOT leak into File B.
  const auto f_mc_a = tmp.WriteFile("mc_a.sv", "`define SECRET_M 42\n");
  const auto f_mc_b =
      tmp.WriteFile("mc_b.sv", "module top; initial $display(\"%0d\", `SECRET_M); endmodule\n");
  const auto bad_mc = svpp::frontend::CompileFilesWithDiagnostics({f_mc_a, f_mc_b}, sfcu_opts);
  EXPECT_FALSE(bad_mc.Ok());

#ifdef SVPP_CLI_BIN_PATH
  const auto cli_bad = RunSvppCli({"-sfcu", f_mc_a.string(), f_mc_b.string()}, tmp.path);
  EXPECT_NE(cli_bad.exit_code, 0);
#endif
}

// =============================================================================
// Topic 4: Preprocessor Macro Corners (§22.5.1 / §22.12)
// =============================================================================

TEST(TimescalePreprocTest, MacroPasteStringifyBasicScalar) {
  constexpr const char* kSrc = R"sv(
    `define PASTE2(a, b) a``b
    `define PASTE3(a, b, c) a``_``b``_``c
    `define STR(x) `"x`"
    `define QUOTED(k, v) `"k=`\`"v`\`"`"
    `define PLAIN_VS_STR(p) $display("p=%s plain=%s", `"p`", "p")
    `define DEF_ADD(a=10, b=20, c=30) ((a) + (b) + (c))
    `define OPT_DISPLAY(a=5, b="DFLT", c) $display("OPT %0d %s %0d", a, b, c)

    module top;
      int `PASTE2(sig, _0) = 12;
      int `PASTE3(bus, rx, 1) = 34;
      initial begin
        $display("P=%0d,%0d", sig_0, bus_rx_1);
        $display("S=%s", `STR(alpha + beta));
        $display("Q=%s", `QUOTED(mode, fast));
        `PLAIN_VS_STR(token_val);
        $display("D=%0d,%0d,%0d,%0d",
                 `DEF_ADD(), `DEF_ADD(1), `DEF_ADD(, 2), `DEF_ADD(1, , 3));
        `OPT_DISPLAY(1, , 9);
        `OPT_DISPLAY(, "HI", 7);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRunString(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "P=12,34\n"
            "S=alpha + beta\n"
            "Q=mode=\"fast\"\n"
            "p=token_val plain=p\n"
            "D=60,51,42,24\n"
            "OPT 1 DFLT 9\n"
            "OPT 5 HI 7\n");
}

TEST(TimescalePreprocTest, MacroPasteStringifyMultiFileIpMix) {
  ScopedTempDir tmp("macro_multi");
  const auto inc_h = tmp.WriteFile("inc/ip_macros.svh", R"sv(
    `define DECL_REG(prefix, idx) logic [7:0] prefix``_``idx
    `define LOC_MSG(tag) $display("LOC %s %s:%0d", `"tag`", `__FILE__, `__LINE__)
  )sv");
  (void)inc_h;
  const auto f_defs = tmp.WriteFile("defs.sv", R"sv(
    `include "ip_macros.svh"
    `define CROSS_FILE_VAL 8'h5A
  )sv");
  const auto f_top = tmp.WriteFile("top.sv", R"sv(
    `line 300 "virtual_gen.sv" 0
    module top;
      `DECL_REG(lane, 2);
      initial begin
        lane_2 = `CROSS_FILE_VAL;
        $display("F=%s L=%0d V=%0h", `__FILE__, `__LINE__, lane_2);
        `LOC_MSG(probe);
        $finish;
      end
    endmodule
  )sv");

  svpp::frontend::CompileOptions opts;
  opts.include_dirs.push_back(tmp.path / "inc");
  opts.cu_mode = svpp::frontend::CompilationUnitMode::kMfcu;
  const auto res = CompileAndRunFiles({f_defs, f_top}, opts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // Line 300: module top;
  // Line 301: `DECL_REG(lane, 2);
  // Line 302: initial begin
  // Line 303: lane_2 = `CROSS_FILE_VAL;
  // Line 304: $display(... `__LINE__ ...);
  // Line 305: `LOC_MSG(probe);
  EXPECT_EQ(res->stdout_text,
            "F=virtual_gen.sv L=304 V=5a\n"
            "LOC probe virtual_gen.sv:305\n");
}

TEST(TimescalePreprocTest, MacroPasteStringifyFourStateEdge) {
  constexpr const char* kSrc = R"sv(
    `define LIT4(w, base, digits=xx) w``'``base``digits
    `define CHECK4(name, val, exp) \
      $display("%s=%b eq=%0d", `"name`", val, (val === exp))

    module top;
      logic [7:0] v_x = `LIT4(8, h, );
      logic [7:0] v_z = `LIT4(8, h, z5);
      logic [3:0] v_b = `LIT4(4, b, 1x0z);
      initial begin
        `CHECK4(v_x, v_x, 8'hxx);
        `CHECK4(v_z, v_z, 8'hz5);
        `CHECK4(v_b, v_b, 4'b1x0z);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRunString(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "v_x=xxxxxxxx eq=1\n"
            "v_z=zzzz0101 eq=1\n"
            "v_b=1x0z eq=1\n");
}

TEST(TimescalePreprocTest, MacroPasteStringifyBoundaryOverflowDiag) {
  // 1. Invalid `line directive syntax (bad level 9).
  const auto bad_line = svpp::frontend::CompileStringWithDiagnostics(
      "bad_line.sv", "`line 10 \"v.sv\" 9\nmodule top; endmodule\n");
  EXPECT_FALSE(bad_line.Ok());

  // 2. Too many actual arguments to function-like macro.
  const auto bad_args = svpp::frontend::CompileStringWithDiagnostics(
      "bad_args.sv", "`define M(a, b) ((a)+(b))\nmodule top; int x = `M(1, 2, 3); endmodule\n");
  EXPECT_FALSE(bad_args.Ok());

  // 3. Use of undefined macro after `undef.
  const auto bad_undef = svpp::frontend::CompileStringWithDiagnostics(
      "bad_undef.sv", "`define K 1\n`undef K\nmodule top; int x = `K; endmodule\n");
  EXPECT_FALSE(bad_undef.Ok());

  // 4. Recursive macro expansion rejected cleanly.
  const auto bad_rec = svpp::frontend::CompileStringWithDiagnostics(
      "bad_rec.sv", "`define A `B\n`define B `A\nmodule top; int x = `A; endmodule\n");
  EXPECT_FALSE(bad_rec.Ok());
}

TEST(TimescalePreprocTest, TimescaleDefaultVsUnconditionalOverride) {
  ScopedTempDir tmp("ts_default_vs_override");
  const auto fa = tmp.WriteFile("mod_a.sv", R"sv(
    `timescale 1ns/1ps
    module mod_a;
      initial begin
        #1;
        $display("A_T=%0t", $realtime);
      end
    endmodule
  )sv");
  const auto fb = tmp.WriteFile("mod_b.sv", R"sv(
    module top;
      mod_a u_a();
      initial begin
        #1;
        $display("B_T=%0t", $realtime);
        #2;
        $finish;
      end
    endmodule
  )sv");

  // 1. Default timescale (`timescale_override = 10ns/10ns`): mod_a retains explicit 1ns/1ps while
  //    top (no directive) receives 10ns/10ns, and global precision is 1ps (-12).
  svpp::frontend::CompileOptions def_opts;
  def_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
  def_opts.timescale_override = svpp::ir::TimescaleInfo{.unit_exp = -8, .precision_exp = -8};
  auto def_comp = svpp::frontend::CompileFilesWithDiagnostics({fa, fb}, def_opts);
  ASSERT_TRUE(def_comp.Ok() && def_comp.design.has_value());
  EXPECT_EQ(def_comp.design->timescale.precision_exp, -12);
  bool saw_top = false;
  bool saw_a = false;
  for (const auto& sc : def_comp.design->scopes) {
    if (sc.full_path == "top") {
      saw_top = true;
      EXPECT_EQ(sc.timescale.unit_exp, -8);
      EXPECT_EQ(sc.timescale.precision_exp, -8);
    } else if (sc.full_path == "top.u_a") {
      saw_a = true;
      EXPECT_EQ(sc.timescale.unit_exp, -9);
      EXPECT_EQ(sc.timescale.precision_exp, -12);
    }
  }
  EXPECT_TRUE(saw_top);
  EXPECT_TRUE(saw_a);

  // 2. Unconditional override (`override_timescale = 100ns/10ns`): overrides BOTH mod_a and top
  //    uniformly and computes design.timescale directly from it.
  svpp::frontend::CompileOptions ov_opts;
  ov_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
  ov_opts.override_timescale = svpp::ir::TimescaleInfo{.unit_exp = -7, .precision_exp = -8};
  auto ov_comp = svpp::frontend::CompileFilesWithDiagnostics({fa, fb}, ov_opts);
  ASSERT_TRUE(ov_comp.Ok() && ov_comp.design.has_value());
  EXPECT_EQ(ov_comp.design->timescale.unit_exp, -7);
  EXPECT_EQ(ov_comp.design->timescale.precision_exp, -8);
  for (const auto& sc : ov_comp.design->scopes) {
    EXPECT_EQ(sc.timescale.unit_exp, -7) << sc.full_path;
    EXPECT_EQ(sc.timescale.precision_exp, -8) << sc.full_path;
  }
}

TEST(TimescalePreprocTest, SfcuUnitPackageOrderAndExhaustiveUnitRewriter) {
  ScopedTempDir tmp("sfcu_unit_pkg_rewrite");
  // File 0: `$unit` items referenced by a user package declared in the SAME file.
  const auto f0 = tmp.WriteFile("u0_pkg.sv", R"sv(
    localparam int UNIT_K = 11;
    typedef logic [7:0] u_byte_t;
    package p_from_unit;
      localparam int PKG_VAL = $unit::UNIT_K + 1;
      function automatic u_byte_t bump(u_byte_t x);
        return x + u_byte_t'($unit::UNIT_K);
      endfunction
    endpackage
  )sv");
  // File 1: its own isolated `$unit` with the same symbol names, referenced across
  // ModuleInstDecl params/ports, generate if/for/case, class, covergroup, case, foreach, assert.
  const auto f1 = tmp.WriteFile("u1_top.sv", R"sv(
    localparam int UNIT_K = 29;
    localparam int GAIN = 3;

    module sub #(parameter int P = 0) (input int din, output int dout);
      assign dout = P + din;
    endmodule

    module top;
      import p_from_unit::*;
      logic clk = 0;
      always #5 clk = ~clk;

      int inst_out;
      int gen_out;
      int case_out = 0;
      int fe_sum = 0;
      int arr[2];

      class unit_box;
        int val;
        function new();
          val = $unit::UNIT_K;
        endfunction
      endclass

      covergroup unit_cg;
        cp: coverpoint inst_out {
          bins target = {$unit::UNIT_K + $unit::GAIN};
        }
      endgroup

      if ($unit::UNIT_K == 29) begin : g_if
        sub #(.P($unit::UNIT_K)) u_s(.din($unit::GAIN), .dout(inst_out));
      end

      case ($unit::GAIN)
        3: begin : g_case
          for (genvar gi = 0; gi < 1; gi = gi + 1) begin : g_for
            sub #(.P($unit::UNIT_K + gi)) u_g(.din($unit::GAIN + 1), .dout(gen_out));
          end
        end
        default: begin : g_def
          assign gen_out = -1;
        end
      endcase

      assert property (@(posedge clk) inst_out == ($unit::UNIT_K + $unit::GAIN));

      initial begin
        automatic unit_box b = new();
        arr[0] = 1;
        arr[1] = 2;
        #1;
        case (inst_out)
          $unit::UNIT_K + $unit::GAIN: case_out = $unit::UNIT_K;
          default: case_out = -1;
        endcase
        foreach (arr[idx]) begin
          fe_sum = fe_sum + arr[idx] + $unit::GAIN;
        end
        assert (b.val == $unit::UNIT_K);
        #6;
        $display("SFCU pkg=%0d bump=%0d inst=%0d gen=%0d cls=%0d case=%0d fe=%0d",
                 PKG_VAL, bump(8'd5), inst_out, gen_out, b.val, case_out, fe_sum);
        $finish;
      end
    endmodule
  )sv");

  svpp::frontend::CompileOptions opts;
  opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
  opts.features.enable_coverage = true;
  auto comp = svpp::frontend::CompileFilesWithDiagnostics({f0, f1}, opts);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << comp.diagnostics.FirstError().Format();
  EXPECT_EQ(comp.design->covergroups.size(), 1u);
  svpp::sim::Kernel kernel(*comp.design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->stdout_text, "SFCU pkg=12 bump=16 inst=32 gen=33 cls=29 case=29 fe=9\n");
}

}  // namespace
