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

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "driver_server.hpp"
#include "studio_controller.hpp"
#include "studio_source_index.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

std::string HttpRequest(uint16_t port, std::string_view method, std::string_view path,
                        std::string_view body = "", std::string_view token = "",
                        std::string_view extra_headers = "",
                        std::string_view content_type = "application/json",
                        std::string_view host_override = "") {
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
  req +=
      "Host: " +
      (host_override.empty() ? ("127.0.0.1:" + std::to_string(port)) : std::string(host_override)) +
      "\r\n";
  if (!token.empty()) {
    req += "X-SVPP-Token: " + std::string(token) + "\r\n";
  }
  if (!extra_headers.empty()) {
    req += std::string(extra_headers);
  }
  if (!content_type.empty()) {
    req += "Content-Type: " + std::string(content_type) + "\r\n";
  }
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

  std::filesystem::path dist_dir = SVPP_STUDIO_DIST_DIR;
  if (!std::filesystem::exists(dist_dir / "index.html")) {
    dist_dir = tmp_mb / "dist";
    std::filesystem::create_directories(dist_dir);
    std::ofstream html(dist_dir / "index.html");
    html << "<!doctype html><html><body>SV++ Studio Test Fixture</body></html>\n";
  }

  svpp::studio::StudioController ctrl(tmp_mb, 0);
  svpp::studio::DriverServer server(ctrl, dist_dir, 0);
  ASSERT_TRUE(server.Start().has_value());
  ASSERT_GT(server.Port(), 0u);

  // 1. `GET /ui/state` returns live `svpp.ui_state/1` JSON.
  const std::string tok = server.AuthToken();
  ASSERT_FALSE(tok.empty());
  const std::string r_state = HttpRequest(server.Port(), "GET", "/ui/state", "", tok);
  EXPECT_NE(r_state.find("200 OK"), std::string::npos);
  EXPECT_NE(r_state.find("svpp.ui_state/1"), std::string::npos);

  // 2. `POST /ui/command` mutates viewport & bumps revision.
  const std::string r_cmd =
      HttpRequest(server.Port(), "POST", "/ui/command",
                  R"({"action":"focus_time","t_start":5,"t_end":45,"cursor_primary":25})", tok);
  EXPECT_NE(r_cmd.find("200 OK"), std::string::npos);
  EXPECT_NE(r_cmd.find("\"cursor_primary\":25"), std::string::npos);

  // 3. `POST /api/rpc` -> `get_workspace_summary` & `run_find_x_origin` on real SV demo.
  const std::string r_ws = HttpRequest(server.Port(), "POST", "/api/rpc",
                                       R"({"method":"get_workspace_summary","args":{}})", tok);
  EXPECT_NE(r_ws.find("200 OK"), std::string::npos);
  EXPECT_NE(r_ws.find("x_origin_pipe.data_out"), std::string::npos);

  const std::string r_xo = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"run_find_x_origin","args":{"signal":"x_origin_pipe.data_out","time":50}})",
      tok);
  EXPECT_NE(r_xo.find("200 OK"), std::string::npos);
  EXPECT_NE(r_xo.find("x_origin_pipe.stage1_q"), std::string::npos);

  // 4. `POST /api/rpc` -> `load_demo` (`tristate`) & `get_waveform_window` shows Z segment!
  const std::string r_tri =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  R"({"method":"load_demo","args":{"demo":"tristate"}})", tok);
  EXPECT_NE(r_tri.find("200 OK"), std::string::npos);
  const std::string r_wave = HttpRequest(server.Port(), "POST", "/api/rpc",
                                         R"({"method":"get_waveform_window","args":{}})", tok);
  EXPECT_NE(r_wave.find("tristate_top.bus"), std::string::npos);
  EXPECT_NE(r_wave.find("\"has_z\":true"), std::string::npos);

  // 5. `GET /` serves the React/Vite `index.html` with injected per-launch auth token.
  const std::string r_html = HttpRequest(server.Port(), "GET", "/");
  EXPECT_NE(r_html.find("200 OK"), std::string::npos);
  EXPECT_NE(r_html.find("<!doctype html>"), std::string::npos);
  EXPECT_NE(r_html.find(tok), std::string::npos);

  // 6. `pick_native_file` RPC: returns null when headless, returns chosen path when hooked.
  const std::string r_pick_null = HttpRequest(server.Port(), "POST", "/api/rpc",
                                              R"({"method":"pick_native_file","args":{}})", tok);
  EXPECT_NE(r_pick_null.find("200 OK"), std::string::npos);
  EXPECT_NE(r_pick_null.find("\r\n\r\nnull"), std::string::npos);
  ctrl.SetNativeFilePicker([]() -> std::optional<std::string> { return "/tmp/picked_demo.sv"; });
  const std::string r_pick_ok = HttpRequest(server.Port(), "POST", "/api/rpc",
                                            R"({"method":"pick_native_file","args":{}})", tok);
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
                      ref_sv.string() + R"("}})",
                  tok);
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
                  R"({"method":"ask_ollama","args":{"question":"Why is data_out X?"}})", tok);
  EXPECT_NE(r_ask.find("200 OK"), std::string::npos);
  EXPECT_NE(r_ask.find("x_origin_pipe"), std::string::npos);
  EXPECT_NE(r_ask.find("\"workspace\""), std::string::npos);

  const std::string r_diag = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"diagnose_ollama","args":{"signal":"x_origin_pipe.data_out","time":50}})", tok);
  EXPECT_NE(r_diag.find("200 OK"), std::string::npos);
  EXPECT_NE(r_diag.find("Diagnosis (x_origin_pipe.data_out)"), std::string::npos);
  EXPECT_NE(r_diag.find("\"citations\""), std::string::npos);

  server.Stop();
  std::filesystem::remove_all(tmp_mb);
}

