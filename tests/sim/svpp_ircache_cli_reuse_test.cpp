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

  // 3. `-libmap` is cache-eligible (`miss_saved` -> `hit`) and invalidates cleanly when either
  //    a mapped library `.sv` file or `lib.map` itself is edited.
  const auto lm_dir = dir / "libmap_case";
  const auto lib_a_cell = lm_dir / "lib_a" / "cell.sv";
  const auto lib_b_cell = lm_dir / "lib_b" / "cell.sv";
  const auto lm_top = lm_dir / "top_cfg.sv";
  const auto libmap = lm_dir / "lib.map";
  const auto lib_cache = lm_dir / "libmap.ircache";
  WriteTextFile(lib_a_cell, "module lm_leaf; initial $display(\"LM_VAL=11\"); endmodule\n");
  WriteTextFile(lib_b_cell, "module lm_leaf; initial $display(\"LM_VAL=99\"); endmodule\n");
  WriteTextFile(lm_top, R"(
module lm_top;
  lm_leaf u0();
  initial begin
    #1 $finish;
  end
endmodule
config cfg_lm;
  design lm_top;
  default liblist lib_a;
endconfig
)");
  WriteTextFile(libmap, "library lib_a " + lib_a_cell.string() + ";\n");

  const std::vector<std::string> lm_args = {
      "--ir-cache", lib_cache.string(), "-libmap", libmap.string(),
      "-config",    "cfg_lm",           "--json",  lm_top.string(),
  };
  const auto r_lm1 = RunSvpp(lm_args);
  ASSERT_EQ(r_lm1.exit_code, 0) << r_lm1.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_lm1.stdout_text, "used_binary_cache"),
            std::optional<bool>(false))
      << r_lm1.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_lm1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r_lm1.stdout_text;
  const auto lm_k1 = ExtractJsonStringField(r_lm1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(lm_k1.has_value());
  EXPECT_NE(ExtractJsonStringField(r_lm1.stdout_text, "stdout").value_or("").find("LM_VAL=11"),
            std::string::npos);

  // Warm run -> hit!
  const auto r_lm_hit = RunSvpp(lm_args);
  ASSERT_EQ(r_lm_hit.exit_code, 0) << r_lm_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_lm_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r_lm_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_lm_hit.stdout_text, "ir_cache_status"),
            std::optional<std::string>("hit"))
      << r_lm_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_lm_hit.stdout_text, "ir_cache_key"), lm_k1);

  // Edit mapped library `.sv` file -> invalidates & updates output!
  WriteTextFile(lib_a_cell, "module lm_leaf; initial $display(\"LM_VAL=22\"); endmodule\n");
  const auto r_lm2 = RunSvpp(lm_args);
  ASSERT_EQ(r_lm2.exit_code, 0) << r_lm2.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_lm2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r_lm2.stdout_text;
  const auto lm_k2 = ExtractJsonStringField(r_lm2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(lm_k2.has_value());
  EXPECT_NE(*lm_k2, *lm_k1);
  EXPECT_NE(ExtractJsonStringField(r_lm2.stdout_text, "stdout").value_or("").find("LM_VAL=22"),
            std::string::npos);

  // Edit `lib.map` itself to point `lib_a` at `lib_b/cell.sv` -> invalidates & updates output!
  WriteTextFile(libmap, "library lib_a " + lib_b_cell.string() + ";\n");
  const auto r_lm3 = RunSvpp(lm_args);
  ASSERT_EQ(r_lm3.exit_code, 0) << r_lm3.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_lm3.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r_lm3.stdout_text;
  const auto lm_k3 = ExtractJsonStringField(r_lm3.stdout_text, "ir_cache_key");
  ASSERT_TRUE(lm_k3.has_value());
  EXPECT_NE(*lm_k3, *lm_k2);
  EXPECT_NE(ExtractJsonStringField(r_lm3.stdout_text, "stdout").value_or("").find("LM_VAL=99"),
            std::string::npos);

  // Subsequent warm run hits cleanly.
  const auto r_lm3_hit = RunSvpp(lm_args);
  ASSERT_EQ(r_lm3_hit.exit_code, 0) << r_lm3_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_lm3_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r_lm3_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_lm3_hit.stdout_text, "ir_cache_key"), lm_k3);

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

