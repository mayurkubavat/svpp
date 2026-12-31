// =============================================================================
// svpp_parallel_gc_scale_test.cpp — Deterministic N-Worker Parallelism &
// Automatic HVL Heap Garbage Collection Verification (12 Scenarios)
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/fst.hpp"

namespace {

using namespace svpp;
using namespace svpp::frontend;
using namespace svpp::sim;

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(const std::string& tag) {
    dir = std::filesystem::temp_directory_path() / ("svpp_scale_pargc_" + tag);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

std::string ReadBytes(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  EXPECT_TRUE(in.is_open()) << p.string();
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void ExpectStateBuffersBitIdentical(const ir::SimDesign& design, const StateBuffer& a,
                                    const StateBuffer& b) {
  ASSERT_EQ(a.SignalCount(), b.SignalCount());
  for (size_t i = 0; i < a.SignalCount(); ++i) {
    const SignalId sid(static_cast<uint32_t>(i));
    EXPECT_EQ(a.ReadEffective(sid).value(), b.ReadEffective(sid).value())
        << "signal mismatch on " << design.signals[i].full_path;
  }
  ASSERT_EQ(a.ArrayCount(), b.ArrayCount());
  for (size_t ai = 0; ai < a.ArrayCount(); ++ai) {
    const ArrayId aid(static_cast<uint32_t>(ai));
    for (uint32_t e = 0; e < design.arrays[ai].total_elems; ++e) {
      EXPECT_EQ(a.ReadArrayElem(aid, e).value(), b.ReadArrayElem(aid, e).value())
          << "array mismatch on " << design.arrays[ai].full_path << "[" << e << "]";
    }
  }
}

// High-cost 64-lane multi-partition RTL designed to exceed the parallel cost cutoff (`>= 1024`)
// for both combinational waves and `always_ff` NBA waves, exercising signed/unsigned resizing,
// multi-level combinational fanout, and unpacked arrays across 1, 2, 4, and 8 workers.
std::string WideParallelRtlSv(int cycles = 12, bool with_rng_and_strobe = false) {
  std::string sv = R"(
module compute_lane #(parameter int ID = 0) (
  input  logic               clk,
  input  logic               rst_n,
  input  logic               en,
  input  logic signed [15:0] seed_in,
  output logic        [31:0] acc_out
);
  logic signed [15:0] s0, s1;
  logic        [31:0] mix_c;
  logic        [31:0] pipe_r;

  always_comb begin
    s0 = seed_in + 16'(ID * 7 + 3);
    s1 = (s0 ^ 16'sh1357) + (s0 >>> 2);
    mix_c = {16'(s1), 16'(s0)} ^ (pipe_r >> 1) ^ 32'(ID * 2654435761);
    mix_c = mix_c + ((mix_c << 3) ^ (mix_c >> 5));
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      pipe_r <= 32'(ID + 1);
      acc_out <= 32'd0;
    end else if (en) begin
      pipe_r <= mix_c;
      acc_out <= acc_out + mix_c;
    end
  end
endmodule

module top;
  logic clk = 0;
  logic rst_n = 0;
  logic en = 1;
  logic signed [15:0] seed_in = -16'sd19;
  logic [31:0] lane_out [0:63];
  logic [31:0] total_xor;

  genvar g;
  generate
    for (g = 0; g < 64; g = g + 1) begin : gen_lane
      compute_lane #(g) u_lane(
        .clk(clk), .rst_n(rst_n), .en(en), .seed_in(seed_in), .acc_out(lane_out[g])
      );
    end
  endgenerate

  always_comb begin
    logic [31:0] acc;
    acc = 32'd0;
    for (int i = 0; i < 64; i++) begin
      acc = acc ^ lane_out[i];
    end
    total_xor = acc;
  end

  always #5 clk = ~clk;

  initial begin
    #12 rst_n = 1;
    for (int c = 0; c < )";
  sv += std::to_string(cycles);
  sv += R"(; c++) begin
      @(posedge clk);
      seed_in <= seed_in + 16'sd11;)";
  if (with_rng_and_strobe) {
    sv += R"(
      $display("DISP c=%0d rng=%0h xor=%0h", c, $urandom(), total_xor);
      $strobe("STRB c=%0d xor=%0h l0=%0h l63=%0h", c, total_xor, lane_out[0], lane_out[63]);)";
  }
  sv += R"(
    end
    #2;
    $display("PAR_FINAL xor=%0h l0=%0h l31=%0h l63=%0h",
             total_xor, lane_out[0], lane_out[31], lane_out[63]);
    $finish;
  end
endmodule
)";
  return sv;
}

struct ParallelRunOutput {
  RunResult res;
  StateBuffer state;
  uint64_t next_prng = 0;
  std::string vcd_bytes;
  std::string fst_bytes;
};

