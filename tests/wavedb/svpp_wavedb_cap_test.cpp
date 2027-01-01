#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::wavedb {
namespace {

TEST(WaveDbCapTest, MemoryCapTruncatesCleanlyAndSurfacesStatsJson) {
  const auto design = frontend::CompileString("cap_counter.sv", R"(
module top;
  logic clk = 0;
  logic [15:0] cnt = 0;
  always #1 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 16'd1;
  initial begin
    #400;
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // 1. Uncapped WaveDb records all transitions cleanly.
  WaveDb full_db;
  {
    WaveDbRecorder rec(full_db, *design);
    sim::Kernel k(*design);
    rec.CaptureInitial(k.State());
    k.SetPhaseHook(&rec);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
  }
  EXPECT_FALSE(full_db.IsTruncated());
  EXPECT_EQ(full_db.DroppedTransitions(), 0u);
  EXPECT_GT(full_db.TotalTransitions(), 500u);

  // 2. Capped WaveDb bounds memory usage and reports truncation cleanly.
  constexpr uint64_t kCapBytes = 2048;
  WaveDb capped_db;
  capped_db.SetMemoryCapBytes(kCapBytes);
  {
    WaveDbRecorder rec(capped_db, *design);
    sim::Kernel k(*design);
    rec.CaptureInitial(k.State());
    k.SetPhaseHook(&rec);
    const auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
  }

  EXPECT_TRUE(capped_db.IsTruncated());
  EXPECT_GT(capped_db.DroppedTransitions(), 0u);
  EXPECT_LE(capped_db.EstimatedBytes(), kCapBytes);
  EXPECT_LT(capped_db.TotalTransitions(), full_db.TotalTransitions());
  EXPECT_EQ(capped_db.TotalTransitions() + capped_db.DroppedTransitions(),
            full_db.TotalTransitions());

  const WaveDbStats stats = capped_db.Stats();
  EXPECT_TRUE(stats.truncated);
  EXPECT_EQ(stats.memory_cap_bytes, kCapBytes);
  EXPECT_EQ(stats.dropped_transitions, capped_db.DroppedTransitions());

  const std::string stats_json = stats.ToJson();
  EXPECT_NE(stats_json.find("\"schema\":\"svpp.wavedb_stats/1\""), std::string::npos) << stats_json;
  EXPECT_NE(stats_json.find("\"truncated\":true"), std::string::npos) << stats_json;
  EXPECT_NE(stats_json.find("\"dropped_transitions\":"), std::string::npos) << stats_json;

  const EvidencePacket win = capped_db.QueryWaveWindow("top.*", 0, 400, 1024);
  EXPECT_TRUE(win.truncated);
  EXPECT_TRUE(win.wavedb_truncated);
  EXPECT_EQ(win.wavedb_dropped_transitions, capped_db.DroppedTransitions());
  const std::string win_json = win.ToJson();
  EXPECT_NE(win_json.find("\"truncated\":true"), std::string::npos) << win_json;
  EXPECT_NE(win_json.find("\"wavedb_truncated\":true"), std::string::npos) << win_json;
  EXPECT_NE(win_json.find("\"wavedb_dropped_transitions\":"), std::string::npos) << win_json;
}

TEST(WaveDbCapTest, LoadVcdRespectsMemoryCap) {
  const auto design = frontend::CompileString("vcd_cap.sv", R"(
module top;
  logic clk = 0;
  logic [7:0] cnt = 0;
  always #1 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 8'd1;
  initial begin
    #200;
    $finish;
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto tmp_vcd = std::filesystem::temp_directory_path() / "svpp_wavedb_cap_load.vcd";
  std::filesystem::remove(tmp_vcd);
  sim::RunOptions opts;
  opts.vcd_path = tmp_vcd;
  sim::Kernel k(*design, opts);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  constexpr uint64_t kCapBytes = 1024;
  auto loaded = WaveDb::LoadVcd(tmp_vcd, kCapBytes);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_TRUE(loaded->IsTruncated());
  EXPECT_GT(loaded->DroppedTransitions(), 0u);
  EXPECT_LE(loaded->EstimatedBytes(), kCapBytes);

  std::filesystem::remove(tmp_vcd);
}

TEST(WaveDbCapTest, CliMaxWaveMbFlagRunsCleanly) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_wavedb_cap_cli";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto sv_path = dir / "small.sv";
  {
    std::ofstream f(sv_path);
    f << "module top;\n"
      << "  logic [7:0] x = 8'h5A;\n"
      << "  initial begin #5 x = 8'hA5; #5 $finish; end\n"
      << "endmodule\n";
  }

  std::array<int, 2> fds{-1, -1};
  ASSERT_EQ(::pipe(fds.data()), 0);
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    ::close(fds[0]);
    (void)::dup2(fds[1], STDOUT_FILENO);
    (void)::dup2(fds[1], STDERR_FILENO);
    ::close(fds[1]);
    std::vector<std::string> storage = {
        SVPP_CLI_BIN_PATH, "inspect", "--max-wave-mb", "1", sv_path.string(),
    };
    std::vector<char*> argv;
    for (auto& s : storage) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    ::execv(SVPP_CLI_BIN_PATH, argv.data());
    ::_exit(127);
  }
  ::close(fds[1]);
  std::string out;
  std::array<char, 512> buf{};
  while (true) {
    const ssize_t n = ::read(fds[0], buf.data(), buf.size());
    if (n <= 0) {
      break;
    }
    out.append(buf.data(), static_cast<size_t>(n));
  }
  ::close(fds[0]);
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0) << out;
  EXPECT_NE(out.find("\"schema\":\"svpp.evidence/1\""), std::string::npos) << out;

