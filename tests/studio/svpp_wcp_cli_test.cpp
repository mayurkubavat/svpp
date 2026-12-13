/// @file svpp_wcp_cli_test.cpp
/// @brief End-to-end GoogleTest suite for Phase 3A/3B:
///   - Waveform Control Protocol v0 (`POST /api/wcp`)
///   - Workspace hot-reload preserving watched signals & cursors
///   - Verdi-class active downstream load tracing (`trace_active_loads` -> `svpp.loads/1`)
///   - Real compiled `sv++ studio` remote CLI driving a live loopback `DriverServer`

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <yyjson.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

#include "driver_server.hpp"
#include "studio_controller.hpp"

namespace {

std::string HttpRequest(uint16_t port, std::string_view method, std::string_view path,
                        std::string_view body = "", std::string_view token = "") {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return {};
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return {};
  }
  std::string req;
  req += std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n";
  req += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
  if (!token.empty()) {
    req += "X-SVPP-Token: " + std::string(token) + "\r\n";
  }
  req += "Content-Type: application/json\r\n";
  req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  req += "Connection: close\r\n\r\n";
  req += body;
  (void)::send(fd, req.data(), req.size(), 0);

  std::string resp;
  std::array<char, 4096> buf{};
  while (true) {
    const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
    if (n <= 0) {
      break;
    }
    resp.append(buf.data(), static_cast<size_t>(n));
  }
  ::close(fd);
  return resp;
}

std::string HttpBody(const std::string& raw) {
  const size_t pos = raw.find("\r\n\r\n");
  return pos == std::string::npos ? raw : raw.substr(pos + 4);
}

struct CmdOutput {
  int exit_code = -1;
  std::string stdout_text;
};

CmdOutput RunStudioCli(uint16_t port, std::string_view args) {
  const std::string cmd = std::string("\"") + SVPP_CLI_BIN_PATH + "\" studio --port " +
                          std::to_string(port) + " " + std::string(args);
  CmdOutput out;
  FILE* pipe = ::popen(cmd.c_str(), "r");
  if (pipe == nullptr) {
    return out;
  }
  std::array<char, 2048> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
    out.stdout_text += buf.data();
  }
  const int status = ::pclose(pipe);
  if (WIFEXITED(status)) {
    out.exit_code = WEXITSTATUS(status);
  }
  return out;
}

