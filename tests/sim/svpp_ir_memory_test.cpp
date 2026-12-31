/// @file svpp_ir_memory_test.cpp
/// @brief Tests for `SimDesign::ComputeIrMemoryStats()`, `StructFieldInfo` interning across
///        lowering and `.ircache` v7 round-trips, exact-capacity `JoinHierPath`, and CLI
///        `SVPP_IR_MEM_STATS=1` stderr telemetry isolation.

#include <gtest/gtest.h>
#include <yyjson.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "svpp/frontend/ip_protect.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

#ifndef SVPP_CLI_BIN_PATH
#define SVPP_CLI_BIN_PATH "svpp"
#endif

uint64_t SumBuckets(const svpp::ir::IrMemoryStats& m) noexcept {
  return m.signals_bytes + m.arrays_bytes + m.scopes_bytes + m.processes_bytes +
         m.process_templates_bytes + m.expr_nodes_bytes + m.stmt_nodes_bytes + m.subprograms_bytes +
         m.struct_fields_bytes + m.paths_bytes + m.other_bytes;
}

std::string MakePackedStructArraySv(uint32_t num_instances) {
  std::ostringstream oss;
  oss << "typedef struct packed {\n"
      << "  logic [15:0] tag;\n"
      << "  logic [31:0] addr;\n"
      << "  logic [31:0] data;\n"
      << "  logic [3:0]  strobe;\n"
      << "  logic        valid;\n"
      << "  logic        err;\n"
      << "} bus_pkt_t;\n\n"
      << "module leaf_node #(parameter int ID = 0) (\n"
      << "  input  logic     clk,\n"
      << "  input  bus_pkt_t in_pkt,\n"
      << "  output bus_pkt_t out_pkt\n"
      << ");\n"
      << "  bus_pkt_t stage_pkt;\n"
      << "  logic [7:0] mem_bank [0:3];\n"
      << "  always_ff @(posedge clk) begin\n"
      << "    stage_pkt <= in_pkt;\n"
      << "    out_pkt <= '{tag: stage_pkt.tag + 16'(ID), addr: stage_pkt.addr,\n"
      << "                 data: stage_pkt.data ^ 32'hA5A5_0001, strobe: stage_pkt.strobe,\n"
      << "                 valid: stage_pkt.valid, err: stage_pkt.err};\n"
      << "    mem_bank[0] <= stage_pkt.data[7:0];\n"
      << "  end\n"
      << "endmodule\n\n"
      << "module top;\n"
      << "  logic clk = 1'b0;\n"
      << "  bus_pkt_t src_pkt;\n"
      << "  bus_pkt_t dst_pkt [0:" << (num_instances - 1u) << "];\n"
      << "  genvar g;\n"
      << "  generate\n"
      << "    for (g = 0; g < " << num_instances << "; g = g + 1) begin : u_lane\n"
      << "      bus_pkt_t lane_out;\n"
      << "      leaf_node #(.ID(g)) u_leaf (.clk(clk), .in_pkt(src_pkt), .out_pkt(lane_out));\n"
      << "      assign dst_pkt[g] = lane_out;\n"
      << "    end\n"
      << "  endgenerate\n"
      << "  initial begin\n"
      << "    src_pkt = '{tag: 16'h0010, addr: 32'h1000, data: 32'h0000_0055,\n"
      << "                strobe: 4'hF, valid: 1'b1, err: 1'b0};\n"
      << "    #5 clk = 1'b1; #5 clk = 1'b0;\n"
      << "    #5 clk = 1'b1; #5 clk = 1'b0;\n"
      << "    $finish;\n"
      << "  end\n"
      << "endmodule\n";
  return oss.str();
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  static std::atomic<uint64_t> seq{0u};
  std::error_code ec;
  const auto base = std::filesystem::temp_directory_path(ec);
  const auto stamp =
      static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  const std::filesystem::path dir =
      base / ("svpp_ir_mem_" + std::string(tag) + "_" + std::to_string(stamp) + "_" +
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
  ASSERT_TRUE(ofs.good());
}

#ifndef _WIN32
struct CmdOutput {
  int exit_code = -1;
  std::string stdout_text;
  std::string stderr_text;
};

CmdOutput RunExecutable(const std::filesystem::path& exe, const std::vector<std::string>& args,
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
  }
  return res;
}
#endif

TEST(SvppIrMemoryTest, BucketSumInvariantAndNonEmptyArenas) {
  const std::string src = R"(
    typedef struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } pair_t;

    module top;
      logic clk = 1'b0;
      pair_t a, b;
      logic [15:0] mem [0:7];

      function automatic logic [15:0] mix_pair(input pair_t p);
        return {p.lo, p.hi};
      endfunction

      always_ff @(posedge clk) begin
        b <= mix_pair(a);
        mem[0] <= b;
      end

      assert property (@(posedge clk) (a.hi == a.hi));

      initial begin
        a = '{hi: 8'h12, lo: 8'h34};
        #5 clk = 1'b1; #5 clk = 1'b0;
        $finish;
      end
    endmodule
  )";

  auto res = svpp::frontend::CompileString("bucket_sum.sv", src);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const svpp::ir::SimDesign& design = *res;
  const svpp::ir::IrMemoryStats m = design.ComputeIrMemoryStats();

  EXPECT_EQ(m.total_bytes, SumBuckets(m));
  EXPECT_GT(m.signals_bytes, 0u);
  EXPECT_GT(m.arrays_bytes, 0u);
  EXPECT_GT(m.scopes_bytes, 0u);
  EXPECT_GT(m.processes_bytes, 0u);
  EXPECT_GT(m.expr_nodes_bytes, 0u);
  EXPECT_GT(m.stmt_nodes_bytes, 0u);
  EXPECT_GT(m.subprograms_bytes, 0u);
  EXPECT_GT(m.struct_fields_bytes, 0u);
  EXPECT_GT(m.paths_bytes, 0u);
  EXPECT_GT(m.other_bytes, 0u);
  EXPECT_EQ(m.process_templates_bytes, 0u);
  EXPECT_GT(m.expr_nodes_count, 0u);
  EXPECT_GT(m.stmt_nodes_count, 0u);
  EXPECT_EQ(m.unique_struct_layouts, 1u);
  EXPECT_EQ(m.unique_process_templates, 0u);
  EXPECT_EQ(m.templated_processes, 0u);

  const svpp::ir::SimDesign empty_design;
  const svpp::ir::IrMemoryStats empty_m = empty_design.ComputeIrMemoryStats();
  EXPECT_EQ(empty_m.total_bytes, SumBuckets(empty_m));
  EXPECT_EQ(empty_m.unique_struct_layouts, 0u);
  EXPECT_EQ(empty_m.expr_nodes_count, 0u);
  EXPECT_EQ(empty_m.stmt_nodes_count, 0u);
}