ParallelRunOutput RunWithThreads(const ir::SimDesign& design, BackendKind backend, uint32_t threads,
                                 uint64_t seed, const std::filesystem::path* vcd_path = nullptr,
                                 const std::filesystem::path* fst_path = nullptr) {
  RunOptions ro;
  ro.backend = backend;
  ro.threads = threads;
  ro.prng_seed = seed;
  if (vcd_path != nullptr) {
    ro.vcd_path = *vcd_path;
  }
  Kernel k(design, ro);

  wavedb::FstWriter fst_writer;
  std::unique_ptr<wavedb::FstRecorder> fst_rec;
  if (fst_path != nullptr) {
    wavedb::FstDumpFilter filter;
    filter.timescale_exp = static_cast<int8_t>(design.timescale.precision_exp);
    EXPECT_TRUE(fst_writer.Open(*fst_path, design, filter).has_value());
    fst_rec = std::make_unique<wavedb::FstRecorder>(fst_writer, design);
    fst_rec->CaptureInitial(k.State());
    k.SetPhaseHook(fst_rec.get());
  }

  auto r = k.Run();
  EXPECT_TRUE(r.has_value()) << r.error().Format();
  if (fst_path != nullptr) {
    EXPECT_TRUE(fst_writer.Close().has_value());
  }

  ParallelRunOutput out;
  if (r.has_value()) {
    out.res = std::move(*r);
  }
  out.state = k.State();
  out.next_prng = k.NextPrng();
  if (vcd_path != nullptr) {
    out.vcd_bytes = ReadBytes(*vcd_path);
  }
  if (fst_path != nullptr) {
    out.fst_bytes = ReadBytes(*fst_path);
  }
  return out;
}

// =============================================================================
// ROW 6: parallel_delta_nba_det (4 workloads)
// =============================================================================

TEST(SvppParallelGcScaleTest, ParallelDeltaNbaDetRtlMultiPartition) {
  auto d = CompileString("wide_rtl.sv", WideParallelRtlSv(10, false));
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  const auto scalar = RunWithThreads(*d, BackendKind::kCpuScalar, 1u, 0xA1B2C3D4ULL);
  EXPECT_NE(scalar.res.stdout_text.find("PAR_FINAL xor="), std::string::npos);

  for (uint32_t workers : {2u, 4u, 8u}) {
    const auto par = RunWithThreads(*d, BackendKind::kCpuParallel, workers, 0xA1B2C3D4ULL);
    EXPECT_EQ(par.res.stdout_text, scalar.res.stdout_text) << "workers=" << workers;
    EXPECT_EQ(par.res.end_time, scalar.res.end_time) << "workers=" << workers;
    EXPECT_EQ(par.res.delta_count, scalar.res.delta_count) << "workers=" << workers;
    EXPECT_EQ(par.next_prng, scalar.next_prng) << "workers=" << workers;
    ExpectStateBuffersBitIdentical(*d, par.state, scalar.state);
  }
}

TEST(SvppParallelGcScaleTest, ParallelDeltaNbaDetUvmLongRegression) {
  const std::string sv = R"(
class StimulusTxn;
  int id;
  int val;
  function new(int i = 0, int v = 0);
    id = i;
    val = v;
  endfunction
endclass

module worker_slice #(parameter int ID = 0) (
  input  logic        clk,
  input  logic [15:0] din,
  output logic [15:0] dout
);
  logic [15:0] comb_v;
  always_comb begin
    comb_v = (din ^ 16'(ID * 13 + 5)) + (din >> 1) + (din << 2);
  end
  always_ff @(posedge clk) begin
    dout <= dout ^ comb_v;
  end
endmodule

module top;
  logic clk = 0;
  logic [15:0] din = 16'h0011;
  logic [15:0] outs [0:47];
  logic [15:0] fold;
  genvar g;
  generate
    for (g = 0; g < 48; g = g + 1) begin : u_sl
      worker_slice #(g) sl(.clk(clk), .din(din), .dout(outs[g]));
    end
  endgenerate
  always_comb begin
    logic [15:0] f;
    f = 16'd0;
    for (int i = 0; i < 48; i++) f = f ^ outs[i];
    fold = f;
  end
  always #5 clk = ~clk;
  initial begin
    int sum;
    StimulusTxn tx;
    sum = 0;
    for (int k = 0; k < 20; k++) begin
      tx = new(k, int'($urandom() & 16'hFFFF));
      @(posedge clk);
      din <= 16'(tx.val);
      sum = sum + int'(fold);
    end
    #2;
    $display("UVM_PAR sum=%0d fold=%0h", sum, fold);
    $finish;
  end
endmodule
)";
  auto d = CompileString("uvm_par.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  const auto scalar = RunWithThreads(*d, BackendKind::kCpuScalar, 1u, 0x99887766ULL);
  for (uint32_t workers : {2u, 4u, 8u}) {
    const auto par = RunWithThreads(*d, BackendKind::kCpuParallel, workers, 0x99887766ULL);
    EXPECT_EQ(par.res.stdout_text, scalar.res.stdout_text) << "workers=" << workers;
    EXPECT_EQ(par.res.delta_count, scalar.res.delta_count) << "workers=" << workers;
    ExpectStateBuffersBitIdentical(*d, par.state, scalar.state);
  }
}

TEST(SvppParallelGcScaleTest, ParallelDeltaNbaDetPostBootFanout) {
  ScopedTempDir tmp("par_boot");
  auto d = CompileString("par_boot.sv", WideParallelRtlSv(10, false));
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  // Boot once on 1 thread -> save checkpoint -> restore and run post-boot on 1, 2, 4, 8 workers!
  const auto ckpt = tmp.dir / "boot.ckpt";
  {
    RunOptions ro;
    ro.backend = BackendKind::kCpuScalar;
    ro.threads = 1u;
    ro.prng_seed = 0x1234ULL;
    Kernel k_boot(*d, ro);
    ASSERT_TRUE(k_boot.RunUntil(45).has_value());
    ASSERT_TRUE(k_boot.SaveCheckpoint(ckpt).has_value());
  }

  std::string scalar_out;
  StateBuffer scalar_state;
  {
    RunOptions ro;
    ro.backend = BackendKind::kCpuScalar;
    ro.threads = 1u;
    Kernel k1(*d, ro);
    ASSERT_TRUE(k1.LoadCheckpoint(ckpt).has_value());
    auto r1 = k1.Run();
    ASSERT_TRUE(r1.has_value());
    scalar_out = r1->stdout_text;
    scalar_state = k1.State();
  }

  for (uint32_t workers : {2u, 4u, 8u}) {
    RunOptions ro;
    ro.backend = BackendKind::kCpuParallel;
    ro.threads = workers;
    Kernel kp(*d, ro);
    ASSERT_TRUE(kp.LoadCheckpoint(ckpt).has_value());
    auto rp = kp.Run();
    ASSERT_TRUE(rp.has_value());
    EXPECT_EQ(rp->stdout_text, scalar_out) << "workers=" << workers;
    ExpectStateBuffersBitIdentical(*d, kp.State(), scalar_state);
  }
}

