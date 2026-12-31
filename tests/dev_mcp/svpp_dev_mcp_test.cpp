/// @file svpp_dev_mcp_test.cpp
/// @brief End-to-end GoogleTest suite for the opt-in `sv++ development-mcp` server
///        (`libs/svpp_dev_mcp`) covering JSON-RPC protocol, progressive disclosure,
///        bounded pagination, Rungs 0/1/2/3/5/6, CLI subcommand, and v1 MCP isolation.

#include <gtest/gtest.h>
#include <yyjson.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "svpp/dev_mcp/server.hpp"

namespace {

using svpp::dev_mcp::DevMcpOptions;
using svpp::dev_mcp::DevMcpServer;

struct JsonDoc {
  yyjson_doc* doc = nullptr;
  explicit JsonDoc(std::string_view text) { doc = yyjson_read(text.data(), text.size(), 0); }
  ~JsonDoc() {
    if (doc != nullptr) {
      yyjson_doc_free(doc);
    }
  }
  JsonDoc(const JsonDoc&) = delete;
  JsonDoc& operator=(const JsonDoc&) = delete;
  [[nodiscard]] yyjson_val* Root() const noexcept {
    return doc != nullptr ? yyjson_doc_get_root(doc) : nullptr;
  }
};

std::string GetStr(yyjson_val* obj, const char* key) {
  if (obj == nullptr) {
    return {};
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v == nullptr || !yyjson_is_str(v)) {
    return {};
  }
  return std::string(yyjson_get_str(v), yyjson_get_len(v));
}

bool GetBool(yyjson_val* obj, const char* key, bool def = false) {
  if (obj == nullptr) {
    return def;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  return (v != nullptr && yyjson_is_bool(v)) ? yyjson_get_bool(v) : def;
}

uint64_t GetU64(yyjson_val* obj, const char* key, uint64_t def = 0) {
  if (obj == nullptr) {
    return def;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v == nullptr) {
    return def;
  }
  if (yyjson_is_uint(v)) {
    return yyjson_get_uint(v);
  }
  if (yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) {
    return static_cast<uint64_t>(yyjson_get_sint(v));
  }
  return def;
}

struct CmdResult {
  int exit_code = -1;
  std::string output;
};

CmdResult RunShellCmd(const std::string& cmd) {
  CmdResult res;
  FILE* pipe = popen(cmd.c_str(), "r");
  if (pipe == nullptr) {
    return res;
  }
  char buf[1024];
  while (fgets(buf, sizeof(buf), pipe) != nullptr) {
    res.output += buf;
  }
  const int raw = pclose(pipe);
#ifndef _WIN32
  res.exit_code = WIFEXITED(raw) ? WEXITSTATUS(raw) : raw;
#else
  res.exit_code = raw;
#endif
  return res;
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  const auto nonce = static_cast<uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  const auto dir = std::filesystem::temp_directory_path() /
                   ("svpp_dev_mcp_" + std::string(tag) + "_" + std::to_string(nonce));
  std::filesystem::create_directories(dir);
  return dir;
}

TEST(DevMcpTest, JsonRpcProtocolProgressiveDisclosureAndBudget) {
  DevMcpServer server;

  // 1. JSON-RPC initialize + notification + tools/list via stdio stream.
  std::istringstream in(
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05"}})"
      "\n"
      R"({"jsonrpc":"2.0","method":"notifications/initialized","params":{}})"
      "\n"
      R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})"
      "\n"
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"svdev_discover_tools","arguments":{"rung":"0"}}})"
      "\n");
  std::ostringstream out;
  ASSERT_EQ(server.RunStdio(in, out), 0);

  std::vector<std::string> lines;
  std::istringstream out_in(out.str());
  std::string line;
  while (std::getline(out_in, line)) {
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  // Notification emits no response -> exactly 3 responses.
  ASSERT_EQ(lines.size(), 3u);

  {
    JsonDoc d(lines[0]);
    ASSERT_NE(d.Root(), nullptr);
    yyjson_val* res = yyjson_obj_get(d.Root(), "result");
    ASSERT_NE(res, nullptr);
    yyjson_val* info = yyjson_obj_get(res, "serverInfo");
    EXPECT_EQ(GetStr(info, "name"), "svpp-development-mcp");
  }
  {
    JsonDoc d(lines[1]);
    ASSERT_NE(d.Root(), nullptr);
    yyjson_val* tools = yyjson_obj_get(yyjson_obj_get(d.Root(), "result"), "tools");
    ASSERT_TRUE(yyjson_is_arr(tools));
    EXPECT_EQ(yyjson_arr_size(tools), 16u);
  }
  {
    JsonDoc d(lines[2]);
    ASSERT_NE(d.Root(), nullptr);
    yyjson_val* content = yyjson_obj_get(yyjson_obj_get(d.Root(), "result"), "content");
    ASSERT_TRUE(yyjson_is_arr(content));
    const std::string payload = GetStr(yyjson_arr_get_first(content), "text");
    JsonDoc pd(payload);
    ASSERT_NE(pd.Root(), nullptr);
    EXPECT_EQ(GetStr(pd.Root(), "rung"), "0");
    EXPECT_EQ(GetU64(pd.Root(), "total_count"), 4u);
  }

  // 2. Per-rung and all discovery.
  for (std::string_view r : {"0", "1", "2", "3", "5", "6", "all"}) {
    auto cat = server.CallTool("svdev_discover_tools",
                               std::string("{\"rung\":\"") + std::string(r) + "\"}");
    ASSERT_TRUE(cat.has_value()) << cat.error().Format();
    JsonDoc cd(*cat);
    ASSERT_NE(cd.Root(), nullptr);
    EXPECT_GT(GetU64(cd.Root(), "total_count"), 0u);
  }

  // 3. Malformed JSON & missing args return clean errors.
  EXPECT_FALSE(server.CallTool("svdev_open", "{bad json").has_value());
  EXPECT_FALSE(server.CallTool("svdev_unknown_tool", "{}").has_value());

  // 4. Strict budget_bytes enforcement & cursor pagination on svdev_ir_inspect.
  std::string many_sigs = "module top;\n";
  for (int i = 0; i < 40; ++i) {
    many_sigs += "  logic [7:0] sig_" + std::to_string(i) + ";\n";
  }
  many_sigs += "endmodule\n";
  auto open_r = server.CallTool("svdev_open",
                                "{\"source\":" + [&]() {
                                  yyjson_mut_doc* md = yyjson_mut_doc_new(nullptr);
                                  yyjson_mut_val* s = yyjson_mut_strncpy(md, many_sigs.data(),
                                                                         many_sigs.size());
                                  yyjson_mut_doc_set_root(md, s);
                                  size_t n = 0;
                                  char* p = yyjson_mut_write(md, 0, &n);
                                  std::string r(p, n);
                                  std::free(p);
                                  yyjson_mut_doc_free(md);
                                  return r;
                                }() + "}");
  ASSERT_TRUE(open_r.has_value()) << open_r.error().Format();

  auto page1 = server.CallTool("svdev_ir_inspect",
                               R"({"section":"signals","cursor":0,"limit":40,"budget_bytes":512})");
  ASSERT_TRUE(page1.has_value()) << page1.error().Format();
  EXPECT_LE(page1->size(), 512u);
  JsonDoc p1d(*page1);
  ASSERT_NE(p1d.Root(), nullptr);
  EXPECT_TRUE(GetBool(p1d.Root(), "truncated"));
  const uint64_t next_c = GetU64(p1d.Root(), "next_cursor");
  EXPECT_GT(next_c, 0u);
  EXPECT_LT(next_c, 40u);

  auto page2 = server.CallTool(
      "svdev_ir_inspect",
      "{\"section\":\"signals\",\"cursor\":" + std::to_string(next_c) +
          ",\"limit\":40,\"budget_bytes\":512}");
  ASSERT_TRUE(page2.has_value()) << page2.error().Format();
  EXPECT_LE(page2->size(), 512u);
  JsonDoc p2d(*page2);
  EXPECT_EQ(GetU64(p2d.Root(), "cursor"), next_c);
  EXPECT_GT(GetU64(p2d.Root(), "returned_count"), 0u);
}

