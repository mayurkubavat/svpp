/// @file svpp_mas_readiness_test.cpp
/// @brief Track 5 Mac App Store Review Readiness, App Sandbox, Loopback Security,
///        Offline Resilience & Purity GoogleTest suite for SV++ Studio.

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <yyjson.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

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
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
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

std::string ReadAllText(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

struct ScopedEnvAndCwdGuard {
  std::optional<std::string> prev_home;
  std::optional<std::string> prev_share;
  std::filesystem::path prev_cwd;

  ScopedEnvAndCwdGuard() {
    if (const char* h = std::getenv("HOME"); h != nullptr) {
      prev_home = h;
    }
    if (const char* s = std::getenv("SVPP_SHARE_DIR"); s != nullptr) {
      prev_share = s;
    }
    std::error_code ec;
    prev_cwd = std::filesystem::current_path(ec);
  }

  ~ScopedEnvAndCwdGuard() {
    if (prev_home.has_value()) {
      ::setenv("HOME", prev_home->c_str(), 1);
    } else {
      ::unsetenv("HOME");
    }
    if (prev_share.has_value()) {
      ::setenv("SVPP_SHARE_DIR", prev_share->c_str(), 1);
    } else {
      ::unsetenv("SVPP_SHARE_DIR");
    }
    std::error_code ec;
    if (!prev_cwd.empty()) {
      std::filesystem::current_path(prev_cwd, ec);
    }
  }
};

std::string StripCommentsAndStrings(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  bool in_block = false;
  bool in_line = false;
  bool in_str = false;
  char str_delim = '\0';
  for (size_t i = 0; i < src.size(); ++i) {
    const char c = src[i];
    const char next = (i + 1u < src.size()) ? src[i + 1u] : '\0';
    if (in_line) {
      if (c == '\n') {
        in_line = false;
        out.push_back('\n');
      }
      continue;
    }
    if (in_block) {
      if (c == '*' && next == '/') {
        in_block = false;
        ++i;
      } else if (c == '\n') {
        out.push_back('\n');
      }
      continue;
    }
    if (in_str) {
      if (c == '\\' && i + 1u < src.size()) {
        ++i;
      } else if (c == str_delim) {
        in_str = false;
      }
      continue;
    }
    if (c == '/' && next == '/') {
      in_line = true;
      ++i;
      continue;
    }
    if (c == '/' && next == '*') {
      in_block = true;
      ++i;
      continue;
    }
    if (c == '"' || c == '\'') {
      in_str = true;
      str_delim = c;
      out.push_back(' ');
      continue;
    }
    out.push_back(c);
  }
  return out;
}

TEST(SvppMasReadinessTest, DriverServerStrictLoopbackAndEphemeralFallback) {
  // 1. Occupy a loopback TCP port so DriverServer hits EADDRINUSE and falls back cleanly.
  const int blocker_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(blocker_fd, 0);
  sockaddr_in baddr{};
  baddr.sin_family = AF_INET;
  baddr.sin_port = htons(0);
  baddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(blocker_fd, reinterpret_cast<const sockaddr*>(&baddr), sizeof(baddr)), 0);
  ASSERT_EQ(::listen(blocker_fd, 4), 0);
  sockaddr_in bound{};
  socklen_t blen = sizeof(bound);
  ASSERT_EQ(::getsockname(blocker_fd, reinterpret_cast<sockaddr*>(&bound), &blen), 0);
  const uint16_t occupied_port = ntohs(bound.sin_port);
  ASSERT_GT(occupied_port, 0u);

  svpp::studio::StudioController ctrl(std::nullopt, occupied_port);
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, occupied_port);
  ASSERT_TRUE(server.Start().has_value());
  EXPECT_TRUE(server.UsedEphemeralFallback());
  EXPECT_GT(server.Port(), 0u);
  EXPECT_NE(server.Port(), occupied_port);
  EXPECT_EQ(server.BoundAddrHostOrder(), INADDR_LOOPBACK);
  EXPECT_EQ(server.BoundAddress(), "127.0.0.1");

  // Propagate actual bound port into controller and verify summary matches.
  ctrl.SetDriverPort(server.Port());
  const std::string ws_resp =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  R"({"method":"get_workspace_summary","args":{}})", server.AuthToken());
  EXPECT_NE(ws_resp.find("200 OK"), std::string::npos);
  EXPECT_NE(ws_resp.find("\"driver_port\":" + std::to_string(server.Port())), std::string::npos);

  server.Stop();
  ::close(blocker_fd);

  // 2. Direct ephemeral request (`port == 0`) also binds strictly to 127.0.0.1.
  svpp::studio::DriverServer eph_server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(eph_server.Start().has_value());
  EXPECT_FALSE(eph_server.UsedEphemeralFallback());
  EXPECT_GT(eph_server.Port(), 0u);
  EXPECT_EQ(eph_server.BoundAddrHostOrder(), INADDR_LOOPBACK);
  EXPECT_EQ(eph_server.BoundAddress(), "127.0.0.1");
  eph_server.Stop();
}

