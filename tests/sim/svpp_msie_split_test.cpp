// =============================================================================
// svpp_msie_split_test.cpp — MSIE-Lite Split Primary + Overlay Differential
//                            Oracle & End-to-End CLI Tests
// =============================================================================

#include <gtest/gtest.h>
#include <yyjson.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/frontend/msie_split.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/ir/relocate.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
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
          ("svpp_msie_" + std::string(tag) + "_" + std::to_string(id));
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

struct SplitLinkOutcome {
  SimDesign design;
  LinkSplitResult telemetry;
  PrimarySnapshotMetadata meta;
  SimDesign primary_design;
};

SplitLinkOutcome BuildSplitPrimaryAndOverlay(
    const std::filesystem::path& work_dir,
    const std::vector<std::pair<std::string, std::string>>& dut_buffers,
    const std::vector<std::pair<std::string, std::string>>& tb_buffers,
    const std::string& primary_top, const std::string& tb_top, const HrefManifest& href = {},
    CompilationUnitMode cu_mode = CompilationUnitMode::kSfcu) {
  const auto lib_dir = work_dir / "libs";
  const auto cas_dir = work_dir / "cas";

  AnalyzeOptions dut_aopts{.work_library = "dut_lib", .lib_root_dir = lib_dir};
  dut_aopts.compile_opts.cu_mode = cu_mode;
  auto dut_ana = AnalyzeBuffersToLibrary(dut_buffers, dut_aopts);
  EXPECT_TRUE(dut_ana.has_value()) << (dut_ana.has_value() ? "" : dut_ana.error().Format());

  AnalyzeOptions tb_aopts{.work_library = "tb_lib", .lib_root_dir = lib_dir};
  tb_aopts.compile_opts.cu_mode = cu_mode;
  auto tb_ana = AnalyzeBuffersToLibrary(tb_buffers, tb_aopts);
  EXPECT_TRUE(tb_ana.has_value()) << (tb_ana.has_value() ? "" : tb_ana.error().Format());

  // Step 1: Primary DUT elaboration with optional HREF manifest.
  ElaborateSnapshotOptions prim_eopts;
  prim_eopts.lib_root_dir = lib_dir;
  prim_eopts.library_search_order = {"dut_lib"};
  prim_eopts.top_module = primary_top;
  prim_eopts.top_modules = {primary_top};
  prim_eopts.compile_opts.cu_mode = cu_mode;
  if (!href.Empty()) {
    prim_eopts.compile_opts.href_manifest = href;
  }
  auto prim_snap = ElaborateFromLibraries(prim_eopts);
  if (!prim_snap.has_value()) {
    ADD_FAILURE() << prim_snap.error().Format();
    return {};
  }

  // Step 2: Persist Primary metadata & compressed IR blob in CasStore and reload.
  auto meta_res = ExtractPrimarySnapshotMetadata(prim_snap->design, href);
  if (!meta_res.has_value()) {
    ADD_FAILURE() << meta_res.error().Format();
    return {};
  }
  PrimarySnapshotMetadata meta = std::move(*meta_res);

  auto ir_buf = SerializeSimDesignToBuffer(prim_snap->design);
  if (!ir_buf.has_value()) {
    ADD_FAILURE() << ir_buf.error().Format();
    return {};
  }
  const Blake3Digest ir_key = Blake3Stream::HashBytes(*ir_buf);
  meta.ir_blob_key_hex = ir_key.ToHex();
  meta.ir_schema_version = kIrCacheSchemaVersion;
  meta.ir_layout_fingerprint = kIrCacheLayoutFingerprint;
  const Blake3Digest prim_key = Blake3Stream::HashBytes(meta.top_module + ":" + meta.ir_blob_key_hex);
  meta.primary_key_hex = prim_key.ToHex();

  CasStore cas(cas_dir);
  EXPECT_TRUE(cas.PutPrimarySnapshotIrBlob(ir_key, *ir_buf).has_value());
  EXPECT_TRUE(cas.PutPrimarySnapshotManifest(prim_key, EncodePrimarySnapshotManifest(meta)).has_value());

  auto loaded_manifest = cas.LoadPrimarySnapshotManifest(prim_key);
  if (!loaded_manifest.has_value() || !loaded_manifest->has_value()) {
    ADD_FAILURE() << "failed loading primary snapshot manifest";
    return {};
  }
  PrimarySnapshotMetadata decoded_meta = DecodePrimarySnapshotManifest(*(*loaded_manifest)->Root());
  auto loaded_ir_bytes = cas.LoadPrimarySnapshotIrBlob(ir_key);
  if (!loaded_ir_bytes.has_value() || !loaded_ir_bytes->has_value()) {
    ADD_FAILURE() << "failed loading primary snapshot IR blob";
    return {};
  }
  auto loaded_primary = DeserializeSimDesignFromBuffer(**loaded_ir_bytes);
  if (!loaded_primary.has_value()) {
    ADD_FAILURE() << loaded_primary.error().Format();
    return {};
  }

  // Step 3: Secondary TB overlay elaboration against ONLY tb_lib + blackbox stub.
  ElaborateSnapshotOptions sec_eopts;
  sec_eopts.lib_root_dir = lib_dir;
  sec_eopts.library_search_order = {"tb_lib"};
  sec_eopts.top_module = tb_top;
  sec_eopts.top_modules = {tb_top};
  sec_eopts.compile_opts.cu_mode = cu_mode;
  sec_eopts.unit_stub_overrides[decoded_meta.top_module] =
      GeneratePrimaryBlackboxStub(decoded_meta);
  auto sec_snap = ElaborateFromLibraries(sec_eopts);
  if (!sec_snap.has_value()) {
    ADD_FAILURE() << sec_snap.error().Format();
    return {};
  }

  // Step 4: Link Primary + TB Overlay.
  LinkSplitOptions link_opts;
  link_opts.primary_top_module = decoded_meta.top_module;
  auto linked = LinkPrimaryAndOverlay(*loaded_primary, std::move(sec_snap->design), link_opts);
  if (!linked.has_value()) {
    ADD_FAILURE() << linked.error().Format();
    return {};
  }

  SplitLinkOutcome out;
  out.design = std::move(linked->design);
  out.telemetry.mounted_instances = linked->mounted_instances;
  out.telemetry.remapped_signals = linked->remapped_signals;
  out.telemetry.merged_inout_nets = linked->merged_inout_nets;
  out.telemetry.deduped_pkg_syms = linked->deduped_pkg_syms;
  out.meta = std::move(decoded_meta);
  out.primary_design = std::move(*loaded_primary);
  return out;
}

CompileResult CompileMonoBuffers(
    const std::filesystem::path& work_dir,
    const std::vector<std::pair<std::string, std::string>>& buffers,
    const CompileOptions& opts) {
  std::vector<std::filesystem::path> paths;
  paths.reserve(buffers.size());
  for (const auto& [name, text] : buffers) {
    const auto p = work_dir / "mono_src" / name;
    WriteTextFile(p, text);
    paths.push_back(p);
  }
  return CompileFilesWithDiagnostics(paths, opts);
}