TEST(DevMcpTest, Rung0StaleReloadDiagClusteringAndFatalStack) {
  DevMcpServer server;
  const auto tmp_dir = MakeTempDir("rung0");
  const auto sv_file = tmp_dir / "dut.sv";
  {
    std::ofstream ofs(sv_file);
    ofs << "module top; initial begin $display(\"VER1\"); $finish; end endmodule\n";
  }

  auto open_r = server.CallTool("svdev_open",
                                "{\"files\":[\"" + sv_file.string() + "\"]}");
  ASSERT_TRUE(open_r.has_value()) << open_r.error().Format();

  auto run1 = server.CallTool("svdev_run_triage", "{}");
  ASSERT_TRUE(run1.has_value()) << run1.error().Format();
  {
    JsonDoc d(*run1);
    EXPECT_TRUE(GetBool(d.Root(), "ok"));
    EXPECT_NE(GetStr(d.Root(), "stdout_excerpt").find("VER1"), std::string::npos);
  }

  // Edit file on disk and verify automatic stale-file reload.
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  {
    std::ofstream ofs(sv_file);
    ofs << "module top; initial begin $display(\"VER2_RELOADED\"); $finish; end endmodule\n";
  }
  auto run2 = server.CallTool("svdev_run_triage", "{}");
  ASSERT_TRUE(run2.has_value()) << run2.error().Format();
  {
    JsonDoc d(*run2);
    EXPECT_TRUE(GetBool(d.Root(), "ok"));
    EXPECT_TRUE(GetBool(d.Root(), "reloaded"));
    EXPECT_GE(GetU64(d.Root(), "reload_count"), 1u);
    EXPECT_NE(GetStr(d.Root(), "stdout_excerpt").find("VER2_RELOADED"), std::string::npos);
  }

  // Diagnostic clustering on compile errors.
  auto bad_open = server.CallTool(
      "svdev_open",
      R"({"source":"module top; missing_sub u0(); missing_sub u1(); endmodule"})");
  ASSERT_TRUE(bad_open.has_value());
  auto chk = server.CallTool("svdev_compile_check", R"({"top_k":5})");
  ASSERT_TRUE(chk.has_value()) << chk.error().Format();
  {
    JsonDoc d(*chk);
    EXPECT_FALSE(GetBool(d.Root(), "ok"));
    EXPECT_EQ(GetStr(d.Root(), "stage_reached"), "elaborate");
    EXPECT_GE(GetU64(d.Root(), "error_count"), 1u);
    yyjson_val* clusters = yyjson_obj_get(d.Root(), "clusters");
    ASSERT_TRUE(yyjson_is_arr(clusters));
    EXPECT_GE(yyjson_arr_size(clusters), 1u);
  }

  // SV call stacktrace on $fatal in svdev_run_triage.
  const std::string fatal_src = R"SV(
module top;
  task automatic leaf_boom();
    $fatal(1, "fatal_leaf_hit");
  endtask
  task automatic mid_caller();
    leaf_boom();
  endtask
  initial begin
    mid_caller();
  end
endmodule
)SV";
  yyjson_mut_doc* fdoc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* froot = yyjson_mut_obj(fdoc);
  yyjson_mut_doc_set_root(fdoc, froot);
  yyjson_mut_obj_add_strncpy(fdoc, froot, "source", fatal_src.data(), fatal_src.size());
  size_t flen = 0;
  char* fraw = yyjson_mut_write(fdoc, 0, &flen);
  std::string fargs(fraw, flen);
  std::free(fraw);
  yyjson_mut_doc_free(fdoc);

  ASSERT_TRUE(server.CallTool("svdev_open", fargs).has_value());
  auto ftriage = server.CallTool("svdev_run_triage", "{}");
  ASSERT_TRUE(ftriage.has_value()) << ftriage.error().Format();
  {
    JsonDoc d(*ftriage);
    EXPECT_FALSE(GetBool(d.Root(), "ok"));
    EXPECT_EQ(GetU64(d.Root(), "fatal_count"), 1u);
    const std::string emsg = GetStr(d.Root(), "error_message");
    EXPECT_NE(emsg.find("SV call stack:"), std::string::npos) << emsg;
    EXPECT_NE(emsg.find("leaf_boom"), std::string::npos) << emsg;
  }

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
}