TEST(SvppIrMemoryTest, StructFieldInterningO1Across256InstancesAndIrCacheRoundTrip) {
  auto res16 = svpp::frontend::CompileString("packed16.sv", MakePackedStructArraySv(16u));
  ASSERT_TRUE(res16.has_value()) << res16.error().Format();
  const svpp::ir::IrMemoryStats m16 = res16->ComputeIrMemoryStats();

  auto res256 = svpp::frontend::CompileString("packed256.sv", MakePackedStructArraySv(256u));
  ASSERT_TRUE(res256.has_value()) << res256.error().Format();
  const svpp::ir::SimDesign& d256 = *res256;
  const svpp::ir::IrMemoryStats m256 = d256.ComputeIrMemoryStats();

  EXPECT_EQ(m16.total_bytes, SumBuckets(m16));
  EXPECT_EQ(m256.total_bytes, SumBuckets(m256));
  EXPECT_EQ(m16.unique_struct_layouts, 1u);
  EXPECT_EQ(m256.unique_struct_layouts, 1u);
  EXPECT_GT(m256.struct_fields_bytes, 0u);
  EXPECT_EQ(m256.struct_fields_bytes, m16.struct_fields_bytes);

  size_t struct_sig_count = 0u;
  size_t non_struct_sig_count = 0u;
  const void* shared_ptr_addr = nullptr;
  for (const svpp::ir::SimSignal& s : d256.signals) {
    if (!s.StructFields().empty()) {
      ++struct_sig_count;
      ASSERT_NE(s.struct_fields, nullptr);
      if (shared_ptr_addr == nullptr) {
        shared_ptr_addr = s.struct_fields.get();
      } else {
        EXPECT_EQ(s.struct_fields.get(), shared_ptr_addr);
      }
    } else {
      ++non_struct_sig_count;
      EXPECT_EQ(s.struct_fields, nullptr);
    }
    // Exact-capacity `JoinHierPath` check: heap-allocated full paths must not carry 2x slack.
    if (s.full_path.size() >= 32u) {
      EXPECT_LE(s.full_path.capacity(), s.full_path.size() + 16u) << s.full_path;
    }
  }
  EXPECT_GE(struct_sig_count, 512u);
  EXPECT_GT(non_struct_sig_count, 0u);
  for (const svpp::ir::SimSignalAlias& a : d256.signal_aliases) {
    if (a.full_path.size() >= 32u) {
      EXPECT_LE(a.full_path.capacity(), a.full_path.size() + 16u) << a.full_path;
    }
  }
  for (const svpp::ir::SimArray& arr : d256.arrays) {
    if (arr.full_path.size() >= 32u) {
      EXPECT_LE(arr.full_path.capacity(), arr.full_path.size() + 16u) << arr.full_path;
    }
  }

  // Verify `.ircache` v8 save/load round-trip preserves identical StructFields() and
  // deduplicates to `unique_struct_layouts == 1`.
  const std::filesystem::path tmp_dir = MakeTempDir("ircache");
  const std::filesystem::path cache_file = tmp_dir / "packed_256.ircache";
  const std::string fp = "svpp_ir_memory_test_packed_256_fp";
  auto saved = svpp::sim::SaveSimDesignCache(d256, cache_file, fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  EXPECT_EQ(saved->schema_version, svpp::sim::kIrCacheSchemaVersion);

  auto loaded = svpp::sim::LoadSimDesignCache(cache_file, fp);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  const svpp::ir::IrMemoryStats m_loaded = loaded->ComputeIrMemoryStats();

  EXPECT_EQ(m_loaded.total_bytes, SumBuckets(m_loaded));
  EXPECT_EQ(m_loaded.unique_struct_layouts, 1u);
  EXPECT_EQ(m_loaded.struct_fields_bytes, m256.struct_fields_bytes);
  ASSERT_EQ(loaded->signals.size(), d256.signals.size());
  for (size_t i = 0u; i < d256.signals.size(); ++i) {
    const auto orig_f = d256.signals[i].StructFields();
    const auto load_f = loaded->signals[i].StructFields();
    ASSERT_EQ(load_f.size(), orig_f.size());
    for (size_t j = 0u; j < orig_f.size(); ++j) {
      EXPECT_EQ(load_f[j], orig_f[j]);
    }
    if (load_f.empty()) {
      EXPECT_EQ(loaded->signals[i].struct_fields, nullptr);
    }
  }

  // Verify simulation still executes identically on the reloaded design.
  svpp::sim::Kernel kernel(*loaded);
  auto sim_res = kernel.Run();
  ASSERT_TRUE(sim_res.has_value()) << sim_res.error().Format();

  std::cout << "[svpp_ir_memory_test] 16-inst total_bytes=" << m16.total_bytes
            << " struct_fields_bytes=" << m16.struct_fields_bytes
            << " paths_bytes=" << m16.paths_bytes
            << " unique_struct_layouts=" << m16.unique_struct_layouts << "\n";
  std::cout << "[svpp_ir_memory_test] 256-inst total_bytes=" << m256.total_bytes
            << " struct_fields_bytes=" << m256.struct_fields_bytes
            << " paths_bytes=" << m256.paths_bytes
            << " signal_path_bytes=" << m256.signal_full_path_bytes
            << " alias_path_bytes=" << m256.alias_full_path_bytes
            << " unique_struct_layouts=" << m256.unique_struct_layouts
            << " expr_nodes=" << m256.expr_nodes_count << " stmt_nodes=" << m256.stmt_nodes_count
            << "\n";

  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}

#ifndef _WIN32
TEST(SvppIrMemoryTest, CliEnvEmitsStderrWithoutPollutingJsonStdout) {
  const std::filesystem::path tmp_dir = MakeTempDir("cli_env");
  const std::filesystem::path sv_path = tmp_dir / "design.sv";
  const std::filesystem::path cache_path = tmp_dir / "design.ircache";
  WriteTextFile(sv_path, MakePackedStructArraySv(8u));

  // 1. Fresh compile with SVPP_IR_MEM_STATS=1 and --json --ir-cache: stderr has [sv++ ir-mem],
  //    stdout is pure valid JSON without [sv++ ir-mem].
  const CmdOutput out_compile = RunExecutable(
      SVPP_CLI_BIN_PATH, {"--json", "--ir-cache", cache_path.string(), sv_path.string()},
      {{"SVPP_IR_MEM_STATS", "1"}});
  ASSERT_EQ(out_compile.exit_code, 0) << out_compile.stderr_text;
  EXPECT_NE(out_compile.stderr_text.find("[sv++ ir-mem]"), std::string::npos)
      << out_compile.stderr_text;
  EXPECT_NE(out_compile.stderr_text.find("unique_struct_layouts=1"), std::string::npos)
      << out_compile.stderr_text;
  EXPECT_EQ(out_compile.stdout_text.find("[sv++ ir-mem]"), std::string::npos);
  yyjson_doc* doc1 = yyjson_read(out_compile.stdout_text.data(), out_compile.stdout_text.size(), 0);
  ASSERT_NE(doc1, nullptr) << "stdout was not valid JSON:\n" << out_compile.stdout_text;
  yyjson_doc_free(doc1);

  // 2. Cache hit with case-insensitive SVPP_IR_MEM_STATS=TRUE: emits [sv++ ir-mem] on stderr,
  //    keeps --json stdout clean.
  const CmdOutput out_hit = RunExecutable(
      SVPP_CLI_BIN_PATH,
      {"--json", "--ir-cache", cache_path.string(), "--require-ir-cache", sv_path.string()},
      {{"SVPP_IR_MEM_STATS", "TRUE"}});
  ASSERT_EQ(out_hit.exit_code, 0) << out_hit.stderr_text;
  EXPECT_NE(out_hit.stderr_text.find("[sv++ ir-mem]"), std::string::npos) << out_hit.stderr_text;
  EXPECT_NE(out_hit.stderr_text.find("unique_struct_layouts=1"), std::string::npos)
      << out_hit.stderr_text;
  EXPECT_EQ(out_hit.stdout_text.find("[sv++ ir-mem]"), std::string::npos);
  yyjson_doc* doc2 = yyjson_read(out_hit.stdout_text.data(), out_hit.stdout_text.size(), 0);
  ASSERT_NE(doc2, nullptr) << "stdout was not valid JSON:\n" << out_hit.stdout_text;
  yyjson_doc_free(doc2);

  // 3. Disabled when SVPP_IR_MEM_STATS=0.
  const CmdOutput out_off =
      RunExecutable(SVPP_CLI_BIN_PATH, {"--json", sv_path.string()}, {{"SVPP_IR_MEM_STATS", "0"}});
  ASSERT_EQ(out_off.exit_code, 0) << out_off.stderr_text;
  EXPECT_EQ(out_off.stderr_text.find("[sv++ ir-mem]"), std::string::npos) << out_off.stderr_text;

  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}
#endif

std::string MakeIdenticalRtlTileSv(uint32_t num_instances, bool unique_param_per_inst) {
  std::ostringstream oss;
  oss << "typedef struct packed {\n"
      << "  logic [7:0] tag;\n"
      << "  logic [15:0] val;\n"
      << "} tile_pkt_t;\n\n"
      << "module rtl_tile #(parameter int SALT = 0) (\n"
      << "  input  logic        clk,\n"
      << "  input  logic        rst_n,\n"
      << "  input  logic [15:0] in_a,\n"
      << "  input  logic [15:0] in_b,\n"
      << "  output wire  [15:0] out_net,\n"
      << "  output logic [15:0] out_reg\n"
      << ");\n"
      << "  tile_pkt_t pkt_q;\n"
      << "  logic [15:0] acc_q;\n"
      << "  logic [15:0] comb_y;\n"
      << "  logic [15:0] direct_y;\n"
      << "  logic [15:0] mem [0:3];\n"
      << "  logic [1:0]  wr_ptr;\n"
      << "\n"
      << "  always_comb begin\n"
      << "    logic [15:0] tmp;\n"
      << "    tmp = (in_a ^ in_b) + (acc_q & 16'h00FF) + 16'(SALT);\n"
      << "    if (in_a[0]) begin\n"
      << "      comb_y = {tmp[7:0], tmp[15:8]} ^ mem[wr_ptr];\n"
      << "    end else begin\n"
      << "      comb_y = (tmp + pkt_q.val) ^ {8'h5A, pkt_q.tag};\n"
      << "    end\n"
      << "  end\n"
      << "\n"
      << "  assign direct_y = comb_y ^ 16'h1357;\n"
      << "  assign out_net  = direct_y + acc_q;\n"
      << "\n"
      << "  always_ff @(posedge clk or negedge rst_n) begin\n"
      << "    if (!rst_n) begin\n"
      << "      acc_q   <= 16'h0001;\n"
      << "      out_reg <= 16'h0000;\n"
      << "      wr_ptr  <= 2'd0;\n"
      << "      pkt_q   <= '{tag: 8'h00, val: 16'h0000};\n"
      << "      mem[0]  <= 16'h0000;\n"
      << "      mem[1]  <= 16'h0000;\n"
      << "      mem[2]  <= 16'h0000;\n"
      << "      mem[3]  <= 16'h0000;\n"
      << "    end else begin\n"
      << "      acc_q       <= acc_q + comb_y;\n"
      << "      out_reg     <= direct_y;\n"
      << "      wr_ptr      <= wr_ptr + 2'd1;\n"
      << "      pkt_q       <= '{tag: comb_y[7:0], val: direct_y};\n"
      << "      mem[wr_ptr] <= acc_q ^ in_a;\n"
      << "    end\n"
      << "  end\n"
      << "endmodule\n\n"
      << "module top;\n"
      << "  logic clk = 1'b0;\n"
      << "  logic rst_n = 1'b0;\n"
      << "  logic [15:0] seed = 16'h0011;\n"
      << "  logic [15:0] a_bus [0:" << (num_instances - 1u) << "];\n"
      << "  logic [15:0] b_bus [0:" << (num_instances - 1u) << "];\n"
      << "  wire  [15:0] y_net [0:" << (num_instances - 1u) << "];\n"
      << "  logic [15:0] y_reg [0:" << (num_instances - 1u) << "];\n"
      << "  genvar g;\n"
      << "  generate\n"
      << "    for (g = 0; g < " << num_instances << "; g = g + 1) begin : u_t\n"
      << "      wire  [15:0] tile_net;\n"
      << "      logic [15:0] tile_reg;\n"
      << "      logic [15:0] tile_a;\n"
      << "      logic [15:0] tile_b;\n"
      << "      assign tile_a = a_bus[g];\n"
      << "      assign tile_b = b_bus[g];\n";
  if (unique_param_per_inst) {
    oss << "      rtl_tile #(.SALT(g)) u_tile (\n";
  } else {
    oss << "      rtl_tile #(.SALT(0)) u_tile (\n";
  }
  oss << "        .clk(clk), .rst_n(rst_n), .in_a(tile_a), .in_b(tile_b),\n"
      << "        .out_net(tile_net), .out_reg(tile_reg)\n"
      << "      );\n"
      << "      assign y_net[g] = tile_net;\n"
      << "      assign y_reg[g] = tile_reg;\n"
      << "    end\n"
      << "  endgenerate\n"
      << "  logic [31:0] checksum;\n"
      << "  initial begin\n"
      << "    for (int i = 0; i < " << num_instances << "; i = i + 1) begin\n"
      << "      a_bus[i] = seed + 16'(i * 3);\n"
      << "      b_bus[i] = 16'h0100 + 16'(i * 5);\n"
      << "    end\n"
      << "    #2 rst_n = 1'b1;\n"
      << "    for (int cyc = 0; cyc < 5; cyc = cyc + 1) begin\n"
      << "      #5 clk = 1'b1;\n"
      << "      #5 clk = 1'b0;\n"
      << "      for (int i = 0; i < " << num_instances << "; i = i + 1) begin\n"
      << "        a_bus[i] = a_bus[i] + 16'h0007;\n"
      << "      end\n"
      << "    end\n"
      << "    checksum = 32'd0;\n"
      << "    for (int i = 0; i < " << num_instances << "; i = i + 1) begin\n"
      << "      checksum = checksum ^ {y_net[i], y_reg[i]};\n"
      << "    end\n"
      << "    $display(\"CHK=%08h N0=%04h R0=%04h NL=%04h RL=%04h\", checksum, y_net[0], y_reg[0], "
         "y_net["
      << (num_instances - 1u) << "], y_reg[" << (num_instances - 1u) << "]);\n"
      << "    $finish;\n"
      << "  end\n"
      << "endmodule\n";
  return oss.str();
}

TEST(SvppIrMemoryTest, ProcessTemplateScalingO1Across256IdenticalTilesAndIrCacheV8) {
  auto res16 = svpp::frontend::CompileString("tile16.sv", MakeIdenticalRtlTileSv(16u, false));
  ASSERT_TRUE(res16.has_value()) << res16.error().Format();
  const svpp::ir::IrMemoryStats m16 = res16->ComputeIrMemoryStats();

  auto res256 = svpp::frontend::CompileString("tile256.sv", MakeIdenticalRtlTileSv(256u, false));
  ASSERT_TRUE(res256.has_value()) << res256.error().Format();
  const svpp::ir::SimDesign& d256 = *res256;
  const svpp::ir::IrMemoryStats m256 = d256.ComputeIrMemoryStats();

  auto res256_unshared =
      svpp::frontend::CompileString("tile256_unshared.sv", MakeIdenticalRtlTileSv(256u, true));
  ASSERT_TRUE(res256_unshared.has_value()) << res256_unshared.error().Format();
  const svpp::ir::IrMemoryStats m256_unshared = res256_unshared->ComputeIrMemoryStats();

  EXPECT_EQ(m16.total_bytes, SumBuckets(m16));
  EXPECT_EQ(m256.total_bytes, SumBuckets(m256));
  EXPECT_EQ(m256_unshared.total_bytes, SumBuckets(m256_unshared));

  // O(1) process templates across 16 vs 256 identical tiles (`always_comb`, 2x `assign`,
  // `always_ff`).
  EXPECT_EQ(m16.unique_process_templates, 4u);
  EXPECT_EQ(m256.unique_process_templates, 4u);
  EXPECT_EQ(m256.process_templates_bytes, m16.process_templates_bytes);
  EXPECT_GT(m256.process_templates_bytes, 0u);
  EXPECT_GE(m256.templated_processes, 256u * 4u);

  const uint64_t shared_ir_bytes = m256.expr_nodes_bytes + m256.stmt_nodes_bytes;
  const uint64_t unshared_ir_bytes =
      m256_unshared.expr_nodes_bytes + m256_unshared.stmt_nodes_bytes;
  ASSERT_GT(unshared_ir_bytes, 0u);
  const double ir_reduction_pct = 100.0 * static_cast<double>(unshared_ir_bytes - shared_ir_bytes) /
                                  static_cast<double>(unshared_ir_bytes);
  EXPECT_GE(ir_reduction_pct, 70.0)
      << "shared_ir_bytes=" << shared_ir_bytes << " unshared_ir_bytes=" << unshared_ir_bytes;

  std::cout << "[svpp_ir_memory_test] 256-tile BENCHMARK: "
            << "unshared(total=" << m256_unshared.total_bytes
            << " expr=" << m256_unshared.expr_nodes_bytes
            << " stmt=" << m256_unshared.stmt_nodes_bytes
            << " expr_cnt=" << m256_unshared.expr_nodes_count
            << " stmt_cnt=" << m256_unshared.stmt_nodes_count
            << ") vs shared(total=" << m256.total_bytes << " expr=" << m256.expr_nodes_bytes
            << " stmt=" << m256.stmt_nodes_bytes << " tmpl=" << m256.process_templates_bytes
            << " unique_tmpls=" << m256.unique_process_templates
            << " templated_procs=" << m256.templated_processes
            << " expr_cnt=" << m256.expr_nodes_count << " stmt_cnt=" << m256.stmt_nodes_count
            << " ir_node_drop_pct=" << ir_reduction_pct << "%)\n";

  // Verify Scalar == Parallel (4 threads) == `.ircache` v8 reload bit-exact equivalence.
  svpp::sim::Kernel k_scalar(d256,
                             svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuScalar});
  auto r_scalar = k_scalar.Run();
  ASSERT_TRUE(r_scalar.has_value()) << r_scalar.error().Format();
  EXPECT_NE(r_scalar->stdout_text.find("CHK="), std::string::npos);

  svpp::sim::Kernel k_parallel(
      d256, svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
  auto r_parallel = k_parallel.Run();
  ASSERT_TRUE(r_parallel.has_value()) << r_parallel.error().Format();
  EXPECT_EQ(r_parallel->stdout_text, r_scalar->stdout_text);

  const std::filesystem::path tmp_dir = MakeTempDir("tile256_v8");
  const std::filesystem::path cache_file = tmp_dir / "tile256.ircache";
  const std::string fp = "tile256_v8_fp";
  auto saved = svpp::sim::SaveSimDesignCache(d256, cache_file, fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  EXPECT_EQ(saved->schema_version, svpp::sim::kIrCacheSchemaVersion);

  svpp::sim::IrCacheMetadata load_meta;
  auto loaded = svpp::sim::LoadSimDesignCache(cache_file, fp, &load_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(load_meta.schema_version, svpp::sim::kIrCacheSchemaVersion);

  const svpp::ir::IrMemoryStats m_loaded = loaded->ComputeIrMemoryStats();
  EXPECT_EQ(m_loaded.total_bytes, SumBuckets(m_loaded));
  EXPECT_EQ(m_loaded.unique_process_templates, m256.unique_process_templates);
  EXPECT_EQ(m_loaded.templated_processes, m256.templated_processes);
  EXPECT_EQ(m_loaded.unique_struct_layouts, 1u);

  svpp::sim::Kernel k_reloaded(
      *loaded,
      svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
  auto r_reloaded = k_reloaded.Run();
  ASSERT_TRUE(r_reloaded.has_value()) << r_reloaded.error().Format();
  EXPECT_EQ(r_reloaded->stdout_text, r_scalar->stdout_text);

  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}

TEST(SvppIrMemoryTest, ProcessTemplateAntiFalseSharingMatrix) {
  constexpr std::string_view kProtectedPlaintext = R"sv(
module prot_cell (
  input  logic [7:0] d,
  output logic [7:0] q
);
  always_comb q = d ^ 8'h3C;
endmodule
)sv";

  svpp::frontend::IpEncryptOptions enc_opts;
  enc_opts.key_owner = "svpp_test_owner";
  enc_opts.key_name = "svpp_test_key";
  enc_opts.data_method = "aes128-cbc";
  enc_opts.key_bytes = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
                        0x98, 0xA9, 0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F};
  auto enc_res = svpp::frontend::EncryptEnvelope1735(kProtectedPlaintext, enc_opts);
  ASSERT_TRUE(enc_res.has_value()) << enc_res.error().Format();

  svpp::frontend::IpKeyStore key_store;
  key_store.AddKey(enc_opts.key_owner, enc_opts.key_name, enc_opts.key_bytes);

  const std::string src = *enc_res + R"sv(
module param_adder #(parameter int W = 8) (
  input  logic [W-1:0] a,
  input  logic [W-1:0] b,
  output logic [W-1:0] y
);
  always_comb y = a + b + W'(1);
endmodule

module dp_cell #(parameter logic [7:0] BIAS = 8'h01) (
  input  logic [7:0] x,
  output logic [7:0] y
);
  always_comb y = x + BIAS;
endmodule

module gen_cell #(parameter int MODE = 0, parameter int K = 1) (
  input  logic [7:0] x,
  output logic [7:0] y
);
  generate
    if (MODE == 0) begin : g_add
      always_comb y = x + 8'(K);
    end else begin : g_xor
      always_comb y = x ^ 8'(K * 16 + 3);
    end
  endgenerate
