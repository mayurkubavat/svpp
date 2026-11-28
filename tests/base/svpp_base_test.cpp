#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef SVPP_HAS_TASKFLOW
#include <taskflow/taskflow.hpp>
#endif

#include "svpp/base/arena.hpp"
#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/base/ui.hpp"

namespace svpp {
namespace {

Result<int> ParsePositive(int x) {
  if (x <= 0) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "must be positive"));
  }
  return x * 2;
}

Result<int> PropagateDemo(int x) {
  SVPP_ASSIGN_OR_RETURN(const int doubled, ParsePositive(x));
  return doubled + 1;
}

TEST(ErrorTest, ExpectedPropagationAndDidYouMean) {
  const auto ok = PropagateDemo(10);
  ASSERT_TRUE(ok.has_value());
  EXPECT_EQ(*ok, 21);

  const auto err = PropagateDemo(-3);
  ASSERT_FALSE(err.has_value());
  EXPECT_EQ(err.error().code, ErrorCode::kInvalidOption);
  EXPECT_EQ(err.error().CliExitCode(), ExitCode::kUsage);

  const std::vector<std::string_view> cands = {"top.u0.data_out", "top.u0.data_in", "top.u0.clk"};
  const auto hints = DidYouMean("top.u0.dat_out", cands, 2);
  ASSERT_FALSE(hints.empty());
  EXPECT_EQ(hints[0], "top.u0.data_out");
}

TEST(ArenaTest, BumpAllocationAlignmentAndReset) {
  Arena arena(4096);
  struct alignas(32) AlignedNode {
    uint64_t a = 0;
    uint64_t b = 0;
  };
  auto* n1 = arena.Alloc<AlignedNode>(11, 22);
  auto* n2 = arena.Alloc<AlignedNode>(33, 44);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(n1) % 32u, 0u);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(n2) % 32u, 0u);
  EXPECT_EQ(n1->a, 11u);
  EXPECT_EQ(n2->b, 44u);

  const std::string_view s = arena.AllocString("top.u_alu.stage1_q");
  EXPECT_EQ(s, "top.u_alu.stage1_q");
  EXPECT_EQ(s.data()[s.size()], '\0');
  EXPECT_GT(arena.BytesUsed(), 0u);

  const size_t chunks_before = arena.ChunkCount();
  arena.Reset();
  EXPECT_EQ(arena.BytesUsed(), 0u);
  EXPECT_EQ(arena.ChunkCount(), chunks_before);
}

TEST(Logic4Test, PlanarFourStateArithmeticAndTriResolution) {
  const auto a = Logic4::ParseSvLiteral("8'ha5");
  ASSERT_TRUE(a.has_value());
  EXPECT_TRUE(a->IsKnown());
  EXPECT_EQ(a->ToU64(), 0xa5u);
  EXPECT_EQ(a->FormatCompactSv(), "8'ha5");

  const auto b = Logic4::ParseSvLiteral("4'b10xz");
  ASSERT_TRUE(b.has_value());
  EXPECT_TRUE(b->HasX());
  EXPECT_TRUE(b->HasZ());
  EXPECT_EQ(b->Bit(0), Bit4::kZ);
  EXPECT_EQ(b->Bit(1), Bit4::kX);
  EXPECT_EQ(b->Bit(2), Bit4::kZero);
  EXPECT_EQ(b->Bit(3), Bit4::kOne);
  EXPECT_EQ(b->ToTwoState().ToU64(), 0b1000u);

  // Known-0 dominates X in bitwise AND (IEEE 1800 §11.4.10).
  const auto mask = Logic4::ParseSvLiteral("4'b1100").value();
  const auto masked = b->BitAnd(mask);
  EXPECT_TRUE(masked.IsKnown());
  EXPECT_EQ(masked.ToU64(), 0b1000u);

  // Multi-driver tri-state resolution: Z + 1 -> 1; 0 + 1 -> X; undriven tri0 -> 0.
  const std::vector<Logic4> drv_ok = {
      Logic4::ParseSvLiteral("4'bzzzz").value(),
      Logic4::ParseSvLiteral("4'b1010").value(),
  };
  EXPECT_EQ(Logic4::ResolveTri(drv_ok, 4, NetKind::kWire).ToU64(), 0b1010u);

  const std::vector<Logic4> drv_conflict = {
      Logic4::ParseSvLiteral("4'b1010").value(),
      Logic4::ParseSvLiteral("4'b1100").value(),
  };
  const Logic4 resolved = Logic4::ResolveTri(drv_conflict, 4, NetKind::kWire);
  EXPECT_EQ(resolved.Bit(3), Bit4::kOne);
  EXPECT_EQ(resolved.Bit(2), Bit4::kX);
  EXPECT_EQ(resolved.Bit(1), Bit4::kX);
  EXPECT_EQ(resolved.Bit(0), Bit4::kZero);

  const std::vector<Logic4> undriven = {Logic4::AllZ(4)};
  EXPECT_EQ(Logic4::ResolveTri(undriven, 4, NetKind::kTri0).ToU64(), 0u);
  EXPECT_EQ(Logic4::ResolveTri(undriven, 4, NetKind::kTri1).ToU64(), 0xfu);
}