TEST(DevMcpTest, Rungs1And2FrontendIrMemoryAndIrCache) {
  DevMcpServer server;
  const std::string src = R"SV(
`define WIDTH 8
package my_pkg;
  typedef logic [`WIDTH-1:0] byte_t;
  class Box #(int N = 4);
    int val;
    function int get_n();
      return N;
    endfunction
  endclass
endpackage

module monitor_m(input logic clk, input logic [7:0] d);
  p_nz: assert property (@(posedge clk) d == d);
endmodule

module child #(parameter int W = `WIDTH) (input logic clk, input logic [W-1:0] din, output logic [W-1:0] dout);
  always_ff @(posedge clk) dout <= din;
endmodule

module top;
  import my_pkg::*;
  logic clk = 0;
  byte_t a = 8'h12;
  byte_t b;
  logic [7:0] mem [0:3];
  child #(.W(`WIDTH)) u_child(.clk(clk), .din(a), .dout(b));
  bind child monitor_m u_mon(.clk(clk), .d(din));
  Box #(8) bx;
  initial begin
    bx = new();
    mem[0] = 8'hAA;
    #5 clk = 1;
    #5 $finish;
  end
endmodule
)SV";

  yyjson_mut_doc* odoc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* oroot = yyjson_mut_obj(odoc);
  yyjson_mut_doc_set_root(odoc, oroot);
  yyjson_mut_obj_add_strncpy(odoc, oroot, "source", src.data(), src.size());
  size_t olen = 0;
  char* oraw = yyjson_mut_write(odoc, 0, &olen);
  std::string oargs(oraw, olen);
  std::free(oraw);
  yyjson_mut_doc_free(odoc);

  ASSERT_TRUE(server.CallTool("svdev_open", oargs).has_value());

  // Rung 1: svdev_pp_expand
  auto pp = server.CallTool("svdev_pp_expand", R"({"limit":100})");
  ASSERT_TRUE(pp.has_value()) << pp.error().Format();
  {
    JsonDoc d(*pp);
    EXPECT_TRUE(GetBool(d.Root(), "ok"));
    EXPECT_GE(GetU64(d.Root(), "macro_count"), 1u);
    EXPECT_NE(GetStr(d.Root(), "expanded_text").find("8"), std::string::npos);
  }

  // Rung 1: svdev_ast_query
  auto ast = server.CallTool("svdev_ast_query", R"({"kind":"all","name_glob":"*"})");
  ASSERT_TRUE(ast.has_value()) << ast.error().Format();
  {
    JsonDoc d(*ast);
    EXPECT_FALSE(GetBool(d.Root(), "had_parse_errors"));
    EXPECT_GE(GetU64(d.Root(), "module_count"), 3u);
    EXPECT_EQ(GetU64(d.Root(), "package_count"), 1u);
    EXPECT_GT(GetU64(d.Root(), "total_count"), 4u);
  }

  // Rung 1: svdev_elab_inspect
  auto elab = server.CallTool("svdev_elab_inspect", R"({"scope_glob":"top*"})");
  ASSERT_TRUE(elab.has_value()) << elab.error().Format();
  {
    JsonDoc d(*elab);
    EXPECT_GE(GetU64(d.Root(), "total_instances"), 2u);
    yyjson_val* cs = yyjson_obj_get(d.Root(), "class_specializations");
    ASSERT_TRUE(yyjson_is_arr(cs));
    EXPECT_GE(yyjson_arr_size(cs), 1u);
  }

  // Rung 2: svdev_ir_inspect across sections
  for (std::string_view sec : {"scopes", "signals", "arrays", "processes", "classes", "assertions"}) {
    auto ir_r = server.CallTool(
        "svdev_ir_inspect", std::string("{\"section\":\"") + std::string(sec) + "\"}");
    ASSERT_TRUE(ir_r.has_value()) << sec << ": " << ir_r.error().Format();
    JsonDoc d(*ir_r);
    EXPECT_EQ(GetStr(d.Root(), "section"), sec);
    EXPECT_GE(GetU64(d.Root(), "total_count"), 1u) << sec;
  }

  // Rung 2: svdev_ir_memory
  auto mem_r = server.CallTool("svdev_ir_memory", "{}");
  ASSERT_TRUE(mem_r.has_value()) << mem_r.error().Format();
  {
    JsonDoc d(*mem_r);
    const uint64_t sum = GetU64(d.Root(), "signals_bytes") + GetU64(d.Root(), "arrays_bytes") +
                         GetU64(d.Root(), "scopes_bytes") + GetU64(d.Root(), "processes_bytes") +
                         GetU64(d.Root(), "process_templates_bytes") +
                         GetU64(d.Root(), "expr_nodes_bytes") +
                         GetU64(d.Root(), "stmt_nodes_bytes") +
                         GetU64(d.Root(), "subprograms_bytes") +
                         GetU64(d.Root(), "struct_fields_bytes") +
                         GetU64(d.Root(), "paths_bytes") + GetU64(d.Root(), "other_bytes");
    EXPECT_GT(sum, 0u);
    EXPECT_EQ(GetU64(d.Root(), "total_bytes"), sum);
  }

  // Rung 2: svdev_ircache_inspect (session round-trip)
  auto cache_r = server.CallTool("svdev_ircache_inspect", "{}");
  ASSERT_TRUE(cache_r.has_value()) << cache_r.error().Format();
  {
    JsonDoc d(*cache_r);
    EXPECT_TRUE(GetBool(d.Root(), "magic_valid"));
    EXPECT_TRUE(GetBool(d.Root(), "schema_match"));
    EXPECT_TRUE(GetBool(d.Root(), "layout_match"));
    EXPECT_TRUE(GetBool(d.Root(), "valid"));
    EXPECT_GT(GetU64(d.Root(), "payload_bytes"), 0u);
  }
}

