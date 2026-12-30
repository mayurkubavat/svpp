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

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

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

TEST(SvppDpiTrack2Test, SvDpiVersionReturnsCanonical1800_2005) {
  // Direct C ABI check (IEEE 1800-2023 Annex I §I.7).
  ASSERT_NE(svDpiVersion(), nullptr);
  EXPECT_EQ(std::strcmp(svDpiVersion(), "1800-2005"), 0) << svDpiVersion();

  // Also verify from inside a dynamically loaded C DPI-C library.
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function int c_check_dpi_version_1800_2005();
      int ok;
      initial begin
        ok = c_check_dpi_version_1800_2005();
        $display("DPI_VER_OK=%0d", ok);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_version.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("DPI_VER_OK=1"), std::string::npos) << res->stdout_text;
}

TEST(SvppDpiTrack2Test, XPropWarnTwoStateOnDpiImportInputsAndNotFourState) {
  // 1. Passing 4-state X/Z to a 2-state DPI import function increments `xprop_2state_losses`.
  {
    constexpr std::string_view kSv2sFn = R"sv(
      module top;
        import "DPI-C" function int c_xprop_take_2state_int(input int x);
        logic [31:0] v;
        int r;
        initial begin
          v = 32'h0000_00xx;
          r = c_xprop_take_2state_int(v);
          $display("R2S=%0d", r);
          $finish;
        end
      endmodule
    )sv";

    auto design = svpp::frontend::CompileString("dpi_xprop_2s_fn.sv", std::string(kSv2sFn));
    ASSERT_TRUE(design.has_value()) << design.error().Format();

    svpp::sim::RunOptions opts;
    opts.xprop.warn_two_state = true;
    svpp::sim::Kernel kernel(*design, opts);
    svpp::dpi::DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
    dpi.Attach(*design, kernel);

    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_GT(res->xprop_2state_losses, 0u);
    EXPECT_NE(res->stdout_text.find("[XPROP-2STATE]"), std::string::npos) << res->stdout_text;
  }

  // 2. Passing 4-state X/Z to a 2-state DPI import context task increments `xprop_2state_losses`.
  {
    constexpr std::string_view kSv2sTask = R"sv(
      module top;
        import "DPI-C" context task c_xprop_take_2state_task(input int x, output int y);
        logic [31:0] v;
        int y;
        initial begin
          v = 32'h0000_00zz;
          c_xprop_take_2state_task(v, y);
          $display("T2S=%0d", y);
          $finish;
        end
      endmodule
    )sv";

    auto design = svpp::frontend::CompileString("dpi_xprop_2s_task.sv", std::string(kSv2sTask));
    ASSERT_TRUE(design.has_value()) << design.error().Format();

    svpp::sim::RunOptions opts;
    opts.xprop.warn_two_state = true;
    svpp::sim::Kernel kernel(*design, opts);
    svpp::dpi::DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
    dpi.Attach(*design, kernel);

    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->xprop_2state_losses, 1u);
    EXPECT_NE(res->stdout_text.find("[XPROP-2STATE]"), std::string::npos) << res->stdout_text;
  }

  // 3. Passing 4-state array elements with X to a 2-state open-array formal warns once.
  {
    constexpr std::string_view kSv2sOa = R"sv(
      module top;
        import "DPI-C" function int c_xprop_take_2state_oa(input int arr[]);
        logic [31:0] arr[0:1];
        int s;
        initial begin
          arr[0] = 32'h0000_0005;
          arr[1] = 32'h0000_00xx;
          s = c_xprop_take_2state_oa(arr);
          $display("OA2S=%0d", s);
          $finish;
        end
      endmodule
    )sv";

    auto design = svpp::frontend::CompileString("dpi_xprop_2s_oa.sv", std::string(kSv2sOa));
    ASSERT_TRUE(design.has_value()) << design.error().Format();

    svpp::sim::RunOptions opts;
    opts.xprop.warn_two_state = true;
    svpp::sim::Kernel kernel(*design, opts);
    svpp::dpi::DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
    dpi.Attach(*design, kernel);

    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_GT(res->xprop_2state_losses, 0u);
    EXPECT_NE(res->stdout_text.find("[XPROP-2STATE]"), std::string::npos) << res->stdout_text;
  }

  // 4. Passing 4-state X/Z to a 4-state DPI import formal MUST NOT increment `xprop_2state_losses`.
  {
    constexpr std::string_view kSv4sFn = R"sv(
      module top;
        import "DPI-C" function void c_xprop_take_4state_logic(input logic [31:0] x);
        logic [31:0] v;
        initial begin
          v = 32'h0000_00xx;
          c_xprop_take_4state_logic(v);
          $display("R4S_DONE");
          $finish;
        end
      endmodule
    )sv";

    auto design = svpp::frontend::CompileString("dpi_xprop_4s_fn.sv", std::string(kSv4sFn));
    ASSERT_TRUE(design.has_value()) << design.error().Format();

    svpp::sim::RunOptions opts;
    opts.xprop.warn_two_state = true;
    svpp::sim::Kernel kernel(*design, opts);
    svpp::dpi::DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
    dpi.Attach(*design, kernel);

    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->xprop_2state_losses, 0u);
    EXPECT_EQ(res->stdout_text.find("[XPROP-2STATE]"), std::string::npos) << res->stdout_text;
  }

  // 5. Output writeback of 4-state X into a 2-state SV target increments `xprop_2state_losses`.
  {
    constexpr std::string_view kSvOutWriteback = R"sv(
      module top;
        import "DPI-C" function void c_xprop_write_4state_x(output logic [31:0] out_v);
        bit [31:0] dst_2s;
        initial begin
          c_xprop_write_4state_x(dst_2s);
          $display("WB2S=%h", dst_2s);
          $finish;
        end
      endmodule
    )sv";

    auto design =
        svpp::frontend::CompileString("dpi_xprop_out_2s.sv", std::string(kSvOutWriteback));
    ASSERT_TRUE(design.has_value()) << design.error().Format();

    svpp::sim::RunOptions opts;
    opts.xprop.warn_two_state = true;
    svpp::sim::Kernel kernel(*design, opts);
    svpp::dpi::DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
    dpi.Attach(*design, kernel);

    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_GT(res->xprop_2state_losses, 0u);
    EXPECT_NE(res->stdout_text.find("[XPROP-2STATE]"), std::string::npos) << res->stdout_text;
  }
}