TEST(SvppStudioHostTest, TimescaleMetadataAndDeltaCyclesRpc) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_t4_timescale_delta_test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);

  const auto sv_path = tmp_dir / "ts_delta.sv";
  {
    std::ofstream out(sv_path);
    out << "`timescale 1ns / 1ps\n"
           "module ts_delta;\n"
           "  logic a, b, c;\n"
           "  assign b = a;\n"
           "  assign c = b;\n"
           "  initial begin\n"
           "    a = 1'b0;\n"
           "    #10;\n"
           "    a = 1'b1;\n"
           "    #10;\n"
           "    $finish;\n"
           "  end\n"
           "endmodule\n";
  }

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ASSERT_TRUE(ctrl.LoadFile(sv_path, 50'000).has_value());

  const auto ws_res = ctrl.DispatchRpc("get_workspace_summary", "{}");
  ASSERT_TRUE(ws_res.has_value());
  EXPECT_NE(ws_res->find("\"timeunit_exp\":-9"), std::string::npos) << *ws_res;
  EXPECT_NE(ws_res->find("\"timeprecision_exp\":-12"), std::string::npos) << *ws_res;
  EXPECT_NE(ws_res->find("\"time_precision_step\":1"), std::string::npos) << *ws_res;
  EXPECT_NE(ws_res->find("\"time_unit_label\":\"ps\""), std::string::npos) << *ws_res;
  EXPECT_NE(ws_res->find("\"timescale_str\":\"1ns / 1ps\""), std::string::npos) << *ws_res;

  // Focus C1 at t=10000ps (10ns) where a -> b -> c propagate across zero-time delta cycles.
  ASSERT_TRUE(ctrl.ApplyUiCommandJson(
                      R"({"action":"focus_time","t_start":0,"t_end":20000,"cursor_primary":10000})")
                  .has_value());

  const auto wave_res = ctrl.DispatchRpc("get_waveform_window", "{}");
  ASSERT_TRUE(wave_res.has_value());
  EXPECT_NE(wave_res->find("\"timeunit_exp\":-9"), std::string::npos) << *wave_res;
  EXPECT_NE(wave_res->find("\"timeprecision_exp\":-12"), std::string::npos) << *wave_res;
  EXPECT_NE(wave_res->find("\"timescale_str\":\"1ns / 1ps\""), std::string::npos) << *wave_res;
  EXPECT_NE(wave_res->find("\"delta_cycles\":["), std::string::npos) << *wave_res;
  EXPECT_NE(wave_res->find("ts_delta.a"), std::string::npos) << *wave_res;
  EXPECT_NE(wave_res->find("ts_delta.c"), std::string::npos) << *wave_res;

  const auto dc_res = ctrl.DispatchRpc("get_delta_cycles", R"({"time":10000})");
  ASSERT_TRUE(dc_res.has_value());
  EXPECT_NE(dc_res->find("\"time\":10000"), std::string::npos) << *dc_res;
  EXPECT_NE(dc_res->find("\"timescale_str\":\"1ns / 1ps\""), std::string::npos) << *dc_res;
  EXPECT_NE(dc_res->find("\"transitions\":["), std::string::npos) << *dc_res;
  EXPECT_NE(dc_res->find("\"delta\":"), std::string::npos) << *dc_res;

  std::filesystem::remove_all(tmp_dir);
}

TEST(SvppStudioHostTest, DriverServerRejectsMissingAuthAndWildcardCors) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_driver_csrf_hardening_test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());
  ASSERT_GT(server.Port(), 0u);
  ASSERT_GE(server.AuthToken().size(), 32u);

  const auto victim_file = tmp_dir / "csrf_pwned.txt";
  const std::string save_body =
      std::string(R"({"path":")") + victim_file.string() + R"(","content":"owned"})";

  // 1. Unauthenticated POST /rpc/save_text_file is rejected with 403 and no wildcard CORS.
  const std::string r_noauth = HttpRequest(server.Port(), "POST", "/rpc/save_text_file", save_body);
  EXPECT_NE(r_noauth.find("403 Forbidden"), std::string::npos) << r_noauth;
  EXPECT_EQ(r_noauth.find("Access-Control-Allow-Origin: *"), std::string::npos);
  EXPECT_FALSE(std::filesystem::exists(victim_file));

  // 2. Unauthenticated POST /api/rpc is rejected with 403 and no wildcard CORS.
  const std::string r_api_noauth = HttpRequest(server.Port(), "POST", "/api/rpc",
                                               R"({"method":"get_workspace_summary","args":{}})");
  EXPECT_NE(r_api_noauth.find("403 Forbidden"), std::string::npos) << r_api_noauth;
  EXPECT_EQ(r_api_noauth.find("Access-Control-Allow-Origin: *"), std::string::npos);

  // 3. Cross-origin Origin: https://evil.example is rejected with 403 even with valid token.
  const std::string r_evil_origin =
      HttpRequest(server.Port(), "POST", "/rpc/save_text_file", save_body, server.AuthToken(),
                  "Origin: https://evil.example\r\n");
  EXPECT_NE(r_evil_origin.find("403 Forbidden"), std::string::npos) << r_evil_origin;
  EXPECT_EQ(r_evil_origin.find("Access-Control-Allow-Origin"), std::string::npos);
  EXPECT_FALSE(std::filesystem::exists(victim_file));

  // 4. Cross-origin OPTIONS preflight is rejected with 403 and no wildcard CORS.
  const std::string r_opts = HttpRequest(server.Port(), "OPTIONS", "/rpc/save_text_file", "", "",
                                         "Origin: https://evil.example\r\n");
  EXPECT_NE(r_opts.find("403 Forbidden"), std::string::npos) << r_opts;
  EXPECT_EQ(r_opts.find("Access-Control-Allow-Origin"), std::string::npos);

  // 5. Simple-CORS text/plain POST to /api/rpc is rejected with 415 even with valid token.
  const std::string r_ct = HttpRequest(server.Port(), "POST", "/api/rpc",
                                       R"({"method":"get_workspace_summary","args":{}})",
                                       server.AuthToken(), "", "text/plain");
  EXPECT_NE(r_ct.find("415 Unsupported Media Type"), std::string::npos) << r_ct;
  EXPECT_EQ(r_ct.find("Access-Control-Allow-Origin: *"), std::string::npos);

  // 6. Non-loopback Host header (DNS rebinding) is rejected with 403.
  const std::string r_host = HttpRequest(
      server.Port(), "POST", "/api/rpc", R"({"method":"get_workspace_summary","args":{}})",
      server.AuthToken(), "", "application/json", "evil.example:7474");
  EXPECT_NE(r_host.find("403 Forbidden"), std::string::npos) << r_host;

  // 7. Path traversal ('..') in save_text_file is rejected even when authenticated.
  const std::string trav_body = std::string(R"({"path":")") +
                                (tmp_dir / ".." / "svpp_traversal_escape.txt").string() +
                                R"(","content":"escape"})";
  const std::string r_trav =
      HttpRequest(server.Port(), "POST", "/rpc/save_text_file", trav_body, server.AuthToken());
  EXPECT_NE(r_trav.find("400 Bad Request"), std::string::npos) << r_trav;
  EXPECT_FALSE(std::filesystem::exists(tmp_dir / ".." / "svpp_traversal_escape.txt"));

  // 8. Valid same-origin request with Authorization: Bearer <token> succeeds and echoes ONLY
  //    exact same-origin (never `*`).
  const std::string same_origin = "http://127.0.0.1:" + std::to_string(server.Port());
  const std::string r_ok = HttpRequest(
      server.Port(), "POST", "/api/rpc", R"({"method":"get_workspace_summary","args":{}})", "",
      "Origin: " + same_origin + "\r\nAuthorization: Bearer " + server.AuthToken() + "\r\n");
  EXPECT_NE(r_ok.find("200 OK"), std::string::npos) << r_ok;
  EXPECT_NE(r_ok.find("Access-Control-Allow-Origin: " + same_origin), std::string::npos) << r_ok;
  EXPECT_EQ(r_ok.find("Access-Control-Allow-Origin: *"), std::string::npos);

  server.Stop();
  std::filesystem::remove_all(tmp_dir);
}