TEST(SvppStudioPhase3Test, WcpProtocolAndHotReloadPreservesState) {
  const auto tmp_mb = std::filesystem::temp_directory_path() / "svpp_phase3_wcp_mailbox";
  std::filesystem::remove_all(tmp_mb);

  svpp::studio::StudioController ctrl(tmp_mb, 0);
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());
  ASSERT_GT(server.Port(), 0u);

  // 1. WCP greeting advertises supported v0 command set.
  const std::string tok = server.AuthToken();
  const std::string r_greet =
      HttpRequest(server.Port(), "POST", "/api/wcp", R"({"type":"greeting","version":"0"})", tok);
  EXPECT_NE(r_greet.find("200 OK"), std::string::npos);
  EXPECT_NE(r_greet.find("\"server\":\"svpp-studio\""), std::string::npos);
  EXPECT_NE(r_greet.find("set_item_color"), std::string::npos);

  // 2. WCP remove_items + recursive add_items on scope `x_origin_pipe`.
  const std::string r_rm = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"remove_items","ids":["x_origin_pipe.data_out"]})", tok);
  EXPECT_NE(r_rm.find("200 OK"), std::string::npos);

  const std::string r_add = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"add_items","items":["x_origin_pipe"],"recursive":true})",
      tok);
  EXPECT_NE(r_add.find("200 OK"), std::string::npos);
  EXPECT_NE(r_add.find("x_origin_pipe.data_out"), std::string::npos);

  // 3. WCP get_item_info returns width + formatted SV value.
  const std::string r_info = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"get_item_info","ids":["x_origin_pipe.stage1_q"]})", tok);
  EXPECT_NE(r_info.find("200 OK"), std::string::npos);
  EXPECT_NE(r_info.find("\"name\":\"stage1_q\""), std::string::npos);

  // 4. WCP cursor_set + focus_range + set_item_color.
  const std::string r_cur = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"cursor_set","timestamp":30,"secondary":50})", tok);
  EXPECT_NE(r_cur.find("200 OK"), std::string::npos);
  EXPECT_NE(r_cur.find("\"timestamp\":30"), std::string::npos);

  const std::string r_rng =
      HttpRequest(server.Port(), "POST", "/api/wcp",
                  R"({"type":"command","command":"focus_range","start":10,"end":55})", tok);
  EXPECT_NE(r_rng.find("200 OK"), std::string::npos);
  EXPECT_NE(r_rng.find("\"start\":10"), std::string::npos);

  const std::string r_col = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"set_item_color","id":"x_origin_pipe.data_out","color":"emerald"})",
      tok);
  EXPECT_NE(r_col.find("200 OK"), std::string::npos);
  EXPECT_NE(r_col.find("\"color\":\"emerald\""), std::string::npos);

  // 5. Hot-reload preserves watched signals and C1/C2 cursors!
  const std::string r_reload = HttpRequest(server.Port(), "POST", "/api/wcp",
                                           R"({"type":"command","command":"reload"})", tok);
  EXPECT_NE(r_reload.find("200 OK"), std::string::npos);
  EXPECT_NE(r_reload.find("\"event\":\"waveforms_loaded\""), std::string::npos);

  const std::string ui_body = HttpBody(HttpRequest(server.Port(), "GET", "/ui/state", "", tok));
  EXPECT_NE(ui_body.find("\"cursor_primary\":30"), std::string::npos);
  EXPECT_NE(ui_body.find("\"cursor_secondary\":50"), std::string::npos);
  EXPECT_NE(ui_body.find("x_origin_pipe.data_out"), std::string::npos);

  server.Stop();
  std::filesystem::remove_all(tmp_mb);
}

