/// @file svpp_c4_test.cpp
/// @brief End-to-end GoogleTest suite for Milestone C4:
///   - `libs/svpp_wavedb`: 5 `svpp.evidence/1` seams, 4-stage compaction, VCD round-trip
///   - `libs/svpp_query`: `TraceIndex`, `RunWhatIf`, `ActionJournal`, `SyncUiFromEvidence`
///   - `libs/svpp_mcp`: stdio JSON-RPC 2.0 server across all 25 tools + HITL decision flow
///   - `libs/svpp_ai`: loopback-only policy, `/api/tags` router fallback, mock Ollama server

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>

#include "svpp/ai/ollama.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/mcp/server.hpp"
#include "svpp/query/query.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

TEST(SvppWaveDbTest, FiveEvidenceSeamsCompactionAndVcdRoundTrip) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] src;
      logic [7:0] mid;
      logic [7:0] dst;

      assign mid = src ^ 8'h0F;
      assign dst = mid + 8'd1;

      initial begin
        src = 8'h10;
        #5;
        src = 8'hxx;
        #5;
        src = 8'h20;
        #5;
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("xprop.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto tmp_vcd = std::filesystem::temp_directory_path() / "svpp_c4_roundtrip.vcd";
  svpp::sim::RunOptions opts;
  opts.vcd_path = tmp_vcd;

  svpp::wavedb::WaveDb live_db;
  svpp::wavedb::WaveDbRecorder recorder(live_db, *design);
  svpp::sim::Kernel kernel(*design, opts);
  recorder.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&recorder);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // Seam 1: inspect_state at t=5 (all three signals contain X).
  const auto insp = live_db.InspectState(5, "top.*");
  EXPECT_EQ(insp.total_matched, 3u);
  bool found_dst_x = false;
  for (const auto& s : insp.signals) {
    if (s.path == "top.dst") {
      found_dst_x = s.has_x && (s.xz_bit_count == 8u);
    }
  }
  EXPECT_TRUE(found_dst_x);

  // Seam 2: active_driver_cone traces `top.dst` -> `top.mid` -> `top.src`.
  const auto cone = live_db.ActiveDriverCone("top.dst", 5, 4);
  ASSERT_GE(cone.cone.size(), 3u);
  EXPECT_EQ(cone.cone[0].signal, "top.dst");

  // Seam 3: find_x_origin traces `top.dst` X at t=5 back to root-cause `top.src` at t=5.
  const auto xorig = live_db.FindXOrigin("top.dst", 5, 6);
  ASSERT_TRUE(xorig.x_origin_signal.has_value());
  EXPECT_EQ(*xorig.x_origin_signal, "top.src");
  ASSERT_TRUE(xorig.x_origin_time.has_value());
  EXPECT_EQ(*xorig.x_origin_time, 5u);

  // Seam 4: query_wave_window + 4-stage compaction under tight byte budget.
  const auto win = live_db.QueryWaveWindow("top.*", 0, 15);
  EXPECT_EQ(win.series.size(), 3u);
  const std::string full_json = win.ToJson(8192);
  const std::string tight_json = win.ToJson(200);
  EXPECT_NE(full_json.find("\"schema\":\"svpp.evidence/1\""), std::string::npos);
  EXPECT_LE(tight_json.size(), full_json.size());

  // Seam 5: VCD round-trip + diff_traces matches live_db!
  auto vcd_db = svpp::wavedb::WaveDb::LoadVcd(tmp_vcd);
  ASSERT_TRUE(vcd_db.has_value()) << vcd_db.error().Format();
  const auto diff_ok = svpp::wavedb::WaveDb::DiffTraces(live_db, *vcd_db, "top.*");
  EXPECT_FALSE(diff_ok.first_divergence_time.has_value()) << diff_ok.summary;
  std::filesystem::remove(tmp_vcd);
}

