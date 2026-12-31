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
  // one element of the copy fits in the budget after filling the source
  // (2-state `int[$]` queues use packed 4-byte elements).
  constexpr uint64_t budget = 3 * sizeof(svpp::sim::QueueSlot) + 33 * sizeof(uint32_t);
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

TEST(SvppHvlStructCovTest, FixedArrayMultiDimDeepCloneAndBounds) {
  constexpr std::string_view kSrc = R"sv(
module top;
  class matrix_box;
    bit [7:0]   a[4][4];
    bit [7:0]   b[4][4];
    bit [7:0]   c3[2][2][3];
    bit [7:0]   d3[2][2][3];
    logic [7:0] l4[2][4];
    bit [7:0]   l2[2][4];
    bit [7:0]   src_b[0:1][0:1];
    bit [7:0]   dst_b[1:2][5:4];
    bit [7:0]   q2[$][$];
  endclass

  initial begin
    automatic matrix_box m = new();
    automatic matrix_box m2;
    automatic bit [7:0] loc2[][];
    automatic bit [7:0] row0[$];
    automatic bit [7:0] row1[$];

    // 1. 2D fixed-array deep clone + value independence + recursive equality.
    m.b[0][1] = 8'hAB;
    m.b[3][2] = 8'h5C;
    m.a = m.b;
    if ((m.a == m.b) && !(m.a != m.b)) $display("EQ2D_BEFORE_OK");
    m.b[0][1] = 8'hFF;
    if (m.a[0][1] === 8'hAB && m.a[3][2] === 8'h5C && m.b[0][1] === 8'hFF &&
        !(m.a == m.b) && (m.a != m.b)) begin
      $display("DEEP2D_OK");
    end

    // 2. 3D fixed-array deep clone + value independence + recursive equality.
    m.d3[1][0][2] = 8'h7E;
    m.d3[0][1][1] = 8'h39;
    m.c3 = m.d3;
    if (m.c3 == m.d3) $display("EQ3D_BEFORE_OK");
    m.d3[1][0][2] = 8'h11;
    if (m.c3[1][0][2] === 8'h7E && m.c3[0][1][1] === 8'h39 && m.d3[1][0][2] === 8'h11 &&
        m.c3 != m.d3) begin
      $display("DEEP3D_OK");
    end

    // 3. 4-state 2D fixed array -> 2-state 2D fixed array converts X to 0 on leaves only.
    m.l4[0][0] = 8'h5A;
    m.l4[1][3] = 8'hA5;
    m.l2 = m.l4;
    if (m.l2[0][0] === 8'h5A && m.l2[1][3] === 8'hA5 && m.l2[0][1] === 8'h00 &&
        m.l4[0][1] === 8'hxx) begin
      $display("FOUR_TO_TWO_OK");
    end

    // 4. Different inner bounds (`[0:1][0:1]` -> `[1:2][5:4]`) preserve destination bounds.
    m.src_b[0][0] = 8'h11;
    m.src_b[0][1] = 8'h22;
    m.src_b[1][0] = 8'h33;
    m.src_b[1][1] = 8'h44;
    m.dst_b = m.src_b;
    m.src_b[0][0] = 8'hEE;
    if (m.dst_b[1][5] === 8'h11 && m.dst_b[1][4] === 8'h22 &&
        m.dst_b[2][5] === 8'h33 && m.dst_b[2][4] === 8'h44) begin
      $display("INNER_BOUNDS_OK");
    end

    // 5. Local <-> class field 2D array deep clone independence.
    loc2 = m.a;
    m.a[3][2] = 8'h01;
    if (loc2[3][2] === 8'h5C && loc2[0][1] === 8'hAB) $display("CLS_TO_LOC_OK");
    loc2[0][1] = 8'h9D;
    m.b = loc2;
    loc2[0][1] = 8'h00;
    if (m.b[0][1] === 8'h9D) $display("LOC_TO_CLS_OK");

    // 6. 2D queue -> 2D fixed array conversion deep-clones nested rows.
    row0 = '{8'hC1, 8'hC2};
    row1 = '{8'hD1, 8'hD2};
    m.q2 = '{row0, row1};
    m.dst_b = m.q2;
    m.q2[0][0] = 8'h00;
    if (m.dst_b[1][5] === 8'hC1 && m.dst_b[1][4] === 8'hC2 &&
        m.dst_b[2][5] === 8'hD1 && m.dst_b[2][4] === 8'hD2) begin
      $display("Q2_TO_FIXED2_OK");
    end

    // 7. Shallow copy (`new m`) deep-clones 2D/3D fixed array fields.
    m2 = new m;
    m.c3[0][1][1] = 8'h00;
    if (m2.c3[0][1][1] === 8'h39 && m2.dst_b[2][4] === 8'hD2) begin
      $display("SHALLOW_COPY_OK");
    end
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "fixed_array_nd_clone.sv");
  EXPECT_NE(out.find("EQ2D_BEFORE_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("DEEP2D_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("EQ3D_BEFORE_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("DEEP3D_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("FOUR_TO_TWO_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("INNER_BOUNDS_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("CLS_TO_LOC_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("LOC_TO_CLS_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("Q2_TO_FIXED2_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SHALLOW_COPY_OK\n"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, FixedArrayOutputInoutWriteback) {
  constexpr std::string_view kSrc = R"sv(
module top;
  logic [7:0] mod2d[2][4];
  logic [7:0] mod3d[2][2][2];
  int g_idx;

  class holder_c;
    logic [7:0] f4[2][4];
    bit [7:0]   f2[2][4];
    bit [7:0]   fb[1:2][5:4];
  endclass

  function automatic void fn_fill_2d(output logic [7:0] out_arr[][]);
    out_arr = new[2];
    out_arr[0] = new[4];
    out_arr[1] = new[4];
    out_arr[0][0] = 8'h11;
    out_arr[0][2] = 8'h22;
    out_arr[1][1] = 8'h33;
    out_arr[1][3] = 8'h44;
  endfunction

  function automatic void fn_bump_inout_2d(inout logic [7:0] arr[][]);
    arr[0][0] = arr[0][0] + 8'h10;
    arr[1][3] = arr[1][3] + 8'h20;
  endfunction

  function automatic void fn_fill_3d(output logic [7:0] out_arr[][][]);
    out_arr = new[2];
    for (int i = 0; i < 2; i++) begin
      out_arr[i] = new[2];
      for (int j = 0; j < 2; j++) begin
        out_arr[i][j] = new[2];
        for (int k = 0; k < 2; k++) begin
          out_arr[i][j][k] = 8'(i * 16 + j * 4 + k + 1);
        end
      end
    end
  endfunction

  function automatic void fn_fill_row_mut_idx(output logic [7:0] row[]);
    g_idx = 1;
    row = new[4];
    row[0] = 8'hA0;
    row[1] = 8'hA1;
    row[2] = 8'hA2;
    row[3] = 8'hA3;
  endfunction

  task automatic task_fill_2d(output logic [7:0] out_arr[][]);
    #1;
    out_arr = new[2];
    out_arr[0] = new[4];
    out_arr[1] = new[4];
    out_arr[0][1] = 8'h71;
    out_arr[1][2] = 8'h82;
  endtask

  task automatic task_bump_inout_2d(inout logic [7:0] arr[][]);
    #1;
    arr[0][1] = arr[0][1] + 8'h05;
    arr[1][2] = arr[1][2] + 8'h06;
  endtask

  function automatic void fn_fill_small(output logic [7:0] out_arr[][]);
    out_arr = new[2];
    out_arr[0] = new[2];
    out_arr[1] = new[2];
    out_arr[0][0] = 8'h91;
    out_arr[0][1] = 8'h92;
    out_arr[1][0] = 8'h93;
    out_arr[1][1] = 8'h94;
  endfunction

  initial begin
    automatic holder_c h = new();
    automatic logic [7:0] loc2[][];

    // 1. Function output & inout writeback to local 2D array.
    fn_fill_2d(loc2);
    fn_bump_inout_2d(loc2);
    if (loc2[0][0] === 8'h21 && loc2[0][2] === 8'h22 && loc2[1][3] === 8'h64) begin
      $display("FN_LOC_2D_OK");
    end

    // 2. Function output & inout writeback to class 2D fixed fields (4-state, 2-state, custom bounds).
    fn_fill_2d(h.f4);
    fn_bump_inout_2d(h.f4);
    fn_fill_2d(h.f2);
    fn_fill_small(h.fb);
    if (h.f4[0][0] === 8'h21 && h.f4[1][3] === 8'h64 &&
        h.f2[0][0] === 8'h11 && h.f2[0][1] === 8'h00 && h.f2[1][3] === 8'h44 &&
        h.fb[1][5] === 8'h91 && h.fb[1][4] === 8'h92 && h.fb[2][4] === 8'h94) begin
      $display("FN_CLS_2D_OK");
    end

    // 3. Function output & inout writeback to module 2D & 3D SimArrays.
    fn_fill_2d(mod2d);
    fn_bump_inout_2d(mod2d);
    fn_fill_3d(mod3d);
    if (mod2d[0][0] === 8'h21 && mod2d[0][2] === 8'h22 && mod2d[1][3] === 8'h64 &&
        mod3d[0][0][0] === 8'h01 && mod3d[1][1][1] === 8'h16) begin
      $display("FN_MOD_ND_OK");
    end

    // 4. Call-entry index capture on partial module array slice (`mod2d[g_idx]`).
    g_idx = 0;
    mod2d[1][0] = 8'h55;
    fn_fill_row_mut_idx(mod2d[g_idx]);
    if (g_idx == 1 && mod2d[0][0] === 8'hA0 && mod2d[0][3] === 8'hA3 && mod2d[1][0] === 8'h55) begin
      $display("FN_MOD_SLICE_CAPTURE_OK");
    end

    // 5. Output writeback into nested container element (`h.f4[0]`).
    fn_fill_row_mut_idx(h.f4[0]);
    if (h.f4[0][0] === 8'hA0 && h.f4[0][3] === 8'hA3) begin
      $display("FN_CONT_ELEM_OK");
    end

    // 6. Timed task output & inout writeback to local, class field, and module SimArray.
    task_fill_2d(loc2);
    task_bump_inout_2d(loc2);
    task_fill_2d(h.f4);
    task_bump_inout_2d(h.f4);
    task_fill_2d(mod2d);
    task_bump_inout_2d(mod2d);
    if (loc2[0][1] === 8'h76 && loc2[1][2] === 8'h88 &&
        h.f4[0][1] === 8'h76 && h.f4[1][2] === 8'h88 &&
        mod2d[0][1] === 8'h76 && mod2d[1][2] === 8'h88) begin
      $display("TASK_OUT_INOUT_2D_OK");
    end
    $finish;
  end
endmodule
)sv";

  const std::string out = RunAndCapture(kSrc, "fixed_array_out_inout.sv");
  EXPECT_NE(out.find("FN_LOC_2D_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("FN_CLS_2D_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("FN_MOD_ND_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("FN_MOD_SLICE_CAPTURE_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("FN_CONT_ELEM_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("TASK_OUT_INOUT_2D_OK\n"), std::string::npos) << out;
}

TEST(SvppHvlStructCovTest, SimArrayMaterializeMultiDimAndZeroHeapChurn) {
  auto make_src = [](int iters) {
    return std::string(R"sv(
module top;
  logic [7:0] mod2d[2][4];
  logic [7:0] mod2d_out[2][4];
  logic [7:0] mod2d_nba[2][4];
  logic [7:0] mod3d[2][2][3];
  logic [7:0] mod3d_out[2][2][3];
  logic [7:0] mod_desc[3:2][5:4];

  class ref_box;
    logic [7:0] r2[2][4];
    logic [7:0] r3[2][2][3];
    logic [7:0] rdesc[3:2][5:4];
    logic [7:0] row_ref[4];
  endclass

  function automatic logic [7:0] read_2d_elem(input logic [7:0] arr[][]);
    arr[0][0] = 8'hFF;  // Mutating pass-by-value formal must not mutate caller `mod2d`.
    return arr[1][3];
  endfunction

  function automatic logic [7:0] read_3d_elem(input logic [7:0] arr[][][]);
    return arr[1][0][2];
  endfunction

  typedef logic [7:0] dyn2_t[][];
  function automatic dyn2_t return_mod2d();
    return mod2d;
  endfunction

  initial begin
    automatic ref_box b = new();
    automatic dyn2_t ret2;
    automatic int match_2d = 0;
    automatic int match_3d = 0;
    automatic int match_row = 0;

    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 4; j++) begin
        mod2d[i][j] = 8'(i * 16 + j + 1);
      end
    end
    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 2; j++) begin
        for (int k = 0; k < 3; k++) begin
          mod3d[i][j][k] = 8'(i * 32 + j * 8 + k + 1);
        end
      end
    end
    mod_desc[3][5] = 8'hC1;
    mod_desc[3][4] = 8'hC2;
    mod_desc[2][5] = 8'hD1;
    mod_desc[2][4] = 8'hD2;

    // 1. Whole-array reads into class 2D/3D/descending fields + value independence.
    b.r2 = mod2d;
    b.r3 = mod3d;
    b.rdesc = mod_desc;
    b.row_ref = mod2d[1];
    b.r2[0][0] = 8'hEE;
    if (mod2d[0][0] === 8'h01 && b.r2[1][3] === 8'h14 && b.r3[1][0][2] === 8'h23 &&
        b.rdesc[3][5] === 8'hC1 && b.rdesc[2][4] === 8'hD2 && b.row_ref[3] === 8'h14) begin
      $display("MAT_ASSIGN_ND_OK");
    end
    b.r2[0][0] = 8'h01;

    // 2. Function args and return of module 2D/3D SimArray.
    ret2 = return_mod2d();
    mod2d[0][1] = 8'h99;
    if (read_2d_elem(mod2d) === 8'h14 && read_3d_elem(mod3d) === 8'h23 &&
        mod2d[0][0] === 8'h01 && ret2[0][1] === 8'h02) begin
      $display("MAT_FUNC_ND_OK");
    end
    mod2d[0][1] = 8'h02;

    // 3. Symmetric writeback (blocking & NBA) from N-D DynArraySlot into module SimArray.
    mod2d_out = b.r2;
    mod3d_out = b.r3;
    mod2d_nba <= b.r2;
    #1;
    if (mod2d_out[1][3] === 8'h14 && mod3d_out[1][0][2] === 8'h23 &&
        mod2d_nba[1][3] === 8'h14) begin
      $display("MAT_WRITEBACK_ND_OK");
    end

    // 4. Whole-array and partial-slice reads must reuse cached N-D views (zero churn).
    for (int iter = 0; iter < )sv") +
           std::to_string(iters) + std::string(R"sv(; iter++) begin
      if (mod2d == b.r2) match_2d++;
      if (mod3d == b.r3) match_3d++;
      if (mod2d[1] == b.row_ref) match_row++;
    end
    $display("CHURN_COUNTS %0d %0d %0d", match_2d, match_3d, match_row);
    $finish;
  end
endmodule
)sv");
  };

  auto design_10 =
      svpp::frontend::CompileString("sim_array_nd_churn_10.sv", make_src(10), CompileOptions{});
  ASSERT_TRUE(design_10.has_value()) << design_10.error().Format();
  auto design_12k = svpp::frontend::CompileString("sim_array_nd_churn_12k.sv", make_src(12000),
                                                  CompileOptions{});
  ASSERT_TRUE(design_12k.has_value()) << design_12k.error().Format();

  // Disable automatic GC so any per-read heap allocation would immediately show up in DynArrays().
  RunOptions opts;
  opts.max_time = 200;
  opts.hvl_gc_threshold = 0u;
  Kernel kernel_10(*design_10, opts);
  auto res_10 = kernel_10.Run();
  ASSERT_TRUE(res_10.has_value()) << res_10.error().Format();

  Kernel kernel_12k(*design_12k, opts);
  auto res = kernel_12k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("MAT_ASSIGN_ND_OK\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("MAT_FUNC_ND_OK\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("MAT_WRITEBACK_ND_OK\n"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CHURN_COUNTS 12000 12000 12000\n"), std::string::npos)
      << res->stdout_text;
  EXPECT_EQ(kernel_12k.Heap().DynArrays().size(), kernel_10.Heap().DynArrays().size())
      << "Expected zero additional DynArraySlot allocations across 35,970 extra SimArray reads";
  EXPECT_LT(kernel_12k.Heap().DynArrays().size(), 128u);
  EXPECT_LT(kernel_12k.GcStats().peak_live_containers, 128u);

  // Also verify cached materialized views survive aggressive GC mid-expression.
  RunOptions gc_opts;
  gc_opts.max_time = 200;
  gc_opts.hvl_gc_threshold = 2u;
  Kernel gc_kernel(*design_12k, gc_opts);
  auto gc_res = gc_kernel.Run();
  ASSERT_TRUE(gc_res.has_value()) << gc_res.error().Format();
  EXPECT_NE(gc_res->stdout_text.find("CHURN_COUNTS 12000 12000 12000\n"), std::string::npos)
      << gc_res->stdout_text;
}

TEST(SvppHvlStructCovTest, SimArrayViewAliasingSvaPastQueueConcatSliceAndOobOut) {
  constexpr std::string_view kSrc = R"sv(
module top;
  logic clk = 0;
  always #5 clk = ~clk;

  logic [7:0] arr2d[2][4];
  logic [7:0] arr3d[2][2][3];
  logic [7:0] big2d[512][16];
  logic [7:0] oob2d[2][4];
  int g_idx;
  int cyc = 0;

  typedef logic [7:0] row4_t[4];

  function automatic int mutate_arr0_and_ret_zero();
    arr2d[0][0] = arr2d[0][0] + 8'h01;
    return 0;
  endfunction

  function automatic void fn_oob_out(output logic [7:0] row[]);
    g_idx = 0;
    row = new[4];
    row[0] = 8'hF0;
    row[1] = 8'hF1;
    row[2] = 8'hF2;
    row[3] = 8'hF3;
  endfunction

  function automatic void fn_oob_inout(inout logic [7:0] row[]);
    g_idx = 1;
    row = new[4];
    row[0] = 8'hE0;
    row[1] = 8'hE1;
    row[2] = 8'hE2;
    row[3] = 8'hE3;
  endfunction

  task automatic task_oob_out(output logic [7:0] row[]);
    #1;
    g_idx = 0;
    row = new[4];
    row[0] = 8'hD0;
    row[1] = 8'hD1;
    row[2] = 8'hD2;
    row[3] = 8'hD3;
  endtask

  // SVA concurrent checks for `arr[0] == $past(arr[0])` and `$past(arr[0], 1) == $past(arr[0], 2)`.
  // cyc 1: preponed={1,2,3,4} -> NBA updates to {0x20,2,3,4}
  // cyc 2: preponed={0x20,2,3,4}, past1={1,2,3,4} -> diff
  // cyc 3: preponed={0x20,2,3,4}, past1={0x20,2,3,4}, past2={1,2,3,4} -> cur==past1, past1!=past2
  // cyc 4: preponed={0x20,2,3,4}, past1={0x20,2,3,4}, past2={0x20,2,3,4} -> past1==past2
  assert property (@(posedge clk) (cyc == 2) |-> (arr2d[0] == $past(arr2d[0]))) begin
    if ($sampled(cyc) == 2) $display("SVA_C2_UNEXPECTED_PASS");
  end else
    $display("SVA_C2_DIFF_FAIL_OK");

  assert property (@(posedge clk) (cyc == 3) |-> (arr2d[0] == $past(arr2d[0]))) begin
    if ($sampled(cyc) == 3) $display("SVA_C3_EQ_PASS_OK");
  end else
    $display("SVA_C3_UNEXPECTED_FAIL");

  assert property (@(posedge clk) (cyc == 3) |-> ($past(arr2d[0], 1) == $past(arr2d[0], 2))) begin
    if ($sampled(cyc) == 3) $display("SVA_C3_PAST12_UNEXPECTED_PASS");
  end else
    $display("SVA_C3_PAST12_DIFF_FAIL_OK");

  assert property (@(posedge clk) (cyc == 4) |-> ($past(arr2d[0], 1) == $past(arr2d[0], 2))) begin
    if ($sampled(cyc) == 4) $display("SVA_C4_PAST12_EQ_PASS_OK");
  end else
    $display("SVA_C4_PAST12_UNEXPECTED_FAIL");

  always @(posedge clk) begin
    if (cyc == 2 && (arr2d[0] == $past(arr2d[0])) === 1'b0) begin
      $display("PROC_PAST_C2_DIFF_OK");
    end
    if (cyc == 3 && (arr2d[0] == $past(arr2d[0])) === 1'b1 &&
        ($past(arr2d[0], 1) == $past(arr2d[0], 2)) === 1'b0) begin
      $display("PROC_PAST_C3_OK");
    end
    if (cyc == 4 && ($past(arr2d[0], 1) == $past(arr2d[0], 2)) === 1'b1) begin
      $display("PROC_PAST_C4_EQ_OK");
    end
    cyc <= cyc + 1;
    if (cyc == 1) begin
      arr2d[0][0] <= 8'h20;
    end
  end

  initial begin
    automatic logic [7:0] q3[$][];
    automatic row4_t warm_ref;
    automatic logic [7:0] big_row[];
    automatic bit eq_cold;
    automatic bit eq_warm;
    automatic bit neq_warm;

    // Initialize arrays before first posedge clk (t=5).
    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 4; j++) begin
        arr2d[i][j] = 8'(i * 16 + j + 1);
        oob2d[i][j] = 8'(8'h40 + i * 16 + j);
      end
    end
    for (int i = 0; i < 2; i++) begin
      for (int j = 0; j < 2; j++) begin
        for (int k = 0; k < 3; k++) begin
          arr3d[i][j][k] = 8'(i * 32 + j * 8 + k + 1);
        end
      end
    end
    big2d[0][0] = 8'hAB;
    big2d[0][15] = 8'hCD;
    big2d[7][3] = 8'hEF;

    // 1. Slice-only materialization of huge 2D array (must not allocate all 512 rows).
    big_row = big2d[0];
    if (big_row[0] === 8'hAB && big_row[15] === 8'hCD && big2d[7][3] === 8'hEF) begin
      $display("SLICE_ONLY_BIG_OK");
    end

    // 2. 3D SimArray queue concat isolation: mutating arr3d must not corrupt q3,
    //    and mutating q3 must not corrupt arr3d or its cached views.
    q3 = {arr3d[0]};
    q3[0][1] = 8'hDD;
    if (arr3d[0][0][1] === 8'h02) begin
      automatic logic [7:0] snap_after[][] = arr3d[0];
      arr3d[0][0][0] = 8'hEE;
      if (q3.size() == 2 && q3[0][0] === 8'h01 && q3[0][1] === 8'hDD && q3[1][2] === 8'h0B &&
          snap_after[0][0] === 8'h01 && snap_after[0][1] === 8'h02 && arr3d[0][0][0] === 8'hEE) begin
        $display("QUEUE_CONCAT_3D_OK");
      end
    end

    // 3. OOB output/inout ArrayLval slice capture must not write back after callee mutates index.
    g_idx = 5;
    fn_oob_out(oob2d[g_idx]);
    if (g_idx == 0 && oob2d[0][0] === 8'h40 && oob2d[1][0] === 8'h50) begin
      $display("OOB_FN_OUT_OK");
    end
    g_idx = -1;
    fn_oob_inout(oob2d[g_idx]);
    if (g_idx == 1 && oob2d[0][0] === 8'h40 && oob2d[1][0] === 8'h50) begin
      $display("OOB_FN_INOUT_OK");
    end

    // Wait for SVA cycles 1..4 to complete before mutating arr2d in procedural checks.
    repeat (5) @(posedge clk);
    #1;

    // Task OOB output slice capture (index fixed inside timed task).
    g_idx = 9;
    task_oob_out(oob2d[g_idx]);
    if (g_idx == 0 && oob2d[0][0] === 8'h40 && oob2d[1][0] === 8'h50) begin
      $display("OOB_TASK_OUT_OK");
    end

    // 4. Same-expression side-effect aliasing: LHS must retain pre-mutation snapshot.
    arr2d[0][0] = 8'h10;
    eq_cold = (arr2d[0] == arr2d[mutate_arr0_and_ret_zero()]);
    warm_ref = arr2d[0];  // Warm cache for arr2d[0] with 8'h11.
    eq_warm = (arr2d[0] == arr2d[mutate_arr0_and_ret_zero()]);
    neq_warm = (arr2d[0] != arr2d[mutate_arr0_and_ret_zero()]);
    if (eq_cold === 1'b0 && eq_warm === 1'b0 && neq_warm === 1'b1 &&
        warm_ref[0] === 8'h11 && arr2d[0][0] === 8'h13) begin
      $display("SIDE_EFFECT_ALIAS_OK");
    end
    $finish;
  end
endmodule
)sv";

  auto design =
      svpp::frontend::CompileString("sim_array_alias_sva_oob.sv", std::string(kSrc), CompileOptions{});
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  RunOptions opts;
  opts.max_time = 200;
  opts.hvl_gc_threshold = 0u;
  Kernel kernel(*design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const std::string& out = res->stdout_text;
  EXPECT_NE(out.find("SLICE_ONLY_BIG_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("QUEUE_CONCAT_3D_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("OOB_FN_OUT_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("OOB_FN_INOUT_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("OOB_TASK_OUT_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SIDE_EFFECT_ALIAS_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SVA_C2_DIFF_FAIL_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SVA_C3_EQ_PASS_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SVA_C3_PAST12_DIFF_FAIL_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("SVA_C4_PAST12_EQ_PASS_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("PROC_PAST_C2_DIFF_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("PROC_PAST_C3_OK\n"), std::string::npos) << out;
  EXPECT_NE(out.find("PROC_PAST_C4_EQ_OK\n"), std::string::npos) << out;
  EXPECT_EQ(out.find("UNEXPECTED"), std::string::npos) << out;
  // Slice-only proof: big2d has 512 rows; reading big2d[0] must NOT allocate 512 DynArraySlots.
  EXPECT_LT(kernel.Heap().DynArrays().size(), 128u);
}

}  // namespace
