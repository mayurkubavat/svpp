/**
 * @file svpp_packed_slice_clip_test.cpp
 * @brief Adversarial regression suite for recursive `BitSliceTarget::parent` clip intersection,
 *        all runtime clipped write paths (procedural, SV function locals, `ref` parameters,
 *        fallback continuous assigns, `force`/`release`, X-Prop unknown-index sweeps),
 *        IR cache v5 round-trip, and BTOR2 SEC `CastIrExpr::self_determined_operand` lowering.
 */
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;

std::string RunAndCaptureStdout(std::string_view sv_source, sim::RunOptions opts = {}) {
  auto compiled =
      frontend::CompileStringWithDiagnostics("packed_slice_clip.sv", std::string(sv_source));
  EXPECT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  if (compiled.diagnostics.HasErrors() || !compiled.design.has_value()) {
    return {};
  }
  sim::Kernel kernel(*compiled.design, opts);
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.has_value() ? res->stdout_text : std::string{};
}

// =============================================================================
// 1. 3-level nested dynamic clip intersection & single-eval impure index
// =============================================================================

TEST(PackedSliceClipTest, ThreeLevelNestedDynamicClipAndImpureIndex) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  typedef struct packed {
    logic [15:0]      hdr;
    logic [0:3][15:0] lanes;
    logic [5:2][7:0]  nz;
    logic [7:0]       trl;
  } pkt_t;

  pkt_t p;
  logic [1:0][1:0][7:0] a3d;
  int idx, k, di;
  int calls;

  function automatic int get_idx();
    calls = calls + 1;
    return 0;
  endfunction

  initial begin
    p = '0;
    p.hdr = 16'hA55A;
    p.trl = 8'h5A;

    // Upper partial overlap: [40,104) -> [88,120) -> clip [88,104) -> bit 108 OOB -> EMPTY
    idx = 0;
    p.lanes[idx -: 2][20] = 1'b1;

    // Non-zero LSB upper partial overlap: [8,40) -> [32,48) -> clip [32,40) -> bit 42 OOB -> EMPTY
    k = 5;
    p.nz[k +: 2][10] = 1'b1;

    // Lower partial overlap: [40,104) -> [24,56) -> clip [40,56) -> bit 44 -> p.lanes[3][4] = 1
    idx = 3;
    p.lanes[idx +: 2][20] = 1'b1;

    // 3D packed empty intermediate clip: [0,16) -> [24,40) -> clip [24,16) EMPTY -> a3d[1] safe
    a3d = 32'h1122_3344;
    di = 0;
    a3d[di][3 +: 2][10] = 1'b1;

    // Impure index must be evaluated exactly ONCE and clipped to empty
    calls = 0;
    a3d[get_idx()][4] = 8'hFF;

    $display("%h|%h|%h|%h|%h|%h|%0d",
             p.hdr, p.lanes[0], p.lanes[3], p.nz, p.trl, a3d, calls);
  end
endmodule
)");
  EXPECT_EQ(out, "a55a|0000|0010|00000000|5a|11223344|1\n");
}

// =============================================================================
// 2. SV function local clipped slice (`ExecSyncStmt` -> `WriteLocalLval`)
// =============================================================================

TEST(PackedSliceClipTest, FunctionLocalClippedSliceWrite) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  typedef struct packed {
    logic [15:0]      hdr;
    logic [0:3][15:0] lanes;
    logic [7:0]       trl;
  } pkt_t;

  function automatic logic [15:0] run_local_clip(input int idx);
    logic [1:0][7:0] loc;
    pkt_t lp;
    loc = 16'h55AA;
    loc[1][3 -: 8] = 8'hC3;
    lp = '0;
    lp.hdr = 16'hBEEF;
    lp.trl = 8'h77;
    lp.lanes[idx -: 2][20] = 1'b1;
    lp.lanes[3 +: 2][20] = 1'b1;
    if (lp.hdr !== 16'hBEEF || lp.lanes[3] !== 16'h0010 || lp.trl !== 8'h77)
      return 16'hDEAD;
    return loc;
  endfunction

  logic [15:0] res;
  initial begin
    res = run_local_clip(0);
    $display("%h", res);
  end
endmodule
)");
  EXPECT_EQ(out, "5caa\n");
}