TEST(SvppWaveDbTest, BranchDecisionProvenanceInConeAndXOrigin) {
  constexpr std::string_view kSv = R"sv(
    module pipe_br;
      logic clk, rst_n;
      logic [1:0] mode;
      logic [7:0] stage1_q, data_out;

      initial begin clk = 0; rst_n = 0; mode = 2'd1; end
      always #5 clk = ~clk;

      always @(posedge clk) begin
        if (!rst_n) begin
          data_out <= 8'h00;
        end else begin
          case (mode)
            2'd1: data_out <= stage1_q;
            default: data_out <= 8'hAA;
          endcase
        end
      end

      initial begin
        #12; rst_n = 1;
        #20; $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("pipe_br.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::wavedb::WaveDb db;
  svpp::wavedb::WaveDbRecorder rec(db, *design);
  svpp::sim::Kernel kernel(*design);
  rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&rec);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // At t=25, `data_out` became X via `if (!rst_n)` (taken=false) and `case (mode)` (arm 0).
  const auto cone = db.ActiveDriverCone("pipe_br.data_out", 25, 4);
  ASSERT_FALSE(cone.cone.empty());
  const auto& root = cone.cone[0];
  EXPECT_EQ(root.signal, "pipe_br.data_out");
  ASSERT_GE(root.branches.size(), 2u);
  EXPECT_EQ(root.branches[0].kind, "if");
  EXPECT_EQ(root.branches[0].condition, "!rst_n");
  EXPECT_FALSE(root.branches[0].taken);
  EXPECT_NE(root.branches[0].loc.find("pipe_br.sv:"), std::string::npos);
  EXPECT_EQ(root.branches[1].kind, "case");
  EXPECT_EQ(root.branches[1].condition, "mode");
  EXPECT_TRUE(root.branches[1].taken);
  EXPECT_EQ(root.branches[1].arm_index, 0);

  const std::string cone_json = cone.ToJson();
  EXPECT_NE(cone_json.find("\"branches\":["), std::string::npos) << cone_json;
  EXPECT_NE(cone_json.find("\"condition\":\"!rst_n\""), std::string::npos) << cone_json;

  // FindXOrigin also carries branch provenance along the X propagation chain!
  const auto xo = db.FindXOrigin("pipe_br.data_out", 25, 6);
  ASSERT_FALSE(xo.cone.empty());
  EXPECT_FALSE(xo.cone[0].branches.empty());
  EXPECT_NE(xo.ToJson().find("\"branches\":["), std::string::npos);
}

TEST(SvppQueryTest, TraceIndexWhatIfJournalAndUiSync) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic clk;
      logic en;
      logic [7:0] cnt;

      initial begin clk = 0; en = 1; cnt = 0; end
      always #5 clk = ~clk;
      always @(posedge clk) begin
        if (en) cnt <= cnt + 8'd1;
      end
      initial begin
        #30;
        $display("CNT=%0d", cnt);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("whatif.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Baseline vs speculative `force top.en = 1'b0`.
  auto rep = svpp::query::RunWhatIf(
      *design,
      {svpp::query::WhatIfMutation{
          .signal_path = "top.en", .value_literal = "1'b0", .is_force = true}},
      40);
  ASSERT_TRUE(rep.has_value()) << rep.error().Format();
  EXPECT_EQ(rep->baseline_stdout, "CNT=3\n");
  EXPECT_EQ(rep->mutated_stdout, "CNT=0\n");
  EXPECT_FALSE(rep->signal_diffs.empty());

  // TraceIndex + ActionJournal + SyncUiFromEvidence.
  svpp::wavedb::WaveDb db;
  svpp::wavedb::WaveDbRecorder rec(db, *design);
  svpp::sim::Kernel k(*design);
  rec.CaptureInitial(k.State());
  k.SetPhaseHook(&rec);
  ASSERT_TRUE(k.Run().has_value());

  const svpp::query::TraceIndex idx(db);
  const auto edge = idx.FindEdge("top.clk", svpp::query::EdgeQueryKind::kPosedge, 1);
  ASSERT_TRUE(edge.has_value());
  EXPECT_EQ(edge->time, 5u);

  svpp::query::ActionJournal journal;
  journal.Record(5, "force", "top.en", "1'b0");
  EXPECT_NE(journal.ExportJson().find("svpp.journal/1"), std::string::npos);

  svpp::HeadlessUiBridge ui;
  svpp::query::SyncUiFromEvidence(ui, db.ActiveDriverCone("top.cnt", 15));
  EXPECT_FALSE(ui.Snapshot().highlighted_cone.empty());
  EXPECT_FALSE(ui.Snapshot().annotations.empty());
}

