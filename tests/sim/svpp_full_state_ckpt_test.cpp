// =============================================================================
// svpp_full_state_ckpt_test.cpp — Core, Full-HVL & UPF/DPI/VPI Checkpointing
// Verification (12 Scenarios: Rows 3–5 × 4 Workloads)
// =============================================================================

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp_scale_test_helpers.hpp"
#ifdef SVPP_HAS_LP
#include "svpp/lp/lp_engine.hpp"
#endif

namespace {

using namespace svpp;
using namespace svpp::frontend;
using namespace svpp::sim;
using namespace svpp::test_scale;

// =============================================================================
// ROW 3: checkpoint_rtl_mem_prng (4 workloads)
// =============================================================================

TEST(SvppSeparateCompileCkptTest, CheckpointRtlMemPrngRtlMultiPartition) {
  ScopedTempDir tmp("ckpt_core_rtl");
  const std::string sv = MultiPartRtlSource() + MultiPartTbSource(12, 5);
  auto d1 = CompileString("rtl_ckpt.sv", sv);
  ASSERT_TRUE(d1.has_value()) << d1.error().Format();

  std::string ref_out;
  StateBuffer ref_state;
  uint64_t ref_prng = 0;
  {
    RunOptions ro;
    ro.prng_seed = 0xCAFEBABEULL;
    Kernel ref(*d1, ro);
    ASSERT_TRUE(ref.RunUntil(30).has_value());
    ASSERT_TRUE(ref.ForceSignal("top.din", Logic4::FromU64(8, 0x3Cu)).has_value());
    (void)ref.NextPrng();
    ASSERT_TRUE(ref.RunUntil(70).has_value());
    ASSERT_TRUE(ref.ReleaseSignal("top.din").has_value());
    auto r = ref.Run();
    ASSERT_TRUE(r.has_value());
    ref_out = r->stdout_text;
    ref_state = ref.State();
    ref_prng = ref.NextPrng();
  }

  const auto ckpt = tmp.dir / "rtl_mid.ckpt";
  std::string p1_out;
  {
    RunOptions ro;
    ro.prng_seed = 0xCAFEBABEULL;
    Kernel k1(*d1, ro);
    ASSERT_TRUE(k1.RunUntil(30).has_value());
    ASSERT_TRUE(k1.ForceSignal("top.din", Logic4::FromU64(8, 0x3Cu)).has_value());
    (void)k1.NextPrng();
    auto mid = k1.RunUntil(50);
    ASSERT_TRUE(mid.has_value());
    p1_out = mid->stdout_text;
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  auto d2 = CompileString("rtl_ckpt.sv", sv);
  ASSERT_TRUE(d2.has_value());
  Kernel k2(*d2);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  ASSERT_TRUE(k2.RunUntil(70).has_value());
  ASSERT_TRUE(k2.ReleaseSignal("top.din").has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value());

  EXPECT_EQ(p1_out + r2->stdout_text, ref_out);
  ExpectStateBuffersBitIdentical(*d1, k2.State(), ref_state);
  EXPECT_EQ(k2.NextPrng(), ref_prng);
}

TEST(SvppSeparateCompileCkptTest, CheckpointRtlMemPrngUvmLongRegression) {
  ScopedTempDir tmp("ckpt_core_uvm");
  const std::string sv = R"(
module top;
  logic clk = 0;
  logic [15:0] mem [0:7];
  logic [15:0] sum = 0;
  logic [7:0] inject = 8'h01;
  always #5 clk = ~clk;
  initial begin
    for (int i = 0; i < 8; i++) begin
      @(posedge clk);
      mem[i] <= {8'h00, inject} + 16'(($urandom() & 16'h00FF));
      sum <= sum + {8'h00, inject};
    end
    #10;
    $display("UVM_CORE sum=%0h m2=%0h m6=%0h", sum, mem[2], mem[6]);
    $finish;
  end
endmodule
)";
  auto d = CompileString("uvm_core.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  RunOptions ro;
  ro.prng_seed = 0x7777ULL;
  Kernel ref(*d, ro);
  ASSERT_TRUE(ref.RunUntil(20).has_value());
  ASSERT_TRUE(ref.ForceSignal("top.inject", Logic4::FromU64(8, 0x22u)).has_value());
  auto ref_r = ref.Run();
  ASSERT_TRUE(ref_r.has_value());

  const auto ckpt = tmp.dir / "uvm_core.ckpt";
  Kernel k1(*d, ro);
  ASSERT_TRUE(k1.RunUntil(20).has_value());
  ASSERT_TRUE(k1.ForceSignal("top.inject", Logic4::FromU64(8, 0x22u)).has_value());
  ASSERT_TRUE(k1.RunUntil(40).has_value());
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());

  Kernel k2(*d);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->stdout_text, ref_r->stdout_text);
  ExpectStateBuffersBitIdentical(*d, k2.State(), ref.State());
}

TEST(SvppSeparateCompileCkptTest, CheckpointRtlMemPrngPostBootFanout) {
  ScopedTempDir tmp("ckpt_core_fanout");
  const std::string sv = R"(
module top;
  logic clk = 0;
  logic [15:0] sram [0:7];
  logic [15:0] acc = 0;
  logic [7:0] stim = 8'h01;
  always #5 clk = ~clk;
  always @(posedge clk) begin
    acc <= acc + {8'h00, stim} + 16'($urandom() & 16'h000F);
  end
  initial begin
    for (int i = 0; i < 8; i++) begin
      @(posedge clk);
      sram[i] <= 16'hB000 + 16'(i * 17);
    end
    repeat (6) @(posedge clk);
    #1;
    $display("FANOUT acc=%0h sram4=%0h stim=%0h", acc, sram[4], stim);
    $finish;
  end
endmodule
)";
  auto d = CompileString("fanout.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  const auto boot_ckpt = tmp.dir / "post_boot.ckpt";
  {
    RunOptions ro;
    ro.prng_seed = 0x1001ULL;
    Kernel k_boot(*d, ro);
    ASSERT_TRUE(k_boot.RunUntil(80).has_value());
    ASSERT_TRUE(k_boot.SaveCheckpoint(boot_ckpt).has_value());
  }

  struct FanoutCase {
    uint64_t post_seed;
    uint8_t force_stim;
  };
  const std::vector<FanoutCase> cases = {
      {.post_seed = 0x2001ULL, .force_stim = 0x11u},
      {.post_seed = 0x3002ULL, .force_stim = 0x44u},
      {.post_seed = 0x4003ULL, .force_stim = 0x99u},
  };
  std::vector<std::string> outputs;
  for (const FanoutCase& tc : cases) {
    RunOptions ro_ref;
    ro_ref.prng_seed = 0x1001ULL;
    Kernel k_ref(*d, ro_ref);
    ASSERT_TRUE(k_ref.RunUntil(80).has_value());
    k_ref.SetPrngState(tc.post_seed);
    ASSERT_TRUE(k_ref.ForceSignal("top.stim", Logic4::FromU64(8, tc.force_stim)).has_value());
    auto r_ref = k_ref.Run();
    ASSERT_TRUE(r_ref.has_value());

    Kernel k_post(*d);
    ASSERT_TRUE(k_post.LoadCheckpoint(boot_ckpt).has_value());
    k_post.SetPrngState(tc.post_seed);
    ASSERT_TRUE(k_post.ForceSignal("top.stim", Logic4::FromU64(8, tc.force_stim)).has_value());
    auto r_post = k_post.Run();
    ASSERT_TRUE(r_post.has_value());

    EXPECT_EQ(r_post->stdout_text, r_ref->stdout_text);
    ExpectStateBuffersBitIdentical(*d, k_post.State(), k_ref.State());
    outputs.push_back(r_post->stdout_text);
  }
  EXPECT_NE(outputs[0], outputs[1]);
  EXPECT_NE(outputs[1], outputs[2]);
}

TEST(SvppSeparateCompileCkptTest, CheckpointRtlMemPrngIncrementalTbRebuild) {
  ScopedTempDir tmp("ckpt_core_incr");
  const auto lib_dir = tmp.dir / "libs";
  const auto ckpt = tmp.dir / "snap.ckpt";

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"rtl.sv", MultiPartRtlSource()}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", MultiPartTbSource(10, 5)}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());

  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib", "rtl_lib"};
  eopts.top_module = "top";
  auto s1 = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(s1.has_value());

  Kernel k1(s1->design);
  ASSERT_TRUE(k1.RunUntil(40).has_value());
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());

  auto s2 = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(s2.has_value());
  Kernel k2(s2->design);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value());

  Kernel k_ref(s1->design);
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value());
  EXPECT_EQ(r2->stdout_text, r_ref->stdout_text);

  const std::string changed_tb = R"(
module top;
  logic [31:0] widened_sig = 32'd1;
  initial #10 $finish;
endmodule
)";
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"tb.sv", changed_tb}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  auto s3 = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(s3.has_value());
  Kernel k3(s3->design);
  EXPECT_FALSE(k3.LoadCheckpoint(ckpt).has_value());
}