void ExpectSignalsMatchByPath(const SimDesign& split_d, const Kernel& split_k,
                              const SimDesign& mono_d, const Kernel& mono_k,
                              const std::vector<std::string>& paths) {
  for (const std::string& p : paths) {
    const auto s_id = split_d.FindSignal(p);
    const auto m_id = mono_d.FindSignal(p);
    ASSERT_TRUE(s_id.has_value()) << "split design missing signal: " << p;
    ASSERT_TRUE(m_id.has_value()) << "monolithic design missing signal: " << p;
    const auto s_val = split_k.State().ReadEffective(*s_id);
    const auto m_val = mono_k.State().ReadEffective(*m_id);
    ASSERT_TRUE(s_val.has_value() && m_val.has_value()) << p;
    EXPECT_EQ(*s_val, *m_val) << "end-state mismatch on signal " << p;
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
// Test 1: Ports (input/output/inout wire & wor multi-driver, ref) + 2 instances
// =============================================================================

TEST(SvppMsieSplitTest, DifferentialPortsInoutRefAndMultiInstance) {
  ScopedTempDir tmp("ports_multi");

  const std::string dut_sv = R"(
module multi_dut (
  input  logic       clk,
  input  logic       rst_n,
  input  logic [7:0] din,
  output logic [7:0] dout,
  inout  wire  [7:0] tri_bus,
  inout  wor   [7:0] wor_bus,
  ref    logic [7:0] shared_var
);
  logic [7:0] acc;
  logic       drv_en;
  logic [7:0] drv_val;

  assign tri_bus = drv_en ? drv_val : 8'bz;
  assign wor_bus = acc & 8'h0f;

  always @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      acc <= 8'h00;
      drv_en <= 1'b0;
      drv_val <= 8'h00;
    end else begin
      acc <= acc + din + shared_var;
      drv_en <= din[0];
      drv_val <= acc ^ 8'h5a;
      if (din[1]) begin
        shared_var <= shared_var + 8'h03;
      end
    end
  end

  assign dout = acc ^ tri_bus ^ wor_bus;
endmodule
)";

  const std::string tb_sv = R"(
module tb;
  logic       clk = 0;
  logic       rst_n = 0;
  logic [7:0] din0 = 8'h01, din1 = 8'h04;
  logic [7:0] dout0, dout1;
  wire  [7:0] tri_bus0, tri_bus1;
  wor   [7:0] wor_bus0, wor_bus1;
  logic [7:0] tb_drv0 = 8'ha0, tb_drv1 = 8'h0b;
  logic       tb_en0 = 1'b1, tb_en1 = 1'b0;
  logic [7:0] ref_var0 = 8'h10, ref_var1 = 8'h20;

  assign tri_bus0 = tb_en0 ? tb_drv0 : 8'bz;
  assign tri_bus1 = tb_en1 ? tb_drv1 : 8'bz;
  assign wor_bus0 = 8'h30;
  assign wor_bus1 = 8'hc0;

  multi_dut u_dut0(
    .clk(clk), .rst_n(rst_n), .din(din0), .dout(dout0),
    .tri_bus(tri_bus0), .wor_bus(wor_bus0), .shared_var(ref_var0)
  );
  multi_dut u_dut1(
    .clk(clk), .rst_n(rst_n), .din(din1), .dout(dout1),
    .tri_bus(tri_bus1), .wor_bus(wor_bus1), .shared_var(ref_var1)
  );

  always #5 clk = ~clk;

  initial begin
    #12 rst_n = 1'b1;
    for (int cyc = 0; cyc < 8; cyc++) begin
      @(posedge clk);
      #1;
      $display("CYC=%0d d0=%02h d1=%02h tb0=%02h tb1=%02h wb0=%02h wb1=%02h rv0=%02h rv1=%02h",
               cyc, dout0, dout1, tri_bus0, tri_bus1, wor_bus0, wor_bus1, ref_var0, ref_var1);
      din0 <= din0 + 8'h03;
      din1 <= din1 + 8'h05;
      tb_en0 <= ~tb_en0;
      tb_en1 <= ~tb_en1;
      if (cyc == 3) begin
        ref_var0 <= 8'h44;
        ref_var1 <= 8'h77;
      end
    end
    $finish;
  end
endmodule
)";

  auto split = BuildSplitPrimaryAndOverlay(tmp.dir, {{"multi_dut.sv", dut_sv}}, {{"tb.sv", tb_sv}},
                                           "multi_dut", "tb");
  EXPECT_EQ(split.telemetry.mounted_instances, 2u);
  EXPECT_GE(split.telemetry.merged_inout_nets, 2u);

  CompileOptions mono_opts;
  mono_opts.top_module = "tb";
  mono_opts.cu_mode = CompilationUnitMode::kSfcu;
  auto mono_res = CompileMonoBuffers(tmp.dir, {{"multi_dut.sv", dut_sv}, {"tb.sv", tb_sv}},
                                     mono_opts);
  ASSERT_TRUE(mono_res.design.has_value()) << mono_res.diagnostics.FirstError().Format();
  mono_res.design->RebuildPathIndices();

  Kernel k_split(split.design);
  auto r_split = k_split.Run();
  ASSERT_TRUE(r_split.has_value()) << r_split.error().Format();

  Kernel k_mono(*mono_res.design);
  auto r_mono = k_mono.Run();
  ASSERT_TRUE(r_mono.has_value()) << r_mono.error().Format();

  EXPECT_EQ(r_split->stdout_text, r_mono->stdout_text);
  EXPECT_NE(r_split->stdout_text.find("CYC=7"), std::string::npos);

  ExpectSignalsMatchByPath(split.design, k_split, *mono_res.design, k_mono,
                           {"tb.dout0", "tb.dout1", "tb.tri_bus0", "tb.tri_bus1", "tb.wor_bus0",
                            "tb.wor_bus1", "tb.ref_var0", "tb.ref_var1", "tb.u_dut0.acc",
                            "tb.u_dut1.acc"});
  // Confirm the two mounted instances maintained completely independent internal state.
  const auto acc0 = split.design.FindSignal("tb.u_dut0.acc");
  const auto acc1 = split.design.FindSignal("tb.u_dut1.acc");
  ASSERT_TRUE(acc0.has_value() && acc1.has_value());
  EXPECT_NE(k_split.State().ReadEffective(*acc0).value(),
            k_split.State().ReadEffective(*acc1).value());
}

// =============================================================================
// Test 2: HREF XMR read/write, fixed array, force/release, bind & port-collapse
// =============================================================================

TEST(SvppMsieSplitTest, DifferentialHrefXmrForceReleaseAndBind) {
  ScopedTempDir tmp("href_xmr_bind");

  const std::string dut_sv = R"(
module sub_stage (
  input  logic [7:0] sub_in,
  output logic [7:0] sub_out
);
  assign sub_out = sub_in ^ 8'h3c;
endmodule

module href_dut (
  input  logic       clk,
  input  logic [7:0] x_in,
  output logic [7:0] y_out
);
  logic [7:0] secret_acc = 8'h11;
  logic [7:0] reg_file [0:3];
  logic [7:0] exp_out;
  logic [7:0] hid_out;

  initial begin
    reg_file[0] = 8'h10;
    reg_file[1] = 8'h20;
    reg_file[2] = 8'h30;
    reg_file[3] = 8'h40;
  end

  sub_stage u_sub_exp (.sub_in(secret_acc), .sub_out(exp_out));
  sub_stage u_sub_hidden (.sub_in(x_in), .sub_out(hid_out));

  always @(posedge clk) begin
    secret_acc <= secret_acc + x_in;
    reg_file[1] <= reg_file[1] + 8'h05;
  end

  assign y_out = exp_out + hid_out + reg_file[2];
endmodule
)";

  const std::string tb_sv = R"(