TEST(SvppMasReadinessTest, BundleRelativeUvmDiscoveryWithEmptyHome) {
  const auto tmp_root = std::filesystem::temp_directory_path() / "svpp_mas_uvm_bundle_test";
  std::filesystem::remove_all(tmp_root);

  const auto empty_home = tmp_root / "empty_home";
  const auto bundle_macos = tmp_root / "SV++.app" / "Contents" / "MacOS";
  const auto bundle_uvm = tmp_root / "SV++.app" / "Contents" / "share" / "uvm";
  std::filesystem::create_directories(empty_home);
  std::filesystem::create_directories(bundle_macos);
  std::filesystem::create_directories(bundle_uvm);

  const auto fake_exe = bundle_macos / "svpp-studio";
  {
    std::ofstream out(fake_exe);
    out << "#!/bin/sh\n";
  }

  const auto repo_uvm = std::filesystem::path(SVPP_SOURCE_DIR) / "share" / "uvm";
  ASSERT_TRUE(std::filesystem::exists(repo_uvm / "uvm_pkg.sv"));
  std::filesystem::copy(repo_uvm, bundle_uvm, std::filesystem::copy_options::recursive);

  const auto uvm_tb = tmp_root / "uvm_sandbox_tb.sv";
  {
    std::ofstream out(uvm_tb);
    out << "`include \"uvm_macros.svh\"\n"
           "module uvm_sandbox_tb;\n"
           "  import uvm_pkg::*;\n"
           "  logic done;\n"
           "  initial begin\n"
           "    done = 1'b0;\n"
           "    #5;\n"
           "    done = 1'b1;\n"
           "    $finish;\n"
           "  end\n"
           "endmodule\n";
  }

  {
    ScopedEnvAndCwdGuard env_guard;
    ::setenv("HOME", empty_home.c_str(), 1);
    ::unsetenv("SVPP_SHARE_DIR");
    std::error_code ec;
    std::filesystem::current_path(empty_home, ec);
    ASSERT_FALSE(ec);

    const auto discovered = svpp::studio::DiscoverBundleUvmShareDir(fake_exe);
    ASSERT_TRUE(discovered.has_value());
    EXPECT_EQ(std::filesystem::weakly_canonical(*discovered),
              std::filesystem::weakly_canonical(bundle_uvm));

    svpp::studio::StudioController ctrl(std::nullopt, 0);
    ctrl.SetExecutablePath(fake_exe);
    const auto load_st = ctrl.LoadFile(uvm_tb, 50);
    ASSERT_TRUE(load_st.has_value()) << load_st.error().Format();

    const auto ws = ctrl.DispatchRpc("get_workspace_summary", "{}");
    ASSERT_TRUE(ws.has_value());
    EXPECT_NE(ws->find("uvm_sandbox_tb.done"), std::string::npos);
  }

  std::filesystem::remove_all(tmp_root);
}