  // Verify SetMemoryCapMb saturates rather than wrapping to 0 on huge MiB values.
  WaveDb sat_db;
  sat_db.SetMemoryCapMb(1ULL << 44);
  EXPECT_EQ(sat_db.MemoryCapBytes(), std::numeric_limits<uint64_t>::max());

  std::filesystem::remove_all(dir);
}

TEST(WaveDbCapTest, CliWaveMaxArrayElemsPlusargAndEnvOverride) {
  const auto dir = std::filesystem::temp_directory_path() / "svpp_wavedb_array_cap_cli";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto sv_path = dir / "arr.sv";
  const auto fst_capped = dir / "capped.fst";
  const auto fst_env = dir / "env_capped.fst";
  const auto fst_default = dir / "default.fst";
  {
    std::ofstream f(sv_path);
    f << "module top;\n"
      << "  logic [7:0] mem [0:9];\n"
      << "  initial begin mem[7] = 8'h5A; #5 mem[7] = 8'hA5; #5 $finish; end\n"
      << "endmodule\n";
  }

  auto run_cli = [&](const std::vector<std::string>& args, const char* env_val) -> int {
    const pid_t pid = ::fork();
    if (pid == 0) {
      if (env_val != nullptr) {
        ::setenv("SVPP_WAVE_MAX_ARRAY_ELEMS", env_val, 1);
      } else {
        ::unsetenv("SVPP_WAVE_MAX_ARRAY_ELEMS");
      }
      std::vector<std::string> storage = {SVPP_CLI_BIN_PATH};
      storage.insert(storage.end(), args.begin(), args.end());
      std::vector<char*> argv;
      for (auto& s : storage) {
        argv.push_back(s.data());
      }
      argv.push_back(nullptr);
      ::execv(SVPP_CLI_BIN_PATH, argv.data());
      ::_exit(127);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
      return -1;
    }
    return WEXITSTATUS(status);
  };

  ASSERT_EQ(run_cli({"--fst", fst_default.string(), sv_path.string()}, nullptr), 0);
  auto db_def = WaveDb::LoadFst(fst_default);
  ASSERT_TRUE(db_def.has_value()) << db_def.error().Format();
  EXPECT_TRUE(db_def->FindSignal("top.mem[7]").has_value());

  ASSERT_EQ(
      run_cli({"--fst", fst_capped.string(), "+svpp+wave_max_array_elems=4", sv_path.string()},
              nullptr),
      0);
  auto db_cap = WaveDb::LoadFst(fst_capped);
  ASSERT_TRUE(db_cap.has_value()) << db_cap.error().Format();
  EXPECT_FALSE(db_cap->FindSignal("top.mem[7]").has_value());

  ASSERT_EQ(run_cli({"--fst", fst_env.string(), sv_path.string()}, "4"), 0);
  auto db_env = WaveDb::LoadFst(fst_env);
  ASSERT_TRUE(db_env.has_value()) << db_env.error().Format();
  EXPECT_FALSE(db_env->FindSignal("top.mem[7]").has_value());

  std::filesystem::remove_all(dir);
}

}  // namespace
}  // namespace svpp::wavedb