module sub_monitor (
  input logic [7:0] obs
);
  always @(obs) begin
    if (^obs !== 1'bx) begin
      $display("BIND_MON obs=%02h", obs);
    end
  end
endmodule

module tb;
  logic       clk = 0;
  logic [7:0] x_in = 8'h02;
  logic [7:0] y_out;

  href_dut u_dut(.clk(clk), .x_in(x_in), .y_out(y_out));
  bind tb.u_dut.u_sub_exp sub_monitor u_mon(.obs(sub_out));

  always #5 clk = ~clk;

  initial begin
    #1;
    $display("INIT acc=%02h rf2=%02h y=%02h", u_dut.secret_acc, u_dut.reg_file[2], y_out);
    @(posedge clk);
    #1;
    $display("STEP1 acc=%02h rf1=%02h y=%02h", u_dut.secret_acc, u_dut.reg_file[1], y_out);
    u_dut.reg_file[2] = 8'h55;
    u_dut.secret_acc = 8'h80;
    #1;
    $display("XMR_WR acc=%02h rf2=%02h y=%02h", u_dut.secret_acc, u_dut.reg_file[2], y_out);
    force u_dut.u_sub_exp.sub_in = 8'hfe;
    #1;
    $display("FORCED sub_out=%02h y=%02h", u_dut.u_sub_exp.sub_out, y_out);
    release u_dut.u_sub_exp.sub_in;
    @(posedge clk);
    #1;
    $display("RELEASED acc=%02h sub_out=%02h y=%02h",
             u_dut.secret_acc, u_dut.u_sub_exp.sub_out, y_out);
    $finish;
  end
endmodule
)";

  auto href_res = ParseHrefText(R"(
secret_acc RF
reg_file RD
u_sub_exp.* RFX
)");
  ASSERT_TRUE(href_res.has_value()) << href_res.error().Format();

  auto split = BuildSplitPrimaryAndOverlay(tmp.dir, {{"href_dut.sv", dut_sv}}, {{"tb.sv", tb_sv}},
                                           "href_dut", "tb", *href_res);

  // Verify HREF-matched subscope port remained intact as its own SimSignal (not collapsed),
  // while non-HREF internal submodule port collapsed normally into a SimSignalAlias.
  const bool exp_has_real_sig = std::ranges::any_of(
      split.primary_design.signals,
      [](const SimSignal& s) { return s.full_path == "href_dut.u_sub_exp.sub_in"; });
  const bool hid_has_real_sig = std::ranges::any_of(
      split.primary_design.signals,
      [](const SimSignal& s) { return s.full_path == "href_dut.u_sub_hidden.sub_in"; });
  EXPECT_TRUE(exp_has_real_sig)
      << "HREF-matched sub-port href_dut.u_sub_exp.sub_in must remain an intact SimSignal";
  EXPECT_FALSE(hid_has_real_sig)
      << "non-HREF internal sub-port href_dut.u_sub_hidden.sub_in should collapse into an alias";
  const bool hid_has_alias = std::ranges::any_of(
      split.primary_design.signal_aliases,
      [](const SimSignalAlias& al) { return al.full_path == "href_dut.u_sub_hidden.sub_in"; });
  EXPECT_TRUE(hid_has_alias);

  CompileOptions mono_opts;
  mono_opts.top_module = "tb";
  mono_opts.cu_mode = CompilationUnitMode::kSfcu;
  auto mono_res = CompileMonoBuffers(tmp.dir, {{"href_dut.sv", dut_sv}, {"tb.sv", tb_sv}},
                                     mono_opts);
  ASSERT_TRUE(mono_res.design.has_value()) << mono_res.diagnostics.FirstError().Format();
  mono_res.design->RebuildPathIndices();

  Kernel k_split(split.design);
  auto r_split = k_split.Run();
  ASSERT_TRUE(r_split.has_value()) << r_split.error().Format();

  Kernel k_mono(*mono_res.design);
  auto r_mono = k_mono.Run();
  ASSERT_TRUE(r_mono.has_value()) << r_mono.error().Format();

  EXPECT_EQ(r_split->stdout_text, r_mono->stdout_text);
  EXPECT_NE(r_split->stdout_text.find("BIND_MON"), std::string::npos);
  EXPECT_NE(r_split->stdout_text.find("FORCED"), std::string::npos);
  EXPECT_NE(r_split->stdout_text.find("RELEASED"), std::string::npos);

  ExpectSignalsMatchByPath(split.design, k_split, *mono_res.design, k_mono,
                           {"tb.y_out", "tb.u_dut.secret_acc", "tb.u_dut.u_sub_exp.sub_out"});
}

// =============================================================================
// Test 3: Timescale Mismatch (Primary 1ns/1ns vs TB 1ns/1ps) & Clocking Skews
// =============================================================================

TEST(SvppMsieSplitTest, DifferentialTimescaleMismatchAndClockingSkews) {
  ScopedTempDir tmp("timescale_clocking");

  const std::string dut_sv = R"(
`timescale 1ns/1ns
module ts_dut (
  input  logic       clk,
  input  logic [7:0] d,
  output logic [7:0] q
);
  always_ff @(posedge clk) begin
    q <= d + 8'h11;
  end
endmodule
)";

  const std::string tb_sv = R"(
`timescale 1ns/1ps
module tb;
  logic       clk = 0;
  logic [7:0] d = 8'h00;
  logic [7:0] q;

  ts_dut u_dut(.clk(clk), .d(d), .q(q));

  clocking cb @(posedge clk);
    default input #200ps output #300ps;
    output d;
    input  q;
  endclocking

  always #5 clk = ~clk;

  initial begin
    #1.250;
    $display("START t=%0t", $time);
    cb.d <= 8'h10;
    @(cb);
    $display("EDGE1 t=%0t q=%02h", $time, cb.q);
    cb.d <= 8'h25;
    @(cb);
    $display("EDGE2 t=%0t q=%02h", $time, cb.q);
    cb.d <= 8'h42;
    @(cb);
    #0.750;
    $display("EDGE3 t=%0t q=%02h raw_q=%02h", $time, cb.q, q);
    @(cb);
    $display("EDGE4 t=%0t q=%02h", $time, cb.q);
    $finish;
  end
endmodule
)";

  auto split = BuildSplitPrimaryAndOverlay(tmp.dir, {{"ts_dut.sv", dut_sv}}, {{"tb.sv", tb_sv}},
                                           "ts_dut", "tb");
  EXPECT_EQ(split.meta.precision_exp, -9);
  EXPECT_FALSE(split.meta.has_non_delay_one_step);
  EXPECT_EQ(split.design.timescale.precision_exp, -12);

  CompileOptions mono_opts;
  mono_opts.top_module = "tb";
  mono_opts.cu_mode = CompilationUnitMode::kSfcu;
  auto mono_res = CompileMonoBuffers(tmp.dir, {{"ts_dut.sv", dut_sv}, {"tb.sv", tb_sv}},
                                     mono_opts);
  ASSERT_TRUE(mono_res.design.has_value()) << mono_res.diagnostics.FirstError().Format();
  mono_res.design->RebuildPathIndices();

  Kernel k_split(split.design);
  auto r_split = k_split.Run();
  ASSERT_TRUE(r_split.has_value()) << r_split.error().Format();

  Kernel k_mono(*mono_res.design);
  auto r_mono = k_mono.Run();
  ASSERT_TRUE(r_mono.has_value()) << r_mono.error().Format();

  EXPECT_EQ(r_split->stdout_text, r_mono->stdout_text);
  EXPECT_NE(r_split->stdout_text.find("EDGE4"), std::string::npos);
  ExpectSignalsMatchByPath(split.design, k_split, *mono_res.design, k_mono, {"tb.d", "tb.q"});
}

// =============================================================================
// Test 4: Shared Package Deduplication & Isolated `$unit` Globals
// =============================================================================

TEST(SvppMsieSplitTest, DifferentialSharedPackageAndDollarUnitIsolation) {
  ScopedTempDir tmp("pkg_unit");

  const std::string pkg_sv = R"(
package shared_pkg;
  int pkg_counter = 10;
  function automatic logic [15:0] mix_word(input logic [15:0] x);
    return (x ^ 16'h00a5) + 16'd7;
  endfunction
endpackage
)";

  const std::string dut_sv = R"(
int unit_secret = 101;
function automatic int read_unit_secret();
  return unit_secret;
endfunction

module pkg_dut (
  input  logic        clk,
  input  logic [15:0] din,
  output logic [15:0] dout,
  output logic [15:0] dut_tag
);
  import shared_pkg::*;

  always @(posedge clk) begin
    pkg_counter = pkg_counter + 1;
    unit_secret = unit_secret + 2;
    dout <= mix_word(din) + pkg_counter[15:0];
    dut_tag <= read_unit_secret();
  end
endmodule
)";

  const std::string tb_sv = R"(
int unit_secret = 500;
function automatic int read_unit_secret();
  return unit_secret;
endfunction

module tb;
  import shared_pkg::*;

  logic        clk = 0;
  logic [15:0] din = 16'h0010;
  logic [15:0] dout, dut_tag;

  pkg_dut u_dut(.clk(clk), .din(din), .dout(dout), .dut_tag(dut_tag));

  always #5 clk = ~clk;

  initial begin
    for (int i = 0; i < 4; i++) begin
      @(posedge clk);
      #1;
      pkg_counter = pkg_counter + 10;
      unit_secret = unit_secret + 3;
      $display("ITER=%0d dout=%04h dut_tag=%0d tb_tag=%0d pkg_cnt=%0d tb_mix=%04h",
               i, dout, dut_tag, read_unit_secret(), pkg_counter, mix_word(din));
      din <= din + 16'h0004;
    end
    $finish;
  end
endmodule
)";

  auto split = BuildSplitPrimaryAndOverlay(
      tmp.dir, {{"shared_pkg.sv", pkg_sv}, {"pkg_dut.sv", dut_sv}},
      {{"shared_pkg.sv", pkg_sv}, {"tb.sv", tb_sv}}, "pkg_dut", "tb", {},
      CompilationUnitMode::kSfcu);
  EXPECT_GE(split.telemetry.deduped_pkg_syms, 2u);

  CompileOptions mono_opts;
  mono_opts.top_module = "tb";
  mono_opts.cu_mode = CompilationUnitMode::kSfcu;
  auto mono_res = CompileMonoBuffers(
      tmp.dir, {{"shared_pkg.sv", pkg_sv}, {"pkg_dut.sv", dut_sv}, {"tb.sv", tb_sv}}, mono_opts);
  ASSERT_TRUE(mono_res.design.has_value()) << mono_res.diagnostics.FirstError().Format();
  mono_res.design->RebuildPathIndices();

  Kernel k_split(split.design);
  auto r_split = k_split.Run();
  ASSERT_TRUE(r_split.has_value()) << r_split.error().Format();

  Kernel k_mono(*mono_res.design);
  auto r_mono = k_mono.Run();
  ASSERT_TRUE(r_mono.has_value()) << r_mono.error().Format();

  EXPECT_EQ(r_split->stdout_text, r_mono->stdout_text);
  EXPECT_NE(r_split->stdout_text.find("ITER=3"), std::string::npos);
  ExpectSignalsMatchByPath(split.design, k_split, *mono_res.design, k_mono,
                           {"tb.dout", "tb.dut_tag", "shared_pkg::pkg_counter"});
}