TEST(SvppIrCacheCliReuseTest, DepManifestTracksMacroIncludeAndIgnoresDeadIfdefInclude) {
  const auto dir = MakeTempDir("macro_dep_manifest");
  const auto inc_dir = dir / "inc";
  const auto cache_dir = dir / "cache";
  const auto real_hdr = inc_dir / "real_hdr.svh";
  const auto dead_hdr = inc_dir / "dead_hdr.svh";
  const auto sv = dir / "macro_top.sv";

  WriteTextFile(real_hdr, "`define MACRO_VAL 17\n");
  WriteTextFile(dead_hdr, "`define DEAD_VAL 1\n");
  WriteTextFile(sv, R"(
`ifdef NEVER_DEFINED
`include "dead_hdr.svh"
`endif
`define HDR_FILE "real_hdr.svh"
`include `HDR_FILE
module macro_top;
  initial begin
    $display("MACRO_VAL=%0d", `MACRO_VAL);
    $finish;
  end
endmodule
)");

  const std::vector<std::string> args = {
      "--ir-cache-dir", cache_dir.string(), "-I", inc_dir.string(), "--json", sv.string(),
  };

  // 1. Cold run: miss_saved, captures macro-expanded include in FlatBuffers DepManifest.
  const auto r1 = RunSvpp(args);
  ASSERT_EQ(r1.exit_code, 0) << r1.Combined();
  EXPECT_EQ(ExtractJsonStringField(r1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r1.stdout_text;
  const auto k1 = ExtractJsonStringField(r1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k1.has_value());
  EXPECT_NE(ExtractJsonStringField(r1.stdout_text, "stdout").value_or("").find("MACRO_VAL=17"),
            std::string::npos);

  // 2. Edit `` `ifdef NEVER_DEFINED `` dead include: DepManifest ignores it -> cache HIT!
  WriteTextFile(dead_hdr, "`define DEAD_VAL 999\n");
  const auto r_dead = RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache", "-I",
                               inc_dir.string(), "--json", sv.string()});
  ASSERT_EQ(r_dead.exit_code, 0) << r_dead.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_dead.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r_dead.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_dead.stdout_text, "ir_cache_status"),
            std::optional<std::string>("hit"))
      << r_dead.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_dead.stdout_text, "ir_cache_key"), k1);

  // 3. Edit macro-expanded `real_hdr.svh`: DepManifest invalidates cleanly -> new output!
  WriteTextFile(real_hdr, "`define MACRO_VAL 88\n");
  const auto r2 = RunSvpp(args);
  ASSERT_EQ(r2.exit_code, 0) << r2.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r2.stdout_text, "used_binary_cache"), std::optional<bool>(false))
      << r2.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r2.stdout_text;
  const auto k2 = ExtractJsonStringField(r2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k2.has_value());
  EXPECT_NE(*k2, *k1);
  EXPECT_NE(ExtractJsonStringField(r2.stdout_text, "stdout").value_or("").find("MACRO_VAL=88"),
            std::string::npos);

  // 4. Warm run hits updated artifact cleanly.
  const auto r2_hit = RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache", "-I",
                               inc_dir.string(), "--json", sv.string()});
  ASSERT_EQ(r2_hit.exit_code, 0) << r2_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r2_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r2_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r2_hit.stdout_text, "ir_cache_key"), k2);

  std::error_code ec;
  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, EnvIrCacheDirEnableAndNoCacheOptOut) {
  const auto dir = MakeTempDir("env_ircache");
  const auto env_cache_dir = dir / "env_cache";
  const auto sv = dir / "env_top.sv";
  WriteTextFile(sv, R"(
module env_top;
  initial begin
    $display("ENV_CACHE_OK");
    $finish;
  end
endmodule
)");

  // 1. Default (neither CLI flags nor SVPP_IR_CACHE_DIR): frozen `--json` omits ir_cache_status.
  const auto r_default = RunSvpp({"--json", sv.string()}, std::nullopt,
                                 {{"SVPP_IR_CACHE_DIR", ""}, {"SVPP_NO_CACHE", ""}});
  ASSERT_EQ(r_default.exit_code, 0) << r_default.Combined();
  EXPECT_FALSE(ExtractJsonStringField(r_default.stdout_text, "ir_cache_status").has_value())
      << r_default.stdout_text;
  EXPECT_FALSE(ExtractJsonBoolField(r_default.stdout_text, "used_binary_cache").has_value())
      << r_default.stdout_text;

  // 2. SVPP_IR_CACHE_DIR enables directory IR caching (`miss_saved` -> `hit`).
  const std::vector<std::pair<std::string, std::string>> env_on = {
      {"SVPP_IR_CACHE_DIR", env_cache_dir.string()},
      {"SVPP_NO_CACHE", "0"},
  };
  const auto r_cold = RunSvpp({"--json", sv.string()}, std::nullopt, env_on);
  ASSERT_EQ(r_cold.exit_code, 0) << r_cold.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_cold.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r_cold.stdout_text;
  const auto k_env = ExtractJsonStringField(r_cold.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k_env.has_value());

  const auto r_warm = RunSvpp({"--json", sv.string()}, std::nullopt, env_on);
  ASSERT_EQ(r_warm.exit_code, 0) << r_warm.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_warm.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r_warm.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_warm.stdout_text, "ir_cache_status"),
            std::optional<std::string>("hit"))
      << r_warm.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_warm.stdout_text, "ir_cache_key"), k_env);

  // 3. SVPP_NO_CACHE=1 disables SVPP_IR_CACHE_DIR cleanly.
  const auto r_optout =
      RunSvpp({"--json", sv.string()}, std::nullopt,
              {{"SVPP_IR_CACHE_DIR", env_cache_dir.string()}, {"SVPP_NO_CACHE", "1"}});
  ASSERT_EQ(r_optout.exit_code, 0) << r_optout.Combined();
  EXPECT_FALSE(ExtractJsonStringField(r_optout.stdout_text, "ir_cache_status").has_value())
      << r_optout.stdout_text;

  // 4. SVPP_IR_CACHE_DIR=off disables IR caching cleanly.
  const auto r_off = RunSvpp({"--json", sv.string()}, std::nullopt,
                             {{"SVPP_IR_CACHE_DIR", "off"}, {"SVPP_NO_CACHE", "0"}});
  ASSERT_EQ(r_off.exit_code, 0) << r_off.Combined();
  EXPECT_FALSE(ExtractJsonStringField(r_off.stdout_text, "ir_cache_status").has_value())
      << r_off.stdout_text;

  std::error_code ec;
  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, YLibDirShadowingAdditionInvalidatesDepManifest) {
  const auto dir = MakeTempDir("ylib_shadow");
  const auto cache_dir = dir / "cache";
  const auto y_first = dir / "y_first";
  const auto y_second = dir / "y_second";
  const auto top_sv = dir / "top.sv";
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::create_directories(y_first, ec));
  ASSERT_TRUE(std::filesystem::create_directories(y_second, ec));

  WriteTextFile(y_second / "scell.sv", R"(
module scell(output logic [7:0] q);
  assign q = 8'd12;
endmodule
)");
  WriteTextFile(top_sv, R"(
module top;
  logic [7:0] q;
  scell u(.q(q));
  initial begin
    #1 $display("SC=%0d", q);
    $finish;
  end
endmodule
)");

  const std::vector<std::string> base_args = {
      "--ir-cache-dir", cache_dir.string(), "-y", y_first.string(),
      "-y",             y_second.string(),  "--json", top_sv.string(),
  };

  // 1. Cold run resolves `scell` from `y_second` (`y_first` is empty).
  const auto r1 = RunSvpp(base_args);
  ASSERT_EQ(r1.exit_code, 0) << r1.Combined();
  EXPECT_EQ(ExtractJsonStringField(r1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r1.stdout_text;
  const auto k1 = ExtractJsonStringField(r1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k1.has_value());
  EXPECT_NE(ExtractJsonStringField(r1.stdout_text, "stdout").value_or("").find("SC=12"),
            std::string::npos);

  // 2. Warm run hits cleanly.
  const auto r1_hit = RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache", "-y",
                               y_first.string(), "-y", y_second.string(), "--json",
                               top_sv.string()});
  ASSERT_EQ(r1_hit.exit_code, 0) << r1_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r1_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r1_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r1_hit.stdout_text, "ir_cache_key"), k1);

  // 3. Add a new shadowing `scell.sv` into `y_first`: LibDirSnapshot detects new entry -> miss!
  WriteTextFile(y_first / "scell.sv", R"(
module scell(output logic [7:0] q);
  assign q = 8'd77;
endmodule
)");
  const auto r2 = RunSvpp(base_args);
  ASSERT_EQ(r2.exit_code, 0) << r2.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r2.stdout_text, "used_binary_cache"), std::optional<bool>(false))
      << r2.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r2.stdout_text;
  const auto k2 = ExtractJsonStringField(r2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k2.has_value());
  EXPECT_NE(*k2, *k1);
  EXPECT_NE(ExtractJsonStringField(r2.stdout_text, "stdout").value_or("").find("SC=77"),
            std::string::npos);

  // 4. Subsequent run hits the shadowed cache entry cleanly.
  const auto r2_hit = RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache", "-y",
                               y_first.string(), "-y", y_second.string(), "--json",
                               top_sv.string()});
  ASSERT_EQ(r2_hit.exit_code, 0) << r2_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r2_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r2_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r2_hit.stdout_text, "ir_cache_key"), k2);

  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, IncludePathShadowingInvalidatesDirectCliDepManifest) {
  const auto dir = MakeTempDir("inc_shadow");
  const auto cache_dir = dir / "cache";
  const auto dir1 = dir / "inc1";
  const auto dir2 = dir / "inc2";
  const auto src_dir = dir / "src";
  const auto top_sv = src_dir / "top.sv";
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::create_directories(dir1, ec));
  ASSERT_TRUE(std::filesystem::create_directories(dir2, ec));
  ASSERT_TRUE(std::filesystem::create_directories(src_dir, ec));

  WriteTextFile(dir2 / "cfg.svh", "`define SHADOW_X 1\n");
  WriteTextFile(top_sv, R"(
`include "cfg.svh"
module inc_shadow_top;
  initial begin
    $display("SHADOW_X=%0d", `SHADOW_X);
    $finish;
  end