TEST(SvppParallelGcScaleTest, ParallelDeltaNbaDetIncrementalTbRebuild) {
  ScopedTempDir tmp("par_incr");
  const auto lib_dir = tmp.dir / "libs";
  const auto snap_path = tmp.dir / "par.svppsnap";
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"wide.sv", WideParallelRtlSv(8, false)}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"rtl_lib"};
  eopts.top_module = "top";
  eopts.snapshot_out = snap_path;
  ASSERT_TRUE(ElaborateFromLibraries(eopts).has_value());

  auto loaded = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(loaded.has_value());
  const auto scalar = RunWithThreads(loaded->design, BackendKind::kCpuScalar, 1u, 0x4242ULL);
  for (uint32_t workers : {2u, 4u, 8u}) {
    const auto par = RunWithThreads(loaded->design, BackendKind::kCpuParallel, workers, 0x4242ULL);
    EXPECT_EQ(par.res.stdout_text, scalar.res.stdout_text) << "workers=" << workers;
    EXPECT_EQ(par.res.delta_count, scalar.res.delta_count) << "workers=" << workers;
    ExpectStateBuffersBitIdentical(loaded->design, par.state, scalar.state);
  }
}

// =============================================================================
// ROW 7: parallel_rng_log_wave_det (4 workloads)
// =============================================================================

TEST(SvppParallelGcScaleTest, ParallelRngLogWaveDetRtlMultiPartition) {
  ScopedTempDir tmp("par_wave_rtl");
  auto d = CompileString("wide_wave.sv", WideParallelRtlSv(8, true));
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  const auto s_vcd = tmp.dir / "scalar.vcd";
  const auto s_fst = tmp.dir / "scalar.fst";
  const auto scalar =
      RunWithThreads(*d, BackendKind::kCpuScalar, 1u, 0x51525354ULL, &s_vcd, &s_fst);
  ASSERT_FALSE(scalar.vcd_bytes.empty());
  ASSERT_FALSE(scalar.fst_bytes.empty());

  for (uint32_t workers : {2u, 4u, 8u}) {
    const auto p_vcd = tmp.dir / ("par_" + std::to_string(workers) + ".vcd");
    const auto p_fst = tmp.dir / ("par_" + std::to_string(workers) + ".fst");
    const auto par =
        RunWithThreads(*d, BackendKind::kCpuParallel, workers, 0x51525354ULL, &p_vcd, &p_fst);
    EXPECT_EQ(par.res.stdout_text, scalar.res.stdout_text) << "workers=" << workers;
    EXPECT_EQ(par.next_prng, scalar.next_prng) << "workers=" << workers;
    EXPECT_EQ(par.vcd_bytes, scalar.vcd_bytes) << "VCD mismatch for workers=" << workers;
    EXPECT_EQ(par.fst_bytes, scalar.fst_bytes) << "FST mismatch for workers=" << workers;
  }
}

TEST(SvppParallelGcScaleTest, ParallelRngLogWaveDetUvmLongRegression) {
  ScopedTempDir tmp("par_wave_uvm");
  const std::string sv = R"(
class AgentObj;
  int id;
  function new(int i = 0);
    id = i;
  endfunction
endclass

module top;
  logic clk = 0;
  logic [15:0] bus = 0;
  always #5 clk = ~clk;
  initial begin
    AgentObj a;
    a = new(1);
    a.srandom(2026);
    for (int k = 0; k < 10; k++) begin
      @(posedge clk);
      bus <= 16'($urandom() & 16'hFFFF);
      $display("UVM_LOG k=%0d bus=%0h rs=%s", k, bus, a.get_randstate());
      $strobe("UVM_STRB k=%0d bus=%0h", k, bus);
    end
    $finish;
  end
endmodule
)";
  auto d = CompileString("uvm_wave.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  const auto s_vcd = tmp.dir / "uvm_s.vcd";
  const auto s_fst = tmp.dir / "uvm_s.fst";
  const auto p_vcd = tmp.dir / "uvm_p.vcd";
  const auto p_fst = tmp.dir / "uvm_p.fst";
  const auto scalar = RunWithThreads(*d, BackendKind::kCpuScalar, 1u, 0xCAFEULL, &s_vcd, &s_fst);
  const auto par = RunWithThreads(*d, BackendKind::kCpuParallel, 4u, 0xCAFEULL, &p_vcd, &p_fst);

  EXPECT_EQ(par.res.stdout_text, scalar.res.stdout_text);
  EXPECT_EQ(par.next_prng, scalar.next_prng);
  EXPECT_EQ(par.vcd_bytes, scalar.vcd_bytes);
  EXPECT_EQ(par.fst_bytes, scalar.fst_bytes);
}

