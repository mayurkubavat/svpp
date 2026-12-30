/// @file svpp_cli_parity_test.cpp
/// @brief Adversarial CLI parity & hardening regression suite covering Wave 2 items C1-C7:
///   - C1: Unified seed & randomization parity (`--seed`, `-seed`, `-svseed`, `+ntb_random_seed*`)
///   - C2: `-timescale` default vs `-override_timescale` uniform override (no post-compile clobber)
///   - C3: UVM report summary severity-only + unsummarized runtime errors + `$stop` + exit codes
///   - C4: Relative `-C -f/-F`, Wave 1A filelist fields, `-D`/`-G` validation, `work_dir`
///   - C5: `+UVM_*` plusarg order and `sv++ batch` comma-safe plusargs / override precedence / CRV
///   - C6: Drop-in compat flags, logfile teeing (`-l`), `-sv_root`/`-sv_liblist`, C-source
///   rejection
///   - C7: 3-step `analyze`/`elaborate`/`simulate`, Tcl (`-input @...`, `final`, order-independent
///         `-i`/`-ucli`, extensionless `-do`, `--vpi`), `--strict-time-limit`, `--junit` UVM names,
///         `check --upf`/`--json`, and pre-scanned JSON errors.

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>
#include <yyjson.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "svpp/vpi/vpi.hpp"

namespace {

struct CmdOutput {
  int exit_code = -1;
  std::string stdout_text;
  std::string stderr_text;
  std::string combined() const { return stdout_text + stderr_text; }
};

CmdOutput RunSvppSplit(const std::vector<std::string>& args,
                       const std::optional<std::filesystem::path>& cwd = std::nullopt,
                       const std::optional<std::string>& stdin_data = std::nullopt,
                       const std::vector<std::pair<std::string, std::string>>& extra_env = {}) {
  std::array<int, 2> out_fds{-1, -1};
  std::array<int, 2> err_fds{-1, -1};
  std::array<int, 2> in_fds{-1, -1};
  if (::pipe(out_fds.data()) != 0 || ::pipe(err_fds.data()) != 0) {
    return {};
  }
  if (stdin_data.has_value() && ::pipe(in_fds.data()) != 0) {
    ::close(out_fds[0]);
    ::close(out_fds[1]);
    ::close(err_fds[0]);
    ::close(err_fds[1]);
    return {};
  }
  const pid_t pid = ::fork();
  if (pid < 0) {
    return {};
  }
  if (pid == 0) {
    ::close(out_fds[0]);
    ::close(err_fds[0]);
    (void)::dup2(out_fds[1], STDOUT_FILENO);
    (void)::dup2(err_fds[1], STDERR_FILENO);
    ::close(out_fds[1]);
    ::close(err_fds[1]);
    if (stdin_data.has_value()) {
      ::close(in_fds[1]);
      (void)::dup2(in_fds[0], STDIN_FILENO);
      ::close(in_fds[0]);
    }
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
    storage.emplace_back(SVPP_CLI_BIN_PATH);
    for (const auto& a : args) {
      storage.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1u);
    for (auto& s : storage) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    ::execv(SVPP_CLI_BIN_PATH, argv.data());
    ::_exit(127);
  }
  ::close(out_fds[1]);
  ::close(err_fds[1]);
  if (stdin_data.has_value()) {
    ::close(in_fds[0]);
    const char* p = stdin_data->data();
    size_t rem = stdin_data->size();
    while (rem > 0u) {
      const ssize_t w = ::write(in_fds[1], p, rem);
      if (w <= 0) {
        break;
      }
      p += w;
      rem -= static_cast<size_t>(w);
    }
    ::close(in_fds[1]);
  }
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
  res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return res;
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      (std::string("svpp_parity_") + std::string(tag) + "_" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir;
}

std::string ReadFileStr(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

TEST(SvppCliParityTest, C1SeedAndRandomizationParity) {
  const auto dir = MakeTempDir("c1_seed");
  const auto sv = dir / "seed_tb.sv";
  std::ofstream(sv) << R"(module tb;
  int unsigned a, b;
  int s;
  initial begin
    a = $urandom();
    b = $urandom();
    if ($value$plusargs("ntb_random_seed=%d", s))
      $display("NTB_SEED=%0d", s);
    $display("RNG=%0x_%0x", a, b);
    $finish;
  end
endmodule
)";

  const auto r1 = RunSvppSplit({"--seed", "777", sv.string()});
  const auto r2 = RunSvppSplit({"-seed=777", sv.string()});
  const auto r3 = RunSvppSplit({"-svseed", "777", sv.string()});
  const auto r4 = RunSvppSplit({"-sv_seed=777", sv.string()});
  const auto r5 = RunSvppSplit({"+ntb_random_seed=777", sv.string()});
  const auto r_diff = RunSvppSplit({"--seed=888", sv.string()});

  ASSERT_EQ(r1.exit_code, 0) << r1.combined();
  ASSERT_EQ(r2.exit_code, 0) << r2.combined();
  ASSERT_EQ(r3.exit_code, 0) << r3.combined();
  ASSERT_EQ(r4.exit_code, 0) << r4.combined();
  ASSERT_EQ(r5.exit_code, 0) << r5.combined();
  ASSERT_EQ(r_diff.exit_code, 0) << r_diff.combined();

  EXPECT_EQ(r1.stdout_text, r2.stdout_text);
  EXPECT_EQ(r1.stdout_text, r3.stdout_text);
  EXPECT_EQ(r1.stdout_text, r4.stdout_text);
  EXPECT_NE(r1.stdout_text, r_diff.stdout_text);
  EXPECT_NE(r5.stdout_text.find("NTB_SEED=777"), std::string::npos) << r5.stdout_text;
  EXPECT_NE(r5.stdout_text.find(r1.stdout_text), std::string::npos) << r5.stdout_text;

  const auto r_auto = RunSvppSplit({"+ntb_random_seed_automatic", sv.string()});
  ASSERT_EQ(r_auto.exit_code, 0) << r_auto.combined();
  EXPECT_NE(r_auto.stdout_text.find("NTB_SEED="), std::string::npos) << r_auto.stdout_text;
  EXPECT_EQ(r_auto.stdout_text.find("NTB_SEED=0\n"), std::string::npos) << r_auto.stdout_text;

  const auto r_rand = RunSvppSplit({"-svseed=random", sv.string()});
  ASSERT_EQ(r_rand.exit_code, 0) << r_rand.combined();

  EXPECT_EQ(RunSvppSplit({"+ntb_random_seed=abc", sv.string()}).exit_code, 3);
  EXPECT_EQ(RunSvppSplit({"-svseed", "xyz", sv.string()}).exit_code, 3);
  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, C2TimescaleDefaultVsOverride) {
  const auto dir = MakeTempDir("c2_ts");
  const auto explicit_sv = dir / "explicit_ts.sv";
  const auto default_sv = dir / "default_ts.sv";
  std::ofstream(explicit_sv) << R"(`timescale 10ns/1ns
module m_explicit;
  initial begin
    #1;
    $display("EXP_T=%0t", $time);
  end
endmodule
)";
  std::ofstream(default_sv) << R"(module tb;
  m_explicit u0();
  initial begin
    #1;
    $display("DEF_T=%0t", $time);
    #20;
    $finish;
  end
endmodule
)";