TEST(SvppStudioPhase3Test, TraceActiveLoadsAndRemoteStudioCli) {
  const auto tmp_mb = std::filesystem::temp_directory_path() / "svpp_phase3_cli_mailbox";
  std::filesystem::remove_all(tmp_mb);

  svpp::studio::StudioController ctrl(tmp_mb, 0);
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());
  ASSERT_GT(server.Port(), 0u);

  // 1. Direct RPC `trace_active_loads` finds downstream fan-out of `stage1_q` -> `stage2_q`.
  const std::string tok = server.AuthToken();
  const std::string r_loads = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"trace_active_loads","args":{"signal":"x_origin_pipe.stage1_q","time":50}})",
      tok);
  EXPECT_NE(r_loads.find("200 OK"), std::string::npos);
  EXPECT_NE(r_loads.find("\"schema\":\"svpp.loads/1\""), std::string::npos);
  EXPECT_NE(r_loads.find("x_origin_pipe.stage2_q"), std::string::npos);

  // 2. Compiled `sv++ studio status` connects to loopback server and returns valid JSON.
  const CmdOutput st_out = RunStudioCli(server.Port(), "status");
  EXPECT_EQ(st_out.exit_code, 0) << st_out.stdout_text;
  yyjson_doc* st_doc = yyjson_read(st_out.stdout_text.data(), st_out.stdout_text.size(), 0);
  ASSERT_NE(st_doc, nullptr) << st_out.stdout_text;
  yyjson_doc_free(st_doc);

  // 3. `sv++ studio cursor 25 --c2 45 --zoom 10:55` mutates live UI state.
  const CmdOutput cur_out = RunStudioCli(server.Port(), "cursor 25 --c2 45 --zoom 10:55");
  EXPECT_EQ(cur_out.exit_code, 0) << cur_out.stdout_text;
  const std::string ui_after = HttpBody(HttpRequest(server.Port(), "GET", "/ui/state", "", tok));
  EXPECT_NE(ui_after.find("\"cursor_primary\":25"), std::string::npos);
  EXPECT_NE(ui_after.find("\"cursor_secondary\":45"), std::string::npos);
  EXPECT_NE(ui_after.find("\"t_start\":10"), std::string::npos);
  EXPECT_NE(ui_after.find("\"t_end\":55"), std::string::npos);

  // 4. `sv++ studio loads x_origin_pipe.stage1_q --time 50` returns downstream loads JSON.
  const CmdOutput loads_out = RunStudioCli(server.Port(), "loads x_origin_pipe.stage1_q --time 50");
  EXPECT_EQ(loads_out.exit_code, 0) << loads_out.stdout_text;
  EXPECT_NE(loads_out.stdout_text.find("svpp.loads/1"), std::string::npos);
  EXPECT_NE(loads_out.stdout_text.find("x_origin_pipe.stage2_q"), std::string::npos);

  // 5. `sv++ studio color`, `reload`, `zoom fit`, and `sim reset` / `sim run-end`.
  const CmdOutput col_out = RunStudioCli(server.Port(), "color x_origin_pipe.data_out cyan");
  EXPECT_EQ(col_out.exit_code, 0) << col_out.stdout_text;
  EXPECT_NE(col_out.stdout_text.find("\"color\":\"cyan\""), std::string::npos);

  const CmdOutput rel_out = RunStudioCli(server.Port(), "reload");
  EXPECT_EQ(rel_out.exit_code, 0) << rel_out.stdout_text;

  const CmdOutput fit_out = RunStudioCli(server.Port(), "zoom fit");
  EXPECT_EQ(fit_out.exit_code, 0) << fit_out.stdout_text;

  const CmdOutput rst_out = RunStudioCli(server.Port(), "sim reset");
  EXPECT_EQ(rst_out.exit_code, 0) << rst_out.stdout_text;

  const CmdOutput run_out = RunStudioCli(server.Port(), "sim run-end");
  EXPECT_EQ(run_out.exit_code, 0) << run_out.stdout_text;

  server.Stop();
  std::filesystem::remove_all(tmp_mb);
}