TEST(SvppParallelGcScaleTest, ParallelRngLogWaveDetPostBootFanout) {
  ScopedTempDir tmp("par_wave_boot");
  auto d = CompileString("boot_wave.sv", WideParallelRtlSv(8, true));
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  const auto ckpt = tmp.dir / "boot_wave.ckpt";
  {
    RunOptions ro;
    ro.prng_seed = 0x8888ULL;
    Kernel kb(*d, ro);
    ASSERT_TRUE(kb.RunUntil(35).has_value());
    ASSERT_TRUE(kb.SaveCheckpoint(ckpt).has_value());
  }

  const auto s_vcd = tmp.dir / "post_s.vcd";
  const auto p_vcd = tmp.dir / "post_p.vcd";
  std::string s_out;
  std::string p_out;
  {
    RunOptions ro;
    ro.backend = BackendKind::kCpuScalar;
    ro.threads = 1u;
    ro.vcd_path = s_vcd;
    Kernel ks(*d, ro);
    ASSERT_TRUE(ks.LoadCheckpoint(ckpt).has_value());
    auto r = ks.Run();
    ASSERT_TRUE(r.has_value());
    s_out = r->stdout_text;
  }
  {
    RunOptions ro;
    ro.backend = BackendKind::kCpuParallel;
    ro.threads = 4u;
    ro.vcd_path = p_vcd;
    Kernel kp(*d, ro);
    ASSERT_TRUE(kp.LoadCheckpoint(ckpt).has_value());
    auto r = kp.Run();
    ASSERT_TRUE(r.has_value());
    p_out = r->stdout_text;
  }
  EXPECT_EQ(p_out, s_out);
  EXPECT_EQ(ReadBytes(p_vcd), ReadBytes(s_vcd));
}

TEST(SvppParallelGcScaleTest, ParallelRngLogWaveDetIncrementalTbRebuild) {
  ScopedTempDir tmp("par_wave_incr");
  const auto lib_dir = tmp.dir / "libs";
  const auto snap_path = tmp.dir / "wave_incr.svppsnap";
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"wide_w.sv", WideParallelRtlSv(6, true)}},
                                      {.work_library = "rtl_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"rtl_lib"};
  eopts.top_module = "top";
  eopts.snapshot_out = snap_path;
  ASSERT_TRUE(ElaborateFromLibraries(eopts).has_value());

  auto loaded = LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(loaded.has_value());
  const auto s_vcd = tmp.dir / "incr_s.vcd";
  const auto s_fst = tmp.dir / "incr_s.fst";
  const auto p_vcd = tmp.dir / "incr_p.vcd";
  const auto p_fst = tmp.dir / "incr_p.fst";
  const auto scalar =
      RunWithThreads(loaded->design, BackendKind::kCpuScalar, 1u, 0x3344ULL, &s_vcd, &s_fst);
  const auto par =
      RunWithThreads(loaded->design, BackendKind::kCpuParallel, 4u, 0x3344ULL, &p_vcd, &p_fst);

  EXPECT_EQ(par.res.stdout_text, scalar.res.stdout_text);
  EXPECT_EQ(par.next_prng, scalar.next_prng);
  EXPECT_EQ(par.vcd_bytes, scalar.vcd_bytes);
  EXPECT_EQ(par.fst_bytes, scalar.fst_bytes);
}

// =============================================================================
// ROW 8: hvl_gc_bounded_rss (4 workloads)
// =============================================================================

TEST(SvppParallelGcScaleTest, HvlGcBoundedRssRtlMultiPartition) {
  const std::string sv = R"(
class FrameObj;
  int seq;
  int payload[];
  string label;
  function new(int s = 0);
    seq = s;
    payload = new[4];
    payload[0] = s;
    payload[3] = s ^ 32'h5A5A;
    label = $sformatf("frame_%0d", s);
  endfunction
endclass

module top;
  logic [31:0] checksum = 0;
  initial begin
    int total;
    FrameObj f;
    total = 0;
    for (int i = 0; i < 4000; i++) begin
      f = new(i);
      total = total ^ f.payload[0] ^ f.payload[3];
    end
    checksum = total;
    $display("GC_RTL total=%0h", total);
    $finish;
  end
endmodule
)";
  auto d = CompileString("gc_rtl.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  RunOptions ro;
  ro.enable_hvl_gc = true;
  ro.hvl_gc_threshold = 256u;
  Kernel k(*d, ro);
  auto r = k.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_NE(r->stdout_text.find("GC_RTL total="), std::string::npos);

  const HvlGcStats stats = k.GcStats();
  EXPECT_GT(stats.collections, 0u);
  EXPECT_EQ(stats.total_allocated_objects, 4000u);
  EXPECT_GE(stats.reclaimed_objects, 3500u);
  EXPECT_LT(stats.peak_live_objects, 400u);
  EXPECT_LT(k.Heap().ObjectSlotCapacity(), 400u);
}