// =============================================================================
// ROW 4: checkpoint_hvl_heap_threads (4 workloads)
// =============================================================================

std::string FullHvlWorkloadSv() {
  return R"(
class Packet;
  int id;
  int data;
  string name;
  function new(int i = 0, int d = 0, string n = "p");
    id = i;
    data = d;
    name = n;
  endfunction
endclass

module top;
  logic clk = 0;
  always #5 clk = ~clk;

  mailbox mb;
  semaphore sem;
  event ev_kick;
  int q[$];
  int darr[];
  int amap[string];
  Packet rx_log[$];
  int rx_sum = 0;
  int shared_cnt = 0;
  int post_mode = 0;

  initial begin
    mb = new(0);
    sem = new(1);
    darr = new[3];
    darr[0] = 10; darr[1] = 20; darr[2] = 30;
    amap["boot"] = 77;

    fork
      begin
        for (int k = 0; k < 6; k++) begin
          Packet p;
          mb.get(p);
          sem.get(1);
          rx_sum = rx_sum + p.data + p.id;
          q.push_back(p.data);
          rx_log.push_back(p);
          amap[p.name] = p.data;
          shared_cnt = shared_cnt + 1;
          sem.put(1);
        end
        -> ev_kick;
      end
      begin
        for (int k = 0; k < 6; k++) begin
          Packet p;
          @(posedge clk);
          if (k == 3) begin
            if (!$value$plusargs("POST_MODE=%d", post_mode)) post_mode = 0;
          end
          p = new(k + 1, (k + 1) * 100 + post_mode, $sformatf("p%0d", k));
          p.srandom(1000 + k + post_mode);
          mb.put(p);
        end
      end
    join_none

    @(ev_kick);
    #2;
    $display("HVL_CKPT sum=%0d cnt=%0d qsz=%0d da1=%0d map_b=%0d map_p5=%0d rng3=%s",
             rx_sum, shared_cnt, q.size(), darr[1], amap["boot"], amap["p5"],
             rx_log[3].get_randstate());
    $finish;
  end
endmodule
)";
}

