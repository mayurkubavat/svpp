// =============================================================================
// tests/sim/svpp_uvm_native_test.cpp — Native SystemVerilog UVM 1.2 Tests
// =============================================================================

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

[[nodiscard]] std::string ReadFileText(const std::filesystem::path& p) {
  std::ifstream in(p);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

[[nodiscard]] svpp::frontend::CompileResult CompileWithUvm(const std::string& tb_src,
                                                           const std::string& tb_name = "tb.sv") {
  const std::filesystem::path uvm_dir = std::filesystem::path(SVPP_SHARE_DIR) / "uvm";
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_uvm_native_compile";
  std::filesystem::create_directories(tmp_dir);
  const auto tb_path = tmp_dir / tb_name;
  {
    std::ofstream out(tb_path);
    out << tb_src;
  }

  svpp::frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  opts.include_dirs.push_back(uvm_dir);
  opts.defines.emplace("UVM_HDL_NO_DPI", "1");
  opts.defines.emplace("UVM_REGEX_NO_DPI", "1");

  std::vector<std::filesystem::path> files;
  files.push_back(uvm_dir / "uvm_pkg.sv");
  files.push_back(tb_path);
  return svpp::frontend::CompileFilesWithDiagnostics(files, opts);
}

[[nodiscard]] std::string FormatCompileErrors(const svpp::frontend::CompileResult& res) {
  std::ostringstream ss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    ss << d.message << " (line " << d.span.line << ", col " << d.span.column << ")\n";
  }
  return ss.str();
}

[[nodiscard]] uint64_t ReadSignalU64(const svpp::ir::SimDesign& design,
                                     const svpp::sim::Kernel& kernel, std::string_view name) {
  auto id = design.FindSignal(name);
  EXPECT_TRUE(id.has_value()) << "Missing signal: " << name;
  if (!id) {
    return 0;
  }
  auto val = kernel.State().ReadEffective(*id);
  EXPECT_TRUE(val.has_value()) << "Failed to read signal: " << name;
  return val ? val->ToU64().value_or(0) : 0;
}

TEST(SvppUvmNativeTest, ParameterizedClassesStaticFactoryAndPlusargs) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class base_item extends uvm_object;
  `uvm_object_utils(base_item)
  int val;
  int trace;

  function new(string name = "base_item");
    super.new(name);
    val = 10;
    trace = 1;
  endfunction

  virtual function int compute();
    return val;
  endfunction
endclass

class mid_item extends base_item;
  `uvm_object_utils(mid_item)

  function new(string name = "mid_item");
    super.new(name);
    trace = trace * 10 + 2;
  endfunction

  virtual function int compute();
    return super.compute() + 20;
  endfunction
endclass

class leaf_item extends mid_item;
  `uvm_object_utils(leaf_item)

  function new(string name = "leaf_item");
    super.new(name);
    trace = trace * 10 + 3;
  endfunction

  virtual function int compute();
    return super.compute() + 30;
  endfunction
endclass

module top;
  int base_val;
  int overridden_val;
  int leaf_trace;
  int has_flag;
  int plus_seed;

  initial begin
    base_item a;
    base_item b;
    string mode_str;
    base_val = 0;
    overridden_val = 0;
    leaf_trace = 0;
    has_flag = 0;
    plus_seed = 0;

    a = base_item::type_id::create("a");
    base_val = a.compute();

    base_item::type_id::set_type_override(leaf_item::get_type());
    b = base_item::type_id::create("b");
    overridden_val = b.compute();
    leaf_trace = b.trace;

    if ($test$plusargs("FAST_MODE")) begin
      has_flag = 1;
    end
    void'($value$plusargs("SEED=%d", plus_seed));
    void'($value$plusargs("MODE=%s", mode_str));
    if (mode_str == "turbo") begin
      has_flag = has_flag + 10;
    end
  end
endmodule
)sv";

  auto lower = CompileWithUvm(kSrc, "uvm_factory_test.sv");
  ASSERT_TRUE(lower.Ok()) << "Compile failed:\n" << FormatCompileErrors(lower);

  svpp::sim::RunOptions opts;
  opts.plusargs = {"FAST_MODE", "SEED=42", "MODE=turbo"};
  svpp::sim::Kernel kernel(*lower.design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.base_val"), 10u);
  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.overridden_val"), 60u);
  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.leaf_trace"), 123u);
  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.has_flag"), 11u);
  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.plus_seed"), 42u);
}

TEST(SvppUvmNativeTest, ConfigDbVirtualInterfaceAndTlmBroadcast) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

interface bus_if(input logic clk);
  logic       en;
  logic [7:0] data;
  logic [7:0] q;
endinterface

module reg_dut(bus_if bus);
  always_ff @(posedge bus.clk) begin
    if (bus.en) begin
      bus.q <= bus.data + 8'd1;
    end
  end
endmodule

class bus_tx extends uvm_sequence_item;
  `uvm_object_utils(bus_tx)
  int payload;

  function new(string name = "bus_tx");
    super.new(name);
    payload = 0;
  endfunction