TEST(SvppParallelGcScaleTest, HvlGcBoundedRssUvmLongRegression) {
  // Exercises cyclic object graphs (both reachable & unreachable!), DAGs, class static DBs,
  // queues, associative arrays, and 5,000+ ephemeral UVM transactions!
  const std::string sv = R"(
class Node;
  int id;
  Node next;
  function new(int i = 0);
    id = i;
    next = null;
  endfunction
endclass

class StaticDb;
  static Node persistent_cycle;
  static int kept_map[string];
endclass

class UvmItem;
  int seq;
  int data;
  function new(int s = 0, int d = 0);
    seq = s;
    data = d;
  endfunction
endclass

module top;
  Node dag_root;
  initial begin
    Node ca, cb, ga, gb;
    UvmItem it;
    int acc;
    // 1. Reachable 2-node cycle stored in static class field (MUST survive every GC!).
    ca = new(101);
    cb = new(202);
    ca.next = cb;
    cb.next = ca;
    StaticDb::persistent_cycle = ca;
    StaticDb::kept_map["golden"] = 999;

    // 2. Reachable DAG root in module variable (MUST survive every GC!).
    dag_root = new(303);
    dag_root.next = new(404);

    // 3. Allocate 5,000 ephemeral items + unreachable 2-node cycles (MUST be reclaimed!).
    acc = 0;
    for (int i = 0; i < 5000; i++) begin
      it = new(i, i * 3 + 1);
      acc = acc + (it.data & 255);
      if ((i % 20) == 0) begin
        ga = new(i);
        gb = new(i + 1);
        ga.next = gb;
        gb.next = ga;
        ga = null;
        gb = null;
      end
    end

    // Verify all reachable cyclic/DAG/static objects survived intact!
    $display("GC_UVM acc=%0d cyc=%0d,%0d dag=%0d,%0d map=%0d",
             acc,
             StaticDb::persistent_cycle.id,
             StaticDb::persistent_cycle.next.next.id,
             dag_root.id,
             dag_root.next.id,
             StaticDb::kept_map["golden"]);
    $finish;
  end
endmodule
)";
  auto d = CompileString("gc_uvm.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  RunOptions ro;
  ro.enable_hvl_gc = true;
  ro.hvl_gc_threshold = 256u;
  Kernel k(*d, ro);
  auto r = k.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();

  EXPECT_NE(r->stdout_text.find("cyc=101,101 dag=303,404 map=999"), std::string::npos);

  const HvlGcStats stats = k.GcStats();
  EXPECT_GT(stats.collections, 0u);
  EXPECT_GE(stats.total_allocated_objects, 5500u);
  EXPECT_GE(stats.reclaimed_objects, 5000u);
  EXPECT_LT(stats.peak_live_objects, 400u);
  EXPECT_LT(k.Heap().ObjectSlotCapacity(), 400u);
}

TEST(SvppParallelGcScaleTest, HvlGcBoundedRssPostBootFanout) {
  ScopedTempDir tmp("gc_boot");
  const std::string sv = R"(
class BootCfg;
  int magic;
  string profile;
  function new(int m = 0, string p = "");
    magic = m;
    profile = p;
  endfunction
endclass

class ScratchTx;
  int v;
  function new(int x = 0);
    v = x;
  endfunction
endclass

module top;
  BootCfg cfg;
  initial begin
    int sum;
    ScratchTx s;
    cfg = new(32'h1234, "soc_boot");
    // Ephemeral boot scratch allocations.
    for (int i = 0; i < 1500; i++) begin
      s = new(i);
    end
    s = null;
    #10;
    // Post-boot transaction storm.
    sum = 0;
    for (int i = 0; i < 3000; i++) begin
      s = new(i);
      sum = sum + (s.v & 7);
    end
    $display("GC_BOOT magic=%0h prof=%s sum=%0d", cfg.magic, cfg.profile, sum);
    $finish;
  end
endmodule
)";
  auto d = CompileString("gc_boot.sv", sv);
  ASSERT_TRUE(d.has_value()) << d.error().Format();

  const auto ckpt = tmp.dir / "gc_boot.ckpt";
  {
    RunOptions ro;
    ro.enable_hvl_gc = true;
    ro.hvl_gc_threshold = 200u;
    Kernel k1(*d, ro);
    ASSERT_TRUE(k1.RunUntil(5).has_value());
    (void)k1.CollectGarbage();
    EXPECT_LT(k1.Heap().ObjectCount(), 10u);
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  RunOptions ro2;
  ro2.enable_hvl_gc = true;
  ro2.hvl_gc_threshold = 200u;
  Kernel k2(*d, ro2);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_NE(r2->stdout_text.find("GC_BOOT magic=1234 prof=soc_boot"), std::string::npos);
  EXPECT_GE(k2.GcStats().reclaimed_objects, 2500u);
  EXPECT_LT(k2.GcStats().peak_live_objects, 300u);
}

TEST(SvppParallelGcScaleTest, HvlGcBoundedRssIncrementalTbRebuild) {
  ScopedTempDir tmp("gc_incr");
  const auto lib_dir = tmp.dir / "libs";
  const std::string sv = R"(
class TempPkt;
  int payload[];
  function new(int n = 0);
    payload = new[8];
    payload[0] = n;
    payload[7] = n + 1;
  endfunction
endclass

module top;
  initial begin
    int sum;
    TempPkt p;
    sum = 0;
    for (int i = 0; i < 3000; i++) begin
      p = new(i);
      sum = sum + (p.payload[0] & 3);
    end
    $display("GC_INCR sum=%0d", sum);
    $finish;
  end
endmodule
)";
  ASSERT_TRUE(AnalyzeBuffersToLibrary({{"gc_tb.sv", sv}},
                                      {.work_library = "tb_lib", .lib_root_dir = lib_dir})
                  .has_value());
  ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = lib_dir;
  eopts.library_search_order = {"tb_lib"};
  eopts.top_module = "top";
  auto snap = ElaborateFromLibraries(eopts);
  ASSERT_TRUE(snap.has_value()) << snap.error().Format();

  // Tight 256 KiB heap cap: 3,000 TempPkt objects (~1.5+ MiB total) WOULD OOM without automatic GC!
  RunOptions ro;
  ro.enable_hvl_gc = true;
  ro.hvl_gc_threshold = 128u;
  ro.max_mem_bytes_override = 256ULL * 1024ULL;
  Kernel k(snap->design, ro);
  auto r = k.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_EQ(r->stdout_text, "GC_INCR sum=4500\n");
  EXPECT_GE(k.GcStats().reclaimed_objects, 2700u);
  EXPECT_LT(k.GcStats().peak_estimated_bytes, 256ULL * 1024ULL);
}