TEST(DevMcpTest, Rungs3And5SimControlConnectivityProfileAndDiff) {
  DevMcpServer server;
  const std::string src = R"SV(
module top;
  logic clk = 0;
  logic [7:0] cnt = 8'd0;
  wire [7:0] cnt_plus_one;
  assign cnt_plus_one = cnt + 8'd1;
  always #5 clk = ~clk;
  always_ff @(posedge clk) cnt <= cnt + 8'd1;
  p_chk: assert property (@(posedge clk) cnt < 8'd100);
  initial begin
    #100 $display("cnt=%0d", cnt);
    $finish;
  end
endmodule
)SV";

  yyjson_mut_doc* odoc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* oroot = yyjson_mut_obj(odoc);
  yyjson_mut_doc_set_root(odoc, oroot);
  yyjson_mut_obj_add_strncpy(odoc, oroot, "source", src.data(), src.size());
  size_t olen = 0;
  char* oraw = yyjson_mut_write(odoc, 0, &olen);
  std::string oargs(oraw, olen);
  std::free(oraw);
  yyjson_mut_doc_free(odoc);

  ASSERT_TRUE(server.CallTool("svdev_open", oargs).has_value());

  // Rung 3: svdev_sim_control (run_until -> snapshot -> run_until -> restore -> read_signal)
  ASSERT_TRUE(server.CallTool("svdev_sim_control", R"({"action":"run_until","time":20})").has_value());
  auto rd1 = server.CallTool("svdev_sim_control", R"({"action":"read_signal","signal_path":"top.cnt"})");
  ASSERT_TRUE(rd1.has_value()) << rd1.error().Format();
  const std::string val_at_20 = GetStr(JsonDoc(*rd1).Root(), "value");

  ASSERT_TRUE(server.CallTool("svdev_sim_control", R"({"action":"snapshot","name":"t20"})").has_value());
  ASSERT_TRUE(server.CallTool("svdev_sim_control", R"({"action":"run_until","time":60})").has_value());
  auto rd2 = server.CallTool("svdev_sim_control", R"({"action":"read_signal","signal_path":"top.cnt"})");
  ASSERT_TRUE(rd2.has_value());
  const std::string val_at_60 = GetStr(JsonDoc(*rd2).Root(), "value");
  EXPECT_NE(val_at_20, val_at_60);

  ASSERT_TRUE(server.CallTool("svdev_sim_control", R"({"action":"restore","name":"t20"})").has_value());
  auto rd3 = server.CallTool("svdev_sim_control", R"({"action":"read_signal","signal_path":"top.cnt"})");
  ASSERT_TRUE(rd3.has_value());
  EXPECT_EQ(GetStr(JsonDoc(*rd3).Root(), "value"), val_at_20);

  auto st = server.CallTool("svdev_sim_control", R"({"action":"status"})");
  ASSERT_TRUE(st.has_value());
  EXPECT_EQ(GetU64(JsonDoc(*st).Root(), "sim_time"), 20u);

  // Rung 3: svdev_signal_connectivity
  auto conn = server.CallTool("svdev_signal_connectivity", R"({"signal_path":"top.cnt"})");
  ASSERT_TRUE(conn.has_value()) << conn.error().Format();
  {
    JsonDoc d(*conn);
    EXPECT_EQ(GetU64(d.Root(), "width"), 8u);
    EXPECT_TRUE(GetBool(d.Root(), "four_state"));
    EXPECT_TRUE(GetBool(d.Root(), "has_explicit_init"));
    EXPECT_GE(yyjson_arr_size(yyjson_obj_get(d.Root(), "continuous_assigns")), 1u);
    EXPECT_GE(yyjson_arr_size(yyjson_obj_get(d.Root(), "assertions")), 1u);
  }

  // Rung 3: svdev_profile_report
  auto prof = server.CallTool("svdev_profile_report", R"({"max_time":100})");
  ASSERT_TRUE(prof.has_value()) << prof.error().Format();
  {
    JsonDoc d(*prof);
    EXPECT_TRUE(GetBool(d.Root(), "ok"));
    yyjson_val* ps = yyjson_obj_get(d.Root(), "phase_stats");
    ASSERT_NE(ps, nullptr);
    EXPECT_TRUE(GetBool(ps, "enabled"));
    yyjson_val* prep = yyjson_obj_get(d.Root(), "preponed_sync");
    ASSERT_NE(prep, nullptr);
    EXPECT_TRUE(GetBool(prep, "needs_preponed_signals"));
  }

  // Rung 5: svdev_diff_backends (scalar_vs_parallel & source_vs_ircache)
  auto diff1 = server.CallTool("svdev_diff_backends",
                               R"({"mode":"scalar_vs_parallel","threads":4,"max_time":100})");
  ASSERT_TRUE(diff1.has_value()) << diff1.error().Format();
  {
    JsonDoc d(*diff1);
    EXPECT_TRUE(GetBool(d.Root(), "match"));
    EXPECT_EQ(GetU64(d.Root(), "diverging_count"), 0u);
    EXPECT_TRUE(GetBool(d.Root(), "stdout_match"));
  }

  auto diff2 = server.CallTool("svdev_diff_backends",
                               R"({"mode":"source_vs_ircache","max_time":100})");
  ASSERT_TRUE(diff2.has_value()) << diff2.error().Format();
  {
    JsonDoc d(*diff2);
    EXPECT_TRUE(GetBool(d.Root(), "match"));
    EXPECT_EQ(GetU64(d.Root(), "diverging_count"), 0u);
    EXPECT_TRUE(GetBool(d.Root(), "stdout_match"));
  }
}