endclass

class sub_comp extends uvm_component;
  `uvm_component_utils(sub_comp)
  uvm_analysis_imp #(bus_tx, sub_comp) imp;
  int imp_sum;
  int imp_count;

  function new(string name, uvm_component parent);
    super.new(name, parent);
    imp = new("imp", this);
    imp_sum = 0;
    imp_count = 0;
  endfunction

  virtual function void write(bus_tx t);
    imp_sum = imp_sum + t.payload;
    imp_count = imp_count + 1;
  endfunction
endclass

class tlm_test extends uvm_test;
  `uvm_component_utils(tlm_test)
  virtual bus_if vif;
  uvm_analysis_port #(bus_tx) ap;
  sub_comp sub;
  uvm_tlm_analysis_fifo #(bus_tx) fifo;
  int fifo_sum;
  int sampled_q;

  function new(string name, uvm_component parent);
    super.new(name, parent);
    fifo_sum = 0;
    sampled_q = 0;
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    if (!uvm_config_db #(virtual bus_if)::get(this, "", "vif", vif)) begin
      `uvm_fatal("CFG", "Missing vif in uvm_config_db")
    end
    ap = new("ap", this);
    sub = sub_comp::type_id::create("sub", this);
    fifo = new("fifo", this);
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    ap.connect(sub.imp);
    ap.connect(fifo.analysis_export);
  endfunction

  virtual task run_phase(uvm_phase phase);
    bus_tx tx;
    bus_tx got;
    phase.raise_objection(this);

    @(negedge vif.clk);
    vif.en = 1'b1;
    vif.data = 8'd41;
    @(posedge vif.clk);
    #1;
    sampled_q = vif.q;

    for (int i = 1; i <= 3; i = i + 1) begin
      tx = bus_tx::type_id::create("tx");
      tx.payload = i * 10;
      ap.write(tx);
    end

    while (fifo.used() > 0) begin
      fifo.get(got);
      fifo_sum = fifo_sum + got.payload;
    end

    uvm_config_db #(int)::set(null, "*", "imp_sum", sub.imp_sum);
    uvm_config_db #(int)::set(null, "*", "fifo_sum", fifo_sum);
    uvm_config_db #(int)::set(null, "*", "sampled_q", sampled_q);
    phase.drop_objection(this);
  endtask
endclass

module top;
  logic clk = 1'b0;
  always #5 clk = ~clk;

  bus_if bif(clk);
  reg_dut dut(bif);

  int out_imp_sum;
  int out_fifo_sum;
  int out_sampled_q;

  initial begin
    uvm_root r;
    out_imp_sum = 0;
    out_fifo_sum = 0;
    out_sampled_q = 0;
    bif.en = 1'b0;
    bif.data = 8'd0;

    r = uvm_root::get();
    r.finish_on_completion = 1'b0;
    uvm_config_db #(virtual bus_if)::set(null, "*", "vif", bif);
    uvm_top.finish_on_completion = 0;
    run_test("tlm_test");

    void'(uvm_config_db #(int)::get(null, "*", "imp_sum", out_imp_sum));
    void'(uvm_config_db #(int)::get(null, "*", "fifo_sum", out_fifo_sum));
    void'(uvm_config_db #(int)::get(null, "*", "sampled_q", out_sampled_q));
    $finish;
  end
endmodule
)sv";

  auto lower = CompileWithUvm(kSrc, "uvm_tlm_test.sv");
  ASSERT_TRUE(lower.Ok()) << "Compile failed:\n" << FormatCompileErrors(lower);

  svpp::sim::Kernel kernel(*lower.design, svpp::sim::RunOptions{.max_time = 200});
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.out_imp_sum"), 60u);
  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.out_fifo_sum"), 60u);
  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.out_sampled_q"), 42u);
}

// Reusable full multi-component UVM 1.2 testbench driving a real synchronous ALU RTL DUT.
constexpr const char* kFullAluUvmTb = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

interface alu_if(input logic clk);
  logic       rst_n;
  logic       valid;
  logic [1:0] op;
  logic [7:0] a;
  logic [7:0] b;
  logic       out_valid;
  logic [7:0] result;
endinterface

module alu_dut(alu_if bus);
  always_ff @(posedge bus.clk or negedge bus.rst_n) begin
    if (!bus.rst_n) begin
      bus.out_valid <= 1'b0;
      bus.result    <= 8'd0;
    end else begin
      bus.out_valid <= bus.valid;
      if (bus.valid) begin
        case (bus.op)
          2'd0: bus.result <= bus.a + bus.b;
          2'd1: bus.result <= bus.a - bus.b;
          2'd2: bus.result <= bus.a & bus.b;
          2'd3: bus.result <= bus.a ^ bus.b;
          default: bus.result <= 8'd0;
        endcase
      end
    end
  end
endmodule

class alu_tx extends uvm_sequence_item;
  `uvm_object_utils(alu_tx)
  logic [1:0] op;
  logic [7:0] a;
  logic [7:0] b;
  logic [7:0] result;

  function new(string name = "alu_tx");
    super.new(name);
    op = 2'd0;
    a = 8'd0;
    b = 8'd0;
    result = 8'd0;
  endfunction

  virtual function void configure_for_step(int idx);
    op = idx % 3;
    a = 8'd20 + idx * 4;
    b = 8'd5 + idx;
  endfunction
endclass

// Factory override subclass forces XOR operation (op = 2'd3) with distinct operands.
class alu_xor_tx extends alu_tx;
  `uvm_object_utils(alu_xor_tx)

  function new(string name = "alu_xor_tx");
    super.new(name);
  endfunction

  virtual function void configure_for_step(int idx);
    op = 2'd3;
    a = 8'hA0 + idx;
    b = 8'h0F;
  endfunction
endclass

class alu_seq extends uvm_sequence #(alu_tx);
  `uvm_object_utils(alu_seq)
  int num_items;

  function new(string name = "alu_seq");
    super.new(name);
    num_items = 4;
  endfunction

  virtual task body();
    alu_tx tx;
    for (int i = 0; i < num_items; i = i + 1) begin
      tx = alu_tx::type_id::create("tx");
      tx.configure_for_step(i);
      start_item(tx);
      finish_item(tx);
    end
  endtask
endclass

class alu_driver extends uvm_driver #(alu_tx);
  `uvm_component_utils(alu_driver)
  virtual alu_if vif;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    if (!uvm_config_db #(virtual alu_if)::get(this, "", "vif", vif)) begin
      `uvm_fatal("DRV", "Driver failed to retrieve vif")
    end
  endfunction

  virtual task run_phase(uvm_phase phase);
    alu_tx item;
    // Wait for reset deassertion
    @(posedge vif.rst_n);
    forever begin
      seq_item_port.get_next_item(item);
      @(negedge vif.clk);
      vif.valid = 1'b1;
      vif.op    = item.op;
      vif.a     = item.a;
      vif.b     = item.b;
      @(posedge vif.clk);
      @(negedge vif.clk);
      vif.valid = 1'b0;
      seq_item_port.item_done();
    end
  endtask
endclass

class alu_monitor extends uvm_monitor;
  `uvm_component_utils(alu_monitor)
  virtual alu_if vif;
  uvm_analysis_port #(alu_tx) ap;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    if (!uvm_config_db #(virtual alu_if)::get(this, "", "vif", vif)) begin
      `uvm_fatal("MON", "Monitor failed to retrieve vif")
    end
    ap = new("ap", this);
  endfunction

  virtual task run_phase(uvm_phase phase);
    alu_tx obs;
    logic [1:0] cap_op;
    logic [7:0] cap_a;
    logic [7:0] cap_b;
    @(posedge vif.rst_n);
    forever begin
      @(posedge vif.clk);
      if (vif.valid) begin
        cap_op = vif.op;
        cap_a  = vif.a;
        cap_b  = vif.b;
        #1;
        if (vif.out_valid) begin
          obs = alu_tx::type_id::create("obs");
          obs.op     = cap_op;
          obs.a      = cap_a;
          obs.b      = cap_b;
          obs.result = vif.result;
          ap.write(obs);
        end
      end
    end
  endtask
endclass

class alu_scoreboard extends uvm_scoreboard;
  `uvm_component_utils(alu_scoreboard)
  uvm_analysis_imp #(alu_tx, alu_scoreboard) analysis_imp;
  uvm_tlm_analysis_fifo #(alu_tx) analysis_fifo;
  int pass_count;
  int fail_count;
  int result_sum;
  int fifo_checked;

  function new(string name, uvm_component parent);
    super.new(name, parent);
    pass_count = 0;
    fail_count = 0;
    result_sum = 0;
    fifo_checked = 0;
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    analysis_imp = new("analysis_imp", this);
    analysis_fifo = new("analysis_fifo", this);
  endfunction

  virtual function void write(alu_tx t);
    logic [7:0] expected;
    case (t.op)
      2'd0: expected = t.a + t.b;
      2'd1: expected = t.a - t.b;
      2'd2: expected = t.a & t.b;
      2'd3: expected = t.a ^ t.b;
      default: expected = 8'd0;
    endcase
    if (t.result == expected) begin
      pass_count = pass_count + 1;
      result_sum = result_sum + t.result;
    end else begin
      fail_count = fail_count + 1;
      `uvm_error("SCB", "ALU result mismatch")
    end
  endfunction

  virtual function void check_phase(uvm_phase phase);
    alu_tx item;
    super.check_phase(phase);
    while (analysis_fifo.try_get(item)) begin
      fifo_checked = fifo_checked + 1;
    end
    if (pass_count == 0 || fail_count != 0 || fifo_checked != pass_count) begin
      `uvm_error("SCB_CHK", "Scoreboard check_phase failure")
    end
    uvm_config_db #(int)::set(null, "*", "scb_pass", pass_count);
    uvm_config_db #(int)::set(null, "*", "scb_fail", fail_count);
    uvm_config_db #(int)::set(null, "*", "scb_sum", result_sum);
    uvm_config_db #(int)::set(null, "*", "scb_fifo", fifo_checked);
  endfunction
endclass

class alu_agent extends uvm_agent;
  `uvm_component_utils(alu_agent)
  uvm_sequencer #(alu_tx) seqr;
  alu_driver drv;
  alu_monitor mon;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    seqr = new("seqr", this);
    drv  = alu_driver::type_id::create("drv", this);
    mon  = alu_monitor::type_id::create("mon", this);
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    drv.seq_item_port.connect(seqr.seq_item_export);
  endfunction
endclass

class alu_env extends uvm_env;
  `uvm_component_utils(alu_env)
  alu_agent agt;
  alu_scoreboard scb;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    agt = alu_agent::type_id::create("agt", this);
    scb = alu_scoreboard::type_id::create("scb", this);
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    agt.mon.ap.connect(scb.analysis_imp);
    agt.mon.ap.connect(scb.analysis_fifo.analysis_export);
  endfunction
endclass

class alu_base_test extends uvm_test;
  `uvm_component_utils(alu_base_test)
  alu_env env;
  int phase_mask;

  function new(string name, uvm_component parent);
    super.new(name, parent);
    phase_mask = 0;
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    phase_mask = phase_mask | 1;
    env = alu_env::type_id::create("env", this);
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    phase_mask = phase_mask | 2;
  endfunction

  virtual function void end_of_elaboration_phase(uvm_phase phase);
    super.end_of_elaboration_phase(phase);
    phase_mask = phase_mask | 4;
  endfunction

  virtual task run_phase(uvm_phase phase);
    alu_seq seq;
    phase.raise_objection(this);
    phase_mask = phase_mask | 8;
    seq = alu_seq::type_id::create("seq");
    seq.num_items = 4;
    seq.start(env.agt.seqr);
    #20;
    phase.drop_objection(this);
  endtask

  virtual function void extract_phase(uvm_phase phase);
    super.extract_phase(phase);
    phase_mask = phase_mask | 16;
  endfunction

  virtual function void check_phase(uvm_phase phase);
    super.check_phase(phase);
    phase_mask = phase_mask | 32;
  endfunction

  virtual function void report_phase(uvm_phase phase);
    super.report_phase(phase);
    phase_mask = phase_mask | 64;
    uvm_config_db #(int)::set(null, "*", "phase_mask", phase_mask);
    `uvm_info("TEST", "ALU UVM test completed", UVM_LOW)
  endfunction
endclass

class alu_override_test extends alu_base_test;
  `uvm_component_utils(alu_override_test)

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    alu_tx::type_id::set_type_override(alu_xor_tx::get_type());
    super.build_phase(phase);
  endfunction
endclass

module tb_top;
  logic clk = 1'b0;
  always #5 clk = ~clk;

  alu_if aif(clk);
  alu_dut dut(aif);

  int out_pass;
  int out_fail;
  int out_sum;
  int out_fifo;
  int out_phase_mask;
  int out_uvm_errors;

  initial begin
    aif.rst_n = 1'b0;
    aif.valid = 1'b0;
    aif.op    = 2'd0;
    aif.a     = 8'd0;
    aif.b     = 8'd0;
    #12;
    aif.rst_n = 1'b1;
  end

  initial begin
    uvm_root r;
    uvm_report_server srv;
    out_pass = 0;
    out_fail = 0;
    out_sum = 0;
    out_fifo = 0;
    out_phase_mask = 0;
    out_uvm_errors = 0;

    r = uvm_root::get();
    r.finish_on_completion = 1'b0;
    uvm_config_db #(virtual alu_if)::set(null, "*", "vif", aif);
    uvm_top.finish_on_completion = 0;
    run_test();

    void'(uvm_config_db #(int)::get(null, "*", "scb_pass", out_pass));
    void'(uvm_config_db #(int)::get(null, "*", "scb_fail", out_fail));
    void'(uvm_config_db #(int)::get(null, "*", "scb_sum", out_sum));
    void'(uvm_config_db #(int)::get(null, "*", "scb_fifo", out_fifo));
    void'(uvm_config_db #(int)::get(null, "*", "phase_mask", out_phase_mask));
    srv = uvm_report_server::get_server();
    out_uvm_errors = srv.get_severity_count(2);
    $finish;
  end
endmodule
)sv";

