// =============================================================================
// tests/cosim_vpi_dpi_hardening_test.cpp — Campaign 4 DPI & VPI Hardening Tests
// =============================================================================
//
// Dedicated adversarial GoogleTests verifying Findings 4 and 7–10:
//   4. Finding 4: VPI transient handle ABA guard + semantic cbForce matching
//   7. Finding 7: DPI open-array export box preservation + string[] roundtrip
//   8. Finding 8: DPI kOutput safety, 4-state return bval/width cap, bitwise X/Z->0, TLS ring
//   9. Finding 9: ReadVpiTime multi-timescale/suppress + IEEE 1800 value codec conformance
//  10. Finding 10: VPI bit-select slice force, UVM HDL bounds, IEEE 1735 ancestors
// =============================================================================

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <string>

#include "svpp/dpi/dpi.hpp"
#include "svpp/dpi/svdpi.h"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/vpi/vpi_user.h"

extern "C" {
int uvm_hdl_read(const char* path, p_vpi_vecval_vpi value);
int uvm_hdl_deposit(const char* path, const s_vpi_vecval_vpi* value);
}

namespace {

using svpp::ErrorCode;
using svpp::dpi::DpiRuntime;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;
using svpp::vpi::VpiSession;

// =============================================================================
// Finding 4: VPI Transient Handle ABA Guard & Semantic cbForce Matching
// =============================================================================
static int g_f4_cb1_hits = 0;
static int g_f4_cb2_hits = 0;
static int g_f4_force_hits = 0;

static PLI_INT32 F4Cb1(p_cb_data /*cb*/) {
  ++g_f4_cb1_hits;
  return 0;
}
static PLI_INT32 F4Cb2(p_cb_data /*cb*/) {
  ++g_f4_cb2_hits;
  return 0;
}
static PLI_INT32 F4ForceCb(p_cb_data /*cb*/) {
  ++g_f4_force_hits;
  return 0;
}

TEST(CosimCkptHardeningTest, Finding4_VpiTransientHandleAbaGuardAndSemanticForceCbMatching) {
  auto design = CompileString("f4.sv", R"(
    module top;
      logic [7:0] bus = 8'h00;
      initial begin
        #5 bus = 8'hAA;
        #5 bus = 8'h55;
        #5 $finish;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  g_f4_cb1_hits = 0;
  g_f4_cb2_hits = 0;
  g_f4_force_hits = 0;

  Kernel k(*design);
  VpiSession sess(*design, k);
  vpiHandle bus_h = vpi_handle_by_name("top.bus", nullptr);
  ASSERT_NE(bus_h, nullptr);

  // Register one-shot cbAfterDelay (1ns) -> occupies transient slot S with gen=1.
  s_vpi_time t1{};
  t1.type = vpiSimTime;
  t1.low = 1u;
  s_cb_data cd1{};
  cd1.reason = cbAfterDelay;
  cd1.cb_rtn = F4Cb1;
  cd1.time = &t1;
  vpiHandle h1 = vpi_register_cb(&cd1);
  ASSERT_NE(h1, nullptr);

  // Advance 2ns -> h1 fires and recycles transient slot S.
  ASSERT_TRUE(k.RunUntil(2).has_value());
  EXPECT_EQ(g_f4_cb1_hits, 1);

  // Register cbValueChange -> reuses slot S with gen=2, so h2 != h1!
  s_cb_data cd2{};
  cd2.reason = cbValueChange;
  cd2.cb_rtn = F4Cb2;
  cd2.obj = bus_h;
  vpiHandle h2 = vpi_register_cb(&cd2);
  ASSERT_NE(h2, nullptr);
  EXPECT_NE(h1, h2) << "Recycled transient handle must carry a distinct ABA generation tag";

  // Attempting to cancel/free stale h1 MUST fail and MUST NOT cancel live h2.
  EXPECT_EQ(vpi_remove_cb(h1), 0);
  EXPECT_EQ(vpi_free_object(h1), 0);

  // Register cbForce on a transient bit-select handle, free that handle, then force a NEW handle
  // for the same bit -> semantic matching fires cbForce without raw pointer aliasing!
  vpiHandle bit0_a = vpi_handle_by_index(bus_h, 0);
  ASSERT_NE(bit0_a, nullptr);
  s_cb_data cdf{};
  cdf.reason = cbForce;
  cdf.cb_rtn = F4ForceCb;
  cdf.obj = bit0_a;
  vpiHandle hf = vpi_register_cb(&cdf);
  ASSERT_NE(hf, nullptr);
  EXPECT_EQ(vpi_free_object(bit0_a), 1);

  vpiHandle bit0_b = vpi_handle_by_index(bus_h, 0);
  ASSERT_NE(bit0_b, nullptr);
  s_vpi_value fv{};
  fv.format = vpiScalarVal;
  fv.value.scalar = vpi1;
  EXPECT_NE(vpi_put_value(bit0_b, &fv, nullptr, vpiForceFlag), nullptr);
  EXPECT_EQ(g_f4_force_hits, 1);
  EXPECT_EQ(vpi_free_object(bit0_b), 1);
  EXPECT_EQ(vpi_put_value(bus_h, nullptr, nullptr, vpiReleaseFlag), bus_h);

  ASSERT_TRUE(k.Run().has_value());
  EXPECT_GE(g_f4_cb2_hits, 2) << "Live cbValueChange h2 was hijacked/cancelled by stale h1!";
  EXPECT_EQ(vpi_remove_cb(h2), 1);
  EXPECT_EQ(vpi_remove_cb(hf), 1);
}

// =============================================================================
// Finding 7: DPI Open-Array Export Box Preservation & string[] Roundtrip
// =============================================================================
TEST(CosimCkptHardeningTest, Finding7_DpiOpenArrayExportPreservesBoxAndStringDynArrayRoundtrips) {
  auto design = CompileString("f7.sv", R"(
    module top;
      import "DPI-C" function int dpi_check_export_2d_open_array(inout logic [63:0] arr[][]);
      import "DPI-C" function int dpi_string_open_array_roundtrip(inout string sarr[]);
      export "DPI-C" function sv_export_open_array_noop;

      logic [63:0] mat [0:1][0:2];
      string svec[];

      function void sv_export_open_array_noop(inout logic [63:0] a[][]);
      endfunction

      initial begin
        int rc1, rc2;
        mat[1][2] = 64'hCAFE_BABE_1234_5678;
        rc1 = dpi_check_export_2d_open_array(mat);
        svec = new[2];
        svec[0] = "hello_world_long_string";
        svec[1] = "second_string_payload";
        rc2 = dpi_string_open_array_roundtrip(svec);
        $display("F7 rc1=%0d rc2=%0d s0=%s s1=%s", rc1, rc2, svec[0], svec[1]);
        $finish;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_HARDENING_LIB_PATH).has_value());
  dpi.Attach(*design, k);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find(
                "F7 rc1=1 rc2=1 s0=updated_long_dpi_string_value s1=second_string_payload"),
            std::string::npos)
      << res->stdout_text;
}