  // `-timescale` only fills modules lacking `timescale: m_explicit keeps 10ns (#1 = 10ns = 10000ps)
  // while tb uses 1ns (#1 = 1ns = 1000ps), so DEF_T fires before EXP_T.
  const auto r_def =
      RunSvppSplit({"-timescale", "1ns/1ps", default_sv.string(), explicit_sv.string()});
  ASSERT_EQ(r_def.exit_code, 0) << r_def.combined();
  const size_t pos_def = r_def.stdout_text.find("DEF_T=");
  const size_t pos_exp = r_def.stdout_text.find("EXP_T=");
  ASSERT_NE(pos_def, std::string::npos) << r_def.stdout_text;
  ASSERT_NE(pos_exp, std::string::npos) << r_def.stdout_text;
  EXPECT_LT(pos_def, pos_exp) << r_def.stdout_text;

  // `-override_timescale 1ns/1ps` forces BOTH scopes to 1ns/1ps, so EXP_T and DEF_T print identical
  // `$time` at #1.
  const auto r_ovr =
      RunSvppSplit({"-override_timescale=1ns/1ps", default_sv.string(), explicit_sv.string()});
  ASSERT_EQ(r_ovr.exit_code, 0) << r_ovr.combined();
  EXPECT_NE(r_ovr.stdout_text.find("EXP_T=1\n"), std::string::npos) << r_ovr.stdout_text;
  EXPECT_NE(r_ovr.stdout_text.find("DEF_T=1\n"), std::string::npos) << r_ovr.stdout_text;
  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, C3UvmReportClassificationStopAndInteractiveExit) {
  const auto dir = MakeTempDir("c3_uvm_exit");
  const auto sv = dir / "tb.sv";

  // 1. Summary with 0 errors in severity section + `[UVM_ERROR_CHECK] 1` in ID section -> PASS.
  std::ofstream(sv) << R"(module tb;
  initial begin
    $display("--- UVM Report Summary ---");
    $display("** Report counts by severity");
    $display("UVM_INFO :    2");
    $display("UVM_WARNING :    0");
    $display("UVM_ERROR :    0");
    $display("UVM_FATAL :    0");
    $display("** Report counts by id");
    $display("[UVM_ERROR_CHECK]     1");
    $finish;
  end
endmodule
)";
  const auto r_id_ok = RunSvppSplit({"--json", sv.string()});
  EXPECT_EQ(r_id_ok.exit_code, 0) << r_id_ok.combined();
  EXPECT_NE(r_id_ok.stdout_text.find("\"verdict\":\"pass\""), std::string::npos);

  // 2. Unsummarized early-terminated run with runtime `UVM_ERROR ` line -> FAIL (exit 2).
  std::ofstream(sv) << R"(module tb;
  initial begin
    #2;
    $display("UVM_ERROR tb.sv(4) @ 2: reporter [BOOM] failure before summary");
    #20;
    $finish;
  end
endmodule
)";
  const auto r_unsumm = RunSvppSplit({"--max-time", "5", "--json", sv.string()});
  EXPECT_EQ(r_unsumm.exit_code, 2) << r_unsumm.combined();
  EXPECT_NE(r_unsumm.stdout_text.find("\"verdict\":\"fail\""), std::string::npos);

  // 3. Unsummarized `UVM_ERROR : 0` line -> PASS.
  std::ofstream(sv) << R"(module tb;
  initial begin
    $display("UVM_ERROR : 0");
    $finish;
  end
endmodule
)";
  EXPECT_EQ(RunSvppSplit({sv.string()}).exit_code, 0);

  // 4. `$stop` -> verdict incomplete, detail "stopped by $stop".
  std::ofstream(sv) << "module tb; initial begin #1; $stop; end endmodule\n";
  const auto r_stop = RunSvppSplit({"--json", sv.string()});
  EXPECT_EQ(r_stop.exit_code, 0) << r_stop.combined();
  EXPECT_NE(r_stop.stdout_text.find("\"verdict\":\"incomplete\""), std::string::npos);
  EXPECT_NE(r_stop.stdout_text.find("\"stop_reason\":\"stopped\""), std::string::npos);

  // 5. Interactive `-i` session running a failing assertion exits 2 (not hardcoded 0).
  std::ofstream(sv) << "module tb; initial begin assert (0); $finish; end endmodule\n";
  const auto r_inter = RunSvppSplit({"-i", sv.string()}, std::nullopt, "run\nquit\n");
  EXPECT_EQ(r_inter.exit_code, 2) << r_inter.combined();

  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, C4RelativeCwdFilelistWave1AAndDefineValidation) {
  const auto dir = MakeTempDir("c4_fl");
  std::filesystem::create_directories(dir / "rel_dir" / "sub");

  std::ofstream(dir / "rel_dir" / "u1.sv") << R"(`define ONLY_IN_U1 1
module m1;
  integer fd;
  initial begin
    fd = $fopen("cwd_probe.txt", "w");
    $fwrite(fd, "FROM_WORK_DIR\n");
    $fclose(fd);
  end
endmodule
)";
  std::ofstream(dir / "rel_dir" / "sub" / "u2.sv") << R"(module top;
  m1 u_m1();
  initial begin
`ifdef ONLY_IN_U1
    $display("LEAKED_MACRO");
`else
    $display("SFCU_ISOLATED_OK");
