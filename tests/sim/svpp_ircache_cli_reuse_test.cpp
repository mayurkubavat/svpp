/// @file svpp_ircache_cli_reuse_test.cpp
/// @brief End-to-end GoogleTest suite verifying compile-once `.ircache` v7 reuse across direct
///        `sv++` CLI invocations (`--ir-cache`, `--ir-cache-dir`, `--require-ir-cache`),
///        `sv++ simulate` binary-cache telemetry & `--require-ir-cache`, ineligibility reporting,
///        and relocatable 2-step simulation launchers.

#include <gtest/gtest.h>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

#ifndef SVPP_CLI_BIN_PATH
#define SVPP_CLI_BIN_PATH "svpp"
#endif

struct CmdOutput {
  int exit_code = -1;
  std::string stdout_text;
  std::string stderr_text;

  [[nodiscard]] std::string Combined() const { return stdout_text + stderr_text; }
};

std::filesystem::path MakeTempDir(std::string_view tag) {
  static std::atomic<uint64_t> seq{0u};
  std::error_code ec;
  const auto base = std::filesystem::temp_directory_path(ec);
  const auto stamp =
      static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  const std::filesystem::path dir =
      base / ("svpp_ircache_cli_" + std::string(tag) + "_" + std::to_string(stamp) + "_" +
              std::to_string(seq.fetch_add(1u, std::memory_order_relaxed)));
  (void)std::filesystem::create_directories(dir, ec);
  return dir;
}

void WriteTextFile(const std::filesystem::path& path, std::string_view text) {
  std::error_code ec;
  if (path.has_parent_path()) {
    (void)std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(ofs.is_open()) << "failed to open " << path.string();
  ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
  ofs.flush();
  ASSERT_TRUE(ofs.good()) << "failed to write " << path.string();
}

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return {};
  }
  return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

/// Extracts a JSON string value for exact key `"key":"..."` (handles simple escaped quotes).
std::optional<std::string> ExtractJsonStringField(std::string_view json, std::string_view key) {
  const std::string needle = "\"" + std::string(key) + "\":\"";
  const size_t pos = json.find(needle);
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }
  size_t i = pos + needle.size();
  std::string out;
  while (i < json.size()) {
    if (json[i] == '\\' && i + 1u < json.size()) {
      const char next = json[i + 1u];
      if (next == 'n') {
        out.push_back('\n');
      } else if (next == 'r') {
        out.push_back('\r');
      } else if (next == 't') {
        out.push_back('\t');
      } else {
        out.push_back(next);
      }
      i += 2u;
      continue;
    }
    if (json[i] == '"') {
      return out;
    }
    out.push_back(json[i++]);
  }
  return std::nullopt;
}

std::optional<bool> ExtractJsonBoolField(std::string_view json, std::string_view key) {
  const std::string prefix = "\"" + std::string(key) + "\":";
  const size_t pos = json.find(prefix);
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view rest = json.substr(pos + prefix.size());
  if (rest.starts_with("true")) {
    return true;
  }
  if (rest.starts_with("false")) {
    return false;
  }
  return std::nullopt;
}

size_t CountIrCacheFiles(const std::filesystem::path& dir) {
  size_t count = 0u;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return 0u;
  }
  for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->path().extension() == ".ircache") {
      ++count;
    }
  }
  return count;
}

#ifndef _WIN32