TEST(SvppSeparateCompileCkptTest, CheckpointHvlHeapThreadsRtlMultiPartition) {
  ScopedTempDir tmp("ckpt_hvl_rtl");
  const std::string sv = R"(
module top;
  logic clk = 0;
  logic [7:0] dut_reg = 0;
  event step_ev;
  int q[$];
  always #5 clk = ~clk;
  always_ff @(posedge clk) dut_reg <= dut_reg + 8'd3;
  initial begin
    fork
      begin
        for (int i = 0; i < 6; i++) begin
          @(posedge clk);
          q.push_back(int'(dut_reg));
          if (i == 5) -> step_ev;
        end
      end
    join_none
    @(step_ev);
    #1;
    $display("HVL_RTL reg=%0d qsz=%0d qlast=%0d", dut_reg, q.size(), q[q.size()-1]);
    $finish;
  end
endmodule
)";
  auto d = CompileString("hvl_rtl.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  Kernel ref(*d);
  auto r_ref = ref.Run();
  ASSERT_TRUE(r_ref.has_value());

  const auto ckpt = tmp.dir / "hvl_rtl.ckpt";
  Kernel k1(*d);
  ASSERT_TRUE(k1.RunUntil(30).has_value());
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());

  Kernel k2(*d);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->stdout_text, r_ref->stdout_text);
  ExpectStateBuffersBitIdentical(*d, k2.State(), ref.State());
}