`endif
    #1;
    $finish;
  end
endmodule
)";
  std::ofstream(dir / "rel_dir" / "sub" / "nested.f") << "u2.sv\n";
  std::ofstream(dir / "rel_dir" / "top.f") << "-sfcu\n"
                                           << "-sverilog\n"
                                           << "u1.sv\n"
                                           << "u1.sv\n"  // diamond duplicate
                                           << "-F sub/nested.f\n"
                                           << "+TAG=$(TEST_ENV_VAL)\n"
                                           << "+UNDEF_PROBE=$(DEFINITELY_UNDEF_VAR_XYZ)\n";

  // Run from `dir` with relative `-C rel_dir -f top.f` (no `rel_dir/rel_dir/` double-prefix!).
  const auto r =
      RunSvppSplit({"-C", "rel_dir", "-f", "top.f"}, dir, std::nullopt, {{"TEST_ENV_VAL", "ok42"}});
  ASSERT_EQ(r.exit_code, 0) << r.combined();
  EXPECT_NE(r.stdout_text.find("SFCU_ISOLATED_OK"), std::string::npos) << r.stdout_text;
  EXPECT_EQ(r.stdout_text.find("LEAKED_MACRO"), std::string::npos) << r.stdout_text;
  EXPECT_NE(r.stderr_text.find("DEFINITELY_UNDEF_VAR_XYZ"), std::string::npos) << r.stderr_text;
  EXPECT_EQ(ReadFileStr(dir / "rel_dir" / "cwd_probe.txt"), "FROM_WORK_DIR\n");

  // Validate `-D =1`, bare `-G FOO`, and `-pvalue+FOO` rejection (exit 3).
  const auto simple = dir / "rel_dir" / "u1.sv";
  EXPECT_EQ(RunSvppSplit({"-D", "=1", simple.string()}).exit_code, 3);
  EXPECT_EQ(RunSvppSplit({"-G", "FOO", simple.string()}).exit_code, 3);
  EXPECT_EQ(RunSvppSplit({"-pvalue+FOO", simple.string()}).exit_code, 3);

  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, C5PlusargOrderAndBatchHardening) {
  const auto dir = MakeTempDir("c5_batch");
  const auto sv = dir / "batch_tb.sv";
  std::ofstream(sv) << R"(module tb;
  string tname, cfg;
  int unsigned r;
  initial begin
    if ($value$plusargs("UVM_TESTNAME=%s", tname))
      $display("TNAME=%s", tname);
    if ($value$plusargs("uvm_set_config_int=%s", cfg))
      $display("CFG=%s", cfg);
    r = $urandom();
    $display("UR=%0x", r);
    $finish;
  end
endmodule
)";

  // 1. Plusarg encounter order preserved (first `+UVM_TESTNAME=` wins).
  const auto r_ord =
      RunSvppSplit({"+UVM_TESTNAME=first_one", "+UVM_TESTNAME=second_one", sv.string()});
  ASSERT_EQ(r_ord.exit_code, 0) << r_ord.combined();
  EXPECT_NE(r_ord.stdout_text.find("TNAME=first_one\n"), std::string::npos) << r_ord.stdout_text;

  // 2. `sv++ batch`: comma-safe UVM plusarg, per-run override precedence, and per-run seed.
  const auto junit = dir / "batch.xml";
  const auto r_batch = RunSvppSplit(
      {"batch", "+UVM_TESTNAME=base_name", "--junit", junit.string(), "--json", sv.string(),
       "--run", "r1:+uvm_set_config_int=uvm_test_top.env,cnt,4,+UVM_TESTNAME=override_name,seed=42",
       "--run", "r2:+ntb_random_seed=99"});
  ASSERT_EQ(r_batch.exit_code, 0) << r_batch.combined();
  const std::string xml = ReadFileStr(junit);
  EXPECT_NE(xml.find("TNAME=override_name"), std::string::npos) << xml;
  EXPECT_NE(xml.find("CFG=uvm_test_top.env,cnt,4"), std::string::npos) << xml;
  EXPECT_NE(xml.find("TNAME=base_name"), std::string::npos) << xml;

  // 3. Multi-case batch with `--ucis` cleanly rejects (exit 3) instead of silently ignoring.
  const auto r_cov_err = RunSvppSplit(
      {"batch", "--ucis", (dir / "c.xml").string(), sv.string(), "--run", "a", "--run", "b"});
  EXPECT_EQ(r_cov_err.exit_code, 3) << r_cov_err.combined();

  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, C6DropInCompatLogfileAndDpiRootLiblist) {
  const auto dir = MakeTempDir("c6_compat");
  std::filesystem::create_directories(dir / "inc");
  std::ofstream(dir / "inc" / "h.svh") << "`define MAGIC 123\n";
  const auto sv = dir / "compat.sv";
  std::ofstream(sv) << R"(`include "h.svh"