CmdOutput RunExecutable(const std::filesystem::path& exe, const std::vector<std::string>& args,
                        const std::optional<std::filesystem::path>& cwd = std::nullopt,
                        const std::vector<std::pair<std::string, std::string>>& extra_env = {}) {
  std::array<int, 2> out_fds{-1, -1};
  std::array<int, 2> err_fds{-1, -1};
  if (::pipe(out_fds.data()) != 0 || ::pipe(err_fds.data()) != 0) {
    return {};
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(out_fds[0]);
    ::close(out_fds[1]);
    ::close(err_fds[0]);
    ::close(err_fds[1]);
    return {};
  }
  if (pid == 0) {
    ::close(out_fds[0]);
    ::close(err_fds[0]);
    (void)::dup2(out_fds[1], STDOUT_FILENO);
    (void)::dup2(err_fds[1], STDERR_FILENO);
    ::close(out_fds[1]);
    ::close(err_fds[1]);
    if (cwd.has_value()) {
      if (::chdir(cwd->c_str()) != 0) {
        ::_exit(127);
      }
    }
    for (const auto& [k, v] : extra_env) {
      (void)::setenv(k.c_str(), v.c_str(), 1);
    }
    std::vector<std::string> storage;
    storage.reserve(args.size() + 1u);
    storage.push_back(exe.string());
    for (const auto& a : args) {
      storage.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1u);
    for (auto& s : storage) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    ::execv(exe.c_str(), argv.data());
    ::_exit(127);
  }
  ::close(out_fds[1]);
  ::close(err_fds[1]);
  auto drain = [](int fd) -> std::string {
    std::string out;
    std::array<char, 1024> buf{};
    while (true) {
      const ssize_t n = ::read(fd, buf.data(), buf.size());
      if (n <= 0) {
        break;
      }
      out.append(buf.data(), static_cast<size_t>(n));
    }
    ::close(fd);
    return out;
  };
  CmdOutput res;
  res.stdout_text = drain(out_fds[0]);
  res.stderr_text = drain(err_fds[0]);
  int status = 0;
  (void)::waitpid(pid, &status, 0);
  if (WIFEXITED(status)) {
    res.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    res.exit_code = 128 + WTERMSIG(status);
  }
  return res;
}

CmdOutput RunSvpp(const std::vector<std::string>& args,
                  const std::optional<std::filesystem::path>& cwd = std::nullopt,
                  const std::vector<std::pair<std::string, std::string>>& extra_env = {}) {
  return RunExecutable(std::filesystem::path(SVPP_CLI_BIN_PATH), args, cwd, extra_env);
}