// =============================================================================
// Finding 8: DPI kOutput Safety, 4-State Return bval, Bitwise X/Z->0 & TLS String Ring
// =============================================================================
TEST(CosimCkptHardeningTest, Finding8_DpiAbiKOutputFourStateReturnBitwiseTwoStateAndTlsStrRing) {
  auto design = CompileString("f8.sv", R"(
    module top;
      import "DPI-C" function logic [7:0] dpi_return_4state_xz();
      import "DPI-C" function int unsigned dpi_echo_uint32(input int unsigned x);
      import "DPI-C" function int dpi_verify_export_abi_hardening();
      export "DPI-C" function sv_export_kout_test;
      export "DPI-C" function sv_export_ret_4state;
      export "DPI-C" function sv_export_ret_str;

      function void sv_export_kout_test(input logic [7:0] a, output logic [7:0] b);
        b = 8'h5A;
      endfunction

      function logic [7:0] sv_export_ret_4state();
        return 8'bzzzz_xxxx;
      endfunction

      function string sv_export_ret_str(input int idx);
        return $sformatf("S_%0d", idx);
      endfunction

      initial begin
        logic [7:0] v4;
        logic [31:0] dirty_word;
        int unsigned echoed;
        int exp_rc;
        v4 = dpi_return_4state_xz();
        dirty_word = 32'h1234_567x;
        echoed = dpi_echo_uint32(dirty_word);
        exp_rc = dpi_verify_export_abi_hardening();
        $display("F8 v4=%b echoed=%08h exp_rc=%0d", v4, echoed, exp_rc);
        $finish;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_HARDENING_LIB_PATH).has_value());
  dpi.Attach(*design, k);
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("F8 v4=zzzzxxxx echoed=12345670 exp_rc=1"), std::string::npos)
      << res->stdout_text;

  // 8b. >32-bit 4-state DPI import return (`logic [63:0]`) is rejected per IEEE 1800 §35.5.5
  // rather than over-reading `svLogicVecVal` off the stack.
  auto d_wide = CompileString("f8_wide_ret.sv", R"(
    module top;
      import "DPI-C" function logic [63:0] dpi_return_4state_xz();
      initial begin
        logic [63:0] w;
        w = dpi_return_4state_xz();
        $display("W=%0h", w);
      end
    endmodule
  )");
  ASSERT_TRUE(d_wide.has_value()) << d_wide.error().Format();
  Kernel kw(*d_wide);
  DpiRuntime dpiw;
  ASSERT_TRUE(dpiw.LoadLibrary(SVPP_DPI_HARDENING_LIB_PATH).has_value());
  dpiw.Attach(*d_wide, kw);
  const auto wres = kw.Run();
  ASSERT_FALSE(wres.has_value());
  EXPECT_EQ(wres.error().code, ErrorCode::kRuntime);
}