// =============================================================================
// Test 5: End-to-End CLI (--gen-href, --primary-top, --primary, warm TB edit,
//         and parameter-override mismatch fallback with/without dut_lib)
// =============================================================================

#ifdef SVPP_CLI_BIN_PATH
TEST(SvppMsieSplitTest, CliEndToEndGenHrefPrimarySecondaryWarmTbEditAndFallback) {
  ScopedTempDir tmp("cli_e2e");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "cas";
  const auto dut_sv = tmp.dir / "dut.sv";
  const auto tb_v1_sv = tmp.dir / "tb_v1.sv";
  const auto tb_v2_sv = tmp.dir / "tb_v2.sv";
  const auto tb_ov_sv = tmp.dir / "tb_override.sv";
  const auto href_file = tmp.dir / "dut.href";
  const auto prim_ref = tmp.dir / "dut.svppprim";
  const auto snap_v1 = tmp.dir / "sim_v1.svppsnap";
  const auto snap_by_key = tmp.dir / "sim_by_key.svppsnap";
  const auto snap_v2 = tmp.dir / "sim_v2.svppsnap";
  const auto snap_fail = tmp.dir / "sim_fail.svppsnap";
  const auto snap_fb = tmp.dir / "sim_fb.svppsnap";

  WriteTextFile(dut_sv, R"(
module dut #(parameter int BIAS = 3) (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] internal_acc = 8'h00;
  always_ff @(posedge clk) begin
    internal_acc <= internal_acc + din + BIAS[7:0];
  end
  assign dout = internal_acc;
endmodule
)");

  WriteTextFile(tb_v1_sv, R"(
module tb;
  logic       clk = 0;
  logic [7:0] din = 8'h05;
  logic [7:0] dout;
  dut u_dut(.clk(clk), .din(din), .dout(dout));
  always #5 clk = ~clk;
  initial begin
    @(posedge clk); #1;
    $display("V1_A dout=%02h acc=%02h", dout, u_dut.internal_acc);
    force u_dut.internal_acc = 8'h40;
    #1;
    $display("V1_B dout=%02h", dout);
    release u_dut.internal_acc;
    @(posedge clk); #1;
    $display("V1_C dout=%02h acc=%02h", dout, u_dut.internal_acc);
    $finish;
  end
endmodule
)");

  WriteTextFile(tb_v2_sv, R"(
module tb;
  logic       clk = 0;
  logic [7:0] din = 8'h0a;
  logic [7:0] dout;
  dut u_dut(.clk(clk), .din(din), .dout(dout));
  always #5 clk = ~clk;
  initial begin
    for (int i = 0; i < 3; i++) begin
      @(posedge clk); #1;
      $display("V2_%0d dout=%02h acc=%02h", i, dout, u_dut.internal_acc);
      din <= din + 8'h01;
    end
    $finish;
  end
endmodule
)");

  WriteTextFile(tb_ov_sv, R"(
module tb;
  logic       clk = 0;
  logic [7:0] din = 8'h02;
  logic [7:0] dout;
  dut #(.BIAS(9)) u_dut(.clk(clk), .din(din), .dout(dout));
  always #5 clk = ~clk;
  initial begin
    @(posedge clk); #1;
    $display("OV dout=%02h", dout);
    $finish;
  end
endmodule
)");

  // 1. Analyze DUT into dut_lib and TB v1 into tb_lib.
  auto a_dut = RunCliCmd(tmp.dir, "ana_dut",
                         "analyze -work dut_lib --lib-dir \"" + lib_dir.string() + "\" \"" +
                             dut_sv.string() + "\"");
  ASSERT_EQ(a_dut.exit_code, 0) << a_dut.stderr_text;

  auto a_tb1 = RunCliCmd(tmp.dir, "ana_tb1",
                         "analyze -work tb_lib --lib-dir \"" + lib_dir.string() + "\" \"" +
                             tb_v1_sv.string() + "\"");
  ASSERT_EQ(a_tb1.exit_code, 0) << a_tb1.stderr_text;

  // 2. Auto-discover HREF manifest via `sv++ elaborate --gen-href`.
  auto gen_href = RunCliCmd(tmp.dir, "gen_href",
                            "elaborate --primary-top dut --gen-href \"" + href_file.string() +
                                "\" -L tb_lib --lib-dir \"" + lib_dir.string() + "\" --json");
  ASSERT_EQ(gen_href.exit_code, 0) << gen_href.stderr_text;
  ASSERT_TRUE(std::filesystem::is_regular_file(href_file));
  const std::string href_text = ReadTextFile(href_file);
  EXPECT_NE(href_text.find("internal_acc"), std::string::npos);

  yyjson_doc* gen_doc = yyjson_read(gen_href.stdout_text.data(), gen_href.stdout_text.size(), 0);
  ASSERT_NE(gen_doc, nullptr) << gen_href.stdout_text;
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(gen_doc), "msie_mode")),
               "gen_href");
  yyjson_doc_free(gen_doc);

  // 3. Elaborate Primary DUT snapshot via `--primary-top`.
  auto elab_prim = RunCliCmd(tmp.dir, "elab_prim",
                             "elaborate --primary-top dut --href \"" + href_file.string() +
                                 "\" -L dut_lib --lib-dir \"" + lib_dir.string() +
                                 "\" --cache-dir \"" + cas_dir.string() + "\" -o \"" +
                                 prim_ref.string() + "\" --json");
  ASSERT_EQ(elab_prim.exit_code, 0) << elab_prim.stderr_text;
  ASSERT_TRUE(std::filesystem::is_regular_file(prim_ref));

  yyjson_doc* prim_doc = yyjson_read(elab_prim.stdout_text.data(), elab_prim.stdout_text.size(), 0);
  ASSERT_NE(prim_doc, nullptr) << elab_prim.stdout_text;
  yyjson_val* prim_root = yyjson_doc_get_root(prim_doc);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(prim_root, "msie_mode")), "primary");
  const std::string primary_key = yyjson_get_str(yyjson_obj_get(prim_root, "primary_key"));
  EXPECT_EQ(primary_key.size(), 64u);
  EXPECT_GE(yyjson_get_uint(yyjson_obj_get(prim_root, "export_signals")), 1u);
  yyjson_doc_free(prim_doc);

  // 4. Secondary elaboration against ONLY `-L tb_lib` (dut_lib intentionally omitted!).
  auto elab_sec1 = RunCliCmd(tmp.dir, "elab_sec1",
                             "elaborate -top tb --primary \"" + prim_ref.string() +
                                 "\" -L tb_lib --lib-dir \"" + lib_dir.string() + "\" -o \"" +
                                 snap_v1.string() + "\" --json");
  ASSERT_EQ(elab_sec1.exit_code, 0) << elab_sec1.stderr_text;

  yyjson_doc* sec1_doc = yyjson_read(elab_sec1.stdout_text.data(), elab_sec1.stdout_text.size(), 0);
  ASSERT_NE(sec1_doc, nullptr) << elab_sec1.stdout_text;
  yyjson_val* sec1_root = yyjson_doc_get_root(sec1_doc);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(sec1_root, "msie_mode")), "secondary");
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(sec1_root, "mounted_instances")), 1u);
  EXPECT_FALSE(yyjson_get_bool(yyjson_obj_get(sec1_root, "msie_fallback")));
  EXPECT_TRUE(yyjson_get_bool(yyjson_obj_get(sec1_root, "binary_cache")));
  yyjson_doc_free(sec1_doc);

  // Also verify `--primary <64-hex-key> --cache-dir <cas>` works without the descriptor file.
  auto elab_sec_key = RunCliCmd(tmp.dir, "elab_sec_key",
                                "elaborate -top tb --primary " + primary_key +
                                    " -L tb_lib --lib-dir \"" + lib_dir.string() +
                                    "\" --cache-dir \"" + cas_dir.string() + "\" -o \"" +
                                    snap_by_key.string() + "\" --json");
  ASSERT_EQ(elab_sec_key.exit_code, 0) << elab_sec_key.stderr_text;

  // 5. Simulate split v1 & compare bit-for-bit against monolithic CLI run.
  auto sim_v1 = RunCliCmd(tmp.dir, "sim_v1", "simulate \"" + snap_v1.string() + "\"");
  ASSERT_EQ(sim_v1.exit_code, 0) << sim_v1.stderr_text;
  auto sim_by_key = RunCliCmd(tmp.dir, "sim_key", "simulate \"" + snap_by_key.string() + "\"");
  ASSERT_EQ(sim_by_key.exit_code, 0) << sim_by_key.stderr_text;
  auto mono_v1 =
      RunCliCmd(tmp.dir, "mono_v1", "\"" + dut_sv.string() + "\" \"" + tb_v1_sv.string() + "\"");
  ASSERT_EQ(mono_v1.exit_code, 0) << mono_v1.stderr_text;
  EXPECT_EQ(sim_v1.stdout_text, mono_v1.stdout_text);
  EXPECT_EQ(sim_by_key.stdout_text, mono_v1.stdout_text);
  EXPECT_NE(sim_v1.stdout_text.find("V1_C"), std::string::npos);

  // 6. Warm TB-only edit: re-analyze ONLY tb_lib, re-elaborate `--primary` against `-L tb_lib`.
  auto a_tb2 = RunCliCmd(tmp.dir, "ana_tb2",
                         "analyze -work tb_lib --lib-dir \"" + lib_dir.string() + "\" \"" +
                             tb_v2_sv.string() + "\"");
  ASSERT_EQ(a_tb2.exit_code, 0) << a_tb2.stderr_text;

  auto elab_sec2 = RunCliCmd(tmp.dir, "elab_sec2",
                             "elaborate -top tb --primary \"" + prim_ref.string() +
                                 "\" -L tb_lib --lib-dir \"" + lib_dir.string() + "\" -o \"" +
                                 snap_v2.string() + "\" --json");
  ASSERT_EQ(elab_sec2.exit_code, 0) << elab_sec2.stderr_text;

  auto sim_v2 = RunCliCmd(tmp.dir, "sim_v2", "simulate \"" + snap_v2.string() + "\"");
  ASSERT_EQ(sim_v2.exit_code, 0) << sim_v2.stderr_text;
  auto mono_v2 =
      RunCliCmd(tmp.dir, "mono_v2", "\"" + dut_sv.string() + "\" \"" + tb_v2_sv.string() + "\"");
  ASSERT_EQ(mono_v2.exit_code, 0) << mono_v2.stderr_text;
  EXPECT_EQ(sim_v2.stdout_text, mono_v2.stdout_text);
  EXPECT_NE(sim_v2.stdout_text.find("V2_2"), std::string::npos);

  // 7. Parameter-override mismatch fallback tests.
  auto a_tb_ov = RunCliCmd(tmp.dir, "ana_tb_ov",
                           "analyze -work tb_ov_lib --lib-dir \"" + lib_dir.string() + "\" \"" +
                               tb_ov_sv.string() + "\"");
  ASSERT_EQ(a_tb_ov.exit_code, 0) << a_tb_ov.stderr_text;

  // 7a. Without dut_lib: must fail closed cleanly with explicit diagnostic.
  auto elab_ov_fail = RunCliCmd(tmp.dir, "elab_ov_fail",
                                "elaborate -top tb --primary \"" + prim_ref.string() +
                                    "\" -L tb_ov_lib --lib-dir \"" + lib_dir.string() + "\" -o \"" +
                                    snap_fail.string() + "\"");
  EXPECT_NE(elab_ov_fail.exit_code, 0);
  EXPECT_NE(elab_ov_fail.stderr_text.find("BIAS"), std::string::npos);

  // 7b. With dut_lib present: must fall back cleanly to monolithic elaboration and match oracle.
  auto elab_ov_fb = RunCliCmd(tmp.dir, "elab_ov_fb",
                              "elaborate -top tb --primary \"" + prim_ref.string() +
                                  "\" -L tb_ov_lib -L dut_lib --lib-dir \"" + lib_dir.string() +
                                  "\" -o \"" + snap_fb.string() + "\" --json");
  ASSERT_EQ(elab_ov_fb.exit_code, 0) << elab_ov_fb.stderr_text;

  yyjson_doc* fb_doc = yyjson_read(elab_ov_fb.stdout_text.data(), elab_ov_fb.stdout_text.size(), 0);
  ASSERT_NE(fb_doc, nullptr) << elab_ov_fb.stdout_text;
  EXPECT_TRUE(yyjson_get_bool(yyjson_obj_get(yyjson_doc_get_root(fb_doc), "msie_fallback")));
  yyjson_doc_free(fb_doc);

  auto sim_fb = RunCliCmd(tmp.dir, "sim_fb", "simulate \"" + snap_fb.string() + "\"");
  ASSERT_EQ(sim_fb.exit_code, 0) << sim_fb.stderr_text;
  auto mono_ov =
      RunCliCmd(tmp.dir, "mono_ov", "\"" + dut_sv.string() + "\" \"" + tb_ov_sv.string() + "\"");
  ASSERT_EQ(mono_ov.exit_code, 0) << mono_ov.stderr_text;
  EXPECT_EQ(sim_fb.stdout_text, mono_ov.stdout_text);
  EXPECT_NE(sim_fb.stdout_text.find("OV dout=0b"), std::string::npos);
}
#endif