// =============================================================================
// 3. `ref` parameter clipped slice (`WriteRefBinding`)
// =============================================================================

TEST(PackedSliceClipTest, RefParamClippedSliceWrite) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  typedef struct packed {
    logic [15:0]      hdr;
    logic [0:3][15:0] lanes;
    logic [7:0]       trl;
  } pkt_t;

  task automatic poke_a2(ref logic [1:0][7:0] r);
    r[1][3 -: 8] = 8'hC3;
  endtask

  task automatic poke_pkt(ref pkt_t rp, input int idx);
    rp.lanes[idx -: 2][20] = 1'b1;
    rp.lanes[3 +: 2][20] = 1'b1;
  endtask

  logic [1:0][7:0] a2;
  pkt_t p;

  initial begin
    a2 = 16'h55AA;
    poke_a2(a2);
    p = '0;
    p.hdr = 16'h1234;
    p.trl = 8'h99;
    poke_pkt(p, 0);
    $display("%h|%h|%h|%h", a2, p.hdr, p.lanes[3], p.trl);
  end
endmodule
)");
  EXPECT_EQ(out, "5caa|1234|0010|99\n");
}

// =============================================================================
// 4. Fallback continuous assign clipped slice (`EvalCombinationalIntoLog`)
// =============================================================================

TEST(PackedSliceClipTest, FallbackContinuousAssignClippedSlice) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  logic [1:0][7:0] a2 = 16'h55AA;
  logic [1:0][7:0] b2 = 16'h55AA;
  logic [7:0] in_b;

  function automatic logic [7:0] get_byte(input logic [7:0] x);
    return x;
  endfunction

  assign a2[1][3 -: 8] = get_byte(in_b);
  assign b2[1][3 -: 8] = in_b;

  initial begin
    in_b = 8'hC3;
    #1;
    $display("%h|%h", a2, b2);
    in_b = 8'h96;
    #1;
    $display("%h|%h", a2, b2);
  end
endmodule
)");
  EXPECT_EQ(out, "5caa|5caa\n59aa|59aa\n");
}

// =============================================================================
// 5. `force` / `release` clipped slice (`ApplySvForce` / `ApplySvRelease`)
// =============================================================================

TEST(PackedSliceClipTest, ForceAndReleaseClippedSlice) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  logic [1:0][7:0] a2;
  logic [7:0] dyn_b;

  initial begin
    a2 = 16'h55AA;
    dyn_b = 8'hE1;
    force a2[1][3 -: 8] = 8'hC3;
    #1;
    $display("F1=%h", a2);
    a2 = 16'h1122;
    #1;
    $display("F2=%h", a2);
    force a2[0][10 +: 4] = 4'hF;
    #1;
    $display("F3=%h", a2);
    release a2[1][3 -: 8];
    a2 = 16'h7788;
    #1;
    $display("R1=%h", a2);
    force a2[1][3 -: 8] = dyn_b;
    #1;
    $display("DF1=%h", a2);
    dyn_b = 8'hA5;
    #1;
    $display("DF2=%h", a2);
    release a2[1][3 -: 8];
  end
endmodule
)");
  EXPECT_EQ(out, "F1=5caa\nF2=1c22\nF3=1c22\nR1=7788\nDF1=7e88\nDF2=7a88\n");
}

// =============================================================================
// 6. Clipped X-Prop (`xmerge` & `tmerge`) unknown-index writes
// =============================================================================

