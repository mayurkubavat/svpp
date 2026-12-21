/// @file cosim_services_regression_test.cpp
/// @brief Wave 2E regression tests covering `svpp_dpi`, `svpp_vpi`, `svpp_sc`, `svpp_wavedb`,
///        `svpp_query`, `svpp_mcp`, `svpp_ai`, `svpp_sdk`, and the `sv++` CLI.

#include <gtest/gtest.h>
#include <yyjson.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "svpp/ai/chat_session.hpp"
#include "svpp/ai/ollama.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/ui.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/dpi/svdpi.h"
#include "svpp/frontend/lower.hpp"
#include "svpp/mcp/server.hpp"
#include "svpp/query/query.hpp"
#include "svpp/sc/cosim.hpp"
#include "svpp/sc/tlm_dmi.hpp"
#include "svpp/sdk.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/vpi/vpi_user.h"
#include "svpp/wavedb/fst.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

std::filesystem::path MakeTempDir(std::string_view tag) {
  const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
  std::filesystem::path dir =
      std::filesystem::temp_directory_path() /
      (std::string("svpp_w2e_") + std::string(tag) + "_" + std::to_string(ts));
  std::filesystem::create_directories(dir);
  return dir;
}

struct CliRunResult {
  int exit_code = -1;
  std::string output;
};