#if !defined(SVPP_MAS_SANDBOX) && !defined(_WIN32) && (defined(__aarch64__) || defined(__x86_64__))

TEST(SvppDpiTrack2Test, StandardCExternExportFunctionAndTaskViaDpiRuntime) {
  constexpr std::string_view kSv = R"sv(
    module worker #(parameter int INIT_VAL = 0);
      int acc;
      initial acc = INIT_VAL;

      export "DPI-C" sv_cb_mul = function mul_acc;
      function int mul_acc(input int factor);
        return acc * factor;
      endfunction

      export "DPI-C" sv_cb_add_task = task add_acc;
      task add_acc(input int delta, output int after_val);
        acc = acc + delta;
        after_val = acc;
      endtask
    endmodule

    module top;
      worker #(10) u0();
      worker #(50) u1();

      export "DPI-C" sv_cb_delay_task = task delayed_double;
      task delayed_double(input int a, output int doubled_out);
        #5;
        doubled_out = a * 2;
      endtask

      export "DPI-C" sv_cb_logic_swap = function logic_swap;
      function void logic_swap(input logic [7:0] in_v, output logic [7:0] out_v);
        out_v = {in_v[3:0], in_v[7:4]};
      endfunction

      import "DPI-C" context function int c_extern_call_scoped_task(
          input string s0, input string s1, input int delta);
      import "DPI-C" context task c_extern_call_delay_task(input int val, output int out_val);
      import "DPI-C" context function void c_extern_call_logic_swap(
          input logic [7:0] a, output logic [7:0] b);
      import "DPI-C" function int c_extern_verify_dpi_version();

      int sum_after, delayed_res, ver_ok;
      logic [7:0] l_in, l_out;

      initial begin
        #1;
        ver_ok = c_extern_verify_dpi_version();
        sum_after = c_extern_call_scoped_task("top.u0", "top.u1", 4);
        c_extern_call_delay_task(21, delayed_res);
        l_in = 8'b10xz_01zx;
        c_extern_call_logic_swap(l_in, l_out);
        $display("EXT ver=%0d sum=%0d u0=%0d u1=%0d dly=%0d t=%0t swap=%b",
                 ver_ok, sum_after, u0.acc, u1.acc, delayed_res, $time, l_out);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_extern_export.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Order A: `PrepareExportStubs` -> `LoadLibrary` -> `Attach`.
  {
    svpp::sim::Kernel kernel(*design);
    svpp::dpi::DpiRuntime dpi;
    auto prep = dpi.PrepareExportStubs(*design);
    ASSERT_TRUE(prep.has_value()) << prep.error().Format();
    auto lib = dpi.LoadLibrary(SVPP_DPI_EXTERN_EXPORT_LIB_PATH);
    ASSERT_TRUE(lib.has_value()) << lib.error().Format();
    // Replacing active stubs while user libraries are loaded must be rejected.
    EXPECT_FALSE(dpi.PrepareExportStubs(*design).has_value());
    dpi.Attach(*design, kernel);

    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    // u0: 10+4=14, u1: 50+12=62 -> sum=76; delayed_double(21)=42, +1=43 at t=6; swap=01zx10xz.
    EXPECT_NE(res->stdout_text.find("EXT ver=1 sum=76 u0=14 u1=62 dly=43 t=6 swap=01zx10xz"),
              std::string::npos)
        << res->stdout_text;
  }

  // Order B: `Attach` -> `LoadLibrary` (automatic stub preparation when `libs_` is empty).
  {
    svpp::sim::Kernel kernel(*design);
    svpp::dpi::DpiRuntime dpi;
    dpi.Attach(*design, kernel);
    auto lib = dpi.LoadLibrary(SVPP_DPI_EXTERN_EXPORT_LIB_PATH);
    ASSERT_TRUE(lib.has_value()) << lib.error().Format();

    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("EXT ver=1 sum=76 u0=14 u1=62 dly=43 t=6 swap=01zx10xz"),
              std::string::npos)
        << res->stdout_text;
  }
}

