// =============================================================================
// tests/lp/svpp_lp_evidence_test.cpp — M8.2 WaveDb Power-Collapse X-Origin,
// CLI `--upf` Flags & 28-Tool MCP `power_summary` Verification
// =============================================================================

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/lp/lp_engine.hpp"
#include "svpp/mcp/server.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

struct SubprocResult {
  int exit_code = -1;
  std::string output;
};

SubprocResult RunSvppCli(const std::vector<std::string>& args) {
  int pipefd[2];
  if (::pipe(pipefd) != 0) {
    return {-1, ""};
  }
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[1]);
    std::vector<char*> argv;
    argv.reserve(args.size() + 2u);
    std::string bin = SVPP_CLI_BIN;
    argv.push_back(bin.data());
    std::vector<std::string> copy = args;
    for (std::string& a : copy) {
      argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    ::execv(bin.c_str(), argv.data());
    ::_exit(127);
  }
  ::close(pipefd[1]);
  std::string out;
  std::array<char, 4096> buf{};
  ssize_t n = 0;
  while ((n = ::read(pipefd[0], buf.data(), buf.size())) > 0) {
    out.append(buf.data(), static_cast<size_t>(n));
  }
  ::close(pipefd[0]);
  int status = 0;
  ::waitpid(pid, &status, 0);
  const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return {code, std::move(out)};
}

constexpr const char* kUnisolatedXOriginSv = R"sv(
module core_blk(
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] q
);
  always_ff @(posedge clk) begin
    q <= din;
  end
endmodule

module top;
  logic       clk = 0;
  logic       pwr_en = 1;
  logic [7:0] din = 8'hA5;
  logic [7:0] core_q;
  logic [7:0] obs;

  core_blk u_core(.clk(clk), .din(din), .q(core_q));

  // Unisolated combinational path from PD_CORE into PD_AO:
  assign obs = core_q ^ 8'h0F;

  always #2 clk = ~clk;

  initial begin
    #6;
    $display("ON obs=%h", obs);
    #4;           // t=10: power switch opens -> PD_CORE collapses to X
    pwr_en = 0;
    #6;           // t=16: obs must be X attributed to PD_CORE power collapse
    $display("OFF obs=%h", obs);
    #4;           // t=20: restore power
    pwr_en = 1;
    #4;
    $finish;
  end
endmodule
)sv";

constexpr const char* kUnisolatedXOriginUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_AO
create_supply_net  VDD_AO
create_supply_net  VDD_CORE
connect_supply_net VDD_AO -ports {VDD_AO}
add_port_state VDD_AO   -state {ON 1.0}
add_port_state VDD_CORE -state {ON 1.0} -state {OFF off}

create_supply_set SS_AO   -function {power VDD_AO}
create_supply_set SS_CORE -function {power VDD_CORE}

create_power_domain PD_AO   -include_scope    -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_core} -supply {primary SS_CORE}

create_power_switch SW_CORE \
  -domain PD_CORE \
  -input_supply_port  {in  VDD_AO} \
  -output_supply_port {out VDD_CORE} \
  -control_port       {ctrl pwr_en} \
  -on_state           {ON  in {ctrl}} \
  -off_state          {OFF {!ctrl}}

add_power_state PD_AO   -state {ON  -supply_expr {power == {FULL_ON 1.0}} -simstate NORMAL}
add_power_state PD_CORE -state {ON  -supply_expr {power == {FULL_ON 1.0}} -simstate NORMAL}
add_power_state PD_CORE -state {OFF -supply_expr {power == {OFF}}         -simstate CORRUPT}

create_pst PST_SOC -supplies {VDD_AO VDD_CORE}
add_pst_state RUN   -pst PST_SOC -state {ON ON}
add_pst_state SLEEP -pst PST_SOC -state {ON OFF}
)upf";

