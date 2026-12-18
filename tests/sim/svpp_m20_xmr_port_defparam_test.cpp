// =============================================================================
// svpp_m20_xmr_port_defparam_test.cpp — Wave 1 Matrix M20 (ConfigBindHier) Part 2
//   Features 4..7 × Contexts 0..3 = 16 corners:
//     F4: upward_xmr_root        (SV-23.8-UPWARD-XMR)
//     F5: inout_ref_collapse     (SV-23.3-INOUT-REF-COLLAPSE)
//     F6: inst_iface_array_slice (SV-27.5-GEN-ARRAY-SLICE)
//     F7: defparam_param_order   (SV-23.10-DEFPARAM-PRECEDENCE)
// =============================================================================

#include <gtest/gtest.h>

#include <atomic>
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
           ("svpp_m20_p2_" + std::string(tag) + "_" + std::to_string(id));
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
  auto design = CompileString("m20_p2_test.sv", std::string(src), copts);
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

class SvppM20XmrPortDefparamTest : public ::testing::Test {};

// =============================================================================
// Feature 4: upward_xmr_root (SV-23.8-UPWARD-XMR)
// =============================================================================

TEST_F(SvppM20XmrPortDefparamTest, F4C0_UpwardXmrRoot_FlatRtl) {
  constexpr std::string_view kSv = R"sv(
    int unit_seed = 7;
    function automatic int unit_bump(input int x);
      return x + unit_seed;
    endfunction

    module leaf;
      logic [7:0] observed;
      initial begin
        #1;
        // Upward XMR by module name (`mid`) and `$root` path + `$unit` function!
        observed = mid.mid_cfg + $root.top.top_bias;
        $root.top.u_mid.u_leaf_ack = 8'hA5;
        $display("F4C0 obs=%0d unit=%0d", observed, unit_bump(10));
      end
    endmodule

    module mid;
      logic [7:0] mid_cfg = 8'd20;
      logic [7:0] u_leaf_ack = 8'h00;
      leaf u_leaf();
    endmodule

    module top;
      logic [7:0] top_bias = 8'd5;
      mid u_mid();
      initial begin
        #3;
        $display("F4C0_ACK=%0h", $root.top.u_mid.u_leaf_ack);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "F4C0 obs=25 unit=17\n"
            "F4C0_ACK=a5\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F4C1_UpwardXmrRoot_NestedGenerate) {
  constexpr std::string_view kSv = R"sv(
    module leaf #(parameter int ID = 0);
      logic [7:0] val;
      initial begin
        #1;
        val = top.base_val + ID[7:0];
      end
    endmodule

    module top;
      logic [7:0] base_val = 8'd40;

      for (genvar r = 0; r < 2; r = r + 1) begin : gen_r
        logic [7:0] local_tag;
        assign local_tag = 8'd100 + r[7:0];
        if (1) begin : gen_c
          leaf #(.ID(r)) u_leaf();
        end
      end

      // Unnamed generate construct 2 -> `genblk2[0]`
      for (genvar k = 0; k < 1; k = k + 1) begin
        leaf #(.ID(9)) u_anon();
      end

      initial begin
        #3;
        $display("F4C1 r0=%0d r1=%0d ltag=%0d anon=%0d",
                 top.gen_r[0].gen_c.u_leaf.val,
                 $root.top.gen_r[1].gen_c.u_leaf.val,
                 top.gen_r[1].local_tag,
                 $root.top.genblk2[0].u_anon.val);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F4C1 r0=40 r1=41 ltag=101 anon=49\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F4C2_UpwardXmrRoot_MultiLibrary) {
  ScopedTempDir tmp("f4c2");
  tmp.WriteFile("lib_a/mid.sv", R"sv(
    module leaf;
      initial begin
        #1;
        // Upward XMR via logical module name `mid` works even when `mid` came from `lib_a`!
        $display("F4C2_A cfg=%0d root=%0d", mid.cfg, $root.top.global_k);
      end
    endmodule

    module mid;
      logic [7:0] cfg = 8'd11;
      leaf u_l();
    endmodule
  )sv");
  tmp.WriteFile("lib_b/mid.sv", R"sv(
    module leaf_b;
      initial begin
        #2;
        $display("F4C2_B cfg=%0d root=%0d", mid.cfg, $root.top.global_k);
      end
    endmodule

    module mid;
      logic [7:0] cfg = 8'd22;
      leaf_b u_l();
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      logic [7:0] global_k = 8'd7;
      mid u_a();
      mid u_b();
      initial #5 $finish;
    endmodule

    config cfg_xmr_ml;
      design top;
      default liblist lib_a;
      instance top.u_b use lib_b.mid;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library lib_a lib_a/mid.sv;
    library lib_b lib_b/mid.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.config_name = "cfg_xmr_ml";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "F4C2_A cfg=11 root=7\n"
            "F4C2_B cfg=22 root=7\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F4C3_UpwardXmrRoot_ParameterizedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module sub #(parameter int W = 8);
      localparam int DOUBLE_W = W * 2;
      logic [W-1:0] data;
      initial begin
        #1;
        data = W'(top.SEED + W);
      end
    endmodule

    module top;
      localparam int SEED = 100;
      sub #(.W(8))  u8();
      sub #(.W(16)) u16();
      initial begin
        #3;
        $display("F4C3 d8=%0d w8=%0d d16=%0d dw16=%0d",
                 u8.data, u8.W, $root.top.u16.data, $root.top.u16.DOUBLE_W);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F4C3 d8=108 w8=8 d16=116 dw16=32\n");
}

// =============================================================================
// Feature 5: inout_ref_collapse (SV-23.3-INOUT-REF-COLLAPSE)
// =============================================================================

TEST_F(SvppM20XmrPortDefparamTest, F5C0_InoutRefCollapse_FlatRtl) {
  constexpr std::string_view kSv = R"sv(
    module io_leaf(
      inout wire [7:0] bus,
      input logic drv_en,
      input logic [7:0] drv_val,
      output logic [7:0] obs
    );
      assign bus = drv_en ? drv_val : 8'bz;
      assign obs = bus;
    endmodule

    module io_mid(
      inout wire [7:0] bus,
      input logic drv_en,
      input logic [7:0] drv_val,
      output logic [7:0] obs
    );
      // Wildcard `.*` connection across multi-level hierarchy!
      io_leaf u_leaf(.*);
    endmodule

    module ref_mutator(ref logic [7:0] shared_v, ref int shared_arr[2]);
      initial begin
        #3;
        $display("F5C0_REF_IN v=%0h a0=%0d", shared_v, shared_arr[0]);
        shared_v = 8'hC3;
        shared_arr[1] = 99;
      end
    endmodule

    module top;
      tri1 [7:0] bus;
      logic p_en = 0, c_en = 0;
      logic [7:0] p_val = 8'h5A, c_val = 8'h3C, obs;
      logic [7:0] shared_v = 8'h11;
      int shared_arr[2];

      assign bus = p_en ? p_val : 8'bz;
      io_mid u_mid(.bus(bus), .drv_en(c_en), .drv_val(c_val), .obs(obs));
      ref_mutator u_ref(.shared_v, .shared_arr);

      initial begin
        shared_arr[0] = 42;
        shared_arr[1] = 0;
        #1;  // Neither drives -> tri1 pulls to 0xFF
        $display("F5C0_Z bus=%0h obs=%0h", bus, obs);
        p_en = 1; #1;  // t=2: Parent drives child
        $display("F5C0_P bus=%0h obs=%0h", bus, obs);
        p_en = 0; c_en = 1; #2;  // t=4: Child drives parent; ref_mutator ran at t=3
        $display("F5C0_C bus=%0h obs=%0h ref_v=%0h ref_a1=%0d", bus, obs, shared_v, shared_arr[1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "F5C0_Z bus=ff obs=ff\n"
            "F5C0_P bus=5a obs=5a\n"
            "F5C0_REF_IN v=11 a0=42\n"
            "F5C0_C bus=3c obs=3c ref_v=c3 ref_a1=99\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F5C1_InoutRefCollapse_NestedGenerate) {
  constexpr std::string_view kSv = R"sv(
    module nib_drv(inout wire [3:0] nib, input logic en, input logic [3:0] v);
      assign nib = en ? v : 4'bz;
    endmodule

    module ref_inc(ref logic [7:0] acc);
      initial begin
        #2 acc = acc + 8'd5;
      end
    endmodule

    module top;
      for (genvar g = 0; g < 2; g = g + 1) begin : lane
        if (1) begin : inner
          wire [7:0] gen_bus;
          logic [7:0] gen_acc = 8'd10 + g[7:0];
          nib_drv u_lo(.nib(gen_bus[3:0]), .en(1'b1), .v(4'hA + g[3:0]));
          nib_drv u_hi(.nib(gen_bus[7:4]), .en(1'b1), .v(4'h5 + g[3:0]));
          ref_inc u_ri(.acc(gen_acc));
        end
      end

      initial begin
        #4;
        $display("F5C1 b0=%0h b1=%0h a0=%0d a1=%0d",
                 top.lane[0].inner.gen_bus,
                 top.lane[1].inner.gen_bus,
                 top.lane[0].inner.gen_acc,
                 top.lane[1].inner.gen_acc);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F5C1 b0=5a b1=6b a0=15 a1=16\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F5C2_InoutRefCollapse_MultiLibrary) {
  ScopedTempDir tmp("f5c2");
  tmp.WriteFile("lib_a/xcvr.sv", R"sv(
    module xcvr(inout wire [7:0] pad, input logic oe, ref logic [7:0] tag);
      assign pad = oe ? 8'hAA : 8'bz;
      initial #2 tag = 8'h1A;
    endmodule
  )sv");
  tmp.WriteFile("lib_b/xcvr.sv", R"sv(
    module xcvr(inout wire [7:0] pad, input logic oe, ref logic [7:0] tag);
      assign pad = oe ? 8'hBB : 8'bz;
      initial #2 tag = 8'h2B;
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      wire [7:0] pad;
      logic oe0 = 1, oe1 = 0;
      logic [7:0] tag0 = 8'h00, tag1 = 8'h00;

      xcvr u0(.pad(pad), .oe(oe0), .tag(tag0));
      xcvr u1(.pad(pad), .oe(oe1), .tag(tag1));

      initial begin
        #1 $display("F5C2_T1 pad=%0h", pad);
        oe0 = 0; oe1 = 1;
        #2 $display("F5C2_T3 pad=%0h tag0=%0h tag1=%0h", pad, tag0, tag1);
        $finish;
      end
    endmodule

    config cfg_io_ml;
      design top;
      default liblist lib_a;
      instance top.u1 use lib_b.xcvr;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library lib_a lib_a/xcvr.sv;
    library lib_b lib_b/xcvr.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.config_name = "cfg_io_ml";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "F5C2_T1 pad=aa\n"
            "F5C2_T3 pad=bb tag0=1a tag1=2b\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F5C3_InoutRefCollapse_ParameterizedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module wide_io #(parameter int W = 8) (
      inout wire [W-1:0] bus,
      input logic en,
      input logic [W-1:0] drv,
      ref logic [W-1:0] mirror
    );
      assign bus = en ? drv : {W{1'bz}};
      initial #2 mirror = bus ^ {W{1'b1}};
    endmodule

    module top;
      wire [15:0] bus16;
      logic [15:0] mir16 = 16'h0000;
      wide_io #(.W(16)) u_w(.bus(bus16), .en(1'b1), .drv(16'hA50F), .mirror(mir16));
      initial begin
        #3;
        $display("F5C3 bus=%0h mir=%0h", bus16, mir16);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F5C3 bus=a50f mir=5af0\n");
}

// =============================================================================
// Feature 6: inst_iface_array_slice (SV-27.5-GEN-ARRAY-SLICE)
// =============================================================================

TEST_F(SvppM20XmrPortDefparamTest, F6C0_InstIfaceArraySlice_FlatRtl) {
  constexpr std::string_view kSv = R"sv(
    interface link_if(input logic clk);
      logic [7:0] tx;
      logic [7:0] rx;
    endinterface

    module byte_add(input logic en, input logic [7:0] d, output logic [7:0] q);
      assign q = en ? (d + 8'd1) : 8'h00;
    endmodule

    module pad_drv(inout wire pad, input logic d);
      assign pad = d;
    endmodule

    module top;
      logic clk = 0;
      logic en = 1'b1;
      logic [31:0] din = 32'h40_30_20_10;
      logic [31:0] dout_desc;
      logic [31:0] dout_asc;
      wire  [3:0]  pads;
      logic [3:0]  pad_d = 4'b1010;

      // Descending [3:0]: u_desc[0] gets LSB byte 0x10 -> 0x11; u_desc[3] gets MSB byte 0x40 -> 0x41.
      byte_add u_desc [3:0] (.en(en), .d(din), .q(dout_desc));
      // Ascending [0:3]: rightmost u_asc[3] gets LSB byte 0x10; leftmost u_asc[0] gets MSB byte 0x40.
      byte_add u_asc  [0:3] (.en(en), .d(din), .q(dout_asc));
      // Instance array with inout bit slicing!
      pad_drv  u_pad  [3:0] (.pad(pads), .d(pad_d));
      // Plain interface array
      link_if ifs[2](clk);

      initial begin
        ifs[0].tx = 8'hAA;
        ifs[1].tx = 8'hBB;
        #1;
        $display("F6C0 desc=%0h asc=%0h pads=%0b if0=%0h if1=%0h",
                 dout_desc, dout_asc, pads, ifs[0].tx, ifs[1].tx);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F6C0 desc=41312111 asc=41312111 pads=1010 if0=aa if1=bb\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F6C1_InstIfaceArraySlice_NestedGenerate) {
  constexpr std::string_view kSv = R"sv(
    interface ch_if;
      logic [7:0] d;
      logic [7:0] q;
    endinterface

    module ch_worker(ch_if bus);
      assign bus.q = bus.d + 8'h10;
    endmodule

    module bit_inv(input logic a, output logic y);
      assign y = ~a;
    endmodule

    module top;
      logic [3:0] vec_in[2];
      logic [3:0] vec_out[2];
      ch_if ifs[2]();

      for (genvar g = 0; g < 2; g = g + 1) begin : grp
        if (1) begin : active
          bit_inv u_inv [3:0] (.a(vec_in[g]), .y(vec_out[g]));
          ch_worker u_w(.bus(ifs[g]));
        end
      end

      initial begin
        vec_in[0] = 4'b1010;
        vec_in[1] = 4'b1100;
        ifs[0].d = 8'h01;
        ifs[1].d = 8'h02;
        #1;
        $display("F6C1 v0=%b v1=%b q0=%0h q1=%0h",
                 vec_out[0], vec_out[1], ifs[0].q, ifs[1].q);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F6C1 v0=0101 v1=0011 q0=11 q1=12\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F6C2_InstIfaceArraySlice_MultiLibrary) {
  ScopedTempDir tmp("f6c2");
  tmp.WriteFile("lib_inc/lane.sv", R"sv(
    module lane(input logic [7:0] d, output logic [7:0] q);
      assign q = d + 8'd1;
    endmodule
  )sv");
  tmp.WriteFile("lib_dec/lane.sv", R"sv(
    module lane(input logic [7:0] d, output logic [7:0] q);
      assign q = d - 8'd1;
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      logic [15:0] din = 16'h20_10;
      logic [15:0] dout;
      // Element 0 gets LSB byte 0x10 (lib_inc -> 0x11), element 1 gets MSB byte 0x20 (lib_dec -> 0x1F).
      lane u_lane [1:0] (.d(din), .q(dout));
      initial begin
        #1;
        $display("F6C2 dout=%0h", dout);
        $finish;
      end
    endmodule

    config cfg_arr_ml;
      design top;
      default liblist lib_inc;
      instance top.u_lane[1] use lib_dec.lane;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library lib_inc lib_inc/lane.sv;
    library lib_dec lib_dec/lane.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.config_name = "cfg_arr_ml";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F6C2 dout=1f11\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F6C3_InstIfaceArraySlice_ParameterizedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    interface p_if #(parameter int W = 8);
      logic [W-1:0] v;
    endinterface

    module slice_op #(parameter int W = 8) (
      input logic [W-1:0] a,
      output logic [W-1:0] y
    );
      assign y = a + W'(2);
    endmodule

    module top #(parameter int N = 3, parameter int W = 8);
      logic [N*W-1:0] din = 24'h30_20_10;
      logic [N*W-1:0] dout;
      slice_op #(.W(W)) u_op [N-1:0] (.a(din), .y(dout));
      p_if #(.W(W)) pifs[N]();

      initial begin
        pifs[0].v = 8'hA1;
        pifs[2].v = 8'hC3;
        #1;
        $display("F6C3 dout=%0h p0=%0h p2=%0h", dout, pifs[0].v, pifs[2].v);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F6C3 dout=322212 p0=a1 p2=c3\n");
}

// =============================================================================
// Feature 7: defparam_param_order (SV-23.10-DEFPARAM-PRECEDENCE)
// =============================================================================

TEST_F(SvppM20XmrPortDefparamTest, F7C0_DefparamParamOrder_FlatRtl) {
  constexpr std::string_view kSv = R"sv(
    module leaf #(parameter int P = 1);
      localparam int LP = P * 3;
      logic [15:0] out_v;
      assign out_v = 16'(LP);
    endmodule

    module mid;
      // `#(.P(5))` will be overridden by multi-level `defparam` from `top` (IEEE §23.10.4)!
      leaf #(.P(5)) u_leaf();
    endmodule

    module sibling_setter;
      // Cross-branch rooted `defparam` targeting sibling `top.u_other`!
      defparam top.u_other.P = 9;
    endmodule

    module top;
      mid u_mid();
      leaf #(.P(2)) u_other();
      sibling_setter u_set();
      defparam u_mid.u_leaf.P = 12;

      initial begin
        #1;
        $display("F7C0 mid_lp=%0d other_lp=%0d", u_mid.u_leaf.out_v, u_other.out_v);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F7C0 mid_lp=36 other_lp=27\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F7C1_DefparamParamOrder_NestedGenerate) {
  constexpr std::string_view kSv = R"sv(
    module cell_p #(parameter int K = 1);
      localparam int RES = K + 100;
      logic [15:0] v;
      assign v = 16'(RES);
    endmodule

    module top;
      for (genvar i = 0; i < 2; i = i + 1) begin : lane
        if (1) begin : inner
          cell_p #(.K(1)) u_c();
          // defparam inside nested generate overriding `#(.K(1))`!
          defparam u_c.K = (i + 1) * 10;
        end
      end

      // External defparam targeting an instance inside a generate block!
      for (genvar j = 0; j < 2; j = j + 1) begin : ext_lane
        cell_p #(.K(2)) u_e();
      end
      defparam ext_lane[1].u_e.K = 55;

      initial begin
        #1;
        $display("F7C1 g0=%0d g1=%0d e0=%0d e1=%0d",
                 top.lane[0].inner.u_c.v,
                 top.lane[1].inner.u_c.v,
                 top.ext_lane[0].u_e.v,
                 top.ext_lane[1].u_e.v);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F7C1 g0=110 g1=120 e0=102 e1=155\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F7C2_DefparamParamOrder_MultiLibrary) {
  ScopedTempDir tmp("f7c2");
  tmp.WriteFile("lib_a/blk.sv", R"sv(
    module blk #(parameter int SCALE = 1) (output logic [15:0] y);
      localparam int VAL = SCALE * 10;
      assign y = 16'(VAL);
    endmodule
  )sv");
  tmp.WriteFile("lib_b/blk.sv", R"sv(
    module blk #(parameter int SCALE = 1) (output logic [15:0] y);
      localparam int VAL = SCALE * 100;
      assign y = 16'(VAL);
    endmodule
  )sv");
  const auto top_sv = tmp.WriteFile("top.sv", R"sv(
    module top;
      logic [15:0] y0, y1;
      blk #(.SCALE(2)) u0(.y(y0));
      blk #(.SCALE(2)) u1(.y(y1));
      defparam u0.SCALE = 4;
      defparam u1.SCALE = 6;
      initial begin
        #1;
        $display("F7C2 y0=%0d y1=%0d", y0, y1);
        $finish;
      end
    endmodule

    config cfg_dp_ml;
      design top;
      default liblist lib_a;
      instance top.u1 use lib_b.blk;
    endconfig
  )sv");
  const auto libmap = tmp.WriteFile("lib.map", R"lm(
    library lib_a lib_a/blk.sv;
    library lib_b lib_b/blk.sv;
  )lm");

  CompileOptions copts;
  copts.libmap_files.push_back(libmap);
  copts.config_name = "cfg_dp_ml";
  const auto res = RunSvFiles({top_sv}, copts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F7C2 y0=40 y1=600\n");
}

TEST_F(SvppM20XmrPortDefparamTest, F7C3_DefparamParamOrder_ParameterizedHierarchy) {
  constexpr std::string_view kSv = R"sv(
    module wide_blk #(parameter int W = 4) (
      input logic [W-1:0] a,
      output logic [W-1:0] y
    );
      localparam int DOUBLE_W = W * 2;
      if (W > 8) begin : g_wide
        assign y = a + W'(DOUBLE_W);
      end else begin : g_narrow
        assign y = a + W'(1);
      end
    endmodule

    module top;
      logic [15:0] y_wide;
      logic [7:0]  y_narrow;
      // `#(.W(4))` overridden to `W=16` via `defparam`: port width, `DOUBLE_W`, and `generate if`
      // must ALL re-evaluate for `W=16`!
      wide_blk #(.W(4)) u_wide  (.a(16'd100), .y(y_wide));
      wide_blk #(.W(8)) u_narrow(.a(8'd10),   .y(y_narrow));
      defparam u_wide.W = 16;

      initial begin
        #1;
        $display("F7C3 wide=%0d narrow=%0d dw=%0d", y_wide, y_narrow, u_wide.DOUBLE_W);
        $finish;
      end
    endmodule
  )sv";

  const auto res = RunSvString(kSv);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "F7C3 wide=132 narrow=11 dw=32\n");
}

}  // namespace
