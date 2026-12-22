// =============================================================================
// tests/sim/svpp_sva_local_vpi_dpi_test.cpp
// End-to-end verification of:
//   - IEEE 1800-2023 §16.10-§16.13 SVA sequence local variables, match-item
//     subroutine calls, and multi-clock sequences & properties
//   - IEEE 1800-2023 §4.4 / §38.4 VPI PLI callback sub-regions
//   - IEEE 1800-2023 §35 DPI-C >6-arg ABI, IEEE-754 real/shortreal, real C
//     export shims, and suspending DPI-C import/export task fibers
// =============================================================================

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/fs_util.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/vpi/vpi_user.h"

namespace {

[[nodiscard]] std::string FormatDiags(const svpp::frontend::CompileResult& res) {
  std::ostringstream ss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    ss << d.message << " (line " << d.span.line << ", col " << d.span.column << ")\n";
  }
  return ss.str();
}

[[nodiscard]] uint64_t ReadU64(const svpp::ir::SimDesign& design, const svpp::sim::Kernel& kernel,
                               std::string_view name) {
  const auto id = design.FindSignal(name);
  EXPECT_TRUE(id.has_value()) << "Missing signal: " << name;
  if (!id.has_value()) {
    return 0;
  }
  const auto val = kernel.State().ReadEffective(*id);
  EXPECT_TRUE(val.has_value()) << "Failed to read signal: " << name;
  return val ? val->ToU64().value_or(0) : 0;
}

[[nodiscard]] double ReadReal(const svpp::ir::SimDesign& design, const svpp::sim::Kernel& kernel,
                              std::string_view name) {
  const auto id = design.FindSignal(name);
  EXPECT_TRUE(id.has_value()) << "Missing signal: " << name;
  if (!id.has_value()) {
    return 0.0;
  }
  const auto val = kernel.State().ReadEffective(*id);
  EXPECT_TRUE(val.has_value()) << "Failed to read signal: " << name;
  if (!val.has_value()) {
    return 0.0;
  }
  return std::bit_cast<double>(val->Resize(64, false).ToU64().value_or(0));
}

// =============================================================================
// Clause 1: SV-16.10-13-SVA-LOCAL-MULTICLK
// =============================================================================

TEST(SvppSvaLocalVpiDpiTest, SvaSequenceLocalVarsPassAndFail) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk = 0;
  logic req = 0;
  logic ack = 0;
  logic [7:0] din = 8'h00;
  logic [7:0] dout = 8'h00;

  always #5 clk = ~clk;

  sequence s_req_ack;
    logic [7:0] v;
    (req, v = din) ##2 (ack && dout == v);
  endsequence

  property p_req_ack;
    @(posedge clk) req |-> s_req_ack;
  endproperty

  a_req_ack: assert property (p_req_ack);

  initial begin
    // Transaction 1 (PASS): req at cyc 1 (t=5) with din=8'hA5 -> ack at cyc 3 (t=25) with dout=8'hA5
    @(negedge clk);
    req = 1; din = 8'hA5;
    @(negedge clk);
    // Pipelined Transaction 2 (PASS): req at cyc 2 (t=15) with din=8'h3C -> ack at cyc 4 (t=35)
    req = 1; din = 8'h3C;
    @(negedge clk);
    req = 0; ack = 1; dout = 8'hA5;
    @(negedge clk);
    ack = 1; dout = 8'h3C;
    // Transaction 3 (FAIL): req at cyc 5 with din=8'h77 -> ack at cyc 7 with wrong dout=8'h99
    @(negedge clk);
    req = 1; din = 8'h77; ack = 0; dout = 8'h00;
    @(negedge clk);
    req = 0;
    @(negedge clk);
    ack = 1; dout = 8'h99;
    @(negedge clk);
    ack = 0;
    #20;
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("sva_local_vars.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(st->assertions_passed, 2u);
  EXPECT_EQ(st->assertions_failed, 1u);
}