// =============================================================================
// Test 6: Multi-Rule HREF Permission Union & Auto-Extract Edge Cases
// =============================================================================

TEST(SvppMsieSplitTest, HrefPermissionUnionAndAutoExtractEdgeCases) {
  constexpr uint8_t kR = static_cast<uint8_t>(HrefPermission::kRead);
  constexpr uint8_t kD = static_cast<uint8_t>(HrefPermission::kDrive);
  constexpr uint8_t kF = static_cast<uint8_t>(HrefPermission::kForce);

  auto href_res = ParseHrefText(R"(
u_sub.* R
u_sub.reg F
)");
  ASSERT_TRUE(href_res.has_value()) << href_res.error().Format();
  EXPECT_TRUE(href_res->MatchesPath("u_sub.reg", static_cast<uint8_t>(kR | kF)));
  EXPECT_FALSE(href_res->MatchesPath("u_sub.reg", static_cast<uint8_t>(kR | kD)));
  EXPECT_TRUE(href_res->MatchesPath("u_sub.other", kR));
  EXPECT_FALSE(href_res->MatchesPath("u_sub.other", kF));
  EXPECT_FALSE(href_res->MatchesPath("unrelated", 0u));

  ScopedTempDir tmp("href_auto_edges");
  const auto tb_path = tmp.dir / "tb_edges.sv";
  WriteTextFile(tb_path, R"(
module tb;
  logic a;
  dut u_dut();
  bind dut mon u_mon(.x(internal_sig));
  initial begin
    #5 u_dut.sig <= 1'b1;
    ++u_dut.cnt;
    {a, u_dut.cat_sig} = 2'b10;
    if (u_dut.cmp_only <= 8'd5) begin
      $display("%0d", u_dut.cmp_only);
    end
  end
endmodule
)");

  const std::vector<std::filesystem::path> files = {tb_path};
  auto auto_res = AutoExtractHrefManifestFromTb(files, "dut");
  ASSERT_TRUE(auto_res.has_value()) << auto_res.error().Format();
  EXPECT_TRUE(auto_res->MatchesPath("sig", static_cast<uint8_t>(kR | kD)));
  EXPECT_TRUE(auto_res->MatchesPath("cnt", static_cast<uint8_t>(kR | kD)));
  EXPECT_TRUE(auto_res->MatchesPath("cat_sig", static_cast<uint8_t>(kR | kD)));
  EXPECT_TRUE(auto_res->MatchesPath("internal_sig", kR));
  EXPECT_TRUE(auto_res->MatchesPath("cmp_only", kR));
  EXPECT_FALSE(auto_res->MatchesPath("cmp_only", kD));

  // Direct `bind dut mon u_mon();` with no explicit port list emits wildcard `"*"` read rule.
  const auto tb_bind_empty = tmp.dir / "tb_bind_empty.sv";
  WriteTextFile(tb_bind_empty, R"(
module tb;
  dut u_dut();
  bind dut mon u_mon();
endmodule
)");
  const std::vector<std::filesystem::path> empty_bind_files = {tb_bind_empty};
  auto empty_bind_res = AutoExtractHrefManifestFromTb(empty_bind_files, "dut");
  ASSERT_TRUE(empty_bind_res.has_value()) << empty_bind_res.error().Format();
  EXPECT_TRUE(empty_bind_res->MatchesPath("any_internal_sig", kR));
}

// =============================================================================
// Test 7: 2D HREF-Exported Unpacked Array & Colliding Subscope Names
// =============================================================================

TEST(SvppMsieSplitTest, Differential2DArrayAndCollidingSubscopeNames) {
  ScopedTempDir tmp("nd_arr_collide");

  const std::string dut_sv = R"(
module leaf_mod (
  input  logic [7:0] x,
  output logic [7:0] y
);
  logic [7:0] s;
  assign s = x ^ 8'h55;
  assign y = s;
endmodule

module mid_mod (
  input  logic [7:0] x,
  output logic [7:0] y
);
  leaf_mod b(.x(x + 8'h10), .y(y));
endmodule

module nd_dut (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] mat [0:1][0:2];
  logic [7:0] y1, y2;

  leaf_mod u_a_b(.x(din), .y(y1));
  mid_mod  u_a(.x(din), .y(y2));

  initial begin
    mat[0][0] = 8'h01; mat[0][1] = 8'h02; mat[0][2] = 8'h03;
    mat[1][0] = 8'h10; mat[1][1] = 8'h20; mat[1][2] = 8'h30;
  end

  always @(posedge clk) begin
    mat[1][2] <= mat[1][2] + din;
  end

  assign dout = y1 ^ y2 ^ mat[1][2];
endmodule
)";

  const std::string tb_sv = R"(
module tb;
  logic       clk = 0;
  logic [7:0] din = 8'h04;
  logic [7:0] dout;

  nd_dut u_dut(.clk(clk), .din(din), .dout(dout));

  always #5 clk = ~clk;

  initial begin
    #1;
    $display("T0 mat=%02h s1=%02h s2=%02h dout=%02h",
             u_dut.mat[1][2], u_dut.u_a_b.s, u_dut.u_a.b.s, dout);
    @(posedge clk); #1;
    $display("T1 mat=%02h s1=%02h s2=%02h dout=%02h",
             u_dut.mat[1][2], u_dut.u_a_b.s, u_dut.u_a.b.s, dout);
    u_dut.mat[1][2] = 8'h77;
    #1;
    $display("T2 mat=%02h dout=%02h", u_dut.mat[1][2], dout);
    $finish;
  end
endmodule
)";

  auto href_res = ParseHrefText(R"(
mat RD
u_a_b.s R
u_a.b.s R
)");
  ASSERT_TRUE(href_res.has_value()) << href_res.error().Format();

  auto split = BuildSplitPrimaryAndOverlay(tmp.dir, {{"nd_dut.sv", dut_sv}}, {{"tb.sv", tb_sv}},
                                           "nd_dut", "tb", *href_res);
  const auto mat_it = std::ranges::find_if(
      split.meta.export_signals,
      [](const PrimaryExportSignalMeta& s) { return s.rel_path == "mat"; });
  ASSERT_NE(mat_it, split.meta.export_signals.end());
  EXPECT_TRUE(mat_it->is_array);
  EXPECT_EQ(mat_it->array_dims, (std::vector<int32_t>{0, 1, 0, 2}));

  CompileOptions mono_opts;
  mono_opts.top_module = "tb";
  mono_opts.cu_mode = CompilationUnitMode::kSfcu;
  auto mono_res =
      CompileMonoBuffers(tmp.dir, {{"nd_dut.sv", dut_sv}, {"tb.sv", tb_sv}}, mono_opts);
  ASSERT_TRUE(mono_res.design.has_value()) << mono_res.diagnostics.FirstError().Format();
  mono_res.design->RebuildPathIndices();

  Kernel k_split(split.design);
  auto r_split = k_split.Run();
  ASSERT_TRUE(r_split.has_value()) << r_split.error().Format();

  Kernel k_mono(*mono_res.design);
  auto r_mono = k_mono.Run();
  ASSERT_TRUE(r_mono.has_value()) << r_mono.error().Format();

  EXPECT_EQ(r_split->stdout_text, r_mono->stdout_text);
  EXPECT_NE(r_split->stdout_text.find("T2 mat=77"), std::string::npos);
  ExpectSignalsMatchByPath(split.design, k_split, *mono_res.design, k_mono,
                           {"tb.dout", "tb.u_dut.u_a_b.s", "tb.u_dut.u_a.b.s"});
}

// =============================================================================
// Test 8: Stub Boundary Port Preservation (`init_val` & Internal DUT `force`)
// =============================================================================

TEST(SvppMsieSplitTest, DifferentialStubPortPreserveInitValAndInternalForce) {
  ScopedTempDir tmp("port_preserve");

  const std::string dut_sv = R"(
module port_edge_dut (
  input  logic [7:0] din,
  output logic [7:0] dout,
  output logic [7:0] obs
);
  int edge_hits = 0;
  initial dout = 8'h5a;
  assign obs = din ^ 8'h0f;
  always @(posedge din[0]) edge_hits <= edge_hits + 1;

  initial begin
    #5;
    force din = 8'haa;
    #10;
    release din;
    #5;
    dout = din + 8'h01;
  end
endmodule
)";

  const std::string tb_sv = R"(
module tb;
  logic [7:0] din = 8'h13;
  logic [7:0] dout;
  logic [7:0] obs;

  port_edge_dut u_dut(.din(din), .dout(dout), .obs(obs));

  initial begin
    #1;
    $display("T1 tb_din=%02h dout=%02h obs=%02h", din, dout, obs);
    #6;
    $display("T7 tb_din=%02h dout=%02h obs=%02h", din, dout, obs);
    #3;
    din = 8'h34;
    #2;
    $display("T12 tb_din=%02h dout=%02h obs=%02h", din, dout, obs);
    #10;
    $display("T22 tb_din=%02h dout=%02h obs=%02h", din, dout, obs);
    $finish;
  end
endmodule
)";

  auto split = BuildSplitPrimaryAndOverlay(tmp.dir, {{"port_edge_dut.sv", dut_sv}},
                                           {{"tb.sv", tb_sv}}, "port_edge_dut", "tb");

  CompileOptions mono_opts;
  mono_opts.top_module = "tb";
  mono_opts.cu_mode = CompilationUnitMode::kSfcu;
  auto mono_res =
      CompileMonoBuffers(tmp.dir, {{"port_edge_dut.sv", dut_sv}, {"tb.sv", tb_sv}}, mono_opts);
  ASSERT_TRUE(mono_res.design.has_value()) << mono_res.diagnostics.FirstError().Format();
  mono_res.design->RebuildPathIndices();

  Kernel k_split(split.design);
  auto r_split = k_split.Run();
  ASSERT_TRUE(r_split.has_value()) << r_split.error().Format();

  Kernel k_mono(*mono_res.design);
  auto r_mono = k_mono.Run();
  ASSERT_TRUE(r_mono.has_value()) << r_mono.error().Format();

  EXPECT_EQ(r_split->stdout_text, r_mono->stdout_text);
  EXPECT_NE(r_split->stdout_text.find("T1 tb_din=13 dout=5a obs=1c"), std::string::npos);
  EXPECT_NE(r_split->stdout_text.find("T7 tb_din=13 dout=5a obs=a5"), std::string::npos);
  EXPECT_NE(r_split->stdout_text.find("T22 tb_din=34 dout=35 obs=3b"), std::string::npos);
  ExpectSignalsMatchByPath(
      split.design, k_split, *mono_res.design, k_mono,
      {"tb.din", "tb.dout", "tb.obs", "tb.u_dut.din", "tb.u_dut.dout", "tb.u_dut.edge_hits"});
}