TEST(DevMcpTest, Rung6PersesAstReducerAndAnonymizerLeakGate) {
  DevMcpServer server;

  // 1. ~60-line multi-module SV file with dead modules, unused signals/statements, and 1 real assert failure.
  const std::string bloated_sv = R"SV(
// Extra commentary block to be pruned during reduction
module unused_helper_a(input logic x, output logic y);
  logic [7:0] tmp_a0;
  logic [7:0] tmp_a1;
  logic [7:0] tmp_a2;
  assign y = x;
  always_comb begin
    tmp_a0 = 8'h11;
    tmp_a1 = tmp_a0 + 8'h01;
    tmp_a2 = tmp_a1 + 8'h02;
  end
endmodule

module unused_helper_b(input logic [3:0] in_b, output logic [3:0] out_b);
  logic [3:0] reg_b0;
  logic [3:0] reg_b1;
  assign out_b = in_b ^ 4'hF;
  initial begin
    reg_b0 = 4'd1;
    reg_b1 = 4'd2;
  end
endmodule

module unused_helper_c;
  int c0;
  int c1;
  int c2;
  initial begin
    c0 = 10;
    c1 = 20;
    c2 = c0 + c1;
  end
endmodule

module top;
  logic [7:0] dead_sig_0;
  logic [7:0] dead_sig_1;
  logic [7:0] dead_sig_2;
  logic [7:0] dead_sig_3;
  logic [7:0] dead_sig_4;
  logic [7:0] dead_sig_5;
  wire [7:0] dead_wire;
  assign dead_wire = dead_sig_0 + dead_sig_1;
  int trigger_val;
  int noise_0;
  int noise_1;
  int noise_2;
  int noise_3;
  initial begin
    dead_sig_0 = 8'h01;
    dead_sig_1 = 8'h02;
    dead_sig_2 = 8'h03;
    dead_sig_3 = 8'h04;
    dead_sig_4 = 8'h05;
    dead_sig_5 = 8'h06;
    noise_0 = 100;
    noise_1 = 200;
    noise_2 = noise_0 + noise_1;
    noise_3 = noise_2 * 2;
    trigger_val = 7;
    assert (trigger_val == 0) else $error("target_assert_fail");
    $finish;
  end
endmodule
)SV";

  yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
  yyjson_mut_doc_set_root(rdoc, rroot);
  yyjson_mut_obj_add_strncpy(rdoc, rroot, "source", bloated_sv.data(), bloated_sv.size());
  yyjson_mut_val* pred = yyjson_mut_obj(rdoc);
  yyjson_mut_obj_add_str(rdoc, pred, "kind", "assert_fail");
  yyjson_mut_obj_add_val(rdoc, rroot, "predicate", pred);
  yyjson_mut_obj_add_uint(rdoc, rroot, "max_iterations", 120u);
  size_t rlen = 0;
  char* rraw = yyjson_mut_write(rdoc, 0, &rlen);
  std::string rargs(rraw, rlen);
  std::free(rraw);
  yyjson_mut_doc_free(rdoc);

  auto red = server.CallTool("svdev_reduce_repro", rargs);
  ASSERT_TRUE(red.has_value()) << red.error().Format();
  {
    JsonDoc d(*red);
    EXPECT_TRUE(GetBool(d.Root(), "predicate_verified"));
    const uint64_t orig_lines = GetU64(d.Root(), "original_lines");
    const uint64_t red_lines = GetU64(d.Root(), "reduced_lines");
    EXPECT_GE(orig_lines, 55u);
    EXPECT_LT(red_lines, 25u) << "reduced_source:\n" << GetStr(d.Root(), "reduced_source");
  }

  // 2. Anonymizer + Leak Gate + GTest emission.
  const std::string secret_sv = R"SV(
// Confidential file: /Users/alice/secret/path/chip_ctrl.sv
/* Author: alice@secret-corp.com */
module secret_chip_ctrl;
  logic [7:0] priv_dma_engine;
  initial begin
    priv_dma_engine = 8'h5A;
    $display("path=/Users/alice/secret/path val=%0h", priv_dma_engine);
    $finish;
  end
endmodule
)SV";

  yyjson_mut_doc* adoc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* aroot = yyjson_mut_obj(adoc);
  yyjson_mut_doc_set_root(adoc, aroot);
  yyjson_mut_obj_add_strncpy(adoc, aroot, "source", secret_sv.data(), secret_sv.size());
  yyjson_mut_val* deny = yyjson_mut_arr(adoc);
  yyjson_mut_arr_add_str(adoc, deny, "secret_chip");
  yyjson_mut_arr_add_str(adoc, deny, "priv_dma");
  yyjson_mut_obj_add_val(adoc, aroot, "denylist", deny);
  yyjson_mut_obj_add_bool(adoc, aroot, "emit_gtest", true);
  yyjson_mut_obj_add_str(adoc, aroot, "test_name", "AnonChipCase");
  size_t alen = 0;
  char* araw = yyjson_mut_write(adoc, 0, &alen);
  std::string aargs(araw, alen);
  std::free(araw);
  yyjson_mut_doc_free(adoc);

  auto anon = server.CallTool("svdev_anonymize_sv", aargs);
  ASSERT_TRUE(anon.has_value()) << anon.error().Format();
  {
    JsonDoc d(*anon);
    EXPECT_TRUE(GetBool(d.Root(), "leak_gate_passed"));
    EXPECT_TRUE(GetBool(d.Root(), "parses_cleanly"));
    EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(d.Root(), "leaks")), 0u);
    const std::string out_sv = GetStr(d.Root(), "anonymized_source");
    EXPECT_EQ(out_sv.find("secret_chip"), std::string::npos);
    EXPECT_EQ(out_sv.find("priv_dma"), std::string::npos);
    EXPECT_EQ(out_sv.find("/Users/alice"), std::string::npos);
    EXPECT_GE(GetU64(d.Root(), "rename_map_count"), 2u);
    const std::string gtest = GetStr(d.Root(), "gtest_snippet");
    EXPECT_NE(gtest.find("TEST(DevMcpReproTest, AnonChipCase)"), std::string::npos);
  }
}

