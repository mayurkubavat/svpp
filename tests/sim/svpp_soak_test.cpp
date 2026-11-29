#include <gtest/gtest.h>
#include <sys/resource.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

#if defined(__SANITIZE_ADDRESS__)
#define SVPP_SOAK_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SVPP_SOAK_HAS_ASAN 1
#endif
#endif

#if defined(__SANITIZE_THREAD__)
#define SVPP_SOAK_HAS_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define SVPP_SOAK_HAS_TSAN 1
#endif
#endif

#if defined(SVPP_SOAK_HAS_ASAN)
// Keep ASan quarantine bounded so steady-state RSS soak assertions remain meaningful under
// `ctest --preset asan-ubsan` (overrides weak default in `svpp_crave` while keeping
// `detect_container_overflow=0` for prebuilt `libcrave.a`).
extern "C" const char* __asan_default_options() {
  return "detect_container_overflow=0:quarantine_size_mb=16";
}
#endif

namespace svpp::sim {
namespace {

uint64_t ReadSoakScale() {
  const char* env = std::getenv("SVPP_SOAK_SCALE");
  if (env == nullptr || *env == '\0') {
    return 1u;
  }
  char* end = nullptr;
  const unsigned long long val = std::strtoull(env, &end, 10);
  if (end == env || *end != '\0' || val == 0ull) {
    return 1u;
  }
  return static_cast<uint64_t>(val > 100ull ? 100ull : val);
}

uint64_t CurrentRssBytes() {
#if defined(__APPLE__)
  mach_task_basic_info info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                &count) == KERN_SUCCESS) {
    return static_cast<uint64_t>(info.resident_size);
  }
#elif defined(__linux__)
  std::ifstream statm("/proc/self/statm");
  uint64_t size_pages = 0;
  uint64_t resident_pages = 0;
  if (statm >> size_pages >> resident_pages) {
    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (page_size > 0) {
      return resident_pages * static_cast<uint64_t>(page_size);
    }
  }
#endif
  struct rusage ru{};
  if (::getrusage(RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
    return static_cast<uint64_t>(ru.ru_maxrss);
#else
    return static_cast<uint64_t>(ru.ru_maxrss) * 1024ull;
#endif
  }
  return 0u;
}

uint64_t RssDeltaBytes(uint64_t before, uint64_t after) noexcept {
  return (after > before) ? (after - before) : 0u;
}

TEST(SimSoakTest, HighDeltaCycleBoundedWaveDbAndRssStability) {
  const uint64_t scale = ReadSoakScale();
  // Each full clock period (2 time units) generates ~5.5 delta cycles on average (clk edges + FF +
  // 4-stage combinational chain), so 76,000 time units yields >208,000 deltas at scale=1
  // and >2,080,000 deltas at scale=10 while keeping default CTest fast (<2s in Debug).
  const uint64_t sim_end_time = 76'000u * scale;
  constexpr uint64_t kWaveCapBytes = 256u * 1024u;  // 256 KiB cap

  const std::string sv = R"(
module soak_lfsr;
  logic        clk  = 1'b0;
  logic [15:0] lfsr = 16'hACE1;
  wire         fb1  = lfsr[15] ^ lfsr[13] ^ lfsr[12] ^ lfsr[10];
  wire         fb2  = ~fb1;
  wire         fb3  = ~fb2;
  wire         fb4  = fb3 ^ 1'b0;

  always #1 clk = ~clk;

  always_ff @(posedge clk) begin
    lfsr <= {lfsr[14:0], fb4};
  end
endmodule
)";