TEST(PackedSliceClipTest, XPropUnknownIndexClippedWrite) {
  constexpr std::string_view kSv = R"(
module top;
  typedef struct packed {
    logic [15:0]      hdr;
    logic [0:3][15:0] lanes;
    logic [5:2][7:0]  nz;
    logic [7:0]       trl;
  } pkt_t;

  pkt_t p, pn, p_ones;
  logic [1:0] x_idx;

  initial begin
    pkt_t lp;
    p      = '{hdr: 16'hA55A, lanes: 64'h0,                 nz: 32'h1234_5678, trl: 8'h5A};
    pn     = '{hdr: 16'hBEEF, lanes: 64'h0,                 nz: 32'h8765_4321, trl: 8'h3C};
    p_ones = '{hdr: 16'hCAFE, lanes: 64'hFFFF_FFFF_FFFF_FFFF, nz: 32'hCAFE_BABE, trl: 8'hA5};
    lp     = '{hdr: 16'h1357, lanes: 64'h0,                 nz: 32'h2468_ACE0, trl: 8'h69};
    x_idx  = 2'bxx;

    p.lanes[x_idx]      = 16'h1234;
    pn.lanes[x_idx]    <= 16'h1234;
    p_ones.lanes[x_idx] = 16'hFFFF;
    lp.lanes[x_idx]     = 16'h1234;
    #1;
    $display("B:%h|%h|%h|%h", p.hdr, p.lanes, p.nz, p.trl);
    $display("N:%h|%h|%h|%h", pn.hdr, pn.lanes, pn.nz, pn.trl);
    $display("O:%h|%h|%h|%h", p_ones.hdr, p_ones.lanes, p_ones.nz, p_ones.trl);
    $display("L:%h|%h|%h|%h", lp.hdr, lp.lanes, lp.nz, lp.trl);
  end
endmodule
)";

  sim::RunOptions xm_opts;
  xm_opts.xprop.mode = sim::XPropMode::kXMerge;
  const std::string xm_out = RunAndCaptureStdout(kSv, xm_opts);
  EXPECT_EQ(xm_out,
            "B:a55a|xxxxxxxxxxxxxxxx|12345678|5a\n"
            "N:beef|xxxxxxxxxxxxxxxx|87654321|3c\n"
            "O:cafe|xxxxxxxxxxxxxxxx|cafebabe|a5\n"
            "L:1357|xxxxxxxxxxxxxxxx|2468ace0|69\n");

  sim::RunOptions tm_opts;
  tm_opts.xprop.mode = sim::XPropMode::kTMerge;
  const std::string tm_out = RunAndCaptureStdout(kSv, tm_opts);
  EXPECT_EQ(tm_out,
            "B:a55a|xxxxxxxxxxxxxxxx|12345678|5a\n"
            "N:beef|xxxxxxxxxxxxxxxx|87654321|3c\n"
            "O:cafe|ffffffffffffffff|cafebabe|a5\n"
            "L:1357|xxxxxxxxxxxxxxxx|2468ace0|69\n");
}

// =============================================================================
// 7. IR cache v5 round-trip (`CastIrExpr::self_determined_operand` + `BitSliceTarget::parent`)
// =============================================================================

