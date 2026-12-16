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

  // §23.2.2.3. The input defaults to a net alongside w_tmp. The explicitly
  // typed output defaults to a variable alongside r_dbg.
  EXPECT_NE(vlog.find("WALK top=1 sub=1 nets=2 regs=2 pin=1 pout=1 params=1 W=8"),
            std::string::npos)
      << vlog;
  for (const auto* name : {"top.u_sub.a", "top.u_sub.w_tmp"}) {
    const auto handle = vpi_handle_by_name(name, nullptr);
    ASSERT_NE(handle, nullptr) << name;
    EXPECT_EQ(vpi_get(vpiType, handle), vpiNet) << name;
  }
  for (const auto* name : {"top.u_sub.y", "top.u_sub.r_dbg"}) {
    const auto handle = vpi_handle_by_name(name, nullptr);
    ASSERT_NE(handle, nullptr) << name;
    EXPECT_EQ(vpi_get(vpiType, handle), vpiReg) << name;
  }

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

TEST(SvppVpiTrack2Test, HandleAndCallbackSlotRecyclingNoLeak) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] bus = 8'h00;
      initial begin
        #1000;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_recycle.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);

  vpiHandle bus = vpi_handle_by_name("top.bus", nullptr);
  ASSERT_NE(bus, nullptr);

  // Allocate & free 500 transient bit-select and iterator handles; verify zero leaked slots.
  for (int i = 0; i < 500; ++i) {
    vpiHandle bit = vpi_handle_by_index(bus, i % 8);
    ASSERT_NE(bit, nullptr);
    EXPECT_EQ(vpi_free_object(bit), 1);
    vpiHandle it = vpi_iterate(vpiReg, vpi_handle_by_name("top", nullptr));
    ASSERT_NE(it, nullptr);
    while (vpi_scan(it) != nullptr) {
    }
  }
  EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);

  // Register 400 one-shot cbAfterDelay callbacks; after run, all slots & handles must be recycled.
  static int fired = 0;
  fired = 0;
  auto cb_fn = [](p_cb_data /*data*/) -> PLI_INT32 {
    ++fired;
    return 0;
  };
  for (int t = 1; t <= 400; ++t) {
    s_vpi_time tm{};
    tm.type = vpiSimTime;
    tm.low = static_cast<PLI_UINT32>(t);
    s_cb_data cb{};
    cb.reason = cbAfterDelay;
    cb.cb_rtn = cb_fn;
    cb.time = &tm;
    ASSERT_NE(vpi_register_cb(&cb), nullptr);
  }
  EXPECT_EQ(vpi.ActiveCallbackCount(), 400u);

  auto res = vpi.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(fired, 400);
  EXPECT_EQ(vpi.ActiveCallbackCount(), 0u);
  EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
}