TEST(SvppUvmNativeTest, FullMultiComponentUvmTestbenchWithRtlDutAndFactoryOverride) {
  auto lower = CompileWithUvm(kFullAluUvmTb, "alu_uvm_tb.sv");
  ASSERT_TRUE(lower.Ok()) << "Compile failed:\n" << FormatCompileErrors(lower);

  // Run 1: +UVM_TESTNAME=alu_base_test
  // Items:
  //   i=0: op=0 (ADD), a=20, b=5 -> 25
  //   i=1: op=1 (SUB), a=24, b=6 -> 18
  //   i=2: op=2 (AND), a=28, b=7 -> 28 & 7 = 4
  //   i=3: op=0 (ADD), a=32, b=8 -> 40
  // Sum = 25 + 18 + 4 + 40 = 87.
  {
    svpp::sim::RunOptions opts;
    opts.max_time = 2000;
    opts.plusargs = {"UVM_TESTNAME=alu_base_test"};
    svpp::sim::Kernel kernel(*lower.design, opts);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();

    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_pass"), 4u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_fail"), 0u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_fifo"), 4u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_sum"), 87u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_phase_mask"), 127u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_uvm_errors"), 0u);
  }

  // Run 2: +UVM_TESTNAME=alu_override_test (factory override alu_tx -> alu_xor_tx)
  // Items:
  //   i=0: op=3 (XOR), a=0xA0, b=0x0F -> 0xAF (175)
  //   i=1: op=3 (XOR), a=0xA1, b=0x0F -> 0xAE (174)
  //   i=2: op=3 (XOR), a=0xA2, b=0x0F -> 0xAD (173)
  //   i=3: op=3 (XOR), a=0xA3, b=0x0F -> 0xAC (172)
  // Sum = 175 + 174 + 173 + 172 = 694.
  {
    svpp::sim::RunOptions opts;
    opts.max_time = 2000;
    opts.plusargs = {"UVM_TESTNAME=alu_override_test"};
    svpp::sim::Kernel kernel(*lower.design, opts);
    auto res = kernel.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();

    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_pass"), 4u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_fail"), 0u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_fifo"), 4u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_sum"), 694u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_phase_mask"), 127u);
    EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "tb_top.out_uvm_errors"), 0u);
  }
}