TEST(SvppSeparateCompileCkptTest, CheckpointHvlHeapThreadsUvmLongRegression) {
  ScopedTempDir tmp("ckpt_hvl_uvm");
  const std::string sv = FullHvlWorkloadSv();
  auto d = CompileString("hvl_uvm.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  RunOptions ro;
  ro.prng_seed = 0x55AAULL;
  Kernel ref(*d, ro);
  auto r_ref = ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();

  const auto ckpt = tmp.dir / "hvl_uvm.ckpt";
  {
    Kernel k1(*d, ro);
    ASSERT_TRUE(k1.RunUntil(26).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  auto meta = InspectCheckpoint(ckpt);
  ASSERT_TRUE(meta.has_value()) << meta.error().Format();
  EXPECT_GE(meta->version, 6u);
  EXPECT_GT(meta->hvl_object_count, 0u);
  EXPECT_GT(meta->hvl_container_count, 0u);
  EXPECT_GT(meta->active_proc_count, 0u);

  auto d2 = CompileString("hvl_uvm.sv", sv);
  ASSERT_TRUE(d2.has_value());
  Kernel k2(*d2);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text, r_ref->stdout_text);
  ExpectStateBuffersBitIdentical(*d, k2.State(), ref.State());
}

TEST(SvppSeparateCompileCkptTest, CheckpointHvlHeapThreadsPostBootFanout) {
  ScopedTempDir tmp("ckpt_hvl_fanout");
  const std::string sv = FullHvlWorkloadSv();
  auto d = CompileString("hvl_fanout.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  const auto ckpt = tmp.dir / "hvl_boot.ckpt";
  {
    Kernel k_boot(*d);
    ASSERT_TRUE(k_boot.RunUntil(26).has_value());
    ASSERT_TRUE(k_boot.SaveCheckpoint(ckpt).has_value());
  }

  std::string out_a;
  std::string out_b;
  for (int mode : {10, 50}) {
    RunOptions ro;
    ro.plusargs = {"POST_MODE=" + std::to_string(mode)};

    Kernel k_ref(*d, ro);
    auto r_ref = k_ref.Run();
    ASSERT_TRUE(r_ref.has_value());

    Kernel k_post(*d, ro);
    ASSERT_TRUE(k_post.LoadCheckpoint(ckpt).has_value());
    auto r_post = k_post.Run();
    ASSERT_TRUE(r_post.has_value());

    EXPECT_EQ(r_post->stdout_text, r_ref->stdout_text);
    if (mode == 10) {
      out_a = r_post->stdout_text;
    } else {
      out_b = r_post->stdout_text;
    }
  }
  EXPECT_NE(out_a, out_b);
}

TEST(SvppSeparateCompileCkptTest, CheckpointHvlHeapThreadsIncrementalTbRebuild) {
  ScopedTempDir tmp("ckpt_hvl_incr");
  const auto lib_dir = tmp.dir / "libs";
  const auto snap_path = tmp.dir / "hvl_incr.svppsnap";
  const auto ckpt = tmp.dir / "hvl_incr.ckpt";

  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"hvl.sv", FullHvlWorkloadSv()}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib"};
  eopts.top_module = "top";
  eopts.snapshot_out = snap_path;
  ASSERT_TRUE(ElaborateFromLibraries(eopts).has_value());

  auto snap1 = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(snap1.has_value());
  Kernel ref(snap1->design);
  auto r_ref = ref.Run();
  ASSERT_TRUE(r_ref.has_value());

  Kernel k1(snap1->design);
  ASSERT_TRUE(k1.RunUntil(26).has_value());
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());

  auto snap2 = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(snap2.has_value());
  Kernel k2(snap2->design);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->stdout_text, r_ref->stdout_text);
}

// =============================================================================
// ROW 5: checkpoint_upf_vpi_dpi (4 workloads)
// =============================================================================

#ifdef SVPP_HAS_LP
std::string UpfTestSv() {
  return R"(
module core_blk(
  input  logic       clk,
  input  logic       we,
  input  logic [7:0] din,
  output logic [7:0] state_reg,
  output logic [7:0] out_bus
);
  always_ff @(posedge clk) begin
    if (we) state_reg <= din;
  end
  assign out_bus = state_reg;
endmodule

module top;
  logic clk = 0;
  logic pwr_en = 1;
  logic iso_en = 0;
  logic ret_save = 0;
  logic ret_restore = 0;
  logic we = 0;
  logic [7:0] din = 8'hA5;
  logic [7:0] state_reg, out_bus;
  core_blk u_core(.clk(clk), .we(we), .din(din), .state_reg(state_reg), .out_bus(out_bus));
  always #5 clk = ~clk;
  initial begin
    we = 1; #10; we = 0;
    ret_save = 1; #5; ret_save = 0;
    iso_en = 1; pwr_en = 0;
    #25;
    pwr_en = 1; #10;
    ret_restore = 1; #5; ret_restore = 0;
    iso_en = 0; #10;
    $display("UPF_CKPT state=%0h out=%0h", state_reg, out_bus);
    $finish;
  end
endmodule
)";
}