TEST(SvppLpEvidenceTest, FindXOriginAndActiveDriverConeAttributePowerCollapse) {
  auto design = svpp::frontend::CompileString("uniso_x.sv", kUnisolatedXOriginSv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::LpOptions lp_opts;
  lp_opts.upf_inline = kUnisolatedXOriginUpf;
  lp_opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
  lp_opts.lint_mode = svpp::sim::LpLintMode::kWarn;
  auto lp = svpp::lp::CreateLpEngine(lp_opts);

  svpp::wavedb::WaveDb db;
  svpp::wavedb::WaveDbRecorder rec(db, *design);
  svpp::sim::Kernel kernel(*design);
  kernel.SetPowerIntentEngine(lp.get());
  rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&rec);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("ON obs=aa"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("OFF obs=xx"), std::string::npos) << res->stdout_text;
  EXPECT_FALSE(db.PowerEvents().empty());
  EXPECT_FALSE(db.PstTransitions().empty());

  // Trace `top.obs` at t=16 back to `top.u_core.q` corrupted by PD_CORE collapse at t=10!
  const auto xpkt = db.FindXOrigin("top.obs", 16);
  ASSERT_TRUE(xpkt.x_origin_signal.has_value());
  EXPECT_EQ(*xpkt.x_origin_signal, "top.u_core.q");
  ASSERT_TRUE(xpkt.x_origin_time.has_value());
  EXPECT_EQ(*xpkt.x_origin_time, 10u);
  ASSERT_TRUE(xpkt.x_origin_power_domain.has_value()) << xpkt.summary;
  EXPECT_EQ(*xpkt.x_origin_power_domain, "PD_CORE");
  ASSERT_TRUE(xpkt.x_origin_power_event.has_value());
  EXPECT_EQ(*xpkt.x_origin_power_event, "ENTER_CORRUPT");
  ASSERT_TRUE(xpkt.x_origin_power_detail.has_value());
  EXPECT_NE(xpkt.x_origin_power_detail->find("SW_CORE"), std::string::npos)
      << *xpkt.x_origin_power_detail;
  EXPECT_NE(xpkt.summary.find("PD_CORE"), std::string::npos) << xpkt.summary;

  const std::string xjson = xpkt.ToJson();
  EXPECT_NE(xjson.find(R"("x_origin_power_domain":"PD_CORE")"), std::string::npos) << xjson;
  EXPECT_NE(xjson.find(R"("x_origin_power_event":"ENTER_CORRUPT")"), std::string::npos) << xjson;
  EXPECT_NE(xjson.find(R"("power_domain":"PD_CORE")"), std::string::npos) << xjson;

  // ActiveDriverCone on `top.u_core.q` at t=16 must also annotate UPF power collapse cause.
  const auto cpkt = db.ActiveDriverCone("top.u_core.q", 16);
  ASSERT_FALSE(cpkt.cone.empty());
  ASSERT_TRUE(cpkt.cone[0].power_domain.has_value());
  EXPECT_EQ(*cpkt.cone[0].power_domain, "PD_CORE");
  ASSERT_TRUE(cpkt.cone[0].power_cause.has_value());
  EXPECT_NE(cpkt.cone[0].power_cause->find("ENTER_CORRUPT"), std::string::npos);
}

TEST(SvppLpEvidenceTest, CliUpfSimulationXOriginAndUcisEndToEnd) {
  const auto tmp_dir =
      std::filesystem::temp_directory_path() / ("svpp_lp_cli_test_" + std::to_string(::getpid()));
  std::filesystem::create_directories(tmp_dir);
  const auto sv_path = tmp_dir / "dut.sv";
  const auto upf_path = tmp_dir / "dut.upf";
  const auto ucis_path = tmp_dir / "pst_cov.xml";
  {
    std::ofstream f(sv_path);
    f << kUnisolatedXOriginSv;
  }
  {
    std::ofstream f(upf_path);
    f << kUnisolatedXOriginUpf;
  }

  // 1. Run default CLI simulation with --upf, --lp-corrupt=x, --lp-lint=warn, --lp-seed, --lp-ucis,
  //    --stats-json.
  const auto run_stats =
      RunSvppCli({"--upf", upf_path.string(), "--lp-corrupt=x", "--lp-lint=warn", "--lp-seed", "42",
                  "--lp-ucis", ucis_path.string(), "--stats-json", sv_path.string()});
  EXPECT_EQ(run_stats.exit_code, 0) << run_stats.output;
  EXPECT_NE(run_stats.output.find(R"("power_events":)"), std::string::npos) << run_stats.output;
  EXPECT_NE(run_stats.output.find(R"("pst_transitions":)"), std::string::npos) << run_stats.output;

  ASSERT_TRUE(std::filesystem::exists(ucis_path));
  {
    std::ifstream uin(ucis_path);
    std::ostringstream ss;
    ss << uin.rdbuf();
    const std::string xml = ss.str();
    EXPECT_NE(xml.find("cg_pst_PST_SOC"), std::string::npos) << xml;
    EXPECT_NE(xml.find(R"(bin name="RUN")"), std::string::npos) << xml;
    EXPECT_NE(xml.find(R"(bin name="SLEEP")"), std::string::npos) << xml;
  }

  // 1b. Verify `sv++ cov-report --json` imports the `--lp-ucis` PST covergroup (BUG-010).
  {
    const auto cov_res = RunSvppCli({"cov-report", "--json", ucis_path.string()});
    EXPECT_EQ(cov_res.exit_code, 0) << cov_res.output;
    EXPECT_NE(cov_res.output.find(R"("cg_pst_PST_SOC")"), std::string::npos) << cov_res.output;
    EXPECT_NE(cov_res.output.find(R"("cp_pst_state")"), std::string::npos) << cov_res.output;
    EXPECT_EQ(cov_res.output.find(R"("total_coverage_pct":0.0000)"), std::string::npos)
        << cov_res.output;
  }

  // 2. Run `svl x-origin --upf ... --signal top.obs --time 16 dut.sv`.
  const auto xres = RunSvppCli({"x-origin", "--upf", upf_path.string(), "--signal", "top.obs",
                                "--time", "16", sv_path.string()});
  EXPECT_EQ(xres.exit_code, 0) << xres.output;
  EXPECT_NE(xres.output.find(R"("x_origin_signal":"top.u_core.q")"), std::string::npos)
      << xres.output;
  EXPECT_NE(xres.output.find(R"("x_origin_power_domain":"PD_CORE")"), std::string::npos)
      << xres.output;
  EXPECT_NE(xres.output.find(R"("x_origin_power_event":"ENTER_CORRUPT")"), std::string::npos)
      << xres.output;

  // 3. Verify `--lp-lint=error` fails elaboration (exit code 1) on missing isolation!
  const auto lerr = RunSvppCli({"--upf", upf_path.string(), "--lp-lint=error", sv_path.string()});
  EXPECT_EQ(lerr.exit_code, 1) << lerr.output;
  EXPECT_NE(lerr.output.find("LINT_ISO_MISSING"), std::string::npos) << lerr.output;

  std::filesystem::remove_all(tmp_dir);
}

