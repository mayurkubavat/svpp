/// @file svpp_dpi_track2_test.cpp
/// @brief IEEE 1800-2023 §35 DPI-C Completeness Suite:
///   - Scope-aware `export "DPI-C" [c_name =] function/task` across multiple instances
///     switched via `svSetScope(svGetScopeFromName(...))`
///   - Open arrays (`svOpenArrayHandle`: `svLeft`/`svRight`/`svLow`/`svHigh`/`svIncrement`/
///     `svLength`/`svSize`/`svDimensions`/`svGetArrayPtr`/`svGetArrElemPtr1`) for fixed & dynamic
///     2-state `int[]` and 4-state `logic [7:0][]` arrays
///   - Wide 96-bit 4-state `svLogicVecVal` & 2-state `svBitVecVal`, packed structs, and 1-bit
///     `svLogic` scalar X/Z preservation across SV<->C boundaries

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

TEST(SvppDpiTrack2Test, MultiInstanceScopedExportFunctionAndTask) {
  constexpr std::string_view kSv = R"sv(
    module worker #(parameter int INIT_VAL = 0);
      int acc;
      initial acc = INIT_VAL;

      export "DPI-C" c_read_state = function get_acc;
      function int get_acc();
        return acc;
      endfunction

      export "DPI-C" c_bump_state = task bump_acc;
      task bump_acc(input int delta, output int after_val);
        acc = acc + delta;
        after_val = acc;
      endtask
    endmodule

    module top;
      worker #(10) u0();
      worker #(100) u1();

      import "DPI-C" context function int c_call_scoped_exports(
          input string s0, input string s1, input int delta);

      int total;
      initial begin
        #1;
        total = c_call_scoped_exports("top.u0", "top.u1", 5);
        $display("SCOPED total=%0d u0=%0d u1=%0d", total, u0.acc, u1.acc);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_scoped_export.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // u0: 10 + 5 = 15, u1: 100 + 10 = 110 -> total = 125.
  EXPECT_NE(res->stdout_text.find("SCOPED total=125 u0=15 u1=110"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppDpiTrack2Test, FourStateExportCallbackPreservesXZ) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" context function void c_call_logic_export(
          input logic [7:0] a, output logic [7:0] b);

      export "DPI-C" function sv_mask_4state;
      function void sv_mask_4state(input logic [7:0] in_v, output logic [7:0] out_v);
        out_v = {in_v[3:0], in_v[7:4]};
      endfunction

      logic [7:0] src, dst;
      initial begin
        src = 8'b10xz_01zx;
        c_call_logic_export(src, dst);
        $display("EXP4=%b", dst);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_exp_4state.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("EXP4=01zx10xz"), std::string::npos) << res->stdout_text;
}

TEST(SvppDpiTrack2Test, OpenArraysFixedAndDynamicIntAndLogicXZ) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function int c_open_array_int_scale(inout int arr[], input int factor);
      import "DPI-C" function int c_open_array_logic_xform(
          input logic [7:0] src[], output logic [7:0] dst[]);

      int fixed_arr[0:3];
      int dyn_arr[];
      logic [7:0] lsrc[3:0];
      logic [7:0] ldst[3:0];
      int s1, s2, meta;

      initial begin
        fixed_arr[0] = 2; fixed_arr[1] = 4; fixed_arr[2] = 6; fixed_arr[3] = 8;
        s1 = c_open_array_int_scale(fixed_arr, 3);

        dyn_arr = new[3];
        dyn_arr[0] = 10; dyn_arr[1] = 20; dyn_arr[2] = 30;
        s2 = c_open_array_int_scale(dyn_arr, 2);

        lsrc[3] = 8'b1010_xz00;
        lsrc[2] = 8'b0101_zx01;
        lsrc[1] = 8'b1100_00xx;
        lsrc[0] = 8'b0011_11zz;
        meta = c_open_array_logic_xform(lsrc, ldst);

        $display("OA_INT s1=%0d f=%0d,%0d,%0d,%0d s2=%0d d=%0d,%0d,%0d",
                 s1, fixed_arr[0], fixed_arr[1], fixed_arr[2], fixed_arr[3],
                 s2, dyn_arr[0], dyn_arr[1], dyn_arr[2]);
        $display("OA_LOG meta=%0d d3=%b d2=%b d1=%b d0=%b",
                 meta, ldst[3], ldst[2], ldst[1], ldst[0]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_open_array.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("OA_INT s1=60 f=6,12,18,24 s2=120 d=20,40,60"), std::string::npos)
      << res->stdout_text;
  // meta: left=3, right=0, inc=+1 -> 3*100 + 0*10 + 1 = 301.
  // Bit 0 inverted on known (d3: 0->1, d2: 1->0), preserved on X/Z (d1: x->x, d0: z->z).
  EXPECT_NE(
      res->stdout_text.find("OA_LOG meta=301 d3=1010xz01 d2=0101zx00 d1=110000xx d0=001111zz"),
      std::string::npos)
      << res->stdout_text;
}