std::string UpfTestScript() {
  return R"(
create_power_domain PD_TOP -include_scope
create_power_domain PD_CORE -elements {u_core}
create_supply_net VDD -domain PD_TOP
create_supply_net VSS -domain PD_TOP
create_supply_net VDD_CORE -domain PD_CORE
create_supply_port VDD -domain PD_TOP
create_supply_port VSS -domain PD_TOP
connect_supply_net VDD -ports {VDD}
connect_supply_net VSS -ports {VSS}
set_domain_supply_net PD_TOP -primary_power_net VDD -primary_ground_net VSS
set_domain_supply_net PD_CORE -primary_power_net VDD_CORE -primary_ground_net VSS
add_port_state VDD -state {ON 1.0}
add_port_state VSS -state {GND 0.0}
create_power_switch sw_core -domain PD_CORE -input_supply_port {in VDD} -output_supply_port {out VDD_CORE} -control_port {ctrl top.pwr_en} -on_state {ON in {ctrl}} -off_state {OFF {!ctrl}}
set_isolation iso_core -domain PD_CORE -clamp_value 0 -applies_to outputs
set_isolation_control iso_core -domain PD_CORE -isolation_signal top.iso_en -isolation_sense high
set_retention ret_core -domain PD_CORE -retention_power_net VDD -retention_ground_net VSS
set_retention_control ret_core -domain PD_CORE -save_signal {top.ret_save high} -restore_signal {top.ret_restore high}
)";
}
#endif

TEST(SvppSeparateCompileCkptTest, CheckpointUpfVpiDpiRtlMultiPartition) {
#ifdef SVPP_HAS_LP
  ScopedTempDir tmp("ckpt_upf_rtl");
  auto d = CompileString("upf_rtl.sv", UpfTestSv());
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  LpOptions lpo;
  lpo.upf_inline = UpfTestScript();
  lpo.corrupt_policy = LpCorruptPolicy::kX;

  std::string ref_out;
  LpSimState ref_final_st = LpSimState::kCorrupt;
  {
    auto lp_ref = lp::CreateLpEngine(lpo);
    ASSERT_NE(lp_ref, nullptr);
    Kernel k_ref(*d);
    k_ref.SetPowerIntentEngine(lp_ref.get());
    auto r = k_ref.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    ref_out = r->stdout_text;
    ref_final_st = lp_ref->QueryDomainSimstate("PD_CORE");
  }

  const auto ckpt = tmp.dir / "upf.ckpt";
  {
    auto lp_one = lp::CreateLpEngine(lpo);
    ASSERT_NE(lp_one, nullptr);
    Kernel k1(*d);
    k1.SetPowerIntentEngine(lp_one.get());
    ASSERT_TRUE(k1.RunUntil(30).has_value());
    EXPECT_EQ(lp_one->QueryDomainSimstate("PD_CORE"), LpSimState::kCorrupt);
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  auto meta = InspectCheckpoint(ckpt);
  ASSERT_TRUE(meta.has_value()) << meta.error().Format();
  EXPECT_TRUE(meta->has_upf_state);

  auto lp_two = lp::CreateLpEngine(lpo);
  ASSERT_NE(lp_two, nullptr);
  Kernel k2(*d);
  k2.SetPowerIntentEngine(lp_two.get());
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  EXPECT_EQ(lp_two->QueryDomainSimstate("PD_CORE"), LpSimState::kCorrupt);
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text, ref_out);
  EXPECT_NE(r2->stdout_text.find("state=a5"), std::string::npos);
  EXPECT_EQ(lp_two->QueryDomainSimstate("PD_CORE"), ref_final_st);
#else
  GTEST_SKIP() << "SVPP_HAS_LP is disabled";
#endif
}