TEST(SvppIrCacheCliReuseTest, DirectCliIrCacheMissSaveHitRoundTrip) {
  const auto dir = MakeTempDir("roundtrip");
  const auto sv = dir / "dut.sv";
  const auto cache = dir / "nested" / "dut.ircache";
  WriteTextFile(sv, R"(
module dut;
  int tag = 0;
  int acc = 0;
  initial begin
    void'($value$plusargs("TAG=%d", tag));
    for (int i = 1; i <= 4; i++) begin
      acc = acc + i;
    end
    #5 $display("TAG=%0d ACC=%0d", tag, acc);
    $finish;
  end
endmodule
)");

  // 1. Cold run: miss -> compile -> atomic save.
  const auto cold = RunSvpp({"--ir-cache", cache.string(), "--json", "+TAG=11", sv.string()});
  ASSERT_EQ(cold.exit_code, 0) << cold.Combined();
  std::error_code ec;
  EXPECT_TRUE(std::filesystem::is_regular_file(cache, ec));
  EXPECT_EQ(ExtractJsonBoolField(cold.stdout_text, "used_binary_cache"), std::optional<bool>(false))
      << cold.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(cold.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << cold.stdout_text;
  const auto cold_key = ExtractJsonStringField(cold.stdout_text, "ir_cache_key");
  ASSERT_TRUE(cold_key.has_value());
  EXPECT_EQ(cold_key->size(), 64u);
  const auto cold_stdout = ExtractJsonStringField(cold.stdout_text, "stdout");
  ASSERT_TRUE(cold_stdout.has_value());
  EXPECT_NE(cold_stdout->find("TAG=11 ACC=10"), std::string::npos) << *cold_stdout;

  // 2. Warm run with different runtime plusarg & seed: direct cache hit!
  const auto warm =
      RunSvpp({"--ir-cache=" + cache.string(), "--json", "--seed", "99", "+TAG=22", sv.string()});
  ASSERT_EQ(warm.exit_code, 0) << warm.Combined();
  EXPECT_EQ(ExtractJsonBoolField(warm.stdout_text, "used_binary_cache"), std::optional<bool>(true))
      << warm.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(warm.stdout_text, "ir_cache_status"),
            std::optional<std::string>("hit"))
      << warm.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(warm.stdout_text, "ir_cache_key"), cold_key);
  const auto warm_stdout = ExtractJsonStringField(warm.stdout_text, "stdout");
  ASSERT_TRUE(warm_stdout.has_value());
  EXPECT_NE(warm_stdout->find("TAG=22 ACC=10"), std::string::npos) << *warm_stdout;

  // 3. Compile-only pre-warm (`-c`) into a fresh cache path, then `--require-ir-cache` hit.
  const auto prewarm_cache = dir / "prewarm.ircache";
  const auto prewarm = RunSvpp({"-c", "--ir-cache", prewarm_cache.string(), sv.string()});
  ASSERT_EQ(prewarm.exit_code, 0) << prewarm.Combined();
  EXPECT_TRUE(std::filesystem::is_regular_file(prewarm_cache, ec));
  const auto post_hit = RunSvpp({"--ir-cache", prewarm_cache.string(), "--require-ir-cache",
                                 "--json", "+TAG=33", sv.string()});
  ASSERT_EQ(post_hit.exit_code, 0) << post_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(post_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << post_hit.stdout_text;
  const auto post_stdout = ExtractJsonStringField(post_hit.stdout_text, "stdout");
  ASSERT_TRUE(post_stdout.has_value());
  EXPECT_NE(post_stdout->find("TAG=33 ACC=10"), std::string::npos) << *post_stdout;

  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, DirectCliRequireIrCacheMissHitCorruptAndErrors) {
  const auto dir = MakeTempDir("require");
  const auto sv = dir / "simple.sv";
  const auto cache = dir / "simple.ircache";
  WriteTextFile(sv, R"(
module simple;
  initial begin
    $display("SIMPLE_OK");
    $finish;
  end
endmodule
)");

  // Missing companion cache flag -> exit 3.
  const auto no_target = RunSvpp({"--require-ir-cache", sv.string()});
  EXPECT_EQ(no_target.exit_code, 3) << no_target.Combined();
  EXPECT_NE(no_target.stderr_text.find("--require-ir-cache"), std::string::npos)
      << no_target.stderr_text;

  // Conflicting --ir-cache and --ir-cache-dir -> exit 3.
  const auto conflict =
      RunSvpp({"--ir-cache", cache.string(), "--ir-cache-dir", dir.string(), sv.string()});
  EXPECT_EQ(conflict.exit_code, 3) << conflict.Combined();

  // Miss with --require-ir-cache -> clean non-zero exit (3) and clear error message.
  const auto miss_req = RunSvpp({"--ir-cache", cache.string(), "--require-ir-cache", sv.string()});
  EXPECT_EQ(miss_req.exit_code, 3) << miss_req.Combined();
  EXPECT_NE(miss_req.stderr_text.find("--require-ir-cache"), std::string::npos)
      << miss_req.stderr_text;
  std::error_code ec;
  EXPECT_FALSE(std::filesystem::exists(cache, ec));

  // Populate cache cleanly.
  const auto pop = RunSvpp({"--ir-cache", cache.string(), "--json", sv.string()});
  ASSERT_EQ(pop.exit_code, 0) << pop.Combined();
  ASSERT_TRUE(std::filesystem::is_regular_file(cache, ec));

  // Hit with --require-ir-cache -> exit 0.
  const auto hit_req =
      RunSvpp({"--ir-cache", cache.string(), "--require-ir-cache", "--json", sv.string()});
  ASSERT_EQ(hit_req.exit_code, 0) << hit_req.Combined();
  EXPECT_EQ(ExtractJsonBoolField(hit_req.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << hit_req.stdout_text;

  // Tamper with 1 byte of the `.ircache` payload -> --require-ir-cache must fail cleanly.
  {
    std::string raw = ReadTextFile(cache);
    ASSERT_GT(raw.size(), 64u);
    raw.back() ^= static_cast<char>(0xFFu);
    WriteTextFile(cache, raw);
  }
  const auto corrupt_req =
      RunSvpp({"--ir-cache", cache.string(), "--require-ir-cache", sv.string()});
  EXPECT_EQ(corrupt_req.exit_code, 3) << corrupt_req.Combined();
  EXPECT_NE(corrupt_req.stderr_text.find("--require-ir-cache"), std::string::npos)
      << corrupt_req.stderr_text;

  // Without --require-ir-cache, corrupt cache transparently recompiles and repairs atomically.
  const auto repaired = RunSvpp({"--ir-cache", cache.string(), "--json", sv.string()});
  ASSERT_EQ(repaired.exit_code, 0) << repaired.Combined();
  EXPECT_EQ(ExtractJsonBoolField(repaired.stdout_text, "used_binary_cache"),
            std::optional<bool>(false))
      << repaired.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(repaired.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << repaired.stdout_text;

  // Subsequent --require-ir-cache hits the repaired cache.
  const auto after_repair =
      RunSvpp({"--ir-cache", cache.string(), "--require-ir-cache", "--json", sv.string()});
  ASSERT_EQ(after_repair.exit_code, 0) << after_repair.Combined();
  EXPECT_EQ(ExtractJsonBoolField(after_repair.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << after_repair.stdout_text;

  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, IrCacheDirInvalidatesOnSourceDefineIncludeAndTopChange) {
  const auto dir = MakeTempDir("cachedir");
  const auto inc_dir = dir / "inc";
  const auto cache_dir = dir / "cache_store";
  const auto hdr = inc_dir / "defs.svh";
  const auto sv = dir / "design.sv";

  WriteTextFile(hdr, "`define HDR_CONST 7\n");
  WriteTextFile(sv, R"(
`include "defs.svh"
`ifndef MODE
`define MODE 1
`endif
module top_a;
  initial begin
    $display("TOP=A MODE=%0d HDR=%0d", `MODE, `HDR_CONST);
    $finish;
  end
endmodule
module top_b;
  initial begin
    $display("TOP=B MODE=%0d HDR=%0d", `MODE, `HDR_CONST);
    $finish;
  end
endmodule
)");

  // 1. First run: MODE=1, top_a -> miss_saved.
  const auto r1 = RunSvpp({"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "-D",
                           "MODE=1", "--top", "top_a", "--json", sv.string()});
  ASSERT_EQ(r1.exit_code, 0) << r1.Combined();
  EXPECT_EQ(ExtractJsonStringField(r1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto key1 = ExtractJsonStringField(r1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(key1.has_value());
  EXPECT_NE(
      ExtractJsonStringField(r1.stdout_text, "stdout").value_or("").find("TOP=A MODE=1 HDR=7"),
      std::string::npos);

  // 2. Identical run -> hit with same key.
  const auto r1_hit = RunSvpp({"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "-D",
                               "MODE=1", "--top", "top_a", "--json", sv.string()});
  ASSERT_EQ(r1_hit.exit_code, 0) << r1_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r1_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true));
  EXPECT_EQ(ExtractJsonStringField(r1_hit.stdout_text, "ir_cache_key"), key1);

  // 3. Change -D MODE=2 -> new key, miss_saved, 2 entries in cache_dir.
  const auto r2 = RunSvpp({"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "-D",
                           "MODE=2", "--top", "top_a", "--json", sv.string()});
  ASSERT_EQ(r2.exit_code, 0) << r2.Combined();
  EXPECT_EQ(ExtractJsonStringField(r2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto key2 = ExtractJsonStringField(r2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(key2.has_value());
  EXPECT_NE(*key2, *key1);
  EXPECT_EQ(CountIrCacheFiles(cache_dir), 2u);
  EXPECT_NE(
      ExtractJsonStringField(r2.stdout_text, "stdout").value_or("").find("TOP=A MODE=2 HDR=7"),
      std::string::npos);

  // 4. Switch back to -D MODE=1 -> still hits key1!
  const auto r1_again =
      RunSvpp({"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "-D", "MODE=1",
               "--top", "top_a", "--require-ir-cache", "--json", sv.string()});
  ASSERT_EQ(r1_again.exit_code, 0) << r1_again.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r1_again.stdout_text, "used_binary_cache"),
            std::optional<bool>(true));
  EXPECT_EQ(ExtractJsonStringField(r1_again.stdout_text, "ir_cache_key"), key1);

  // 5. Switch --top top_b -> new key, miss_saved.
  const auto r_topb = RunSvpp({"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "-D",
                               "MODE=1", "--top", "top_b", "--json", sv.string()});
  ASSERT_EQ(r_topb.exit_code, 0) << r_topb.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_topb.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  EXPECT_NE(
      ExtractJsonStringField(r_topb.stdout_text, "stdout").value_or("").find("TOP=B MODE=1 HDR=7"),
      std::string::npos);

  // 6. Modify included header under -I -> invalidates key!
  WriteTextFile(hdr, "`define HDR_CONST 42\n");
  const auto r_hdr = RunSvpp({"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "-D",
                              "MODE=1", "--top", "top_a", "--json", sv.string()});
  ASSERT_EQ(r_hdr.exit_code, 0) << r_hdr.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_hdr.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto key_hdr = ExtractJsonStringField(r_hdr.stdout_text, "ir_cache_key");
  ASSERT_TRUE(key_hdr.has_value());
  EXPECT_NE(*key_hdr, *key1);
  EXPECT_NE(
      ExtractJsonStringField(r_hdr.stdout_text, "stdout").value_or("").find("TOP=A MODE=1 HDR=42"),
      std::string::npos);

  // 7. Modify source file directly -> invalidates key!
  WriteTextFile(sv, R"(
`include "defs.svh"
module top_a;
  initial begin
    $display("MODIFIED_SRC HDR=%0d", `HDR_CONST);
    $finish;
  end
endmodule
)");
  const auto r_src = RunSvpp({"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "-D",
                              "MODE=1", "--top", "top_a", "--json", sv.string()});
  ASSERT_EQ(r_src.exit_code, 0) << r_src.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_src.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto key_src = ExtractJsonStringField(r_src.stdout_text, "ir_cache_key");
  ASSERT_TRUE(key_src.has_value());
  EXPECT_NE(*key_src, *key_hdr);
  EXPECT_NE(
      ExtractJsonStringField(r_src.stdout_text, "stdout").value_or("").find("MODIFIED_SRC HDR=42"),
      std::string::npos);

  std::error_code ec;
  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, DirectCliCachesGateSwitchAndReportsSaveFailureAndLibmapInelig) {
  const auto dir = MakeTempDir("gs_and_save_err");
  const auto sv = dir / "pull_top.sv";
  const auto cache = dir / "pull_top.ircache";
  WriteTextFile(sv, R"(
module pull_top;
  wire w;
  pullup u_pu(w);
  initial begin
    #1 $display("PULL_W=%b", w);
    $finish;
  end
endmodule
)");

  // 1. Gate/switch designs are eligible in `.ircache` v17: miss_saved then hit.
  const auto r1 = RunSvpp({"--ir-cache", cache.string(), "--json", sv.string()});
  ASSERT_EQ(r1.exit_code, 0) << r1.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r1.stdout_text, "used_binary_cache"), std::optional<bool>(false))
      << r1.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r1.stdout_text;
  EXPECT_NE(ExtractJsonStringField(r1.stdout_text, "stdout").value_or("").find("PULL_W=1"),
            std::string::npos);
  std::error_code ec;
  EXPECT_TRUE(std::filesystem::is_regular_file(cache, ec));

  const auto r2 =
      RunSvpp({"--ir-cache", cache.string(), "--require-ir-cache", "--json", sv.string()});
  ASSERT_EQ(r2.exit_code, 0) << r2.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r2.stdout_text, "used_binary_cache"), std::optional<bool>(true))
      << r2.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("hit"))
      << r2.stdout_text;
  EXPECT_NE(ExtractJsonStringField(r2.stdout_text, "stdout").value_or("").find("PULL_W=1"),
            std::string::npos);

  // 2. Save error surfaces clearly in both human stderr and JSON telemetry.
  const auto blocker = dir / "not_a_dir";
  WriteTextFile(blocker, "blocker");
  const auto bad_cache = blocker / "child.ircache";
  const auto r_save_err_human = RunSvpp({"--ir-cache", bad_cache.string(), sv.string()});
  ASSERT_EQ(r_save_err_human.exit_code, 0) << r_save_err_human.Combined();
  EXPECT_NE(r_save_err_human.stderr_text.find("failed to save"), std::string::npos)
      << r_save_err_human.stderr_text;

  const auto r_save_err_json = RunSvpp({"--ir-cache", bad_cache.string(), "--json", sv.string()});
  ASSERT_EQ(r_save_err_json.exit_code, 0) << r_save_err_json.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_save_err_json.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_save_failed"))
      << r_save_err_json.stdout_text;
  const auto err_reason = ExtractJsonStringField(r_save_err_json.stdout_text, "ir_cache_reason");
  ASSERT_TRUE(err_reason.has_value());
  EXPECT_FALSE(err_reason->empty());

  // 3. `-libmap` remains ineligible and logs ineligibility reason.
  const auto libmap = dir / "lib.map";
  WriteTextFile(libmap, "library work *.sv;\n");
  const auto lib_cache = dir / "libmap.ircache";
  const auto r_libmap =
      RunSvpp({"--ir-cache", lib_cache.string(), "-libmap", libmap.string(), "--json", sv.string()});
  ASSERT_EQ(r_libmap.exit_code, 0) << r_libmap.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_libmap.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_ineligible"))
      << r_libmap.stdout_text;

  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, SimulateSurfacesBinaryCacheTelemetryAndRequireFlag) {
  const auto dir = MakeTempDir("simulate_telemetry");
  const auto lib_dir = dir / "libs";
  const auto snap = dir / "top.svppsnap";
  const auto sidecar = std::filesystem::path(snap.string() + ".ircache");
  const auto sv = dir / "top.sv";
  WriteTextFile(sv, R"(
module top;
  initial begin
    #2 $display("SIM_TELEM_OK");
    $finish;
  end
endmodule
)");

  ASSERT_EQ(RunSvpp({"analyze", "--lib-dir", lib_dir.string(), sv.string()}).exit_code, 0);
  const auto r_elab =
      RunSvpp({"elaborate", "--lib-dir", lib_dir.string(), "--json", "-o", snap.string(), "top"});
  ASSERT_EQ(r_elab.exit_code, 0) << r_elab.Combined();
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::is_regular_file(sidecar, ec));

  // 1. `simulate --json` hits `.ircache` sidecar and reports `used_binary_cache: true`.
  const auto r_hit = RunSvpp({"simulate", snap.string(), "--require-ir-cache", "--json"});
  ASSERT_EQ(r_hit.exit_code, 0) << r_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_hit.stdout_text, "used_binary_cache"), std::optional<bool>(true))
      << r_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_hit.stdout_text, "ir_cache_status"),
            std::optional<std::string>("hit"))
      << r_hit.stdout_text;

  // 2. Remove `.ircache` sidecar: `--require-ir-cache` fails cleanly (exit 3).
  ASSERT_TRUE(std::filesystem::remove(sidecar, ec));
  const auto r_req_fail = RunSvpp({"simulate", snap.string(), "--require-ir-cache"});
  EXPECT_EQ(r_req_fail.exit_code, 3) << r_req_fail.Combined();
  EXPECT_NE(r_req_fail.stderr_text.find("--require-ir-cache"), std::string::npos)
      << r_req_fail.stderr_text;

  // 3. Without `--require-ir-cache`, `simulate --json` falls back and reports reason.
  const auto r_fallback = RunSvpp({"simulate", snap.string(), "--json"});
  ASSERT_EQ(r_fallback.exit_code, 0) << r_fallback.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_fallback.stdout_text, "used_binary_cache"),
            std::optional<bool>(false))
      << r_fallback.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_fallback.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_fallback"))
      << r_fallback.stdout_text;
  const auto fb_reason = ExtractJsonStringField(r_fallback.stdout_text, "ir_cache_reason");
  ASSERT_TRUE(fb_reason.has_value());
  EXPECT_FALSE(fb_reason->empty());

  // 4. Verbose env var surfaces fallback reason on stderr in human mode.
  const auto r_verbose =
      RunSvpp({"simulate", snap.string()}, std::nullopt, {{"SVPP_IR_CACHE_VERBOSE", "1"}});
  ASSERT_EQ(r_verbose.exit_code, 0) << r_verbose.Combined();
  EXPECT_NE(r_verbose.stderr_text.find("miss_fallback"), std::string::npos)
      << r_verbose.stderr_text;

  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, RelocatableLauncherRunsAfterDirectoryMoveAndFallback) {
  const auto root = MakeTempDir("reloc");
  const auto orig_dir = root / "build_orig";
  const auto moved_dir = root / "build_moved";
  const auto solo_dir = root / "launcher_only";
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::create_directories(orig_dir, ec));
  ASSERT_TRUE(std::filesystem::create_directories(solo_dir, ec));

  const auto sv = orig_dir / "reloc_top.sv";
  WriteTextFile(sv, R"(
module reloc_top;
  int tag = 0;
  initial begin
    void'($value$plusargs("TAG=%d", tag));
    #1 $display("RELOC_TAG=%0d", tag);
    $finish;
  end
endmodule
)");

  const auto launcher = orig_dir / "simv";
  const auto r_build = RunSvpp({"-o", launcher.string(), sv.string()});
  ASSERT_EQ(r_build.exit_code, 0) << r_build.Combined();
  ASSERT_TRUE(std::filesystem::is_regular_file(launcher, ec));

  // Verify generated launcher script uses relative resolution (`dirname`).
  const std::string script_text = ReadTextFile(launcher);
  EXPECT_NE(script_text.find("dirname"), std::string::npos) << script_text;
  EXPECT_NE(script_text.find("SNAP_REL="), std::string::npos) << script_text;

  // 1. Copy only launcher to `solo_dir` (no sidecar dir there) -> fallback to original snapshot.
  const auto solo_launcher = solo_dir / "simv";
  std::filesystem::copy_file(launcher, solo_launcher, ec);
  ASSERT_FALSE(ec) << ec.message();
  const auto r_fallback =
      RunExecutable(solo_launcher, {"--json", "--require-ir-cache", "+TAG=55"}, root);
  ASSERT_EQ(r_fallback.exit_code, 0) << r_fallback.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_fallback.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r_fallback.stdout_text;
  EXPECT_NE(
      ExtractJsonStringField(r_fallback.stdout_text, "stdout").value_or("").find("RELOC_TAG=55"),
      std::string::npos);

  // 2. Move the entire build directory (`orig_dir` -> `moved_dir`) so original path disappears.
  std::filesystem::rename(orig_dir, moved_dir, ec);
  ASSERT_FALSE(ec) << ec.message();
  ASSERT_FALSE(std::filesystem::exists(orig_dir, ec));

  const auto moved_launcher = moved_dir / "simv";
  const auto r_moved =
      RunExecutable(moved_launcher, {"--json", "--require-ir-cache", "+TAG=99"}, root);
  ASSERT_EQ(r_moved.exit_code, 0) << r_moved.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_moved.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r_moved.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_moved.stdout_text, "ir_cache_status"),
            std::optional<std::string>("hit"))
      << r_moved.stdout_text;
  EXPECT_NE(ExtractJsonStringField(r_moved.stdout_text, "stdout").value_or("").find("RELOC_TAG=99"),
            std::string::npos);

  (void)std::filesystem::remove_all(root, ec);
}