TEST(SvppMasReadinessTest, OfflineNoOllamaGracefulFastDegradation) {
  svpp::studio::StudioController ctrl(std::nullopt, 0);
  // Point at guaranteed unreachable loopback port and pre-select a model.
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = 1, .timeout_ms = 250});
  ASSERT_TRUE(ctrl.DispatchRpc("set_ollama_model", R"({"model":"qwen2.5-coder:7b"})").has_value());

  const auto t0 = std::chrono::steady_clock::now();
  const auto status_res = ctrl.DispatchRpc("check_ollama_status", R"({"refresh":true})");
  const auto status_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  ASSERT_TRUE(status_res.has_value());
  EXPECT_LT(status_ms, 1500);
  EXPECT_NE(status_res->find("\"checked\":true"), std::string::npos) << *status_res;
  EXPECT_NE(status_res->find("\"reachable\":false"), std::string::npos) << *status_res;

  const auto t1 = std::chrono::steady_clock::now();
  const auto ask_res =
      ctrl.DispatchRpc("ask_ollama", R"({"question":"Why is x_origin_pipe.data_out X?"})");
  const auto ask_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1)
          .count();
  ASSERT_TRUE(ask_res.has_value());
  EXPECT_LT(ask_ms, 1500);
  EXPECT_NE(ask_res->find("offline"), std::string::npos) << *ask_res;
  EXPECT_NE(ask_res->find("x_origin_pipe"), std::string::npos) << *ask_res;
}