#ifndef _WIN32
CliRunResult RunCliProcess(
    const std::vector<std::string>& args,
    const std::vector<std::pair<std::string, std::string>>& env_overrides = {}) {
  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) {
    return {};
  }
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[1]);
    for (const auto& [k, v] : env_overrides) {
      ::setenv(k.c_str(), v.c_str(), 1);
    }
    std::vector<std::string> argv_owned;
    argv_owned.push_back(SVPP_CLI_BIN_PATH);
    for (const auto& a : args) {
      argv_owned.push_back(a);
    }
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_owned.size() + 1u);
    for (auto& s : argv_owned) {
      argv_ptrs.push_back(s.data());
    }
    argv_ptrs.push_back(nullptr);
    ::execv(argv_owned[0].c_str(), argv_ptrs.data());
    ::_exit(127);
  }
  ::close(pipefd[1]);
  CliRunResult res;
  char buf[1024];
  while (true) {
    const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
    if (n > 0) {
      res.output.append(buf, static_cast<size_t>(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  ::close(pipefd[0]);
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  if (WIFEXITED(status)) {
    res.exit_code = WEXITSTATUS(status);
  }
  return res;
}

class OneShotLoopbackHttpServer {
 public:
  using Handler = std::function<std::string(const std::string& req)>;

  explicit OneShotLoopbackHttpServer(Handler handler) : handler_(std::move(handler)) {}
  ~OneShotLoopbackHttpServer() { Stop(); }

  bool Start(int max_requests = 4) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return false;
    }
    int opt = 1;
    (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    port_ = ntohs(addr.sin_port);
    if (::listen(listen_fd_, 8) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    thread_ = std::thread([this, max_requests]() {
      for (int i = 0; i < max_requests && !stop_.load(); ++i) {
        const int cfd = ::accept(listen_fd_, nullptr, nullptr);
        if (cfd < 0) {
          break;
        }
        std::string req;
        char buf[2048];
        const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
        if (n > 0) {
          req.assign(buf, static_cast<size_t>(n));
        }
        const std::string resp = handler_(req);
        size_t sent = 0;
        while (sent < resp.size()) {
          const ssize_t w = ::send(cfd, resp.data() + sent, resp.size() - sent, 0);
          if (w <= 0) {
            break;
          }
          sent += static_cast<size_t>(w);
        }
        ::close(cfd);
      }
    });
    return true;
  }

  void Stop() {
    stop_.store(true);
    if (listen_fd_ >= 0) {
      ::shutdown(listen_fd_, SHUT_RDWR);
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  uint16_t Port() const noexcept { return port_; }

 private:
  Handler handler_;
  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};
#endif

// -----------------------------------------------------------------------------
// 1. svpp_dpi regressions
// -----------------------------------------------------------------------------

TEST(CosimServicesRegressionTest, DpiOpenArrayTypeSafetyExactDimsAndStrings) {
  // 2D kLogicVec open array: svPutBitArrElem2VecVal / svGetBitArrElem2VecVal must respect
  // {aval, bval} layout without clobbering adjacent elements.
  svpp::sim::DpiOpenArrayData arr2;
  arr2.dims = {
      {.left = 0, .right = 1, .count = 2},
      {.left = 0, .right = 1, .count = 2},
  };
  arr2.elem_width = 8u;
  arr2.elem_signed = false;
  arr2.elem_four_state = true;
  arr2.elem_dpi_type = svpp::ir::DpiTypeKind::kLogicVec;
  for (uint64_t i = 0; i < 4u; ++i) {
    arr2.elements.push_back(svpp::Logic4::FromU64(8u, i + 1u));
  }

  {
    svpp::dpi::ScopedOpenArrayHandle scoped(arr2);
    svOpenArrayHandle h2 = scoped.Handle();
    ASSERT_NE(h2, nullptr);

    // Exact dim check: 3D lookup on 2D handle must fail cleanly.
    EXPECT_EQ(svGetArrElemPtr3(h2, 0, 0, 0), nullptr);
    EXPECT_NE(svGetArrElemPtr2(h2, 1, 1), nullptr);

    // Type safety: calling svPutBitArrElem2VecVal on a kLogicVec array must NOT corrupt {aval,
    // bval}.
    svBitVecVal wval = 0xA5u;
    svPutBitArrElem2VecVal(h2, &wval, 0, 1);
    svLogicVecVal check_uncorrupted{};
    svGetLogicArrElem2VecVal(&check_uncorrupted, h2, 0, 1);
    EXPECT_EQ(check_uncorrupted.aval & 0xFFu, 2u);
    EXPECT_EQ(check_uncorrupted.bval & 0xFFu, 0u);

    // Proper 4-state write/read updates (0, 1) without touching adjacent (1, 0).
    svLogicVecVal lval{};
    lval.aval = 0xA5u;
    lval.bval = 0u;
    svPutLogicArrElem2VecVal(h2, &lval, 0, 1);
    svLogicVecVal rval{};
    svGetLogicArrElem2VecVal(&rval, h2, 0, 1);
    EXPECT_EQ(rval.aval & 0xFFu, 0xA5u);
    EXPECT_EQ(rval.bval & 0xFFu, 0u);

    // Adjacent element (1, 0) must remain untouched (value 3).
    svLogicVecVal adj{};
    svGetLogicArrElem2VecVal(&adj, h2, 1, 0);
    EXPECT_EQ(adj.aval & 0xFFu, 3u);
    EXPECT_EQ(adj.bval & 0xFFu, 0u);

    scoped.CopyBackTo(arr2);
  }
  EXPECT_EQ(arr2.elements[1].ToU64().value_or(0u), 0xA5u);
  EXPECT_EQ(arr2.elements[2].ToU64().value_or(0u), 3u);

  // 1D kString open array: exact dim check rejects 2D and pointer access returns valid const
  // char**.
  svpp::sim::DpiOpenArrayData sarr;
  sarr.dims = {{.left = 0, .right = 1, .count = 2}};
  sarr.elem_width = 16u;
  sarr.elem_dpi_type = svpp::ir::DpiTypeKind::kString;
  sarr.elements.push_back(svpp::Logic4::FromU64(16u, (static_cast<uint64_t>('A') << 8u) | 'B'));
  sarr.elements.push_back(svpp::Logic4::FromU64(16u, (static_cast<uint64_t>('C') << 8u) | 'D'));
  {
    svpp::dpi::ScopedOpenArrayHandle scoped(sarr);
    svOpenArrayHandle hs = scoped.Handle();
    ASSERT_NE(hs, nullptr);
    EXPECT_EQ(svGetArrElemPtr2(hs, 0, 0), nullptr);
    auto** p0 = static_cast<const char**>(svGetArrElemPtr1(hs, 0));
    ASSERT_NE(p0, nullptr);
    ASSERT_NE(*p0, nullptr);
    EXPECT_STREQ(*p0, "AB");
  }
}

TEST(CosimServicesRegressionTest, DpiRestoreMetadataReportsMissingLibAndRestoresBuiltins) {
  svpp::dpi::DpiRuntime dpi;
  std::vector<uint8_t> blob;
  auto push_u32 = [&](uint32_t v) {
    for (int i = 0; i < 4; ++i) {
      blob.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
  };
  auto push_str = [&](std::string_view s) {
    push_u32(static_cast<uint32_t>(s.size()));
    blob.insert(blob.end(), s.begin(), s.end());
  };
  push_u32(1u);
  push_str("/nonexistent/path/svpp_missing_dpi.so");
  push_u32(1u);
  push_str("uvm_re_match");

  const auto st = dpi.RestoreMetadata(blob);
  ASSERT_FALSE(st.has_value());
  EXPECT_EQ(st.error().code, svpp::ErrorCode::kIo);
}

// -----------------------------------------------------------------------------
// 2. svpp_vpi regressions
// -----------------------------------------------------------------------------

TEST(CosimServicesRegressionTest, VpiValueCodecSignedWideForceAndSafety) {
  auto design = svpp::frontend::CompileString("vpi_w2e.sv", R"(
    module top;
      logic signed [7:0] s8;
      logic [95:0] w96;
      logic [7:0] vec;
      logic [7:0] mat [0:1][0:2];
      typedef struct packed {
        logic [3:0] hi;
        logic [3:0] lo;
      } pair_t;
      pair_t p;
      initial begin
        s8 = -8'sd5;
        w96 = 96'h0000_0040_0000_0000_0000_0007;
        vec = 8'h3C;
        mat[1][2] = 8'h7E;
        p = 8'hAB;
        #10;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);

  // Ensure vpi_printf(nullptr) does not crash.
  EXPECT_EQ(vpi_printf(nullptr), 0);

  // Check product version via vpi_get_vlog_info.
  s_vpi_vlog_info vinfo{};
  ASSERT_EQ(vpi_get_vlog_info(&vinfo), 1);
  EXPECT_STREQ(vinfo.version, "1.13.0");

  static bool saw_cb = false;
  static std::string s8_dec;
  static std::string w96_dec;
  static std::string mat_full_name;
  static uint32_t vec_after_bit_force = 0;
  static uint32_t vec_after_bit_release = 0;
  static uint32_t p_after_member_force = 0;
  static uint32_t s8_after_oct = 0;
  static int32_t s8_after_neg_dec = 0;
  static bool null_cb_rejected = false;
  static bool suppress_cb_registered = false;

  saw_cb = false;
  auto at_t1_cb = [](p_cb_data /*cb*/) -> PLI_INT32 {
    saw_cb = true;

    // Reject cb_rtn == nullptr.
    s_cb_data bad{};
    bad.reason = cbReadOnlySynch;
    bad.cb_rtn = nullptr;
    null_cb_rejected = (vpi_register_cb(&bad) == nullptr);

    // Allow value == nullptr -> defaults to vpiSuppressVal without crash.
    s_cb_data good{};
    good.reason = cbEndOfSimulation;
    good.cb_rtn = [](p_cb_data) -> PLI_INT32 { return 0; };
    good.value = nullptr;
    vpiHandle cb_h = vpi_register_cb(&good);
    suppress_cb_registered = (cb_h != nullptr);
    if (cb_h != nullptr) {
      vpi_remove_cb(cb_h);
    }

    // Read negative signed 8-bit decimal string and >64-bit decimal string.
    vpiHandle h_s8 = vpi_handle_by_name("top.s8", nullptr);
    if (h_s8 != nullptr) {
      s_vpi_value v{};
      v.format = vpiDecStrVal;
      vpi_get_value(h_s8, &v);
      s8_dec = v.value.str != nullptr ? v.value.str : "";

      // Test vpiOctStrVal decode (0o123 == 83).
      s_vpi_value vo{};
      vo.format = vpiOctStrVal;
      char oct_buf[] = "123";
      vo.value.str = oct_buf;
      vpi_put_value(h_s8, &vo, nullptr, vpiNoDelay);
      s_vpi_value vr{};
      vr.format = vpiIntVal;
      vpi_get_value(h_s8, &vr);
      s8_after_oct = static_cast<uint32_t>(vr.value.integer);

      // Test negative vpiDecStrVal decode (-12 -> 0xF4).
      s_vpi_value vd{};
      vd.format = vpiDecStrVal;
      char dec_buf[] = "-12";
      vd.value.str = dec_buf;
      vpi_put_value(h_s8, &vd, nullptr, vpiNoDelay);
      vr.format = vpiIntVal;
      vpi_get_value(h_s8, &vr);
      s8_after_neg_dec = vr.value.integer;

      // Test NaN real -> integer clamping without UB.
      s_vpi_value vnan{};
      vnan.format = vpiRealVal;
      vnan.value.real = std::numeric_limits<double>::quiet_NaN();
      vpi_put_value(h_s8, &vnan, nullptr, vpiNoDelay);
    }

    vpiHandle h_w96 = vpi_handle_by_name("top.w96", nullptr);
    if (h_w96 != nullptr) {
      s_vpi_value v{};
      v.format = vpiDecStrVal;
      vpi_get_value(h_w96, &v);
      w96_dec = v.value.str != nullptr ? v.value.str : "";
    }

    // Multi-dim array word full name (`top.mat[1][2]`).
    vpiHandle h_mat = vpi_handle_by_name("top.mat", nullptr);
    if (h_mat != nullptr) {
      vpiHandle h_row = vpi_handle_by_index(h_mat, 1);
      if (h_row != nullptr) {
        vpiHandle h_cell = vpi_handle_by_index(h_row, 2);
        if (h_cell != nullptr) {
          const char* fn = vpi_get_str(vpiFullName, h_cell);
          mat_full_name = fn != nullptr ? fn : "";
        }
      }
    }

    // Bit-select force/release on `top.vec[0]`.
    vpiHandle h_vec = vpi_handle_by_name("top.vec", nullptr);
    if (h_vec != nullptr) {
      vpiHandle h_bit0 = vpi_handle_by_index(h_vec, 0);
      if (h_bit0 != nullptr) {
        s_vpi_value vf{};
        vf.format = vpiScalarVal;
        vf.value.scalar = vpi1;
        vpi_put_value(h_bit0, &vf, nullptr, vpiForceFlag);
        s_vpi_value vr{};
        vr.format = vpiIntVal;
        vpi_get_value(h_vec, &vr);
        vec_after_bit_force = static_cast<uint32_t>(vr.value.integer);

        vpi_put_value(h_bit0, &vf, nullptr, vpiReleaseFlag);
        vpi_get_value(h_vec, &vr);
        vec_after_bit_release = static_cast<uint32_t>(vr.value.integer);
      }
    }

    // Packed struct member force on `top.p.lo`.
    vpiHandle h_p = vpi_handle_by_name("top.p", nullptr);
    vpiHandle h_plo = vpi_handle_by_name("top.p.lo", nullptr);
    if (h_p != nullptr && h_plo != nullptr) {
      s_vpi_value vf{};
      vf.format = vpiIntVal;
      vf.value.integer = 0x5;
      vpi_put_value(h_plo, &vf, nullptr, vpiForceFlag);
      s_vpi_value vr{};
      vr.format = vpiIntVal;
      vpi_get_value(h_p, &vr);
      p_after_member_force = static_cast<uint32_t>(vr.value.integer);
    }
    return 0;
  };

  s_vpi_time t{vpiSimTime, 0, 1, 0.0};
  s_cb_data cb{};
  cb.reason = cbAfterDelay;
  cb.time = &t;
  cb.cb_rtn = at_t1_cb;
  ASSERT_NE(vpi_register_cb(&cb), nullptr);

  const auto run_res = vpi.Run();
  ASSERT_TRUE(run_res.has_value()) << run_res.error().Format();
  EXPECT_TRUE(saw_cb);
  EXPECT_TRUE(null_cb_rejected);
  EXPECT_TRUE(suppress_cb_registered);
  EXPECT_EQ(s8_dec, "-5");
  // 0x40 * 2^64 + 7 = 1180591620717411303431
  EXPECT_EQ(w96_dec, "1180591620717411303431");
  EXPECT_EQ(s8_after_oct, 83u);
  EXPECT_EQ(s8_after_neg_dec, -12);
  EXPECT_EQ(mat_full_name, "top.mat[1][2]");
  EXPECT_EQ(vec_after_bit_force, 0x3Du);
  EXPECT_EQ(vec_after_bit_release, 0x3Cu);
  EXPECT_EQ(p_after_member_force, 0xA5u);
}

// -----------------------------------------------------------------------------
// 3. svpp_sc regressions
// -----------------------------------------------------------------------------

TEST(CosimServicesRegressionTest, TlmDmiDestructorUnregistersAndOverflowGuard) {
  // 1. Destroying TlmInitiatorDmiCache before target invalidation must not UAF.
  {
    svpp::sc::TlmMemoryTarget target(0x1000u, 256u);
    {
      svpp::sc::TlmInitiatorDmiCache cache;
      cache.AttachToTarget(target);
      svpp::sc::TlmQuantumKeeper qk(100u, 0u);
      uint8_t byte_val = 0x5Au;
      ASSERT_EQ(cache.Write(target, 0x1000u, &byte_val, 1u, qk), svpp::sc::TlmResponseStatus::kOk);
      EXPECT_EQ(cache.CachedRegionCount(), 1u);
    }
    // Cache is destroyed; target invalidation must NOT crash or UAF.
    target.InvalidateDirectMemPtr(0x1000u, 0x10FFu);
    EXPECT_EQ(target.DmiInvalidateCount(), 1u);
  }

  // 2. Base address near UINT64_MAX must not wrap uint64_t end_address.
  {
    const uint64_t near_max = std::numeric_limits<uint64_t>::max() - 3u;
    svpp::sc::TlmMemoryTarget target(near_max, 16u);
    svpp::sc::TlmPayload probe;
    probe.address = near_max;
    svpp::sc::TlmDmiDescriptor desc;
    ASSERT_TRUE(target.GetDirectMemPtr(probe, desc));
    EXPECT_EQ(desc.end_address, std::numeric_limits<uint64_t>::max());
  }

  // 3. ScLvToLogic4 with mismatched/short plane lengths must pad/truncate cleanly.
  {
    svpp::sc::ScLvWords words;
    words.width = 64u;
    words.data_words = {0x12345678u};
    words.ctrl_words = {};
    const svpp::Logic4 lv = svpp::sc::ScLvToLogic4(words);
    EXPECT_EQ(lv.Width(), 64u);
    EXPECT_EQ(lv.ToU64().value_or(0u), 0x12345678u);
  }
}

// -----------------------------------------------------------------------------
// 4. svpp_wavedb regressions
// -----------------------------------------------------------------------------

TEST(CosimServicesRegressionTest, WaveDbDiffMissingSignalIpHideVcdTimescaleAndMetadata) {
  // 1. DiffTraces must set first_divergence_time when a signal is missing on one side.
  {
    svpp::wavedb::WaveDb lhs;
    svpp::wavedb::WaveDb rhs;
    const auto s1 = lhs.AddSignal("top.a", 8u);
    const auto s2 = lhs.AddSignal("top.only_lhs", 8u);
    const auto r1 = rhs.AddSignal("top.a", 8u);
    lhs.RecordTransition(s1, 0u, 0u, svpp::Logic4::FromU64(8u, 1u));
    lhs.RecordTransition(s2, 0u, 0u, svpp::Logic4::FromU64(8u, 2u));
    rhs.RecordTransition(r1, 0u, 0u, svpp::Logic4::FromU64(8u, 1u));

    const auto diff = svpp::wavedb::WaveDb::DiffTraces(lhs, rhs);
    EXPECT_TRUE(diff.first_divergence_time.has_value());
    EXPECT_EQ(diff.summary.find("traces match"), std::string::npos);
    ASSERT_EQ(diff.diffs.size(), 1u);
    EXPECT_EQ(diff.diffs[0].classification, "missing_signal");
  }

  // 2. IP-protected hidden signals must be excluded from QueryWaveWindow and DiffTraces.
  {
    auto design = svpp::frontend::CompileString("ip_hide.sv", R"(
      module top;
        logic [7:0] vis;
        logic [7:0] secret;
        initial begin vis = 8'd5; secret = 8'hFF; #5; end
      endmodule
    )");
    ASSERT_TRUE(design.has_value());
    const auto sec_id = design->FindSignal("top.secret");
    ASSERT_TRUE(sec_id.has_value());
    auto& sec_sig = design->signals[sec_id->Index()];
    sec_sig.ip_protected = true;
    design->scopes[sec_sig.scope.Index()].ip_protected = true;
    design->scopes[sec_sig.scope.Index()].ip_rights.allow_waveform = false;

    svpp::wavedb::WaveDb lhs;
    lhs.RegisterDesign(*design);
    const auto vis_id = lhs.FindSignal("top.vis");
    ASSERT_TRUE(vis_id.has_value());
    lhs.RecordTransition(*vis_id, 0u, 0u, svpp::Logic4::FromU64(8u, 5u));
    lhs.RecordTransition(*sec_id, 0u, 0u, svpp::Logic4::FromU64(8u, 0xFFu));

    svpp::wavedb::WaveDb rhs;
    const auto r_vis = rhs.AddSignal("top.vis", 8u);
    rhs.RecordTransition(r_vis, 0u, 0u, svpp::Logic4::FromU64(8u, 5u));

    const auto win = lhs.QueryWaveWindow("*", 0u, 10u);
    ASSERT_EQ(win.series.size(), 1u);
    EXPECT_EQ(win.series[0].path, "top.vis");

    const auto diff = svpp::wavedb::WaveDb::DiffTraces(lhs, rhs);
    EXPECT_FALSE(diff.first_divergence_time.has_value());
  }

  // 3. ClearProcessMetadata & AddStaticProcessMeta maintain readers_of_signal_ (loads).
  {
    svpp::wavedb::WaveDb db;
    const auto sa = db.AddSignal("top.a", 1u);
    const auto sb = db.AddSignal("top.b", 1u);
    db.RecordTransition(sa, 0u, 0u, svpp::Logic4::FromU64(1u, 1u));
    db.RecordTransition(sb, 0u, 0u, svpp::Logic4::FromU64(1u, 1u));
    EXPECT_TRUE(db.AddStaticProcessMeta("test.sv:10", {"top.a"}, {"top.b"}));
    const auto cone1 = db.ActiveDriverCone("top.a", 0u, 2u);
    ASSERT_FALSE(cone1.cone.empty());
    EXPECT_FALSE(cone1.cone[0].loads.empty());

    db.ClearProcessMetadata();
    const auto cone2 = db.ActiveDriverCone("top.a", 0u, 2u);
    ASSERT_FALSE(cone2.cone.empty());
    EXPECT_TRUE(cone2.cone[0].loads.empty());
  }

  // 4. VCD writer formats non-1 timescales (10ns) and LoadVcd handles `$var real 0` + comments.
  {
    const auto dir = MakeTempDir("vcd");
    const auto vcd_path = dir / "ts10ns.vcd";
    svpp::wavedb::WaveDb db;
    const auto s = db.AddSignal("top.sig", 4u);
    db.RecordTransition(s, 0u, 0u, svpp::Logic4::FromU64(4u, 3u));
    svpp::wavedb::FstDumpFilter filter;
    filter.timescale_exp = -8;  // 10ns
    ASSERT_TRUE(db.WriteVcd(vcd_path, filter).has_value());

    std::ifstream ifs(vcd_path);
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    EXPECT_NE(content.find("10ns"), std::string::npos);

    const auto real_vcd = dir / "real0.vcd";
    {
      std::ofstream ofs(real_vcd);
      ofs << "$comment multi token comment $end\n"
          << "$timescale 100ps $end\n"
          << "$scope module top $end\n"
          << "$var real 0 ! vreal $end\n"
          << "$upscope $end\n"
          << "$enddefinitions $end\n"
          << "#0 r1.5 !\n"
          << "#5 r2.25 !\n";
    }
    auto loaded = svpp::wavedb::WaveDb::LoadVcd(real_vcd);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
    EXPECT_TRUE(loaded->FindSignal("top.vreal").has_value());
    std::filesystem::remove_all(dir);
  }
}

// -----------------------------------------------------------------------------
// 5. svpp_query regressions
// -----------------------------------------------------------------------------

TEST(CosimServicesRegressionTest, QueryFindEdgeMultiBitTable92AndOverflowGuards) {
  svpp::wavedb::WaveDb db;
  const auto bus = db.AddSignal("top.bus", 8u);
  const auto clk = db.AddSignal("top.clk", 1u);

  // Bus toggles upper bit only (0x00 -> 0x10 at t=5) while LSB stays 0.
  db.RecordTransition(bus, 0u, 0u, svpp::Logic4::FromU64(8u, 0x00u));
  db.RecordTransition(bus, 5u, 0u, svpp::Logic4::FromU64(8u, 0x10u));

  // Clock transitions 0 -> X at t=3 (IEEE Table 9-2 posedge) and 1 -> Z at t=8 (negedge).
  db.RecordTransition(clk, 0u, 0u, svpp::Logic4::FromU64(1u, 0u));
  db.RecordTransition(clk, 3u, 0u, svpp::Logic4::AllX(1u));
  db.RecordTransition(clk, 6u, 0u, svpp::Logic4::FromU64(1u, 1u));
  db.RecordTransition(clk, 8u, 0u, svpp::Logic4::AllZ(1u));

  const svpp::query::TraceIndex idx(db);
  const auto any_hit = idx.FindEdge("top.bus", svpp::query::EdgeQueryKind::kAnyEdge, 0u);
  ASSERT_TRUE(any_hit.has_value());
  EXPECT_EQ(any_hit->time, 5u);

  // Strict `after_time`: querying after_time == 5 must NOT return t=5 again.
  EXPECT_FALSE(idx.FindEdge("top.bus", svpp::query::EdgeQueryKind::kAnyEdge, 5u).has_value());

  // IEEE Table 9-2: 0->X is posedge; 1->Z is negedge.
  const auto pos_hit = idx.FindEdge("top.clk", svpp::query::EdgeQueryKind::kPosedge, 0u);
  ASSERT_TRUE(pos_hit.has_value());
  EXPECT_EQ(pos_hit->time, 3u);

  const auto neg_hit = idx.FindEdge("top.clk", svpp::query::EdgeQueryKind::kNegedge, 6u);
  ASSERT_TRUE(neg_hit.has_value());
  EXPECT_EQ(neg_hit->time, 8u);

  // SyncUiFromEvidence must not wrap uint64_t when focus_t is UINT64_MAX.
  svpp::wavedb::EvidencePacket pkt;
  pkt.query_time = std::numeric_limits<uint64_t>::max();
  pkt.query = "top.bus";
  svpp::HeadlessUiBridge ui;
  svpp::query::SyncUiFromEvidence(ui, pkt);
  EXPECT_EQ(ui.Snapshot().viewport.t_end, std::numeric_limits<uint64_t>::max());

  // RunWhatIf must reject trailing garbage in mutation literal.
  auto design = svpp::frontend::CompileString("whatif_bad.sv", R"(
    module top;
      logic [7:0] a;
      initial begin a = 8'd1; #5; end
    endmodule
  )");
  ASSERT_TRUE(design.has_value());
  const auto bad_whatif = svpp::query::RunWhatIf(
      *design, {svpp::query::WhatIfMutation{.signal_path = "top.a", .value_literal = "12abc"}});
  EXPECT_FALSE(bad_whatif.has_value());
}

// -----------------------------------------------------------------------------
// 6. svpp_mcp regressions
// -----------------------------------------------------------------------------

TEST(CosimServicesRegressionTest, McpNotificationsVersionLiteralValidationAndCrlf) {
  svpp::mcp::McpServer server;

  // JSON-RPC 2.0 notification without `id` returns std::nullopt.
  const auto notif = server.HandleLine(R"({"jsonrpc":"2.0","method":"ping","params":{}})");
  EXPECT_FALSE(notif.has_value());

  // Initialize reports version 1.13.0; tools/list reports 34 tools.
  const auto init =
      server.HandleLine(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  ASSERT_TRUE(init.has_value());
  EXPECT_NE(init->find("\"version\":\"1.13.0\""), std::string::npos);

  const auto list =
      server.HandleLine(R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
  ASSERT_TRUE(list.has_value());
  yyjson_doc* ldoc = yyjson_read(list->data(), list->size(), 0);
  ASSERT_NE(ldoc, nullptr);
  yyjson_val* tools = yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(ldoc), "result"), "tools");
  ASSERT_NE(tools, nullptr);
  EXPECT_EQ(yyjson_arr_size(tools), 34u);
  yyjson_doc_free(ldoc);

  // Open session, reject invalid trailing garbage literal in signal_force, reset cleanly.
  const auto open_r = server.HandleLine(
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"session_open","arguments":{"source":"module top; logic [7:0] x; initial begin x = 8'd1; #5; end endmodule"}}})");
  ASSERT_TRUE(open_r.has_value());
  EXPECT_NE(open_r->find("sess-1"), std::string::npos);

  const auto bad_force = server.HandleLine(
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"signal_force","arguments":{"session_id":"sess-1","path":"top.x","value":"99xyz"}}})");
  ASSERT_TRUE(bad_force.has_value());
  EXPECT_NE(bad_force->find("\"isError\":true"), std::string::npos);

  const auto reset_run = server.HandleLine(
      R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"sim_run","arguments":{"session_id":"sess-1","reset":true}}})");
  ASSERT_TRUE(reset_run.has_value());
  EXPECT_EQ(reset_run->find("\"isError\":true"), std::string::npos);

  // RunStdio strips trailing '\r' cleanly.
  std::istringstream in("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"ping\"}\r\n");
  std::ostringstream out;
  EXPECT_EQ(server.RunStdio(in, out), 0);
  EXPECT_NE(out.str().find("\"id\":6"), std::string::npos);
}

// -----------------------------------------------------------------------------
// 7. svpp_ai regressions
// -----------------------------------------------------------------------------

TEST(CosimServicesRegressionTest, AiPortZeroRouterCaseAndEmbeddingSkipAndPrompt) {
  // Port 0 rejected.
  svpp::ai::OllamaClient zero_port(svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = 0u});
  EXPECT_FALSE(zero_port.ValidateLoopback().has_value());

  // Static system prompt references `sv++ diff-traces`.
  const std::string sys = svpp::ai::BuildStaticSystemPrompt();
  EXPECT_NE(sys.find("sv++ diff-traces"), std::string::npos);

  // Case-insensitive match + skip embedding-only models in fallback.
  svpp::ai::ModelRouter router;
  router.fast_override = "GEMMA3:12B";
  auto exact_ci = router.ResolveFromInstalled({"nomic-embed-text:latest", "gemma3:12b"},
                                              svpp::ai::ModelRole::kFast);
  ASSERT_TRUE(exact_ci.has_value());
  EXPECT_FALSE(exact_ci->fallback_used);
  EXPECT_EQ(exact_ci->resolved, "gemma3:12b");

  svpp::ai::ModelRouter fb_router;
  auto skip_embed = fb_router.ResolveFromInstalled({"nomic-embed-text:latest", "llama3.2:3b"},
                                                   svpp::ai::ModelRole::kFast);
  ASSERT_TRUE(skip_embed.has_value());
  EXPECT_TRUE(skip_embed->fallback_used);
  EXPECT_EQ(skip_embed->resolved, "llama3.2:3b");

  auto only_embed =
      fb_router.ResolveFromInstalled({"nomic-embed-text:latest"}, svpp::ai::ModelRole::kFast);
  EXPECT_FALSE(only_embed.has_value());
}