module top #(parameter int P = 1);
  initial begin
    $display("VAL=%0d P=%0d", `MAGIC, P);
    #50;
    $display("AFTER_50");
    $finish;
  end
endmodule
)";

  // 1. Glued flags, `=` forms, safe compat switches, `+vcs+finish+5`, logfile teeing, and `--`.
  const auto log_file = dir / "logs" / "sim.log";
  const auto cm_dir = dir / "cov_out";
  const auto r = RunSvppSplit({"-full64",
                               "-64bit",
                               "-lca",
                               "-kdb",
                               "-debug_access+all",
                               "-access",
                               "+rwc",
                               "-R",
                               "-Mdir",
                               (dir / "mdir").string(),
                               "-o",
                               "sim_bin",
                               "-sverilog",
                               "-I" + (dir / "inc").string(),
                               "-GP=77",
                               "--top-module=top",
                               "-cm",
                               "line+branch",
                               "-cm_dir",
                               cm_dir.string(),
                               "-cm_name",
                               "smoke",
                               "-l",
                               log_file.string(),
                               "+vcs+finish+5",
                               "--",
                               sv.string()});
  ASSERT_EQ(r.exit_code, 0) << r.combined();
  EXPECT_NE(r.stdout_text.find("VAL=123 P=77"), std::string::npos) << r.stdout_text;
  EXPECT_EQ(r.stdout_text.find("AFTER_50"), std::string::npos) << r.stdout_text;
  EXPECT_NE(ReadFileStr(log_file).find("VAL=123 P=77"), std::string::npos);
  EXPECT_TRUE(std::filesystem::exists(cm_dir / "smoke.xml"));

  // 2. `-c` compile-only exits 0 without executing `$fatal`.
  const auto fatal_sv = dir / "fatal.sv";
  std::ofstream(fatal_sv) << "module tb; initial $fatal(1, \"SHOULD_NOT_RUN\"); endmodule\n";
  const auto r_comp = RunSvppSplit({"-c", fatal_sv.string()});
  EXPECT_EQ(r_comp.exit_code, 0) << r_comp.combined();
  EXPECT_EQ(r_comp.stdout_text.find("SHOULD_NOT_RUN"), std::string::npos);

  // 3. Unknown flags, invalid metrics, invalid `-ntb_opts`, and C sources exit 3.
  EXPECT_EQ(RunSvppSplit({"--unknown-flag", sv.string()}).exit_code, 3);
  EXPECT_EQ(RunSvppSplit({"-zzzz", sv.string()}).exit_code, 3);
  EXPECT_EQ(RunSvppSplit({"-cm", "bogus_metric", sv.string()}).exit_code, 3);
  EXPECT_EQ(RunSvppSplit({"-ntb_opts", "bogus_pkg", sv.string()}).exit_code, 3);
  const auto r_csrc = RunSvppSplit({"helper.c", sv.string()});
  EXPECT_EQ(r_csrc.exit_code, 3) << r_csrc.combined();
  EXPECT_NE(r_csrc.stderr_text.find("-sv_lib"), std::string::npos) << r_csrc.stderr_text;

  // 4. `-sv_root` + extensionless `-sv_lib` AND `-sv_liblist`.
  const std::filesystem::path sample_lib(SVPP_DPI_SAMPLE_LIB_PATH);
  const auto dpi_root = dir / "dpi_libs";
  std::filesystem::create_directories(dpi_root);
  const std::string ext = sample_lib.extension().string();
  std::filesystem::copy_file(sample_lib, dpi_root / ("libmy_dpi_probe" + ext));
  const auto dpi_sv = dir / "dpi_tb.sv";
  std::ofstream(dpi_sv) << R"(module tb;
  import "DPI-C" function int dpi_add_i32(input int a, input int b);
  initial begin
    $display("DPI_SUM=%0d", dpi_add_i32(19, 23));
    $finish;
  end
endmodule
)";
  const auto r_root =
      RunSvppSplit({"-sv_root", dpi_root.string(), "-sv_lib", "my_dpi_probe", dpi_sv.string()});
  ASSERT_EQ(r_root.exit_code, 0) << r_root.combined();
  EXPECT_NE(r_root.stdout_text.find("DPI_SUM=42"), std::string::npos) << r_root.stdout_text;

  const auto liblist = dir / "dpi.liblist";
  std::ofstream(liblist) << "#!SV_LIBRARIES\n# comment line\nmy_dpi_probe\n";
  const auto r_ll = RunSvppSplit(
      {"-sv_root", dpi_root.string(), "-sv_liblist", liblist.string(), dpi_sv.string()});
  ASSERT_EQ(r_ll.exit_code, 0) << r_ll.combined();
  EXPECT_NE(r_ll.stdout_text.find("DPI_SUM=42"), std::string::npos) << r_ll.stdout_text;

  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, C7ThreeStepTclStrictLimitJunitCheckAndJsonErrors) {
  const auto dir = MakeTempDir("c7_all");
  const auto sv = dir / "design.sv";
  std::ofstream(sv) << R"(module my_top;
  initial begin
    $display("EARLY_STDOUT");
    #20;
    $display("LATE_STDOUT");
    $finish;
  end
  final begin
    $display("FINAL_BLOCK_RAN");
  end
endmodule
)";

  // 1. 3-step `--help`, positional top in `elaborate`, non-strict `kIncomplete` -> exit 0,
  //    extra positional rejection, and `--junit` in `simulate`.
  EXPECT_EQ(RunSvppSplit({"analyze", "--help"}).exit_code, 0);
  EXPECT_EQ(RunSvppSplit({"elaborate", "--help"}).exit_code, 0);
  EXPECT_EQ(RunSvppSplit({"simulate", "--help"}).exit_code, 0);

  const auto lib_dir = dir / "libs";
  const auto snap = dir / "my_top.svppsnap";
  ASSERT_EQ(RunSvppSplit({"analyze", "--lib-dir", lib_dir.string(), sv.string()}).exit_code, 0);
  // Second positional argument is now parsed as an additional top module; missing top exits 1.
  const auto r_missing_top =
      RunSvppSplit({"elaborate", "--lib-dir", lib_dir.string(), "my_top", "extra_bad"});
  EXPECT_EQ(r_missing_top.exit_code, 1) << r_missing_top.combined();
  EXPECT_NE(r_missing_top.stderr_text.find("extra_bad"), std::string::npos)
      << r_missing_top.stderr_text;
  ASSERT_EQ(
      RunSvppSplit({"elaborate", "--lib-dir", lib_dir.string(), "my_top", "-o", snap.string()})
          .exit_code,
      0);

  const auto sim_junit = dir / "sim.xml";
  const auto r_sim_inc =
      RunSvppSplit({"simulate", snap.string(), "--max-time", "5", "--junit", sim_junit.string()});
  EXPECT_EQ(r_sim_inc.exit_code, 0) << r_sim_inc.combined();
  EXPECT_TRUE(std::filesystem::exists(sim_junit));

  // 2. `--strict-time-limit` flushes stdout before returning exit 5.
  const auto r_strict = RunSvppSplit({"--max-time", "5", "--strict-time-limit", sv.string()});
  EXPECT_EQ(r_strict.exit_code, 5) << r_strict.combined();
  EXPECT_NE(r_strict.stdout_text.find("EARLY_STDOUT"), std::string::npos) << r_strict.stdout_text;

  // 3. Pre-scanned JSON errors on invalid flags/solver before `--json`.
  const auto r_bad_json = RunSvppSplit({"--solver", "invalid_solver", "--json", sv.string()});
  EXPECT_EQ(r_bad_json.exit_code, 3) << r_bad_json.combined();
  {
    yyjson_doc* doc = yyjson_read(r_bad_json.stdout_text.data(), r_bad_json.stdout_text.size(), 0);
    ASSERT_NE(doc, nullptr) << r_bad_json.combined();
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "schema")),
                 "svpp.error/1");
    yyjson_doc_free(doc);
  }

  // 4. `sv++ check --json` emits valid JSON on pass; `--top missing` fails.
  const auto r_chk = RunSvppSplit({"check", "--json", sv.string()});
  ASSERT_EQ(r_chk.exit_code, 0) << r_chk.combined();
  {
    yyjson_doc* doc = yyjson_read(r_chk.stdout_text.data(), r_chk.stdout_text.size(), 0);
    ASSERT_NE(doc, nullptr) << r_chk.combined();
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "schema")),
                 "svpp.check/1");
    yyjson_doc_free(doc);
  }
  EXPECT_EQ(RunSvppSplit({"check", "--top", "does_not_exist", sv.string()}).exit_code, 1);

  // 5. `--junit` UVM testcase name is NOT `"uvm_pkg"`.
  const auto uvm_sv = dir / "my_uvm_case.sv";
  std::ofstream(uvm_sv) << R"(module tb;
  import uvm_pkg::*;
  initial begin
    $display("UVM_OK");
    $finish;
  end
endmodule
)";
  const auto uvm_junit = dir / "uvm.xml";
  const auto r_uvm_j = RunSvppSplit(
      {"-uvm", "+UVM_TESTNAME=smoke_uvm_test", "--junit", uvm_junit.string(), uvm_sv.string()});
  ASSERT_EQ(r_uvm_j.exit_code, 0) << r_uvm_j.combined();
  const std::string uvm_xml = ReadFileStr(uvm_junit);
  EXPECT_NE(uvm_xml.find("name=\"smoke_uvm_test\""), std::string::npos) << uvm_xml;
  EXPECT_EQ(uvm_xml.find("name=\"uvm_pkg\""), std::string::npos) << uvm_xml;

#if defined(SVPP_HAS_TCL)
  // 6. Tcl `-input "@..."`, `final` block execution, order-independent `-i script.tcl -ucli`,
  //    extensionless `-do <file>`, and `-do "quit" --json --junit`.
  const auto r_inline = RunSvppSplit({"-input", "@puts TOPS=[scope -tops]; run -all", sv.string()});
  ASSERT_EQ(r_inline.exit_code, 0) << r_inline.combined();
  EXPECT_NE(r_inline.stdout_text.find("TOPS=my_top"), std::string::npos) << r_inline.stdout_text;
  EXPECT_NE(r_inline.stdout_text.find("FINAL_BLOCK_RAN"), std::string::npos)
      << r_inline.stdout_text;

  const auto script_tcl = dir / "ord.tcl";
  std::ofstream(script_tcl) << "run -all\nquit 0\n";
  const auto r_ord_ucli = RunSvppSplit({"-i", script_tcl.string(), "-ucli", sv.string()});
  ASSERT_EQ(r_ord_ucli.exit_code, 0) << r_ord_ucli.combined();
  EXPECT_NE(r_ord_ucli.stdout_text.find("LATE_STDOUT"), std::string::npos)
      << r_ord_ucli.stdout_text;

  const auto bare_script = dir / "my_bare_do_script";
  std::ofstream(bare_script) << "puts BARE_DO_OK\nquit 0\n";
  const auto r_bare = RunSvppSplit({"-C", dir.string(), "-do", "my_bare_do_script", "design.sv"});
  ASSERT_EQ(r_bare.exit_code, 0) << r_bare.combined();
  EXPECT_NE(r_bare.stdout_text.find("BARE_DO_OK"), std::string::npos) << r_bare.stdout_text;

  const auto quit_junit = dir / "quit.xml";
  const auto r_quit =
      RunSvppSplit({"-do", "quit 0", "--json", "--junit", quit_junit.string(), sv.string()});
  ASSERT_EQ(r_quit.exit_code, 0) << r_quit.combined();
  EXPECT_NE(r_quit.stdout_text.find("\"schema\":\"svpp.run/1\""), std::string::npos)
      << r_quit.stdout_text;
  EXPECT_TRUE(std::filesystem::exists(quit_junit));

  // Tcl `-shm` dump + `--vpi` in Tcl mode.
  const auto shm_out = dir / "tcl_shm.fst";
  const auto r_shm_vpi = RunSvppSplit({"--vpi", SVPP_VPI_SAMPLE_PLUGIN_PATH, "-input",
                                       "@database -open waves -shm -into " + shm_out.string() +
                                           "; probe -create my_top -all; "
                                           "run -all; quit 0",
                                       sv.string()});
  ASSERT_EQ(r_shm_vpi.exit_code, 0) << r_shm_vpi.combined();
  EXPECT_TRUE(std::filesystem::exists(shm_out));
#endif

#if defined(SVPP_HAS_LP)
  // `check --upf` validates UPF files and fails on malformed UPF.
  const auto bad_upf = dir / "bad.upf";
  std::ofstream(bad_upf) << "this_is_not_a_valid_upf_command !!!\n";
  const auto r_bad_upf = RunSvppSplit({"check", "--upf", bad_upf.string(), sv.string()});
  EXPECT_NE(r_bad_upf.exit_code, 0) << r_bad_upf.combined();
#endif

  // `analyze -uvm` + `elaborate` + `simulate --code-cov-json` in 3-step flow.
  const auto uvm_lib_dir = dir / "uvm_libs";
  const auto uvm_snap = dir / "uvm_tb.svppsnap";
  const auto cov_json = dir / "sim_cov.json";
  ASSERT_EQ(RunSvppSplit({"analyze", "-uvm", "--lib-dir", uvm_lib_dir.string(), uvm_sv.string()})
                .exit_code,
            0);
  ASSERT_EQ(
      RunSvppSplit({"elaborate", "--lib-dir", uvm_lib_dir.string(), "tb", "-o", uvm_snap.string()})
          .exit_code,
      0);
  const auto r_sim_cov =
      RunSvppSplit({"simulate", uvm_snap.string(), "--code-cov-json", cov_json.string()});
  ASSERT_EQ(r_sim_cov.exit_code, 0) << r_sim_cov.combined();
  EXPECT_TRUE(std::filesystem::exists(cov_json));

  // `sv++ cocotb` fails with exit 2 when `results.xml` is not created (e.g. missing Python module).
  if (svpp::vpi::DiscoverCocotbEnv().has_value()) {
    const auto miss_xml = dir / "missing_cocotb_results.xml";
    const auto r_coco =
        RunSvppSplit({"cocotb", sv.string(), "--module", "nonexistent_svpp_parity_mod_xyz",
                      "--results-xml", miss_xml.string()});
    EXPECT_EQ(r_coco.exit_code, 2) << r_coco.combined();
  }

  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, C4FilelistLibmapAndC6UvmHomeAndC5BatchCrv) {
  const auto dir = MakeTempDir("c456_extra");

  // 1. Filelist `-libmap` + mid-token `/*` in `+define+` value.
  std::filesystem::create_directories(dir / "lib_a");
  std::ofstream(dir / "lib_a" / "cell.sv")
      << "module leaf; initial $display(\"LIBMAP_OK\"); endmodule\n";
  std::ofstream(dir / "top_cfg.sv")
      << "module top; leaf u0(); initial begin $display(\"DEF=%s\", `STR_DEF); #1; $finish; end "
         "endmodule\n"
      << "config cfg_top; design top; default liblist lib_a; endconfig\n";
  std::ofstream(dir / "lib.map") << "library lib_a " << (dir / "lib_a" / "cell.sv").string()
                                 << ";\n";
  std::ofstream(dir / "run.f") << "-libmap lib.map\n"
                               << "-config cfg_top\n"
                               << "+define+STR_DEF=\"a/*b*/c\"\n"
                               << "top_cfg.sv\n";
  const auto r_lm = RunSvppSplit({"-C", dir.string(), "-f", "run.f"});
  ASSERT_EQ(r_lm.exit_code, 0) << r_lm.combined();
  EXPECT_NE(r_lm.stdout_text.find("LIBMAP_OK"), std::string::npos) << r_lm.stdout_text;
  EXPECT_NE(r_lm.stdout_text.find("DEF=a/*b*/c"), std::string::npos) << r_lm.stdout_text;

  // 2. `-uvmhome <dir>` loads user's custom uvm_pkg.sv without injecting built-in headers.
  const auto custom_uvm = dir / "my_uvm";
  std::filesystem::create_directories(custom_uvm);
  std::ofstream(custom_uvm / "uvm_pkg.sv")
      << "package uvm_pkg; localparam int CUSTOM_UVM_TAG = 9876; endpackage\n";
  const auto uvm_use = dir / "use_uvm.sv";
  std::ofstream(uvm_use)
      << "module tb; import uvm_pkg::*; initial begin $display(\"TAG=%0d\", CUSTOM_UVM_TAG); "
      << "$finish; end endmodule\n";
  const auto r_home = RunSvppSplit({"-uvmhome", custom_uvm.string(), uvm_use.string()});
  ASSERT_EQ(r_home.exit_code, 0) << r_home.combined();
  EXPECT_NE(r_home.stdout_text.find("TAG=9876"), std::string::npos) << r_home.stdout_text;

  // Also test user-supplied `uvm_pkg.sv` directly with `-uvm` (must NOT mix built-in share/uvm).
  const auto r_user_pkg =
      RunSvppSplit({"-uvm", (custom_uvm / "uvm_pkg.sv").string(), uvm_use.string()});
  ASSERT_EQ(r_user_pkg.exit_code, 0) << r_user_pkg.combined();
  EXPECT_NE(r_user_pkg.stdout_text.find("TAG=9876"), std::string::npos) << r_user_pkg.stdout_text;

#if defined(SVPP_HAS_CRAVE)
  // 3. `sv++ batch` enables CRV by default and honors `--sim-only` (exit 4 / case failure).
  const auto crv_sv = dir / "crv_batch.sv";
  std::ofstream(crv_sv) << R"(class pkt;
  rand bit [7:0] x;
  constraint c_x { x >= 8'd10; x <= 8'd20; }
endclass
module tb;
  initial begin
    pkt p;
    p = new();
    if (!p.randomize() || p.x < 10 || p.x > 20) $fatal(1, "CRV_FAIL");
    $display("CRV_X=%0d", p.x);
    $finish;
  end
endmodule
)";
  const auto r_bcrv = RunSvppSplit({"batch", "--seed", "123", crv_sv.string(), "--run", "crv_ok"});
  EXPECT_EQ(r_bcrv.exit_code, 0) << r_bcrv.combined();
  const auto r_bsimonly =
      RunSvppSplit({"batch", "--sim-only", crv_sv.string(), "--run", "crv_dis"});
  EXPECT_EQ(r_bsimonly.exit_code, 4) << r_bsimonly.combined();
