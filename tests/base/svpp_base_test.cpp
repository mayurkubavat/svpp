#include <gtest/gtest.h>
#include <yyjson.h>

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
#include "svpp/base/diagnostic.hpp"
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

TEST(StateBufferTest, AddArrayGeometricFallbackAndPreReserveFastFill) {
  // 1. Geometric fallback (no ReserveArrays call): multi-MB array followed by 2,000 varied arrays.
  {
    StateBuffer state;
    const Logic4 init64 =
        Logic4::FromPlanes(64, false, {0x1234'5678u, 0x9ABC'DEF0u}, {0x0000'00FFu, 0x0F00'0000u});
    constexpr uint32_t kBigElems = 1'000'000u;
    const ArrayId big = state.AddArray(64, kBigElems, false, true, init64);
    ASSERT_TRUE(big.IsValid());

    std::vector<ArrayId> small_ids;
    small_ids.reserve(2000u);
    const Logic4 init1w_4s = Logic4::FromWordPair(24, false, 0x00A5'5A3Cu, 0x000F'0000u);
    const Logic4 init1w_2s = Logic4::FromU64(32, 0xCAFE'BABEu, false);
    const Logic4 init3w = Logic4::FromPlanes(80, false, {0x1111'2222u, 0x3333'4444u, 0x0000'5555u},
                                             {0x0000'0001u, 0x0000'0002u, 0x0000'0004u});
    const Logic4 init4w = Logic4::FromPlanes(
        128, false, {0xAAAA'0001u, 0xBBBB'0002u, 0xCCCC'0003u, 0xDDDD'0004u}, {0u, 0u, 0u, 0u});

    for (uint32_t i = 0; i < 2000u; ++i) {
      ArrayId id;
      switch (i % 5u) {
        case 0u:
          id = state.AddArray(24, 17u, false, true, init1w_4s);
          break;
        case 1u:
          id = state.AddArray(32, 1u, false, false, init1w_2s);
          break;
        case 2u:
          id = state.AddArray(80, 37u, false, true, init3w);
          break;
        case 3u:
          id = state.AddArray(128, 5u, false, false, init4w);
          break;
        default:
          id = state.AddArray(16, 0u, false, true, Logic4::AllX(16));
          break;
      }
      ASSERT_TRUE(id.IsValid()) << "failed at array index " << i;
      small_ids.push_back(id);
    }

    auto cert = state.BuildLayoutCertificate();
    ASSERT_TRUE(cert.has_value()) << cert.error().Format();
    EXPECT_TRUE(cert->Covers(state));

    // Verify first, middle, and last elements of the 1M-element array.
    for (uint32_t idx : {0u, 1u, kBigElems / 2u, kBigElems - 2u, kBigElems - 1u}) {
      auto elem = state.ReadArrayElem(big, idx);
      ASSERT_TRUE(elem.has_value());
      EXPECT_EQ(*elem, init64) << "mismatch at big[" << idx << "]";
    }

    // Verify representative small/multi-word arrays across first/middle/last elements.
    for (uint32_t idx : {0u, 8u, 16u}) {
      EXPECT_EQ(state.ReadArrayElem(small_ids[0], idx).value(), init1w_4s);
      EXPECT_EQ(state.ReadArrayElem(small_ids[1995], idx).value(), init1w_4s);
    }
    EXPECT_EQ(state.ReadArrayElem(small_ids[1], 0u).value(), init1w_2s);
    for (uint32_t idx : {0u, 18u, 36u}) {
      EXPECT_EQ(state.ReadArrayElem(small_ids[2], idx).value(), init3w);
      EXPECT_EQ(state.ReadArrayElem(small_ids[1997], idx).value(), init3w);
    }
    for (uint32_t idx : {0u, 2u, 4u}) {
      EXPECT_EQ(state.ReadArrayElem(small_ids[3], idx).value(), init4w);
      EXPECT_EQ(state.ReadArrayElem(small_ids[1998], idx).value(), init4w);
    }
    // Zero-element array returns AllX on OOB read.
    EXPECT_TRUE(state.ReadArrayElem(small_ids[4], 0u).value().HasX());
  }

  // 2. Explicit ReserveSignals + ReserveArrays eliminates reallocations completely.
  {
    StateBuffer state;
    state.ReserveSignals(64u, 128u);
    state.ReserveArrays(100u, 100u * 3u * 64u);

    const SignalId s0 = state.AddSignal(64, false, true, Logic4::FromU64(64, 0x11223344ULL));
    const ArrayId a0 = state.AddArray(96, 64, false, true,
                                      Logic4::FromPlanes(96, false, {1u, 2u, 3u}, {0u, 0u, 0u}));
    ASSERT_TRUE(s0.IsValid() && a0.IsValid());
    const uint32_t* sig_ptr = state.ValWords().data();
    const uint32_t* arr_ptr = state.ArrayValWords().data();

    for (uint32_t i = 1u; i < 64u; ++i) {
      ASSERT_TRUE(state.AddSignal(64, false, true, Logic4::FromU64(64, i)).IsValid());
    }
    for (uint32_t i = 1u; i < 100u; ++i) {
      const Logic4 init96 = Logic4::FromPlanes(96, false, {i, i + 1u, i + 2u}, {0u, 0u, 0u});
      ASSERT_TRUE(state.AddArray(96, 64, false, true, init96).IsValid());
    }
    EXPECT_EQ(state.ValWords().data(), sig_ptr);
    EXPECT_EQ(state.ArrayValWords().data(), arr_ptr);
    EXPECT_EQ(state.ReadEffective(s0).value().ToU64(), 0x11223344ULL);
    const Logic4 expect_last = Logic4::FromPlanes(96, false, {99u, 100u, 101u}, {0u, 0u, 0u});
    EXPECT_EQ(state.ReadArrayElem(ArrayId(99u), 63u).value(), expect_last);
  }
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

TEST(DiagnosticTest, FrozenExitCodeContractAndFiltering) {
  EXPECT_EQ(static_cast<int>(ExitCode::kOk), 0);
  EXPECT_EQ(static_cast<int>(ExitCode::kCompile), 1);
  EXPECT_EQ(static_cast<int>(ExitCode::kRuntime), 2);
  EXPECT_EQ(static_cast<int>(ExitCode::kUsage), 3);
  EXPECT_EQ(static_cast<int>(ExitCode::kUnsupported), 4);
  EXPECT_EQ(static_cast<int>(ExitCode::kWatchdog), 5);

  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kCompile), ExitCode::kCompile);
  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kElaboration), ExitCode::kCompile);
  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kRuntime), ExitCode::kRuntime);
  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kInvalidOption), ExitCode::kUsage);
  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kIo), ExitCode::kUsage);
  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kUnsupportedConstruct), ExitCode::kUnsupported);
  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kTimeLimit), ExitCode::kWatchdog);
  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kMemoryBudgetExceeded), ExitCode::kWatchdog);
  EXPECT_EQ(ErrorCodeToExitCode(ErrorCode::kInternal), ExitCode::kWatchdog);

  // `-Werror` promotes warnings to errors unless suppressed by `-Wno-<id>`.
  DiagnosticFilter werror;
  werror.warnings_as_errors = true;
  DiagnosticBag bag_werr(werror);
  bag_werr.EmitWarning(DiagnosticCode::kPpRedefinedMacro, "macro 'FOO' redefined");
  EXPECT_TRUE(bag_werr.HasErrors());
  EXPECT_EQ(bag_werr.ErrorCount(), 1u);
  EXPECT_EQ(bag_werr.WarningCount(), 0u);
  EXPECT_TRUE(bag_werr.Diagnostics()[0].promoted_from_warning);
  EXPECT_EQ(bag_werr.DetermineExitCode(), ExitCode::kCompile);

  DiagnosticFilter suppressed = werror;
  suppressed.AddSuppress("macro-redefined");
  DiagnosticBag bag_sup(suppressed);
  bag_sup.EmitWarning(DiagnosticCode::kPpRedefinedMacro, "macro 'FOO' redefined");
  EXPECT_FALSE(bag_sup.HasErrors());
  EXPECT_EQ(bag_sup.SuppressedCount(), 1u);
  EXPECT_EQ(bag_sup.DetermineExitCode(), ExitCode::kOk);

  // Max-error truncation appends a single note.
  DiagnosticBag bag_cap;
  bag_cap.SetMaxErrors(2);
  bag_cap.EmitError(DiagnosticCode::kParseUnexpectedToken, "err 1");
  bag_cap.EmitError(DiagnosticCode::kParseUnexpectedToken, "err 2");
  bag_cap.EmitError(DiagnosticCode::kParseUnexpectedToken, "err 3");
  EXPECT_EQ(bag_cap.ErrorCount(), 2u);
  EXPECT_TRUE(bag_cap.Truncated());
  ASSERT_EQ(bag_cap.Size(), 3u);
  EXPECT_EQ(bag_cap.Diagnostics().back().severity, DiagnosticSeverity::kNote);
}