TEST(SvppLpEvidenceTest, McpServerExposesPowerSummaryToolAndUpfXOrigin) {
  svpp::mcp::SessionFactories factories;
  factories.create_power_engine = [](const svpp::sim::LpOptions& opts) {
    return svpp::lp::CreateLpEngine(opts);
  };
  svpp::mcp::McpServer server(std::nullopt, std::move(factories));

  // 1. `tools/list` must expose all 28 tools including `power_summary`.
  const auto r_list =
      server.HandleLine(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
  ASSERT_TRUE(r_list.has_value());
  EXPECT_NE(r_list->find(R"("name":"power_summary")"), std::string::npos) << *r_list;
  EXPECT_NE(r_list->find(R"("name":"ui_wave_diagram")"), std::string::npos) << *r_list;

  // Verify `ui_wave_diagram` MCP tool accepts composable WaveDrom relations/folds/refClock.
  const auto r_diag = server.HandleLine(
      R"({"jsonrpc":"2.0","id":99,"method":"tools/call","params":{"name":"ui_wave_diagram","arguments":{"op":"merge","refClock":{"signal":"top.clk","edge":"posedge"},"relations":[{"id":"rel1","fromSignal":"top.iso_en","fromTime":20,"toSignal":"top.dout","toTime":20,"style":"ortho","label":"iso"}]}}})");
  ASSERT_TRUE(r_diag.has_value());
  EXPECT_NE(r_diag->find("svpp.wave_diagram/1"), std::string::npos) << *r_diag;
  EXPECT_NE(r_diag->find("rel1"), std::string::npos) << *r_diag;

  // 2. Open session with inline SV + inline UPF via JSON-escaped strings.
  auto escape_json = [](std::string_view s) {
    std::string out;
    out.reserve(s.size() + 32u);
    for (char c : s) {
      if (c == '\\') {
        out += "\\\\";
      } else if (c == '"') {
        out += "\\\"";
      } else if (c == '\n') {
        out += "\\n";
      } else if (c == '\r') {
        out += "\\r";
      } else if (c == '\t') {
        out += "\\t";
      } else {
        out.push_back(c);
      }
    }
    return out;
  };

  const std::string open_req =
      std::string(
          R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"session_open","arguments":{"source":")") +
      escape_json(kUnisolatedXOriginSv) + R"(","upf_inline":")" +
      escape_json(kUnisolatedXOriginUpf) + R"(","lp_corrupt":"x","lp_lint":"warn"}}})";
  const auto r_open = server.HandleLine(open_req);
  ASSERT_TRUE(r_open.has_value());
  EXPECT_NE(r_open->find("sess-1"), std::string::npos) << *r_open;

  // 3. Run simulation and inspect `find_x_origin` + `power_summary`.
  const auto r_run = server.HandleLine(
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"sim_run","arguments":{"session_id":"sess-1","max_time":30}}})");
  ASSERT_TRUE(r_run.has_value());
  EXPECT_NE(r_run->find("power_events"), std::string::npos) << *r_run;

  const auto r_x = server.HandleLine(
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"find_x_origin","arguments":{"session_id":"sess-1","signal":"top.obs","time":16}}})");
  ASSERT_TRUE(r_x.has_value());
  EXPECT_NE(r_x->find("PD_CORE"), std::string::npos) << *r_x;
  EXPECT_NE(r_x->find("ENTER_CORRUPT"), std::string::npos) << *r_x;

  const auto r_pwr = server.HandleLine(
      R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"power_summary","arguments":{"session_id":"sess-1"}}})");
  ASSERT_TRUE(r_pwr.has_value());
  EXPECT_NE(r_pwr->find("svpp.power/1"), std::string::npos) << *r_pwr;
  EXPECT_NE(r_pwr->find("PD_CORE"), std::string::npos) << *r_pwr;
  EXPECT_NE(r_pwr->find("PST_SOC"), std::string::npos) << *r_pwr;
  EXPECT_NE(r_pwr->find("LINT_ISO_MISSING"), std::string::npos) << *r_pwr;
}

}  // namespace