// =============================================================================
// Test 9: Sliced `inout` Port Connection Fails Closed / Falls Back Cleanly
// =============================================================================

TEST(SvppMsieSplitTest, SlicedInoutPortFailsClosedAndFallsBackCleanly) {
  ScopedTempDir tmp("sliced_inout");

  const std::string dut_sv = R"(
module inout_slice_dut (
  input  logic       drv_en,
  inout  wire  [7:0] bus,
  output logic [7:0] obs
);
  assign bus = drv_en ? 8'ha5 : 8'bz;
  assign obs = bus;
endmodule
)";

  const std::string tb_sv = R"(
module tb;
  logic        drv_en = 1'b1;
  wire  [15:0] wide_bus;
  logic [7:0]  obs;

  assign wide_bus[15:8] = 8'h55;
  inout_slice_dut u_dut(.drv_en(drv_en), .bus(wide_bus[7:0]), .obs(obs));

  initial begin
    #1;
    $display("SLICE wide=%04h obs=%02h", wide_bus, obs);
    $finish;
  end
endmodule
)";

  const auto lib_dir = tmp.dir / "libs";
  AnalyzeOptions dut_aopts{.work_library = "dut_lib", .lib_root_dir = lib_dir};
  dut_aopts.compile_opts.cu_mode = CompilationUnitMode::kSfcu;
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"inout_slice_dut.sv", dut_sv}}, dut_aopts).has_value());

  AnalyzeOptions tb_aopts{.work_library = "tb_lib", .lib_root_dir = lib_dir};
  tb_aopts.compile_opts.cu_mode = CompilationUnitMode::kSfcu;
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", tb_sv}}, tb_aopts).has_value());

  ElaborateSnapshotOptions prim_eopts;
  prim_eopts.lib_root_dir = lib_dir;
  prim_eopts.library_search_order = {"dut_lib"};
  prim_eopts.top_module = "inout_slice_dut";
  prim_eopts.top_modules = {"inout_slice_dut"};
  auto prim_snap = ElaborateFromLibraries(prim_eopts);
  ASSERT_TRUE(prim_snap.has_value()) << prim_snap.error().Format();

  auto meta_res = ExtractPrimarySnapshotMetadata(prim_snap->design, {});
  ASSERT_TRUE(meta_res.has_value()) << meta_res.error().Format();

  ElaborateSnapshotOptions sec_eopts;
  sec_eopts.lib_root_dir = lib_dir;
  sec_eopts.library_search_order = {"tb_lib"};
  sec_eopts.top_module = "tb";
  sec_eopts.top_modules = {"tb"};
  sec_eopts.unit_stub_overrides[meta_res->top_module] = GeneratePrimaryBlackboxStub(*meta_res);
  auto sec_snap = ElaborateFromLibraries(sec_eopts);
  ASSERT_TRUE(sec_snap.has_value()) << sec_snap.error().Format();

  LinkSplitOptions link_opts{.primary_top_module = meta_res->top_module};
  auto linked = LinkPrimaryAndOverlay(prim_snap->design, std::move(sec_snap->design), link_opts);
  EXPECT_FALSE(linked.has_value())
      << "sliced inout port connection must fail closed instead of silently disconnecting";