TEST(SvppMcpTest, FullJsonRpcLifecycleAndHitlDecisions) {
  svpp::mcp::McpServer server;

  auto r_init = server.HandleLine(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  ASSERT_TRUE(r_init.has_value());
  EXPECT_NE(r_init->find("\"name\":\"svpp\""), std::string::npos);

  auto r_list = server.HandleLine(R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
  ASSERT_TRUE(r_list.has_value());
  EXPECT_NE(r_list->find("find_x_origin"), std::string::npos);
  EXPECT_NE(r_list->find("ui_wait_decision"), std::string::npos);
  EXPECT_NE(r_list->find("what_if"), std::string::npos);

  auto r_open = server.HandleLine(
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"session_open","arguments":{"source":"module top; logic [7:0] a, b; assign b = a + 8'd1; initial begin a = 8'd5; #5; a = 8'hxx; #5; $finish; end endmodule"}}})");
  ASSERT_TRUE(r_open.has_value());
  EXPECT_NE(r_open->find("sess-1"), std::string::npos);

  auto r_run = server.HandleLine(
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"sim_run","arguments":{"session_id":"sess-1"}}})");
  ASSERT_TRUE(r_run.has_value());
  EXPECT_NE(r_run->find("end_time"), std::string::npos);

  auto r_x = server.HandleLine(
      R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"find_x_origin","arguments":{"session_id":"sess-1","signal":"top.b","time":5}}})");
  ASSERT_TRUE(r_x.has_value());
  EXPECT_NE(r_x->find("top.a"), std::string::npos);

  // HITL decision propose -> resolve -> wait.
  auto r_prop = server.HandleLine(
      R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"ui_propose_decision","arguments":{"title":"Fix X?","summary":"Force top.a=0","options":[{"id":"fix","label":"Force 0"}]}}})");
  ASSERT_TRUE(r_prop.has_value());
  auto r_res = server.HandleLine(
      R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"ui_resolve_decision","arguments":{"decision_id":1,"option_id":"fix"}}})");
  ASSERT_TRUE(r_res.has_value());
  auto r_wait = server.HandleLine(
      R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"ui_wait_decision","arguments":{"decision_id":1,"timeout_ms":50}}})");
  ASSERT_TRUE(r_wait.has_value());
  EXPECT_NE(r_wait->find("resolved"), std::string::npos);
}

