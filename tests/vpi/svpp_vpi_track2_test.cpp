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

  // 5. End-of-sim checks: ro_put_rejected=1, cbForce=1, cbRelease=1, assertion sys lifecycle=1/1.
  EXPECT_NE(vlog.find("ro_rej=1 fcb=1 rcb=1 asys_s=1 asys_e=1"), std::string::npos) << vlog;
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

TEST(SvppVpiTrack2Test, AssertionVpiEnumerationIntrospectionAndInfo) {
  constexpr std::string_view kSv = R"sv(
    module child(input logic clk, input logic sig);
      p_child: assert property (@(posedge clk) sig);
    endmodule

    module top;
      logic clk = 0;
      logic req = 0;
      logic ack = 1;
      always #5 clk = ~clk;

      child u_child(.clk(clk), .sig(ack));

      p_req_ack: assert property (@(posedge clk) req |=> ack);
      m_ack_hi:  assume property (@(posedge clk) ack);
      c_req_hit: cover  property (@(posedge clk) req);

      initial begin
        imm_chk: assert (ack == 1'b1);
        def0_chk: assert #0 (ack == 1'b1);
        fin_chk: assert final (ack == 1'b1);
        #12;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_assert_enum.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);

  // 1. Global enumeration with `vpi_iterate(vpiAssertion, nullptr)`.
  std::vector<std::string> all_names;
  vpiHandle it_all = vpi_iterate(vpiAssertion, nullptr);
  ASSERT_NE(it_all, nullptr);
  while (vpiHandle ah = vpi_scan(it_all)) {
    all_names.emplace_back(vpi_get_str(vpiFullName, ah));
  }
  EXPECT_GE(all_names.size(), 7u);

  // 2. Per-scope enumeration (`top` vs `top.u_child`).
  vpiHandle top_h = vpi_handle_by_name("top", nullptr);
  vpiHandle child_h = vpi_handle_by_name("top.u_child", nullptr);
  ASSERT_NE(top_h, nullptr);
  ASSERT_NE(child_h, nullptr);

  int child_count = 0;
  vpiHandle it_child = vpi_iterate(vpiAssertion, child_h);
  ASSERT_NE(it_child, nullptr);
  while (vpiHandle ah = vpi_scan(it_child)) {
    ++child_count;
    EXPECT_STREQ(vpi_get_str(vpiName, ah), "p_child");
    EXPECT_STREQ(vpi_get_str(vpiFullName, ah), "top.u_child.p_child");
    EXPECT_EQ(vpi_get(vpiType, ah), vpiAssert);
    EXPECT_EQ(vpi_handle(vpiScope, ah), child_h);
  }
  EXPECT_EQ(child_count, 1);

  int top_count = 0;
  vpiHandle it_top = vpi_iterate(vpiAssertion, top_h);
  ASSERT_NE(it_top, nullptr);
  while (vpi_scan(it_top) != nullptr) {
    ++top_count;
  }
  EXPECT_EQ(top_count, 6);

  // 3. Direct lookup & `vpi_get_assertion_info` on concurrent + immediate/final assertions.
  vpiHandle p_h = vpi_handle_by_name("top.p_req_ack", nullptr);
  ASSERT_NE(p_h, nullptr);
  EXPECT_EQ(vpi_get(vpiType, p_h), vpiAssert);
  EXPECT_EQ(vpi_get(vpiAssertionDirective, p_h), vpiAssert);
  EXPECT_EQ(vpi_get(vpiIsFinal, p_h), 0);
  EXPECT_GT(vpi_get(vpiLineNo, p_h), 0);
  EXPECT_STREQ(vpi_get_str(vpiName, p_h), "p_req_ack");
  EXPECT_STREQ(vpi_get_str(vpiFullName, p_h), "top.p_req_ack");
  EXPECT_STREQ(vpi_get_str(vpiFile, p_h), "vpi_assert_enum.sv");
  EXPECT_EQ(vpi_handle(vpiScope, p_h), top_h);
  vpiHandle clk_h = vpi_handle_by_name("top.clk", nullptr);
  ASSERT_NE(clk_h, nullptr);
  EXPECT_EQ(vpi_handle(vpiClockingEvent, p_h), clk_h);

  s_vpi_assertion_info ainfo{};
  ASSERT_EQ(vpi_get_assertion_info(p_h, &ainfo), 1);
  EXPECT_STREQ(ainfo.assertname, "p_req_ack");
  EXPECT_EQ(ainfo.instance, top_h);
  EXPECT_STREQ(ainfo.defname, "top");
  EXPECT_EQ(ainfo.clock, clk_h);
  EXPECT_EQ(ainfo.directive_type, vpiAssert);
  EXPECT_STREQ(ainfo.sourceinfo.fileName, "vpi_assert_enum.sv");
  EXPECT_EQ(ainfo.sourceinfo.startLine, vpi_get(vpiLineNo, p_h));

  vpiHandle m_h = vpi_handle_by_name("m_ack_hi", top_h);
  ASSERT_NE(m_h, nullptr);
  EXPECT_EQ(vpi_get(vpiType, m_h), vpiAssume);

  vpiHandle c_h = vpi_handle_by_name("c_req_hit", top_h);
  ASSERT_NE(c_h, nullptr);
  EXPECT_EQ(vpi_get(vpiType, c_h), vpiCover);

  vpiHandle imm_h = vpi_handle_by_name("imm_chk", top_h);
  vpiHandle fin_h = vpi_handle_by_name("fin_chk", top_h);
  ASSERT_NE(imm_h, nullptr);
  ASSERT_NE(fin_h, nullptr);
  EXPECT_EQ(vpi_get(vpiType, imm_h), vpiImmediateAssert);
  EXPECT_EQ(vpi_get(vpiIsFinal, imm_h), 0);
  EXPECT_EQ(vpi_get(vpiType, fin_h), vpiImmediateAssert);
  EXPECT_EQ(vpi_get(vpiIsFinal, fin_h), 1);

  EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
}

TEST(SvppVpiTrack2Test, AssertionVpiCallbacksAttemptTimesControlAndSafeRemoval) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 0;
      logic req = 0;
      logic ack_good = 0;
      logic ack_bad = 0;

      always #5 clk = ~clk;

      p_pass: assert property (@(posedge clk) req |=> ack_good);
      p_fail: assert property (@(posedge clk) req |=> ack_bad);

      initial begin
        // Cycle 1 (posedge at t=5): req=1; Cycle 2 (t=15): ack_good=1, ack_bad=0.
        #2 req = 1; ack_good = 0; ack_bad = 0;
        #10 req = 0; ack_good = 1; ack_bad = 0;
        // Cycle 3 (posedge at t=25): req=1; Cycle 4 (t=35): ack_good=1, ack_bad=0.
        #10 req = 1; ack_good = 0; ack_bad = 0;
        #10 req = 0; ack_good = 1; ack_bad = 0;
        #10 $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_assert_cb.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);

  vpiHandle p_pass = vpi_handle_by_name("top.p_pass", nullptr);
  vpiHandle p_fail = vpi_handle_by_name("top.p_fail", nullptr);
  ASSERT_NE(p_pass, nullptr);
  ASSERT_NE(p_fail, nullptr);

  struct CbState {
    int per_pass_cnt = 0;
    int per_fail_cnt = 0;
    int global_pass_cnt = 0;
    int global_fail_cnt = 0;
    int sys_start_cnt = 0;
    int sys_end_cnt = 0;
    int ctrl_disable_cnt = 0;
    int ctrl_enable_cnt = 0;
    vpiHandle self_remove_hdl = nullptr;
    std::vector<uint64_t> global_fail_start_times;
    std::vector<uint64_t> global_fail_event_times;
    std::vector<uint64_t> per_pass_start_times;
    bool saw_fail_expr = false;
  };
  CbState state;

  auto on_per_pass = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle assertion,
                        p_vpi_attempt_info info, PLI_BYTE8* udata) -> PLI_INT32 {
    auto* st = reinterpret_cast<CbState*>(udata);
    if (reason == cbAssertionSuccess && assertion != nullptr && info != nullptr) {
      ++st->per_pass_cnt;
      const uint64_t start_t = (static_cast<uint64_t>(info->attemptStartTime.high) << 32u) |
                               static_cast<uint64_t>(info->attemptStartTime.low);
      st->per_pass_start_times.push_back(start_t);
    }
    return 0;
  };

  auto on_per_fail_self_remove = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle assertion,
                                    p_vpi_attempt_info info, PLI_BYTE8* udata) -> PLI_INT32 {
    auto* st = reinterpret_cast<CbState*>(udata);
    if (reason == cbAssertionFailure && assertion != nullptr && info != nullptr) {
      ++st->per_fail_cnt;
      if (info->detail.failExpr != nullptr) {
        st->saw_fail_expr = true;
      }
      // Exercise reentrancy-safe `vpi_remove_cb()` from inside the callback itself!
      if (st->self_remove_hdl != nullptr) {
        EXPECT_EQ(vpi_remove_cb(st->self_remove_hdl), 1);
        st->self_remove_hdl = nullptr;
      }
    }
    return 0;
  };

  auto on_global_pass = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle assertion,
                           p_vpi_attempt_info /*info*/, PLI_BYTE8* udata) -> PLI_INT32 {
    auto* st = reinterpret_cast<CbState*>(udata);
    if (reason == cbAssertionSuccess && assertion != nullptr) {
      ++st->global_pass_cnt;
    }
    return 0;
  };

  auto on_global_fail = [](PLI_INT32 reason, p_vpi_time cb_time, vpiHandle assertion,
                           p_vpi_attempt_info info, PLI_BYTE8* udata) -> PLI_INT32 {
    auto* st = reinterpret_cast<CbState*>(udata);
    if (reason == cbAssertionFailure && assertion != nullptr && cb_time != nullptr &&
        info != nullptr) {
      ++st->global_fail_cnt;
      const uint64_t ev_t =
          (static_cast<uint64_t>(cb_time->high) << 32u) | static_cast<uint64_t>(cb_time->low);
      const uint64_t start_t = (static_cast<uint64_t>(info->attemptStartTime.high) << 32u) |
                               static_cast<uint64_t>(info->attemptStartTime.low);
      st->global_fail_event_times.push_back(ev_t);
      st->global_fail_start_times.push_back(start_t);
    }
    return 0;
  };

  auto on_sys_lifecycle = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle assertion,
                             p_vpi_attempt_info /*info*/, PLI_BYTE8* udata) -> PLI_INT32 {
    auto* st = reinterpret_cast<CbState*>(udata);
    EXPECT_EQ(assertion, nullptr);
    if (reason == cbAssertionSysStart) {
      ++st->sys_start_cnt;
    } else if (reason == cbAssertionSysEnd) {
      ++st->sys_end_cnt;
    }
    return 0;
  };

  auto on_ctrl = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle assertion,
                    p_vpi_attempt_info /*info*/, PLI_BYTE8* udata) -> PLI_INT32 {
    auto* st = reinterpret_cast<CbState*>(udata);
    EXPECT_NE(assertion, nullptr);
    if (reason == cbAssertionDisable) {
      ++st->ctrl_disable_cnt;
    } else if (reason == cbAssertionEnable) {
      ++st->ctrl_enable_cnt;
    }
    return 0;
  };

  auto* udata = reinterpret_cast<PLI_BYTE8*>(&state);
  vpiHandle cb_per_pass = vpi_register_assertion_cb(p_pass, cbAssertionSuccess, on_per_pass, udata);
  vpiHandle cb_per_fail =
      vpi_register_assertion_cb(p_fail, cbAssertionFailure, on_per_fail_self_remove, udata);
  state.self_remove_hdl = cb_per_fail;
  vpiHandle cb_glob_pass =
      vpi_register_assertion_cb(nullptr, cbAssertionSuccess, on_global_pass, udata);
  vpiHandle cb_glob_fail =
      vpi_register_assertion_cb(nullptr, cbAssertionFailure, on_global_fail, udata);
  vpiHandle cb_sys_start =
      vpi_register_assertion_cb(nullptr, cbAssertionSysStart, on_sys_lifecycle, udata);
  vpiHandle cb_sys_end =
      vpi_register_assertion_cb(nullptr, cbAssertionSysEnd, on_sys_lifecycle, udata);
  vpiHandle cb_dis = vpi_register_assertion_cb(p_pass, cbAssertionDisable, on_ctrl, udata);
  vpiHandle cb_ena = vpi_register_assertion_cb(p_pass, cbAssertionEnable, on_ctrl, udata);

  ASSERT_NE(cb_per_pass, nullptr);
  ASSERT_NE(cb_per_fail, nullptr);
  ASSERT_NE(cb_glob_pass, nullptr);
  ASSERT_NE(cb_glob_fail, nullptr);
  ASSERT_NE(cb_sys_start, nullptr);
  ASSERT_NE(cb_sys_end, nullptr);
  ASSERT_NE(cb_dis, nullptr);
  ASSERT_NE(cb_ena, nullptr);

  // Verify `vpi_control` disable/enable callbacks before running.
  EXPECT_EQ(vpi_control(vpiAssertionDisable, p_pass), 1);
  EXPECT_EQ(vpi_control(vpiAssertionEnable, p_pass), 1);
  EXPECT_EQ(state.ctrl_disable_cnt, 1);
  EXPECT_EQ(state.ctrl_enable_cnt, 1);

  auto res = vpi.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(state.sys_start_cnt, 1);
  EXPECT_EQ(state.sys_end_cnt, 1);
  EXPECT_EQ(state.per_pass_cnt, 2);
  EXPECT_EQ(state.global_pass_cnt, 2);
  // Per-assertion failure callback removed itself on first failure; global saw both failures!
  EXPECT_EQ(state.per_fail_cnt, 1);
  EXPECT_EQ(state.global_fail_cnt, 2);
  EXPECT_TRUE(state.saw_fail_expr);
  ASSERT_EQ(state.global_fail_event_times.size(), 2u);
  EXPECT_EQ(state.global_fail_event_times[0], 15u);
  EXPECT_EQ(state.global_fail_event_times[1], 35u);
  ASSERT_EQ(state.global_fail_start_times.size(), 2u);
  EXPECT_EQ(state.global_fail_start_times[0], 5u);
  EXPECT_EQ(state.global_fail_start_times[1], 25u);
  ASSERT_EQ(state.per_pass_start_times.size(), 2u);
  EXPECT_EQ(state.per_pass_start_times[0], 5u);
  EXPECT_EQ(state.per_pass_start_times[1], 25u);

  // Clean up remaining callbacks & verify zero leaked slots/handles.
  EXPECT_EQ(vpi_remove_cb(cb_per_pass), 1);
  EXPECT_EQ(vpi_remove_cb(cb_per_fail), 0);  // Already removed inside callback.
  EXPECT_EQ(vpi_remove_cb(cb_glob_pass), 1);
  EXPECT_EQ(vpi_remove_cb(cb_glob_fail), 1);
  EXPECT_EQ(vpi_remove_cb(cb_sys_start), 1);
  EXPECT_EQ(vpi_remove_cb(cb_sys_end), 1);
  EXPECT_EQ(vpi_remove_cb(cb_dis), 1);
  EXPECT_EQ(vpi_remove_cb(cb_ena), 1);
  EXPECT_EQ(vpi.ActiveCallbackCount(), 0u);
  EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
}

