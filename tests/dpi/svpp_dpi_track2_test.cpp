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
#include "svpp/sim/ir_cache_codegen.hpp"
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

TEST(SvppDpiTrack2Test, UnpackedStructRecursiveCAbiOffsetofOracleAndIrCacheRoundTrip) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct {
        byte tag;
        longint big;
        shortint half;
        logic [47:0] vec4;
      } inner_s_t;

      typedef struct {
        byte b0;
        real dbl;
        string label;
        inner_s_t inner;
        shortint arr[2][2];
        byte unsigned tail_flag;
      } outer_s_t;

      import "DPI-C" function int c_verify_unpacked_struct_abi(
          input outer_s_t in_s, output outer_s_t out_s, inout outer_s_t io_s);

      outer_s_t s_in, s_out, s_io;
      int abi_sig;

      initial begin
        s_in.b0 = -17;
        s_in.dbl = 3.25;
        s_in.label = "hello_sv";
        s_in.inner.tag = 42;
        s_in.inner.big = 64'h1122_3344_5566_7788;
        s_in.inner.half = -1234;
        s_in.inner.vec4 = {16'hCAFE, 28'h0, 4'b01zx};
        s_in.arr[0][0] = 10;
        s_in.arr[0][1] = -20;
        s_in.arr[1][0] = 30;
        s_in.arr[1][1] = -40;
        s_in.tail_flag = 8'hA5;

        s_io.b0 = 10;
        s_io.dbl = 2.0;
        s_io.label = "io_init";
        s_io.inner.tag = 1;
        s_io.inner.big = 500;
        s_io.inner.half = 7;
        s_io.inner.vec4 = 48'h0;
        s_io.arr[0][0] = 1; s_io.arr[0][1] = 2;
        s_io.arr[1][0] = 3; s_io.arr[1][1] = 21;
        s_io.tail_flag = 8'h0F;

        abi_sig = c_verify_unpacked_struct_abi(s_in, s_out, s_io);
        $display("STRUCT sig=%0d out_b0=%0d out_dbl=%0.2f out_lbl=%s out_tag=%0d out_big=%016h out_half=%0d out_vhi=%04h out_vlo=%b out_arr=%0d,%0d,%0d,%0d out_tf=%02h",
                 abi_sig, s_out.b0, s_out.dbl, s_out.label, s_out.inner.tag,
                 s_out.inner.big, s_out.inner.half, s_out.inner.vec4[47:32],
                 s_out.inner.vec4[3:0], s_out.arr[0][0], s_out.arr[0][1],
                 s_out.arr[1][0], s_out.arr[1][1], s_out.tail_flag);
        $display("STRUCT_IO b0=%0d dbl=%0.2f lbl=%s big=%0d arr11=%0d tf=%02h",
                 s_io.b0, s_io.dbl, s_io.label, s_io.inner.big, s_io.arr[1][1], s_io.tail_flag);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_unpacked_struct.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Verify `.ircache` round-trip preserves recursive `dpi_struct_fields` and `dpi_fixed_dims`.
  const std::filesystem::path cache_path =
      std::filesystem::temp_directory_path() /
      ("svpp_dpi_struct_abi_" + std::to_string(static_cast<long>(::getpid())) + ".ircache");
  auto saved = svpp::sim::SaveSimDesignCache(*design, cache_path, "dpi_struct_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  auto reloaded = svpp::sim::LoadSimDesignCache(cache_path, "dpi_struct_fp");
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);
  ASSERT_TRUE(reloaded.has_value()) << reloaded.error().Format();

  for (const svpp::ir::SimDesign* d : {&*design, &*reloaded}) {
    svpp::sim::Kernel kernel(*d);
    svpp::dpi::DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
    dpi.Attach(*d, kernel);

    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("out_b0=99 out_dbl=-6.50 out_lbl=from_c_out out_tag=-5 "
                                    "out_big=0102030405060708 out_half=2468 out_vhi=beef "
                                    "out_vlo=xz10 out_arr=101,102,103,104 out_tf=5a"),
              std::string::npos)
        << res->stdout_text;
    EXPECT_NE(
        res->stdout_text.find("STRUCT_IO b0=13 dbl=3.25 lbl=from_c_io big=1500 arr11=42 tf=f0"),
        std::string::npos)
        << res->stdout_text;
  }
}