  const auto design = frontend::CompileString("soak_lfsr.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto lfsr_sig = design->FindSignal("soak_lfsr.lfsr");
  ASSERT_TRUE(lfsr_sig.has_value());

  auto run_soak_pass = [&](BackendKind backend, uint64_t end_t, uint64_t& out_deltas,
                           uint64_t& out_lfsr, uint64_t& out_wave_bytes, uint64_t& out_dropped) {
    wavedb::WaveDb db;
    db.SetMemoryCapBytes(kWaveCapBytes);
    wavedb::WaveDbRecorder rec(db, *design);

    RunOptions opts;
    opts.backend = backend;
    opts.threads = 4;
    opts.max_time = end_t;
    Kernel k(*design, opts);
    rec.CaptureInitial(k.State());
    k.SetPhaseHook(&rec);

    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    out_deltas = res->delta_count;
    out_lfsr = k.State().ReadEffective(*lfsr_sig)->ToU64().value_or(0);
    out_wave_bytes = db.EstimatedBytes();
    out_dropped = db.DroppedTransitions();
    EXPECT_TRUE(db.IsTruncated());
    EXPECT_LE(out_wave_bytes, kWaveCapBytes);
    EXPECT_GT(out_dropped, 0u);
  };

  // Warmup pass (also proves CpuScalar == CpuParallel bit-exact determinism).
  uint64_t par_deltas = 0;
  uint64_t par_lfsr = 0;
  uint64_t par_bytes = 0;
  uint64_t par_dropped = 0;
  run_soak_pass(BackendKind::kCpuParallel, 3'000u, par_deltas, par_lfsr, par_bytes, par_dropped);

  uint64_t ref_deltas = 0;
  uint64_t ref_lfsr = 0;
  uint64_t ref_bytes = 0;
  uint64_t ref_dropped = 0;
  run_soak_pass(BackendKind::kCpuScalar, 3'000u, ref_deltas, ref_lfsr, ref_bytes, ref_dropped);
  EXPECT_EQ(par_lfsr, ref_lfsr);
  EXPECT_EQ(par_deltas, ref_deltas);

  // Main multi-hundred-thousand / multi-million delta-cycle soak with bounded WaveDb & RSS check.
  const uint64_t rss_before = CurrentRssBytes();
  uint64_t soak_deltas = 0;
  uint64_t soak_lfsr = 0;
  uint64_t soak_bytes = 0;
  uint64_t soak_dropped = 0;
  run_soak_pass(BackendKind::kCpuScalar, sim_end_time, soak_deltas, soak_lfsr, soak_bytes,
                soak_dropped);
  const uint64_t rss_after = CurrentRssBytes();

  // Verify scale-proportional delta count, non-trivial LFSR progression, and bounded RSS growth.
  EXPECT_GE(soak_deltas, 200'000u * scale);
  EXPECT_NE(soak_lfsr, 0xACE1u);
  EXPECT_NE(soak_lfsr, 0u);

#if defined(SVPP_SOAK_HAS_TSAN)
  constexpr uint64_t kMaxSteadyStateGrowthBytes = 256u * 1024u * 1024u;
#else
  constexpr uint64_t kMaxSteadyStateGrowthBytes = 32u * 1024u * 1024u;
#endif
  EXPECT_LE(RssDeltaBytes(rss_before, rss_after), kMaxSteadyStateGrowthBytes)
      << "deltas=" << soak_deltas << " rss_before=" << rss_before << " rss_after=" << rss_after;
}

TEST(SimSoakTest, RepeatedSnapshotRestoreExactnessAndZeroLeak) {
  const uint64_t scale = ReadSoakScale();
  const uint64_t kCycles = 600u * scale;

  const std::string sv = R"(
module snap_soak;
  class Item;
    int id;
    int weight;
    function new(int i, int w);
      id = i;
      weight = w;
    endfunction
  endclass

  logic        clk = 1'b0;
  logic [31:0] acc = 32'h0000_0010;
  logic  [7:0] mem [0:3];
  wire  [31:0] folded = acc ^ {mem[3], mem[2], mem[1], mem[0]};
  int          q[$];
  Item         obj;

  always #5 clk = ~clk;

  always_ff @(posedge clk) begin
    acc <= acc + 32'd7;
    mem[acc[1:0]] <= acc[7:0];
  end

  initial begin
    for (int i = 0; i < 4; i = i + 1) begin
      mem[i] = 8'h10 + i[7:0];
    end
    obj = new(7, 42);
    q.push_back(11);
    q.push_back(22);
    #20;
    $display("MID acc=%08h folded=%08h qsz=%0d id=%0d", acc, folded, q.size(), obj.id);
    #30;
    $display("END acc=%08h folded=%08h qsz=%0d", acc, folded, q.size());
    $finish;
  end
endmodule
)";

  const auto design = frontend::CompileString("snap_soak.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto acc_sig = design->FindSignal("snap_soak.acc");
  const auto folded_sig = design->FindSignal("snap_soak.folded");
  ASSERT_TRUE(acc_sig.has_value());
  ASSERT_TRUE(folded_sig.has_value());

  RunOptions opts;
  opts.max_time = 25;
  Kernel kernel(*design, opts);
  const auto mid_res = kernel.Run();
  ASSERT_TRUE(mid_res.has_value()) << mid_res.error().Format();

  const KernelSnapshot base_snap = kernel.CaptureSnapshot();
  const uint64_t base_time = kernel.CurrentTime();
  const uint64_t base_acc = kernel.State().ReadEffective(*acc_sig)->ToU64().value_or(0);
  const uint64_t base_folded = kernel.State().ReadEffective(*folded_sig)->ToU64().value_or(0);
  const size_t base_objs = kernel.Heap().ObjectCount();
  const uint64_t base_heap_bytes = kernel.Heap().EstimatedBytes();
  ASSERT_GT(base_objs, 0u);
  ASSERT_GT(base_heap_bytes, 0u);

  // Warmup a few snapshot/restore cycles before recording RSS baseline.
  for (uint64_t i = 0; i < 20u; ++i) {
    ASSERT_TRUE(kernel.ExternalDeposit(*acc_sig, Logic4::FromU64(32, i + 100u)).has_value());
    const KernelSnapshot tmp = kernel.CaptureSnapshot();
    kernel.RestoreSnapshot(tmp);
    kernel.RestoreSnapshot(base_snap);
  }

  const uint64_t rss_before = CurrentRssBytes();
  for (uint64_t i = 0; i < kCycles; ++i) {
    ASSERT_TRUE(kernel.ExternalDeposit(*acc_sig, Logic4::FromU64(32, 0xDEAD0000u + i)).has_value());
    EXPECT_NE(kernel.State().ReadEffective(*acc_sig)->ToU64().value_or(0), base_acc);

    const KernelSnapshot mutated_snap = kernel.CaptureSnapshot();
    EXPECT_EQ(mutated_snap.time, base_time);

    kernel.RestoreSnapshot(base_snap);
    EXPECT_EQ(kernel.CurrentTime(), base_time);
    EXPECT_EQ(kernel.State().ReadEffective(*acc_sig)->ToU64().value_or(0), base_acc);
    EXPECT_EQ(kernel.State().ReadEffective(*folded_sig)->ToU64().value_or(0), base_folded);
    EXPECT_EQ(kernel.Heap().ObjectCount(), base_objs);
    EXPECT_EQ(kernel.Heap().EstimatedBytes(), base_heap_bytes);
  }
  const uint64_t rss_after = CurrentRssBytes();

  constexpr uint64_t kMaxSnapGrowthBytes = 16u * 1024u * 1024u;
  EXPECT_LE(RssDeltaBytes(rss_before, rss_after), kMaxSnapGrowthBytes)
      << "cycles=" << kCycles << " rss_before=" << rss_before << " rss_after=" << rss_after;
}

#ifdef SVPP_HAS_CRAVE
TEST(SimSoakTest, CrvRandomizeHighIterationSoak) {
  const uint64_t scale = ReadSoakScale();
  const uint64_t kSolves = 5'000u * scale;

  const std::string sv = R"(
class SoakTxn;
  rand  bit [15:0] addr;
  rand  bit  [7:0] len;
  randc bit  [2:0] tag;

  constraint c_soak {
    addr >= 16'h0100;
    addr <= 16'h0FFF;
    len  >= 8'd1;
    len  <= 8'd64;
  }
endclass

module crv_soak_top;
  int ok_cnt = 0;
  initial begin
    SoakTxn t = new();
    for (int i = 0; i < 64; i = i + 1) begin
      if (t.randomize() == 1 && t.addr >= 16'h0100 && t.addr <= 16'h0FFF &&
          t.len >= 8'd1 && t.len <= 8'd64) begin
        ok_cnt = ok_cnt + 1;
      end
    end
    $finish;
  end
endmodule
)";

  frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  copts.features.enable_coverage = false;
  const auto design = frontend::CompileString("crv_soak.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  ASSERT_FALSE(design->constraint_classes.empty());

  auto solver = crave_adapter::CreateCraveSolver(
      crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 2026});

  // 1. End-to-end SV `t.randomize()` warmup through Kernel::Run().
  {
    Kernel kernel(*design);
    kernel.SetConstraintSolver(solver.get());
    const auto run = kernel.Run();
    ASSERT_TRUE(run.has_value()) << run.error().Format();
    const auto ok_sig = design->FindSignal("crv_soak_top.ok_cnt");
    ASSERT_TRUE(ok_sig.has_value());
    EXPECT_EQ(kernel.State().ReadEffective(*ok_sig)->ToU64().value_or(0), 64u);
  }

  // 2. High-iteration solver soak (5,000 solves default; 50,000+ with SVPP_SOAK_SCALE=10).
  SolveRequest req;
  req.class_id = design->constraint_classes[0].class_id;
  req.object_id = ObjectId(99);

  const uint64_t rss_before = CurrentRssBytes();
  uint64_t tag_mask = 0;
  uint64_t checksum = 0;
  for (uint64_t i = 0; i < kSolves; ++i) {
    const auto r = solver->Solve(req);
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    ASSERT_TRUE(r->sat) << "unexpected UNSAT at solve " << i;
    const uint64_t addr = r->assignments.at("addr").ToU64().value_or(0);
    const uint64_t len = r->assignments.at("len").ToU64().value_or(0);
    const uint64_t tag = r->assignments.at("tag").ToU64().value_or(0);
    EXPECT_GE(addr, 0x0100u);
    EXPECT_LE(addr, 0x0FFFu);
    EXPECT_GE(len, 1u);
    EXPECT_LE(len, 64u);
    EXPECT_LT(tag, 8u);
    tag_mask |= (1ull << tag);
    checksum = (checksum * 131u) ^ addr ^ (len << 16u) ^ (tag << 24u);
  }
  const uint64_t rss_after = CurrentRssBytes();

  // All 8 `randc` 3-bit tags must be visited, and RSS must stay bounded.
  EXPECT_EQ(tag_mask, 0xFFu);
  EXPECT_NE(checksum, 0u);
#if defined(SVPP_SOAK_HAS_TSAN)
  constexpr uint64_t kMaxCrvGrowthBytes = 256u * 1024u * 1024u;
#else
  constexpr uint64_t kMaxCrvGrowthBytes = 48u * 1024u * 1024u;
#endif
  EXPECT_LE(RssDeltaBytes(rss_before, rss_after), kMaxCrvGrowthBytes)
      << "solves=" << kSolves << " rss_before=" << rss_before << " rss_after=" << rss_after;
}
#endif

}  // namespace
}  // namespace svpp::sim
