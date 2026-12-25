// =============================================================================
// svpp_diag_waiver_test.cpp — End-to-End Tests for Unified Diagnostic
// Waivability, Default `W3023` (`kStrictIeeeWarning`), `kRelaxableError`
// (`E3018`), Layer 2 TOML Waivers & Layer 3 Inline Pragmas
// =============================================================================

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>
#include <yyjson.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/waiver.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;

struct CmdResult {
  int exit_code = -1;
  std::string out;
  std::string err;
};

CmdResult RunSvppSplit(const std::vector<std::string>& args) {
  std::array<int, 2> out_fds{-1, -1};
  std::array<int, 2> err_fds{-1, -1};
  if (::pipe(out_fds.data()) != 0) {
    return {};
  }
  if (::pipe(err_fds.data()) != 0) {
    ::close(out_fds[0]);
    ::close(out_fds[1]);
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
  CmdResult res;
  auto drain = [](int fd, std::string& dst) {
    std::array<char, 1024> buf{};
    while (true) {
      const ssize_t n = ::read(fd, buf.data(), buf.size());
      if (n <= 0) {
        break;
      }
      dst.append(buf.data(), static_cast<size_t>(n));
    }
    ::close(fd);
  };
  drain(out_fds[0], res.out);
  drain(err_fds[0], res.err);
  int status = 0;
  (void)::waitpid(pid, &status, 0);
  res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return res;
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("svpp_diag_waiver_" + std::string(tag) + "_" + std::to_string(::getpid()));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  return dir;
}

void WriteFile(const std::filesystem::path& path, std::string_view content) {
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ofs << content;
}

constexpr std::string_view kBindUnmatchedSv = R"(interface mon_if(
  input logic       clk,
  input logic [7:0] data,
  input logic [7:0] missing_opt
);
  initial begin
    #2;
    $display("MON clk=%0b data=%0h missing=%0b", clk, data, ^missing_opt === 1'bx);
  end
endinterface

module target_m(input logic clk, input logic [7:0] data);
  logic [7:0] q;
  always_ff @(posedge clk) q <= data;
endmodule

module top;
  logic       clk = 0;
  logic [7:0] data = 8'hA5;
  target_m u_dut(.clk(clk), .data(data));
  bind target_m mon_if u_mon (.clk(clk), .*);
  initial begin
    #1 clk = 1;
    #5 $finish;
  end
endmodule
)";

constexpr std::string_view kDefaultNettypeNoneSv = R"(`default_nettype none
module top;
  assign implicit_w = 1'b1;
  initial begin
    #1 $display("IMP=%0b", implicit_w);
    $finish;
  end
endmodule
`default_nettype wire
)";

constexpr std::string_view kMacroRedefSv = R"(`define FOO 1
`define FOO 2
module top;
  initial begin
    $display("FOO=%0d", `FOO);
    $finish;
  end
endmodule
)";

TEST(SvppDiagWaiverTest, BaseReExportsWorkCleanly) {
  EXPECT_EQ(DiagnosticWaivabilityName(DiagnosticWaivability::kRelaxableError), "relaxable-error");
  EXPECT_EQ(DiagnosticWaivabilityName(DiagnosticWaivability::kStrictIeeeWarning),
            "strict-ieee-warning");
  EXPECT_EQ(DiagnosticCodeWaivability(DiagnosticCode::kElabBindUnmatchedWildcard),
            DiagnosticWaivability::kStrictIeeeWarning);
  EXPECT_EQ(DiagnosticCodeWaivability(DiagnosticCode::kElabDefaultNettypeNone),
            DiagnosticWaivability::kRelaxableError);
  EXPECT_TRUE(IsKnownDiagnosticTarget("W3023"));
  EXPECT_TRUE(IsKnownDiagnosticTarget("bind-unmatched-wildcard"));
  EXPECT_FALSE(TargetMatchesAnyRelaxableError("W3023"));
  EXPECT_TRUE(TargetMatchesAnyRelaxableError("E3018"));
  EXPECT_TRUE(TargetMatchesOnlyHardError("E2001"));
  EXPECT_FALSE(AllDiagnosticCodes().empty());
  EXPECT_EQ(WaiverActionName(WaiverAction::kWaive), "waive");
  EXPECT_TRUE(GlobMatchPath("rtl/**/*.sv", "rtl/sub/dut.sv"));
}

