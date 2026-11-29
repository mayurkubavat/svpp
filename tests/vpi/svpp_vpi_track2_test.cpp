/// @file svpp_vpi_track2_test.cpp
/// @brief IEEE 1800-2023 §36-§38 VPI Completeness Suite:
///   - Full `vpi_iterate` / `vpi_scan` hierarchy walk (`vpiModule`, `vpiInternalScope`, `vpiNet`,
///     `vpiReg`, `vpiPort` with `vpiDirection`, `vpiParameter`)
///   - Region-accurate `cbReadWriteSynch` -> Active settle -> `cbReadOnlySynch` (with read-only
///     `vpi_put_value` rejection + `vpi_chk_error`), `cbAfterDelay`, `cbValueChange`,
///     `cbStartOfSimulation`, `cbEndOfSimulation`
///   - `vpi_get_value` (bin/hex/int/vector including X/Z), `vpi_put_value` (`vpiNoDelay`,
///     `vpiInertialDelay` pulse cancellation, `vpiForceFlag`, `vpiReleaseFlag`)

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"

namespace {

TEST(SvppVpiTrack2Test, HierarchyWalkRegionCallbacksForceReleaseAndInertialDelay) {
  constexpr std::string_view kSv = R"sv(
    module sub #(parameter int W = 8) (
      input  logic [W-1:0] a,
      output logic [W-1:0] y
    );
      wire [W-1:0] w_tmp;
      logic [W-1:0] r_dbg;
      assign w_tmp = a + 8'd1;
      assign y = w_tmp;
      always_comb r_dbg = w_tmp;
    endmodule

    module top;
      logic [7:0] a = 8'd5;
      logic [7:0] y;
      logic [7:0] inert_sig = 8'h11;

      sub #(8) u_sub(.a(a), .y(y));

      initial begin
        #15;
        $display("SV_T15 a=%h y=%h", a, y);
        #7; // t=22: while u_sub.y is forced to 0xf0!
        a = 8'h30;
        #1; // t=23: y must still be forced 0xf0 despite a changing to 0x30!
        $display("SV_FORCED a=%h y=%h", a, y);
        #3; // t=26: after release at t=25, y must reflect a+1 = 0x31!
        $display("SV_RELEASED a=%h y=%h", a, y);
        #14; // t=40: after inertial write at t=33 (0x55 at t=31 was cancelled!)
        $display("SV_FINAL inert=%h", inert_sig);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_track2.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);
  ASSERT_TRUE(vpi.LoadPlugin(SVPP_VPI_TRACK2_PLUGIN_PATH).has_value());

  auto res = vpi.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  const std::string& vlog = vpi.VpiLog();
  const std::string& svout = res->stdout_text;

  // 1. Hierarchy walk verified: 1 top, 1 sub, >=1 wire net, >=1 reg, 1 input port, 1 output port,
  //    >=1 parameter with W=8.
  EXPECT_NE(vlog.find("WALK top=1 sub=1 nets=1"), std::string::npos) << vlog;
  EXPECT_NE(vlog.find("pin=1 pout=1 params=1 W=8"), std::string::npos) << vlog;

  // 2. Region ordering at t=10: ReadWriteSynch ran BEFORE ReadOnlySynch, wrote a=0x2a,
  //    ReadOnlySynch saw settled combinational output y=0x2b and rejected illegal vpi_put_value!
  EXPECT_NE(vlog.find("RW t=10 ro_yet=0"), std::string::npos) << vlog;
  EXPECT_NE(vlog.find("RO t=10 order=1 y_hex=2b"), std::string::npos) << vlog;
  EXPECT_NE(svout.find("SV_T15 a=2a y=2b"), std::string::npos) << svout;

  // 3. Force at t=20 overrode continuous assign even when `a` changed at t=22; release at t=25
  //    restored `y = a + 1 = 0x31`!
  EXPECT_NE(vlog.find("FORCE bin=11110000 hex=f0 int=240 aval=240 bval=0"), std::string::npos)
      << vlog;
  EXPECT_NE(svout.find("SV_FORCED a=30 y=f0"), std::string::npos) << svout;
  EXPECT_NE(vlog.find("RELEASE y_int=49"), std::string::npos) << vlog;
  EXPECT_NE(svout.find("SV_RELEASED a=30 y=31"), std::string::npos) << svout;

  // 4. Inertial delay cancellation: 0x55 scheduled for t=31 was CANCELLED by 0x77 scheduled at
  //    t=27 for t=33! So `VC t=31 val=55` MUST NOT appear, and `VC t=33 val=77` MUST appear!
  EXPECT_EQ(vlog.find("val=55"), std::string::npos) << vlog;
  EXPECT_NE(vlog.find("VC t=33 val=77"), std::string::npos) << vlog;
  EXPECT_NE(svout.find("SV_FINAL inert=77"), std::string::npos) << svout;

  // 5. End-of-sim checks: ro_put_rejected=1, cbForce=1, cbRelease=1.
  EXPECT_NE(vlog.find("ro_rej=1 fcb=1 rcb=1"), std::string::npos) << vlog;
}