TEST(DevMcpTest, CliSubcommandAndV1McpIsolation) {
  const std::string bin = SVPP_CLI_BIN_PATH;

  // 1. sv++ development-mcp --list-tools
  const CmdResult list_r = RunShellCmd("\"" + bin + "\" development-mcp --list-tools");
  ASSERT_EQ(list_r.exit_code, 0) << list_r.output;
  {
    JsonDoc d(list_r.output);
    ASSERT_NE(d.Root(), nullptr) << list_r.output;
    yyjson_val* tools = yyjson_obj_get(d.Root(), "tools");
    ASSERT_TRUE(yyjson_is_arr(tools));
    EXPECT_EQ(yyjson_arr_size(tools), 16u);
  }

  // 2. sv++ development-mcp --call svdev_discover_tools '{"rung":"0"}'
  const CmdResult call_r =
      RunShellCmd("\"" + bin + "\" development-mcp --call svdev_discover_tools '{\"rung\":\"0\"}'");
  ASSERT_EQ(call_r.exit_code, 0) << call_r.output;
  {
    JsonDoc d(call_r.output);
    ASSERT_NE(d.Root(), nullptr) << call_r.output;
    EXPECT_EQ(GetStr(d.Root(), "rung"), "0");
    EXPECT_EQ(GetU64(d.Root(), "total_count"), 4u);
  }

  // 3. Frozen v1 `svpp mcp` stays completely isolated (34 tools, zero svdev_* tools).
  const std::string mcp_cmd =
      "printf '%s\\n%s\\n' "
      "'{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\"}}' "
      "'{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}' | \"" +
      bin + "\" mcp";
  const CmdResult mcp_r = RunShellCmd(mcp_cmd);
  ASSERT_EQ(mcp_r.exit_code, 0) << mcp_r.output;
  std::istringstream mis(mcp_r.output);
  std::string last_line;
  std::string cur;
  while (std::getline(mis, cur)) {
    if (!cur.empty()) {
      last_line = cur;
    }
  }
  JsonDoc md(last_line);
  ASSERT_NE(md.Root(), nullptr) << last_line;
  yyjson_val* v1_tools = yyjson_obj_get(yyjson_obj_get(md.Root(), "result"), "tools");
  ASSERT_TRUE(yyjson_is_arr(v1_tools));
  EXPECT_EQ(yyjson_arr_size(v1_tools), 34u);
  EXPECT_EQ(last_line.find("svdev_"), std::string::npos);
}

TEST(DevMcpTest, BoundedListKeysAndBudgetedErrorResponses) {
  DevMcpServer server;

  // 1. Verify exact dynamic array keys produced by BuildBoundedListJson across list tools.
  {
    auto cat = server.CallTool("svdev_discover_tools", R"({"rung":"0"})");
    ASSERT_TRUE(cat.has_value()) << cat.error().Format();
    JsonDoc d(*cat);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_TRUE(yyjson_is_arr(yyjson_obj_get(d.Root(), "tools")));
  }
  ASSERT_TRUE(
      server.CallTool("svdev_open", R"({"source":"module top; logic a; endmodule"})").has_value());
  {
    auto ir_r = server.CallTool("svdev_ir_inspect", R"({"section":"signals"})");
    ASSERT_TRUE(ir_r.has_value()) << ir_r.error().Format();
    JsonDoc d(*ir_r);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_TRUE(yyjson_is_arr(yyjson_obj_get(d.Root(), "items")));
  }
  {
    auto elab = server.CallTool("svdev_elab_inspect", R"({"scope_glob":"*"})");
    ASSERT_TRUE(elab.has_value()) << elab.error().Format();
    JsonDoc d(*elab);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_TRUE(yyjson_is_arr(yyjson_obj_get(d.Root(), "instances")));
  }

  // 2. Huge tool error payload strictly obeys budget_bytes (including multi-byte UTF-8).
  std::string huge_utf8_path;
  huge_utf8_path.reserve(4096u);
  for (int i = 0; i < 400; ++i) {
    huge_utf8_path += "top.\xE2\x82\xAC_sig_";
  }
  yyjson_mut_doc* req_doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* req_root = yyjson_mut_obj(req_doc);
  yyjson_mut_doc_set_root(req_doc, req_root);
  yyjson_mut_obj_add_str(req_doc, req_root, "jsonrpc", "2.0");
  yyjson_mut_obj_add_uint(req_doc, req_root, "id", 42u);
  yyjson_mut_obj_add_str(req_doc, req_root, "method", "tools/call");
  yyjson_mut_val* params = yyjson_mut_obj(req_doc);
  yyjson_mut_obj_add_str(req_doc, params, "name", "svdev_signal_connectivity");
  yyjson_mut_val* args = yyjson_mut_obj(req_doc);
  yyjson_mut_obj_add_strncpy(req_doc, args, "signal_path", huge_utf8_path.data(),
                             huge_utf8_path.size());
  yyjson_mut_obj_add_uint(req_doc, args, "budget_bytes", 512u);
  yyjson_mut_obj_add_val(req_doc, params, "arguments", args);
  yyjson_mut_obj_add_val(req_doc, req_root, "params", params);
  size_t req_len = 0;
  char* req_raw = yyjson_mut_write(req_doc, 0, &req_len);
  std::string req_str(req_raw, req_len);
  std::free(req_raw);
  yyjson_mut_doc_free(req_doc);

  const auto resp = server.HandleRequestJson(req_str);
  ASSERT_TRUE(resp.has_value());
  JsonDoc rd(*resp);
  ASSERT_NE(rd.Root(), nullptr);
  yyjson_val* res = yyjson_obj_get(rd.Root(), "result");
  ASSERT_NE(res, nullptr);
  EXPECT_TRUE(GetBool(res, "isError"));
  yyjson_val* content = yyjson_obj_get(res, "content");
  ASSERT_TRUE(yyjson_is_arr(content));
  const std::string err_payload = GetStr(yyjson_arr_get_first(content), "text");
  EXPECT_LE(err_payload.size(), 512u);
  JsonDoc ed(err_payload);
  ASSERT_NE(ed.Root(), nullptr) << "truncated error JSON must remain valid UTF-8 JSON";
  EXPECT_TRUE(GetBool(ed.Root(), "truncated"));
  EXPECT_EQ(GetU64(ed.Root(), "budget_bytes"), 512u);
}