TEST(SvppAiTest, LoopbackEnforcementAndMockOllamaWorkflows) {
  // 1. Strictly refuses non-loopback hosts!
  svpp::ai::OllamaClient remote(svpp::ai::OllamaEndpoint{.host = "api.openai.com", .port = 443});
  EXPECT_FALSE(remote.ValidateLoopback().has_value());

  // 2. Spin up an ephemeral local mock Ollama HTTP server on 127.0.0.1:0.
  const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(listen_fd, 0);
  int opt = 1;
  (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
  ASSERT_EQ(::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
  ASSERT_EQ(::listen(listen_fd, 4), 0);

  sockaddr_in bound{};
  socklen_t blen = sizeof(bound);
  ASSERT_EQ(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&bound), &blen), 0);
  const uint16_t port = ntohs(bound.sin_port);

  std::thread mock_server([listen_fd]() {
    for (int req_i = 0; req_i < 2; ++req_i) {
      const int cfd = ::accept(listen_fd, nullptr, nullptr);
      if (cfd < 0) {
        break;
      }
      char buf[4096]{};
      const ssize_t n = ::recv(cfd, buf, sizeof(buf) - 1, 0);
      const std::string req(buf, n > 0 ? static_cast<size_t>(n) : 0u);
      std::string body;
      if (req.find("GET /api/tags") != std::string::npos) {
        body = R"({"models":[{"name":"gemma3:4b"},{"name":"qwen2.5-coder:14b"}]})";
      } else {
        body = R"({"response":"Root cause: top.src injected X at t=5 (xprop.sv:10)."})";
      }
      const std::string resp =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      (void)::send(cfd, resp.data(), resp.size(), 0);
      ::close(cfd);
    }
    ::close(listen_fd);
  });

  svpp::ai::AiCompanion companion(svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = port});
  svpp::wavedb::EvidencePacket pkt;
  pkt.kind = svpp::wavedb::EvidenceKind::kFindXOrigin;
  pkt.query_time = 5;
  pkt.query = "top.dst";
  pkt.x_origin_signal = "top.src";
  pkt.x_origin_time = 5;
  pkt.summary = "earliest X origin traces to top.src at t=5";

  auto diag = companion.DiagnoseFromEvidence(pkt);
  mock_server.join();

  ASSERT_TRUE(diag.has_value()) << diag.error().Format();
  EXPECT_TRUE(diag->selection.fallback_used);
  EXPECT_EQ(diag->selection.resolved, "qwen2.5-coder:14b");
  EXPECT_NE(diag->analysis.find("top.src"), std::string::npos);
}