TEST(SvppVpiTrack2Test, AssertionVpiVacuousSuccessFiresInDefaultSimulation) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 0;
      logic req = 0;
      logic ack = 0;
      always #5 clk = ~clk;

      p_req_ack: assert property (@(posedge clk) req |=> ack);

      initial begin
        // Cycles 1..3 (t=5, 15, 25): req=0 -> 3 vacuous passes.
        // Cycle 4 (t=35): req=1 -> Cycle 5 (t=45): ack=1 -> 1 non-vacuous pass.
        #32 req = 1;
        #10 req = 0; ack = 1;
        #10 $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_vacuous.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Default RunOptions (NO `+svpp_trace_vacuous_asserts`).
  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);

  vpiHandle p_h = vpi_handle_by_name("top.p_req_ack", nullptr);
  ASSERT_NE(p_h, nullptr);

  struct VacState {
    int vacuous_hits = 0;
    int pass_hits = 0;
  } st;
  auto on_cb = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle /*assertion*/,
                  p_vpi_attempt_info /*info*/, PLI_BYTE8* udata) -> PLI_INT32 {
    auto* s = reinterpret_cast<VacState*>(udata);
    if (reason == cbAssertionVacuousSuccess) {
      ++s->vacuous_hits;
    } else if (reason == cbAssertionSuccess) {
      ++s->pass_hits;
    }
    return 0;
  };
  auto* udata = reinterpret_cast<PLI_BYTE8*>(&st);
  vpiHandle cb_vac = vpi_register_assertion_cb(p_h, cbAssertionVacuousSuccess, on_cb, udata);
  vpiHandle cb_pass = vpi_register_assertion_cb(p_h, cbAssertionSuccess, on_cb, udata);
  ASSERT_NE(cb_vac, nullptr);
  ASSERT_NE(cb_pass, nullptr);

  auto res = vpi.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_GE(st.vacuous_hits, 3);
  EXPECT_EQ(st.pass_hits, 1);
  EXPECT_GE(res->assertions_vacuous, 3u);
  // Default simulation must not bloat `RunResult::assertion_events` with vacuous entries.
  for (const auto& ev : res->assertion_events) {
    EXPECT_NE(ev.outcome, svpp::sim::AssertionOutcome::kVacuous);
  }

  EXPECT_EQ(vpi_remove_cb(cb_vac), 1);
  EXPECT_EQ(vpi_remove_cb(cb_pass), 1);
  EXPECT_EQ(vpi.ActiveCallbackCount(), 0u);
  EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
}