TEST(SvppStudioPhase3Test, Phase3CRewindSimCompareUvmAndVerifyPatch) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_phase3c_test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);

  svpp::studio::StudioController ctrl(tmp_dir / "mb", 0);
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());
  ASSERT_GT(server.Port(), 0u);

  // 1. Live `sv++ studio rewind 25` restores deterministically to t=25 — even after
  //    prior reset/step/run_to_end cycles have populated checkpoints & drained event queues!
  EXPECT_EQ(RunStudioCli(server.Port(), "sim reset").exit_code, 0);
  EXPECT_EQ(RunStudioCli(server.Port(), "sim step-time").exit_code, 0);
  EXPECT_EQ(RunStudioCli(server.Port(), "sim run-end").exit_code, 0);
  const CmdOutput rew_out = RunStudioCli(server.Port(), "rewind 25");
  EXPECT_EQ(rew_out.exit_code, 0) << rew_out.stdout_text;
  EXPECT_NE(rew_out.stdout_text.find("\"schema\":\"svpp.rewind/1\""), std::string::npos);
  EXPECT_NE(rew_out.stdout_text.find("\"current_time\":25"), std::string::npos);

  // Restore full run before checking UVM & Verify Patch.
  EXPECT_EQ(RunStudioCli(server.Port(), "sim run-end").exit_code, 0);

  // 2. Live `sv++ studio uvm` returns topology, objections & RAL mirror-drift report.
  const CmdOutput uvm_out = RunStudioCli(server.Port(), "uvm");
  EXPECT_EQ(uvm_out.exit_code, 0) << uvm_out.stdout_text;
  EXPECT_NE(uvm_out.stdout_text.find("\"schema\":\"svpp.uvm/1\""), std::string::npos);
  EXPECT_NE(uvm_out.stdout_text.find("\"ral_registers\""), std::string::npos);
  EXPECT_NE(uvm_out.stdout_text.find("\"mismatch\":true"), std::string::npos);

  // 3. Closed-loop `verify_rtl_patch`: broken syntax -> FAIL receipt.
  const std::string tok = server.AuthToken();
  const std::string fail_patch = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"verify_rtl_patch","args":{"path":"demo/x_origin_pipe.sv","source":"module broken(;; endmodule"}})",
      tok);
  EXPECT_NE(fail_patch.find("200 OK"), std::string::npos);
  EXPECT_NE(fail_patch.find("\"verdict\":\"FAIL\""), std::string::npos);
  EXPECT_NE(fail_patch.find("\"compile_ok\":false"), std::string::npos);

  // 4. Closed-loop `verify_rtl_patch`: clean X-free fixed SV -> PASS receipt with
  // x_eliminated=true.
  const std::string good_sv =
      "module x_origin_pipe; logic clk = 0; logic rst_n = 0; logic [7:0] data_in = 8'h12; "
      "logic [7:0] stage1_q = 8'h0; logic [7:0] stage2_q = 8'h0; logic [7:0] data_out = 8'h0; "
      "always #5 clk = ~clk; "
      "always_ff @(posedge clk) begin if (!rst_n) begin stage1_q <= 8'h0; stage2_q <= 8'h0; "
      "data_out <= 8'h0; end else begin stage1_q <= data_in; stage2_q <= stage1_q; "
      "data_out <= stage2_q; end end "
      "initial begin #12 rst_n = 1; #60 $finish; end endmodule";
  const std::string pass_patch = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      std::string(
          R"({"method":"verify_rtl_patch","args":{"path":"demo/x_origin_pipe.sv","source":")") +
          good_sv + R"("}})",
      tok);
  EXPECT_NE(pass_patch.find("200 OK"), std::string::npos);
  EXPECT_NE(pass_patch.find("\"verdict\":\"PASS\""), std::string::npos);
  EXPECT_NE(pass_patch.find("\"compile_ok\":true"), std::string::npos);
  EXPECT_NE(pass_patch.find("\"x_eliminated\":true"), std::string::npos);

  // 5. SimCompare Diff Overlay: compare golden clean SV against active X-bugged demo.
  const auto golden_path = tmp_dir / "golden_clean.sv";
  {
    FILE* f = std::fopen(golden_path.c_str(), "wb");
    ASSERT_NE(f, nullptr);
    std::fwrite(good_sv.data(), 1, good_sv.size(), f);
    std::fclose(f);
  }
  const std::string diff_res =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  std::string(R"({"method":"run_diff_traces","args":{"refPath":")") +
                      golden_path.string() + R"("}})",
                  tok);
  EXPECT_NE(diff_res.find("200 OK"), std::string::npos);

  const std::string ov_res = HttpRequest(server.Port(), "POST", "/api/rpc",
                                         R"({"method":"get_diff_overlay","args":{}})", tok);
  EXPECT_NE(ov_res.find("200 OK"), std::string::npos);
  EXPECT_NE(ov_res.find("\"schema\":\"svpp.diff_overlay/1\""), std::string::npos);
  EXPECT_NE(ov_res.find("\"spans\":["), std::string::npos);

  const std::string clr_res = HttpRequest(server.Port(), "POST", "/api/rpc",
                                          R"({"method":"clear_diff_overlay","args":{}})", tok);
  EXPECT_NE(clr_res.find("\"mismatch_count\":0"), std::string::npos);

  server.Stop();
  std::filesystem::remove_all(tmp_dir);
}

}  // namespace