#endif

  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, MustFixHardeningRegressions) {
  const auto dir = MakeTempDir("must_fix_hardening");

#if defined(SVPP_HAS_TCL)
  // 1a. Tcl `-do "run 5ns" --save mid.ckpt` preserves paused checkpoint without running `final`
  //     blocks prematurely; restarting from `mid.ckpt` completes and runs `final` once.
  const auto ckpt_sv = dir / "tcl_ckpt.sv";
  std::ofstream(ckpt_sv) << R"(`timescale 1ns/1ns
module tb;
  initial begin
    $display("BEFORE_5");
    #10;
    $display("AFTER_5");
    $finish;
  end
  final begin
    $display("FINAL_RAN");
  end
endmodule
)";
  const auto mid_ckpt = dir / "mid.ckpt";
  const auto r_mid =
      RunSvppSplit({"-do", "run 5ns", "--save", mid_ckpt.string(), ckpt_sv.string()});
  ASSERT_EQ(r_mid.exit_code, 0) << r_mid.combined();
  EXPECT_NE(r_mid.stdout_text.find("BEFORE_5"), std::string::npos) << r_mid.stdout_text;
  EXPECT_EQ(r_mid.stdout_text.find("AFTER_5"), std::string::npos) << r_mid.stdout_text;
  EXPECT_EQ(r_mid.stdout_text.find("FINAL_RAN"), std::string::npos) << r_mid.stdout_text;
  ASSERT_TRUE(std::filesystem::exists(mid_ckpt));

  const auto r_restart = RunSvppSplit({"--restart", mid_ckpt.string(), ckpt_sv.string()});
  ASSERT_EQ(r_restart.exit_code, 0) << r_restart.combined();
  EXPECT_NE(r_restart.stdout_text.find("AFTER_5"), std::string::npos) << r_restart.stdout_text;
  EXPECT_NE(r_restart.stdout_text.find("FINAL_RAN"), std::string::npos) << r_restart.stdout_text;

  // 1b. Tcl `-do "run 5ns; finish; quit"` where `final` calls `$fatal(1, "boom")` must exit 2.
  const auto fatal_final_sv = dir / "fatal_final.sv";
  std::ofstream(fatal_final_sv) << R"(`timescale 1ns/1ns