TEST(SvppDpiTrack2Test, FixedArray2DAnd3DRoundTripModuleLocalsAndClassFields) {
  constexpr std::string_view kSv = R"sv(
    class ArrHolder;
      bit [7:0] ca[4][4];
      int cb[2][3];
      logic [31:0] cc[2][2][2];

      function void init();
        for (int r = 0; r < 4; r++)
          for (int c = 0; c < 4; c++)
            ca[r][c] = r * 4 + c + 1;
        for (int i = 0; i < 2; i++)
          for (int j = 0; j < 2; j++)
            for (int k = 0; k < 2; k++)
              cc[i][j][k] = 100 + i * 4 + j * 2 + k;
        cc[1][0][1] = 32'h0000_xz10;
      endfunction
    endclass

    module top;
      import "DPI-C" function int c_fixed_2d_bit8(
          input bit [7:0] a[4][4], output int out_b[2][3]);
      import "DPI-C" function void c_fixed_3d_logic32_inout(
          inout logic [31:0] c[2][2][2]);

      bit [7:0] ma[4][4];
      int mb[2][3];
      logic [31:0] mc[2][2][2];
      int sm, sl, sc;

      initial begin
        bit [7:0] la[4][4];
        int lb[2][3];
        logic [31:0] lc[2][2][2];
        automatic ArrHolder h = new();

        for (int r = 0; r < 4; r++) begin
          for (int c = 0; c < 4; c++) begin
            ma[r][c] = r * 4 + c + 1;
            la[r][c] = r * 4 + c + 1;
          end
        end
        for (int i = 0; i < 2; i++) begin
          for (int j = 0; j < 2; j++) begin
            for (int k = 0; k < 2; k++) begin
              mc[i][j][k] = 100 + i * 4 + j * 2 + k;
              lc[i][j][k] = 100 + i * 4 + j * 2 + k;
            end
          end
        end
        mc[1][0][1] = 32'h0000_xz10;
        lc[1][0][1] = 32'h0000_xz10;
        h.init();

        sm = c_fixed_2d_bit8(ma, mb);
        sl = c_fixed_2d_bit8(la, lb);
        sc = c_fixed_2d_bit8(h.ca, h.cb);

        c_fixed_3d_logic32_inout(mc);
        c_fixed_3d_logic32_inout(lc);
        c_fixed_3d_logic32_inout(h.cc);

        $display("FIX2D sm=%0d mb=%0d,%0d sl=%0d lb=%0d,%0d sc=%0d cb=%0d,%0d",
                 sm, mb[0][0], mb[1][2], sl, lb[0][0], lb[1][2], sc, h.cb[0][0], h.cb[1][2]);
        $display("FIX3D mc0=%0d mc7=%0d mcx=%b lc0=%0d lcx=%b cc0=%0d ccx=%b",
                 mc[0][0][0], mc[1][1][1], mc[1][0][1][15:0],
                 lc[0][0][0], lc[1][0][1][15:0],
                 h.cc[0][0][0], h.cc[1][0][1][15:0]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_fixed_nd.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // sum(1..16) = 136 (0x88 -> low nibble 8): out_b[0][0] = 108, out_b[1][2] = 228.
  EXPECT_NE(res->stdout_text.find("FIX2D sm=136 mb=108,228 sl=136 lb=108,228 sc=136 cb=108,228"),
            std::string::npos)
      << res->stdout_text;
  // c[0][0][0]: 100 + 10 + 0 = 110; c[1][1][1]: 107 + 10 + 7 = 124;
  // c[1][0][1] low 16 bits: 16'hxz10 -> bit 0 flips 0->1 -> xxxxzzzz00010001!
  EXPECT_NE(res->stdout_text.find("FIX3D mc0=110 mc7=124 mcx=xxxxzzzz00010001 "
                                  "lc0=110 lcx=xxxxzzzz00010001 cc0=110 ccx=xxxxzzzz00010001"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppDpiTrack2Test, FortyArgumentDpiImportCall) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function longint c_sum_40_args(
          input int a0, input int a1, input int a2, input int a3, input int a4, input int a5,
          input int a6, input int a7, input int a8, input int a9, input int a10, input int a11,
          input int a12, input int a13, input int a14, input int a15, input int a16, input int a17,
          input int a18, input int a19, input int a20, input int a21, input int a22, input int a23,
          input int a24, input int a25, input int a26, input int a27, input int a28, input int a29,
          input int a30, input int a31, input int a32, input int a33, input int a34, input int a35,
          input real d0, input real d1, input longint l0, output int out_last);

      longint total;
      int last_v;
      initial begin
        total = c_sum_40_args(
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
            13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
            25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36,
            1.5, 2.25, 64'd1000000, last_v);
        $display("ARGS40 total=%0d last=%0d", total, last_v);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_40args.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // sum_{i=1..36} i^2 = 36*37*73/6 = 16206; + 15 + 225 + 1000000 = 1016446; last = 36*100 + 1 = 3601
  EXPECT_NE(res->stdout_text.find("ARGS40 total=1016446 last=3601"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppDpiTrack2Test, AnnexIDisabledStateAnd2D3DScalarBitLogicOpenArrays) {
  EXPECT_EQ(svIsDisabledState(), 0);
  svAckDisabledState();
  EXPECT_EQ(svIsDisabledState(), 0);

  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function int c_annex_i_2d_3d_scalar_oa(
          inout bit b2[][], inout logic l2[][], inout bit b3[][][], inout logic l3[][][]);

      bit b2[2][2];
      logic l2[2][2];
      bit b3[2][2][2];
      logic l3[2][2][2];
      int rc;

      initial begin
        b2[0][0] = 1'b1; b2[0][1] = 1'b0; b2[1][0] = 1'b0; b2[1][1] = 1'b1;
        l2[0][0] = 1'b0; l2[0][1] = 1'b1; l2[1][0] = 1'bx; l2[1][1] = 1'bz;

        b3[0][0][0] = 1'b1; b3[0][0][1] = 1'b0; b3[0][1][0] = 1'b1; b3[0][1][1] = 1'b0;
        b3[1][0][0] = 1'b0; b3[1][0][1] = 1'b1; b3[1][1][0] = 1'b0; b3[1][1][1] = 1'b0;

        l3[0][0][0] = 1'b1; l3[0][0][1] = 1'bx; l3[0][1][0] = 1'bz; l3[0][1][1] = 1'b0;
        l3[1][0][0] = 1'b0; l3[1][0][1] = 1'b1; l3[1][1][0] = 1'bx; l3[1][1][1] = 1'bz;

        rc = c_annex_i_2d_3d_scalar_oa(b2, l2, b3, l3);
        $display("ANNEXI rc=%0d b2=%b%b%b%b l2=%b%b%b%b b3=%b%b l3=%b%b%b%b",
                 rc, b2[0][0], b2[0][1], b2[1][0], b2[1][1],
                 l2[0][0], l2[0][1], l2[1][0], l2[1][1],
                 b3[0][0][0], b3[1][1][1],
                 l3[0][0][0], l3[0][0][1], l3[0][1][0], l3[0][1][1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_annex_i.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // b2_ones=2, l2_known=2, b3_ones=3, l3_known=4 -> rc = 2234
  EXPECT_NE(res->stdout_text.find("ANNEXI rc=2234 b2=0110 l2=10xz b3=01 l3=0xz1"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppDpiTrack2Test, HermeticWriteDpiExportStubFileCompilesWithHostCc) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct {
        byte a;
        longint b;
      } s_t;

      export "DPI-C" c_exp_add = function sv_add;
      function int sv_add(input int x, output logic [7:0] y, inout real z);
        y = x[7:0];
        z = z + 1.0;
        return x + 1;
      endfunction

      export "DPI-C" c_exp_struct = function sv_struct_fn;
      function void sv_struct_fn(input s_t s, output int m[2][2]);
        m[0][0] = s.a;
      endfunction

      export "DPI-C" c_exp_task = task sv_task;
      task sv_task(input string msg, output int done);
        done = (msg.len() > 0) ? 1 : 0;
      endtask
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_hermetic_stub.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path() /
      ("svpp_hermetic_stub_" + std::to_string(static_cast<long>(::getpid())));
  const std::filesystem::path stub_c = tmp_dir / "dpi_exports_stub.c";
  const std::filesystem::path stub_o = tmp_dir / "dpi_exports_stub.o";

  auto wst = svpp::dpi::WriteDpiExportStubFile(*design, stub_c);
  ASSERT_TRUE(wst.has_value()) << wst.error().Format();
  ASSERT_TRUE(std::filesystem::exists(stub_c));

  std::ifstream ifs(stub_c);
  const std::string src((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  EXPECT_NE(src.find("c_exp_add"), std::string::npos);
  EXPECT_NE(src.find("c_exp_struct"), std::string::npos);
  EXPECT_NE(src.find("c_exp_task"), std::string::npos);
  EXPECT_NE(src.find("svpp_dpi_get_export_shim"), std::string::npos);
  EXPECT_NE(src.find("SVPP_DPI_EXPORT_API"), std::string::npos);
  EXPECT_NE(src.find("INCLUDED_SVDPI"), std::string::npos);

  const std::string cmd = "cc -std=c11 -Wall -Wextra -Wpedantic -Werror -c '" + stub_c.string() +
                          "' -o '" + stub_o.string() + "' 2>&1";
  FILE* pipe = ::popen(cmd.c_str(), "r");
  ASSERT_NE(pipe, nullptr);
  std::string cc_out;
  std::array<char, 256> buf{};
  while (const size_t n = std::fread(buf.data(), 1, buf.size(), pipe)) {
    cc_out.append(buf.data(), n);
  }
  const int raw_rc = ::pclose(pipe);

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);

  ASSERT_TRUE(WIFEXITED(raw_rc)) << cc_out;
  EXPECT_EQ(WEXITSTATUS(raw_rc), 0) << cc_out;
}

TEST(SvppDpiTrack2Test, ExportFixed2DArrayOutputAndInoutRoundTrip) {
  constexpr std::string_view kSv = R"sv(
    module top;
      export "DPI-C" function sv_fill_and_scale_2d;
      function void sv_fill_and_scale_2d(output int out_m[2][3], inout int io_m[2][2]);
        for (int r = 0; r < 2; r++)
          for (int c = 0; c < 3; c++)
            out_m[r][c] = (r + 1) * 100 + c * 10 + 7;
        for (int r = 0; r < 2; r++)
          for (int c = 0; c < 2; c++)
            io_m[r][c] = io_m[r][c] * 2 + r + c;
      endfunction

      import "DPI-C" context function int c_call_export_fixed_2d();
      int rc;
      initial begin
        rc = c_call_export_fixed_2d();
        $display("EXP_FIX2D rc=%0d", rc);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_exp_fix2d.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("EXP_FIX2D rc=436"), std::string::npos) << res->stdout_text;
}

TEST(SvppDpiTrack2Test, ExportUnpackedStructWithStringsOutputAndInoutNoUaf) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct {
        int id;
        string name;
        string tag;
      } str_rec_t;

      export "DPI-C" function sv_fill_str_struct;
      function void sv_fill_str_struct(output str_rec_t out_s, inout str_rec_t io_s);
        out_s.id = 42;
        out_s.name = "sv_out_alpha_long_string_no_sso";
        out_s.tag = "sv_out_beta_long_string_no_sso";
        io_s.id = io_s.id + 10;
        io_s.name = {io_s.name, "_updated_by_sv_long"};
        io_s.tag = {io_s.tag, "_suffix_long_heap_alloc"};
      endfunction

      import "DPI-C" context function int c_call_export_struct_strings();
      int rc;
      initial begin
        rc = c_call_export_struct_strings();
        $display("EXP_STR_STRUCT rc=%0d", rc);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_exp_str_struct.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("EXP_STR_STRUCT rc=59"), std::string::npos) << res->stdout_text;
}

TEST(SvppDpiTrack2Test, DisabledExportDpiTaskReturnsOneAndSetsDisabledState) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" context task c_import_calls_disabled_export_task();
      import "DPI-C" function int c_query_disable_task_results(
          output int rc, output int before_ack, output int after_ack);

      export "DPI-C" task sv_blocking_export_task;
      task sv_blocking_export_task();
        #20;
      endtask

      int ok, rc, before_ack, after_ack;

      initial begin : blk_disable_dpi
        c_import_calls_disabled_export_task();
      end

      initial begin
        #5;
        disable blk_disable_dpi;
        #2;
        ok = c_query_disable_task_results(rc, before_ack, after_ack);
        $display("DISABLE_DPI ok=%0d rc=%0d before=%0d after=%0d t=%0t",
                 ok, rc, before_ack, after_ack, $time);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_disable_export_task.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("DISABLE_DPI ok=1 rc=1 before=1 after=0 t=7"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppDpiTrack2Test, EmptyStructOpenArrayGetArrayPtrIsNull) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct {
        int a;
        byte b;
      } pair_s_t;

      import "DPI-C" function int c_check_empty_struct_open_array(input pair_s_t arr[]);
      pair_s_t empty_arr[];
      int is_null;
      initial begin
        is_null = c_check_empty_struct_open_array(empty_arr);
        $display("EMPTY_SOA_NULL=%0d", is_null);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_empty_soa.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("EMPTY_SOA_NULL=1"), std::string::npos) << res->stdout_text;
}

TEST(SvppDpiTrack2Test, PackageDpiImportScopedContextAndWildcardPropagation) {
  constexpr std::string_view kSv = R"sv(
    package dpi_shadow_pkg;
      localparam int ROWS = 9;
      localparam int COLS = 9;
      typedef struct packed {
        bit [7:0] decoy;
      } pkt_t;
    endpackage

    package dpi_iface_pkg;
      localparam int ROWS = 4;
      localparam int COLS = 4;
      localparam int OUT_R = 2;
      localparam int OUT_C = 3;
      typedef struct packed {
        bit [15:0] hi;
        bit [31:0] lo;
      } pkt_t;

      import "DPI-C" function void c_packed_struct_2state_swap(
          input pkt_t in_s, output pkt_t out_s);
      import "DPI-C" function int c_fixed_2d_bit8(
          input bit [7:0] a[ROWS][COLS], output int out_b[OUT_R][OUT_C]);
    endpackage

    module top;
      import dpi_iface_pkg::*;

      class caller_c;
        function int run_fixed();
          bit [7:0] grid[ROWS][COLS];
          int out_b[OUT_R][OUT_C];
          for (int r = 0; r < ROWS; r++)
            for (int c = 0; c < COLS; c++)
              grid[r][c] = 8'(r * 4 + c + 1);
          return c_fixed_2d_bit8(grid, out_b) + out_b[1][2];
        endfunction
      endclass

      initial begin
        automatic caller_c obj = new();
        pkt_t pin, pout;
        int sum_and_cell;
        pin.hi = 16'h0041;
        pin.lo = 32'h12345678;
        c_packed_struct_2state_swap(pin, pout);
        sum_and_cell = obj.run_fixed();
        $display("PKG_DPI hi=%04h lo=%08h arr=%0d", pout.hi, pout.lo, sum_and_cell);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_pkg_wildcard_scoped.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_TRACK2_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // sum(1..16) = 136 (0x88, sum & 0xF = 8); out_b[1][2] = 2*100 + 2*10 + 8 = 228; 136 + 228 = 364.
  // lo ^ 0xA5A5A5A5 = 0xB791F3DD; hi + 1 = 0x0042.
  EXPECT_NE(res->stdout_text.find("PKG_DPI hi=0042 lo=b791f3dd arr=364"), std::string::npos)
      << res->stdout_text;
}

#endif

}  // namespace