TEST(SvppUvmNativeTest, CliUvmFlagPlusargAndCodeCovEndToEnd) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_uvm_cli_e2e_test";
  std::filesystem::create_directories(tmp_dir);
  const auto tb_path = tmp_dir / "alu_uvm_tb.sv";
  const auto log_path = tmp_dir / "run.log";
  const auto cov_json_path = tmp_dir / "cov.json";

  {
    std::ofstream out(tb_path);
    out << kFullAluUvmTb;
  }

  const std::string cmd = std::string("\"") + SVPP_CLI_BIN_PATH +
                          "\" -uvm +UVM_TESTNAME=alu_override_test --code-cov "
                          "--code-cov-json \"" +
                          cov_json_path.string() + "\" \"" + tb_path.string() + "\" > \"" +
                          log_path.string() + "\" 2>&1";
  const int rc = std::system(cmd.c_str());
  const std::string log = ReadFileText(log_path);
  EXPECT_EQ(rc, 0) << "CLI output:\n" << log;
  EXPECT_NE(log.find("Running test alu_override_test"), std::string::npos) << log;
  EXPECT_NE(log.find("ALU UVM test completed"), std::string::npos) << log;
  EXPECT_NE(log.find("UVM_ERROR :    0"), std::string::npos) << log;
  EXPECT_NE(log.find("UVM_FATAL :    0"), std::string::npos) << log;
  EXPECT_NE(log.find("RTL Code Coverage Summary"), std::string::npos) << log;

  ASSERT_TRUE(std::filesystem::exists(cov_json_path));
  const std::string cov_json = ReadFileText(cov_json_path);
  EXPECT_NE(cov_json.find("svpp.code_cov/1"), std::string::npos);

  std::filesystem::remove_all(tmp_dir);
}