#ifdef SVPP_CLI_BIN_PATH
  const auto dut_p = tmp.dir / "inout_slice_dut.sv";
  const auto tb_p = tmp.dir / "tb.sv";
  const auto cli_libs = tmp.dir / "cli_libs";
  const auto cli_cas = tmp.dir / "cli_cas";
  const auto prim_ref = tmp.dir / "slice.svppprim";
  const auto snap_fail = tmp.dir / "slice_fail.svppsnap";
  const auto snap_fb = tmp.dir / "slice_fb.svppsnap";
  WriteTextFile(dut_p, dut_sv);
  WriteTextFile(tb_p, tb_sv);

  ASSERT_EQ(RunCliCmd(tmp.dir, "sl_adut",
                      "analyze -work dut_lib --lib-dir \"" + cli_libs.string() + "\" \"" +
                          dut_p.string() + "\"")
                .exit_code,
            0);
  ASSERT_EQ(RunCliCmd(tmp.dir, "sl_atb",
                      "analyze -work tb_lib --lib-dir \"" + cli_libs.string() + "\" \"" +
                          tb_p.string() + "\"")
                .exit_code,
            0);
  ASSERT_EQ(RunCliCmd(tmp.dir, "sl_prim",
                      "elaborate --primary-top inout_slice_dut -L dut_lib --lib-dir \"" +
                          cli_libs.string() + "\" --cache-dir \"" + cli_cas.string() + "\" -o \"" +
                          prim_ref.string() + "\"")
                .exit_code,
            0);

  // Without dut_lib: fails closed and leaves no stale snapshot.
  auto sec_fail = RunCliCmd(tmp.dir, "sl_fail",
                            "elaborate -top tb --primary \"" + prim_ref.string() +
                                "\" -L tb_lib --lib-dir \"" + cli_libs.string() + "\" -o \"" +
                                snap_fail.string() + "\"");
  EXPECT_NE(sec_fail.exit_code, 0);
  EXPECT_FALSE(std::filesystem::exists(snap_fail));

  // With dut_lib: falls back cleanly to monolithic elaboration and matches oracle.
  auto sec_fb = RunCliCmd(tmp.dir, "sl_fb",
                          "elaborate -top tb --primary \"" + prim_ref.string() +
                              "\" -L tb_lib -L dut_lib --lib-dir \"" + cli_libs.string() +
                              "\" -o \"" + snap_fb.string() + "\" --json");
  ASSERT_EQ(sec_fb.exit_code, 0) << sec_fb.stderr_text;
  yyjson_doc* fb_doc = yyjson_read(sec_fb.stdout_text.data(), sec_fb.stdout_text.size(), 0);
  ASSERT_NE(fb_doc, nullptr);
  EXPECT_TRUE(yyjson_get_bool(yyjson_obj_get(yyjson_doc_get_root(fb_doc), "msie_fallback")));
  yyjson_doc_free(fb_doc);

  auto sim_fb = RunCliCmd(tmp.dir, "sl_sim", "simulate \"" + snap_fb.string() + "\"");
  ASSERT_EQ(sim_fb.exit_code, 0) << sim_fb.stderr_text;
  EXPECT_NE(sim_fb.stdout_text.find("SLICE wide=55a5 obs=a5"), std::string::npos);
#endif
}

// =============================================================================
// Test 10: Manifest Validation, Tampering Rejection & CLI Edge Options
// =============================================================================