#ifndef _WIN32
TEST(CosimServicesRegressionTest, AiChunkedMalformedRejectionAndTurn1ContextQuery) {
  // 1. Malformed chunked hex length must return an error.
  {
    OneShotLoopbackHttpServer srv([](const std::string&) {
      return std::string(
          "HTTP/1.1 200 OK\r\n"
          "Transfer-Encoding: chunked\r\n"
          "Content-Type: application/json\r\n"
          "\r\n"
          "ZZZZ\r\n"
          "{}\r\n"
          "0\r\n\r\n");
    });
    ASSERT_TRUE(srv.Start(1));
    svpp::ai::OllamaClient client(
        svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = srv.Port(), .timeout_ms = 2000});
    const auto res = client.ListModels();
    EXPECT_FALSE(res.has_value());
    srv.Stop();
  }

  // 2. RunAgentTurn queries /api/show on turn 1 when context_length_queried is false.
  {
    std::atomic<int> show_hits{0};
    OneShotLoopbackHttpServer srv([&](const std::string& req) {
      if (req.find("POST /api/show ") != std::string::npos) {
        ++show_hits;
        const std::string body = R"({"model_info":{"qwen2.context_length":16384}})";
        return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
               std::to_string(body.size()) + "\r\n\r\n" + body;
      }
      const std::string body =
          "{\"message\":{\"role\":\"assistant\",\"content\":\"ok\"},\"done\":true,"
          "\"prompt_eval_count\":10,\"eval_count\":2}\n";
      return "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\nContent-Length: " +
             std::to_string(body.size()) + "\r\n\r\n" + body;
    });
    ASSERT_TRUE(srv.Start(2));
    svpp::ai::OllamaClient client(
        svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = srv.Port(), .timeout_ms = 2000});
    svpp::ai::ChatThread thread;
    thread.AppendUserTurn("hi");
    EXPECT_FALSE(thread.context_length_queried);
    auto turn = svpp::ai::RunAgentTurn(client, thread, "qwen2.5:7b", {}, {}, {});
    ASSERT_TRUE(turn.has_value()) << turn.error().Format();
    EXPECT_EQ(show_hits.load(), 1);
    EXPECT_TRUE(thread.context_length_queried);
    EXPECT_EQ(thread.last_metrics.context_length, 16384u);
    srv.Stop();
  }
}
#endif