TEST(SvppVpiTrack2Test, AssertionVpiControlPropagatesToKernelExecution) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk = 0;
      logic req = 0;
      logic ack = 0;
      int   fail_action_cnt = 0;
      always #5 clk = ~clk;

      p_chk: assert property (@(posedge clk) req |=> ack)
        else begin
          fail_action_cnt++;
          $display("SV_FAIL_ACTION t=%0t", $time);
        end

      initial begin
        // Window 1: Cycle 1 (t=5) req=1, Cycle 2 (t=15) ack=0 -> fails if enabled.
        #2  req = 1; ack = 0;
        #10 req = 0; ack = 0;
        // Window 2: Cycle 3 (t=25) req=1, Cycle 4 (t=35) ack=0 -> fails if enabled.
        #10 req = 1; ack = 0;
        #10 req = 0; ack = 0;
        #10 $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_ctrl_kernel.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto sid_cnt = design->FindSignal("top.fail_action_cnt");
  ASSERT_TRUE(sid_cnt.has_value());

  // 1. Disabling via `vpi_control(vpiAssertionDisable, h)` stops kernel execution completely.
  {
    svpp::sim::Kernel kernel(*design);
    svpp::vpi::VpiSession vpi(*design, kernel);
    vpiHandle p_h = vpi_handle_by_name("top.p_chk", nullptr);
    ASSERT_NE(p_h, nullptr);
    ASSERT_EQ(vpi_control(vpiAssertionDisable, p_h), 1);

    auto res = vpi.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->assertions_failed, 0u);
    EXPECT_EQ(kernel.State().ReadEffective(*sid_cnt)->ToU64().value_or(99u), 0u);
    EXPECT_EQ(res->stdout_text.find("SV_FAIL_ACTION"), std::string::npos) << res->stdout_text;
  }

  // 2. Disable across Window 1, then re-enable via `vpi_control(vpiAssertionEnable, h)` for
  // Window 2.
  {
    svpp::sim::Kernel kernel(*design);
    svpp::vpi::VpiSession vpi(*design, kernel);
    vpiHandle p_h = vpi_handle_by_name("top.p_chk", nullptr);
    ASSERT_NE(p_h, nullptr);

    int fail_cb_hits = 0;
    auto on_fail = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle /*assertion*/,
                      p_vpi_attempt_info /*info*/, PLI_BYTE8* udata) -> PLI_INT32 {
      if (reason == cbAssertionFailure) {
        ++(*reinterpret_cast<int*>(udata));
      }
      return 0;
    };
    vpiHandle cb_f = vpi_register_assertion_cb(p_h, cbAssertionFailure, on_fail,
                                               reinterpret_cast<PLI_BYTE8*>(&fail_cb_hits));
    ASSERT_NE(cb_f, nullptr);
    ASSERT_EQ(vpi_control(vpiAssertionDisable, p_h), 1);

    auto r1 = kernel.RunUntil(20u);
    ASSERT_TRUE(r1.has_value()) << r1.error().Format();
    EXPECT_EQ(r1->assertions_failed, 0u);
    EXPECT_EQ(fail_cb_hits, 0);
    EXPECT_EQ(kernel.State().ReadEffective(*sid_cnt)->ToU64().value_or(99u), 0u);

    ASSERT_EQ(vpi_control(vpiAssertionEnable, p_h), 1);
    auto r2 = kernel.Run();
    ASSERT_TRUE(r2.has_value()) << r2.error().Format();
    EXPECT_EQ(r2->assertions_failed, 1u);
    EXPECT_EQ(fail_cb_hits, 1);
    EXPECT_EQ(kernel.State().ReadEffective(*sid_cnt)->ToU64().value_or(0u), 1u);
    EXPECT_NE(r2->stdout_text.find("SV_FAIL_ACTION"), std::string::npos) << r2->stdout_text;

    EXPECT_EQ(vpi_remove_cb(cb_f), 1);
    EXPECT_EQ(vpi.ActiveCallbackCount(), 0u);
    EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
  }
}

