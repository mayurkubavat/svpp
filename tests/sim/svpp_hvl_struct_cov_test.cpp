// Copyright (c) 2026 Mayur Kubavat. All rights reserved.
// IEEE 1800-2023 HVL Packed-Struct/VIF, $bits(typedef), Class Bit/Part-Select,
// Class Struct Field, and Class-Embedded Covergroup Regression Suite.
// Closes EDA-Lean gaps:
//   - SV-25.9-VIF-PACKED-STRUCT   (§7.2.1 / §25.9)
//   - SV-20.6.2-CLASS-BITS-WIDTH  (§20.6.2)
//   - SV-7.4.6-CLASS-DYN-BITSEL   (§7.4.6 / §11.5.1)
//   - SV-7.2-CLASS-STRUCT-PARTSEL (§7.2 / §11.5.1)
//   - SV-19.3-CLASS-CG-UCIS       (§19.3 / §19.8)
//   - SV-26.3-PKG-IMPORT-CLASS-FN (§26.3)
//   - SV-25.9-VIF-TASK-TIMING     (§25.9 / §13.3)

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace {

using svpp::frontend::CompileOptions;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;

std::string RunAndCapture(std::string_view src, std::string_view filename, bool enable_cov = false,
                          double* out_cov_pct = nullptr) {
  CompileOptions copts;
  copts.features.enable_coverage = enable_cov;
  auto design = svpp::frontend::CompileString(std::string(filename), std::string(src), copts);
  EXPECT_TRUE(design.has_value()) << (design.has_value() ? "" : design.error().Format());
  if (!design.has_value()) {
    return {};
  }

  Kernel kernel(*design, RunOptions{.max_time = 2000});

#ifdef SVPP_HAS_FC4SC
  std::unique_ptr<svpp::sim::CoverageCollector> fc4sc_cov;
  if (enable_cov) {
    fc4sc_cov = svpp::fc4sc_adapter::CreateFc4scCollector();
    kernel.SetCoverageCollector(fc4sc_cov.get());
  }
#endif

  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());

#ifdef SVPP_HAS_FC4SC
  if (enable_cov && fc4sc_cov != nullptr && out_cov_pct != nullptr) {
    *out_cov_pct = fc4sc_cov->GetTotalCoverage();
  }
#else
  (void)out_cov_pct;
#endif
  return res.has_value() ? res->stdout_text : std::string{};
}