TEST(SvppDpiTrack2Test, PrepareExportStubsRejectsInvalidCIdentifier) {
  svpp::ir::SimDesign design;
  design.dpi_exports.push_back(svpp::ir::SimDpiExport{
      .c_name = "valid_before_bad",
      .sv_name = "valid_before_bad",
      .subprogram_id = 0,
  });
  design.dpi_exports.push_back(svpp::ir::SimDpiExport{
      .c_name = "bad_ident;rm -rf",
      .sv_name = "bad",
      .subprogram_id = 1,
  });
  svpp::dpi::DpiRuntime dpi;
  auto st = dpi.PrepareExportStubs(design);
  EXPECT_FALSE(st.has_value());
  // Earlier valid export must not have leaked a shim slot when a later identifier is invalid.
  EXPECT_EQ(dpi.GetExportShim("valid_before_bad"), nullptr);
}

TEST(SvppDpiTrack2Test, StandardCExternExportViaCliSvLib) {
  const std::filesystem::path tmp_sv =
      std::filesystem::temp_directory_path() /
      ("svpp_cli_dpi_extern_" + std::to_string(static_cast<long>(::getpid())) + ".sv");
  {
    std::ofstream ofs(tmp_sv, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs << R"sv(
      module top;
        int acc = 7;

        export "DPI-C" sv_cb_mul = function mul_acc;
        function int mul_acc(input int factor);
          return acc * factor;
        endfunction

        export "DPI-C" sv_cb_add_task = task add_acc;
        task add_acc(input int delta, output int after_val);
          acc = acc + delta;
          after_val = acc;
        endtask

        export "DPI-C" sv_cb_delay_task = task delayed_double;
        task delayed_double(input int a, output int doubled_out);
          #3;
          doubled_out = a * 2;
        endtask

        export "DPI-C" sv_cb_logic_swap = function logic_swap;
        function void logic_swap(input logic [7:0] in_v, output logic [7:0] out_v);
          out_v = {in_v[3:0], in_v[7:4]};
        endfunction

        import "DPI-C" context function int c_extern_call_mul(input int x);
        import "DPI-C" context task c_extern_call_delay_task(input int val, output int out_val);
        import "DPI-C" function int c_extern_verify_dpi_version();

        int m, d, v;
        initial begin
          v = c_extern_verify_dpi_version();
          m = c_extern_call_mul(6);
          c_extern_call_delay_task(15, d);
          $display("CLI_EXT v=%0d m=%0d d=%0d t=%0t", v, m, d, $time);
          $finish;
        end
      endmodule
    )sv";
  }

  const std::string cmd = std::string("'") + SVPP_CLI_BIN_PATH + "' -sv_lib '" +
                          SVPP_DPI_EXTERN_EXPORT_LIB_PATH + "' '" + tmp_sv.string() + "' 2>&1";
  FILE* pipe = ::popen(cmd.c_str(), "r");
  ASSERT_NE(pipe, nullptr);
  std::string output;
  std::array<char, 256> buf{};
  while (const size_t n = std::fread(buf.data(), 1, buf.size(), pipe)) {
    output.append(buf.data(), n);
  }
  const int raw_rc = ::pclose(pipe);
  std::error_code ec;
  std::filesystem::remove(tmp_sv, ec);

  ASSERT_TRUE(WIFEXITED(raw_rc)) << output;
  EXPECT_EQ(WEXITSTATUS(raw_rc), 0) << output;
  EXPECT_NE(output.find("CLI_EXT v=1 m=42 d=31 t=3"), std::string::npos) << output;
}

#endif

}  // namespace