// -----------------------------------------------------------------------------
// 8. svpp_sdk regressions
// -----------------------------------------------------------------------------

TEST(CosimServicesRegressionTest, SdkVersionMovedFromXpropAndErrorJsonEscaping) {
  const auto ver = svpp::v1::GetApiVersion();
  EXPECT_EQ(ver.major, svpp::v1::kApiVersionMajor);
  EXPECT_EQ(ver.product_version, "1.13.0");

  // Moved-from Session must not crash on CompileString / CompileFiles.
  svpp::v1::Session s1;
  svpp::v1::Session s2 = std::move(s1);
  const auto c_moved = s1.CompileString("moved.sv", "module top; endmodule");
  EXPECT_FALSE(c_moved.ok);
  EXPECT_FALSE(c_moved.first_error.empty());

  // Invalid xprop_mode must fail Run() cleanly.
  const auto c_ok = s2.CompileString("ok.sv", "module top; initial $finish; endmodule");
  ASSERT_TRUE(c_ok.ok);
  svpp::v1::RunOptions ropts;
  ropts.xprop_mode = "bogus_mode";
  const auto run_bad = s2.Run(ropts);
  EXPECT_FALSE(run_bad.ok);
  EXPECT_NE(run_bad.error_message.find("invalid xprop_mode"), std::string::npos);

  // DiffTraceFilesJson escapes quotes in error path into valid JSON.
  const std::string diff_err =
      svpp::v1::Session::DiffTraceFilesJson("/nonexistent/\"quoted\"/a.vcd", "/nonexistent/b.vcd");
  yyjson_doc* doc = yyjson_read(diff_err.data(), diff_err.size(), 0);
  ASSERT_NE(doc, nullptr) << diff_err;
  EXPECT_NE(yyjson_obj_get(yyjson_doc_get_root(doc), "error"), nullptr);
  yyjson_doc_free(doc);
}