TEST(SvppVpiTrack2Test, FourStateVectorAndHexFormatsRoundTrip) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [11:0] bus = 12'b1010_xxxx_zzzz;
      logic [3:0]  nib_x = 4'bxxxx;
      logic [3:0]  nib_z = 4'bzzzz;
      logic [3:0]  nib_mix = 4'b1xxx;
      initial begin
        #5;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_4state.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);

  vpiHandle h = vpi_handle_by_name("top.bus", nullptr);
  ASSERT_NE(h, nullptr);

  s_vpi_value vh{};
  vh.format = vpiHexStrVal;
  vpi_get_value(h, &vh);
  EXPECT_STREQ(vh.value.str, "axz");

  // IEEE 1800 §38.3.2 octal formatting on non-multiple-of-3 widths (4-bit).
  s_vpi_value vo{};
  vo.format = vpiOctStrVal;
  vpi_get_value(vpi_handle_by_name("top.nib_x", nullptr), &vo);
  EXPECT_STREQ(vo.value.str, "xx");
  vo.format = vpiOctStrVal;
  vpi_get_value(vpi_handle_by_name("top.nib_z", nullptr), &vo);
  EXPECT_STREQ(vo.value.str, "zz");
  vo.format = vpiOctStrVal;
  vpi_get_value(vpi_handle_by_name("top.nib_mix", nullptr), &vo);
  EXPECT_STREQ(vo.value.str, "1x");

  s_vpi_value vb{};
  vb.format = vpiBinStrVal;
  vpi_get_value(h, &vb);
  EXPECT_STREQ(vb.value.str, "1010xxxxzzzz");

  s_vpi_value vv{};
  vv.format = vpiVectorVal;
  vpi_get_value(h, &vv);
  ASSERT_NE(vv.value.vector, nullptr);
  // IEEE 1800: bit=0 -> a=0,b=0; bit=1 -> a=1,b=0; bit=Z -> a=0,b=1; bit=X -> a=1,b=1.
  // 12'b1010_xxxx_zzzz -> aval = 12'b1010_1111_0000 = 0xAF0, bval = 12'b0000_1111_1111 = 0x0FF.
  EXPECT_EQ(vv.value.vector[0].aval & 0xFFFu, 0xAF0u);
  EXPECT_EQ(vv.value.vector[0].bval & 0xFFFu, 0x0FFu);

  // Put a new 4-state vector via `vpiVectorVal` and verify read-back!
  s_vpi_vecval_vpi new_vec{.aval = 0x50Fu, .bval = 0x0F0u};  // 12'b0101_zzzz_1111
  s_vpi_value put_v{};
  put_v.format = vpiVectorVal;
  put_v.value.vector = &new_vec;
  ASSERT_NE(vpi_put_value(h, &put_v, nullptr, vpiNoDelay), nullptr);

  vh.format = vpiHexStrVal;
  vpi_get_value(h, &vh);
  EXPECT_STREQ(vh.value.str, "5zf");
}

}  // namespace