module tb;
  initial begin
    #20;
    $finish;
  end
  final begin
    $fatal(1, "boom");
  end
endmodule
)";
  const auto r_ff = RunSvppSplit({"-do", "run 5ns; finish; quit", fatal_final_sv.string()});
  EXPECT_EQ(r_ff.exit_code, 2) << r_ff.combined();
  EXPECT_NE(r_ff.stdout_text.find("boom"), std::string::npos) << r_ff.combined();

  // 2a. Tcl `$stop` pauses cleanly and resumes to completion on subsequent `run`.
  const auto stop_sv = dir / "stop_resume.sv";
  std::ofstream(stop_sv) << R"(module tb;
  initial begin
    $display("BEFORE_STOP");
    #5;
    $stop;
    #5;
    $display("AFTER_STOP");
    $finish;
  end
endmodule
)";
  const auto r_tcl_stop = RunSvppSplit({"-do", "run; puts PAUSED_OK; run; quit", stop_sv.string()});
  ASSERT_EQ(r_tcl_stop.exit_code, 0) << r_tcl_stop.combined();
  EXPECT_NE(r_tcl_stop.stdout_text.find("BEFORE_STOP"), std::string::npos)
      << r_tcl_stop.stdout_text;
  EXPECT_NE(r_tcl_stop.stdout_text.find("PAUSED_OK"), std::string::npos) << r_tcl_stop.stdout_text;
  EXPECT_NE(r_tcl_stop.stdout_text.find("AFTER_STOP"), std::string::npos) << r_tcl_stop.stdout_text;

  // 4c. `-ucli -i @ design.sv` propagates inline-command parse error and exits 3.
  const auto r_ucli_at = RunSvppSplit({"-ucli", "-i", "@", stop_sv.string()});
  EXPECT_EQ(r_ucli_at.exit_code, 3) << r_ucli_at.combined();
#endif

  // 2b. Interactive `-i` console `$stop` pauses and resumes cleanly on subsequent `run`.
  const auto int_stop_sv = dir / "int_stop_resume.sv";
  std::ofstream(int_stop_sv) << R"(module tb;
  initial begin
    $display("INT_BEFORE_STOP");
    #5;
    $stop;
    #5;
    $display("INT_AFTER_STOP");
    $finish;
  end
endmodule
)";
  const auto r_int_stop =
      RunSvppSplit({"-i", int_stop_sv.string()}, std::nullopt, std::string("run\nrun\nquit\n"));
  ASSERT_EQ(r_int_stop.exit_code, 0) << r_int_stop.combined();
  EXPECT_NE(r_int_stop.stdout_text.find("INT_BEFORE_STOP"), std::string::npos)
      << r_int_stop.stdout_text;
  EXPECT_NE(r_int_stop.stdout_text.find("INT_AFTER_STOP"), std::string::npos)
      << r_int_stop.stdout_text;

  // 3. Filelist `+UVM_TESTNAME=from_flist` AND synthesized `+ntb_random_seed=<drawn>` are visible
  //    to `uvm_dpi_get_next_arg_c`.
  const auto dpi_arg_sv = dir / "dpi_args.sv";
  std::ofstream(dpi_arg_sv) << R"(module tb;
  import "DPI-C" function string uvm_dpi_get_next_arg_c(int init);
  initial begin
    string a;
    a = uvm_dpi_get_next_arg_c(1);
    while (a != "") begin
      $display("DPI_ARG=%s", a);
      a = uvm_dpi_get_next_arg_c(0);
    end
    $finish;
  end
endmodule
)";
  const auto fl_uvm = dir / "uvm_args.f";
  std::ofstream(fl_uvm) << "+UVM_TESTNAME=from_flist\n" << dpi_arg_sv.string() << "\n";
  const auto r_fl_args = RunSvppSplit({"-f", fl_uvm.string(), "+ntb_random_seed_automatic"});
  ASSERT_EQ(r_fl_args.exit_code, 0) << r_fl_args.combined();
  EXPECT_NE(r_fl_args.stdout_text.find("DPI_ARG=+UVM_TESTNAME=from_flist"), std::string::npos)
      << r_fl_args.stdout_text;
  EXPECT_NE(r_fl_args.stdout_text.find("DPI_ARG=+ntb_random_seed="), std::string::npos)
      << r_fl_args.stdout_text;

  // 4a. Empty parameter override RHS (`-G P=` / `-pvalue+P=`) returns exit 3.
  const auto param_sv = dir / "param_rhs.sv";
  std::ofstream(param_sv) << "module tb #(parameter int P = 1); initial $finish; endmodule\n";
  EXPECT_EQ(RunSvppSplit({"-G", "P=", param_sv.string()}).exit_code, 3);
  EXPECT_EQ(RunSvppSplit({"-GP=", param_sv.string()}).exit_code, 3);
  EXPECT_EQ(RunSvppSplit({"-pvalue+P=", param_sv.string()}).exit_code, 3);

  // 4b. `-sv_liblist` preserves consecutive slashes `/dir//libfoo` (and strips space-preceded
  //     inline comments) and returns exit 3 on unclosed quotes.
  const std::filesystem::path sample_lib(SVPP_DPI_SAMPLE_LIB_PATH);
  const auto ll_dir = dir / "ll_sub";
  std::filesystem::create_directories(ll_dir);
  const std::string lib_ext = sample_lib.extension().string();
  std::filesystem::copy_file(sample_lib, ll_dir / ("libfoo_slash" + lib_ext));
  const auto dpi_ll_sv = dir / "dpi_ll.sv";
  std::ofstream(dpi_ll_sv) << R"(module tb;
  import "DPI-C" function int dpi_add_i32(input int a, input int b);
  initial begin
    $display("LL_SUM=%0d", dpi_add_i32(7, 8));
    $finish;
  end