TEST(DiagnosticTest, HumanJsonAndSarifRenderersWithSnippetsCaretsAndMacroStack) {
  const std::vector<std::string> lines = {
      "`define INNER(v) assign y = bad_sig + (v);",
      "`define OUTER(v) `INNER(v)",
      "module top;",
      "  logic [7:0] data_out, y;",
      "  `OUTER(1)",
      "endmodule",
  };
  const SourceLookup lookup{
      .file_path = [](uint32_t fid) -> std::string_view { return fid == 1 ? "design.sv" : ""; },
      .line_text = [&lines](uint32_t fid, uint32_t line) -> std::string_view {
        if (fid == 1 && line >= 1 && line <= lines.size()) {
          return lines[line - 1];
        }
        return {};
      },
  };

  DiagnosticBag bag;
  Diagnostic d =
      Diagnostic::MakeError(DiagnosticCode::kElabUnknownIdent, "unknown identifier 'bad_sig'",
                            DiagnosticSpan{
                                .file_id = 1,
                                .file_path = "design.sv",
                                .line = 1,
                                .column = 29,
                                .length = 7,
                            })
          .WithSuggestions({"data_out"});
  const std::vector<MacroExpansionFrame> frames = {
      MacroExpansionFrame{
          .macro_name = "INNER",
          .call_site =
              {.file_id = 1, .file_path = "design.sv", .line = 2, .column = 18, .length = 6},
          .def_site = {.file_id = 1, .file_path = "design.sv", .line = 1, .column = 1, .length = 5},
      },
      MacroExpansionFrame{
          .macro_name = "OUTER",
          .call_site =
              {.file_id = 1, .file_path = "design.sv", .line = 5, .column = 3, .length = 6},
          .def_site = {.file_id = 1, .file_path = "design.sv", .line = 2, .column = 1, .length = 5},
      },
  };
  d.AttachMacroStack(frames);
  bag.Emit(std::move(d));

  const std::string human = RenderHuman(bag, lookup, false);
  EXPECT_NE(human.find("design.sv:1:29: error[E3005]: unknown identifier 'bad_sig'"),
            std::string::npos)
      << human;
  EXPECT_NE(human.find("~~~~~~^"), std::string::npos) << human;
  EXPECT_NE(human.find("help: did you mean 'data_out'?"), std::string::npos) << human;
  EXPECT_NE(human.find("in expansion of macro 'INNER'"), std::string::npos) << human;
  EXPECT_NE(human.find("in expansion of macro 'OUTER'"), std::string::npos) << human;

  // Validate JSON schema with yyjson.
  const std::string json_str = svpp::RenderJson(bag, lookup);
  yyjson_doc* jdoc = yyjson_read(json_str.data(), json_str.size(), 0);
  ASSERT_NE(jdoc, nullptr) << json_str;
  yyjson_val* jroot = yyjson_doc_get_root(jdoc);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(jroot, "schema")), "svpp.diagnostics/1");
  EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(jroot, "error_count")), 1u);
  yyjson_val* jdiags = yyjson_obj_get(jroot, "diagnostics");
  ASSERT_EQ(yyjson_arr_size(jdiags), 1u);
  yyjson_val* j0 = yyjson_arr_get_first(jdiags);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(j0, "code")), "E3005");
  EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(j0, "suggestions")), 1u);
  EXPECT_GE(yyjson_arr_size(yyjson_obj_get(j0, "notes")), 2u);
  yyjson_doc_free(jdoc);

  // Validate OASIS SARIF v2.1.0 schema with yyjson.
  const std::string sarif_str = svpp::RenderSarif(bag, lookup, "0.9.0");
  yyjson_doc* sdoc = yyjson_read(sarif_str.data(), sarif_str.size(), 0);
  ASSERT_NE(sdoc, nullptr) << sarif_str;
  yyjson_val* sroot = yyjson_doc_get_root(sdoc);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(sroot, "version")), "2.1.0");
  yyjson_val* runs = yyjson_obj_get(sroot, "runs");
  ASSERT_EQ(yyjson_arr_size(runs), 1u);
  yyjson_val* run0 = yyjson_arr_get_first(runs);
  yyjson_val* driver = yyjson_obj_get(yyjson_obj_get(run0, "tool"), "driver");
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(driver, "name")), "sv++");
  EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(driver, "rules")), 1u);
  yyjson_val* results = yyjson_obj_get(run0, "results");
  ASSERT_EQ(yyjson_arr_size(results), 1u);
  yyjson_val* res0 = yyjson_arr_get_first(results);
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(res0, "ruleId")), "E3005");
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(res0, "level")), "error");
  EXPECT_GE(yyjson_arr_size(yyjson_obj_get(res0, "relatedLocations")), 2u);
  yyjson_doc_free(sdoc);
}