TEST(SvppUvmNativeTest, ObjectionStaleTokenZeroTimeDropDoesNotTerminateRunPhaseEarly) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class zero_time_comp extends uvm_component;
  `uvm_component_utils(zero_time_comp)
  int ran;

  function new(string name, uvm_component parent);
    super.new(name, parent);
    ran = 0;
  endfunction

  virtual task run_phase(uvm_phase phase);
    // Raises and immediately drops at t=0, which would leave a stale token if unguarded.
    phase.raise_objection(this);
    ran = 1;
    phase.drop_objection(this);
  endtask
endclass

class long_comp extends uvm_component;
  `uvm_component_utils(long_comp)
  int finished;

  function new(string name, uvm_component parent);
    super.new(name, parent);
    finished = 0;
  endfunction

  virtual task run_phase(uvm_phase phase);
    phase.raise_objection(this);
    #25;
    finished = 1;
    phase.drop_objection(this);
  endtask
endclass

class objection_race_test extends uvm_test;
  `uvm_component_utils(objection_race_test)
  zero_time_comp fast_c;
  long_comp slow_c;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    // Created in order so fast_c runs and drops at t=0 BEFORE slow_c raises at t=0.
    fast_c = zero_time_comp::type_id::create("fast_c", this);
    slow_c = long_comp::type_id::create("slow_c", this);
  endfunction

  virtual function void check_phase(uvm_phase phase);
    super.check_phase(phase);
    uvm_config_db #(int)::set(null, "*", "fast_ran", fast_c.ran);
    uvm_config_db #(int)::set(null, "*", "slow_finished", slow_c.finished);
  endfunction
endclass

module top;
  int out_fast_ran;
  int out_slow_finished;

  initial begin
    uvm_root r;
    out_fast_ran = 0;
    out_slow_finished = 0;
    r = uvm_root::get();
    r.finish_on_completion = 1'b0;
    uvm_top.finish_on_completion = 0;
    run_test("objection_race_test");
    void'(uvm_config_db #(int)::get(null, "*", "fast_ran", out_fast_ran));
    void'(uvm_config_db #(int)::get(null, "*", "slow_finished", out_slow_finished));
    $finish;
  end
endmodule
)sv";

  auto lower = CompileWithUvm(kSrc, "uvm_objection_race_test.sv");
  ASSERT_TRUE(lower.Ok()) << "Compile failed:\n" << FormatCompileErrors(lower);

  svpp::sim::Kernel kernel(*lower.design, svpp::sim::RunOptions{.max_time = 200});
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.out_fast_ran"), 1u);
  EXPECT_EQ(ReadSignalU64(*lower.design, kernel, "top.out_slow_finished"), 1u);
  EXPECT_GE(res->end_time, 25u);
}

}  // namespace