TEST(SvppSeparateCompileCkptTest, CheckpointUpfVpiDpiUvmLongRegression) {
  ScopedTempDir tmp("ckpt_dpi_uvm");
  const std::string sv = R"(
module top;
  import "DPI-C" function int dpi_mix(input int a, input int b);
  logic clk = 0;
  int acc = 0;
  always #5 clk = ~clk;
  initial begin
    for (int i = 1; i <= 6; i++) begin
      @(posedge clk);
      acc = acc + dpi_mix(i, acc);
    end
    #2;
    $display("DPI_CKPT acc=%0d", acc);
    $finish;
  end
endmodule
)";
  auto d = CompileString("dpi_ckpt.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  auto install_builtin = [](dpi::DpiRuntime& rt) {
    rt.RegisterBuiltinHandler(
        "dpi_mix", [](std::string_view /*sc*/, std::vector<DpiArgVal>& args) -> Result<DpiArgVal> {
          const int64_t a = static_cast<int64_t>(args[0].bits.Resize(64, true).ToU64().value_or(0));
          const int64_t b = static_cast<int64_t>(args[1].bits.Resize(64, true).ToU64().value_or(0));
          return DpiArgVal{.bits =
                               Logic4::FromU64(32, static_cast<uint64_t>(a * 7 + (b & 15)), true)};
        });
  };

  std::string ref_out;
  {
    Kernel k_ref(*d);
    dpi::DpiRuntime dpi_ref;
    install_builtin(dpi_ref);
    dpi_ref.Attach(*d, k_ref);
    auto r = k_ref.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    ref_out = r->stdout_text;
  }

  const auto ckpt = tmp.dir / "dpi.ckpt";
  {
    Kernel k1(*d);
    dpi::DpiRuntime dpi1;
    install_builtin(dpi1);
    dpi1.Attach(*d, k1);
    ASSERT_TRUE(k1.RunUntil(26).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  auto meta = InspectCheckpoint(ckpt);
  ASSERT_TRUE(meta.has_value());
  EXPECT_TRUE(meta->has_dpi_meta);

  Kernel k2(*d);
  dpi::DpiRuntime dpi2;
  install_builtin(dpi2);
  dpi2.Attach(*d, k2);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text, ref_out);
}