TEST(SvppMasReadinessTest, OpenFileOpenFolderAndSaveExportRpcs) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_mas_folder_save_test";
  std::filesystem::remove_all(tmp_dir);

  const auto proj_dir = tmp_dir / "rtl_proj";
  const auto inc_dir = proj_dir / "inc";
  const auto pkg_dir = proj_dir / "pkg";
  const auto rtl_dir = proj_dir / "rtl";
  std::filesystem::create_directories(inc_dir);
  std::filesystem::create_directories(pkg_dir);
  std::filesystem::create_directories(rtl_dir);

  {
    std::ofstream out(inc_dir / "bus_defs.svh");
    out << "`define BUS_W 8\n"
           "`define INIT_VAL 8'h3c\n";
  }
  {
    std::ofstream out(pkg_dir / "bus_pkg.sv");
    out << "package bus_pkg;\n"
           "  localparam int STEP = 2;\n"
           "endpackage\n";
  }
  {
    std::ofstream out(rtl_dir / "bus_top.sv");
    out << "`include \"bus_defs.svh\"\n"
           "module bus_top;\n"
           "  import bus_pkg::*;\n"
           "  logic [`BUS_W-1:0] acc;\n"
           "  initial begin\n"
           "    acc = `INIT_VAL;\n"
           "    #10;\n"
           "    acc = acc + STEP;\n"
           "    #10;\n"
           "    $finish;\n"
           "  end\n"
           "endmodule\n";
  }

  svpp::studio::StudioController ctrl(std::nullopt, 0);

  // 1. Headless pick_folder / save_file_dialog / save_layout_as gracefully return null/cancelled.
  const auto pick_null = ctrl.DispatchRpc("pick_folder", "{}");
  ASSERT_TRUE(pick_null.has_value());
  EXPECT_EQ(*pick_null, "null");

  const auto save_dlg_null = ctrl.DispatchRpc("save_file_dialog", R"({"kind":"layout"})");
  ASSERT_TRUE(save_dlg_null.has_value());
  EXPECT_EQ(*save_dlg_null, "null");

  const auto save_cancel = ctrl.DispatchRpc("save_layout_as", "{}");
  ASSERT_TRUE(save_cancel.has_value());
  EXPECT_NE(save_cancel->find("\"cancelled\":true"), std::string::npos);

  // 2. Hook native folder picker and load multi-file `include` + package project via `open_folder`.
  ctrl.SetNativeFolderPicker([&]() -> std::optional<std::string> { return proj_dir.string(); });
  const auto picked_dir = ctrl.DispatchRpc("pick_folder", "{}");
  ASSERT_TRUE(picked_dir.has_value());
  EXPECT_NE(picked_dir->find("rtl_proj"), std::string::npos);

  const auto folder_ws = ctrl.DispatchRpc("open_folder", "{}");
  ASSERT_TRUE(folder_ws.has_value()) << folder_ws.error().Format();
  EXPECT_NE(folder_ws->find("Folder: rtl_proj"), std::string::npos) << *folder_ws;
  EXPECT_NE(folder_ws->find("bus_top.acc"), std::string::npos) << *folder_ws;
  EXPECT_NE(folder_ws->find("bus_defs.svh"), std::string::npos) << *folder_ws;

  // 3. Native save dialog + `save_layout` / `export_ucis` / `export_waveform` (.vcd & .fst).
  const auto layout_path = tmp_dir / "saved.svppw";
  const auto ucis_path = tmp_dir / "cov.xml";
  const auto vcd_path = tmp_dir / "trace.vcd";
  const auto fst_path = tmp_dir / "trace.fst";

  ctrl.SetNativeSavePicker(
      [&](const svpp::studio::NativeSaveDialogOptions& opts) -> std::optional<std::string> {
        if (!opts.allowed_extensions.empty() && opts.allowed_extensions.front() == "xml") {
          return ucis_path.string();
        }
        if (!opts.allowed_extensions.empty() && opts.allowed_extensions.front() == "fst") {
          return fst_path.string();
        }
        if (!opts.allowed_extensions.empty() && opts.allowed_extensions.front() == "vcd") {
          return vcd_path.string();
        }
        return layout_path.string();
      });

  const auto dlg_res = ctrl.DispatchRpc("save_file_dialog", R"({"kind":"ucis"})");
  ASSERT_TRUE(dlg_res.has_value());
  EXPECT_NE(dlg_res->find("cov.xml"), std::string::npos);

  const auto save_lay = ctrl.DispatchRpc("save_layout_as", "{}");
  ASSERT_TRUE(save_lay.has_value()) << save_lay.error().Format();
  EXPECT_NE(save_lay->find("\"saved\":true"), std::string::npos);
  ASSERT_TRUE(std::filesystem::exists(layout_path));
  const std::string layout_json = ReadAllText(layout_path);
  EXPECT_NE(layout_json.find("svpp.wave_layout/1"), std::string::npos);
  EXPECT_NE(layout_json.find("bus_top.acc"), std::string::npos);

  const auto ucis_res = ctrl.DispatchRpc("export_ucis", "{}");
  ASSERT_TRUE(ucis_res.has_value()) << ucis_res.error().Format();
  ASSERT_TRUE(std::filesystem::exists(ucis_path));
  EXPECT_NE(ReadAllText(ucis_path).find("<ucis:UCIS"), std::string::npos);

  const auto vcd_res = ctrl.DispatchRpc("export_waveform", R"({"format":"vcd"})");
  ASSERT_TRUE(vcd_res.has_value()) << vcd_res.error().Format();
  ASSERT_TRUE(std::filesystem::exists(vcd_path));

  const auto fst_res = ctrl.DispatchRpc("export_waveform", R"({"format":"fst"})");
  ASSERT_TRUE(fst_res.has_value()) << fst_res.error().Format();
  ASSERT_TRUE(std::filesystem::exists(fst_path));

  // 4. `open_file` handles .sv, .vcd, .fst, and .svppw cleanly.
  const auto open_vcd =
      ctrl.DispatchRpc("open_file", std::string(R"({"path":")") + vcd_path.string() + R"("})");
  ASSERT_TRUE(open_vcd.has_value()) << open_vcd.error().Format();
  EXPECT_NE(open_vcd->find("Waveform: trace.vcd"), std::string::npos);

  const auto open_fst =
      ctrl.DispatchRpc("open_file", std::string(R"({"path":")") + fst_path.string() + R"("})");
  ASSERT_TRUE(open_fst.has_value()) << open_fst.error().Format();
  EXPECT_NE(open_fst->find("Waveform: trace.fst"), std::string::npos);

  const auto open_lay =
      ctrl.DispatchRpc("open_file", std::string(R"({"path":")") + layout_path.string() + R"("})");
  ASSERT_TRUE(open_lay.has_value()) << open_lay.error().Format();
  EXPECT_NE(open_lay->find("Loaded layout saved.svppw"), std::string::npos);

  const auto open_sv = ctrl.DispatchRpc(
      "open_file", std::string(R"({"path":")") + (rtl_dir / "bus_top.sv").string() + R"("})");
  // Single file references `bus_pkg` (only in folder), so test standalone .sv with local `include`.
  (void)open_sv;
  const auto single_sv = inc_dir / "standalone.sv";
  {
    std::ofstream out(single_sv);
    out << "`include \"bus_defs.svh\"\n"
           "module standalone; logic [`BUS_W-1:0] v; initial begin v = `INIT_VAL; #5; $finish; end "
           "endmodule\n";
  }
  const auto open_single =
      ctrl.DispatchRpc("open_file", std::string(R"({"path":")") + single_sv.string() + R"("})");
  ASSERT_TRUE(open_single.has_value()) << open_single.error().Format();
  EXPECT_NE(open_single->find("standalone.v"), std::string::npos);

  std::filesystem::remove_all(tmp_dir);
}

TEST(SvppMasReadinessTest, MasPurityAuditZeroForbiddenApis) {
  const std::filesystem::path root(SVPP_SOURCE_DIR);
  const std::vector<std::filesystem::path> audited_dirs = {
      root / "apps" / "svpp-studio" / "host",
      root / "libs" / "svpp_base",
      root / "libs" / "svpp_cache",
      root / "libs" / "svpp_ir",
      root / "libs" / "svpp_frontend",
      root / "libs" / "svpp_sim",
      root / "libs" / "svpp_wavedb",
      root / "libs" / "svpp_query",
      root / "libs" / "svpp_ai",
  };
  const std::regex forbidden_re(
      R"(\b(system|popen|fork|vfork|execl|execlp|execle|execv|execvp|execve|posix_spawn|dlopen)\s*\(|\bNSTask\b)");

  size_t scanned_files = 0;
  for (const auto& dir : audited_dirs) {
    ASSERT_TRUE(std::filesystem::exists(dir)) << dir.string();
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      const std::string ext = entry.path().extension().string();
      if (ext != ".cpp" && ext != ".hpp" && ext != ".mm" && ext != ".h") {
        continue;
      }
      ++scanned_files;
      const std::string stripped = StripCommentsAndStrings(ReadAllText(entry.path()));
      std::smatch m;
      EXPECT_FALSE(std::regex_search(stripped, m, forbidden_re))
          << "Forbidden MAS API '" << m.str() << "' found in " << entry.path().string();
    }
  }
  EXPECT_GT(scanned_files, 30u);

  // Verify DriverServer strictly binds loopback (no INADDR_ANY or 0.0.0.0).
  const std::string ds_src = StripCommentsAndStrings(
      ReadAllText(root / "apps" / "svpp-studio" / "host" / "driver_server.cpp"));
  EXPECT_EQ(ds_src.find("INADDR_ANY"), std::string::npos);
  const std::string ds_raw =
      ReadAllText(root / "apps" / "svpp-studio" / "host" / "driver_server.cpp");
  EXPECT_EQ(ds_raw.find("\"0.0.0.0\""), std::string::npos);

  // Guideline 2.4.5 (MAS): entitlements-mas.plist must NOT request network.server,
  // Info.plist.in must NOT set NSAllowsArbitraryLoads, and main.cpp must route
  // SVPP_MAS_SANDBOX through the in-process svpp:// bridge.
  const std::string mas_ent = ReadAllText(root / "packaging" / "macos" / "entitlements-mas.plist");
  EXPECT_NE(mas_ent.find("com.apple.security.app-sandbox"), std::string::npos);
  EXPECT_EQ(mas_ent.find("com.apple.security.network.server"), std::string::npos);
  const std::string info_plist = ReadAllText(root / "packaging" / "macos" / "Info.plist.in");
  EXPECT_EQ(info_plist.find("NSAllowsArbitraryLoads"), std::string::npos);
  const std::string main_raw = ReadAllText(root / "apps" / "svpp-studio" / "host" / "main.cpp");
  EXPECT_NE(main_raw.find("svpp://app/index.html"), std::string::npos);
}

}  // namespace