TEST(DevMcpTest, StdioContentLengthFramingAndValidation) {
  DevMcpServer server;

  // 1. Valid Content-Length framing with extra header, lowercase header, LF-only separator,
  //    and `"arguments": null` treated as empty object.
  const std::string req1 =
      R"({"jsonrpc":"2.0","id":10,"method":"ping","params":{}})";
  const std::string req2 =
      R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"svdev_discover_tools","arguments":null}})";

  std::ostringstream framed_in;
  framed_in << "Content-Type: application/vscode-jsonrpc; charset=utf-8\r\n"
            << "Content-Length: " << req1.size() << "\r\n\r\n"
            << req1
            << "content-length: " << req2.size() << "\n\n"
            << req2;

  std::istringstream in(framed_in.str());
  std::ostringstream out;
  ASSERT_EQ(server.RunStdio(in, out), 0);

  const std::string raw_out = out.str();
  auto parse_framed = [](std::string_view s, size_t& pos) -> std::string {
    const std::string_view prefix = "Content-Length: ";
    if (s.substr(pos, prefix.size()) != prefix) {
      return {};
    }
    pos += prefix.size();
    const size_t sep = s.find("\r\n\r\n", pos);
    if (sep == std::string_view::npos) {
      return {};
    }
    const size_t len = static_cast<size_t>(std::stoull(std::string(s.substr(pos, sep - pos))));
    pos = sep + 4u;
    std::string body(s.substr(pos, len));
    pos += len;
    return body;
  };

  size_t pos = 0u;
  const std::string body1 = parse_framed(raw_out, pos);
  ASSERT_FALSE(body1.empty()) << raw_out;
  {
    JsonDoc d(body1);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_EQ(GetU64(d.Root(), "id"), 10u);
    EXPECT_NE(yyjson_obj_get(d.Root(), "result"), nullptr);
  }
  const std::string body2 = parse_framed(raw_out, pos);
  ASSERT_FALSE(body2.empty()) << raw_out;
  {
    JsonDoc d(body2);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_EQ(GetU64(d.Root(), "id"), 11u);
    yyjson_val* res = yyjson_obj_get(d.Root(), "result");
    ASSERT_NE(res, nullptr);
    EXPECT_FALSE(GetBool(res, "isError"));
  }
  EXPECT_EQ(pos, raw_out.size());

  // 2. Reject negative, non-numeric, and oversized Content-Length cleanly with JSON-RPC error.
  for (std::string_view bad_hdr :
       {"Content-Length: -1\r\n\r\n", "Content-Length: abc\r\n\r\n",
        "Content-Length: 999999999\r\n\r\n"}) {
    std::istringstream bin((std::string(bad_hdr)));
    std::ostringstream bout;
    ASSERT_EQ(server.RunStdio(bin, bout), 0);
    size_t bpos = 0u;
    const std::string ebody = parse_framed(bout.str(), bpos);
    ASSERT_FALSE(ebody.empty()) << "header=" << bad_hdr << " out=" << bout.str();
    JsonDoc ed(ebody);
    ASSERT_NE(ed.Root(), nullptr) << ebody;
    yyjson_val* err = yyjson_obj_get(ed.Root(), "error");
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(yyjson_get_sint(yyjson_obj_get(err, "code")), -32600);
  }
}

TEST(DevMcpTest, SessionAndSnapshotLimitsEnforced) {
  DevMcpServer server;

  // 1. Per-session snapshot cap (16 distinct snapshots allowed; overwrite allowed; 17th rejected).
  ASSERT_TRUE(
      server.CallTool("svdev_open", R"({"source":"module top; logic a = 0; endmodule"})")
          .has_value());
  for (int i = 0; i < 16; ++i) {
    auto snap = server.CallTool(
        "svdev_sim_control", "{\"action\":\"snapshot\",\"name\":\"s" + std::to_string(i) + "\"}");
    ASSERT_TRUE(snap.has_value()) << "snapshot " << i << ": " << snap.error().Format();
  }
  // Overwriting an existing snapshot name at cap succeeds without increasing count.
  auto overwrite = server.CallTool("svdev_sim_control", R"({"action":"snapshot","name":"s0"})");
  ASSERT_TRUE(overwrite.has_value()) << overwrite.error().Format();
  EXPECT_EQ(GetU64(JsonDoc(*overwrite).Root(), "snapshot_count"), 16u);

  // 17th distinct snapshot name is rejected with kResourceLimit.
  auto over_snap = server.CallTool("svdev_sim_control", R"({"action":"snapshot","name":"s16"})");
  ASSERT_FALSE(over_snap.has_value());
  EXPECT_EQ(over_snap.error().code, svpp::ErrorCode::kResourceLimit);

  // 2. Session cap (32 total sessions; 1 already open, 31 more succeed, 33rd rejected).
  std::string first_sid = "dev-1";
  for (int i = 1; i < 32; ++i) {
    auto op = server.CallTool("svdev_open", R"({"source":"module top; endmodule"})");
    ASSERT_TRUE(op.has_value()) << "session " << i << ": " << op.error().Format();
  }
  auto over_sess = server.CallTool("svdev_open", R"({"source":"module top; endmodule"})");
  ASSERT_FALSE(over_sess.has_value());
  EXPECT_EQ(over_sess.error().code, svpp::ErrorCode::kResourceLimit);

  // Replacing an existing session_id in place succeeds even when at the cap.
  auto replace_sess = server.CallTool(
      "svdev_open", "{\"session_id\":\"" + first_sid + "\",\"source\":\"module top; endmodule\"}");
  ASSERT_TRUE(replace_sess.has_value()) << replace_sess.error().Format();
  EXPECT_EQ(GetStr(JsonDoc(*replace_sess).Root(), "session_id"), first_sid);
}

