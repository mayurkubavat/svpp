/// @file svpp_sc_track2_test.cpp
/// @brief IEEE 1666 SystemC 3.0 TLM-2.0 DMI, QuantumKeeper & Multi-Clock Stress Suite:
///   - TLM-2.0 Direct Memory Interface (`GetDirectMemPtr`, direct read/write fast path,
///     `InvalidateDirectMemPtr` eviction + fallback to `BTransport`, re-acquisition)
///   - `TlmQuantumKeeper` (`Inc`, `NeedSync`, `Sync`, `GetLocalTime`, `GetCurrentTime`) bridged
///     to live `sv++` simulation time
///   - Multi-clock SV<->SystemC stress test (asynchronous 10ns SV domain + 13ns SC domain,
///     coprime beat period 130ns over 2,600ns, deterministic across repeated runs,
///     scalar==parallel, and multi-threaded TSan race-free)

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sc/cosim.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

TEST(SvppScTrack2Test, TlmDmiFastPathInvalidationAndQuantumKeeperBridgedToSvSimTime) {
  // Simple SV timer module running for 500ns so `TlmQuantumKeeper::Sync` advances live SV time!
  constexpr std::string_view kSvClock = R"sv(
    module top;
      logic clk = 0;
      logic [15:0] cycles = 16'd0;
      always #5 clk = ~clk;
      always_ff @(posedge clk) cycles <= cycles + 16'd1;
      initial begin
        #600;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("sc_dmi_qk.sv", std::string(kSvClock));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);

  svpp::sc::TlmMemoryTarget target(/*base_address=*/0x1000, /*size_bytes=*/1024,
                                   /*read_latency=*/3, /*write_latency=*/4);
  svpp::sc::TlmInitiatorDmiCache cache;
  cache.AttachToTarget(target);

  // Bridge TLM-2.0 quantum keeper (global quantum = 20ns) directly onto `sv++` Kernel time!
  svpp::sc::TlmQuantumKeeper qk(/*global_quantum=*/20, /*initial_sim_time=*/0);
  std::vector<uint64_t> synced_sv_times;
  qk.AttachSimSync(0, [&](uint64_t target_t) {
    auto step_res = kernel.RunUntil(target_t);
    ASSERT_TRUE(step_res.has_value()) << step_res.error().Format();
    synced_sv_times.push_back(kernel.CurrentTime());
  });

  // 1. First write misses DMI -> calls BTransport (1), acquires DMI grant (1).
  const uint32_t w0 = 0xCAFE'BABEu;
  ASSERT_EQ(cache.Write(target, 0x1000, reinterpret_cast<const uint8_t*>(&w0), sizeof(w0), qk),
            svpp::sc::TlmResponseStatus::kOk);
  EXPECT_EQ(target.BTransportCount(), 1u);
  EXPECT_EQ(target.DmiGrantCount(), 1u);
  EXPECT_EQ(cache.DmiMissCount(), 1u);
  EXPECT_EQ(cache.DmiHitCount(), 0u);
  EXPECT_EQ(cache.CachedRegionCount(), 1u);
  EXPECT_EQ(qk.GetLocalTime(), 4u);
  EXPECT_FALSE(qk.NeedSync());

  // 2. Burst of 16 writes + 16 reads takes the direct DMI fast path (zero additional BTransports!)
  //    and triggers multiple quantum keeper syncs advancing live SV simulation time!
  for (uint32_t i = 0; i < 16u; ++i) {
    const uint32_t val = 0x1234'0000u | i;
    ASSERT_EQ(cache.Write(target, 0x1004 + i * 4u, reinterpret_cast<const uint8_t*>(&val),
                          sizeof(val), qk),
              svpp::sc::TlmResponseStatus::kOk);
  }
  for (uint32_t i = 0; i < 16u; ++i) {
    uint32_t got = 0;
    ASSERT_EQ(
        cache.Read(target, 0x1004 + i * 4u, reinterpret_cast<uint8_t*>(&got), sizeof(got), qk),
        svpp::sc::TlmResponseStatus::kOk);
    EXPECT_EQ(got, 0x1234'0000u | i);
  }
  EXPECT_EQ(target.BTransportCount(), 1u);  // Still 1! All 32 burst ops used DMI fast path!
  EXPECT_EQ(cache.DmiHitCount(), 32u);
  EXPECT_GE(qk.SyncCount(), 5u);  // (4 + 16*4 + 16*3) = 116ns / 20ns >= 5 syncs!
  ASSERT_FALSE(synced_sv_times.empty());
  EXPECT_GE(kernel.CurrentTime(), 100u);

  // 3. Invalidate DMI range [0x1000, 0x13FF] and disable DMI (e.g. power-gated / remap window).
  target.SetDmiEnabled(false);
  target.InvalidateDirectMemPtr(0x1000, 0x13FF);
  EXPECT_EQ(target.DmiInvalidateCount(), 1u);
  EXPECT_EQ(cache.InvalidationCount(), 1u);
  EXPECT_EQ(cache.CachedRegionCount(), 0u);

  // Verify subsequent reads MUST fall back to BTransport (NOT stale DMI)!
  uint32_t rd_after_inv = 0;
  ASSERT_EQ(cache.Read(target, 0x1000, reinterpret_cast<uint8_t*>(&rd_after_inv),
                       sizeof(rd_after_inv), qk),
            svpp::sc::TlmResponseStatus::kOk);
  EXPECT_EQ(rd_after_inv, 0xCAFE'BABEu);
  EXPECT_EQ(target.BTransportCount(), 2u);
  EXPECT_EQ(cache.DmiMissCount(), 2u);
  EXPECT_EQ(cache.CachedRegionCount(), 0u);  // DMI disabled, so still not cached!

  // 4. Re-enable DMI -> next access falls back once to BTransport, re-acquires DMI, and subsequent
  //    accesses resume fast path!
  target.SetDmiEnabled(true);
  const uint32_t w_new = 0xDEAD'BEEFu;
  ASSERT_EQ(
      cache.Write(target, 0x1000, reinterpret_cast<const uint8_t*>(&w_new), sizeof(w_new), qk),
      svpp::sc::TlmResponseStatus::kOk);
  EXPECT_EQ(target.BTransportCount(), 3u);
  EXPECT_EQ(target.DmiGrantCount(), 2u);
  EXPECT_EQ(cache.CachedRegionCount(), 1u);

  uint32_t rd_fast = 0;
  ASSERT_EQ(cache.Read(target, 0x1000, reinterpret_cast<uint8_t*>(&rd_fast), sizeof(rd_fast), qk),
            svpp::sc::TlmResponseStatus::kOk);
  EXPECT_EQ(rd_fast, 0xDEAD'BEEFu);
  EXPECT_EQ(target.BTransportCount(), 3u);  // Fast path resumed!
  EXPECT_EQ(cache.DmiHitCount(), 33u);

  // Flush remaining local offset onto SV simulation time and verify monotonic SV progress.
  (void)qk.Sync();
  EXPECT_EQ(qk.GetLocalTime(), 0u);
  EXPECT_EQ(kernel.CurrentTime(), qk.GetSimTime());
  for (size_t i = 1u; i < synced_sv_times.size(); ++i) {
    EXPECT_GT(synced_sv_times[i], synced_sv_times[i - 1u]);
  }
}

// Asynchronous 13ns SystemC domain model co-simulated in lockstep with a 10ns SV domain!
// Runs an independent 13ns clock (`t = 13, 26, 39, ...`), samples SV's `sv_tx_data`/`sv_tx_tog`
// across the async boundary, maintains a TLM-2.0 DMI scoreboard buffer, and drives `sc_rx_ack`
// and `sc_accum` back into SV!
class Async13nsScModel final : public svpp::sc::ScModelAdapter {
 public:
  Async13nsScModel() : target_(0x0, 256, 1, 1) { cache_.AttachToTarget(target_); }

  void WritePort(std::string_view sc_port, const svpp::Logic4& value) override {
    const uint32_t v = static_cast<uint32_t>(value.ToU64().value_or(0));
    if (sc_port == "sv_tx_tog") {
      sv_tx_tog_ = (v & 1u) != 0u;
    } else if (sc_port == "sv_tx_data") {
      sv_tx_data_ = v & 0xFFu;
    } else if (sc_port == "rst_n") {
      rst_n_ = (v & 1u) != 0u;
    }
  }

  void AdvanceTo(uint64_t target_time) override {
    // Step through every independent 13ns SC rising edge <= target_time!
    while (next_clk_edge_ <= target_time) {
      cur_time_ = next_clk_edge_;
      OnScClockEdge();
      next_clk_edge_ += 13u;
    }
    cur_time_ = target_time;
  }

  void SettleDeltas(uint64_t target_time) override { (void)target_time; }

  std::optional<svpp::Logic4> ReadPort(std::string_view sc_port) const override {
    if (sc_port == "sc_rx_ack") {
      return svpp::Logic4::FromU64(1, sc_rx_ack_ ? 1u : 0u, false);
    }
    if (sc_port == "sc_accum") {
      return svpp::Logic4::FromU64(16, sc_accum_, false);
    }
    if (sc_port == "sc_ticks") {
      return svpp::Logic4::FromU64(16, sc_ticks_, false);
    }
    return std::nullopt;
  }

  std::optional<uint64_t> NextEventTime(uint64_t current_time) const override {
    if (next_clk_edge_ > current_time) {
      return next_clk_edge_;
    }
    return current_time + 13u;
  }

  [[nodiscard]] uint16_t Accum() const noexcept { return sc_accum_; }
  [[nodiscard]] uint16_t Ticks() const noexcept { return sc_ticks_; }
  [[nodiscard]] uint64_t DmiHits() const noexcept { return cache_.DmiHitCount(); }

 private:
  void OnScClockEdge() {
    if (!rst_n_) {
      sc_rx_ack_ = false;
      prev_tog_ = false;
      sc_accum_ = 0;
      sc_ticks_ = 0;
      return;
    }
    ++sc_ticks_;
    if (sv_tx_tog_ != prev_tog_) {
      prev_tog_ = sv_tx_tog_;
      sc_rx_ack_ = sv_tx_tog_;
      const uint8_t byte = static_cast<uint8_t>(sv_tx_data_ & 0xFFu);
      const uint64_t slot = static_cast<uint64_t>(sc_ticks_ & 0xFFu);
      (void)cache_.Write(target_, slot, &byte, 1u, qk_);
      uint8_t rb = 0;
      (void)cache_.Read(target_, slot, &rb, 1u, qk_);
      sc_accum_ = static_cast<uint16_t>(sc_accum_ + rb);
    }
  }

  uint64_t cur_time_ = 0;
  uint64_t next_clk_edge_ = 13;  // Coprime 13ns SystemC clock period!
  bool rst_n_ = false;
  bool sv_tx_tog_ = false;
  bool prev_tog_ = false;
  bool sc_rx_ack_ = false;
  uint32_t sv_tx_data_ = 0;
  uint16_t sc_accum_ = 0;
  uint16_t sc_ticks_ = 0;
  svpp::sc::TlmMemoryTarget target_;
  svpp::sc::TlmInitiatorDmiCache cache_;
  svpp::sc::TlmQuantumKeeper qk_{26, 0};
};

constexpr std::string_view kMultiClockSv = R"sv(
module top;
  logic       clk_sv = 0;
  logic       rst_n = 0;
  logic       sv_tx_tog = 0;
  logic [7:0] sv_tx_data = 8'd0;
  logic [7:0] sv_tx_cnt = 8'd0;
  logic       sc_rx_ack = 0;
  logic [15:0] sc_accum = 16'd0;
  logic [15:0] sc_ticks = 16'd0;
  logic [15:0] sv_expected_accum = 16'd0;

  // 10ns SV clock domain (coprime with 13ns SC clock domain -> 130ns beat period!)
  always #5 clk_sv = ~clk_sv;

  always_ff @(posedge clk_sv or negedge rst_n) begin
    if (!rst_n) begin
      sv_tx_tog <= 1'b0;
      sv_tx_data <= 8'd0;
      sv_tx_cnt <= 8'd0;
      sv_expected_accum <= 16'd0;
    end else if (sv_tx_tog == sc_rx_ack) begin
      // Handshake completed by 13ns SC domain -> launch next payload!
      sv_tx_tog <= ~sv_tx_tog;
      sv_tx_data <= (sv_tx_cnt * 8'd7) + 8'd3;
      sv_expected_accum <= sv_expected_accum + ((sv_tx_cnt * 8'd7) + 8'd3);
      sv_tx_cnt <= sv_tx_cnt + 8'd1;
    end
  end

  initial begin
    #12 rst_n = 1'b1;
    #2600; // 20 full 130ns beat periods across 10ns SV + 13ns SC clocks!
    $finish;
  end
endmodule
)sv";

struct MultiClockDigest {
  uint64_t end_time = 0;
  uint16_t accum = 0;
  uint16_t ticks = 0;
  size_t sv_transitions = 0;
  size_t sc_transitions = 0;
  bool equivalent = false;
};

MultiClockDigest RunMultiClockOnce(const svpp::ir::SimDesign& design,
                                   svpp::sim::BackendKind backend) {
  const std::vector<svpp::sc::PortBinding> bindings = {
      {.sv_path = "top.rst_n", .sc_port = "rst_n", .width = 1, .sv_to_sc = true},
      {.sv_path = "top.sv_tx_tog", .sc_port = "sv_tx_tog", .width = 1, .sv_to_sc = true},
      {.sv_path = "top.sv_tx_data", .sc_port = "sv_tx_data", .width = 8, .sv_to_sc = true},
      {.sv_path = "top.sc_rx_ack",
       .sc_port = "sc_rx_ack",
       .width = 1,
       .sv_to_sc = false,
       .sc_is_2state = true,
       .drive_sv = true},
      {.sv_path = "top.sc_accum",
       .sc_port = "sc_accum",
       .width = 16,
       .sv_to_sc = false,
       .sc_is_2state = true,
       .drive_sv = true},
      {.sv_path = "top.sc_ticks",
       .sc_port = "sc_ticks",
       .width = 16,
       .sv_to_sc = false,
       .sc_is_2state = true,
       .drive_sv = true},
  };

  Async13nsScModel sc_model;
  svpp::sc::CosimCoordinator coord(design, sc_model, bindings, svpp::sc::XGuardMode::kStrictError);
  svpp::sim::RunOptions opts;
  opts.backend = backend;
  opts.threads = 4;
  auto rep = coord.Run(opts);
  EXPECT_TRUE(rep.has_value()) << (rep.has_value() ? "" : rep.error().Format());
  if (!rep.has_value()) {
    return {};
  }
  EXPECT_TRUE(rep->x_violations.empty());
  EXPECT_GT(sc_model.DmiHits(), 100u);

  size_t sv_tr = 0;
  for (const auto& s : rep->sv_wavedb.Signals()) {
    sv_tr += s.transitions.size();
  }
  size_t sc_tr = 0;
  for (const auto& s : rep->sc_wavedb.Signals()) {
    sc_tr += s.transitions.size();
  }
  return MultiClockDigest{
      .end_time = rep->end_time,
      .accum = sc_model.Accum(),
      .ticks = sc_model.Ticks(),
      .sv_transitions = sv_tr,
      .sc_transitions = sc_tr,
      .equivalent = rep->equivalent,
  };
}

TEST(SvppScTrack2Test, MultiClockAsync10nsSv13nsScDeterministicAndParallelEqual) {
  auto design = svpp::frontend::CompileString("multiclk_10_13.sv", std::string(kMultiClockSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const MultiClockDigest baseline = RunMultiClockOnce(*design, svpp::sim::BackendKind::kCpuScalar);
  EXPECT_TRUE(baseline.equivalent);
  EXPECT_EQ(baseline.end_time, 2612u);
  EXPECT_GE(baseline.ticks, 195u);  // ~2600 / 13 = 200 independent 13ns SC edges!
  EXPECT_GT(baseline.accum, 0u);

  // Repeat 5 times (alternating scalar & parallel Taskflow backends) -> bit-identical determinism!
  for (int run = 0; run < 5; ++run) {
    const auto backend =
        (run % 2 == 0) ? svpp::sim::BackendKind::kCpuScalar : svpp::sim::BackendKind::kCpuParallel;
    const MultiClockDigest cur = RunMultiClockOnce(*design, backend);
    EXPECT_TRUE(cur.equivalent);
    EXPECT_EQ(cur.end_time, baseline.end_time);
    EXPECT_EQ(cur.accum, baseline.accum);
    EXPECT_EQ(cur.ticks, baseline.ticks);
    EXPECT_EQ(cur.sv_transitions, baseline.sv_transitions);
    EXPECT_EQ(cur.sc_transitions, baseline.sc_transitions);
  }
}

TEST(SvppScTrack2Test, MultiClockConcurrentTsanStressZeroRaces) {
  auto design = svpp::frontend::CompileString("multiclk_tsan.sv", std::string(kMultiClockSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  constexpr size_t kThreads = 4;
  std::array<MultiClockDigest, kThreads> results{};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (size_t t = 0; t < kThreads; ++t) {
    workers.emplace_back(
        [&, t]() { results[t] = RunMultiClockOnce(*design, svpp::sim::BackendKind::kCpuScalar); });
  }
  for (auto& th : workers) {
    th.join();
  }

  for (size_t t = 0; t < kThreads; ++t) {
    EXPECT_TRUE(results[t].equivalent);
    EXPECT_EQ(results[t].end_time, results[0].end_time);
    EXPECT_EQ(results[t].accum, results[0].accum);
    EXPECT_EQ(results[t].ticks, results[0].ticks);
    EXPECT_EQ(results[t].sv_transitions, results[0].sv_transitions);
    EXPECT_EQ(results[t].sc_transitions, results[0].sc_transitions);
  }
}

}  // namespace