TEST(PackedSliceClipTest, IrCacheV5RoundTripSelfDetCastAndRecursiveSliceParent) {
  constexpr std::string_view kSv = R"(
module top;
  typedef struct packed {
    logic [15:0]      hdr;
    logic [0:3][15:0] lanes;
    logic [5:2][7:0]  nz;
    logic [7:0]       trl;
  } pkt_t;

  pkt_t p;
  logic [1:0][1:0][7:0] a3d;
  logic [3:0][7:0] bus;
  logic [1:0] sel;
  logic [7:0] picked;
  int idx, di;

  initial begin
    bus = 32'hD0C1_B2A3;
    sel = 2'b01;
    picked = bus[~sel];  // ~2'b01 == 2'b10 (unsigned +2, NOT -2) -> bus[2] == 8'hC1

    p = '0;
    p.hdr = 16'hA55A;
    p.trl = 8'h5A;
    idx = 0;
    p.lanes[idx -: 2][20] = 1'b1;
    idx = 3;
    p.lanes[idx +: 2][20] = 1'b1;

    a3d = 32'h1122_3344;
    di = 0;
    a3d[di][3 +: 2][10] = 1'b1;

    $display("%h|%h|%h|%h|%h", picked, p.hdr, p.lanes[3], p.trl, a3d);
  end
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("cache_slice_v5.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors());
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel orig_kernel(*compiled.design);
  auto orig_res = orig_kernel.Run();
  ASSERT_TRUE(orig_res.has_value()) << orig_res.error().message;
  EXPECT_EQ(orig_res->stdout_text, "c1|a55a|0010|5a|11223344\n");

  const std::filesystem::path cache_path =
      std::filesystem::temp_directory_path() / "svpp_packed_slice_clip_v5_test.svir";
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);

  auto saved = sim::SaveSimDesignCache(*compiled.design, cache_path, "packed_slice_v5_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().message;
  EXPECT_EQ(saved->schema_version, sim::kIrCacheSchemaVersion);

  sim::IrCacheMetadata loaded_meta;
  auto loaded = sim::LoadSimDesignCache(cache_path, "packed_slice_v5_fp", &loaded_meta);
  std::filesystem::remove(cache_path, ec);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  EXPECT_EQ(loaded_meta.schema_version, sim::kIrCacheSchemaVersion);

  sim::Kernel cached_kernel(*loaded);
  auto cached_res = cached_kernel.Run();
  ASSERT_TRUE(cached_res.has_value()) << cached_res.error().message;
  EXPECT_EQ(cached_res->stdout_text, orig_res->stdout_text);
}

// =============================================================================
// 8. BTOR2 SEC lowering (`CastIrExpr::self_determined_operand = true`)
// =============================================================================

TEST(PackedSliceClipTest, Btor2SecCastSelfDeterminedNoSignExtend) {
  constexpr std::string_view kSv = R"(
module top(
  input  logic [3:0][7:0] bus,
  input  logic [1:0]      sel,
  output logic [7:0]      y,
  output logic [7:0]      y2
);
  assign y  = bus[~sel];
  assign y2 = bus[~(sel + 2'd1)];
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("btor2_selfdet.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors());
  ASSERT_TRUE(compiled.design.has_value());

  auto btor = sim::EmitBtor2SecMiter(*compiled.design, /*specialize_two_state=*/false,
                                     /*inject_mutant=*/false);
  ASSERT_TRUE(btor.has_value()) << btor.error().message;

  // Verify `~sel` and `~(sel + 2'd1)` are evaluated at their self-determined 2-bit width and
  // zero-extended (`uext`), never widened to 64 bits before bitwise NOT and never sign-extended.
  std::string sort2_id;
  std::string sort64_id;
  uint32_t count_2bit_not = 0u;
  bool found_64bit_not = false;
  bool found_uext = false;
  bool found_sext = false;
  std::istringstream iss(*btor);
  std::string line;
  while (std::getline(iss, line)) {
    std::istringstream ls(line);
    std::string id, op, arg1, arg2;
    ls >> id >> op >> arg1 >> arg2;
    if (op == "sort" && arg1 == "bitvec" && arg2 == "2") {
      sort2_id = id;
    } else if (op == "sort" && arg1 == "bitvec" && arg2 == "64") {
      sort64_id = id;
    } else if (op == "not") {
      if (!sort2_id.empty() && arg1 == sort2_id) {
        ++count_2bit_not;
      } else if (!sort64_id.empty() && arg1 == sort64_id) {
        found_64bit_not = true;
      }
    } else if (op == "uext") {
      found_uext = true;
    } else if (op == "sext") {
      found_sext = true;
    }
  }
  EXPECT_FALSE(sort2_id.empty()) << *btor;
  EXPECT_GE(count_2bit_not, 2u) << *btor;
  EXPECT_FALSE(found_64bit_not) << *btor;
  EXPECT_TRUE(found_uext) << *btor;
  EXPECT_FALSE(found_sext) << *btor;
}

TEST(PackedSliceClipTest, Btor2SecWideIndexedPartSelectAndNonZeroBaseLsb) {
  {
    constexpr std::string_view kSvWide = R"(
module top_wide(
  input  logic [127:0] v,
  input  logic [6:0]   i,
  output logic [7:0]   y
);
  assign y = v[i -: 8];
endmodule
)";
    auto compiled =
        frontend::CompileStringWithDiagnostics("btor2_wide_slice.sv", std::string(kSvWide));
    ASSERT_FALSE(compiled.diagnostics.HasErrors());
    ASSERT_TRUE(compiled.design.has_value());

    auto btor = sim::EmitBtor2SecMiter(*compiled.design, /*specialize_two_state=*/false,
                                       /*inject_mutant=*/false);
    ASSERT_TRUE(btor.has_value()) << btor.error().message;

    std::string sort64_id;
    std::string sort128_id;
    std::string neg7_64_id;
    bool found_sext_neg7_to_128 = false;
    bool found_bad_pos_128_const = false;
    std::istringstream iss(*btor);
    std::string line;
    while (std::getline(iss, line)) {
      std::istringstream ls(line);
      std::string id, op, a1, a2, a3;
      ls >> id >> op >> a1 >> a2 >> a3;
      if (op == "sort" && a1 == "bitvec" && a2 == "64") {
        sort64_id = id;
      } else if (op == "sort" && a1 == "bitvec" && a2 == "128") {
        sort128_id = id;
      } else if (op == "constd" && a2 == "18446744073709551609") {
        if (!sort64_id.empty() && a1 == sort64_id) {
          neg7_64_id = id;
        } else if (!sort128_id.empty() && a1 == sort128_id) {
          found_bad_pos_128_const = true;
        }
      } else if (op == "sext" && !sort128_id.empty() && a1 == sort128_id && !neg7_64_id.empty() &&
                 a2 == neg7_64_id && a3 == "64") {
        found_sext_neg7_to_128 = true;
      }
    }
    EXPECT_FALSE(found_bad_pos_128_const) << *btor;
    EXPECT_TRUE(found_sext_neg7_to_128) << *btor;
  }

  {
    constexpr std::string_view kSvNz = R"(
module top_nz(
  input  logic [20:17] v,
  input  logic [3:0]   i,
  output logic         y
);
  assign y = v[i];
endmodule
)";
    auto compiled = frontend::CompileStringWithDiagnostics("btor2_nz_base.sv", std::string(kSvNz));
    ASSERT_FALSE(compiled.diagnostics.HasErrors());
    ASSERT_TRUE(compiled.design.has_value());

    auto btor = sim::EmitBtor2SecMiter(*compiled.design, /*specialize_two_state=*/false,
                                       /*inject_mutant=*/false);
    ASSERT_TRUE(btor.has_value()) << btor.error().message;

    std::string sort4_id;
    std::string sort64_id;
    bool found_64_const_17 = false;
    bool found_4_const_1 = false;
    std::istringstream iss(*btor);
    std::string line;
    while (std::getline(iss, line)) {
      std::istringstream ls(line);
      std::string id, op, a1, a2;
      ls >> id >> op >> a1 >> a2;
      if (op == "sort" && a1 == "bitvec" && a2 == "4") {
        sort4_id = id;
      } else if (op == "sort" && a1 == "bitvec" && a2 == "64") {
        sort64_id = id;
      } else if (op == "constd") {
        if (!sort64_id.empty() && a1 == sort64_id && a2 == "17") {
          found_64_const_17 = true;
        }
        if (!sort4_id.empty() && a1 == sort4_id && a2 == "1") {
          found_4_const_1 = true;
        }
      }
    }
    EXPECT_TRUE(found_64_const_17) << *btor;
    EXPECT_FALSE(found_4_const_1) << *btor;
  }
}

// =============================================================================
// 9. Scale regression: O(1) lowerer indices across 1,024 leaf scopes + 32 classes
// =============================================================================

TEST(PackedSliceClipTest, LowererScaleIndexesAvoidQuadraticScopeScans) {
  std::string sv = R"(
interface scale_if;
  logic [15:0] bus_data;
endinterface

package scale_pkg;
  typedef string key_t;
  typedef logic [15:0] word_t;

  interface class i_worker;
    pure virtual function int compute(int x);
  endclass

  class worker_impl implements i_worker;
    int bias;
    int lut[key_t];
    virtual scale_if vif;
    logic [1:0] mode_v;
    covergroup cg_worker;
      cp_mode : coverpoint mode_v {
        bins b0 = {2'd0};
        bins b1 = {2'd1};
        bins b2 = {2'd2};
        bins b3 = {2'd3};
      }
    endgroup

    function new(int b, virtual scale_if v);
      bias = b;
      vif = v;
      mode_v = 2'd0;
      cg_worker = new();
    endfunction

    static function int tag();
      return 77;
    endfunction

    virtual function int compute(int x);
      return x + bias;
    endfunction

    function void put_key(key_t k, int val);
      lut[k] = val;
    endfunction

    function int get_key(key_t k);
      return lut[k];
    endfunction

    function void drive_if(word_t w);
      vif.bus_data = w;
    endfunction

    function word_t read_if();
      return vif.bus_data;
    endfunction
  endclass

  typedef worker_impl worker_alias_t;
)";

  for (int i = 0; i < 30; ++i) {
    const std::string cname = "cls_" + std::to_string(i);
    sv += "  class " + cname + ";\n";
    sv += "    int id;\n";
    sv += "    worker_impl w;\n";
    sv += "    int tbl[key_t];\n";
    sv += "    function new(int v, worker_impl wi);\n";
    sv += "      id = v;\n";
    sv += "      w = wi;\n";
    sv += "    endfunction\n";
    sv += "    function " + cname + " combine(" + cname + " other, word_t addend);\n";
    sv += "      " + cname + " r;\n";
    sv += "      r = new(id + other.id + addend, w);\n";
    sv += "      return r;\n";
    sv += "    endfunction\n";
    sv += "  endclass\n";
  }

  sv += R"(
endpackage

module leaf_cell(
  input  logic [15:0] in_v,
  output logic [15:0] out_v
);
  typedef logic [15:0] leaf_word_t;
  leaf_word_t tmp;
  assign tmp = in_v ^ 16'h005A;
  assign out_v = tmp;
endmodule

module aux_root;
  logic [15:0] aux_cfg = 16'h002A;
  logic [15:0] aux_ack = 16'h0000;
endmodule

module xmr_probe;
  logic [15:0] seen;
  initial begin
    #1;
    seen = top_main.top_bias + $root.aux_root.aux_cfg;
    $root.aux_root.aux_ack = seen;
    aux_root.aux_cfg = seen + 16'd1;
  end
endmodule

module top_main;
  import scale_pkg::*;

  scale_if u_if();
  logic [15:0] top_bias = 16'd7;
  logic [15:0] bus_in = 16'h1200;
  logic [15:0] leaf_out [0:1023];

  generate
    for (genvar g = 0; g < 1024; g = g + 1) begin : gen_leaf
      leaf_cell u_leaf(.in_v(bus_in), .out_v(leaf_out[g]));
    end
  endgenerate

  xmr_probe u_probe();

  logic [1:0] top_ev_v = 2'd0;
  covergroup cg_top;
    cp_t : coverpoint top_ev_v {
      bins low = {2'd0, 2'd1};
      bins high = {2'd2, 2'd3};
    }
  endgroup
  cg_top u_cg;

  initial begin
    worker_impl w;
    i_worker iw;
    cls_0 c0a, c0b, c0c;
    cls_29 c29a, c29b, c29c;
    int sum_out;

    u_cg = new();
    top_ev_v = 2'd1;
    u_cg.sample();
    top_ev_v = 2'd3;
    u_cg.sample();

    w = new(10, u_if);
    iw = w;
    w.put_key("alpha", 123);
    w.drive_if(16'hBEEF);
    w.mode_v = 2'd2;
    w.cg_worker.sample();

    c0a = new(3, w);
    c0b = new(4, w);
    c0c = c0a.combine(c0b, 16'd5);
    c29a = new(20, w);
    c29b = new(22, w);
    c29c = c29a.combine(c29b, 16'd8);

    #2;
    sum_out = leaf_out[0] + leaf_out[511] + leaf_out[1023];
    $display("%0d|%0d|%0d|%0d|%h|%0d|%0d|%h|%0d|%0d",
             iw.compute(5),
             w.get_key("alpha"),
             worker_alias_t::tag(),
             c0c.id,
             w.read_if(),
             c29c.id,
             sum_out,
             leaf_out[1023],
             $root.aux_root.aux_ack,
             aux_root.aux_cfg);
  end
endmodule
)";

  const auto t0 = std::chrono::steady_clock::now();
  frontend::CompileOptions opts;
  opts.features.enable_coverage = true;
  auto compiled = frontend::CompileStringWithDiagnostics("lower_scale_1024.sv", sv, opts);
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());
  EXPECT_GE(compiled.design->scopes.size(), 1028u);

  struct StubCov final : sim::CoverageCollector {
    uint32_t next_id = 1u;
    uint32_t samples = 0u;
    Status RegisterCovergroup(const ir::CovergroupIR&) noexcept override { return OkStatus(); }
    Result<uint32_t> Instantiate(std::string_view, std::string_view) noexcept override {
      return next_id++;
    }
    Result<std::vector<sim::IllegalBinHit>> Sample(
        uint32_t, uint64_t, std::span<const sim::SamplePointValue>) noexcept override {
      ++samples;
      return std::vector<sim::IllegalBinHit>{};
    }
    void Start(uint32_t) noexcept override {}
    void Stop(uint32_t) noexcept override {}
    double GetInstCoverage(uint32_t) const noexcept override { return 0.0; }
    double GetTypeCoverage(std::string_view) const noexcept override { return 0.0; }
    double GetTotalCoverage() const noexcept override { return 0.0; }
    Status SetDbName(std::string_view) noexcept override { return OkStatus(); }
    Status SaveUcis(std::string_view) const noexcept override { return OkStatus(); }
    Result<uint64_t> LoadUcis(std::string_view) noexcept override { return 0u; }
    sim::CoverageReport BuildReport() const noexcept override { return {}; }
    std::shared_ptr<const sim::CoverageSnapshotData> CaptureSnapshot() const noexcept override {
      return nullptr;
    }
    void RestoreSnapshot(
        const std::shared_ptr<const sim::CoverageSnapshotData>&) noexcept override {}
  };
  StubCov cov;
  sim::Kernel kernel(*compiled.design);
  kernel.SetCoverageCollector(&cov);
  auto res = kernel.Run();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text, "15|123|77|12|beef|50|14094|125a|49|50\n");
  EXPECT_GE(cov.samples, 1u);
  EXPECT_LT(elapsed_ms, 15000);
}

TEST(PackedSliceClipTest, NettypeResolutionFnValidatedPerParentScope) {
  constexpr std::string_view kSv = R"(
module leaf;
  nettype real wreal_nt with resolve_fn;
endmodule

module good_parent;
  function automatic real resolve_fn(input real drivers[]);
    return 0.0;
  endfunction
  leaf u_ok();
endmodule

module bad_parent;
  leaf u_bad();
endmodule

module top;
  good_parent g();
  bad_parent  b();
endmodule
)";
  auto compiled = frontend::CompileStringWithDiagnostics("nettype_parent_val.sv", std::string(kSv));
  ASSERT_TRUE(compiled.diagnostics.HasErrors());
  ASSERT_FALSE(compiled.diagnostics.Empty());
  EXPECT_NE(compiled.diagnostics.Diagnostics().front().message.find("resolve_fn"),
            std::string::npos)
      << compiled.diagnostics.Diagnostics().front().message;
}

TEST(PackedSliceClipTest, TwoStateVectorOobAndUnknownIndexReturnsZeroAcrossTiersAndCache) {
  constexpr std::string_view kSv = R"(
module top;
  bit   [7:0] b_sig = 8'hA5;
  logic [7:0] l_sig = 8'hA5;
  logic [3:0] xidx  = 4'b0x00;
  int         neg   = -2;
  int         oob   = 10;
  logic [3:0] w_b_x, w_b_oob, w_b_part, w_l_x;
  logic       w_b_bit, w_l_bit;
  assign w_b_x    = b_sig[xidx +: 4];
  assign w_b_oob  = b_sig[oob  +: 4];
  assign w_b_part = b_sig[neg  +: 4];
  assign w_l_x    = l_sig[xidx +: 4];
  assign w_b_bit  = b_sig[oob];
  assign w_l_bit  = l_sig[oob];
  initial begin
    automatic bit [7:0] b_loc = 8'hA5;
    #1;
    $display("SIG bx=%b boob=%b bpart=%b lx=%b bbit=%b lbit=%b LOC bx=%b bpart=%b",
             w_b_x, w_b_oob, w_b_part, w_l_x, w_b_bit, w_l_bit,
             b_loc[xidx +: 4], b_loc[neg +: 4]);
    $finish;
  end
endmodule
)";
  auto compiled = frontend::CompileStringWithDiagnostics("two_state_oob.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors());
  ASSERT_TRUE(compiled.design.has_value());

  const std::string expected =
      "SIG bx=0000 boob=0000 bpart=0100 lx=xxxx bbit=0 lbit=x LOC bx=0000 bpart=0100\n";
  sim::Kernel k_orig(*compiled.design);
  auto r_orig = k_orig.Run();
  ASSERT_TRUE(r_orig.has_value()) << r_orig.error().message;
  EXPECT_EQ(r_orig->stdout_text, expected);

  const std::filesystem::path cache_path =
      std::filesystem::temp_directory_path() / "svpp_two_state_slice_v12.svir";
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);
  auto saved = sim::SaveSimDesignCache(*compiled.design, cache_path, "two_state_v12_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().message;
  EXPECT_EQ(saved->schema_version, sim::kIrCacheSchemaVersion);

  auto loaded = sim::LoadSimDesignCache(cache_path, "two_state_v12_fp");
  std::filesystem::remove(cache_path, ec);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  sim::Kernel k_cached(*loaded);
  auto r_cached = k_cached.Run();
  ASSERT_TRUE(r_cached.has_value()) << r_cached.error().message;
  EXPECT_EQ(r_cached->stdout_text, expected);

  sim::Kernel k_par(*compiled.design,
                    sim::RunOptions{.backend = sim::BackendKind::kCpuParallel, .threads = 2u});
  auto r_par = k_par.Run();
  ASSERT_TRUE(r_par.has_value()) << r_par.error().message;
  EXPECT_EQ(r_par->stdout_text, expected);
}

TEST(PackedSliceClipTest, MixedPackedStructTwoStateFieldAndUnpackedStructFieldSlices) {
  constexpr std::string_view kSv = R"(
module top;
  typedef struct packed {
    logic [7:0] a;
    bit   [7:0] b;
  } mix_t;
  typedef struct packed {
    bit [7:0] hi;
    bit [7:0] lo;
  } p2_t;
  typedef struct {
    bit [1:0][7:0] bytes;
    bit [7:0] arr[2];
  } ubox_t;

  mix_t m;
  p2_t p2;
  ubox_t u;
  logic [3:0] xidx = 4'b0x00;
  int oob = 9;
  int neg = -2;
  initial begin
    m = 16'hxxxx;
    p2 = 16'h5AA5;
    u.bytes = 16'h5AA5;
    u.arr[0] = 8'hA5;
    u.arr[1] = 8'h5A;
    #1;
    $display("MIX_B=%b P2_X=%b P2_PART=%b BYTES_OOB=%b ARR_OOB=%b ARR_X=%b",
             m.b, p2.lo[xidx +: 4], p2.lo[neg +: 4], u.bytes[oob], u.arr[0][oob], u.arr[0][xidx]);
    $finish;
  end
endmodule
)";
  auto compiled = frontend::CompileStringWithDiagnostics("mixed_struct_2s.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors());
  ASSERT_TRUE(compiled.design.has_value());

  sim::Kernel k(*compiled.design);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_EQ(res->stdout_text,
            "MIX_B=xxxxxxxx P2_X=0000 P2_PART=0100 BYTES_OOB=00000000 ARR_OOB=0 ARR_X=0\n");
}

}  // namespace