TEST(SvppVpiTrack2Test, SvObjectModelBitSlice2DArrayStructRealStringGenScopeAndVlogArgs) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct packed {
        logic [3:0] hi;
        logic [3:0] lo;
      } pair_t;

      logic [7:0] bus = 8'h00;
      pair_t      pkt = 8'hA5;
      logic [7:0] arr2d [0:1][0:1];
      real        r_sig;
      string      str_sig;

      genvar g;
      generate
        for (g = 0; g < 2; g = g + 1) begin : gen_lane
          logic [7:0] lane_reg;
          initial lane_reg = 8'h20 + g[7:0];
        end
      endgenerate

      initial begin
        #5 bus = 8'h02;  // flips bit 1 only (bit 0 stays 0)
        #5 bus = 8'h03;  // flips bit 0 (0 -> 1)
        #5 $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_sv_obj.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);
  vpi.SetProductVersion("1.6.0");
  vpi.SetVlogArgs({"svpp", "+UVM_TESTNAME=vpi_test", "+SEED=7"});

  // 1. vpi_get_vlog_info forwards argc/argv and version.
  s_vpi_vlog_info info{};
  ASSERT_EQ(vpi_get_vlog_info(&info), 1);
  EXPECT_EQ(info.argc, 3);
  ASSERT_NE(info.argv, nullptr);
  EXPECT_STREQ(info.argv[1], "+UVM_TESTNAME=vpi_test");
  EXPECT_STREQ(info.version, "1.6.0");

  // 2. Bit-select handle + bit-filtered cbValueChange.
  vpiHandle bus = vpi_handle_by_name("top.bus", nullptr);
  ASSERT_NE(bus, nullptr);
  vpiHandle bit0 = vpi_handle_by_index(bus, 0);
  ASSERT_NE(bit0, nullptr);
  EXPECT_EQ(vpi_get(vpiType, bit0), vpiRegBit);
  static int bit0_events = 0;
  bit0_events = 0;
  s_cb_data bit_cb{};
  bit_cb.reason = cbValueChange;
  bit_cb.obj = bit0;
  bit_cb.cb_rtn = [](p_cb_data /*d*/) -> PLI_INT32 {
    ++bit0_events;
    return 0;
  };
  vpiHandle bit_cb_hdl = vpi_register_cb(&bit_cb);
  ASSERT_NE(bit_cb_hdl, nullptr);

  // 3. 2D unpacked array indexing + cbValueChange.
  vpiHandle arr = vpi_handle_by_name("top.arr2d", nullptr);
  ASSERT_NE(arr, nullptr);
  vpiHandle row1 = vpi_handle_by_index(arr, 1);
  ASSERT_NE(row1, nullptr);
  EXPECT_EQ(vpi_get(vpiType, row1), vpiRegArray);
  vpiHandle elem10 = vpi_handle_by_index(row1, 0);
  ASSERT_NE(elem10, nullptr);
  EXPECT_EQ(vpi_get(vpiType, elem10), vpiMemoryWord);
  static int arr_events = 0;
  arr_events = 0;
  s_cb_data arr_cb{};
  arr_cb.reason = cbValueChange;
  arr_cb.obj = elem10;
  arr_cb.cb_rtn = [](p_cb_data /*d*/) -> PLI_INT32 {
    ++arr_events;
    return 0;
  };
  vpiHandle arr_cb_hdl = vpi_register_cb(&arr_cb);
  ASSERT_NE(arr_cb_hdl, nullptr);
  s_vpi_value av{};
  av.format = vpiIntVal;
  av.value.integer = 0x7E;
  ASSERT_NE(vpi_put_value(elem10, &av, nullptr, vpiNoDelay), nullptr);
  EXPECT_EQ(arr_events, 1);
  s_vpi_value av_rd{};
  av_rd.format = vpiIntVal;
  vpi_get_value(elem10, &av_rd);
  EXPECT_EQ(av_rd.value.integer, 0x7E);

  // 4. Packed struct member read/write.
  vpiHandle pkt = vpi_handle_by_name("top.pkt", nullptr);
  ASSERT_NE(pkt, nullptr);
  EXPECT_EQ(vpi_get(vpiType, pkt), vpiStructVar);
  EXPECT_EQ(vpi_get(vpiPacked, pkt), 1);
  vpiHandle fld_hi = vpi_handle_by_name("hi", pkt);
  ASSERT_NE(fld_hi, nullptr);
  s_vpi_value fv{};
  fv.format = vpiIntVal;
  vpi_get_value(fld_hi, &fv);
  EXPECT_EQ(fv.value.integer, 0xA);
  fv.value.integer = 0x3;
  ASSERT_NE(vpi_put_value(fld_hi, &fv, nullptr, vpiNoDelay), nullptr);
  s_vpi_value pv{};
  pv.format = vpiIntVal;
  vpi_get_value(pkt, &pv);
  EXPECT_EQ(pv.value.integer, 0x35);

  // 5. Real and String signal read/write.
  vpiHandle r_hdl = vpi_handle_by_name("top.r_sig", nullptr);
  ASSERT_NE(r_hdl, nullptr);
  EXPECT_EQ(vpi_get(vpiType, r_hdl), vpiRealVar);
  s_vpi_value rv{};
  rv.format = vpiRealVal;
  rv.value.real = 3.14159;
  ASSERT_NE(vpi_put_value(r_hdl, &rv, nullptr, vpiNoDelay), nullptr);
  s_vpi_value rv_rd{};
  rv_rd.format = vpiRealVal;
  vpi_get_value(r_hdl, &rv_rd);
  EXPECT_NEAR(rv_rd.value.real, 3.14159, 1e-9);

  vpiHandle s_hdl = vpi_handle_by_name("top.str_sig", nullptr);
  ASSERT_NE(s_hdl, nullptr);
  EXPECT_EQ(vpi_get(vpiType, s_hdl), vpiStringVar);
  char msg[] = "svpp_vpi";
  s_vpi_value sv{};
  sv.format = vpiStringVal;
  sv.value.str = msg;
  ASSERT_NE(vpi_put_value(s_hdl, &sv, nullptr, vpiNoDelay), nullptr);
  s_vpi_value sv_rd{};
  sv_rd.format = vpiStringVal;
  vpi_get_value(s_hdl, &sv_rd);
  EXPECT_STREQ(sv_rd.value.str, "svpp_vpi");

  // 6. Generate scope hierarchy (`top.gen_lane[1].lane_reg`).
  vpiHandle top = vpi_handle_by_name("top", nullptr);
  vpiHandle gen_arr = vpi_handle_by_name("gen_lane", top);
  ASSERT_NE(gen_arr, nullptr);
  EXPECT_EQ(vpi_get(vpiType, gen_arr), vpiGenScopeArray);
  vpiHandle gen1 = vpi_handle_by_index(gen_arr, 1);
  ASSERT_NE(gen1, nullptr);
  EXPECT_EQ(vpi_get(vpiType, gen1), vpiGenScope);
  vpiHandle lane1 = vpi_handle_by_name("lane_reg", gen1);
  ASSERT_NE(lane1, nullptr);

  auto res = vpi.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // `bus` changed twice (00->02, 02->03), but bit 0 only changed ONCE!
  EXPECT_EQ(bit0_events, 1);
  s_vpi_value lv{};
  lv.format = vpiIntVal;
  vpi_get_value(lane1, &lv);
  EXPECT_EQ(lv.value.integer, 0x21);

  EXPECT_EQ(vpi_remove_cb(bit_cb_hdl), 1);
  EXPECT_EQ(vpi_remove_cb(arr_cb_hdl), 1);
  EXPECT_EQ(vpi_free_object(bit0), 1);
  EXPECT_EQ(vpi_free_object(row1), 1);
  EXPECT_EQ(vpi_free_object(elem10), 1);
  EXPECT_EQ(vpi_free_object(fld_hi), 1);
  EXPECT_EQ(vpi.ActiveCallbackCount(), 0u);
  EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
}

}  // namespace