TEST(SvppDiagWaiverTest, StrictIeeeWarningW3023AndRelaxableErrorE3018Matrix) {
  const auto dir = MakeTempDir("w3023_e3018");
  const auto sv_path = dir / "bind_unmatched.sv";
  WriteFile(sv_path, kBindUnmatchedSv);

  // 1. Default mode emits warning[W3023] and simulates cleanly with no flags!
  {
    const auto r = RunSvppSplit({sv_path.string()});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    EXPECT_NE(r.err.find("warning[W3023]"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("E3099"), std::string::npos) << r.err;
    EXPECT_NE(r.out.find("MON clk=1 data=a5 missing=1"), std::string::npos) << r.out;
  }

  // 2. Suppression via `-Wno-bind-unmatched-wildcard`, `-Wno-W3023`, `-Wno-ports`: quiet pass.
  for (const std::string& flag : {"-Wno-bind-unmatched-wildcard", "-Wno-W3023", "-Wno-ports"}) {
    const auto r = RunSvppSplit({flag, sv_path.string()});
    EXPECT_EQ(r.exit_code, 0) << flag << ": " << r.out << r.err;
    EXPECT_EQ(r.err.find("W3023"), std::string::npos) << flag << ": " << r.err;
    EXPECT_NE(r.out.find("MON clk=1 data=a5 missing=1"), std::string::npos) << r.out;
  }

  // 3. Promotion via `-Werror`, `-Werror=bind-unmatched-wildcard`, `-Werror=ports`: fails cleanly.
  for (const std::string& flag : {"-Werror", "-Werror=bind-unmatched-wildcard", "-Werror=ports"}) {
    const auto r = RunSvppSplit({flag, sv_path.string()});
    EXPECT_EQ(r.exit_code, 1) << flag << ": " << r.out << r.err;
    EXPECT_NE(r.err.find("error[W3023]"), std::string::npos) << flag << ": " << r.err;
    EXPECT_EQ(r.err.find("E3099"), std::string::npos) << flag << ": " << r.err;
  }

  // 4. `--strict-ieee`: promotes W3023 to a non-waivable error (even with `-Wno-all`).
  {
    const auto r = RunSvppSplit({"--strict-ieee", "-Wno-all", sv_path.string()});
    EXPECT_EQ(r.exit_code, 1) << r.out << r.err;
    EXPECT_NE(r.err.find("error[W3023]"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("E3099"), std::string::npos) << r.err;
  }

  // 5. Removed `-relax_svbind` / `--relax_svbind` / `--relax-svbind` are rejected with exit 3.
  for (const std::string& removed_flag : {"-relax_svbind", "--relax_svbind", "--relax-svbind"}) {
    const auto r = RunSvppSplit({removed_flag, sv_path.string()});
    EXPECT_EQ(r.exit_code, 3) << removed_flag << ": " << r.out << r.err;
  }

  // 6. `-Wwarn=W3023` is rejected (W3023 is already a warning, not a relaxable error).
  {
    const auto r = RunSvppSplit({"-Wwarn=W3023", sv_path.string()});
    EXPECT_EQ(r.exit_code, 3) << r.out << r.err;
    EXPECT_NE(r.err.find("not a relaxable error"), std::string::npos) << r.err;
  }

  // 7. `kRelaxableError` coverage via `E3018` (`default-nettype-none`): default fails with
  //    error[E3018], `-Wwarn=E3018` demotes to warning[E3018] and simulates cleanly, and
  //    `--strict-ieee` forbids demotion.
  {
    const auto dnt_path = dir / "default_nettype_none.sv";
    WriteFile(dnt_path, kDefaultNettypeNoneSv);

    const auto r_err = RunSvppSplit({dnt_path.string()});
    EXPECT_EQ(r_err.exit_code, 1) << r_err.out << r_err.err;
    EXPECT_NE(r_err.err.find("error[E3018]"), std::string::npos) << r_err.err;

    const auto r_warn = RunSvppSplit({"-Wwarn=E3018", dnt_path.string()});
    EXPECT_EQ(r_warn.exit_code, 0) << r_warn.out << r_warn.err;
    EXPECT_NE(r_warn.err.find("warning[E3018]"), std::string::npos) << r_warn.err;
    EXPECT_NE(r_warn.out.find("IMP=1"), std::string::npos) << r_warn.out;

    const auto r_strict = RunSvppSplit({"-Wwarn=E3018", "--strict-ieee", dnt_path.string()});
    EXPECT_EQ(r_strict.exit_code, 1) << r_strict.out << r_strict.err;
    EXPECT_NE(r_strict.err.find("error[E3018]"), std::string::npos) << r_strict.err;
  }

  // 8. `-Wwarn=E2001` (hard error): rejected cleanly with exit 3.
  {
    const auto r = RunSvppSplit({"-Wwarn=E2001", sv_path.string()});
    EXPECT_EQ(r.exit_code, 3) << r.out << r.err;
    EXPECT_NE(r.err.find("not a relaxable error"), std::string::npos) << r.err;
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(SvppDiagWaiverTest, Layer2TomlWaiversAndWaiverReport) {
  const auto dir = MakeTempDir("layer2_toml");
  const auto sv_path = dir / "combo_design.sv";
  const std::string combo_sv =
      std::string("`define TAG 1\n`define TAG 2\n") + std::string(kBindUnmatchedSv);
  WriteFile(sv_path, combo_sv);

  // bind line is line 23 (`combo_sv` prepends 2 macro lines to line 21 of `kBindUnmatchedSv`).
  const auto waiver_path = dir / "waivers.toml";
  WriteFile(waiver_path, R"([[waiver]]
code = "W3023"
file = "**/combo_design.sv"
lines = "20-26"
action = "waive"
owner = "dv-team"
reason = "optional monitor port left unconnected"

[[waiver]]
slug = "macro-redefined"
file = "**/combo_design.sv"
lines = "1-3"
action = "waive"
owner = "dv-team"
reason = "expected override macro"

[[waiver]]
code = "W3001"
file = "**/never_matched.sv"
action = "waive"
owner = "dv-team"
reason = "unused placeholder"
)");

  // 1. Human waiver report: both W3023 and W1501 waived, unused rule reported.
  {
    const auto r =
        RunSvppSplit({"--waivers", waiver_path.string(), "--waiver-report", sv_path.string()});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    EXPECT_EQ(r.err.find("warning[W3023]"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("warning[W1501]"), std::string::npos) << r.err;
    EXPECT_NE(r.err.find("Waiver report: 3 rules (2 matched, 1 unused"), std::string::npos)
        << r.err;
    EXPECT_NE(r.err.find("UNUSED"), std::string::npos) << r.err;
    EXPECT_NE(r.out.find("MON clk=1 data=a5 missing=1"), std::string::npos) << r.out;
  }

  // 2. JSON waiver report via `--diag-format=json --waiver-report`.
  {
    const auto r = RunSvppSplit({"check", "--diag-format=json", "--waivers", waiver_path.string(),
                                 "--waiver-report", sv_path.string()});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    const size_t pos = r.out.find("\"sv.waiver_report/1\"");
    ASSERT_NE(pos, std::string::npos) << r.out;
    const size_t line_start = r.out.rfind('\n', pos);
    const size_t start = (line_start == std::string::npos) ? 0u : (line_start + 1u);
    const size_t line_end = r.out.find('\n', pos);
    const std::string report_line = (line_end == std::string::npos)
                                        ? r.out.substr(start)
                                        : r.out.substr(start, line_end - start);
    yyjson_doc* doc = yyjson_read(report_line.data(), report_line.size(), 0);
    ASSERT_NE(doc, nullptr) << report_line;
    yyjson_val* root = yyjson_doc_get_root(doc);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "total_rules")), 3u);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "matched_rules")), 2u);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(root, "unused_rules")), 1u);
    yyjson_doc_free(doc);
  }

  // 3. Hard-error waiver in TOML is rejected cleanly with exit 3.
  {
    const auto bad_waiver = dir / "bad_hard.toml";
    WriteFile(bad_waiver, R"([[waiver]]
code = "E2001"
action = "waive"
reason = "cannot waive parse errors"
)");
    const auto r = RunSvppSplit({"check", "--waivers", bad_waiver.string(), sv_path.string()});
    EXPECT_EQ(r.exit_code, 3) << r.out << r.err;
    EXPECT_NE(r.err.find("hard error"), std::string::npos) << r.err;
  }

  // 4. `--strict-ieee` overrides TOML waiver on W3023 while still allowing warning waiver on W1501.
  {
    const auto r = RunSvppSplit(
        {"check", "--strict-ieee", "--waivers", waiver_path.string(), sv_path.string()});
    EXPECT_EQ(r.exit_code, 1) << r.out << r.err;
    EXPECT_NE(r.err.find("error[W3023]"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("W1501"), std::string::npos) << r.err;
  }

  // 5. Verify warning-only file still passes under `--strict-ieee` + TOML warning waiver!
  {
    const auto warn_only_sv = dir / "warn_only.sv";
    WriteFile(warn_only_sv, kMacroRedefSv);
    const auto warn_waiver = dir / "warn_waiver.toml";
    WriteFile(warn_waiver, R"([[waiver]]
slug = "macro-redefined"
action = "waive"
)");
    const auto r = RunSvppSplit(
        {"check", "--strict-ieee", "--waivers", warn_waiver.string(), warn_only_sv.string()});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    EXPECT_EQ(r.err.find("W1501"), std::string::npos) << r.err;
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(SvppDiagWaiverTest, Layer3InlinePragmaWaivers) {
  const auto dir = MakeTempDir("layer3_inline");

  // 1. Inline `// svlang:waive W3023`, `// svlang:waive-next-line macro-redefined`, and
  //    `// svlang:off` / `// svlang:on`.
  constexpr std::string_view kInlineSv = R"(`define M1 1
// svlang:waive-next-line macro-redefined
`define M1 2
// svlang:off W1501
`define M2 1
`define M2 2
// svlang:on W1501
interface mon_if(input logic clk, input logic [7:0] opt_sig);
  initial begin
    #2 $display("INLINE_OK clk=%0b", clk);
  end
endinterface
module dut(input logic clk);
endmodule
module top;
  logic clk = 0;
  dut u_dut(.clk(clk));
  bind dut mon_if u_mon (.clk(clk), .*); // svlang:waive W3023
  initial begin
    #1 clk = 1;
    #5 $finish;
  end
endmodule
)";
  const auto inline_path = dir / "inline_ok.sv";
  WriteFile(inline_path, kInlineSv);

  {
    const auto r = RunSvppSplit({inline_path.string()});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    EXPECT_EQ(r.err.find("W1501"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("W3023"), std::string::npos) << r.err;
    EXPECT_NE(r.out.find("INLINE_OK clk=1"), std::string::npos) << r.out;
  }

  // 2. `--strict-ieee` overrides inline waiver on `W3023`, while keeping W1501 inline waivers.
  {
    const auto r = RunSvppSplit({"check", "--strict-ieee", inline_path.string()});
    EXPECT_EQ(r.exit_code, 1) << r.out << r.err;
    EXPECT_NE(r.err.find("error[W3023]"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("W1501"), std::string::npos) << r.err;
  }

  // 3. Hard-error immunity: inline `// svlang:waive all` cannot suppress parse errors.
  {
    const auto bad_sv = dir / "hard_inline.sv";
    WriteFile(bad_sv, R"(module top;
  logic a = ; // svlang:waive all
endmodule
)");
    const auto r = RunSvppSplit({"check", bad_sv.string()});
    EXPECT_EQ(r.exit_code, 1) << r.out << r.err;
    EXPECT_NE(r.err.find("error[E20"), std::string::npos) << r.err;
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(SvppDiagWaiverTest, OrderedFlagsErrormaxCatalogAndFilelist) {
  const auto dir = MakeTempDir("flags_catalog_fl");
  const auto macro_sv = dir / "macro_redef.sv";
  WriteFile(macro_sv, kMacroRedefSv);

  // 1. Left-to-right ordering: `-Werror=W1501 -Wno-error=macro-redefined` stays warning (exit 0),
  //    while `-Wno-error=macro-redefined -Werror=W1501` promotes to error (exit 1).
  {
    const auto r_warn =
        RunSvppSplit({"check", "-Werror=W1501", "-Wno-error=macro-redefined", macro_sv.string()});
    EXPECT_EQ(r_warn.exit_code, 0) << r_warn.out << r_warn.err;
    EXPECT_NE(r_warn.err.find("warning[W1501]"), std::string::npos) << r_warn.err;

    const auto r_err =
        RunSvppSplit({"check", "-Wno-error=macro-redefined", "-Werror=W1501", macro_sv.string()});
    EXPECT_EQ(r_err.exit_code, 1) << r_err.out << r_err.err;
    EXPECT_NE(r_err.err.find("error[W1501]"), std::string::npos) << r_err.err;
  }

  // 2. `-errormax 1` truncates multiple errors after 1 emitted error.
  {
    const auto multi_err_sv = dir / "multi_err.sv";
    WriteFile(multi_err_sv, R"(module top;
  logic a, b, c;
  assign a = unknown_one;
  assign b = unknown_two;
  assign c = unknown_three;
endmodule
)");
    const auto r = RunSvppSplit({"check", "-errormax", "1", multi_err_sv.string()});
    EXPECT_EQ(r.exit_code, 1) << r.out << r.err;
    EXPECT_NE(r.err.find("too many errors emitted (limit 1)"), std::string::npos) << r.err;
    EXPECT_NE(r.err.find("1 error generated"), std::string::npos) << r.err;
  }

  // 3. `--list-diagnostics` (human and JSON) exits 0 without input files.
  {
    const auto r_human = RunSvppSplit({"--list-diagnostics"});
    EXPECT_EQ(r_human.exit_code, 0) << r_human.out << r_human.err;
    EXPECT_NE(r_human.out.find("W3023"), std::string::npos) << r_human.out;
    EXPECT_NE(r_human.out.find("bind-unmatched-wildcard"), std::string::npos) << r_human.out;
    EXPECT_NE(r_human.out.find("strict-ieee-warning"), std::string::npos) << r_human.out;
    EXPECT_NE(r_human.out.find("relaxable-error"), std::string::npos) << r_human.out;

    const auto r_json = RunSvppSplit({"--diag-format=json", "--list-diagnostics"});
    EXPECT_EQ(r_json.exit_code, 0) << r_json.out << r_json.err;
    yyjson_doc* doc = yyjson_read(r_json.out.data(), r_json.out.size(), 0);
    ASSERT_NE(doc, nullptr) << r_json.out;
    yyjson_val* root = yyjson_doc_get_root(doc);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(root, "schema")), "sv.diagnostic_catalog/1");
    EXPECT_GT(yyjson_get_uint(yyjson_obj_get(root, "count")), 40u);
    yyjson_doc_free(doc);
  }

  // 4. Filelist `-f` carrying `--waivers`, `-Werror=bind-unmatched-wildcard`, `--strict-ieee`,
  //    and `-Wwarn=E3018`.
  {
    const auto bind_sv = dir / "fl_bind.sv";
    WriteFile(bind_sv, kBindUnmatchedSv);
    const auto fl_waiver = dir / "fl_waivers.toml";
    WriteFile(fl_waiver, R"([[waiver]]
code = "W3023"
action = "waive"
)");

    const auto fl_werr = dir / "werr.f";
    WriteFile(fl_werr, "-Werror=bind-unmatched-wildcard\n" + bind_sv.string() + "\n");
    const auto r_werr = RunSvppSplit({"-f", fl_werr.string()});
    EXPECT_EQ(r_werr.exit_code, 1) << r_werr.out << r_werr.err;
    EXPECT_NE(r_werr.err.find("error[W3023]"), std::string::npos) << r_werr.err;

    const auto fl_waive = dir / "waive.f";
    WriteFile(fl_waive, "--waivers " + fl_waiver.string() + "\n" + bind_sv.string() + "\n");
    const auto r_waive = RunSvppSplit({"-f", fl_waive.string()});
    EXPECT_EQ(r_waive.exit_code, 0) << r_waive.out << r_waive.err;
    EXPECT_EQ(r_waive.err.find("W3023"), std::string::npos) << r_waive.err;

    const auto fl_strict = dir / "strict.f";
    WriteFile(fl_strict,
              "--waivers " + fl_waiver.string() + "\n--strict-ieee\n" + bind_sv.string() + "\n");
    const auto r_strict = RunSvppSplit({"check", "-f", fl_strict.string()});
    EXPECT_EQ(r_strict.exit_code, 1) << r_strict.out << r_strict.err;
    EXPECT_NE(r_strict.err.find("error[W3023]"), std::string::npos) << r_strict.err;

    const auto dnt_sv = dir / "fl_dnt.sv";
    WriteFile(dnt_sv, kDefaultNettypeNoneSv);
    const auto fl_wwarn = dir / "wwarn_e3018.f";
    WriteFile(fl_wwarn, "-Wwarn=E3018\n" + dnt_sv.string() + "\n");
    const auto r_wwarn = RunSvppSplit({"-f", fl_wwarn.string()});
    EXPECT_EQ(r_wwarn.exit_code, 0) << r_wwarn.out << r_wwarn.err;
    EXPECT_NE(r_wwarn.err.find("warning[E3018]"), std::string::npos) << r_wwarn.err;
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(SvppDiagWaiverTest, InlineWaiversInIncludedHeadersAndLibraryFiles) {
  const auto dir = MakeTempDir("inc_and_libs");

  // 1. Inline `// svlang:waive W1501` inside an `` `include ``d `.svh` header.
  const auto inc_dir = dir / "inc";
  std::filesystem::create_directories(inc_dir);
  WriteFile(inc_dir / "defs.svh", R"(`define INC_VAL 1
`define INC_VAL 2 // svlang:waive W1501
)");
  const auto inc_top = dir / "inc_top.sv";
  WriteFile(inc_top, R"(`include "defs.svh"
module top;
  initial begin
    $display("INC_VAL=%0d", `INC_VAL);
    $finish;
  end
endmodule
)");
  {
    const auto r = RunSvppSplit({"-I", inc_dir.string(), inc_top.string()});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    EXPECT_EQ(r.err.find("W1501"), std::string::npos) << r.err;
    EXPECT_NE(r.out.find("INC_VAL=2"), std::string::npos) << r.out;
  }
  {
    const auto lib_dir = dir / "inc_libs";
    const auto r = RunSvppSplit(
        {"analyze", "--lib-dir", lib_dir.string(), "-I", inc_dir.string(), inc_top.string()});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    EXPECT_EQ(r.err.find("W1501"), std::string::npos) << r.err;
  }

  // 2. Inline `// svlang:waive W1501` inside a `-v` library file and `-y` library directory file.
  const auto vlib_path = dir / "cell_v.sv";
  WriteFile(vlib_path, R"(`define VCELL_M 1
`define VCELL_M 2 // svlang:waive W1501
module v_cell(output logic [3:0] y);
  assign y = `VCELL_M;
endmodule
)");
  const auto ydir = dir / "ylibs";
  std::filesystem::create_directories(ydir);
  WriteFile(ydir / "y_cell.sv", R"(`define YCELL_M 3
`define YCELL_M 4 // svlang:waive W1501
module y_cell(output logic [3:0] y);
  assign y = `YCELL_M;
endmodule
)");
  const auto lib_top = dir / "lib_top.sv";
  WriteFile(lib_top, R"(module top;
  logic [3:0] a, b;
  v_cell u_v(.y(a));
  y_cell u_y(.y(b));
  initial begin
    #1 $display("LIBS a=%0d b=%0d", a, b);
    $finish;
  end
endmodule
)");
  {
    const auto r = RunSvppSplit(
        {"-v", vlib_path.string(), "-y", ydir.string(), "+libext+.sv", lib_top.string()});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    EXPECT_EQ(r.err.find("W1501"), std::string::npos) << r.err;
    EXPECT_NE(r.out.find("LIBS a=2 b=4"), std::string::npos) << r.out;
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(SvppDiagWaiverTest, ElaborateCatalogWarningsAndWaiverReport) {
  const auto dir = MakeTempDir("elab_diag");

  // 1. `sv++ elaborate --list-diagnostics` exits 0 with catalog output.
  {
    const auto r = RunSvppSplit({"elaborate", "--list-diagnostics"});
    EXPECT_EQ(r.exit_code, 0) << r.out << r.err;
    EXPECT_NE(r.out.find("W3023"), std::string::npos) << r.out;
    EXPECT_NE(r.out.find("bind-unmatched-wildcard"), std::string::npos) << r.out;
  }

  // 2. 3-step `analyze` -> `elaborate` surfaces `warning[W3023]` by default,
  //    prints `--waiver-report` under `--waivers`, and fails under `--strict-ieee`.
  const auto lib_dir = dir / "work_libs";
  const auto sv_path = dir / "elab_bind.sv";
  WriteFile(sv_path, kBindUnmatchedSv);

  {
    const auto r_an = RunSvppSplit({"analyze", "--lib-dir", lib_dir.string(), sv_path.string()});
    EXPECT_EQ(r_an.exit_code, 0) << r_an.out << r_an.err;
  }
  {
    const auto r_strict =
        RunSvppSplit({"elaborate", "--lib-dir", lib_dir.string(), "-top", "top", "--strict-ieee"});
    EXPECT_EQ(r_strict.exit_code, 1) << r_strict.out << r_strict.err;
    EXPECT_NE(r_strict.err.find("error[W3023]"), std::string::npos) << r_strict.err;
  }
  {
    const auto snap_path = dir / "warn.svppsnap";
    const auto r_warn = RunSvppSplit(
        {"elaborate", "--lib-dir", lib_dir.string(), "-top", "top", "-o", snap_path.string()});
    EXPECT_EQ(r_warn.exit_code, 0) << r_warn.out << r_warn.err;
    EXPECT_NE(r_warn.err.find("warning[W3023]"), std::string::npos) << r_warn.err;
  }
  {
    const auto waiver_path = dir / "elab_waivers.toml";
    WriteFile(waiver_path, R"([[waiver]]
code = "W3023"
action = "waive"
owner = "dv"
reason = "optional port in elaborate test"
)");
    const auto snap_path = dir / "waived.svppsnap";
    const auto r_waive =
        RunSvppSplit({"elaborate", "--lib-dir", lib_dir.string(), "-top", "top", "--waivers",
                      waiver_path.string(), "--waiver-report", "-o", snap_path.string()});
    EXPECT_EQ(r_waive.exit_code, 0) << r_waive.out << r_waive.err;
    EXPECT_EQ(r_waive.err.find("warning[W3023]"), std::string::npos) << r_waive.err;
    EXPECT_NE(r_waive.err.find("Waiver report: 1 rules (1 matched, 0 unused"), std::string::npos)
        << r_waive.err;
  }
  {
    // Warnings during elaboration followed by a cache-save failure MUST NOT exit 0.
    const auto bad_cache_dir = dir / "not_a_dir";
    WriteFile(bad_cache_dir, "blocker");
    const auto r_fail = RunSvppSplit({"elaborate", "--lib-dir", lib_dir.string(), "-top", "top",
                                      "--cache-dir", bad_cache_dir.string()});
    EXPECT_NE(r_fail.exit_code, 0) << r_fail.out << r_fail.err;
    EXPECT_NE(r_fail.err.find("warning[W3023]"), std::string::npos) << r_fail.err;
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST(SvppDiagWaiverTest, WaiverLoadFailureNoEmptyReportRemovedFlagAndErrormaxZero) {
  const auto dir = MakeTempDir("polish_checks");
  const auto ok_sv = dir / "ok.sv";
  WriteFile(ok_sv, "module top; initial $finish; endmodule\n");

  // 1. Missing waiver file exits 3 with E4001 and does NOT print an empty waiver report.
  {
    const auto missing_toml = dir / "nonexistent.toml";
    const auto r = RunSvppSplit(
        {"check", "--waivers", missing_toml.string(), "--waiver-report", ok_sv.string()});
    EXPECT_EQ(r.exit_code, 3) << r.out << r.err;
    EXPECT_NE(r.err.find("error[E4001]"), std::string::npos) << r.err;
    EXPECT_EQ(r.err.find("Waiver report:"), std::string::npos) << r.err;
  }

  // 2. Removed `-relax_svbind` / `--relax_svbind` / `--relax-svbind` all fail with exit 3.
  for (const std::string& removed : {"-relax_svbind", "--relax_svbind", "--relax-svbind"}) {
    const auto r = RunSvppSplit({removed, ok_sv.string()});
    EXPECT_EQ(r.exit_code, 3) << removed << ": " << r.out << r.err;
  }

  // 3. `-errormax 0` disables error truncation (emits all errors with no truncation note).
  {
    const auto many_err_sv = dir / "many_err.sv";
    std::string body = "module top;\n";
    for (int i = 0; i < 105; ++i) {
      body += "  logic a_" + std::to_string(i) + ";\n";
      body += "  assign a_" + std::to_string(i) + " = missing_sig_" + std::to_string(i) + ";\n";
    }
    body += "endmodule\n";
    WriteFile(many_err_sv, body);

    const auto r_default = RunSvppSplit({"check", many_err_sv.string()});
    EXPECT_EQ(r_default.exit_code, 1);
    EXPECT_NE(r_default.err.find("too many errors emitted (limit 100)"), std::string::npos)
        << r_default.err;

    const auto r_unlim = RunSvppSplit({"check", "-errormax", "0", many_err_sv.string()});
    EXPECT_EQ(r_unlim.exit_code, 1);
    EXPECT_EQ(r_unlim.err.find("too many errors emitted"), std::string::npos) << r_unlim.err;
    EXPECT_NE(r_unlim.err.find("105 errors generated"), std::string::npos) << r_unlim.err;
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

}  // namespace