endmodule

module tied_pair (
  input  logic [7:0] a,
  input  logic [7:0] b,
  output logic [7:0] y
);
  always_comb y = a + (b << 1);
endmodule

module xmr_reader (
  input  logic [7:0] d,
  output logic [7:0] y
);
  always_comb y = d ^ top.global_seed;
endmodule

module inout_cell (
  inout  wire  [7:0] bus,
  input  logic       oe,
  input  logic [7:0] drv,
  output logic [7:0] obs
);
  assign bus = oe ? drv : 8'bz;
  always_comb obs = bus ^ 8'h0F;
endmodule

module top;
  logic [7:0] global_seed = 8'hA5;

  // 1. Parameter width overrides: W=8 (2 insts) vs W=16 (2 insts).
  logic [7:0]  p8_a0 = 8'h10, p8_b0 = 8'h05, p8_y0;
  logic [7:0]  p8_a1 = 8'h20, p8_b1 = 8'h06, p8_y1;
  logic [15:0] p16_a0 = 16'h1000, p16_b0 = 16'h0050, p16_y0;
  logic [15:0] p16_a1 = 16'h2000, p16_b1 = 16'h0060, p16_y1;
  param_adder #(.W(8))  u_p8_0  (.a(p8_a0),  .b(p8_b0),  .y(p8_y0));
  param_adder #(.W(8))  u_p8_1  (.a(p8_a1),  .b(p8_b1),  .y(p8_y1));
  param_adder #(.W(16)) u_p16_0 (.a(p16_a0), .b(p16_b0), .y(p16_y0));
  param_adder #(.W(16)) u_p16_1 (.a(p16_a1), .b(p16_b1), .y(p16_y1));

  // 2. defparam overriding one instance (`u_dp1`).
  logic [7:0] dp_x = 8'h10, dp_y0, dp_y1, dp_y2;
  dp_cell u_dp0 (.x(dp_x), .y(dp_y0));
  dp_cell u_dp1 (.x(dp_x), .y(dp_y1));
  dp_cell u_dp2 (.x(dp_x), .y(dp_y2));
  defparam u_dp1.BIAS = 8'h20;

  // 3. generate if / generate for genvar-dependent constants.
  logic [7:0] g_in = 8'h07;
  logic [7:0] g_out [0:3];
  genvar gi;
  generate
    for (gi = 0; gi < 4; gi = gi + 1) begin : g_row
      logic [7:0] gy;
      gen_cell #(.MODE(gi % 2), .K(gi + 1)) u_gc (.x(g_in), .y(gy));
      assign g_out[gi] = gy;
    end
  endgenerate

  // 4. Prototype injectivity guard & non-contiguous collapsed ports:
  //    `u_tp0` is FIRST and ties `.a(tie0), .b(tie0)` -> MUST NOT poison template for `u_tp1`/`u_tp2`.
  logic [7:0] tie0 = 8'h05;
  logic [7:0] dist_a1 = 8'h03;
  logic [7:0] filler_0 = 8'h00, filler_1 = 8'h00, filler_2 = 8'h00;
  logic [7:0] dist_b1 = 8'h0A;
  logic [7:0] dist_a2 = 8'h07, dist_b2 = 8'h11;
  logic [7:0] tp_y0, tp_y1, tp_y2, tp_y3;
  tied_pair u_tp0 (.a(tie0),    .b(tie0),    .y(tp_y0));
  tied_pair u_tp1 (.a(dist_a1), .b(dist_b1), .y(tp_y1));
  tied_pair u_tp2 (.a(dist_a2), .b(dist_b2), .y(tp_y2));
  tied_pair u_tp3 (.a(tie0),    .b(tie0),    .y(tp_y3));

  // 5. XMR, inout alias, and IEEE 1735 protected module exclusions.
  logic [7:0] xmr_y0, xmr_y1;
  xmr_reader u_xmr0 (.d(8'h11), .y(xmr_y0));
  xmr_reader u_xmr1 (.d(8'h22), .y(xmr_y1));

  wire  [7:0] io_bus0, io_bus1;
  logic [7:0] io_obs0, io_obs1;
  inout_cell u_io0 (.bus(io_bus0), .oe(1'b1), .drv(8'h41), .obs(io_obs0));
  inout_cell u_io1 (.bus(io_bus1), .oe(1'b1), .drv(8'h82), .obs(io_obs1));

  logic [7:0] prot_y0, prot_y1;
  prot_cell u_prot0 (.d(8'h10), .q(prot_y0));
  prot_cell u_prot1 (.d(8'h20), .q(prot_y1));

  initial begin
    #1;
    $display("P=%02h,%02h,%04h,%04h DP=%02h,%02h,%02h G=%02h,%02h,%02h,%02h TP=%02h,%02h,%02h,%02h X=%02h,%02h IO=%02h,%02h PR=%02h,%02h",
             p8_y0, p8_y1, p16_y0, p16_y1,
             dp_y0, dp_y1, dp_y2,
             g_out[0], g_out[1], g_out[2], g_out[3],
             tp_y0, tp_y1, tp_y2, tp_y3,
             xmr_y0, xmr_y1, io_obs0, io_obs1, prot_y0, prot_y1);
    global_seed = 8'h5A;
    dist_a1 = 8'h04;
    dist_b1 = 8'h0C;
    tie0 = 8'h06;
    #1;
    $display("STEP2 TP=%02h,%02h,%02h,%02h X=%02h,%02h",
             tp_y0, tp_y1, tp_y2, tp_y3, xmr_y0, xmr_y1);
    $finish;
  end
endmodule
)sv";

  svpp::frontend::CompileOptions copts;
  copts.ip_key_resolver = key_store.AsResolver();
  auto comp = svpp::frontend::CompileStringWithDiagnostics("anti_false_sharing.sv", src, copts);
  ASSERT_FALSE(comp.diagnostics.HasErrors()) << comp.diagnostics.FirstError().Format();
  ASSERT_TRUE(comp.design.has_value());
  const svpp::ir::SimDesign& design = *comp.design;

  auto find_proc_tmpl = [&](std::string_view scope_path) -> svpp::ir::TemplateId {
    const auto sc = design.FindScope(scope_path);
    EXPECT_TRUE(sc.has_value()) << scope_path;
    if (!sc.has_value()) {
      return svpp::ir::TemplateId::Invalid();
    }
    for (const auto& p : design.processes) {
      if (p.scope == *sc && p.kind == svpp::ir::SimProcessKind::kAlwaysComb) {
        return p.template_id;
      }
    }
    return svpp::ir::TemplateId::Invalid();
  };

  // Parameter width isolation: W=8 pair shares, W=16 pair shares, distinct from each other.
  const auto t_p8_0 = find_proc_tmpl("top.u_p8_0");
  const auto t_p8_1 = find_proc_tmpl("top.u_p8_1");
  const auto t_p16_0 = find_proc_tmpl("top.u_p16_0");
  const auto t_p16_1 = find_proc_tmpl("top.u_p16_1");
  EXPECT_TRUE(t_p8_0.IsValid());
  EXPECT_EQ(t_p8_0, t_p8_1);
  EXPECT_TRUE(t_p16_0.IsValid());
  EXPECT_EQ(t_p16_0, t_p16_1);
  EXPECT_NE(t_p8_0, t_p16_0);

  // defparam isolation: u_dp0 & u_dp2 share, u_dp1 does NOT share with them.
  const auto t_dp0 = find_proc_tmpl("top.u_dp0");
  const auto t_dp1 = find_proc_tmpl("top.u_dp1");
  const auto t_dp2 = find_proc_tmpl("top.u_dp2");
  EXPECT_TRUE(t_dp0.IsValid());
  EXPECT_EQ(t_dp0, t_dp2);
  EXPECT_NE(t_dp0, t_dp1);

  // Prototype injectivity guard: u_tp0 is non-injective -> NOT templated;
  // u_tp1 creates the template, u_tp2 & u_tp3 safely instantiate it!
  const auto t_tp0 = find_proc_tmpl("top.u_tp0");
  const auto t_tp1 = find_proc_tmpl("top.u_tp1");
  const auto t_tp2 = find_proc_tmpl("top.u_tp2");
  const auto t_tp3 = find_proc_tmpl("top.u_tp3");
  EXPECT_FALSE(t_tp0.IsValid());
  EXPECT_TRUE(t_tp1.IsValid());
  EXPECT_EQ(t_tp1, t_tp2);
  EXPECT_EQ(t_tp1, t_tp3);

  // Exclusions: XMR, inout alias, and IEEE 1735 protected module MUST NOT be templated.
  EXPECT_FALSE(find_proc_tmpl("top.u_xmr0").IsValid());
  EXPECT_FALSE(find_proc_tmpl("top.u_xmr1").IsValid());
  EXPECT_FALSE(find_proc_tmpl("top.u_io0").IsValid());
  EXPECT_FALSE(find_proc_tmpl("top.u_io1").IsValid());
  EXPECT_FALSE(find_proc_tmpl("top.u_prot0").IsValid());
  EXPECT_FALSE(find_proc_tmpl("top.u_prot1").IsValid());

  // Expected exact values:
  // P: 10+05+1=16, 20+06+1=27, 1000+0050+1=1051, 2000+0060+1=2061
  // DP: 10+01=11, 10+20=30, 10+01=11
  // G: gi=0(M0,K1):07+1=08; gi=1(M1,K2):07^(32+3=23)=24; gi=2(M0,K3):07+3=0a;
  // gi=3(M1,K4):07^(64+3=43)=44 TP: tp0=05+0a=0f; tp1=03+14=17; tp2=07+22=29; tp3=05+0a=0f X:
  // 11^a5=b4, 22^a5=87; IO: 41^0f=4e, 82^0f=8d; PR: 10^3c=2c, 20^3c=1c STEP2: tp0=06+0c=12,
  // tp1=04+18=1c, tp2=29, tp3=12; X: 11^5a=4b, 22^5a=78
  const std::string kExpected =
      "P=16,27,1051,2061 DP=11,30,11 G=08,24,0a,44 TP=0f,17,29,0f X=b4,87 IO=4e,8d PR=2c,1c\n"
      "STEP2 TP=12,1c,29,12 X=4b,78\n";

  svpp::sim::Kernel k_scalar(design,
                             svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuScalar});
  auto r_scalar = k_scalar.Run();
  ASSERT_TRUE(r_scalar.has_value()) << r_scalar.error().Format();
  EXPECT_EQ(r_scalar->stdout_text, kExpected);

  svpp::sim::Kernel k_par(
      design,
      svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
  auto r_par = k_par.Run();
  ASSERT_TRUE(r_par.has_value()) << r_par.error().Format();
  EXPECT_EQ(r_par->stdout_text, kExpected);

  const std::filesystem::path tmp_dir = MakeTempDir("matrix_v8");
  const std::filesystem::path cache_file = tmp_dir / "matrix.ircache";
  auto saved = svpp::sim::SaveSimDesignCache(design, cache_file, "matrix_v8_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  EXPECT_EQ(saved->schema_version, svpp::sim::kIrCacheSchemaVersion);

  auto loaded = svpp::sim::LoadSimDesignCache(cache_file, "matrix_v8_fp");
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();

  svpp::sim::Kernel k_reload(
      *loaded,
      svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
  auto r_reload = k_reload.Run();
  ASSERT_TRUE(r_reload.has_value()) << r_reload.error().Format();
  EXPECT_EQ(r_reload->stdout_text, kExpected);

  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}

TEST(SvppIrMemoryTest, ProcessTemplateForceIsolationAndCoverageAttribution) {
  // Part A: `force` / `release` on ONE templated fast-path instance must NOT affect siblings.
  constexpr std::string_view kForceSrc = R"sv(
module fast_cell (
  input  logic       clk,
  input  logic [7:0] d,
  output logic [7:0] q,
  output logic [7:0] w_out
);
  always_ff @(posedge clk) begin
    q <= d + 8'h01;
  end
  assign w_out = q ^ 8'h0F;
endmodule

module top;
  logic clk = 1'b0;
  logic [7:0] d0 = 8'h10, d1 = 8'h20, d2 = 8'h30, d3 = 8'h40;
  logic [7:0] q0, q1, q2, q3;
  logic [7:0] w0, w1, w2, w3;

  fast_cell u0 (.clk(clk), .d(d0), .q(q0), .w_out(w0));
  fast_cell u1 (.clk(clk), .d(d1), .q(q1), .w_out(w1));
  fast_cell u2 (.clk(clk), .d(d2), .q(q2), .w_out(w2));
  fast_cell u3 (.clk(clk), .d(d3), .q(q3), .w_out(w3));

  initial begin
    #5 clk = 1'b1; #5 clk = 1'b0;
    $display("C1 Q=%02h,%02h,%02h,%02h W=%02h,%02h,%02h,%02h", q0, q1, q2, q3, w0, w1, w2, w3);
    force u1.q = 8'hAA;
    d0 = 8'h12; d1 = 8'h22; d2 = 8'h32; d3 = 8'h42;
    #5 clk = 1'b1; #5 clk = 1'b0;
    $display("C2 Q=%02h,%02h,%02h,%02h W=%02h,%02h,%02h,%02h", q0, q1, q2, q3, w0, w1, w2, w3);
    release u1.q;
    d0 = 8'h14; d1 = 8'h24; d2 = 8'h34; d3 = 8'h44;
    #5 clk = 1'b1; #5 clk = 1'b0;
    $display("C3 Q=%02h,%02h,%02h,%02h W=%02h,%02h,%02h,%02h", q0, q1, q2, q3, w0, w1, w2, w3);
    $finish;
  end
endmodule
)sv";

  auto force_res = svpp::frontend::CompileString("force_iso.sv", std::string(kForceSrc));
  ASSERT_TRUE(force_res.has_value()) << force_res.error().Format();
  const svpp::ir::SimDesign& force_design = *force_res;
  EXPECT_GE(force_design.ComputeIrMemoryStats().unique_process_templates, 2u);
  EXPECT_GE(force_design.ComputeIrMemoryStats().templated_processes, 8u);

  const std::string kExpectedForce =
      "C1 Q=11,21,31,41 W=1e,2e,3e,4e\n"
      "C2 Q=13,aa,33,43 W=1c,a5,3c,4c\n"
      "C3 Q=15,25,35,45 W=1a,2a,3a,4a\n";

  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::Kernel k(force_design, svpp::sim::RunOptions{.backend = backend, .threads = 4u});
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stdout_text, kExpectedForce);
  }
  {
    const std::filesystem::path tmp_dir = MakeTempDir("force_v8");
    const std::filesystem::path cache_file = tmp_dir / "force.ircache";
    ASSERT_TRUE(svpp::sim::SaveSimDesignCache(force_design, cache_file, "force_v8_fp").has_value());
    auto loaded = svpp::sim::LoadSimDesignCache(cache_file, "force_v8_fp");
    ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
    svpp::sim::Kernel k(
        *loaded,
        svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stdout_text, kExpectedForce);
    std::error_code ec;
    (void)std::filesystem::remove_all(tmp_dir, ec);
  }

  // Part B: 2 identical templated instances taking opposite branches & FSM transitions must have
  // 100% distinct per-instance coverage attribution (zero aliasing).
  constexpr std::string_view kCovSrc = R"sv(
module cov_unit (
  input  logic       clk,
  input  logic       rst_n,
  input  logic       en,
  input  logic       sel,
  input  logic [7:0] a,
  output logic [7:0] y
);
  typedef enum logic [1:0] {
    ST_IDLE = 2'd0,
    ST_RUN  = 2'd1,
    ST_DONE = 2'd2
  } st_e;

  st_e state, next_state;

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      state <= ST_IDLE;
    end else begin
      state <= next_state;
    end
  end

  always_comb begin
    next_state = state;
    case (state)
      ST_IDLE: if (en) next_state = ST_RUN;
      ST_RUN:  next_state = ST_DONE;
      ST_DONE: next_state = ST_DONE;
      default: next_state = ST_IDLE;
    endcase
  end

  always_comb begin
    if (en && sel) begin
      y = a + 8'h10;
    end else begin
      y = a ^ 8'hFF;
    end
  end
endmodule

module top;
  logic clk = 1'b0;
  logic rst_n = 1'b0;
  logic en_a = 1'b1, sel_a = 1'b1;
  logic en_b = 1'b0, sel_b = 1'b0;
  logic [7:0] y_a, y_b;

  cov_unit u_cov_a (.clk(clk), .rst_n(rst_n), .en(en_a), .sel(sel_a), .a(8'h05), .y(y_a));
  cov_unit u_cov_b (.clk(clk), .rst_n(rst_n), .en(en_b), .sel(sel_b), .a(8'h05), .y(y_b));

  initial begin
    #2 rst_n = 1'b1;
    #5 clk = 1'b1; #5 clk = 1'b0;
    #5 clk = 1'b1; #5 clk = 1'b0;
    $finish;
  end
endmodule
)sv";

  auto cov_res = svpp::frontend::CompileString("cov_iso.sv", std::string(kCovSrc));
  ASSERT_TRUE(cov_res.has_value()) << cov_res.error().Format();
  const svpp::ir::SimDesign& cov_design = *cov_res;

  // Confirm u_cov_a and u_cov_b ACTUALLY share ProcessTemplates!
  const auto sc_a = cov_design.FindScope("top.u_cov_a");
  const auto sc_b = cov_design.FindScope("top.u_cov_b");
  ASSERT_TRUE(sc_a.has_value() && sc_b.has_value());
  std::vector<svpp::ir::TemplateId> tmpls_a, tmpls_b;
  for (const auto& p : cov_design.processes) {
    if (p.scope == *sc_a) {
      tmpls_a.push_back(p.template_id);
    } else if (p.scope == *sc_b) {
      tmpls_b.push_back(p.template_id);
    }
  }
  ASSERT_EQ(tmpls_a.size(), 3u);
  ASSERT_EQ(tmpls_a, tmpls_b);
  for (svpp::ir::TemplateId tid : tmpls_a) {
    EXPECT_TRUE(tid.IsValid());
  }

  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::CodeCoverageCollector collector;
    collector.Attach(cov_design);
    svpp::sim::Kernel k(cov_design, svpp::sim::RunOptions{.backend = backend, .threads = 4u});
    k.SetCodeCoverageCollector(&collector);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    const svpp::sim::CodeCoverageReport rep = collector.BuildReport();

    // Branch isolation on `if (en && sel)`:
    // u_cov_a took ONLY true arm (arms[0] > 0, arms[1] == 0);
    // u_cov_b took ONLY false arm (arms[0] == 0, arms[1] > 0).
    bool saw_a_if = false;
    bool saw_b_if = false;
    for (const auto& br : rep.branches) {
      if (br.kind == "if" && br.condition.find("en") != std::string::npos &&
          br.condition.find("sel") != std::string::npos) {
        ASSERT_EQ(br.arms.size(), 2u);
        if (br.scope == "top.u_cov_a") {
          saw_a_if = true;
          EXPECT_GT(br.arms[0].hits, 0u);
          EXPECT_EQ(br.arms[1].hits, 0u);
        } else if (br.scope == "top.u_cov_b") {
          saw_b_if = true;
          EXPECT_EQ(br.arms[0].hits, 0u);
          EXPECT_GT(br.arms[1].hits, 0u);
        }
      }
    }
    EXPECT_TRUE(saw_a_if);
    EXPECT_TRUE(saw_b_if);

    // Condition isolation on `(en && sel)`:
    // u_cov_a saw ONLY true evaluations (`en=1, sel=1`, decision=true);
    // u_cov_b saw ONLY false evaluations (`en=0`, decision=false).
    bool saw_a_cond = false;
    bool saw_b_cond = false;
    for (const auto& c : rep.conditions) {
      if (c.atoms.size() != 2u) {
        continue;
      }
      if (c.scope == "top.u_cov_a") {
        saw_a_cond = true;
        EXPECT_GT(c.atoms[0].true_hits, 0u);
        EXPECT_EQ(c.atoms[0].false_hits, 0u);
        EXPECT_GT(c.atoms[1].true_hits, 0u);
        EXPECT_EQ(c.atoms[1].false_hits, 0u);
        ASSERT_FALSE(c.eval_rows.empty());
        for (const auto& row : c.eval_rows) {
          EXPECT_TRUE(row.decision);
        }
      } else if (c.scope == "top.u_cov_b") {
        saw_b_cond = true;
        EXPECT_EQ(c.atoms[0].true_hits, 0u);
        EXPECT_GT(c.atoms[0].false_hits, 0u);
        EXPECT_EQ(c.atoms[1].true_hits, 0u);
        ASSERT_FALSE(c.eval_rows.empty());
        for (const auto& row : c.eval_rows) {
          EXPECT_FALSE(row.decision);
        }
      }
    }
    EXPECT_TRUE(saw_a_cond);
    EXPECT_TRUE(saw_b_cond);

    // FSM isolation: u_cov_a reaches ST_IDLE, ST_RUN, ST_DONE (3 states);
    // u_cov_b stays in ST_IDLE only (1 state)!
    bool saw_a_fsm = false;
    bool saw_b_fsm = false;
    for (const auto& fsm : rep.fsms) {
      if (fsm.full_path == "top.u_cov_a.state") {
        saw_a_fsm = true;
        EXPECT_EQ(fsm.covered_states, 3u);
        EXPECT_GE(fsm.covered_transitions, 2u);
      } else if (fsm.full_path == "top.u_cov_b.state") {
        saw_b_fsm = true;
        EXPECT_EQ(fsm.covered_states, 1u);
        EXPECT_EQ(fsm.covered_transitions, 0u);
      }
    }
    EXPECT_TRUE(saw_a_fsm);
    EXPECT_TRUE(saw_b_fsm);
  }
}

TEST(SvppIrMemoryTest, CollapsedPortXmrAndUpwardRefNoFalseSharing) {
  constexpr std::string_view kSrc = R"sv(
package g_pkg;
  logic [7:0] pkg_bias = 8'h33;
endpackage

interface bus_if;
  logic [7:0] d;
endinterface

module ifarr_alias_cell (
  bus_if ifs [2],
  input  logic [7:0] a,
  output logic [7:0] y_if
);
  always_comb y_if = a ^ ifs[0].d;
endmodule

module alias_cell (
  input  logic [7:0] a,
  output logic [7:0] y_xmr,
  output logic [7:0] y_root,
  output logic [7:0] y_pkg
);
  always_comb y_xmr = a ^ top.shared_bus;
  assign y_root = a ^ $root.top.shared_bus;
  always_comb y_pkg = a ^ g_pkg::pkg_bias;
endmodule

module top;
  logic [7:0] shared_bus = 8'hA5;
  logic [7:0] other_bus  = 8'h5A;
  logic [7:0] yx0, yr0, yp0;
  logic [7:0] yx1, yr1, yp1;
  bus_if bif [2] ();
  logic [7:0] yi0, yi1;

  // u0 collapses port `a` onto `SignalId(top.shared_bus)`!
  alias_cell u0 (.a(shared_bus), .y_xmr(yx0), .y_root(yr0), .y_pkg(yp0));
  alias_cell u1 (.a(other_bus),  .y_xmr(yx1), .y_root(yr1), .y_pkg(yp1));

  // u_if0 collapses port `a` onto `SignalId(bif[0].d)` while reading `ifs[0].d`!
  ifarr_alias_cell u_if0 (.ifs(bif), .a(bif[0].d), .y_if(yi0));
  ifarr_alias_cell u_if1 (.ifs(bif), .a(other_bus), .y_if(yi1));

  initial begin
    bif[0].d = 8'hC3;
    bif[1].d = 8'h77;
    #1;
    $display("S1 U0=%02h,%02h,%02h U1=%02h,%02h,%02h IF=%02h,%02h",
             yx0, yr0, yp0, yx1, yr1, yp1, yi0, yi1);
    shared_bus = 8'h12;
    other_bus  = 8'h34;
    g_pkg::pkg_bias = 8'h0F;
    bif[0].d = 8'h91;
    #1;
    $display("S2 U0=%02h,%02h,%02h U1=%02h,%02h,%02h IF=%02h,%02h",
             yx0, yr0, yp0, yx1, yr1, yp1, yi0, yi1);
    $finish;
  end
endmodule
)sv";

  auto res = svpp::frontend::CompileString("xmr_collapse_alias.sv", std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const svpp::ir::SimDesign& design = *res;

  // Every process in u0, u1, u_if0, and u_if1 references a non-local XMR / $root / package /
  // interface-array signal and MUST NOT be templatized.
  for (std::string_view sp : {"top.u0", "top.u1", "top.u_if0", "top.u_if1"}) {
    const auto sc = design.FindScope(sp);
    ASSERT_TRUE(sc.has_value()) << sp;
    for (const auto& p : design.processes) {
      if (p.scope == *sc) {
        EXPECT_FALSE(p.template_id.IsValid()) << sp;
      }
    }
  }

  // S1: u0: a5^a5=00, a5^a5=00, a5^33=96; u1: 5a^a5=ff, 5a^a5=ff, 5a^33=69;
  //     IF: c3^c3=00, 5a^c3=99
  // S2: u0: 12^12=00, 12^12=00, 12^0f=1d; u1: 34^12=26, 34^12=26, 34^0f=3b;
  //     IF: 91^91=00, 34^91=a5
  const std::string kExpected =
      "S1 U0=00,00,96 U1=ff,ff,69 IF=00,99\n"
      "S2 U0=00,00,1d U1=26,26,3b IF=00,a5\n";

  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::Kernel k(design, svpp::sim::RunOptions{.backend = backend, .threads = 4u});
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stdout_text, kExpected);
  }
  const std::filesystem::path tmp_dir = MakeTempDir("xmr_alias_v8");
  const std::filesystem::path cache_file = tmp_dir / "xmr_alias.ircache";
  ASSERT_TRUE(svpp::sim::SaveSimDesignCache(design, cache_file, "xmr_alias_fp").has_value());
  auto loaded = svpp::sim::LoadSimDesignCache(cache_file, "xmr_alias_fp");
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  svpp::sim::Kernel k_reload(
      *loaded,
      svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
  auto r_reload = k_reload.Run();
  ASSERT_TRUE(r_reload.has_value()) << r_reload.error().Format();
  EXPECT_EQ(r_reload->stdout_text, kExpected);
  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}

TEST(SvppIrMemoryTest, TemplatedUnpackedArrayInsideAndCaseInside) {
  constexpr std::string_view kSrc = R"sv(
module inside_tile (
  input  logic       clk,
  input  logic       wr_en,
  input  logic [1:0] wr_idx,
  input  logic [7:0] wr_val,
  input  logic [7:0] probe,
  output logic       hit_expr,
  output logic       hit_case
);
  logic [7:0] lut [0:3];

  always_ff @(posedge clk) begin
    if (wr_en) begin
      lut[wr_idx] <= wr_val;
    end
  end

  always_comb begin
    hit_expr = (probe inside {lut});
    case (probe) inside
      lut:     hit_case = 1'b1;
      default: hit_case = 1'b0;
    endcase
  end
endmodule

module top;
  logic clk = 1'b0;
  logic wr0 = 1'b0, wr1 = 1'b0;
  logic [1:0] idx0 = 2'd0, idx1 = 2'd0;
  logic [7:0] val0 = 8'h00, val1 = 8'h00;
  logic [7:0] probe = 8'h00;
  logic he0, hc0, he1, hc1;

  inside_tile u0 (.clk(clk), .wr_en(wr0), .wr_idx(idx0), .wr_val(val0), .probe(probe),
                  .hit_expr(he0), .hit_case(hc0));
  inside_tile u1 (.clk(clk), .wr_en(wr1), .wr_idx(idx1), .wr_val(val1), .probe(probe),
                  .hit_expr(he1), .hit_case(hc1));

  initial begin
    wr0 = 1'b1; wr1 = 1'b1;
    for (int i = 0; i < 4; i = i + 1) begin
      idx0 = 2'(i); val0 = 8'h10 + 8'(i);
      idx1 = 2'(i); val1 = 8'h80 + 8'(i);
      #5 clk = 1'b1; #5 clk = 1'b0;
    end
    wr0 = 1'b0; wr1 = 1'b0;
    probe = 8'h12;
    #1 $display("P12=%0d,%0d,%0d,%0d", he0, hc0, he1, hc1);
    probe = 8'h83;
    #1 $display("P83=%0d,%0d,%0d,%0d", he0, hc0, he1, hc1);
    probe = 8'hFF;
    #1 $display("PFF=%0d,%0d,%0d,%0d", he0, hc0, he1, hc1);
    $finish;
  end
endmodule
)sv";

  auto res = svpp::frontend::CompileString("inside_tmpl.sv", std::string(kSrc));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const svpp::ir::SimDesign& design = *res;

  // Confirm u0 and u1 share ProcessTemplates for both always_ff and always_comb.
  const auto sc0 = design.FindScope("top.u0");
  const auto sc1 = design.FindScope("top.u1");
  ASSERT_TRUE(sc0.has_value() && sc1.has_value());
  std::vector<svpp::ir::TemplateId> t0, t1;
  for (const auto& p : design.processes) {
    if (p.scope == *sc0) {
      t0.push_back(p.template_id);
    } else if (p.scope == *sc1) {
      t1.push_back(p.template_id);
    }
  }
  ASSERT_EQ(t0.size(), 2u);
  EXPECT_EQ(t0, t1);
  for (auto tid : t0) {
    EXPECT_TRUE(tid.IsValid());
  }

  const std::string kExpected = "P12=1,1,0,0\nP83=0,0,1,1\nPFF=0,0,0,0\n";
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::Kernel k(design, svpp::sim::RunOptions{.backend = backend, .threads = 4u});
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stdout_text, kExpected);
  }
  const std::filesystem::path tmp_dir = MakeTempDir("inside_v8");
  const std::filesystem::path cache_file = tmp_dir / "inside.ircache";
  ASSERT_TRUE(svpp::sim::SaveSimDesignCache(design, cache_file, "inside_v8_fp").has_value());
  auto loaded = svpp::sim::LoadSimDesignCache(cache_file, "inside_v8_fp");
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  svpp::sim::Kernel k_reload(
      *loaded,
      svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
  auto r_reload = k_reload.Run();
  ASSERT_TRUE(r_reload.has_value()) << r_reload.error().Format();
  EXPECT_EQ(r_reload->stdout_text, kExpected);
  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}

TEST(SvppIrMemoryTest, TemplatedAlwaysFfStridedDynamicSliceMultiDriver) {
  constexpr std::string_view kSrc = R"sv(
typedef struct packed {
  logic [7:0] a;
  logic [7:0] b;
} strided_pair_t;

module strided_tile (
  input  logic       clk,
  input  logic [1:0] idx,
  input  logic [7:0] da,
  input  logic [7:0] db,
  output logic [7:0] oa,
  output logic [7:0] ob
);
  strided_pair_t [3:0] bank;

  always_ff @(posedge clk) begin
    bank[idx].a <= da;
  end

  always_ff @(posedge clk) begin
    bank[idx].b <= db;
  end

  assign oa = bank[idx].a;
  assign ob = bank[idx].b;
endmodule

module top;
  logic clk = 1'b0;
  logic [1:0] idx0 = 2'd1, idx1 = 2'd2;
  logic [7:0] da0 = 8'hA1, db0 = 8'hB1, oa0, ob0;
  logic [7:0] da1 = 8'hC2, db1 = 8'hD2, oa1, ob1;

  strided_tile u0 (.clk(clk), .idx(idx0), .da(da0), .db(db0), .oa(oa0), .ob(ob0));
  strided_tile u1 (.clk(clk), .idx(idx1), .da(da1), .db(db1), .oa(oa1), .ob(ob1));

  initial begin
    #5 clk = 1'b1; #5 clk = 1'b0;
    $display("S=%02h,%02h,%02h,%02h", oa0, ob0, oa1, ob1);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("strided_ff_tmpl.sv", std::string(kSrc));
  ASSERT_FALSE(comp.diagnostics.HasErrors()) << comp.diagnostics.FirstError().Format();
  ASSERT_TRUE(comp.design.has_value());
  const svpp::ir::SimDesign& design = *comp.design;

  const auto stats = design.ComputeIrMemoryStats();
  EXPECT_GE(stats.unique_process_templates, 2u);
  EXPECT_GE(stats.templated_processes, 4u);

  const std::string kExpected = "S=a1,b1,c2,d2\n";
  for (auto backend : {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
    svpp::sim::Kernel k(design, svpp::sim::RunOptions{.backend = backend, .threads = 4u});
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(r->stdout_text, kExpected);
  }
  const std::filesystem::path tmp_dir = MakeTempDir("strided_v8");
  const std::filesystem::path cache_file = tmp_dir / "strided.ircache";
  ASSERT_TRUE(svpp::sim::SaveSimDesignCache(design, cache_file, "strided_v8_fp").has_value());
  auto loaded = svpp::sim::LoadSimDesignCache(cache_file, "strided_v8_fp");
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  svpp::sim::Kernel k_reload(
      *loaded,
      svpp::sim::RunOptions{.backend = svpp::sim::BackendKind::kCpuParallel, .threads = 4u});
  auto r_reload = k_reload.Run();
  ASSERT_TRUE(r_reload.has_value()) << r_reload.error().Format();
  EXPECT_EQ(r_reload->stdout_text, kExpected);
  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}

TEST(SvppIrMemoryTest, IrCacheV8CraftedCorruptionRejection) {
  constexpr std::string_view kSrc = R"sv(
module leaf (input logic [7:0] a, output logic [7:0] y);
  always_comb y = a + 8'h01;
endmodule
module top;
  logic [7:0] x0 = 8'h01, x1 = 8'h02, y0, y1;
  leaf u0 (.a(x0), .y(y0));
  leaf u1 (.a(x1), .y(y1));
  initial begin #1 $finish; end
endmodule
)sv";

  const std::filesystem::path tmp_dir = MakeTempDir("corrupt_v8");
  const std::filesystem::path cache_path = tmp_dir / "corrupt.ircache";

  auto save_and_expect_io_error = [&](const svpp::ir::SimDesign& d, std::string_view tag) {
    ASSERT_TRUE(svpp::sim::SaveSimDesignCache(d, cache_path, tag).has_value()) << tag;
    auto loaded = svpp::sim::LoadSimDesignCache(cache_path, tag);
    ASSERT_FALSE(loaded.has_value()) << "expected LoadSimDesignCache failure for: " << tag;
    EXPECT_EQ(loaded.error().code, svpp::ErrorCode::kIo) << tag;
  };

  // (1) OOB template_id on a SimProcess.
  {
    auto base = svpp::frontend::CompileString("c1.sv", std::string(kSrc));
    ASSERT_TRUE(base.has_value());
    svpp::ir::SimDesign d = std::move(*base);
    bool mutated = false;
    for (auto& p : d.processes) {
      if (p.template_id.IsValid()) {
        p.template_id = svpp::ir::TemplateId(999u);
        mutated = true;
        break;
      }
    }
    ASSERT_TRUE(mutated);
    save_and_expect_io_error(d, "oob_template_id");
  }

  // (2) Invalid referenced slot in SimScope::template_sig_table.
  {
    auto base = svpp::frontend::CompileString("c2.sv", std::string(kSrc));
    ASSERT_TRUE(base.has_value());
    svpp::ir::SimDesign d = std::move(*base);
    bool mutated = false;
    for (auto& sc : d.scopes) {
      if (!sc.template_sig_table.empty()) {
        sc.template_sig_table[0] = svpp::SignalId::Invalid();
        mutated = true;
        break;
      }
    }
    ASSERT_TRUE(mutated);
    save_and_expect_io_error(d, "invalid_slot_in_table");
  }

  // (3) OOB / undeclared IR-embedded tagged slot inside tmpl.body.
  {
    auto base = svpp::frontend::CompileString("c3.sv", std::string(kSrc));
    ASSERT_TRUE(base.has_value());
    svpp::ir::SimDesign d = std::move(*base);
    ASSERT_FALSE(d.process_templates.empty());
    auto fake_body = std::make_unique<svpp::ir::IrStmt>();
    fake_body->node = svpp::ir::AssignIrStmt{
        .lhs =
            svpp::ir::IrLvalue{
                .target = svpp::ir::SignalLval{.signal = svpp::ir::MakeTemplateSignalSlot(777u)},
                .width = 8u,
            },
        .rhs = std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
            .node = svpp::ir::ConstExpr{.value = svpp::Logic4::Zero(8u)},
        }),
    };
    d.process_templates[0].body = std::move(fake_body);
    save_and_expect_io_error(d, "oob_embedded_tmpl_slot");
  }

  // (4) Tagged template slot embedded inside a non-templated SimProcess.
  {
    auto base = svpp::frontend::CompileString("c4.sv", std::string(kSrc));
    ASSERT_TRUE(base.has_value());
    svpp::ir::SimDesign d = std::move(*base);
    bool mutated = false;
    for (auto& p : d.processes) {
      if (!p.template_id.IsValid()) {
        auto bad_body = std::make_unique<svpp::ir::IrStmt>();
        bad_body->node = svpp::ir::AssignIrStmt{
            .lhs =
                svpp::ir::IrLvalue{
                    .target = svpp::ir::SignalLval{.signal = svpp::ir::MakeTemplateSignalSlot(0u)},
                    .width = 8u,
                },
            .rhs = std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
                .node = svpp::ir::ConstExpr{.value = svpp::Logic4::Zero(8u)},
            }),
        };
        p.body = std::move(bad_body);
        mutated = true;
        break;
      }
    }
    ASSERT_TRUE(mutated);
    save_and_expect_io_error(d, "tagged_slot_in_non_templated_proc");
  }

  // (5) Crafted raw `.ircache` v8 payload with OOB struct_layout_id on a SimSignal.
  {
    auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
      for (uint32_t i = 0; i < 4u; ++i) {
        b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
      }
    };
    auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
      for (uint32_t i = 0; i < 8u; ++i) {
        b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
      }
    };
    auto push_str = [&](std::vector<uint8_t>& b, std::string_view s) {
      push_u32(b, static_cast<uint32_t>(s.size()));
      b.insert(b.end(), s.begin(), s.end());
    };
    std::vector<uint8_t> payload;
    push_u32(payload, static_cast<uint32_t>(-9));  // timescale.unit_exp
    push_u32(payload, static_cast<uint32_t>(-9));  // timescale.precision_exp
    push_u32(payload, 0u);                         // files
    push_u32(payload, 0u);                         // scopes
    push_u32(payload, 0u);                         // struct_field_layouts (empty!)
    push_u32(payload, 1u);                         // signals count = 1
    // Minimal SimSignal with struct_layout_idx = OptionalU32(5u) (OOB >= 0)!
    push_u32(payload, 0u);  // id
    push_u32(payload, 0u);  // scope
    push_str(payload, "s");
    push_str(payload, "s");
    push_u32(payload, 8u);            // width
    push_u32(payload, 7u);            // msb
    push_u32(payload, 0u);            // lsb
    payload.push_back(0u);            // is_signed
    payload.push_back(1u);            // four_state
    payload.push_back(0u);            // net_kind
    payload.push_back(0u);            // hvl_kind
    push_u32(payload, 0xFFFF'FFFFu);  // class_id
    payload.push_back(0u);            // covergroup_id
    payload.push_back(0u);            // enum_id
    payload.push_back(0u);            // hvl_key_is_string
    push_u32(payload, 0xFFFF'FFFFu);  // hvl_key_class_id
    payload.push_back(0u);            // hvl_key_enum_id
    payload.push_back(0u);            // hvl_elem_is_string
    payload.push_back(0u);            // hvl_elem_is_real
    payload.push_back(0u);            // hvl_elem_kind
    push_u32(payload, 1u);            // hvl_elem_width
    payload.push_back(0u);            // hvl_elem_signed
    payload.push_back(1u);            // hvl_elem_four_state
    push_u32(payload, 0u);            // queue_capacity
    push_u32(payload, 0u);            // elem_queue_capacity
    push_u32(payload, 0u);            // fixed_array_size
    push_u64(payload, 0u);            // fixed_array_lo
    payload.push_back(0u);            // fixed_array_descending
    payload.push_back(0u);            // is_port
    payload.push_back(0u);            // is_input_port
    payload.push_back(0u);            // is_inout
    push_u32(payload, 8u);            // init_val width
    payload.push_back(0u);            // init_val signed
    push_u32(payload, 1u);            // init_val wc
    push_u32(payload, 0u);            // vw[0]
    push_u32(payload, 0u);            // xw[0]
    push_u32(payload, 0xFFFF'FFFFu);  // backing_net
    push_u32(payload, 0u);            // loc.file
    push_u32(payload, 0u);            // loc.line
    push_u32(payload, 0u);            // loc.column
    payload.push_back(0u);            // is_real
    payload.push_back(0u);            // is_shortreal
    payload.push_back(0u);            // is_user_nettype
    payload.push_back(0u);            // is_const
    payload.push_back(0u);            // ip_protected
    payload.push_back(1u);            // struct_layout_idx.has_value = true
    push_u32(payload, 5u);            // OOB layout index 5 >= 0!
    for (int i = 0; i < 15; ++i) {
      push_u32(payload, 0u);
    }

    const std::string fp = "oob_struct_layout_id";
    std::vector<uint8_t> digest_in;
    push_u32(digest_in, 8u);
    push_str(digest_in, fp);
    digest_in.insert(digest_in.end(), payload.begin(), payload.end());
    const std::string hex = svpp::sim::ComputeSha256Hex(digest_in);
    auto nib = [](char c) -> uint8_t {
      return (c >= '0' && c <= '9') ? static_cast<uint8_t>(c - '0')
                                    : static_cast<uint8_t>(10 + (c - 'a'));
    };
    std::vector<uint8_t> raw = {'S', 'V', 'I', 'R', 0x01, 0x00, 0x00, 0x00};
    push_u32(raw, 8u);
    push_u64(raw, payload.size());
    for (size_t i = 0; i < 32u; ++i) {
      raw.push_back(static_cast<uint8_t>((nib(hex[i * 2u]) << 4u) | nib(hex[i * 2u + 1u])));
    }
    push_str(raw, fp);
    raw.insert(raw.end(), payload.begin(), payload.end());
    std::ofstream ofs(cache_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    ofs.close();

    auto loaded = svpp::sim::LoadSimDesignCache(cache_path, fp);
    ASSERT_FALSE(loaded.has_value());
    EXPECT_EQ(loaded.error().code, svpp::ErrorCode::kIo);
  }

  // (6) Tagged template array slot embedded inside StreamIrExpr::items[0].fixed_array.
  {
    auto base = svpp::frontend::CompileString("c6.sv", std::string(kSrc));
    ASSERT_TRUE(base.has_value());
    svpp::ir::SimDesign d = std::move(*base);
    bool mutated = false;
    for (auto& p : d.processes) {
      if (!p.template_id.IsValid()) {
        svpp::ir::StreamIrExpr stream_expr;
        stream_expr.items.push_back(svpp::ir::StreamIrItem{
            .fixed_array = svpp::ir::MakeTemplateArraySlot(0u),
            .elem_width = 8u,
        });
        auto bad_body = std::make_unique<svpp::ir::IrStmt>();
        bad_body->node = svpp::ir::AssignIrStmt{
            .lhs =
                svpp::ir::IrLvalue{
                    .target = svpp::ir::SignalLval{.signal = svpp::SignalId(0u)},
                    .width = 8u,
                },
            .rhs = std::make_unique<svpp::ir::IrExpr>(
                svpp::ir::IrExpr{.node = std::move(stream_expr)}),
        };
        p.body = std::move(bad_body);
        mutated = true;
        break;
      }
    }
    ASSERT_TRUE(mutated);
    save_and_expect_io_error(d, "tagged_slot_in_stream_fixed_array");
  }

  // (7) Tagged template signal slot inside d.assertions[0].clock_sig.
  {
    auto base = svpp::frontend::CompileString("c7.sv", std::string(kSrc));
    ASSERT_TRUE(base.has_value());
    svpp::ir::SimDesign d = std::move(*base);
    svpp::ir::SimConcurrentAssert ca;
    ca.id = 0u;
    ca.label = "bad_assert";
    ca.scope = svpp::ScopeId(0u);
    ca.clock_sig = svpp::ir::MakeTemplateSignalSlot(0u);
    d.assertions.push_back(std::move(ca));
    save_and_expect_io_error(d, "tagged_slot_in_assertion_clock_sig");
  }

  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}

TEST(SvppIrMemoryTest, EarlyTokenAstElabFreeingSelfContainedDesignAndFileCompile) {
  // Exercises all four token consumers preserved across pre-elaboration compaction:
  //   1. PortSyntax (`output signed`, `input var`)
  //   2. IndexClassSyntax (`class Derived extends p::Base`, `p::Base::TAG`)
  //   3. `$unit` variable declaration ordering
  //   4. `#delay` on nets, continuous assigns, and gate primitives
  // plus a 64-instance RTL hierarchy compiled via both `CompileString` and `CompileFiles`.
  constexpr std::string_view kRichSrc = R"sv(
int unit_bias = 32'd5;

package p_base;
  class Base;
    static int TAG = 7;
    int v;
    function new(int x = 0);
      v = x + TAG;
    endfunction
  endclass
endpackage

class Derived extends p_base::Base;
  function new(int x = 0);
    super.new(x);
    v = v + unit_bias;
  endfunction
endclass

module delay_port_cell (
  input  var logic [7:0] a,
  input  logic [7:0]     b,
  output signed [7:0]    s_out,
  output wire            g_out
);
  wire [7:0] w_xor;
  assign #2 w_xor = a ^ b;
  assign s_out = $signed(w_xor);
  and #3 u_and (g_out, a[0], b[0]);
endmodule

module top;
  logic [7:0] a = 8'h15;
  logic [7:0] b = 8'h03;
  logic signed [7:0] s_out [0:63];
  wire g_out [0:63];

  genvar i;
  generate
    for (i = 0; i < 64; i = i + 1) begin : g_u
      wire go;
      logic signed [7:0] so;
      delay_port_cell u_cell (.a(a), .b(b), .s_out(so), .g_out(go));
      assign s_out[i] = so;
      assign g_out[i] = go;
    end
  endgenerate

  initial begin
    automatic Derived d = new(10);
    #10;
    $display("D=%0d S0=%0d S63=%0d G0=%0d G63=%0d",
             d.v, s_out[0], s_out[63], g_out[0], g_out[63]);
    $finish;
  end
endmodule
)sv";

  // 1. CompileString destroys SourceManager, tokens, AST, and ElaboratedDesign before returning.
  auto str_design = svpp::frontend::CompileString("early_free_rich.sv", std::string(kRichSrc));
  ASSERT_TRUE(str_design.has_value()) << str_design.error().Format();
  const svpp::ir::IrMemoryStats m_str = str_design->ComputeIrMemoryStats();
  EXPECT_EQ(m_str.total_bytes, SumBuckets(m_str));

  // 2. CompileFiles path (direct file read + early token/AST/elab freeing).
  const std::filesystem::path tmp_dir = MakeTempDir("early_free");
  const std::filesystem::path sv_file = tmp_dir / "early_free_rich.sv";
  WriteTextFile(sv_file, kRichSrc);
  auto file_design = svpp::frontend::CompileFiles({sv_file});
  ASSERT_TRUE(file_design.has_value()) << file_design.error().Format();

  // Expected: d.v = 10 + 7 + 5 = 22; s_out = 0x15 ^ 0x03 = 0x16 = 22; g_out = 1 & 1 = 1.
  const std::string kExpected = "D=22 S0=22 S63=22 G0=1 G63=1\n";
  for (const svpp::ir::SimDesign* d : {&*str_design, &*file_design}) {
    for (auto backend :
         {svpp::sim::BackendKind::kCpuScalar, svpp::sim::BackendKind::kCpuParallel}) {
      svpp::sim::Kernel k(*d, svpp::sim::RunOptions{.backend = backend, .threads = 4u});
      auto r = k.Run();
      ASSERT_TRUE(r.has_value()) << r.error().Format();
      EXPECT_EQ(r->stdout_text, kExpected);
    }
  }

  // 3. Repeated 256-tile compiles via CompileString must succeed cleanly with deterministic IR stats.
  const std::string tile_sv = MakeIdenticalRtlTileSv(256u, false);
  uint64_t ref_bytes = 0u;
  const auto t0 = std::chrono::steady_clock::now();
  for (int rep = 0; rep < 3; ++rep) {
    auto d = svpp::frontend::CompileString("tile256_repeat.sv", tile_sv);
    ASSERT_TRUE(d.has_value()) << d.error().Format();
    const auto stats = d->ComputeIrMemoryStats();
    EXPECT_EQ(stats.total_bytes, SumBuckets(stats));
    if (rep == 0) {
      ref_bytes = stats.total_bytes;
    } else {
      EXPECT_EQ(stats.total_bytes, ref_bytes);
    }
  }
  const auto dt_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  std::cout << "[svpp_ir_memory_test] 3x 256-tile CompileString (early token+AST+elab free): "
            << (static_cast<double>(dt_us) / 1000.0) << " ms, ir_total_bytes=" << ref_bytes
            << "\n";

  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);
}

#ifndef _WIN32
TEST(SvppIrMemoryTest, CompileFilesFromNonSeekablePosixFifo) {
  constexpr std::string_view kFifoSv = R"sv(
module top;
  initial begin
    $display("FIFO_OK=%0d", 6 * 7);
    $finish;
  end
endmodule
)sv";

  const std::filesystem::path tmp_dir = MakeTempDir("fifo");
  const std::filesystem::path fifo_path = tmp_dir / "non_seekable_input.sv";
  ASSERT_EQ(::mkfifo(fifo_path.c_str(), 0600), 0);

  std::thread writer([&]() {
    std::ofstream ofs(fifo_path, std::ios::binary);
    if (ofs.is_open()) {
      ofs.write(kFifoSv.data(), static_cast<std::streamsize>(kFifoSv.size()));
      ofs.flush();
    }
  });

  auto design = svpp::frontend::CompileFiles({fifo_path});
  writer.join();

  std::error_code ec;
  (void)std::filesystem::remove_all(tmp_dir, ec);

  ASSERT_TRUE(design.has_value()) << design.error().Format();
  svpp::sim::Kernel kernel(*design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "FIFO_OK=42\n");
}
#endif

}  // namespace