TEST(SvppMcpTest, ForceDepositBreakpointAndWaveWriteFstTools) {
  svpp::mcp::McpServer server;

  auto r_list = server.HandleLine(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
  ASSERT_TRUE(r_list.has_value());
  EXPECT_NE(r_list->find("sim_force"), std::string::npos);
  EXPECT_NE(r_list->find("sim_release"), std::string::npos);
  EXPECT_NE(r_list->find("sim_deposit"), std::string::npos);
  EXPECT_NE(r_list->find("sim_breakpoint"), std::string::npos);
  EXPECT_NE(r_list->find("wave_write_fst"), std::string::npos);

  auto r_open = server.HandleLine(
      R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"session_open","arguments":{"source":"module top; logic clk = 0; logic [7:0] cnt = 0; always #5 clk = ~clk; always @(posedge clk) cnt <= cnt + 8'd1; initial #50 $finish; endmodule"}}})");
  ASSERT_TRUE(r_open.has_value());
  EXPECT_NE(r_open->find("sess-1"), std::string::npos);

  // Add watchpoint on top.cnt == 8'd2 and time breakpoint @35.
  auto r_bp1 = server.HandleLine(
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sim_breakpoint","arguments":{"session_id":"sess-1","action":"add","kind":"watch","signal":"top.cnt","value":"8'd2"}}})");
  ASSERT_TRUE(r_bp1.has_value());
  EXPECT_NE(r_bp1->find(R"(\"id\":1)"), std::string::npos) << *r_bp1;

  auto r_run1 = server.HandleLine(
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"sim_run","arguments":{"session_id":"sess-1"}}})");
  ASSERT_TRUE(r_run1.has_value());
  EXPECT_NE(r_run1->find("watchpoint"), std::string::npos) << *r_run1;
  EXPECT_NE(r_run1->find(R"(\"end_time\":15)"), std::string::npos) << *r_run1;

  // Force top.cnt to 0xAA, step, verify forced value persists, then release & deposit.
  auto r_frc = server.HandleLine(
      R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"sim_force","arguments":{"session_id":"sess-1","path":"top.cnt","value":"8'haa"}}})");
  ASSERT_TRUE(r_frc.has_value());
  EXPECT_NE(r_frc->find(R"(\"forced\":true)"), std::string::npos) << *r_frc;

  auto r_step = server.HandleLine(
      R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"sim_step","arguments":{"session_id":"sess-1","delta_time":10}}})");
  ASSERT_TRUE(r_step.has_value());

  auto r_rd1 = server.HandleLine(
      R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"signal_read","arguments":{"session_id":"sess-1","path":"top.cnt"}}})");
  ASSERT_TRUE(r_rd1.has_value());
  EXPECT_NE(r_rd1->find("aa"), std::string::npos) << *r_rd1;

  auto r_rel = server.HandleLine(
      R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"sim_release","arguments":{"session_id":"sess-1","path":"top.cnt"}}})");
  ASSERT_TRUE(r_rel.has_value());
  EXPECT_NE(r_rel->find(R"(\"forced\":false)"), std::string::npos) << *r_rel;

  auto r_dep = server.HandleLine(
      R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"sim_deposit","arguments":{"session_id":"sess-1","path":"top.cnt","value":"8'h33"}}})");
  ASSERT_TRUE(r_dep.has_value());
  auto r_rd2 = server.HandleLine(
      R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"signal_read","arguments":{"session_id":"sess-1","path":"top.cnt"}}})");
  ASSERT_TRUE(r_rd2.has_value());
  EXPECT_NE(r_rd2->find("33"), std::string::npos) << *r_rd2;

  // Remove breakpoint, list breakpoints, write FST and reload it via WaveDb::LoadFst!
  auto r_rm = server.HandleLine(
      R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"sim_breakpoint","arguments":{"session_id":"sess-1","action":"remove","id":1}}})");
  ASSERT_TRUE(r_rm.has_value());
  auto r_bplist = server.HandleLine(
      R"({"jsonrpc":"2.0","id":12,"method":"tools/call","params":{"name":"sim_breakpoint","arguments":{"session_id":"sess-1","action":"list"}}})");
  ASSERT_TRUE(r_bplist.has_value());
  EXPECT_NE(r_bplist->find(R"(\"breakpoints\":[])"), std::string::npos) << *r_bplist;

  const auto fst_out = std::filesystem::temp_directory_path() / "svpp_mcp_wave_test.fst";
  std::filesystem::remove(fst_out);
  const std::string write_req =
      std::string(
          R"({"jsonrpc":"2.0","id":13,"method":"tools/call","params":{"name":"wave_write_fst","arguments":{"session_id":"sess-1","path":")") +
      fst_out.string() + R"("}}})";
  auto r_fst = server.HandleLine(write_req);
  ASSERT_TRUE(r_fst.has_value());
  EXPECT_NE(r_fst->find(R"(\"ok\":true)"), std::string::npos) << *r_fst;
  ASSERT_TRUE(std::filesystem::exists(fst_out));

  auto loaded = svpp::wavedb::WaveDb::LoadFst(fst_out);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_TRUE(loaded->FindSignal("top.cnt").has_value());
  std::filesystem::remove(fst_out);
}