TEST(SvppIrCacheCliReuseTest, UnpairedTickBeforeIncludeStillInvalidatesOnHeaderEdit) {
  const auto dir = MakeTempDir("tick_include");
  const auto inc_dir = dir / "inc";
  const auto cache_dir = dir / "cache";
  const auto hdr = inc_dir / "defs.svh";
  const auto sv = dir / "tick_top.sv";

  WriteTextFile(hdr, "`define VAL 11\n");
  WriteTextFile(sv, R"(
module tick_top;
  localparam logic [7:0] X = 8'hFF;
`include "defs.svh"
  initial begin
    $display("X=%0h VAL=%0d", X, `VAL);
    $finish;
  end
endmodule
)");

  const auto r1 = RunSvpp(
      {"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "--json", sv.string()});
  ASSERT_EQ(r1.exit_code, 0) << r1.Combined();
  EXPECT_EQ(ExtractJsonStringField(r1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto k1 = ExtractJsonStringField(r1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k1.has_value());
  EXPECT_NE(ExtractJsonStringField(r1.stdout_text, "stdout").value_or("").find("X=ff VAL=11"),
            std::string::npos);

  // Edit header after an odd count of `'` (`8'hFF`): key must invalidate and output must update.
  WriteTextFile(hdr, "`define VAL 29\n");
  const auto r2 = RunSvpp(
      {"--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "--json", sv.string()});
  ASSERT_EQ(r2.exit_code, 0) << r2.Combined();
  EXPECT_EQ(ExtractJsonStringField(r2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto k2 = ExtractJsonStringField(r2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k2.has_value());
  EXPECT_NE(*k2, *k1);
  EXPECT_NE(ExtractJsonStringField(r2.stdout_text, "stdout").value_or("").find("X=ff VAL=29"),
            std::string::npos);

  std::error_code ec;
  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, IrCacheDirInvalidatesOnYLibDirAndVFileIncludedHeaderEdits) {
  const auto dir = MakeTempDir("lib_invalidation");
  const auto cache_dir = dir / "cache";
  const auto inc_dir = dir / "inc";
  const auto y_dir = dir / "ylib";
  const auto v_hdr = inc_dir / "vcell_hdr.svh";
  const auto v_file = dir / "vcells.sv";
  const auto y_cell = y_dir / "ycell.sv";
  const auto top_sv = dir / "top.sv";

  WriteTextFile(v_hdr, "`define VCELL_OUT 8'd10\n");
  WriteTextFile(v_file, R"(
`include "vcell_hdr.svh"
module vcell(output logic [7:0] q);
  assign q = `VCELL_OUT;
endmodule
)");
  WriteTextFile(y_cell, R"(
module ycell(output logic [7:0] q);
  assign q = 8'd3;
endmodule
)");
  WriteTextFile(top_sv, R"(
module top;
  logic [7:0] vq, yq;
  vcell u_v(.q(vq));
  ycell u_y(.q(yq));
  initial begin
    #1 $display("VQ=%0d YQ=%0d", vq, yq);
    $finish;
  end
endmodule
)");

  const std::vector<std::string> base_args = {
      "--ir-cache-dir",
      cache_dir.string(),
      "-I",
      inc_dir.string(),
      "-v",
      v_file.string(),
      "-y",
      y_dir.string(),
      "--json",
      top_sv.string(),
  };

  // 1. Cold run -> miss_saved.
  const auto r1 = RunSvpp(base_args);
  ASSERT_EQ(r1.exit_code, 0) << r1.Combined();
  EXPECT_EQ(ExtractJsonStringField(r1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto k1 = ExtractJsonStringField(r1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k1.has_value());
  EXPECT_NE(ExtractJsonStringField(r1.stdout_text, "stdout").value_or("").find("VQ=10 YQ=3"),
            std::string::npos);

  // 2. Warm run -> hit.
  const auto r1_hit = RunSvpp(base_args);
  ASSERT_EQ(r1_hit.exit_code, 0) << r1_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r1_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true));
  EXPECT_EQ(ExtractJsonStringField(r1_hit.stdout_text, "ir_cache_key"), k1);

  // 3. Edit `-y` library file -> invalidates cache key & updates YQ!
  WriteTextFile(y_cell, R"(
module ycell(output logic [7:0] q);
  assign q = 8'd7;
endmodule
)");
  const auto r2 = RunSvpp(base_args);
  ASSERT_EQ(r2.exit_code, 0) << r2.Combined();
  EXPECT_EQ(ExtractJsonStringField(r2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto k2 = ExtractJsonStringField(r2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k2.has_value());
  EXPECT_NE(*k2, *k1);
  EXPECT_NE(ExtractJsonStringField(r2.stdout_text, "stdout").value_or("").find("VQ=10 YQ=7"),
            std::string::npos);

  // 4. Edit header included by `-v` library file -> invalidates cache key & updates VQ!
  WriteTextFile(v_hdr, "`define VCELL_OUT 8'd25\n");
  const auto r3 = RunSvpp(base_args);
  ASSERT_EQ(r3.exit_code, 0) << r3.Combined();
  EXPECT_EQ(ExtractJsonStringField(r3.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"));
  const auto k3 = ExtractJsonStringField(r3.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k3.has_value());
  EXPECT_NE(*k3, *k2);
  EXPECT_NE(ExtractJsonStringField(r3.stdout_text, "stdout").value_or("").find("VQ=25 YQ=7"),
            std::string::npos);

  std::error_code ec;
  (void)std::filesystem::remove_all(dir, ec);
}

#endif  // !_WIN32

}  // namespace