// =============================================================================
// Finding 9: ReadVpiTime ScaledReal/Suppress & Value Codec IEEE 1800 Conformance
// =============================================================================
static uint64_t g_f9_fired_time = 0;

static PLI_INT32 F9ScaledCb(p_cb_data cb) {
  if (cb != nullptr && cb->time != nullptr) {
    g_f9_fired_time =
        (static_cast<uint64_t>(cb->time->high) << 32u) | static_cast<uint64_t>(cb->time->low);
  }
  return 0;
}

TEST(CosimCkptHardeningTest, Finding9_VpiScaledRealTimeAndValueCodecIeee1800Conformance) {
  auto design = CompileString("f9.sv", R"(
    `timescale 1ns/1ps
    module top;
      logic signed [7:0] s8;
      logic [31:0] xword;
      logic [7:0] pad_reg;
      logic [23:0] nul_str;
      logic [95:0] wide96;
      initial begin
        s8 = -8'sd1;
        xword = 32'h1234_567x;
        pad_reg = 8'hFF;
        nul_str = 24'h410042;
        wide96 = 96'h0000_0001_0000_0000_0000_0000;
        #20 $finish;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k(*design);
  VpiSession sess(*design, k);
  ASSERT_TRUE(k.RunUntil(1).has_value());

  // 9a. cbAfterDelay with vpiScaledRealTime (5.0ns under 1ns/1ps -> +5000ps ticks) & poisoned
  // high/low fields must use `tp->real` (not high/low).
  g_f9_fired_time = 0;
  s_vpi_time t_scaled{};
  t_scaled.type = vpiScaledRealTime;
  t_scaled.high = 0xDEADBEEFu;
  t_scaled.low = 0xCAFEBABEu;
  t_scaled.real = 5.0;
  s_cb_data cd{};
  cd.reason = cbAfterDelay;
  cd.cb_rtn = F9ScaledCb;
  cd.time = &t_scaled;
  ASSERT_NE(vpi_register_cb(&cd), nullptr);

  ASSERT_TRUE(k.RunUntil(6000).has_value());
  EXPECT_EQ(g_f9_fired_time, 5001u);

  // vpi_get_time with vpiScaledRealTime returns scaled ns (6.0), not raw 6000.0 ps.
  s_vpi_time q_time{};
  q_time.type = vpiScaledRealTime;
  vpi_get_time(nullptr, &q_time);
  EXPECT_NEAR(q_time.real, 6.0, 1e-9);

  // 9b. vpiIntVal bitwise X/Z -> 0 (not whole-word collapse to 0).
  vpiHandle h_xword = vpi_handle_by_name("top.xword", nullptr);
  ASSERT_NE(h_xword, nullptr);
  s_vpi_value vx{};
  vx.format = vpiIntVal;
  vpi_get_value(h_xword, &vx);
  EXPECT_EQ(static_cast<uint32_t>(vx.value.integer), 0x12345670u);

  // 9c. vpiRealVal on signed negative (`-1` -> `-1.0`) and 96-bit wide vector (`2^64`).
  vpiHandle h_s8 = vpi_handle_by_name("top.s8", nullptr);
  ASSERT_NE(h_s8, nullptr);
  s_vpi_value vs8{};
  vs8.format = vpiRealVal;
  vpi_get_value(h_s8, &vs8);
  EXPECT_DOUBLE_EQ(vs8.value.real, -1.0);

  vpiHandle h_w96 = vpi_handle_by_name("top.wide96", nullptr);
  ASSERT_NE(h_w96, nullptr);
  s_vpi_value vw96{};
  vw96.format = vpiRealVal;
  vpi_get_value(h_w96, &vw96);
  EXPECT_NEAR(vw96.value.real, std::ldexp(1.0, 64), std::ldexp(1.0, 12));

  // 9d. DecodeVpiValue vpiBinStrVal "  x1  " on 8-bit reg -> left-zero-padded `000000x1`.
  vpiHandle h_pad = vpi_handle_by_name("top.pad_reg", nullptr);
  ASSERT_NE(h_pad, nullptr);
  char bin_buf[] = "  x1  ";
  s_vpi_value vput{};
  vput.format = vpiBinStrVal;
  vput.value.str = bin_buf;
  ASSERT_NE(vpi_put_value(h_pad, &vput, nullptr, vpiNoDelay), nullptr);
  s_vpi_value vget{};
  vget.format = vpiBinStrVal;
  vpi_get_value(h_pad, &vget);
  EXPECT_STREQ(vget.value.str, "000000x1");

  // 9e. vpiStringVal strips ONLY leading NUL bytes (24'h410042 must NOT collapse to "AB").
  vpiHandle h_nul = vpi_handle_by_name("top.nul_str", nullptr);
  ASSERT_NE(h_nul, nullptr);
  s_vpi_value vstr{};
  vstr.format = vpiStringVal;
  vpi_get_value(h_nul, &vstr);
  ASSERT_NE(vstr.value.str, nullptr);
  EXPECT_STRNE(vstr.value.str, "AB");
  EXPECT_STREQ(vstr.value.str, "A");

  // 9f. Multi-timescale design: module `coarse` (`1ns/1ns`) instantiated alongside `fine`
  // (`1ns/1ps`) -> global precision is 1ps (`-12`), so `vpiScaledRealTime` on `coarse` MUST scale
  // by `10^(unit_exp - global_precision_exp) = 1000` ticks/ns, NOT local `10^(-9 - -9) = 1`!
  {
    auto d_multi = CompileString("f9_multi_ts.sv", R"(
      `timescale 1ns/1ns
      module coarse;
        logic [7:0] c = 8'h00;
      endmodule
      `timescale 1ns/1ps
      module fine;
        logic [7:0] f = 8'h00;
      endmodule
      `timescale 1ns/1ps
      module top;
        coarse u_coarse();
        fine u_fine();
        initial #20 $finish;
      endmodule
    )");
    ASSERT_TRUE(d_multi.has_value()) << d_multi.error().Format();

    Kernel km(*d_multi);
    VpiSession sessm(*d_multi, km);
    ASSERT_TRUE(km.RunUntil(1).has_value());

    vpiHandle h_coarse = vpi_handle_by_name("top.u_coarse", nullptr);
    ASSERT_NE(h_coarse, nullptr);

    g_f9_fired_time = 0;
    s_vpi_time t_c{};
    t_c.type = vpiScaledRealTime;
    t_c.real = 3.0;  // 3.0 ns in `coarse` -> +3000 ps ticks under global 1ps precision.
    s_cb_data cdc{};
    cdc.reason = cbAfterDelay;
    cdc.cb_rtn = F9ScaledCb;
    cdc.obj = h_coarse;
    cdc.time = &t_c;
    ASSERT_NE(vpi_register_cb(&cdc), nullptr);

    ASSERT_TRUE(km.RunUntil(4000).has_value());
    EXPECT_EQ(g_f9_fired_time, 3001u);

    s_vpi_time q_c{};
    q_c.type = vpiScaledRealTime;
    vpi_get_time(h_coarse, &q_c);
    EXPECT_NEAR(q_c.real, 4.0, 1e-9);
  }
}

