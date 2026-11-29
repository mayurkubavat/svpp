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
                        std::string_view body = "") {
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
  const std::string r_greet =
      HttpRequest(server.Port(), "POST", "/api/wcp", R"({"type":"greeting","version":"0"})");
  EXPECT_NE(r_greet.find("200 OK"), std::string::npos);
  EXPECT_NE(r_greet.find("\"server\":\"svpp-studio\""), std::string::npos);
  EXPECT_NE(r_greet.find("set_item_color"), std::string::npos);

  // 2. WCP remove_items + recursive add_items on scope `x_origin_pipe`.
  const std::string r_rm = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"remove_items","ids":["x_origin_pipe.data_out"]})");
  EXPECT_NE(r_rm.find("200 OK"), std::string::npos);

  const std::string r_add = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"add_items","items":["x_origin_pipe"],"recursive":true})");
  EXPECT_NE(r_add.find("200 OK"), std::string::npos);
  EXPECT_NE(r_add.find("x_origin_pipe.data_out"), std::string::npos);

  // 3. WCP get_item_info returns width + formatted SV value.
  const std::string r_info = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"get_item_info","ids":["x_origin_pipe.stage1_q"]})");
  EXPECT_NE(r_info.find("200 OK"), std::string::npos);
  EXPECT_NE(r_info.find("\"name\":\"stage1_q\""), std::string::npos);

  // 4. WCP cursor_set + focus_range + set_item_color.
  const std::string r_cur =
      HttpRequest(server.Port(), "POST", "/api/wcp",
                  R"({"type":"command","command":"cursor_set","timestamp":30,"secondary":50})");
  EXPECT_NE(r_cur.find("200 OK"), std::string::npos);
  EXPECT_NE(r_cur.find("\"timestamp\":30"), std::string::npos);

  const std::string r_rng =
      HttpRequest(server.Port(), "POST", "/api/wcp",
                  R"({"type":"command","command":"focus_range","start":10,"end":55})");
  EXPECT_NE(r_rng.find("200 OK"), std::string::npos);
  EXPECT_NE(r_rng.find("\"start\":10"), std::string::npos);

  const std::string r_col = HttpRequest(
      server.Port(), "POST", "/api/wcp",
      R"({"type":"command","command":"set_item_color","id":"x_origin_pipe.data_out","color":"emerald"})");
  EXPECT_NE(r_col.find("200 OK"), std::string::npos);
  EXPECT_NE(r_col.find("\"color\":\"emerald\""), std::string::npos);

  // 5. Hot-reload preserves watched signals and C1/C2 cursors!
  const std::string r_reload =
      HttpRequest(server.Port(), "POST", "/api/wcp", R"({"type":"command","command":"reload"})");
  EXPECT_NE(r_reload.find("200 OK"), std::string::npos);
  EXPECT_NE(r_reload.find("\"event\":\"waveforms_loaded\""), std::string::npos);

  const std::string ui_body = HttpBody(HttpRequest(server.Port(), "GET", "/ui/state"));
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
  const std::string r_loads = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"trace_active_loads","args":{"signal":"x_origin_pipe.stage1_q","time":50}})");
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
  const std::string ui_after = HttpBody(HttpRequest(server.Port(), "GET", "/ui/state"));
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

}  // namespace