TEST(DevMcpTest, NonRegularFileRejectedAndArrayIndexBoundsChecked) {
  DevMcpServer server;
  const auto tmp_dir = MakeTempDir("nonreg");

  // 1. Directory path rejected cleanly by ReadFileBytes (via svdev_open) and svdev_ircache_inspect.
  auto dir_open = server.CallTool("svdev_open", "{\"files\":[\"" + tmp_dir.string() + "\"]}");
  ASSERT_FALSE(dir_open.has_value());
  EXPECT_EQ(dir_open.error().code, svpp::ErrorCode::kIo);

  auto dir_cache =
      server.CallTool("svdev_ircache_inspect", "{\"path\":\"" + tmp_dir.string() + "\"}");
  ASSERT_FALSE(dir_cache.has_value());
  EXPECT_EQ(dir_cache.error().code, svpp::ErrorCode::kIo);

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);

  // 2. Array index 2^32 (4294967296) and -1 rejected out-of-bounds instead of wrapping to 0.
  const std::string arr_sv = R"SV(
module top;
  logic [7:0] mem [0:3];
  initial begin
    mem[0] = 8'hA5;
    mem[1] = 8'h5A;
    #1 $finish;
  end
endmodule
)SV";
  ASSERT_TRUE(server
                  .CallTool("svdev_open",
                            "{\"source\":" + [&]() {
                              yyjson_mut_doc* md = yyjson_mut_doc_new(nullptr);
                              yyjson_mut_val* s =
                                  yyjson_mut_strncpy(md, arr_sv.data(), arr_sv.size());
                              yyjson_mut_doc_set_root(md, s);
                              size_t n = 0;
                              char* p = yyjson_mut_write(md, 0, &n);
                              std::string r(p, n);
                              std::free(p);
                              yyjson_mut_doc_free(md);
                              return r;
                            }() + "}")
                  .has_value());
  ASSERT_TRUE(server.CallTool("svdev_sim_control", R"({"action":"run"})").has_value());

  auto ok_idx = server.CallTool(
      "svdev_sim_control",
      R"({"action":"read_signal","signal_path":"top.mem","index":0})");
  ASSERT_TRUE(ok_idx.has_value()) << ok_idx.error().Format();

  auto wrap_idx = server.CallTool(
      "svdev_sim_control",
      R"({"action":"read_signal","signal_path":"top.mem","index":4294967296})");
  ASSERT_FALSE(wrap_idx.has_value());
  EXPECT_EQ(wrap_idx.error().code, svpp::ErrorCode::kInvalidOption);

  auto neg_idx = server.CallTool(
      "svdev_sim_control",
      R"({"action":"read_signal","signal_path":"top.mem","index":-1})");
  ASSERT_FALSE(neg_idx.has_value());
  EXPECT_EQ(neg_idx.error().code, svpp::ErrorCode::kInvalidOption);
}

TEST(DevMcpTest, DiffBackendsValidatesModeAndThreadsBeforeRun) {
  DevMcpServer server;
  // Open intentionally invalid SV source so if diff attempted compile/run first, it would return
  // kCompile instead of kInvalidOption.
  ASSERT_TRUE(
      server.CallTool("svdev_open", R"({"source":"module top; missing_mod u0(); endmodule"})")
          .has_value());

  auto bad_mode = server.CallTool("svdev_diff_backends", R"({"mode":"bogus_mode"})");
  ASSERT_FALSE(bad_mode.has_value());
  EXPECT_EQ(bad_mode.error().code, svpp::ErrorCode::kInvalidOption);

  auto zero_threads =
      server.CallTool("svdev_diff_backends", R"({"mode":"scalar_vs_parallel","threads":0})");
  ASSERT_FALSE(zero_threads.has_value());
  EXPECT_EQ(zero_threads.error().code, svpp::ErrorCode::kInvalidOption);

  auto huge_threads =
      server.CallTool("svdev_diff_backends", R"({"mode":"scalar_vs_parallel","threads":999})");
  ASSERT_FALSE(huge_threads.has_value());
  EXPECT_EQ(huge_threads.error().code, svpp::ErrorCode::kInvalidOption);
}

TEST(DevMcpTest, AutoSessionIdAvoidsExplicitCollisionAndSanitizesTempPaths) {
  DevMcpServer server;
  // Opening an explicit "dev-1" must not be overwritten when a later call omits session_id.
  auto s1 = server.CallTool(
      "svdev_open",
      R"({"session_id":"dev-1","source":"module m1; initial $display(\"m1\"); endmodule"})");
  ASSERT_TRUE(s1.has_value()) << s1.error().Format();
  auto s2 = server.CallTool(
      "svdev_open", R"({"source":"module m2; initial $display(\"m2\"); endmodule"})");
  ASSERT_TRUE(s2.has_value()) << s2.error().Format();
  {
    JsonDoc d2(*s2);
    ASSERT_NE(d2.Root(), nullptr);
    EXPECT_NE(GetStr(d2.Root(), "session_id"), "dev-1");
    EXPECT_EQ(GetStr(d2.Root(), "session_id"), "dev-2");
  }

  // Session IDs containing path separators must hash cleanly for temp .ircache inspection/diff.
  auto s3 = server.CallTool(
      "svdev_open",
      R"({"session_id":"org/sub:case","source":"module top; int x; initial begin x = 5; $display(\"ok=%0d\", x); end endmodule"})");
  ASSERT_TRUE(s3.has_value()) << s3.error().Format();
  auto insp = server.CallTool("svdev_ircache_inspect", R"({"session_id":"org/sub:case"})");
  ASSERT_TRUE(insp.has_value()) << insp.error().Format();
  auto diff = server.CallTool(
      "svdev_diff_backends",
      R"({"session_id":"org/sub:case","mode":"source_vs_ircache"})");
  ASSERT_TRUE(diff.has_value()) << diff.error().Format();
  JsonDoc dd(*diff);
  ASSERT_NE(dd.Root(), nullptr);
  EXPECT_TRUE(GetBool(dd.Root(), "match")) << *diff;
}

}  // namespace