TEST(SvppVpiTrack2Test, AssertionVpiMultiInstanceScopingAndIeee1735Protection) {
  constexpr std::string_view kSv = R"sv(
    module inner_leaf(input logic clk_in);
      logic secret_clk;
      logic secret_sig = 1'b0;
      assign secret_clk = clk_in;
    endmodule

    module unit_mod(input logic clk, input logic ok_in);
      inner_leaf u_leaf(.clk_in(clk));
      initial begin
        #4;
        imm_chk: assert (ok_in == 1'b1) else $display("UNIT_FAIL");
      end
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      unit_mod u0(.clk(clk), .ok_in(1'b0));
      unit_mod u1(.clk(clk), .ok_in(1'b1));

      p_cross: assert property (@(posedge u1.u_leaf.secret_clk) u1.u_leaf.secret_sig);

      initial #12 $finish;
    endmodule
  )sv";

  // 1. Two instances (`top.u0`, `top.u1`): per-instance callbacks never alias across instances.
  {
    auto design = svpp::frontend::CompileString("vpi_multi_inst.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();

    svpp::sim::Kernel kernel(*design);
    svpp::vpi::VpiSession vpi(*design, kernel);

    vpiHandle h_u0 = vpi_handle_by_name("top.u0.imm_chk", nullptr);
    vpiHandle h_u1 = vpi_handle_by_name("top.u1.imm_chk", nullptr);
    ASSERT_NE(h_u0, nullptr);
    ASSERT_NE(h_u1, nullptr);
    EXPECT_NE(h_u0, h_u1);

    struct InstCounts {
      int pass = 0;
      int fail = 0;
    } c0, c1;
    auto on_ev = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle /*assertion*/,
                    p_vpi_attempt_info /*info*/, PLI_BYTE8* udata) -> PLI_INT32 {
      auto* c = reinterpret_cast<InstCounts*>(udata);
      if (reason == cbAssertionSuccess) {
        ++c->pass;
      } else if (reason == cbAssertionFailure) {
        ++c->fail;
      }
      return 0;
    };
    vpiHandle cb0_p = vpi_register_assertion_cb(h_u0, cbAssertionSuccess, on_ev,
                                                reinterpret_cast<PLI_BYTE8*>(&c0));
    vpiHandle cb0_f = vpi_register_assertion_cb(h_u0, cbAssertionFailure, on_ev,
                                                reinterpret_cast<PLI_BYTE8*>(&c0));
    vpiHandle cb1_p = vpi_register_assertion_cb(h_u1, cbAssertionSuccess, on_ev,
                                                reinterpret_cast<PLI_BYTE8*>(&c1));
    vpiHandle cb1_f = vpi_register_assertion_cb(h_u1, cbAssertionFailure, on_ev,
                                                reinterpret_cast<PLI_BYTE8*>(&c1));
    ASSERT_NE(cb0_p, nullptr);
    ASSERT_NE(cb0_f, nullptr);
    ASSERT_NE(cb1_p, nullptr);
    ASSERT_NE(cb1_f, nullptr);

    auto res = vpi.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(c0.pass, 0);
    EXPECT_EQ(c0.fail, 1);
    EXPECT_EQ(c1.pass, 1);
    EXPECT_EQ(c1.fail, 0);

    EXPECT_EQ(vpi_remove_cb(cb0_p), 1);
    EXPECT_EQ(vpi_remove_cb(cb0_f), 1);
    EXPECT_EQ(vpi_remove_cb(cb1_p), 1);
    EXPECT_EQ(vpi_remove_cb(cb1_f), 1);
  }

  // 2. Marking `top.u1` IEEE 1735 IP-protected suppresses `u1` events and transitively blocks
  //    `failExpr` and `vpiClockingEvent` handles inside `top.u1.u_leaf`.
  {
    auto design = svpp::frontend::CompileString("vpi_multi_inst_ip.sv", std::string(kSv));
    ASSERT_TRUE(design.has_value()) << design.error().Format();

    const auto u1_sc = design->FindScope("top.u1");
    ASSERT_TRUE(u1_sc.has_value());
    design->scopes[u1_sc->Index()].ip_protected = true;
    design->scopes[u1_sc->Index()].ip_rights.allow_vpi = false;

    svpp::sim::Kernel kernel(*design);
    svpp::vpi::VpiSession vpi(*design, kernel);

    EXPECT_EQ(vpi_handle_by_name("top.u1.imm_chk", nullptr), nullptr);
    vpiHandle h_u0 = vpi_handle_by_name("top.u0.imm_chk", nullptr);
    vpiHandle h_cross = vpi_handle_by_name("top.p_cross", nullptr);
    ASSERT_NE(h_u0, nullptr);
    ASSERT_NE(h_cross, nullptr);

    // Transitive ancestor IP protection must hide `top.u1.u_leaf.secret_clk` on `vpiClockingEvent`.
    EXPECT_EQ(vpi_handle(vpiClockingEvent, h_cross), nullptr);
    s_vpi_assertion_info info{};
    ASSERT_EQ(vpi_get_assertion_info(h_cross, &info), 1);
    EXPECT_EQ(info.clock, nullptr);

    struct IpState {
      int global_pass = 0;
      int u0_fail = 0;
      int cross_fail = 0;
      bool cross_saw_fail_expr = false;
    } ips;
    auto on_glob_pass = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle /*assertion*/,
                           p_vpi_attempt_info /*info*/, PLI_BYTE8* udata) -> PLI_INT32 {
      if (reason == cbAssertionSuccess) {
        ++reinterpret_cast<IpState*>(udata)->global_pass;
      }
      return 0;
    };
    auto on_u0_fail = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle /*assertion*/,
                         p_vpi_attempt_info /*info*/, PLI_BYTE8* udata) -> PLI_INT32 {
      if (reason == cbAssertionFailure) {
        ++reinterpret_cast<IpState*>(udata)->u0_fail;
      }
      return 0;
    };
    auto on_cross_fail = [](PLI_INT32 reason, p_vpi_time /*cb_time*/, vpiHandle /*assertion*/,
                            p_vpi_attempt_info ainfo, PLI_BYTE8* udata) -> PLI_INT32 {
      auto* s = reinterpret_cast<IpState*>(udata);
      if (reason == cbAssertionFailure) {
        ++s->cross_fail;
        if (ainfo != nullptr && ainfo->detail.failExpr != nullptr) {
          s->cross_saw_fail_expr = true;
        }
      }
      return 0;
    };
    auto* udata = reinterpret_cast<PLI_BYTE8*>(&ips);
    vpiHandle cb_gp = vpi_register_assertion_cb(nullptr, cbAssertionSuccess, on_glob_pass, udata);
    vpiHandle cb_u0 = vpi_register_assertion_cb(h_u0, cbAssertionFailure, on_u0_fail, udata);
    vpiHandle cb_cf = vpi_register_assertion_cb(h_cross, cbAssertionFailure, on_cross_fail, udata);
    ASSERT_NE(cb_gp, nullptr);
    ASSERT_NE(cb_u0, nullptr);
    ASSERT_NE(cb_cf, nullptr);

    auto res = vpi.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();

    EXPECT_EQ(ips.global_pass, 0) << "Protected top.u1 immediate assertion leaked a VPI event!";
    EXPECT_EQ(ips.u0_fail, 1);
    EXPECT_GE(ips.cross_fail, 1);
    EXPECT_FALSE(ips.cross_saw_fail_expr)
        << "Protected top.u1.u_leaf.secret_sig leaked via failExpr!";

    EXPECT_EQ(vpi_remove_cb(cb_gp), 1);
    EXPECT_EQ(vpi_remove_cb(cb_u0), 1);
    EXPECT_EQ(vpi_remove_cb(cb_cf), 1);
    EXPECT_EQ(vpi.ActiveCallbackCount(), 0u);
    EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
  }
}

TEST(SvppVpiTrack2Test, VpiSessionPhaseHookCapabilitiesAndParallelValueChange) {
  std::string sv = R"(
    module tile_stage (
      input  logic        clk,
      input  logic        rst_n,
      input  logic [15:0] seed,
      output logic [15:0] out_q
    );
      logic [15:0] a, b, c;
      always_comb begin
        logic [15:0] t;
        t = out_q ^ seed;
        for (int k = 0; k < 6; k++) t = (t << 1) ^ (t >> 2) ^ 16'(k + 3);
        a = t;
      end
      always_comb b = a + 16'h0101;
      always_comb c = b ^ 16'h0F0F;
      always_ff @(posedge clk) begin
        if (!rst_n) out_q <= seed;
        else        out_q <= c;
      end
    endmodule

    module top;
      logic clk = 0;
      logic rst_n = 0;
      logic [7:0] mem [0:3];
      always #5 clk = ~clk;

      p_rst_ok: assert property (@(posedge clk) rst_n |-> (q_0 !== 16'hx));
  )";

  for (int i = 0; i < 48; ++i) {
    sv += "      logic [15:0] q_" + std::to_string(i) + ";\n";
    sv += "      tile_stage u_" + std::to_string(i) + " (.clk(clk), .rst_n(rst_n), .seed(16'd" +
          std::to_string(100 + i * 7) + "), .out_q(q_" + std::to_string(i) + "));\n";
  }

  sv += R"(
      initial begin
        mem[0] = 8'h10;
        mem[1] = 8'h20;
        #12 rst_n = 1'b1;
        repeat (10) begin
          @(posedge clk);
          mem[0] <= mem[0] + 8'h03;
        end
        #2 $finish;
      end
    endmodule
  )";

  auto design = svpp::frontend::CompileString("vpi_phase_cap_par.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // 1. Capability toggle checks on VpiSession::Impl PhaseHook (0 watchers -> sig VC -> array VC ->
  //    assertion cb -> all removed).
  {
    svpp::sim::Kernel kernel(*design);
    svpp::vpi::VpiSession vpi(*design, kernel);
    svpp::sim::PhaseHook* hook = kernel.GetPhaseHook();
    ASSERT_NE(hook, nullptr);

    EXPECT_FALSE(hook->WantsSignalChanges());
    EXPECT_FALSE(hook->WantsDeltaEvents());

    // Registering a non-value-change callback (cbStartOfSimulation) keeps both false.
    auto noop_cb = [](p_cb_data /*data*/) -> PLI_INT32 { return 0; };
    s_cb_data start_cbd{};
    start_cbd.reason = cbStartOfSimulation;
    start_cbd.cb_rtn = noop_cb;
    vpiHandle cb_start = vpi_register_cb(&start_cbd);
    ASSERT_NE(cb_start, nullptr);
    EXPECT_FALSE(hook->WantsSignalChanges());
    EXPECT_FALSE(hook->WantsDeltaEvents());
    EXPECT_EQ(vpi_remove_cb(cb_start), 1);

    // Registering cbValueChange on a signal flips both to true.
    vpiHandle q0_h = vpi_handle_by_name("top.q_0", nullptr);
    ASSERT_NE(q0_h, nullptr);
    s_vpi_value vc_val{};
    vc_val.format = vpiIntVal;
    s_cb_data sig_cbd{};
    sig_cbd.reason = cbValueChange;
    sig_cbd.cb_rtn = noop_cb;
    sig_cbd.obj = q0_h;
    sig_cbd.value = &vc_val;
    vpiHandle cb_sig = vpi_register_cb(&sig_cbd);
    ASSERT_NE(cb_sig, nullptr);
    EXPECT_TRUE(hook->WantsSignalChanges());
    EXPECT_TRUE(hook->WantsDeltaEvents());

    // Registering cbValueChange on an array word keeps both true until both are removed.
    vpiHandle mem_h = vpi_handle_by_name("top.mem", nullptr);
    ASSERT_NE(mem_h, nullptr);
    vpiHandle mem0_h = vpi_handle_by_index(mem_h, 0);
    ASSERT_NE(mem0_h, nullptr);
    s_cb_data arr_cbd{};
    arr_cbd.reason = cbValueChange;
    arr_cbd.cb_rtn = noop_cb;
    arr_cbd.obj = mem0_h;
    arr_cbd.value = &vc_val;
    vpiHandle cb_arr = vpi_register_cb(&arr_cbd);
    ASSERT_NE(cb_arr, nullptr);
    EXPECT_TRUE(hook->WantsSignalChanges());
    EXPECT_TRUE(hook->WantsDeltaEvents());

    EXPECT_EQ(vpi_remove_cb(cb_sig), 1);
    EXPECT_TRUE(hook->WantsSignalChanges());
    EXPECT_TRUE(hook->WantsDeltaEvents());

    EXPECT_EQ(vpi_remove_cb(cb_arr), 1);
    EXPECT_FALSE(hook->WantsSignalChanges());
    EXPECT_FALSE(hook->WantsDeltaEvents());
    EXPECT_EQ(vpi_free_object(mem0_h), 1);

    // Registering a VPI assertion callback flips both to true, removing flips both back to false.
    vpiHandle assert_h = vpi_handle_by_name("top.p_rst_ok", nullptr);
    ASSERT_NE(assert_h, nullptr);
    auto noop_assert = [](PLI_INT32 /*r*/, p_vpi_time /*t*/, vpiHandle /*a*/,
                          p_vpi_attempt_info /*i*/, PLI_BYTE8* /*u*/) -> PLI_INT32 { return 0; };
    vpiHandle cb_a = vpi_register_assertion_cb(assert_h, cbAssertionSuccess, noop_assert, nullptr);
    ASSERT_NE(cb_a, nullptr);
    EXPECT_TRUE(hook->WantsSignalChanges());
    EXPECT_TRUE(hook->WantsDeltaEvents());

    EXPECT_EQ(vpi_remove_cb(cb_a), 1);
    EXPECT_FALSE(hook->WantsSignalChanges());
    EXPECT_FALSE(hook->WantsDeltaEvents());
    EXPECT_EQ(vpi.ActiveCallbackCount(), 0u);
    EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
  }

  // 2. Idle VpiSession (0 VC/assertion callbacks) under parallel backend keeps fast-env/levelized
  //    delta count identical to no-VPI parallel baseline.
  svpp::sim::RunOptions par_opts;
  par_opts.backend = svpp::sim::BackendKind::kCpuParallel;
  par_opts.threads = 4u;
  uint64_t baseline_par_deltas = 0u;
  {
    svpp::sim::Kernel base_k(*design, par_opts);
    auto res = base_k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    baseline_par_deltas = res->delta_count;
  }
  {
    svpp::sim::Kernel vpi_k(*design, par_opts);
    svpp::vpi::VpiSession vpi(*design, vpi_k);
    auto res = vpi.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->delta_count, baseline_par_deltas)
        << "Idle VpiSession must preserve levelized parallel comb delta count";
  }

  // 3. Active cbValueChange callbacks fire identically on scalar and parallel (4-thread) backends.
  struct VcTrace {
    std::vector<int32_t> q0_vals;
    std::vector<int32_t> q47_vals;
    std::vector<int32_t> mem0_vals;
  };
  auto run_vc_trace = [&](svpp::sim::BackendKind bk, uint32_t threads) -> VcTrace {
    svpp::sim::RunOptions opts;
    opts.backend = bk;
    opts.threads = threads;
    svpp::sim::Kernel k(*design, opts);
    svpp::vpi::VpiSession vpi(*design, k);
    VcTrace tr;

    auto record_vec = [](p_cb_data data) -> PLI_INT32 {
      if (data != nullptr && data->user_data != nullptr && data->value != nullptr) {
        auto* vec = reinterpret_cast<std::vector<int32_t>*>(data->user_data);
        vec->push_back(data->value->value.integer);
      }
      return 0;
    };

    vpiHandle q0_h = vpi_handle_by_name("top.q_0", nullptr);
    vpiHandle q47_h = vpi_handle_by_name("top.q_47", nullptr);
    vpiHandle mem_h = vpi_handle_by_name("top.mem", nullptr);
    vpiHandle mem0_h = vpi_handle_by_index(mem_h, 0);
    EXPECT_NE(q0_h, nullptr);
    EXPECT_NE(q47_h, nullptr);
    EXPECT_NE(mem0_h, nullptr);

    s_vpi_value vfmt{};
    vfmt.format = vpiIntVal;
    auto reg = [&](vpiHandle target, std::vector<int32_t>* sink) -> vpiHandle {
      s_cb_data cbd{};
      cbd.reason = cbValueChange;
      cbd.cb_rtn = record_vec;
      cbd.obj = target;
      cbd.value = &vfmt;
      cbd.user_data = reinterpret_cast<PLI_BYTE8*>(sink);
      return vpi_register_cb(&cbd);
    };

    vpiHandle c0 = reg(q0_h, &tr.q0_vals);
    vpiHandle c1 = reg(q47_h, &tr.q47_vals);
    vpiHandle c2 = reg(mem0_h, &tr.mem0_vals);
    EXPECT_NE(c0, nullptr);
    EXPECT_NE(c1, nullptr);
    EXPECT_NE(c2, nullptr);
    EXPECT_TRUE(k.GetPhaseHook()->WantsSignalChanges());

    auto res = vpi.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());

    EXPECT_EQ(vpi_remove_cb(c0), 1);
    EXPECT_EQ(vpi_remove_cb(c1), 1);
    EXPECT_EQ(vpi_remove_cb(c2), 1);
    EXPECT_EQ(vpi_free_object(mem0_h), 1);
    EXPECT_FALSE(k.GetPhaseHook()->WantsSignalChanges());
    EXPECT_FALSE(k.GetPhaseHook()->WantsDeltaEvents());
    EXPECT_EQ(vpi.ActiveCallbackCount(), 0u);
    EXPECT_EQ(vpi.ActiveTransientHandleCount(), 0u);
    return tr;
  };

  const VcTrace scalar_tr = run_vc_trace(svpp::sim::BackendKind::kCpuScalar, 1u);
  const VcTrace parallel_tr = run_vc_trace(svpp::sim::BackendKind::kCpuParallel, 4u);

  EXPECT_GE(scalar_tr.q0_vals.size(), 10u);
  EXPECT_GE(scalar_tr.q47_vals.size(), 10u);
  EXPECT_GE(scalar_tr.mem0_vals.size(), 10u);
  EXPECT_EQ(parallel_tr.q0_vals, scalar_tr.q0_vals);
  EXPECT_EQ(parallel_tr.q47_vals, scalar_tr.q47_vals);
  EXPECT_EQ(parallel_tr.mem0_vals, scalar_tr.mem0_vals);
}

}  // namespace