TEST(StateBufferTest, OrthogonalForceReleaseAndArrayArenas) {
  StateBuffer state;
  const SignalId sig = state.AddSignal(8, false, true, Logic4::AllX(8));
  EXPECT_TRUE(state.HasUnknown(sig));
  EXPECT_FALSE(state.IsForced(sig));

  ASSERT_TRUE(state.Deposit(sig, Logic4::FromU64(8, 0x3cu)).value());
  EXPECT_FALSE(state.HasUnknown(sig));
  EXPECT_EQ(state.ReadEffective(sig).value().ToU64(), 0x3cu);

  // Force overrides effective value while preserving underlying driven value.
  ASSERT_TRUE(state.Force(sig, Logic4::FromU64(8, 0xffu)).value());
  EXPECT_TRUE(state.IsForced(sig));
  EXPECT_EQ(state.ForcedSignalCount(), 1u);
  EXPECT_EQ(state.ReadEffective(sig).value().ToU64(), 0xffu);
  EXPECT_EQ(state.ReadDriven(sig).value().ToU64(), 0x3cu);

  // Deposit while forced updates driven plane without altering effective value.
  EXPECT_FALSE(state.Deposit(sig, Logic4::FromU64(8, 0x12u)).value());
  EXPECT_EQ(state.ReadEffective(sig).value().ToU64(), 0xffu);

  // Release instantly exposes the latest driven value (0x12).
  ASSERT_TRUE(state.Release(sig).value());
  EXPECT_FALSE(state.IsForced(sig));
  EXPECT_EQ(state.ReadEffective(sig).value().ToU64(), 0x12u);

  // Unpacked array arena + OOB semantics.
  const ArrayId mem = state.AddArray(16, 4, false, true, Logic4::Zero(16));
  ASSERT_TRUE(state.WriteArrayElem(mem, 2, Logic4::FromU64(16, 0xbeefu)).value());
  EXPECT_EQ(state.ReadArrayElem(mem, 2).value().ToU64(), 0xbeefu);
  EXPECT_TRUE(state.ReadArrayElem(mem, 99).value().HasX());
}

