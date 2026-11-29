// =============================================================================
// svpp_track1_integration_test.cpp — Integrated IEEE 1800-2023 Track 1 Test
//   Combines ALL 3 Track 1 pillars in a single live UVM 1.2 + RTL simulation:
//   - §14 clocking block + §23.11 bind (SVA + covergroup) + §25 modport & param vif
//   - §18 CRV (soft override, inline `with` + `local::`, pre/post_randomize)
//   - §19 Coverage (`@(posedge clk)` event covergroup, `iff`, `with`, `wildcard bins`, `binsof`)
//   - §8/§22/UVM 1.2 (`pure virtual`, `typedef class`, `local`, `$cast`, macros, seq/seqr/drv,
//     string/queue/assoc-array builtins)
// =============================================================================

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include "svpp/crave/crave_solver.hpp"
#include "svpp/fc4sc/fc4sc_collector.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::crave_adapter::CraveBackend;
using svpp::crave_adapter::CraveOptions;
using svpp::crave_adapter::CreateCraveSolver;
using svpp::fc4sc_adapter::CreateFc4scCollector;
using svpp::frontend::CompileFiles;
using svpp::frontend::CompileOptions;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;

TEST(SvppTrack1IntegrationTest, UvmClockingBindCrvAndCoverageFullStack) {
  const std::string sv = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

interface alu_bus_if #(parameter int W = 8) (input logic clk);
  logic req;
  logic ack;
  logic [1:0] op;
  logic [W-1:0] a;
  logic [W-1:0] b;
  logic [W-1:0] y;

  clocking cb @(posedge clk);
    default input #1step output #0;
    output req;
    output op;
    output a;
    output b;
    input ack;
    input y;
  endclocking

  modport dut(input clk, input req, input op, input a, input b, output ack, output y);
endinterface

module alu_dut #(parameter int W = 8) (alu_bus_if.dut bus);
  always_ff @(posedge bus.clk) begin
    bus.ack <= bus.req;
    if (bus.req) begin
      case (bus.op)
        2'd0: bus.y <= bus.a + bus.b;
        2'd1: bus.y <= bus.a - bus.b;
        2'd2: bus.y <= bus.a ^ bus.b;
        default: bus.y <= bus.a & bus.b;
      endcase
    end
  end
endmodule

// Bound non-intrusively onto `alu_dut` via §23.11 `bind`: attaches live SVA + §19 covergroup!
module alu_sva_cov_probe #(parameter int W = 8) (
  input logic clk,
  input logic req,
  input logic ack,
  input logic [1:0] op,
  input logic [W-1:0] a
);
  p_req_ack: assert property (@(posedge clk) req |-> ##1 ack);

  covergroup cg_probe @(posedge clk);
    cp_op: coverpoint op iff (req) {
      bins op_add = {2'd0};
      bins op_sub = {2'd1};
      bins op_xor = {2'd2};
      bins op_and = {2'd3};
    }
    cp_a_even: coverpoint a[3:0] iff (req) {
      bins evens = {[0:15]} with (item % 2 == 0);
      wildcard bins hi_bit = {4'b1???};
    }
    cx_op_a: cross cp_op, cp_a_even {
      ignore_bins ig_and = binsof(cp_op.op_and);
    }
  endgroup

  cg_probe u_cg;
  initial u_cg = new();
endmodule

bind alu_dut alu_sva_cov_probe #(.W(W)) u_probe (
  .clk(bus.clk),
  .req(bus.req),
  .ack(bus.ack),
  .op(bus.op),
  .a(bus.a)
);

typedef class alu_driver;

virtual class alu_tx_base extends uvm_sequence_item;
  rand bit [1:0] op;
  rand bit [7:0] a;
  rand bit [7:0] b;
  int post_hits;
  local int secret_tag;

  function new(string name = "alu_tx_base");
    super.new(name);
    post_hits = 0;
    secret_tag = 7;
  endfunction

  function int get_tag();
    return secret_tag;
  endfunction

  pure virtual function bit [7:0] expected_y();
endclass

class alu_tx extends alu_tx_base;
  `uvm_object_utils_begin(alu_tx)
    `uvm_field_int(op, UVM_DEFAULT)
    `uvm_field_int(a, UVM_DEFAULT)
    `uvm_field_int(b, UVM_DEFAULT)
  `uvm_object_utils_end

  constraint c_default {
    soft op == 2'd0;
    a inside {[8'h08:8'h0E]};
    b inside {[8'h01:8'h04]};
    a % 2 == 0;
  }

  function new(string name = "alu_tx");
    super.new(name);
  endfunction

  function void post_randomize();
    post_hits = post_hits + 1;
  endfunction

  virtual function bit [7:0] expected_y();
    case (op)
      2'd0: return a + b;
      2'd1: return a - b;
      2'd2: return a ^ b;
      default: return a & b;
    endcase
  endfunction
endclass

class alu_seq extends uvm_sequence #(alu_tx);
  `uvm_object_utils(alu_seq)

  function new(string name = "alu_seq");
    super.new(name);
  endfunction

  virtual task body();
    for (int k = 0; k < 3; k++) begin
      alu_tx tx;
      bit [1:0] target_op;
      tx = new();
      target_op = k;
      // Override `soft op == 0` using inline `with` + `local::` capture!
      if (!tx.randomize() with { op == local::target_op; }) begin
        `uvm_error("SEQ", "randomize failed")
      end
      start_item(tx);
      finish_item(tx);
    end
  endtask
endclass

class alu_driver extends uvm_driver #(alu_tx);
  `uvm_component_utils(alu_driver)
  virtual alu_bus_if #(.W(8)) vif;
  int pass_count;
  int seen_ops[$];
  int tag_map[string];

  function new(string name, uvm_component parent);
    super.new(name, parent);
    pass_count = 0;
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    if (!uvm_config_db #(virtual alu_bus_if #(.W(8)))::get(this, "", "vif", vif)) begin
      `uvm_error("DRV", "missing vif")
    end
  endfunction

  virtual task run_phase(uvm_phase phase);
    forever begin
      alu_tx req;
      alu_tx_base base_h;
      alu_tx cast_tx;
      seq_item_port.get_next_item(req);
      base_h = req;
      if ($cast(cast_tx, base_h)) begin
        string kstr;
        kstr.itoa(cast_tx.op);
        tag_map[kstr] = cast_tx.get_tag();
        seen_ops.push_back(cast_tx.op);
        @(vif.cb);
        vif.cb.req <= 1'b1;
        vif.cb.op  <= cast_tx.op;
        vif.cb.a   <= cast_tx.a;
        vif.cb.b   <= cast_tx.b;
        @(vif.cb);
        vif.cb.req <= 1'b0;
        @(vif.cb);
        if (vif.cb.y == cast_tx.expected_y() && cast_tx.post_hits == 1) begin
          pass_count = pass_count + 1;
        end
      end
      seq_item_port.item_done();
    end
  endtask
endclass

class alu_test extends uvm_test;
  `uvm_component_utils(alu_test)
  static int s_checked_tx;
  static int s_queue_sz;
  static int s_aa_sz;
  uvm_sequencer #(alu_tx) seqr;
  alu_driver drv;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    seqr = new("seqr", this);
    drv  = new("drv", this);
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    drv.seq_item_port.connect(seqr.seq_item_export);
  endfunction

  virtual task run_phase(uvm_phase phase);
    alu_seq s;
    s = new("s");
    phase.raise_objection(this);
    s.start(seqr);
    #20;
    s_checked_tx = drv.pass_count;
    s_queue_sz = drv.seen_ops.size();
    s_aa_sz = drv.tag_map.num();
    phase.drop_objection(this);
  endtask
endclass

module top;
  logic clk = 0;
  always #5 clk = ~clk;

  alu_bus_if #(.W(8)) bus(clk);
  alu_dut #(.W(8)) u_dut(.bus(bus));

  logic [31:0] checked_tx = 0;
  logic [31:0] queue_sz = 0;
  logic [31:0] aa_sz = 0;

  initial begin
    uvm_root r;
    r = uvm_root::get();
    r.finish_on_completion = 1'b0;
    alu_test::s_checked_tx = 0;
    alu_test::s_queue_sz = 0;
    alu_test::s_aa_sz = 0;
    bus.req = 0;
    bus.op = 0;
    bus.a = 0;
    bus.b = 0;
    uvm_config_db #(virtual alu_bus_if #(8))::set(null, "*", "vif", bus);
    uvm_top.finish_on_completion = 0;
    run_test("alu_test");
    checked_tx = alu_test::s_checked_tx;
    queue_sz = alu_test::s_queue_sz;
    aa_sz = alu_test::s_aa_sz;
    $finish;
  end
endmodule
)sv";

  const std::filesystem::path uvm_pkg_path =
      std::filesystem::path(SVPP_SHARE_DIR) / "uvm" / "uvm_pkg.sv";
  const std::filesystem::path tmp_sv =
      std::filesystem::temp_directory_path() / "svpp_track1_integration_test.sv";
  {
    std::ofstream ofs(tmp_sv);
    ASSERT_TRUE(ofs.good());
    ofs << sv;
  }

  CompileOptions copts;
  copts.features.enable_crv = true;
  copts.features.enable_coverage = true;
  copts.include_dirs.push_back(std::filesystem::path(SVPP_SHARE_DIR) / "uvm");
  copts.defines.emplace("UVM_HDL_NO_DPI", "1");
  copts.defines.emplace("UVM_REGEX_NO_DPI", "1");
  auto design = CompileFiles({uvm_pkg_path, tmp_sv}, copts);
  std::error_code ec;
  std::filesystem::remove(tmp_sv, ec);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto solver = CreateCraveSolver(CraveOptions{.backend = CraveBackend::kZ3, .seed = 2026});
  auto collector = CreateFc4scCollector();
  Kernel kernel(*design, RunOptions{.max_time = 500});
  kernel.SetConstraintSolver(solver.get());
  kernel.SetCoverageCollector(collector.get());
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  SCOPED_TRACE(res->stdout_text);

  auto read_u32 = [&](std::string_view name) -> uint64_t {
    const auto sid = design->FindSignal(std::string("top.") + std::string(name));
    EXPECT_TRUE(sid.has_value()) << name;
    return sid.has_value() ? kernel.State().ReadEffective(*sid)->ToU64().value_or(0) : 0;
  };

  EXPECT_EQ(read_u32("checked_tx"), 3u);
  EXPECT_EQ(read_u32("queue_sz"), 3u);
  EXPECT_EQ(read_u32("aa_sz"), 3u);

  // Bound SVA assertion `p_req_ack` fired 3 times and passed all 3!
  EXPECT_GE(res->assertions_passed, 3u);
  EXPECT_EQ(res->assertions_failed, 0u);

  // Bound event-triggered covergroup `cg_probe` hit all 3 non-ignored ops (add/sub/xor) & cross!
  const auto rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1u);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 2u);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].covered_bins, 3u);  // op 0, 1, 2
  EXPECT_EQ(rep.covergroups[0].coverpoints[1].covered_bins, 2u);  // evens + hi_bit (8..14 even)
  ASSERT_EQ(rep.covergroups[0].crosses.size(), 1u);
  EXPECT_EQ(rep.covergroups[0].crosses[0].total_bins, 6u);    // 3 non-ignored ops * 2 a-bins
  EXPECT_EQ(rep.covergroups[0].crosses[0].covered_bins, 6u);  // 100% cross coverage!
  EXPECT_DOUBLE_EQ(rep.covergroups[0].crosses[0].coverage_pct, 100.0);
}

}  // namespace
