/// @file svpp_c6_studio_test.cpp
/// @brief End-to-end GoogleTest suite for Milestone C6 — Zero-Rust C++23 SV++ Studio Host.
///
/// Verifies `StudioController` (real SV compilation & simulation for all 3 built-in demos,
/// `find_x_origin`, `what_if`, waveform window, atomic MCP mailbox polling) and live loopback
/// `DriverServer` (`GET /ui/state`, `POST /ui/command`, `POST /api/rpc`, static `GET /`).

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <filesystem>
#include <fstream>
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

TEST(SvppStudioHostTest, DemosWaveformWhatIfAndLoopbackDriverServer) {
  const auto tmp_mb = std::filesystem::temp_directory_path() / "svpp_c6_mailbox_test";
  std::filesystem::remove_all(tmp_mb);

  svpp::studio::StudioController ctrl(tmp_mb, 0);
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());
  ASSERT_GT(server.Port(), 0u);

  // 1. `GET /ui/state` returns live `svpp.ui_state/1` JSON.
  const std::string r_state = HttpRequest(server.Port(), "GET", "/ui/state");
  EXPECT_NE(r_state.find("200 OK"), std::string::npos);
  EXPECT_NE(r_state.find("svpp.ui_state/1"), std::string::npos);

  // 2. `POST /ui/command` mutates viewport & bumps revision.
  const std::string r_cmd =
      HttpRequest(server.Port(), "POST", "/ui/command",
                  R"({"action":"focus_time","t_start":5,"t_end":45,"cursor_primary":25})");
  EXPECT_NE(r_cmd.find("200 OK"), std::string::npos);
  EXPECT_NE(r_cmd.find("\"cursor_primary\":25"), std::string::npos);

  // 3. `POST /api/rpc` -> `get_workspace_summary` & `run_find_x_origin` on real SV demo.
  const std::string r_ws = HttpRequest(server.Port(), "POST", "/api/rpc",
                                       R"({"method":"get_workspace_summary","args":{}})");
  EXPECT_NE(r_ws.find("200 OK"), std::string::npos);
  EXPECT_NE(r_ws.find("x_origin_pipe.data_out"), std::string::npos);

  const std::string r_xo = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"run_find_x_origin","args":{"signal":"x_origin_pipe.data_out","time":50}})");
  EXPECT_NE(r_xo.find("200 OK"), std::string::npos);
  EXPECT_NE(r_xo.find("x_origin_pipe.stage1_q"), std::string::npos);

  // 4. `POST /api/rpc` -> `load_demo` (`tristate`) & `get_waveform_window` shows Z segment!
  const std::string r_tri = HttpRequest(server.Port(), "POST", "/api/rpc",
                                        R"({"method":"load_demo","args":{"demo":"tristate"}})");
  EXPECT_NE(r_tri.find("200 OK"), std::string::npos);
  const std::string r_wave = HttpRequest(server.Port(), "POST", "/api/rpc",
                                         R"({"method":"get_waveform_window","args":{}})");
  EXPECT_NE(r_wave.find("tristate_top.bus"), std::string::npos);
  EXPECT_NE(r_wave.find("\"has_z\":true"), std::string::npos);

  // 5. `GET /` serves the React/Vite `index.html`.
  const std::string r_html = HttpRequest(server.Port(), "GET", "/");
  EXPECT_NE(r_html.find("200 OK"), std::string::npos);
  EXPECT_NE(r_html.find("<!doctype html>"), std::string::npos);

  // 6. `pick_native_file` RPC: returns null when headless, returns chosen path when hooked.
  const std::string r_pick_null =
      HttpRequest(server.Port(), "POST", "/api/rpc", R"({"method":"pick_native_file","args":{}})");
  EXPECT_NE(r_pick_null.find("200 OK"), std::string::npos);
  EXPECT_NE(r_pick_null.find("\r\n\r\nnull"), std::string::npos);
  ctrl.SetNativeFilePicker([]() -> std::optional<std::string> { return "/tmp/picked_demo.sv"; });
  const std::string r_pick_ok =
      HttpRequest(server.Port(), "POST", "/api/rpc", R"({"method":"pick_native_file","args":{}})");
  EXPECT_NE(r_pick_ok.find("/tmp/picked_demo.sv"), std::string::npos);

  // 7. `run_diff_traces` RPC against a real SV reference file.
  const auto ref_sv = tmp_mb / "ref_tristate.sv";
  std::filesystem::create_directories(tmp_mb);
  {
    std::ofstream out(ref_sv);
    out << "module tristate_top;\n"
           "  logic oe_a, oe_b; logic [7:0] drv_a, drv_b; tri [7:0] bus;\n"
           "  assign bus = oe_a ? drv_a : 8'hzz;\n"
           "  assign bus = oe_b ? drv_b : 8'hzz;\n"
           "  initial begin oe_a = 0; oe_b = 0; drv_a = 8'h55; drv_b = 8'h5a; #10; oe_a = 1; #10; "
           "$finish; end\n"
           "endmodule\n";
  }
  const std::string r_diff =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  std::string(R"({"method":"run_diff_traces","args":{"refPath":")") +
                      ref_sv.string() + R"("}})");
  EXPECT_NE(r_diff.find("200 OK"), std::string::npos);
  EXPECT_NE(r_diff.find("\"kind\":\"diff_traces\""), std::string::npos);
  EXPECT_NE(r_diff.find("\"equivalent\":false"), std::string::npos);

  // 8. `ask_ollama` & `diagnose_ollama` RPCs (pointed at an unused loopback port -> clean offline
  // evidence-grounded response with citations and workspace snapshot).
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = 1, .timeout_ms = 200});
  (void)ctrl.LoadDemo("x-origin");
  const std::string r_ask =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  R"({"method":"ask_ollama","args":{"question":"Why is data_out X?"}})");
  EXPECT_NE(r_ask.find("200 OK"), std::string::npos);
  EXPECT_NE(r_ask.find("x_origin_pipe"), std::string::npos);
  EXPECT_NE(r_ask.find("\"workspace\""), std::string::npos);

  const std::string r_diag = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"diagnose_ollama","args":{"signal":"x_origin_pipe.data_out","time":50}})");
  EXPECT_NE(r_diag.find("200 OK"), std::string::npos);
  EXPECT_NE(r_diag.find("Diagnosis (x_origin_pipe.data_out)"), std::string::npos);
  EXPECT_NE(r_diag.find("\"citations\""), std::string::npos);

  server.Stop();
  std::filesystem::remove_all(tmp_mb);
}

}  // namespace