#ifdef SVPP_HAS_TASKFLOW
TEST(ParallelLogTest, TaskflowDisjointPartitionLogsAreRaceFree) {
  constexpr size_t kPartitions = 8;
  std::vector<PartitionWriteLog> logs(kPartitions);
  tf::Executor executor(4);
  tf::Taskflow taskflow;

  for (size_t p = 0; p < kPartitions; ++p) {
    taskflow.emplace([p, &logs]() {
      logs[p].Clear();
      for (uint32_t i = 0; i < 64; ++i) {
        logs[p].writes.push_back(StagedWrite{
            SignalId(static_cast<uint32_t>(p * 64 + i)),
            Logic4::FromU64(32, static_cast<uint64_t>(p * 1000 + i)),
            ProcessId(static_cast<uint32_t>(p)),
            StmtId(i),
            SourceLoc{1, i + 1, 1, 0, 0},
            0,
            0,
        });
      }
    });
  }
  executor.run(taskflow).wait();

  for (size_t p = 0; p < kPartitions; ++p) {
    ASSERT_EQ(logs[p].writes.size(), 64u);
    EXPECT_EQ(logs[p].writes[0].value.ToU64(), static_cast<uint64_t>(p * 1000));
  }
}
#endif

TEST(UiBridgeTest, JsonRoundTripAndAtomicFileMailbox) {
  HeadlessUiBridge bridge("test-session");
  auto st = bridge.Apply(CmdFocusTime{10, 90, 35, 25});
  st = bridge.Apply(CmdAddSignals{{"top.clk", "top.data_out"}});
  st = bridge.Apply(CmdProposeDecision{
      "X detected",
      "stage1_q uninitialized",
      {DecisionOption{"zoom", "Zoom", "Focus origin"}},
  });
  ASSERT_EQ(st.decisions.size(), 1u);
  st = bridge.Apply(CmdResolveDecision{1, "zoom", "looks right"});

  const std::string encoded = st.ToJson();
  const auto decoded = UiState::FromJson(encoded);
  ASSERT_TRUE(decoded.has_value()) << decoded.error().Format();
  EXPECT_EQ(*decoded, st);

  // Verify live FileMailboxUiBridge round-trip with a mock host responder thread.
  const auto tmp_dir =
      std::filesystem::temp_directory_path() /
      ("svpp_mailbox_test_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(tmp_dir / "inbox");
  std::filesystem::create_directories(tmp_dir / "outbox");
  ASSERT_TRUE(WriteAtomicFile(tmp_dir / "heartbeat.json", R"({"pid":1})").has_value());
  ASSERT_TRUE(WriteAtomicFile(tmp_dir / "ui_state.json", st.ToJson()).has_value());

  std::atomic<bool> stop{false};
  std::thread responder([&]() {
    HeadlessUiBridge host("live-host");
    host.SyncFrom(st);
    while (!stop.load(std::memory_order_relaxed)) {
      std::error_code ec;
      for (const auto& entry : std::filesystem::directory_iterator(tmp_dir / "inbox", ec)) {
        if (!entry.is_regular_file()) {
          continue;
        }
        const std::string fname = entry.path().filename().string();
        if (!fname.starts_with("cmd-") || !fname.ends_with(".json")) {
          continue;
        }
        // Extract `<id>` from `cmd-000001-<id>.json`.
        const size_t first_dash = fname.find('-');
        const size_t second_dash = fname.find('-', first_dash + 1);
        const std::string id = fname.substr(second_dash + 1, fname.size() - second_dash - 6);

        std::ifstream in(entry.path(), std::ios::binary);
        const std::string body((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        std::filesystem::remove(entry.path(), ec);
        if (auto cmd = UiCommandFromJson(body); cmd.has_value()) {
          const UiState updated = host.Apply(*cmd);
          (void)WriteAtomicFile(tmp_dir / "ui_state.json", updated.ToJson());
          (void)WriteAtomicFile(tmp_dir / "outbox" / ("ack-" + id + ".json"), updated.ToJson());
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
  });

  FileMailboxUiBridge client(tmp_dir, "client", std::chrono::milliseconds{1000});
  EXPECT_TRUE(client.IsLiveHostPresent());
  const UiState after = client.Apply(CmdSetPanel{"cone"});
  EXPECT_EQ(after.active_panel, "cone");
  EXPECT_GT(after.revision, st.revision);

  stop.store(true, std::memory_order_relaxed);
  responder.join();
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
}

}  // namespace
}  // namespace svpp