endmodule
)");

  const std::vector<std::string> base_args = {
      "--ir-cache-dir", cache_dir.string(), "-I", dir1.string(),
      "-I",             dir2.string(),      "--json", top_sv.string(),
  };

  // 1. Cold run: resolves `cfg.svh` from `dir2` (`dir1` is empty).
  const auto r1 = RunSvpp(base_args);
  ASSERT_EQ(r1.exit_code, 0) << r1.Combined();
  EXPECT_EQ(ExtractJsonStringField(r1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r1.stdout_text;
  const auto k1 = ExtractJsonStringField(r1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k1.has_value());
  EXPECT_NE(ExtractJsonStringField(r1.stdout_text, "stdout").value_or("").find("SHADOW_X=1"),
            std::string::npos);

  // 2. Warm run hits cleanly.
  const auto r1_hit =
      RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache", "-I", dir1.string(),
               "-I", dir2.string(), "--json", top_sv.string()});
  ASSERT_EQ(r1_hit.exit_code, 0) << r1_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r1_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r1_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r1_hit.stdout_text, "ir_cache_key"), k1);

  // 3. Create shadowing `dir1/cfg.svh` in earlier `-I dir1`: must invalidate and produce X=2!
  WriteTextFile(dir1 / "cfg.svh", "`define SHADOW_X 2\n");
  const auto r2 = RunSvpp(base_args);
  ASSERT_EQ(r2.exit_code, 0) << r2.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r2.stdout_text, "used_binary_cache"), std::optional<bool>(false))
      << r2.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r2.stdout_text;
  const auto k2 = ExtractJsonStringField(r2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k2.has_value());
  EXPECT_NE(*k2, *k1);
  EXPECT_NE(ExtractJsonStringField(r2.stdout_text, "stdout").value_or("").find("SHADOW_X=2"),
            std::string::npos);

  // 4. Warm run hits updated key `k2`.
  const auto r2_hit =
      RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache", "-I", dir1.string(),
               "-I", dir2.string(), "--json", top_sv.string()});
  ASSERT_EQ(r2_hit.exit_code, 0) << r2_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r2_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r2_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r2_hit.stdout_text, "ir_cache_key"), k2);

  // 5. Create root-dir shadowing `<dir_of_top.sv>/cfg.svh`: must invalidate and produce X=3!
  WriteTextFile(src_dir / "cfg.svh", "`define SHADOW_X 3\n");
  const auto r3 = RunSvpp(base_args);
  ASSERT_EQ(r3.exit_code, 0) << r3.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r3.stdout_text, "used_binary_cache"), std::optional<bool>(false))
      << r3.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r3.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r3.stdout_text;
  const auto k3 = ExtractJsonStringField(r3.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k3.has_value());
  EXPECT_NE(*k3, *k2);
  EXPECT_NE(ExtractJsonStringField(r3.stdout_text, "stdout").value_or("").find("SHADOW_X=3"),
            std::string::npos);

  // 6. Warm run hits updated key `k3`.
  const auto r3_hit =
      RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache", "-I", dir1.string(),
               "-I", dir2.string(), "--json", top_sv.string()});
  ASSERT_EQ(r3_hit.exit_code, 0) << r3_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r3_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r3_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r3_hit.stdout_text, "ir_cache_key"), k3);

  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, LibmapGlobAndIncludeClosureInvalidatesCache) {
  const auto dir = MakeTempDir("libmap_glob_inc");
  const auto cache_dir = dir / "cache";
  const auto rtl_a = dir / "rtl" / "cell_a.sv";
  const auto extra_cell = dir / "extra" / "cell_e.sv";
  const auto extra_alt = dir / "extra_alt" / "cell_e.sv";
  const auto map_cell = dir / "map_rtl" / "cell_m.sv";
  const auto extra_map = dir / "extra.map";
  const auto sub_map = dir / "maps" / "m1.map";
  const auto root_map = dir / "lib.map";
  const auto top_sv = dir / "top.sv";

  WriteTextFile(rtl_a, "module rtl_a(output logic [7:0] q); assign q = 8'd10; endmodule\n");
  WriteTextFile(extra_cell,
                "module extra_cell(output logic [7:0] q); assign q = 8'd20; endmodule\n");
  WriteTextFile(extra_alt,
                "module extra_cell(output logic [7:0] q); assign q = 8'd25; endmodule\n");
  WriteTextFile(map_cell, "module map_cell(output logic [7:0] q); assign q = 8'd30; endmodule\n");
  WriteTextFile(extra_map, "library extra_lib ./extra/*.sv;\n");
  WriteTextFile(sub_map, "library map_lib ../map_rtl/*.sv;\n");
  WriteTextFile(root_map,
                "library rtl ./rtl/*.sv;\ninclude ./extra.map;\ninclude ./maps/*.map;\n");
  WriteTextFile(top_sv, R"(
module top;
  logic [7:0] qa, qe, qm;
  rtl_a u_a(.q(qa));
  extra_cell u_e(.q(qe));
  map_cell u_m(.q(qm));
  initial begin
    #1 $display("A=%0d E=%0d M=%0d", qa, qe, qm);
    $finish;
  end
endmodule
config cfg_glob;
  design top;
  default liblist rtl extra_lib map_lib;
endconfig
)");

  const std::vector<std::string> args = {
      "--ir-cache-dir", cache_dir.string(), "-libmap", root_map.string(),
      "-config",        "cfg_glob",         "--json",  top_sv.string(),
  };

  // 1. Cold run: miss_saved.
  const auto r1 = RunSvpp(args);
  ASSERT_EQ(r1.exit_code, 0) << r1.Combined();
  EXPECT_EQ(ExtractJsonStringField(r1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r1.stdout_text;
  const auto k1 = ExtractJsonStringField(r1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k1.has_value());
  EXPECT_NE(ExtractJsonStringField(r1.stdout_text, "stdout").value_or("").find("A=10 E=20 M=30"),
            std::string::npos);

  // 2. Warm run: hit.
  const auto r1_hit = RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache",
                               "-libmap", root_map.string(), "-config", "cfg_glob", "--json",
                               top_sv.string()});
  ASSERT_EQ(r1_hit.exit_code, 0) << r1_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r1_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r1_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r1_hit.stdout_text, "ir_cache_key"), k1);

  // 3. Edit glob-matched `rtl/cell_a.sv` -> invalidates cleanly!
  WriteTextFile(rtl_a, "module rtl_a(output logic [7:0] q); assign q = 8'd15; endmodule\n");
  const auto r2 = RunSvpp(args);
  ASSERT_EQ(r2.exit_code, 0) << r2.Combined();
  EXPECT_EQ(ExtractJsonStringField(r2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r2.stdout_text;
  const auto k2 = ExtractJsonStringField(r2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k2.has_value());
  EXPECT_NE(*k2, *k1);
  EXPECT_NE(ExtractJsonStringField(r2.stdout_text, "stdout").value_or("").find("A=15 E=20 M=30"),
            std::string::npos);

  // 4. Edit included `extra.map` -> invalidates cleanly!
  WriteTextFile(extra_map, "library extra_lib ./extra_alt/*.sv;\n");
  const auto r3 = RunSvpp(args);
  ASSERT_EQ(r3.exit_code, 0) << r3.Combined();
  EXPECT_EQ(ExtractJsonStringField(r3.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r3.stdout_text;
  const auto k3 = ExtractJsonStringField(r3.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k3.has_value());
  EXPECT_NE(*k3, *k2);
  EXPECT_NE(ExtractJsonStringField(r3.stdout_text, "stdout").value_or("").find("A=15 E=25 M=30"),
            std::string::npos);

  // 5. Edit file matched via glob-included `./maps/*.map` -> invalidates cleanly!
  WriteTextFile(map_cell, "module map_cell(output logic [7:0] q); assign q = 8'd35; endmodule\n");
  const auto r4 = RunSvpp(args);
  ASSERT_EQ(r4.exit_code, 0) << r4.Combined();
  EXPECT_EQ(ExtractJsonStringField(r4.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r4.stdout_text;
  const auto k4 = ExtractJsonStringField(r4.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k4.has_value());
  EXPECT_NE(*k4, *k3);
  EXPECT_NE(ExtractJsonStringField(r4.stdout_text, "stdout").value_or("").find("A=15 E=25 M=35"),
            std::string::npos);

  // 6. Warm run hits cleanly.
  const auto r4_hit = RunSvpp({"--ir-cache-dir", cache_dir.string(), "--require-ir-cache",
                               "-libmap", root_map.string(), "-config", "cfg_glob", "--json",
                               top_sv.string()});
  ASSERT_EQ(r4_hit.exit_code, 0) << r4_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r4_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r4_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r4_hit.stdout_text, "ir_cache_key"), k4);

  std::error_code ec;
  (void)std::filesystem::remove_all(dir, ec);
}

TEST(SvppIrCacheCliReuseTest, CrossCwdUnitCasAndIrCacheDirInvalidateOnIncludeEdit) {
  const auto dir = MakeTempDir("cross_cwd_cas");
  const auto cwd_a = dir / "cwd_a";
  const auto cwd_b = dir / "cwd_b";
  const auto unit_cas = dir / "unit_cas";
  const auto ir_cache_dir = dir / "ir_cache";
  const auto inc_dir = cwd_a / "inc";
  const auto defs_hdr = inc_dir / "defs.svh";
  const auto pkg_sv = cwd_a / "pkg_u.sv";
  const auto top_sv = cwd_a / "top.sv";
  std::error_code ec;
  ASSERT_TRUE(std::filesystem::create_directories(cwd_a, ec));
  ASSERT_TRUE(std::filesystem::create_directories(cwd_b, ec));

  WriteTextFile(defs_hdr, "`define CROSS_VAL 41\n");
  WriteTextFile(pkg_sv, R"(
`include "defs.svh"
package cross_pkg;
  localparam int PVAL = `CROSS_VAL;
endpackage
)");
  WriteTextFile(top_sv, R"(
module cross_top;
  initial begin
    $display("CROSS=%0d", cross_pkg::PVAL);
    $finish;
  end
endmodule
)");

  const std::vector<std::pair<std::string, std::string>> cas_env = {
      {"SVPP_CACHE_DIR", unit_cas.string()},
      {"SVPP_NO_CACHE", "0"},
      {"SVPP_IR_CACHE_DIR", ""},
  };

  // 1. Populate Unit CAS from CWD A with relative `-I inc`.
  const auto r_a =
      RunSvpp({"-sfcu", "-I", "inc", "--json", "pkg_u.sv", "top.sv"}, cwd_a, cas_env);
  ASSERT_EQ(r_a.exit_code, 0) << r_a.Combined();
  EXPECT_NE(ExtractJsonStringField(r_a.stdout_text, "stdout").value_or("").find("CROSS=41"),
            std::string::npos);

  // 2. Run from CWD B with `--ir-cache-dir` and absolute paths.
  const std::vector<std::string> b_args = {
      "--ir-cache-dir", ir_cache_dir.string(), "-sfcu", "-I", inc_dir.string(), "--json",
      pkg_sv.string(),  top_sv.string(),
  };
  const auto r_b1 = RunSvpp(b_args, cwd_b, cas_env);
  ASSERT_EQ(r_b1.exit_code, 0) << r_b1.Combined();
  EXPECT_EQ(ExtractJsonStringField(r_b1.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r_b1.stdout_text;
  const auto k1 = ExtractJsonStringField(r_b1.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k1.has_value());
  EXPECT_NE(ExtractJsonStringField(r_b1.stdout_text, "stdout").value_or("").find("CROSS=41"),
            std::string::npos);

  // 3. Warm run from CWD B hits `--ir-cache-dir` cleanly.
  const auto r_b1_hit = RunSvpp({"--ir-cache-dir", ir_cache_dir.string(), "--require-ir-cache",
                                 "-sfcu", "-I", inc_dir.string(), "--json", pkg_sv.string(),
                                 top_sv.string()},
                                cwd_b, cas_env);
  ASSERT_EQ(r_b1_hit.exit_code, 0) << r_b1_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_b1_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r_b1_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_b1_hit.stdout_text, "ir_cache_key"), k1);

  // 4. Edit `inc/defs.svh`, then re-run from CWD B: both IR cache and Unit CAS invalidate!
  WriteTextFile(defs_hdr, "`define CROSS_VAL 92\n");
  const auto r_b2 = RunSvpp(b_args, cwd_b, cas_env);
  ASSERT_EQ(r_b2.exit_code, 0) << r_b2.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_b2.stdout_text, "used_binary_cache"),
            std::optional<bool>(false))
      << r_b2.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_b2.stdout_text, "ir_cache_status"),
            std::optional<std::string>("miss_saved"))
      << r_b2.stdout_text;
  const auto k2 = ExtractJsonStringField(r_b2.stdout_text, "ir_cache_key");
  ASSERT_TRUE(k2.has_value());
  EXPECT_NE(*k2, *k1);
  EXPECT_NE(ExtractJsonStringField(r_b2.stdout_text, "stdout").value_or("").find("CROSS=92"),
            std::string::npos);

  // 5. Warm run from CWD B hits updated entry cleanly.
  const auto r_b2_hit = RunSvpp({"--ir-cache-dir", ir_cache_dir.string(), "--require-ir-cache",
                                 "-sfcu", "-I", inc_dir.string(), "--json", pkg_sv.string(),
                                 top_sv.string()},
                                cwd_b, cas_env);
  ASSERT_EQ(r_b2_hit.exit_code, 0) << r_b2_hit.Combined();
  EXPECT_EQ(ExtractJsonBoolField(r_b2_hit.stdout_text, "used_binary_cache"),
            std::optional<bool>(true))
      << r_b2_hit.stdout_text;
  EXPECT_EQ(ExtractJsonStringField(r_b2_hit.stdout_text, "ir_cache_key"), k2);

  (void)std::filesystem::remove_all(dir, ec);
}

#endif  // !_WIN32

}  // namespace