endmodule
)";
  const auto ll_slash = dir / "slash.liblist";
  std::ofstream(ll_slash) << "#!SV_LIBRARIES\n// full-line comment\n"
                          << ll_dir.string() << "//libfoo_slash // trailing comment\n";
  const auto r_ll_slash = RunSvppSplit({"-sv_liblist", ll_slash.string(), dpi_ll_sv.string()});
  ASSERT_EQ(r_ll_slash.exit_code, 0) << r_ll_slash.combined();
  EXPECT_NE(r_ll_slash.stdout_text.find("LL_SUM=15"), std::string::npos) << r_ll_slash.stdout_text;

  const auto ll_unclosed = dir / "unclosed.liblist";
  std::ofstream(ll_unclosed) << "\"libfoo_slash\n";
  const auto r_ll_bad = RunSvppSplit({"-sv_liblist", ll_unclosed.string(), dpi_ll_sv.string()});
  EXPECT_EQ(r_ll_bad.exit_code, 3) << r_ll_bad.combined();

  // 4d. `-uvmhome rel -C dir` resolves relative `uvm_home` against `-C` regardless of flag order.
  const auto uvm_rel_root = dir / "cwd_uvm";
  std::filesystem::create_directories(uvm_rel_root / "rel_uvm");
  std::ofstream(uvm_rel_root / "rel_uvm" / "uvm_pkg.sv")
      << "package uvm_pkg; localparam int REL_TAG = 4321; endpackage\n";
  std::ofstream(uvm_rel_root / "tb_rel.sv")
      << "module tb; import uvm_pkg::*; initial begin $display(\"REL_TAG=%0d\", REL_TAG); $finish; "
         "end endmodule\n";
  const auto r_uvm_order =
      RunSvppSplit({"-uvmhome", "rel_uvm", "-C", uvm_rel_root.string(), "tb_rel.sv"});
  ASSERT_EQ(r_uvm_order.exit_code, 0) << r_uvm_order.combined();
  EXPECT_NE(r_uvm_order.stdout_text.find("REL_TAG=4321"), std::string::npos)
      << r_uvm_order.stdout_text;

  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, MultiTopDirectFilelistAndThreeStep) {
  const auto dir = MakeTempDir("multi_top");
  const auto sv = dir / "multi_top.sv";
  std::ofstream(sv) << R"(
module glbl;
  logic GSR = 1'b1;
  initial begin
    #2 GSR = 1'b0;
  end
endmodule

module tb_a #(parameter int P = 1);
  initial begin
    #1 $display("A_PRE P=%0d GSR=%0b", P, glbl.GSR);
    #3 $display("A_POST P=%0d GSR=%0b", P, glbl.GSR);
  end
endmodule

module tb_b #(parameter int P = 2);
  initial begin
    #4 $display("B_VAL P=%0d", P);
    #1 $finish;
  end
endmodule

module unused_top;
  initial $display("SHOULD_NOT_ELABORATE");
endmodule
)";

  // 1. Direct 1-step multi-top via repeated `-top` + per-top `-G` overrides.
  const auto r1 = RunSvppSplit({"-top", "tb_a", "-top", "tb_b", "-top", "glbl", "-G", "tb_a.P=11",
                                "-G", "tb_b.P=22", sv.string()});
  ASSERT_EQ(r1.exit_code, 0) << r1.combined();
  EXPECT_NE(r1.stdout_text.find("A_PRE P=11 GSR=1"), std::string::npos) << r1.stdout_text;
  EXPECT_NE(r1.stdout_text.find("A_POST P=11 GSR=0"), std::string::npos) << r1.stdout_text;
  EXPECT_NE(r1.stdout_text.find("B_VAL P=22"), std::string::npos) << r1.stdout_text;
  EXPECT_EQ(r1.stdout_text.find("SHOULD_NOT_ELABORATE"), std::string::npos) << r1.stdout_text;

  // 2. Filelist multi-top (`-top` repeated in `.f`).
  const auto fl = dir / "tops.f";
  std::ofstream(fl) << "-top tb_a\n-top tb_b\n-top glbl\n" << sv.string() << "\n";
  const auto r_fl = RunSvppSplit({"-f", fl.string()});
  ASSERT_EQ(r_fl.exit_code, 0) << r_fl.combined();
  EXPECT_NE(r_fl.stdout_text.find("A_POST P=1 GSR=0"), std::string::npos) << r_fl.stdout_text;
  EXPECT_NE(r_fl.stdout_text.find("B_VAL P=2"), std::string::npos) << r_fl.stdout_text;
  EXPECT_EQ(r_fl.stdout_text.find("SHOULD_NOT_ELABORATE"), std::string::npos) << r_fl.stdout_text;

  // 3. 3-step multi-top (`analyze` -> `elaborate tb_a tb_b glbl` -> `simulate`) + binary cache.
  const auto lib_dir = dir / "libs";
  const auto snap = dir / "multi.svppsnap";
  ASSERT_EQ(RunSvppSplit({"analyze", "--lib-dir", lib_dir.string(), sv.string()}).exit_code, 0);
  const auto r_elab = RunSvppSplit({"elaborate", "--lib-dir", lib_dir.string(), "--json", "-o",
                                    snap.string(), "tb_a", "tb_b", "glbl"});
  ASSERT_EQ(r_elab.exit_code, 0) << r_elab.combined();
  EXPECT_NE(r_elab.stdout_text.find("\"binary_cache\":true"), std::string::npos)
      << r_elab.stdout_text;
  EXPECT_TRUE(std::filesystem::exists(snap));
  EXPECT_TRUE(std::filesystem::exists(snap.string() + ".ircache"));
  const auto r_sim = RunSvppSplit({"simulate", snap.string()});
  ASSERT_EQ(r_sim.exit_code, 0) << r_sim.combined();
  EXPECT_NE(r_sim.stdout_text.find("A_POST P=1 GSR=0"), std::string::npos) << r_sim.stdout_text;
  EXPECT_NE(r_sim.stdout_text.find("B_VAL P=2"), std::string::npos) << r_sim.stdout_text;
  EXPECT_EQ(r_sim.stdout_text.find("SHOULD_NOT_ELABORATE"), std::string::npos) << r_sim.stdout_text;

  std::filesystem::remove_all(dir);
}