// -----------------------------------------------------------------------------
// 9. apps/svpp CLI regressions
// -----------------------------------------------------------------------------

#ifndef _WIN32
TEST(CosimServicesRegressionTest, CliValidationVersionStudioSafetyAndBatchStrict) {
  // Version string aligned to 1.13.0.
  const auto ver = RunCliProcess({"--version"});
  EXPECT_EQ(ver.exit_code, 0);
  EXPECT_NE(ver.output.find("1.13.0"), std::string::npos);

  // Trailing value-requiring flags report missing argument (exit 3).
  const auto miss_upf = RunCliProcess({"--upf"});
  EXPECT_EQ(miss_upf.exit_code, 3);
  EXPECT_NE(miss_upf.output.find("missing argument"), std::string::npos);

  const auto miss_seed = RunCliProcess({"--seed"});
  EXPECT_EQ(miss_seed.exit_code, 3);
  EXPECT_NE(miss_seed.output.find("missing argument"), std::string::npos);

  // Non-numeric integer flags rejected cleanly (exit 3).
  const auto bad_max_time = RunCliProcess({"--max-time", "12abc"});
  EXPECT_EQ(bad_max_time.exit_code, 3);
  EXPECT_NE(bad_max_time.output.find("invalid unsigned integer"), std::string::npos);

  // SVPP_STUDIO_PORT=0 rejected (exit 3).
  const auto bad_port = RunCliProcess({"studio", "status"}, {{"SVPP_STUDIO_PORT", "0"}});
  EXPECT_EQ(bad_port.exit_code, 3);
  EXPECT_NE(bad_port.output.find("invalid SVPP_STUDIO_PORT"), std::string::npos);

  // SVPP_STUDIO_TOKEN with CRLF rejected (exit 3).
  const auto bad_tok =
      RunCliProcess({"studio", "--port", "1", "status"}, {{"SVPP_STUDIO_TOKEN", "abc\r\nX: y"}});
  EXPECT_EQ(bad_tok.exit_code, 3);
  EXPECT_NE(bad_tok.output.find("CR/LF"), std::string::npos);

  // `studio diagram patch` validates JSON before dispatching.
  const auto bad_patch = RunCliProcess({"studio", "--port", "1", "diagram", "patch", "{not-json"});
  EXPECT_EQ(bad_patch.exit_code, 3);
  EXPECT_NE(bad_patch.output.find("valid JSON object"), std::string::npos);

  // `sv++ batch --strict-time-limit` returns exit 5 on incomplete capped run.
  const auto dir = MakeTempDir("batch_strict");
  const auto sv_file = dir / "slow.sv";
  {
    std::ofstream ofs(sv_file);
    ofs << "module top; initial begin #100; $finish; end endmodule\n";
  }
  const auto batch_strict = RunCliProcess(
      {"batch", "--max-time", "5", "--strict-time-limit", sv_file.string(), "--run", "r1"});
  EXPECT_EQ(batch_strict.exit_code, 5) << batch_strict.output;
  std::filesystem::remove_all(dir);
}
#endif

}  // namespace