TEST(SvppDpiTrack2Test, WideVectorsPackedStructsAndScalarLogicMarshaling) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct packed {
        logic [7:0]  tag;
        logic [15:0] payload;
      } pkt4_t;

      typedef struct packed {
        bit [15:0] hi;
        bit [31:0] lo;
      } pkt2_t;

      import "DPI-C" function void c_wide_4state_xor_low_preserve_xz(
          input logic [95:0] in_v, output logic [95:0] out_v);
      import "DPI-C" function void c_wide_2state_add1(
          input bit [95:0] in_v, output bit [95:0] out_v);
      import "DPI-C" function void c_packed_struct_4state_flip_tag(
          input pkt4_t in_s, output pkt4_t out_s);
      import "DPI-C" function void c_packed_struct_2state_swap(
          input pkt2_t in_s, output pkt2_t out_s);
      import "DPI-C" function logic c_scalar_logic_invert(
          input logic in_bit, output logic out_bit);

      logic [95:0] w4_in, w4_out;
      bit   [95:0] w2_in, w2_out;
      pkt4_t p4_in, p4_out;
      pkt2_t p2_in, p2_out;
      logic s_x_ret, s_x_out, s_z_ret, s_z_out, s_1_ret, s_1_out;

      initial begin
        w4_in = {32'hA5A5_0000, 32'hxxxx_zzzz, 32'h1234_5678};
        w4_in[95:92] = 4'b10xz;
        c_wide_4state_xor_low_preserve_xz(w4_in, w4_out);

        w2_in = {32'h0000_0001, 32'hFFFF_FFFF, 32'hFFFF_FFFF};
        c_wide_2state_add1(w2_in, w2_out);

        p4_in.tag = 8'b10xz_01zx;
        p4_in.payload = 16'hBEEF;
        c_packed_struct_4state_flip_tag(p4_in, p4_out);

        p2_in.hi = 16'h0041;
        p2_in.lo = 32'h5A5A_5A5A;
        c_packed_struct_2state_swap(p2_in, p2_out);

        s_x_ret = c_scalar_logic_invert(1'bx, s_x_out);
        s_z_ret = c_scalar_logic_invert(1'bz, s_z_out);
        s_1_ret = c_scalar_logic_invert(1'b1, s_1_out);

        $display("W4 hi4=%b mid=%b lo=%h", w4_out[95:92], w4_out[63:32], w4_out[31:0]);
        $display("W2=%h", w2_out);
        $display("P4 tag=%b pay=%h", p4_out.tag, p4_out.payload);
        $display("P2 hi=%h lo=%h", p2_out.hi, p2_out.lo);
        $display("SC x=%b/%b z=%b/%b o=%b/%b", s_x_ret, s_x_out, s_z_ret, s_z_out, s_1_ret, s_1_out);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_wide_struct.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("W4 hi4=01xz mid=xxxxxxxxxxxxxxxxzzzzzzzzzzzzzzzz lo=12345678"),
            std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("W2=000000020000000000000000"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("P4 tag=01xz10zx pay=beef"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("P2 hi=0042 lo=ffffffff"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("SC x=x/x z=z/z o=0/0"), std::string::npos) << res->stdout_text;
}

TEST(SvppDpiTrack2Test, ScalarLogicAndBitOpenArrayVecValAsanSafe) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function void c_open_array_scalar_vecval(
          inout logic l_arr[], inout bit b_arr[]);

      logic l_arr[0:3];
      bit   b_arr[0:3];

      initial begin
        l_arr[0] = 1'b0; l_arr[1] = 1'b1; l_arr[2] = 1'bx; l_arr[3] = 1'bz;
        b_arr[0] = 1'b0; b_arr[1] = 1'b1; b_arr[2] = 1'b0; b_arr[3] = 1'b1;
        c_open_array_scalar_vecval(l_arr, b_arr);
        $display("SC_OA l=%b%b%b%b b=%b%b%b%b",
                 l_arr[0], l_arr[1], l_arr[2], l_arr[3],
                 b_arr[0], b_arr[1], b_arr[2], b_arr[3]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_scalar_oa.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("SC_OA l=10xz b=1010"), std::string::npos) << res->stdout_text;
}

}  // namespace