TEST(SvppCliParityTest, TwoStepSimLauncherSetupFileDpiAutoBuildCmHierHtmlAndNativeAot) {
  const auto dir = MakeTempDir("build_stages");

  // 1. 2-step `-o <simv> -Mdir <mdir> -kdb` builds launcher + binary cache + KDB without running,
  //    then executing `./simv +TAG=42` runs with runtime plusargs!
  const auto sim_sv = dir / "sim_top.sv";
  std::ofstream(sim_sv) << R"(
module sim_top;
  int tag = 0;
  initial begin
    void'($value$plusargs("TAG=%d", tag));
    $display("RUN_TAG=%0d", tag);
    #100 $display("LATE_TICK");
    $finish;
  end
endmodule
)";
  const auto mdir = dir / "build_mdir";
  const auto launcher = dir / "simv_out";
  const auto r_build =
      RunSvppSplit({"-Mdir", mdir.string(), "-kdb", "-o", launcher.string(), sim_sv.string()});
  ASSERT_EQ(r_build.exit_code, 0) << r_build.combined();
  EXPECT_EQ(r_build.stdout_text.find("RUN_TAG="), std::string::npos) << r_build.stdout_text;
  EXPECT_TRUE(std::filesystem::exists(launcher));
  EXPECT_TRUE(std::filesystem::exists(mdir / "simv_out.svppsnap"));
  EXPECT_TRUE(std::filesystem::exists(mdir / "simv_out.svppsnap.ircache"));
  EXPECT_TRUE(std::filesystem::exists(mdir / "simv_out.svkdb"));

#ifndef _WIN32
  {
    const auto out_log = dir / "launcher_run.log";
    const std::string cmd =
        "\"" + launcher.string() + "\" +TAG=42 +vcs+stop+10 > \"" + out_log.string() + "\" 2>&1";
    const int rc = std::system(cmd.c_str());
    ASSERT_EQ(rc, 0);
    const std::string out = ReadFileStr(out_log);
    EXPECT_NE(out.find("RUN_TAG=42"), std::string::npos) << out;
    EXPECT_EQ(out.find("LATE_TICK"), std::string::npos) << out;
  }
#endif

  // 2. Library setup file (`WORK > tb_lib`, per-library physical dirs) + incremental analyze.
  const auto setup_file = dir / "synopsys_sim.setup";
  std::ofstream(setup_file) << "-- Library map\n"
                            << "WORK > tb_lib\n"
                            << "rtl_lib : ./phys_rtl\n"
                            << "tb_lib  : ./phys_tb\n"
                            << "TIMEBASE = 1ns\n";
  const auto rtl_sv = dir / "rtl_leaf.sv";
  std::ofstream(rtl_sv) << "module rtl_leaf(input logic [7:0] a, output logic [7:0] y); "
                           "assign y = a + 8'd5; endmodule\n";
  const auto tb_sv = dir / "tb_setup.sv";
  std::ofstream(tb_sv) << R"(
module tb_setup;
  logic [7:0] a = 8'd10, y;
  rtl_leaf u(.a(a), .y(y));
  initial begin
    #1 $display("SETUP_Y=%0d", y);
    $finish;
  end
endmodule
)";
  ASSERT_EQ(
      RunSvppSplit({"analyze", "--setup", setup_file.string(), "-work", "rtl_lib", rtl_sv.string()})
          .exit_code,
      0);
  const auto r_an_tb1 =
      RunSvppSplit({"analyze", "--setup", setup_file.string(), "--json", tb_sv.string()});
  ASSERT_EQ(r_an_tb1.exit_code, 0) << r_an_tb1.combined();
  EXPECT_NE(r_an_tb1.stdout_text.find("\"library\":\"tb_lib\""), std::string::npos)
      << r_an_tb1.stdout_text;
  const auto r_an_tb2 =
      RunSvppSplit({"analyze", "--setup", setup_file.string(), "--json", tb_sv.string()});
  ASSERT_EQ(r_an_tb2.exit_code, 0) << r_an_tb2.combined();
  EXPECT_NE(r_an_tb2.stdout_text.find("\"unchanged_units\":1"), std::string::npos)
      << r_an_tb2.stdout_text;

  const auto setup_snap = dir / "setup_tb.svppsnap";
  const auto native_dir = dir / "native_out";
  const auto r_el_setup = RunSvppSplit({"elaborate", "--setup", setup_file.string(), "-L", "tb_lib",
                                        "-L", "rtl_lib", "--emit-native", native_dir.string(),
                                        "--json", "-o", setup_snap.string(), "tb_setup"});
  ASSERT_EQ(r_el_setup.exit_code, 0) << r_el_setup.combined();
  EXPECT_NE(r_el_setup.stdout_text.find("\"native_lib\":"), std::string::npos)
      << r_el_setup.stdout_text;
  const auto r_sim_setup = RunSvppSplit({"simulate", setup_snap.string()});
  ASSERT_EQ(r_sim_setup.exit_code, 0) << r_sim_setup.combined();
  EXPECT_NE(r_sim_setup.stdout_text.find("SETUP_Y=15"), std::string::npos)
      << r_sim_setup.stdout_text;

  // 3. Automatic C DPI compile stage (existing `.c` file) + `-cm_hier` + `cov-report --html`.
  const auto dpi_c = dir / "user_dpi.c";
  std::ofstream(dpi_c) << "#include \"svdpi.h\"\nint user_mul(int a, int b) { return a * b; }\n";
  const auto dpi_sv = dir / "dpi_auto.sv";
  std::ofstream(dpi_sv) << R"(
module excluded_sub(input logic en);
  logic x;
  always_comb begin
    if (en) x = 1'b1;
    else    x = 1'b0;
  end
endmodule

module dpi_auto_top;
  import "DPI-C" function int user_mul(input int a, input int b);
  logic en = 1'b0;
  excluded_sub u_ex(.en(en));
  initial begin
    $display("AUTO_DPI=%0d", user_mul(6, 7));
    $finish;
  end
endmodule
)";
  const auto hier_file = dir / "filter.hier";
  std::ofstream(hier_file) << "-module excluded_sub\n";
  const auto cm_dir = dir / "cm_out";
  const auto r_dpi = RunSvppSplit({"-Mdir", (dir / "dpi_mdir").string(), "-cm", "line+branch",
                                   "-cm_dir", cm_dir.string(), "-cm_name", "dpi_cov", "-cm_hier",
                                   hier_file.string(), dpi_c.string(), dpi_sv.string()});
  ASSERT_EQ(r_dpi.exit_code, 0) << r_dpi.combined();
  EXPECT_NE(r_dpi.stdout_text.find("AUTO_DPI=42"), std::string::npos) << r_dpi.stdout_text;
  ASSERT_TRUE(std::filesystem::exists(cm_dir / "dpi_cov.xml"));

  const auto html_out = dir / "cov_report.html";
  const auto r_html =
      RunSvppSplit({"cov-report", (cm_dir / "dpi_cov.xml").string(), "--html", html_out.string()});
  ASSERT_EQ(r_html.exit_code, 0) << r_html.combined();
  ASSERT_TRUE(std::filesystem::exists(html_out));
  const std::string html = ReadFileStr(html_out);
  EXPECT_NE(html.find("SV++ Coverage Report"), std::string::npos);
  EXPECT_NE(html.find("Line"), std::string::npos);

  std::filesystem::remove_all(dir);
}

}  // namespace