TEST(StateBufferTest, LazyForcePlanesZeroAllocUntilFirstForce) {
  StateBuffer state;
  state.ReserveSignals(4u, 8u);
  const SignalId s1 = state.AddSignal(8, false, true, Logic4::FromU64(8, 0xA5u));
  const SignalId s2 = state.AddSignal(80, false, true, Logic4::AllX(80));
  const SignalId s3 = state.AddSignal(32, false, false, Logic4::FromU64(32, 0x12345678u, false));
  ASSERT_TRUE(s1.IsValid() && s2.IsValid() && s3.IsValid());

  // Force planes remain unallocated until first Force/ForceSlice call.
  EXPECT_TRUE(state.ForceMaskWords().empty());
  EXPECT_FALSE(state.HasAnyActiveForce());
  EXPECT_EQ(state.ForcedSignalCount(), 0u);
  EXPECT_FALSE(state.IsForced(s1));
  EXPECT_FALSE(state.Release(s1).value());
  EXPECT_FALSE(state.ReleaseSlice(s1, 0, 4).value());
  EXPECT_TRUE(state.ForceMaskWords().empty());

  auto cert = state.BuildLayoutCertificate();
  ASSERT_TRUE(cert.has_value()) << cert.error().Format();
  EXPECT_TRUE(cert->Covers(state));

  // Reads and deposits work cleanly with empty force planes.
  EXPECT_EQ(state.ReadEffective(s1).value().ToU64(), 0xA5u);
  EXPECT_EQ(state.ReadEffectiveBit(s1, 0), Bit4::kOne);
  EXPECT_EQ(state.ReadEffectiveBit(s1, 1), Bit4::kZero);
  EXPECT_TRUE(state.HasUnknown(s2));
  EXPECT_FALSE(state.HasUnknown(s1));
  EXPECT_EQ(state.ReadEffectiveWordUnchecked(s1).first, 0xA5u);
  EXPECT_TRUE(state.DepositWordUnchecked(s1, 0x5Au, 0x0Fu));
  EXPECT_EQ(state.ReadEffectiveWordUnchecked(s1), (std::pair<uint32_t, uint32_t>{0x5Au, 0x0Fu}));

  Logic4 prev;
  Logic4 next;
  ASSERT_TRUE(state.DepositWithChange(s1, Logic4::FromU64(8, 0x3Cu), prev, next).value());
  EXPECT_EQ(next.ToU64(), 0x3Cu);
  EXPECT_TRUE(state.ForceMaskWords().empty());

  // Copy/Sync between unforced buffers preserves empty force planes.
  state.EnableDirtyTracking(true);
  StateBuffer copy;
  copy.CopyAllPlanesFrom(state);
  EXPECT_TRUE(copy.ForceMaskWords().empty());
  EXPECT_EQ(copy, state);
  ASSERT_TRUE(state.Deposit(s3, Logic4::FromU64(32, 0xCAFEBABEu, false)).value());
  EXPECT_EQ(copy.SyncSignalPlanesFrom(state), 1u);
  EXPECT_TRUE(copy.ForceMaskWords().empty());
  EXPECT_EQ(copy, state);

  // First Force lazily allocates all 3 force planes and preserves 4-state semantics.
  const Logic4 force_4s = Logic4::FromWordPair(8, false, 0xF0u, 0x0Fu);  // upper=1, lower=X
  ASSERT_TRUE(state.Force(s1, force_4s).value());
  EXPECT_EQ(state.ForceMaskWords().size(), state.ValWords().size());
  EXPECT_TRUE(state.HasAnyActiveForce());
  EXPECT_TRUE(state.IsForced(s1));
  EXPECT_EQ(state.ForcedSignalCount(), 1u);
  EXPECT_EQ(state.ReadEffective(s1).value(), force_4s);
  EXPECT_EQ(state.ReadDriven(s1).value().ToU64(), 0x3Cu);
  EXPECT_TRUE(cert->Covers(state));

  // Sync from forced -> unforced allocates destination force planes accurately.
  EXPECT_EQ(copy.SyncSignalPlanesFrom(state), 1u);
  EXPECT_TRUE(copy.IsForced(s1));
  EXPECT_EQ(copy.ReadEffective(s1).value(), force_4s);
  EXPECT_EQ(copy, state);

  // Release restores driven value; empty and all-zero force planes compare equal.
  ASSERT_TRUE(state.Release(s1).value());
  EXPECT_FALSE(state.HasAnyActiveForce());
  EXPECT_FALSE(state.IsForced(s1));
  EXPECT_EQ(state.ReadEffective(s1).value().ToU64(), 0x3Cu);
  EXPECT_EQ(copy.SyncSignalPlanesFrom(state), 1u);
  EXPECT_FALSE(copy.IsForced(s1));

  StateBuffer fresh;
  fresh.CopySignalPlanesFrom(state);
  EXPECT_TRUE(fresh.ForceMaskWords().empty());
  EXPECT_FALSE(state.ForceMaskWords().empty());
  EXPECT_EQ(fresh, state);

  // Sync from unforced (empty force planes) -> forced destination clears destination forces.
  ASSERT_TRUE(copy.Force(s1, Logic4::FromU64(8, 0xFFu)).value());
  ASSERT_TRUE(copy.IsForced(s1));
  fresh.EnableDirtyTracking(true);
  ASSERT_TRUE(fresh.Deposit(s1, Logic4::FromU64(8, 0x11u)).value());
  (void)copy.SyncSignalPlanesFrom(fresh);
  EXPECT_FALSE(copy.IsForced(s1));
  EXPECT_EQ(copy.ReadEffective(s1).value().ToU64(), 0x11u);
}