TEST(SvppParallelGcScaleTest, HvlGcPreservesEmbeddedHandlesAcrossStructsArraysAndContainers) {
  ScopedTempDir tmp("gc_s16_embedded");
  const std::string sv = R"(
package gc_s16_pkg;
  class Box;
    int id;
    string note;
    function new(int i = 0, string n = "");
      id = i;
      note = n;
    endfunction
  endclass

  typedef struct {
    int id;
    string name;
    Box box;
  } item_t;

  typedef struct {
    int code;
    string s;
    Box obj;
  } inner_t;

  typedef struct {
    int hdr;
    inner_t inner;
    string tags[2];
  } outer_t;

  item_t pkg_g;
endpackage

class GarbageObj;
  int seq;
  string payload;
  function new(int s = 0);
    seq = s;
    payload = $sformatf("tmp_%0d", s);
  endfunction
endclass

module top;
  import gc_s16_pkg::*;

  item_t mod_sarr [0:2];
  item_t q[$];
  item_t q_sl[$];
  item_t q_fd[$];
  item_t da[];
  outer_t nested_sig;
  outer_t mod_nested_sarr [0:1];

  initial begin
    static item_t blk_st;
    automatic item_t e0;
    automatic item_t e1;
    automatic item_t e2;
    automatic item_t q_tmp[$];
    automatic item_t pkg_rd;
    automatic inner_t nba_sig_in;
    automatic inner_t nba_arr_in;
    automatic Box b = null;
    automatic GarbageObj g = null;
    automatic string tmp_s = "";
    automatic int acc = 0;

    // (a) Package-global unpacked struct (sole GC root after e0/b are cleared)
    b = new(101, $sformatf("pkg_box_%0d", 101));
    e0.id = 11;
    e0.name = $sformatf("pkg_str_%0d", 11);
    e0.box = b;
    b = null;
    pkg_g = e0;
    e0.name = "";
    e0.box = null;

    // (b) Module-level SimArray of unpacked structs
    mod_sarr[0].id = 20;
    mod_sarr[0].name = $sformatf("sarr_0_%0d", 20);
    b = new(200, $sformatf("sarr_box_%0d", 200));
    mod_sarr[0].box = b;
    mod_sarr[1].id = 21;
    mod_sarr[1].name = $sformatf("sarr_1_%0d", 21);
    b = new(201, $sformatf("sarr_box_%0d", 201));
    mod_sarr[1].box = b;
    mod_sarr[2].id = 22;
    mod_sarr[2].name = $sformatf("sarr_2_%0d", 22);
    b = new(202, $sformatf("sarr_box_%0d", 202));
    mod_sarr[2].box = b;
    b = null;

    // (c1) Queue via CollectionLitIrExpr (sole GC root)
    e0.id = 30;
    e0.name = $sformatf("q_e0_%0d", 30);
    b = new(300, $sformatf("q_box_%0d", 300));
    e0.box = b;
    e1.id = 31;
    e1.name = $sformatf("q_e1_%0d", 31);
    b = new(301, $sformatf("q_box_%0d", 301));
    e1.box = b;
    b = null;
    q = '{e0, e1};

    // (c2) Queue slice q[a:b] (source q_tmp cleared so q_sl is sole GC root)
    e0.id = 40;
    e0.name = $sformatf("sl_e0_%0d", 40);
    b = new(400, $sformatf("sl_box_%0d", 400));
    e0.box = b;
    e1.id = 41;
    e1.name = $sformatf("sl_e1_%0d", 41);
    b = new(401, $sformatf("sl_box_%0d", 401));
    e1.box = b;
    e2.id = 42;
    e2.name = $sformatf("sl_e2_%0d", 42);
    b = new(402, $sformatf("sl_box_%0d", 402));
    e2.box = b;
    b = null;
    q_tmp = '{e0, e1, e2};
    q_sl = q_tmp[1:2];
    q_tmp = '{};

    // (c3) Queue locator q.find(...) (source q_tmp cleared so q_fd is sole GC root)
    e0.id = 50;
    e0.name = $sformatf("fd_e0_%0d", 50);
    b = new(500, $sformatf("fd_box_%0d", 500));
    e0.box = b;
    e1.id = 51;
    e1.name = $sformatf("fd_e1_%0d", 51);
    b = new(501, $sformatf("fd_box_%0d", 501));
    e1.box = b;
    e2.id = 52;
    e2.name = $sformatf("fd_e2_%0d", 52);
    b = new(502, $sformatf("fd_box_%0d", 502));
    e2.box = b;
    b = null;
    q_tmp = '{e0, e1, e2};
    q_fd = q_tmp.find(x) with (x.id >= 51);
    q_tmp = '{};

    // (c4) Dynamic array via new[n] (sole GC root)
    e0.id = 60;
    e0.name = $sformatf("da_e0_%0d", 60);
    b = new(600, $sformatf("da_box_%0d", 600));
    e0.box = b;
    e1.id = 61;
    e1.name = $sformatf("da_e1_%0d", 61);
    b = new(601, $sformatf("da_box_%0d", 601));
    e1.box = b;
    b = null;
    da = new[2];
    da[0] = e0;
    da[1] = e1;

    // Clear all scratch locals so only target roots keep strings & objects live
    e0.name = "";
    e0.box = null;
    e1.name = "";
    e1.box = null;
    e2.name = "";
    e2.box = null;

    // (d) 2-level nested unpacked struct + fixed unpacked array field inside struct
    nested_sig.hdr = 70;
    nested_sig.inner.code = 71;
    nested_sig.inner.s = $sformatf("nested_s_%0d", 71);
    b = new(701, $sformatf("nested_obj_%0d", 701));
    nested_sig.inner.obj = b;
    b = null;
    nested_sig.tags[0] = $sformatf("tag0_%0d", 72);
    nested_sig.tags[1] = $sformatf("tag1_%0d", 73);

    // (e) Block-local static unpacked struct (`lower_stmt.cpp` SimSignal path)
    blk_st.id = 80;
    blk_st.name = $sformatf("blk_st_%0d", 80);
    b = new(800, $sformatf("blk_box_%0d", 800));
    blk_st.box = b;
    b = null;

    // (f) Delayed wide partial-slice NBAs (`<= #10`) to nested sub-struct on SimSignal & SimArray
    nba_sig_in.code = 81;
    nba_sig_in.s = $sformatf("nba_sig_s_%0d", 81);
    b = new(801, $sformatf("nba_sig_box_%0d", 801));
    nba_sig_in.obj = b;
    b = null;
    nested_sig.inner <= #10 nba_sig_in;
    nba_sig_in.s = "";
    nba_sig_in.obj = null;

    nba_arr_in.code = 82;
    nba_arr_in.s = $sformatf("nba_arr_s_%0d", 82);
    b = new(802, $sformatf("nba_arr_box_%0d", 802));
    nba_arr_in.obj = b;
    b = null;
    mod_nested_sarr[0].inner <= #10 nba_arr_in;
    nba_arr_in.s = "";
    nba_arr_in.obj = null;

    // Force multiple GC sweeps with 5,500+ ephemeral objects & strings BEFORE #10 commits
    for (int i = 0; i < 5500; i++) begin
      g = new(i);
      tmp_s = $sformatf("ephem_%0d", i);
      acc = acc + (g.seq & 3) + tmp_s.len();
    end
    g = null;
    tmp_s = "";

    pkg_rd = pkg_g;
    $display("PKG_STR id=%0d name=%s box=%0d:%s",
             pkg_rd.id, pkg_rd.name, pkg_rd.box.id, pkg_rd.box.note);
    $display("MOD_SARR s0=%s:%0d:%s s2=%s:%0d:%s",
             mod_sarr[0].name, mod_sarr[0].box.id, mod_sarr[0].box.note,
             mod_sarr[2].name, mod_sarr[2].box.id, mod_sarr[2].box.note);
    $display("Q sz=%0d q0=%s:%0d:%s q1=%s:%0d:%s",
             q.size(), q[0].name, q[0].box.id, q[0].box.note,
             q[1].name, q[1].box.id, q[1].box.note);
    $display("Q_SL sz=%0d sl0=%s:%0d:%s sl1=%s:%0d:%s",
             q_sl.size(), q_sl[0].name, q_sl[0].box.id, q_sl[0].box.note,
             q_sl[1].name, q_sl[1].box.id, q_sl[1].box.note);
    $display("Q_FD sz=%0d fd0=%s:%0d:%s fd1=%s:%0d:%s",
             q_fd.size(), q_fd[0].name, q_fd[0].box.id, q_fd[0].box.note,
             q_fd[1].name, q_fd[1].box.id, q_fd[1].box.note);
    $display("DA sz=%0d da0=%s:%0d:%s da1=%s:%0d:%s",
             da.size(), da[0].name, da[0].box.id, da[0].box.note,
             da[1].name, da[1].box.id, da[1].box.note);
    $display("NESTED s=%s obj=%0d:%s tags=%s,%s acc=%0d",
             nested_sig.inner.s, nested_sig.inner.obj.id, nested_sig.inner.obj.note,
             nested_sig.tags[0], nested_sig.tags[1], acc);
    $display("BLK_STATIC id=%0d name=%s box=%0d:%s",
             blk_st.id, blk_st.name, blk_st.box.id, blk_st.box.note);
    #12;
    $display("NBA_SIG s=%s obj=%0d:%s",
             nested_sig.inner.s, nested_sig.inner.obj.id, nested_sig.inner.obj.note);
    $display("NBA_ARR s=%s obj=%0d:%s",
             mod_nested_sarr[0].inner.s, mod_nested_sarr[0].inner.obj.id,
             mod_nested_sarr[0].inner.obj.note);
    $finish;
  end
endmodule
)";
  auto compiled = CompileString("gc_s16_embedded.sv", sv);
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  auto verify_run = [](const ir::SimDesign& design, const char* label) {
    RunOptions ro;
    ro.enable_hvl_gc = true;
    ro.hvl_gc_threshold = 256u;
    Kernel k(design, ro);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << label << ": " << r.error().Format();
    const std::string& out = r->stdout_text;
    EXPECT_NE(out.find("PKG_STR id=11 name=pkg_str_11 box=101:pkg_box_101"), std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("MOD_SARR s0=sarr_0_20:200:sarr_box_200 s2=sarr_2_22:202:sarr_box_202"),
              std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("Q sz=2 q0=q_e0_30:300:q_box_300 q1=q_e1_31:301:q_box_301"),
              std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("Q_SL sz=2 sl0=sl_e1_41:401:sl_box_401 sl1=sl_e2_42:402:sl_box_402"),
              std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("Q_FD sz=2 fd0=fd_e1_51:501:fd_box_501 fd1=fd_e2_52:502:fd_box_502"),
              std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("DA sz=2 da0=da_e0_60:600:da_box_600 da1=da_e1_61:601:da_box_601"),
              std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("NESTED s=nested_s_71 obj=701:nested_obj_701 tags=tag0_72,tag1_73"),
              std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("BLK_STATIC id=80 name=blk_st_80 box=800:blk_box_800"), std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("NBA_SIG s=nba_sig_s_81 obj=801:nba_sig_box_801"), std::string::npos)
        << label << "\n"
        << out;
    EXPECT_NE(out.find("NBA_ARR s=nba_arr_s_82 obj=802:nba_arr_box_802"), std::string::npos)
        << label << "\n"
        << out;

    const HvlGcStats stats = k.GcStats();
    EXPECT_GT(stats.collections, 0u) << label;
    EXPECT_GE(stats.reclaimed_objects, 4500u) << label;
    EXPECT_LT(stats.peak_live_objects, 500u) << label;
  };

  verify_run(*compiled, "direct");

  // Also verify `.ircache` v13 round-trip preserves embedded_handle_offsets & elem_handle_offsets.
  const auto cache_path = tmp.dir / "gc_s16.ircache";
  auto saved_meta = SaveSimDesignCache(*compiled, cache_path, "gc_s16_fp");
  ASSERT_TRUE(saved_meta.has_value()) << saved_meta.error().Format();
  EXPECT_EQ(saved_meta->schema_version, kIrCacheSchemaVersion);
  IrCacheMetadata loaded_meta;
  auto loaded = LoadSimDesignCache(cache_path, "gc_s16_fp", &loaded_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(loaded_meta.schema_version, kIrCacheSchemaVersion);
  verify_run(*loaded, "ircache_roundtrip");
}