class SourceAttachmentTest : public ::testing::Test {
 protected:
  std::filesystem::path dir;

  void SetUp() override {
    auto pattern = (std::filesystem::temp_directory_path() / "svpp_sources_XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    dir = std::filesystem::canonical(pattern);
  }
  void TearDown() override {
    if (!dir.empty()) {
      std::filesystem::remove_all(dir);
    }
  }
};

TEST_F(SourceAttachmentTest, FilelistIncludesQuotedNestedAndLibraryInputs) {
  std::filesystem::create_directory(dir / "sub dir");
  std::ofstream(dir / "top.sv") << "module top; endmodule\n";
  std::ofstream(dir / "a lib.v") << "module lib; endmodule\n";
  std::ofstream(dir / "sub dir" / "child one.sv") << "module child; endmodule\n";
  std::ofstream(dir / "sub dir" / "sources.f") << R"("child one.sv" ../top.sv)";
  std::ofstream(dir / "root.f") << R"(-Werror +SEED=1 top.sv -F "sub dir/sources.f" -v "a lib.v")";
  const auto files = svpp::studio::SourceCodeIndex::CollectFiles(dir / "root.f");
  ASSERT_TRUE(files.has_value()) << files.error().message;
  const std::vector<std::filesystem::path> expected = {
      dir / "a lib.v", dir / "sub dir/child one.sv", dir / "top.sv"};
  EXPECT_EQ(*files, expected);
}

TEST_F(SourceAttachmentTest, ExplicitFilelistIndexesAll401UniqueFiles) {
  const auto sub = dir / "source dir";
  std::filesystem::create_directory(sub);
  std::ofstream(dir / "large.f") << R"(-v "a lib.v" -F "source dir/nested.f" top.sv)";
  std::ofstream(dir / "a lib.v") << "module lib; endmodule\n";
  std::ofstream(dir / "top.sv") << "module top; endmodule\n";
  std::ofstream list(sub / "nested.f");
  std::vector<std::filesystem::path> expected = {dir / "top.sv", dir / "a lib.v"};
  for (unsigned i = 0; i < 399u; ++i) {
    const auto name = "block " + std::to_string(i) + ".sv";
    std::ofstream(sub / name) << "module block_" << i << "; endmodule\n";
    list << '"' << name << "\"\n";
    expected.push_back(sub / name);
  }
  list.close();
  const auto files = svpp::studio::SourceCodeIndex::CollectFiles(dir / "large.f");
  ASSERT_TRUE(files.has_value()) << files.error().message;
  std::ranges::sort(expected);
  ASSERT_EQ(files->size(), expected.size());
  EXPECT_EQ(*files, expected);

  svpp::studio::StudioController ctrl(dir / "mailbox", 0);
  ASSERT_TRUE(ctrl.AttachSourcesToWaveform(dir / "large.f").has_value());
  const auto outline = ctrl.DispatchRpc("get_source_outline", "{}");
  ASSERT_TRUE(outline.has_value());
  for (const auto& file : expected) {
    ASSERT_NE(outline->find(file.filename().string()), std::string::npos) << file;
  }

  // Automatic discovery must report its bound instead of attaching a partial directory.
  const auto scan = svpp::studio::SourceCodeIndex::CollectFiles(dir);
  ASSERT_FALSE(scan.has_value());
  EXPECT_NE(scan.error().message.find("400"), std::string::npos);
  EXPECT_TRUE(std::ranges::any_of(expected, [&](const auto& path) {
    return scan.error().message.find(path.string()) != std::string::npos;
  })) << scan.error().message;
}

TEST_F(SourceAttachmentTest, InvalidFilelistsNameOmissionAndKeepPriorOutline) {
  std::ofstream(dir / "original.sv") << "module original; endmodule\n";
  std::ofstream(dir / "partial.sv") << "module partial; endmodule\n";
  svpp::studio::StudioController ctrl(dir / "mailbox", 0);
  ASSERT_TRUE(ctrl.AttachSourcesToWaveform(dir / "original.sv").has_value());
  const auto before = ctrl.DispatchRpc("get_source_outline", "{}");
  ASSERT_TRUE(before.has_value());
  const auto check = [&](const char* entry, const char* expected) {
    std::ofstream(dir / "broken.f") << "partial.sv\n" << entry << '\n';
    const auto args = std::string(R"({"path":")") + (dir / "broken.f").string() + R"("})";
    const auto result = ctrl.DispatchRpc("attach_sources", args);
    ASSERT_FALSE(result.has_value()) << entry;
    EXPECT_NE(result.error().message.find(expected), std::string::npos) << result.error().message;
    const auto after = ctrl.DispatchRpc("get_source_outline", "{}");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(*after, *before);
  };
  check("missing.sv", "missing.sv");
  check("-F absent.f", "absent.f");
  check("-F broken.f", "cycle");
  check("\"unterminated.sv", "unterminated");
  check("-v absent.v", "absent.v");
  check("-missing-flag", "-missing-flag");
  check("${SVPP_MISSING_SOURCE_ENV_TEST}", "SVPP_MISSING_SOURCE_ENV_TEST");
}

TEST_F(SourceAttachmentTest, DirectoryDepthBoundNamesSkippedSubdirectory) {
  std::ofstream(dir / "top.sv") << "module top; endmodule\n";
  const auto deep = dir / "a/b/c/d/e/omitted";
  std::filesystem::create_directories(deep);
  std::ofstream(deep / "nested.sv") << "module nested; endmodule\n";
  const auto scan = svpp::studio::SourceCodeIndex::CollectFiles(dir);
  ASSERT_FALSE(scan.has_value());
  EXPECT_NE(scan.error().message.find("omitted"), std::string::npos);
}

TEST(SvppStudioHostTest, SourceIndexNestedClassInPackageVifResolution) {
  svpp::wavedb::WaveDb db;
  const svpp::SignalId sig_id = db.AddSignal("tb_top.u_if.sig", 8u);
  db.RecordTransition(sig_id, 0u, 0u, svpp::Logic4::FromU64(8u, 0x00u), svpp::ProcessId(0u));
  db.RecordTransition(sig_id, 10u, 0u, svpp::Logic4::FromU64(8u, 0xA5u), svpp::ProcessId(0u));

  const std::string if_sv =
      "interface my_if;\n"
      "  logic [7:0] sig;\n"
      "endinterface\n"
      "module tb_top;\n"
      "  my_if u_if();\n"
      "endmodule\n";

  // Package enclosing two nested classes with distinct `virtual my_if` fields.
  const std::string pkg_sv =
      "package my_pkg;\n"           // L1
      "  class my_drv;\n"           // L2
      "    virtual my_if vif;\n"    // L3
      "    task drive();\n"         // L4
      "      vif.sig <= 8'hA5;\n"   // L5
      "    endtask\n"               // L6
      "  endclass\n"                // L7
      "  class my_mon;\n"           // L8
      "    virtual my_if m_vif;\n"  // L9
      "    task sample();\n"        // L10
      "      logic [7:0] d;\n"      // L11
      "      d = m_vif.sig;\n"      // L12
      "    endtask\n"               // L13
      "  endclass\n"                // L14
      "endpackage\n";               // L15

  std::unordered_map<std::string, std::string> sources;
  sources["tb.sv"] = if_sv;
  sources["pkg.sv"] = pkg_sv;

  svpp::studio::SourceCodeIndex index;
  index.Build(sources, db);

  // Resolving `vif.sig` inside `my_drv` (L5) and `m_vif.sig` inside `my_mon` (L12)
  // must select the innermost nested class (NOT the outer `my_pkg`).
  EXPECT_EQ(index.ResolveSignalPath("vif.sig", "pkg.sv", 5u, db), "tb_top.u_if.sig");
  EXPECT_EQ(index.ResolveSignalPath("m_vif.sig", "pkg.sv", 12u, db), "tb_top.u_if.sig");

  // Static WaveDb binding attaches `my_drv`'s `vif.sig <= 8'hA5` driver write at pkg.sv:5.
  EXPECT_GT(index.BindToWaveDb(db), 0u);

  const auto drv_trace = index.TraceSymbol("drivers", "vif.sig", "pkg.sv", 5u, db, 10u);
  EXPECT_EQ(drv_trace.resolved_signal, "tb_top.u_if.sig");
  bool saw_drv_line5 = false;
  for (const auto& hit : drv_trace.hits) {
    if (hit.file == "pkg.sv" && hit.line == 5u) {
      saw_drv_line5 = true;
    }
  }
  EXPECT_TRUE(saw_drv_line5);
}

}  // namespace