TEST(SvppSvaLocalVpiDpiTest, SvaSubroutineMatchItemsAndChainedUpdates) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk = 0;
  logic req = 0;
  logic ack = 0;
  logic [7:0] din = 8'h00;
  logic [7:0] dout = 8'h00;
  int hit_count = 0;
  int hit_sum = 0;

  always #5 clk = ~clk;

  function void log_hit(input logic [7:0] val);
    hit_count = hit_count + 1;
    hit_sum = hit_sum + val;
  endfunction

  property p_chained;
    logic [7:0] v;
    @(posedge clk) (req, v = din, v = v + 8'd1, log_hit(v)) |=> (ack && dout == v);
  endproperty

  a_chained: assert property (p_chained);

  initial begin
    // Hit 1: din=10 -> v becomes 11, log_hit(11) called, next cycle dout==11 (PASS)
    @(negedge clk);
    req = 1; din = 8'd10;
    @(negedge clk);
    req = 0; ack = 1; dout = 8'd11;
    // Hit 2: din=20 -> v becomes 21, log_hit(21) called, next cycle dout==21 (PASS)
    @(negedge clk);
    req = 1; din = 8'd20; ack = 0; dout = 8'd0;
    @(negedge clk);
    req = 0; ack = 1; dout = 8'd21;
    @(negedge clk);
    ack = 0;
    #20;
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("sva_match_subroutine.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(st->assertions_passed, 2u);
  EXPECT_EQ(st->assertions_failed, 0u);
  EXPECT_EQ(ReadU64(design, kernel, "top.hit_count"), 2u);
  EXPECT_EQ(ReadU64(design, kernel, "top.hit_sum"), 32u);
}

TEST(SvppSvaLocalVpiDpiTest, SvaMultiClockOverlapImplication) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk_a = 0;
  logic clk_b = 0;
  logic req = 0;
  logic ack = 0;

  // clk_a posedges at t=5, 15, 25, 35, 45
  always #5 clk_a = ~clk_a;
  // clk_b posedges at t=7, 21, 35, 49 (t=35 coincides with clk_a!)
  always #7 clk_b = ~clk_b;

  property p_mc_overlap;
    @(posedge clk_a) req |-> @(posedge clk_b) ack;
  endproperty

  a_mc_overlap: assert property (p_mc_overlap);

  initial begin
    // Staggered PASS: req=1 at clk_a t=15 -> next clk_b is t=21 where ack=1
    #12; req = 1;
    #6;  req = 0; ack = 1;   // t=18 -> ack=1 at clk_b t=21
    #6;  ack = 0;            // t=24
    // Simultaneous PASS: req=1 and ack=1 both at t=35 (clk_a and clk_b coincide!)
    #8;  req = 1; ack = 1;   // t=32 -> t=35 both posedges fire
    #5;  req = 0; ack = 0;   // t=37
    // Staggered FAIL: req=1 at clk_a t=45 -> next clk_b is t=49 where ack=0
    #6;  req = 1;            // t=43 -> clk_a t=45 sees req=1
    #3;  req = 0;            // t=46 -> clk_b t=49 sees ack=0 -> FAIL
    #15;
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("sva_mc_overlap.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(st->assertions_passed, 2u);
  EXPECT_EQ(st->assertions_failed, 1u);
}

TEST(SvppSvaLocalVpiDpiTest, SvaMultiClockNonOverlapLocalVarAcrossDomains) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk_a = 0;
  logic clk_b = 0;
  logic req = 0;
  logic [7:0] din = 8'h00;
  logic [7:0] dout = 8'h00;

  // clk_a posedges at t=5, 15, 25, 35, 45
  always #5 clk_a = ~clk_a;
  // clk_b posedges at t=8, 24, 40, 56
  always #8 clk_b = ~clk_b;

  property p_mc_lv;
    logic [7:0] v;
    @(posedge clk_a) (req, v = din) |=> @(posedge clk_b) (dout == v);
  endproperty

  a_mc_lv: assert property (p_mc_lv);

  initial begin
    // PASS 1: clk_a t=5 captures v=8'h5A -> strictly next clk_b is t=8 with dout=8'h5A
    #2; req = 1; din = 8'h5A; dout = 8'h5A;
    #5; req = 0;  // t=7
    // PASS 2: clk_a t=15 captures v=8'hC3 -> strictly next clk_b is t=24 with dout=8'hC3
    #6; req = 1; din = 8'hC3;  // t=13
    #5; req = 0; dout = 8'hC3; // t=18 -> clk_b t=24 matches 8'hC3
    // FAIL 1: clk_a t=35 captures v=8'h91 -> strictly next clk_b is t=40 with dout=8'h11
    #14; req = 1; din = 8'h91; // t=32 -> clk_a t=35 captures 8'h91
    #5;  req = 0; dout = 8'h11; // t=37 -> clk_b t=40 fails
    #25;
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("sva_mc_nonoverlap_lv.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(st->assertions_passed, 2u);
  EXPECT_EQ(st->assertions_failed, 1u);
}

TEST(SvppSvaLocalVpiDpiTest, SvaMultiClockSequenceConcat) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk_a = 0;
  logic clk_b = 0;
  logic a = 0;
  logic b = 0;

  // clk_a posedges at t=5, 15, 25, 35
  always #5 clk_a = ~clk_a;
  // clk_b posedges at t=8, 24, 40
  always #8 clk_b = ~clk_b;

  sequence s_cross;
    @(posedge clk_a) a ##1 @(posedge clk_b) b;
  endsequence

  c_cross: cover property (s_cross);

  initial begin
    // Match 1: a=1 at clk_a t=5, b=1 at next clk_b t=8 -> COVERED
    #2; a = 1; b = 1;
    #8; a = 0; b = 0;   // t=10 (after clk_b t=8 sampled b=1!)
    // Miss: a=1 at clk_a t=15, b=0 at next clk_b t=24 -> not covered
    #3; a = 1;          // t=13 -> clk_a t=15 sees a=1
    #5; a = 0;          // t=18 -> clk_b t=24 sees b=0
    // Match 2: a=1 at clk_a t=35, b=1 at next clk_b t=40 -> COVERED
    #15; a = 1; b = 1;  // t=33 -> clk_a t=35 sees a=1, clk_b t=40 sees b=1
    #10; a = 0; b = 0;  // t=43
    #20;
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("sva_mc_concat.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(st->assertions_covered, 2u);
  EXPECT_EQ(st->assertions_failed, 0u);
}

// =============================================================================
// Clause 2: SV-4.4-VPI-PLI-SUBREGIONS
// =============================================================================

struct SubregionTrace {
  std::vector<std::string> events;
  int rw_count = 0;
  int ro_put_err = 0;
  int end_put_err = 0;
  vpiHandle sig_q = nullptr;
  vpiHandle sig_q2 = nullptr;
  vpiHandle sig_trig = nullptr;
};

int32_t ReadVpiInt(vpiHandle h) {
  s_vpi_value v{};
  v.format = vpiIntVal;
  vpi_get_value(h, &v);
  return v.value.integer;
}

PLI_INT32 OnReadWriteSynch(p_cb_data data) {
  auto* tr = reinterpret_cast<SubregionTrace*>(data->user_data);
  ++tr->rw_count;
  const int32_t qv = ReadVpiInt(tr->sig_q);
  const int32_t q2v = ReadVpiInt(tr->sig_q2);
  tr->events.push_back("RW#" + std::to_string(tr->rw_count) + ":q=" + std::to_string(qv) +
                       ",q2=" + std::to_string(q2v));
  if (tr->rw_count == 1) {
    // Re-enter Active -> NBA via vpi_put_value on `trig` and schedule another cbReadWriteSynch
    // at delay 0 to prove post-NBA delta re-entry in the same time slot (t=10).
    s_vpi_value put_v{};
    put_v.format = vpiIntVal;
    put_v.value.integer = 1;
    vpi_put_value(tr->sig_trig, &put_v, nullptr, vpiNoDelay);

    s_vpi_time t0{};
    t0.type = vpiSimTime;
    t0.high = 0;
    t0.low = 0;
    s_cb_data cb{};
    cb.reason = cbReadWriteSynch;
    cb.cb_rtn = OnReadWriteSynch;
    cb.time = &t0;
    cb.user_data = static_cast<PLI_BYTE8*>(data->user_data);
    vpi_register_cb(&cb);
  }
  return 0;
}

PLI_INT32 OnNbaSynch(p_cb_data data) {
  auto* tr = reinterpret_cast<SubregionTrace*>(data->user_data);
  tr->events.push_back("NBA:q=" + std::to_string(ReadVpiInt(tr->sig_q)) +
                       ",q2=" + std::to_string(ReadVpiInt(tr->sig_q2)));
  return 0;
}

PLI_INT32 OnReadOnlySynch(p_cb_data data) {
  auto* tr = reinterpret_cast<SubregionTrace*>(data->user_data);
  tr->events.push_back("RO:q=" + std::to_string(ReadVpiInt(tr->sig_q)) +
                       ",q2=" + std::to_string(ReadVpiInt(tr->sig_q2)));
  // IEEE 1800-2023 §38.4: value writes MUST be rejected during cbReadOnlySynch.
  s_vpi_value bad_v{};
  bad_v.format = vpiIntVal;
  bad_v.value.integer = 999;
  vpi_put_value(tr->sig_q, &bad_v, nullptr, vpiNoDelay);
  s_vpi_error_info err{};
  tr->ro_put_err = vpi_chk_error(&err);
  return 0;
}

PLI_INT32 OnEndOfSimTime(p_cb_data data) {
  auto* tr = reinterpret_cast<SubregionTrace*>(data->user_data);
  tr->events.push_back("END:q=" + std::to_string(ReadVpiInt(tr->sig_q)) +
                       ",q2=" + std::to_string(ReadVpiInt(tr->sig_q2)));
  s_vpi_value bad_v{};
  bad_v.format = vpiIntVal;
  bad_v.value.integer = 777;
  vpi_put_value(tr->sig_q, &bad_v, nullptr, vpiNoDelay);
  s_vpi_error_info err{};
  tr->end_put_err = vpi_chk_error(&err);
  return 0;
}

PLI_INT32 OnStartOfSimTime(p_cb_data data) {
  auto* tr = reinterpret_cast<SubregionTrace*>(data->user_data);
  tr->events.push_back("START:q=" + std::to_string(ReadVpiInt(tr->sig_q)) +
                       ",q2=" + std::to_string(ReadVpiInt(tr->sig_q2)));
  // Register all remaining sub-region callbacks for the CURRENT time slot (t=10).
  s_vpi_time t0{};
  t0.type = vpiSimTime;
  t0.high = 0;
  t0.low = 0;

  s_cb_data cb_nba{};
  cb_nba.reason = cbNBASynch;
  cb_nba.cb_rtn = OnNbaSynch;
  cb_nba.time = &t0;
  cb_nba.user_data = data->user_data;
  vpi_register_cb(&cb_nba);

  s_cb_data cb_rw{};
  cb_rw.reason = cbReadWriteSynch;
  cb_rw.cb_rtn = OnReadWriteSynch;
  cb_rw.time = &t0;
  cb_rw.user_data = data->user_data;
  vpi_register_cb(&cb_rw);

  s_cb_data cb_ro{};
  cb_ro.reason = cbReadOnlySynch;
  cb_ro.cb_rtn = OnReadOnlySynch;
  cb_ro.time = &t0;
  cb_ro.user_data = data->user_data;
  vpi_register_cb(&cb_ro);

  s_cb_data cb_end{};
  cb_end.reason = cbAtEndOfSimTime;
  cb_end.cb_rtn = OnEndOfSimTime;
  cb_end.time = &t0;
  cb_end.user_data = data->user_data;
  vpi_register_cb(&cb_end);
  return 0;
}

TEST(SvppSvaLocalVpiDpiTest, VpiPliSubregionsChronologicalOrderAndReadOnlyGuard) {
  constexpr const char* kSrc = R"sv(
module top;
  logic [31:0] q = 32'd11;
  logic [31:0] q2 = 32'd0;
  logic trig = 1'b0;

  initial begin
    #10;
    q <= 32'd22;
    #10;
    $finish;
  end

  always @(posedge trig) begin
    q2 <= 32'd33;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("vpi_subregions.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  svpp::vpi::VpiSession vpi(design, kernel);

  SubregionTrace trace;
  trace.sig_q = vpi_handle_by_name("top.q", nullptr);
  trace.sig_q2 = vpi_handle_by_name("top.q2", nullptr);
  trace.sig_trig = vpi_handle_by_name("top.trig", nullptr);
  ASSERT_NE(trace.sig_q, nullptr);
  ASSERT_NE(trace.sig_q2, nullptr);
  ASSERT_NE(trace.sig_trig, nullptr);

  // Schedule cbAtStartOfSimTime for t=10.
  s_vpi_time t10{};
  t10.type = vpiSimTime;
  t10.high = 0;
  t10.low = 10;
  s_cb_data cb_start{};
  cb_start.reason = cbAtStartOfSimTime;
  cb_start.cb_rtn = OnStartOfSimTime;
  cb_start.time = &t10;
  cb_start.user_data = reinterpret_cast<PLI_BYTE8*>(&trace);
  ASSERT_NE(vpi_register_cb(&cb_start), nullptr);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();

  // Verify exact IEEE §4.4 chronological order in the t=10 time slot:
  //   1. cbAtStartOfSimTime (before Active: q==11, q2==0)
  //   2. cbNBASynch (right before NBA commit: q still 11, q2==0)
  //   3. cbReadWriteSynch #1 (post-NBA: q==22, q2==0; writes trig=1 -> delta re-entry!)
  //   4. cbReadWriteSynch #2 (after delta Active+NBA: q==22, q2==33)
  //   5. cbReadOnlySynch (Postponed: q==22, q2==33; rejects vpi_put_value!)
  //   6. cbAtEndOfSimTime (after Postponed: q==22, q2==33; rejects vpi_put_value!)
  ASSERT_EQ(trace.events.size(), 6u);
  EXPECT_EQ(trace.events[0], "START:q=11,q2=0");
  EXPECT_EQ(trace.events[1], "NBA:q=11,q2=0");
  EXPECT_EQ(trace.events[2], "RW#1:q=22,q2=0");
  EXPECT_EQ(trace.events[3], "RW#2:q=22,q2=33");
  EXPECT_EQ(trace.events[4], "RO:q=22,q2=33");
  EXPECT_EQ(trace.events[5], "END:q=22,q2=33");
  EXPECT_NE(trace.ro_put_err, 0);
  EXPECT_NE(trace.end_put_err, 0);
  EXPECT_EQ(ReadU64(design, kernel, "top.q"), 22u);
  EXPECT_EQ(ReadU64(design, kernel, "top.q2"), 33u);
}

// =============================================================================
// Clause 3: SV-35-DPI-ABI-EXPORT-FIBERS
// =============================================================================

TEST(SvppSvaLocalVpiDpiTest, DpiMoreThanSixArgsAndRealShortrealMixedAbi) {
  constexpr const char* kSrc = R"sv(
module top;
  import "DPI-C" function int c_sum_ten_ints(
      input int a0, input int a1, input int a2, input int a3, input int a4,
      input int a5, input int a6, input int a7, input int a8, input int a9);

  import "DPI-C" function real c_mixed_fourteen_args(
      input int i0, input real d0, input shortreal f0, input string tag,
      input int i1, input real d1, input shortreal f1,
      input int i2, input int i3, input int i4, input int i5,
      output int out_int, output real out_dbl, output shortreal out_flt);

  import "DPI-C" function shortreal c_real_shortreal_open_array(
      input real scale, input shortreal bias, input string tag,
      inout int arr[], output real out_weighted_sum);

  int sum10 = 0;
  int m_int = 0;
  real m_ret = 0.0;
  real m_dbl = 0.0;
  shortreal m_flt = 0.0;
  real oa_sum = 0.0;
  shortreal oa_ret = 0.0;
  int arr[0:3];
  int arr0_after = 0;
  int arr3_after = 0;

  initial begin
    sum10 = c_sum_ten_ints(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
    m_ret = c_mixed_fourteen_args(
        10, 1.5, 2.25, "svpp", 20, 3.5, 4.75, 1, 2, 3, 4,
        m_int, m_dbl, m_flt);
    arr[0] = 2; arr[1] = 4; arr[2] = 6; arr[3] = 8;
    oa_ret = c_real_shortreal_open_array(1.5, 0.25, "ab", arr, oa_sum);
    arr0_after = arr[0];
    arr3_after = arr[3];
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("dpi_abi_wide.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  svpp::dpi::DpiRuntime dpi;
  auto lib = dpi.LoadLibrary(SVPP_DPI_FIBER_ABI_LIB_PATH);
  ASSERT_TRUE(lib.has_value()) << lib.error().Format();
  dpi.Attach(design, kernel);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();

  // sum(k^2 for k=1..10) = 385
  EXPECT_EQ(ReadU64(design, kernel, "top.sum10"), 385u);
  // isum = 10+20+1+2+3+4+strlen("svpp") = 44; dsum = 1.5+3.5+2.25+4.75 = 12.0
  EXPECT_EQ(ReadU64(design, kernel, "top.m_int"), 44u);
  EXPECT_NEAR(ReadReal(design, kernel, "top.m_dbl"), 24.0, 1e-6);
  EXPECT_NEAR(ReadReal(design, kernel, "top.m_flt"), 7.5, 1e-5);
  EXPECT_NEAR(ReadReal(design, kernel, "top.m_ret"), 56.0, 1e-6);
  // Open array: (2+4+6+8)*1.5 + strlen("ab") = 30.0 + 2.0 = 32.0; bias 0.25 -> 32.25
  EXPECT_NEAR(ReadReal(design, kernel, "top.oa_sum"), 32.0, 1e-6);
  EXPECT_NEAR(ReadReal(design, kernel, "top.oa_ret"), 32.25, 1e-5);
  EXPECT_EQ(ReadU64(design, kernel, "top.arr0_after"), 12u);
  EXPECT_EQ(ReadU64(design, kernel, "top.arr3_after"), 18u);
}

TEST(SvppSvaLocalVpiDpiTest, DpiRealCExportShimsAndScopeSwitching) {
  constexpr const char* kSrc = R"sv(
module worker #(parameter int BASE = 10);
  int acc = BASE;

  export "DPI-C" function sv_bump_and_get;
  function int sv_bump_and_get(input int delta, output int prev_val);
    prev_val = acc;
    acc = acc + delta;
    return acc;
  endfunction

  export "DPI-C" function sv_real_compute;
  function real sv_real_compute(input real x, input shortreal y, input int n,
                                output shortreal out_s);
    real r;
    r = (x * n) + y + BASE;
    out_s = y * 2.0;
    return r;
  endfunction
endmodule

module top;
  import "DPI-C" context function real c_call_real_export_shim(
      input string scope_name, input real x, input shortreal y, input int n,
      output shortreal out_short);

  import "DPI-C" context function int c_call_scoped_export_shims(
      input string s0_name, input string s1_name, input int delta);

  worker #(.BASE(10)) u0();
  worker #(.BASE(50)) u1();

  real r0 = 0.0;
  real r1 = 0.0;
  shortreal sr0 = 0.0;
  shortreal sr1 = 0.0;
  int scoped_sum = 0;

  initial begin
    r0 = c_call_real_export_shim("top.u0", 2.5, 1.25, 4, sr0);
    r1 = c_call_real_export_shim("top.u1", 3.0, 0.5, 2, sr1);
    scoped_sum = c_call_scoped_export_shims("top.u0", "top.u1", 5);
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("dpi_export_shims.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  svpp::dpi::DpiRuntime dpi;
  auto lib = dpi.LoadLibrary(SVPP_DPI_FIBER_ABI_LIB_PATH);
  ASSERT_TRUE(lib.has_value()) << lib.error().Format();
  dpi.Attach(design, kernel);

  EXPECT_NE(dpi.GetExportShim("sv_real_compute"), nullptr);
  EXPECT_NE(dpi.GetExportShim("sv_bump_and_get"), nullptr);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();

  // u0: (2.5*4) + 1.25 + 10 = 21.25, sr0 = 2.5
  EXPECT_NEAR(ReadReal(design, kernel, "top.r0"), 21.25, 1e-6);
  EXPECT_NEAR(ReadReal(design, kernel, "top.sr0"), 2.5, 1e-5);
  // u1: (3.0*2) + 0.5 + 50 = 56.5, sr1 = 1.0
  EXPECT_NEAR(ReadReal(design, kernel, "top.r1"), 56.5, 1e-6);
  EXPECT_NEAR(ReadReal(design, kernel, "top.sr1"), 1.0, 1e-5);
  // u0: prev=10, new=15; u1: prev=50, new=65 -> (15*100) + 65 + 10 + 50 = 1625
  EXPECT_EQ(ReadU64(design, kernel, "top.u0.acc"), 15u);
  EXPECT_EQ(ReadU64(design, kernel, "top.u1.acc"), 65u);
  EXPECT_EQ(ReadU64(design, kernel, "top.scoped_sum"), 1625u);
}

TEST(SvppSvaLocalVpiDpiTest, DpiSuspendingImportTaskCallingExportTaskWithDelayAndClock) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk = 0;
  int cyc_cnt = 0;
  int out_sum = 0;
  int out_last_cyc = 0;
  int status = -99;
  int end_time = 0;

  always #5 clk = ~clk;
  always @(posedge clk) cyc_cnt <= cyc_cnt + 1;

  export "DPI-C" task sv_wait_cycles;
  task automatic sv_wait_cycles(input int n, output int obs);
    for (int i = 0; i < n; i++) begin
      @(posedge clk);
    end
    obs = cyc_cnt;
  endtask

  export "DPI-C" task sv_delay_step;
  task automatic sv_delay_step(input int d, output int t_obs);
    #(d);
    t_obs = $time;
  endtask

  import "DPI-C" context task c_suspending_master_task(
      input int iters, input int delay_steps,
      output int out_sum, output int out_last_cycle);

  initial begin
    #1;
    c_suspending_master_task(3, 3, out_sum, out_last_cyc);
    status = 1;
    end_time = $time;
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("dpi_suspending_fiber.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  svpp::dpi::DpiRuntime dpi;
  auto lib = dpi.LoadLibrary(SVPP_DPI_FIBER_ABI_LIB_PATH);
  ASSERT_TRUE(lib.has_value()) << lib.error().Format();
  dpi.Attach(design, kernel);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();

  EXPECT_EQ(ReadU64(design, kernel, "top.status"), 1u);
  // 3 iterations of (@(posedge clk) + #3):
  //   t=1 -> posedge at t=5 (cyc_cnt==0 before NBA), #3 -> t=8 (cyc_cnt==1)
  //   t=8 -> posedge at t=15 (cyc_cnt==1 before NBA), #3 -> t=18 (cyc_cnt==2)
  //   t=18 -> posedge at t=25 (cyc_cnt==2 before NBA), #3 -> t=28 (cyc_cnt==3)
  // running_sum = (0+10) + (1+20) + (2+30) = 63, out_last_cyc = 2, end_time = 28
  EXPECT_EQ(ReadU64(design, kernel, "top.end_time"), 28u);
  EXPECT_EQ(ReadU64(design, kernel, "top.cyc_cnt"), 3u);
  EXPECT_EQ(ReadU64(design, kernel, "top.out_last_cyc"), 2u);
  EXPECT_EQ(ReadU64(design, kernel, "top.out_sum"), 63u);
}

TEST(SvppSvaLocalVpiDpiTest, VoidDpiImportCalledInsideConstructorAndFunction) {
  constexpr const char* kSrc = R"sv(
package dpi_ctor_pkg;
  import "DPI-C" function void c_record_bits(input int bits);

  class cfg_c;
    static bit loaded = 1'b0;
    static int bits = 7;

    static function void load();
      if (loaded) return;
      loaded = 1'b1;
      c_record_bits(bits);
    endfunction
  endclass

  class hist_c;
    int hb;
    function new(int b = -1);
      if (b < 0) begin
        cfg_c::load();
        hb = cfg_c::bits;
      end else begin
        hb = b;
      end
    endfunction
  endclass
endpackage

module top;
  import dpi_ctor_pkg::*;
  int obs_hb = 0;

  initial begin
    hist_c h;
    h = new();
    obs_hb = h.hb;
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("void_dpi_in_ctor.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  svpp::dpi::DpiRuntime dpi;
  int64_t recorded_bits = -1;
  dpi.RegisterBuiltinHandler(
      "c_record_bits",
      [&](std::string_view /*scope*/,
          std::vector<svpp::sim::DpiArgVal>& args) -> svpp::Result<svpp::sim::DpiArgVal> {
        if (!args.empty()) {
          recorded_bits = static_cast<int64_t>(args[0].bits.Resize(64, true).ToU64().value_or(0));
        }
        return svpp::sim::DpiArgVal{};
      });
  dpi.Attach(design, kernel);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(recorded_bits, 7);
  EXPECT_EQ(ReadU64(design, kernel, "top.obs_hb"), 7u);
}

TEST(SvppSvaLocalVpiDpiTest, DpiDirectExportShimCapacityExceeds64AndInvokesAllSlots) {
  std::string sv = "module worker #(parameter int TAG = 0);\n";
  for (int i = 1; i <= 80; ++i) {
    sv += "  export \"DPI-C\" function sv_exp_" + std::to_string(i) + ";\n";
    sv += "  function int sv_exp_" + std::to_string(i) + "(); return TAG + " + std::to_string(i) +
          "; endfunction\n";
  }
  sv += R"sv(
endmodule
module top;
  import "DPI-C" context function int c_check_80_exports();
  worker #(1000) u0();
  worker #(2000) u1();
  int ok_cnt = 0;
  initial begin
    #1;
    ok_cnt = c_check_80_exports();
    $finish;
  end
endmodule
)sv";

  auto cr = svpp::frontend::CompileStringWithDiagnostics("dpi_80_exports.sv", sv);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  const auto& design = cr.design.value();

  svpp::sim::Kernel kernel(design);
  svpp::dpi::DpiRuntime dpi;
  dpi.RegisterBuiltinHandler(
      "c_check_80_exports",
      [&](std::string_view /*scope*/,
          std::vector<svpp::sim::DpiArgVal>& /*args*/) -> svpp::Result<svpp::sim::DpiArgVal> {
        using ExportFn = int (*)();
        svScope s0 = svGetScopeFromName("top.u0");
        svScope s1 = svGetScopeFromName("top.u1");
        EXPECT_NE(s0, nullptr);
        EXPECT_NE(s1, nullptr);
        int passed = 0;
        if (s0 != nullptr && s1 != nullptr) {
          for (int i = 1; i <= 80; ++i) {
            const std::string name = "sv_exp_" + std::to_string(i);
            void* raw = svpp_dpi_get_export_shim(name.c_str());
            EXPECT_NE(raw, nullptr) << "missing direct shim for " << name;
            if (raw == nullptr) {
              continue;
            }
            auto fn = reinterpret_cast<ExportFn>(raw);
            svSetScope(s0);
            const int v0 = fn();
            svSetScope(s1);
            const int v1 = fn();
            EXPECT_EQ(v0, 1000 + i);
            EXPECT_EQ(v1, 2000 + i);
            if (v0 == 1000 + i && v1 == 2000 + i) {
              ++passed;
            }
          }
        }
        return svpp::sim::DpiArgVal{.bits = svpp::Logic4::FromI64(32, passed, true)};
      });
  dpi.Attach(design, kernel);

  auto st = kernel.Run();
  ASSERT_TRUE(st.has_value()) << st.error().Format();
  EXPECT_EQ(ReadU64(design, kernel, "top.ok_cnt"), 80u);
}

TEST(SvppSvaLocalVpiDpiTest, DpiAndVpiExtensionlessLibPrefixAndSvRootResolution) {
  const std::filesystem::path src_lib(SVPP_DPI_FIBER_ABI_LIB_PATH);
  ASSERT_TRUE(std::filesystem::exists(src_lib));
  const std::string ext = src_lib.extension().string();

  std::error_code ec;
  const auto sv_root = std::filesystem::temp_directory_path(ec) / "svpp_l7_svroot_test_dir";
  std::filesystem::remove_all(sv_root, ec);
  ASSERT_TRUE(std::filesystem::create_directories(sv_root, ec));

  const auto lib_prefixed = sv_root / ("libcustomdpi" + ext);
  const auto plain_named = sv_root / ("plaindpi" + ext);
  ASSERT_TRUE(std::filesystem::copy_file(src_lib, lib_prefixed,
                                         std::filesystem::copy_options::overwrite_existing, ec));
  ASSERT_TRUE(std::filesystem::copy_file(src_lib, plain_named,
                                         std::filesystem::copy_options::overwrite_existing, ec));

  // 1. Extensionless + missing `lib` prefix resolved via `-sv_root` (`DpiLibrary::Open`).
  const std::vector<std::filesystem::path> roots = {sv_root};
  auto opened = svpp::dpi::DpiLibrary::Open("customdpi", roots);
  ASSERT_TRUE(opened.has_value()) << opened.error().Format();
  EXPECT_TRUE(opened->IsOpen());

  // 2. `DpiRuntime::AddSearchRoot` + extensionless relative `LoadLibrary("plaindpi")`.
  constexpr const char* kSrc = R"sv(
    module top;
      import "DPI-C" function int c_sum_ten_ints(
          input int a0, input int a1, input int a2, input int a3, input int a4,
          input int a5, input int a6, input int a7, input int a8, input int a9);
      int out_v = 0;
      initial begin
        out_v = c_sum_ten_ints(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
        $finish;
      end
    endmodule
  )sv";
  auto cr = svpp::frontend::CompileStringWithDiagnostics("dpi_svroot.sv", kSrc);
  ASSERT_TRUE(cr.Ok() && cr.design.has_value()) << FormatDiags(cr);
  svpp::sim::Kernel kernel(*cr.design);
  svpp::dpi::DpiRuntime dpi;
  dpi.AddSearchRoot(sv_root);
  auto l1 = dpi.LoadLibrary("customdpi");
  ASSERT_TRUE(l1.has_value()) << l1.error().Format();
  auto l2 = dpi.LoadLibrary("plaindpi");
  ASSERT_TRUE(l2.has_value()) << l2.error().Format();
  dpi.Attach(*cr.design, kernel);
  auto run_st = kernel.Run();
  ASSERT_TRUE(run_st.has_value()) << run_st.error().Format();
  EXPECT_EQ(ReadU64(*cr.design, kernel, "top.out_v"), 385u);

  // 3. `VpiSession::AddSearchRoot` + extensionless & `<lib>:<entry>` probing under `-sv_root`.
  //    Since `libcustomdpi` is a DPI library (not a VPI plugin), successful dlopen reaches the
  //    `ErrorCode::kRuntime` missing-symbol check instead of `ErrorCode::kIo` file-not-found!
  svpp::vpi::VpiSession vpi(*cr.design, kernel);
  vpi.AddSearchRoot(sv_root);
  auto v1 = vpi.LoadPlugin("customdpi");
  ASSERT_FALSE(v1.has_value());
  EXPECT_EQ(v1.error().code, svpp::ErrorCode::kRuntime) << v1.error().Format();

  auto v2 = vpi.LoadPlugin("plaindpi:missing_vpi_entry");
  ASSERT_FALSE(v2.has_value());
  EXPECT_EQ(v2.error().code, svpp::ErrorCode::kRuntime) << v2.error().Format();
  EXPECT_NE(v2.error().message.find("missing_vpi_entry"), std::string::npos) << v2.error().Format();

  // 4. Extensionless stems containing dots (`libdpi.v2`, `dpi.v2`) must still probe platform
  //    shared-library suffixes rather than treating `.v2` as a shared-library extension.
  const auto dotted_cands = svpp::base::CollectSharedLibCandidates("libdpi.v2", roots);
  bool found_dotted_ext = false;
  for (const auto& c : dotted_cands) {
    if (c == (sv_root / ("libdpi.v2" + ext))) {
      found_dotted_ext = true;
      break;
    }
  }
  EXPECT_TRUE(found_dotted_ext);

  const auto dotted_lib = sv_root / ("libdpi.v2" + ext);
  ASSERT_TRUE(std::filesystem::copy_file(src_lib, dotted_lib,
                                         std::filesystem::copy_options::overwrite_existing, ec));
  auto opened_dotted = svpp::dpi::DpiLibrary::Open("libdpi.v2", roots);
  ASSERT_TRUE(opened_dotted.has_value()) << opened_dotted.error().Format();
  EXPECT_TRUE(opened_dotted->IsOpen());
  auto opened_dotted_noprefix = svpp::dpi::DpiLibrary::Open("dpi.v2", roots);
  ASSERT_TRUE(opened_dotted_noprefix.has_value()) << opened_dotted_noprefix.error().Format();
  EXPECT_TRUE(opened_dotted_noprefix->IsOpen());

  std::filesystem::remove_all(sv_root, ec);
}

}  // namespace