TEST(SvppSeparateCompileCkptTest, CheckpointUpfVpiDpiPostBootFanout) {
  ScopedTempDir tmp("ckpt_upf_vpi_dpi");
  const std::string sv = R"(
module top;
  import "DPI-C" function int dpi_step(input int x);
  logic clk = 0;
  logic [7:0] cnt = 0;
  int total = 0;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 8'd1;
  initial begin
    repeat (6) begin
      @(posedge clk);
      total = total + dpi_step(int'(cnt));
    end
    #2;
    $display("VPI_DPI_CKPT cnt=%0d total=%0d", cnt, total);
    $finish;
  end
endmodule
)";
  auto d = CompileString("vpi_dpi.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  auto install_dpi = [](dpi::DpiRuntime& rt) {
    rt.RegisterBuiltinHandler(
        "dpi_step", [](std::string_view /*sc*/, std::vector<DpiArgVal>& args) -> Result<DpiArgVal> {
          const int64_t x = static_cast<int64_t>(args[0].bits.Resize(64, true).ToU64().value_or(0));
          return DpiArgVal{.bits = Logic4::FromU64(32, static_cast<uint64_t>(x * 3 + 1), true)};
        });
  };

  std::string ref_out;
  {
    Kernel k_ref(*d);
    dpi::DpiRuntime dpi_ref;
    install_dpi(dpi_ref);
    dpi_ref.Attach(*d, k_ref);
    vpi::VpiSession vpi_ref(*d, k_ref);
    auto r = vpi_ref.Run();
    ASSERT_TRUE(r.has_value());
    ref_out = r->stdout_text;
  }

  const auto ckpt = tmp.dir / "vpi_dpi.ckpt";
  {
    Kernel k1(*d);
    dpi::DpiRuntime dpi1;
    install_dpi(dpi1);
    dpi1.Attach(*d, k1);
    vpi::VpiSession vpi_sess1(*d, k1);
    ASSERT_TRUE(k1.RunUntil(26).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  auto meta = InspectCheckpoint(ckpt);
  ASSERT_TRUE(meta.has_value());
  EXPECT_TRUE(meta->has_dpi_meta);
  EXPECT_TRUE(meta->has_vpi_meta);

  Kernel k2(*d);
  dpi::DpiRuntime dpi2;
  install_dpi(dpi2);
  dpi2.Attach(*d, k2);
  vpi::VpiSession vpi_sess2(*d, k2);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = vpi_sess2.Run();
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->stdout_text, ref_out);
}

TEST(SvppSeparateCompileCkptTest, CheckpointUpfVpiDpiIncrementalTbRebuild) {
  ScopedTempDir tmp("ckpt_vpi_incr");
  const auto lib_dir = tmp.dir / "libs";
  const auto snap_path = tmp.dir / "vpi_incr.svppsnap";
  const auto ckpt = tmp.dir / "vpi_incr.ckpt";

  const std::string sv = R"(
module top;
  logic clk = 0;
  logic [7:0] val = 8'd1;
  always #5 clk = ~clk;
  always_ff @(posedge clk) val <= val + 8'd2;
  initial begin
    repeat (6) @(posedge clk);
    #1;
    $display("VPI_INCR val=%0d", val);
    $finish;
  end
endmodule
)";
  ASSERT_TRUE(
      AnalyzeBuffersToLibrary({{"top.sv", sv}}, {.work_library = "tb_lib", .lib_root_dir = lib_dir})
          .has_value());
  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib"};
  eopts.top_module = "top";
  eopts.snapshot_out = snap_path;
  ASSERT_TRUE(ElaborateFromLibraries(eopts).has_value());

  auto snap1 = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(snap1.has_value());
  Kernel k1(snap1->design);
  vpi::VpiSession vpi_sess1(snap1->design, k1);
  ASSERT_TRUE(k1.RunUntil(26).has_value());
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());

  auto meta = InspectCheckpoint(ckpt);
  ASSERT_TRUE(meta.has_value());
  EXPECT_TRUE(meta->has_vpi_meta);

  auto snap2 = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(snap2.has_value());
  Kernel k2(snap2->design);
  vpi::VpiSession vpi_sess2(snap2->design, k2);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value());
  EXPECT_EQ(r2->stdout_text, "VPI_INCR val=13\n");
}

TEST(SvppSeparateCompileCkptTest, CheckpointRejectsOversizedPayloadAndCorruptChecksum) {
  ScopedTempDir tmp("ckpt_bounds_neg");
  const auto oversized_ckpt = tmp.dir / "oversized_payload.ckpt";

  auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
    for (uint32_t i = 0; i < 4u; ++i) {
      b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };
  auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i) {
      b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  };

  constexpr std::array<uint8_t, 16> kMagic = {
      'S', 'V', 'P', 'P', '_', 'C', 'K', 'P', 'T', '_', 'V', '1', 0, 0, 0, 0,
  };
  const std::string json_hdr = R"({"schema":"svpp.checkpoint/1","version":6})";
  std::vector<uint8_t> raw(kMagic.begin(), kMagic.end());
  push_u32(raw, 6u);
  push_u32(raw, static_cast<uint32_t>(json_hdr.size()));
  raw.insert(raw.end(), json_hdr.begin(), json_hdr.end());
  // Claim a payload larger than the 4 GiB cap while keeping the file tiny and checksum-valid.
  push_u64(raw, (4ULL * 1024ULL * 1024ULL * 1024ULL) + 1ULL);
  const uint64_t checksum = base::Fnv1a64(std::span<const uint8_t>(raw));
  push_u64(raw, checksum);

  {
    std::ofstream ofs(oversized_ckpt, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    ASSERT_TRUE(ofs.good());
  }

  auto res = InspectCheckpoint(oversized_ckpt);
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, ErrorCode::kIo);

  // Flip a byte to verify checksum integrity check remains active.
  raw[20] ^= 0xFFu;
  const auto corrupt_ckpt = tmp.dir / "corrupt_checksum.ckpt";
  {
    std::ofstream ofs(corrupt_ckpt, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    ASSERT_TRUE(ofs.good());
  }
  auto corrupt_res = InspectCheckpoint(corrupt_ckpt);
  ASSERT_FALSE(corrupt_res.has_value());
  EXPECT_EQ(corrupt_res.error().code, ErrorCode::kIo);
}

}  // namespace