TEST(WaveDbTimescaleDeltaTest, VcdTimescaleAndDeltaTransitionsAtTime) {
  // 1. Direct WaveDb delta-cycle transitions ordering at a single timestamp.
  svpp::wavedb::WaveDb db;
  const auto s_a = db.AddSignal("top.a", 1, false);
  const auto s_b = db.AddSignal("top.b", 8, false);
  db.SetTimeunitExp(-9);
  db.SetTimescaleExp(-12);
  EXPECT_EQ(db.TimeunitExp(), -9);
  EXPECT_EQ(db.TimescaleExp(), -12);

  db.RecordTransition(s_a, 10, 0, svpp::Logic4::FromU64(1, 0));
  db.RecordTransition(s_b, 10, 1, svpp::Logic4::FromU64(8, 0x12));
  db.RecordTransition(s_a, 10, 2, svpp::Logic4::FromU64(1, 1));
  db.RecordTransition(s_b, 20, 0, svpp::Logic4::FromU64(8, 0x34));

  const auto at10 = db.TransitionsAtTime(10);
  ASSERT_EQ(at10.size(), 3u);
  EXPECT_EQ(at10[0].path, "top.a");
  EXPECT_EQ(at10[0].delta, 0u);
  EXPECT_EQ(at10[1].path, "top.b");
  EXPECT_EQ(at10[1].delta, 1u);
  EXPECT_EQ(at10[2].path, "top.a");
  EXPECT_EQ(at10[2].delta, 2u);

  const auto filtered = db.TransitionsAtTime(10, {"top.b"});
  ASSERT_EQ(filtered.size(), 1u);
  EXPECT_EQ(filtered[0].path, "top.b");
  EXPECT_EQ(filtered[0].delta, 1u);

  // 2. VCD `$timescale 10ps $end` parsing sets both timeunit & timeprecision exponents.
  const auto vcd_path = std::filesystem::temp_directory_path() / "svpp_timescale_vcd_test.vcd";
  {
    std::ofstream out(vcd_path);
    out << "$timescale\n  10ps\n$end\n"
           "$scope module top $end\n"
           "$var wire 1 ! clk $end\n"
           "$upscope $end\n"
           "$enddefinitions $end\n"
           "#0\n0!\n#5\n1!\n";
  }
  auto vcd_db = svpp::wavedb::WaveDb::LoadVcd(vcd_path);
  ASSERT_TRUE(vcd_db.has_value()) << vcd_db.error().Format();
  EXPECT_EQ(vcd_db->TimescaleExp(), -11);
  EXPECT_EQ(vcd_db->TimeunitExp(), -11);
  std::filesystem::remove(vcd_path);

  // 3. IEEE 1364 two-token `$timescale 10 ps $end` (Verilator / Icarus / VCS style).
  const auto vcd2_path = std::filesystem::temp_directory_path() / "svpp_timescale_vcd2_test.vcd";
  {
    std::ofstream out(vcd2_path);
    out << "$timescale 10 ps $end\n"
           "$scope module top $end\n"
           "$var wire 1 ! clk $end\n"
           "$upscope $end\n"
           "$enddefinitions $end\n"
           "#0\n0!\n#5\n1!\n";
  }
  auto vcd2_db = svpp::wavedb::WaveDb::LoadVcd(vcd2_path);
  ASSERT_TRUE(vcd2_db.has_value()) << vcd2_db.error().Format();
  EXPECT_EQ(vcd2_db->TimescaleExp(), -11);
  EXPECT_EQ(vcd2_db->TimeunitExp(), -11);
  std::filesystem::remove(vcd2_path);
}