TEST(SvppHvlStructCovTest, VifAndInterfacePackedStructAccessAndWideTransfer) {
  constexpr std::string_view kSrc = R"sv(
package vif_ps_pkg;
  typedef struct packed {
    logic [63:0]  hdr;
    logic [127:0] mid;
    logic [31:0]  data0;
  } wide_pkt_t;
endpackage

interface vif_ps_if (input logic clk);
  import vif_ps_pkg::*;
  wide_pkt_t    rx_pkt;
  logic [223:0] rx_bits;
  wide_pkt_t    cast_pkt;
  assign cast_pkt = wide_pkt_t'(rx_bits);
endinterface

class vif_ps_drv;
  import vif_ps_pkg::*;
  virtual vif_ps_if vif;
  wide_pkt_t saved;

  task run();
    wide_pkt_t p0;
    p0       = '0;
    p0.hdr   = 64'h1122_3344_5566_7788;
    p0.mid   = 128'hAABB_CCDD_EEFF_0011_2233_4455_6677_8899;
    p0.data0 = 32'h7001_1ED7;
    vif.rx_pkt  <= p0;
    vif.rx_bits <= p0;
    @(posedge vif.clk);
    @(posedge vif.clk);
    saved = vif.rx_pkt;
    if (vif.rx_pkt.hdr === 64'h1122_3344_5566_7788 &&
        vif.rx_pkt.data0 === 32'h7001_1ED7 &&
        vif.cast_pkt.hdr === 64'h1122_3344_5566_7788 &&
        vif.cast_pkt.data0 === 32'h7001_1ED7 &&
        saved.hdr === 64'h1122_3344_5566_7788 &&
        saved.data0 === 32'h7001_1ED7) begin
      $display("VIF_WIDE_PSTRUCT_OK");
    end
    // Direct field slice NBA through virtual interface
    vif.rx_pkt.data0 <= 32'hCAFE_BABE;
    @(posedge vif.clk);
    @(posedge vif.clk);
    if (vif.rx_pkt.hdr === 64'h1122_3344_5566_7788 && vif.rx_pkt.data0 === 32'hCAFE_BABE) begin
      $display("VIF_FIELD_SLICE_OK");
    end
  endtask
endclass

module top;
  import vif_ps_pkg::*;
  logic clk = 1'b0;
  always #5 clk = ~clk;
  vif_ps_if u_if (.clk(clk));

  initial begin
    automatic vif_ps_drv d = new();
    d.vif = u_if;
    d.run();
    if (u_if.rx_pkt.hdr === 64'h1122_3344_5566_7788 && u_if.rx_pkt.data0 === 32'hCAFE_BABE) begin
      $display("MOD_IF_FIELD_OK");
    end
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "vif_pstruct.sv");
  EXPECT_NE(out.find("VIF_WIDE_PSTRUCT_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("VIF_FIELD_SLICE_OK"), std::string::npos) << out;
  EXPECT_NE(out.find("MOD_IF_FIELD_OK"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, ClassLocalBitsOfTypedefPackedStruct) {
  constexpr std::string_view kSrc = R"sv(
package bits_pkg;
  typedef struct packed {
    logic [7:0]  tag;
    logic [31:0] data0;
  } pkt_t;
endpackage

module top;
  import bits_pkg::*;
  class chk_c;
    function void run();
      pkt_t p0;
      logic [$bits(pkt_t)-1:0] flat;
      p0.tag   = 8'h33;
      p0.data0 = 32'h7001_1ED7;
      flat     = p0;
      if (flat === 40'h33_7001_1ED7)
        $display("CLASS_BITS_WIDTH_OK");
    endfunction
  endclass
  initial begin
    automatic chk_c c = new();
    c.run();
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "class_bits_width.sv");
  EXPECT_NE(out.find("CLASS_BITS_WIDTH_OK"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, ClassPropertyDynamicBitSelectWriteAndTwoState) {
  constexpr std::string_view kSrc = R"sv(
class bitset_c;
  bit [63:0] mask;
  function void set_bit(int idx);
    mask[idx] = 1'b1;
  endfunction
endclass

module top;
  initial begin
    automatic bitset_c b = new();
    b.mask = 64'h0;
    b.set_bit(0);
    b.set_bit(49);
    b.set_bit(61);
    if (b.mask === 64'h2002_0000_0000_0001 && b.mask[49] === 1'b1 && b.mask[61] === 1'b1)
      $display("CLASS_DYN_BITSEL_OK");
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "class_dyn_bitsel.sv");
  EXPECT_NE(out.find("CLASS_DYN_BITSEL_OK"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, ClassPropertyStructFieldsAndPartSelects) {
  constexpr std::string_view kSrc = R"sv(
package cls_sp_pkg;
  typedef struct packed { logic [15:0] hi; logic [15:0] lo; } s32_t;
  typedef struct { int a; bit [7:0] b; } ustruct_t;
endpackage

class sp_c;
  import cls_sp_pkg::*;
  bit [63:0] vec64;
  s32_t      ps;
  ustruct_t  us;

  function void run();
    vec64 = 64'h0;
    vec64[8 +: 8] = 8'hAB;
    vec64[49]     = 1'b1;
    ps = 32'h0;
    ps.hi = 16'hCAFE;
    ps.lo = 16'hBEEF;
    us.a  = 42;
    us.b  = 8'h7F;
    if (vec64 === 64'h0002_0000_0000_AB00 &&
        ps === 32'hCAFE_BEEF && ps.hi === 16'hCAFE && ps.lo === 16'hBEEF &&
        us.a === 42 && us.b === 8'h7F) begin
      $display("CLASS_STRUCT_PARTSEL_OK");
    end
  endfunction
endclass

module top;
  initial begin
    automatic sp_c c = new();
    c.run();
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "class_struct_partsel.sv");
  EXPECT_NE(out.find("CLASS_STRUCT_PARTSEL_OK"), std::string::npos) << out;
}

#ifdef SVPP_HAS_FC4SC
TEST(SvppHvlStructCovTest, ClassEmbeddedCovergroupSamplingAndUcisExport) {
  constexpr std::string_view kSrc = R"sv(
class cg_holder;
  bit [1:0] v;
  covergroup cg;
    cp_v : coverpoint v {
      bins b0 = {2'd0};
      bins b1 = {2'd1};
      bins b2 = {2'd2};
      bins b3 = {2'd3};
    }
  endgroup
  function new();
    cg = new();
  endfunction
  function void hit(bit [1:0] x);
    v = x;
    cg.sample();
  endfunction
endclass

module top;
  initial begin
    automatic cg_holder h = new();
    h.hit(2'd0); h.hit(2'd1); h.hit(2'd2); h.hit(2'd3);
    if (h.cg.get_inst_coverage() >= 99.0 && h.cg.get_coverage() >= 99.0)
      $display("CLASS_CG_COV_OK");
    $finish;
  end
endmodule
)sv";

  double total_cov = 0.0;
  const std::string out = RunAndCapture(kSrc, "class_cg_ucis.sv", /*enable_cov=*/true, &total_cov);
  EXPECT_NE(out.find("CLASS_CG_COV_OK"), std::string::npos) << out;
  EXPECT_GE(total_cov, 99.0);
}
#endif

TEST(SvppHvlStructCovTest, PackageImportSubprogramInClassMethod) {
  constexpr std::string_view kSrc = R"sv(
package base_sub_pkg;
  typedef enum logic [2:0] { K_A = 3'd1, K_B = 3'd2 } k_e;
  function automatic logic [31:0] pack_w(input logic [2:0] k, input logic [7:0] tag);
    return {21'h0, tag, k};
  endfunction
  function automatic logic [2:0] unpack_k(input logic [31:0] w);
    return w[2:0];
  endfunction
endpackage

package consumer_cls_pkg;
  import base_sub_pkg::*;

  class worker_c;
    function logic [31:0] make_it(input logic [7:0] tag);
      return pack_w(K_B, tag);
    endfunction
    function logic [2:0] read_k(input logic [31:0] w);
      return unpack_k(w);
    endfunction
  endclass
endpackage

module top;
  import consumer_cls_pkg::*;
  initial begin
    automatic worker_c w = new();
    automatic logic [31:0] word = w.make_it(8'h5A);
    automatic logic [2:0]  k    = w.read_k(word);
    if (word === 32'h0000_02D2 && k === 3'd2)
      $display("PKG_IMPORT_CLASS_FN_OK");
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "pkg_import_class_fn.sv");
  EXPECT_NE(out.find("PKG_IMPORT_CLASS_FN_OK"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, VirtualInterfaceTaskTimingAndFunction) {
  constexpr std::string_view kSrc = R"sv(
interface bfm_tick_if (input logic clk);
  int unsigned ticks = 0;

  task automatic wait_cycles(input int unsigned n, output int unsigned total_out);
    repeat (n) begin
      @(posedge clk);
      ticks++;
    end
    total_out = ticks;
  endtask

  function automatic int unsigned get_ticks();
    return ticks;
  endfunction
endinterface

class bfm_driver_c;
  virtual bfm_tick_if vif;

  function new(virtual bfm_tick_if v);
    vif = v;
  endfunction

  task step_and_check(input int unsigned n);
    int unsigned out_t = 0;
    time t0 = $time;
    vif.wait_cycles(n, out_t);
    if (($time - t0) == (n * 10) && out_t == n && vif.get_ticks() == n)
      $display("VIF_TASK_TIMING_OK n=%0d", n);
  endtask
endclass

module top;
  logic clk = 1'b0;
  always #5 clk = ~clk;

  bfm_tick_if u_if0 (.clk(clk));
  bfm_tick_if u_if1 (.clk(clk));

  initial begin
    automatic bfm_driver_c d0 = new(u_if0);
    automatic bfm_driver_c d1 = new(u_if1);
    @(posedge clk);
    d0.step_and_check(4);
    d1.step_and_check(6);
    if (u_if0.ticks == 4 && u_if1.ticks == 6)
      $display("VIF_MULTI_INST_OK");
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "vif_task_timing.sv");
  EXPECT_NE(out.find("VIF_TASK_TIMING_OK n=4"), std::string::npos) << out;
  EXPECT_NE(out.find("VIF_TASK_TIMING_OK n=6"), std::string::npos) << out;
  EXPECT_NE(out.find("VIF_MULTI_INST_OK"), std::string::npos) << out;
}

// IEEE 1800-2023 §§7.10.1, 7.10.4, 7.10.5.
TEST(SvppHvlStructCovTest, BoundedQueuePreservesPrefixAndDestinationCapacity) {
  constexpr std::string_view src = R"sv(
module top #(parameter int LAST = 2);
  int q[$:LAST], unbounded[$];
  function automatic int copy_size(input int values[$:1]);
    int local_q[$:1];
    local_q = {3,4,5};
    local_q.push_back(6);
    return 10 * values.size() + local_q.size();
  endfunction
  initial begin
    int one[$:0];
    q = {1, 2, 3, 4};
    q.push_back(5);
    q.push_front(7);
    q.insert(1, 8);
    $display("bounded %0d %0d %0d %0d", q.size(), q[0], q[1], q[2]);
    unbounded = q;
    unbounded.push_back(9);
    one = unbounded;
    one.push_back(6);
    $display("copy %0d %0d %0d", unbounded.size(), one.size(), one[0]);
    $display("function %0d", copy_size(unbounded));
  end
endmodule
)sv";
  const auto out = RunAndCapture(src, "queue_capacity.sv");
  EXPECT_NE(out.find("bounded queue overflow"), std::string::npos) << out;
  EXPECT_NE(out.find("bounded 3 7 8 1"), std::string::npos) << out;
  EXPECT_NE(out.find("copy 4 1 7"), std::string::npos) << out;
  EXPECT_NE(out.find("function 22"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, QueueWritesConvertToDeclaredElementType) {
  constexpr std::string_view src = R"sv(
module top;
  byte q[$];
  initial begin
    q.push_back(3);
    q[$+1] = 300;
    q[0] = 255;
    q.push_back(300);
    $display("byte %0d %0d %0d", q[0], q[1], q[2]);
    q.insert(1, 257);
    q.push_front(128);
    $display("insert %0d %0d", q[0], q[2]);
  end
endmodule
)sv";
  const auto out = RunAndCapture(src, "queue_byte.sv");
  EXPECT_NE(out.find("byte -1 44 44"), std::string::npos) << out;
  EXPECT_NE(out.find("insert -128 1"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, BoundedQueueChargesOnlyRetainedPrefixToHeap) {
  const auto design = svpp::frontend::CompileString("queue_copy_budget.sv", R"sv(
module top;
  int src[$], dst[$:0];
  initial begin
    for (int i=0; i<32; ++i) src.push_back(i);
    dst = src;
    $display("copy %0d %0d %0d", src.size(), dst.size(), dst[0]);
  end
endmodule
)sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  // The two declarations and the clone require three queue slots. Only
  // one element of the copy fits in the budget after filling the source.
  constexpr uint64_t budget = 3 * sizeof(svpp::sim::QueueSlot) + 33 * sizeof(svpp::sim::HvlValue);
  RunOptions opts;
  opts.max_mem_bytes_override = budget;
  Kernel kernel(*design, opts);
  const auto result = kernel.Run();
  ASSERT_TRUE(result.has_value()) << result.error().Format();
  EXPECT_NE(result->stdout_text.find("copy 32 1 0"), std::string::npos);
  EXPECT_EQ(kernel.Heap().EstimatedBytes(), budget);
  opts.max_mem_bytes_override = budget - 1;
  Kernel limited(*design, opts);
  const auto overflow = limited.Run();
  ASSERT_FALSE(overflow.has_value());
  EXPECT_EQ(overflow.error().code, svpp::ErrorCode::kResourceLimit);
}

TEST(SvppHvlStructCovTest, QueueDollarBindsToCurrentOperandAndSliceCopies) {
  constexpr std::string_view src = R"sv(
module top;
  int q[$], r[$];
  initial begin
    q = {2, 3, 4};
    r = q[1:$];
    q = q[0:$-1];
    $display("slice %0d %0d %0d %0d", q.size(), q[$], r.size(), r[$]);
    q[$+1] = 7;
    $display("append %0d %0d %0d", q.size(), q[$-1], q[$]);
    q = q[$:0];
    q = q[0:$-1];
    $display("empty %0d", q.size());
  end
endmodule
)sv";
  const auto out = RunAndCapture(src, "queue_slice.sv");
  EXPECT_NE(out.find("slice 2 3 2 4"), std::string::npos) << out;
  EXPECT_NE(out.find("append 3 3 7"), std::string::npos) << out;
  EXPECT_NE(out.find("empty 0"), std::string::npos) << out;
}

// IEEE 1800-2023 §§7.10.3, 13.5.2.
TEST(SvppHvlStructCovTest, QueueRefTracksElementUntilDeletionThenRetainsValue) {
  constexpr std::string_view src = R"sv(
module top;
  int q[$];
  task automatic observe(ref int element);
    $display("before %0d", element);
    #2 element = 17;
    $display("shifted %0d %0d", q[1], q[2]);
    #2 element = 21;
    $display("detached %0d %0d", element, q[2]);
  endtask
  initial begin
    q = {1,2,3};
    observe(q[1]);
  end
  initial begin
    #1 q.push_front(0);
    #2 q.delete(2);
  end
endmodule
)sv";
  const auto out = RunAndCapture(src, "queue_ref.sv");
  EXPECT_NE(out.find("before 2"), std::string::npos) << out;
  EXPECT_NE(out.find("shifted 1 17"), std::string::npos) << out;
  EXPECT_NE(out.find("detached 21 3"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, QueueRefIndexEvaluatedOnceAndAliasesShareDetachedValue) {
  constexpr std::string_view src = R"sv(
module top;
  int q[$], i;
  task automatic update(ref int x, ref int y);
    q.delete();
    q.push_back(7);
    x = 9;
    $display("alias %0d %0d", y, q[0]);
  endtask
  initial begin
    q = {3,4};
    i = 0;
    update(q[i++], q[0]);
    $display("calls %0d", i);
  end
endmodule
)sv";
  const auto out = RunAndCapture(src, "queue_ref_index.sv");
  EXPECT_NE(out.find("alias 9 7"), std::string::npos) << out;
  EXPECT_NE(out.find("calls 1"), std::string::npos) << out;
}

// IEEE 1800-2023 §7.9.11.
TEST(SvppHvlStructCovTest, AssociativeArrayDefaultDoesNotInsertMissingKeys) {
  constexpr std::string_view src = R"sv(
module top;
  string words[int] = '{default:"absent", 4:"four"};
  string saved[int];
  initial begin
    $display("initial %s %s %0d", words[5], words[4], words.num());
    words[5] = "five";
    saved = words;
    words.delete();
    $display("after %s %s %s %0d", saved[5], saved[6], words[4], words.num());
  end
endmodule
)sv";
  const auto out = RunAndCapture(src, "assoc_default.sv");
  EXPECT_NE(out.find("initial absent four 1"), std::string::npos) << out;
  EXPECT_NE(out.find("after five absent absent 0"), std::string::npos) << out;
}

// IEEE 1800-2023 §15.4.
TEST(SvppHvlStructCovTest, NonBlockingMailboxTransfersStringOnSuccessOnly) {
  constexpr std::string_view src = R"sv(
module top;
  mailbox #(string) m;
  initial begin
    string peeked, value;
    int ok;
    m = new();
    ok = m.try_put("abc");
    ok = m.try_peek(peeked);
    $display("peek %0d %s %0d", ok, peeked, m.num());
    ok = m.try_get(value);
    $display("get %0d %s %0d", ok, value, m.num());
    ok = m.try_get(value);
    $display("empty %0d %s", ok, value);
  end
endmodule
)sv";
  const auto out = RunAndCapture(src, "mailbox_nonblocking.sv");
  EXPECT_NE(out.find("peek 1 abc 1"), std::string::npos) << out;
  EXPECT_NE(out.find("get 1 abc 0"), std::string::npos) << out;
  EXPECT_NE(out.find("empty 0 abc"), std::string::npos) << out;
}

// Regression O-3 Bug A: Module-level and package-level 1D/2D fixed unpacked arrays of class
// handles, typed constructor inference, foreach, and GC root survival.
TEST(SvppHvlStructCovTest, FixedUnpackedArraysOfClassHandlesModuleAndPackage) {
  constexpr std::string_view kSrc = R"sv(
package cls_arr_pkg;
  class base_item;
    int val;
    function new(int v = 0);
      val = v;
    endfunction
    virtual function int get();
      return val;
    endfunction
  endclass

  class derived_item extends base_item;
    function new(int v = 0);
      super.new(v);
    endfunction
    virtual function int get();
      return val * 10;
    endfunction
  endclass

  base_item p_arr[2];
  base_item p_mat[2][2];
endpackage

module top;
  import cls_arr_pkg::*;
  base_item arr[2];
  base_item arr_asc[1:2];
  base_item arr_desc[3:0];
  base_item mat[2][2];

  initial begin
    int sum;
    arr[0] = new(11);
    arr[1] = derived_item::new(2);
    arr_asc[1] = new(3);
    arr_asc[2] = new(4);
    arr_desc[3] = new(5);
    arr_desc[0] = new(6);
    mat[0][0] = new(1);
    mat[0][1] = new(2);
    mat[1][0] = new(3);
    mat[1][1] = derived_item::new(4);
    p_arr[0] = new(7);
    p_arr[1] = derived_item::new(8);
    p_mat[0][1] = new(9);
    p_mat[1][0] = derived_item::new(5);

    // Trigger GC churn with unreachable temporary objects.
    for (int k = 0; k < 20; k++) begin
      automatic base_item tmp = new(k + 100);
      if (tmp.get() < 0) $display("UNREACHABLE");
    end

    sum = 0;
    foreach (arr[i]) begin
      sum += arr[i].get();
    end
    $display("MOD1D %0d %0d %0d %0d %0d %0d",
             arr[0].get(), arr[1].get(), arr_asc[1].val, arr_asc[2].val,
             arr_desc[3].val, arr_desc[0].val);
    $display("SUM1D %0d", sum);

    sum = 0;
    foreach (mat[r, c]) begin
      sum += mat[r][c].get();
    end
    $display("MOD2D %0d %0d", sum, mat[1][1].get());
    $display("PKG %0d %0d %0d %0d",
             p_arr[0].get(), p_arr[1].get(), p_mat[0][1].get(), p_mat[1][0].get());
  end
endmodule
)sv";

  auto design =
      svpp::frontend::CompileString("fixed_cls_arrays.sv", std::string(kSrc), CompileOptions{});
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  RunOptions opts;
  opts.max_time = 200;
  opts.hvl_gc_threshold = 4u;
  Kernel kernel(*design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("MOD1D 11 20 3 4 5 6\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("SUM1D 31\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("MOD2D 46 40\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("PKG 7 80 9 50\n"), std::string::npos) << res->stdout_text;
}

// Regression O-3 Bug B: Class-handle fields inside package-level, module-level, local,
// class-field, and nested unpacked structs (both without GC and across GC cycles), plus
// GC exclusion for `virtual interface` fields inside structs.
TEST(SvppHvlStructCovTest, UnpackedStructClassHandleFieldsPackageModuleLocalAndGc) {
  constexpr std::string_view kSrc = R"sv(
interface struct_vif_if;
  logic [7:0] sig;
endinterface

package struct_cls_pkg;
  class item;
    int v;
    function new(int x = 0);
      v = x;
    endfunction
    function int doubled();
      return v * 2;
    endfunction
  endclass

  typedef struct {
    int tag;
    item h;
  } sub_s_t;

  typedef struct {
    item h;
    sub_s_t sub;
    int x;
  } outer_s_t;

  outer_s_t g_s;
  outer_s_t g_arr[2];
endpackage

class holder_cls;
  import struct_cls_pkg::*;
  outer_s_t c_s;
endclass

module top;
  import struct_cls_pkg::*;
  struct_vif_if u_if0();
  struct_vif_if u_if1();

  typedef struct {
    virtual struct_vif_if vif;
    item h;
  } mixed_s_t;

  outer_s_t m_s;
  mixed_s_t mix_s;

  initial begin
    automatic outer_s_t l_s;
    automatic holder_cls hc = new();

    g_s.h = new(99);
    struct_cls_pkg::g_s.sub.h = new(77);
    g_s.h.v = 100;
    g_arr[1].h = new(55);
    m_s.h = new(33);
    m_s.sub.h = new(44);
    l_s.h = new(12);
    l_s.sub.h = new(21);
    hc.c_s.h = new(66);
    mix_s.vif = u_if1;
    mix_s.h = new(88);

    // Churn unreachable class objects so GC must trace struct handles without corrupting them.
    for (int i = 0; i < 24; i++) begin
      automatic item dead = new(i + 500);
      if (dead.v < 0) $display("NO");
    end

    $display("PKG_S %0d %0d %0d %0d",
             g_s.h.v, g_s.h.doubled(), struct_cls_pkg::g_s.sub.h.v, g_arr[1].h.v);
    $display("MOD_LOC_CLS %0d %0d %0d %0d %0d %0d",
             m_s.h.v, m_s.sub.h.v, l_s.h.v, l_s.sub.h.v, hc.c_s.h.v, mix_s.h.v);
  end
endmodule
)sv";

  for (const uint32_t gc_thresh : {0u, 4u}) {
    auto design =
        svpp::frontend::CompileString("pkg_struct_cls.sv", std::string(kSrc), CompileOptions{});
    ASSERT_TRUE(design.has_value()) << design.error().Format();
    RunOptions opts;
    opts.max_time = 200;
    opts.hvl_gc_threshold = gc_thresh;
    Kernel kernel(*design, opts);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("PKG_S 100 200 77 55\n"), std::string::npos)
        << "gc_thresh=" << gc_thresh << "\n"
        << res->stdout_text;
    EXPECT_NE(res->stdout_text.find("MOD_LOC_CLS 33 44 12 21 66 88\n"), std::string::npos)
        << "gc_thresh=" << gc_thresh << "\n"
        << res->stdout_text;
  }
}

// Regression O-3 & S-18 (Items #1, #7, #8, #9, #10):
//   - Slot 0 local struct AST type isolation across separate `initial` blocks
//   - Colliding `pkg_a::s_t` vs `pkg_b::s_t` (class vs vif under GC)
//   - Cross-package struct typedef (`pkg_outer` importing `pkg_inner`) & `static pkg_outer`
//   - Module-local class shadowing package 2D array element class
//   - Local/module `logic [7:0]` and `int [$]` shadowing imported package 2D array
//   - Struct `virtual interface` member R/W (`mix_s.vif.sig`) + `.ircache` v11 round-trip
//   - Fixed unpacked array of class handles inside a struct (`typedef struct { item hs[2]; }`)
TEST(SvppHvlStructCovTest, StructSlotIsolationPkgShadowFixedArrAndIrCacheV11) {
  constexpr std::string_view kSrc = R"sv(
interface iso_if;
  logic [7:0] sig;
endinterface

package pkg_a;
  class ca;
    int x;
    function new(int v);
      x = v;
    endfunction
    function int tag();
      return x + 100;
    endfunction
  endclass
  typedef struct {
    ca h;
  } s_t;
endpackage

package pkg_b;
  typedef struct {
    virtual iso_if vif;
    int pad;
  } s_t;
endpackage

package pkg_inner;
  class ci;
    int v;
    function new(int x);
      v = x;
    endfunction
  endclass
  typedef struct {
    ci h;
  } inner_t;
endpackage

package pkg_outer;
  import pkg_inner::*;
  typedef struct {
    inner_t in;
  } outer_s_t;
endpackage

package pkg_arr;
  class item;
    int v;
    function new(int x);
      v = x;
    endfunction
    function int who();
      return v + 1000;
    endfunction
  endclass
  item p_mat[2][2];
endpackage

module shadow_bits;
  import pkg_arr::*;
  logic [7:0] p_mat;
  initial begin
    p_mat = 8'hFF;
    p_mat[3] = 1'b0;
    $display("SH_BIT %0h", p_mat);
  end
endmodule

module shadow_q;
  import pkg_arr::*;
  int p_mat[$];
  initial begin
    int sum;
    p_mat = '{10, 20};
    sum = 0;
    foreach (p_mat[i]) begin
      sum += p_mat[i];
    end
    $display("SH_Q %0d", sum);
  end
endmodule

module top;
  // Shadowing module-local `item` MUST NOT hijack `pkg_arr::p_mat[1][1]`.
  class item;
    int v;
    function new(int x);
      v = x;
    endfunction
    function int who();
      return v + 2000;
    endfunction
  endclass

  class cls_a;
    int v;
    function new(int x);
      v = x;
    endfunction
    function int val_a();
      return v + 1;
    endfunction
  endclass

  class cls_b;
    int v;
    function new(int x);
      v = x;
    endfunction
    function int val_b();
      return v + 2;
    endfunction
  endclass

  typedef struct {
    cls_a a;
  } sa_t;

  typedef struct {
    cls_b b;
  } sb_t;

  typedef struct {
    item hs[2];
  } arr_s_t;

  typedef struct {
    virtual iso_if vif;
    item h;
  } mix_vif_s_t;

  typedef struct {
    virtual iso_if vifs[2];
  } vif_arr_s_t;

  iso_if u_if();
  iso_if u_if2();
  shadow_bits u_shb();
  shadow_q u_shq();
  pkg_a::s_t pa_s;
  pkg_b::s_t pb_s;
  arr_s_t as;
  mix_vif_s_t ms;
  vif_arr_s_t vas;

  initial begin
    automatic sa_t s;
    s.a = new(11);
    $display("S1 %0d", s.a.val_a());
  end

  initial begin
    automatic sb_t s;
    s.b = new(22);
    $display("S2 %0d", s.b.val_b());
  end

  initial begin
    static pkg_outer::outer_s_t st_out;
    pa_s.h = new(5);
    pb_s.vif = u_if;
    st_out.in.h = new(33);
    pkg_arr::p_mat[1][1] = new(7);
    as.hs[0] = new(5);
    as.hs[1] = new(7);
    ms.vif = u_if;
    ms.h = new(9);
    ms.vif.sig = 8'h5A;
    vas.vifs[0] = u_if;
    vas.vifs[1] = u_if2;
    vas.vifs[1].sig = 8'h3C;

    for (int i = 0; i < 20; i++) begin
      automatic item dead = new(i + 500);
      if (dead.v < 0) $display("NO");
    end

    $display("ISO %0d %0d %0d %0d %0d %0h %0h %0d",
             pa_s.h.tag(), st_out.in.h.v, pkg_arr::p_mat[1][1].who(),
             as.hs[0].v, as.hs[1].v, vas.vifs[0].sig, vas.vifs[1].sig, ms.h.who());
  end
endmodule
)sv";

  auto design =
      svpp::frontend::CompileString("struct_iso_v11.sv", std::string(kSrc), CompileOptions{});
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const std::string src_fp = svpp::sim::ComputeSha256Hex(kSrc);
  const std::filesystem::path cache_path =
      std::filesystem::temp_directory_path() / "svpp_struct_iso_v11.svir";
  auto saved = svpp::sim::SaveSimDesignCache(*design, cache_path, src_fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  EXPECT_EQ(saved->schema_version, svpp::sim::kIrCacheSchemaVersion);

  svpp::sim::IrCacheMetadata loaded_meta;
  auto reloaded = svpp::sim::LoadSimDesignCache(cache_path, src_fp, &loaded_meta);
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);
  ASSERT_TRUE(reloaded.has_value()) << reloaded.error().Format();
  EXPECT_EQ(loaded_meta.schema_version, svpp::sim::kIrCacheSchemaVersion);

  for (const svpp::ir::SimDesign* d : {&*design, &*reloaded}) {
    RunOptions opts;
    opts.max_time = 200;
    opts.hvl_gc_threshold = 2u;
    Kernel k(*d, opts);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_NE(r->stdout_text.find("SH_BIT f7\n"), std::string::npos) << r->stdout_text;
    EXPECT_NE(r->stdout_text.find("SH_Q 30\n"), std::string::npos) << r->stdout_text;
    EXPECT_NE(r->stdout_text.find("S1 12\n"), std::string::npos) << r->stdout_text;
    EXPECT_NE(r->stdout_text.find("S2 24\n"), std::string::npos) << r->stdout_text;
    EXPECT_NE(r->stdout_text.find("ISO 105 33 1007 5 7 5a 3c 2009\n"), std::string::npos)
        << r->stdout_text;
  }

  // Item #4b: Assigning to a shadowing `localparam p_mat` when `pkg_arr::p_mat[2][2]` is imported
  // MUST fail to compile (never fall through to `pkg_arr::p_mat`).
  constexpr std::string_view kBadLocalparamShadow = R"sv(
    package pkg_lp_arr;
      int p_mat[2][2];
    endpackage
    module top;
      import pkg_lp_arr::*;
      localparam int p_mat = 5;
      initial begin
        p_mat = 6;
      end
    endmodule
  )sv";
  const auto bad_lp = svpp::frontend::CompileString(
      "bad_lp_shadow.sv", std::string(kBadLocalparamShadow), CompileOptions{});
  ASSERT_FALSE(bad_lp.has_value());
}

// Regression: Lazily-allocated struct-embedded queues & assoc arrays under GC:
//   1. First push is `null`, followed by `new()` -> class handle survives GC.
//   2. Struct-embedded queue and assoc array of inner structs containing class handle -> survives
//   GC.
//   3. Struct-embedded queue of `virtual interface` handles does not corrupt GC.
TEST(SvppHvlStructCovTest, StructEmbeddedQueueNullFirstAndInnerStructGcSurvival) {
  constexpr std::string_view kSrc = R"sv(
interface sq_vif_if;
  logic [7:0] sig;
endinterface

module top;
  class item_c;
    int v;
    function new(int x = 0);
      v = x;
    endfunction
    function int val();
      return v;
    endfunction
  endclass

  typedef struct {
    item_c q[$];
  } box_q_t;

  typedef struct {
    int tag;
    item_c c;
  } inner_t;

  typedef struct {
    inner_t q[$];
  } outer_q_t;

  typedef struct {
    inner_t aa[int];
  } outer_aa_t;

  typedef struct {
    virtual sq_vif_if vq[$];
  } vif_q_t;

  sq_vif_if u_if();
  box_q_t b;
  outer_q_t oq;
  outer_aa_t oaa;
  vif_q_t vq_box;

  initial begin
    automatic item_c live_c = new(42);
    automatic inner_t x, y, rx, ry;
    automatic virtual sq_vif_if rv;

    // 1. First push is `null`, then push live class object.
    b.q.push_back(null);
    b.q.push_back(live_c);
    live_c = null;

    // 2. Push inner struct holding class handle into struct-embedded queue & assoc array.
    x.tag = 7;
    x.c = new(99);
    oq.q.push_back(x);
    x.c = null;

    y.tag = 13;
    y.c = new(77);
    oaa.aa[1] = y;
    y.c = null;

    // 3. Push virtual interface handle into struct-embedded queue.
    u_if.sig = 8'hA5;
    vq_box.vq.push_back(u_if);

    // Churn unreachable temporary objects to force multiple GC cycles.
    for (int i = 0; i < 32; i++) begin
      automatic item_c dead = new(1000 + i);
      if (dead.val() < 0) $display("UNREACHABLE");
    end

    rx = oq.q[0];
    ry = oaa.aa[1];
    rv = vq_box.vq[0];
    $display("BOX_Q %0d %0d", (b.q[0] == null) ? 1 : 0, b.q[1].val());
    $display("OUTER_Q %0d %0d", rx.tag, rx.c.val());
    $display("OUTER_AA %0d %0d", ry.tag, ry.c.val());
    $display("VIF_Q %0h", rv.sig);
    $finish;
  end
endmodule
)sv";

  auto design =
      svpp::frontend::CompileString("struct_q_gc_uaf.sv", std::string(kSrc), CompileOptions{});
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  RunOptions opts;
  opts.max_time = 200;
  opts.hvl_gc_threshold = 2u;
  Kernel kernel(*design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("BOX_Q 1 42\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("OUTER_Q 7 99\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("OUTER_AA 13 77\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("VIF_Q a5\n"), std::string::npos) << res->stdout_text;
}

}  // namespace