TEST(StateBufferTest, LazyPerArrayBackingZeroAllocUntilFirstWrite) {
  StateBuffer buf;
  constexpr uint32_t kElems = 1'000'000u;
  const ArrayId big = buf.AddArray(32, kElems, false, true, Logic4::AllX(32));
  ASSERT_TRUE(big.IsValid());

  // Untouched 1M-word (4 MB/plane) array allocates zero backing words.
  EXPECT_TRUE(buf.ArrayValWords().empty());
  EXPECT_TRUE(buf.ArrayXzWords().empty());
  EXPECT_FALSE(buf.ArrayLayouts()[big.Index()].storage_allocated);

  auto cert = buf.BuildLayoutCertificate();
  ASSERT_TRUE(cert.has_value()) << cert.error().Format();
  EXPECT_TRUE(cert->Covers(buf));

  // O(1) reads return AllX without triggering allocation.
  for (uint32_t idx : {0u, 424242u, kElems - 1u}) {
    auto v = buf.ReadArrayElem(big, idx);
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(*v, Logic4::AllX(32));
  }
  EXPECT_TRUE(buf.ArrayValWords().empty());

  // Writing the init value itself is a no-op and does not allocate.
  EXPECT_FALSE(buf.WriteArrayElem(big, 123u, Logic4::AllX(32)).value());
  EXPECT_TRUE(buf.ArrayValWords().empty());

  // CopyAllPlanesFrom and SyncAllPlanesFrom preserve lazy backing on untouched arrays.
  buf.EnableDirtyTracking(true);
  StateBuffer preponed;
  preponed.CopyAllPlanesFrom(buf);
  EXPECT_TRUE(preponed.ArrayValWords().empty());
  EXPECT_EQ(preponed.ReadArrayElem(big, 0u).value(), Logic4::AllX(32));
  EXPECT_EQ(preponed, buf);

  // Add a small eagerly-allocated array AFTER the lazy array to test out-of-order materialization.
  const ArrayId small = buf.AddArray(32, 4u, false, true, Logic4::FromU64(32, 0x11223344u));
  ASSERT_TRUE(small.IsValid());
  EXPECT_EQ(buf.ArrayValWords().size(), 4u);
  preponed.CopyAllPlanesFrom(buf);
  EXPECT_EQ(preponed.ArrayValWords().size(), 4u);
  buf.ResetDirtyTracking();

  // First non-default write to `big` materializes backing cleanly; unwritten entries stay AllX.
  const Logic4 written = Logic4::FromU64(32, 0xDEADBEEFu);
  ASSERT_TRUE(buf.WriteArrayElem(big, 424242u, written).value());
  EXPECT_TRUE(buf.ArrayLayouts()[big.Index()].storage_allocated);
  EXPECT_EQ(buf.ArrayValWords().size(), 4u + kElems);
  EXPECT_EQ(buf.ReadArrayElem(big, 424242u).value(), written);
  EXPECT_EQ(buf.ReadArrayElem(big, 0u).value(), Logic4::AllX(32));
  EXPECT_EQ(buf.ReadArrayElem(big, 424241u).value(), Logic4::AllX(32));
  EXPECT_EQ(buf.ReadArrayElem(big, kElems - 1u).value(), Logic4::AllX(32));
  EXPECT_EQ(buf.ReadArrayElem(small, 2u).value().ToU64(), 0x11223344u);

  // Layout certificate succeeds even when lazy array materialized after small array.
  auto cert_after = buf.BuildLayoutCertificate();
  ASSERT_TRUE(cert_after.has_value()) << cert_after.error().Format();
  EXPECT_TRUE(cert_after->Covers(buf));

  // SyncAllPlanesFrom propagates first materialization and subsequent incremental element writes.
  (void)preponed.SyncAllPlanesFrom(buf, true);
  EXPECT_EQ(preponed, buf);
  EXPECT_EQ(preponed.ReadArrayElem(big, 424242u).value(), written);

  const Logic4 written2 = Logic4::FromU64(32, 0x13579BDFu);
  ASSERT_TRUE(buf.WriteArrayElem(big, 7u, written2).value());
  (void)preponed.SyncAllPlanesFrom(buf, true);
  EXPECT_EQ(preponed, buf);
  EXPECT_EQ(preponed.ReadArrayElem(big, 7u).value(), written2);
  EXPECT_EQ(preponed.ReadArrayElem(big, 424242u).value(), written);
  EXPECT_EQ(preponed.ReadArrayElem(big, 8u).value(), Logic4::AllX(32));

  // Unallocated lazy arrays with identical geometry but different init values must sync cleanly.
  StateBuffer lazy_x;
  StateBuffer lazy_z;
  const ArrayId ax = lazy_x.AddArray(32, 2048u, false, true, Logic4::AllX(32));
  const ArrayId az = lazy_z.AddArray(32, 2048u, false, true, Logic4::Zero(32));
  ASSERT_TRUE(ax.IsValid() && az.IsValid());
  lazy_x.EnableDirtyTracking(true);
  lazy_z.CopyAllPlanesFrom(lazy_x);
  EXPECT_EQ(lazy_z, lazy_x);
  EXPECT_EQ(lazy_z.ReadArrayElem(az, 0u).value(), Logic4::AllX(32));

  StateBuffer lazy_zero_src;
  (void)lazy_zero_src.AddArray(32, 2048u, false, true, Logic4::Zero(32));
  lazy_zero_src.EnableDirtyTracking(true);
  lazy_zero_src.ResetDirtyTracking();
  (void)lazy_z.SyncAllPlanesFrom(lazy_zero_src, true);
  EXPECT_EQ(lazy_z, lazy_zero_src);
  EXPECT_EQ(lazy_z.ReadArrayElem(az, 0u).value(), Logic4::Zero(32));

  // Allocated-but-all-zero force planes on src must still clear stale dst forces outside dirty set.
  StateBuffer fsrc;
  StateBuffer fdst;
  const SignalId fs0 = fsrc.AddSignal(32, false, true, Logic4::FromU64(32, 1u));
  const SignalId fs1 = fsrc.AddSignal(32, false, true, Logic4::FromU64(32, 2u));
  (void)fdst.AddSignal(32, false, true, Logic4::FromU64(32, 1u));
  (void)fdst.AddSignal(32, false, true, Logic4::FromU64(32, 2u));
  fsrc.EnableDirtyTracking(true);
  ASSERT_TRUE(fsrc.Force(fs0, Logic4::FromU64(32, 99u)).has_value());
  ASSERT_TRUE(fsrc.Release(fs0).has_value());
  ASSERT_FALSE(fsrc.ForceMaskWords().empty());
  ASSERT_FALSE(fsrc.HasAnyActiveForce());
  fsrc.ResetDirtyTracking();
  ASSERT_TRUE(fdst.Force(fs1, Logic4::FromU64(32, 77u)).has_value());
  (void)fdst.SyncSignalPlanesFrom(fsrc);
  EXPECT_FALSE(fdst.HasAnyActiveForce());
  EXPECT_FALSE(fdst.IsForced(fs1));
  EXPECT_EQ(fdst.ReadEffectiveWordUnchecked(fs1).first, 2u);
  ASSERT_TRUE(fdst.Force(fs0, Logic4::FromU64(32, 55u)).has_value());
  EXPECT_FALSE(fdst.IsForced(fs1));
  EXPECT_EQ(fdst.ReadEffective(fs1).value().ToU64(), 2u);
}

}  // namespace
}  // namespace svpp