TEST(SvppQueryTest, RecoveringOutlineVfsSnapshotSourceSpanAndCallSite) {
  // 1. Stage virtual header + source with mid-edit syntax error, inactive `ifdef` branch,
  //    and macro-expanded declaration in an immutable `sv::VfsSnapshot`.
  sv::VfsOverlay vfs;
  vfs.SetFile("inc/macros.svh",
              "`define DECL_SIG(NAME) logic [7:0] NAME;\n"
              "`define LOG_WRAP(MSG) $display(\"%s\", MSG);\n");
  constexpr std::string_view kEditedSv =
      "`include \"macros.svh\"\n"
      "module broken_mid_edit;\n"
      "  logic [3:0] bad_expr = ;\n"
      "endmodule\n"
      "module healthy_top;\n"
      "`ifdef DISABLED_FEATURE\n"
      "  logic [7:0] inactive_sig;\n"
      "`endif\n"
      "  `DECL_SIG(macro_bus)\n"
      "  function automatic int add_one(input int v);\n"
      "    return v + 1;\n"
      "  endfunction\n"
      "endmodule\n";
  vfs.SetFile("src/top.sv", std::string(kEditedSv));
  const auto snap = vfs.Freeze(1);

  svpp::query::SourceOutlineOptions opts;
  opts.include_dirs = {"inc"};
  opts.vfs = snap;
  const svpp::query::SourceOutlineResult outline =
      svpp::query::AnalyzeSourceOutline("src/top.sv", "", opts);

  // Mid-edit error is reported, yet `ParseTokensRecovering()` still yields `healthy_top`!
  EXPECT_TRUE(outline.had_errors);
  EXPECT_GE(outline.diagnostics.ErrorCount(), 1u);
  ASSERT_GE(outline.inactive_ranges.size(), 1u);
  EXPECT_EQ(outline.inactive_ranges[0].start_line, 7u);
  EXPECT_EQ(outline.inactive_ranges[0].end_line, 7u);

  const svpp::query::SourceOutlineNode* healthy = nullptr;
  for (const auto& n : outline.nodes) {
    if (n.kind == "module" && n.name == "healthy_top") {
      healthy = &n;
      break;
    }
  }
  ASSERT_NE(healthy, nullptr);
  EXPECT_TRUE(healthy->span.IsKnown());
  EXPECT_EQ(healthy->span.start.line, 5u);
  EXPECT_GE(healthy->span.end.line, 13u);
  EXPECT_GT(healthy->span.end_offset, healthy->span.start_offset);

  const svpp::query::SourceOutlineNode* macro_var = nullptr;
  const svpp::query::SourceOutlineNode* add_fn = nullptr;
  for (const auto& ch : healthy->children) {
    if (ch.name == "macro_bus") {
      macro_var = &ch;
    } else if (ch.name == "add_one") {
      add_fn = &ch;
    }
  }
  ASSERT_NE(macro_var, nullptr);
  // `ResolveCallSiteLoc` maps `DECL_SIG(macro_bus)` back to line 9 in `src/top.sv` (not
  // macros.svh).
  EXPECT_EQ(macro_var->call_site_loc.line, 9u);
  ASSERT_NE(add_fn, nullptr);
  EXPECT_EQ(add_fn->type_detail, "int");
  EXPECT_TRUE(add_fn->span.IsKnown());

  const std::string json = svpp::query::ExportSourceOutlineJson(outline);
  EXPECT_NE(json.find("\"schema\":\"svpp.outline/1\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"healthy_top\""), std::string::npos) << json;
  EXPECT_NE(json.find("\"inactive_ranges\":[{"), std::string::npos) << json;

  // 2. Macro call-site attribution in `WaveDb` driver cone (`loc.HasExpansion()` -> user site).
  constexpr std::string_view kMacroSimSv = R"sv(
`define DRIVE_PIPE(OUT_SIG, IN_SIG) \
  always_comb OUT_SIG = IN_SIG + 8'd1;
module top;
  logic [7:0] a;
  logic [7:0] b;
  `DRIVE_PIPE(b, a)
  initial begin
    a = 8'h10;
    #5;
    a = 8'hxx;
    #5;
    $finish;
  end
endmodule
)sv";
  auto design = svpp::frontend::CompileString("macro_site.sv", std::string(kMacroSimSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::wavedb::WaveDb db;
  svpp::wavedb::WaveDbRecorder rec(db, *design);
  svpp::sim::Kernel k(*design);
  rec.CaptureInitial(k.State());
  k.SetPhaseHook(&rec);
  ASSERT_TRUE(k.Run().has_value());
  const auto cone = db.ActiveDriverCone("top.b", 5, 4);
  ASSERT_FALSE(cone.cone.empty());
  EXPECT_EQ(cone.cone[0].source_loc, "macro_site.sv:7");
}

}  // namespace