TEST(SvppParallelGcScaleTest, HvlGcCrossArenaHandleIdCollisionPreservesDistinctElemOffsets) {
  const std::string sv = R"(
class Box;
  int id;
  string note;
  function new(int i = 0, string n = "");
    id = i;
    note = n;
  endfunction
endclass

typedef struct {
  string s;
  logic [95:0] pad;
} struct_a_t;

typedef struct {
  logic [95:0] pad;
  string s;
  Box box;
} struct_b_t;

class TwoDHolder;
  // Declared aa_2d before da_2d so LIFO GC worklist traces da_2d first,
  // stamping overlapping AssocArray handle #2 with struct_a_t's offset {96}
  // before aa_2d traces AssocArray #2 with struct_b_t's real offsets {0, 64}.
  struct_b_t aa_2d[string][string];
  struct_a_t da_2d[2][$];
endclass

class Ephem;
  int v;
  string s;
  function new(int x = 0);
    v = x;
    s = $sformatf("ephem_%0d", x);
  endfunction
endclass

module top;
  TwoDHolder holder;

  initial begin
    automatic struct_a_t sa0;
    automatic struct_a_t sa1;
    automatic struct_b_t sb;
    automatic struct_a_t rd_a;
    automatic struct_b_t rd_b;
    automatic Box b = null;
    automatic Ephem e = null;
    automatic int acc = 0;

    holder = new();

    sa0.pad = 96'h1111;
    sa0.s = $sformatf("sa0_str_%0d", 1);
    sa1.pad = 96'h2222;
    sa1.s = $sformatf("sa1_str_%0d", 2);
    holder.da_2d[0].push_back(sa0);
    holder.da_2d[1].push_back(sa1);
    sa0.s = "";
    sa1.s = "";

    sb.pad = 96'h3333;
    sb.s = $sformatf("sb_str_%0d", 3);
    b = new(903, $sformatf("sb_box_%0d", 903));
    sb.box = b;
    b = null;
    holder.aa_2d["k"]["v"] = sb;
    sb.s = "";
    sb.box = null;

    for (int i = 0; i < 5500; i++) begin
      e = new(i);
      acc = acc + (e.v & 3) + e.s.len();
    end
    e = null;

    rd_a = holder.da_2d[1][0];
    rd_b = holder.aa_2d["k"]["v"];
    $display("CROSS_ARENA a=%s b=%s:%0d:%s acc=%0d",
             rd_a.s, rd_b.s, rd_b.box.id, rd_b.box.note, acc);
    $finish;
  end
endmodule
)";
  auto compiled = CompileString("gc_cross_arena_offs.sv", sv);
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  RunOptions ro;
  ro.enable_hvl_gc = true;
  ro.hvl_gc_threshold = 256u;
  Kernel k(*compiled, ro);
  auto r = k.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_NE(r->stdout_text.find("CROSS_ARENA a=sa1_str_2 b=sb_str_3:903:sb_box_903"),
            std::string::npos)
      << r->stdout_text;
  const HvlGcStats stats = k.GcStats();
  EXPECT_GT(stats.collections, 0u);
  EXPECT_GE(stats.reclaimed_objects, 4500u);
}

}  // namespace