TEST(SvppMsieSplitTest, ManifestValidationAndTamperingFailsClosed) {
  PrimarySnapshotMetadata valid;
  valid.top_module = "clean_dut";
  valid.params.push_back({.name = "W", .value_text = "8", .is_type = false});
  valid.ports.push_back({.name = "clk", .dir = PrimaryPortDir::kInput, .width = 1u});
  valid.export_scopes.push_back({.rel_path = "u_a.u_b", .module_name = "sub"});
  valid.export_signals.push_back({.rel_path = "u_a.u_b.sig", .width = 8u});
  EXPECT_TRUE(ValidatePrimarySnapshotMetadata(valid).has_value());
  EXPECT_FALSE(GeneratePrimaryBlackboxStub(valid).empty());

  PrimarySnapshotMetadata bad_schema = valid;
  bad_schema.schema_tag = "svpp.primary_snapshot/999";
  EXPECT_FALSE(ValidatePrimarySnapshotMetadata(bad_schema).has_value());
  EXPECT_TRUE(GeneratePrimaryBlackboxStub(bad_schema).empty());

  PrimarySnapshotMetadata bad_top = valid;
  bad_top.top_module = "dut; initial $finish;";
  EXPECT_FALSE(ValidatePrimarySnapshotMetadata(bad_top).has_value());
  EXPECT_TRUE(GeneratePrimaryBlackboxStub(bad_top).empty());

  PrimarySnapshotMetadata bad_port = valid;
  bad_port.ports[0].name = "clk; endmodule";
  EXPECT_FALSE(ValidatePrimarySnapshotMetadata(bad_port).has_value());
  EXPECT_TRUE(GeneratePrimaryBlackboxStub(bad_port).empty());

  PrimarySnapshotMetadata bad_param = valid;
  bad_param.params[0].value_text = "8; initial $finish;";
  EXPECT_FALSE(ValidatePrimarySnapshotMetadata(bad_param).has_value());
  EXPECT_TRUE(GeneratePrimaryBlackboxStub(bad_param).empty());

  PrimarySnapshotMetadata bad_sig = valid;
  bad_sig.export_signals[0].rel_path = "u_a..sig";
  EXPECT_FALSE(ValidatePrimarySnapshotMetadata(bad_sig).has_value());
  EXPECT_TRUE(GeneratePrimaryBlackboxStub(bad_sig).empty());

#ifdef SVPP_CLI_BIN_PATH
  ScopedTempDir tmp("tamper_cli");
  const auto lib_dir = tmp.dir / "libs";
  const auto cas_dir = tmp.dir / "sub" / "rel_cas";
  const auto dut_p = tmp.dir / "dut.sv";
  const auto tb_p = tmp.dir / "tb.sv";
  const auto prim_ref = tmp.dir / "sub" / "dut.svppprim";
  const auto snap_rel = tmp.dir / "snap_rel.svppsnap";
  const auto snap_tamper = tmp.dir / "snap_tamper.svppsnap";
  const auto snap_inject = tmp.dir / "snap_inject.svppsnap";

  WriteTextFile(dut_p, "module dut(input logic a, output logic y); assign y = ~a; endmodule\n");
  WriteTextFile(tb_p,
                "module tb; logic a = 1'b1, y; dut u(.a(a), .y(y)); "
                "initial begin #1; $display(\"Y=%0b\", y); $finish; end endmodule\n");

  // Empty --primary-top "" and --primary "" must fail cleanly.
  EXPECT_NE(RunCliCmd(tmp.dir, "empty_ptop", "elaborate --primary-top \"\"").exit_code, 0);
  EXPECT_NE(RunCliCmd(tmp.dir, "empty_pref", "elaborate -top tb --primary \"\"").exit_code, 0);

  ASSERT_EQ(RunCliCmd(tmp.dir, "t_adut",
                      "analyze -work dut_lib --lib-dir \"" + lib_dir.string() + "\" \"" +
                          dut_p.string() + "\"")
                .exit_code,
            0);
  ASSERT_EQ(RunCliCmd(tmp.dir, "t_atb",
                      "analyze -work tb_lib --lib-dir \"" + lib_dir.string() + "\" \"" +
                          tb_p.string() + "\"")
                .exit_code,
            0);
  auto ep = RunCliCmd(tmp.dir, "t_prim",
                      "elaborate --primary-top dut -L dut_lib --lib-dir \"" + lib_dir.string() +
                          "\" --cache-dir \"" + cas_dir.string() + "\" -o \"" + prim_ref.string() +
                          "\" --json");
  ASSERT_EQ(ep.exit_code, 0) << ep.stderr_text;

  yyjson_doc* pdoc = yyjson_read(ep.stdout_text.data(), ep.stdout_text.size(), 0);
  ASSERT_NE(pdoc, nullptr);
  const std::string pkey_hex = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(pdoc), "primary_key"));
  yyjson_doc_free(pdoc);
  auto pkey = Blake3Digest::FromHex(pkey_hex);
  ASSERT_TRUE(pkey.has_value());

  // Rewrite descriptor `cas_dir` to relative `"rel_cas"` and verify resolution relative to
  // `.svppprim`'s parent directory, plus explicit `--cache-dir` precedence over descriptor `cas_dir`.
  WriteTextFile(prim_ref,
                std::string("{\"schema\":\"svpp.primary_snapshot_ref/1\",\"primary_key\":\"") +
                    pkey_hex + "\",\"cas_dir\":\"rel_cas\"}\n");
  auto sec_rel = RunCliCmd(tmp.dir, "t_rel",
                           "elaborate -top tb --primary \"" + prim_ref.string() +
                               "\" -L tb_lib --lib-dir \"" + lib_dir.string() + "\" -o \"" +
                               snap_rel.string() + "\"");
  ASSERT_EQ(sec_rel.exit_code, 0) << sec_rel.stderr_text;

  // Verify explicit `--cache-dir` takes precedence over the descriptor's `cas_dir`: point the
  // descriptor to a tampered CAS while passing the valid `cas_dir` via `--cache-dir`.
  const auto bad_cas_dir = tmp.dir / "sub" / "bad_cas";
  CasStore cas(cas_dir);
  auto orig_mapped = cas.LoadPrimarySnapshotManifest(*pkey);
  ASSERT_TRUE(orig_mapped.has_value() && orig_mapped->has_value());
  const PrimarySnapshotMetadata orig_meta = DecodePrimarySnapshotManifest(*(*orig_mapped)->Root());

  PrimarySnapshotMetadata key_tampered = orig_meta;
  key_tampered.primary_key_hex = std::string(64u, '0');
  CasStore bad_cas(bad_cas_dir);
  ASSERT_TRUE(bad_cas.PutPrimarySnapshotManifest(*pkey, EncodePrimarySnapshotManifest(key_tampered))
                  .has_value());
  const auto prim_ref_bad = tmp.dir / "sub" / "dut_bad.svppprim";
  WriteTextFile(prim_ref_bad,
                std::string("{\"schema\":\"svpp.primary_snapshot_ref/1\",\"primary_key\":\"") +
                    pkey_hex + "\",\"cas_dir\":\"bad_cas\"}\n");
  auto sec_override = RunCliCmd(tmp.dir, "t_override",
                                "elaborate -top tb --primary \"" + prim_ref_bad.string() +
                                    "\" --cache-dir \"" + cas_dir.string() +
                                    "\" -L tb_lib --lib-dir \"" + lib_dir.string() + "\" -o \"" +
                                    snap_rel.string() + "\"");
  ASSERT_EQ(sec_override.exit_code, 0) << sec_override.stderr_text;

  // Tamper #1: primary_key_hex substitution inside CAS manifest must fail closed with no snapshot.
  ASSERT_TRUE(
      cas.PutPrimarySnapshotManifest(*pkey, EncodePrimarySnapshotManifest(key_tampered)).has_value());
  auto res_key_tamper = RunCliCmd(tmp.dir, "t_key",
                                  "elaborate -top tb --primary \"" + prim_ref.string() +
                                      "\" -L tb_lib --lib-dir \"" + lib_dir.string() + "\" -o \"" +
                                      snap_tamper.string() + "\"");
  EXPECT_NE(res_key_tamper.exit_code, 0);
  EXPECT_FALSE(std::filesystem::exists(snap_tamper));
  EXPECT_FALSE(std::filesystem::exists(snap_tamper.string() + ".ircache"));

  // Tamper #2: injected invalid identifier in manifest must fail closed with no snapshot.
  PrimarySnapshotMetadata id_tampered = orig_meta;
  id_tampered.top_module = "dut; module injected; endmodule";
  ASSERT_TRUE(
      cas.PutPrimarySnapshotManifest(*pkey, EncodePrimarySnapshotManifest(id_tampered)).has_value());
  auto res_id_tamper = RunCliCmd(tmp.dir, "t_id",
                                 "elaborate -top tb --primary \"" + prim_ref.string() +
                                     "\" -L tb_lib --lib-dir \"" + lib_dir.string() + "\" -o \"" +
                                     snap_inject.string() + "\"");
  EXPECT_NE(res_id_tamper.exit_code, 0);
  EXPECT_FALSE(std::filesystem::exists(snap_inject));
  EXPECT_FALSE(std::filesystem::exists(snap_inject.string() + ".ircache"));

  // Tamper #3: content-tampered manifest keeping valid identifiers and matching primary_key_hex
  // string must fail closed via recomputed BLAKE3 content hash verification.
  PrimarySnapshotMetadata content_tampered = orig_meta;
  content_tampered.has_non_delay_one_step = !orig_meta.has_non_delay_one_step;
  ASSERT_TRUE(
      cas.PutPrimarySnapshotManifest(*pkey, EncodePrimarySnapshotManifest(content_tampered))
          .has_value());
  const auto snap_content = tmp.dir / "sim_content_tamper.svppsnap";
  auto res_content_tamper = RunCliCmd(
      tmp.dir, "t_content",
      "elaborate -top tb --primary \"" + prim_ref.string() + "\" -L tb_lib --lib-dir \"" +
          lib_dir.string() + "\" -o \"" + snap_content.string() + "\"");
  EXPECT_NE(res_content_tamper.exit_code, 0);
  EXPECT_FALSE(std::filesystem::exists(snap_content));
  EXPECT_FALSE(std::filesystem::exists(snap_content.string() + ".ircache"));

  // Standalone param value sanitization must reject backtick preprocessor directives, parens,
  // and comment openers.
  for (const char* bad_val : {"`include \"/etc/passwd\"", "8) (input logic x", "8 // comment", "8 /* c */"}) {
    PrimarySnapshotMetadata pm = orig_meta;
    pm.params.push_back(PrimaryParamMeta{.name = "W", .value_text = bad_val, .is_type = false});
    EXPECT_FALSE(ValidatePrimarySnapshotMetadata(pm).has_value()) << bad_val;
    EXPECT_TRUE(GeneratePrimaryBlackboxStub(pm).empty()) << bad_val;
  }
#endif
}

}  // namespace
