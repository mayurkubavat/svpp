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

}  // namespace