// =============================================================================
// Finding 10: Bit-Select Force Preserves Siblings, UVM HDL Bounds, IEEE 1735 Ancestors
// =============================================================================
static int g_f10_parent_force_hits = 0;

static PLI_INT32 F10ParentForceCb(p_cb_data /*cb*/) {
  ++g_f10_parent_force_hits;
  return 0;
}

TEST(CosimCkptHardeningTest, Finding10_BitSelectForceSiblingsUvmHdlBoundsAndIeee1735Ancestors) {
  // 10a. Bit-select vpiForceFlag must NOT freeze sibling bits, and parent cbForce must fire.
  {
    auto d = CompileString("f10_force.sv", R"(
      module top;
        logic [7:0] bus = 8'h00;
        logic [63:0] mem [0:3];
        logic [1055:0] huge_reg = '0;
        initial begin
          mem[0] = 64'h1122_3344_5566_7788;
          #5 bus = 8'hFE;
          #5 bus = 8'hA4;
          #5 $finish;
        end
      endmodule
    )");
    ASSERT_TRUE(d.has_value()) << d.error().Format();

    g_f10_parent_force_hits = 0;
    Kernel k(*d);
    VpiSession sess(*d, k);
    ASSERT_TRUE(k.RunUntil(1).has_value());

    vpiHandle bus_h = vpi_handle_by_name("top.bus", nullptr);
    ASSERT_NE(bus_h, nullptr);
    s_cb_data cdf{};
    cdf.reason = cbForce;
    cdf.cb_rtn = F10ParentForceCb;
    cdf.obj = bus_h;
    vpiHandle hcb = vpi_register_cb(&cdf);
    ASSERT_NE(hcb, nullptr);

    // Force ONLY bit 0 to 1'b1.
    vpiHandle bit0_h = vpi_handle_by_index(bus_h, 0);
    ASSERT_NE(bit0_h, nullptr);
    s_vpi_value v1{};
    v1.format = vpiScalarVal;
    v1.value.scalar = vpi1;
    ASSERT_NE(vpi_put_value(bit0_h, &v1, nullptr, vpiForceFlag), nullptr);
    EXPECT_EQ(g_f10_parent_force_hits, 1) << "Parent signal cbForce did not fire on bit force";

    // Advance past `#5 bus = 8'hFE`: sibling bits [7:1] MUST update to 7'h7F -> bus == 8'hFF!
    ASSERT_TRUE(k.RunUntil(6).has_value());
    const auto sid_bus = d->FindSignal("top.bus");
    ASSERT_TRUE(sid_bus.has_value());
    EXPECT_EQ(k.State().ReadEffective(*sid_bus)->ToU64().value_or(0u), 0xFFu)
        << "Bit-select force froze sibling bits [7:1]!";

    // Release ONLY bit 0 and advance past `#5 bus = 8'hA4`: bus becomes 8'hA4.
    ASSERT_NE(vpi_put_value(bit0_h, nullptr, nullptr, vpiReleaseFlag), nullptr);
    ASSERT_TRUE(k.RunUntil(12).has_value());
    EXPECT_EQ(k.State().ReadEffective(*sid_bus)->ToU64().value_or(0u), 0xA4u);
    EXPECT_EQ(vpi_free_object(bit0_h), 1);
    EXPECT_EQ(vpi_remove_cb(hcb), 1);

    // 10b. UVM HDL C ABI rejects >1024-bit signal instead of silently zeroing upper bits, and
    // reads 64-bit array word safely with zero over-read.
    std::array<s_vpi_vecval_vpi, 32> buf{};
    EXPECT_EQ(uvm_hdl_deposit("top.huge_reg", buf.data()), 0);
    std::array<s_vpi_vecval_vpi, 2> mem_buf{};
    EXPECT_EQ(uvm_hdl_read("top.mem[0]", mem_buf.data()), 1);
    EXPECT_EQ(mem_buf[0].aval, 0x55667788u);
    EXPECT_EQ(mem_buf[1].aval, 0x11223344u);
  }

  // 10c. IEEE 1735 ancestor-scope traversal blocks grandchild scope inside encrypted IP, and
  // vpi_get_value on protected handle populates non-NULL vector/strength buffers.
  {
    auto d = CompileString("f10_ip.sv", R"(
      module leaf;
        logic [7:0] secret_leaf = 8'h42;
      endmodule
      module cell_wrap;
        leaf u_leaf();
      endmodule
      module enc_ip(input logic [7:0] pub_in);
        logic [63:0] secret_wide = 64'hDEAD_BEEF_1234_5678;
        cell_wrap u_cell();
      endmodule
      module top;
        logic [7:0] inp = 8'h01;
        enc_ip u_enc(.pub_in(inp));
        initial #5 $finish;
      endmodule
    )");
    ASSERT_TRUE(d.has_value()) << d.error().Format();

    // Mark `top.u_enc` as IEEE 1735 IP-protected with allow_vpi=false while leaving child scopes
    // (`u_cell`, `u_leaf`) unencrypted — simulating an encrypted IP instantiating a library cell.
    const auto enc_it = d->scope_by_path.find("top.u_enc");
    ASSERT_NE(enc_it, d->scope_by_path.end());
    d->scopes[enc_it->second.Index()].ip_protected = true;
    d->scopes[enc_it->second.Index()].ip_rights.allow_vpi = false;
    const auto sec_sig = d->FindSignal("top.u_enc.secret_wide");
    ASSERT_TRUE(sec_sig.has_value());
    d->signals[sec_sig->Index()].ip_protected = true;

    Kernel k(*d);
    VpiSession sess(*d, k);

    // Grandchild scope & signal inside encrypted IP MUST be hidden transitively.
    EXPECT_EQ(vpi_handle_by_name("top.u_enc.u_cell", nullptr), nullptr);
    EXPECT_EQ(vpi_handle_by_name("top.u_enc.u_cell.u_leaf", nullptr), nullptr);
    EXPECT_EQ(vpi_handle_by_name("top.u_enc.u_cell.u_leaf.secret_leaf", nullptr), nullptr);

    // Querying a protected signal with vpiVectorVal & vpiStrengthVal MUST return non-NULL buffers.
    d->signals[sec_sig->Index()].ip_protected = false;
    d->scopes[enc_it->second.Index()].ip_protected = false;
    vpiHandle h_sec = vpi_handle_by_name("top.u_enc.secret_wide", nullptr);
    ASSERT_NE(h_sec, nullptr);
    d->scopes[enc_it->second.Index()].ip_protected = true;
    d->signals[sec_sig->Index()].ip_protected = true;

    s_vpi_value vv{};
    vv.format = vpiVectorVal;
    vpi_get_value(h_sec, &vv);
    ASSERT_NE(vv.value.vector, nullptr) << "Protected vpiVectorVal returned nullptr!";
    EXPECT_EQ(vv.value.vector[0].bval, 0xFFFF'FFFFu);

    s_vpi_value vs{};
    vs.format = vpiStrengthVal;
    vpi_get_value(h_sec, &vs);
    ASSERT_NE(vs.value.strength, nullptr) << "Protected vpiStrengthVal returned nullptr!";
    EXPECT_EQ(vs.value.strength->logic, vpiX);
  }
}

}  // namespace
